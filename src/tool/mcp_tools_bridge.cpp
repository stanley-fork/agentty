// mcp_tools_bridge.cpp — see mcp_tools_bridge.hpp.
//
// Adapts mcp-cpp's make_provider() toolset into xibe ToolDefs. The
// provider owns each Tier-1 tool's implementation; this file owns the
// thin re-wrap: build a ToolDef per advertised tool, dispatch execute()
// into the provider, and read the typed effects and
// FileChanges on its Result back into xibe's ToolOutput.

#include "xibe/tool/mcp_tools_bridge.hpp"
#include "xibe/tool/bg_jobs.hpp"
#include "xibe/tool/bg_wait.hpp"
#include "xibe/tool/util/exec.hpp"   // the host's one way to run a program
#include "xibe/tool/mcp_tools_backends.hpp"

#include "xibe/diff/diff.hpp"
#include "xibe/domain/sandbox_config.hpp"   // kAlwaysMaskedNames: files the read tools refuse
#include "xibe/io/http.hpp"
#include "xibe/rag/rag_adapter.hpp"   // rag::feedback::note_file_opened (learning loop)
#include "xibe/tool/registry.hpp"   // tools::progress::emit
#include "xibe/tool/web_search_plan.hpp"     // web_search: which services, in order
#include "xibe/tool/web_search_policy.hpp"   // web_search: Settings → Web Search
#include "xibe/runtime/app/update/stream_args.hpp"  // canonify_tool_args (`cmd`→`command`)
#include "xibe/tool/spec.hpp"       // spec catalog — effects authority
#include "xibe/tool/util/disk_files.hpp"
#include "xibe/tool/util/gated_files.hpp"   // every file-tool write is gated
#include "xibe/tool/util/fs_helpers.hpp"
#include "xibe/util/home_dir.hpp"   // xibe workspace_root()
#include "xibe/util/url.hpp"

#include <mcp/tools/toolset.hpp>
#include <mcp/tools/host.hpp>
#include <maya/runtime.hpp>

#include <cstdlib>   // std::getenv
#include <mcp/tools/util/fs_helpers.hpp>
#include "xibe/tool/util/sandbox.hpp"
#include "xibe/tool/util/sandbox_netproxy.hpp"   // native_tool_refusal: web tools obey Network
#include "xibe/tool/util/handoff_gate.hpp"
#include "xibe/tool/util/nested_instructions.hpp"
#include <mcp/cap/capability.hpp>
#include <mcp/cap/local.hpp>
#include <mcp/codec.hpp>

#include <algorithm>
#include <array>
#include <cctype>    // std::isalnum — env-name validation in the sandbox hook
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace xibe::tools {

namespace {

namespace mt = ::mcp::tools;

// ── HttpClient adapter ─────────────────────────────────────────────────
//   mcp's web tools call HttpClient::send(HttpRequest{url, ...}) and expect
//   the client to handle TLS + redirect-following + 4xx/5xx delivery as a
//   response (not a transport error). xibe's http::Client returns 4xx/5xx
//   as HttpError::Status and does NOT auto-follow redirects, so this adapter
//   parses the URL, follows 3xx manually, and maps status errors back into
//   an mcp HttpResponse the tool can read.

struct XibeHttpClient final : mt::HttpClient {
    static constexpr int kMaxRedirects = 5;

    // SSRF guard applied to EVERY hop (initial URL AND each redirect target).
    // mcp-cpp's web shell validates only the first URL it's handed; because
    // this adapter follows 3xx itself, a public URL that redirects to
    // 169.254.169.254 (cloud metadata), 127.0.0.1, or an RFC1918 host would
    // otherwise sail straight through. Mirrors mcp's is_blocked_host: folds
    // the many legal IPv4 spellings (decimal/hex/octal/short-form) to a
    // dotted quad before range-checking, plus loopback/link-local/ULA IPv6.
    static bool host_blocked(std::string_view host) {
        if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
            host = host.substr(1, host.size() - 2);
        std::string h{host};
        for (char& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (h.empty()) return true;
        if (h == "localhost" || h.ends_with(".localhost")) return true;
        if (h == "metadata" || h == "metadata.google.internal") return true;
        if (h == "0") return true;
        if (h == "::1" || h == "::") return true;
        if (h.starts_with("fc") || h.starts_with("fd")) return true;   // ULA
        if (h.starts_with("fe8") || h.starts_with("fe9")
            || h.starts_with("fea") || h.starts_with("feb")) return true; // link-local

        // IPv4-mapped / -compatible IPv6 (::ffff:127.0.0.1, ::ffff:a9fe:a9fe,
        // ::127.0.0.1) resolve to the embedded IPv4 and are a classic SSRF
        // filter bypass: the prefix checks above miss them and the dotted-quad
        // parser below rejects them (they contain ':'). If an IPv6 literal
        // carries a trailing IPv4 (dotted, or the last two hex groups of a
        // ::ffff: mapping), fold it to dotted form and let the IPv4 range
        // check below decide. A genuine public IPv6 (2606:4700::1111) has no
        // such embedded v4 and is left to pass — we don't blanket-block v6.
        if (h.find(':') != std::string::npos
            && (h.starts_with("::ffff:") || h.starts_with("::"))) {
            auto last_colon = h.rfind(':');
            std::string tail = h.substr(last_colon + 1);
            if (tail.find('.') != std::string::npos) {
                h = tail;   // ::ffff:127.0.0.1 → "127.0.0.1"
            } else {
                // ::ffff:7f00:0001 — last two hex groups encode the v4.
                auto prev_colon = (last_colon == 0) ? std::string::npos
                                                    : h.rfind(':', last_colon - 1);
                std::string g_hi = (prev_colon != std::string::npos)
                                       ? h.substr(prev_colon + 1, last_colon - prev_colon - 1)
                                       : std::string{};
                auto hex4 = [](const std::string& g, unsigned& v) -> bool {
                    if (g.empty() || g.size() > 4) return false;
                    v = 0;
                    for (char ch : g) {
                        unsigned d;
                        if (ch >= '0' && ch <= '9') d = static_cast<unsigned>(ch - '0');
                        else if (ch >= 'a' && ch <= 'f') d = static_cast<unsigned>(ch - 'a' + 10);
                        else return false;
                        v = v * 16 + d;
                    }
                    return true;
                };
                unsigned hi, lo;
                if (h.starts_with("::ffff:") && !g_hi.empty()
                    && hex4(g_hi, hi) && hex4(tail, lo)) {
                    h = std::to_string((hi >> 8) & 0xff) + "." + std::to_string(hi & 0xff)
                      + "." + std::to_string((lo >> 8) & 0xff) + "." + std::to_string(lo & 0xff);
                }
            }
        }

        // Fold the IPv4 spellings inet_aton/getaddrinfo accept into one u32.
        auto parse_part = [](std::string_view p, unsigned long& v) -> bool {
            if (p.empty()) return false;
            int base = 10;
            if (p.size() >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
                base = 16; p.remove_prefix(2);
                if (p.empty()) return false;
            } else if (p.size() >= 2 && p[0] == '0') { base = 8; p.remove_prefix(1); }
            v = 0;
            for (char ch : p) {
                unsigned dig;
                if (ch >= '0' && ch <= '9') dig = static_cast<unsigned>(ch - '0');
                else if (base == 16 && ch >= 'a' && ch <= 'f') dig = static_cast<unsigned>(ch - 'a' + 10);
                else return false;
                if (dig >= static_cast<unsigned>(base)) return false;
                v = v * static_cast<unsigned long>(base) + dig;
                if (v > 0xffffffffUL) return false;
            }
            return true;
        };
        std::vector<unsigned long> parts;
        std::size_t start = 0;
        bool numeric = true;
        for (std::size_t i = 0; i <= h.size() && numeric; ++i) {
            if (i == h.size() || h[i] == '.') {
                unsigned long v;
                if (!parse_part(std::string_view{h}.substr(start, i - start), v)) { numeric = false; break; }
                parts.push_back(v);
                start = i + 1;
            }
        }
        if (numeric && !parts.empty() && parts.size() <= 4) {
            std::uint32_t ip = 0;
            bool ok = true;
            switch (parts.size()) {
                case 1: ip = static_cast<std::uint32_t>(parts[0]); break;
                case 2: if (parts[0] > 0xff || parts[1] > 0xffffff) { ok = false; break; }
                        ip = static_cast<std::uint32_t>((parts[0] << 24) | parts[1]); break;
                case 3: if (parts[0] > 0xff || parts[1] > 0xff || parts[2] > 0xffff) { ok = false; break; }
                        ip = static_cast<std::uint32_t>((parts[0] << 24) | (parts[1] << 16) | parts[2]); break;
                case 4: if (parts[0] > 0xff || parts[1] > 0xff || parts[2] > 0xff || parts[3] > 0xff) { ok = false; break; }
                        ip = static_cast<std::uint32_t>((parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3]); break;
            }
            if (ok) {
                unsigned a = (ip >> 24) & 0xff, b = (ip >> 16) & 0xff;
                if (a == 127 || a == 0 || a == 10) return true;
                if (a == 169 && b == 254) return true;
                if (a == 172 && b >= 16 && b <= 31) return true;
                if (a == 192 && b == 168) return true;
                if (a == 100 && b >= 64 && b <= 127) return true;
                if (a >= 224) return true;
                return false;   // numeric but public
            }
        }
        return false;
    }

    struct Parsed { std::string host; uint16_t port = 443; std::string path = "/"; bool ok = false; bool ipv6 = false; };

    // TLS-only. util::parse_url keeps IPv6 literals intact (host_blocked
    // sees "::1", not "["), refuses userinfo, and range-checks the port.
    static Parsed parse(std::string_view url) {
        Parsed out;
        auto u = ::xibe::util::parse_url(url, ::xibe::util::SchemePolicy::HttpsOnly);
        if (!u) return out;
        out.host = std::move(u->host);
        out.port = u->port;
        out.path = std::move(u->path);
        out.ipv6 = u->ipv6;
        out.ok   = true;
        return out;
    }

    static std::string resolve_redirect(const Parsed& base, std::string_view loc) {
        while (!loc.empty() && (loc.front() == ' ' || loc.front() == '\t')) loc.remove_prefix(1);
        while (!loc.empty() && (loc.back() == ' ' || loc.back() == '\t')) loc.remove_suffix(1);
        if (loc.empty()) return {};
        if (loc.starts_with("https://")) return std::string{loc};
        if (loc.starts_with("http://")) return {};   // TLS-only
        if (loc.starts_with("//")) return "https:" + std::string{loc};
        std::string out = "https://" + (base.ipv6 ? "[" + base.host + "]" : base.host);
        if (base.port != 443) out += ":" + std::to_string(base.port);
        if (loc.starts_with("/")) { out += std::string{loc}; return out; }
        auto last = base.path.rfind('/');
        out += (last == std::string::npos) ? std::string{"/"} : base.path.substr(0, last + 1);
        out += std::string{loc};
        return out;
    }

    mt::HttpResponse send(const mt::HttpRequest& in) override {
        mt::HttpResponse out;
        std::string url = in.url;
        std::vector<std::string> visited;
        // Per-hop request state: a redirect may downgrade the method and must
        // not carry credentials to a different origin (curl / fetch spec).
        std::string method = in.method;
        std::string body   = in.body;
        std::vector<std::pair<std::string, std::string>> headers = in.headers;
        std::string origin;   // host:port of the FIRST hop

        for (int hop = 0; hop <= kMaxRedirects; ++hop) {
            auto p = parse(url);
            if (!p.ok) { out.status = 0; out.error = "could not parse url: " + url; return out; }
            if (host_blocked(p.host)) {
                out.status = 0;
                out.error  = "blocked host (SSRF guard): " + p.host;
                return out;
            }
            // The sandbox's network rows, the same answer a command gets.
            // --sandbox off is the user opting out; a host that failed to
            // sandbox still gets the gate (same rule as the handoff gate).
            if (util::sandbox::requested_mode() != util::sandbox::Mode::Off) {
                const auto cfg = util::sandbox::config_snapshot();
                if (auto why = util::sandbox::netproxy::native_tool_refusal(
                        static_cast<int>(cfg->net_mode), cfg->allow_ports, cfg->allow_hosts,
                        p.host, static_cast<std::uint16_t>(p.port));
                    !why.empty()) {
                    out.status = 0;
                    out.error  = std::move(why);
                    return out;
                }
            }
            std::string here = p.host + ":" + std::to_string(p.port);
            for (char& c : here) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (hop == 0) origin = here;
            else if (here != origin)
                std::erase_if(headers, [](const auto& kv) {
                    std::string k = kv.first;
                    for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    return k == "authorization" || k == "cookie" || k == "proxy-authorization"
                        || k == "x-api-key" || k == "api-key";
                });

            http::Request req;
            req.method = (method == "POST") ? http::HttpMethod::Post
                       : (method == "HEAD") ? http::HttpMethod::Head
                                            : http::HttpMethod::Get;
            req.host = p.host;
            req.port = p.port;
            req.path = p.path;
            req.body = body;
            // Defense in depth: host_blocked() above rejects obvious internal
            // NAMES/literals fast, but a public hostname can DNS-rebind to an
            // internal IP that the name check can't see. ssrf_guard re-checks
            // the RESOLVED sockaddr at dial time and refuses loopback/private/
            // link-local/metadata targets — the authoritative backstop.
            req.ssrf_guard = true;
            for (const auto& [k, v] : headers) req.headers.push_back({k, v});

            http::Timeouts tos{
                .connect = std::chrono::milliseconds(10'000),
                .total   = std::chrono::milliseconds(30'000),
            };
            auto r = http::default_client(::xibe::IoAccess::grant()).send(req, tos);
            if (!r) {
                // A 4xx/5xx arrives as HttpError::Status — surface it as a
                // real HttpResponse so the web tools can report the code.
                if (r.error().kind == http::HttpErrorKind::Status
                    && r.error().http_status > 0) {
                    out.status = r.error().http_status;
                    return out;
                }
                out.status = 0;
                out.error  = r.error().render();
                return out;
            }

            // Manual redirect following (xibe's client doesn't auto-follow).
            if (r->status >= 300 && r->status < 400 && method != "HEAD") {
                std::string loc;
                for (const auto& h : r->headers)
                    if (h.name == "location") { loc = h.value; break; }
                if (!loc.empty()) {
                    visited.push_back(url);
                    auto nxt = resolve_redirect(p, loc);
                    if (nxt.empty()
                        || std::find(visited.begin(), visited.end(), nxt) != visited.end()) {
                        out.status = r->status;   // give the tool what we have
                        out.body   = std::move(r->body);
                        for (const auto& h : r->headers) out.headers.push_back({h.name, h.value});
                        return out;
                    }
                    // 301/302/303 turn a POST into a body-less GET (what every
                    // browser and curl -L do); 307/308 keep method and body.
                    if (method == "POST" && (r->status == 301 || r->status == 302 || r->status == 303)) {
                        method = "GET";
                        body.clear();
                        std::erase_if(headers, [](const auto& kv) {
                            std::string k = kv.first;
                            for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                            return k == "content-type" || k == "content-length";
                        });
                    }
                    url = std::move(nxt);
                    continue;
                }
            }

            out.status = r->status;
            out.body   = std::move(r->body);
            for (const auto& h : r->headers) out.headers.push_back({h.name, h.value});
            return out;
        }
        out.status = 0;
        out.error  = "too many redirects";
        return out;
    }
};

// ── Result → ExecResult decode ─────────────────────────────────────────
//   Map an mcp cap::Result back into xibe's ExecResult. On error wrap
//   the text in a ToolError; on success carry text + (decoded) FileChange.
//   mcp's FileChange has no hunks (host recomputes), so feed before/after
//   through diff::compute to rebuild the full FileChange the diff-review
//   UI consumes.

ToolError decode_tool_error(std::string text) {
    using K = ErrorKind;
    static constexpr std::array kinds = {
        std::pair{"invalid args", K::InvalidArgs},
        std::pair{"not found", K::NotFound},
        std::pair{"not a file", K::NotAFile},
        std::pair{"not a directory", K::NotADirectory},
        std::pair{"too large", K::TooLarge},
        std::pair{"binary", K::Binary},
        std::pair{"ambiguous", K::Ambiguous},
        std::pair{"no match", K::NoMatch},
        std::pair{"invalid regex", K::InvalidRegex},
        std::pair{"network", K::Network},
        std::pair{"spawn failed", K::Spawn},
        std::pair{"subprocess failed", K::Subprocess},
        std::pair{"io", K::Io},
        std::pair{"out of workspace", K::OutOfWorkspace},
        std::pair{"denied", K::Denied},
        std::pair{"unknown", K::Unknown},
    };
    for (const auto& [label, kind] : kinds) {
        const std::string prefix = "[" + std::string{label} + "] ";
        if (text.starts_with(prefix))
            return ToolError{kind, text.substr(prefix.size())};
    }
    return ToolError::unknown(std::move(text));
}

ExecResult decode_result(const std::string& tool_name, ::mcp::cap::Result r) {
    if (r.is_error)
        return std::unexpected(decode_tool_error(std::move(r.text)));

    ToolOutput out;
    out.text = std::move(r.text);

    // Strip mcp-cpp's output-budget truncation marker before it reaches the
    // UI — but ONLY for file-mutating tools, where it's both noise and safe to
    // drop. The dispatcher (apply_output_budget) appends a line like
    //   "[... N chars elided — output exceeded tool's budget; refine your
    //    request to see more ...]"
    // to bound the WIRE payload. For edit/write/apply_patch/replace the text
    // is a human-readable diff/confirmation AND the COMPLETE change is carried
    // structurally (r.changes below, before/after), so the marker is
    // redundant for the model and actively wrong in the review card (it was
    // rendering a grey "refine your request" line under the diff). For
    // read/grep/bash the marker is left intact — there the model genuinely
    // needs to know output was clipped so it can page/refine.
    {
        const bool mutating =
            tool_name == "edit" || tool_name == "write" ||
            tool_name == "apply_patch" || tool_name == "replace";
        if (mutating) {
            if (auto m = out.text.rfind("[... "); m != std::string::npos) {
                const auto tail = std::string_view{out.text}.substr(m);
                if (tail.find("chars elided") != std::string_view::npos &&
                    tail.find("...]") != std::string_view::npos) {
                    while (m > 0 &&
                           (out.text[m - 1] == '\n' || out.text[m - 1] == ' '))
                        --m;
                    out.text.resize(m);
                }
            }
        }
    }

    // Every file the tool changed, with path/before/after; rebuild the
    // structured hunks the diff-review needs. out.change stays the first for
    // any single-file consumer.
    for (const auto& ch : r.changes) {
        FileChange fc = diff::compute(ch.path, ch.before, ch.after);
        fc.original_contents = ch.before;
        fc.new_contents      = ch.after;
        out.changes.push_back(std::move(fc));
    }
    if (!out.changes.empty()) out.change = out.changes.front();

    // Images the tool surfaced (read on an image file), raw bytes. They
    // become image blocks in this call's tool_result for a vision model; a
    // non-vision model just sees the [image ...] note in out.text, and the
    // wire layer drops them for models that can't see.
    for (auto& im : r.images)
        out.images.push_back(ImageContent{std::move(im.media_type), std::move(im.bytes)});

    (void)tool_name;
    return out;
}

// mcp-cpp's effect set in xibe's terms. Spelled out per tag, so a tag
// added on either side is a compile error here rather than a silent bit
// mismatch.
[[nodiscard]] EffectSet from_mcp(::mcp::cap::EffectSet m) noexcept {
    using ME = ::mcp::cap::Effect;
    EffectSet e;
    if (m.has(ME::ReadFs))  e |= EffectSet{Effect::ReadFs};
    if (m.has(ME::WriteFs)) e |= EffectSet{Effect::WriteFs};
    if (m.has(ME::Net))     e |= EffectSet{Effect::Net};
    if (m.has(ME::Exec))    e |= EffectSet{Effect::Exec};
    return e;
}

// The mcp-cpp tools' memory between calls (read cache, file snapshots,
// background processes, repo graphs), under one maya::guarded. The workspace
// root and read roots are xibe's (main sets one, the skills scanner adds
// the other); they are copied in on every access, so there is one source of
// truth and nothing to mirror.
//
// The tools hand us a function to run on the state. Its shape is the
// library's (a std::function<void(ToolState&)> that may capture anything),
// so it goes through guarded::with_foreign, the one jaal entry that runs a
// borrowed callback under a lock. Sound because mcp-cpp holds no locks and
// starts nothing (its concurrency allowlist is empty), and every with() body
// in it only reads and writes ToolState (process.cpp, repomap.cpp, fs.cpp,
// call_state.hpp); one that blocked would trip held_top() at the wait.
//
// Lock order: the state is a LEAF. StateAccess::with is mcp-cpp's virtual,
// called from inside a tool body with a signature it fixes, so it can't be
// handed a capability; it re-states one here, the single reviewed root for
// mcp-cpp's state callback (tests/lint/allowlist.txt). Sound because the
// only caller is mcp-cpp tool code, which holds no lock of ours: every
// xibe lock body is a captureless function over its own value and can't
// reach a tool body.
//
// Nothing in ToolState can block or lock when destroyed under this lock: a
// process entry is a shared_ptr<const Proc>, and the last reference to a
// Session only runs Session::stop() (an atomic and an eventfd write; see
// JaalSession in tool/util/exec.cpp). So erasing an entry inside with() is
// safe even when it drops the session.
using StateFn = std::function<void(mt::ToolState&)>;

// The sandbox's own path grants, for the native file tools (#152). "Also
// readable" and "Also writable" reached shell commands but not `read`,
// `grep` or `edit`, so a path the user had opened up was refused by the
// very tools the model is told to prefer. The masks come along so a grant
// of ~ never hands the file tools ~/.ssh: the same kAlwaysMasked list and
// user deny list the sandbox applies after every grant. Each entry is
// passed as written and canonicalised (a symlinked ~/.ssh), since the gate
// compares without touching the disk. Applies whether or not the sandbox
// is on: the lists are the user's statement of what xibe may reach.
namespace {
struct SandboxGrants {
    std::vector<std::filesystem::path> read, write, deny;
};

[[nodiscard]] SandboxGrants sandbox_grants_for(const sandbox_cfg::Config& cfg,
                                               const std::string& ws,
                                               const std::string& home) {
    namespace fs = std::filesystem;
    SandboxGrants g;
    auto canon = [](const std::string& p) {
        std::error_code ec;
        auto c = fs::weakly_canonical(fs::path{p}, ec);
        return ec || c.empty() ? fs::path{p}.lexically_normal() : c;
    };
    auto grant = [&](const std::vector<std::string>& in, std::vector<fs::path>& out) {
        for (const auto& raw : in) {
            const auto abs = sandbox_cfg::resolve_user_path(raw, ws, home);
            if (abs.empty()) continue;
            auto c = canon(abs);
            // A grant of `/` would turn the deny list into the only wall.
            if (c == c.root_path()) continue;
            if (std::find(out.begin(), out.end(), c) == out.end()) out.push_back(std::move(c));
        }
    };
    grant(cfg.read_paths, g.read);
    // The Readable scope's own dirs (/usr, /etc's readable files, the $HOME
    // toolchain dirs): `cat /usr/include/stdio.h` works in a command, so
    // `read` must not answer "restart in a parent directory" for it. Only
    // while the sandbox is on: off, there is no scope to mirror.
    if (util::sandbox::requested_mode() != util::sandbox::Mode::Off)
        for (const auto& r : util::sandbox::scope_read_roots(cfg)) {
            std::error_code ec;
            if (!fs::exists(r, ec)) continue;
            auto c = canon(r);
            if (c == c.root_path()) continue;
            if (std::find(g.read.begin(), g.read.end(), c) == g.read.end())
                g.read.push_back(std::move(c));
        }
    grant(cfg.write_paths, g.write);
    g.deny = tools::util::handoff::mask_roots(cfg, ws, home);
    return g;
}

// Memoised on what it is computed from: GuardedToolState::with runs on every
// state access, several per tool call, and the config is sealed at startup.
// Plain strings throughout, so the memo is a sendable value.
[[nodiscard]] SandboxGrants sandbox_grants(const std::string& ws) {
    struct Memo {
        std::vector<std::string> read_in, write_in, deny_in;
        std::string ws;
        bool filled = false;
        std::vector<std::string> read, write, deny;
        sandbox_cfg::FsScope scope = sandbox_cfg::FsScope::Toolchain;
    };
    static maya::snapshot<Memo> memo;
    const auto cfg = util::sandbox::config_snapshot();
    auto paths = [](const std::vector<std::string>& v) {
        return std::vector<std::filesystem::path>(v.begin(), v.end());
    };
    if (const auto m = memo.load(); m->filled && m->ws == ws && m->read_in == cfg->read_paths
        && m->write_in == cfg->write_paths && m->deny_in == cfg->deny_paths
        && m->scope == cfg->fs_scope)
        return SandboxGrants{paths(m->read), paths(m->write), paths(m->deny)};
    const std::string home = ::xibe::util::home_dir_or_empty().string();
    auto g = sandbox_grants_for(*cfg, ws, home);
    auto strings = [](const std::vector<std::filesystem::path>& v) {
        std::vector<std::string> out;
        for (const auto& p : v) out.push_back(p.string());
        return out;
    };
    memo.store(Memo{cfg->read_paths, cfg->write_paths, cfg->deny_paths, ws, true,
                    strings(g.read), strings(g.write), strings(g.deny), cfg->fs_scope});
    return g;
}
}  // namespace

class GuardedToolState final : public mt::StateAccess {
  public:
    explicit GuardedToolState(std::filesystem::path home) {
        maya::thread_root([&](const maya::unlocked& cap) {
            st_.with(cap, [](mt::ToolState& s, std::filesystem::path h) {
                s.home = std::move(h);
                // xibe's own way to widen the boundary, for the refusal text.
                s.widen_hint = "Add it under Settings \xe2\x80\xba Sandbox \xe2\x80\xba Also "
                               "readable, or restart xibe in a parent directory (or with "
                               "--workspace <dir>) to widen the scope.";
                // The native read tools refuse what the sandbox masks for
                // commands (.env, keys, tokens), like zed's private_files.
                for (const char* n : sandbox_cfg::kAlwaysMaskedNames)
                    s.private_names.emplace_back(n);
            }, std::move(home));
        });
    }
    void with(const StateFn& f) override {
        auto ws    = util::workspace_root();
        auto roots = util::read_roots_now();
        auto grants = sandbox_grants(ws.string());
        for (auto& r : grants.read)
            if (std::find(roots.begin(), roots.end(), r) == roots.end()) roots.push_back(std::move(r));
        // One hold: the scope fields and the body see each other atomically.
        // Sandbox off lifts the .env-style NAME masks for the file tools (a
        // project's own .env is the task's, and the shell reads it anyway);
        // the credential dirs and the user's mask list (deny_roots) stay.
        const bool off = util::sandbox::requested_mode() == util::sandbox::Mode::Off;
        const bool anywhere = util::sandbox::files_unbounded();
        if (anywhere) {
            roots.emplace_back("/");
            grants.write.assign(1, std::filesystem::path{"/"});
        }
        auto body = [&](mt::ToolState& s) {
            s.workspace_root = std::move(ws);
            s.read_roots     = std::move(roots);
            s.write_roots    = std::move(grants.write);
            s.deny_roots     = std::move(grants.deny);
            s.disposable_host = util::sandbox::disposable_run();
            s.private_names.clear();
            if (!off)
                for (const char* n : sandbox_cfg::kAlwaysMaskedNames)
                    s.private_names.emplace_back(n);
            f(s);
        };
        maya::thread_root([&](const maya::unlocked& cap) { st_.with_foreign(cap, body); });
    }
  private:
    maya::guarded<mt::ToolState> st_;
};

// Process-lifetime keep-alive for the provider: the ToolDef::execute
// closures capture a shared_ptr to it, but we also park it here so its
// HostServices adapters (incl. the HttpClient) outlive every closure.
struct ProviderKeepAlive {
    std::shared_ptr<::mcp::cap::CapabilityProvider> provider;
    std::shared_ptr<mt::HttpClient>                 http;
    std::shared_ptr<mt::Exec>                       exec;
    std::shared_ptr<mt::StateAccess>                state;
};
ProviderKeepAlive& keep_alive() { static ProviderKeepAlive k; return k; }

// ── Background-job end reports (bg_jobs.hpp) ──────────────────────────────
// One leaf lock over plain data. Each entry is a session mcp-cpp asked us to
// watch; it becomes a report only if it was ADOPTED as a job (the model got
// an id back) and nobody forgot it (the model saw the end itself). The end
// and the adoption can come in either order: a soft-timed-out `shell` can
// end between its timeout and register_proc.
struct BgJobsState {
    struct Watch {
        std::string reader;
        std::string command;
        std::string conversation;
        std::chrono::steady_clock::time_point started{};
        bool        adopted = false;
        std::optional<bg_jobs::Done> ended;   // end seen before adoption
    };
    std::map<std::string, Watch> watching;
    std::vector<bg_jobs::Done>   inbox;
    // Every adopted job, for the user (^D); outlives its Watch.
    std::vector<bg_jobs::Job>    jobs;
    std::uint64_t                jobs_rev = 0;
    // Jobs the user is stopping right now (claim_stop .. settle_user_stop),
    // and the end report of one that ended by itself meanwhile, with its
    // Watch already forgotten by the stop: kept until the stop's outcome
    // says whether it is the word the model gets.
    std::set<std::string>                user_stopping;
    std::map<std::string, bg_jobs::Done> orphan;

    bg_jobs::Job* job(std::string_view id) {
        for (auto& j : jobs) if (j.id == id) return &j;
        return nullptr;
    }
    void job_ended(std::string_view id, std::optional<int> code, const std::string& tail) {
        auto* j = job(id);
        if (!j || !j->running) return;
        j->running = false;
        j->ended   = std::chrono::steady_clock::now();
        j->code    = code;
        j->tail    = tail;
        ++jobs_rev;
        std::size_t over = static_cast<std::size_t>(
            std::ranges::count_if(jobs, [](const auto& x) { return !x.running; }));
        while (over-- > bg_jobs::kKeepEnded) {
            auto oldest = jobs.end();
            for (auto it = jobs.begin(); it != jobs.end(); ++it)
                if (!it->running && (oldest == jobs.end() || it->ended < oldest->ended)) oldest = it;
            jobs.erase(oldest);
        }
    }
    static constexpr std::size_t kInboxCap = 64;   // unread reports kept
    void deliver(bg_jobs::Done d) {
        if (inbox.size() >= kInboxCap) {
            // Make room from the reader that has the most waiting (a
            // finished subagent's jobs nobody will ever read), never by
            // dropping the main conversation's oldest report, which may be
            // the only word that a background subagent finished.
            std::map<std::string, std::size_t> per;
            for (const auto& x : inbox) ++per[x.reader];
            std::string worst;
            std::size_t most = 0;
            for (const auto& [r, n] : per)
                if (n > most) { worst = r; most = n; }
            // Within it, a job's end before a subagent's report (notice).
            auto victim = inbox.end();
            for (auto it = inbox.begin(); it != inbox.end() && victim == inbox.end(); ++it)
                if (it->reader == worst && it->notice.empty()) victim = it;
            for (auto it = inbox.begin(); it != inbox.end() && victim == inbox.end(); ++it)
                if (it->reader == worst) victim = it;
            inbox.erase(victim);
        }
        inbox.push_back(std::move(d));
    }
};
maya::guarded<BgJobsState>& bg_state() {
    static maya::guarded<BgJobsState> s;
    return s;
}

void bg_on_end(const maya::unlocked& cap, std::string id, mt::JobEnd e) {
    bg_state().with(cap, [](BgJobsState& s, std::string id, mt::JobEnd e) {
        // The list first: it shows a job's end whether or not the model saw it.
        s.job_ended(id, e.code, e.tail);
        auto it = s.watching.find(id);
        if (it == s.watching.end()) {
            // Forgotten: the model saw it. Unless it was the USER's stop
            // that forgot it and this end is not that stop's doing; the
            // stop sorts that out (settle_user_stop).
            if (s.user_stopping.contains(id))
                if (const auto* j = s.job(id)) {
                    bg_jobs::Done d;
                    d.id           = id;
                    d.command      = j->command;
                    d.code         = e.code;
                    d.elapsed_ms   = e.elapsed.count();
                    d.tail         = std::move(e.tail);
                    d.reader       = j->reader;
                    d.conversation = j->conversation;
                    s.orphan[id]   = std::move(d);
                }
            return;
        }
        bg_jobs::Done d;
        d.id         = id;
        d.command    = it->second.command;
        d.code       = e.code;
        d.elapsed_ms = e.elapsed.count();
        d.tail       = std::move(e.tail);
        d.reader     = it->second.reader;
        d.conversation = it->second.conversation;
        if (it->second.adopted) {
            s.watching.erase(it);
            s.deliver(std::move(d));
        } else {
            it->second.ended = std::move(d);
        }
    }, std::move(id), std::move(e));
}

class XibeJobObserver final : public mt::JobObserver {
  public:
    std::function<void(mt::JobEnd)> watch(const mt::Call& call, const std::string& id) override {
        const auto& hc = host_call(call.host);
        std::string reader       = hc.ctx ? hc.ctx->reader : std::string{};
        std::string conversation = hc.ctx ? hc.ctx->conversation : std::string{};
        maya::thread_root([&](const maya::unlocked& cap) {
            bg_state().with(cap, [](BgJobsState& s, std::string id, std::string r, std::string c) {
                auto& w = s.watching[id];
                w.reader       = std::move(r);
                w.conversation = std::move(c);
                w.started      = std::chrono::steady_clock::now();
            }, id, std::move(reader), std::move(conversation));
        });
        // Called by the host's pump, on its own thread, holding no lock.
        return [id](mt::JobEnd e) {
            maya::thread_root([&](const maya::unlocked& cap) { bg_on_end(cap, id, std::move(e)); });
        };
    }
    void adopted(const std::string& id, const std::string& command,
                 const std::string& log) override {
        maya::thread_root([&](const maya::unlocked& cap) {
            bg_state().with(cap, [](BgJobsState& s, std::string id, std::string cmd, std::string log) {
                auto it = s.watching.find(id);
                if (it == s.watching.end()) return;
                bg_jobs::Job j;
                j.id           = id;
                j.command      = cmd;
                j.reader       = it->second.reader;
                j.conversation = it->second.conversation;
                j.log          = std::move(log);
                j.started      = it->second.started;
                s.jobs.push_back(std::move(j));
                ++s.jobs_rev;
                if (it->second.ended) {
                    auto d = std::move(*it->second.ended);
                    d.command = std::move(cmd);
                    s.watching.erase(it);
                    s.job_ended(id, d.code, d.tail);
                    s.deliver(std::move(d));
                    return;
                }
                it->second.adopted = true;
                it->second.command = std::move(cmd);
            }, id, command, log);
        });
    }
    void forget(const std::string& id) override {
        maya::thread_root([&](const maya::unlocked& cap) {
            bg_state().with(cap, [](BgJobsState& s, std::string id) {
                if (auto* j = s.job(id)) j->let_go = true;
                s.watching.erase(id);
            }, id);
        });
    }
};

} // namespace

std::vector<ToolDef> build_mcp_tool_defs() {
    auto& ka = keep_alive();
    ka.http = std::make_shared<XibeHttpClient>();
    // Running another program is a capability the HOST supplies, exactly
    // like the HttpClient above: mcp-cpp states what it wants and we do it,
    // over jaal's process + reactor. One implementation, in one place, with
    // the idle-vs-wall policy that the two old poll loops disagreed about.
    ka.exec = util::make_exec();
    // Parallel scans too: mcp-cpp owns no threads, so its grep / structural
    ka.state = std::make_shared<GuardedToolState>(::xibe::util::home_dir_or_empty());

    mt::HostServices svc;
    svc.http = ka.http;
    // Which services web_search tries is the user's choice (Settings → Wire
    // Tools); the source is read on every call, so an edit reaches the next
    // search with no restart and no re-registration.
    svc.web_search_plan = tools::web_search_plan::make_plan_source();
    svc.exec = ka.exec;
    // Every file the tools touch: mcp-cpp does no IO itself, the host does.
    svc.files = std::make_shared<util::GatedFiles>();
    // search / repo map fan out on maya::scope.
    svc.split = util::make_splitter();
    svc.state    = ka.state;
    // process_start / soft-timed-out shell sessions report their end.
    static const auto observer = std::make_shared<XibeJobObserver>();
    svc.job_observer = observer;
    // Inject the host-coupled backends (memory/skill/retriever/subagent).
    // todo stays null — its shell renders identical text with no host state.
    install_host_backends(svc);

    mt::ToolsetConfig cfg;   // all Tier-1 families on by default
    // xibe's own steering. The library describes what each tool does;
    // which tool xibe wants a model to reach for is xibe's call.
    cfg.description_notes = {
        {"shell", "Use for builds, tests, git, etc. Do NOT use for file IO — use "
                  "the write/edit/read tools instead (no cat/echo/sed/heredoc "
                  "to create or modify files)."},
    };
    // XIBE_NO_TRANSFORMS=1 sheds the transform/aggregate/structured-data
    // family (extract/aggregate/replace/read_filter/json_query) — ~5 KB of
    // schema off every request — for a minimal or latency-sensitive profile,
    // WITHOUT losing grep/read/edit. Mirrors XIBE_NO_HOOKS's convention.
    if (const char* v = std::getenv("XIBE_NO_TRANSFORMS");
        v && v[0] && v[0] != '0' && v[0] != 'f' && v[0] != 'F' && v[0] != 'n' && v[0] != 'N')
        cfg.transforms = false;
    // XIBE_NO_JINA=1 stops web_fetch re-rendering SPA shells via r.jina.ai.
    if (const char* v = std::getenv("XIBE_NO_JINA"); v && v[0] && v[0] != '0')
        cfg.jina = false;
    auto provider = mt::make_provider(svc, cfg, "local");
    ka.provider = provider;

    std::vector<ToolDef> defs;
    for (const auto& spec : provider->list()) {
        ToolDef def;
        def.name        = ToolName{spec.name};
        def.description  = spec.description.has_value() ? *spec.description : std::string{};
        def.input_schema = ::mcp::to_json(spec.inputSchema);
        def.origin = ToolOrigin::Native;
        // Effects: xibe's spec catalog is the AUTHORITY for built-in
        // tools — the permission policy reads ToolDef::effects, the parallel
        // scheduler reads spec::lookup()->effects, and the catalog's
        // compile-time proofs (only_known_exec_tools, no_writefs_and_exec_
        // combo, readonly_invariants) are stated against it. mcp-cpp's
        // effects_for_builtin table had drifted (remember/forget/wipe were
        // "pure" there — no prompt despite writing memory.jsonl — and task
        // lacked Exec despite a subagent being able to run bash), which
        // split the gate from the scheduler. Prefer the catalog; the mcp
        // table only covers tools the catalog doesn't know.
        if (const auto* sp = tools::spec::lookup(spec.name)) {
            def.effects                = sp->effects;
            def.scheduling_effects     = tools::spec::sched_effects(*sp);
            def.eager_input_streaming  = sp->eager_input_streaming;
            def.max_output_chars       = sp->max_output_chars;
            def.timeout                = std::chrono::duration_cast<std::chrono::milliseconds>(sp->max_seconds);
            using NativeTrunc = tools::spec::ToolSpec::TruncStrategy;
            def.output_truncation = sp->trunc_strategy == NativeTrunc::Head
                ? OutputTruncation::Head
                : sp->trunc_strategy == NativeTrunc::Tail
                    ? OutputTruncation::Tail
                    : OutputTruncation::HeadTail;
        } else if (const auto fx = mt::effects_for_builtin(spec.name)) {
            def.effects = from_mcp(*fx);
            def.scheduling_effects = def.effects;
        } else {
            // Not a built-in: treat as a writer, like the scheduler does.
            def.effects = EffectSet{Effect::WriteFs};
            def.scheduling_effects = def.effects;
        }

        std::string tool_name = spec.name;
        const bool writes_files = def.effects.has(Effect::WriteFs);
        def.execute = [provider, tool_name, writes_files](const maya::unlocked& cap,
                                            const nlohmann::json& args_in,
                                            const CallContext& ctx) -> ExecResult {
            // Canonify alias keys HERE, at the dispatch boundary.
            //
            // PR #66 canonified at every stream-parse site, which fixes the
            // reported bug (a `cmd`-shaped call failing the required-field
            // guard) but leaves the property depending on where the args came
            // from. Any path that does not pass through those parsers --
            // a replayed thread, a tool call injected by the ACP client, a
            // future transport -- reaches this lambda with `cmd` set and
            // `command` absent, and mcp-cpp's ArgReader has NO alias table
            // (it is str(key)/require_str(key), nothing more), so the
            // executor reads an empty command and runs it.
            //
            // Doing it at the single point every path funnels through makes
            // the invariant "the executor always sees `command`" hold by
            // construction rather than by having remembered to call it at N
            // call sites. The parse-site calls stay: the permission card, the
            // live output panel and the shell-detour check all read
            // tc.args["command"] BEFORE dispatch, so they need the canonical
            // key too. This is the backstop, not a replacement.
            nlohmann::json args = args_in;
            (void)::xibe::app::detail::canonify_tool_args(tool_name, args);

            // Settings → Web Search. The wire seam already keeps web_search
            // off the request when it is disabled; this is the backstop for
            // every call that did not come from one — a replayed thread, a
            // tool call an ACP client injects, a model that remembers the
            // tool from earlier in the session. Read per call, so a pane edit
            // reaches the next search with no catalog rebuild.
            if (tool_name == "web_search") {
                const auto policy = tools::web_search_policy::current();
                if (web_search_cfg::mode(policy) == web_search_cfg::Mode::Off)
                    return std::unexpected(ToolError::denied(
                        "web_search is turned off (Settings \xe2\x86\x92 Web "
                        "Search). Answer from what you already know, or ask "
                        "the user to turn it back on."));
                args = web_search_cfg::rewrite_args(policy, std::move(args));
            }

            // LEARNING LOOP (win side): the agent ACTING on a file shortly
            // after search_docs surfaced a passage from it is the implicit
            // relevance signal — the passage pointed somewhere worth acting
            // on. `read` is the baseline signal; `edit`/`write` are STRONGER
            // (a confirmed mutation, not just a look), so credit those paths
            // too. Sub-microsecond no-op when nothing was recently surfaced.
            if (tool_name == "read" || tool_name == "edit" ||
                tool_name == "write") {
                if (auto it = args.find("path"); it != args.end() && it->is_string())
                    rag::feedback::note_file_opened(cap, it->get_ref<const std::string&>());
                else if (auto fp = args.find("file_path");
                         fp != args.end() && fp->is_string())
                    rag::feedback::note_file_opened(cap, fp->get_ref<const std::string&>());
            }
            // MASKS. What reads back empty to a command must not be one
            // `read` away (#152's other half). GatedFiles enforces it on every
            // read, write and walk; this is where the model gets the reason.
            for (const char* key : {"path", "file_path", "source", "destination"}) {
                auto it = args.find(key);
                if (it == args.end() || !it->is_string() || it->get_ref<const std::string&>().empty())
                    continue;
                std::filesystem::path p{it->get_ref<const std::string&>()};
                if (p.is_relative() && !p.string().starts_with("~")) p = util::project_root() / p;
                const bool writing = writes_files && std::string_view{key} != "source";
                if (auto v = tools::util::handoff::check_masked(p, tool_name, writing); !v.allowed)
                    return std::unexpected(ToolError::denied(std::move(v.reason)));
            }

            // TRUST HANDOFF GATE. Before the bytes land, not after.
            //
            // This is the enforcement half of the Sandbox pane's "Agent writes
            // host-executed files" row, which until now persisted a policy
            // that nothing read. It sits here rather than inside the sandbox
            // because the sandbox is the wrong altitude: writing
            // .vscode/tasks.json is an ordinary write to a path the agent is
            // allowed to write, and the escape happens later, outside, when
            // VS Code runs it. No mount namespace sees that.
            //
            // All four authoring tools, not just `write`: `edit` can add a
            // credential helper to an existing .git/config, `apply_patch` can
            // do it in a diff, and `move` can walk an inert file into a
            // trusted name -- which is the Cursor 3.0.0 bug (a .git directory
            // under another name) in reverse. Gating only `write` would leave
            // three doors open and read as covered.
            if (tool_name == "write" || tool_name == "edit" ||
                tool_name == "apply_patch" || tool_name == "move") {
                // `move` names its target `destination`; the rest use `path`
                // or `file_path`. Checking the DESTINATION is the point for a
                // move -- the source being inert is exactly the attack.
                for (const char* key : {"destination", "path", "file_path"}) {
                    auto it = args.find(key);
                    if (it == args.end() || !it->is_string()) continue;
                    auto v = tools::util::handoff::check(
                        it->get_ref<const std::string&>(), tool_name);
                    if (!v.allowed)
                        return std::unexpected(
                            ToolError::denied(std::move(v.reason)));
                    break;   // one path per call; first key present wins
                }
            }
            // Removing xibe's own config, or moving it aside, resets the
            // policy in it to the shipped default. GatedFiles refuses that at
            // the syscall too; this is where the model gets the reason.
            if (tool_name == "remove" || tool_name == "move") {
                const char* key = tool_name == "move" ? "source" : "path";
                if (auto it = args.find(key); it != args.end() && it->is_string()) {
                    auto v = tools::util::handoff::check_own_removal(
                        it->get_ref<const std::string&>(), tool_name);
                    if (!v.allowed)
                        return std::unexpected(ToolError::denied(std::move(v.reason)));
                }
            }

            // SHELL-PATH DETECTION. The gate above needs a path argument, and
            // `shell` has none -- it hands over an opaque string, which is how
            // `cat > .vscode/tasks.json` walked past a policy that correctly
            // knew the path was dangerous.
            //
            // Parsing the command was rejected (grammar arms race; see
            // docs/design/shell-write-gate.md and the long note in
            // handoff_gate.hpp). So instead: observe the FILESYSTEM. Snapshot
            // the trusted-shape paths, run the call, compare. No quoting trick
            // evades it because it never looks at the command.
            //
            // Detection, not prevention: by the time we can compare, the bytes
            // are written. Refusing afterwards would be theatre -- the honest
            // outcome is a loud, attributable event on the feed the Sandbox
            // pane already renders. A read-only bind is the prevention half
            // and needs a mount namespace, so it cannot be the only answer on
            // the hardened hosts claybin exists to serve.
            const bool watchable =
                tool_name == "shell" || tool_name == "process_start" ||
                tool_name == "test" || tool_name == "diagnostics";
            // Guarded git commands, refused before the command runs. Text-level
            // by design: a guard on intent, while the read-only git binds are
            // the wall (see git_command_matches).
            if (watchable)
                if (auto c = args.find("command"); c != args.end() && c->is_string())
                    if (auto v = tools::util::handoff::check_git_command(
                            c->get_ref<const std::string&>(), tool_name);
                        !v.allowed)
                        return std::unexpected(ToolError::denied(std::move(v.reason)));
            // The git_* tools, as the command line they amount to: `git_branch
            // action=create` is `git branch create`, enough for a list entry like
            // `git branch` or `git stash` to match. Read-only tools match nothing
            // a list would sensibly hold, so they are checked the same way.
            if (tool_name.starts_with("git_")) {
                std::string line = "git " + std::string{tool_name.substr(4)};
                std::ranges::replace(line, '_', '-');
                if (auto a = args.find("action"); a != args.end() && a->is_string())
                    line += " " + a->get<std::string>();
                if (auto v = tools::util::handoff::check_git_command(line, tool_name); !v.allowed)
                    return std::unexpected(ToolError::denied(std::move(v.reason)));
            }
            tools::util::handoff::TrustedSnapshot before;
            if (watchable)
                before = tools::util::handoff::snapshot_trusted(
                    ctx.workspace.empty() ? tools::util::workspace_root().string()
                                          : ctx.workspace);

            // The call's context rides along: mcp-cpp hands `host` back to
            // xibe's Exec / SkillResolver / SubagentRunner untouched. The
            // snapshot goes with it so the sandbox doesn't walk again.
            const HostCall host{&ctx, watchable && !before.empty() ? &before : nullptr};
            ::mcp::cap::Request req{tool_name, args};
            req.progress = ctx.progress;
            req.reader   = ctx.reader;
            req.commit_trailers = ctx.commit_trailers;
            // What this request can reach, so the shell's tips never send the
            // model to a tool its plan left out. No plan: say nothing (all).
            if (ctx.search_scope) {
                std::vector<std::string> reach = ctx.search_scope->loaded;
                reach.insert(reach.end(), ctx.search_scope->on_demand.begin(),
                             ctx.search_scope->on_demand.end());
                req.reachable_tools = std::move(reach);
            }
            req.host     = &host;
            req.scope_workspace   = ctx.workspace;
            req.scope_extra_roots = ctx.extra_roots;
            req.scope_project     = ctx.project;
            const auto merged = ctx.merged_stop();
            req.stop      = merged->get_token();
            req.cancelled = [&ctx] { return ctx.cancelled(); };
            req.background = ctx.background;   // Ctrl+B: stop waiting (#167)
            // Write lanes are taken by the dispatcher, around this whole call
            // (tool.hpp, write_lanes.hpp), not here.
            auto r = provider->execute(req);

            std::vector<std::string> git_undoable;
            if (watchable && !before.empty()) {
                // Name the command, not the tool: "shell" tells a user nothing
                // about what happened. This is the one place the opaque string
                // earns its keep -- explaining after the fact, never deciding.
                std::string who = tool_name;
                if (auto c = args.find("command");
                    c != args.end() && c->is_string())
                    who = c->get_ref<const std::string&>();
                (void)tools::util::handoff::review_trusted(before, who, git_undoable);
            }

            // The shell tool runs through JaalExec, not run_shell_command, so
            // the denial note has to be added here or the model never sees it.
            if ((tool_name == "shell" || tool_name == "test")
                && tools::util::sandbox::is_active()
                && r.text.find("failed with exit code ") != std::string::npos
                && tools::util::sandbox::looks_like_denial(r.text)) {
                // Relative names in the output are relative to where it ran.
                std::string cwd = ctx.workspace.empty()
                    ? tools::util::workspace_root().string() : ctx.workspace;
                if (auto c = args.find("cd"); c != args.end() && c->is_string()) {
                    const std::filesystem::path d{c->get_ref<const std::string&>()};
                    cwd = (d.is_absolute() ? d : std::filesystem::path{cwd} / d).string();
                }
                tools::util::sandbox::record_denials(r.text, cwd);
                r.text += tools::util::sandbox::denial_note();
            }

            // A file under a folder with its own AGENTS.md / CLAUDE.md: hand
            // the model those rules the first time it reads there (the
            // prompt only carries the root's and the cwd's).
            if (tool_name == "read" && !r.is_error) {
                std::string path;
                for (const char* key : {"path", "file_path"})
                    if (auto it = args.find(key); it != args.end() && it->is_string()) {
                        path = it->get<std::string>();
                        break;
                    }
                if (!path.empty() && !path.starts_with("~")) {
                    const std::filesystem::path root = ctx.workspace.empty()
                        ? tools::util::workspace_root() : std::filesystem::path{ctx.workspace};
                    // The main thread reads as ""; key it by conversation.
                    const std::string who = !ctx.reader.empty() ? ctx.reader
                                          : "conversation:" + ctx.conversation;
                    r.text += tools::util::nested_instructions::for_read(
                        who, path, root, root,
                        [](const std::filesystem::path& f) {
                            return tools::util::handoff::check_masked(f, "read", false).allowed;
                        });
                }
            }

            auto out = decode_result(tool_name, std::move(r));
            if (out) out->git_undoable = std::move(git_undoable);
            return out;
        };
        defs.push_back(std::move(def));
    }

    // Reorder to xibe's recall-bias layout: the direct working tools
    // first (edit ahead of write — the cheapest nudge against whole-file
    // rewrites), the host-coupled tools (memory/task/skill/search_docs) last
    // so the model's strong first-listed bias stays on read/edit/bash. The
    // provider lists host-coupled shells first (registration order), so
    // without this the working tools sink to the bottom of the wire payload.
    static const std::vector<std::string_view> kOrder = {
        "read", "edit", "apply_patch", "write", "move", "remove", "shell", "script",
        "process_start", "process_poll", "process_stop",
        "grep", "glob", "list_dir",
        "search_structural",
        "extract", "aggregate", "read_filter", "replace",
        "json_query",
        "outline", "repo_map",
        "todo", "web_fetch", "web_search", "find_definition",
        "diagnostics", "test",
        "git_status", "git_diff", "git_log", "git_show", "git_blame", "git_commit",
        "git_branch", "git_stash", "git_rebase", "git_cherry_pick",
        "remember", "forget", "wipe_memory", "task", "skill", "search_docs",
        "search_code",
    };
    auto rank = [](std::string_view n) -> std::size_t {
        for (std::size_t i = 0; i < kOrder.size(); ++i)
            if (kOrder[i] == n) return i;
        return kOrder.size();   // unknown → after the known set, stable
    };
    std::stable_sort(defs.begin(), defs.end(),
        [&](const ToolDef& a, const ToolDef& b) {
            return rank(a.name.value) < rank(b.name.value);
        });
    return defs;
}

namespace bg_jobs {

namespace {
std::vector<Done> take_for(BgJobsState& s, std::string_view reader) {
    std::vector<Done> out;
    for (auto it = s.inbox.begin(); it != s.inbox.end();) {
        if (it->reader == reader) { out.push_back(std::move(*it)); it = s.inbox.erase(it); }
        else ++it;
    }
    return out;
}
bool has_for(const BgJobsState& s, std::string_view reader) {
    for (const auto& d : s.inbox) if (d.reader == reader) return true;
    return false;
}
}  // namespace

std::vector<Done> wait_take(const maya::unlocked& cap, std::stop_token stop,
                            std::string_view reader) {
    // A report wakes the wait at once (the guarded notifies on every with()),
    // and so does the stop; the bound is only a net. It was 500 ms, to notice
    // the stop: two wakeups a second for the life of an idle app, and a quit
    // that waited out the rest of a slice.
    while (!stop.stop_requested()) {
        auto [got, ok] = bg_state().wait_with_for(cap, stop, std::chrono::seconds{30},
            [](const BgJobsState& s, const std::string& r) { return has_for(s, r); },
            [](BgJobsState& s, std::string r) { return take_for(s, r); },
            std::string{reader});
        (void)ok;
        if (!got.empty()) return std::move(got);
    }
    return {};
}

std::vector<Done> take(const maya::unlocked& cap, std::string_view reader) {
    return bg_state().with(cap, [](BgJobsState& s, std::string r) { return take_for(s, r); },
                           std::string{reader});
}

std::vector<Open> open_for(const maya::unlocked& cap, std::string_view reader) {
    return bg_state().with(cap, [](const BgJobsState& s, std::string r) {
        std::vector<Open> out;
        for (const auto& [id, w] : s.watching)
            if (w.adopted && w.reader == r) out.push_back({id, w.command, false});
        for (const auto& d : s.inbox)
            if (d.reader == r && d.notice.empty()) out.push_back({d.id, d.command, true});
        return out;
    }, std::string{reader});
}

void post(const maya::unlocked& cap, Done d) {
    bg_state().with(cap, [](BgJobsState& s, Done d) { s.deliver(std::move(d)); }, std::move(d));
}

void post_for_test(const maya::unlocked& cap, Done d) {
    post(cap, std::move(d));
}

std::vector<Job> jobs(const maya::unlocked& cap) {
    return bg_state().read(cap, [](const BgJobsState& s) { return s.jobs; });
}

std::uint64_t wait_jobs_past(const maya::unlocked& cap, std::uint64_t since,
                             std::chrono::milliseconds d) {
    return wait_jobs_past(cap, std::stop_token{}, since, d);
}

std::uint64_t wait_jobs_past(const maya::unlocked& cap, std::stop_token stop, std::uint64_t since,
                             std::chrono::milliseconds d) {
    auto [rev, ok] = bg_state().wait_read_for(cap, std::move(stop), d,
        [](const BgJobsState& s, std::uint64_t n) { return s.jobs_rev > n; },
        [](const BgJobsState& s, std::uint64_t) { return s.jobs_rev; },
        since);
    (void)ok;
    return rev;
}

std::optional<Job> claim_stop(const maya::unlocked& cap, const std::string& id) {
    return bg_state().with(cap, [](BgJobsState& s, std::string id) -> std::optional<Job> {
        auto* j = s.job(id);
        if (!j || !j->running || j->by_user) return std::nullopt;
        j->by_user = true;
        s.user_stopping.insert(id);
        return *j;
    }, id);
}

void settle_user_stop(const maya::unlocked& cap, const std::string& id, UserStop how) {
    bg_state().with(cap, [](BgJobsState& s, std::string id, UserStop how) {
        s.user_stopping.erase(id);
        auto orphan = s.orphan.extract(id);
        if (how == UserStop::Stopped) return;   // the caller's notice is the word
        auto* j = s.job(id);
        if (!j) return;
        j->by_user = false;                     // not the user's doing after all
        if (how == UserStop::Failed) return;    // the model stopped it, and knows
        j->let_go = false;
        if (!orphan.empty()) {
            // It ended after the stop had forgotten its report: here it is.
            s.deliver(std::move(orphan.mapped()));
        } else if (j->running) {
            // Reaped, but its end hasn't been reported yet: watch it again,
            // so that report is delivered when it comes.
            auto& w = s.watching[id];
            w.reader       = j->reader;
            w.command      = j->command;
            w.conversation = j->conversation;
            w.started      = j->started;
            w.adopted      = true;
        }
        // Otherwise its end was reported before the stop forgot anything.
    }, id, how);
}

}  // namespace bg_jobs

} // namespace xibe::tools
