#pragma once
#include <cstddef>
#include <string_view>

// gnulib's `filevercmp`, ported WHOLE for `ls -v` (#221) - the version sort
// coreutils, `sort -V` and half the distribution tooling agree on, specified in
// filevercmp.h's own header comment and implemented as dpkg's `verrevcmp` plus
// two layers of file-name special cases. The port is faithful because the order
// is a CONTRACT: a person holds `ls -v` against what their package manager did,
// and an "almost" version sort is wrong in exactly the cases - `~`, suffixes,
// leading zeros - the algorithm exists to get right.
//
// WHAT THE ALGORITHM IS, from the outside in:
//
//   - THE PRIORITY NAMES: the empty string first, then `.`, then `..`, then
//     everything else beginning with `.`, then the rest. Dotfiles sort as a
//     block ahead of ordinary names, which no plain byte order does.
//   - THE SUFFIX CUT: a trailing run matching `(\.[A-Za-z~][A-Za-z0-9~]*)*$` -
//     `.tar.gz`, `.fc9.rpm`, `.~1~` - is held aside and the stems compared
//     first; the suffixes count only when the stems tie. That is what puts
//     `gcc-10.tar.gz` next to `gcc-10.tar.gz.~1~` instead of three screens away.
//     A cut that would leave nothing keeps its first byte: a name that IS its
//     suffix (`.bashrc`) is compared whole.
//   - THE SCAN, dpkg's: alternate non-digit runs and digit runs. A non-digit
//     run compares byte-wise through `order` below; a digit run compares
//     NUMERICALLY, leading zeros skipped first, longer-after-skip wins, and
//     the first differing digit settles equal lengths - so `a9` < `a10` and
//     `a010` == `a10` == `a0010`.
//   - `order`'s three surprises, each Debian policy: the END of a string sorts
//     before every byte except `~`; a `~` sorts before EVERYTHING, the end
//     included, which is what makes `1.0~rc1` precede `1.0`; and ASCII letters
//     sort before every other non-digit byte (`a+` after `a.b`, because `+`
//     outranks nothing).
//
// BYTE-WISE AND LOCALE-BLIND, deliberately: coreutils' `cmp_version` pairs
// `filevercmp` with `strcmp` and never `strcoll`, because a version order that
// moved with the locale would not be a version order. The one comparison `ls -v`
// makes outside this file is that same byte tie-break.
//
// VIEWS IN, NO ALLOCATION, HEADER-ONLY. The callers hand arena-backed names
// whose lengths are known, so this is gnulib's `filenvercmp` (the counted form)
// rather than the string form; the two agree on every NUL-free input, and a
// file name cannot contain a NUL. Everything is `constexpr` - the unit tests
// hold the documented example sequences against it at compile time as well as
// run time.
//
// THE CLASSIFIERS ARE OURS, NOT <cctype>'s: the C library's are locale-faced
// and take `int`, and gnulib itself refuses them for exactly this use
// (`c-ctype.h` exists because `isalpha` in a Turkish locale is not the ASCII
// question). Three one-liners keep the header free of that trap.

namespace lesh::leshnici::coreutils {

namespace filever_detail {

[[nodiscard]] constexpr bool ascii_digit(unsigned char c) noexcept {
	return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool ascii_alpha(unsigned char c) noexcept {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

[[nodiscard]] constexpr bool ascii_alnum(unsigned char c) noexcept {
	return ascii_digit(c) || ascii_alpha(c);
}

// gnulib's `file_prefixlen`: how much of `s` precedes the suffix, where the
// suffix is the longest trailing match of `(\.[A-Za-z~][A-Za-z0-9~]*)*$` that
// does not swallow a nonempty name whole. The shape is odd on purpose - the
// outer loop re-anchors `prefixlen` after every byte that BREAKS a suffix run,
// so what remains at the end is the last anchor, and the "not all of `s`" rule
// falls out of `prefixlen` being advanced before the run is tried.
[[nodiscard]] constexpr std::size_t file_prefixlen(std::string_view s) noexcept {
	const std::size_t n = s.size();
	std::size_t prefixlen = 0;
	for (std::size_t i = 0;;) {
		if (i == n)
			return prefixlen;
		++i;
		prefixlen = i;
		while (i + 1 < n && s[i] == '.' &&
		       (ascii_alpha(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '~'))
			for (i += 2;
			     i < n && (ascii_alnum(static_cast<unsigned char>(s[i])) || s[i] == '~');
			     ++i) {
			}
	}
}

// gnulib's `order`: the sort value of the byte at `pos`, with `pos == size()`
// standing for the end of the string. The magic numbers are the specification:
// end = -1 so it precedes every byte, `~` = -2 so it precedes even that, digits
// = 0 as a class (the digit RUN is compared numerically, never through here
// against a non-digit), letters as themselves, and everything else pushed past
// the top of the byte range so letters win.
[[nodiscard]] constexpr int order(std::string_view s, std::size_t pos) noexcept {
	if (pos == s.size())
		return -1;
	const unsigned char c = static_cast<unsigned char>(s[pos]);
	if (ascii_digit(c))
		return 0;
	if (ascii_alpha(c))
		return c;
	if (c == '~')
		return -2;
	return c + 256;
}

// dpkg's `verrevcmp`, the scan both passes share.
[[nodiscard]] constexpr int verrevcmp(std::string_view s1, std::string_view s2) noexcept {
	std::size_t p1 = 0;
	std::size_t p2 = 0;
	while (p1 < s1.size() || p2 < s2.size()) {
		int first_diff = 0;
		while ((p1 < s1.size() && !ascii_digit(static_cast<unsigned char>(s1[p1]))) ||
		       (p2 < s2.size() && !ascii_digit(static_cast<unsigned char>(s2[p2])))) {
			const int c1 = order(s1, p1);
			const int c2 = order(s2, p2);
			if (c1 != c2)
				return c1 - c2;
			++p1;
			++p2;
		}
		while (p1 < s1.size() && s1[p1] == '0')
			++p1;
		while (p2 < s2.size() && s2[p2] == '0')
			++p2;
		while (p1 < s1.size() && p2 < s2.size() &&
		       ascii_digit(static_cast<unsigned char>(s1[p1])) &&
		       ascii_digit(static_cast<unsigned char>(s2[p2]))) {
			if (first_diff == 0)
				first_diff = s1[p1] - s2[p2];
			++p1;
			++p2;
		}
		if (p1 < s1.size() && ascii_digit(static_cast<unsigned char>(s1[p1])))
			return 1;
		if (p2 < s2.size() && ascii_digit(static_cast<unsigned char>(s2[p2])))
			return -1;
		if (first_diff != 0)
			return first_diff;
	}
	return 0;
}

} // namespace filever_detail

// Negative, zero or positive as `a` sorts before, with or after `b` in version
// order. The layering is gnulib's `filenvercmp` line for line: priority names,
// then the stems with suffixes cut, then - only on a tie the cut itself caused -
// the whole names.
[[nodiscard]] constexpr int filevercmp(std::string_view a, std::string_view b) noexcept {
	using namespace filever_detail;

	if (a.empty())
		return -static_cast<int>(!b.empty());
	if (b.empty())
		return 1;

	if (a.front() == '.') {
		if (b.front() != '.')
			return -1;
		const bool adot = a.size() == 1;
		const bool bdot = b.size() == 1;
		if (adot)
			return -static_cast<int>(!bdot);
		if (bdot)
			return 1;
		const bool adotdot = a[1] == '.' && a.size() == 2;
		const bool bdotdot = b[1] == '.' && b.size() == 2;
		if (adotdot)
			return -static_cast<int>(!bdotdot);
		if (bdotdot)
			return 1;
	} else if (b.front() == '.') {
		return 1;
	}

	const std::size_t aprefixlen = file_prefixlen(a);
	const std::size_t bprefixlen = file_prefixlen(b);

	// When neither name had a suffix to cut, a second pass would repeat the
	// first - gnulib's `one_pass_only`, kept because the second `verrevcmp` is
	// the expensive half of the common case.
	const bool one_pass_only = aprefixlen == a.size() && bprefixlen == b.size();

	const int result = verrevcmp(a.substr(0, aprefixlen), b.substr(0, bprefixlen));
	return result != 0 || one_pass_only ? result : verrevcmp(a, b);
}

} // namespace lesh::leshnici::coreutils
