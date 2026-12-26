// background_jobs_test -- a background job's end reaches the model without
// polling: the notice is bounded, and the reducer delivers it per
// Settings::background_notify (idle "turn" starts a turn, idle "message"
// only appends, "off" drops) or, mid-turn, on the next tool result.

#include <chrono>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "agtest.hpp"

#include <nlohmann/json.hpp>

#include "xibe/runtime/app/deps.hpp"
#include "xibe/runtime/app/update.hpp"
#include "xibe/runtime/model.hpp"
#include "xibe/runtime/msg.hpp"
#include "xibe/store/store.hpp"
#include "xibe/tool/bg_jobs.hpp"
#include "xibe/tool/bg_job_log.hpp"
#include "xibe/tool/bg_wait.hpp"
#include <iterator>
#include <stop_token>
#include <thread>
#include <filesystem>
#include "agtest_fx.hpp"
#include "xibe/tool/registry.hpp"
#include "xibe/tool/tool.hpp"

using namespace xibe;
namespace bg = xibe::tools::bg_jobs;

namespace {

void install_stub_deps() {
    app::install_deps(app::Deps{
        .stream        = [](const maya::unlocked&, provider::Request, provider::EventSink) {},
        .save_thread   = [](const Thread&) {},
        .delete_thread = [](const ThreadId&) {},
        .load_threads  = [] { return std::vector<Thread>{}; },
        .load_thread   = [](const ThreadId&) { return std::optional<Thread>{}; },
        .load_settings = [] { return store::Settings{}; },
        .save_settings = [](const store::Settings&) {},
        .new_thread_id = [] { return ThreadId{"t-bg"}; },
    });
}

Model idle_model(const char* mode) {
    Model m;
    m.d.current.id = ThreadId{"t-bg"};
    m.d.model_id   = ModelId{"claude-opus-4-5"};
    m.d.persisted.background_notify = mode;
    Message u; u.role = Role::User;      u.text = "start the server";
    Message a; a.role = Role::Assistant; a.text = "started proc-1";
    m.d.current.messages.push_back(std::move(u));
    m.d.current.messages.push_back(std::move(a));
    return m;
}

Model send(Model m, Msg msg) {
    return app::update(std::move(m), std::move(msg)).first;
}

const std::string kNotice = "[background] job proc-1 (`make`) exited with code 0 after 1.0s; no output.";

bool any_user_has(const Model& m, const std::string& s) {
    for (const auto& msg : m.d.current.messages)
        if (msg.role == Role::User && msg.text.find(s) != std::string::npos) return true;
    return false;
}

}  // namespace

// ── The notice ──────────────────────────────────────────────────────────

TEST_CASE("bg notice: names the job, the command, the code and the time") {
    const auto s = bg::format_notice("proc-3", "npm test", 1, 12'345, "a\nb\nFAIL\n");
    CHECK(s.starts_with("[background] job proc-3 (`npm test`) exited with code 1 after 12.3s"));
    CHECK(s.find("last 3 lines of output:\na\nb\nFAIL") != std::string::npos);
    CHECK(s.find("process_poll proc-3") != std::string::npos);
}

TEST_CASE("bg notice: unknown code, and no output") {
    const auto s = bg::format_notice("proc-9", "srv", std::nullopt, 500, "\n\n");
    CHECK(s.find("ended (exit code unknown) after 0.5s; no output.") != std::string::npos);
}

TEST_CASE("bg notice: keeps only the last 20 lines") {
    std::string tail;
    for (int i = 1; i <= 50; ++i) tail += "line" + std::to_string(i) + "\n";
    const auto s = bg::format_notice("proc-1", "x", 0, 0, tail);
    CHECK(s.find("last 20 lines") != std::string::npos);
    CHECK(s.find("line30\n") == std::string::npos);
    CHECK(s.find("line31\n") != std::string::npos);
    CHECK(s.find("line50") != std::string::npos);
}

TEST_CASE("bg notice: bounded at 2 KB, newest bytes kept, valid UTF-8 cut") {
    std::string tail(10'000, 'x');
    tail += "\xc3\xa9";   // é: a cut through it would be invalid
    tail.insert(5'000, "\xe2\x82\xac");
    tail += "END";
    const std::string cmd(500, 'c');
    const auto s = bg::format_notice("proc-1", cmd, 2, 0, tail);
    CHECK(s.size() <= bg::kNoticeMaxBytes);
    CHECK(s.find("\xc3\xa9" "END") != std::string::npos);
    // The command is shortened, never the header.
    CHECK(s.starts_with("[background] job proc-1 (`ccc"));
    // No stray continuation byte right after the header's newline.
    const auto nl = s.find('\n');
    REQUIRE(nl != std::string::npos);
    CHECK((static_cast<unsigned char>(s[nl + 1]) & 0xC0) != 0x80);
}

TEST_CASE("bg notice: a newline in the command does not break the header") {
    const auto s = bg::format_notice("proc-1", "a\nb", 0, 0, "");
    CHECK(s.find("(`a b`)") != std::string::npos);
}

// ── The reducer ─────────────────────────────────────────────────────────

TEST_CASE("bg reducer: idle + \"turn\" sends the notice and starts a turn") {
    install_stub_deps();
    auto m = idle_model("turn");
    m.ui.composer.text = "half-typed draft";
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice}});
    CHECK_FALSE(m.s.is_idle());
    CHECK(any_user_has(m, kNotice));
    CHECK(m.ui.composer.text == "half-typed draft");   // the user's draft survives
}

TEST_CASE("bg reducer: idle + \"message\" appends the notice and waits") {
    install_stub_deps();
    auto m = idle_model("message");
    const auto before = m.d.current.messages.size();
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice}});
    CHECK(m.s.is_idle());
    REQUIRE(m.d.current.messages.size() == before + 1);
    CHECK(m.d.current.messages.back().role == Role::User);
    CHECK(m.d.current.messages.back().text == kNotice);
}

TEST_CASE("bg reducer: \"off\" drops the notice") {
    install_stub_deps();
    auto m = idle_model("off");
    const auto before = m.d.current.messages.size();
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice}});
    CHECK(m.s.is_idle());
    CHECK(m.d.current.messages.size() == before);
    CHECK(m.d.pending_bg_notices.empty());
}

TEST_CASE("bg reducer: mid-turn, the notice rides the next tool result") {
    install_stub_deps();
    auto m = idle_model("turn");
    Message a;
    a.role = Role::Assistant;
    ToolUse rd;
    rd.id     = ToolCallId{"r1"};
    rd.name   = ToolName{"read"};
    rd.args   = nlohmann::json{{"path", "README.md"}};
    rd.status = ToolUse::Running{std::chrono::steady_clock::now()};
    a.tool_calls.push_back(std::move(rd));
    m.d.current.messages.push_back(std::move(a));
    m.s.phase = phase::ExecutingTool{phase::Active{}};
    const auto before = m.d.current.messages.size();

    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice}});
    // Not interrupted, not a message of its own: held.
    CHECK_FALSE(m.s.is_idle());
    CHECK(m.d.current.messages.size() == before);
    REQUIRE(m.d.pending_bg_notices.size() == 1);

    m = send(std::move(m), Msg{ToolExecOutput{ToolCallId{"r1"}, std::string{"file body"}}});
    CHECK(m.d.pending_bg_notices.empty());
    const ToolUse* got = nullptr;
    for (const auto& msg : m.d.current.messages)
        for (const auto& tc : msg.tool_calls)
            if (tc.id.value == "r1") got = &tc;
    REQUIRE(got != nullptr);
    REQUIRE(got->is_done());
    const auto& out = std::get<ToolUse::Done>(got->status).output;
    CHECK(out.starts_with(kNotice));
    CHECK(out.find("file body") != std::string::npos);
}

// ── The inbox (who started it decides who hears) ───────────────────────

TEST_CASE("bg inbox: a report goes only to the reader that started the job") {
    maya::thread_root([](const maya::unlocked& cap) {
        bg::post_for_test(cap, bg::Done{.id = "proc-7", .command = "c", .code = 0,
                                        .elapsed_ms = 1, .tail = "", .reader = "subagent:x:1"});
        CHECK(bg::take(cap, "").empty());
        const auto got = bg::take(cap, "subagent:x:1");
        REQUIRE(got.size() == 1);
        CHECK(got[0].id == "proc-7");
        CHECK(bg::take(cap, "subagent:x:1").empty());
    });
}

// ── Whose thread it lands in ───────────────────────────────────────────

TEST_CASE("bg reducer: a job started in another thread reports there, not here") {
    install_stub_deps();
    auto m = idle_model("turn");
    const auto before = m.d.current.messages.size();
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice, false, "t-other"}});
    CHECK(m.s.is_idle());
    CHECK(m.d.current.messages.size() == before);
    REQUIRE(m.d.parked_agent_reports["t-other"].size() == 1);
    CHECK(m.d.parked_agent_reports["t-other"][0] == kNotice);
    // This thread's own job still arrives as before.
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice, false, "t-bg"}});
    CHECK(any_user_has(m, kNotice));
    // "off" parks nothing either.
    auto off = send(idle_model("off"), Msg{BackgroundJobDone{"proc-1", kNotice, false, "t-other"}});
    CHECK(off.d.parked_agent_reports.empty());
}

TEST_CASE("bg reducer: a subagent that reports mid-turn is read at the next step") {
    // It waited for the turn to end. On a long turn the agent worked on for
    // an hour without the report it had asked for, and the user saw no card
    // and heard nothing.
    install_stub_deps();
    const std::string report =
        "[background] subagent sa-1 (explorer: Map it) finished after 9s.\n\n"
        "Subagent report (explorer, 3 turns):\noutcome: complete\nsession_id: sa-1\n\nTwo entry points.";
    auto m = idle_model("turn");
    ToolUse rd;
    rd.id     = ToolCallId{"r1"};
    rd.name   = ToolName{"read"};
    rd.args   = nlohmann::json{{"path", "a.cpp"}};
    rd.status = ToolUse::Running{std::chrono::steady_clock::now()};
    m.d.current.messages.back().tool_calls.push_back(std::move(rd));
    m.s.phase = phase::ExecutingTool{phase::Active{}};
    m.ui.composer.queued.push_back({"and check the tests", {}});
    m.ui.composer.queued.back().steer = true;

    m = send(std::move(m), Msg{BackgroundJobDone{"sa-1", report, true, "t-bg"}});
    CHECK_FALSE(any_user_has(m, "Two entry points"));   // a running tool is never cut short
    CHECK_MESSAGE(m.s.status.find("finished") != std::string::npos, m.s.status);

    m = send(std::move(m), Msg{ToolExecOutput{ToolCallId{"r1"}, std::string{"int a;"}}});
    CHECK(m.d.pending_agent_reports.empty());
    const auto& msgs = m.d.current.messages;
    REQUIRE(msgs.size() == 5);
    CHECK(msgs[2].text == report);
    CHECK_FALSE(msgs[2].opens_turn());
    CHECK_MESSAGE(msgs[3].text == "and check the tests", "the user's own word comes last");
    CHECK(msgs[4].role == Role::Assistant);
    CHECK(m.s.is_streaming());
}

TEST_CASE("bg reducer: work that ends while you're in another window rings the terminal") {
    install_stub_deps();
    const auto alert = [](Model m, Msg msg) -> std::string {
        auto [next, cmd] = app::update(std::move(m), std::move(msg));
        const auto* e = agtest::fx::find<maya::EmitHostSequence>(cmd);
        return e ? e->sequence : std::string{};
    };
    const Msg done{BackgroundJobDone{"proc-1", kNotice, false, "t-bg"}};
    auto away = [&](const char* how) {
        auto m = idle_model("message");
        m.ui.terminal_focused = false;
        m.d.persisted.background_alert = how;
        m.env.alert = terminal_alert::Dialect::Osc777;
        return m;
    };
    CHECK(alert(away("auto"), done) == "\x1b]777;notify;xibe;Command finished: make\x1b\\");
    CHECK(alert(away("bell"), done) == "\a");
    CHECK(alert(away("off"), done).empty());
    // Looking at it: the card and the status line are enough.
    auto here = away("auto");
    here.ui.terminal_focused = true;
    CHECK(alert(std::move(here), done).empty());
    // You stopped it: not news. Silent commands stay silent.
    CHECK(alert(away("auto"), Msg{BackgroundJobDone{
                    "proc-1", bg::format_stopped("proc-1", "make"), false, "t-bg"}}).empty());
    auto quiet = away("auto");
    quiet.d.persisted.background_notify = "off";
    CHECK(alert(std::move(quiet), done).empty());
}

TEST_CASE("bg reducer: a notice held for a turn stays with its thread when another is opened") {
    // Held notices carry no thread id. Starting a new thread mid-turn kept
    // them, and they were delivered into whatever thread came next.
    install_stub_deps();
    const std::string report = "[subagent] explorer finished: the report";
    auto m = idle_model("turn");
    m.s.phase = phase::ExecutingTool{phase::Active{}};
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice, false, "t-bg"}});
    m = send(std::move(m), Msg{BackgroundJobDone{"sa-1", report, true, "t-bg"}});
    REQUIRE(m.d.pending_bg_notices.size() == 1);
    REQUIRE(m.d.pending_agent_reports.size() == 1);

    m = send(std::move(m), Msg{NewThread{}});
    CHECK(m.d.pending_bg_notices.empty());
    CHECK(m.d.pending_agent_reports.empty());
    CHECK_FALSE(any_user_has(m, kNotice));
    CHECK_FALSE(any_user_has(m, report));
    REQUIRE(m.d.parked_agent_reports["t-bg"].size() == 2);

    // Opening that thread again is when they arrive.
    Thread back;
    back.id = ThreadId{"t-bg"};
    m.s.loading_thread = back.id;
    m.s.thread_loading = true;
    m = send(std::move(m), Msg{ThreadLoaded{std::move(back)}});
    CHECK(any_user_has(m, kNotice));
    CHECK(any_user_has(m, report));
    CHECK(m.d.parked_agent_reports.find("t-bg") == m.d.parked_agent_reports.end());
}

TEST_CASE("bg reducer: a notice that arrives while a thread loads is not lost") {
    // submit_message refuses to send while a load is in flight, so with
    // notify=turn the notice was put in the composer, refused, and dropped.
    install_stub_deps();
    auto m = idle_model("turn");
    m.s.loading_thread = ThreadId{"t-next"};
    m.s.thread_loading = true;
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", kNotice, false, "t-bg"}});
    CHECK_FALSE(any_user_has(m, kNotice));
    REQUIRE(m.d.parked_agent_reports["t-bg"].size() == 1);

    // The load fails: this thread stays open, and hears it now.
    m = send(std::move(m), Msg{ThreadLoaded{Thread{}}});
    CHECK_FALSE(m.s.thread_loading);
    CHECK(any_user_has(m, kNotice));
}

TEST_CASE("reducer: a compaction in flight is dropped with its thread, not carried into the next") {
    // Esc clears the compaction state; ^N and opening another thread ended
    // the turn without it. The next message in the new thread then went out
    // as a summary request and its reply was filed as a compaction.
    install_stub_deps();
    auto compacting = [] {
        auto m = idle_model("turn");
        m = send(std::move(m), Msg{CompactContext{}});
        REQUIRE(m.s.compacting);
        m.s.compaction_buffer = "half a summary";
        return m;
    };

    auto fresh = send(compacting(), Msg{NewThread{}});
    CHECK_FALSE(fresh.s.compacting);
    CHECK(fresh.s.compaction_buffer.empty());
    CHECK(fresh.s.is_idle());

    auto m = compacting();
    Thread other;
    other.id = ThreadId{"t-other"};
    Message u; u.role = Role::User; u.text = "elsewhere";
    other.messages.push_back(std::move(u));
    m.s.loading_thread = other.id;
    m.s.thread_loading = true;
    m = send(std::move(m), Msg{ThreadLoaded{std::move(other)}});
    CHECK(m.d.current.id.value == "t-other");
    CHECK_FALSE(m.s.compacting);
    CHECK(m.s.compaction_buffer.empty());
}

TEST_CASE("bg reducer: a job the user stopped is told to the model without a turn") {
    install_stub_deps();
    const auto said = bg::format_stopped("proc-1", "npm run dev");
    CHECK(bg::is_user_stop(said));
    CHECK_FALSE(bg::is_user_stop(kNotice));
    // Output that merely quotes the phrase is still a normal exit.
    CHECK_FALSE(bg::is_user_stop(bg::format_notice("proc-1", "x", 0, 0,
                                                   "job (`y`) was stopped by the user. ")));
    auto m = idle_model("turn");
    m = send(std::move(m), Msg{BackgroundJobDone{"proc-1", said, false, "t-bg"}});
    CHECK(m.s.is_idle());
    CHECK(any_user_has(m, said));
}

// ── The list, against real processes ──────────────────────────────────

TEST_CASE("bg name: what a person would call the command") {
    using bg::job_name;
    CHECK(job_name("npm run dev") == "npm run dev");
    CHECK(job_name("cd /home/me/app && CI=1 timeout 60 npm test 2>&1 | tail -5") == "npm test");
    CHECK(job_name("cd x && ninja -C build -k 20 xibe 2>&1 | grep -E 'error|FAILED'; echo END")
          == "ninja -C build -k 20 xibe");
    CHECK(job_name("/usr/bin/node ./server.js > /tmp/log 2>/dev/null &") == "node ./server.js");
    CHECK(job_name("timeout -k 5 60 ./build/xibe_tests -tc='a && b'") == "xibe_tests -tc='a && b'");
    CHECK(job_name("export A=1\npython3 -m http.server 8000") == "python3 -m http.server 8000");
    CHECK(job_name("sudo -E nohup make -j") == "make -j");
    // Nothing but stage-setting, or a loop: the line itself.
    CHECK(job_name("sleep 60") == "sleep 60");
    CHECK(job_name("sleep 3; echo no; exit 1") == "sleep 3; echo no; exit 1");
    CHECK(job_name("while true; do date; done") == "while true; do date; done");
    CHECK(job_name("  \n ").empty());
    CHECK(job_name("echo 'unclosed") == "echo 'unclosed");
}

TEST_CASE("bg log: the reader gets the whole log, and a longer one says what it left out") {
    namespace bgj = xibe::tools::bg_jobs;
    const Io io = IoAccess::grant();
    const auto path = (std::filesystem::temp_directory_path()
                       / ("xibe-bglog-" + std::to_string(
                              std::chrono::steady_clock::now().time_since_epoch().count()) + ".log")).string();
    {
        std::ofstream f(path, std::ios::binary);
        f << "first\n\n\x1b[32mgreen\x1b[0m\n10%\r50%\r100%\n__mcp_cwd_123 /tmp\nlast\n";
    }
    auto lines = bgj::log_text(io, path);
    // Every line, blank ones too; colours gone, a redrawn line as it ended.
    CHECK((lines == std::vector<std::string>{"first", "", "green", "100%", "last"}));
    {
        std::ofstream f(path, std::ios::binary);
        for (int i = 0; i < 40000; ++i) f << "line " << i << " of the build\n";
    }
    lines = bgj::log_text(io, path);
    REQUIRE(lines.size() > 1000);
    CHECK(lines.front().starts_with("[... "));
    CHECK(lines.front().find("of earlier output elided") != std::string::npos);
    CHECK(lines.front().find(path) != std::string::npos);   // where all of it is
    CHECK(lines[1].starts_with("line "));                    // never half a line
    CHECK(lines.back() == "line 39999 of the build");
    std::filesystem::remove(path);
    CHECK(bgj::log_text(io, path).empty());
}

TEST_CASE("bg reducer: mid-turn, the user hears at once that a job ended") {
    install_stub_deps();
    const auto busy = [] {
        auto m = idle_model("turn");
        bg::Job j;
        j.id = "proc-1"; j.command = "cd app && npm test 2>&1 | tail";
        m = send(std::move(m), Msg{JobsChanged{{j}}});
        m.s.phase = phase::ExecutingTool{phase::Active{}};
        return m;
    };
    auto m = send(busy(), Msg{BackgroundJobDone{"proc-1", kNotice, false, "t-bg", 1}});
    CHECK(m.s.status.find("exit 1 in the background") != std::string::npos);   // the outcome first
    CHECK(m.s.status.find("npm test") != std::string::npos);
    CHECK(m.d.pending_bg_notices.size() == 1);
    m = send(busy(), Msg{BackgroundJobDone{"proc-1", kNotice, false, "t-bg", 0}});
    CHECK(m.s.status.find("finished in the background \xc2\xb7 npm test") != std::string::npos);
    m = send(busy(), Msg{BackgroundJobDone{"proc-1", bg::format_stopped("proc-1", "npm test"),
                                           false, "t-bg", 143}});
    CHECK(m.s.status == "Stopped npm test");
}

TEST_CASE("bg log tail: newest lines, clean, a redrawn line as it last looked") {
    const auto l = bg::last_lines("one\n\n\x1b[32mtwo\x1b[0m\r\n10%\r50%\r99%\nend", 3);
    const std::vector<std::string> want{"two", "99%", "end"};
    CHECK(l == want);
    CHECK(bg::last_lines("", 3).empty());
    CHECK(bg::last_lines("\n\n", 3).empty());
}

#ifndef _WIN32
namespace {

std::string start_job(const maya::unlocked& cap, const std::string& command,
                      const std::string& reader) {
    tools::CallContext ctx;
    ctx.reader       = reader;
    ctx.conversation = "t-list";
    auto r = tool::DynamicDispatch::execute(cap, "process_start",
                                            nlohmann::json{{"command", command}}, ctx);
    if (!r) MESSAGE("process_start failed: " << r.error().detail);
    REQUIRE(r.has_value());
    const auto at = r->text.find("proc-");
    REQUIRE(at != std::string::npos);
    return r->text.substr(at, r->text.find(' ', at) - at);
}

std::optional<bg::Job> listed(const maya::unlocked& cap, const std::string& id) {
    for (auto& j : bg::jobs(cap)) if (j.id == id) return j;
    return std::nullopt;
}

// The job once it has ended, waiting on the list itself.
std::optional<bg::Job> ended(const maya::unlocked& cap, const std::string& id) {
    std::uint64_t seen = 0;
    for (int i = 0; i < 100; ++i) {
        auto j = listed(cap, id);
        if (!j || !j->running) return j;
        seen = bg::wait_jobs_past(cap, seen, std::chrono::milliseconds{100});
    }
    return listed(cap, id);
}

}  // namespace

TEST_CASE("bg list: the user sees a running job, reads it, and stops it") {
    maya::thread_root([](const maya::unlocked& cap) {
        const std::string reader = "test:user-stop";
        const auto id = start_job(cap, "echo ready; exec sleep 30", reader);
        auto j = listed(cap, id);
        REQUIRE(j);
        CHECK(j->running);
        CHECK(j->command == "echo ready; exec sleep 30");
        CHECK(j->conversation == "t-list");
        REQUIRE_FALSE(j->log.empty());
        std::ifstream f(j->log);
        CHECK(f.good());

        CHECK(bg::stop_by_user(cap, id));
        CHECK_FALSE(bg::stop_by_user(cap, id));   // a second press does nothing
        j = ended(cap, id);
        REQUIRE(j);
        CHECK_FALSE(j->running);
        CHECK(j->by_user);
        CHECK(j->tail.find("ready") != std::string::npos);
        // The model hears it once, as the user's doing.
        const auto got = bg::take(cap, reader);
        REQUIRE(got.size() == 1);
        CHECK(got[0].conversation == "t-list");
        CHECK(bg::is_user_stop(bg::format_notice(got[0])));
        CHECK(bg::take(cap, reader).empty());
    });
}

TEST_CASE("bg list: a job that ends, or that the model stops, is listed as ended") {
    maya::thread_root([](const maya::unlocked& cap) {
        const std::string reader = "test:ends";
        const auto fails = start_job(cap, "sleep 0.6; echo bad; exit 3", reader);
        const auto held  = start_job(cap, "exec sleep 30", reader);
        auto j = ended(cap, fails);
        REQUIRE(j);
        CHECK_FALSE(j->running);
        CHECK_FALSE(j->by_user);
        CHECK(j->code == 3);
        const auto got = bg::take(cap, reader);
        REQUIRE(got.size() == 1);
        CHECK(got[0].conversation == "t-list");

        tools::CallContext ctx;
        ctx.reader = reader;
        REQUIRE(tool::DynamicDispatch::execute(cap, "process_stop",
                                               nlohmann::json{{"id", held}}, ctx).has_value());
        j = ended(cap, held);
        REQUIRE(j);
        CHECK_FALSE(j->running);
        CHECK_FALSE(j->by_user);
        CHECK(j->stopped());                    // not a failure: the model stopped it
        CHECK_FALSE(j->failed());
        CHECK(bg::take(cap, reader).empty());   // the model saw that end itself
    });
}

namespace {
// Wait (bounded) until the job's log on disk has `text`: its pump has it too.
bool logged(const maya::unlocked& cap, const std::string& id, const std::string& text) {
    std::uint64_t seen = 0;
    for (int i = 0; i < 100; ++i) {
        if (const auto j = listed(cap, id)) {
            std::ifstream f(j->log);
            const std::string all{std::istreambuf_iterator<char>(f), {}};
            if (all.find(text) != std::string::npos) return true;
        }
        seen = bg::wait_jobs_past(cap, seen, std::chrono::milliseconds{50});
    }
    return false;
}
}  // namespace

// Asking a session "are you done?" used to be a zero-byte read, which took
// everything unread and returned none of it. process_stop asked before it
// stopped, so its reply ("its final output") was missing whatever the program
// had printed since the last poll; a poll of a mistyped id asked EVERY
// session, to name the live ones in its hint, and emptied them all.
TEST_CASE("bg jobs: stopping a job, or mistyping an id, loses none of its unread output") {
    maya::thread_root([](const maya::unlocked& cap) {
        tools::CallContext ctx;
        ctx.reader = "test:unread";

        const auto a = start_job(cap, "sleep 0.5; echo LATE-LINE-A; exec sleep 30", ctx.reader);
        REQUIRE(logged(cap, a, "LATE-LINE-A"));
        auto stopped = tool::DynamicDispatch::execute(cap, "process_stop",
                                                      nlohmann::json{{"id", a}}, ctx);
        REQUIRE(stopped.has_value());
        CHECK(stopped->text.starts_with("Stopped "));
        CHECK(stopped->text.find("LATE-LINE-A") != std::string::npos);

        const auto b = start_job(cap, "sleep 0.5; echo LATE-LINE-B; exec sleep 30", ctx.reader);
        REQUIRE(logged(cap, b, "LATE-LINE-B"));
        auto wrong = tool::DynamicDispatch::execute(cap, "process_poll",
                                                    nlohmann::json{{"id", "proc-nope"}}, ctx);
        REQUIRE_FALSE(wrong.has_value());
        CHECK(wrong.error().detail.find(b) != std::string::npos);   // the hint names it
        auto polled = tool::DynamicDispatch::execute(cap, "process_poll",
                                                     nlohmann::json{{"id", b}, {"wait_ms", 0}}, ctx);
        REQUIRE(polled.has_value());
        CHECK(polled->text.find("LATE-LINE-B") != std::string::npos);
        REQUIRE(tool::DynamicDispatch::execute(cap, "process_stop",
                                               nlohmann::json{{"id", b}}, ctx).has_value());
        (void)bg::take(cap, ctx.reader);
    });
}

// The watchers of background work wait on its state for the life of the app.
// They sliced that wait to notice their stop, and quitting xibe then waited
// out the rest of a slice (up to half a second) for a watcher that was asleep.
TEST_CASE("bg jobs: a stop ends the watchers' waits at once") {
    maya::thread_root([](const maya::unlocked& cap) {
        using namespace std::chrono_literals;
        std::stop_source quit;
        std::jthread stopper([&quit] {
            std::this_thread::sleep_for(20ms);
            quit.request_stop();
        });
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(bg::wait_take(cap, quit.get_token(), "test:nobody-posts-here").empty());
        (void)bg::wait_jobs_past(cap, quit.get_token(), bg::wait_jobs_past(cap, 0, 1ms), 10s);
        CHECK(std::chrono::steady_clock::now() - t0 < 400ms);
    });
}

// The user's stop goes through process_stop, which forgets the job's own end
// report on the way in. When the job turns out to have ended by itself, that
// report is the only word the model would get, and it was lost.
TEST_CASE("bg list: a user's stop that finds the job already ended keeps its report") {
    maya::thread_root([](const maya::unlocked& cap) {
        const std::string reader = "test:ended-itself";
        const auto id = start_job(cap, "echo ready; exec sleep 30", reader);
        // The order the race produces: the user's stop has claimed the job
        // and forgotten its report, and only then does the job's end arrive.
        // (Here the end is this process_stop's doing; what is under test is
        // what happens to an end that arrives in that window when the stop
        // then reports the job had ended by itself.)
        REQUIRE(bg::claim_stop(cap, id));
        tools::CallContext ctx;
        ctx.reader = reader;
        REQUIRE(tool::DynamicDispatch::execute(cap, "process_stop",
                                               nlohmann::json{{"id", id}}, ctx).has_value());
        auto j = ended(cap, id);
        REQUIRE(j);
        CHECK(bg::take(cap, reader).empty());   // forgotten: nothing was delivered
        bg::settle_user_stop(cap, id, bg::UserStop::EndedItself);
        const auto got = bg::take(cap, reader);
        REQUIRE(got.size() == 1);               // its own end report, put back
        CHECK(got[0].id == id);
        CHECK_FALSE(bg::is_user_stop(bg::format_notice(got[0])));
        j = listed(cap, id);
        REQUIRE(j);
        CHECK_FALSE(j->by_user);   // the user didn't stop it
        // And when the stop did end it, that notice is the only word.
        const auto id2 = start_job(cap, "exec sleep 30", reader);
        CHECK(bg::stop_by_user(cap, id2));
        (void)ended(cap, id2);
        const auto got2 = bg::take(cap, reader);
        REQUIRE(got2.size() == 1);
        CHECK(bg::is_user_stop(bg::format_notice(got2[0])));
        CHECK(bg::take(cap, reader).empty());
    });
}
#endif
