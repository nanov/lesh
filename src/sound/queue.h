#pragma once

// A bounded single-producer single-consumer ring (#416): the shell's thread
// pushes, the audio callback pops. Lock-free and allocation-free on both ends:
// two indices, each written by one side only, published with release and read
// with acquire. A push into a full ring fails and the caller counts the drop;
// nothing ever waits.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace lesh::sound {

template <typename T, std::size_t Capacity>
class spsc_queue {
	static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
	              "the capacity is a power of two, so an index wraps with a mask");

public:
	// Producer side. False when full; the value is not stored.
	bool push(const T& value) noexcept {
		const std::size_t tail = _tail.load(std::memory_order_relaxed);
		if (tail - _head.load(std::memory_order_acquire) == Capacity)
			return false;
		_slots[tail & (Capacity - 1)] = value;
		_tail.store(tail + 1, std::memory_order_release);
		return true;
	}

	// Consumer side. False when empty.
	bool pop(T& out) noexcept {
		const std::size_t head = _head.load(std::memory_order_relaxed);
		if (head == _tail.load(std::memory_order_acquire))
			return false;
		out = _slots[head & (Capacity - 1)];
		_head.store(head + 1, std::memory_order_release);
		return true;
	}

	// Either side; a snapshot that may be stale by the time it is read.
	[[nodiscard]] std::size_t size() const noexcept {
		return _tail.load(std::memory_order_acquire) - _head.load(std::memory_order_acquire);
	}
	[[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

	// Only while neither side runs: the device is closed or not yet open.
	void reset() noexcept {
		_head.store(0, std::memory_order_relaxed);
		_tail.store(0, std::memory_order_relaxed);
	}

private:
	// Padded apart, so the producer's and the consumer's writes do not share a
	// cache line. Padding rather than `alignas(64)`: the engine's state is a
	// `tl::make` block, aligned only to max_align_t.
	std::atomic<std::size_t> _head{0};
	char _pad_head[64 - sizeof(std::atomic<std::size_t>)]{};
	std::atomic<std::size_t> _tail{0};
	char _pad_tail[64 - sizeof(std::atomic<std::size_t>)]{};
	T _slots[Capacity]{};
};

} // namespace lesh::sound
