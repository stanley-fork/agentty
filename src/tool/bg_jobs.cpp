// bg_jobs.cpp — what the user can do with a background job from the ^D panel:
// read its newest output and stop it. The list itself lives with the
// observer that feeds it (mcp_tools_bridge.cpp).

#include "xibe/tool/bg_jobs.hpp"
#include "xibe/tool/bg_job_log.hpp"
#include "xibe/tool/bg_wait.hpp"

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <utility>

#include <nlohmann/json.hpp>

#include "xibe/tool/registry.hpp"
#include "xibe/tool/tool.hpp"
#include "xibe/tool/util/utf8.hpp"

namespace xibe::tools::bg_jobs {

namespace {

// The simple commands of a line, split at && || ; | & and newlines outside
// quotes, as their words. Redirections are dropped: they say where output
// goes, not what runs. Good enough to NAME a command, never to judge one.
std::vector<std::vector<std::string>> simple_commands(std::string_view s) {
    std::vector<std::vector<std::string>> out(1);
    std::string word;
    char quote = 0;
    const auto flush = [&] {
        if (!word.empty()) out.back().push_back(std::exchange(word, {}));
    };
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (quote) {
            word += c;
            if (c == quote) quote = 0;
        } else if (c == '\'' || c == '"') {
            word += quote = c;
        } else if (c == '\\' && i + 1 < s.size()) {
            if (s[++i] != '\n') { word += c; word += s[i]; }
        } else if (c == '>' || c == '<') {
            // "2>", "&>", ">>", ">&1", "> file".
            if (word.find_first_not_of("0123456789") == std::string::npos) word.clear();
            flush();
            while (i + 1 < s.size() && std::string_view{"<>& "}.contains(s[i + 1])) ++i;
            while (i + 1 < s.size() && !std::string_view{" \t\n;|&"}.contains(s[i + 1])) ++i;
        } else if (c == '&' && i + 1 < s.size() && s[i + 1] == '>') {
            // The redirection above handles it.
        } else if (c == '\n' || c == ';' || c == '|' || c == '&') {
            flush();
            if (!out.back().empty()) out.emplace_back();
        } else if (c == ' ' || c == '\t' || c == '\r') {
            flush();
        } else {
            word += c;
        }
    }
    flush();
    if (out.back().empty()) out.pop_back();
    return out;
}

bool is_assignment(std::string_view w) {
    const auto eq = w.find('=');
    return eq != std::string_view::npos && eq > 0
        && w.substr(0, eq).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                                             "0123456789_") == std::string_view::npos;
}

bool one_of(std::string_view w, std::initializer_list<std::string_view> set) {
    return std::ranges::find(set, w) != set.end();
}

}  // namespace

std::string job_name(std::string_view command) {
    std::string line{command};
    for (auto& c : line) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    const auto lead = line.find_first_not_of(' ');
    if (lead == std::string::npos) return {};
    line = line.substr(lead, line.find_last_not_of(' ') - lead + 1);

    for (auto& words : simple_commands(command)) {
        std::size_t at = 0;
        // Past what only sets the stage: VAR=x, and programs that run another.
        while (at < words.size()) {
            if (is_assignment(words[at])) { ++at; continue; }
            if (!one_of(words[at], {"timeout", "env", "exec", "nohup", "setsid", "sudo", "time",
                                    "nice", "ionice", "stdbuf", "command"}))
                break;
            ++at;
            // Its flags and their numbers: "timeout -k 5 60", "nice -n 10".
            while (at < words.size()
                   && (words[at].starts_with('-')
                       || (words[at][0] >= '0' && words[at][0] <= '9'
                           && words[at].find_first_not_of("0123456789.smhd") == std::string::npos)))
                ++at;
        }
        if (at == words.size()) continue;
        // A loop or a group is the whole line's doing: name it by the line.
        if (one_of(words[at], {"for", "while", "until", "if", "case", "{", "function"})
            || words[at].starts_with('('))
            return line;
        if (one_of(words[at], {"cd", "export", "set", "source", ".", "echo", "printf", "mkdir",
                               "sleep", "true", ":", "umask", "ulimit", "exit", "wait", "trap"}))
            continue;
        // /usr/bin/node -> node, ./build/xibe -> xibe.
        std::string out = words[at];
        if (const auto slash = out.rfind('/'); slash != std::string::npos && slash + 1 < out.size()
            && out.find_first_of("'\"") == std::string::npos)
            out.erase(0, slash + 1);
        for (std::size_t i = at + 1; i < words.size(); ++i) out += " " + words[i];
        for (auto& c : out) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        return out;
    }
    return line;   // only stage-setting: "sleep 60" is what it is
}

bool stop_by_user(const maya::unlocked& cap, const std::string& id) {
    // Claimed first, so two presses can't both report it.
    const auto job = claim_stop(cap, id);
    if (!job) return false;
    // The same call the model would make: one way to stop a session. It also
    // forgets the job's own end report, so the one below is the only word.
    CallContext ctx;
    ctx.reader       = job->reader;
    ctx.conversation = job->conversation;
    const auto r = tool::DynamicDispatch::execute(cap, "process_stop",
                                                  nlohmann::json{{"id", id}}, ctx);
    // The session was gone: the model stopped it first, and was told.
    if (!r) { settle_user_stop(cap, id, UserStop::Failed); return false; }
    // "Reaped": it ended by itself a moment before. Its own end report is
    // the word the model gets, and the stop above forgot it on the way in.
    if (!r->text.starts_with("Stopped ")) {
        settle_user_stop(cap, id, UserStop::EndedItself);
        return false;
    }
    settle_user_stop(cap, id, UserStop::Stopped);
    Done d;
    d.id           = id;
    d.command      = job->command;
    d.reader       = job->reader;
    d.conversation = job->conversation;
    d.by_user      = true;
    post(cap, std::move(d));
    return true;
}

std::vector<std::string> last_lines(std::string_view raw, std::size_t lines) {
    std::vector<std::string> out;
    std::size_t end = raw.size();
    while (end > 0 && out.size() < lines) {
        const auto nl = raw.rfind('\n', end - 1);
        const std::size_t from = nl == std::string_view::npos ? 0 : nl + 1;
        std::string_view line = raw.substr(from, end - from);
        end = nl == std::string_view::npos ? 0 : nl;
        while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        // The shell tool's note of where the command ended up, not its output.
        if (line.starts_with("__mcp_cwd_")) continue;
        // A progress bar redraws its line: only the last drawing is on screen.
        if (const auto cr = line.rfind('\r'); cr != std::string_view::npos) line.remove_prefix(cr + 1);
        std::string text = util::to_valid_utf8(util::strip_terminal_controls(line));
        if (text.find_first_not_of(" \t") != std::string::npos) out.insert(out.begin(), std::move(text));
    }
    return out;
}

std::vector<std::string> log_tail(Io, const std::string& path, std::size_t lines) {
    constexpr std::streamoff kWindow = 8 * 1024;
    if (path.empty()) return {};
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const std::streamoff size = f.tellg();
    const std::streamoff from = size > kWindow ? size - kWindow : 0;
    f.seekg(from);
    std::string buf(static_cast<std::size_t>(size - from), '\0');
    f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    buf.resize(static_cast<std::size_t>(std::max<std::streamsize>(f.gcount(), 0)));
    // The window starts mid-line: that first piece isn't a line.
    if (from > 0)
        if (const auto nl = buf.find('\n'); nl != std::string::npos) buf.erase(0, nl + 1);
    return last_lines(buf, lines);
}

std::vector<std::string> log_text(Io, const std::string& path) {
    if (path.empty()) return {};
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const std::streamoff size = f.tellg();
    const auto window = static_cast<std::streamoff>(kLogWindow);
    std::streamoff from = size > window ? size - window : 0;
    f.seekg(from);
    std::string buf(static_cast<std::size_t>(size - from), '\0');
    f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    buf.resize(static_cast<std::size_t>(std::max<std::streamsize>(f.gcount(), 0)));
    std::vector<std::string> out;
    if (from > 0) {
        // The window starts mid-line: that first piece isn't a line.
        if (const auto nl = buf.find('\n'); nl != std::string::npos) {
            buf.erase(0, nl + 1);
            from += static_cast<std::streamoff>(nl + 1);
        }
        const auto kb = static_cast<std::size_t>(from) / 1024;
        out.push_back("[... " + (kb >= 1024 ? std::to_string(kb / 1024) + "." + std::to_string(kb % 1024 * 10 / 1024) + " MB"
                                            : std::to_string(std::max<std::size_t>(kb, 1)) + " KB")
                      + " of earlier output elided \xc2\xb7 the whole log: " + path + "]");
    }
    // Forward, one pass: last_lines walks backwards and is quadratic on a
    // log this size.
    std::string_view raw{buf};
    while (!raw.empty() && raw.back() == '\n') raw.remove_suffix(1);
    for (std::size_t p = 0; p <= raw.size() && !raw.empty();) {
        auto nl = raw.find('\n', p);
        if (nl == std::string_view::npos) nl = raw.size();
        std::string_view line = raw.substr(p, nl - p);
        p = nl + 1;
        while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.starts_with("__mcp_cwd_")) continue;
        if (const auto cr = line.rfind('\r'); cr != std::string_view::npos) line.remove_prefix(cr + 1);
        out.push_back(util::to_valid_utf8(util::strip_terminal_controls(line)));
    }
    return out;
}

}  // namespace xibe::tools::bg_jobs
