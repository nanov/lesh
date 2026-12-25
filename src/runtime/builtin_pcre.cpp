// zsh/pcre (#347): pcre_compile, pcre_study, pcre_match, `[[ x -pcre-match y ]]`
// and `=~` under rematchpcre. The library is the system's, opened by the first
// of them: lesh is not linked with it.

#include "leshtl/decimal.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"

#include <cstring>
#include <dlfcn.h>
#include <span>

namespace lesh::runtime {

namespace {

// pcre.h's, version 8.
constexpr int kCaseless = 0x1, kMultiline = 0x2, kDotAll = 0x4, kExtended = 0x8, kAnchored = 0x10,
              kUtf8 = 0x800;
constexpr int kNoMatch = -1;
constexpr int kInfoCaptureCount = 2;

struct pcre_library {
	void* (*compile)(const char*, int, const char**, int*, const unsigned char*) = nullptr;
	int (*exec)(const void*, const void*, const char*, int, int, int, int*, int) = nullptr;
	int (*info)(const void*, const void*, int, void*) = nullptr;
	void (**release)(void*) = nullptr;
	bool tried = false;
	void* compiled = nullptr;  // pcre_compile's

	// The last pattern of a condition: a loop asks with one.
	void* condition = nullptr;
	tl::string condition_text;
	int condition_flags = 0;

	bool open() {
		if (!std::exchange(tried, true)) {
			void* library = nullptr;
			for (const char* name : {"/usr/lib/libpcre.0.dylib", "libpcre.so.3", "libpcre.so.1"})
				if (library == nullptr)
					library = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL);
			if (library != nullptr) {
				const auto bind = [library](auto& to, const char* name) {
					to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(::dlsym(library, name));
				};
				bind(compile, "pcre_compile");
				bind(exec, "pcre_exec");
				bind(info, "pcre_fullinfo");
				bind(release, "pcre_free");
			}
		}
		return compile != nullptr && exec != nullptr && info != nullptr && release != nullptr;
	}
	void drop(void*& code) const {
		if (code != nullptr)
			(*release)(code);
		code = nullptr;
	}
};
constinit pcre_library* g_pcre = nullptr;

pcre_library* library() {
	if (g_pcre == nullptr)
		g_pcre = tl::make<pcre_library>();
	return g_pcre->open() ? g_pcre : nullptr;
}

int64_t characters(std::string_view text) noexcept {
	int64_t n = 0;
	for (const char c : text)
		n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
	return n;
}

struct match_request {
	std::string_view whole{"MATCH"};
	std::string_view array{"match"};
	size_t offset = 0;
	bool condition = false;  // the positions as well, and bash's array
	bool offsets = false;    // -b: $ZPCRE_OP
};

// 0 matched and told, 1 not.
int match(shell_state& state, const pcre_library& pcre, const void* code, std::string_view text,
          const match_request& ask) {
	if (ask.offset > text.size())
		return 1;
	int groups = 0;
	(void)pcre.info(code, nullptr, kInfoCaptureCount, &groups);
	tl::vector<int> at;
	at.resize(static_cast<size_t>(groups + 1) * 3);
	const int found = pcre.exec(code, nullptr, text.data(), static_cast<int>(text.size()),
	                            static_cast<int>(ask.offset), 0, at.data(), static_cast<int>(at.size()));
	if (found == kNoMatch)
		return 1;
	if (found <= 0) {
		report_zsh(ask.condition ? "" : "pcre_match", "error in pcre_exec [%d]", found);
		return 1;
	}
	const auto count = static_cast<size_t>(found);
	tl::vector<std::string_view> parts;
	for (size_t i = 0; i < count; ++i)
		parts.push_back(at[2 * i] < 0 ? std::string_view{}
		                              : text.substr(static_cast<size_t>(at[2 * i]),
		                                            static_cast<size_t>(at[2 * i + 1] - at[2 * i])));
	if (ask.offsets) {
		char pair[48];
		const int n = std::snprintf(pair, sizeof pair, "%d %d", at[0], at[1]);
		(void)state.set("ZPCRE_OP", {pair, static_cast<size_t>(n)});
	}
	if (ask.condition && state.opts().on(zsh_opt::opt::bashrematch)) {
		(void)state.set_array("BASH_REMATCH", std::span<const std::string_view>{parts.data(), count});
		return 0;
	}
	(void)state.set(ask.whole, parts[0]);
	const int64_t base = state.opts().on(zsh_opt::opt::ksharrays) ? 0 : 1;
	const auto before = [&](int end) {
		return end < 0 ? 0 : characters(text.substr(0, static_cast<size_t>(end)));
	};
	if (ask.condition) {
		state.assign_integer("MBEGIN", before(at[0]) + base);
		state.assign_integer("MEND", before(at[1]) - 1 + base);
	}
	if (count == 1)
		return 0;
	(void)state.set_array(ask.array, std::span<const std::string_view>{parts.data() + 1, count - 1});
	if (!ask.condition)
		return 0;
	for (const int end : {0, 1}) {
		tl::vector<tl::small_string> numbers;
		for (size_t i = 1; i < count; ++i) {
			char digits[24];
			const int n = std::snprintf(digits, sizeof digits, "%lld",
			                            static_cast<long long>(before(at[2 * i + static_cast<size_t>(end)]) - end + base));
			numbers.emplace_back(std::string_view{digits, static_cast<size_t>(n)});
		}
		tl::vector<std::string_view> words;
		for (const auto& number : numbers)
			words.push_back(number.view());
		(void)state.set_array(end == 0 ? "mbegin" : "mend",
		                      std::span<const std::string_view>{words.data(), words.size()});
	}
	return 0;
}

void* compile(const shell_state& state, const pcre_library& pcre, std::string_view pattern,
              int flags, const char*& error) {
	static constexpr auto multibyte = static_cast<size_t>(zsh_opt::row("multibyte"));
	if (state.zsh_option_on(multibyte))
		flags |= kUtf8;
	int where = 0;
	const tl::string text{pattern};
	return pcre.compile(text.c_str(), flags, &error, &where, nullptr);
}

} // namespace

bool has_pcre() { return library() != nullptr; }

int match_pcre_condition(shell_state& state, std::string_view text, std::string_view pattern) {
	pcre_library* const pcre = library();
	if (pcre == nullptr) {
		report_zsh({}, "failed to load module `zsh/pcre'");
		return 2;
	}
	const int flags = (state.opts().on(zsh_opt::opt::casematch) ? 0 : kCaseless) |
	                  (state.zsh_option_on(static_cast<size_t>(zsh_opt::row("multibyte"))) ? kUtf8 : 0);
	if (pcre->condition == nullptr || pcre->condition_flags != flags ||
	    pcre->condition_text.view() != pattern) {
		pcre->drop(pcre->condition);
		const char* error = nullptr;
		pcre->condition = compile(state, *pcre, pattern, flags, error);
		if (pcre->condition == nullptr) {
			report_zsh({}, "failed to compile regexp /%.*s/: %s", static_cast<int>(pattern.size()),
			           pattern.data(), error);
			return state.opts().on(zsh_opt::opt::rematcherrorstatus) ? 2 : 1;
		}
		pcre->condition_text.assign(pattern);
		pcre->condition_flags = flags;
	}
	match_request ask;
	ask.condition = true;
	return match(state, *pcre, pcre->condition, text, ask);
}

// `pcre_compile [-aimxs] pattern`, `pcre_study` and
// `pcre_match [-b] [-v name] [-a array] [-n offset] text`.
builtin_result builtin_pcre(shell_state& state, char** argv) {
	const std::string_view who{argv[0]};
	const bool compiles = who == "pcre_compile";
	const bool matches = who == "pcre_match";
	pcre_library* const pcre = library();
	if (pcre == nullptr) {
		report_zsh(who, "the system has no pcre library");
		return {1};
	}
	int flags = 0;
	match_request ask;
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			constexpr std::string_view kLetters{"aimxs"};
			constexpr int kFlags[] = {kAnchored, kCaseless, kMultiline, kExtended, kDotAll};
			if (compiles && kLetters.find(*c) != std::string_view::npos) {
				flags |= kFlags[kLetters.find(*c)];
			} else if (matches && *c == 'b') {
				ask.offsets = true;
			} else if (matches && (*c == 'v' || *c == 'a' || *c == 'n')) {
				const char letter = *c;
				const char* const value = c[1] != '\0' ? c + 1 : *++at;
				if (value == nullptr) {
					report_zsh(who, "argument expected: -%c", letter);
					return {1};
				}
				if (letter == 'n') {
					const numeric_result n = parse_integer(value, numeric_site::module_number);
					if (n.status != numeric_parse::ok || n.value < 0) {
						report_zsh(who, "integer expected: %s", value);
						return {1};
					}
					ask.offset = static_cast<size_t>(n.value);
				} else {
					(letter == 'v' ? ask.whole : ask.array) = value;
				}
				break;
			} else {
				report_zsh(who, "bad option: -%c", *c);
				return {1};
			}
		}
	}
	const size_t wanted = compiles || matches ? 1 : 0;
	if (*at == nullptr && wanted == 1) {
		report_zsh(who, "not enough arguments");
		return {1};
	}
	if (*at != nullptr && at[wanted] != nullptr) {
		report_zsh(who, "too many arguments");
		return {1};
	}
	if (compiles) {
		pcre->drop(pcre->compiled);
		const char* error = nullptr;
		pcre->compiled = compile(state, *pcre, *at, flags, error);
		if (pcre->compiled == nullptr)
			report_zsh(who, "error in regex: %s", error);
		return {pcre->compiled == nullptr ? 1 : 0};
	}
	if (pcre->compiled == nullptr) {
		report_zsh(who, matches ? "no pattern has been compiled"
		                        : "no pattern has been compiled for study");
		return {1};
	}
	return {matches ? match(state, *pcre, pcre->compiled, state.argument(*at), ask) : 0};
}

} // namespace lesh::runtime
