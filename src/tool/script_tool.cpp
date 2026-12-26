// xibe::tools::script_tool — see the header.

#include <maya/core/target.hpp>
#include "xibe/tool/script_tool.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if !MAYA_OS_WINDOWS
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <mcp/tools/util/utf8.hpp>

#include "xibe/domain/sandbox_config.hpp"
#include "xibe/tool/hooks.hpp"                // PreToolUse: a bridged call is a tool call
#include "xibe/tool/tool.hpp"                 // DynamicDispatch: the one way a tool body runs
#include "xibe/tool/util/exec.hpp"            // run_child, confine_child
#include "xibe/tool/util/fs_helpers.hpp"      // workspace_root, project_root
#include "xibe/tool/util/handoff_gate.hpp"    // trusted-file review, as for shell
#include "xibe/tool/util/sandbox.hpp"
#include "xibe/tool/util/utf8.hpp"            // progress_tail

namespace xibe::tools::script_tool {

namespace {

// Runs BEFORE the model's code, in the same interpreter. Everything it needs
// lives inside _xibe_boot() so the model's globals hold only `tools` and
// `ToolError`. The bridge fd is made non-inheritable so programs the script
// starts never see it.
constexpr std::string_view kPrelude = R"PY(
import sys as _sys
class ToolError(Exception):
    """A tool call from a script failed or was refused."""
def _xibe_boot():
    import os, json
    fd = -1
    try:
        if "XIBE_TOOL_FD" in os.environ:
            fd = int(os.environ["XIBE_TOOL_FD"])
            os.set_inheritable(fd, False)
        elif os.environ.get("XIBE_TOOL_SOCK"):
            import socket
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(os.environ["XIBE_TOOL_SOCK"])
            fd = os.dup(s.fileno())   # non-inheritable, like the socket
            s.close()
    except (ValueError, OSError):
        fd = -1
    os.environ.pop("XIBE_TOOL_SOCK", None)
    os.environ.pop("XIBE_TOOL_FD", None)
    pending = [b""]
    def call(name, args):
        if fd < 0:
            raise ToolError("tool bridge unavailable")
        data = (json.dumps({"tool": name, "args": args}) + "\n").encode()
        while data:
            data = data[os.write(fd, data):]
        buf = pending[0]
        while b"\n" not in buf:
            chunk = os.read(fd, 1 << 16)
            if not chunk:
                raise ToolError("tool bridge closed")
            buf += chunk
        line, _, pending[0] = buf.partition(b"\n")
        reply = json.loads(line)
        if not reply.get("ok"):
            raise ToolError(reply.get("text", ""))
        return reply.get("text", "")
    class Tools:
        """tools.<name>(**args) -> str: call a read-only xibe tool."""
        def __getattr__(self, name):
            if name.startswith("__"):
                raise AttributeError(name)
            def fn(**kw):
                return call(name, kw)
            fn.__name__ = name
            return fn
        def __call__(self, name, **kw):
            return call(name, kw)
    return Tools()
tools = _xibe_boot()
del _xibe_boot
_code = _sys.argv[1]
del _sys.argv[1:]
exec(compile(_code, "<script>", "exec"), {"__name__": "__main__", "tools": tools, "ToolError": ToolError})
)PY";

// Tools a script may not call even though their effects look harmless:
// stateful (todo, process_*), interactive (question), recursive (task,
// script), or the catalog loader.
constexpr std::string_view kDeniedNames[] = {
    "todo", "process_start", "process_poll", "process_stop",
    "question", "task", "script", "tool_search",
};

// What the sandbox lets commands reach decides whether a script may use the
// network tools: a script must not get through the bridge what it couldn't
// get from its own sockets.
[[maybe_unused]] bool net_allowed_now() {
    if (!util::sandbox::is_active()) return true;
    return util::sandbox::config_snapshot()->net_mode != sandbox_cfg::NetMode::None;
}

#if !MAYA_OS_WINDOWS
// execvp's lookup, in the parent: refuse cleanly when there is no python3
// instead of letting the child die with 127.
std::optional<std::string> find_python() {
    const char* path = std::getenv("PATH");
    std::string_view p = path && *path ? path : "/usr/local/bin:/usr/bin:/bin";
    while (!p.empty()) {
        const auto colon = p.find(':');
        std::string dir{p.substr(0, colon)};
        p = colon == std::string_view::npos ? std::string_view{} : p.substr(colon + 1);
        if (dir.empty()) continue;
        std::string cand = dir + "/python3";
        if (::access(cand.c_str(), X_OK) == 0) return cand;
    }
    return std::nullopt;
}
#endif

#if !MAYA_OS_WINDOWS
// One script run's channel to xibe, closed (and its socket dir removed) when
// the run is over.
struct Channel {
    int our_end = -1;      // connected end, or the listener
    int child_end = -1;    // fd-3 mode only
    std::string dir;       // listener mode: the private dir
    std::string sock_path;

    Channel() = default;
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    ~Channel() {
        for (int fd : {our_end, child_end}) if (fd >= 0) ::close(fd);
        if (!sock_path.empty()) ::unlink(sock_path.c_str());
        if (!dir.empty()) ::rmdir(dir.c_str());
    }

    std::optional<std::string> open_pair() {
        int sv[2] = {-1, -1};
#if MAYA_OS_LINUX
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
            return std::string{"socketpair: "} + std::strerror(errno);
#else
        // darwin has no SOCK_CLOEXEC: set it after the fact.
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
            return std::string{"socketpair: "} + std::strerror(errno);
        for (int fd : sv) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
        our_end = sv[0];
        child_end = sv[1];
        return std::nullopt;
    }

    // A fresh 0700 dir (mkdtemp) holding one listening socket. Only this user
    // can reach the path, and run_child checks the peer's credentials anyway.
    std::optional<std::string> open_listener() {
        std::error_code ec;
        std::string base = std::filesystem::temp_directory_path(ec).string();
        if (ec || base.empty()) base = "/tmp";
        // A socket path holds ~104 bytes (darwin; 108 on linux) and a TMPDIR
        // can be nearly that long by itself. /tmp always fits.
        static constexpr std::string_view kLeaf = "/xibe-script-XXXXXX/tool.sock";
        if (base.size() + kLeaf.size() >= sizeof(sockaddr_un{}.sun_path)) base = "/tmp";
        std::string tmpl = base + "/xibe-script-XXXXXX";
        if (!::mkdtemp(tmpl.data())) return std::string{"mkdtemp: "} + std::strerror(errno);
        dir = tmpl;
        ::chmod(dir.c_str(), 0700);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        const std::string path = dir + "/tool.sock";
        if (path.size() >= sizeof a.sun_path) return std::string{"socket path too long: "} + path;
        std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return std::string{"socket: "} + std::strerror(errno);
        our_end = fd;
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0)
            return std::string{"bind: "} + std::strerror(errno);
        sock_path = path;
        if (::listen(fd, 4) != 0) return std::string{"listen: "} + std::strerror(errno);
        return std::nullopt;
    }
};
#endif

[[maybe_unused]] std::string describe_end(const util::ChildResult& r, int timeout_s) {
    if (r.timed_out_idle || r.timed_out_wall)
        return "[script killed: timed out after " + std::to_string(timeout_s) + "s]";
    if (r.cancelled) return "[script cancelled]";
    if (r.signalled) return "[script killed by signal " + std::to_string(r.signal) + "]";
    if (r.exited && r.exit_code != 0) return "[script exited with code " + std::to_string(r.exit_code) + "]";
    return {};
}

}  // namespace

std::string_view prelude() noexcept { return kPrelude; }

std::string cap_head_tail(std::string s, std::size_t max) {
    if (s.size() <= max) return s;
    const std::size_t tail = max / 3;
    const std::size_t head = max - tail;
    std::string out = s.substr(0, head);
    out += "\n[... " + std::to_string(s.size() - head - tail) + " bytes omitted ...]\n";
    out += s.substr(s.size() - tail);
    return ::mcp::tools::util::to_valid_utf8(std::move(out));
}

std::string refusal(const ToolDef* td, std::string_view name, bool net_allowed) {
    const std::string n{name};
    for (auto d : kDeniedNames)
        if (d == name) return "tool '" + n + "' cannot be called from a script";
    if (!td) return "unknown tool '" + n + "'";
    if (td->origin != ToolOrigin::Native)
        return "tool '" + n + "' is not a native read-only tool; call it directly";
    if (withheld_by_policy(*td)) return "tool '" + n + "' is disabled by settings";
    if (td->effects.has(Effect::WriteFs) || td->effects.has(Effect::Exec))
        return "tool '" + n + "' can modify files or run programs; scripts may only call "
               "read-only tools (call it directly instead)";
    if (td->effects.has(Effect::Net) && !net_allowed)
        return "tool '" + n + "' needs the network, which the sandbox policy denies";
    return {};
}

std::string Bridge::handle_line(std::string_view line) {
    auto reply = [](bool ok, std::string text) {
        return nlohmann::json{{"ok", ok}, {"text", std::move(text)}}
            .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    };
    nlohmann::json req = nlohmann::json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object())
        return reply(false, "malformed request: expected {\"tool\": name, \"args\": {...}}");
    const auto t = req.find("tool");
    if (t == req.end() || !t->is_string() || t->get_ref<const std::string&>().empty())
        return reply(false, "malformed request: missing \"tool\"");
    nlohmann::json args = nlohmann::json::object();
    if (const auto a = req.find("args"); a != req.end() && !a->is_null()) {
        if (!a->is_object()) return reply(false, "malformed request: \"args\" must be an object");
        args = *a;
    }
    if (calls >= max_calls)
        return reply(false, "call limit reached: a script may make at most "
                                + std::to_string(max_calls) + " tool calls");
    ++calls;
    if (!dispatch) return reply(false, "tool bridge unavailable");
    ExecResult r = dispatch(t->get<std::string>(), args);
    if (r) return reply(true, std::move(r->text));
    return reply(false, r.error().render());
}

const ToolDef& def() {
    static const ToolDef d = [] {
        ToolDef t;
        t.name.value = std::string{kName};
        t.description =
            "Run a short Python 3 program that calls xibe's read-only tools as "
            "functions: tools.<name>(**args) returns the tool's text output (str) "
            "and raises ToolError on failure. Only what the program prints comes "
            "back. Prefer it when you would otherwise chain several read/search "
            "calls (grep, then read the hits, then count). Runs in the shell "
            "sandbox; at most 200 tool calls.";
        t.input_schema = {
            {"type", "object"},
            {"properties", {
                {"code", {{"type", "string"},
                          {"description", "Python 3 source; print the result."}}},
                {"timeout", {{"type", "integer"},
                             {"description", "Seconds (default 60, max 600)."}}},
                {"display_description", {{"type", "string"},
                                         {"description", "One-line summary for the UI."}}},
            }},
            {"required", {"code"}},
        };
        t.origin = ToolOrigin::Native;
        // It runs a model-written program: gated and scheduled like `shell`.
        t.effects = EffectSet{Effect::Exec};
        t.scheduling_effects = t.effects;
        t.max_output_chars = 32'000;
        t.output_truncation = OutputTruncation::HeadTail;
        t.timeout = std::chrono::milliseconds{0};   // the run owns its clocks
        t.execute = [](const maya::unlocked& cap, const nlohmann::json& args,
                       const CallContext& ctx) -> ExecResult {
            const auto code_it = args.find("code");
            if (code_it == args.end() || !code_it->is_string()
                || code_it->get_ref<const std::string&>().empty())
                return std::unexpected(ToolError::invalid_args("`code` (a Python 3 program) is required"));
            const std::string& code = code_it->get_ref<const std::string&>();
            if (code.size() > kMaxCodeBytes)
                return std::unexpected(ToolError::too_large(
                    "`code` is over " + std::to_string(kMaxCodeBytes) + " bytes; keep scripts short"));
            int timeout_s = kDefaultTimeoutS;
            if (const auto to = args.find("timeout"); to != args.end() && to->is_number())
                timeout_s = std::clamp(to->get<int>(), 1, kMaxTimeoutS);
#if MAYA_OS_WINDOWS
            (void)cap; (void)ctx; (void)timeout_s;
            return std::unexpected(ToolError::spawn("the script tool is not available on Windows"));
#else
            namespace sb = util::sandbox;
            if (sb::requested_mode() == sb::Mode::On && !sb::is_active())
                return std::unexpected(ToolError::denied(
                    "the sandbox is required but not active, so scripts cannot run"));
            const auto python = find_python();
            if (!python)
                return std::unexpected(ToolError::spawn("python3 was not found on PATH"));

            // The bridge channel. Under claybin on Linux: a socketpair, one end
            // on fd 3 through claybin's FdMap. Otherwise (no sandbox, or macOS)
            // the child is spawned by jaal, which carries no extra fds, so it
            // connects to a listening socket in a fresh 0700 dir instead;
            // run_child accepts one connection from this user (and, on Linux,
            // from the child's own tree) and stops listening.
            const bool fd_bridge = MAYA_OS_LINUX && sb::is_active()
                                   && sb::detected_backend() == sb::Backend::Claybin;
            Channel chan;
            if (auto bad = fd_bridge ? chan.open_pair() : chan.open_listener())
                return std::unexpected(ToolError::spawn(std::move(*bad)));

            const std::string ws = ctx.workspace.empty() ? util::workspace_root().string()
                                                         : ctx.workspace;
            util::ChildRun run;
            run.argv = {*python, "-I", "-u", "-c", std::string{kPrelude}, code};
            run.cwd = ctx.project.empty() ? util::project_root().string() : ctx.project;
            run.env = {
                {"NO_COLOR", "1"}, {"CLICOLOR", "0"}, {"TERM", "dumb"}, {"PAGER", "cat"},
                {"GIT_PAGER", "cat"}, {"GIT_TERMINAL_PROMPT", "0"},
                {"PYTHONUNBUFFERED", "1"}, {"PYTHONDONTWRITEBYTECODE", "1"},
            };
            if (fd_bridge) {
                run.env.emplace_back("XIBE_TOOL_FD", "3");
                run.pass_fd = chan.child_end;
            } else {
                run.env.emplace_back("XIBE_TOOL_SOCK", chan.sock_path);
                run.bridge_listens = true;
            }
            run.split_stderr = true;
            run.idle = std::chrono::seconds{timeout_s};
            run.wall = std::chrono::seconds{timeout_s};
            run.max_output_bytes = 4u * 1024u * 1024u;
            // One token for the call's cancels: it wakes the run's wait.
            const auto cancel = ctx.merged_stop();
            run.stop = cancel->get_token();
            if (ctx.progress)
                run.on_progress = [&ctx](std::string_view all) {
                    ctx.emit(::mcp::tools::util::to_valid_utf8(std::string{util::progress_tail(all)}));
                };

            // Every bridged call goes through the dispatcher with a copy of
            // this call's context: same workspace scope, cancel tokens and
            // reader. No progress sink: a nested call must not repaint the
            // script's card.
            const bool net_ok = net_allowed_now();
            Bridge bridge;
            bridge.dispatch = [&](const std::string& name, const nlohmann::json& a) -> ExecResult {
                const auto td = tools::find(name);
                if (auto why = refusal(td ? td.def : nullptr, name, net_ok); !why.empty())
                    return std::unexpected(ToolError::denied(std::move(why)));
                // PreToolUse hooks, as for a call the model makes directly.
                // Without this a hook that keeps `read` out of a directory
                // saw only the outer `script` call, and `tools.read(...)`
                // inside it returned the file. Nobody can answer a prompt
                // from in here, so "ask" denies, as in a headless run.
                nlohmann::json args = a;
                {
                    using P = hooks::PreToolDecision::Permission;
                    const auto stop = ctx.merged_stop();
                    auto pre = hooks::run_pre_tool(name, args, {}, {}, stop->get_token());
                    if (pre.permission == P::Deny)
                        return std::unexpected(ToolError::denied(
                            "blocked by PreToolUse hook: " + pre.reason));
                    if (pre.permission == P::Ask)
                        return std::unexpected(ToolError::denied(
                            "a PreToolUse hook asked for confirmation, which a call made "
                            "from a script cannot get"
                            + (pre.reason.empty() ? std::string{} : ": " + pre.reason)));
                    if (pre.updated_args) args = std::move(*pre.updated_args);
                }
                CallContext sub = ctx;
                sub.progress = {};
                sub.children = {};
                return ::xibe::tool::DynamicDispatch::execute_with(cap, td, name, args, sub);
            };
            run.bridge_fd = chan.our_end;
            run.on_bridge_line = [&bridge](std::string_view line) { return bridge.handle_line(line); };

            // The same posture `shell` gets, and the same after-the-fact
            // review of trusted files (a script can write what shell can).
            const auto before = util::handoff::snapshot_trusted(ws);
            if (auto bad = util::confine_child(run, ctx.extra_roots, before.empty() ? nullptr : &before))
                return std::unexpected(ToolError::spawn(std::move(*bad)));
            const auto r = util::run_child(run);
            std::vector<std::string> undoable;
            if (!before.empty()) (void)util::handoff::review_trusted(before, "script", undoable);
            if (!r.started)
                return std::unexpected(ToolError::spawn("script did not start: " + r.start_error));

            std::string out = cap_head_tail(::mcp::tools::util::to_valid_utf8(r.output), kStdoutCap);
            if (r.truncated) out += "\n[stdout truncated]";
            const std::string end = describe_end(r, timeout_s);
            if (!end.empty() || !r.err.empty()) {
                // stderr only matters when something went wrong; a traceback
                // ends there, so keep its tail.
                std::string err = ::mcp::tools::util::to_valid_utf8(r.err);
                if (err.size() > 6000) err = "..." + err.substr(err.size() - 6000);
                if (!err.empty() && (!end.empty() || r.output.empty())) {
                    if (!out.empty() && out.back() != '\n') out += '\n';
                    out += "[stderr]\n" + ::mcp::tools::util::to_valid_utf8(std::move(err));
                }
            }
            if (!end.empty()) {
                if (!out.empty() && out.back() != '\n') out += '\n';
                out += end;
            }
            out += "\n[" + std::to_string(bridge.calls) + " tool call"
                 + (bridge.calls == 1 ? "" : "s") + "]";
            const bool failed = r.timed_out_idle || r.timed_out_wall || r.cancelled
                                || r.signalled || (r.exited && r.exit_code != 0);
            if (failed) return std::unexpected(ToolError::subprocess(std::move(out)));
            ToolOutput o;
            o.text = std::move(out);
            o.git_undoable = std::move(undoable);
            return o;
#endif
        };
        return t;
    }();
    return d;
}

}  // namespace xibe::tools::script_tool
