// Docker's containers and images over its socket (#407). Docker here is a socket of
// the test's own: no real one is ever asked.

#include "project_fixture.h"

#include "ui/docker_names.h"
#include "ui/rex/wire.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>

namespace {

using namespace lesh::ui;
using lesh::testing::strings;
using std::chrono::seconds;

docker_names::clock::time_point g_now{};

constexpr std::string_view kContainers = R"json([
 {"Id":"1","Names":["/web/db","/db"],"Image":"postgres:16","State":"running","Status":"Up 3 hours"},
 {"Id":"2","Names":["/web"],"Image":"nginx","State":"running","Status":"Up 2 minutes (healthy)"},
 {"Id":"3","Names":["/old"],"Image":"sha256:12","State":"exited","Status":"Exited (0) 2 days ago"},
 {"Id":"4","Names":["/ice"],"Image":"x","State":"paused","Status":"Up 1 hour (Paused)"},
 {"Id":"5","Names":["/-rf","/a/b"],"Image":"x","State":"running","Status":"x"},
 {"Id":"6","Names":["/bad\u001b[2J"],"Image":"x","State":"running","Status":"x"},
 {"Id":"7","Names":null,"State":"running"}])json";
constexpr std::string_view kImages = R"json([
 {"RepoTags":["nginx:latest","nginx:1.29"],"Size":192345678},
 {"RepoTags":["<none>:<none>"],"Size":5}, {"RepoTags":null}, {"RepoTags":[],"Size":1},
 {"RepoTags":["tiny:1"],"Size":7340}])json";

class UiDocker : public ::testing::Test, public lesh::testing::project_fixture {
public:
	std::string socket = scratch.file("d.sock");
	int listening = -1;
	int watched = -1;
	void (*readable)(void*) = nullptr;
	void* reader = nullptr;
	std::string requests;

	UiDocker() {
		g_now = {};
		shell.values["DOCKER_HOST"] = "unix://" + socket;
		providers.docker().set_clock([] { return g_now; });
		providers.docker().set_watch(
			[](void* self, int fd, void (*hook)(void*), void* userdata) {
				UiDocker& me = *static_cast<UiDocker*>(self);
				me.watched = fd;
				me.readable = hook;
				me.reader = userdata;
				return true;
			},
			this);
	}
	~UiDocker() override {
		if (listening >= 0)
			::close(listening);
	}
	void listen_at(const std::string& path) {
		struct sockaddr_un address {};
		ASSERT_LT(path.size(), sizeof address.sun_path);
		address.sun_family = AF_UNIX;
		std::memcpy(address.sun_path, path.data(), path.size());
		listening = ::socket(AF_UNIX, SOCK_STREAM, 0);
		ASSERT_EQ(::bind(listening, reinterpret_cast<const struct sockaddr*>(&address), sizeof address), 0);
		ASSERT_EQ(::listen(listening, 4), 0);
	}
	// One question answered, as Docker does or with `raw`.
	void answer(std::string_view raw = {}) {
		const int with = ::accept(listening, nullptr, nullptr);
		ASSERT_GE(with, 0);
		char got[512];
		const ssize_t n = ::read(with, got, sizeof got);
		const std::string asked{got, n > 0 ? static_cast<std::size_t>(n) : 0};
		requests += asked.substr(0, asked.find("\r\n")) + "\n";
		const std::string body =
			!raw.empty() ? std::string{raw}
						 : "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n"
							   + std::string{asked.find("/images/") != std::string::npos ? kImages : kContainers};
		// In two pieces, as it may come.
		const std::size_t half = body.size() / 2;
		ASSERT_EQ(::write(with, body.data(), half), static_cast<ssize_t>(half));
		const int fd = watched;
		readable(reader);
		EXPECT_EQ(watched, fd) << "it goes on";
		ASSERT_EQ(::write(with, body.data() + half, body.size() - half),
		          static_cast<ssize_t>(body.size() - half));
		::close(with);
		while (watched == fd && fd >= 0)
			readable(reader);
	}
	// A Tab, what it owes, and the Tab again.
	strings settled(std::string_view line) {
		if (ask(line, source_patience::may_wait).waiting) {
			while (providers.read_step() || watched >= 0)
				if (watched >= 0)
					answer();
		}
		const completion_result result = ask(line, source_patience::waited);
		strings out;
		for (const candidate& one : result.candidates)
			out.push_back(std::string{one.text} + ": "
			              + std::string{std::string_view{result.descriptions}.substr(
							  one.description_at(), one.description_length())});
		return out;
	}
	strings names(std::string_view line) {
		strings out;
		for (const std::string& one : settled(line))
			out.push_back(one.substr(0, one.find(": ")));
		return out;
	}
};

} // namespace

TEST_F(UiDocker, TheContainersACommandTakes) {
	listen_at(socket);
	EXPECT_EQ(settled("docker stop "),
	          (strings{"db: postgres:16, Up 3 hours", "web: nginx, Up 2 minutes (healthy)"}));
	EXPECT_EQ(requests, "GET /containers/json?all=1 HTTP/1.0\n");
	EXPECT_EQ(names("docker rm "), (strings{"db", "ice", "old", "web"}));
	EXPECT_EQ(names("docker container rm -f web o"), (strings{"old"}));
	EXPECT_EQ(names("docker start "), (strings{"old"}));
	EXPECT_EQ(names("docker unpause "), (strings{"ice"}));
	EXPECT_EQ(names("docker logs -f --tail 5 w"), (strings{"web"}));
	EXPECT_EQ(names("docker exec -it -u root "), (strings{"db", "web"}));
	EXPECT_EQ(names("docker --log-level debug stop -t 5 web "), (strings{"db"}));
	EXPECT_EQ(names("sudo docker stop w"), (strings{"web"}));
	EXPECT_EQ(requests, "GET /containers/json?all=1 HTTP/1.0\n") << "asked once";
	// Where no container stands, others may answer.
	put("wide", "");
	for (const char* line : {"docker exec web w", "docker stop -t w", "docker compose w", "docker w",
	                         "docker -H tcp://x stop w", "docker --context=x stop w", "docker cp w"})
		EXPECT_EQ(names(line), (strings{"wide"})) << line;
}

TEST_F(UiDocker, TheImages) {
	listen_at(socket);
	EXPECT_EQ(settled("docker run -it --rm -p 80:80 -v \"$PWD\":/x --name y -e A=b "),
	          (strings{"nginx:1.29: 192 MB", "nginx:latest: 192 MB", "tiny:1: 7.3 kB"}));
	EXPECT_EQ(names("docker rmi tiny:1 "), (strings{"nginx:1.29", "nginx:latest"}));
	EXPECT_EQ(names("docker image rm t"), (strings{"tiny:1"}));
	EXPECT_EQ(names("docker run -d t"), (strings{"tiny:1"}));
	EXPECT_EQ(requests, "GET /images/json HTTP/1.0\n");
	EXPECT_EQ(names("docker inspect "),
	          (strings{"db", "ice", "nginx:1.29", "nginx:latest", "old", "tiny:1", "web"}));
	EXPECT_EQ(names("docker run --name t"), strings{});
	EXPECT_EQ(names("docker run tiny:1 x"), strings{});
}

TEST_F(UiDocker, ANewListAfterACommandAndAfterAWhile) {
	listen_at(socket);
	EXPECT_EQ(names("docker stop ").size(), 2u);
	g_now += seconds{1};
	EXPECT_FALSE(ask("docker stop ", source_patience::may_wait).waiting);
	g_now += seconds{1};
	EXPECT_FALSE(ask("docker stop w", source_patience::may_wait, false, true).waiting)
		<< "a list that is open stays what it is";
	EXPECT_EQ(names("docker stop ").size(), 2u);
	EXPECT_EQ(std::count(requests.begin(), requests.end(), '\n'), 2);
	providers.command_boundary();
	EXPECT_EQ(names("docker stop ").size(), 2u);
	EXPECT_EQ(std::count(requests.begin(), requests.end(), '\n'), 3);
}

TEST_F(UiDocker, WithoutASocketNothing) {
	put("file", "");
	EXPECT_EQ(names("docker stop "), (strings{"file"}));
	EXPECT_EQ(watched, -1);
	EXPECT_GT(ready, 0) << "nobody waits for it";
	EXPECT_FALSE(ask("docker stop ", source_patience::may_wait).waiting);
	for (const char* host : {"tcp://127.0.0.1:2375", "ssh://box", "unix://", "unix://d.sock"}) {
		shell.values["DOCKER_HOST"] = host;
		providers.command_boundary();
		EXPECT_EQ(names("docker stop "), (strings{"file"})) << host;
	}
	// A file that is no socket.
	put(socket, "");
	shell.values["DOCKER_HOST"] = "unix://" + socket;
	providers.command_boundary();
	EXPECT_EQ(names("docker stop "), (strings{"file"}));
}

TEST_F(UiDocker, OneThatSaysNothingIsLeftAlone) {
	listen_at(socket);
	EXPECT_TRUE(ask("docker stop ", source_patience::may_wait).waiting);
	EXPECT_TRUE(providers.read_step());
	EXPECT_GE(watched, 0);
	EXPECT_TRUE(ask("docker stop ", source_patience::waited).candidates.empty());
	EXPECT_TRUE(ask("docker stop ", source_patience::may_wait).waiting);
	g_now += seconds{1};
	EXPECT_FALSE(ask("docker stop ", source_patience::may_wait).waiting);
	EXPECT_EQ(watched, -1);
	g_now += seconds{29};
	EXPECT_FALSE(ask("docker images x", source_patience::may_wait).waiting);
	EXPECT_FALSE(ask("docker rmi ", source_patience::may_wait).waiting);
	::close(listening);
	::unlink(socket.c_str());
	listen_at(socket);
	g_now += seconds{2};
	EXPECT_EQ(names("docker stop ").size(), 2u);
}

TEST_F(UiDocker, AnAnswerThatIsNoList) {
	listen_at(socket);
	for (const std::string_view raw :
	     {"HTTP/1.0 500 Oops\r\n\r\n[]", "nonsense", "HTTP/1.0 200 OK\r\n\r\n{\"message\":\"no\"}",
	      "HTTP/1.0 200 OK\r\n\r\n[{\"Names\":[\"/a\"", "HTTP/1.0 200 OK\r\n\r\n[[],1,\"x\",{}]"}) {
		providers.command_boundary();
		EXPECT_TRUE(ask("docker stop ", source_patience::may_wait).waiting) << raw;
		EXPECT_TRUE(providers.read_step());
		answer(raw);
		EXPECT_TRUE(ask("docker stop ", source_patience::waited).candidates.empty()) << raw;
		EXPECT_EQ(watched, -1);
	}
	// A command that begins meanwhile ends the question.
	providers.command_boundary();
	(void)ask("docker stop ", source_patience::may_wait);
	EXPECT_TRUE(providers.read_step());
	EXPECT_GE(watched, 0);
	providers.command_boundary();
	EXPECT_EQ(watched, -1);
}

TEST_F(UiDocker, TheDockerOfTheContextInUse) {
	listen_at(socket);
	shell.values.erase("DOCKER_HOST");
	const std::string home = scratch.file("home");
	put(home + "/.docker/config.json", R"({"auths":{"x":{"auth":"secret"}},"currentContext":"mine"})");
	put(home + "/.docker/contexts/meta/ab12/meta.json",
	    R"({"Name":"other","Endpoints":{"docker":{"Host":"unix:///nowhere"}}})");
	put(home + "/.docker/contexts/meta/cd34/meta.json",
	    R"({"Name":"mine","Metadata":{},"Endpoints":{"docker":{"Host":"unix://)" + socket + R"("}}})");
	EXPECT_EQ(names("docker stop ").size(), 2u);
	shell.values["DOCKER_CONTEXT"] = "other";
	providers.command_boundary();
	EXPECT_EQ(names("docker stop "), strings{});
	shell.values["DOCKER_CONTEXT"] = "gone";
	providers.command_boundary();
	EXPECT_EQ(names("docker stop "), strings{});
	EXPECT_EQ(std::count(requests.begin(), requests.end(), '\n'), 1);
}

TEST(UiRexWire, ElementsOneAfterTheOther) {
	std::string got;
	std::string_view value;
	std::size_t at = 0;
	while (rex::json_next_element(R"( [ 1 , "a,]" , {"b":[2]}, [] ] )", at, value))
		got += std::string{value} + ";";
	EXPECT_EQ(got, "1;\"a,]\";{\"b\":[2]};[];");
	for (const std::string_view none : {"", "[]", "[ ]", "{}", "null", "[", "[,", "[\"a"}) {
		at = 0;
		EXPECT_FALSE(rex::json_next_element(none, at, value)) << none;
	}
}
