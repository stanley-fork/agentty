// steer_test -- steering a running turn (#166), end to end without a terminal.
//
// The contract:
//   * Alt+Enter on an EMPTY composer with messages queued behind a running
//     turn is ComposerSteer; with text in the box it is still a newline, and
//     with nothing queued (or no turn running) it is a newline too.
//   * Steering marks the queue; nothing is sent until the turn's next step.
//   * The next step is when the tools in flight settle: the steered messages
//     go in AFTER the tool results and BEFORE the continuation, in queue
//     order, each flagged `steered`. Unsteered items keep waiting.
//   * A steer does not open a turn: Smart Mode keeps the turn's route.
//   * The flag survives a save and reload.
//   * Idle, Alt+Enter sends the queue now.
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "xibe/io/persistence.hpp"
#include "xibe/runtime/app/cmd_factory.hpp"
#include "xibe/runtime/app/deps.hpp"
#include "xibe/runtime/app/subscribe.hpp"
#include "xibe/runtime/app/update.hpp"
#include "xibe/runtime/backgroundable.hpp"
#include "xibe/runtime/model.hpp"
#include "xibe/runtime/msg.hpp"
#include "xibe/store/store.hpp"
#include "agtest.hpp"

using namespace xibe;
using nlohmann::json;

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
        .new_thread_id = [] { return ThreadId{"t-steer"}; },
    });
}

Model send(Model m, Msg msg) {
    auto [next, cmd] = app::update(std::move(m), std::move(msg));
    (void)cmd;
    return std::move(next);
}

// A turn whose one tool call is running: the moment a steer waits for.
Model running_tool() {
    Model m;
    m.d.current.id = ThreadId{"t-steer"};
    m.d.model_id   = ModelId{"claude-opus-4-5"};
    Message user;
    user.role = Role::User;
    user.text = "refactor the parser";
    m.d.current.messages.push_back(std::move(user));
    Message asst;
    asst.role = Role::Assistant;
    ToolUse rd;
    rd.id     = ToolCallId{"r1"};
    rd.name   = ToolName{"read"};
    rd.args   = json{{"path", "parser.cpp"}};
    rd.status = ToolUse::Running{std::chrono::steady_clock::now()};
    asst.tool_calls.push_back(std::move(rd));
    m.d.current.messages.push_back(std::move(asst));
    m.s.phase = phase::ExecutingTool{phase::Active{}};
    return m;
}

Model tool_settles(Model m) {
    return send(std::move(m), Msg{ToolExecOutput{ToolCallId{"r1"}, std::string{"int parse();"}}});
}

maya::KeyEvent alt_enter() {
    maya::KeyEvent ev{};
    ev.key = maya::SpecialKey::Enter;
    ev.mods.alt = true;
    return ev;
}

bool is_steer(const std::optional<Msg>& routed) {
    if (!routed || !std::holds_alternative<msg::ComposerMsg>(*routed)) return false;
    return std::holds_alternative<ComposerSteer>(std::get<msg::ComposerMsg>(*routed));
}

std::vector<const Message*> steered(const Model& m) {
    std::vector<const Message*> out;
    for (const auto& msg : m.d.current.messages)
        if (msg.steered) out.push_back(&msg);
    return out;
}

}  // namespace

TEST_CASE("steer: Alt+Enter is a steer only on an empty box with a queue behind a turn") {
    install_stub_deps();
    Model m = running_tool();
    m.ui.composer.queued.push_back({"use the new lexer", {}});
    CHECK(is_steer(app::on_key(m, alt_enter())));

    // Text in the box: still a newline.
    m.ui.composer.text = "half a thought";
    CHECK_FALSE(is_steer(app::on_key(m, alt_enter())));
    m.ui.composer.text.clear();

    // Nothing queued: a newline.
    m.ui.composer.queued.clear();
    CHECK_FALSE(is_steer(app::on_key(m, alt_enter())));

    // No turn running: nothing to steer.
    Model idle;
    idle.ui.composer.queued.push_back({"later", {}});
    CHECK_FALSE(is_steer(app::on_key(idle, alt_enter())));
}

TEST_CASE("steer: marks the queue and sends nothing until the next step") {
    install_stub_deps();
    Model m = running_tool();
    m.ui.composer.queued.push_back({"use the new lexer", {}});
    m.ui.composer.queued.push_back({"and keep the old API", {}});
    const auto before = m.d.current.messages.size();

    m = send(std::move(m), Msg{ComposerSteer{}});
    REQUIRE(m.ui.composer.queued.size() == 2);
    CHECK(m.ui.composer.queued[0].steer);
    CHECK(m.ui.composer.queued[1].steer);
    CHECK_MESSAGE(m.d.current.messages.size() == before, "a running tool is never cut short");
    CHECK_MESSAGE(m.s.status.find("steering") != std::string::npos, "the keypress is answered");
}

TEST_CASE("steer: goes in after the tool results, before the continuation, in order") {
    install_stub_deps();
    Model m = running_tool();
    m.ui.composer.queued.push_back({"use the new lexer", {}});
    m.ui.composer.queued.push_back({"and keep the old API", {}});
    m = send(std::move(m), Msg{ComposerSteer{}});
    m = tool_settles(std::move(m));

    const auto& msgs = m.d.current.messages;
    REQUIRE(msgs.size() == 5);
    CHECK(msgs[1].role == Role::Assistant);
    CHECK(msgs[1].tool_calls.front().is_done());
    CHECK(msgs[2].role == Role::User);
    CHECK(msgs[2].steered);
    CHECK(msgs[2].text == "use the new lexer");
    CHECK(msgs[3].steered);
    CHECK(msgs[3].text == "and keep the old API");
    CHECK_MESSAGE(msgs[4].role == Role::Assistant, "the continuation answers the steer");
    CHECK(m.s.is_streaming());
    CHECK(m.ui.composer.queued.empty());

    // Typed by the user (history, titles), but not a turn of its own.
    CHECK(msgs[2].typed_by_user());
    CHECK_FALSE(msgs[2].opens_turn());
    CHECK(msgs[0].opens_turn());
}

TEST_CASE("steer: unsteered messages keep waiting for the turn to end") {
    install_stub_deps();
    Model m = running_tool();
    m.ui.composer.queued.push_back({"steer this", {}});
    m = send(std::move(m), Msg{ComposerSteer{}});
    // Queued AFTER the steer: a plain follow-up, not part of it.
    m.ui.composer.queued.push_back({"then write tests", {}});
    m = tool_settles(std::move(m));

    const auto s = steered(m);
    REQUIRE(s.size() == 1);
    CHECK(s.front()->text == "steer this");
    REQUIRE(m.ui.composer.queued.size() == 1);
    CHECK(m.ui.composer.queued.front().text == "then write tests");
    CHECK_FALSE(m.ui.composer.queued.front().steer);
}

TEST_CASE("steer: a plain queue still waits for the end of the turn") {
    install_stub_deps();
    Model m = running_tool();
    m.ui.composer.queued.push_back({"after you're done", {}});
    m = tool_settles(std::move(m));
    CHECK(steered(m).empty());
    CHECK(m.ui.composer.queued.size() == 1);
    CHECK(m.d.current.messages.size() == 3);   // user, tool round, continuation
}

TEST_CASE("steer: Smart Mode keeps the turn's route through a steer") {
    install_stub_deps();
    Model m = running_tool();
    m.ui.composer.queued.push_back({"no, smaller", {}});
    m = send(std::move(m), Msg{ComposerSteer{}});
    m = tool_settles(std::move(m));
    REQUIRE(steered(m).size() == 1);
    const auto r = app::cmd::resolve_turn_routing(m);
    if (r.orchestrate)
        CHECK_MESSAGE(r.user_msg == m.d.current.messages.front().id.value,
                      "the route belongs to the prompt that opened the turn");
    // Never stamped as a turn opener, so no <turn-size> note rides it.
    CHECK_FALSE(steered(m).front()->turn_tier.has_value());
    CHECK_FALSE(steered(m).front()->turn_effort.has_value());
}

TEST_CASE("steer: the flag survives save and reload") {
    Message msg;
    msg.role    = Role::User;
    msg.text    = "use the new lexer";
    msg.steered = true;
    const auto back = persistence::message_from_json(persistence::message_to_json(msg));
    REQUIRE(back.has_value());
    CHECK(back->steered);

    Message plain;
    plain.role = Role::User;
    plain.text = "hi";
    const auto j = persistence::message_to_json(plain);
    CHECK_MESSAGE(!j.contains("steered"), "an ordinary message gains no bytes");
}

namespace {
// A composer message can start a background sign-in check, which holds sends
// until it answers; no worker runs here. Say one was just done.
void no_refresh_probe(Model& m) { m.s.last_refresh_probe_at = app::kTestEpoch; }
}  // namespace

TEST_CASE("steer: idle, Alt+Enter sends the queue now") {
    install_stub_deps();
    Model m;
    no_refresh_probe(m);
    m.d.current.id = ThreadId{"t-steer"};
    m.d.model_id   = ModelId{"claude-opus-4-5"};
    m.ui.composer.queued.push_back({"left over", {}});
    m = send(std::move(m), Msg{ComposerSteer{}});
    CHECK(m.ui.composer.queued.empty());
    bool sent = false;
    for (const auto& msg : m.d.current.messages)
        if (msg.role == Role::User && msg.text == "left over") sent = true;
    CHECK(sent);
    CHECK(m.s.active());
}

// ── Ctrl+B: stop waiting on a running shell / subagent (#167) ──────────────

namespace {
Model running_call(const char* name, json args) {
    Model m = running_tool();
    auto& tc = m.d.current.messages[1].tool_calls.front();
    tc.name = ToolName{name};
    tc.args = std::move(args);
    return m;
}
// A real key press, through the same table the app uses.
Model press(Model m, const maya::KeyEvent& ev) {
    if (auto msg = app::on_key(m, ev)) return send(std::move(m), std::move(*msg));
    return m;
}
const maya::KeyEvent kCtrlB{maya::CharKey{U'b'}, {.ctrl = true}, {}};
const maya::KeyEvent kEsc{maya::SpecialKey::Escape, {}, {}};
}  // namespace

TEST_CASE("background: what Ctrl+B can move") {
    CHECK(ui::backgroundable(running_call("shell", {{"command", "make"}})).size() == 1);
    CHECK(ui::backgroundable(running_call("task", {{"prompt", "map it"}})).size() == 1);
    // Foreground on purpose: no session to hand off to.
    CHECK(ui::backgroundable(running_call("shell", {{"command", "make"},
                                                   {"on_timeout", "kill"}})).empty());
    // Already background, or a steer/stop: returns at once.
    CHECK(ui::backgroundable(running_call("task", {{"prompt", "x"}, {"background", true}})).empty());
    CHECK(ui::backgroundable(running_call("task", {{"session_id", "sa-1"}, {"prompt", "x"}})).empty());
    // Not a waiting kind of tool.
    CHECK(ui::backgroundable(running_call("read", {{"path", "a"}})).empty());
    // Idle: nothing is held up.
    Model idle = running_call("shell", {{"command", "make"}});
    idle.s.phase = phase::Idle{};
    CHECK(ui::backgroundable(idle).empty());
}

TEST_CASE("background: Ctrl+B moves the call and lets in what's queued") {
    install_stub_deps();
    Model m = running_call("shell", {{"command", "npm test"}});
    m.ui.composer.queued.push_back({"what does the parser return?", {}});
    m = press(std::move(m), kCtrlB);

    CHECK_FALSE(m.ui.composer.loop_armed);
    REQUIRE(m.d.detaching.size() == 1);
    CHECK(m.d.detaching.front() == "r1");
    CHECK_MESSAGE(m.ui.composer.queued.front().steer, "the question goes in with the result");
    // What happened and what it did with your message come before the name:
    // the bar cuts from the right.
    CHECK(m.s.status.find("moved to the background \xc2\xb7 your queued message goes in now \xc2\xb7 `npm test`")
          != std::string::npos);
    CHECK(m.s.status.starts_with("\xe2\x86\x97"));   // ↗, the mark its card gets
    // Asked once: the hint stops offering it, a second press doesn't re-ask.
    CHECK(ui::backgroundable(m).empty());
    // The agent's next step starts a moment later; the toast keeps its seconds.
    m = send(std::move(m), Msg{StreamStarted{}});
    CHECK(m.s.status.find("moved to the background") != std::string::npos);
    // So does it when the thread gets its name in the same second.
    m.d.current.id = ThreadId{"t-bg"};
    m = send(std::move(m), Msg{ThreadTitleGenerated{ThreadId{"t-bg"}, "Run the tests"}});
    CHECK(m.d.current.title == "Run the tests");
    CHECK(m.s.status.find("moved to the background") != std::string::npos);
    // A retry notice is about the connection, so a live stream retires it.
    m.s.status = "retrying (upstream cut off)\xe2\x80\xa6";
    m = send(std::move(m), Msg{StreamStarted{}});
    CHECK(m.s.status.empty());
}

TEST_CASE("background: Ctrl+B never sends the box") {
    install_stub_deps();
    Model m = running_call("shell", {{"command", "npm test"}});
    m.ui.composer.text = "while that runs, what does parse() ret";   // half a thought
    m.ui.composer.cursor = 12;
    const auto before = m.d.current.messages.size();
    m = press(std::move(m), kCtrlB);
    CHECK(m.d.detaching.size() == 1);
    CHECK(m.ui.composer.text == "while that runs, what does parse() ret");
    CHECK(m.ui.composer.cursor == 12);
    CHECK(m.ui.composer.queued.empty());
    CHECK(m.d.current.messages.size() == before);
    CHECK(m.s.status.find("moved to the background \xc2\xb7 ^D to watch \xc2\xb7 `npm test`")
          != std::string::npos);
    // The footer said so before the press: Enter queues, then the key lets it in.
    Model typing = running_call("shell", {{"command", "npm test"}});
    typing.ui.composer.text = "hi";
    typing = press(std::move(typing), maya::KeyEvent{maya::SpecialKey::Enter, {}, {}});
    REQUIRE(typing.ui.composer.queued.size() == 1);
    CHECK_FALSE(typing.ui.composer.queued.front().steer);
    typing.ui.composer.queued.push_back({"and one more", {}});
    typing = press(std::move(typing), kCtrlB);
    CHECK(typing.ui.composer.queued.front().steer);
    CHECK(typing.ui.composer.queued.back().steer);
    CHECK(typing.s.status.find("your 2 queued messages go in now") != std::string::npos);
}

TEST_CASE("background: the palette row does the same, and says so when there's nothing") {
    install_stub_deps();
    Model m = running_call("task", {{"prompt", "map the auth flow"},
                                    {"display_description", "Map the auth flow"}});
    m = send(std::move(m), Msg{MoveToBackground{}});
    CHECK(m.d.detaching.size() == 1);
    CHECK(m.s.status.find("moved to the background \xc2\xb7 ^D to go inside \xc2\xb7 Map the auth flow")
          != std::string::npos);

    Model idle;
    idle = send(std::move(idle), Msg{MoveToBackground{}});
    CHECK(idle.s.status.find("nothing is running") != std::string::npos);
}

TEST_CASE("background: when Ctrl+B can't move what is running, it says why") {
    install_stub_deps();
    // A command that is plainly running, but was started to be killed.
    Model m = press(running_call("shell", {{"command", "npm test"}, {"on_timeout", "kill"}}), kCtrlB);
    CHECK(m.d.detaching.empty());
    CHECK(m.s.status.find("`npm test` can't move") != std::string::npos);
    CHECK(m.s.status.find("nothing is running") == std::string::npos);
    // Some other tool: say what the key is for.
    m = press(running_call("read", {{"path", "a"}}), kCtrlB);
    CHECK(m.s.status.find("only a running command or subagent") != std::string::npos);
    // A second press while the first is still taking effect.
    m = press(press(running_call("shell", {{"command", "npm test"}}), kCtrlB), kCtrlB);
    CHECK(m.d.detaching.size() == 1);
    CHECK(m.s.status.find("already moving") != std::string::npos);
    // Inside a subagent the key means the one on screen (agents_panel_test
    // moves one); with that one gone from the list, it says so.
    Model inside = running_call("shell", {{"command", "npm test"}});
    inside.ui.agent_view = Model::UI::AgentView{};
    inside = press(std::move(inside), kCtrlB);
    CHECK(inside.d.detaching.empty());
    CHECK(inside.s.status.find("no longer in the list") != std::string::npos);
}

TEST_CASE("background: with nothing to move, Ctrl+B says so and sends nothing") {
    install_stub_deps();
    Model m;
    m.ui.composer.text = "run it again";
    m = press(std::move(m), kCtrlB);
    CHECK(m.d.detaching.empty());
    CHECK_FALSE(m.ui.composer.loop_armed);
    CHECK(m.ui.composer.text == "run it again");
    CHECK(m.d.current.messages.empty());
    CHECK(m.s.status.find("nothing is running") != std::string::npos);
}

// ── /loop: send a message again after every turn ───────────────────────────

namespace {
Model loop_ready_model() {
    Model m;
    m.d.current.id = ThreadId{"t-loop"};
    m.d.model_id   = ModelId{"claude-opus-4-5"};
    no_refresh_probe(m);
    return m;
}
}  // namespace

TEST_CASE("loop: /loop <message> sends the message and keeps it armed") {
    install_stub_deps();
    Model m = loop_ready_model();
    m.ui.composer.text = "/loop fix the next failing test";
    m = send(std::move(m), Msg{ComposerSubmit{}});
    CHECK(m.ui.composer.looping());
    CHECK(m.ui.composer.loop_text == "fix the next failing test");
    CHECK(m.ui.composer.text == "fix the next failing test");   // on show, locked
    REQUIRE_FALSE(m.d.current.messages.empty());
    CHECK(m.d.current.messages.front().text == "fix the next failing test");
    CHECK(m.s.active());

    // Esc stops the turn and the loop with it.
    m = press(std::move(m), kEsc);
    CHECK_FALSE(m.ui.composer.looping());
    CHECK(m.s.is_idle());
}

TEST_CASE("loop: Esc also stops one that is waiting between rounds") {
    install_stub_deps();
    Model m = loop_ready_model();
    m.ui.composer.text = m.ui.composer.loop_text = "go";
    m.ui.composer.loop_armed = true;
    m.ui.composer.loop_iterations = 2;
    m.ui.composer.loop_wait_until_ms = 1;   // backing off
    m = press(std::move(m), kEsc);
    CHECK_FALSE(m.ui.composer.looping());
    CHECK(m.ui.composer.loop_wait_until_ms == 0);   // nothing keeps the clock running
    CHECK(m.s.status.find("loop off") != std::string::npos);
}

TEST_CASE("loop: alone, /loop says how to use it") {
    install_stub_deps();
    Model m = loop_ready_model();
    m.ui.composer.text = "/loop";
    m = send(std::move(m), Msg{ComposerSubmit{}});
    CHECK_FALSE(m.ui.composer.loop_armed);
    CHECK(m.d.current.messages.empty());
    CHECK(m.s.status.find("/loop <message>") != std::string::npos);
}

TEST_CASE("loop: Ctrl+B under a loop moves the command and leaves the loop alone") {
    install_stub_deps();
    Model m = running_call("shell", {{"command", "npm test"}});
    m.ui.composer.text = m.ui.composer.loop_text = "go";
    m.ui.composer.loop_armed = true;
    m = press(std::move(m), kCtrlB);
    CHECK(m.d.detaching.size() == 1);
    CHECK(m.ui.composer.looping());
    CHECK(m.ui.composer.text == "go");
    CHECK(m.ui.composer.queued.empty());   // the looped prompt isn't a draft
}
