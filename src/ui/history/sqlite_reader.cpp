#include "ui/history/sqlite_reader.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "leshtl/nul_terminated.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

// The format, as sqlite.org/fileformat2.html states it; section numbers below
// are that page's.

namespace lesh::ui::history::sqlite {

namespace {

constexpr int k_max_depth = 40;   // a b-tree of 64 KiB pages is 5 deep at 2^64 rows

std::uint32_t be16(const std::uint8_t* at) noexcept {
	return static_cast<std::uint32_t>(at[0]) << 8 | at[1];
}

std::uint32_t be32(const std::uint8_t* at) noexcept {
	return static_cast<std::uint32_t>(at[0]) << 24 | static_cast<std::uint32_t>(at[1]) << 16
	       | static_cast<std::uint32_t>(at[2]) << 8 | at[3];
}

std::uint32_t le32(const std::uint8_t* at) noexcept {
	return static_cast<std::uint32_t>(at[3]) << 24 | static_cast<std::uint32_t>(at[2]) << 16
	       | static_cast<std::uint32_t>(at[1]) << 8 | at[0];
}

// §2.6 varint: big-endian, seven bits a byte with the high bit "more", except a
// ninth byte that gives all eight. False when it would run past `end`.
bool varint(const std::uint8_t*& at, const std::uint8_t* end, std::uint64_t& out) noexcept {
	out = 0;
	for (int n = 0; n < 9; ++n) {
		if (at >= end)
			return false;
		const std::uint8_t byte = *at++;
		if (n == 8) {
			out = out << 8 | byte;
			return true;
		}
		out = out << 7 | (byte & 0x7F);
		if ((byte & 0x80) == 0)
			return true;
	}
	return true;
}

bool read_exact(int fd, void* into, std::size_t length, std::uint64_t offset) noexcept {
	auto* bytes = static_cast<std::uint8_t*>(into);
	while (length > 0) {
		const ssize_t got = ::pread(fd, bytes, length, static_cast<off_t>(offset));
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			return false;
		bytes += got;
		length -= static_cast<std::size_t>(got);
		offset += static_cast<std::uint64_t>(got);
	}
	return true;
}

std::int64_t mtime_ns(const struct ::stat& info) noexcept {
#if defined(__APPLE__)
	return static_cast<std::int64_t>(info.st_mtimespec.tv_sec) * 1'000'000'000
	       + info.st_mtimespec.tv_nsec;
#else
	return static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1'000'000'000 + info.st_mtim.tv_nsec;
#endif
}

// §4.4's checksum, continued from `s` over `length` bytes (a multiple of 8),
// reading 32-bit words in the log's own byte order.
void checksum(std::uint32_t s[2], const std::uint8_t* data, std::size_t length,
              bool big_endian) noexcept {
	for (std::size_t at = 0; at + 8 <= length; at += 8) {
		const std::uint32_t x0 = big_endian ? be32(data + at) : le32(data + at);
		const std::uint32_t x1 = big_endian ? be32(data + at + 4) : le32(data + at + 4);
		s[0] += x0 + s[1];
		s[1] += x1 + s[0];
	}
}

// --- The schema's column names ----------------------------------------------

char ascii_lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
	if (a.size() != b.size())
		return false;
	for (std::size_t at = 0; at < a.size(); ++at)
		if (ascii_lower(a[at]) != ascii_lower(b[at]))
			return false;
	return true;
}

bool icontains(std::string_view hay, std::string_view needle) noexcept {
	if (needle.size() > hay.size())
		return false;
	for (std::size_t at = 0; at + needle.size() <= hay.size(); ++at)
		if (iequals(hay.substr(at, needle.size()), needle))
			return true;
	return false;
}

bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

std::string_view trim(std::string_view text) noexcept {
	while (!text.empty() && is_space(text.front()))
		text.remove_prefix(1);
	while (!text.empty() && is_space(text.back()))
		text.remove_suffix(1);
	return text;
}

// The first token of a column definition: a quoted name's contents, or the run
// of characters up to a blank or a parenthesis.
std::string_view first_token(std::string_view piece, std::string_view& rest) noexcept {
	if (piece.empty()) {
		rest = {};
		return piece;
	}
	const char open = piece.front();
	const char close = open == '"' ? '"' : open == '`' ? '`' : open == '[' ? ']' : open == '\'' ? '\'' : 0;
	if (close != 0) {
		const std::size_t end = piece.find(close, 1);
		const std::size_t stop = end == std::string_view::npos ? piece.size() : end;
		rest = end == std::string_view::npos ? std::string_view{} : piece.substr(end + 1);
		return piece.substr(1, stop - 1);
	}
	std::size_t end = 0;
	while (end < piece.size() && !is_space(piece[end]) && piece[end] != '(')
		++end;
	rest = piece.substr(end);
	return piece.substr(0, end);
}

struct column_def {
	tl::small_string name;
	bool rowid_alias = false;   // INTEGER PRIMARY KEY: the value lives in the rowid
};

// The columns of a `CREATE TABLE name (...)`, in order. SQLite keeps the text
// of the statement as written - and rewrites it on `ALTER TABLE ADD COLUMN` -
// so splitting the parenthesised list at its top-level commas and taking each
// piece's first token, skipping table constraints, is the declared order.
tl::vector<column_def> columns_of(std::string_view sql) {
	tl::vector<column_def> out;
	const std::size_t open = sql.find('(');
	if (open == std::string_view::npos)
		return out;
	int depth = 0;
	char quote = 0;
	std::size_t start = open + 1;
	const auto take = [&](std::string_view piece) {
		piece = trim(piece);
		std::string_view rest;
		const std::string_view name = first_token(piece, rest);
		if (name.empty())
			return;
		for (const std::string_view keyword : {"constraint", "primary", "unique", "check", "foreign"})
			if (iequals(name, keyword) && (piece.front() != '"' && piece.front() != '`'
			                               && piece.front() != '['))
				return;
		column_def one;
		one.name.assign(name);
		std::string_view type_rest;
		const std::string_view type = first_token(trim(rest), type_rest);
		one.rowid_alias = iequals(type, "integer") && icontains(rest, "primary key");
		out.push_back(std::move(one));
	};
	for (std::size_t at = open + 1; at < sql.size(); ++at) {
		const char c = sql[at];
		if (quote != 0) {
			if (c == quote)
				quote = 0;
			continue;
		}
		if (c == '"' || c == '\'' || c == '`') {
			quote = c;
		} else if (c == '[') {
			quote = ']';
		} else if (c == '(') {
			++depth;
		} else if (c == ')') {
			if (depth == 0) {
				take(sql.substr(start, at - start));
				return out;
			}
			--depth;
		} else if (c == ',' && depth == 0) {
			take(sql.substr(start, at - start));
			start = at + 1;
		}
	}
	return out;
}

// §2.1's record: a header of serial types, then the body. `wanted[i]` is the
// record column for output `i`, or -1; `out` is filled for every output.
bool decode(std::span<const std::uint8_t> record, std::int64_t rowid,
            std::span<const int> wanted, std::span<const char> alias, std::span<value> out) {
	for (value& one : out)
		one = value{};
	const std::uint8_t* at = record.data();
	const std::uint8_t* const end = record.data() + record.size();
	std::uint64_t header = 0;
	if (!varint(at, end, header) || header > record.size())
		return false;
	const std::uint8_t* const header_end = record.data() + header;
	const std::uint8_t* body = header_end;
	int column = 0;
	while (at < header_end) {
		std::uint64_t serial = 0;
		if (!varint(at, header_end, serial))
			return false;
		std::size_t size = 0;
		value got;
		switch (serial) {
			case 0: got.type = value::kind::null; break;
			case 1: size = 1; break;
			case 2: size = 2; break;
			case 3: size = 3; break;
			case 4: size = 4; break;
			case 5: size = 6; break;
			case 6: size = 8; break;
			case 7: size = 8; break;
			case 8: got.type = value::kind::integer; got.integer = 0; break;
			case 9: got.type = value::kind::integer; got.integer = 1; break;
			case 10:
			case 11: return false;   // reserved
			default:
				size = static_cast<std::size_t>((serial - 12) / 2);
				got.type = serial % 2 == 0 ? value::kind::blob : value::kind::text;
				break;
		}
		if (size > static_cast<std::size_t>(end - body))
			return false;
		if (serial >= 1 && serial <= 6) {
			std::uint64_t bits = 0;
			for (std::size_t b = 0; b < size; ++b)
				bits = bits << 8 | body[b];
			// Sign-extend from `size` bytes.
			const unsigned shift = static_cast<unsigned>(64 - 8 * size);
			got.type = value::kind::integer;
			got.integer = static_cast<std::int64_t>(bits << shift) >> shift;
		} else if (serial == 7) {
			std::uint64_t bits = 0;
			for (std::size_t b = 0; b < 8; ++b)
				bits = bits << 8 | body[b];
			got.type = value::kind::real;
			std::memcpy(&got.real, &bits, sizeof(bits));
		} else if (serial >= 12) {
			got.bytes = std::string_view{reinterpret_cast<const char*>(body), size};
		}
		for (std::size_t slot = 0; slot < wanted.size(); ++slot)
			if (wanted[slot] == column)
				out[slot] = got;
		body += size;
		++column;
	}
	for (std::size_t slot = 0; slot < wanted.size(); ++slot)
		if (wanted[slot] >= 0 && alias[slot] != 0 && out[slot].type == value::kind::null) {
			out[slot].type = value::kind::integer;
			out[slot].integer = rowid;
		}
	return true;
}

} // namespace

reader::~reader() {
	if (_db >= 0)
		::close(_db);
	if (_wal_fd >= 0)
		::close(_wal_fd);
}

bool reader::open(std::string_view path, tl::small_string& error) {
	_db = ::open(tl::nul_terminated{path}.c_str(), O_RDONLY | O_CLOEXEC);
	if (_db < 0) {
		error = std::strerror(errno);
		return false;
	}
	struct ::stat info {};
	if (::fstat(_db, &info) != 0) {
		error = std::strerror(errno);
		return false;
	}
	_db_size = info.st_size;
	_db_mtime_ns = mtime_ns(info);

	// §1.3, the database header.
	std::uint8_t header[100];
	if (info.st_size < 100 || !read_exact(_db, header, sizeof(header), 0)
	    || std::memcmp(header, "SQLite format 3", 16) != 0) {
		error = "not an SQLite 3 database";
		return false;
	}
	_page_size = be16(header + 16);
	if (_page_size == 1)
		_page_size = 65536;
	if (_page_size < 512 || _page_size > 65536 || (_page_size & (_page_size - 1)) != 0) {
		error = "unreadable page size";
		return false;
	}
	_usable = _page_size - header[20];
	if (_usable < 480) {
		error = "unreadable reserved space";
		return false;
	}
	const std::uint32_t encoding = be32(header + 56);
	if (encoding > 1) {
		error = "the database is UTF-16";
		return false;
	}
	// The in-header size is valid only when the change counter agrees with
	// "version valid for" (§1.3.7); otherwise the file's length says.
	_page_count = be32(header + 28);
	if (_page_count == 0 || be32(header + 24) != be32(header + 92))
		_page_count = static_cast<std::uint32_t>(info.st_size / _page_size);

	tl::small_string wal{path};
	wal.append("-wal");
	_wal_fd = ::open(wal.c_str(), O_RDONLY | O_CLOEXEC);
	if (_wal_fd < 0) {
		if (errno != ENOENT) {
			error = std::strerror(errno);
			return false;
		}
		// No log: the main file is the whole database.
	} else if (!read_wal(error)) {
		return false;
	}
	// THE COUNT IS A CLAIM, and the header's and a commit frame's are both the
	// file's own word. The walk's guards are sized by it, so it may say no more
	// than the files can hold: the main file's whole pages plus each page the
	// log supplies (which may lie past the main file's end, for a database that
	// grew since its last checkpoint). A page reached past what really exists is
	// then the read error `page` already gives.
	const std::uint64_t held = static_cast<std::uint64_t>(_db_size) / _page_size + _wal.size();
	if (_page_count > held)
		_page_count = static_cast<std::uint32_t>(held);
	return true;
}

// §4.1-4.4. The log is a header and frames; a frame counts only if its salts
// are the header's and the running checksum holds, and only frames up to the
// last COMMIT frame (non-zero database size) are the database. A log that
// fails its header checksum is no log at all - which is what SQLite does too.
bool reader::read_wal(tl::small_string& error) {
	struct ::stat info {};
	if (::fstat(_wal_fd, &info) != 0) {
		error = std::strerror(errno);
		return false;
	}
	std::uint8_t header[32];
	if (info.st_size < 32 || !read_exact(_wal_fd, header, sizeof(header), 0))
		return true;
	const std::uint32_t magic = be32(header);
	if ((magic & 0xFFFFFFFEu) != 0x377F0682u || be32(header + 4) != 3007000u)
		return true;
	_wal_big_endian = (magic & 1u) != 0;
	if (be32(header + 8) != _page_size)
		return true;
	std::uint32_t sum[2] = {0, 0};
	checksum(sum, header, 24, _wal_big_endian);
	if (sum[0] != be32(header + 24) || sum[1] != be32(header + 28))
		return true;
	const std::uint32_t salt1 = be32(header + 16);
	const std::uint32_t salt2 = be32(header + 20);
	_wal_salts = static_cast<std::uint64_t>(salt1) << 32 | salt2;

	// The frames since the last commit, in log order: a later frame of the same
	// page lands after an earlier one, so it wins, as the map did.
	tl::vector<std::pair<std::uint32_t, std::uint64_t>> pending;
	tl::vector<std::uint8_t> frame(24 + static_cast<std::size_t>(_page_size));
	for (std::uint64_t at = 32; at + frame.size() <= static_cast<std::uint64_t>(info.st_size);
	     at += frame.size()) {
		if (!read_exact(_wal_fd, frame.data(), frame.size(), at))
			break;
		const std::uint32_t number = be32(frame.data());
		const std::uint32_t commit = be32(frame.data() + 4);
		if (number == 0 || be32(frame.data() + 8) != salt1 || be32(frame.data() + 12) != salt2)
			break;
		checksum(sum, frame.data(), 8, _wal_big_endian);
		checksum(sum, frame.data() + 24, _page_size, _wal_big_endian);
		if (sum[0] != be32(frame.data() + 16) || sum[1] != be32(frame.data() + 20))
			break;
		pending.push_back({number, at + 24});
		if (commit != 0) {
			for (const auto& [page_number, offset] : pending)
				set_wal_offset(page_number, offset);
			pending.clear();
			_page_count = commit;
		}
	}
	return true;
}

std::uint64_t reader::wal_offset(std::uint32_t number) const noexcept {
	const auto at = std::lower_bound(
		_wal.begin(), _wal.end(), number,
		[](const std::pair<std::uint32_t, std::uint64_t>& one, std::uint32_t n) { return one.first < n; });
	return at != _wal.end() && at->first == number ? at->second : 0;
}

void reader::set_wal_offset(std::uint32_t number, std::uint64_t offset) {
	const auto at = std::lower_bound(
		_wal.begin(), _wal.end(), number,
		[](const std::pair<std::uint32_t, std::uint64_t>& one, std::uint32_t n) { return one.first < n; });
	if (at != _wal.end() && at->first == number)
		at->second = offset;
	else
		_wal.insert(at, {number, offset});
}

bool reader::stable() const {
	struct ::stat info {};
	if (_db < 0 || ::fstat(_db, &info) != 0)
		return false;
	if (info.st_size != _db_size || mtime_ns(info) != _db_mtime_ns)
		return false;
	if (_wal_fd >= 0 && _wal_salts != 0) {
		std::uint8_t salts[8];
		if (!read_exact(_wal_fd, salts, sizeof(salts), 16))
			return false;
		if ((static_cast<std::uint64_t>(be32(salts)) << 32 | be32(salts + 4)) != _wal_salts)
			return false;
	}
	return true;
}

const std::uint8_t* reader::page(std::uint32_t number, tl::small_string& error) {
	if (number == 0 || number > _page_count) {
		error = "a page reference past the end of the database";
		return nullptr;
	}
	if (number >= _pages.size())
		_pages.resize(static_cast<std::size_t>(_page_count) + 1);
	if (!_pages[number].empty())
		return _pages[number].data();
	tl::vector<std::uint8_t> bytes(_page_size);
	const std::uint64_t in_log = wal_offset(number);
	const bool read = in_log != 0
	                      ? read_exact(_wal_fd, bytes.data(), bytes.size(), in_log)
	                      : read_exact(_db, bytes.data(), bytes.size(),
	                                   static_cast<std::uint64_t>(number - 1) * _page_size);
	if (!read) {
		error = "a page could not be read";
		return nullptr;
	}
	_pages[number] = std::move(bytes);
	return _pages[number].data();
}

// §1.6: a table b-tree leaf cell is the payload size, the rowid, the payload's
// local part and - when it spills - the first overflow page. The local size is
// the format's own formula, so it is computed here exactly as SQLite does.
bool reader::payload_of(const std::uint8_t* cell, const std::uint8_t* end, std::int64_t& rowid,
                        std::span<const std::uint8_t>& out, tl::small_string& error) {
	std::uint64_t size = 0;
	std::uint64_t key = 0;
	if (!varint(cell, end, size) || !varint(cell, end, key)) {
		error = "a malformed cell";
		return false;
	}
	rowid = static_cast<std::int64_t>(key);
	const std::uint64_t usable = _usable;
	const std::uint64_t most = usable - 35;
	if (size <= most) {
		if (size > static_cast<std::uint64_t>(end - cell)) {
			error = "a cell past its page";
			return false;
		}
		out = {cell, static_cast<std::size_t>(size)};
		return true;
	}
	const std::uint64_t least = (usable - 12) * 32 / 255 - 23;
	std::uint64_t local = least + (size - least) % (usable - 4);
	if (local > most)
		local = least;
	if (local + 4 > static_cast<std::uint64_t>(end - cell) || size > (std::uint64_t{1} << 31)) {
		error = "a cell past its page";
		return false;
	}
	// No payload is longer than the pages that could carry it, so what the file
	// holds bounds what is reassembled, whatever the cell claims.
	if (size - local > static_cast<std::uint64_t>(_page_count) * (usable - 4)) {
		error = "a broken overflow chain";
		return false;
	}
	_payload.clear();
	_payload.append(cell, static_cast<std::size_t>(local));
	std::uint32_t next = be32(cell + local);
	std::uint64_t remaining = size - local;
	while (remaining > 0) {
		// One page belongs to one chain. A page this scan already used, in this
		// chain or anywhere else, is a loop or a shared page; neither is a
		// database, and following it is how one cell claims 2 GiB.
		if (next == 0 || next > _page_count || _seen[next]) {
			error = "a broken overflow chain";
			return false;
		}
		_seen[next] = true;
		const std::uint8_t* overflow = page(next, error);
		if (overflow == nullptr)
			return false;
		const std::uint64_t take = remaining < usable - 4 ? remaining : usable - 4;
		_payload.append(overflow + 4, static_cast<std::size_t>(take));
		remaining -= take;
		next = be32(overflow);
	}
	out = {_payload.data(), _payload.size()};
	return true;
}

// §1.6: interior pages (0x05) are left children and a right-most pointer, leaf
// pages (0x0D) are rows. Rowid order is in-order: each cell's left child, then
// the right-most child.
bool reader::walk(std::uint32_t number, int depth, payload_fn payload, tl::small_string& error) {
	const std::uint8_t* const bytes = page(number, error);
	if (bytes == nullptr)
		return false;
	// EACH PAGE AT MOST ONCE PER SCAN. A b-tree reaches every page by exactly
	// one path, so a second arrival is a cycle or a page two parents share -
	// and either, followed, is a walk exponential in the file's size (a few
	// pages, each pointing hundreds of ways at the next). Refusing it makes the
	// walk linear in the pages the file holds. `page` has range-checked
	// `number` against the count `_seen` is sized by.
	if (depth > k_max_depth || _seen[number]) {
		error = "a b-tree that does not end";
		return false;
	}
	_seen[number] = true;
	const std::uint8_t* const end = bytes + _usable;
	const std::size_t header = number == 1 ? 100 : 0;
	const std::uint8_t type = bytes[header];
	if (type != 0x05 && type != 0x0D) {
		error = "not a table b-tree page";
		return false;
	}
	const bool interior = type == 0x05;
	const std::uint32_t cells = be16(bytes + header + 3);
	const std::size_t pointers = header + (interior ? 12 : 8);
	if (pointers + 2 * static_cast<std::size_t>(cells) > _usable) {
		error = "a cell count past its page";
		return false;
	}
	for (std::uint32_t at = 0; at < cells; ++at) {
		const std::uint32_t offset = be16(bytes + pointers + 2 * at);
		if (offset < pointers || offset >= _usable) {
			error = "a cell pointer past its page";
			return false;
		}
		const std::uint8_t* const cell = bytes + offset;
		if (interior) {
			if (offset + 4 > _usable) {
				error = "a cell past its page";
				return false;
			}
			if (!walk(be32(cell), depth + 1, payload, error))
				return false;
			if (_stop)
				return true;
			continue;
		}
		std::int64_t rowid = 0;
		std::span<const std::uint8_t> record;
		if (!payload_of(cell, end, rowid, record, error))
			return false;
		if (!payload(rowid, record)) {
			_stop = true;
			return true;
		}
	}
	if (interior)
		return walk(be32(bytes + header + 8), depth + 1, payload, error);
	return true;
}

bool reader::scan(std::string_view table, std::span<const std::string_view> columns,
                  row_fn row, tl::small_string& error) {
	if (_db < 0) {
		error = "not open";
		return false;
	}
	// §2.6: the schema table is rooted at page 1 - type, name, tbl_name,
	// rootpage, sql.
	std::uint32_t root = 0;
	tl::small_string sql;
	{
		const int wanted[] = {0, 1, 3, 4};
		const char alias[] = {0, 0, 0, 0};
		value got[4];
		bool malformed = false;
		_seen.assign(static_cast<std::size_t>(_page_count) + 1, false);
		_stop = false;
		const bool walked = walk(1, 0, [&](std::int64_t rowid, std::span<const std::uint8_t> record) {
			if (!decode(record, rowid, wanted, alias, got)) {
				malformed = true;
				return false;
			}
			if (got[0].bytes == "table" && got[1].bytes == table
			    && got[2].type == value::kind::integer) {
				root = static_cast<std::uint32_t>(got[2].integer);
				sql.assign(got[3].bytes);
				return false;
			}
			return true;
		}, error);
		if (!walked)
			return false;
		if (malformed) {
			error = "a malformed schema record";
			return false;
		}
	}
	if (root == 0) {
		error = "no table named " + tl::small_string{table};
		return false;
	}

	const tl::vector<column_def> defs = columns_of(sql);
	tl::vector<int> wanted(columns.size(), -1);
	tl::vector<char> alias_bytes(columns.size(), 0);
	for (std::size_t slot = 0; slot < columns.size(); ++slot)
		for (std::size_t at = 0; at < defs.size(); ++at)
			if (iequals(defs[at].name, columns[slot])) {
				wanted[slot] = static_cast<int>(at);
				alias_bytes[slot] = defs[at].rowid_alias ? 1 : 0;
			}
	tl::vector<value> values(columns.size());

	bool malformed = false;
	_seen.assign(static_cast<std::size_t>(_page_count) + 1, false);
	_stop = false;
	const bool walked = walk(root, 0, [&](std::int64_t rowid, std::span<const std::uint8_t> record) {
		if (!decode(record, rowid, wanted, alias_bytes, values)) {
			malformed = true;
			return false;
		}
		return row(values);
	}, error);
	if (!walked)
		return false;
	if (malformed) {
		error = "a malformed record";
		return false;
	}
	return true;
}

} // namespace lesh::ui::history::sqlite
