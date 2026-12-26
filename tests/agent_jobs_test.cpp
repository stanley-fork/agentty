// agent_jobs_test — background subagents and steering (#156).
//
// Drives the REAL `task` tool and XibeSubagentRunner with a scripted stream,
// in a host that delivers background reports (the TUI's role), and checks:
//
//   A. the registry: steer/read/finish/stop/background, row order, notes.
//   B. task(background) returns at once with an id; a steer sent with
//      task(session_id, prompt) reaches the run at its next turn, even one
//      that was about to end; the report arrives in the bg_jobs inbox.
//   C. an attached run moved to the background returns its call at once and
//      still reports.
//   D. task(session_id, stop) stops a running agent; its report says so.
//   E. a fifth background agent is refused with the running ids.
//   F. a host that can't deliver runs `background` attached.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <thread>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "xibe/provider/selection.hpp"
#include "xibe/provider/stream_epilogue.hpp"
#include "xibe/provider/anthropic/transport.hpp"
#include "xibe/runtime/msg.hpp"
#include "xibe/tool/agent_jobs.hpp"
#include "xibe/tool/bg_jobs.hpp"
#include "xibe/tool/bg_wait.hpp"
#include "xibe/tool/mcp_tools_bridge.hpp"
#include "xibe/tool/registry.hpp"
#include "xibe/tool/subagent.hpp"
#include "xibe/tool/tool.hpp"
#include "agtest_cap.hpp"

using nlohmann::json;
using namespace xibe;
namespace aj = xibe::tools::agent_jobs;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

int g_checks = 0;
int g_fails  = 0;

void check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) std::printf("ok:   %s\n", what.c_str());
    else  { std::printf("FAIL: %s\n", what.c_str()); ++g_fails; }
}

bool has(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

struct TaskOut { std::string text; bool is_error = false; };

TaskOut call_task(const json& args) {
    const auto td = tool::DynamicDispatch::resolve("task");
    if (!td) return {"[task tool missing]", true};
    auto r = tool::DynamicDispatch::execute_with(agtest::cap(), td, "task", args, {});
    if (!r) return {r.error().detail, true};
    return {r->text, false};
}

std::string id_of(const std::string& out) {
    const auto p = out.rfind("\nsession_id: ");
    if (p == std::string::npos) return {};
    std::string id = out.substr(p + 13);
    return id.substr(0, id.find_first_of("\n "));
}

using Script = std::function<void(int turn, const provider::Request&, const provider::EventSink&)>;

void install(Script script) {
    auto counter = std::make_shared<std::atomic<int>>(0);
    tools::subagent::Config cfg;
    cfg.auth  = auth::ApiKeyHeader{"sk-test-not-real"};
    cfg.model = "test-model";
    cfg.stream = [counter, script](const maya::unlocked&, provider::Request req,
                                   provider::EventSink sink) {
        const int turn = counter->fetch_add(1);
        provider::StreamResult result;
        provider::EventSink recording = [&](Msg m) {
            if (auto* sm = std::get_if<msg::StreamMsg>(&m))
                if (auto* f = std::get_if<StreamFinished>(sm)) {
                    result.end  = provider::StreamEnd::AlreadyTerminated;
                    result.stop = f->stop_reason;
                }
            sink(std::move(m));
        };
        script(turn, req, recording);
        return result;
    };
    tools::subagent::install(std::move(cfg));
}

void say(const provider::EventSink& sink, const std::string& t) {
    sink(Msg{msg::StreamMsg{StreamTextDelta{t}}});
    sink(Msg{msg::StreamMsg{StreamFinished{StopReason::EndTurn}}});
}

// Bounded: a scripted turn that waits on the test never hangs the suite.
bool wait_for(const std::atomic<bool>& flag, std::chrono::milliseconds d = 10s) {
    const auto until = std::chrono::steady_clock::now() + d;
    while (!flag.load()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

std::string last_user(const provider::Request& req) {
    for (auto it = req.messages.rbegin(); it != req.messages.rend(); ++it)
        if (it->role == Role::User) return it->text;
    return {};
}

// The main conversation's next report for `id`, within `d`. Reports for
// other runs that turn up meanwhile are kept for their own call.
std::vector<tools::bg_jobs::Done>& stash() {
    static std::vector<tools::bg_jobs::Done> s;
    return s;
}
std::string report_for(const std::string& id, std::chrono::milliseconds d = 15s) {
    const auto until = std::chrono::steady_clock::now() + d;
    while (true) {
        for (auto& r : tools::bg_jobs::take(agtest::cap(), "")) stash().push_back(std::move(r));
        for (auto it = stash().begin(); it != stash().end(); ++it)
            if (it->id == id) {
                std::string n = tools::bg_jobs::format_notice(*it);
                stash().erase(it);
                return n;
            }
        if (std::chrono::steady_clock::now() >= until) return {};
        std::this_thread::sleep_for(10ms);
    }
}

bool wait_state(const std::string& id, aj::State s, std::chrono::milliseconds d = 15s) {
    const auto until = std::chrono::steady_clock::now() + d;
    while (std::chrono::steady_clock::now() < until) {
        if (auto i = aj::find(agtest::cap(), id); i && i->state == s) return true;
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

}  // namespace

int main() {
    {
        std::error_code ec;
        const auto dir = fs::temp_directory_path(ec) / ("xibe-agent-jobs-" + std::to_string(::getpid()));
        fs::create_directories(dir, ec);
        if (!ec) fs::current_path(dir, ec);
    }
    {
        provider::Selection sel;
        sel.kind = provider::Kind::OpenAI;
        provider::select(::xibe::IoAccess::grant(), sel);
    }
    const auto& cap = agtest::cap();

    // ── A. The registry ─────────────────────────────────────────────────
    {
        aj::reset_for_test(cap);
        aj::Info a; a.id = "sa-a"; a.agent_type = "explorer"; a.title = "map it";
        a.background = true;
        auto tok_opt = aj::begin(cap, a);
        check(tok_opt.has_value(), "A: a new run is claimed");
        check(!aj::begin(cap, a).has_value(), "A: a second run of the same id is refused");
        auto tok = tok_opt.value_or(std::stop_token{});
        check(aj::steer(cap, "sa-a", aj::From::User, "look at auth too") == aj::Sent::Ok,
              "A: a running agent takes a message");
        check(aj::has_unread(cap, "sa-a"), "A: the message waits unread");
        auto got = aj::take_unread(cap, "sa-a");
        check(got.size() == 1 && got[0].text == "look at auth too", "A: the run reads it once");
        check(!aj::has_unread(cap, "sa-a") && aj::take_unread(cap, "sa-a").empty(),
              "A: then it's read");
        check(has(aj::format_notes(got), "Message from the user"), "A: the run is told who sent it");
        check(aj::running_in_background(cap) == 1, "A: one background agent counted");
        check(aj::stop(cap, "sa-a") && tok.stop_requested(), "A: stop trips the run's token");
        aj::finish(cap, "sa-a", aj::State::Stopped, "partial");
        check(aj::steer(cap, "sa-a", aj::From::User, "x") == aj::Sent::Ended,
              "A: a finished agent refuses messages");
        check(aj::steer(cap, "sa-none", aj::From::User, "x") == aj::Sent::Unknown,
              "A: an unknown id is unknown");
        check(!aj::stop(cap, "sa-a"), "A: stopping a finished agent is a no-op");

        aj::Info b; b.id = "sa-b"; b.agent_type = "coder";
        (void)aj::begin(cap, b);
        check(aj::move_to_background(cap, "sa-b"), "A: an attached run can be moved to the background");
        check(!aj::move_to_background(cap, "sa-b"), "A: only once");
        const auto rev = aj::revision(cap);
        aj::set_feed(cap, "sa-b", "\xe2\x97\x86 coder \xc2\xb7 turn 1/80", {});
        check(aj::revision(cap) > rev, "A: a feed update bumps the revision");
        check(aj::wait_past(cap, rev, 1ms) > rev, "A: wait_past sees it");

        // What a waiting task call polls on every wake: a copy only when the
        // entry itself moved, so other runs' tokens cost it nothing.
        auto m0 = aj::find_if_moved(cap, "sa-b", static_cast<std::uint64_t>(-1));
        check(!m0.gone && m0.info && m0.info->feed.find("turn 1/80") != std::string::npos,
              "A: the first look copies the entry");
        const auto seen = m0.info ? m0.info->rev : 0;
        auto m1 = aj::find_if_moved(cap, "sa-b", seen);
        check(!m1.gone && !m1.info, "A: an unchanged entry isn't copied");
        aj::set_feed(cap, "sa-b", "\xe2\x97\x86 coder \xc2\xb7 turn 2/80", {});
        auto m2 = aj::find_if_moved(cap, "sa-b", seen);
        check(m2.info && m2.info->feed.find("turn 2/80") != std::string::npos,
              "A: a changed one is");
        check(aj::find_if_moved(cap, "sa-nope", 0).gone, "A: an unknown id is gone");

        // What the agent view polls: a copy only when something it shows moved.
        aj::set_transcript(cap, "sa-b", {});
        auto t0 = aj::transcript_since(cap, "sa-b", static_cast<std::uint64_t>(-2), true);
        check(t0 && t0->live && !t0->gone, "A: the first poll answers");
        check(!aj::transcript_since(cap, "sa-b", t0->rev, true), "A: an unchanged transcript isn't copied");
        aj::set_feed(cap, "sa-b", "more feed", {});
        check(!aj::transcript_since(cap, "sa-b", t0->rev, true), "A: ... nor after a feed-only change");
        (void)aj::steer(cap, "sa-b", aj::From::User, "QUEUED");
        auto t1 = aj::transcript_since(cap, "sa-b", t0->rev, true);
        check(t1 && t1->queued.size() == 1, "A: a message sent to it shows as queued at once");
        (void)aj::take_unread(cap, "sa-b");
        auto t2 = aj::transcript_since(cap, "sa-b", t1 ? t1->rev : 0, true);
        check(t2 && t2->queued.empty(), "A: ... and leaves the queue once the run reads it");
        auto ended = aj::finish_and_get(cap, "sa-b", aj::State::Done, "r");
        check(ended && ended->background && ended->state == aj::State::Done,
              "A: finish_and_get says, in the same step, that it was in the background");
        auto t3 = aj::transcript_since(cap, "sa-b", t2 ? t2->rev : 0, true);
        check(t3 && !t3->live, "A: a viewer hears it stopped being live");
        aj::reset_for_test(cap);
        auto t4 = aj::transcript_since(cap, "sa-b", t3 ? t3->rev : 0, false);
        check(t4 && t4->gone, "A: a dropped agent is reported gone, not silently kept live");
        aj::reset_for_test(cap);
        check(aj::list(cap).empty(), "A: reset clears");

        // A message that lands after the run's last look is never dropped:
        // ending folds it into the report, in the same step.
        aj::Info c; c.id = "sa-c"; c.agent_type = "general";
        (void)aj::begin(cap, c);
        check(aj::steer(cap, "sa-c", aj::From::User, "LATE NOTE") == aj::Sent::Ok,
              "A: the late message is accepted");
        auto fin = aj::finish_and_get(cap, "sa-c", aj::State::Done, "report");
        check(fin && has(fin->report, "LATE NOTE") && has(fin->report, "finished before reading"),
              "A: an unread message ends up in the report");
        check(!aj::has_unread(cap, "sa-c"), "A: ... and is no longer unread");

        // Streamed text is a viewer's news and nobody else's. It used to move
        // the registry's revision, so every token of every run woke every
        // thread waiting on the registry (one per attached task).
        aj::reset_for_test(cap);
        aj::Info d; d.id = "sa-d"; d.agent_type = "explorer";
        (void)aj::begin(cap, d);
        Message reply; reply.role = Role::Assistant; reply.streaming_text = "Hello";
        aj::set_transcript_live(cap, "sa-d", {reply});
        const auto card_rev = aj::revision(cap);
        const auto my_rev   = aj::find(cap, "sa-d")->rev;
        const auto view_rev = aj::wait_view_past(cap, {}, 0, 1ms);
        auto v0 = aj::transcript_since(cap, "sa-d", static_cast<std::uint64_t>(-2), true);
        aj::append_live(cap, "sa-d", ", world", false);
        aj::append_live(cap, "sa-d", "hm", true);
        check(aj::revision(cap) == card_rev, "A: streamed text doesn't move the registry's revision");
        check(aj::find(cap, "sa-d")->rev == my_rev, "A: ... nor the run's own card");
        {
            const auto t0 = std::chrono::steady_clock::now();
            aj::wait_moved(cap, {}, "sa-d", my_rev, 60ms);
            check(std::chrono::steady_clock::now() - t0 >= 50ms,
                  "A: a task call waiting on the run sleeps through it");
        }
        check(aj::wait_view_past(cap, {}, view_rev, 1ms) > view_rev, "A: a viewer is woken by it");
        auto v1 = aj::transcript_since(cap, "sa-d", v0 ? v0->rev : 0, true);
        check(v1 && !v1->messages.empty() && v1->messages.back().streaming_text == "Hello, world"
                 && v1->messages.back().thinking == "hm",
              "A: ... and reads the words after the snapshot");
        check(!aj::transcript_since(cap, "sa-d", v1 ? v1->rev : 0, true),
              "A: ... once: unchanged text isn't copied again");
        reply.streaming_text = "Hello, world!";
        aj::set_transcript_live(cap, "sa-d", {reply});
        auto v2 = aj::transcript_since(cap, "sa-d", v1 ? v1->rev : 0, true);
        check(v2 && v2->messages.back().streaming_text == "Hello, world!",
              "A: a new snapshot replaces the tail instead of repeating it");
        aj::set_transcript(cap, "sa-d", {reply});
        aj::append_live(cap, "sa-d", "LATE", false);
        auto v3 = aj::transcript_since(cap, "sa-d", static_cast<std::uint64_t>(-2), true);
        check(v3 && v3->messages.back().streaming_text == "Hello, world!",
              "A: text for a reply that is no longer streaming is not shown");
        {
            // A wait on a run ends the moment that run's card moves, and a
            // stop ends any of these waits at once.
            const auto rev_d = aj::find(cap, "sa-d")->rev;
            std::jthread mover([] {
                std::this_thread::sleep_for(20ms);
                aj::set_feed(agtest::cap(), "sa-d", "turn 2", {});
            });
            const auto t0 = std::chrono::steady_clock::now();
            aj::wait_moved(cap, {}, "sa-d", rev_d, 10s);
            check(std::chrono::steady_clock::now() - t0 < 5s, "A: its own change ends the wait");
            mover.join();
            std::stop_source quit;
            std::jthread stopper([&quit] {
                std::this_thread::sleep_for(20ms);
                quit.request_stop();
            });
            const auto t1 = std::chrono::steady_clock::now();
            (void)aj::wait_past(cap, quit.get_token(), aj::revision(cap), 10s);
            (void)aj::wait_view_past(cap, quit.get_token(), aj::wait_view_past(cap, {}, 0, 1ms), 10s);
            check(std::chrono::steady_clock::now() - t1 < 5s, "A: a stop ends the watchers' waits at once");
        }

        // A report its caller hasn't read yet is not replaced by a new run of
        // the same id (the user carrying it on in that instant), nor dropped.
        aj::finish(cap, "sa-d", aj::State::Done, "THE REPORT");
        {
            const aj::Awaiting waiting{cap, "sa-d"};
            aj::Info again; again.id = "sa-d"; again.agent_type = "explorer";
            check(!aj::begin(cap, again).has_value(),
                  "A: a run whose report is still being read is not restarted over it");
            const auto kept = aj::find(cap, "sa-d");
            check(kept && kept->report == "THE REPORT", "A: ... and the report is still there");
        }
        aj::Info again; again.id = "sa-d"; again.agent_type = "explorer";
        check(aj::begin(cap, again).has_value(), "A: once it has been read, the run can be carried on");

        // A run started for a caller that waits on it is awaited from its
        // first instant: ending at once, it still cannot be started over.
        // A follow-up waits for the reader instead of being turned away.
        aj::reset_for_test(cap);
        {
            aj::Info first; first.id = "sa-e"; first.agent_type = "explorer";
            check(aj::begin_awaited(cap, first, 4).stop.has_value(), "A: an awaited run starts");
            aj::finish(cap, "sa-e", aj::State::Done, "FIRST");
            check(!aj::begin(cap, first).has_value(),
                  "A: a run that ended before its caller looked is not started over");
            check(!aj::wait_read(cap, {}, "sa-e", 20ms), "A: unread, a follow-up keeps waiting");
            std::stop_source quit;
            quit.request_stop();
            const auto t2 = std::chrono::steady_clock::now();
            check(!aj::wait_read(cap, quit.get_token(), "sa-e", 10s)
                  && std::chrono::steady_clock::now() - t2 < 5s,
                  "A: ... until it is cancelled");
            std::atomic<bool> read_first{false};
            std::jthread reader([&read_first] {
                const aj::Awaiting mine{agtest::cap(), "sa-e", aj::Awaiting::adopt};
                std::this_thread::sleep_for(20ms);
                const auto got = aj::find(agtest::cap(), "sa-e");
                read_first = got && got->report == "FIRST";
            });
            const auto t3 = std::chrono::steady_clock::now();
            check(aj::wait_read(cap, {}, "sa-e", 10s)
                  && std::chrono::steady_clock::now() - t3 < 5s,
                  "A: ... and goes on the moment the report has been read");
            reader.join();
            check(read_first, "A: the caller read the report it waited for");
            check(aj::begin(cap, first).has_value(), "A: ... to start the next run");
            check(aj::wait_read(cap, {}, "sa-e", 10s), "A: a running run is nothing to wait out");
            check(aj::wait_read(cap, {}, "sa-none", 10s), "A: nor is one that is gone");
        }
        aj::reset_for_test(cap);
        aj::reset_for_test(cap);
    }

    aj::set_host_delivers(cap, true);

    // ── B. Background start + steer, including a run about to finish ────
    {
        aj::reset_for_test(cap);
        std::atomic<bool> in_turn{false};
        std::atomic<bool> steered{false};
        std::atomic<bool> saw_steer{false};
        install([&](int turn, const provider::Request& req, const provider::EventSink& sink) {
            if (turn == 0) {
                in_turn = true;
                (void)wait_for(steered);
                say(sink, "first draft, written before the message was read");
                return;
            }
            const bool got = has(last_user(req), "STEER-TOKEN");
            saw_steer = got;
            say(sink, got ? "FINAL: covered the refresh path too" : "FINAL: missed it");
        });
        const auto t0 = std::chrono::steady_clock::now();
        auto start = call_task({{"prompt", "map the auth flow"}, {"agent_type", "explorer"},
                                {"background", true},
                                {"display_description", "Map the auth flow"}});
        const auto took = std::chrono::steady_clock::now() - t0;
        const std::string id = id_of(start.text);
        check(!start.is_error && start.text.starts_with("Started sa-"),
              "B: background start returns at once: " + start.text.substr(0, 60));
        check(took < 5s, "B: ... without waiting for the run");
        check(!id.empty(), "B: ... and names its session_id");
        auto info = aj::find(cap, id);
        check(info && info->background && info->title == "Map the auth flow",
              "B: it is listed as a background agent with its label");

        // Sent while its first completion is streaming, the case that used
        // to be lost: that completion ends the run with a final answer.
        check(wait_for(in_turn), "B: the run is in its first completion");
        auto sent = call_task({{"session_id", id}, {"prompt", "STEER-TOKEN also check refresh"}});
        check(!sent.is_error && sent.text.starts_with("Sent to " + id),
              "B: task(session_id, prompt) on a running agent sends a message");
        steered = true;
        const std::string rep = report_for(id);
        check(saw_steer.load(), "B: the run read the message before it ended");
        check(has(rep, "[background] subagent " + id) && has(rep, "finished"),
              "B: the report arrives in the inbox");
        check(has(rep, "covered the refresh path"), "B: ... with the steered answer");
        info = aj::find(cap, id);
        check(info && info->state == aj::State::Done && info->notes.size() == 1
                  && info->notes[0].read && info->notes[0].from == aj::From::Agent,
              "B: the registry keeps the run as done, with its delivered message");

        auto late = call_task({{"session_id", id}, {"prompt", "one more thing"}});
        check(!has(late.text, "Sent to"), "B: a finished agent is resumed, not messaged");
    }

    // ── C. Attached, then moved to the background ───────────────────────
    {
        aj::reset_for_test(cap);
        std::atomic<bool> release{false};
        install([&](int, const provider::Request&, const provider::EventSink& sink) {
            (void)wait_for(release);
            say(sink, "FINAL: attached work done");
        });
        std::string id;
        std::thread mover([&] {
            maya::thread_root([&](const maya::unlocked& c) {
                const auto until = std::chrono::steady_clock::now() + 10s;
                while (std::chrono::steady_clock::now() < until) {
                    for (const auto& i : aj::list(c))
                        if (i.state == aj::State::Running && !i.background) {
                            id = i.id;
                            (void)aj::move_to_background(c, i.id);
                            return;
                        }
                    std::this_thread::sleep_for(5ms);
                }
            });
        });
        auto out = call_task({{"prompt", "long job"}, {"agent_type", "coder"}});
        mover.join();
        check(!out.is_error && out.text.starts_with("The user moved " + id),
              "C: moving an attached agent returns its call: " + out.text.substr(0, 50));
        release = true;
        const std::string rep = report_for(id);
        check(has(rep, "attached work done"), "C: ... and its report still arrives");
    }

    // ── D. Stop ─────────────────────────────────────────────────────────
    {
        aj::reset_for_test(cap);
        std::atomic<bool> release{false};
        install([&](int, const provider::Request&, const provider::EventSink& sink) {
            (void)wait_for(release);
            say(sink, "FINAL: what I had");
        });
        auto start = call_task({{"prompt", "slow"}, {"background", true}});
        const std::string id = id_of(start.text);
        auto stop = call_task({{"session_id", id}, {"stop", true}});
        check(!stop.is_error && stop.text.starts_with("Stopping " + id), "D: stop is accepted");
        release = true;
        const std::string rep = report_for(id);
        check(has(rep, "was stopped"), "D: the report says it was stopped");
        check(wait_state(id, aj::State::Stopped), "D: the registry shows it stopped");
        auto again = call_task({{"session_id", id}, {"stop", true}});
        check(again.is_error && has(again.text, "already finished"),
              "D: stopping it again explains it already finished");
        auto bare = call_task({{"stop", true}});
        check(bare.is_error && has(bare.text, "session_id"), "D: stop without an id is refused");
    }

    // ── E. The cap ──────────────────────────────────────────────────────
    {
        aj::reset_for_test(cap);
        std::atomic<bool> release{false};
        install([&](int, const provider::Request&, const provider::EventSink& sink) {
            (void)wait_for(release);
            say(sink, "FINAL: ok");
        });
        std::vector<std::string> ids;
        for (std::size_t i = 0; i < aj::kMaxBackground; ++i)
            ids.push_back(id_of(call_task({{"prompt", "job " + std::to_string(i)},
                                           {"background", true}}).text));
        auto fifth = call_task({{"prompt", "one too many"}, {"background", true}});
        check(fifth.is_error && has(fifth.text, "already running") && has(fifth.text, ids[0]),
              "E: a fifth background agent is refused, naming the running ones");
        release = true;
        int reports = 0;
        for (const auto& id : ids) if (!report_for(id).empty()) ++reports;
        check(reports == static_cast<int>(aj::kMaxBackground), "E: all four report");
    }

    // ── E2. The limit holds when the starts arrive together ─────────────────
    // A fan-out of background tasks in one turn: each call used to count
    // the running ones first and register after, so all of them passed.
    {
        aj::reset_for_test(cap);
        constexpr int kStarts = 16;
        std::atomic<int> started{0}, refused{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> ts;
        for (int i = 0; i < kStarts; ++i)
            ts.emplace_back([&, i] {
                while (!go.load()) std::this_thread::yield();
                aj::Info info;
                info.id = "sa-race" + std::to_string(i);
                info.background = true;
                const auto b = aj::begin_limited(agtest::cap(), std::move(info), aj::kMaxBackground);
                if (b.stop) ++started;
                if (b.over_limit) ++refused;
            });
        go = true;
        for (auto& t : ts) t.join();
        check(started.load() == static_cast<int>(aj::kMaxBackground)
                  && refused.load() == kStarts - static_cast<int>(aj::kMaxBackground),
              "E2: sixteen starts at once: four run, twelve are refused ("
                  + std::to_string(started.load()) + " ran)");
        check(aj::running_in_background(cap) == aj::kMaxBackground, "E2: and four are counted");
        // An attached start is not counted against it.
        aj::Info att;
        att.id = "sa-attached";
        check(aj::begin_limited(cap, std::move(att), aj::kMaxBackground).stop.has_value(),
              "E2: an attached run still starts");
    }

    // ── G. The user carries a finished agent on from inside it ────────────
    {
        aj::reset_for_test(cap);
        std::atomic<bool> saw_followup{false};
        install([&](int, const provider::Request& req, const provider::EventSink& sink) {
            const std::string u = last_user(req);
            if (has(u, "FOLLOWUP-TOKEN")) {
                saw_followup = has(u, aj::kUserFollowUpHead);
                say(sink, "FINAL: followed up");
            } else {
                say(sink, "FINAL: first answer");
            }
        });
        auto start = call_task({{"prompt", "Map it"}, {"background", true}});
        const std::string id = id_of(start.text);
        check(!report_for(id).empty(), "G: the first run reports");
        auto info = aj::find(cap, id);
        check(info && info->resumable, "G: a finished main-conversation agent is resumable");
        const std::string why = aj::resume_by_user(cap, id, "FOLLOWUP-TOKEN and the tests?");
        check(why.empty(), "G: resume_by_user accepts it: " + why);
        info = aj::find(cap, id);
        check(info && info->background, "G: ... it carries on in the background");
        const std::string rep = report_for(id);
        check(saw_followup.load(), "G: the run reads the user's message, with its header");
        check(has(rep, "followed up") && has(rep, "went inside it after it finished")
                  && has(rep, "FOLLOWUP-TOKEN"),
              "G: its new report reaches the conversation and says what the user asked");
        check(wait_state(id, aj::State::Done), "G: ... and it's done again");
        const std::string again_running = aj::resume_by_user(cap, "sa-nope", "x");
        check(!again_running.empty(), "G: an unknown agent is refused with a reason");
    }

    // ── H. Inside a working agent: the reply types out as it streams ──────
    {
        aj::reset_for_test(cap);
        std::atomic<bool> started{false}, wrote{false}, release{false};
        install([&](int turn, const provider::Request&, const provider::EventSink& sink) {
            if (turn == 0) {
                started = true;
                (void)wait_for(wrote);
                sink(Msg{msg::StreamMsg{StreamTextDelta{"LIVE-TOKEN half of the answer"}}});
                (void)wait_for(release);
                sink(Msg{msg::StreamMsg{StreamTextDelta{", and the rest"}}});
                sink(Msg{msg::StreamMsg{StreamFinished{StopReason::EndTurn}}});
                return;
            }
            say(sink, "FINAL: done");
        });
        auto start = call_task({{"prompt", "watch me"}, {"background", true}});
        const std::string id = id_of(start.text);
        check(wait_for(started), "H: the run is in its first request");
        // Before a byte: an empty reply in flight, which the view draws as
        // thinking rather than a conversation that stopped.
        auto until = std::chrono::steady_clock::now() + 5s;
        std::optional<aj::Transcript> t;
        while (std::chrono::steady_clock::now() < until) {
            t = aj::transcript(cap, id);
            if (t && t->messages.size() >= 2) break;
            std::this_thread::sleep_for(5ms);
        }
        check(t && t->messages.size() == 2 && t->messages.back().role == Role::Assistant
                  && t->messages.back().text.empty() && t->messages.back().streaming_text.empty(),
              "H: before the first byte the view has an empty reply in flight");
        const std::string live_id = t && !t->messages.empty() ? t->messages.back().id.value : "";
        check(!live_id.empty() && t->messages.front().id.value != live_id,
              "H: every message has its own id (render state is keyed on it)");
        wrote = true;
        until = std::chrono::steady_clock::now() + 5s;
        bool streaming = false;
        while (!streaming && std::chrono::steady_clock::now() < until) {
            if (auto x = aj::transcript(cap, id); x && !x->messages.empty())
                streaming = has(x->messages.back().streaming_text, "LIVE-TOKEN")
                            && x->messages.back().id.value == live_id;
            if (!streaming) std::this_thread::sleep_for(5ms);
        }
        check(streaming, "H: what it is writing shows as it arrives, under the same id");
        release = true;
        (void)report_for(id);
        auto fin = aj::transcript(cap, id);
        bool landed = false;
        if (fin)
            for (const auto& msg : fin->messages)
                if (msg.id.value == live_id)
                    landed = has(msg.text, "and the rest") && msg.streaming_text.empty();
        check(landed, "H: the reply lands as text under the id it streamed with");
        if (!landed && fin)
            for (const auto& msg : fin->messages)
                std::printf("  [%s] role=%d text=%.60s streaming=%.40s\n", msg.id.value.c_str(),
                            static_cast<int>(msg.role), msg.text.c_str(), msg.streaming_text.c_str());
    }

    // ── F. A host that can't deliver ────────────────────────────────────
    {
        aj::reset_for_test(cap);
        aj::set_host_delivers(cap, false);
        install([&](int, const provider::Request&, const provider::EventSink& sink) {
            say(sink, "FINAL: ran attached");
        });
        auto out = call_task({{"prompt", "x"}, {"background", true}});
        check(!out.is_error && has(out.text, "background runs aren't available here")
                  && has(out.text, "ran attached"),
              "F: without a host that delivers, background runs attached and says so");
        check(aj::list(cap).empty(), "F: ... and isn't registered");
    }

    std::printf("\n%d checks, %d failed\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
