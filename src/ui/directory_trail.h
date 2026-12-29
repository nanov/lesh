#pragma once

// WHERE THE SHELL HAS BEEN, for `lesh.plugins{ "dirhistory" }` (#539): a list to go back
// in and one to go forward in, 30 long each, as oh-my-zsh's plugin keeps them. A move
// that is no step of the keys' forgets what was ahead.
//
// The session makes one when the name is turned on, and tells it of a move at the prompt
// behind the line, so `cd a; cd b` is one.

#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

namespace lesh::ui {

class directory_trail {
public:
	enum class step : std::uint8_t { none, back, forward };
	static constexpr std::size_t most = 30;

	// Where the step goes, taken off its list: a directory that is gone is not tried
	// again. Empty when there is none.
	[[nodiscard]] tl::string take(step way) {
		tl::vector<tl::string>& list = way == step::back ? _past : _future;
		if (list.empty())
			return {};
		tl::string to = std::move(list.back());
		list.pop_back();
		_way = way;
		return to;
	}
	// The step's `cd` is over, whether it moved or not.
	void settle() noexcept { _way = step::none; }

	void moved_from(std::string_view old) {
		if (_way == step::none)
			_future.clear();
		tl::vector<tl::string>& list = _way == step::back ? _future : _past;
		if (list.size() == most)
			list.erase(list.begin());
		list.emplace_back(old);
	}

	[[nodiscard]] bool has(step way) const noexcept {
		return !(way == step::back ? _past : _future).empty();
	}

private:
	tl::vector<tl::string> _past;
	tl::vector<tl::string> _future;
	step _way = step::none;
};

} // namespace lesh::ui
