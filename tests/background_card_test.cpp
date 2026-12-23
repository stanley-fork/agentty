// background_card_test -- work that finished in the background is drawn as a
// card like any tool call, wherever its notice arrives, and nothing written
// for the model reaches the screen. Set XIBE_SHOW_FRAMES=1 to print them.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "agtest.hpp"

#include <maya/print.hpp>
#include <maya/widget/xibe/conversation.hpp>
#include <maya/widget/xibe/look.hpp>
#include <maya/widget/xibe/turn.hpp>

#include "xibe/runtime/app/update.hpp"
#include "xibe/runtime/model.hpp"
#include "xibe/runtime/panel/thread_peek.hpp"
#include "xibe/runtime/view/thread/conversation.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/background_card.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/tool_args.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/tool_helpers.hpp"
#include "xibe/runtime/view/thread/turn/turn.hpp"
#include "xibe/tool/bg_jobs.hpp"
#include "xibe/tool/bg_notice.hpp"

using namespace xibe;
namespace bg  = xibe::tools::bg_jobs;
namespace bgn = xibe::tools::bg_notice;
using End = bgn::Notice::End;

namespace {

bool has(std::string_view s, std::string_view n) { return s.find(n) != std::string_view::npos; }

Message user(std::string text) {
    Message m;
    m.role = Role::User;
    m.text = std::move(text);
    return m;
}
ToolUse done(const char* name, nlohmann::json args, std::string output) {
    ToolUse t;
    t.id   = ToolCallId{std::string{"t-"} + name};
    t.name = ToolName{name};
    t.args = std::move(args);
    const std::chrono::steady_clock::time_point t0{std::chrono::seconds{5}};
    t.status = ToolUse::Done{t0, t0 + std::chrono::milliseconds{1100}, std::move(output)};
    return t;
}
std::string draw(const std::vector<Message>& msgs, int w = 100) {
    Model m;
    m.d.current.messages = msgs;
    auto out = maya::render_to_string(maya::Conversation{ui::conversation_config(m)}.build(), w);
    if (std::getenv("XIBE_SHOW_FRAMES")) std::printf("%s\n", out.c_str());
    return out;
}
Message reply(std::vector<ToolUse> calls) {
    Message a;
    a.role = Role::Assistant;
    for (auto& c : calls) a.tool_calls.push_back(std::move(c));
    return a;
}
// Nothing the tools write for the model may show.
void check_no_model_text(const std::string& f) {
    for (const char* s : {"[background]", "process_poll", "lines of output", "Don't start",
                          "told when it ends", "told automatically", "__mcp_cwd_", "[still running",
                          "Output so far", "Status: running", "Its session is gone"})
        CHECK_MESSAGE(!has(f, s), s << "\n" << f);
}

std::string lines(int from, int to) {
    std::string s;
    for (int i = from; i <= to; ++i) s += "reload " + std::to_string(i) + ";\n";
    return s;
}

}  // namespace

TEST_CASE("bg notice: what the writer writes, the reader reads") {
    const auto text = bg::format_notice("proc-3", "cd app && npm test", 1, 12300, "ok 1\n\nFAIL login\n");
    auto p = bgn::parse_message(text);
    REQUIRE(p.notices.size() == 1);
    CHECK(p.used == text.size());
    const auto& n = p.notices[0];
    CHECK(n.id == "proc-3");
    CHECK(n.what == "cd app && npm test");
    CHECK(n.code == 1);
    CHECK(n.end == End::Failed);
    CHECK(n.seconds == doctest::Approx(12.3f));
    CHECK(n.output == "ok 1\n\nFAIL login");

    CHECK(bgn::parse_message(bg::format_notice("proc-1", "true", 0, 10, "")).notices[0].output.empty());
    CHECK(bgn::parse_message(bg::format_notice("proc-1", "x", std::nullopt, 10, "")).notices[0].end == End::Finished);
    CHECK(bgn::parse_message(bg::format_stopped("proc-1", "npm run dev")).notices[0].end == End::Stopped);
    CHECK_FALSE(bgn::is_notice("[background] music while I work"));

    // Very long output is cut to fit; its card still closes.
    const auto big = bg::format_notice("proc-9", std::string(900, 'c'), 0, 1, std::string(9000, 'x'));
    CHECK(bgn::parse_prefix(big + "\n\nresult").notices.size() == 1);
    CHECK(bgn::parse_message("").notices.empty());
    CHECK(bgn::parse_message("[background] job ").notices.empty());
}

TEST_CASE("bg notice: in front of a tool result, the result stays whole") {
    const auto a = bg::format_notice("proc-1", "make", 0, 1000, "built\n\nall good");
    const auto b = bg::format_stopped("proc-2", "npm run dev");
    const std::string result = "[exit code 2]\nline\n\n(full output: process_poll proc-7)";
    const auto p = bgn::parse_prefix(a + "\n\n" + b + "\n\n" + result);
    REQUIRE(p.notices.size() == 2);
    CHECK((a + "\n\n" + b + "\n\n" + result).substr(p.used) == result);
    CHECK(p.notices[0].output == "built\n\nall good");

    // A command that quotes a notice, and output that looks like one.
    const auto odd = bg::format_notice("proc-4", "echo '`) exited with code 9 after 1s'", 0, 10,
                                       "[background] job proc-5 (`x`) exited with code 1 after 1s");
    const auto q = bgn::parse_prefix(odd + "\n\nrest");
    REQUIRE(q.notices.size() == 1);
    CHECK(q.notices[0].code == 0);
    // Where it ends can't be told: the output is left alone.
    CHECK(bgn::parse_prefix("[background] job p (`x`) exited with code 0 after 1s; "
                            "last 2 lines of output:\na\nb").notices.empty());
}

TEST_CASE("bg card: a finished command looks like a command's card") {
    const auto f = draw({user(bg::format_notice("proc-1", "cd . && CI=1 npm test 2>&1 | tail", 1, 12300,
                                                lines(1, 24)))});
    CHECK(has(f, "Command failed"));
    CHECK(has(f, "\xe2\x9c\x97"));
    CHECK(has(f, "npm test"));
    CHECK_FALSE(has(f, "CI=1"));
    CHECK(has(f, "exit 1"));
    CHECK(has(f, "12.3s"));
    CHECK(has(f, "reload 24;"));          // the end of the output, not the start of its tail
    CHECK_FALSE(has(f, "reload 5;"));
    check_no_model_text(f);

    const auto s = draw({user(bg::format_stopped("proc-1", "npm run dev"))});
    CHECK(has(s, "Command stopped"));
    CHECK(has(s, "stopped by you"));
    CHECK_FALSE(has(s, "\xe2\x9c\x97"));  // nothing went wrong
    check_no_model_text(s);

    // A program's "[tag] …" lines are its output, not a tool error.
    const auto v = draw({user(bg::format_notice("proc-1", "vite", 1, 900, "[vite] cannot bind\n"))});
    CHECK(has(v, "[vite] cannot bind"));
    CHECK(has(v, "vite  \xc2\xb7  exit 1"));
}

TEST_CASE("bg card: several at once share a header, in every shape and width") {
    const std::string text = bg::format_notice("proc-1", "npm test", 0, 3000, "12 passed\n") + "\n\n"
                           + bg::format_notice("proc-2", "make lint", 2, 65000, "bad.cpp:3: error: x\n") + "\n\n"
                           + "[background] subagent sa-1 (explorer: Map it) finished after 1m 5s.\n\n"
                             "Subagent report (explorer, 4 turns):\noutcome: complete\nsession_id: sa-1\n\nFound it.";
    const auto p = bgn::parse_message(text);
    REQUIRE(p.notices.size() == 3);
    CHECK(ui::background_label(p.notices) == "Background work finished");
    CHECK(ui::background_label({p.notices[0], p.notices[1]}) == "2 commands finished, 1 failed");
    for (std::uint8_t shape = 0; shape < maya::look::kShapeCount; ++shape) {
        const maya::look::ShapeScope in_shape{shape};
        for (int w : {60, 80, 120, 200}) {
            const auto f = draw({user(text)}, w);
            INFO("shape " << int(shape) << " width " << w << "\n" << f);
            CHECK(has(f, "npm test"));
            CHECK(has(f, "make lint"));
            CHECK(has(f, "12 passed"));
            CHECK(has(f, "Found it."));
            CHECK_FALSE(has(f, "session_id"));
            check_no_model_text(f);
        }
    }
}

TEST_CASE("bg card: one that ends mid-turn gets its own card under the call it came with") {
    const auto notice = bg::format_notice("proc-1", "npm test", 0, 3000, "12 passed\n");
    const auto call = done("shell", {{"command", "git status"}}, notice + "\n\nnothing to commit");
    CHECK(ui::card_output(call) == "nothing to commit");
    REQUIRE(ui::background_cards_landed(call).size() == 1);
    const auto f = draw({user("go"), reply({call, done("grep", {{"pattern", "x"}}, "Found 3 matches")})});
    CHECK(f.find("git status") < f.find("nothing to commit"));
    CHECK(f.find("nothing to commit") < f.find("npm test"));
    CHECK(f.find("npm test") < f.find("Grep"));
    CHECK(has(f, "Background"));
    check_no_model_text(f);
}

TEST_CASE("bg card: a command left running isn't shown as done") {
    const auto left = done("shell", {{"command", "npm run dev"}},
        "Output so far:\n\n```\nlistening on :5173\n```\n\n[still running as background session proc-1 after "
        "1s. Don't start it again: a second copy would race the first. You will be told when it ends]");
    CHECK(ui::tool_event_status(left) == maya::AgentEventStatus::Detached);
    auto f = draw({user("go"), reply({left})});
    CHECK(has(f, "\xe2\x86\x97"));
    CHECK_FALSE(has(f, "\xe2\x9c\x93"));
    CHECK(has(f, "in the background"));
    CHECK(has(f, "listening on :5173"));
    CHECK_FALSE(has(f, "1.1s"));            // how long the call waited, not how long it took
    check_no_model_text(f);

    f = draw({user("go"), reply({done("process_start", {{"command", "vite"}},
        "Started proc-2 (proc-2): vite\nStatus: running. Poll with process_poll \"proc-2\", stop with "
        "process_stop.\nlog: /tmp/2.log\nWhen it exits you'll be told automatically (exit code + last "
        "output); no need to poll just to wait for it.")})});
    CHECK(has(f, "its result arrives in this thread"));
    check_no_model_text(f);

    // Output that only mentions a session is a finished command.
    CHECK(ui::tool_event_status(done("shell", {{"command", "cat x"}}, "still running as background session proc-1"))
          == maya::AgentEventStatus::Done);
}

TEST_CASE("bg card: polls and stops say how it stands and show only output") {
    auto r = ui::session_reply(done("process_poll", {{"id", "proc-1"}},
        "proc-1 running (5s)\n(no new output yet \xe2\x80\x94 process still running; poll again)\nlog: /tmp/1.log"));
    CHECK(r.state == "running 5s");
    CHECK(r.output.empty());
    r = ui::session_reply(done("process_poll", {{"id", "proc-1"}}, "proc-1 exited (exit 2)\nboom\nlog: /tmp/1.log"));
    CHECK(r.state == "exit 2");
    CHECK(r.output == "boom");
    const auto stop = done("process_stop", {{"id", "proc-1"}}, "Stopped proc-1 (exit 143)\nbye\nlog: /tmp/1.log");
    CHECK(ui::tool_timeline_detail(stop) == "proc-1  \xc2\xb7  stopped");
    const auto f = draw({user("go"), reply({stop})});
    CHECK(has(f, "bye"));
    CHECK_FALSE(has(f, "/tmp/1.log"));
}

TEST_CASE("bg notice: never offered as something you typed") {
    Thread t;
    t.messages = {user("fix the tests"), user(bg::format_notice("proc-1", "npm test", 0, 1, "ok"))};
    for (const auto& turn : ui::peek_turns_of(t))
        for (const auto& line : turn)
            CHECK_FALSE(has(line.text, "[background]"));

    Model m;
    m.d.current = std::move(t);
    m = app::update(std::move(m), Msg{ComposerHistoryPrev{}}).first;
    CHECK(m.ui.composer.text == "fix the tests");
}
