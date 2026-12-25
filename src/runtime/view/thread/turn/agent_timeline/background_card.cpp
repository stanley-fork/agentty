// background_card.cpp — see background_card.hpp.

#include "xibe/runtime/view/thread/turn/agent_timeline/background_card.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

#include "xibe/runtime/view/look.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/tool_args.hpp"
#include "xibe/tool/bg_jobs.hpp"

namespace xibe::ui {

namespace {
using tools::bg_notice::Notice;
}

std::vector<ToolUse> background_cards(const std::vector<Notice>& notices, std::string_view owner,
                                      std::string_view when) {
    std::vector<ToolUse> out;
    out.reserve(notices.size());
    // Several reports at once: a shorter glance at each, so the newest
    // doesn't push the first off the screen before it was seen.
    const auto agents = std::ranges::count(notices, true, &Notice::agent);
    for (const auto& n : notices) {
        ToolUse tc;
        tc.id = ToolCallId{std::string{owner} + "#bg" + std::to_string(out.size())};
        const bool stopped = n.end == Notice::End::Stopped;
        if (n.agent) {
            tc.name = ToolName{"task"};
            tc.args = nlohmann::json{{"agent_type", n.type}, {"display_description", n.what},
                                     {"reported", true}, {"stopped", stopped}};
            if (agents > 1) tc.args["glance"] = true;
        } else {
            tc.name = ToolName{std::string{kBackgroundJob}};
            tc.args = nlohmann::json{{"command", n.what}, {"stopped", stopped}};
            if (n.code) tc.args["code"] = *n.code;
        }
        tc.args["origin"] = {{"headline", background_label({n})}, {"id", n.id},
                             {"when", when}, {"told", n.told}};
        // Only the difference is read; a zero start means "never ran".
        const std::chrono::steady_clock::time_point from{std::chrono::seconds{1}};
        const auto to = from + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                   std::chrono::duration<float>{n.seconds});
        if (n.end == Notice::End::Finished) tc.status = ToolUse::Done{from, to, n.output};
        else                                tc.status = ToolUse::Failed{from, to, n.output};
        out.push_back(std::move(tc));
    }
    return out;
}

std::vector<ToolUse> background_cards_landed(const ToolUse& tc) {
    if (!tc.is_terminal() || !std::string_view{tc.output()}.starts_with(tools::bg_notice::kJob)) return {};
    return background_cards(tools::bg_notice::parse_prefix(tc.output()).notices, tc.id.value);
}

maya::AgentTimelineOrigin background_origin(const ToolUse& tc) {
    maya::AgentTimelineOrigin o;
    if (!tc.args.is_object()) return o;
    const auto it = tc.args.find("origin");
    if (it == tc.args.end() || !it->is_object() || !tc.id.value.contains("#bg")) return o;
    o.headline = safe_arg(*it, "headline");
    o.facts    = safe_arg(*it, "id");
    if (const auto when = safe_arg(*it, "when"); !when.empty())
        o.facts += (o.facts.empty() ? "" : ui::mark::sep) + when;
    const std::string told = safe_arg(*it, "told");
    for (std::size_t at = 0; at < told.size();) {
        const auto nl = std::min(told.find('\n', at), told.size());
        if (nl > at) o.notes.push_back(told.substr(at, nl - at));
        at = nl + 1;
    }
    return o;
}

std::string background_label(const std::vector<Notice>& notices) {
    if (notices.size() == 1 && notices[0].agent)
        return notices[0].end == Notice::End::Finished ? "Agent finished"
             : notices[0].end == Notice::End::Stopped  ? "Agent stopped" : "Agent failed";
    std::size_t agents = 0, failed = 0, stopped = 0;
    for (const auto& n : notices) {
        agents  += n.agent;
        failed  += n.end == Notice::End::Failed;
        stopped += n.end == Notice::End::Stopped;
    }
    const std::size_t n = notices.size(), jobs = n - agents;
    if (n == 1) return failed ? "Command failed" : stopped ? "Command stopped" : "Command finished";
    std::string out = agents > 0 && jobs > 0 ? std::string{"Background work finished"}
                    : std::to_string(n) + (jobs == 0 ? " agents finished" : " commands finished");
    if (failed > 0)  out += ", " + std::to_string(failed) + " failed";
    if (stopped > 0) out += ", " + std::to_string(stopped) + " stopped";
    return out;
}

namespace {
// Where the shell tool's "[still running as background session …]" note
// starts; npos when the call finished in the foreground.
std::size_t shell_note(std::string_view out) {
    for (std::string_view tag : {"\n\n[still running as background session ",
                                 "\n\n[the user moved this to the background "})
        if (const auto p = out.rfind(tag); p != std::string_view::npos) return p;
    return std::string_view::npos;
}
constexpr std::string_view kStarted = "\nStatus: running. Poll with process_poll ";

// The shell call's own time limit, as a person says it: "45s", "2m",
// "1m 30s". Empty when the call set none.
std::string time_limit(const ToolUse& tc) {
    if (!tc.args.is_object()) return {};
    double s = 0;
    if (const auto it = tc.args.find("timeout_ms"); it != tc.args.end() && it->is_number())
        s = it->get<double>() / 1000.0;
    else if (const auto it2 = tc.args.find("timeout"); it2 != tc.args.end() && it2->is_number())
        s = it2->get<double>();
    if (s <= 0) return {};
    const long n = std::max(1L, static_cast<long>(s + 0.5));
    if (n < 60) return std::to_string(n) + "s";
    return std::to_string(n / 60) + "m" + (n % 60 ? " " + std::to_string(n % 60) + "s" : "");
}
}  // namespace

bool went_to_background(const ToolUse& tc) {
    if (!tc.is_done()) return false;
    const auto& n = tc.name.value;
    if (n != "shell" && n != "process_start" && n != "task") return false;
    const std::string_view out = card_output(tc);
    if (n == "shell") return shell_note(out) != std::string_view::npos;
    if (n == "task")  return out.starts_with("Started sa-") || out.starts_with("The user moved sa-");
    return out.starts_with("Started proc-") && out.contains(kStarted);
}

std::string background_departure(const ToolUse& tc) {
    if (!went_to_background(tc)) return {};
    const std::string_view out = card_output(tc);
    const bool agent = tc.name.value == "task";
    // The id follows a fixed phrase in each tool's reply.
    std::size_t at = 0;
    std::string_view before = "Started ";
    if (tc.name.value == "shell") {
        at     = shell_note(out);
        before = "background session ";
    }
    const bool moved = out.substr(at).starts_with("\n\n[the user moved") || out.starts_with("The user moved ");
    if (agent && moved) before = "The user moved ";
    std::string id;
    if (const auto p = out.find(before, at); p != std::string_view::npos) {
        const auto rest = out.substr(p + before.size());
        id = std::string{rest.substr(0, rest.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-"))};
    }
    // Why it left, then where it is. Each of the three ways in says its own
    // cause, in the past tense: the card is sealed into scrollback and
    // outlives the work. What happens when the work ends is said where it
    // is watched (^D), not on every card. Short: one row at 80 columns.
    std::string s;
    if (moved) {
        s = "You moved it to the background";
    } else if (tc.name.value == "shell") {
        // "… proc-1 after 12s. Don't start it again": how long it really waited.
        std::string limit;
        if (const auto p = out.find(" after ", at); p != std::string_view::npos) {
            const auto rest = out.substr(p + 7);
            const auto end  = rest.find_first_of(".]\n");
            if (end != std::string_view::npos && end > 0 && end <= 12) limit = std::string{rest.substr(0, end)};
        }
        if (limit.empty()) limit = time_limit(tc);
        s = (limit.empty() ? std::string{"Not done in time"} : "Not done after " + limit)
          + " \xc2\xb7 in the background";
    } else {
        s = "Started in the background";
    }
    if (!id.empty()) s += " as " + id;
    s += agent ? " \xc2\xb7 ^D to go inside" : " \xc2\xb7 ^D to watch";
    return s;
}

std::string departure_in(std::string line, int cols) {
    const auto cells = [](std::string_view s) {
        return std::ranges::count_if(s, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; });
    };
    if (cells(line) <= cols) return line;
    const auto at = line.rfind(" \xc2\xb7 ^D");
    if (at == std::string::npos) return line;
    line.erase(at + std::string_view{" \xc2\xb7 ^D"}.size());
    if (cells(line) > cols) line.erase(at);
    return line;
}

std::string output_before_background(const ToolUse& tc) {
    const std::string_view out = card_output(tc);
    if (tc.name.value == "process_start") {
        const auto at = out.find(kStarted);
        const auto gap = at == std::string_view::npos ? at : out.find("\n\n", at);
        return gap == std::string_view::npos ? std::string{} : std::string{out.substr(gap + 2)};
    }
    constexpr std::string_view kSoFar = "Output so far:\n\n";
    const auto at = out.find(kSoFar);
    const auto end = shell_note(out);
    if (at == std::string_view::npos || end == std::string_view::npos || at > end) return {};
    const auto from = at + kSoFar.size();
    return strip_bash_output_fence(out.substr(from, end - std::min(end, from)));
}

SessionReply session_reply(const ToolUse& tc) {
    SessionReply r;
    if (!tc.is_done()) return r;
    std::string_view out = card_output(tc);
    const auto nl   = out.find('\n');
    const auto head = out.substr(0, nl);
    // "(…)" at the end of the first line: "5s", "exit 1".
    std::string_view paren;
    if (const auto o = head.rfind('('); o != std::string_view::npos && head.ends_with(')'))
        paren = head.substr(o + 1, head.size() - o - 2);
    if (head.starts_with("Stopped "))                              r.state = "stopped";
    else if (head.starts_with("Reaped ") || head.contains(" exited")) r.state = paren.empty() ? "ended" : std::string{paren};
    else if (head.contains(" running ("))                          r.state = "running " + std::string{paren};
    else return r;
    out = nl == std::string_view::npos ? std::string_view{} : out.substr(nl + 1);
    if (const auto log = out.rfind("\nlog: "); log != std::string_view::npos
        && out.find('\n', log + 1) == std::string_view::npos)
        out = out.substr(0, log);
    else if (out.starts_with("log: ") && !out.contains('\n'))
        out = {};
    // Notes for the model about what it can do next, and what scrolled by.
    if (out.starts_with('[') && out.substr(0, out.find('\n')).contains(" bytes "))
        out = out.contains('\n') ? out.substr(out.find('\n') + 1) : std::string_view{};
    if (out.starts_with("(no new output yet") || out.starts_with("(process ")) out = {};
    r.output = std::string{out};
    return r;
}

}  // namespace xibe::ui
