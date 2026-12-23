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

std::vector<ToolUse> background_cards(const std::vector<Notice>& notices, std::string_view owner) {
    std::vector<ToolUse> out;
    out.reserve(notices.size());
    for (const auto& n : notices) {
        ToolUse tc;
        tc.id = ToolCallId{std::string{owner} + "#bg" + std::to_string(out.size())};
        const bool stopped = n.end == Notice::End::Stopped;
        if (n.agent) {
            tc.name = ToolName{"task"};
            tc.args = nlohmann::json{{"agent_type", n.type}, {"display_description", n.what},
                                     {"reported", true}, {"stopped", stopped}};
        } else {
            tc.name = ToolName{std::string{kBackgroundJob}};
            tc.args = nlohmann::json{{"command", n.what}, {"stopped", stopped}};
            if (n.code) tc.args["code"] = *n.code;
        }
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

std::string background_label(const std::vector<Notice>& notices) {
    std::size_t agents = 0, failed = 0, stopped = 0;
    for (const auto& n : notices) {
        agents  += n.agent;
        failed  += !n.agent && n.end == Notice::End::Failed;
        stopped += !n.agent && n.end == Notice::End::Stopped;
    }
    const std::size_t n = notices.size(), jobs = n - agents;
    if (jobs == 0) return n == 1 ? "Agent report" : std::to_string(n) + " agent reports";
    if (agents > 0) return "Background work finished";
    if (n == 1) return failed ? "Command failed" : stopped ? "Command stopped" : "Command finished";
    std::string out = std::to_string(n) + " commands finished";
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
