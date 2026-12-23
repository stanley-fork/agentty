#pragma once
// xibe::tools::agent_jobs — the live list of subagents the main conversation
// started (#156).
//
// A `task` call used to be one blocking tool call: the parent waited, the user
// waited, and nobody could say anything to the subagent until it was done.
// With a host that can deliver a report later (the TUI), a top-level run lives
// here instead, on a thread of its own:
//
//   * attached   the task call waits for it and relays its progress to the
//                card, exactly as before. The user can move it to the
//                background at any point (Agents panel); the call then
//                returns and the run carries on.
//   * background the call returned at once with the run's id. The report
//                arrives through the background-jobs inbox (bg_jobs.hpp) as a
//                message to the conversation that started it.
//
// Either way the run reads MESSAGES sent to it (the parent agent via
// task(session_id, prompt), the user from the Agents panel) at the top of its
// next turn, and can be stopped by id.
//
// One leaf lock over plain data. The UI reads snapshots (list()) and waits on
// the revision; nothing here calls out while holding the lock.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <maya/runtime.hpp>

#include "xibe/domain/conversation.hpp"

namespace xibe::tools::agent_jobs {

// Background runs at once. A fifth start is refused with a clear reason; the
// model can wait for a report or stop one.
inline constexpr std::size_t kMaxBackground = 4;

enum class State : std::uint8_t { Running, Done, Failed, Stopped };
enum class From  : std::uint8_t { User, Agent };

// A message sent to a run while it works.
struct Note {
    From        from = From::User;
    std::string text;
    bool        read = false;   // handed to the run at a turn boundary
};

// What the run's own requests look like, for the status bar inside it: the
// main turn's numbers say nothing about a subagent's.
struct Usage {
    long long context = 0;    // prompt tokens of its latest request
    long long window  = 0;    // what that request was sized for
    long long cached  = 0;    // part of `context` read from the cache
    float     rate    = 0;    // tokens/s: live while streaming, else the last request's
    bool      streaming = false;
    std::vector<float> rates;  // one per finished request, oldest first
    friend bool operator==(const Usage&, const Usage&) = default;
};

struct Info {
    std::string id;           // the run's session id ("sa-…")
    std::string parent;       // the agent that started it; empty: the main conversation
    std::string agent_type;
    std::string title;        // display_description, else the prompt's first line
    std::string model;
    bool        background = false;
    State       state = State::Running;
    std::chrono::steady_clock::time_point started{};
    std::chrono::steady_clock::time_point ended{};
    // The live card text, exactly what an attached task card gets as its
    // progress (status line, activity, what it has said), and its nested
    // tool calls. The panel draws a background run with the same card.
    std::string feed;
    std::vector<ToolUse::Child> children;
    std::vector<Note> notes;  // oldest first
    std::string report;       // the task result once it ended
    std::uint64_t rev = 0;    // bumps on every change to this entry
    std::uint64_t transcript_rev = 0;   // bumps when its transcript or queued messages change
    // Once it has finished, the user can write to it from inside its view
    // and it carries on in the background: set for runs the main
    // conversation started (set_origin).
    bool resumable = false;
    Usage usage;
};

// Where a run's report goes and what it may touch: what a continuation
// started by the user (not by a tool call) needs to run like the original.
struct Origin {
    std::string              reader;
    std::string              conversation;
    std::string              workspace;
    std::string              project;
    std::vector<std::string> extra_roots;
    std::vector<std::string> commit_trailers;
};

// A run's conversation so far, for drawing it like the main one. Kept apart
// from Info: it is big, and only the agent on screen needs it.
struct Transcript {
    std::uint64_t            rev = 0;
    std::vector<Message>     messages;
    bool                     live = false;   // still running
    std::vector<std::string> queued;         // sent to it, not read yet
    bool                     gone = false;   // the registry no longer has it
};

[[nodiscard]] constexpr std::string_view state_name(State s) noexcept {
    switch (s) {
        case State::Running: return "running";
        case State::Done:    return "done";
        case State::Failed:  return "failed";
        case State::Stopped: return "stopped";
    }
    return "running";
}

// ── Host capability ─────────────────────────────────────────────────────
// Set by a host that delivers background reports (the TUI drains the
// bg_jobs inbox). Off (xibe run, ACP, mcp-serve, tests by default): every
// run stays attached to its call, as it always was, and `background` is
// answered by running attached.
void set_host_delivers(const maya::unlocked& cap, bool on);
[[nodiscard]] bool host_delivers(const maya::unlocked& cap);

// ── The runner's side ───────────────────────────────────────────────────
// Register a run. A finished entry with the same id (a resumed session) is
// replaced. Returns the token that stop() trips, or nothing when a run with
// that id is already going (two resumes of one session racing): one id, one
// run, checked and claimed under one lock.
[[nodiscard]] std::optional<std::stop_token> begin(const maya::unlocked& cap, Info info);
// The same, for a start that counts against the background limit: refused
// (over_limit) when `max_background` background runs are already going.
// Counted and claimed under one lock, so calls that arrive together (a
// fan-out of background tasks in one turn) can't all pass a check made
// before any of them had registered.
struct Begun {
    std::optional<std::stop_token> stop;
    bool over_limit = false;
};
[[nodiscard]] Begun begin_limited(const maya::unlocked& cap, Info info, std::size_t max_background);
void set_feed(const maya::unlocked& cap, const std::string& id, std::string feed,
              std::vector<ToolUse::Child> children);
void set_model(const maya::unlocked& cap, const std::string& id, std::string model);
void set_usage(const maya::unlocked& cap, const std::string& id, Usage usage);
void set_transcript(const maya::unlocked& cap, const std::string& id, std::vector<Message> messages);
// The snapshot's last message is the reply still streaming: text that
// arrives before the next snapshot is appended to it (append_live), so the
// view never waits on the snapshot throttle for the newest words.
void set_transcript_live(const maya::unlocked& cap, const std::string& id, std::vector<Message> messages);
void append_live(const maya::unlocked& cap, const std::string& id, std::string_view text,
                 bool thinking);
// Messages not yet handed to the run, marked read. Empty when none.
[[nodiscard]] std::vector<Note> take_unread(const maya::unlocked& cap, const std::string& id);
[[nodiscard]] bool has_unread(const maya::unlocked& cap, const std::string& id);
void finish(const maya::unlocked& cap, const std::string& id, State state, std::string report);
// finish(), returning the entry as it ended. Whether it was in the
// background is read in the same step that ends it, so a run moved there
// at the last moment has its report delivered exactly once.
[[nodiscard]] std::optional<Info> finish_and_get(const maya::unlocked& cap, const std::string& id,
                                                 State state, std::string report);
// Remember where a main-conversation run came from, so the user can carry
// it on after it ends (a `task` call with its session_id, made by the host
// in this context). Survives finish(); begin() of the same id clears it.
void set_origin(const maya::unlocked& cap, const std::string& id, Origin origin);
[[nodiscard]] std::optional<Origin> origin(const maya::unlocked& cap, const std::string& id);

// ── Everyone else ───────────────────────────────────────────────────────
enum class Sent : std::uint8_t { Ok, Ended, Unknown };
[[nodiscard]] Sent steer(const maya::unlocked& cap, const std::string& id, From from,
                         std::string text);
// Ask a running run to stop. False when it isn't running.
bool stop(const maya::unlocked& cap, const std::string& id);
// Detach a running, attached run from its call. False when it isn't one.
bool move_to_background(const maya::unlocked& cap, const std::string& id);
// The user wrote to a finished run from inside its view: carry it on in the
// background with that as its next prompt, its report going where the
// first one went (agent_resume.cpp). Empty on success, else why not, for
// the user. A run that is running again just gets the message.
[[nodiscard]] std::string resume_by_user(const maya::unlocked& cap, const std::string& id,
                                         std::string text);
// The prompt a follow-up from the user is sent as: kUserFollowUpHead first.
[[nodiscard]] std::string user_followup_prompt(std::string_view text);

[[nodiscard]] std::vector<Info> list(const maya::unlocked& cap);
[[nodiscard]] std::optional<Info> find(const maya::unlocked& cap, const std::string& id);
// find(), but the entry is copied only when its rev differs from `rev`: a
// caller that waits on revision() wakes for every streamed token of every
// run, and copying the whole Info (feed, notes, children) each time is what
// it used to pay. `gone` when the registry no longer has it.
struct Moved {
    bool                gone = false;
    std::optional<Info> info;   // set only when it changed
};
[[nodiscard]] Moved find_if_moved(const maya::unlocked& cap, const std::string& id,
                                  std::uint64_t rev);
[[nodiscard]] std::optional<Transcript> transcript(const maya::unlocked& cap, const std::string& id);
// The transcript only when it differs from what the caller has: `rev` and
// `live` as last sent. nullopt when unchanged; `gone` set when the entry
// was dropped (a viewer must stop showing it as live).
[[nodiscard]] std::optional<Transcript> transcript_since(const maya::unlocked& cap, const std::string& id,
                                                         std::uint64_t rev, bool live);
[[nodiscard]] std::size_t running_in_background(const maya::unlocked& cap);
// The registry's revision: bumps on any change to any entry.
[[nodiscard]] std::uint64_t revision(const maya::unlocked& cap);
// Block until the revision passes `since` or `d` elapses. Returns the
// revision seen.
[[nodiscard]] std::uint64_t wait_past(const maya::unlocked& cap, std::uint64_t since,
                                      std::chrono::milliseconds d);

// For tests: forget every entry.
void reset_for_test(const maya::unlocked& cap);

// The steer messages as the run reads them, one block.
[[nodiscard]] std::string format_notes(const std::vector<Note>& notes);

// How the user's message to a finished run opens its next prompt. The view
// drops these headers (the reader knows who wrote it); the run keeps them.
inline constexpr std::string_view kUserNoteHead =
    "[Message from the user, sent while you work.";
inline constexpr std::string_view kUserFollowUpHead =
    "[Message from the user, who opened your conversation after you finished.";
inline constexpr std::string_view kAgentNoteHead =
    "[Message from the agent that gave you this task, sent while you work.";

// "3m 12s", "45s".
[[nodiscard]] std::string format_elapsed(std::chrono::steady_clock::duration d);

} // namespace xibe::tools::agent_jobs
