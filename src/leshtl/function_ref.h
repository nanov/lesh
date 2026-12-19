#pragma once

// A BORROWED CALLABLE (#350 stage 5): what a `const std::function<...>&`
// parameter was in src/ - a callback the callee calls and does not keep.
//
// Two words, an object pointer and a trampoline; no allocation, no copy of the
// callable, no `bad_function_call`. A call is one indirect call, where
// `std::function` costs one through its own vtable and, for a lambda that did
// not fit its buffer, a heap block at the call site.
//
// THE CALLABLE IS BORROWED. A `function_ref` built from a temporary is good
// until the end of the full expression that made it - exactly long enough for a
// parameter, and a dangling pointer if it is STORED. A member that keeps one
// (the history store's test-only vacuum hook) documents that its caller keeps
// the callable alive.
//
// Nullable, because `std::function` was: default or `nullptr` is empty, and
// `explicit operator bool` says which. Calling an empty one is undefined, as
// calling through a null function pointer is.

#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace lesh::tl {

template <typename Signature>
class function_ref;

template <typename R, typename... Args>
class function_ref<R(Args...)> {
public:
	function_ref() noexcept = default;
	function_ref(std::nullptr_t) noexcept {}

	// A plain function: kept as itself, not as a pointer to a pointer.
	function_ref(R (*fn)(Args...)) noexcept {
		if (fn == nullptr)
			return;
		_fn = fn;
		_call = [](const function_ref& self, Args... args) -> R {
			return self._fn(std::forward<Args>(args)...);
		};
	}

	template <typename F>
		requires(!std::is_same_v<std::remove_cvref_t<F>, function_ref>
		         && !std::is_convertible_v<F, R (*)(Args...)>
		         && std::is_invocable_r_v<R, F&, Args...>)
	function_ref(F&& callable) noexcept
		: _object(const_cast<void*>(static_cast<const void*>(std::addressof(callable)))) {
		_call = [](const function_ref& self, Args... args) -> R {
			return (*static_cast<std::remove_reference_t<F>*>(self._object))(
				std::forward<Args>(args)...);
		};
	}

	// A captureless lambda converts to a function pointer; take that road.
	template <typename F>
		requires(!std::is_same_v<std::remove_cvref_t<F>, function_ref>
		         && std::is_convertible_v<F, R (*)(Args...)>
		         && !std::is_pointer_v<std::remove_cvref_t<F>>)
	function_ref(F&& callable) noexcept
		: function_ref(static_cast<R (*)(Args...)>(callable)) {}

	R operator()(Args... args) const { return _call(*this, std::forward<Args>(args)...); }

	explicit operator bool() const noexcept { return _call != nullptr; }

private:
	// One or the other, never both: which one `_call` reads is fixed when the
	// trampoline is chosen.
	union {
		void* _object = nullptr;
		R (*_fn)(Args...);
	};
	R (*_call)(const function_ref&, Args...) = nullptr;
};

} // namespace lesh::tl
