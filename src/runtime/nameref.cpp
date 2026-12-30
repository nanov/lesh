// bash's namerefs (#469): `declare -n r=x` makes r another name of x.
//
// WHERE ONE LIVES. A nameref is an entry of the variable table that holds the
// target's name as its text, is `assigned` false, and carries the two
// attribute bits no other unassigned variable has together. So every hit of a
// variable stays as it was, and a nameref is met only where a slow path starts:
//
//   a read   finds nothing assigned and ends in lookup_missing or read_value's
//            last lines, which ask `followed`
//   a write  goes through variable_table::find, whose one test of a word - is a
//            `$( )` layer open? - now also says whether a nameref was ever
//            declared, and set_variable, whose test of the attributes sends it
//            to write_slow
//
// The questions with an answer either way (is it readonly, an array, a hash)
// test that word too.
//
// THE NAME IS LOOKED UP AT EACH USE, as in bash: `local -n r=x; local x=1`
// makes r the local x. A target may be an element, `a[1]`, whose subscript is
// read at each use too. A nameref that reaches itself is reported and is unset.

#include "runtime/arithmetic.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "substrate/shell_name.h"

#include <string_view>

namespace lesh::runtime {

namespace {

constexpr int kDeepest = 8;  // bash's NAMEREF_MAX

// `a[1]`: the name and what stands between the brackets.
bool split_element(std::string_view target, std::string_view& name, std::string_view& subscript) {
	const size_t open = target.find('[');
	if (open == std::string_view::npos || !target.ends_with(']') || target.size() < open + 3 ||
	    !shell_name::is(target.substr(0, open)))
		return false;
	name = target.substr(0, open);
	subscript = target.substr(open + 1, target.size() - open - 2);
	return true;
}

} // namespace

std::string_view shell_state::followed(std::string_view name) const {
	const variable* v = _vars.find(name);
	if (v == nullptr || !is_nameref(*v))
		return name;
	const std::string_view first = name;
	for (int depth = 0; depth < kDeepest; ++depth) {
		const std::string_view target = v->value;
		if (!shell_name::is(target))
			return name;  // an element, or none yet: the nameref itself
		name = target;
		if (name == first)
			break;
		v = _vars.find(name);
		if (v == nullptr || !is_nameref(*v))
			return name;
	}
	report("warning: %.*s: circular name reference", static_cast<int>(first.size()), first.data());
	return first;
}

bool shell_state::reference_target(std::string_view name, std::string_view& target) const {
	if (!_vars.references())
		return false;
	const variable* const v = _vars.find(name);
	if (v == nullptr || !is_nameref(*v))
		return false;
	target = v->value;
	return true;
}

bool shell_state::resolve_reference(std::string_view name, tl::string& out) const {
	std::string_view target;
	if (!reference_target(name, target))
		return false;
	const std::string_view end = followed(name);
	if (reference_target(end, target) && target.find('[') != std::string_view::npos)
		out.assign(target);
	else
		out.assign(end);
	return true;
}

[[clang::minsize]] bool shell_state::peek_reference(std::string_view name, parameter_value& out) const {
	const bool found = lookup_reference(name, out.scalar);
	std::string_view target;
	out.is_array = reference_target(name, target) && target.ends_with("[@]");
	return found || out.is_array;
}

bool shell_state::lookup_reference(std::string_view name, std::string_view& value) const {
	const std::string_view end = followed(name);
	if (end != name)
		return lookup(end, value);
	std::string_view target, array, subscript;
	if (!reference_target(name, target) || !split_element(target, array, subscript))
		return false;
	parameter_value v;
	if (!lookup_value(array, v))
		return false;
	if (subscript == "@" || subscript == "*") {
		if (!v.is_array) {
			value = v.scalar;
			return true;
		}
		_joined_elements.clear();
		for (uint32_t i = 0; i < v.elements.count; ++i) {
			if (i != 0)
				_joined_elements.push_back(' ');
			_joined_elements.append(v.elements[i]);
		}
		value = _joined_elements;
		return v.elements.count != 0;
	}
	const tl::string key = subscript_text(subscript);
	if (v.is_hash())
		return lookup_key(array, key.view(), value);
	// Arithmetic may assign (`a[i++]`), through the shell it belongs to.
	const arithmetic_result r = evaluate(key.view(), const_cast<shell_state&>(*this));
	if (!r.ok || !lookup_value(array, v))
		return false;
	if (!v.is_array) {
		value = v.scalar;
		return r.value == 0;
	}
	const int64_t at = element_index(array, zsh_opt::subscript_index(r.value, true));
	if (!has_element(array, at))
		return false;
	const array_indices gapped = lookup_indices(array);
	value = v.elements[gapped.count != 0 ? gapped.position(at) : static_cast<uint32_t>(at)];
	return true;
}

tl::string shell_state::subscript_text(std::string_view subscript) const {
	tl::string out;
	if (subscript.find_first_of("$`'\"\\") == std::string_view::npos || _hook_runner == nullptr ||
	    !_hook_runner->expand_subscript(subscript, out))
		out.assign(subscript);
	return out;
}

shell_state::write_outcome shell_state::write_reference(variable& v, std::string_view name,
                                                        std::string_view value,
                                                        const origin* where) {
	const std::string_view end = followed(name);
	if (end != name)
		return set_variable(end, value, where, 1) ? write_outcome::written : write_outcome::refused;
	refusal_was_reported();
	if (v.value.view().empty())  // declared without a target: this is it
		return set_reference(name, value) ? write_outcome::written : write_outcome::refused;
	std::string_view array, subscript;
	if (!split_element(v.value, array, subscript))
		return write_outcome::refused;  // circular, and reported
	const tl::string target{v.value.view()};
	if (assign_reference(*this, {}, target.view(), value) == 0)
		return write_outcome::written;
	refusal_was_reported();
	return write_outcome::refused;
}

bool shell_state::set_reference(std::string_view name, std::string_view target) {
	std::string_view array, subscript;
	if (target == name && _scope_marks.empty()) {
		report("%.*s: nameref variable self references not allowed", static_cast<int>(name.size()),
		       name.data());
		return false;
	}
	if (!target.empty() && !shell_name::is(target) && !split_element(target, array, subscript)) {
		report("`%.*s': invalid variable name for name reference",
		       static_cast<int>(target.size()), target.data());
		return false;
	}
	_vars.note_reference();
	note_pid_name(target);
	variable* v = _vars.find_own(name);
	if (v == nullptr) {
		v = _vars.try_emplace(name, std::string_view{}, false).first;
	} else {
		note_write(in_environment(*v));
		if (v->array_slot != 0)
			release_array(*v);
		if (!is_nameref(*v))
			clear_attributes(*v, name);
	}
	v->value = target;
	v->assigned = false;
	v->attrs = static_cast<uint8_t>(v->attrs | kNameref);
	note_write(v->exported);
	return true;
}

void shell_state::clear_reference(std::string_view name) {
	variable* const v = _vars.find_own(name);
	if (v == nullptr || !is_nameref(*v))
		return;
	v->attrs = 0;
	v->assigned = true;
	note_write(v->exported);
}

bool shell_state::unset_reference(std::string_view name) {
	variable* const v = _vars.find_own(name);
	if (v == nullptr || !is_nameref(*v))
		return true;
	if (reference_is_readonly(name))
		return false;
	note_write(v->exported);
	erase_variable(v);
	return true;
}

bool shell_state::reference_is_readonly(std::string_view name) const {
	const variable* const v = _vars.find(name);
	return v != nullptr && is_nameref(*v) && (v->attrs & attr_lower) != 0;
}

void shell_state::mark_reference(std::string_view name, bool readonly, bool exported) {
	variable* const v = _vars.find_own(name);
	if (v == nullptr || !is_nameref(*v))
		return;
	// The nameref's own `-r` is a bit of its own: `readonly` refuses a write,
	// and one through a readonly nameref goes on to the target.
	if (readonly)
		v->attrs |= attr_lower;
	if (exported) {
		v->exported = true;
		note_write(true);
	}
}

} // namespace lesh::runtime
