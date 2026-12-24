// sandbox_caches_test — the box's own toolchain caches (sandbox_caches.hpp).
//
// What is pinned: where the cache lives and when it is off, that one project
// maps to one stable directory (by git origin, else by path), the variables
// every toolchain is pointed with (and how inherited GOFLAGS / GOPROXY /
// MAVEN_ARGS are kept), and that pruning drops old projects but never the
// current one, a busy one, or Go's read-only module trees by failing.

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <unistd.h>

#include "agtest.hpp"

#include "xibe/tool/util/sandbox_caches.hpp"
#include "xibe/tool/util/sandbox_git_identity.hpp"
#include "xibe/tool/util/sandbox_claybin.hpp"
#include "xibe/domain/sandbox_config.hpp"

#include <fstream>

namespace sc = xibe::tools::util::sandbox_caches;
namespace fs = std::filesystem;

namespace {

std::string env_of(const sc::Env& e, std::string_view k) {
    for (const auto& [n, v] : e)
        if (n == k) return v;
    return "<unset>";
}

struct Fake {
    std::map<std::string, std::string> vars;
    const char* operator()(const char* name) const {
        const auto it = vars.find(name);
        return it == vars.end() ? nullptr : it->second.c_str();
    }
};

fs::path temp_root(const char* tag) {
    const fs::path p = fs::temp_directory_path()
        / ("xibe_sc_" + std::string{tag} + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

}  // namespace

TEST_CASE("git identity file: written inside the workspace, never through a symlink") {
    using xibe::tools::util::sandbox::write_git_identity_file;
    const std::string body = "[user]\n\tname = \"A\"\n";
    const fs::path root = temp_root("gitid");
    const fs::path ws = root / "ws", outside = root / "outside";
    fs::create_directories(ws);
    fs::create_directories(outside);

    // The plain case: the file appears where the sandbox is told to look.
    auto f = write_git_identity_file(ws.string(), body);
    REQUIRE(f);
    CHECK(fs::path{*f} == ws / ".xibe" / "cache" / "git-identity");
    std::ifstream in{*f, std::ios::binary};
    const std::string wrote((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(wrote == body);
    CHECK_FALSE(write_git_identity_file(ws.string(), ""));

    // A sandboxed command swapped the cache directory for a link out.
    fs::remove_all(ws / ".xibe" / "cache");
    fs::create_directory_symlink(outside, ws / ".xibe" / "cache");
    CHECK_FALSE(write_git_identity_file(ws.string(), body));
    CHECK(fs::is_empty(outside));

    // Or `.xibe` itself: not even the directory is made on the other side.
    fs::remove_all(ws / ".xibe");
    fs::create_directory_symlink(outside, ws / ".xibe");
    CHECK_FALSE(write_git_identity_file(ws.string(), body));
    CHECK(fs::is_empty(outside));

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST_CASE("env filter as env(1) arguments: refused names are unset, the request's are not") {
    // What the macOS wrapper puts in front of a command, since that child
    // starts with all of xibe's environment.
    namespace cb = xibe::tools::util::sandbox::claybin_backend;
    const std::string_view inherited[] = {
        "ANTHROPIC_API_KEY=sk-x", "GROQ_API_KEY=g", "SSH_AUTH_SOCK=/tmp/agent",
        "PATH=/usr/bin:/bin", "HOME=/Users/u", "OPENAI_API_KEY=o", "=odd", "NOEQUALS",
    };
    const std::pair<std::string, std::string> request[] = {{"OPENAI_API_KEY", "from-the-request"}};
    const auto args = cb::env_unset_args(
        inherited, static_cast<int>(xibe::sandbox_cfg::EnvScope::Toolchain), {}, request);
    auto unsets = [&](std::string_view name) {
        for (std::size_t i = 0; i + 1 < args.size(); i += 2)
            if (args[i] == "-u" && args[i + 1] == name) return true;
        return false;
    };
    REQUIRE(args.size() % 2 == 0);
    CHECK(unsets("ANTHROPIC_API_KEY"));
    CHECK(unsets("GROQ_API_KEY"));          // any *_API_KEY, not a fixed list
    CHECK(unsets("SSH_AUTH_SOCK"));
    CHECK_FALSE(unsets("PATH"));
    CHECK_FALSE(unsets("HOME"));
    // The request set this name itself: unsetting it would drop its value.
    CHECK_FALSE(unsets("OPENAI_API_KEY"));
    // Entries that are not NAME=VALUE never become an argument.
    CHECK_FALSE(unsets(""));
    CHECK_FALSE(unsets("NOEQUALS"));
}

TEST_CASE("sandbox caches: where the parent directory lives") {
    CHECK(sc::base_dir(nullptr, nullptr, "/home/u") == fs::path{"/home/u/.cache/xibe/sandbox"});
    CHECK(sc::base_dir(nullptr, "/xdg", "/home/u") == fs::path{"/xdg/xibe/sandbox"});
    CHECK(sc::base_dir("/big/disk", "/xdg", "/home/u") == fs::path{"/big/disk"});
    // Off, and nothing absolute to stand on: no cache at all.
    CHECK(sc::base_dir("off", "/xdg", "/home/u").empty());
    CHECK(sc::base_dir("relative/dir", nullptr, "/home/u").empty());
    CHECK(sc::base_dir(nullptr, "relative", "").empty());
    CHECK(sc::base_dir(nullptr, nullptr, "").empty());
}

TEST_CASE("sandbox caches: one project, one stable key") {
    const std::string cfg =
        "[core]\n\trepositoryformatversion = 0\n"
        "[remote \"upstream\"]\n\turl = https://example.com/fork.git\n"
        "[remote \"origin\"]\n\turl = git@github.com:acme/app.git\n\tfetch = +refs/heads/*\n";
    CHECK(sc::origin_url(cfg) == "git@github.com:acme/app.git");
    CHECK(sc::origin_url("[core]\n\tbare = false\n").empty());

    // Two clones of one repository share; the path decides only without one.
    const auto a = sc::key_for("/work/run-1/app", "git@github.com:acme/app.git");
    const auto b = sc::key_for("/work/run-2/app", "git@github.com:acme/app.git");
    CHECK(a == b);
    CHECK(sc::key_for("/work/run-1/app", "") != sc::key_for("/work/run-2/app", ""));
    CHECK(sc::key_for("/work/app", "") == sc::key_for("/work/app", ""));
    // Readable, and never a hidden or path-breaking name.
    CHECK(a.starts_with("app-g"));
    CHECK(sc::key_for("/w/my proj/../.secret dir", "").find('/') == std::string::npos);
    CHECK(sc::key_for("/w/.hidden", "").front() != '.');
}

TEST_CASE("sandbox caches: every toolchain is pointed at the box's own cache") {
    Fake host;
    const fs::path dir{"/c/app-p0123"};
    const auto e = sc::env_for(dir, host, {});
    CHECK(env_of(e, "GOCACHE") == "/c/app-p0123/go-build");
    CHECK(env_of(e, "GOMODCACHE") == "/c/app-p0123/go-mod");
    CHECK(env_of(e, "GOTMPDIR") == "/c/app-p0123/go-tmp");
    CHECK(env_of(e, "GOFLAGS") == "-modcacherw");
    CHECK(env_of(e, "XDG_CACHE_HOME") == "/c/app-p0123/xdg");
    CHECK(env_of(e, "PIP_CACHE_DIR") == "/c/app-p0123/pip");
    CHECK(env_of(e, "npm_config_cache") == "/c/app-p0123/npm");
    CHECK(env_of(e, "CARGO_HOME") == "/c/app-p0123/cargo");
    CHECK(env_of(e, "GRADLE_USER_HOME") == "/c/app-p0123/gradle");
    CHECK(env_of(e, "MAVEN_ARGS") == "-Dmaven.repo.local=/c/app-p0123/m2");
    // No host module cache: GOPROXY is left to the user's setting.
    CHECK(env_of(e, "GOPROXY") == "<unset>");
    CHECK(env_of(e, "PLAYWRIGHT_BROWSERS_PATH") == "<unset>");
}

TEST_CASE("sandbox caches: inherited settings are extended, not lost") {
    Fake host;
    host.vars["GOFLAGS"] = "-mod=mod";
    host.vars["GOPROXY"] = "https://goproxy.corp,direct";
    host.vars["MAVEN_ARGS"] = "-B";
    sc::HostSide side;
    side.go_downloads = "/home/u/go/pkg/mod/cache/download";
    side.playwright = "/home/u/.cache/ms-playwright";
    const auto e = sc::env_for("/c/x", host, side);
    CHECK(env_of(e, "GOFLAGS") == "-mod=mod -modcacherw");
    // The host's downloads first (read-only, checked against go.sum), then
    // whatever the user routes through.
    CHECK(env_of(e, "GOPROXY")
          == "file:///home/u/go/pkg/mod/cache/download,https://goproxy.corp,direct");
    CHECK(env_of(e, "MAVEN_ARGS") == "-B -Dmaven.repo.local=/c/x/m2");
    CHECK(env_of(e, "PLAYWRIGHT_BROWSERS_PATH") == "/home/u/.cache/ms-playwright");

    // Already there: not added twice. An explicit GOPROXY=off stays off.
    host.vars["GOFLAGS"] = "-modcacherw";
    host.vars["GOPROXY"] = "off";
    host.vars["PLAYWRIGHT_BROWSERS_PATH"] = "/opt/pw";
    const auto f = sc::env_for("/c/x", host, side);
    CHECK(env_of(f, "GOFLAGS") == "<unset>");
    CHECK(env_of(f, "GOPROXY") == "<unset>");
    CHECK(env_of(f, "PLAYWRIGHT_BROWSERS_PATH") == "<unset>");
    // With no proxy configured the seed falls back to Go's default chain.
    host.vars.erase("GOPROXY");
    CHECK(env_of(sc::env_for("/c/x", host, side), "GOPROXY")
          == "file:///home/u/go/pkg/mod/cache/download,https://proxy.golang.org,direct");
}

TEST_CASE("sandbox caches: pruning keeps the current, the busy and the newest") {
    using namespace std::chrono_literals;
    const fs::path base = temp_root("prune");
    const auto now = fs::file_time_type::clock::now();
    auto make = [&](const std::string& name, std::chrono::hours age) {
        const fs::path d = base / name;
        fs::create_directories(d / "go-mod" / "example.com" / "m@v1");
        // Go's module trees are read-only; pruning must still remove them.
        fs::permissions(d / "go-mod" / "example.com" / "m@v1",
                        fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
        fs::last_write_time(d, now - age);
    };
    make("current", 1000h);   // old, but in use right now
    make("busy", 0h);         // another session is building in it
    make("new-1", 2h);
    make("new-2", 3h);
    make("old-1", 50h);
    make("old-2", 60h);
    make("ancient", 24h * 40);

    const auto removed = sc::prune(base, "current", /*keep=*/4, now, /*busy=*/1h, /*stale=*/24h * 30);
    CHECK(fs::exists(base / "current"));
    CHECK(fs::exists(base / "busy"));
    CHECK(fs::exists(base / "new-1"));
    CHECK(fs::exists(base / "new-2"));
    CHECK(!fs::exists(base / "old-1"));
    CHECK(!fs::exists(base / "old-2"));
    CHECK(!fs::exists(base / "ancient"));
    CHECK(removed == 3);

    std::error_code ec;
    sc::remove_tree(base);
    CHECK(!fs::exists(base, ec));
}
