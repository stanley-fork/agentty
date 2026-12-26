// agent_jobs_race_test — the subagent registry (src/tool/agent_jobs.cpp) under
// the load a fan-out puts on it, for ThreadSanitizer.
//
// Runs stream text and snapshots, an attached caller waits on each, a viewer
// reads each conversation, a panel watcher waits on the whole registry, and a
// thread keeps trying to restart finished runs. Beyond "no race, no deadlock"
// it checks the three things a reader may rely on:
//
//   * a viewer's text only ever grows, and is always a prefix of what the run
//     wrote (the streamed tail is kept apart from the snapshot it continues:
//     a tail on the wrong snapshot would repeat or drop words);
//   * an attached caller reads ITS run's report, even when the same id is
//     restarted the instant the run ends;
//   * a stop ends every watcher's wait at once.

#include "xibe/tool/agent_jobs.hpp"
#include "xibe/tool/bg_wait.hpp"
#include "agtest_cap.hpp"

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace aj = xibe::tools::agent_jobs;
using namespace std::chrono_literals;
using xibe::Message;
using xibe::Role;

// A Message's id comes from the store (persistence.cpp), which this narrow
// build leaves out. Any unique string will do here.
namespace xibe {
MessageId new_message_id() {
    static std::atomic<unsigned long> next{0};
    return MessageId{"m" + std::to_string(next.fetch_add(1, std::memory_order_relaxed))};
}
}  // namespace xibe

namespace {

std::atomic<int> g_failures{0};
void fail(const char* what) {
    std::printf("  FAIL: %s\n", what);
    g_failures.fetch_add(1);
}

constexpr int kRuns   = 6;     // a fan-out's width
constexpr int kTokens = 600;   // per run
constexpr int kEvery  = 25;    // tokens between snapshots

std::string token(int i) { return std::to_string(i) + " "; }

// Everything run `r` will ever say.
std::string script() {
    std::string s;
    for (int i = 0; i < kTokens; ++i) s += token(i);
    return s;
}

void fan_out() {
    std::printf("--- fan-out: %d runs streaming, each waited on and viewed ---\n", kRuns);
    const auto& cap = agtest::cap();
    aj::reset_for_test(cap);
    const std::string all = script();
    std::barrier sync(kRuns * 3 + 2);
    std::stop_source quit;
    std::atomic<int> reports{0}, views{0}, restarts_refused{0}, restarted{0};
    std::vector<std::jthread> ts;

    for (int r = 0; r < kRuns; ++r) {
        const std::string id = "sa-" + std::to_string(r);
        aj::Info info; info.id = id; info.agent_type = "explorer"; info.title = "t";
        // Awaited from its first instant, as an attached task's run is.
        if (!aj::begin_awaited(cap, info, static_cast<std::size_t>(-1)).stop)
            fail("a new run was refused");

        // The run: tokens to the view as they arrive, a snapshot now and then.
        ts.emplace_back([&, id, r] {
            const auto& c = agtest::cap();
            sync.arrive_and_wait();
            std::string said;
            for (int i = 0; i < kTokens; ++i) {
                if (i % kEvery == 0) {
                    Message m; m.role = Role::Assistant; m.streaming_text = said;
                    aj::set_transcript_live(c, id, {m});
                    aj::set_feed(c, id, "turn " + std::to_string(i), {});
                }
                said += token(i);
                aj::append_live(c, id, token(i), false);
                if (i % 97 == 0) (void)aj::steer(c, id, aj::From::User, "note");
                if (i % 101 == 0) (void)aj::take_unread(c, id);
            }
            Message m; m.role = Role::Assistant; m.text = said;
            aj::set_transcript(c, id, {m});
            aj::finish(c, id, aj::State::Done, "report of " + std::to_string(r));
        });

        // Its attached caller: reads the report when the run ends.
        ts.emplace_back([&, id, r] {
            const auto& c = agtest::cap();
            const aj::Awaiting awaiting{c, id, aj::Awaiting::adopt};
            sync.arrive_and_wait();
            std::uint64_t seen = static_cast<std::uint64_t>(-1);
            for (;;) {
                auto moved = aj::find_if_moved(c, id, seen);
                if (moved.gone) { fail("an awaited run was dropped"); return; }
                if (moved.info) {
                    seen = moved.info->rev;
                    if (moved.info->state != aj::State::Running) {
                        // (Messages it never read are appended to it.)
                        if (!moved.info->report.starts_with("report of " + std::to_string(r)))
                            fail("a caller read another run's report");
                        reports.fetch_add(1);
                        return;
                    }
                }
                aj::wait_moved(c, {}, id, seen, 100ms);
            }
        });

        // Someone looking at its conversation.
        ts.emplace_back([&, id] {
            const auto& c = agtest::cap();
            sync.arrive_and_wait();
            std::uint64_t sent = static_cast<std::uint64_t>(-2), woke = 0;
            bool live = true;
            std::size_t longest = 0;
            while (live) {
                if (auto t = aj::transcript_since(c, id, sent, live)) {
                    sent = t->rev;
                    live = t->live;
                    if (t->gone) break;
                    if (!t->messages.empty()) {
                        const Message& m = t->messages.back();
                        const std::string& shown = m.text.empty() ? m.streaming_text : m.text;
                        if (all.compare(0, shown.size(), shown) != 0)
                            fail("a viewer saw words the run never wrote in that order");
                        if (shown.size() < longest) fail("a viewer's text went backwards");
                        longest = shown.size();
                    }
                    views.fetch_add(1);
                }
                woke = aj::wait_view_past(c, quit.get_token(), woke, 200ms);
            }
            if (longest != all.size()) fail("a viewer never saw the whole reply");
        });
    }

    // The Agents panel's watcher, for as long as the app runs.
    ts.emplace_back([&] {
        const auto& c = agtest::cap();
        sync.arrive_and_wait();
        std::uint64_t seen = 0;
        while (!quit.stop_requested()) {
            seen = aj::wait_past(c, quit.get_token(), seen, 30s);
            (void)aj::list(c);
        }
    });

    // The user carrying a finished run on the instant it ends. While its
    // caller hasn't read the report, that must be refused.
    ts.emplace_back([&] {
        const auto& c = agtest::cap();
        sync.arrive_and_wait();
        while (reports.load() < kRuns) {
            for (int r = 0; r < kRuns; ++r) {
                const std::string id = "sa-" + std::to_string(r);
                const auto info = aj::find(c, id);
                if (!info || info->state == aj::State::Running) continue;
                aj::Info again; again.id = id; again.agent_type = "explorer";
                if (aj::begin(c, again)) {
                    restarted.fetch_add(1);
                    aj::finish(c, id, aj::State::Done, "a follow-up's report");
                } else {
                    restarts_refused.fetch_add(1);
                }
            }
            std::this_thread::yield();
        }
    });

    // Callers and viewers end by themselves; then the stop must end the
    // watcher's 30 s wait at once.
    for (std::size_t i = 0; i + 2 < ts.size(); ++i) ts[i].join();
    ts[ts.size() - 1].join();
    const auto t0 = std::chrono::steady_clock::now();
    quit.request_stop();
    ts[ts.size() - 2].join();
    if (std::chrono::steady_clock::now() - t0 > 5s) fail("a stop did not end the watcher's wait");

    std::printf("  %d reports read, %d view updates, restarts: %d refused while awaited, %d after\n",
                reports.load(), views.load(), restarts_refused.load(), restarted.load());
    if (reports.load() != kRuns) fail("a caller never got its report");
}

}  // namespace

int main() {
    std::printf("=== agent_jobs_race_test (run me under TSan) ===\n");
    for (int round = 0; round < 3; ++round) fan_out();
    if (g_failures.load()) {
        std::printf("FAILED (%d)\n", g_failures.load());
        return 1;
    }
    std::printf("PASS (no races)\n");
    return 0;
}
