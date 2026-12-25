// Where an installed zsh keeps its functions (#488), against folders made here:
// one machine has one of the layouts at most.

#include "runtime/zsh_function_folders.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using lesh::runtime::find_installed_function;
using lesh::runtime::is_zsh_function_folder;

class ZshFunctionFolders : public ::testing::Test {
protected:
	void SetUp() override {
		char name[] = "/tmp/lesh-zsh-home-XXXXXX";
		ASSERT_NE(::mkdtemp(name), nullptr);
		root = name;
	}
	void TearDown() override { fs::remove_all(root); }

	void put(const std::string& path) const {
		fs::create_directories(fs::path{root + "/" + path}.parent_path());
		std::ofstream{root + "/" + path} << "print here\n";
	}
	// The file found below the root, and the folders it adds.
	std::string find(std::string_view name) {
		const std::string homes[] = {root + "/none", root + "/one", root + "/two"};
		const std::string_view views[] = {homes[0], homes[1], homes[2]};
		folders.clear();
		const lesh::tl::string file = find_installed_function(views, name, folders);
		return file.empty() ? std::string{} : std::string{file.view().substr(root.size() + 1)};
	}
	std::string added() const {
		std::string out;
		for (const lesh::tl::string& one : folders)
			out.append(one.view().substr(root.size() + 1)).push_back(' ');
		return out;
	}

	std::string root;
	lesh::tl::vector<lesh::tl::string> folders;
};

TEST_F(ZshFunctionFolders, AFlatFolderOfAVersionTheNewestFirst) {
	put("one/5.9/functions/vcs_info");
	put("one/5.10/functions/vcs_info");
	put("one/5.8.1/functions/old");
	put("one/site-functions/mine");
	EXPECT_EQ(find("vcs_info"), "one/5.10/functions/vcs_info");
	EXPECT_EQ(added(), "one/5.10/functions ");
	EXPECT_EQ(find("old"), "one/5.8.1/functions/old");
	EXPECT_EQ(find("mine"), "");
	EXPECT_EQ(find("nosuch"), "");
	EXPECT_EQ(find("../functions/old"), "");
}

TEST_F(ZshFunctionFolders, DebianAndArchKeepThemInFoldersBySubject) {
	put("one/functions/VCS_Info/vcs_info");
	put("one/functions/VCS_Info/Backends/VCS_INFO_detect_git");
	put("one/functions/Misc/zmv");
	put("two/functions/zmv");
	EXPECT_EQ(find("vcs_info"), "one/functions/VCS_Info/vcs_info");
	EXPECT_EQ(added(), "one/functions/Misc one/functions/VCS_Info one/functions/VCS_Info/Backends ");
	EXPECT_EQ(find("zmv"), "one/functions/Misc/zmv");
}

TEST_F(ZshFunctionFolders, WhatIsOne) {
	EXPECT_TRUE(is_zsh_function_folder("/usr/share/zsh/5.9/functions"));
	EXPECT_TRUE(is_zsh_function_folder("/usr/share/zsh/functions/"));
	EXPECT_TRUE(is_zsh_function_folder("/usr/share/zsh/functions/Zle"));
	EXPECT_TRUE(is_zsh_function_folder("/opt/x/share/zsh/5.9/functions/VCS_Info/Backends"));
	EXPECT_FALSE(is_zsh_function_folder("/usr/share/zsh/site-functions"));
	EXPECT_FALSE(is_zsh_function_folder("/usr/share/zsh/functions-of-mine"));
	EXPECT_FALSE(is_zsh_function_folder("/home/me/functions"));
}

} // namespace
