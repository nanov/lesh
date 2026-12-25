#pragma once

// A completer in a scratch directory (#407): the real files there, a shell that is
// a few variables, no fish, and no program that runs.

#include "temp_path.h"

#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/fish_completion.h"
#include "ui/slow_paths.h"

#include <gtest/gtest.h>

#include <sys/stat.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace lesh::testing {

using strings = std::vector<std::string>;

class variables_only final : public ui::shell_knowledge {
public:
	[[nodiscard]] ui::command_kind classify(std::string_view) const override {
		return ui::command_kind::unknown;
	}
	[[nodiscard]] bool path(std::string_view& out) const override { return variable("PATH", out); }
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		const auto found = values.find(std::string{name});
		if (found == values.end())
			return false;
		out = found->second;
		return true;
	}
	[[nodiscard]] bool braceccl() const override { return classes; }
	std::map<std::string, std::string> values;
	bool classes = false;  // zsh's braceccl
};

struct project_fixture {
	temp_path scratch;
	std::string root = scratch.file("project");
	std::filesystem::path back = std::filesystem::current_path();
	variables_only shell;
	ui::provider_registry providers;
	ui::shell_completer completer{&shell};
	int owed = 0;
	int ready = 0;

	project_fixture() {
		std::filesystem::create_directories(root);
		std::filesystem::create_directories(scratch.file("home"));
		shell.values = {{"HOME", scratch.file("home")}, {"PWD", root}};
		providers.set_fish(nullptr);
		providers.on_work([](void* self) noexcept { ++static_cast<project_fixture*>(self)->owed; }, this);
		providers.on_source_done(
			[](void* self) noexcept { ++static_cast<project_fixture*>(self)->ready; }, this);
		completer.set_providers(&providers);
	}

	~project_fixture() { std::filesystem::current_path(back); }
	project_fixture(const project_fixture&) = delete;
	project_fixture& operator=(const project_fixture&) = delete;

	// A file under the project's directory, or at an absolute path.
	void put(const std::string& name, std::string_view text) const {
		const std::filesystem::path path = std::filesystem::path{root} / name;
		std::filesystem::create_directories(path.parent_path());
		std::ofstream{path, std::ios::binary | std::ios::trunc} << text;
	}
	[[nodiscard]] std::string contents_of(const std::string& name) const {
		std::ifstream in{root + "/" + name, std::ios::binary};
		return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	}
	void fifo(const std::string& name) const {
		std::filesystem::create_directories((std::filesystem::path{root} / name).parent_path());
		ASSERT_EQ(::mkfifo((root + "/" + name).c_str(), 0600), 0);
	}

	ui::completion_result ask(std::string_view line,
	                          ui::source_patience waits = ui::source_patience::none,
	                          bool automatic = false, bool open = false) {
		// The walk of files is from where the process stands, as the shell's is.
		std::filesystem::current_path(shell.values["PWD"]);
		ui::completion_result result;
		ui::completion_query query{line, line.size()};
		query.waits = waits;
		query.automatic = automatic;
		query.open = open;
		completer.complete(query, result);
		return result;
	}
	strings offered(std::string_view line) {
		strings out;
		for (const ui::candidate& one : ask(line).candidates)
			out.emplace_back(one.text);
		return out;
	}
	// `name: description`, in the list's order.
	strings told(std::string_view line) {
		const ui::completion_result result = ask(line);
		strings out;
		for (const ui::candidate& one : result.candidates)
			out.push_back(std::string{one.text} + ": "
			              + std::string{std::string_view{result.descriptions}.substr(
							  one.description_at(), one.description_length())});
		return out;
	}
};

} // namespace lesh::testing
