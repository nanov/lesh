#pragma once

// THE CONTEXTS OF KUBERNETES AND THEIR NAMESPACES (#407), for `kubectl --context`, `-n`
// and `config use-context`, for helm and the others that take them, and for kubectx and
// kubens.
//
// FROM THE KUBECONFIG AND NOWHERE ELSE: the files of `--kubeconfig` or `$KUBECONFIG`, or
// `~/.kube/config`. No cluster is asked, so the namespaces are those that a context has.
//
// THE FILE HOLDS KEYS AND TOKENS. Its text is overwritten once the names are taken from
// its `contexts`; nothing else in it is looked at.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/background_names.h"

#include <cstdint>

namespace lesh::ui {

class kube_names final : public background_names {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override;

private:
	struct row {
		tl::small_string name;
		tl::small_string about;
	};
	static constexpr std::size_t k_most_text = std::size_t{4} << 20;

	bool prepare(const provider_request& request) override;
	bool read(bool begins) override;
	void forget() noexcept override;
	void take(std::string_view text);
	void add(std::string_view name, std::string_view cluster, std::string_view space);

	tl::small_string _wanted;  // the files, one a line
	std::string_view _left;    // of `_wanted`, still to be read
	tl::small_string _files;   // `prepare`'s, kept for their capacity
	tl::small_string _path;
	slow_paths* _slow = nullptr;
	tl::small_string _current;
	tl::vector<row> _contexts;
	tl::vector<row> _spaces;
};

} // namespace lesh::ui
