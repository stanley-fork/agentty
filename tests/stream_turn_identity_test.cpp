// stream_turn_identity_test.cpp — a stream event belongs to ONE request.
//
// The reducer's stream handlers write to "the current turn": the trailing
// assistant message and active_ctx(phase). Exhaustive std::visit dispatch
// proves every event HAS a handler; it does not prove the event belongs to
// the turn that handler writes into. Until stream_seq, the only thing keeping
// a cancelled request's events out of its successor was a cancel-token check
// on the WORKER thread -- check, then send -- which cannot order itself
// against the UI thread's cancel. A worker descheduled between the two could
// deliver into a turn started after the cancel.
//
// The scenario these pin (cancel A, start B, a late completion from A):
//   * B starts once and keeps streaming: A's StreamFinished cannot end it;
//   * A's late text / tool call cannot mutate B, or A's settled message;
//   * A's cancel token stays tripped and B's is a fresh, live one;
// plus the same rule within one turn (a retry supersedes the attempt it
// replaced), the queued-prompt drain firing exactly once, and the
// compatibility rule that UNSTAMPED events (reducer-built, tests) still pass.
//
// Real launch_stream + real reducer, events stamped the way the worker's sink
// stamps them. No network: the stream dep is a stub and Cmds are not run.
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "xibe/runtime/app/cmd_factory.hpp"
#include "xibe/runtime/app/wire_audit.hpp"
#include "xibe/runtime/app/deps.hpp"
#include "xibe/runtime/app/update.hpp"
#include "xibe/runtime/app/update/internal.hpp"
#include "xibe/runtime/model.hpp"
#include "xibe/runtime/msg.hpp"
#include "xibe/store/store.hpp"
#include "agtest.hpp"

using namespace xibe;
namespace cmd = xibe::app::cmd;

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
        .new_thread_id = [] { return ThreadId{"t-identity"}; },
    });
}

Model step(Model m, msg::StreamMsg sm) {
    return app::update(std::move(m), Msg{std::move(sm)}).first;
}

// Open a turn the way submit does: user message, empty assistant
// placeholder, an active phase, then launch_stream mints the request's seq
// and cancel token. Returns the seq the worker would stamp.
StreamSeq begin_turn(Model& m, std::string prompt) {
    Message u;
    u.role = Role::User;
    u.text = std::move(prompt);
    m.d.current.messages.push_back(std::move(u));
    Message a;
    a.role = Role::Assistant;
    m.d.current.messages.push_back(std::move(a));
    m.s.phase = phase::Streaming{phase::Active{}};
    (void)cmd::launch_stream(m);
    const auto* ctx = active_ctx(m.s.phase);
    REQUIRE(ctx != nullptr);
    REQUIRE(ctx->stream_seq != 0);
    return ctx->stream_seq;
}

// Everything a message has shown or will show: settled + revealed + buffered.
std::string all_text(const Message& msg) {
    return msg.text + msg.streaming_text + msg.pending_stream;
}

Model fresh() {
    Model m;
    m.d.current.id = ThreadId{"t-identity"};
    m.d.model_id   = ModelId{"claude-opus-4-5"};
    return m;
}

}  // namespace

TEST_CASE("stream identity: cancel A, start B, late completion from A") {
    install_stub_deps();
    Model m = fresh();

    const StreamSeq a_seq = begin_turn(m, "question A");
    const auto a_token = active_ctx(m.s.phase)->cancel;
    m = step(std::move(m), StreamTextDelta{"A says hi", a_seq});
    const std::size_t a_index = m.d.current.messages.size() - 1;

    m = step(std::move(m), CancelStream{});
    REQUIRE(m.s.is_idle());
    CHECK_MESSAGE(a_token->is_cancelled(), "Esc trips A's token: its worker unblocks");
    const std::string a_settled = all_text(m.d.current.messages[a_index]);

    const StreamSeq b_seq = begin_turn(m, "question B");
    CHECK(b_seq != a_seq);
    const auto b_token = active_ctx(m.s.phase)->cancel;
    CHECK_MESSAGE(b_token != a_token, "B runs on its own token");
    CHECK_FALSE(b_token->is_cancelled());
    CHECK_MESSAGE(a_token->is_cancelled(), "A's token stays tripped");

    // A's worker passed its cancel check before the Esc and sends now.
    m = step(std::move(m), StreamTextDelta{"A-late", a_seq});
    m = step(std::move(m), StreamToolUseStart{ToolCallId{"a-tool"}, ToolName{"shell"}, a_seq});
    m = step(std::move(m), StreamUsage{.input_tokens = 999, .stream_seq = a_seq});
    m = step(std::move(m), StreamFinished{StopReason::EndTurn, a_seq});

    const Message& b = m.d.current.messages.back();
    CHECK_MESSAGE(all_text(b).find("A-late") == std::string::npos,
                  "A's late text must not land in B's reply");
    CHECK_MESSAGE(b.tool_calls.empty(), "A's late tool call must not land in B");
    CHECK_MESSAGE(m.s.is_streaming(),
                  "A's late StreamFinished must not end B (B starts, and runs, once)");
    REQUIRE(active_ctx(m.s.phase) != nullptr);
    CHECK(active_ctx(m.s.phase)->stream_seq == b_seq);
    CHECK_MESSAGE(all_text(m.d.current.messages[a_index]) == a_settled,
                  "A's settled message is not reopened by its own late events");

    // B's own events still land, and B finishes normally.
    m = step(std::move(m), StreamTextDelta{"B answers", b_seq});
    CHECK(all_text(m.d.current.messages.back()).find("B answers") != std::string::npos);
    m = step(std::move(m), StreamFinished{StopReason::EndTurn, b_seq});
    CHECK(m.s.is_idle());
}

TEST_CASE("stream identity: a late event after cancel cannot reopen the turn") {
    install_stub_deps();
    Model m = fresh();
    const StreamSeq seq = begin_turn(m, "q");
    m = step(std::move(m), StreamTextDelta{"partial", seq});
    m = step(std::move(m), CancelStream{});
    const std::string settled = all_text(m.d.current.messages.back());

    m = step(std::move(m), StreamTextDelta{" late", seq});
    m = step(std::move(m), StreamFinished{StopReason::EndTurn, seq});
    CHECK(all_text(m.d.current.messages.back()) == settled);
    CHECK(m.s.is_idle());
}

TEST_CASE("stream identity: a relaunch supersedes the attempt it replaced") {
    install_stub_deps();
    Model m = fresh();
    const StreamSeq first = begin_turn(m, "q");
    const auto first_token = active_ctx(m.s.phase)->cancel;

    (void)cmd::launch_stream(m);   // retry / post-tool continuation
    const StreamSeq second = active_ctx(m.s.phase)->stream_seq;
    CHECK(second != first);
    CHECK_MESSAGE(first_token->is_cancelled(), "the relaunch trips the old attempt's token");

    m = step(std::move(m), StreamTextDelta{"old attempt", first});
    m = step(std::move(m), StreamFinished{StopReason::EndTurn, first});
    CHECK(all_text(m.d.current.messages.back()).find("old attempt") == std::string::npos);
    CHECK(m.s.is_streaming());

    m = step(std::move(m), StreamTextDelta{"new attempt", second});
    CHECK(all_text(m.d.current.messages.back()).find("new attempt") != std::string::npos);
}

TEST_CASE("stream identity: a queued prompt starts exactly once") {
    install_stub_deps();
    Model m = fresh();
    const StreamSeq seq = begin_turn(m, "first");
    m.ui.composer.queued.push_back({"queued follow-up", {}});

    m = step(std::move(m), StreamTextDelta{"done", seq});
    m = step(std::move(m), StreamFinished{StopReason::EndTurn, seq});
    // A duplicate terminal from the finished request (a transport that
    // double-fires, or one that slipped past the worker's check).
    m = step(std::move(m), StreamFinished{StopReason::EndTurn, seq});

    int sent = 0;
    for (const auto& msg : m.d.current.messages)
        if (msg.role == Role::User && msg.text == "queued follow-up") ++sent;
    CHECK_MESSAGE(sent == 1, "the queue drains once; a stale terminal can't drain it again");
    CHECK(m.ui.composer.queued.empty());
}

TEST_CASE("stream identity: unstamped events are accepted (reducer-built, tests)") {
    install_stub_deps();
    Model m = fresh();
    (void)begin_turn(m, "q");
    m = step(std::move(m), StreamTextDelta{"unstamped"});
    CHECK(all_text(m.d.current.messages.back()).find("unstamped") != std::string::npos);
}

TEST_CASE("stream identity: Esc keeps the partial reply, marked, with a valid wire") {
    install_stub_deps();
    Model m = fresh();
    const StreamSeq seq = begin_turn(m, "do it");
    m = step(std::move(m), StreamTextDelta{"Let me look at the ", seq});
    // One call whose arguments completed, one still streaming at the Esc.
    m = step(std::move(m), StreamToolUseStart{ToolCallId{"done-args"}, ToolName{"read"}, seq});
    m = step(std::move(m), StreamToolUseDelta{ToolCallId{"done-args"}, R"({"path":"a.txt"})", seq});
    m = step(std::move(m), StreamToolUseEnd{.id = ToolCallId{"done-args"}, .stream_seq = seq});
    m = step(std::move(m), StreamToolUseStart{ToolCallId{"half"}, ToolName{"write"}, seq});
    m = step(std::move(m), StreamToolUseDelta{ToolCallId{"half"}, R"({"file_path":"b.t)", seq});
    const std::size_t idx = m.d.current.messages.size() - 1;

    m = step(std::move(m), CancelStream{});
    REQUIRE(m.s.is_idle());
    REQUIRE(idx < m.d.current.messages.size());
    const auto& a = m.d.current.messages[idx];
    REQUIRE(a.role == Role::Assistant);
    // The text stays, settled, and says it was cut off.
    CHECK(a.text.starts_with("Let me look at the "));
    CHECK(a.text.ends_with(Message::kInterruptedMarker));
    CHECK(a.streaming_text.empty());
    CHECK(a.pending_stream.empty());
    // The half-streamed call is gone; the complete one is settled cancelled.
    REQUIRE(a.tool_calls.size() == 1);
    CHECK(a.tool_calls[0].id.value == "done-args");
    CHECK(a.tool_calls[0].is_terminal());

    // The next request carries the marked text, every tool_use paired.
    const auto wire = cmd::wire_messages_for(m.d.current);
    bool saw = false;
    for (const auto& w : wire)
        if (w.role == Role::Assistant && w.text.find("[interrupted by user]") != std::string::npos)
            saw = true;
    CHECK(saw);
    CHECK(app::cmd::audit_wire(wire).clean());

    // A second Esc (already idle) does not stamp the marker twice.
    m = step(std::move(m), CancelStream{});
    const auto& again = m.d.current.messages[idx].text;
    CHECK(again.find("[interrupted by user]") == again.rfind("[interrupted by user]"));
}

TEST_CASE("stream identity: Esc before any text adds no marker") {
    install_stub_deps();
    Model m = fresh();
    (void)begin_turn(m, "q");
    const auto n = m.d.current.messages.size();
    m = step(std::move(m), CancelStream{});
    // The empty placeholder is dropped; nothing says "interrupted".
    CHECK(m.d.current.messages.size() == n - 1);
    for (const auto& msg : m.d.current.messages)
        CHECK(msg.text.find("[interrupted by user]") == std::string::npos);
}

TEST_CASE("stream identity: Esc while the turn runs a tool trips the token the tool holds") {
    // The stream's end used to drop the turn's cancel handle, so the tool
    // that ran next started with none: Esc settled its card as cancelled
    // and stopped nothing. A shell command ran to its end and a subagent
    // kept working, both shown as cancelled.
    install_stub_deps();
    Model m = fresh();
    m.ui.library.loaded = true;   // loaded, no hooks: the call starts at once
    const StreamSeq seq = begin_turn(m, "read it");
    m = step(std::move(m), StreamToolUseStart{ToolCallId{"t1"}, ToolName{"read"}, seq});
    m = step(std::move(m), StreamToolUseDelta{ToolCallId{"t1"}, R"({"path":"a.txt"})", seq});
    m = step(std::move(m), StreamToolUseEnd{.id = ToolCallId{"t1"}, .stream_seq = seq});
    m = step(std::move(m), StreamFinished{StopReason::ToolUse, seq});

    REQUIRE(m.s.is_executing_tool());
    REQUIRE(m.d.current.messages.back().tool_calls.size() == 1);
    REQUIRE(m.d.current.messages.back().tool_calls[0].is_running());
    const auto* ctx = active_ctx(m.s.phase);
    REQUIRE(ctx != nullptr);
    REQUIRE_MESSAGE(ctx->cancel != nullptr, "a turn running a tool has a cancel handle");
    const auto token = ctx->cancel;   // the one run_tool was given
    CHECK_FALSE(token->is_cancelled());

    m = step(std::move(m), CancelStream{});
    CHECK(m.s.is_idle());
    CHECK_MESSAGE(token->is_cancelled(), "Esc reaches the running tool, not only its card");
    CHECK(m.d.current.messages.back().tool_calls[0].is_terminal());
}

TEST_CASE("stream identity: a tool started on a turn with no handle gets one") {
    // An errored request drops the handle (the retry mints its own); a call
    // that starts in between must still be stoppable.
    install_stub_deps();
    Model m = fresh();
    m.ui.library.loaded = true;
    (void)begin_turn(m, "read it");
    ToolUse tc;
    tc.id   = ToolCallId{"t1"};
    tc.name = ToolName{"read"};
    tc.args = nlohmann::json{{"path", "a.txt"}};
    m.d.current.messages.back().tool_calls.push_back(std::move(tc));
    active_ctx(m.s.phase)->cancel.reset();

    (void)cmd::kick_pending_tools(m);
    REQUIRE(m.s.is_executing_tool());
    REQUIRE(m.d.current.messages.back().tool_calls[0].is_running());
    const auto* ctx = active_ctx(m.s.phase);
    REQUIRE(ctx != nullptr);
    REQUIRE(ctx->cancel != nullptr);
    const auto token = ctx->cancel;
    m = step(std::move(m), CancelStream{});
    CHECK(token->is_cancelled());
}

TEST_CASE("stream identity: stale_stream_event predicate") {
    StreamState s;
    CHECK_FALSE(app::stale_stream_event(s, StreamTextDelta{"x"}));          // unstamped
    CHECK(app::stale_stream_event(s, StreamTextDelta{"x", 7}));             // idle
    CHECK_FALSE(app::stale_stream_event(s, CancelStream{}));                // no identity
    phase::Active a;
    a.stream_seq = 7;
    s.phase = phase::Streaming{std::move(a)};
    CHECK_FALSE(app::stale_stream_event(s, StreamFinished{StopReason::EndTurn, 7}));
    CHECK(app::stale_stream_event(s, StreamFinished{StopReason::EndTurn, 6}));
}
