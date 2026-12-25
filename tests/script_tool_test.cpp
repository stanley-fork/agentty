// script_tool_test — the `script` tool: the bridge protocol, the gate, the
// caps, and an end-to-end run with python3 (skipped when there is none).

#include <csignal>
#include <maya/core/target.hpp>
#if !MAYA_OS_WINDOWS   // the bridge is POSIX-only (socketpair, fd 3)

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstdio>
#include <unistd.h>

#include "agtest.hpp"

#include <nlohmann/json.hpp>

#include "xibe/tool/registry.hpp"
#include "xibe/tool/script_tool.hpp"
#include "xibe/tool/tool.hpp"   // DynamicDispatch
#include "xibe/tool/util/exec.hpp"
#include "xibe/tool/util/fs_helpers.hpp"
#include "xibe/tool/util/sandbox.hpp"
#include "xibe/auth/auth.hpp"          // sha256_hex: approve a hooks file
#include "xibe/util/user_root.hpp"

namespace st = xibe::tools::script_tool;
namespace fs = std::filesystem;
using nlohmann::json;
using xibe::tools::ExecResult;
using xibe::tools::ToolOutput;

namespace {

bool have_python() {
    const char* path = std::getenv("PATH");
    std::string p = path ? path : "";
    std::size_t at = 0;
    while (at <= p.size()) {
        auto colon = p.find(':', at);
        if (colon == std::string::npos) colon = p.size();
        const std::string dir = p.substr(at, colon - at);
        if (!dir.empty() && ::access((dir + "/python3").c_str(), X_OK) == 0) return true;
        at = colon + 1;
    }
    return false;
}

// A temp workspace for the duration of one test, restored after.
struct TempWorkspace {
    fs::path dir;
    fs::path prev_ws;
    fs::path prev_cwd;
    TempWorkspace() {
        prev_ws = xibe::tools::util::workspace_root();
        prev_cwd = fs::current_path();
        dir = fs::temp_directory_path() / ("xibe-script-test-" + std::to_string(::getpid()));
        fs::remove_all(dir);
        fs::create_directories(dir / "src");
        std::ofstream(dir / "src" / "a.txt") << "alpha\nneedle one\nbeta\n";
        std::ofstream(dir / "src" / "b.txt") << "needle two\ngamma\n";
        fs::current_path(dir);
        xibe::tools::util::set_workspace_root(::xibe::IoAccess::grant(), dir);
    }
    ~TempWorkspace() {
        fs::current_path(prev_cwd);
        xibe::tools::util::set_workspace_root(::xibe::IoAccess::grant(), prev_ws);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

ExecResult run_script(const std::string& code, int timeout = 30) {
    return xibe::tool::DynamicDispatch::execute(
        agtest::cap(), "script", json{{"code", code}, {"timeout", timeout}});
}

}  // namespace

TEST_CASE("script: protocol round trip through the bridge") {
    st::Bridge b;
    std::string seen_name;
    json seen_args;
    b.dispatch = [&](const std::string& name, const json& args) -> ExecResult {
        seen_name = name;
        seen_args = args;
        return ToolOutput{.text = "hello from " + name};
    };
    auto reply = json::parse(b.handle_line(R"({"tool":"read","args":{"path":"x"}})"));
    CHECK(reply["ok"] == true);
    CHECK(reply["text"] == "hello from read");
    CHECK(seen_name == "read");
    CHECK(seen_args["path"] == "x");
    CHECK(b.calls == 1);

    // An error from the tool comes back as ok=false with its text.
    b.dispatch = [](const std::string&, const json&) -> ExecResult {
        return std::unexpected(xibe::tools::ToolError::not_found("nope.txt"));
    };
    reply = json::parse(b.handle_line(R"({"tool":"read","args":{}})"));
    CHECK(reply["ok"] == false);
    CHECK(reply["text"].get<std::string>().find("nope.txt") != std::string::npos);

    // Malformed requests are answered, never thrown.
    CHECK(json::parse(b.handle_line("not json"))["ok"] == false);
    CHECK(json::parse(b.handle_line(R"({"args":{}})"))["ok"] == false);
    CHECK(json::parse(b.handle_line(R"({"tool":"read","args":[1]})"))["ok"] == false);
}

TEST_CASE("script: the call cap is enforced") {
    st::Bridge b;
    b.max_calls = 3;
    b.dispatch = [](const std::string&, const json&) -> ExecResult { return ToolOutput{.text = "ok"}; };
    for (int i = 0; i < 3; ++i)
        CHECK(json::parse(b.handle_line(R"({"tool":"glob","args":{}})"))["ok"] == true);
    auto over = json::parse(b.handle_line(R"({"tool":"glob","args":{}})"));
    CHECK(over["ok"] == false);
    CHECK(over["text"].get<std::string>().find("call limit") != std::string::npos);
    CHECK(st::kMaxCalls == 200);
}

TEST_CASE("script: mutating and stateful tools are refused by name") {
    for (const char* n : {"write", "edit", "shell", "remove", "git_commit"}) {
        const auto td = xibe::tools::find(n);
        REQUIRE(td);
        const auto why = st::refusal(td.def, n, true);
        CHECK_MESSAGE(!why.empty(), n);
        CHECK_MESSAGE(why.find(n) != std::string::npos, n);
    }
    for (const char* n : {"todo", "process_poll", "question", "task", "script"})
        CHECK_MESSAGE(!st::refusal(xibe::tools::find(n).def, n, true).empty(), n);
    for (const char* n : {"read", "grep", "glob", "list_dir", "git_status"}) {
        const auto td = xibe::tools::find(n);
        REQUIRE(td);
        CHECK_MESSAGE(st::refusal(td.def, n, true).empty(), n);
    }
    // Net tools follow the sandbox's network policy.
    if (const auto wf = xibe::tools::find("web_fetch")) {
        CHECK(st::refusal(wf.def, "web_fetch", true).empty());
        CHECK(!st::refusal(wf.def, "web_fetch", false).empty());
    }
    CHECK(!st::refusal(nullptr, "no_such_tool", true).empty());
}

TEST_CASE("script: stdout cap keeps head and tail") {
    std::string big(100'000, 'x');
    big.replace(0, 5, "HEAD!");
    big.replace(big.size() - 5, 5, "TAIL!");
    const auto out = st::cap_head_tail(big, st::kStdoutCap);
    CHECK(out.size() < st::kStdoutCap + 100);
    CHECK(out.starts_with("HEAD!"));
    CHECK(out.ends_with("TAIL!"));
    CHECK(out.find("bytes omitted") != std::string::npos);
    CHECK(st::cap_head_tail("small", 10) == "small");
}

TEST_CASE("script: pass_fd without a sandbox spawner refuses to start") {
    xibe::tools::util::ChildRun run;
    run.argv = {"/bin/sh", "-c", "true"};
    run.pass_fd = 0;
    const auto r = xibe::tools::util::run_child(run);
    CHECK(!r.started);
    CHECK(r.start_error.find("sandbox spawner") != std::string::npos);
}

TEST_CASE("script: run_child accepts one connection on a listening bridge") {
    if (!have_python()) {
        MESSAGE("python3 not on PATH; skipping");
        return;
    }
    char tmpl[] = "/tmp/xibe-bridge-test-XXXXXX";
    REQUIRE(::mkdtemp(tmpl) != nullptr);
    const std::string path = std::string{tmpl} + "/tool.sock";
    const int lfd = ::socket(AF_UNIX, SOCK_STREAM, 0);   // darwin has no SOCK_CLOEXEC
    REQUIRE(lfd >= 0);
    ::fcntl(lfd, F_SETFD, FD_CLOEXEC);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::snprintf(a.sun_path, sizeof a.sun_path, "%s", path.c_str());
    REQUIRE(::bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    REQUIRE(::listen(lfd, 4) == 0);

    xibe::tools::util::ChildRun run;
    run.argv = {"python3", "-c",
                "import os,socket\n"
                "s=socket.socket(socket.AF_UNIX);s.connect(os.environ['XIBE_TOOL_SOCK'])\n"
                "f=s.makefile('rwb')\n"
                "for q in (1,2):\n"
                "    f.write(b'{\"q\":%d}\\n'%q);f.flush();print('got:'+f.readline().decode().strip())\n"};
    run.env = {{"XIBE_TOOL_SOCK", path}};
    run.bridge_fd = lfd;
    run.bridge_listens = true;
    int n = 0;
    run.on_bridge_line = [&](std::string_view line) {
        ++n;
        return std::string{"reply"} + std::to_string(n) + ":" + std::string{line};
    };
    run.idle = std::chrono::seconds{10};
    run.wall = std::chrono::seconds{10};
    const auto r = xibe::tools::util::run_child(run);
    ::close(lfd);
    ::unlink(path.c_str());
    ::rmdir(tmpl);
    REQUIRE(r.started);
    CHECK(r.exited);
    CHECK(n == 2);
    CHECK(r.output.find("got:reply1:{\"q\":1}") != std::string::npos);
    CHECK(r.output.find("got:reply2:{\"q\":2}") != std::string::npos);
}

TEST_CASE("script: the tool is registered and gated like shell") {
    const auto td = xibe::tools::find("script");
    REQUIRE(td);
    CHECK(td->effects.has(xibe::tools::Effect::Exec));
    CHECK(td->description.size() <= 500);
    CHECK(!run_script("").has_value());   // empty code is invalid args
}

TEST_CASE("script: end to end with python3 (read, grep, refusal, caps, timeout)") {
    if (!have_python()) {
        MESSAGE("python3 not on PATH; skipping");
        return;
    }
    TempWorkspace ws;

    auto r = run_script(
        "t = tools.read(path='src/a.txt')\n"
        "print('read-ok' if 'needle one' in t else 'read-bad')\n"
        "g = tools.grep(pattern='needle', path='.')\n"
        "print('grep-ok' if 'b.txt' in g and 'a.txt' in g else 'grep-bad:' + g)\n");
    REQUIRE_MESSAGE(r.has_value(), (r ? std::string{} : r.error().detail));
    CHECK(r->text.find("read-ok") != std::string::npos);
    CHECK(r->text.find("grep-ok") != std::string::npos);
    CHECK(r->text.find("[2 tool calls]") != std::string::npos);

    // The unconfined channel's private dir is gone after the run.
    if (!xibe::tools::util::sandbox::is_active()) {
        bool leftover = false;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(fs::temp_directory_path(), ec)) {
            const auto name = e.path().filename().string();
            if (name.starts_with("xibe-script-") && fs::exists(e.path() / "tool.sock"))
                leftover = true;
        }
        CHECK(!leftover);
    }

    // A mutating tool is refused with its name, and the script sees ToolError.
    r = run_script(
        "try:\n"
        "    tools.write(path='src/c.txt', content='x')\n"
        "    print('wrote')\n"
        "except ToolError as e:\n"
        "    print('refused:', e)\n");
    REQUIRE(r.has_value());
    CHECK(r->text.find("refused:") != std::string::npos);
    CHECK(r->text.find("write") != std::string::npos);
    CHECK(!fs::exists(ws.dir / "src" / "c.txt"));

    // Stdout is capped, head and tail kept.
    r = run_script("print('START'); print('y' * 200000); print('END')");
    REQUIRE(r.has_value());
    CHECK(r->text.size() < st::kStdoutCap + 500);
    CHECK(r->text.find("START") != std::string::npos);
    CHECK(r->text.find("END") != std::string::npos);

    // The call cap holds inside a real run.
    r = run_script(
        "n = 0\n"
        "try:\n"
        "    for _ in range(250):\n"
        "        tools.glob(pattern='*.txt'); n += 1\n"
        "except ToolError as e:\n"
        "    print('stopped at', n, e)\n");
    REQUIRE(r.has_value());
    CHECK(r->text.find("stopped at 200") != std::string::npos);

    // A runaway is killed at its timeout.
    const auto t0 = std::chrono::steady_clock::now();
    r = run_script("import time\nwhile True: time.sleep(0.1)\n", 1);
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(!r.has_value());
    if (!r) CHECK(r.error().detail.find("timed out") != std::string::npos);
    CHECK(took < std::chrono::seconds{10});
}

TEST_CASE("script: a PreToolUse hook governs the calls a script makes") {
    // A hook that keeps `read` away from something saw only the outer
    // `script` call; tools.read(...) inside it went straight through.
    if (!have_python()) {
        MESSAGE("python3 not on PATH; skipping");
        return;
    }
    // As main() does. A hook is handed the event on stdin, and this one
    // exits without reading it: whichever of "hook exits" and "event is
    // written" comes second decides whether the write meets a closed pipe.
    // With SIGPIPE at its default that killed the test binary on CI.
    std::signal(SIGPIPE, SIG_IGN);
    TempWorkspace ws;
    const fs::path hooks_file = ws.dir / ".xibe" / "hooks.json";
    fs::create_directories(hooks_file.parent_path());
    const std::string body = json{
        {"pre_tool", {{{"match", "read"}, {"run", "echo not from a script either; exit 1"}}}},
    }.dump();
    std::ofstream(hooks_file, std::ios::binary) << body;
    // Approved, as `xibe hooks approve` would: an unapproved file never runs.
    const fs::path approvals = xibe::util::user_root() / "hooks_approved.json";
    std::error_code ec;
    fs::create_directories(approvals.parent_path(), ec);
    const bool had = fs::exists(approvals, ec);
    if (had) fs::rename(approvals, approvals.string() + ".bak", ec);
    std::ofstream(approvals, std::ios::binary)
        << json{{fs::weakly_canonical(hooks_file).string(), xibe::auth::sha256_hex(body)}}.dump();

    auto r = run_script(
        "try:\n"
        "    tools.read(path='src/a.txt')\n"
        "    print('read-went-through')\n"
        "except ToolError as e:\n"
        "    print('blocked:', e)\n"
        "print('grep-ok' if 'a.txt' in tools.grep(pattern='needle', path='.') else 'grep-bad')\n");

    fs::remove(approvals, ec);
    if (had) fs::rename(approvals.string() + ".bak", approvals, ec);

    REQUIRE_MESSAGE(r.has_value(), (r ? std::string{} : r.error().detail));
    CHECK_MESSAGE(r->text.find("blocked:") != std::string::npos, r->text);
    CHECK(r->text.find("not from a script either") != std::string::npos);
    CHECK(r->text.find("read-went-through") == std::string::npos);
    // A tool the hook does not match is untouched.
    CHECK(r->text.find("grep-ok") != std::string::npos);
}

// macOS hands out a long TMPDIR (/var/folders/…/T), and a nested one went
// past what a socket path can hold: every script failed before it started.
TEST_CASE("script: a TMPDIR too long for a socket path still runs") {
    if (!have_python()) {
        MESSAGE("python3 not on PATH; skipping");
        return;
    }
    TempWorkspace ws;
    const char* was = std::getenv("TMPDIR");
    const std::string prev = was ? was : "";
    const fs::path deep = ws.dir / std::string(60, 'a') / std::string(60, 'b');
    fs::create_directories(deep);
    REQUIRE(deep.string().size() > sizeof(sockaddr_un{}.sun_path));
    ::setenv("TMPDIR", deep.c_str(), 1);
    auto r = run_script("print('read-ok' if 'alpha' in tools.read(path='src/a.txt') else 'read-bad')\n");
    if (was) ::setenv("TMPDIR", prev.c_str(), 1);
    else     ::unsetenv("TMPDIR");
    REQUIRE_MESSAGE(r.has_value(), (r ? std::string{} : r.error().detail));
    CHECK(r->text.find("read-ok") != std::string::npos);
}

#endif  // !MAYA_OS_WINDOWS
