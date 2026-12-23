#pragma once
// xibe::tools::agent_feed — the text a running subagent sends to its card.
//
// One string per update; it crosses to the UI thread as the task call's
// progress, and the Agents panel reads the same string from the registry:
//
//   ◆ coder · turn 7/80 · 9 tools · 1m 12s     the runner's status line
//     ✓ read src/a.cpp                          its newest calls, one a line
//     ○ grep TODO
//   <U+E01E>The splice is in place.            what it thought and wrote this
//   <U+E01F>Now the tests: which one covers…   run, oldest first; a line that
//                                               starts with U+E01F is thinking
//
// The prose only grows while a run works, so a card that shows its newest
// lines never loses a row. Thinking is part of it: a model that reasons for
// a minute before its first call shows what it is working out, instead of a
// card with nothing under the header.
//
// compose() builds the string on the run's thread; the views read it with
// split() and newest_lines(). Pure: no state, no locks.

#include <concepts>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace xibe::tools::agent_feed {

inline constexpr std::string_view kStatusMark  = "\xe2\x97\x86 ";     // "◆ "
inline constexpr std::string_view kProseMark   = "\xee\x80\x9e";      // U+E01E
inline constexpr std::string_view kThoughtMark = "\xee\x80\x9f";      // U+E01F

// What one update may carry. The whole string stays under kMax, which is
// what the registry keeps of a feed (agent_jobs) and less than the tail the
// UI keeps of a tool's progress (util::kProgressKeep): both cut from the
// front, so a longer feed would lose the status line that leads it.
inline constexpr std::size_t kMax         = 12 * 1024;
inline constexpr std::size_t kLogKeep     = 2 * 1024;
inline constexpr std::size_t kSaidKeep    = 6 * 1024;
inline constexpr std::size_t kThoughtKeep = 3 * 1024;
// Of one reply's thinking: only its newest lines are ever shown.
inline constexpr std::size_t kThoughtPiece = 1024;

// ── One reply in flight ─────────────────────────────────────────────────
// The request loop's snapshot: the run's call log, then what this reply has
// written and thought so far. The run wraps it into the full feed.
[[nodiscard]] std::string reply_snapshot(std::string_view log, std::string_view text,
                                         std::string_view thinking);

struct Reply {
    std::string_view log, said, thought;
};
[[nodiscard]] Reply split_reply(std::string_view snapshot) noexcept;
template <std::same_as<std::string> S>
Reply split_reply(S&&) = delete;   // a temporary: the views would outlive it

// ── The run's prose ─────────────────────────────────────────────────────
// Built NEWEST FIRST (the reply in flight, then each earlier reply), so a
// long run copies only the tail it can show.
class Prose {
public:
    void said(std::string_view text);
    void thought(std::string_view text);
    // Nothing older can be shown: stop walking back.
    [[nodiscard]] bool full() const noexcept { return said_ >= kSaidKeep; }
    // Oldest first, each thinking line marked.
    [[nodiscard]] std::string str() const;

private:
    struct Piece { std::string_view text; bool thought; };
    std::vector<Piece> pieces_;   // newest first
    std::size_t said_ = 0, thought_ = 0;
};

[[nodiscard]] std::string compose(std::string_view status, std::string_view log, const Prose& prose);

// ── Reading it ──────────────────────────────────────────────────────────
struct Parts {
    std::string_view status;   // without the mark; empty when the feed has none
    std::string_view log;
    std::string_view prose;
};
[[nodiscard]] Parts split(std::string_view feed) noexcept;
template <std::same_as<std::string> S>
Parts split(S&&) = delete;   // a temporary: the views would outlive it

struct Line {
    std::string_view text;
    bool thought = false;
};
// The newest `rows` lines of `prose` that say something, oldest first.
// with_thought = false leaves the thinking out (Appearance: Thinking hidden).
[[nodiscard]] std::vector<Line> newest_lines(std::string_view prose, std::size_t rows,
                                             bool with_thought = true);

// The feed as plain text, for a host that shows it as it is (an editor's
// tool card over ACP): the marks are private-use code points and would draw
// as boxes. Thinking lines start with "✦ ".
[[nodiscard]] std::string plain(std::string_view feed);

} // namespace xibe::tools::agent_feed
