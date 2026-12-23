#pragma once
// bg_jobs — background jobs (process_start, or a `shell` call its soft
// timeout kept alive) report their end instead of being polled for.
//
// mcp-cpp asks the host's JobObserver to watch every session it starts
// (ExecRequest::on_end); the host's pump calls back once when the program
// ends. The observer files that report here, keyed by WHO started the job
// (CallContext::reader: empty for the main conversation, a subagent's run
// id inside one). The TUI drains the main conversation's reports through an
// always-on subscription (BackgroundJobDone); a subagent / `xibe run` loop
// drains its own at the top of each turn. A job the model already saw end
// (process_stop, a poll that reported the exit, an immediate exit) is
// forgotten and never reported.
//
// The same state keeps the LIST of jobs, running and recently ended, that
// the ^D panel shows (jobs()), and lets the user stop one (stop_by_user).
// What the model has seen doesn't matter there: a job is listed either way.
//
// Implemented in mcp_tools_bridge.cpp, next to the provider it serves.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <maya/runtime.hpp>

#include "xibe/util/io.hpp"

namespace xibe::tools::bg_jobs {

struct Done {
    std::string        id;        // "proc-N"
    std::string        command;
    std::optional<int> code;      // nullopt: the host couldn't say
    std::int64_t       elapsed_ms = 0;
    std::string        tail;      // newest output, ~2 KB
    std::string        reader;    // who started it (CallContext::reader)
    // A background subagent's report, already written for the model. Set:
    // format_notice returns it as is (id is the run's "sa-…").
    std::string        notice;
    // The thread that started it; empty when no thread did (`xibe run`,
    // mcp-serve). The report waits for that thread if another is open.
    std::string        conversation;
    // The user stopped it (stop_by_user): the model is told, but there is
    // nothing for it to react to.
    bool               by_user = false;
};

// Block until `reader` has a report (or `stop`), then take them all.
[[nodiscard]] std::vector<Done> wait_take(const maya::unlocked& cap, std::stop_token stop,
                                          std::string_view reader);
// Take whatever `reader` has now; never blocks.
[[nodiscard]] std::vector<Done> take(const maya::unlocked& cap, std::string_view reader);

// Jobs `reader` started that it has not seen end: still running, or ended
// with the report not yet taken. A run about to finish checks this so it
// does not end on "tests pass" while the test run is still going.
struct Open {
    std::string id;
    std::string command;
    bool        ended = false;   // finished; the report is waiting in take()
};
[[nodiscard]] std::vector<Open> open_for(const maya::unlocked& cap, std::string_view reader);

// File a finished job's report for `d.reader` (a background subagent's
// end, which no observer watches).
void post(const maya::unlocked& cap, Done d);

// Test seam: file a report as the observer would for an adopted job.
void post_for_test(const maya::unlocked& cap, Done d);

// ── The list the user sees (^D) ──────────────────────────────
struct Job {
    std::string        id;             // "proc-N"
    std::string        command;
    std::string        reader;         // who started it; empty: the main conversation
    std::string        conversation;   // the thread it was started in
    std::string        log;            // its full output on disk; may be empty
    std::chrono::steady_clock::time_point started{};
    std::chrono::steady_clock::time_point ended{};
    bool               running = true;
    bool               by_user = false;   // the user stopped it
    // The model stopped it, or saw it end: it needs no telling.
    bool               let_go = false;
    std::optional<int> code;              // set once ended, when known
    std::string        tail;              // newest output, once ended
    friend bool operator==(const Job&, const Job&) = default;

    // Ended because someone stopped it (a signal, 128+N), not by itself.
    [[nodiscard]] bool stopped() const {
        return !running && (by_user || (let_go && code.value_or(0) >= 128));
    }
    [[nodiscard]] bool failed() const { return !running && !stopped() && code.value_or(0) != 0; }
};
// What a person calls the command: "cd app && CI=1 timeout 60 npm test 2>&1 |
// tail" is "npm test". One line; never empty for a non-blank command.
[[nodiscard]] std::string job_name(std::string_view command);

// Ended jobs kept in the list; the oldest go first.
inline constexpr std::size_t kKeepEnded = 16;

// Every job of this process, oldest first.
[[nodiscard]] std::vector<Job> jobs(const maya::unlocked& cap);
// Block until the list's revision passes `since` or `d` elapses. Returns
// the revision seen.
[[nodiscard]] std::uint64_t wait_jobs_past(const maya::unlocked& cap, std::uint64_t since,
                                           std::chrono::milliseconds d);
// Stop a running job for the user and tell whoever started it. False when it
// isn't running (it ended, or the model stopped it first).
bool stop_by_user(const maya::unlocked& cap, const std::string& id);
// Mark a job as the user's to stop; the entry as it was. nullopt: not running.
[[nodiscard]] std::optional<Job> claim_stop(const maya::unlocked& cap, const std::string& id);
// The newest lines of a job's log, controls stripped and a redrawn line (\r)
// as it last looked. Reads the file, never the session: what the model has
// yet to poll stays its own.
[[nodiscard]] std::vector<std::string> log_tail(Io, const std::string& path, std::size_t lines);
// The same for output already in hand (Job::tail).
[[nodiscard]] std::vector<std::string> last_lines(std::string_view raw, std::size_t lines);

// ── The notice the model reads (pure) ─────────────────────────────────
inline constexpr std::size_t kNoticeMaxBytes = 2048;
inline constexpr int         kNoticeMaxLines = 20;

namespace detail {
// Largest cut <= n that does not split a UTF-8 sequence.
[[nodiscard]] inline std::size_t utf8_floor(std::string_view s, std::size_t n) noexcept {
    if (n >= s.size()) return s.size();
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return n;
}
}  // namespace detail

// "[background] job proc-3 (`npm test`) exited with code 1 after 12.3s;
//  last 20 lines of output:\n…" — at most kNoticeMaxBytes, the output cut to
// its last kNoticeMaxLines lines and then to what fits (newest kept).
[[nodiscard]] inline std::string format_notice(std::string_view id, std::string_view command,
                                               std::optional<int> code,
                                               std::int64_t elapsed_ms,
                                               std::string_view tail) {
    std::string cmd{command.substr(0, detail::utf8_floor(command, 200))};
    if (cmd.size() < command.size()) cmd += "\xe2\x80\xa6";
    for (auto& c : cmd) if (c == '\n' || c == '\r') c = ' ';

    char secs[32];
    std::snprintf(secs, sizeof secs, "%.1fs", static_cast<double>(elapsed_ms) / 1000.0);

    std::string out = "[background] job " + std::string{id} + " (`" + cmd + "`) ";
    out += code ? "exited with code " + std::to_string(*code) : std::string{"ended (exit code unknown)"};
    out += " after ";
    out += secs;

    // Trailing newlines are not lines.
    while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r')) tail.remove_suffix(1);
    if (tail.empty()) {
        out += "; no output.";
        return out;
    }
    // Last N lines.
    std::size_t start = tail.size();
    int lines = 0;
    while (start > 0) {
        const auto nl = tail.rfind('\n', start - 1);
        ++lines;
        if (nl == std::string_view::npos) { start = 0; break; }
        if (lines == kNoticeMaxLines) { start = nl + 1; break; }
        start = nl;
    }
    std::string_view body = tail.substr(start);
    const std::string head = "; last " + std::to_string(std::min(lines, kNoticeMaxLines))
                           + " lines of output:\n";
    const std::string foot = "\n(full output: process_poll " + std::string{id} + ")";
    const std::size_t room = kNoticeMaxBytes > out.size() + head.size() + foot.size()
                           ? kNoticeMaxBytes - out.size() - head.size() - foot.size() : 0;
    if (body.size() > room) {
        std::size_t cut = body.size() - room;
        while (cut < body.size() && (static_cast<unsigned char>(body[cut]) & 0xC0) == 0x80) ++cut;
        body.remove_prefix(cut);
    }
    out += head;
    out += body;
    out += foot;
    if (out.size() > kNoticeMaxBytes) out.resize(detail::utf8_floor(out, kNoticeMaxBytes));
    return out;
}

// The user pressed stop: said once, with nothing to fix or restart.
[[nodiscard]] inline std::string format_stopped(std::string_view id, std::string_view command) {
    std::string cmd{command.substr(0, detail::utf8_floor(command, 200))};
    if (cmd.size() < command.size()) cmd += "\xe2\x80\xa6";
    for (auto& c : cmd) if (c == '\n' || c == '\r') c = ' ';
    return "[background] job " + std::string{id} + " (`" + cmd
         + "`) was stopped by the user. Its session is gone. Don't start it again "
           "unless they ask.";
}

// Is this format_stopped's notice? It is news for the model, not a reason to
// start a turn, however long the notice waited before it was delivered.
[[nodiscard]] inline bool is_user_stop(std::string_view notice) {
    return notice.starts_with("[background] job ")
        && notice.substr(0, notice.find('\n')).contains("`) was stopped by the user. ");
}

[[nodiscard]] inline std::string format_notice(const Done& d) {
    if (!d.notice.empty()) return d.notice;
    if (d.by_user) return format_stopped(d.id, d.command);
    return format_notice(d.id, d.command, d.code, d.elapsed_ms, d.tail);
}

}  // namespace xibe::tools::bg_jobs
