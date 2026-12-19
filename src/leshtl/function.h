#pragma once

// AN OWNED CALLABLE (#350 stage 6c-2): what a `std::function` that is KEPT was
// in src/ - an undo step a reload journal holds until it commits or rolls back.
// A callable that is only called and not kept is a `function_ref`.
//
// MOVE-ONLY. Every keeper in src/ moves its callables into a list and calls each
// one once; none copies one. A copyable owner would have to copy every capture,
// and a capture that is itself move-only could not go in at all.
//
// A callable of up to 48 bytes, suitably aligned and nothrow-movable, lives in
// the object; a larger one takes a `tl::alloc` block. Allocation failure is
// fatal (`std::abort`), as lesh builds without exceptions. Calling an empty
// one is undefined, as calling through a null function pointer is.
//
// Two pointers of bookkeeping: the call trampoline and one `manage` function
// that moves or destroys the callable, so a type that is never moved costs no
// more than its destructor.

#include "leshtl/heap.h"

#include <cstddef>
#include <cstdlib>
#include <new>
#include <type_traits>
#include <utility>

namespace lesh::tl {

template <typename Signature>
class function;

template <typename R, typename... Args>
class function<R(Args...)> {
	static constexpr std::size_t kInline = 48;

	template <typename F>
	static constexpr bool fits_inline = sizeof(F) <= kInline
		&& alignof(F) <= alignof(std::max_align_t)
		&& std::is_nothrow_move_constructible_v<F>;

public:
	function() noexcept = default;
	function(std::nullptr_t) noexcept {}

	template <typename F>
		requires(!std::is_same_v<std::remove_cvref_t<F>, function>
		         && std::is_invocable_r_v<R, std::decay_t<F>&, Args...>)
	function(F&& callable) {
		using T = std::decay_t<F>;  // a function name is kept as its pointer
		if constexpr (fits_inline<T>) {
			::new (static_cast<void*>(_storage)) T(std::forward<F>(callable));
			_call = [](function& self, Args... args) -> R {
				return (*std::launder(reinterpret_cast<T*>(self._storage)))(
					std::forward<Args>(args)...);
			};
			_manage = [](function& from, function* to) noexcept {
				T* const held = std::launder(reinterpret_cast<T*>(from._storage));
				if (to != nullptr)
					::new (static_cast<void*>(to->_storage)) T(std::move(*held));
				held->~T();
			};
		} else {
			void* const block = tl::alloc(sizeof(T));
			if (block == nullptr)
				std::abort();
			::new (block) T(std::forward<F>(callable));
			*reinterpret_cast<void**>(_storage) = block;
			_call = [](function& self, Args... args) -> R {
				return (*static_cast<T*>(*reinterpret_cast<void**>(self._storage)))(
					std::forward<Args>(args)...);
			};
			_manage = [](function& from, function* to) noexcept {
				void*& block = *reinterpret_cast<void**>(from._storage);
				if (to != nullptr) {
					// The block changes owner; nothing is moved.
					*reinterpret_cast<void**>(to->_storage) = block;
				} else {
					static_cast<T*>(block)->~T();
					tl::free(block);
				}
				block = nullptr;
			};
		}
	}

	function(function&& other) noexcept { take(other); }

	function& operator=(function&& other) noexcept {
		if (this != &other) {
			reset();
			take(other);
		}
		return *this;
	}

	function& operator=(std::nullptr_t) noexcept {
		reset();
		return *this;
	}

	function(const function&) = delete;
	function& operator=(const function&) = delete;

	~function() { reset(); }

	R operator()(Args... args) { return _call(*this, std::forward<Args>(args)...); }

	explicit operator bool() const noexcept { return _call != nullptr; }

private:
	void reset() noexcept {
		if (_manage != nullptr)
			_manage(*this, nullptr);
		_call = nullptr;
		_manage = nullptr;
	}

	void take(function& other) noexcept {
		if (other._manage != nullptr)
			other._manage(other, this);
		_call = other._call;
		_manage = other._manage;
		other._call = nullptr;
		other._manage = nullptr;
	}

	alignas(std::max_align_t) unsigned char _storage[kInline];
	R (*_call)(function&, Args...) = nullptr;
	void (*_manage)(function& from, function* to) noexcept = nullptr;
};

} // namespace lesh::tl
