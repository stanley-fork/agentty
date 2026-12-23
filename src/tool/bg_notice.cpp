// bg_notice.cpp — see bg_notice.hpp. The grammar is what bg_jobs::format_notice
// / format_stopped and the subagent runner's background_notice() write.

#include "xibe/tool/bg_notice.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace xibe::tools::bg_notice {

namespace {

// "12.3s", "2m 15s", "1h 2m": 0 when it isn't a duration.
float seconds_of(std::string_view s) {
    float total = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        std::string num;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.')) num += s[i++];
        if (num.empty() || i >= s.size()) break;
        const float v = std::strtof(num.c_str(), nullptr);
        if      (s[i] == 'h') total += v * 3600;
        else if (s[i] == 'm') total += v * 60;
        else if (s[i] == 's') total += v;
        else break;
        ++i;
        while (i < s.size() && s[i] == ' ') ++i;
    }
    return total;
}

// Lines, without the shell tool's directory trailer that older threads
// saved ("__mcp_cwd_<nonce>=/dir") and the blank line in front of it.
std::string job_output(std::string_view raw) {
    std::string out;
    while (!raw.empty()) {
        const auto nl = raw.find('\n');
        const auto line = raw.substr(0, nl);
        if (line.starts_with("__mcp_cwd_")) {
            if (out.ends_with("\n\n")) out.pop_back();
        } else {
            out += line;
            out += '\n';
        }
        if (nl == std::string_view::npos) break;
        raw.remove_prefix(nl + 1);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

// One job notice at the front of `s`; its size, 0 when it isn't one.
// `closed`: its end was written down, not assumed.
std::size_t take_job(std::string_view s, Notice& n, bool& closed) {
    if (!s.starts_with(kJob)) return 0;
    const auto nl = s.find('\n');
    const auto head = s.substr(0, nl);
    const auto open = head.find(" (`");
    if (open == std::string_view::npos || open < kJob.size()) return 0;
    // The command may hold anything, this too: the LAST one closes it.
    std::size_t close = std::string_view::npos;
    for (std::string_view verb : {"`) exited with code ", "`) ended (", "`) was stopped by the user."})
        if (const auto p = head.rfind(verb); p != std::string_view::npos && p > open + 2)
            close = close == std::string_view::npos ? p : std::max(close, p);
    if (close == std::string_view::npos) return 0;

    n.id   = std::string{head.substr(kJob.size(), open - kJob.size())};
    n.what = std::string{head.substr(open + 3, close - open - 3)};
    std::string_view rest = head.substr(close + 3);
    closed = true;
    if (rest.starts_with("was stopped")) {
        n.end = Notice::End::Stopped;
        return head.size();
    }
    constexpr std::string_view kExited = "exited with code ";
    if (rest.starts_with(kExited)) {
        n.code = std::atoi(std::string{rest.substr(kExited.size())}.c_str());
        if (*n.code != 0) n.end = Notice::End::Failed;
    }
    if (const auto after = rest.find(" after "); after != std::string_view::npos) {
        auto took = rest.substr(after + 7);
        n.seconds = seconds_of(took.substr(0, took.find(';')));
    }
    if (nl == std::string_view::npos || !head.ends_with("lines of output:")) return head.size();

    const auto body = s.substr(nl + 1);
    const std::string foot = "\n(full output: process_poll " + n.id + ")";
    auto end = body.find(foot);
    std::size_t used = 0;
    if (end != std::string_view::npos) {
        used = nl + 1 + end + foot.size();
    } else {
        closed = false;
        end = std::min(body.find("\n\n" + std::string{kJob}), body.find("\n\n" + std::string{kAgent}));
        end = std::min(end, body.size());
        used = nl + 1 + end;
    }
    n.output = job_output(body.substr(0, end));
    return used;
}

// One subagent notice, up to the next notice or the end.
std::size_t take_agent(std::string_view s, Notice& n) {
    if (!s.starts_with(kAgent)) return 0;
    auto size = std::min(s.find("\n\n" + std::string{kJob}), s.find("\n\n" + std::string{kAgent}));
    size = std::min(size, s.size());
    s = s.substr(0, size);
    const auto nl   = s.find('\n');
    const auto head = s.substr(0, nl);
    n.agent = true;
    // "sa-1 (explorer: Map the auth flow) finished after 3m 12s."
    const auto open  = head.find(" (");
    const auto colon = open == std::string_view::npos ? open : head.find(": ", open);
    const auto close = head.rfind(") ");
    if (colon == std::string_view::npos || close == std::string_view::npos || close < colon) return 0;
    n.id   = std::string{head.substr(kAgent.size(), open - kAgent.size())};
    n.type = std::string{head.substr(open + 2, colon - open - 2)};
    n.what = std::string{head.substr(colon + 2, close - colon - 2)};
    const auto verb = head.substr(close + 2);
    if (verb.starts_with("was stopped"))                n.end = Notice::End::Stopped;
    else if (verb.starts_with("ended without finishing")) n.end = Notice::End::Failed;
    if (const auto after = verb.rfind(" after "); after != std::string_view::npos)
        n.seconds = seconds_of(verb.substr(after + 7));
    if (nl == std::string_view::npos) return size;

    const auto body = s.substr(nl + 1);
    const auto r    = body.find("Subagent report (");
    // What the user told it while it ran comes before the report. Written
    // for the model about "the user"; the reader is them.
    auto lead = body.substr(0, r);
    while (!lead.empty()) {
        const auto e = lead.find('\n');
        auto line = lead.substr(0, e);
        if (line == "The user messaged it while it ran:") line = "You told it while it ran:";
        else if (line == "The user went inside it after it finished and asked:") line = "You followed up:";
        else if (line.starts_with("The user can already read this report")) line = {};
        if (!line.empty()) {
            auto& to = r == std::string_view::npos ? n.output : n.told;
            if (!to.empty()) to += '\n';
            to += line;
        }
        if (e == std::string_view::npos) break;
        lead.remove_prefix(e + 1);
    }
    if (r != std::string_view::npos) n.output = std::string{body.substr(r)};
    return size;
}

std::size_t skip_blank(std::string_view s, std::size_t at) {
    while (at < s.size() && s[at] == '\n') ++at;
    return at;
}

}  // namespace

Parsed parse_message(std::string_view text) {
    Parsed out;
    for (std::size_t at = 0; at < text.size();) {
        Notice n;
        bool closed = false;
        auto size = take_job(text.substr(at), n, closed);
        if (size == 0) size = take_agent(text.substr(at), n);
        if (size == 0) break;
        out.notices.push_back(std::move(n));
        out.used = at + size;
        at = skip_blank(text, out.used);
    }
    return out;
}

Parsed parse_prefix(std::string_view text) {
    Parsed out;
    for (std::size_t at = 0; at < text.size();) {
        Notice n;
        bool closed = false;
        const auto size = take_job(text.substr(at), n, closed);
        if (size == 0 || !closed) break;
        out.notices.push_back(std::move(n));
        at = out.used = skip_blank(text, at + size);
    }
    return out;
}

}  // namespace xibe::tools::bg_notice
