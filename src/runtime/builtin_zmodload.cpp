// zsh's `zmodload` (#347), over the table in runtime/zsh_modules.h.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_modules.h"
#include "runtime/zsh_tables.h"
#include "substrate/char_utils.h"

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {

const module_state& shell_state::modules() const noexcept {
	return _zsh_tables != nullptr ? _zsh_tables->modules : kFirstModuleState;
}

// The line editor is there from the start of an interactive shell.
bool shell_state::module_loaded(std::size_t m) const noexcept {
	return modules().is_loaded(m) || (_interactive && kZshModules[m].name == "zsh/zle");
}

std::uint64_t shell_state::module_on(std::size_t m) const noexcept {
	return modules().is_loaded(m) || !module_loaded(m) ? modules().on[m] : all_features(m);
}

bool shell_state::module_has(char kind, std::string_view name) const noexcept {
	const module_state& now = modules();
	for (std::size_t m = 0; m < kZshModuleCount; ++m) {
		const auto& features = kZshModules[m].features;
		for (std::size_t f = 0; f < features.size(); ++f)
			if (features[f].kind == kind && features[f].name == name)
				return (now.live(m) >> f & 1u) != 0;
	}
	return true;
}

void shell_state::note_module_used(char kind, std::string_view name) {
	for (std::size_t m = 0; m < kZshModuleCount; ++m) {
		const auto& features = kZshModules[m].features;
		for (std::size_t f = 0; f < features.size(); ++f) {
			if (features[f].kind != kind || features[f].name != name)
				continue;
			const std::uint64_t bit = std::uint64_t{1} << f;
			if (!modules().is_loaded(m) || (modules().on[m] & bit) == 0) {
				module_state& to = writable_zsh_tables().modules;
				to.loaded |= std::uint32_t{1} << m;
				to.on[m] |= bit;
			}
			return;
		}
	}
}

// --- what the modules' builtins share ---------------------------------------------

namespace {

builtin_result refused(std::string_view name) {
	shell_state::report_readonly({}, name);
	return {1};
}

bool is_plain_name(std::string_view name) noexcept {
	bool ok = !name.empty() &&
	          string_utils::is_valid_var_name_first_char(static_cast<unsigned char>(name[0]));
	for (const char c : name)
		ok = ok && string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c));
	return ok;
}

bool is_positional(std::string_view name) noexcept {
	return !name.empty() && name.find_first_not_of("0123456789") == std::string_view::npos;
}

// Where the `[` of `name[subscript]` is, or npos.
std::size_t subscript_start(std::string_view name) noexcept {
	const std::size_t at = name.ends_with(']') ? name.find('[') : std::string_view::npos;
	return at != std::string_view::npos && at + 2 < name.size() && is_plain_name(name.substr(0, at))
	           ? at : std::string_view::npos;
}

bool named_well(std::string_view name, std::string_view who = {}) {
	if (is_plain_name(name))
		return true;
	report_zsh(who, "not an identifier: %.*s", static_cast<int>(name.size()), name.data());
	return false;
}

} // namespace

bool is_parameter_place(std::string_view name) noexcept {
	return is_positional(name) || is_plain_name(name.substr(0, subscript_start(name)));
}

bool names_parameter(std::string_view who, const char* name) {
	if (name == nullptr)
		return true;
	const std::string_view all{name};
	return is_parameter_place(all) || named_well(all, who);
}

namespace {

constexpr builtin_result kAborts{1, control_flow::exit_shell, 1, failure_kind::aborts};

// `base[subscript]` gets `values`: a hash's key, an element, or with a comma or
// a `list` the elements the subscript spans, as `base[subscript]=...` writes it.
builtin_result give_element(shell_state& state, std::string_view base, std::string_view subscript,
                            std::span<const std::string_view> values, bool list, int status) {
	const tl::string text = state.subscript_text(subscript);
	const auto refuse = [&] {
		shell_state::report_readonly({}, base);
		return kAborts;
	};
	if (state.is_hash(base)) {
		if (list) {
			report_zsh({}, "%.*s: attempt to set slice of associative array",
			           static_cast<int>(base.size()), base.data());
			return kAborts;
		}
		return state.set_key(base, text.view(), values[0]) ? builtin_result{status} : refuse();
	}
	if (text.view() == "@" || text.view() == "*")
		return (list ? state.set_array(base, values) : state.set(base, values[0]))
		           ? builtin_result{status} : refuse();
	// A comma outside brackets makes it a range.
	std::size_t comma = 0;
	for (int depth = 0; comma < text.size() && (depth != 0 || text[comma] != ','); ++comma)
		depth += (text[comma] == '(' || text[comma] == '[') - (text[comma] == ')' || text[comma] == ']');
	const bool range = comma != text.size();
	const bool ksh = state.opts().on(zsh_opt::opt::ksharrays);
	std::int64_t side[2] = {};
	for (int i = 0; i <= static_cast<int>(range); ++i) {
		const arithmetic_result r =
			evaluate(i == 0 ? text.view().substr(0, comma) : text.view().substr(comma + 1), state);
		if (!r.ok) {
			report_zsh({}, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
			return kAborts;
		}
		side[i] = zsh_opt::subscript_index(r.value, ksh);
	}
	if (range && side[0] == 0 && side[1] != 0 && !ksh)
		side[0] = 1;
	const bool ok = list || range
	                    ? state.splice(base, side[0], range ? side[1] : side[0], values)
	                    : state.set_element(base, side[0], values[0]);
	return ok ? builtin_result{status} : refuse();
}

} // namespace

builtin_result give_scalar(shell_state& state, std::string_view name, std::string_view value,
                           int status) {
	const std::size_t bracket = subscript_start(name);
	if (bracket != std::string_view::npos)
		return give_element(state, name.substr(0, bracket),
		                    name.substr(bracket + 1, name.size() - bracket - 2), {&value, 1}, false,
		                    status);
	if (is_positional(name))
		return {state.assign_positional(name, value, false) ? status : 1};
	if (!named_well(name))
		return kAborts;
	return state.set(name, value) ? builtin_result{status} : refused(name);
}

builtin_result give_array(shell_state& state, std::string_view name,
                          std::span<const std::string_view> values, int status) {
	const std::size_t bracket = subscript_start(name);
	if (bracket != std::string_view::npos)
		return give_element(state, name.substr(0, bracket),
		                    name.substr(bracket + 1, name.size() - bracket - 2), values, true,
		                    status);
	if (!named_well(name))
		return kAborts;
	return state.set_array(name, values) ? builtin_result{status} : refused(name);
}

builtin_result give_array(shell_state& state, std::string_view name,
                          std::span<const tl::small_string> values, int status) {
	tl::vector<std::string_view> views;
	views.reserve(values.size());
	for (const tl::small_string& value : values)
		views.push_back(value.view());
	return give_array(state, name, std::span<const std::string_view>{views.data(), views.size()},
	                  status);
}

builtin_result give_hash(shell_state& state, std::string_view name,
                         std::span<const tl::small_string> pairs, int status) {
	if (!named_well(name))
		return kAborts;
	if (!state.unset(name) || !state.make_hash(name))
		return refused(name);
	for (std::size_t i = 0; i + 1 < pairs.size(); i += 2)
		if (!state.set_key(name, pairs[i].view(), pairs[i + 1].view()))
			return refused(name);
	return {status};
}

namespace {

constexpr std::string_view kWho{"zmodload"};
constexpr std::string_view kKinds{"bcpf"};
constexpr std::string_view kKindNames[] = {"builtin", "condition", "parameter", "math function"};

#define LESH_VIEW(v) static_cast<int>((v).size()), (v).data()

struct zmodload_options {
	bool autoload = false, dependencies = false, exists = false, features = false;
	bool quiet_repeat = false, as_commands = false, list = false, match = false;
	bool silent = false, unload = false;
	char kind = 0;
	std::string_view array{};
	[[nodiscard]] char kind_or_builtin() const noexcept { return kind != 0 ? kind : 'b'; }
};

// `b:name`, `+b:name`, `-b:name`: the sign, '\0' for none, and the feature.
struct wanted_feature {
	char sign = '\0';
	std::string_view text;
	explicit wanted_feature(std::string_view word) noexcept : text(word) {
		if (!word.empty() && (word[0] == '+' || word[0] == '-')) {
			sign = word[0];
			text.remove_prefix(1);
		}
	}
	[[nodiscard]] bool is(const module_feature& f, bool pattern) const noexcept {
		if (pattern) {
			char full[64];
			const std::size_t n = std::min(std::string_view{f.name}.size(), sizeof full - 2);
			full[0] = f.kind;
			full[1] = ':';
			std::copy_n(f.name, n, full + 2);
			return pattern_match(text, {full, n + 2});
		}
		return text.size() == std::string_view{f.name}.size() + 2 && text[0] == f.kind && text[1] == ':' &&
		       text.substr(2) == f.name;
	}
};

[[nodiscard]] std::uint64_t features_named(std::size_t m, const wanted_feature& want,
                                           bool pattern) noexcept {
	std::uint64_t found = 0;
	const auto& features = kZshModules[m].features;
	for (std::size_t f = 0; f < features.size(); ++f)
		if (want.is(features[f], pattern))
			found |= std::uint64_t{1} << f;
	return found;
}

class zmodload {
public:
	zmodload(shell_state& state, const zmodload_options& o) noexcept
		: _state(state), _o(o), _out(state.captured_output()) {}

	int run(char** at) {
		if (_o.features)
			return _o.autoload ? autoload_features(at) : features(at);
		if (_o.dependencies)
			return 0;  // no module of lesh's needs another
		if (_o.autoload)
			return autoload(at);
		if (_o.kind != 0)
			return forget_autoloads(at);
		if (_o.unload)
			return unload(at);
		if (*at == nullptr)
			return list();
		int status = 0;
		if (_o.exists) {
			for (; *at != nullptr; ++at) {
				const std::size_t m = find_zsh_module(*at);
				if (m == kNoZshModule || !_state.module_loaded(m))
					status = 1;
			}
			return status;
		}
		for (; *at != nullptr; ++at) {
			const std::size_t m = find(*at);
			status = std::max(status, m == kNoZshModule ? 1 : turn(m, all_features(m)));
		}
		return status;
	}

private:
	[[nodiscard]] const module_state& now() const noexcept { return _state.modules(); }
	[[nodiscard]] module_state& change() { return _state.writable_zsh_tables().modules; }

	std::size_t find(std::string_view name) const {
		std::size_t m = find_zsh_module(name);
		if (name == "zsh/pcre" && !has_pcre())
			m = kNoZshModule;
		if (m == kNoZshModule && !_o.silent)
			report_zsh({}, "failed to load module `%.*s': lesh does not have it", LESH_VIEW(name));
		return m;
	}

	[[nodiscard]] bool taken(std::string_view name) const {
		parameter_value held;
		return _state.peek_value(name, held);
	}

	void put_feature(const module_feature& f) {
		_out.put(f.kind);
		_out.put(':');
		_out.put(f.name);
	}

	int list() {
		for (std::size_t m = 0; m < kZshModuleCount; ++m) {
			if (!_state.module_loaded(m))
				continue;
			if (_o.as_commands)
				_out.put("zmodload ");
			_out.put(kZshModules[m].name);
			_out.put('\n');
		}
		return 0;
	}

	// Loads `m`, or finds it loaded, with exactly `on` of its features. A
	// parameter whose name is taken stays off, as zsh leaves it.
	int turn(std::size_t m, std::uint64_t on) {
		const zsh_module& module = kZshModules[m];
		int status = 0;
		for (std::size_t f = 0; f < module.features.size(); ++f) {
			const std::uint64_t bit = std::uint64_t{1} << f;
			const module_feature& feature = module.features[f];
			if (feature.kind != 'p' || (on & bit) == 0 || (now().live(m) & bit) != 0 ||
			    !taken(feature.name))
				continue;
			report_zsh({}, "Can't add module parameter `%.*s': %s", LESH_VIEW(std::string_view{feature.name}),
			           _state.binding_level(feature.name) != 0 ? "local parameter exists"
			                                                   : "parameter already exists");
			report_zsh(module.name, "error when adding parameter `%.*s'", LESH_VIEW(std::string_view{feature.name}));
			on &= ~bit;
			status = 2;
		}
		if (_state.module_loaded(m) && _state.module_on(m) == on)
			return status;
		module_state& to = change();
		to.loaded |= std::uint32_t{1} << m;
		to.on[m] = on;
		show_parameters(m, on);
		_state.note_modules_changed();
		return status;
	}

	void show_parameters(std::size_t m, std::uint64_t on) {
		const zsh_module& module = kZshModules[m];
		for (std::size_t f = 0; !module.autoloads && f < module.features.size(); ++f)
			if (const module_feature& feature = module.features[f]; feature.kind == 'p')
				_state.show_module_parameter(feature.name, feature.number, (on >> f & 1u) != 0);
	}

	int unload(char** at) {
		if (*at == nullptr)
			return nothing_to_unload();
		int status = 0;
		for (; *at != nullptr; ++at) {
			const std::size_t m = find_zsh_module(*at);
			// Unloading zsh/zutil forgets the styles, which do not wait for a
			// `zmodload` of it.
			if (m == find_zsh_module("zsh/zutil") && _state.zsh_tables_or_null() != nullptr &&
			    !_state.zsh_tables_or_null()->styles.empty())
				_state.writable_zsh_tables().styles.clear();
			if (m == kNoZshModule || !_state.module_loaded(m)) {
				// One that is there without being loaded has nothing to say.
				if (!_o.quiet_repeat && (m == kNoZshModule || !kZshModules[m].autoloads)) {
					report_zsh(kWho, "no such module %s", *at);
					status = 1;
				}
				continue;
			}
			module_state& to = change();
			to.loaded &= ~(std::uint32_t{1} << m);
			to.on[m] = 0;
			show_parameters(m, 0);
			_state.note_modules_changed();
		}
		return status;
	}

	// --- -F ---------------------------------------------------------------------

	int no_such_feature(std::string_view who, std::string_view module, std::string_view text,
	                    bool pattern) const {
		report_zsh(who, "module `%.*s' has no %s: `%.*s'", LESH_VIEW(module),
		           pattern ? "feature matching" : "such feature", LESH_VIEW(text));
		return 1;
	}

	int features(char** at) {
		if (*at == nullptr) {
			if (_o.as_commands && !_o.match) {
				for (std::size_t m = 0; m < kZshModuleCount; ++m)
					if (_state.module_loaded(m) && !kZshModules[m].features.empty())
						(void)list_features(m, at);
				return 0;
			}
			report_zsh(kWho, "-F requires a module name");
			return 1;
		}
		const std::string_view name{*at++};
		if (_o.exists)
			return features_exist(name, at);
		if (_o.list || _o.as_commands || !_o.array.empty()) {
			const std::size_t m = find_zsh_module(name);
			if (m == kNoZshModule || !_state.module_loaded(m)) {
				report_zsh(kWho, "module `%.*s' is not yet loaded", LESH_VIEW(name));
				return 1;
			}
			return list_features(m, at);
		}
		const std::size_t m = find(name);
		if (m == kNoZshModule)
			return 1;
		std::uint64_t on = _state.module_on(m);
		for (; *at != nullptr; ++at) {
			const wanted_feature want{*at};
			const std::uint64_t found = features_named(m, want, _o.match);
			if (found == 0)
				return no_such_feature({}, name, want.text, _o.match);
			on = want.sign == '-' ? on & ~found : on | found;
		}
		return turn(m, on);
	}

	int features_exist(std::string_view name, char** at) {
		const std::size_t m = find_zsh_module(name);
		if (m == kNoZshModule || !_state.module_loaded(m))
			return 1;
		for (; *at != nullptr; ++at) {
			const wanted_feature want{*at};
			const std::uint64_t found = features_named(m, want, _o.match);
			if (found == 0 || (want.sign == '+' && (_state.module_on(m) & found) != found) ||
			    (want.sign == '-' && (_state.module_on(m) & found) != 0))
				return 1;
		}
		return 0;
	}

	// -l signs every feature, -L alone names those that are on.
	int list_features(std::size_t m, char** names) {
		const zsh_module& module = kZshModules[m];
		if (module.features.empty()) {
			report_zsh(kWho, "module `%.*s' does not support features", LESH_VIEW(module.name));
			return 1;
		}
		std::uint64_t chosen = *names == nullptr ? all_features(m) : 0;
		for (char** at = names; *at != nullptr; ++at) {
			const wanted_feature want{*at};
			const std::uint64_t found = features_named(m, want, _o.match);
			if (found == 0)
				return no_such_feature({}, module.name, want.text, _o.match);
			chosen |= found;
		}
		if (_o.as_commands) {
			_out.put("zmodload -F ");
			_out.put(module.name);
		}
		tl::vector<tl::small_string> into;
		for (std::size_t f = 0; f < module.features.size(); ++f) {
			const bool on = (_state.module_on(m) >> f & 1u) != 0;
			if ((chosen >> f & 1u) == 0 || (!on && !_o.list))
				continue;
			const module_feature& feature = module.features[f];
			if (!_o.array.empty()) {
				tl::small_string one;
				if (_o.list)
					one.push_back(on ? '+' : '-');
				one.push_back(feature.kind);
				one.push_back(':');
				one.append(feature.name);
				into.push_back(std::move(one));
				continue;
			}
			if (_o.as_commands)
				_out.put(' ');
			if (_o.list)
				_out.put(on ? '+' : '-');
			put_feature(feature);
			if (!_o.as_commands)
				_out.put('\n');
		}
		if (_o.as_commands)
			_out.put('\n');
		if (_o.array.empty())
			return 0;
		tl::vector<std::string_view> views;
		for (const tl::small_string& one : into)
			views.push_back(one.view());
		if (_state.set_array(_o.array, {views.data(), views.size()}))
			return 0;
		shell_state::report_readonly({}, _o.array);
		return 1;
	}

	// --- -a, and -u with a kind ----------------------------------------------------

	[[nodiscard]] tl::vector<module_autoload>& others() {
		return _state.writable_zsh_tables().autoloads;
	}

	int add_autoload(std::string_view module, char kind, std::string_view name) {
		if (const std::size_t m = find_zsh_module(module); m != kNoZshModule) {
			for (std::size_t f = 0; f < kZshModules[m].features.size(); ++f)
				if (const module_feature& have = kZshModules[m].features[f];
				    have.kind == kind && have.name == name) {
					if ((now().autoloads[m] >> f & 1u) == 0) {
						change().autoloads[m] |= std::uint64_t{1} << f;
						_state.note_modules_changed();
					}
					return 0;
				}
			const char text[] = {kind, ':', '\0'};
			report_zsh(kWho, "module `%.*s' has no such feature: `%s%.*s'", LESH_VIEW(module), text,
			           LESH_VIEW(name));
			return 1;
		}
		auto& rows = others();
		tl::erase_if(rows, [&](const module_autoload& old) {
			return old.kind == kind && old.name.view() == name;
		});
		rows.push_back({kind, tl::small_string{name}, tl::small_string{module}});
		return 0;
	}

	int drop_autoload(char kind, std::string_view name) {
		for (std::size_t m = 0; m < kZshModuleCount; ++m)
			for (std::size_t f = 0; f < kZshModules[m].features.size(); ++f)
				if (const module_feature& have = kZshModules[m].features[f];
				    have.kind == kind && have.name == name && (now().autoloads[m] >> f & 1u) != 0) {
					change().autoloads[m] &= ~(std::uint64_t{1} << f);
					_state.note_modules_changed();
					return 0;
				}
		if (_state.zsh_tables_or_null() != nullptr) {
			auto& rows = others();
			const std::size_t before = rows.size();
			tl::erase_if(rows, [&](const module_autoload& old) {
				return old.kind == kind && old.name.view() == name;
			});
			if (rows.size() != before)
				return 0;
		}
		if (_o.quiet_repeat)
			return 0;
		report_zsh(kWho, "%.*s: no such %.*s", LESH_VIEW(name),
		           LESH_VIEW(kKindNames[kKinds.find(kind)]));
		return 1;
	}

	int autoload(char** at) {
		const char kind = _o.kind_or_builtin();
		if (*at == nullptr) {
			list_autoloads(kind);
			return 0;
		}
		const std::string_view module{*at};
		if (at[1] != nullptr)
			++at;
		int status = 0;
		for (; *at != nullptr; ++at) {
			const std::string_view name{*at};
			if (name.find('/') != std::string_view::npos) {
				report_zsh(kWho, "%.*s: `/' is illegal in a %.*s", LESH_VIEW(name),
				           LESH_VIEW(kKindNames[kKinds.find(kind)]));
				status = 1;
				continue;
			}
			status |= add_autoload(module, kind, name);
		}
		return status;
	}

	int nothing_to_unload() const {
		report_zsh(kWho, "what do you want to unload?");
		return 1;
	}

	int forget_autoloads(char** at) {
		if (*at == nullptr)
			return nothing_to_unload();
		int status = 0;
		for (; *at != nullptr; ++at)
			status |= drop_autoload(_o.kind, *at);
		return status;
	}

	void list_autoloads(char kind) {
		struct row {
			std::string_view name;
			std::string_view module;
		};
		tl::vector<row> rows;
		for (std::size_t m = 0; m < kZshModuleCount; ++m)
			for (std::size_t f = 0; f < kZshModules[m].features.size(); ++f)
				if (const module_feature& have = kZshModules[m].features[f];
				    have.kind == kind && (now().autoloads[m] >> f & 1u) != 0)
					rows.push_back({have.name, kZshModules[m].name});
		if (const zsh_tables* const tables = _state.zsh_tables_or_null())
			for (const module_autoload& one : tables->autoloads)
				if (one.kind == kind)
					rows.push_back({one.name.view(), one.module.view()});
		std::sort(rows.begin(), rows.end(),
		          [](const row& a, const row& b) { return a.name < b.name; });
		for (const row& one : rows) {
			if (_o.as_commands) {
				_out.put("zmodload -a");
				_out.put(kind);
				_out.put(' ');
				_out.put(one.module);
				if (one.name != one.module) {
					_out.put(' ');
					_out.put(one.name);
				}
			} else {
				_out.put(one.name);
				_out.put(" (");
				_out.put(one.module);
				_out.put(')');
			}
			_out.put('\n');
		}
	}

	// `-aF module b:name ...`, and with -l or -L the module's autoloads.
	int autoload_features(char** at) {
		if (*at == nullptr) {
			report_zsh(kWho, "-F requires a module name");
			return 1;
		}
		const std::string_view module{*at++};
		if (_o.list || _o.as_commands) {
			const std::size_t m = find_zsh_module(module);
			if (m == kNoZshModule || now().autoloads[m] == 0)
				return 1;
			if (_o.as_commands) {
				_out.put("zmodload -aF ");
				_out.put(module);
			}
			for (std::size_t f = 0; f < kZshModules[m].features.size(); ++f) {
				if ((now().autoloads[m] >> f & 1u) == 0)
					continue;
				if (_o.as_commands)
					_out.put(' ');
				put_feature(kZshModules[m].features[f]);
				if (!_o.as_commands)
					_out.put('\n');
			}
			if (_o.as_commands)
				_out.put('\n');
			return 0;
		}
		int status = 0;
		for (; *at != nullptr; ++at) {
			const wanted_feature want{*at};
			if (want.text.size() < 3 || want.text[1] != ':' ||
			    kKinds.find(want.text[0]) == std::string_view::npos) {
				report_zsh(kWho, "bad autoload feature: `%.*s'", LESH_VIEW(want.text));
				status = 1;
				continue;
			}
			status |= want.sign == '-' ? drop_autoload(want.text[0], want.text.substr(2))
			                           : add_autoload(module, want.text[0], want.text.substr(2));
		}
		return status;
	}

	shell_state& _state;
	const zmodload_options& _o;
	output_sink _out;
};

} // namespace

builtin_result builtin_zmodload(shell_state& state, char** argv) {
	zmodload_options o;
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::string_view{*at} == "--") {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			switch (*c) {
				case 'a': o.autoload = true; break;
				case 'b': case 'c': case 'p': case 'f':
					o.kind = *c;
					break;
				case 'd': o.dependencies = true; break;
				case 'e': o.exists = true; break;
				case 'F': o.features = true; break;
				case 'i': o.quiet_repeat = true; break;
				case 'l': o.list = true; break;
				case 'L': o.as_commands = true; break;
				case 'm': o.match = true; break;
				case 's': o.silent = true; break;
				case 'u': o.unload = true; break;
				case 'P':
					if (c[1] != '\0') {
						o.array = c + 1;
					} else if (at[1] != nullptr) {
						o.array = *++at;
					} else {
						report_zsh(kWho, "argument expected: -P");
						return {1};
					}
					c = "P";
					break;
				default: report_zsh(kWho, "bad option: -%c", *c); return {1};
			}
		}
	}
	const char* why = nullptr;
	if (o.features && (o.kind != 0 || o.unload))
		why = "-b, -c, -f, -p and -u cannot be combined with -F";
	else if (o.kind != 0 && !o.autoload && !o.unload)
		why = "-b, -c, -f, and -p must be combined with -a or -u";
	else if (!o.features && !o.array.empty())
		why = "-P is only allowed with -F";
	else if (!o.features && o.list)
		why = "-l is only allowed with -F";
	if (why != nullptr) {
		report_zsh(kWho, "%s", why);
		return {1};
	}
	return {zmodload{state, o}.run(at)};
}

} // namespace lesh::runtime
