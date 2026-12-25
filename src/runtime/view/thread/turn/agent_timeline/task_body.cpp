// tool_body_preview — `task` (subagent) tool body.
//
// RUNNING: the activity feed under the header. One line per tool call
// ("○ grep foo" while it runs, resolved in place to "✓ grep foo  1.2s" or
// "✗ ... — why") under a status row (turn N/M, tools, time). What the agent
// is thinking and writing is the card's trailer, under that (task_trailer).
//
// SETTLED: the report, drawn as markdown like a reply (headings, lists,
// tables, code), past the runner's header block that is for the model, cut
// at a paragraph break with "⋯ N more lines · ^O to read" under it. The
// runner's bracketed banner already shows as the header's failure reason.
// A partial report (out of turns / time) is shown like a success with
// warning chrome: it carries real findings.

#include "tool_body_common.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

#include <maya/core/anim_clock.hpp>
#include <maya/core/render_context.hpp>

#include "xibe/domain/ui_live.hpp"
#include "xibe/runtime/view/agent_report.hpp"
#include "xibe/runtime/view/palette.hpp"
#include "xibe/runtime/view/look.hpp"
#include "xibe/tool/agent_feed.hpp"

namespace xibe::ui::detail {

namespace {

// Remove `**x**` emphasis pairs (same line, no space just inside the
// delimiters) and code ticks. A lone `**` -- `docs/**`, `a ** b` -- is
// content and stays.
std::string strip_emphasis(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '`') { ++i; continue; }
        if (s.compare(i, 2, "**") == 0) {
            const auto close = s.find("**", i + 2);
            if (close != std::string_view::npos && close > i + 2
                && s[i + 2] != ' ' && s[close - 1] != ' ') {
                for (std::size_t k = i + 2; k < close; ++k)
                    if (s[k] != '`') out += s[k];
                i = close + 2;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}

// Marks a line clean_report should drop outright (not render as blank).
constexpr std::string_view kDropLine = "\x01";

// One report line, readable as plain text in a narrow card row.
std::string clean_report_line(std::string_view ln) {
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r')) ln.remove_suffix(1);
    std::size_t indent = 0;
    while (indent < ln.size() && ln[indent] == ' ') ++indent;
    std::string_view body = ln.substr(indent);
    // "## Heading" -> "Heading"; "- item" / "* item" -> "• item".
    while (body.starts_with('#')) body.remove_prefix(1);
    while (body.starts_with(' ') && indent == 0 && !ln.empty() && ln[0] == '#') body.remove_prefix(1);
    std::string out(indent, ' ');
    if (body.starts_with("- ") || body.starts_with("* ")) {
        out += std::string{ui::mark::bullet} + " ";   // •
        body.remove_prefix(2);
    }
    // Table row "| a | b |" -> "a · b"; separator rows vanish.
    if (body.starts_with('|')) {
        if (body.find_first_not_of("|-: ") == std::string_view::npos) return std::string{kDropLine};
        std::string row;
        std::size_t i = 1;
        while (i < body.size()) {
            const auto j = body.find('|', i);
            std::string_view cell = body.substr(i, (j == std::string_view::npos ? body.size() : j) - i);
            while (!cell.empty() && cell.front() == ' ') cell.remove_prefix(1);
            while (!cell.empty() && cell.back() == ' ') cell.remove_suffix(1);
            if (!cell.empty()) { if (!row.empty()) row += ui::mark::sep; row += cell; }
            if (j == std::string_view::npos) break;
            i = j + 1;
        }
        out += strip_emphasis(row);
        return out;
    }
    out += strip_emphasis(body);
    return out;
}

// "1m 12s" (or "8s") moved on by `add` seconds.
std::string clock_plus(std::string_view clock, long long add) {
    long long total = 0, n = 0;
    for (char c : clock) {
        if (c >= '0' && c <= '9') n = n * 10 + (c - '0');
        else if (c == 'h') { total += n * 3600; n = 0; }
        else if (c == 'm') { total += n * 60; n = 0; }
        else if (c == 's') { total += n; n = 0; }
    }
    total += add;
    return (total >= 60 ? std::to_string(total / 60) + "m " : std::string{}) + std::to_string(total % 60) + "s";
}

// "◆ coder · turn 7/80 · 9 tools · 1m 12s" -> "▰▱▱▱▱▱▱▱  1m 12s · turn 7/80 · 9 tools".
// The bar shows how much of the turn budget is spent, so a run nearing its
// cap is visible at a glance. The elapsed time leads: in a narrow terminal
// the row is clipped from the right, and the tool count is the part that
// can go. Empty when the line isn't a status line. `quiet_secs`: how long
// ago the line was written; the clock is moved on by it, so it ticks while
// the agent waits on its model or a tool and sends nothing.
std::string status_row(std::string_view first, long long quiet_secs = 0) {
    const auto at = first.find("turn ");
    if (at == std::string_view::npos) return {};
    std::string_view rest = first.substr(at);
    int turn = 0, max = 0;
    std::size_t i = 5;
    while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9') turn = turn * 10 + (rest[i++] - '0');
    if (i < rest.size() && rest[i] == '/') ++i;
    while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9') max = max * 10 + (rest[i++] - '0');
    std::string bar;
    if (max > 0) {
        constexpr int kCells = 10;
        const int filled = std::clamp((turn * kCells + max - 1) / max, 1, kCells);
        for (int k = 0; k < kCells; ++k) bar += k < filled ? ui::mark::gauge_on : ui::mark::gauge_off;
        bar += "  ";
    }
    // The last " · " field is the clock when it looks like one ("1m 12s",
    // "8s"): move it to the front.
    constexpr std::string_view kSep = ui::mark::sep;
    if (const auto cut = rest.rfind(kSep); cut != std::string_view::npos) {
        const std::string_view clock = rest.substr(cut + kSep.size());
        const bool is_clock = !clock.empty() && clock.back() == 's'
            && clock.find_first_not_of("0123456789hms. ") == std::string_view::npos;
        if (is_clock)
            return bar + (quiet_secs > 0 ? clock_plus(clock, quiet_secs) : std::string{clock})
                 + std::string{kSep} + std::string{rest.substr(0, cut)};
    }
    return bar + std::string{rest};
}

// The log's last line when it is a notice from the runner ("↻ …", "⚠ …")
// and not a call's line. Empty otherwise: the next call replaces it.
std::string_view newest_notice(std::string_view log) {
    while (!log.empty() && (log.back() == '\n' || log.back() == ' ')) log.remove_suffix(1);
    const auto nl = log.rfind('\n');
    std::string_view last = nl == std::string_view::npos ? log : log.substr(nl + 1);
    while (!last.empty() && last.front() == ' ') last.remove_prefix(1);
    return last.starts_with("\xe2\x86\xbb") || last.starts_with("\xe2\x9a\xa0") ? last   // ↻ ⚠
                                                                                  : std::string_view{};
}

// The end of a line too long for `cols` cells, from a word start, behind an
// ellipsis: "… whether the retry path covers a stall". Short lines pass.
std::string line_end(std::string ln, std::size_t cols) {
    const auto is_lead = [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; };
    const std::size_t cells = static_cast<std::size_t>(std::ranges::count_if(ln, is_lead));
    if (cells <= cols || cols < 4) return ln;
    // Skip code points until what is left fits beside the ellipsis.
    std::size_t drop = cells - (cols - 2), at = 0;
    for (; at < ln.size() && drop > 0; ++at)
        if (is_lead(ln[at])) --drop;
    while (at < ln.size() && !is_lead(ln[at])) ++at;
    // On to the next word, when one starts soon.
    if (const auto sp = ln.find(' ', at); sp != std::string::npos && sp - at < 24) at = sp + 1;
    return std::string{ui::mark::ellipsis} + " " + ln.substr(at);
}

}  // namespace

bool task_body(const ToolUse& tc, maya::ToolBodyPreview::Config& out) {
    using Kind = maya::ToolBodyPreview::Kind;

    // The live feed gets more room (it's the only window into what the
    // subagent is doing, and it's transient); the settled report stays a
    // tight glance -- the full report is in the transcript and Ctrl+O.
    constexpr std::size_t kTaskLiveRows   = 7;
    constexpr int         kTaskReportRows = 16;   // drawn rows
    constexpr int         kTaskGlanceRows = 7;    // …of each, when several land together
    if (tc.is_running()) {
        // The runner's status line leads every snapshot. It is shown as the
        // body's FIRST row, pinned above the scrolling feed -- not in the
        // card header, which must stay byte-stable once it has scrolled
        // into native scrollback.
        const auto parts = tools::agent_feed::split(tc.progress_text());
        // The line's clock is the run's, read when the line was written. A
        // run that is waiting (on its model's first byte, on a long tool)
        // writes nothing, and a clock that stops reads as a hang: move it
        // on by how long the feed has been quiet. Whole seconds, rounded
        // down, so the next line never shows an earlier time.
        long long quiet = 0;
        if (const auto* r = std::get_if<ToolUse::Running>(&tc.status);
            r && r->last_progress_at.time_since_epoch().count() != 0)
            quiet = std::chrono::duration_cast<std::chrono::seconds>(
                        maya::anim_now() - r->last_progress_at).count();
        // Two clocks that don't share an epoch (a replayed or test model).
        if (quiet < 0 || quiet > 6 * 3600) quiet = 0;
        const std::string status = parts.status.empty() ? std::string{} : status_row(parts.status, quiet);
        // What the agent is thinking and writing is drawn UNDER this body
        // (task_trailer): its rows come out of the same budget.
        const std::size_t prose_rows = task_trailer(tc).size();
        // Nothing has happened yet: zero rows. The header spinner says "in
        // flight", and inserting a placeholder row here can shift content
        // that is already in native scrollback (tool_timeline_adapter_test).
        // From the run's first status line on, that line is the body: it
        // used to fall through to the generic body and show raw, mark and
        // all, until the first call.
        if (status.empty() && parts.log.empty() && prose_rows == 0) return true;
        // With nested rows (the runner sent structured children), they ARE
        // the activity: the body is the one-line status row.
        std::string text = status;
        // The run's newest notice, when it is the last thing that happened:
        // "↻ retry 2/3 in 8s (overloaded)", "⚠ cut off at the output limit".
        // With nested rows the log isn't drawn, so a run waiting out a rate
        // limit showed nothing for half a minute. On the progress row, so the
        // card's height doesn't change when it comes and goes.
        if (!tc.children.empty())
            if (const auto note = newest_notice(parts.log); !note.empty()) {
                if (!text.empty()) text += ui::mark::sep;
                text += note;
            }
        if (tc.children.empty() && !parts.log.empty()) {
            // Pre-sliced: status row + the newest feed lines, shown verbatim
            // (CodeBlock + show_all) so the widget's own tail can't scroll
            // the status row away. colorize paints ✓ / ✗, paths and numbers.
            const std::size_t rows = (status.empty() ? kTaskLiveRows : kTaskLiveRows - 1)
                                   - std::min(prose_rows, kTaskLiveRows - 2);
            if (!text.empty()) text += '\n';
            text += tail_window(parts.log, rows);
        }
        if (text.empty()) return true;
        out.kind = Kind::CodeBlock;
        out.text = std::move(text);
        out.text_color = text_primary;
        out.colorize = true;
        out.show_all = true;
        out.is_streaming = true;
        return true;
    }
    if (!tc.is_terminal() || card_output(tc).empty()) return true;

    const std::string_view raw = card_output(tc);
    // #156: the call didn't wait for a report. Its output is written for the
    // model ("don't poll…"); the user gets what it means for them instead.
    if (!tc.is_failed()) {
        // The card itself says where it went (background_departure).
        if (raw.starts_with("Started sa-") || raw.starts_with("The user moved sa-")) return true;
        std::string said;
        // Past tense: the card is sealed into scrollback and must stay true
        // after the run ends.
        if (raw.starts_with("Sent to sa-"))
            said = "Delivered before its next step: " + safe_arg(tc.args, "prompt");
        else if (raw.starts_with("Stopping sa-"))
            said = "Asked to stop. What it found so far arrives as its report.";
        if (!said.empty()) {
            out.kind = Kind::CodeBlock;
            out.text = std::move(said);
            out.text_color = text_secondary;
            out.colorize = false;
            out.show_all = true;
            return true;
        }
    }
    const bool partial = tc.is_failed()
        && (raw.find("turn budget") != std::string_view::npos
            || raw.find("wall-clock") != std::string_view::npos
            || raw.find("Last text the subagent produced") != std::string_view::npos);
    // A hard failure (provider error, cancel, stuck loop): say what happened
    // in words and what to try, then the last few steps. The raw banner is
    // already the header's reason, so it isn't repeated here.
    const bool reported = tc.args.is_object() && tc.args.value("reported", false);
    if (tc.is_failed() && !partial) {
        // Only the runner's own words decide this. A report that ends "I
        // could not finish" is failed too, and one ABOUT rate limits was
        // replaced by "the provider was overloaded".
        std::string_view banner = raw;
        bool wrote = false;   // it said something of its own: show that
        if (const auto h = raw.find("Subagent report ("); h != std::string_view::npos) {
            const auto b = raw.find("\n\n", h);
            banner = b == std::string_view::npos ? std::string_view{} : raw.substr(b + 2);
            wrote  = !banner.empty() && !banner.starts_with("[subagent ");
            if (wrote) banner = {};
        }
        banner = banner.substr(0, banner.find("\n\n"));
        const auto says = [&](std::string_view s) { return banner.find(s) != std::string_view::npos; };
        std::string hint;
        if (says("overloaded") || says("529") || says("rate limit") || says("429"))
            hint = "The provider was overloaded and retries ran out. Ask again in a moment.";
        else if (says("cancelled"))
            // Stopped from the Background list or by the agent: the card's
            // strip says "Agent stopped", and so does this.
            hint = tc.args.is_object() && tc.args.value("stopped", false)
                 ? "Stopped before it finished." : "Cancelled before it finished.";
        else if (says("same tool call") || says("same successful"))
            hint = "Stopped: it kept repeating a call that got it nowhere. Give it a narrower task.";
        else if (says("context window full"))
            hint = "It ran out of context. Split the task into smaller ones.";
        else if (constexpr std::string_view kFailed = "[subagent failed: "; banner.starts_with(kFailed)) {
            // The whole reason: the header row had room for forty letters.
            auto reason = banner.substr(kFailed.size());
            if (reason.ends_with(']')) reason.remove_suffix(1);
            hint = std::string{reason};
        }
        // A background report is all the user gets: show what it holds.
        if (hint.empty() && !reported && !wrote) return true;   // the generic failure body owns it
        if (!hint.empty()) {
            std::string steps;
            if (auto p = raw.find("Last steps:\n"); p != std::string_view::npos) {
                std::string_view s = raw.substr(p + 12);
                // keep the last 3 step lines
                std::size_t cut = s.size();
                for (int n = 0; n < 3 && cut > 0; ++n) {
                    const auto nl = s.rfind('\n', cut - 1);
                    cut = nl == std::string_view::npos ? 0 : nl;
                }
                steps = std::string{s.substr(cut == 0 ? 0 : cut + 1)};
                while (!steps.empty() && steps.back() == '\n') steps.pop_back();
                // Fewer than three steps: the cut lands on the blank line above them.
                steps.erase(0, steps.find_first_not_of('\n'));
            }
            out.kind = Kind::CodeBlock;
            out.text = hint + (steps.empty() ? "" : "\n" + steps);
            out.text_color = text_primary;
            out.colorize = true;
            out.show_all = true;
            return true;
        }
    }

    std::string body = agent_report_markdown(raw, /*drop_steps=*/partial);
    if (body.empty()) return true;
    // A glance, cut where a paragraph ends; the rest is one key away.
    auto [shown, more] = report_window(
        body, tc.args.is_object() && tc.args.value("glance", false) ? kTaskGlanceRows : kTaskReportRows);
    out.kind = Kind::Markdown;
    out.text = std::move(shown);
    // Indented to the prose: the markdown renderer sets its text in by two.
    if (more > 0) out.footer = "  " + report_more_row(more, "^O to read");
    if (partial) out.chrome_color = status_warn;
    return true;
}

} // namespace xibe::ui::detail

namespace xibe::ui {
std::string task_status_row(std::string_view first_line) {
    return detail::status_row(first_line);
}

std::vector<TaskLine> task_trailer(const ToolUse& tc) {
    std::vector<TaskLine> rows;
    if (!tc.is_running()) return rows;
    const auto parts = tools::agent_feed::split(tc.progress_text());
    // Appearance's Thinking row decides this too: hidden is hidden.
    const bool thoughts = ui_prefs::current().thinking != ui_prefs::Thinking::Hidden;
    // A fixed count once reached, so while words stream the card grows to it
    // and then only scrolls. Some lines clean to nothing (a table's rule),
    // so look well past three: a row count that dropped would shrink the
    // card under the reader.
    constexpr std::size_t kRows = 3;
    const auto lines = tools::agent_feed::newest_lines(parts.prose, 40, thoughts);
    // A thought is one long paragraph more often than short lines: show the
    // end of it, where the words are arriving, not a clipped beginning that
    // never moves.
    const std::size_t room = static_cast<std::size_t>(std::clamp(maya::available_width() - 16, 24, 200));
    for (std::size_t i = lines.size(); i-- > 0 && rows.size() < kRows;) {
        std::string ln = detail::clean_report_line(lines[i].text);
        if (ln == detail::kDropLine) continue;
        while (!ln.empty() && ln.front() == ' ') ln.erase(0, 1);
        if (ln.empty()) continue;
        if (lines[i].thought) ln = detail::line_end(std::move(ln), room);
        rows.insert(rows.begin(), TaskLine{std::move(ln), lines[i].thought});
    }
    return rows;
}
} // namespace xibe::ui
