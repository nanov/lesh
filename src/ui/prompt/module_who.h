#pragma once

// `user` and `host` (#515): who, and on which machine. `{user::ssh}` and
// `{host::ssh}` show in a session over ssh only. See `module.h` for the vocabulary
// and `modules.h` for the table these sit in.
//
// NOBODY IS ASKED. The user is $USER, or $LOGNAME: the system's own list of users
// may be a server's. The host is `gethostname`, read once for a prompt that shows
// it, up to the first dot. A session over ssh is one where sshd has set
// $SSH_CONNECTION, $SSH_CLIENT or $SSH_TTY.

#include "ui/prompt/module.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui::prompt {

struct who_params {
	enum class when : std::uint8_t { always, ssh };
	when shown = when::always;
};

template <bool Host>
class module_who final : public typed_module<who_params> {
public:
	[[nodiscard]] constexpr std::string_view name() const noexcept override {
		return Host ? "host" : "user";
	}
	[[nodiscard]] constexpr std::uint8_t needs() const noexcept override {
		return Host ? need_host : 0;
	}

protected:
	constexpr bool parse(std::string_view type, who_params& out, parse_error& err) const override {
		if (type.empty())
			return true;
		if (type == "ssh") {
			out.shown = who_params::when::ssh;
			return true;
		}
		err.at = 0;
		err.length = type.size();
		err.what = ": expected 'ssh' or nothing, not";
		return false;
	}

	constexpr int render(const state& facts, const who_params& params, sink& out) const override {
		const auto set = [&facts](std::string_view name, std::string_view& value) {
			return facts.getvar != nullptr && facts.getvar(facts.getvar_ctx, name, value)
			       && !value.empty();
		};
		std::string_view value;
		if (params.shown == who_params::when::ssh && !set("SSH_CONNECTION", value)
		    && !set("SSH_CLIENT", value) && !set("SSH_TTY", value))
			return code(element_status::omitted);
		value = facts.host;
		if (!Host && !set("USER", value) && !set("LOGNAME", value))
			value = {};
		if (value.empty())
			return code(element_status::omitted);
		out.append(value);
		return code(element_status::ready);
	}
};

// One object each, for the whole process - see `modules.h`.
inline constexpr module_who<false> kModuleUser{};
inline constexpr module_who<true> kModuleHost{};

} // namespace lesh::ui::prompt
