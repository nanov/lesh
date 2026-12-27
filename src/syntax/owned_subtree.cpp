#include "syntax/owned_subtree.h"

#include <algorithm>
#include <limits>
#include "leshtl/vector.h"

namespace lesh::syntax {

void tree::resolve_outer() const noexcept {
	// From the outermost in, one tree at a time: an `eval` inside an `eval` in
	// the bash preset is a chain 500 long, and its end asks from the bottom of
	// the stack (#485).
	while (_outer != nullptr) {
		const tree* inner = this;
		while (inner->_outer->_outer != nullptr)
			inner = inner->_outer;
		const tree& outer = *inner->_outer;
		inner->_outer = nullptr;
		const uint32_t offset = outer.invocation_of(inner->_first_line).offset;
		inner->_first_line = outer._first_line + source_map{outer.source()}.at(offset).line - 1;
	}
}

namespace {

constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();

// Where one array lands in an arena that starts max-aligned, which `new char[]`
// guarantees and every element here needs no more than.
size_t place(size_t at, size_t count, size_t size, size_t align) noexcept {
	if (count == 0)
		return at;
	at = (at + align - 1) / align * align;
	return at + count * size;
}

// The subtree's extent: what it holds, and which tokens it spans.
struct extent {
	tree::capacities sizes;
	uint32_t first_token = kNone;
	uint32_t last_token = 0;
	tl::vector<uint32_t> here_docs;  // the source tree's records, by index
	node_index first = no_node;      // the subtree is the nodes [first, root]
};

// The parser adds a node after its children, so a subtree is usually one run of
// nodes that starts at the leftmost leaf (#417). It is when every child is in
// the run and each node but the root is one's child: a node the parser gave up
// on is nobody's.
bool measure_run(const tree& from, node_index root, extent& e) {
	node_index first = root;
	while (from[first].children_count != 0)
		first = from.child_of(from[first], 0);
	if (first > root)
		return false;
	for (node_index at = first; at <= root; ++at) {
		const node& n = from[at];
		e.sizes.children += n.children_count;
		e.first_token = std::min(e.first_token, n.first_token);
		e.last_token = std::max(e.last_token, std::max(n.first_token, n.last_token));
		if (n.kind == node_kind::here_doc)
			e.here_docs.push_back(n.aux);
		for (uint32_t i = 0; i < n.children_count; ++i)
			if (const node_index child = from.child_of(n, i); child < first || child >= at)
				return false;
	}
	e.sizes.nodes = root - first + 1;
	e.first = first;
	return e.sizes.children == e.sizes.nodes - 1;
}

extent measure(const tree& from, node_index root) {
	extent e;
	if (!measure_run(from, root, e)) {
		e = extent{};
		tl::vector<node_index> pending{root};
		while (!pending.empty()) {
			const node& n = from[pending.back()];
			pending.pop_back();
			++e.sizes.nodes;
			e.sizes.children += n.children_count;
			e.first_token = std::min(e.first_token, n.first_token);
			e.last_token = std::max(e.last_token, std::max(n.first_token, n.last_token));
			if (n.kind == node_kind::here_doc)
				e.here_docs.push_back(n.aux);
			for (uint32_t i = 0; i < n.children_count; ++i)
				pending.push_back(from.child_of(n, i));
		}
	}
	e.sizes.here_docs = static_cast<uint32_t>(e.here_docs.size());
	e.sizes.regions = static_cast<uint32_t>(from.region_count());
	e.sizes.tokens = e.first_token == kNone ? 0 : e.last_token - e.first_token + 1;
	return e;
}

// Rebases a byte offset from the source tree's virtual space into the copy's.
// Input offsets move down by where the copy starts; offsets above the input -
// alias bodies - move by the difference in input sizes, which is uniform because
// the copy registers the same regions in the same order.
struct rebase {
	uint32_t old_size = 0;
	uint32_t new_size = 0;
	uint32_t start = 0;

	[[nodiscard]] uint32_t operator()(uint32_t offset) const noexcept {
		if (offset >= old_size)
			return offset - old_size + new_size;
		return offset >= start ? offset - start : 0;
	}
};

class copier {
public:
	copier(const tree& from, tree& into, uint32_t token_base, const rebase& bytes) noexcept
		: _from(from), _into(into), _token_base(token_base), _bytes(bytes) {}

	// Post-order, as the parser itself adds nodes: a node's children are complete
	// and committed as one contiguous run before the node is.
	//
	// AN EXPLICIT STACK rather than recursion (#271 B-2): the parse bounds how
	// deeply compound commands NEST, but not how deep the tree is - `a && b && c`
	// is a left-deep chain the parser builds in a loop, so 100,000 of them is a
	// tree 100,000 nodes deep, and a copy that recursed on it ran off the stack.
	node_index copy(node_index root) {
		struct frame {
			node_index at;
			uint32_t next_child;
			size_t mark;  // where this node's copied children begin in _scratch
		};
		tl::vector<frame> stack{{root, 0, _scratch.size()}};
		for (;;) {
			frame& top = stack.back();
			const node& n = _from[top.at];
			if (top.next_child < n.children_count) {
				const node_index child = _from.child_of(n, top.next_child++);
				stack.push_back({child, 0, _scratch.size()});
				continue;
			}
			const node_index made = emit(top.at, top.mark);
			stack.pop_back();
			if (stack.empty())
				return made;
			_scratch.push_back(made);
		}
	}

	// The nodes [first, root] in the order they are in (measure_run).
	node_index copy_run(node_index first, node_index root) {
		node_index made = no_node;
		for (node_index at = first; at <= root; ++at) {
			const node& n = _from[at];
			_scratch.clear();
			for (uint32_t i = 0; i < n.children_count; ++i)
				_scratch.push_back(_from.child_of(n, i) - first);
			made = emit(at, 0);
		}
		return made;
	}

private:
	// Adds one node whose children are already copied, as _scratch[mark..].
	node_index emit(node_index at, size_t mark) {
		const node& n = _from[at];
		node out = n;
		out.first_token = n.first_token - _token_base;
		out.last_token = n.last_token - _token_base;
		out.children_start = n.children_count == 0
		                         ? 0
		                         : _into.add_children(_scratch.data() + mark, n.children_count);
		_scratch.resize(mark);
		// `aux` is a TOKEN INDEX on three kinds and a here-document record on one;
		// everywhere else it is a value (a count, an fd, a word role) and travels
		// as it is. See node_kind.
		switch (n.kind) {
			case node_kind::and_or:
				out.aux = n.aux - _token_base;
				break;
			case node_kind::function_definition:
				out.aux = ((n.aux & kFunctionNameMask) - _token_base) |
				          (n.aux & (kFunctionSeveralNames | kFunctionAnonymous | kFunctionTraced));
				break;
			case node_kind::for_loop:
				out.aux = ((n.aux & for_name_mask) - _token_base) | (n.aux & ~for_name_mask);
				break;
			case node_kind::here_doc: {
				here_doc_body body = _from.here_doc_at(n.aux);
				body.offset = _bytes(body.offset);
				out.aux = _into.add_here_doc(body);
				break;
			}
			default:
				break;
		}
		return _into.add_node(out);
	}

	const tree& _from;
	tree& _into;
	uint32_t _token_base;
	rebase _bytes;
	tl::vector<node_index> _scratch;
};

} // namespace

owned_subtree::owned_subtree(tl::string text, size_t source_length, size_t arena_bytes,
                             const syntax::tree::capacities& sizes)
	: _text(std::move(text)), _arena(arena_bytes),
	  _tree(_arena, std::string_view{_text}.substr(0, source_length), sizes) {
	_live.fetch_add(1, std::memory_order_relaxed);
}

owned_subtree::~owned_subtree() {
	_live.fetch_sub(1, std::memory_order_relaxed);
}

size_t owned_subtree::bytes() const noexcept {
	return sizeof(*this) + _text.capacity() + _arena.pool_size();
}

owned_subtree* owned_subtree::copy(const syntax::tree& from, node_index root, const source_map& lines) {
	const extent e = measure(from, root);
	const std::string_view input = from.source();
	const uint32_t old_size = static_cast<uint32_t>(input.size());

	// The input bytes the copy must hold: every token's, every here-document
	// body's, and every alias invocation site, since a diagnostic inside an alias
	// body walks out to one (tree::invocation_of).
	uint32_t low = kNone;
	uint32_t high = 0;
	const auto take = [&](uint32_t offset, uint32_t length) noexcept {
		if (offset >= old_size)
			return;
		low = std::min(low, offset);
		high = std::max(high, std::min(old_size, offset + length));
	};
	for (uint32_t i = 0; i < e.sizes.tokens; ++i) {
		const token& t = from.token_at(e.first_token + i);
		take(t.offset, t.length);
		if (t.is_error())
			take(t.error_offset, 0);
	}
	for (const uint32_t record : e.here_docs) {
		const here_doc_body& body = from.here_doc_at(record);
		take(body.offset, body.length);
	}
	for (uint32_t i = 0; i < from.region_count(); ++i)
		take(from.region_at(i).invoked_at, 0);

	// From the START of the line, so a column inside the body is the column it was
	// written at, and the line number is the one thing that has to be carried.
	uint32_t start = 0;
	uint32_t end = 0;
	if (low != kNone) {
		const size_t newline = low == 0 ? std::string_view::npos : input.rfind('\n', low - 1);
		start = newline == std::string_view::npos ? 0 : static_cast<uint32_t>(newline + 1);
		end = std::max(high, low);
	}
	// The regions of a growing source (source_feed) begin above its end. A token
	// may stand at that end, so the copy goes that far.
	const uint32_t above = from.region_count() == 0 ? old_size : from.region_at(0).base;
	if (above != old_size) [[unlikely]] {
		start = low == kNone ? old_size : start;
		end = old_size;
	}
	const uint32_t first_line = from.first_line() + (low == kNone ? 0 : lines.at(start).line - 1);

	// The text: the input slice, then each alias body, then each alias name.
	size_t text_bytes = end - start;
	for (uint32_t i = 0; i < from.region_count(); ++i)
		text_bytes += from.region_at(i).text.size() + from.region_at(i).name.size();
	tl::string text;
	text.reserve(text_bytes);
	text.append(input.substr(start, end - start));
	for (uint32_t i = 0; i < from.region_count(); ++i)
		text.append(from.region_at(i).text);
	for (uint32_t i = 0; i < from.region_count(); ++i)
		text.append(from.region_at(i).name);

	size_t arena = 0;
	arena = place(arena, e.sizes.nodes, sizeof(node), alignof(node));
	arena = place(arena, e.sizes.children, sizeof(node_index), alignof(node_index));
	arena = place(arena, e.sizes.tokens, sizeof(token), alignof(token));
	arena = place(arena, e.sizes.here_docs, sizeof(here_doc_body), alignof(here_doc_body));
	arena = place(arena, e.sizes.regions, sizeof(tree::text_region), alignof(tree::text_region));

	// Placement over `tl::alloc`: the constructor is private, and lesh has no
	// `operator new` (#350 stage 6d). `release` hands it back with `tl::destroy`.
	auto* self = ::new (tl::alloc_or_die(sizeof(owned_subtree)))
	    owned_subtree(std::move(text), end - start, arena, e.sizes);
	syntax::tree& into = self->_tree;
	const rebase bytes{above, end - start, start};

	for (uint32_t i = 0; i < e.sizes.tokens; ++i) {
		token t = from.token_at(e.first_token + i);
		t.offset = bytes(t.offset);
		if (t.is_error())
			t.error_offset = bytes(t.error_offset);
		into.add_token(t);
	}

	// The views point into the copy's own text, now that it will not move.
	const std::string_view owned{self->_text};
	size_t body_at = end - start;
	size_t name_at = body_at;
	for (uint32_t i = 0; i < from.region_count(); ++i)
		name_at += from.region_at(i).text.size();
	for (uint32_t i = 0; i < from.region_count(); ++i) {
		const tree::text_region& region = from.region_at(i);
		(void)into.add_text_region(owned.substr(body_at, region.text.size()),
		                           owned.substr(name_at, region.name.size()),
		                           bytes(region.invoked_at));
		body_at += region.text.size();
		name_at += region.name.size();
	}

	copier nodes{from, into, e.first_token == kNone ? 0 : e.first_token, bytes};
	into.set_root(e.first != no_node ? nodes.copy_run(e.first, root) : nodes.copy(root));
	into.set_first_line(first_line);
	self->_root = into.root();
	return self;
}

} // namespace lesh::syntax
