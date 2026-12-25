#include "xibe/runtime/view/thread/turn/agent_timeline/tool_helpers.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/background_card.hpp"
#include "xibe/tool/bg_jobs.hpp"
#include "xibe/util/digits.hpp"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include "xibe/runtime/view/palette.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/tool_args.hpp"
#include "xibe/tool/util/utf8.hpp"
#include "xibe/domain/ui_live.hpp"   // path_roots, project agents
#include "xibe/runtime/view/look.hpp"
#include "xibe/mcp/client.hpp"        // mcp_tool_mutates

namespace xibe::ui {

namespace {
// An MCP tool that changes things (no readOnlyHint) groups with edits.
bool mcp_mutating(const std::string& n) {
    if (!n.starts_with("mcp__")) return false;
    return mcp::mcp_tool_mutates(n).value_or(false);
}
} // namespace

// ── Display ─────────────────────────────────────────────────────────────

// Pretty title-case for the tool name shown as the timeline event label.
// Maps xibe's lowercase canonical names to brand TitleCase forms.
std::string tool_display_name(const std::string& n) {
    if (n == "read")            return "Read";
    if (n == "write")           return "Write";
    if (n == "edit")            return "Edit";
    if (n == "move")            return "Move";
    if (n == "remove")          return "Remove";
    if (n == "shell")           return "Shell";
    if (n == kBackgroundJob)    return "Shell";   // the card's strip says it was in the background
    if (n == "process_start")   return "Shell";   // a command, like the card it comes back as
    if (n == "process_poll")    return "Process Poll";
    if (n == "process_stop")    return "Process Stop";
    if (n == "grep")            return "Grep";
    if (n == "glob")            return "Glob";
    if (n == "list_dir")        return "List";
    if (n == "repo_map")        return "Repo Map";
    if (n == "todo")            return "Todo";
    if (n == "question")        return "Ask";
    if (n == "web_fetch")       return "Fetch";
    if (n == "web_search")      return "Search";
    if (n == "find_definition") return "Definition";
    if (n == "search_structural") return "Structural";
    if (n == "extract")         return "Extract";
    if (n == "aggregate")       return "Aggregate";
    if (n == "read_filter")     return "Read Filter";
    if (n == "json_query")      return "JSON Query";
    if (n == "outline")         return "Outline";
    if (n == "apply_patch")     return "Patch";
    if (n == "replace")         return "Replace";
    if (n == "rewrite_structural") return "Rewrite";
    if (n == "diagnostics")     return "Diagnostics";
    if (n == "test")            return "Test";
    if (n == "git_status")      return "Git Status";
    if (n == "git_diff")        return "Git Diff";
    if (n == "git_log")         return "Git Log";
    if (n == "git_show")        return "Git Show";
    if (n == "git_blame")       return "Git Blame";
    if (n == "git_commit")      return "Git Commit";
    if (n == "git_branch")      return "Git Branch";
    if (n == "git_stash")       return "Git Stash";
    if (n == "git_rebase")      return "Git Rebase";
    if (n == "git_cherry_pick") return "Git Cherry-Pick";
    if (n == "remember")        return "Remember";
    if (n == "forget")          return "Forget";
    if (n == "wipe_memory")     return "Wipe Memory";
    if (n == "task")            return "Agent";
    if (n == "skill")           return "Skill";
    if (n == "search_docs")     return "Docs Search";
    if (n == "search_code")     return "Code Search";
    if (n == "tool_search")         return "Tool Search";
    if (n == "mcp__resources__read") return "MCP Resource";
    if (n == "mcp__prompts__get")    return "MCP Prompt";
    if (n == "codex_script")         return "Codex Script";
    // MCP tools arrive as `mcp__<server>__<tool>`. Show the tool, then the
    // server it came from: "Search Issues · github", not "Mcp Github
    // Search Issues".
    if (n.rfind("mcp__", 0) == 0) {
        const auto rest = n.substr(5);
        const auto sep  = rest.find("__");
        if (sep != std::string::npos && sep + 2 < rest.size())
            return tool_display_name(rest.substr(sep + 2)) + ui::mark::sep
                 + rest.substr(0, sep);
    }
    // Fallback for any UNMAPPED tool name (MCP-provided tools, a raw name the
    // model emitted, future built-ins not yet in the table above): Title-Case
    // it so the timeline is visually consistent — no tool ever renders as a
    // bare lowercase token. Splits on '_'/'-'/space, upcases each word's first
    // letter, and turns the separators into spaces (e.g. "foo_bar" -> "Foo Bar").
    if (n.empty()) return n;
    std::string out;
    out.reserve(n.size());
    bool at_word_start = true;
    for (char c : n) {
        if (c == '_' || c == '-' || c == ' ') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            at_word_start = true;
            continue;
        }
        if (at_word_start && c >= 'a' && c <= 'z')
            out.push_back(static_cast<char>(c - 'a' + 'A'));
        else
            out.push_back(c);
        at_word_start = false;
    }
    return out;
}

// Tool category — semantic grouping for color + stats badge.
// Compressed tonal scheme so a long sequence of inspect-class tools reads
// as a calm gray list, and the meaningful actions (edit/write/bash) stand
// out as the saturated rows. Status-axis colors (green/red/yellow) are
// reserved for the ✓/✗/⊘ icons and the breathing border — never used as
// category, so green doesn't mean "execute" AND "ok" simultaneously.
//
// Every tool gets a bright, saturated category hue so the header row
// ("✓ Name detail") carries real color across the entire timeline,
// not just the saturated minority. The chrome inside the tool body
// (line gutter, pipe, elision marker) reads in the same hue — the
// tool's color identity carries top-to-bottom.
//
//   inspect (read/grep/glob/list/find/diag/web)  → code_path (bright cyan, "code refs")
//   execute (bash)                                → code_text (cyan, "active")
//   mutate  (edit/write)                          → role_brand (magenta)
//   vcs     (git_*)                               → role_info (blue, "context-shift")
//   plan    (todo)                                → status_warn (yellow, planning)
// The hue for each category is maya::look::ink::tool's decision; this only
// says which category a tool is in.
maya::look::ink::ToolCat tool_category(const std::string& n) {
    using C = maya::look::ink::ToolCat;
    if (n == "edit" || n == "write" || n == "move" || n == "remove"
        || n == "apply_patch" || n == "replace" || n == "rewrite_structural"
        || mcp_mutating(n))
        return C::Mutate;
    if (n == "bash" || n == "shell" || n == "diagnostics" || n == "test"
        || n == kBackgroundJob || n.rfind("process_", 0) == 0)
        return C::Execute;
    if (n == "todo")                  return C::Plan;
    if (n == "question")              return C::Ask;
    if (n == "task")                  return C::Agent;
    if (n.rfind("git_", 0) == 0)      return C::Vcs;
    return C::Inspect;
}

maya::Color tool_category_color(const std::string& n) {
    return maya::look::ink::tool(tool_category(n));
}

std::string_view tool_category_label(const std::string& n) {
    if (n == "edit" || n == "write" || n == "move" || n == "remove"
        || n == "apply_patch" || n == "replace" || n == "rewrite_structural"
        || mcp_mutating(n))
        return "mutate";
    if (n == "bash" || n == "shell" || n == "diagnostics" || n == "test"
        || n == kBackgroundJob || n.rfind("process_", 0) == 0)
        return "execute";
    if (n == "todo")                  return "plan";
    if (n == "question")              return "ask";
    if (n == "task")                  return "agent";
    if (n.rfind("git_", 0) == 0)      return "vcs";
    return "inspect";
}

// ── Status mapping ──────────────────────────────────────────────────────

// `Approved` folds into Running because both render with the same
// in-flight spinner — the widget doesn't need a separate stage.
maya::AgentEventStatus tool_event_status(const ToolUse& tc) {
    if (tc.is_running() || tc.is_approved()) return maya::AgentEventStatus::Running;
    if (tc.is_pending())                     return maya::AgentEventStatus::Pending;
    // The call returned but its work goes on: a ✓ would say it finished.
    if (went_to_background(tc))              return maya::AgentEventStatus::Detached;
    if (tc.is_done())                        return maya::AgentEventStatus::Done;
    if (tc.cancelled_by_user())              return maya::AgentEventStatus::Cancelled;
    // A background card for work someone stopped: nothing went wrong.
    if (tc.is_failed() && (tc.name.value == kBackgroundJob || tc.name.value == "task")
        && tc.args.is_object() && tc.args.value("stopped", false))
        return maya::AgentEventStatus::Cancelled;
    if (tc.is_failed())                      return maya::AgentEventStatus::Failed;
    return maya::AgentEventStatus::Rejected;
}

// ── Detail line ─────────────────────────────────────────────────────────

namespace {

[[nodiscard]] bool safe_bool_arg(const nlohmann::json& args,
                                 const char* key, bool fallback = false) {
    if (!args.is_object()) return fallback;
    auto it = args.find(key);
    return it != args.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

// Relative to the launch cwd, else "~/" under home. The roots come from
// Model::env via the per-frame publish (ui_live.hpp), never from the OS.
std::string pretty_path(std::string p) {
    if (p.empty()) return p;
    const auto roots = xibe::ui_prefs::path_roots();
    const std::string& cwd = roots.cwd;
    if (!cwd.empty() && p.size() > cwd.size()
        && p.compare(0, cwd.size(), cwd) == 0 && p[cwd.size()] == '/')
        return p.substr(cwd.size() + 1);
    const std::string& h = roots.home;
    if (!h.empty() && p.size() > h.size() && p.compare(0, h.size(), h) == 0
        && p[h.size()] == '/')
        return std::string{"~/"} + p.substr(h.size() + 1);
    return p;
}

// Parse the leading count out of a tool output that begins "Found N …"
// (grep: "Found N matches across M files", glob: "Found N file(s):").
// Returns -1 when the output doesn't match, so callers can fall back.
// Counting rendered LINES (the old behaviour) inflated the number —
// grep output includes ### context headers, 2 context lines per hit and
// blank separators, so "· 45 matches" showed for 3 real hits.
[[nodiscard]] int parse_found_count(std::string_view out) {
    constexpr std::string_view kTag = "Found ";
    if (out.rfind(kTag, 0) != 0) return -1;
    int n = 0;
    bool got = false;
    for (std::size_t i = kTag.size(); i < out.size(); ++i) {
        const char c = out[i];
        if (c >= '0' && c <= '9') { n = ::xibe::util::push_digit(n, c); got = true; }
        else break;
    }
    return got ? n : -1;
}

// True line count for a `read`. count_lines(card_output(tc)) is WRONG here: a read
// output is decorated — an optional `display_description` line, an optional
// symbol header, and a trailing `[showing lines A-B of N ...]` / `[... of N
// ...]` hint the tool appends — so re-counting rows inflates the number and
// disagrees with the file. The tool already reports the file's real length as
// the `of N` in that hint (also `of N lines` in the outline/1-KiB fallbacks);
// read it as the authoritative count. Returns -1 when there's no such marker
// (a small file read whole, no truncation), so the caller falls back to a
// plain content-line count.
[[nodiscard]] int parse_read_total_lines(std::string_view out) {
    // read reports the file's real length in two shapes:
    //   • content / 1-KiB fallback: "[showing lines A-B of N ...]" — " of N"
    //     followed by end-of-number + (" lines" | "]" | ";" | " more").
    //   • symbol outline: "path — K definitions across N lines:" — the
    //     count sits after "across ".
    // Scan for both; the last plausible match wins (the marker is always in
    // the trailing hint / header, never earlier prose). Returns -1 when
    // neither shape is present (small file read whole).
    auto num_after = [&](std::size_t i, int& n) -> std::size_t {
        n = 0; bool got = false;
        while (i < out.size() && out[i] >= '0' && out[i] <= '9') {
            n = n * 10 + (out[i] - '0'); got = true; ++i;
        }
        return got ? i : std::string::npos;
    };
    int found = -1;
    for (std::size_t p = out.find(" of "); p != std::string::npos;
         p = out.find(" of ", p + 1)) {
        int n = 0;
        std::size_t e = num_after(p + 4, n);
        if (e == std::string::npos) continue;
        std::string_view rest{out.data() + e, out.size() - e};
        if (rest.rfind(" lines", 0) == 0 || rest.rfind("]", 0) == 0
         || rest.rfind(";", 0) == 0    || rest.rfind(" more", 0) == 0)
            found = n;
    }
    for (std::size_t p = out.find("across "); p != std::string::npos;
         p = out.find("across ", p + 1)) {
        int n = 0;
        std::size_t e = num_after(p + 7, n);
        if (e == std::string::npos) continue;
        std::string_view rest{out.data() + e, out.size() - e};
        if (rest.rfind(" lines", 0) == 0) found = n;
    }
    return found;
}

// The range a `read` actually returned, from its "[showing lines A-B of N"
// footer. first == 0 when there is no such footer (a whole small file).
struct ShownRange { int first = 0, second = 0, total = 0; };
[[nodiscard]] ShownRange parse_read_shown_range(std::string_view out) {
    constexpr std::string_view kTag = "[showing lines ";
    const auto p = out.rfind(kTag);
    if (p == std::string::npos) return {};
    ShownRange r;
    std::size_t i = p + kTag.size();
    auto num = [&](int& v) {
        bool got = false;
        while (i < out.size() && out[i] >= '0' && out[i] <= '9') {
            v = ::xibe::util::push_digit(v, out[i]); got = true; ++i;
        }
        return got;
    };
    if (!num(r.first) || i >= out.size() || out[i] != '-') return {};
    ++i;
    if (!num(r.second)) return {};
    if (out.compare(i, 4, " of ") == 0) { i += 4; num(r.total); }
    return r;
}

} // namespace

// One-line "what this tool is doing" for the timeline. Tool-specific
// so the user can read the sequence at a glance: paths for fs ops, the
// actual command for bash, the pattern for grep, etc. When the tool
// has settled, folds in post-completion stats so the timeline doubles
// as a compact result log without expanding individual cards.
// Concise, human-readable failure reason for a Failed tool, pulled from its
// output. Tool errors render as "[kind] detail" (ToolError::render); we want
// the KIND ("invalid args", "out of workspace", "not found", …) plus a short
// slice of detail so the header tells the user WHY at a glance instead of
// looking identical to a success. Bash carries no [kind] tag — its failure is
// an "[exit code N]" / "[terminated by signal …]" trailer instead — so we sniff
// that too. Returns "" when there's nothing meaningful to show.
static std::string tool_failure_reason(const ToolUse& tc) {
    const std::string_view out = card_output(tc);
    if (out.empty()) return {};

    // A subagent report names WHY in its banner: say that, not "failed".
    if (tc.name.value == "task") {
        if (out.find("wall-clock") != std::string_view::npos)
            return "out of time \xc2\xb7 partial";
        if (out.find("turn budget") != std::string_view::npos)
            return "out of turns \xc2\xb7 partial";
        if (auto p = out.find("[subagent failed: "); p != std::string_view::npos) {
            std::string why{out.substr(p + 18, out.find(']', p) - p - 18)};
            if (why.size() > 40) why = why.substr(0, 39) + ui::mark::ellipsis;
            return why;
        }
        if (out.find("[subagent stopped") != std::string_view::npos) return "stopped";
        if (out.find("cancelled") != std::string_view::npos) return "cancelled";
        return "reported it could not finish";
    }

    // "[kind] detail" — the structured ToolError shape. Several tags can
    // stack ("[unknown] [not found] …"); skip the vague `unknown` one.
    std::string_view rest = out;
    while (!rest.empty() && rest.front() == '[') {
        const auto close = rest.find(']');
        if (close == std::string_view::npos || close < 2 || close > 32) break;
        std::string kind{rest.substr(1, close - 1)};
        // A bracketed exit trailer ("[exit code 1]") is not a kind — fall
        // through to the bash sniff below.
        if (kind.rfind("exit code", 0) == 0 || kind.rfind("terminated", 0) == 0)
            break;
        if (kind != "unknown") return kind;
        rest.remove_prefix(close + 1);
        while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
    }
    if (rest.size() != out.size()) return "failed";
    // Bash-style trailer, wherever it lands in the output.
    if (out.find("[terminated by signal") != std::string::npos)
        return "terminated";
    if (auto p = out.rfind("[exit code "); p != std::string::npos) {
        auto e = out.find(']', p);
        if (e != std::string::npos)
            return std::string{out.substr(p + 1, e - p - 1)};   // "exit code N"
    }
    // Unstructured error text: take the first short line.
    if (out.starts_with("Tool call arguments look incomplete")
     || out.starts_with("tool args truncated"))
        return "args cut off";
    std::string first{out.substr(0, out.find('\n'))};
    if (first.size() > 48) first = first.substr(0, 47) + ui::mark::ellipsis;
    return first;
}

// For a tool with no dedicated header (any MCP tool): what the model asked
// for, from its arguments, the way Claude Code prints `tool(key: value)`.
// Content first (a query, a text, a path), then the rest as key: value, with
// noise dropped (session handles, flags, base64 blobs, nested objects).
// Streaming-aware: before the args parse, the first string value that has
// arrived on the wire is shown.
static std::string summarize_args(const ToolUse& tc) {
    constexpr std::size_t kMax = 80;
    auto clip = [](std::string s, std::size_t max) {
        for (auto& c : s) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (s.size() > max) {
            s.resize(tools::util::safe_utf8_cut(s, max));
            s += ui::mark::ellipsis;
        }
        return s;
    };
    // keys whose value says what the call is about, best first
    static constexpr const char* kLead[] = {
        "query", "topic", "text", "prompt", "q", "pattern", "search", "url", "uri",
        "path", "file", "file_path", "filename", "name", "title", "command", "code",
        "equation", "tool", "match", "find", "target", "selector", "message", "subject"};
    // handles and plumbing that don't tell the user anything
    auto noise = [](std::string_view k) {
        return k == "doc" || k == "session" || k == "session_id" || k == "id" || k == "handle" ||
               k == "author" || k == "track" || k == "display_description" || k == "cursor" ||
               k == "data_base64" || k == "data" || k == "content_base64" || k == "arguments";
    };
    auto scalar = [&](const nlohmann::json& v) -> std::string {
        if (v.is_string()) {
            auto s = v.get<std::string>();
            if (s.size() > 512 && s.find(' ') == std::string::npos) return {};  // a blob, not prose
            return s;
        }
        if (v.is_number_integer()) return std::to_string(v.get<long long>());
        if (v.is_number()) return v.dump();
        if (v.is_boolean()) return {};
        if (v.is_array() && !v.empty() && v.size() <= 4) {
            std::string s;
            for (auto& e : v) {
                if (!e.is_string() && !e.is_number()) return {};
                s += (s.empty() ? "" : ", ") + (e.is_string() ? e.get<std::string>() : e.dump());
            }
            return s;
        }
        return {};
    };
    if (!tc.args.is_object() || tc.args.empty()) {
        // nothing parsed yet: the first string value already on the wire
        for (auto k : kLead)
            if (auto s = pick_streaming_string(tc.args_streaming, k); !s.empty()) return clip(s, kMax);
        return {};
    }
    std::string lead, lead_key;
    for (auto k : kLead) {
        auto it = tc.args.find(k);
        if (it == tc.args.end()) continue;
        if (auto s = scalar(*it); !s.empty()) { lead = s; lead_key = k; break; }
    }
    // a path reads better as the file name (and the folder only if short)
    auto pretty = [&](std::string s) {
        if (s.find('/') == std::string::npos && s.find('\\') == std::string::npos) return s;
        auto pp = pretty_path(s);
        return pp.empty() ? s : pp;
    };
    if (lead_key == "path" || lead_key == "file" || lead_key == "file_path" || lead_key == "filename" ||
        lead_key == "uri")
        lead = pretty(lead);
    // run_tool-style wrappers: show the inner tool's own lead argument too
    std::string out = lead.empty() ? std::string{} : clip(lead, kMax);
    if (lead_key == "tool") {
        if (auto it = tc.args.find("arguments"); it != tc.args.end() && it->is_object()) {
            ToolUse inner;
            inner.args = *it;
            if (auto s = summarize_args(inner); !s.empty()) out += ui::mark::sep + s;
        }
        return out;
    }
    // then a few more short key: value pairs, so "table 2 · row: 3" reads.
    // An object argument (setup, paragraph_format) shows its own pairs, and
    // so does one the model sent as a JSON string.
    auto as_object = [](const nlohmann::json& v) -> nlohmann::json {
        if (v.is_object()) return v;
        if (v.is_string()) {
            const auto& s = v.get_ref<const std::string&>();
            if (s.size() < 2 || s.front() != '{') return nullptr;
            auto j = nlohmann::json::parse(s, nullptr, false);
            if (j.is_object()) return j;
        }
        return nullptr;
    };
    int extra = 0;
    bool full = false;
    auto add_pair = [&](const std::string& k, const std::string& s) {
        if (full || s.empty() || s.size() > 40) return;
        std::string part = k + ": " + s;
        if (extra >= 3 || out.size() + part.size() + 3 > kMax + 20) { full = true; return; }
        if (!out.empty()) out += ui::mark::sep;
        out += part;
        extra++;
    };
    for (auto& [k, v] : tc.args.items()) {
        if (k == lead_key || noise(k)) continue;
        if (auto o = as_object(v); o.is_object()) {
            for (auto& [ik, iv] : o.items()) add_pair(ik, scalar(iv));
            continue;
        }
        add_pair(k, scalar(v));
    }
    // Nothing to say but which document/session: say that rather than "…"
    // (read_document {doc}). A path-like handle shows as its file name.
    if (out.empty())
        for (auto k : {"doc", "document", "session", "handle", "id"})
            if (auto it = tc.args.find(k); it != tc.args.end())
                if (auto s = scalar(*it); !s.empty()) return clip(pretty(s), kMax);
    return out;
}

// The per-tool detail body (success-shaped). tool_timeline_detail wraps this
// to append a uniform failure summary, so no individual tool branch has to
// remember to surface its own failure — one code path owns that.
static std::string tool_timeline_detail_base(const ToolUse& tc) {
    // Streaming-aware string arg: parsed args first (authoritative once the
    // ~120 ms reparse catches up), then a scrape of the raw partial JSON so
    // the value shows the INSTANT its bytes arrive on the wire. Applied
    // uniformly here so EVERY tool's header (command, pattern, query, url,
    // ref, symbol, …) goes live during streaming instead of sitting on a bare
    // "…" — the same fix the file path got, now for all args in one place.
    auto safe = [&](const char* k) -> std::string {
        if (auto v = safe_arg(tc.args, k); !v.empty()) return v;
        return pick_streaming_string(tc.args_streaming, k);
    };
    auto path = tool_path_arg(tc);
    const auto& n = tc.name.value;
    const auto path_pp = pretty_path(path);

    if (n == "read") {
        auto detail = path_pp.empty() ? std::string{ui::mark::ellipsis} : path_pp;
        // Symbol reads are the encouraged idiom — say WHAT was read, not
        // just where. Streaming-live like every other arg via safe().
        if (auto sym = safe("symbol"); !sym.empty())
            detail += ui::mark::sep + sym + "()";
        // Both spellings of the range start (offset / Zed-style start_line).
        int off = safe_int_arg(tc.args, "offset", 0);
        if (off == 0) off = safe_int_arg(tc.args, "start_line", 0);
        if (tc.is_done()) {
            // What was SHOWN, from the tool's own "[showing lines A-B of N]"
            // footer: a 5-line read of a 349-line file reads "131–135 of
            // 349", not "349 lines", which looked like the card's own size.
            if (auto r = parse_read_shown_range(card_output(tc)); r.first > 0) {
                detail += ui::mark::gap_sep + std::to_string(r.first) + ui::mark::range
                        + std::to_string(r.second);
                if (r.total > 0) detail += " of " + std::to_string(r.total);
                return detail;
            }
            if (off > 0) detail += ":" + std::to_string(off);
            // Prefer the file's true length that read reports in its
            // "[showing lines A-B of N]" footer; only re-count the (decorated)
            // output when there's no such marker (small file read whole).
            int lines = parse_read_total_lines(card_output(tc));
            if (lines < 0) lines = count_lines(card_output(tc));
            if (lines > 1) detail += ui::mark::gap_sep + std::to_string(lines) + " lines";
        } else if (off > 0) {
            detail += ":" + std::to_string(off);
        }
        return detail;
    }
    if (n == "write") {
        // LIFECYCLE-STABLE: path only, forever — same rule as edit below.
        // The old Done-only "(N lines, X KB)" echo rewrote the committed
        // header row at settle whenever the streaming write card had
        // pushed its header above the viewport top (tail-window →
        // show_all is a net GROW at that frame → gate → HardReset). The
        // lines/bytes stats render in the settled body footer
        // (show_footer_stats), which paints below the seam.
        return path_pp.empty() ? std::string{ui::mark::ellipsis} : path_pp;
    }
    if (n == "edit") {
        if (path_pp.empty()) return ui::mark::ellipsis;
        // Header detail is LIFECYCLE-STABLE: just the path, forever. No
        // "· N edits" count and no "(…)" output echo — both appear only
        // at terminal, but this detail renders on the event HEADER row,
        // which can commit to native scrollback while the edit streams
        // (the live tail is tall; prose below pushes the card up). A
        // Done-only suffix then REWRITES the committed row on the settle
        // frame — which is a net GROW for edit (windowed hunk → show_all
        // full diff), so maya's gate can only recover by a destructive
        // HardReset (the scrollback_oracle write/edit turn caught this at
        // t*-e-post). The hunk count lives in the settled body's
        // "edit i/N" band headers; nothing is lost.
        return path_pp;
    }
    if (n == "question") {
        // The question in words (one), or how many (several). Settled, the
        // body lists question → answer; the header only adds the outcome.
        std::string asked;
        std::size_t count = 0;
        if (tc.args.is_object()) {
            if (const auto qs = tc.args.find("questions"); qs != tc.args.end()
                && qs->is_array() && !qs->empty()) {
                count = qs->size();
                asked = count > 1 ? std::to_string(count) + " questions"
                                  : safe_arg((*qs)[0], "question");
            } else {
                asked = safe("question");
                count = asked.empty() ? 0 : 1;
            }
        }
        if (asked.empty()) asked = ui::mark::ellipsis;
        if (tc.is_done()) {
            const auto& out = card_output(tc);
            if (out.starts_with("The user pressed Esc")) return asked + "  \xc2\xb7  stopped";
            if (out.find("switched clarifying questions off") != std::string::npos)
                return asked + "  \xc2\xb7  questions are off";
            return asked + "  \xc2\xb7  answered";
        }
        if (tc.is_pending()) return asked + "  \xc2\xb7  waiting for you";
        return asked;
    }
    if (n == "move") {
        // safe() is streaming-aware, so source/destination show live too.
        auto src = pretty_path(safe("source"));
        auto dst = pretty_path(safe("destination"));
        if (src.empty() && dst.empty()) return ui::mark::ellipsis;
        return src + std::string{"  "} + ui::mark::arrow + "  " + dst;
    }
    if (n == "remove") {
        auto detail = path_pp.empty() ? std::string{ui::mark::ellipsis} : path_pp;
        if (safe_bool_arg(tc.args, "recursive"))
            detail += "  \xc2\xb7  recursive";
        return detail;
    }
    if (n == "bash" || n == "shell" || n == "diagnostics") {
        auto cmd = safe("command");
        if (cmd.empty()) {
            // args never arrived (cancelled / cut off): say what it was for.
            auto why = safe("display_description");
            return why.empty() ? std::string{ui::mark::ellipsis} : why;
        }
        // show the real command, not display_description.
        if (auto nl = cmd.find('\n'); nl != std::string::npos)
            cmd = cmd.substr(0, nl) + std::string{" "} + ui::mark::ellipsis;
        if (tc.is_done()) {
            if (went_to_background(tc)) return cmd;   // the card says so (background_departure)
            int rc = parse_exit_code(card_output(tc));
            if (rc != 0) cmd += "  \xc2\xb7  exit " + std::to_string(rc);
        }
        return cmd;
    }
    if (n == "process_start") {
        auto cmd = safe("command");
        if (cmd.empty()) return ui::mark::ellipsis;
        if (auto nl = cmd.find('\n'); nl != std::string::npos)
            cmd = cmd.substr(0, nl) + std::string{" "} + ui::mark::ellipsis;
        return cmd;
    }
    // Work that ended after its call returned: named as a person would, its
    // full command is on the card that started it.
    if (n == kBackgroundJob) {
        const auto cmd = safe("command");
        std::string detail = tools::bg_jobs::job_name(cmd);
        if (detail.empty()) detail = ui::mark::ellipsis;
        if (safe_bool_arg(tc.args, "stopped")) return detail + ui::mark::gap_sep + "stopped by you";
        if (auto it = tc.args.find("code"); it != tc.args.end() && it->is_number_integer()) {
            if (const int code = it->get<int>(); code != 0)
                detail += ui::mark::gap_sep + std::string{"exit "} + std::to_string(code);
        }
        return detail;
    }
    if (n == "process_poll" || n == "process_stop") {
        auto id = safe("id");
        if (id.empty()) id = safe("session_id");
        if (id.empty()) return ui::mark::ellipsis;
        const auto reply = session_reply(tc);
        return reply.state.empty() ? id : id + ui::mark::gap_sep + reply.state;
    }
    if (n == "test") {
        auto detail = safe("command");
        if (detail.empty()) detail = safe("filter");
        if (detail.empty()) detail = safe("target");
        if (detail.empty()) detail = "auto-detect";
        if (auto nl = detail.find('\n'); nl != std::string::npos)
            detail = detail.substr(0, nl) + std::string{" "} + ui::mark::ellipsis;
        return detail;
    }
    if (n == "grep") {
        auto pat = safe("pattern");
        if (pat.empty()) return ui::mark::ellipsis;
        std::string detail = path_pp.empty() ? pat : pat + "  in  " + path_pp;
        if (tc.is_done()) {
            int matches = parse_found_count(card_output(tc));
            if (matches == 0)     detail += "  \xc2\xb7  no matches";
            else if (matches > 0) detail += ui::mark::gap_sep + std::to_string(matches)
                                          + (matches == 1 ? " match" : " matches");
        }
        return detail;
    }
    if (n == "glob") {
        auto pat = safe("pattern");
        if (pat.empty()) return ui::mark::ellipsis;
        std::string detail = pat;
        if (tc.is_done()) {
            const auto out = card_output(tc);
            int hits = parse_found_count(out);
            if (out.starts_with("Found more than "))
                detail += "  \xc2\xb7  500+ hits";
            else if (hits == 0) detail += "  \xc2\xb7  no hits";
            else if (hits > 0)  detail += ui::mark::gap_sep + std::to_string(hits)
                                        + (hits == 1 ? " hit" : " hits");
        }
        return detail;
    }
    if (n == "extract" || n == "aggregate") {
        // Pattern-projection tools: the regex is the story; add the path
        // scope when present. (These previously fell to display_description
        // — BLANK whenever the model omitted it.)
        auto pat = safe("pattern");
        if (pat.empty()) return ui::mark::ellipsis;
        if (pat.size() > 48) {
            pat.resize(tools::util::safe_utf8_cut(pat, 47));
            pat += ui::mark::ellipsis;
        }
        std::string detail = path_pp.empty() ? pat : pat + "  in  " + path_pp;
        // "Extracted N values." / "Aggregated N matches by ..."
        if (tc.is_done()) {
            const std::string_view out = card_output(tc);
            const std::string_view lead = n == "extract" ? "Extracted " : "Aggregated ";
            if (out.starts_with(lead)) {
                int v = 0; std::size_t i = lead.size(); bool got = false;
                while (i < out.size() && out[i] >= '0' && out[i] <= '9' && v < 100000000) {
                    v = v * 10 + (out[i++] - '0'); got = true;
                }
                if (got) {
                    const char* one  = n == "extract" ? " value" : " match";
                    const char* many = n == "extract" ? " values" : " matches";
                    detail += ui::mark::gap_sep + (v == 0 ? std::string{"none"}
                                                    : std::to_string(v) + (v == 1 ? one : many));
                }
            }
        }
        return detail;
    }
    if (n == "read_filter") {
        auto pat = safe("pattern");
        std::string detail = path_pp.empty() ? std::string{ui::mark::ellipsis} : path_pp;
        if (!pat.empty()) detail += ui::mark::gap_sep + pat;
        if (tc.is_done()) {
            // The tool's header has the true count: "path — N matching lines
            // of M". Counting body rows would include the context lines.
            const std::string_view out = card_output(tc);
            int kept = -1;
            constexpr std::string_view kTag = " matching line";
            if (auto at = out.substr(0, out.find('\n')).find(kTag); at != std::string_view::npos) {
                std::size_t b = at;
                while (b > 0 && out[b - 1] >= '0' && out[b - 1] <= '9') --b;
                if (b < at) {
                    kept = 0;
                    for (std::size_t i = b; i < at && kept < 100000000; ++i)
                        kept = kept * 10 + (out[i] - '0');
                }
            }
            if (kept == 0)
                detail += "  \xc2\xb7  no matches";
            else if (kept > 0)
                detail += ui::mark::gap_sep + std::to_string(kept)
                        + (kept == 1 ? " match" : " matches");
        }
        return detail;
    }
    if (n == "json_query") {
        auto q = safe("query");
        if (q.empty()) q = ui::mark::ellipsis;
        return path_pp.empty() ? q : path_pp + ui::mark::gap_sep + q;
    }
    if (n == "outline")
        return path_pp.empty() ? std::string{ui::mark::ellipsis} : path_pp;
    if (n == "apply_patch") {
        // Mirror edit: the path is the identity; hunk count from the patch.
        std::string detail = path_pp.empty() ? std::string{ui::mark::ellipsis} : path_pp;
        auto patch = safe("patch");
        if (!patch.empty()) {
            int hunks = 0;
            for (std::size_t p = 0;
                 (p = patch.find("@@", p)) != std::string::npos; p += 2)
                ++hunks;
            hunks /= 2;   // each hunk header carries a pair of @@
            if (hunks > 0)
                detail += ui::mark::gap_sep + std::to_string(hunks)
                        + (hunks == 1 ? " hunk" : " hunks");
        }
        return detail;
    }
    if (n == "replace") {
        // find → replacement across a glob; the dry-run/apply mode matters.
        auto find_s = safe("find");
        if (find_s.empty()) return ui::mark::ellipsis;
        if (find_s.size() > 32) {
            find_s.resize(tools::util::safe_utf8_cut(find_s, 31));
            find_s += ui::mark::ellipsis;
        }
        std::string detail = find_s;
        if (auto g = safe("glob"); !g.empty()) detail += "  in  " + g;
        if (!safe_bool_arg(tc.args, "apply"))
            detail += "  \xc2\xb7  dry-run";
        return detail;
    }
    if (n == "list_dir") {
        std::string detail = path_pp.empty() ? std::string{"."} : path_pp;
        if (tc.is_done()) {
            // Count real entry rows only. list_dir output can carry a leading
            // `display_description` line and trailing `[>1000 entries, …]` /
            // `[… truncated …]` notices; counting those (as raw count_lines
            // did) over-reports the entry total. Skip the description prepend
            // and any bracketed notice line.
            const std::string desc = safe_arg(tc.args, "display_description");
            int entries = 0;
            const std::string_view out = card_output(tc);
            std::size_t start = 0;
            bool first = true;
            while (start <= out.size()) {
                std::size_t nl = out.find('\n', start);
                std::string_view line{out.data() + start,
                    (nl == std::string::npos ? out.size() : nl) - start};
                const bool is_desc = first && !desc.empty() && line == desc;
                const bool is_notice = !line.empty() && line.front() == '[';
                if (!line.empty() && !is_desc && !is_notice) ++entries;
                first = false;
                if (nl == std::string::npos) break;
                start = nl + 1;
            }
            if (entries > 0) detail += ui::mark::gap_sep + std::to_string(entries) + " entries";
        }
        return detail;
    }
    if (n == "find_definition") {
        std::string detail = safe("symbol");
        if (tc.is_done()) {
            int hits = 0;
            const std::string_view out = card_output(tc);
            for (std::size_t p = 0; (p = out.find("## Matches in ", p)) != std::string::npos; p += 14)
                ++hits;
            if (hits > 0) detail += ui::mark::gap_sep + std::to_string(hits)
                                 + (hits == 1 ? " file" : " files");
        }
        return detail;
    }
    if (n == "search_structural") {
        auto pattern = safe("pattern");
        if (pattern.empty()) pattern = ui::mark::ellipsis;
        if (auto nl = pattern.find('\n'); nl != std::string::npos)
            pattern = pattern.substr(0, nl) + std::string{" "} + ui::mark::ellipsis;
        return path_pp.empty() ? pattern : pattern + "  in  " + path_pp;
    }
    if (n == "repo_map") {
        auto focus = safe("focus");
        auto root = path_pp.empty() ? std::string{"."} : path_pp;
        return focus.empty() ? root : focus + "  in  " + root;
    }
    if (n == "web_fetch") {
        std::string detail = safe("url");
        if (tc.is_done()) {
            const std::string_view out = card_output(tc);
            auto nl = out.find('\n');
            if (nl != std::string::npos && out.starts_with("HTTP ")) {
                auto sp = out.find(' ', 5);
                if (sp != std::string::npos)
                    detail += ui::mark::gap_sep + std::string{out.substr(5, sp - 5)};
            }
        }
        return detail;
    }
    if (n == "web_search") {
        std::string detail = safe("query");
        if (tc.is_done()) {
            int hits = 0;
            const std::string_view out = card_output(tc);
            for (std::size_t p = 0; p + 1 < out.size(); ++p) {
                if ((p == 0 || out[p - 1] == '\n')
                    && std::isdigit(static_cast<unsigned char>(out[p]))
                    && (out[p+1] == '.' || (p + 2 < out.size() && out[p+2] == '.')))
                    ++hits;
            }
            if (hits > 0) detail += ui::mark::gap_sep + std::to_string(hits)
                                 + (hits == 1 ? " result" : " results");
        }
        return detail;
    }
    if (n == "git_show") {
        auto ref = safe("ref");
        if (ref.empty()) ref = "HEAD";
        return path_pp.empty() ? ref : ref + ui::mark::gap_sep + path_pp;
    }
    if (n == "git_blame") {
        std::string detail = path_pp.empty() ? std::string{ui::mark::ellipsis} : path_pp;
        auto start = safe_int_arg(tc.args, "start_line", 0);
        auto end = safe_int_arg(tc.args, "end_line", 0);
        if (start > 0) {
            detail += "  @" + std::to_string(start);
            if (end > start) detail += "-" + std::to_string(end);
        }
        return detail;
    }
    if (n == "git_commit") {
        auto m = safe("message");
        if (auto nl = m.find('\n'); nl != std::string::npos) m = m.substr(0, nl);
        if (tc.is_done()) {
            const std::string_view out = card_output(tc);
            auto open = out.find('[');
            if (open != std::string::npos) {
                auto close = out.find(']', open);
                auto sp = out.find(' ', open + 1);
                if (sp != std::string::npos && sp < close) {
                    std::string hash{out.substr(sp + 1, close - sp - 1)};
                    if (!hash.empty() && hash.size() <= 12)
                        m += ui::mark::gap_sep + hash;
                }
            }
        }
        return m;
    }
    if (n == "git_status" && tc.is_done()) {
        const std::string_view out = card_output(tc);
        std::string branch;
        int modified = 0, staged = 0, untracked = 0, conflicts = 0;
        bool seen_branch = false;
        std::size_t lo = 0;
        while (lo < out.size()) {
            auto eol = out.find('\n', lo);
            std::string_view line{out.data() + lo,
                (eol == std::string::npos ? out.size() : eol) - lo};
            // porcelain v1: optional prepended display_description line(s),
            // then a "## branch...upstream [ahead/behind]" header, then one
            // "XY path" row per change ("?? " = untracked). Anchor on the
            // `## ` line so a description can't be miscounted as a change.
            if (!seen_branch) {
                if (line.starts_with("## ")) {
                    seen_branch = true;
                    std::string_view b = line.substr(3);
                    for (std::string_view pre : {"No commits yet on ", "Initial commit on "})
                        if (b.starts_with(pre)) b.remove_prefix(pre.size());
                    std::size_t cut = b.size();
                    if (auto d = b.find("..."); d != std::string_view::npos)
                        cut = std::min(cut, d);
                    if (auto s = b.find(' '); s != std::string_view::npos)
                        cut = std::min(cut, s);
                    if (!b.starts_with("HEAD (no branch)"))
                        branch = std::string{b.substr(0, cut)};
                }
            } else if (line.size() >= 3 && line[2] == ' ') {
                const char x = line[0], y = line[1];
                if (x == '?' && y == '?')                ++untracked;
                else if (x == 'U' || y == 'U' || (x == 'A' && y == 'A')
                         || (x == 'D' && y == 'D'))      ++conflicts;
                else {
                    if (x != ' ' && x != '?') ++staged;    // index side
                    if (y != ' ' && y != '?') ++modified;  // worktree side
                }
            }
            if (eol == std::string::npos) break;
            lo = eol + 1;
        }
        std::string detail = branch.empty() ? std::string{"(detached)"} : branch;
        if (modified || staged || untracked || conflicts) {
            detail += ui::mark::gap_sep;
            bool first = true;
            auto add = [&](int n_, const char* suffix) {
                if (n_ <= 0) return;
                if (!first) detail += " ";
                detail += std::to_string(n_) + suffix;
                first = false;
            };
            add(modified, "M"); add(staged, "S"); add(untracked, "?");
            add(conflicts, "U");
        } else {
            detail += "  \xc2\xb7  clean";
        }
        return detail;
    }
    if (n == "git_diff" || n == "git_log" || n == "git_status")
        return path_pp.empty() ? std::string{"."} : path_pp;
    if (n == "remember") {
        auto text = safe("text");
        if (text.empty()) return ui::mark::ellipsis;
        if (auto nl = text.find('\n'); nl != std::string::npos)
            text = text.substr(0, nl) + std::string{" "} + ui::mark::ellipsis;
        auto scope = safe("scope");
        if (scope.empty()) scope = "project";
        std::string detail = "[" + scope + "] " + text;
        if (tc.is_done()) {
            const std::string_view out = card_output(tc);
            if (auto p = out.find("id="); p != std::string::npos) {
                auto end = out.find_first_of(")\n ", p + 3);
                if (end != std::string::npos && end - (p + 3) <= 16)
                    detail += ui::mark::gap_sep + std::string{out.substr(p + 3, end - p - 3)};
            }
        }
        return detail;
    }
    if (n == "forget") {
        auto id = safe("id");
        auto sub = safe("substring");
        std::string detail = !id.empty() ? ("id=" + id)
                            : !sub.empty() ? (ui::mark::lquote + sub + ui::mark::rquote)
                            : std::string{ui::mark::ellipsis};
        if (auto nl = detail.find('\n'); nl != std::string::npos)
            detail = detail.substr(0, nl) + std::string{" "} + ui::mark::ellipsis;
        if (tc.is_done()) {
            const std::string_view out = card_output(tc);
            if (out.starts_with("Forgot ")) {
                auto sp = out.find(' ', 7);
                if (sp != std::string::npos) {
                    std::string count{out.substr(7, sp - 7)};
                    detail += ui::mark::gap_sep + count + " removed";
                }
            } else if (out.starts_with("No memory matched")) {
                detail += "  \xc2\xb7  no match";
            }
        }
        return detail;
    }
    if (n == "wipe_memory") {
        auto scope = safe("scope");
        if (scope.empty()) scope = "project";
        const bool confirm = safe_bool_arg(tc.args, "confirm");
        return "[" + scope + "] " + (confirm ? "confirmed wipe" : "preview");
    }
    if (n == "skill") {
        auto name = safe("name");
        return name.empty() ? std::string{ui::mark::ellipsis} : name;
    }
    if (n == "search_docs" || n == "search_code" || n == "tool_search") {
        auto query = safe("query");
        if (query.empty()) return ui::mark::ellipsis;
        if (auto nl = query.find('\n'); nl != std::string::npos)
            query = query.substr(0, nl) + std::string{" "} + ui::mark::ellipsis;
        return query;
    }
    if (n == "mcp__prompts__get") {
        auto name = safe("name");
        return name.empty() ? std::string{ui::mark::ellipsis} : name;
    }
    if (n == "todo") {
        if (tc.args.is_object()) {
            auto it = tc.args.find("todos");
            if (it != tc.args.end() && it->is_array() && !it->empty()) {
                int total = 0, done = 0, in_progress = 0;
                for (const auto& td : *it) {
                    if (!td.is_object()) continue;
                    ++total;
                    auto status_it = td.find("status");
                    auto st = status_it != td.end() && status_it->is_string()
                        ? status_it->get<std::string>() : std::string{"pending"};
                    if (st == "completed")        ++done;
                    else if (st == "in_progress") ++in_progress;
                }
                std::string detail = std::to_string(done) + "/" + std::to_string(total);
                if (in_progress > 0)
                    detail += ui::mark::gap_sep + std::to_string(in_progress) + " in progress";
                return detail;
            }
        }
        return ui::mark::ellipsis;
    }
    if (n == "task") {
        // Header detail: "type · what it's doing". The agent type leads —
        // in a parallel fan-out of subagents it's the discriminator the
        // user scans for. Falls back to the prompt's first line when the
        // model omitted display_description. Once settled, append the turn
        // count parsed from the report header ("Subagent report (type, N
        // turns):") so the card doubles as a compact result log.
        std::string type = safe("agent_type");
        // A call that talks to a RUNNING agent rather than starting one
        // (#156): say which agent and what happened, not "general".
        if (tc.is_terminal()) {
            const std::string_view out = card_output(tc);
            const std::string sid = safe("session_id");
            if (out.starts_with("Sent to sa-"))
                return std::string{"message "} + ui::mark::arrow + " " + sid;
            if (out.starts_with("Stopping sa-"))
                return "stop " + sid;
        }
        // Still streaming its arguments: say so rather than name a type the
        // model hasn't picked (it was "general" for a second, then flipped
        // to "explorer"). Pending/args-streaming only; once the call runs
        // a missing type really is the default.
        if (type.empty() && tc.is_pending())
            return "starting\xe2\x80\xa6";
        if (type.empty()) type = "general";
        // Provenance: a PROJECT-scoped persona rode in on the workspace (a
        // clone could author its role prompt), so tag it so an injected agent
        // is never invisible. Built-in and the user's own agents get no tag —
        // the clean common case. Transparency, not a gate: the agent still
        // runs, its tools still pass the normal permission/sandbox checks.
        std::string type_tag = type;
        bool project = false;
        for (const auto& a : xibe::ui_prefs::path_roots().project_agents)
            if (a == type) { project = true; break; }
        if (project) type_tag += " (project agent)";
        std::string what = safe("display_description");
        if (what.empty()) {
            what = safe("prompt");
            if (auto nl = what.find('\n'); nl != std::string::npos)
                what.resize(nl);
            if (what.size() > 60) {
                what.resize(tools::util::safe_utf8_cut(what, 57));
                what += ui::mark::ellipsis;
            }
        }
        std::string detail = type_tag;
        if (!what.empty()) detail += ui::mark::gap_sep + what;
        // No live counters here: a running card's HEADER row must stay
        // byte-stable once it crosses into native scrollback (see
        // agent_timeline.cpp elapsed_seconds). The turn/tools/time status is
        // the first row of the live BODY instead (task_body.cpp).
        if (tc.is_terminal()) {
            const std::string_view out = card_output(tc);
            // Started in (or moved to) the background: the card settles at
            // once and the live view is the Agents panel (^D).
            if (went_to_background(tc)) return detail;
            if (auto p = out.find("report ("); p != std::string::npos) {
                if (auto end = out.find(')', p); end != std::string::npos) {
                    // "(type, N turns, M tools)" — the type is already
                    // leading the detail; the counts each get their place.
                    std::string_view inner = out.substr(p + 8, end - (p + 8));
                    for (auto comma = inner.find(", "); comma != std::string_view::npos;
                         comma = inner.find(", ")) {
                        inner.remove_prefix(comma + 2);
                        detail += ui::mark::gap_sep + std::string{inner.substr(0, inner.find(", "))};
                    }
                }
            }
        }
        return detail;
    }
    if (n == "git_branch" || n == "git_stash" || n == "git_rebase") {
        // action + its target, e.g. "switch master", "onto origin/master".
        std::string action = safe("action");
        if (action.empty()) action = "list";
        std::string target = safe("name");
        if (target.empty()) target = safe("upstream");
        if (target.empty()) target = safe("ref");
        if (target.empty()) target = safe("message");
        return target.empty() ? action : action + "  " + target;
    }
    if (n == "git_cherry_pick") {
        std::string action = safe("action");
        std::string commits;
        if (tc.args.is_object()) {
            auto it = tc.args.find("commits");
            if (it != tc.args.end() && it->is_array()) {
                for (const auto& c : *it)
                    if (c.is_string()) {
                        if (!commits.empty()) commits += " ";
                        commits += c.get<std::string>();
                    }
            } else if (it != tc.args.end() && it->is_string()) {
                commits = it->get<std::string>();
            }
        }
        if (action.empty() || action == "pick")
            return commits.empty() ? std::string{"pick"} : "pick  " + commits;
        return action;
    }
    if (n == "find_references") {
        auto sym = safe("symbol");
        if (sym.empty()) return ui::mark::ellipsis;
        return path_pp.empty() || path_pp == "." ? sym
                                                 : sym + "  in  " + path_pp;
    }
    if (auto d = safe_arg(tc.args, "display_description"); !d.empty()) return d;
    if (auto d = safe_arg(tc.args, "description"); !d.empty()) return d;
    // A tool with no description (most MCP tools): what it was asked to do,
    // from its arguments.
    return summarize_args(tc);
}

// Public entry: the success-shaped detail plus, for a Failed tool, a uniform
// "· reason" suffix so every failed tool tells the user WHY at a glance (a
// failed edit/read/bash no longer looks identical to a successful one). One
// code path owns the failure summary; individual tool branches stay
// success-only. Rejected/aborted tools are intentionally left plain — they
// weren't errors, and their glyph already says "skipped".
// "(3+ 5-)" from edit / write / apply_patch output, as "+3 −5". The
// minus is U+2212 so the header colouring can't confuse it with a flag.
static std::string change_stat(std::string_view out) {
    for (std::size_t p = out.find(" ("); p != std::string_view::npos;
         p = out.find(" (", p + 2)) {
        std::size_t i = p + 2, a = i;
        while (i < out.size() && out[i] >= '0' && out[i] <= '9') ++i;
        if (i == a || i + 1 >= out.size() || out[i] != '+' || out[i + 1] != ' ') continue;
        const auto add = out.substr(a, i - a);
        i += 2;
        const std::size_t r = i;
        while (i < out.size() && out[i] >= '0' && out[i] <= '9') ++i;
        if (i == r || i + 1 >= out.size() || out[i] != '-' || out[i + 1] != ')') continue;
        const auto rem = out.substr(r, i - r);
        std::string s = "+" + std::string{add};
        if (rem != "0") s += std::string{" "} + ui::mark::minus + std::string{rem};
        return s;
    }
    return {};
}

ToolUse child_as_tool_use(const ToolUse::Child& c,
                          std::chrono::steady_clock::time_point t0) {
    ToolUse kt;
    kt.id   = ToolCallId{c.id};
    kt.name = ToolName{c.name};
    kt.args = c.args;
    const auto fin = t0 + std::chrono::milliseconds{c.ms};
    using S = ToolUse::Child::State;
    if (c.state == S::Done)        kt.status = ToolUse::Done{t0, fin, c.output};
    else if (c.state == S::Failed) kt.status = ToolUse::Failed{t0, fin, c.output};
    else { ToolUse::Running r; r.started_at = t0; kt.status = std::move(r); }
    return kt;
}

std::string tool_timeline_detail(const ToolUse& tc) {
    std::string detail = tool_timeline_detail_base(tc);
    const auto& n = tc.name.value;
    if (tc.is_done() && (n == "edit" || n == "write" || n == "apply_patch")) {
        if (auto st = change_stat(card_output(tc)); !st.empty())
            detail += ui::mark::gap_sep + st;
    }
    // A background job says "exit N" / "stopped by you" itself; its output is
    // the program's, not a tool error to quote a reason from.
    // A background agent's card says why in full right under this row.
    const bool said_below = n == "task" && tc.args.is_object() && tc.args.value("reported", false)
                         && card_output(tc).contains("[subagent failed: ");
    if (tc.is_failed() && n != kBackgroundJob && !said_below) {
        std::string reason = tool_failure_reason(tc);
        if (reason.empty()) reason = "failed";
        // Avoid a redundant "· failed · failed" if a base branch already said it.
        if (detail.find(reason) == std::string::npos)
            detail += detail.empty() ? reason : ui::mark::gap_sep + reason;
    }
    return detail;
}

} // namespace xibe::ui
