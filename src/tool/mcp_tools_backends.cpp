// mcp_tools_backends.cpp — the xibe-side HostServices backends the
// mcp-cpp toolset's host-coupled SHELLS dispatch into.
//
//   mcp-cpp owns the protocol surface for remember/forget/wipe, todo,
//   skill, search_docs, and task — names, schemas, arg parsing, scope
//   validation, dedup/dry-run messaging, formatting. But the DATA and the
//   WORK for those tools live in xibe: the JSONL memory store, the
//   Agent-Skills engine, the RAG pipeline, the subagent loop. This file is
//   the inversion-of-control seam: each backend is a small class deriving
//   an `mcp::tools::*` interface and delegating to xibe's existing
//   subsystem, with the EXACT arg→backend mapping, scope vocabulary, and
//   output formatting the native tool bodies had.
//
//   Built + installed by build_mcp_tool_defs() (mcp_tools_bridge.cpp).

#include "xibe/util/user_root.hpp"
#include "xibe/tool/mcp_tools_backends.hpp"
#include "xibe/tool/bg_jobs.hpp"   // background-job notices in the run loop
#include "xibe/tool/unrun_work.hpp"   // "it works" on work nothing ran (#159)
#include "xibe/tool/headless_aids.hpp"   // repeat guard, time checks, review, probe
#include "xibe/tool/agent_feed.hpp"   // what a running subagent's card is sent
#include "xibe/tool/agent_jobs.hpp"   // background subagents, steering (#156)
#include "xibe/tool/bg_wait.hpp"      // an attached task's wait on its own run
#include "xibe/runtime/app/wire_audit.hpp"
#include "xibe/runtime/app/wire_view.hpp"   // a run that summarises itself
#include "xibe/util/home_dir.hpp"

#include "xibe/scope/scope.hpp"
#include "xibe/config/inventory.hpp"   // kAgentsLayout — the one declaration
#include "xibe/tool/memory_store.hpp"
#include "xibe/tool/hooks.hpp"   // PreToolUse/PostToolUse in subagents and `xibe run`
#include "xibe/tool/skills.hpp"
#include "xibe/tool/subagent.hpp"
#include "xibe/tool/registry.hpp"   // CallContext
#include "xibe/tool/tool_loading.hpp"
#include "xibe/tool/tool_plan.hpp"
#include "xibe/tool/host_call.hpp"
#include "xibe/tool/tool.hpp"       // tool::DynamicDispatch, ToolUse, Message …
#include "xibe/tool/util/partial_json.hpp"   // args salvage for truncated tool JSON
#include "xibe/tool/util/utf8.hpp"           // progress_tail
#include "xibe/runtime/app/update/stream_args.hpp"  // canonify_tool_args (`cmd`→`command`)

#include "xibe/provider/anthropic/provider.hpp"
#include "xibe/provider/anthropic/transport.hpp"
#include "xibe/provider/error_class.hpp"
#include "xibe/provider/openai/transport.hpp"
#include "xibe/provider/parallel_fanout.hpp"
#include "xibe/prefill/gather.hpp"   // default_system_prompt, learned_ids_in_prompt
#include "xibe/prefill/policy.hpp"
#include "xibe/domain/retrieved_context.hpp"
#include "xibe/domain/run_claims.hpp"
#include "xibe/domain/static_assert_msg.hpp"
#include "xibe/domain/tool_prune.hpp"   // long runs clear old tool outputs
#include "xibe/provider/provider.hpp"
#include "xibe/provider/selection.hpp"
#include "xibe/provider/credentials.hpp"
#include "xibe/provider/wire.hpp"

#include "xibe/rag/rag_adapter.hpp"
#include "xibe/rag/embed_secret.hpp"
#include <thread>
#include "xibe/io/persistence.hpp"
#include "xibe/io/run_threads.hpp"
#include "xibe/tool/util/fs_helpers.hpp"
#include "xibe/tool/util/shell_reads.hpp"
#include "xibe/store/store.hpp"

#include "xibe/mcp/client.hpp"   // mcp_resources / mcp_read_resource seams
#include "xibe/util/background.hpp"
#include "xibe/util/dbglog.hpp"
#include "xibe/util/logx.hpp"
#include "xibe/util/parse_num.hpp"

#include <mcp/tools/host.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <optional>
#include <stop_token>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <maya/runtime.hpp>

namespace xibe::tools {

namespace {

namespace mt  = ::mcp::tools;
namespace fs  = std::filesystem;
using json    = nlohmann::json;

// Machine-readable event stream for headless runs, enabled by
// `xibe run --events jsonl` (and the older XIBE_TRACE_TOOLS=1,
// which now selects the same stream).
//
// WHY THIS EXISTS. A benchmark harness driving `xibe run` needs to
// know which tools were called and whether they worked. Until this, the
// only machine-visible signal was a Unicode gear glyph in the rendered
// Activity view — and that glyph is only emitted on the SUBAGENT path,
// never by a plain `run`. At least one external harness grepped for it,
// got nothing, and recorded its tool-call columns as "NA" rather than a
// misleading zero. The data existed (tool.exec, with timings) but only
// in the log file, which a sandboxed run throws away on teardown.
//
// So: one JSON object per line, on STDERR. stderr because run/acp/
// mcp-serve keep stdout for the report itself, and a harness that merges
// the two streams still gets both.
//
//   {"ev":"tool","seq":3,"tool":"read","ms":12,"ok":true,
//    "args_sha":"a3f1c09d"}
//   {"ev":"tool","seq":4,"tool":"edit","ms":4,"ok":false,
//    "err":"invalid_args: no such file","args_sha":"77b2e410"}
//
// args_sha, not args: a repeat-detector needs to know two calls were
// IDENTICAL, not what they contained. Tool arguments carry paths, env
// values and command lines, and the harnesses that want this run xibe
// sandboxed precisely to keep that data in. A hash answers the question
// without being a leak, and needs no XIBE_LOG_BODIES-style gate.
enum class EventFormat { Off, Jsonl };

[[nodiscard]] EventFormat event_format() {
    static const EventFormat fmt = [] {
        // --events jsonl wins; XIBE_TRACE_TOOLS is the older spelling.
        if (const char* e = std::getenv("XIBE_EVENTS");
            e && e[0] && std::string_view{e} == "jsonl")
            return EventFormat::Jsonl;
        const char* v = std::getenv("XIBE_TRACE_TOOLS");
        const bool on = v && v[0] && v[0] != '0' && v[0] != 'f' && v[0] != 'F'
                          && v[0] != 'n' && v[0] != 'N';
        return on ? EventFormat::Jsonl : EventFormat::Off;
    }();
    return fmt;
}

// FNV-1a over the argument JSON. Short, stable across runs and
// processes, and not reversible into the arguments it stands for.
[[nodiscard]] std::string args_digest(std::string_view args) {
    std::uint32_t h = 2166136261u;
    for (unsigned char c : args) { h ^= c; h *= 16777619u; }
    char buf[9];
    std::snprintf(buf, sizeof(buf), "%08x", h);
    return std::string{buf};
}

// One event line. Never throws: a diagnostic stream must not be able to
// take down the run it is describing.
void emit_event(nlohmann::json j) noexcept {
    if (event_format() == EventFormat::Off) return;
    try {
        static std::atomic<unsigned long long> seq{0};
        j["seq"] = seq.fetch_add(1, std::memory_order_relaxed);
        const std::string line = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        std::fprintf(stderr, "%s\n", line.c_str());
    } catch (...) {
        // Out of memory formatting a diagnostic line: drop the line.
    }
}

void emit_tool_event(std::string_view tool, long long ms, bool ok,
                     std::string_view err, std::string_view args) noexcept {
    if (event_format() == EventFormat::Off) return;
    try {
        nlohmann::json j{
            {"ev",   "tool"},
            {"tool", tool},
            {"ms",   ms},
            {"ok",   ok},
            {"args_sha", args_digest(args)},
        };
        if (!ok && !err.empty()) j["err"] = err;
        emit_event(std::move(j));
    } catch (...) {}
}

// Model output for `xibe run --events jsonl`: reasoning and answer text as
// it streams, batched per line so a harness isn't flooded with one-char
// events. Only the top-level run emits these, not nested subagents.
class TextEvents {
public:
    explicit TextEvents(bool on, int turn) : on_(on), turn_(turn) {}
    TextEvents(const TextEvents&) = delete;
    TextEvents& operator=(const TextEvents&) = delete;
    ~TextEvents() { flush(); }
    void reasoning(std::string_view s) { add(Kind::Reasoning, s); }
    void text(std::string_view s)      { add(Kind::Text, s); }
    void flush() noexcept {
        if (!on_ || buf_.empty()) return;
        try {
            emit_event({{"ev", kind_ == Kind::Reasoning ? "reasoning" : "text"},
                        {"turn", turn_}, {"text", buf_}});
        } catch (...) {}
        buf_.clear();
    }
private:
    enum class Kind { Reasoning, Text };
    void add(Kind k, std::string_view s) {
        if (!on_ || s.empty()) return;
        if (k != kind_) { flush(); kind_ = k; }
        buf_ += s;
        // A line per paragraph or ~2 KiB, whichever comes first.
        if (buf_.size() >= 2048 || buf_.find('\n') != std::string::npos) flush();
    }
    bool on_;
    int turn_;
    Kind kind_ = Kind::Text;
    std::string buf_;
};

// ── MemoryStore ────────────────────────────────────────────────────────
//   Backs remember / forget / wipe. The shell owns the schema + dedup/pin/
//   tag/supersede surface; this maps its requests onto xibe::tools::
//   memory free functions. Scope vocabulary is ["project","user"] so the
//   shell defaults to project (the safer default, matching the native
//   remember tool) and accepts "user" for cross-project facts.
// Drift guard for the parallel result structs bridged in append() below.
// xibe::tools::memory::AppendResult and mcp::tools::MemoryAppendResult carry
// identical fields in identical order; the bridge copies them one by one. If a
// field is added/removed on either side their sizes diverge and this trips at
// compile time — a reminder to update BOTH structs and the mapping. (The
// designated-init mapping below separately guards renames/removals.)
static_assert(sizeof(memory::AppendResult) == sizeof(mt::MemoryAppendResult),
              "AppendResult / MemoryAppendResult drifted — update both structs "
              "and the field mapping in XibeMemoryStore::append()");

// Lock order: mcp-cpp's MemoryStore interface hands these methods no Call, so
// the tool worker's capability can't ride the context to them. Each method
// re-states it at this one boundary (`mem_root`, tests/lint/allowlist.txt):
// they are called only by mcp-cpp's memory tool from a tool body on a tool
// worker, which holds no xibe lock, and they take only the memory store
// lane (ranked below every leaf) and its file IO.
template <class F>
auto mem_root(F&& f) -> decltype(maya::thread_root(std::forward<F>(f))) {
    return maya::thread_root(std::forward<F>(f));
}

class XibeMemoryStore final : public mt::MemoryStore {
public:
    // scopes()[0] is the DEFAULT scope the shell uses when the model omits
    // `scope`. We only advertise "project" (and only make it the default)
    // when project storage is actually WRITABLE here. In a workspace whose
    // root is "/" or otherwise unwritable, path_for(Project) is empty and a
    // project append would fail — so offering "project" as the default made
    // the model's very first remember() call fail every time, forcing a
    // retry with scope="user". Dropping the unavailable scope from the
    // vocabulary makes the default "user", which always succeeds, WITHOUT
    // silently promoting an explicit project fact to user scope (append()
    // still refuses an explicit unavailable-project write — no cross-
    // workspace memory bleed).
    std::vector<std::string> scopes() const override {
        if (!memory::path_for(memory::Scope::Project).empty())
            return {"project", "user"};   // project writable → normal order
        return {"user"};                   // project unavailable → user is default
    }

    mt::MemoryAppendResult append(const mt::MemoryAppendRequest& req) override {
        auto scope = memory::parse_scope(req.scope);
        if (!scope)
            return mt::MemoryAppendResult{.error = "unknown scope '" + req.scope + "'"};

        // Smart scope: the shell defaults an omitted `scope` to scopes()[0]
        // ("project" when writable), so a fact that's plainly about the HUMAN
        // — "my name is…", "I use fish" — lands in project by default and then
        // bleeds into every repo. suggest_scope() reads the fact text; on a
        // CONFIDENT user signal against a project write we correct it and say
        // so in the note. We only ever redirect project→user this way (never
        // the reverse, and never when project was genuinely intended for a
        // codebase fact): the risk is one-directional — a personal fact
        // escaping into shared project memory is the harm; a project fact in
        // user memory is merely narrow. An UNAVAILABLE user scope is left
        // alone (append's own guard handles reachability).
        std::string smart_note;
        if (*scope == memory::Scope::Project) {
            const auto hint = memory::suggest_scope(req.text);
            if (hint.confident() && hint.scope == memory::Scope::User
                && !memory::path_for(memory::Scope::User).empty()) {
                *scope = memory::Scope::User;
                smart_note = "scope→user (" + hint.reason + ")";
            }
        }

        memory::AppendOptions opts;
        opts.pinned        = req.pinned;
        opts.tags          = req.tags;
        opts.supersedes_id = req.supersedes_id;
        const auto r = mem_root([&](const maya::unlocked& cap) {
            return memory::append(cap, *scope, req.text, opts);
        });

        // Bridge the xibe result onto the mcp result. Named designated
        // initialisers so a renamed/removed field is a compile error rather
        // than a silent miscopy; the static_assert above catches size drift.
        std::string note = r.note;
        if (!smart_note.empty())
            note = note.empty() ? smart_note : (smart_note + "; " + note);
        return mt::MemoryAppendResult{
            .id      = r.id,
            .error   = r.error,
            .note    = note,
            .rolled  = r.rolled,
            .deduped = r.deduped,
        };
    }

    std::size_t forget_by_id(const std::string& id) override {
        return mem_root([&](const maya::unlocked& cap) { return memory::forget_by_id(cap, id); });
    }
    std::size_t forget_by_substring(const std::string& needle) override {
        return forget_by_substring_in(needle, {}).value_or(0);
    }
    std::vector<mt::MemoryRecord> preview_forget(const std::string& needle) override {
        return preview_forget_in(needle, {}).value_or(std::vector<mt::MemoryRecord>{});
    }
    // Case-insensitive; `scope` empty = both. An unknown scope is nullopt.
    std::optional<std::size_t>
    forget_by_substring_in(const std::string& needle, const std::string& scope) override {
        std::optional<memory::Scope> only;
        if (!scope.empty()) { only = memory::parse_scope(scope); if (!only) return std::nullopt; }
        return mem_root([&](const maya::unlocked& cap) { return memory::forget_by_substring(cap, needle, only); });
    }
    std::optional<std::vector<mt::MemoryRecord>>
    preview_forget_in(const std::string& needle, const std::string& scope) override {
        std::optional<memory::Scope> only;
        if (!scope.empty()) { only = memory::parse_scope(scope); if (!only) return std::nullopt; }
        std::vector<mt::MemoryRecord> out;
        for (const auto& r : mem_root([&](const maya::unlocked& cap) { return memory::preview_forget_by_substring(cap, needle, only); })) {
            mt::MemoryRecord m;
            m.id     = r.id;
            m.text   = r.text;
            m.scope  = std::string{memory::to_string(r.scope)};
            m.pinned = r.pinned;
            m.tags   = r.tags;
            m.ts     = r.ts;
            m.hits   = r.hits;
            out.push_back(std::move(m));
        }
        return out;
    }

    std::optional<std::size_t> preview_wipe(const std::string& scope) override {
        auto s = memory::parse_scope(scope);
        if (!s || memory::path_for(*s).empty()) return std::nullopt;
        return mem_root([&](const maya::unlocked& cap) { return memory::load_all(cap, *s).size(); });
    }

    std::optional<std::size_t> wipe(const std::string& scope) override {
        auto s = memory::parse_scope(scope);
        if (!s) return std::nullopt;
        return mem_root([&](const maya::unlocked& cap) { return memory::wipe(cap, *s); });
    }
};

// The xibe CallContext behind a call (see HostCall). A call that did not
// come through DynamicDispatch (an MCP client over mcp-serve) has none: an
// empty one.
const CallContext& context_of(const mt::Call& call) {
    static const CallContext kNone{};
    const auto& h = host_call(call.host);
    return h.ctx ? *h.ctx : kNone;
}

// ── SkillResolver ──────────────────────────────────────────────────────
//   Backs the skill tool. The shell returns whatever string load() yields
//   verbatim, so load() returns the FULL activation payload (body wrapped
//   in <skill_content>, the absolute skill dir, the <skill_resources>
//   listing) — identical to the native tool — and applies the same
//   re-activation dedup (spec §5: don't re-inject a body already in
//   context). On an unknown name it leaves the body empty and fills `err`
//   with the available-skills recovery hint.
class XibeSkillResolver final : public mt::SkillResolver {
public:
    std::optional<std::string> load(const mt::Call& call, const std::string& name,
                                    std::string& err) override {
        const Io io = IoAccess::grant();   // a tool body, on a tool worker
        const auto s = skills::find(io, name);
        if (!s) {
            std::ostringstream avail;
            bool first = true;
            for (const auto& sk : skills::all(io)) {
                avail << (first ? "" : ", ") << sk.name;
                first = false;
            }
            err = "no skill named '" + name + "'";
            if (!first) err += " — available: " + avail.str();
            else        err += " — no skills are installed in this workspace";
            return std::nullopt;
        }
        // "Already active" comes from the set the dispatch derived from the
        // visible transcript (skills::active::Scope, installed by run_tool)
        // — this runs on a worker and has no Thread of its own. Derived, not
        // remembered: a body /compact summarised away is not active, so the
        // model gets it again instead of being pointed at a tool_result that
        // is no longer there.
        if (context_of(call).skill_active(s->name)) {
            return "Skill '" + s->name + "' is already active in this "
                   "session — its instructions are in an earlier tool_result. "
                   "Refer to that instead of re-loading.";
        }
        return skills::activation_payload(io, *s);
    }
};

// ── DocRetriever ───────────────────────────────────────────────
//   Backs search_docs. Runs xibe's full RAG pipeline (rag-cpp) and returns
//   flat passages. The funnel, as actually wired in src/rag/adapter.cpp:
//
//     sources:  docs folder + skills + memory, with MCP resources opt-in
//     retrieve: BM25 plus probed Ollama dense retrieval, weighted RRF fusion
//     optional: PRF, GraphRAG, CRAG, HyDE, and multi-query are explicit modes
//     rerank:   deterministic feature rerank + MMR + adjacent-hit stitch
//     compress: query-focused spans under one aggregate output budget
//     persist:  validated manifest + incremental docs/code refresh
//
//   The `mode` string carries the rich provenance (root path, mode,
//   reranked, +N variants, confidence) so no signal is lost when the
//   shell renders the result.
// Map a persisted store::RagConfig onto a live rag::Config, preserving the
// infra fields the picker never exposes (docs root) from the given base
// (env-derived) config.
static ::xibe::rag::Config rag_config_from_settings(
        const store::RagConfig& s, ::xibe::rag::Config base) {
    base.skills          = s.skills;
    base.memory          = s.memory;
    base.mcp_resources   = s.mcp_resources;
    base.contextual      = s.contextual;
    base.dedup           = s.dedup;
    base.mmr             = s.mmr;
    base.stitch          = s.stitch;
    base.autocut         = s.autocut;
    base.mmr_lambda          = s.mmr_lambda;
    base.dedup_threshold     = s.dedup_threshold;
    base.autocut_sensitivity = s.autocut_sensitivity;
    base.dense_weight        = s.dense_weight;
    base.bm25_weight         = s.bm25_weight;
    base.prf             = s.prf;
    base.corrective      = s.corrective;
    base.graph           = s.graph;
    base.expand          = s.expand;
    base.hyde            = s.hyde;
    base.fusion          = s.fusion;
    base.adaptive_fusion = s.adaptive_fusion;
    base.persist         = s.persist;
    base.learn           = s.learn;
    base.trace           = s.trace;
    base.proactive          = s.proactive;
    base.proactive_min_conf = s.proactive_min_conf;
    base.proactive_bytes    = s.proactive_bytes;

    // Embeddings. An empty backend id means the user never opened the pane,
    // so the env-derived embed config stands untouched.
    if (!s.embed_backend.empty()) {
        namespace eb = ::xibe::rag::embed;
        auto& e = base.embed;
        e.backend = eb::backend_from_id(s.embed_backend);
        if (!s.embed_model.empty())      e.model          = s.embed_model;
        if (!s.embed_host.empty())       e.host           = s.embed_host;
        if (s.embed_port != 0)           e.port           = s.embed_port;
        e.tls            = s.embed_tls;
        e.path           = s.embed_path;
        e.model_path     = s.embed_model_path;
        e.tokenizer_path = s.embed_tokenizer_path;
        e.dim            = s.embed_dim;
        // The credential never round-trips through settings.json; it is
        // fetched from the keystore/sealed store keyed by endpoint.
        if (eb::needs_api_key(e.backend)) {
            if (auto key = eb::load_key(eb::endpoint_key(e)); !key.empty())
                e.api_key = std::move(key);
        }
    }
    return base;
}

// A single process-wide Retriever backs both the search_docs tool and the
// proactive pre-turn path. Function-local static ⇒ constructed on first use
// (after the app has set cwd / env), destroyed at exit. On first construction
// we fold in any persisted RAG settings (the RAG picker) so the user's saved
// config wins over the env-derived defaults; if the user has never touched the
// picker (configured=false) the env config stands.
static ::xibe::rag::Retriever& shared_retriever() {
    static ::xibe::rag::Retriever r;
    // Fold in persisted RAG picker settings exactly once, on first use.
    static const bool configured_once = [] {
        try {
            // First use is always on a tool or retriever worker.
            auto s = persistence::load_settings(IoAccess::grant());
            if (s.rag.configured)
                r.apply_config(rag_config_from_settings(s.rag, r.snapshot_config()));
        } catch (...) { /* best-effort; env config stands */ }
        return true;
    }();
    (void)configured_once;
    return r;
}

} // namespace (anonymous)

// Live-apply a RagConfig to the process-wide retriever. SYNCHRONOUS: it takes
// the retriever's mutex, may re-probe the embedder (a network dial) and
// cold-rebuilds the engines. Never call it from a reducer — the TUI reaches it
// only through cmd::apply_rag_settings, which runs it as an effect on the
// kernel's isolated pool, so update stays pure and the kernel owns the thread.
void rag_apply_settings_now(const store::RagConfig& s) {
    auto& r = shared_retriever();
    r.apply_config(rag_config_from_settings(s, r.snapshot_config()));
}

RagEmbedStatus rag_embed_status(Io) {
    RagEmbedStatus out;
    try {
        const auto s = shared_retriever().embed_status();
        using S = ::xibe::rag::Retriever::EmbedStatus::State;
        out.state = s.state == S::Ready       ? RagEmbedStatus::State::Ready
                  : s.state == S::Unavailable ? RagEmbedStatus::State::Unavailable
                                              : RagEmbedStatus::State::Unprobed;
        out.dim        = s.dim;
        out.latency_ms = s.latency_ms;
        out.reason     = s.reason;
        out.describe   = s.describe;
    } catch (...) {
        out.state  = RagEmbedStatus::State::Unavailable;
        out.reason = "retriever unavailable";
    }
    return out;
}

RagProbeOutcome rag_probe_embedder(const store::RagConfig& s, const std::string& api_key) {
    namespace eb = ::xibe::rag::embed;
    RagProbeOutcome out;
    try {
        // Build the candidate config WITHOUT touching the live retriever: the
        // user is testing a config they have not committed, and a failed probe
        // must not degrade the retrieval they currently have working.
        ::xibe::rag::Config base;
        eb::apply_env(IoAccess::grant(), base.embed);
        auto cfg = rag_config_from_settings(s, base);
        if (!api_key.empty()) cfg.embed.api_key = api_key;
        // Never trust a carried-over dimension: measuring it is the point.
        cfg.embed.dim = 0;

        auto r = eb::probe(cfg.embed);
        if (const auto* ok = std::get_if<eb::ProbeOk>(&r)) {
            out.ok         = true;
            out.dim        = ok->dim;
            out.latency_ms = ok->latency_ms;
        } else {
            out.error = std::get<eb::ProbeErr>(r).why;
        }
    } catch (const std::exception& e) {
        out.error = e.what();
    } catch (...) {
        out.error = "unknown error while probing";
    }
    return out;
}

// Prompt teardown of the retriever's background warm. Without this the warm
// worker is only stopped when the function-local `static Retriever` is
// destroyed at process exit (after main returns), which blocked ^C for 4–10 s
// while an in-flight embed pass finished. Called early in main()'s teardown.
void rag_shutdown() {
    try { shared_retriever().shutdown(); } catch (...) { /* best-effort */ }
}


namespace {

class XibeDocRetriever final : public mt::DocRetriever {
public:
    std::vector<mt::DocPassage>
    retrieve(const mt::DocQuery& q, std::string& mode, std::string& err) override {
        return run_(q, mode, err, nullptr);
    }

    // The same search, also reporting how well the corpus covers the query
    // (Retrieval::support / query_terms), for the proactive gate.
    struct Coverage { double support = -1.0; std::size_t query_terms = 0; };
    static std::vector<mt::DocPassage>
    retrieve_with_coverage(const mt::DocQuery& q, std::string& mode, std::string& err,
                           Coverage& cov) {
        return run_(q, mode, err, &cov);
    }

private:
    static std::vector<mt::DocPassage>
    run_(const mt::DocQuery& q, std::string& mode, std::string& err, Coverage* cov) {
        std::vector<mt::DocPassage> out;
        auto res = shared_retriever().retrieve(q.query, q.k);
        if (!res.error.empty()) { err = res.error; return out; }
        if (cov) *cov = {res.support, res.query_terms};
        mode = res.mode;
        // A successful search that matched NOTHING is not a failure — but a
        // bare empty result makes "corpus is irrelevant" indistinguishable
        // from "index empty / Ollama down / no docs configured". Fold a short
        // reason into the MODE label (which the shell renders as context, not
        // as an error) so the model/user can tell why. err is left empty: a
        // genuine failure already comes back via res.error above.
        if (res.passages.empty()) {
            mode = res.mode.empty()
                 ? "no matches (no docs indexed — set XIBE_DOCS_DIR, or none "
                   "of your skills/memory matched)"
                 : ("no matches (" + res.mode + ")");
            return out;
        }
        out.reserve(res.passages.size());
        for (auto& p : res.passages) {
            mt::DocPassage d;
            d.source     = std::move(p.source);
            d.path       = std::move(p.path);
            d.line_start = p.line_start;
            d.line_end   = p.line_end;
            d.score      = p.score;
            d.text       = std::move(p.text);
            out.push_back(std::move(d));
        }
        return out;
    }
};


// ── CodeRetriever ──────────────────────────────────────────
//   definition-aware source chunks; BM25 is always available and a bounded
//   Ollama probe enables dense retrieval. A pruned 4,000-file manifest detects
//   drift, and small edit sets update only changed files.
class XibeCodeRetriever final : public mt::DocRetriever {
public:
    // Opportunistic queries (structural zero-hit leads, over-budget ordering)
    // must never trigger a cold code-index build — only explicit search_code
    // calls pay that. Warm ⇔ index live in memory or persisted on disk.
    bool warm() const override { return shared_retriever().code_warm(); }

    std::vector<mt::DocPassage>
    retrieve(const mt::DocQuery& q, std::string& mode, std::string& err) override {
        std::vector<mt::DocPassage> out;
        auto res = shared_retriever().retrieve_code(q.query, q.k);
        if (!res.error.empty()) { err = res.error; return out; }
        mode = res.mode;
        out.reserve(res.passages.size());
        for (auto& p : res.passages) {
            mt::DocPassage d;
            d.source     = std::move(p.source);
            d.path       = std::move(p.path);
            d.line_start = p.line_start;
            d.line_end   = p.line_end;
            d.score      = p.score;
            d.text       = std::move(p.text);
            out.push_back(std::move(d));
        }
        return out;
    }
};

// ── SubagentRunner ─────────────────────────────────────────────────────
//   Backs the task tool. The ENTIRE isolated agent loop — agent-type role
//   prompts, the per-completion stream reassembly, local tool dispatch, the
//   activity feed pumped to the parent card via progress::emit, the report
//   harvest — lives here, lifted verbatim from the native task tool. The
//   shell owns only the schema + the availability gate; run() does the work.
//
//   The native task tool's `display_description` arg is UI-only and stays in
//   the shell's schema; run() never needs it.

// Where an agent persona came from — the provenance the task card surfaces
// so a repo-injected agent is never invisible (transparency, not a gate).
} // namespace (anonymous)
enum class AgentOrigin : std::uint8_t { Builtin, User, Project };

struct AgentType {
    std::string_view              name;
    bool                          read_only;
    std::string_view              role;
    std::vector<std::string_view> allow;   // empty ⇒ all (minus task)
    smart::ModelRole              model_role = smart::ModelRole::Utility;
    // Where this persona came from. Built-ins and the user's OWN
    // ~/.xibe/agents are trusted-by-authorship; a PROJECT-scoped agent
    // rode in on the workspace (a clone could inject its role prompt), so the
    // task card surfaces "project agent" — not a block, just so an injected
    // persona is never invisible. Mirrors the plugins picker's scope badge.
    AgentOrigin                   origin = AgentOrigin::Builtin;
    // Effective tool mode shown in the task result header (empty ⇒ none).
    std::string_view              mode_note;
    // Frontmatter `model:` / `effort:` (agent files only; empty ⇒ not set).
    // `model: inherit` runs on the parent's model. Claude Code's agent files
    // use the same two keys, so an agent written for it keeps its choice.
    std::string_view              model;
    std::string_view              effort;
};

// ── User-defined agents (.xibe/agents/*.md) ─────────────────────
// A user agent is a markdown file whose BODY becomes the role prompt and
// whose frontmatter configures the sandbox:
//
//     ---
//     description: Reviews SQL migrations for safety.   # for the catalog
//     tools: read grep glob list_dir                     # allowlist (opt)
//     read-only: true                                    # effect gate (opt)
//     model: claude-sonnet-4-5                           # or inherit (opt)
//     effort: low                                        # (opt)
//     ---
//     Your role: MIGRATION REVIEWER. Check every migration for …
//
// Roots (project first, then user; first name wins — mirrors commands/
// skills): .xibe/agents, .agents/agents, .claude/agents, then the same
// three under ~. Built-in types always win over a user agent of the same
// name (a user file can't silently replace `general`).
//
// Storage note: AgentType's fields are string_views into `owned`. A
// generation is immutable once published; a subagent run holds a
// ResolvedAgent, which keeps its generation alive for the whole run, so a
// rescan never frees what a run is reading and an old generation dies with
// its last run.
struct UserAgentStore {
    std::vector<std::unique_ptr<AgentType>> types;   // stable addresses
    std::deque<std::string>                 owned;   // element-stable backing
    std::string                             sig = "\x01uninit";
};

} // namespace xibe::tools
// AgentType's string_views point at string literals (built-ins) or into its
// UserAgentStore's `owned` deque, which nothing writes after publish and
// which lives as long as the store. A run holds the store (ResolvedAgent),
// so the views never outlive their bytes. That makes a const AgentType
// Frozen; jaal can't see it because views are refused on principle.
MAYA_FROZEN(xibe::tools::AgentType);
namespace xibe::tools {
namespace {

// Leaked so a run abandoned at the shutdown grace can still read it while
// statics go; the generations themselves are refcounted.
maya::published<const UserAgentStore>& user_agent_gen() {
    static auto* g = new maya::published<const UserAgentStore>;
    return *g;
}

// A project agent file is trusted when a human approved its exact bytes
// (user-state approvals store, so a clone can't vouch for itself), or via
// the XIBE_AGENTS_ALLOW_PROJECT opt-in — same shape as MCP's gate.
bool project_agent_trusted(const std::string& raw) {
    if (const char* e = std::getenv("XIBE_AGENTS_ALLOW_PROJECT");
        e && (e[0] == '1' || e[0] == 't' || e[0] == 'T'
           || e[0] == 'y' || e[0] == 'Y'))
        return true;
    return scope::load_approvals(::xibe::config::kAgentsApprovals)
        .approved(scope::content_hash(raw));
}

// Frontmatter subset parser (same lenient rules as commands/skills).
void parse_user_agent(const std::string& raw, const std::string& slug,
                      AgentOrigin origin, UserAgentStore& store) {
    auto trim = [](std::string_view v) -> std::string {
        std::size_t b = 0, e = v.size();
        while (b < e && std::isspace(static_cast<unsigned char>(v[b]))) ++b;
        while (e > b && std::isspace(static_cast<unsigned char>(v[e-1]))) --e;
        return std::string{v.substr(b, e - b)};
    };

    std::string body = raw, tools_line, model_line, effort_line;
    bool read_only = false;
    std::istringstream in(raw);
    std::string line;
    if (std::getline(in, line) && trim(line) == "---") {
        std::streampos body_start{-1};
        while (std::getline(in, line)) {
            if (trim(line) == "---") { body_start = in.tellg(); break; }
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string k = trim(line.substr(0, colon));
            std::string v = trim(line.substr(colon + 1));
            if      (k == "tools")     tools_line = v;
            else if (k == "read-only") read_only = (v == "true" || v == "1" || v == "yes");
            else if (k == "model")     model_line = v;
            else if (k == "effort")    effort_line = v;
            // description consumed by extra_agent_types' caller via the
            // task-tool description; not needed in the AgentType itself.
        }
        if (body_start != std::streampos(-1))
            body = trim(raw.substr(static_cast<std::size_t>(body_start)));
    }
    body = trim(body);
    if (body.empty()) return;

    auto at = std::make_unique<AgentType>();
    store.owned.push_back(slug);
    at->name = store.owned.back();
    store.owned.push_back(std::move(body));
    at->role = store.owned.back();
    // Least privilege for repo-shipped personas: an untrusted PROJECT agent
    // is forced read-only; a trusted one gets write/exec only for tools it
    // names in `tools:` (no allowlist ⇒ still read-only, no implicit set).
    if (origin == AgentOrigin::Project) {
        const bool trusted = project_agent_trusted(raw);
        if (!trusted) {
            read_only = true;
            at->mode_note = "read-only (untrusted project agent)";
        } else if (trim(tools_line).empty()) {
            read_only = true;
            at->mode_note = "read-only (trusted project agent, no tools: allowlist)";
        } else if (!read_only) {
            at->mode_note = "allowlist only (trusted project agent)";
        }
        AGT_LOG(Tool, Info, "subagent.project_agent", "agent={} trusted={} mode={}",
                  slug, trusted ? 1 : 0,
                  at->mode_note.empty() ? std::string_view{"read-only"}
                                        : at->mode_note);
    }
    at->read_only = read_only;
    at->model_role = read_only ? smart::ModelRole::Utility
                               : smart::ModelRole::Implementation;
    at->origin = origin;
    // A model or effort is a COST choice: honoured from your own agents and
    // from project agents you approved, not from a file a clone brought in.
    if (origin != AgentOrigin::Project || project_agent_trusted(raw)) {
        if (!model_line.empty())  { store.owned.push_back(model_line);  at->model  = store.owned.back(); }
        if (!effort_line.empty()) { store.owned.push_back(effort_line); at->effort = store.owned.back(); }
    }
    // Whitespace-split tools allowlist — each token stored owned.
    std::istringstream ts(tools_line);
    std::string tok;
    while (ts >> tok) {
        store.owned.push_back(tok);
        at->allow.push_back(store.owned.back());
    }
    store.types.push_back(std::move(at));
}

// Scan the six roots; publish a new generation when the mtime signature
// moves. Returns the current generation.
std::shared_ptr<const UserAgentStore> user_agents() {
    namespace fs = std::filesystem;
    std::string sig;
    // The signature names each root and file with its mtime AND size. Mtimes
    // alone collided: a scan that caught an agent file just created (size 0,
    // skipped) recorded the same signature the finished write had a tick
    // later, so the store stayed without that agent for the whole process
    // (toolset_e2e's "untrusted project agent" checks flaked on exactly
    // that). Paths are absolute so a cwd change can't reuse another
    // project's generation.
    auto scan_root = [&](const fs::path& root) {
        std::error_code ec;
        if (!fs::is_directory(root, ec) || ec) return;
        sig += fs::absolute(root, ec).string() + "|";
        auto mt = fs::last_write_time(root, ec);
        if (!ec)
            sig += std::to_string(static_cast<long long>(
                       mt.time_since_epoch().count())) + ";";
        std::vector<fs::path> files;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end;
             it.increment(ec))
            if (it->path().extension() == ".md") files.push_back(it->path());
        std::sort(files.begin(), files.end());
        for (const auto& p : files) {
            std::error_code fec, sec;
            auto fmt = fs::last_write_time(p, fec);
            const auto sz = fs::file_size(p, sec);
            sig += p.filename().string() + "@";
            if (!fec)
                sig += std::to_string(static_cast<long long>(
                           fmt.time_since_epoch().count()));
            sig += "/" + (sec ? std::string{"?"} : std::to_string(sz)) + ";";
        }
    };
    auto home = xibe::util::home_dir_or_empty();
    // Root ladder from scope::plan (Locus-major, Dialect-minor): project
    // .xibe ▷ .agents ▷ .claude ▷ the same three under ~. Same order the
    // hand-written array had; project stays cwd-relative. Built-ins still win
    // over any user agent of the same name (enforced in the load loop below).
    // Each root carries its scope origin so the task card can surface a
    // "project agent" tag (a repo-shipped persona is never invisible).
    std::vector<std::pair<fs::path, AgentOrigin>> roots;
    {
        scope::Env env;
        env.home             = home;
        env.user_native_base = ::xibe::util::user_root();
        env.project_root     = fs::path{"."};
        env.project_writable = true;
        const scope::Layout& layout = ::xibe::config::kAgentsLayout;
        for (const scope::Source& src : scope::plan(layout, env)) {
            const AgentOrigin org = src.locus == scope::Locus::User
                ? AgentOrigin::User : AgentOrigin::Project;
            roots.emplace_back(src.base / layout.leaf, org);
        }
    }
    for (const auto& [r, org] : roots) if (!r.empty()) scan_root(r);

    auto cur = user_agent_gen().current();
    if (cur && cur->sig == sig) return cur;
    auto next = std::make_shared<UserAgentStore>();
    next->sig  = sig;
    UserAgentStore& store = *next;
    // std::deque never moves existing elements on push_back, so the
    // string_views taken into owned.back() stay valid even for SSO-small
    // strings (a vector would move the inline bytes on reallocation).
    constexpr std::size_t kMaxUserAgents = 32;
    constexpr std::size_t kMaxAgentBytes = 32 * 1024;
    static const char* kBuiltins[] = {"explorer","reviewer","tester",
                                      "coder","general"};
    for (const auto& [r, org] : roots) {
        if (r.empty()) continue;
        std::error_code ec;
        if (!fs::is_directory(r, ec) || ec) continue;
        std::vector<fs::path> files;
        for (fs::directory_iterator it(r, ec), end; !ec && it != end;
             it.increment(ec))
            if (it->path().extension() == ".md") files.push_back(it->path());
        std::sort(files.begin(), files.end());
        for (const auto& p : files) {
            if (store.types.size() >= kMaxUserAgents) break;
            const std::string slug = p.stem().string();
            if (slug.empty() || slug[0] == '.') continue;
            bool taken = false;
            for (auto* b : kBuiltins) if (slug == b) { taken = true; break; }
            for (const auto& t : store.types)
                if (t->name == slug) { taken = true; break; }
            if (taken) continue;
            std::error_code sec;
            auto sz = fs::file_size(p, sec);
            if (sec || sz == 0 || sz > kMaxAgentBytes) continue;
            std::ifstream f(p, std::ios::binary);
            if (!f) continue;
            std::string raw(static_cast<std::size_t>(sz), '\0');
            f.read(raw.data(), static_cast<std::streamsize>(sz));
            raw.resize(static_cast<std::size_t>(f.gcount()));
            parse_user_agent(raw, slug, org, store);
        }
        if (store.types.size() >= kMaxUserAgents) break;
    }
    std::shared_ptr<const UserAgentStore> out = std::move(next);
    // Lost a race to another scan: theirs saw the same files, use it.
    if (!user_agent_gen().publish_if(cur, out))
        if (auto won = user_agent_gen().current()) return won;
    return out;
}

// Names of the discovered user agents (for the task tool's enum).
std::vector<std::string> user_agent_names() {
    const auto store = user_agents();
    std::vector<std::string> out;
    out.reserve(store->types.size());
    for (const auto& t : store->types) out.emplace_back(t->name);
    return out;
}

} // namespace (anonymous)

std::vector<std::string> project_agent_names() {
    std::vector<std::string> out;
    for (const auto& t : user_agents()->types)
        if (t->origin == AgentOrigin::Project) out.emplace_back(t->name);
    return out;
}

namespace {

// An agent type and what keeps it alive: a built-in lives forever, a user
// type lives in its generation, which the handle holds for as long as the
// run that asked for it.
struct ResolvedAgent {
    std::shared_ptr<const UserAgentStore> store;   // null for a built-in
    const AgentType*                      type;
    const AgentType& operator*()  const noexcept { return *type; }
    const AgentType* operator->() const noexcept { return type; }
};

ResolvedAgent resolve_agent_type(std::string_view t) {
    using MR = smart::ModelRole;
    static const std::vector<AgentType> kTypes = {
        {"explorer", true,
         "Your role: EXPLORER. Map and explain the codebase region the task "
         "names. Read widely, trace call sites and definitions, and return a "
         "precise map: the key files, the functions/types involved, how they "
         "connect, and any gotchas. Cite exact file paths and line numbers. "
         "When something isn't there, say where you looked. "
         "You are READ-ONLY \xe2\x80\x94 never modify anything.",
         {"read", "grep", "glob", "list_dir", "find_definition", "repo_map",
          "web_search", "web_fetch"}, MR::Utility},
        {"reviewer", true,
         "Your role: REVIEWER. Critically review the code or change the task "
         "names. Look for bugs, edge cases, race conditions, security issues, "
         "and deviations from the surrounding conventions. Return findings as "
         "a prioritised list (blocker / major / minor / nit), each with the "
         "exact file:line and a concrete fix suggestion. Before you flag "
         "something, read enough of the surrounding code (callers, guards, "
         "tests) to be sure it is real; if you are not sure, leave it out or "
         "mark it as a question. If you find nothing significant, say so "
         "instead of padding the list. You are READ-ONLY.",
         {"read", "grep", "glob", "list_dir", "find_definition", "repo_map",
          "git_diff", "git_log", "git_status"}, MR::Strategic},
        {"tester", false,
         "Your role: TESTER. Reproduce, run, and diagnose. Build/run the "
         "relevant tests or commands the task names, read the failures, and "
         "report the root cause with the exact failing assertion and the "
         "file:line that produced it. Prefer running over guessing. Do NOT "
         "rewrite production code \xe2\x80\x94 only run, read, and diagnose.",
         {"read", "grep", "glob", "list_dir", "find_definition", "repo_map",
          "shell", "diagnostics", "git_diff", "git_status"}, MR::Implementation},
        {"coder", false,
         "Your role: CODER. Implement the change the task names end-to-end. "
         "Read only what you need to make the FIRST edit -- use grep and "
         "`read` with a symbol or a line range, not whole files -- then edit, "
         "then read more if the next step needs it. Start editing within your "
         "first ~8 turns: a coder that spends its budget reading returns "
         "nothing. Build or run the relevant test once the edits are in, fix "
         "what fails, and stop. Follow the surrounding conventions exactly. "
         "Report what you changed (files + a one-line summary each) and "
         "whether it built.",
         {}, MR::Implementation},
        {"general", false,
         "Your role: GENERAL. Complete the delegated task end-to-end using "
         "whatever tools fit, then report the outcome.",
         {}, MR::Implementation},
    };
    for (const auto& a : kTypes)
        if (a.name == t) return {nullptr, &a};
    // User-defined agents (.xibe/agents/*.md): consulted after the
    // built-ins so a user file can never shadow `general` etc.
    auto gen = user_agents();
    for (const auto& ua : gen->types)
        if (ua->name == t) return {gen, ua.get()};
    return {nullptr, &kTypes.back()};
}

// Did the subagent's OWN report say it failed?
//
// The exit path can't always tell. An agent that burns its turn budget, or
// decides mid-way that it can't proceed, often still returns a well-formed
// final message — and that message says, in plain words, that it did not do
// the work. Reporting that as a success is worse than useless: the caller
// (a model or a human skimming a ✓) acts on an outcome that never happened.
// This was observed exactly once and was enough: a coder subagent reported
// "Task NOT completed … made zero edits", and the UI rendered ✓ DONE.
//
// Deliberately CONSERVATIVE — a false positive downgrades a good run to a
// warning, so we only match unambiguous self-declarations, anchored near the
// start of the report where a verdict lives. Prose like "the previous
// approach did not work, so I fixed it" must NOT trip this, which is why
// there is no bare "did not work" / "failed" pattern.
[[nodiscard]] bool subagent_self_reported_failure(const std::string& report) {
    // Only inspect the opening of the report: a verdict is stated up front
    // (an "## OUTCOME" header, a first line). Scanning the whole body would
    // match narration of intermediate failures that were later fixed.
    constexpr std::size_t kVerdictWindow = 400;
    std::string head = report.substr(0, std::min(report.size(), kVerdictWindow));
    for (auto& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // Strip markdown emphasis so "**Task NOT completed**" matches too.
    std::string flat;
    flat.reserve(head.size());
    for (char c : head)
        if (c != '*' && c != '_' && c != '`') flat.push_back(c);

    static constexpr std::string_view kVerdicts[] = {
        "task not completed",
        "task was not completed",
        "not completed",
        "task incomplete",
        "i was unable to complete",
        "unable to complete the task",
        "i could not complete",
        "could not complete the task",
        "no files were created or modified",
        "made zero edits",
        "zero edits",
        "i made no changes",
        "no changes were made",
        "i did not make any changes",
    };
    for (auto v : kVerdicts)
        if (flat.find(v) != std::string_view::npos) return true;
    return false;
}

std::string subagent_system_prompt(Io io, const AgentType& type, int max_turns,
                                   std::chrono::seconds wall,
                                   const prefill::Reach& reach,
                                   std::string_view model) {
    return prefill::subagent_prompt(io, provider::active(), type.role, type.read_only,
                                    max_turns, wall, reach, model);
}

std::string summarize_call(const ToolUse& tc) {
    std::string s = tc.name.value;
    if (tc.args.is_object()) {
        for (const char* key : {"path", "file_path", "pattern", "command",
                                "url", "query", "symbol", "prompt"}) {
            auto it = tc.args.find(key);
            if (it != tc.args.end() && it->is_string()) {
                std::string v = it->get<std::string>();
                if (v.size() > 80) { v.resize(77); v += "..."; }
                for (auto& ch : v) if (ch == '\n' || ch == '\r') ch = ' ';
                s += "  ";
                s += v;
                break;
            }
        }
    }
    return s;
}

// The live feed shows ONE line per tool call. It appears as "○ <call>" when
// the model emits the call and is resolved in place to "✓ <call>  1.2s" or
// "✗ <call>  — why" when it finishes. It used to print a ⚙ line and then
// a second ✓ line for the same call, so half the card's eight rows were
// echoes. Resolves the OLDEST still-pending line for this call (two identical
// calls in one turn resolve in order); appends a fresh line if none is pending.
constexpr std::string_view kPendingGlyph = "\xe2\x97\x8b ";   // "○ "
// The subagent's tool calls as structured children (nested cards in the
// parent's Agent card), settled at the same moment as their feed line so the
// two never disagree. Outputs are capped: the card shows a few lines, and the
// whole list crosses to the UI thread on every update.
constexpr std::size_t kChildOutputCap = 4096;
void settle_child(std::vector<ToolUse::Child>* children, const ToolUse& tc, bool ok,
                  std::string_view output, long long ms) {
    if (!children) return;
    for (auto& c : *children)
        if (c.id == tc.id.value && c.state == ToolUse::Child::State::Running) {
            c.state = ok ? ToolUse::Child::State::Done : ToolUse::Child::State::Failed;
            c.args  = tc.args;   // hooks may have rewritten them
            c.output = std::string{output.substr(0, kChildOutputCap)};
            c.ms = ms;
            return;
        }
}

void settle_feed_line(std::string& log, const ToolUse& tc, std::string_view glyph,
                      std::string_view tail) {
    const std::string summary = summarize_call(tc);
    const std::string pending = "\n  " + std::string{kPendingGlyph} + summary;
    std::size_t at = 0;
    while ((at = log.find(pending, at)) != std::string::npos) {
        const std::size_t end = at + pending.size();
        if (end == log.size() || log[end] == '\n') break;   // whole line, not a prefix
        at = end;
    }
    std::string line = "\n  " + std::string{glyph} + " " + summary;
    if (!tail.empty()) { line += "  "; line += tail; }
    if (at == std::string::npos) log += line;
    else log.replace(at, pending.size(), line);
}

// "1.4s" for anything worth noticing; quick calls get no badge (noise).
std::string feed_duration(long long ms) {
    if (ms < 500) return {};
    if (ms < 10'000) {
        char b[16];
        std::snprintf(b, sizeof b, "%.1fs", static_cast<double>(ms) / 1000.0);
        return b;
    }
    if (ms < 60'000) return std::to_string(ms / 1000) + "s";
    return std::to_string(ms / 60'000) + "m " + std::to_string((ms / 1000) % 60) + "s";
}

// The first line of an error, trimmed for a feed row.
std::string feed_reason(std::string_view err) {
    if (err.starts_with('[')) if (auto c = err.find("] "); c != std::string_view::npos && c < 32)
        err.remove_prefix(c + 2);
    std::string s{err.substr(0, err.find('\n'))};
    if (s.size() > 70) { s.resize(67); s += "..."; }
    return "\xe2\x80\x94 " + s;
}

// What one run did, for `xibe run`; the task tool passes one too, to carry
// the model choice in and the finished conversation out (sessions).
struct RunStats {
    std::string model;          // wire id of the last request
    int  max_turns = 0;         // overrides the role's budget when > 0
    std::optional<std::chrono::seconds> wall;   // overrides the wall clock
    bool read_only  = false;    // drop write/exec/net tools, refuse them if called
    bool no_network = false;    // drop net tools, refuse them if called
    std::optional<Effort> effort;   // --effort; unset keeps subagents' default (off)
    bool events = false;        // stream reasoning/text as --events jsonl lines
    // The last reply was cut off with nothing but thinking in it, and from
    // then on every request gets the model's whole output limit.
    bool thought_cutoff = false;
    bool more_room = false;
    // Answering the completion review: a pass over work already checked, so
    // it thinks at low effort until it finds something to fix.
    bool light_review = false;
    // The top-level `xibe run`: a headless worker, not a parent's subagent
    // (its own prompt, prefill::headless_prompt).
    bool headless = false;
    // Structured events for `xibe run --output-format stream-json`; top-level
    // run only. init_sent: the init event went out (first request).
    const OneShotObserver* observer = nullptr;
    bool init_sent = false;
    // Earlier conversation to continue (--resume). The new prompt is appended.
    std::vector<Message> history;
    // The model this run is pinned to (task `model`, the agent file, Settings
    // → Subagents), and the provider that serves it when it is not the
    // active one. Empty: the automatic routing decides.
    std::string model_override;
    std::string provider_override;
    // Where the choice came from, for the report ("settings", "agent file").
    std::string model_source;
    // The session this run continues or starts; named in the report.
    std::string session_id;
    // The whole conversation when the run ends, to save it.
    Thread final_thread;
    int  turns = 0;
    int  tool_calls = 0;
    int  tool_errors = 0;
    long long input_tokens = 0;
    long long output_tokens = 0;
    long long last_input_tokens = 0;   // prompt size of the last request
    long long cache_read_tokens = 0;      // part of input_tokens read from cache
    long long cache_creation_tokens = 0;  // part of input_tokens written to cache
    long long api_ms = 0;              // time spent in model requests
    long long context_window = 0;      // what the request was sized for
    bool context_full = false;         // the window ran out
    bool cancelled = false;
    bool deadline_hit = false;
    bool budget_exhausted = false;
    bool doomed = false;
    // 1 = the same call kept failing, 2 = kept repeating a call that works,
    // 3 = commands could not start in this environment. 0 = not doomed.
    int  doom_kind = 0;
    std::string doom_detail;
    bool clean_finish = false;  // the run ended on a final prose answer
    std::string last_error;     // provider/stream error, if the run ended on one
    std::string answer;         // the model's final text, no banners

    // The reply streaming right now, for the agent view (#156). Set for the
    // length of one request and read only by this run's progress sink, on
    // this thread. What it thinks and the tool arguments still arriving stay
    // out of the reply itself, so nothing extra reaches the wire.
    struct LiveReply {
        const Message* msg = nullptr;
        const std::string* thinking = nullptr;
        std::int64_t thinking_since_ms = 0;   // steady ms; 0: not thinking now
        std::int64_t thought_ms = 0;          // its closed thinking phases
        const std::unordered_map<std::string, std::string>* args = nullptr;
        long long context = 0;                // the prompt, once reported
        long long cached  = 0;
        long long window  = 0;
        long long bytes   = 0;                // streamed so far
        std::chrono::steady_clock::time_point first_byte{};
    };
    LiveReply live;
    // What each kept reply thought, by message index (text, ms).
    std::map<std::size_t, std::pair<std::string, std::int64_t>> thoughts;
    long long last_cached = 0;     // cache reads of the last request
    std::vector<float> rates;      // tokens/s of each finished request
    // When the agent view first saw each tool call running (its clock).
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> tool_started;
};

// ── Resumable subagent sessions ─────────────────────────────────────────────────
// A finished run's conversation, kept so `task(session_id=...)` continues it:
// the subagent keeps everything it read and did, and the parent sends only
// the follow-up. This is what makes a partial run recoverable instead of
// wasted (Zed's spawn_agent works the same way). In memory for the life of
// the process, newest kMaxSessions kept.
struct SubagentSession {
    std::string           agent_type;
    std::string           model;      // wire id it ran on
    std::string           provider;   // "" = the active provider
    std::optional<Effort> effort;
    std::vector<Message>  messages;
    std::uint64_t         seq = 0;    // recency, for eviction
};
struct SessionStore {
    std::map<std::string, std::shared_ptr<const SubagentSession>> by_id;
};
constexpr std::size_t kMaxSessions = 32;

} // namespace
} // namespace xibe::tools
// A SessionStore is replaced, never edited, and a SubagentSession is never
// touched after save_session publishes it: a resume COPIES its messages out
// (and works on the copy). Message's only mutable members are the lazy
// args_dump cache, which nothing fills on a stored session, so concurrent
// readers never race on it. jaal can't see that through the mutable member.
MAYA_FROZEN(xibe::tools::SessionStore);
namespace xibe::tools {
namespace {

// Copy-on-write in a published slot (like subagent::Config): the store holds
// pointers, so a copy is cheap, and parallel subagents never block.
maya::published<const SessionStore>& session_store() {
    static auto* s = new maya::published<const SessionStore>;
    return *s;
}
std::atomic<std::uint64_t>& session_seq() {
    static std::atomic<std::uint64_t> n{0};
    return n;
}

std::string new_session_id() {
    const auto n = session_seq().fetch_add(1, std::memory_order_relaxed) + 1;
    const auto t = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    char buf[32];
    std::snprintf(buf, sizeof buf, "sa-%llx%04llx",
                  static_cast<unsigned long long>(n),
                  static_cast<unsigned long long>(t & 0xffff));
    return buf;
}

std::shared_ptr<const SubagentSession> find_session(const std::string& id) {
    const auto cur = session_store().current();
    if (!cur) return nullptr;
    const auto it = cur->by_id.find(id);
    return it == cur->by_id.end() ? nullptr : it->second;
}

void save_session(const std::string& id, std::shared_ptr<SubagentSession> s) {
    s->seq = session_seq().fetch_add(1, std::memory_order_relaxed) + 1;
    std::shared_ptr<const SubagentSession> entry = std::move(s);
    for (;;) {
        auto cur  = session_store().current();
        auto next = std::make_shared<SessionStore>(cur ? *cur : SessionStore{});
        next->by_id[id] = entry;
        while (next->by_id.size() > kMaxSessions) {
            auto oldest = next->by_id.begin();
            for (auto it = next->by_id.begin(); it != next->by_id.end(); ++it)
                if (it->second->seq < oldest->second->seq) oldest = it;
            next->by_id.erase(oldest);
        }
        if (session_store().publish_if(cur, std::shared_ptr<const SessionStore>(std::move(next))))
            return;
    }
}

// ── Which model a subagent runs on ─────────────────────────────────────────────────────
// First match wins, the order Claude Code and Zed use:
//   1. the task call's `model` (the user asked for it in the conversation);
//   2. the agent file's `model:` (`inherit` = the parent's model);
//   3. Settings → Subagents for this agent type;
//   4. Settings → Subagents "*" (every subagent);
//   5. nothing: the automatic routing (Smart Mode roles, or read-only roles
//      one tier down).
// Effort: the agent file's `effort:`, else the setting's, else the parent
// turn's. A model that isn't available is an error, never a silent swap.
struct ModelChoice {
    std::string           model, provider, source, error;
    std::optional<Effort> effort;
};

bool model_available(const subagent::Config& cfg, std::string_view model) {
    const std::string want = xibe::wire_model_id(model);
    if (want == xibe::wire_model_id(cfg.model)) return true;
    if (cfg.candidates.empty()) return true;   // catalogue not loaded: trust it
    for (const auto& c : cfg.candidates)
        if (c.id.value == model || xibe::wire_model_id(c.id.value) == want) return true;
    return false;
}

std::string some_models(const subagent::Config& cfg) {
    std::string out;
    std::size_t n = 0;
    for (const auto& c : cfg.candidates) {
        if (n++ == 12) { out += ", …"; break; }
        if (!out.empty()) out += ", ";
        out += c.id.value;
    }
    return out.empty() ? cfg.model : out;
}

ModelChoice choose_model(const subagent::Config& cfg, const AgentType& type,
                         const std::string& requested) {
    ModelChoice c;
    const auto setting_for = [&](std::string_view key) -> const smart::SlotOverride* {
        const auto it = cfg.agent_models.find(std::string{key});
        if (it == cfg.agent_models.end() || !it->second.set || it->second.model.empty())
            return nullptr;
        const auto& o = it->second;
        // A pin made under another provider needs a way to reach it.
        if (!o.provider.empty() && o.provider != cfg.provider && !cfg.stream_to) return nullptr;
        return &o;
    };
    const smart::SlotOverride* typed = setting_for(type.name);
    const smart::SlotOverride* any   = setting_for("*");
    const smart::SlotOverride* set   = typed ? typed : any;

    if (!requested.empty()) {
        if (!model_available(cfg, requested)) {
            c.error = "model \"" + requested + "\" is not available here. Omit `model` "
                      "to use the configured one, or pick one of: " + some_models(cfg);
            return c;
        }
        c.model  = requested;
        c.source = "asked for";
    } else if (!type.model.empty()) {
        if (type.model == "inherit") {
            c.model  = cfg.model;
            c.source = "agent file (inherit)";
        } else if (model_available(cfg, type.model)) {
            c.model  = std::string{type.model};
            c.source = "agent file";
        } else {
            c.error = "agent `" + std::string{type.name} + "` names model \""
                      + std::string{type.model} + "\", which is not available here. "
                      "Fix `model:` in its file, or pick one of: " + some_models(cfg);
            return c;
        }
    } else if (set) {
        c.model    = set->model;
        c.provider = set->provider;
        c.source   = typed ? "Settings → Subagents" : "Settings → Subagents (all)";
    }

    // Effort, most specific first. Auto = the parent turn's (an explorer's
    // capped at Low, see subagent::inherited_effort).
    if (!type.effort.empty())
        c.effort = effort_from_wire(type.effort);
    else if (set && set->model == c.model && set->effort != Effort::Auto)
        c.effort = set->effort;
    if (!c.effort || *c.effort == Effort::Auto)
        c.effort = subagent::inherited_effort(
            cfg.parent_effort,
            type.read_only && type.model_role == smart::ModelRole::Utility);
    return c;
}

// Whether a run may use a tool. Used both for the list the model sees and
// again when it calls one, so an unlisted tool can't run anyway.
bool subagent_tool_allowed(const tools::ToolDef& t, const AgentType& type,
                           const RunStats* stats) {
    if (t.name.value == "task") return false;
    // A subagent has no user of its own: its questions would surface as the
    // parent's prompt mid-delegation. It reports what it needs instead.
    if (t.name.value == "question") return false;
    if (!type.allow.empty()) {
        bool listed = false;
        for (auto n : type.allow)
            if (n == t.name.value) { listed = true; break; }
        if (!listed) return false;
    }
    const bool read_only  = type.read_only || (stats && stats->read_only);
    const bool no_network = stats && stats->no_network;
    if (read_only || no_network) {
        tools::EffectSet eff = t.effects;
        if (const auto* sp = tools::spec::lookup(t.name.value)) eff = sp->effects;
        using tools::Effect;
        if (read_only && (eff.has(Effect::WriteFs) || eff.has(Effect::Exec)))
            return false;
        if ((read_only || no_network) && eff.has(Effect::Net)) return false;
    }
    return true;
}

// ── Liveness for one blocking step of a subagent run ──────────────────────
// The main thread has two nets a subagent lacked, which is how subagents got
// "stuck randomly" while the main turn never did:
//   stall     a stream that stays connected but makes no progress (a proxy's
//             keep-alive pings reset the transport's idle clock forever).
//             The main turn cancels and retries after 120 s of no events
//             (update/meta.cpp, Tick); a subagent waited out the 30-minute
//             transport cap.
//   deadline  the run's wall clock was only checked between turns, so one
//             stuck stream or tool ran far past it.
// A helper on the step's own scope watches both and trips `trip`; the step
// turns that into its cancel. Nothing crosses but atomics and stop sources.
struct Liveness {
    std::atomic<std::int64_t> last_ms{0};   // steady ms of the last progress
    const std::stop_source    trip;         // watcher -> step: stop now
    const std::stop_source    done;         // step -> watcher: finished
    std::atomic<int>          why{0};       // 0 none, 1 stalled, 2 deadline
};

[[nodiscard]] std::int64_t steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void watch_liveness(const maya::unlocked& cap, std::stop_token, maya::co_owned<Liveness> l,
                    std::chrono::milliseconds stall_after,
                    std::optional<std::chrono::steady_clock::time_point> deadline) {
    while (!maya::delay_for(cap, l->done.get_token(), std::chrono::milliseconds(500))) {
        if (deadline && std::chrono::steady_clock::now() >= *deadline) { l->why = 2; break; }
        if (stall_after.count() > 0
            && steady_now_ms() - l->last_ms.load(std::memory_order_relaxed) >= stall_after.count()) {
            l->why = 1;
            break;
        }
    }
    if (l->why.load() != 0) std::stop_source(l->trip).request_stop();
}

// Run `f` with the watcher beside it. The scope joins the watcher on every
// exit path; `done` is stopped first so the join is immediate.
template <class F>
auto run_watched(const maya::unlocked& cap, const maya::co_owned<Liveness>& l,
                 std::chrono::milliseconds stall_after,
                 std::optional<std::chrono::steady_clock::time_point> deadline, F&& f) {
    l->last_ms.store(steady_now_ms(), std::memory_order_relaxed);
    return maya::scope(cap, [&](maya::nursery& n) {
        auto watcher = n.spawn(watch_liveness, l, stall_after, deadline);
        struct Done {
            const Liveness& l;
            ~Done() { std::stop_source(l.done).request_stop(); }
        } done{*l};
        return f();
    });
}

// The stream stall limit: the main turn's (120 s, 600 s on a server you run,
// where a long prompt is processed in silence). XIBE_SUBAGENT_STALL_SECS
// overrides it, 0 turns it off.
[[nodiscard]] std::chrono::milliseconds subagent_stall_after(bool local) {
    if (const char* s = std::getenv("XIBE_SUBAGENT_STALL_SECS")) {
        char* end = nullptr;
        const long v = std::strtol(s, &end, 10);
        if (end != s && v >= 0 && v < 86'400) return std::chrono::seconds(v);
    }
    return local ? std::chrono::seconds(600) : std::chrono::seconds(120);
}

// A stream cut at the run's time limit: not an error to retry, the run is
// out of time and goes straight to its report.
constexpr std::string_view kStreamDeadlineCut = "stream stopped at the run's time limit";

provider::StreamResult run_one_completion(Thread& thread,
                              const subagent::Config& cfg,
                              const AgentType& type,
                              std::string& log,
                              const CallContext& ctx,
                              const subagent::RunRegistration* run_reg = nullptr,
                              RunStats* stats = nullptr,
                              bool* cutoff_window_full = nullptr,
                              int max_turns = subagent::kMaxTurns,
                              std::chrono::seconds wall = std::chrono::minutes(15),
                              bool no_tools = false,
                              std::vector<ToolUse::Child>* children = nullptr,
                              // Out: what tool_search may return for this
                              // request's tool calls (the plan's scope).
                              SearchScope* search_scope = nullptr) {
    // Provider-agnostic request — the generic shape every transport accepts.
    // fresh_auth_header refreshes the ANTHROPIC OAuth token from disk; on any
    // other backend it would CLOBBER the provider's key with Anthropic
    // credentials, so gate it on the active provider kind.
    provider::Request req;
    // Model routing: read-only roles (explorer/reviewer) do grunt work —
    // read/grep/map/summarise — a small model handles as well as a flagship
    // for a fraction of the cost, so route them to a cheaper model the ACTIVE
    // provider offers. Write-capable roles (coder/tester/general) keep the
    // parent model, because their edits must match the parent's quality. The
    // router never routes UP, so a single-model or Opus-only provider sees no
    // change.
    //
    // It can now route ACROSS providers, but only for a slot the user pinned
    // on another endpoint and only with cross_provider_roles on — see
    // RoleConfig. Off (the default) it behaves exactly as it always did.
    //
    // Layer 3b: when Smart Mode subagent routing is on, resolve each worker's
    // model by its ROLE (explorer→Utility, reviewer→Strategic, coder/tester/
    // general→Implementation) through the shared resolver instead — honouring
    // the user's pinned slots. Off ⇒ exactly the existing tier auto-router.
    //
    // The provider this delegation dispatches to, when it is NOT the active
    // one. Empty is the normal case. Set by whichever branch resolves the
    // role below, then validated once after both.
    std::string route_provider;
    if (cfg.smart.subagent_routing()) {
        // resolve_subagent_role hard-clamps effort to the parent's (Effort::None
        // here, so effort stays off — a worker never thinks harder than the
        // turn that spawned it). Model routing is unchanged: explorer→Utility,
        // reviewer→Strategic, coder/tester/general→Implementation.
        smart::RoleProfile role_prof =
            smart::resolve_subagent_role(type.model_role, cfg.model,
                                         Effort::None, cfg.candidates,
                                         cfg.smart, cfg.provider);
        req.model  = role_prof.model;
        // provider::Request.effort is the WIRE string; convert the clamped
        // Effort through the resolved model's capabilities (None → "", i.e.
        // effort off — which is the case today since parent_effort is None).
        req.effort = std::string(effort_wire_for(
            role_prof.effort,
            role_prof.provider.empty() ? resolved_caps(role_prof.model)
                                       : resolved_caps(role_prof.model, role_prof.provider)));
        route_provider = role_prof.provider;
    } else {
        // Read-only roles are routed DOWN from the parent, but only to the
        // Mid tier, not the cheapest thing on the provider.
        //
        // The floor used to be Cheap, which on Anthropic means every
        // explorer ran on Haiku while the parent was Opus — tier 1 doing the
        // investigation for tier 3. Exploring a codebase is not mechanical:
        // it is deciding which of 40 grep hits matter, and a weaker model
        // spends its turns reading the wrong files and then summarises them
        // confidently. Zed does not downgrade at all; Mid is the middle
        // position.
        //
        // Through role_target, so a pinned --model is honoured here too.
        // This branch used to call cheapest_capable_model directly, which
        // meant turning Smart Mode OFF did not stop routing -- it fell
        // through to this router instead (#70).
        if (type.read_only) {
            auto t = smart::role_target(cfg.model, cfg.candidates, cfg.smart,
                                        ModelCapabilities::Tier::Mid,
                                        &cfg.smart.utility, cfg.provider);
            req.model      = std::move(t.model);
            route_provider = std::move(t.provider);
        } else {
            req.model = cfg.model;
        }
    }

    // A model chosen for this run (task `model`, agent file, Settings →
    // Subagents) replaces the automatic pick. A foreign provider goes through
    // the same reachability check as a cross-provider Smart Mode pin below.
    if (stats && !stats->model_override.empty()) {
        req.model      = stats->model_override;
        route_provider = stats->provider_override == cfg.provider
                             ? std::string{} : stats->provider_override;
    }

    // ONE place decides whether a cross-provider target is reachable.
    //
    // Both branches above can name a foreign provider, and a resolver that
    // says "run on Groq" is only correct if something here can actually
    // dispatch there -- otherwise it is a model id sent to an endpoint that
    // never heard of it, which is a 404 on every delegation. Checking it
    // once, after both branches, is why the two cannot disagree.
    if (!route_provider.empty() && !cfg.stream_to) {
        AGT_LOG(Smart, Debug, "route.cross_provider_unavailable",
                "provider={} model={} falling back to active",
                route_provider, req.model);
        req.model = xibe::cheapest_capable_model(
            xibe::wire_model_id(cfg.model), cfg.candidates,
            ModelCapabilities::Tier::Mid);
        route_provider.clear();
    }
    // A subagent NEVER needs the 1M/2M extended-context window: it does a
    // bounded job (up to 64-80 turns, see kMaxTurnsReadOnly/kMaxTurnsWrite)
    // that normally fits the base 200K window. Carrying the parent's
    // picker-only `[1m]`/`[2m]` marker here would make the transport send the
    // entitlement-gated `context-1m-2025-08-07` beta, which 400s with
    // "long context beta is not yet available for this ..." on accounts
    // without the entitlement (or when the flagship parent's cheaper subagent
    // model isn't 1M-eligible) — killing the whole fan-out. Strip the marker
    // unconditionally: robust (never trips the beta) and economical (subagents
    // pay for the window they actually use). cheapest_capable_model already
    // returns a clean id when it finds a cheaper model; this also covers the
    // "kept the parent" fallback and the write-role (cfg.model) path.
    req.model         = xibe::wire_model_id(req.model);
    // `xibe run --effort`: the user asked this run to think. Clamped to
    // what the routed model takes; visible so --events can show it.
    if (stats && stats->effort) {
        const auto caps = resolved_caps(req.model);
        // Only where a turn can carry its own effort: changing the top-level
        // one would drop the whole prompt cache.
        const bool light = stats->light_review && *stats->effort > Effort::Low
                        && provider::active().kind == provider::Kind::Anthropic
                        && caps.supports_effort_per_message();
        req.effort = std::string(effort_wire_for(light ? Effort::Low : *stats->effort, caps));
        req.show_reasoning = !req.effort.empty();
        req.no_reasoning   = *stats->effort == Effort::None;
        req.reasoning_off  = caps.reasoning_off;
    }
    // --events wants the reasoning a model produces even without --effort
    // (deepseek-r1 and friends always think). Not on Anthropic: there it
    // only means anything with effort on, which is handled above.
    if (stats && stats->events && ctx.depth == 0
        && provider::active().kind != provider::Kind::Anthropic)
        req.show_reasoning = true;
    // The model's real context window, from the SAME catalog the model was
    // routed out of.
    //
    // AFTER wire_model_id(), deliberately. Catalog ids carry picker-only
    // markers (`[1m]`/`[2m]`) that the wire id strips, so matching before
    // the strip missed on exactly the rows that have a marker — and matching
    // after means one id shape on both sides.
    //
    // This was never set here at all, so every subagent turn (and every
    // `xibe run`, which is this same loop) dispatched with
    // context_window=0: the Ollama transport then could not size
    // options.num_ctx and fell back to the daemon's ~2k/4k default,
    // truncating exactly the long runs headless exists for. The main reducer
    // fills it at cmd_factory.cpp:954; two loops that both build requests
    // must both fill them in, which is the asymmetry the comment below has
    // been warning about.
    for (const auto& mi : cfg.candidates) {
        if (xibe::wire_model_id(mi.id.value) == req.model) {
            req.context_window = mi.context_window;
            break;
        }
    }
    // A catalog MISS is not "unknown window", it is "this id is not in the
    // list we happen to hold" — which is ordinary: the live catalog moves
    // (a `-m claude-opus-4-5` pinned in settings outlives its row), a custom
    // host may serve ids no catalog lists, and an offline run has only the
    // bundled floor. Leaving 0 there pushes a WRONG answer downstream (the
    // Ollama transport reads 0 as "use my tiny default"), so fall back to
    // the model's own known window instead of a hole.
    if (req.context_window <= 0)
        req.context_window = xibe::catalog_context_window_for(req.model);
    // Smart-channel telemetry, the delegation half of the trace. Without this
    // a debug log showed ONLY the Strategic turn: subagents dispatch on a
    // worker thread through the same transport, so their requests appeared
    // (if at all) as anonymous wire traffic with no role, no parent, and no
    // indication they were delegations at all. One line per worker launch,
    // naming the role, the model the router actually chose, and whether
    // Layer 3b or the tier auto-router chose it.
    AGT_LOG(Smart, Debug, "route.subagent",
            "agent={} role_routing={} pinned={} read_only={} candidates={} "
            "parent_model={} model={} route_provider={}",
            type.name,
            cfg.smart.subagent_routing() ? 1 : 0,
            cfg.smart.pinned_model ? 1 : 0,
            type.read_only ? 1 : 0,
            cfg.candidates.size(),
            cfg.model,
            req.model,
            route_provider.empty() ? "active" : route_provider);
    // Resolve auth LIVE from the ACTIVE provider through the central
    // credential layer — the same discipline as launch_stream's
    // auth_snapshot(). cfg.auth is a snapshot taken at the last
    // update_auth/switch_provider; a background OAuth refresh or an
    // in-picker account switch between then and this subagent's launch
    // would ship a stale (or the WRONG provider's) credential — the exact
    // 401 class fixed on the main turn path. cfg.auth remains the fallback
    // for oauth_native/local providers whose transports own their own tokens
    // (resolve returns empty there).
    //
    // SKIPPED when route_provider is set: this resolves the ACTIVE
    // provider's credential, which is the wrong one for a delegation going
    // somewhere else. stream_to resolves the target's own auth — one
    // credential lookup per request, done by whoever knows the destination.
    if (route_provider.empty()) {
        const auto sel = provider::active();
        const std::string pid =
            sel.kind == provider::Kind::OpenAI
                ? sel.openai_endpoint.label
                : std::string{provider::default_provider_id()};
        auth::AuthHeader live = provider::credentials::resolve(IoAccess::grant(), pid);   // subagent, on a tool worker
        const bool live_real = !auth::bearer_token(live).empty()
            || std::holds_alternative<auth::BearerHeader>(live);
        req.auth = live_real
                 ? (sel.kind == provider::Kind::Anthropic
                        ? auth::fresh_auth_header(IoAccess::grant(), ctx.capability(), live)
                        : std::move(live))
                 : (sel.kind == provider::Kind::Anthropic
                        ? auth::fresh_auth_header(IoAccess::grant(), ctx.capability(), cfg.auth)
                        : cfg.auth);
    }
    // Output ceiling per TURN. Not the 8k this used to be: a coder's turn is
    // often one `write` or a big `edit` whose whole body streams as tool-call
    // JSON, and 8k cut that off mid-argument -- the most common way a coder
    // subagent died ("reply cut off at the 8192-token output limit" after 49
    // turns of work, nothing written). A write role gets the same per-model
    // ceiling the main loop uses (capped at 32k); a read-only role writes
    // prose reports and keeps 16k. It's a CEILING: only turns that need the
    // room are billed for it.
    req.max_tokens    = type.read_only
        ? 16384
        : std::clamp(xibe::max_output_tokens_for(req.model), 8192, 32768);
    // Thinking is paid out of the same budget (Anthropic counts it inside
    // max_tokens), so a thinking turn, or one whose last try ran out while
    // thinking, gets the model's own limit. Still a ceiling: only what the
    // reply uses is billed.
    if (!req.effort.empty() || (stats && stats->more_room)) {
        // An unknown model's limit reads as the 16k default, so a retry after
        // a thinking cut-off gets at least twice the usual limit.
        const int roomy = std::max(std::clamp(xibe::max_output_tokens_for(req.model), 8192, 128000),
                                   stats && stats->more_room ? req.max_tokens * 2 : 0);
        req.max_tokens = std::max(req.max_tokens, roomy);
    }
    // A small served window (vLLM 4096) 400s a request whose max_tokens
    // alone fills it; same cap as the main loop.
    if (req.context_window > 0)
        req.max_tokens = std::min(req.max_tokens,
                                  std::max(256, req.context_window / 4));
    // The prompt this run answers carries the effort it was sent at, the
    // same stamp the main loop writes: the Anthropic wire fixes its top-level
    // effort from the FIRST turn's stamp and carries later changes as
    // per-message effort, so a resumed `xibe run --effort low` reads the
    // cache an earlier `--effort high` run wrote instead of re-writing it.
    // Stamped once (a nudge or notice later in the run is not a new turn).
    for (auto it = thread.messages.rbegin(); it != thread.messages.rend(); ++it)
        if (it->typed_by_user()) {
            if (!it->turn_effort) it->turn_effort = req.effort;
            break;
        }
    // A run that summarised itself (compact_run) sends the summary in place
    // of the messages it covers, as the main loop does after /compact.
    req.messages      = thread.compactions.empty() ? thread.messages
                                                   : app::cmd::wire_messages_for(thread);
    // Same preflight the main loop runs. The subagent assembles its own
    // request — its own thread, its own tool advertisement, its own
    // trimming — so a defect here is invisible to cmd_factory's audit.
    //
    // That asymmetry is the class this codebase keeps relearning: the
    // reasoning toggle honoured by 3 transports of 4, `args={}` seeded by
    // the main reducer and not the subagent loop. Two loops that both
    // build requests must both check them, or the one nobody watches is
    // where the malformed payload comes from.
    {
        const auto audit = app::cmd::audit_wire(req.messages);
        AGT_LOG(Model, Debug, "wire.shape",
                "loop=subagent messages={} tool_calls={} tool_results={} "
                "images={} last_role={} defects={}",
                audit.message_count, audit.tool_call_count,
                audit.tool_result_count, audit.image_part_count,
                audit.last_role == Role::User ? "user" : "assistant",
                audit.defects.size());
        for (const auto& d : audit.defects) {
            AGT_LOG(Model, Warn, "wire.defect",
                    "loop=subagent kind={} message_index={} detail={}",
                    app::cmd::describe(d.kind), d.message_index,
                    d.detail.empty() ? "-" : d.detail);
        }
    }
    req.cancel        = std::make_shared<http::CancelToken>();
    // Stable per-subagent conversation identity so the shared prefix
    // (heavy system prompt + tool schemas + accumulated tool results) is
    // PROMPT-CACHED across this subagent's whole run instead of being
    // re-encoded from scratch every turn. Keyed on the agent role + the task
    // prompt so each spawned subagent gets its own stable cache lane and a
    // fan-out of parallel explorers doesn't collide. Without this the single
    // biggest subagent cost — re-sending the same large prefix every turn —
    // pays full price on every one of those turns.
    {
        std::string key = "subagent:";
        key += type.name;
        key += ':';
        // A short stable digest of the task prompt (FNV-1a) keeps the key
        // bounded and distinct per delegated task.
        std::uint64_t h = 0xcbf29ce484222325ULL;
        for (unsigned char c : thread.messages.empty()
                                   ? std::string_view{}
                                   : std::string_view{thread.messages.front().text}) {
            h ^= c; h *= 0x00000100000001B3ULL;
        }
        char buf[17];
        std::snprintf(buf, sizeof(buf), "%016llx",
                      static_cast<unsigned long long>(h));
        key += buf;
        req.session_key = std::move(key);
    }
    // Gateway stickiness follows the PARENT thread, so a fresh subagent goes
    // straight to the backend the conversation already settled on (#118).
    req.affinity_key = ctx.conversation;

    auto allowed = [&](const tools::ToolDef& t) -> bool {
        return subagent_tool_allowed(t, type, stats);
    };
    {
        // Same plan as the main loop (#98): every allowed tool callable, the
        // plan decides what rides the wire, tool_search finds the rest. The
        // run's own history says what it already loaded.
        const tools::Catalog cat = tools::wire_tools();
        tools::tool_loading::Request tr;
        tr.pool = tools::tool_loading::pool_of(*cat, allowed);
        tr.loaded = tools::plan::loaded_in(req.messages);
        tr.limits = tools::tool_loading::limits_for(
            req.selection ? *req.selection : provider::active(),
            static_cast<std::size_t>(req.context_window > 0 ? req.context_window : 0), req.model);
        tr.server_instructions = mcp::mcp_server_instructions();
        tr.mode   = tools::tool_loading::current();
        auto plan = tools::tool_loading::plan_into(tr, req.tools);
        // The prompt names only what this plan lets the subagent reach. The
        // forced final report carries no tools, so its text names none and
        // says so (dropping the tools already changes the cached prefix).
        const prefill::Reach reach = no_tools ? prefill::Reach{}
                                              : tools::tool_loading::reach_of(tr.pool, plan);
        // `xibe run` is a worker nobody watches, not a parent's subagent.
        req.system_prompt = stats && stats->headless
            ? prefill::headless_prompt(IoAccess::grant(), provider::active(), type.role,
                                       type.name != "general",
                                       type.read_only || stats->read_only, max_turns,
                                       wall, reach, req.model)
            : subagent_system_prompt(IoAccess::grant(), type, max_turns, wall,   // subagent runs on a tool worker
                                     reach, req.model);
        if (search_scope) *search_scope = no_tools ? SearchScope{} : std::move(plan.scope);
    }
    // The forced final report: no tools on the wire, so the model can only
    // answer in prose. (A tool list it can still call is how a "write your
    // report now" nudge turned into one more `read` and no report.)
    if (no_tools) req.tools.clear();

    // stream-json: the init event, once, before the run's first request,
    // naming what that request offers.
    const OneShotObserver* observer =
        stats && ctx.depth == 0 ? stats->observer : nullptr;
    if (observer && !stats->init_sent) {
        stats->init_sent = true;
        if (observer->init) {
            try {
                OneShotInit ini;
                ini.session_id = ctx.conversation;
                ini.model      = req.model;
                ini.tools.reserve(req.tools.size());
                for (const auto& t : req.tools) ini.tools.push_back(t.name);
                observer->init(ini);
            } catch (...) {}
        }
    }
    Message asst;
    asst.role = Role::Assistant;
    asst.served_model = ModelId{req.model};   // who wrote this turn
    StopReason stop = StopReason::Unspecified;
    // Usage can arrive more than once per request (start + delta), each one
    // cumulative, so keep the biggest and add it once at the end.
    long long req_in = 0, req_out = 0, req_cached = 0, req_raw_in = 0, req_created = 0;
    std::string thinking_text;   // for stream-json's thinking block
    const std::string req_model = req.model;
    const auto req_started = std::chrono::steady_clock::now();
    if (stats) stats->model = req.model;
    std::unordered_map<std::string, std::string> tool_json;
    // The agent view draws this reply while it streams (RunStats::LiveReply);
    // cleared however this request ends.
    auto steady_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    if (stats) {
        stats->live          = {};
        stats->live.msg      = &asst;
        stats->live.thinking = &thinking_text;
        stats->live.args     = &tool_json;
        stats->live.window   = req.context_window;
    }
    struct LiveGuard {
        RunStats* s;
        ~LiveGuard() { if (s) s->live = {}; }
    } live_guard{stats};
    auto stop_thinking = [&] {
        if (!stats || stats->live.thinking_since_ms == 0) return;
        stats->live.thought_ms += std::max<std::int64_t>(0, steady_ms() - stats->live.thinking_since_ms);
        stats->live.thinking_since_ms = 0;
    };
    auto streamed = [&](std::size_t n) {
        if (!stats) return;
        if (stats->live.bytes == 0) stats->live.first_byte = std::chrono::steady_clock::now();
        stats->live.bytes += static_cast<long long>(n);
    };
    // The newest words go to the agent view as they arrive; the full
    // snapshot (live.progress) is throttled and only catches up the rest.
    auto to_view = [&](std::string_view text, bool thinking) {
        if (stats && !stats->session_id.empty() && ctx.cap.get())
            agent_jobs::append_live(ctx.capability(), stats->session_id, text, thinking);
    };
    // A StreamError that arrives MID-STREAM, after a 200 and some content.
    //
    // The transport-level error paths (non-2xx status, connection failure)
    // are reported by StreamResult, but a provider can also answer 200 OK,
    // stream a few deltas, and then emit `{"error": {...}}` in place of a
    // finish_reason. The decoder handles that shape correctly — and this
    // loop's StreamError arm was EMPTY, so the message was decoded and
    // thrown away. The turn then returned whatever partial text had arrived
    // as if it had completed normally.
    //
    // Captured here and folded into last_error after the stream, so the
    // subagent reports a failure instead of a truncated success.
    std::string stream_error;

    auto find_tool = [&](const ToolCallId& id) -> ToolUse* {
        auto it = std::find_if(asst.tool_calls.begin(), asst.tool_calls.end(),
            [&](const ToolUse& tc) { return tc.id == id; });
        return it == asst.tool_calls.end() ? nullptr : &*it;
    };

    // Throttled feed pump: a fast model streams hundreds of text deltas
    // per second, and every progress::emit crosses a thread boundary as a
    // ToolExecProgress Msg. ~12 fps is indistinguishable on the card and
    // keeps a parallel fan-out of subagents from flooding the UI queue.
    auto last_pump = std::chrono::steady_clock::now()
                   - std::chrono::milliseconds(100);
    auto pump = [&](bool force = false) {
        auto now = std::chrono::steady_clock::now();
        if (!force && now - last_pump < std::chrono::milliseconds(80)) return;
        last_pump = now;
        // Only the tail is ever shown, and `log` grows for the whole run:
        // the snapshot copies the last window of each part, not all of it.
        // What the reply is thinking goes too, so a model that reasons for
        // a minute before its first call shows it on the card.
        ctx.emit(agent_feed::reply_snapshot(log, asst.text, thinking_text));
    };

    // Reasoning and answer text as --events lines; top-level run only.
    TextEvents text_events(stats && stats->events && ctx.depth == 0,
                           stats ? stats->turns + 1 : 0);
    auto lv = maya::co_owned<Liveness>::make();
    auto sink = [&](Msg m) {
            auto* sm = std::get_if<msg::StreamMsg>(&m);
            if (!sm) return;
            // Any decoded event is progress (heartbeats included: providers
            // send them through long reasoning); raw keep-alive bytes are not.
            lv->last_ms.store(steady_now_ms(), std::memory_order_relaxed);
            std::visit([&](auto&& e) {
                using T = std::decay_t<decltype(e)>;
                if constexpr (std::same_as<T, StreamTextDelta>) {
                    asst.text += e.text;
                    text_events.text(e.text);
                    stop_thinking();
                    streamed(e.text.size());
                    to_view(e.text, false);   // before pump: a snapshot it takes includes this
                    pump();
                } else if constexpr (std::same_as<T, StreamThinkingDelta>) {
                    text_events.reasoning(e.text);
                    thinking_text += e.shown_text();
                    if (stats && stats->live.thinking_since_ms == 0) stats->live.thinking_since_ms = steady_ms();
                    streamed(e.text.size());
                    to_view(e.shown_text(), true);
                    pump();
                } else if constexpr (std::same_as<T, StreamToolUseStart>) {
                    ToolUse tc;
                    tc.id     = e.id;
                    tc.name   = e.name;
                    // Seed `{}`, same as the main reducer. A tool with no
                    // required arguments (`ls`, `git_status`) streams zero
                    // argument deltas on every OpenAI-compatible wire, so
                    // `args` stayed null and the dispatcher below read that
                    // as "args failed to parse" — a working call reported to
                    // the model as malformed. Absent arguments are an empty
                    // object; only a FAILED parse may leave args null.
                    tc.args   = json::object();
                    tc.status = ToolUse::Pending{std::chrono::steady_clock::now()};
                    asst.tool_calls.push_back(std::move(tc));
                    tool_json[e.id.value].clear();
                    stop_thinking();
                    pump(/*force=*/true);
                } else if constexpr (std::same_as<T, StreamToolUseDelta>) {
                    tool_json[e.id.value] += e.partial_json;
                    streamed(e.partial_json.size());
                    pump();
                } else if constexpr (std::same_as<T, StreamToolUseSnapshot>) {
                    // ACP sends the whole args each time; replace, don't append.
                    tool_json[e.id.value] = e.json;
                } else if constexpr (std::same_as<T, StreamObservedToolResult>) {
                    // An external agent already ran this call. Settle it so
                    // the loop below doesn't run it a second time.
                    if (ToolUse* tc = find_tool(e.id)) {
                        const auto now = std::chrono::steady_clock::now();
                        std::string out = std::move(e.output);
                        if (out.empty())
                            out = e.failed ? "External agent tool failed."
                                           : "Executed by external agent.";
                        if (e.failed) tc->settle_failed(now, std::move(out));
                        else          tc->settle_done(now, std::move(out));
                    }
                } else if constexpr (std::same_as<T, StreamToolUseEnd>) {
                    ToolUse* tc = find_tool(e.id);
                    auto json_it = tool_json.find(e.id.value);
                    const std::string partial = json_it == tool_json.end()
                                              ? std::string{} : json_it->second;
                    // An empty or whitespace-only buffer means the model sent
                    // no arguments at all — `args` keeps the `{}` seeded at
                    // Start. Providers also send a literal "" for this; treat
                    // both the same way rather than parsing "" and failing.
                    const bool blank =
                        partial.find_first_not_of(" \t\r\n") == std::string::npos;
                    if (tc && !blank) {
                        try {
                            tc->args = json::parse(partial);
                        } catch (...) {
                            // Truncated/unbalanced args JSON (stream cut, weak
                            // model). Salvage by synthesising the missing
                            // closers — but NEVER when the cut landed inside a
                            // string VALUE: the repaired JSON would parse fine
                            // and silently run a tool with a half-written body.
                            if (!util::ended_inside_string(partial)) {
                                try {
                                    tc->args = json::parse(
                                        util::close_partial_json(partial));
                                    ::xibe::util::dbglog("subagent.tool_args.repaired",
                                                 partial);
                                } catch (...) {
                                    ::xibe::util::dbglog("subagent.tool_args.parse",
                                                 partial);
                                    tc->args = nullptr;
                                    tc->args_streaming = partial;
                                }
                            } else {
                                ::xibe::util::dbglog("subagent.tool_args.mid_string",
                                             partial);
                                tc->args = nullptr;
                                tc->args_streaming = partial;
                            }
                            // Unparsable args must not run as the `{}` seeded
                            // at Start: that reached the tool as "path is
                            // required", hiding what the model actually sent.
                            // Null routes it to the bad-arguments branch below,
                            // which reads the raw text kept in args_streaming.
                        }
                        // `cmd` → `command` etc. for the subagent's dispatcher
                        // too — it funnels through the same ArgReader, but the
                        // permission card and output panel read the canonical
                        // key. (Laguna S 2.1 `cmd` finding.)
                        if (tc) (void)::xibe::app::detail::canonify_tool_args(
                                   tc->name.value, tc->args);
                    }
                    tool_json.erase(e.id.value);
                    if (tc) {
                        log += "\n  ";
                        log += kPendingGlyph;
                        log += summarize_call(*tc);
                        if (children) {
                            ToolUse::Child c;
                            c.id = tc->id.value;
                            c.name = tc->name.value;
                            c.args = tc->args;
                            children->push_back(std::move(c));
                        }
                        pump(/*force=*/true);
                    }
                } else if constexpr (std::same_as<T, StreamFinished>) {
                    stop = e.stop_reason;
                } else if constexpr (std::same_as<T, StreamUsage>) {
                    const long long in = static_cast<long long>(e.input_tokens)
                        + e.cache_read_input_tokens + e.cache_creation_input_tokens;
                    req_in  = std::max(req_in, in);
                    req_out = std::max(req_out, static_cast<long long>(e.output_tokens));
                    req_cached = std::max(req_cached, static_cast<long long>(e.cache_read_input_tokens));
                    req_raw_in = std::max(req_raw_in, static_cast<long long>(e.input_tokens));
                    req_created = std::max(req_created,
                                           static_cast<long long>(e.cache_creation_input_tokens));
                    if (stats) {
                        stats->live.context = req_in;
                        stats->live.cached  = req_cached;
                    }
                } else if constexpr (std::same_as<T, StreamError>) {
                    // StreamResult is authoritative for TRANSPORT failures
                    // (non-2xx, dropped connection) — but it cannot see an
                    // error the provider streams INSIDE a 200 in place of a
                    // finish_reason. That shape used to land here and be
                    // dropped, so the turn returned its partial text as if
                    // it had completed. First error wins: a provider that
                    // emits several while unwinding is best described by
                    // whatever broke first.
                    if (stream_error.empty()) stream_error = e.message;
                }
            }, *sm);
        };

    // Route through the SAME provider dispatch the parent uses (installed
    // at startup); fall back to the Anthropic transport when no seam is
    // wired (tests that install only auth+model).
    provider::StreamResult result;
    auto cancel = req.cancel;
    // Every source that can stop this stream, as callbacks. Zero threads,
    // zero wakeups, and each fires the instant its source asks rather than at
    // the next tick of a poll.
    //
    //   run_reg   this specific run was asked to stop by
    //             subagent::shutdown_running(), which then WAITS for it.
    //             That is what closes the crash window rather than just
    //             narrowing it: without something that waits, main() can
    //             unwind while this thread is still inside cfg.stream(),
    //             which holds the provider objects by reference.
    //   parent    the user pressed escape, or the app is shutting down —
    //             whatever the enclosing tool run published.
    //
    // This used to be a jthread polling both every 20 ms. A probe can only be
    // polled; the tool layer publishes its cancellation as stop_tokens now,
    // so there is nothing left to poll. If an enclosing caller ever installs
    // a bare probe with no tokens behind it, that source is simply not
    // watched mid-stream — the turn loop still checks it between turns.
    using StopCb = std::stop_callback<std::function<void()>>;
    std::vector<std::unique_ptr<StopCb>> stop_cbs;
    const auto trip = std::function<void()>{[cancel] { cancel->cancel(); }};
    if (run_reg) stop_cbs.push_back(std::make_unique<StopCb>(run_reg->token(), trip));
    for (const auto& t : ctx.cancel)
        stop_cbs.push_back(std::make_unique<StopCb>(t, trip));
    if (ctx.cancelled()
        || (run_reg && run_reg->cancelled())) cancel->cancel();
    // The watcher stops the stream the same way Esc does.
    stop_cbs.push_back(std::make_unique<StopCb>(lv->trip.get_token(), trip));
    const bool local_wire = [&] {
        const provider::Selection s = req.selection ? *req.selection : provider::active();
        return s.kind == provider::Kind::OpenAI && !s.openai_endpoint.use_tls;
    }();
    const auto stall_after = subagent_stall_after(local_wire);
    // The final report (no tools) is what a run out of time still owes, so
    // it gets a grace past the deadline rather than none -- but not an open
    // end: a model streaming slowly (or a wedged proxy that drips bytes past
    // the stall watch) must not hold a harness's run forever.
    constexpr auto kReportGrace = std::chrono::minutes(2);
    const auto cut_at = !no_tools ? ctx.deadline
        : ctx.deadline ? std::optional{*ctx.deadline + kReportGrace} : std::nullopt;
    // On screen before the first byte: the view says it's thinking.
    pump(/*force=*/true);
    // Same adapter dispatch_stream applies, so a seam that bypasses dispatch
    // (the Anthropic fallback, a test seam) still gets leaked parallel calls
    // split. A second pass over already-split calls changes nothing.
    provider::ParallelFanout fan{sink};
    const auto fan_sink = fan.sink();
    result = run_watched(ctx.capability(), lv, stall_after, cut_at, [&]() -> provider::StreamResult {
        // A provider that throws (a JSON it can't parse, a dialect's own
        // error) is a failed request like any other: classified, retried,
        // and the run keeps what it has done. Left to unwind, it took the
        // whole run with it -- no retry, no report, no session to resume --
        // where the main turn turns the same throw into a stream error.
        try {
            if (!route_provider.empty() && cfg.stream_to) {
                // A role pinned on another endpoint. stream_to resolves that
                // provider's own credential before dispatching — see the auth block
                // above for why this path skips the active-provider lookup.
                return cfg.stream_to(ctx.capability(), route_provider, std::move(req), fan_sink);
            }
            if (cfg.stream) return cfg.stream(ctx.capability(), std::move(req), fan_sink);
            provider::anthropic::AnthropicProvider p;
            return p.stream(ctx.capability(), std::move(req), fan_sink);
        } catch (const std::exception& e) {
            return provider::StreamResult::failed(std::string{"provider error: "} + e.what());
        } catch (...) {
            return provider::StreamResult::failed("provider error: unknown exception");
        }
    });
    fan.finish();
    // Deregister before anything else runs: the callbacks capture `cancel`,
    // and a late stop must not trip it once the stream has already settled.
    // stop_callback's destructor blocks until a callback already in flight on
    // another thread has returned, so this is race-free by the standard.
    stop_cbs.clear();
    // The watcher cut it: a stall is a transient failure the retry loop
    // handles ("stall" classifies Transient); the deadline is not retried.
    if (const int why = lv->why.load(); why != 0 && !result.ok()) {
        if (why == 1) {
            result = provider::StreamResult::failed(
                "stream stalled \xe2\x80\x94 no events for "
                + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(stall_after).count())
                + "s");
        } else {
            result = provider::StreamResult::failed(std::string{kStreamDeadlineCut});
        }
        AGT_LOG(Tool, Warn, "subagent.stream_cut", "why={} model={}",
                why == 1 ? "stall" : "deadline", req_model);
    }
    pump(/*force=*/true);   // flush the throttled tail
    text_events.flush();
    if (stats && stats->events && ctx.depth == 0)
        emit_event({{"ev", "usage"}, {"turn", stats->turns + 1}, {"model", req_model},
                    {"in", req_in}, {"cached", req_cached}, {"out", req_out},
                    {"ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - req_started).count()}});
    if (stats) {
        stats->input_tokens  += req_in;
        stats->output_tokens += req_out;
        stats->cache_read_tokens     += req_cached;
        stats->cache_creation_tokens += req_created;
        stats->api_ms += std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - req_started).count();
        if (req_in > 0) stats->last_input_tokens = req_in;
        stats->last_cached    = req_cached;
        stats->context_window = req.context_window;
        // How fast this reply came, for the sparkline inside the agent.
        if (stats->live.bytes > 0) {
            const double secs = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - stats->live.first_byte).count();
            if (secs >= 0.25) {
                stats->rates.push_back(static_cast<float>(
                    static_cast<double>(stats->live.bytes) / 4.0 / secs));
                if (stats->rates.size() > 24) stats->rates.erase(stats->rates.begin());
            }
        }
    }

    // A provider that answered 200, streamed some deltas, then emitted
    // `{"error": …}` instead of a finish_reason leaves `result` OK — the
    // transport saw a clean 200 and a closed stream. Only the decoded event
    // knows better, so promote it here, alongside the other post-stream
    // corrections below.
    //
    // Without this the turn returned its partial text as a successful
    // answer: the user sees a truncated reply with no indication anything
    // went wrong, which is the worst possible reading of a failed request.
    if (result.ok() && !stream_error.empty())
        result = provider::StreamResult::failed(stream_error);

    // A max-token turn is incomplete: partial prose/tool JSON is not a final
    // report. Checked BEFORE the empty-completion rule below, because a reply
    // that spent its whole budget thinking is also empty: it used to be
    // called "an empty completion", retried byte-identical three times, and
    // came back the same way every time -- each try another 16k tokens of
    // thinking -- until the subagent gave up. Measured: two reviewer
    // subagents on a ~110k-token review lost 14 and 15 minutes that way.
    //
    // "Empty" includes the OpenAI transport's placeholder for a turn with
    // no text and no tool call (kEmptyTurnText, there so a chat bubble isn't
    // blank). It is not model output, and taking it as text made an empty
    // reply a FINAL ANSWER: `xibe run` on a reasoning model that thought and
    // said nothing exited 0 with "(the model returned an empty or
    // unparseable response)" as its whole result.
    if (asst.tool_calls.empty() && asst.text == provider::openai::kEmptyTurnText)
        asst.text.clear();
    if (result.ok() && (result.stop == StopReason::MaxTokens
                        || stop == StopReason::MaxTokens)) {
        // Cut off. Either the reply hit max_tokens, or prompt + reply ran
        // into the context window (llama.cpp reports both as "length").
        const long long used = req_in + req_out;
        const bool window_full = req.context_window > 0
            && req_out < req.max_tokens
            && used >= static_cast<long long>(req.context_window) * 95 / 100;
        if (window_full && stats) stats->context_full = true;
        // Nothing visible came out: the budget went to thinking. The step
        // was fine; the request had no room. The next one gets the model's
        // full output limit (run_one_completion's max_tokens).
        const bool thought_only = asst.text.empty() && asst.tool_calls.empty();
        if (stats) stats->thought_cutoff = thought_only && !window_full;
        if (stats && thought_only && !window_full) stats->more_room = true;
        result = provider::StreamResult::failed(
            window_full
                ? "context window full: " + std::to_string(used) + " of "
                      + std::to_string(req.context_window) + " tokens used, reply cut off"
                : thought_only
                ? "thinking used the whole " + std::to_string(req.max_tokens)
                      + "-token output limit"
                : "reply cut off at the " + std::to_string(req.max_tokens)
                      + "-token output limit");
        result.stop = StopReason::MaxTokens;
        if (cutoff_window_full) *cutoff_window_full = window_full;
    }
    // An empty successful close is a transient transport failure.
    if (result.ok() && asst.text.empty() && asst.tool_calls.empty())
        result = provider::StreamResult::failed(
            "provider returned an empty completion");

    // stream-json: one assistant event per reply the run keeps. A failed or
    // cut-off reply is dropped and retried, so it is not reported.
    if (observer && observer->assistant && result.ok()) {
        try {
            OneShotAssistant a;
            a.id    = "msg_" + persistence::random_hex_id();
            a.model = req_model;
            const StopReason sr = stop != StopReason::Unspecified ? stop : result.stop;
            a.stop_reason = std::string(to_string(sr));
            if (a.stop_reason.empty())
                a.stop_reason = asst.tool_calls.empty() ? "end_turn" : "tool_use";
            if (!thinking_text.empty())
                a.content.push_back({.kind = OneShotBlock::Kind::Thinking,
                                     .text = thinking_text});
            if (!asst.text.empty())
                a.content.push_back({.kind = OneShotBlock::Kind::Text, .text = asst.text});
            for (const auto& tc : asst.tool_calls) {
                OneShotBlock b;
                b.kind  = OneShotBlock::Kind::ToolUse;
                b.id    = tc.id.value;
                b.name  = tc.name.value;
                b.input = tc.args.is_object() ? tc.args : nlohmann::json::object();
                a.content.push_back(std::move(b));
            }
            a.input_tokens  = req_raw_in;
            a.output_tokens = req_out;
            a.cache_creation_input_tokens = req_created;
            a.cache_read_input_tokens     = req_cached;
            observer->assistant(a);
        } catch (...) {}
    }

    if (stats) {
        stop_thinking();
        if (!thinking_text.empty() && result.ok())
            stats->thoughts[thread.messages.size()] = {thinking_text, stats->live.thought_ms};
        stats->live = {};
    }
    thread.messages.push_back(std::move(asst));
    return result;
}

class XibeSubagentRunner final : public mt::SubagentRunner {
public:
    std::vector<std::string> extra_agent_types() const override {
        // User-authored .xibe/agents/*.md — discoverable in the task
        // tool's agent_type enum. Names only; bodies load at resolve time.
        return user_agent_names();
    }

    std::string unavailable_reason(const mt::Call& call) const override {
        const auto& ctx = context_of(call);
        auto cfg = subagent::current();
        if (!cfg.installed)
            return "subagent runtime was not installed; restart xibe with the current executable";
        if (cfg.model.empty())
            return "no model is selected for the active provider";
        // Runtime dispatch is credential-aware itself: ChatGPT resolves its
        // native OAuth store per request and local providers need no auth at
        // all. Only the legacy direct-Anthropic fallback requires a non-empty
        // header here.
        if (!cfg.stream && auth::is_empty(cfg.auth))
            return "no provider stream or fallback Anthropic credential is configured";
        if (ctx.depth >= subagent::kMaxDepth)
            return "subagent nesting depth limit reached (maximum "
                 + std::to_string(subagent::kMaxDepth) + ")";
        if (ctx.cancelled())
            return "cancelled before the subagent started";
        return {};
    }

    std::string run(const mt::Call& call, const mt::SubagentRequest& sreq,
                    bool& is_error) override {
        const CallContext& ctx = context_of(call);
        // Stop or message a run the registry knows (#156). Only the main
        // conversation's runs are registered; anywhere else a session_id
        // falls through to resuming a finished session, as it always did.
        if (sreq.stop) return stop_run(ctx, sreq.session_id, is_error);
        if (!sreq.session_id.empty() && ctx.cap.get())
            if (auto sent = steer_run(ctx, sreq); !sent.empty()) return sent;

        // Every task run carries a RunStats: it is how the model choice goes
        // in and the finished conversation comes out (for resuming). Its
        // defaults change nothing else about the run.
        RunStats st;
        mt::SubagentRequest req = sreq;
        const auto cfg = subagent::current();

        std::shared_ptr<const SubagentSession> resumed;
        if (!sreq.session_id.empty()) {
            if (!sreq.model.empty()) {
                is_error = true;
                return "task: `model` cannot be changed when continuing a subagent "
                       "(session_id keeps the model it started with)";
            }
            resumed = find_session(sreq.session_id);
            if (!resumed) {
                is_error = true;
                return "task: unknown session_id \"" + sreq.session_id + "\". "
                       "Sessions last for this xibe process; start a new task "
                       "with the full context instead.";
            }
            // A session continues as the agent it is, on the model it used.
            req.agent_type       = resumed->agent_type;
            st.history           = resumed->messages;
            st.model_override    = resumed->model;
            st.provider_override = resumed->provider;
            st.effort            = resumed->effort;
            st.model_source      = "continued session";
            st.session_id        = sreq.session_id;
        } else {
            const ResolvedAgent resolved = resolve_agent_type(req.agent_type);
            auto choice = choose_model(cfg, *resolved, req.model);
            if (!choice.error.empty()) {
                is_error = true;
                return "task: " + choice.error;
            }
            st.model_override    = std::move(choice.model);
            st.provider_override = std::move(choice.provider);
            st.model_source      = std::move(choice.source);
            st.effort            = choice.effort;
            st.session_id        = new_session_id();
        }

        // The main conversation, in a host that can deliver a report later:
        // the run gets a thread of its own and a place in the Agents panel,
        // so it can be moved to the background, messaged and stopped.
        // Every run in such a host is listed, nested ones under their parent,
        // so the user can go inside any of them; only the main conversation
        // may start one in the background.
        if (ctx.cap.get() && agent_jobs::host_delivers(ctx.capability())
            && (ctx.depth == 0 || !sreq.background))
            return run_managed(ctx, std::move(req), sreq, std::move(st), is_error);

        std::string report = run_with_stats(call, req, is_error, &st);
        save_finished(req, st);
        if (sreq.background)
            report = "(background runs aren't available here, so it ran to the end "
                     "first)\n" + report;
        return report;
    }

    // Keep the conversation so a follow-up continues it (Zed's
    // spawn_agent session_id): a partial run is resumed with "what
    // remains", not restarted with the whole task.
    static void save_finished(const mt::SubagentRequest& req, RunStats& st) {
        if (st.final_thread.messages.empty()) return;
        auto s = std::make_shared<SubagentSession>();
        s->agent_type = resolve_agent_type(req.agent_type)->name;
        s->model      = st.model.empty() ? st.model_override : st.model;
        s->provider   = st.provider_override;
        s->effort     = st.effort;
        s->messages   = std::move(st.final_thread.messages);
        save_session(st.session_id, std::move(s));
    }

    // ── Runs in the Agents registry (#156) ──────────────────────────────

    // What a managed run takes to its own thread: plain data only (the
    // calling context's sinks and capability stay with the call).
    struct Launch {
        mt::SubagentRequest          req;
        std::vector<Message>         history;
        std::string                  model_override;
        std::string                  provider_override;
        std::string                  model_source;
        std::string                  session_id;
        std::optional<Effort>        effort;
        std::string                  reader;
        std::string                  agent_id;
        std::string                  conversation;
        std::vector<std::string>     commit_trailers;
        std::string                  workspace;
        std::vector<std::string>     extra_roots;
        std::string                  project;
        int                          depth = 0;
        std::optional<std::chrono::steady_clock::time_point> deadline;
        std::stop_token              stop;   // agent_jobs::stop()
        // The user carried a finished run on from inside it: their message,
        // said in the report so the conversation knows where it came from.
        std::string                  user_followup;
    };

    // The user's message to a finished run, when this prompt is one (the
    // host sends it behind kUserFollowUpHead); empty otherwise.
    static std::string user_followup_of(const std::string& prompt) {
        if (!prompt.starts_with(agent_jobs::kUserFollowUpHead)) return {};
        const auto close = prompt.find("]\n");
        return close == std::string::npos ? std::string{} : prompt.substr(close + 2);
    }

    // What the agent view draws: the run's messages, each assistant reply
    // naming the model it came from and showing what it thought, plus the
    // reply streaming right now (text, thinking, tool calls with their
    // arguments as they arrive). Before its first byte that reply is empty,
    // which the view draws as "thinking".
    //
    // Every message gets an id by its place in the run. The view keys its
    // render state on ids; the runner's own messages have none, so without
    // this every reply shared one slot. The reply in flight takes the id it
    // keeps once it lands, so it carries on typing instead of starting over.
    static std::vector<Message> transcript_snapshot(const std::vector<Message>& msgs,
                                                    const std::string& model,
                                                    RunStats* st,
                                                    const std::vector<ToolUse::Child>* kids = nullptr) {
        auto id_at = [](std::size_t i) { return MessageId{"m" + std::to_string(i)}; };
        // A call the run is executing right now draws as running, with its
        // clock going, not as one still waiting to start.
        auto mark_running = [&](Message& msg) {
            if (!kids || !st) return;
            for (auto& tc : msg.tool_calls) {
                if (tc.is_terminal()) continue;
                const auto k = std::find_if(kids->begin(), kids->end(),
                    [&](const ToolUse::Child& c) { return c.id == tc.id.value; });
                if (k == kids->end() || k->state != ToolUse::Child::State::Running) continue;
                auto [at, _] = st->tool_started.try_emplace(tc.id.value, std::chrono::steady_clock::now());
                ToolUse::Running r;
                r.started_at      = tc.started_at();
                r.executing_since = at->second;
                tc.status = std::move(r);
            }
        };
        std::vector<Message> out = msgs;
        for (std::size_t i = 0; i < out.size(); ++i) {
            auto& msg = out[i];
            // By place, always: the finished thread carries ids of its own
            // (minted at save), which would make the last reply a new slot
            // and type it out again.
            msg.id = id_at(i);
            if (msg.role != Role::Assistant) continue;
            if (msg.served_model.value.empty()) msg.served_model = ModelId{model};
            if (st)
                if (auto t = st->thoughts.find(i); t != st->thoughts.end() && msg.thinking.empty()) {
                    msg.thinking     = t->second.first;
                    msg.reasoning_ms = t->second.second;
                }
            mark_running(msg);
        }
        if (st && st->live.msg) {
            const auto& lr = st->live;
            Message live = *lr.msg;
            live.id           = id_at(out.size());
            live.served_model = ModelId{model};
            // Still arriving: the view types it out, as it does the main
            // conversation's reply, and settles it when it lands as text.
            live.streaming_text = std::move(live.text);
            live.text.clear();
            if (lr.thinking) live.thinking = *lr.thinking;
            live.reasoning_ms         = lr.thought_ms;
            live.reasoning_started_ms = lr.thinking_since_ms;
            if (lr.args)
                for (auto& tc : live.tool_calls)
                    if (auto a = lr.args->find(tc.id.value); a != lr.args->end())
                        tc.args_streaming = a->second;
            out.push_back(std::move(live));
        }
        return out;
    }

    // The run's own numbers for the status bar inside it.
    static agent_jobs::Usage usage_of(const RunStats& st) {
        agent_jobs::Usage u;
        const auto& lr = st.live;
        const bool fresh = lr.msg && lr.context > 0;
        u.context = fresh ? lr.context : st.last_input_tokens;
        u.cached  = fresh ? lr.cached  : st.last_cached;
        u.window  = lr.msg && lr.window > 0 ? lr.window : st.context_window;
        u.rates   = st.rates;
        u.rate    = st.rates.empty() ? 0.0f : st.rates.back();
        if (lr.msg && lr.bytes > 0) {
            const double secs = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - lr.first_byte).count();
            u.streaming = true;
            if (secs >= 0.25)
                u.rate = static_cast<float>(static_cast<double>(lr.bytes) / 4.0 / secs);
        }
        // Tenths are plenty, and a value that settles stops re-publishing.
        u.rate = static_cast<float>(static_cast<int>(u.rate * 10.0f)) / 10.0f;
        return u;
    }

    static std::string title_of(const mt::SubagentRequest& r) {
        std::string t = !r.description.empty() ? r.description
                      : r.prompt.substr(0, r.prompt.find('\n'));
        constexpr std::size_t kMax = 80;
        if (t.size() > kMax) {
            std::size_t cut = kMax;
            while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0) == 0x80) --cut;
            t.resize(cut);
            t += "\xe2\x80\xa6";
        }
        return t;
    }

    static std::string how_to_reach(const std::string& id) {
        return "The user can watch it, or go inside it and talk to it, with Ctrl+D. "
               "To add to its instructions: task(session_id: \"" + id
             + "\", prompt: \"...\"). To stop it: task(session_id: \"" + id
             + "\", stop: true).";
    }

    static std::string stop_run(const CallContext& ctx, const std::string& id, bool& is_error) {
        if (!ctx.cap.get()) {
            is_error = true;
            return "task: there is no running subagent to stop here";
        }
        const auto& cap = ctx.capability();
        if (agent_jobs::stop(cap, id))
            return "Stopping " + id + ". It ends at its next step; what it found so "
                   "far arrives as its report.";
        is_error = true;
        if (agent_jobs::find(cap, id))
            return "task: " + id + " is not running; it already finished.";
        return "task: no running subagent " + id + ".";
    }

    // A session_id that names a RUNNING subagent: the prompt is a message to
    // it. Empty when it isn't running (the caller resumes it instead).
    static std::string steer_run(const CallContext& ctx, const mt::SubagentRequest& sreq) {
        const auto& cap = ctx.capability();
        const auto info = agent_jobs::find(cap, sreq.session_id);
        if (!info || info->state != agent_jobs::State::Running) return {};
        if (agent_jobs::steer(cap, sreq.session_id, agent_jobs::From::Agent, sreq.prompt)
            != agent_jobs::Sent::Ok)
            return {};
        return "Sent to " + sreq.session_id + " (" + info->agent_type + ", running for "
             + agent_jobs::format_elapsed(std::chrono::steady_clock::now() - info->started)
             + "). It reads your message before its next step"
             + (info->background ? "; its report arrives when it finishes." : ".");
    }

    std::string run_managed(const CallContext& ctx, mt::SubagentRequest req,
                            const mt::SubagentRequest& sreq, RunStats st, bool& is_error) {
        const auto& cap = ctx.capability();
        const std::string type_name{resolve_agent_type(req.agent_type)->name};
        const auto over_limit = [&] {
            std::string ids;
            for (const auto& i : agent_jobs::list(cap))
                if (i.state == agent_jobs::State::Running && i.background)
                    ids += (ids.empty() ? "" : ", ") + i.id;
            is_error = true;
            return "task: " + std::to_string(agent_jobs::kMaxBackground)
                 + " background subagents are already running (" + ids + "). Wait "
                   "for a report, or stop one with task(session_id, stop: true).";
        };

        const std::string id = st.session_id;
        agent_jobs::Info info;
        info.id         = id;
        info.parent     = ctx.agent_id;
        info.agent_type = type_name;
        info.title      = title_of(sreq);
        info.model      = st.model_override;   // auto: filled in at its first request
        info.background = sreq.background;
        // Counted and claimed in one step: background tasks fanned out in
        // one turn used to all pass a count taken before any had registered.
        // An attached run's caller is counted as awaiting its report in that
        // step too.
        const bool attached = !sreq.background;
        std::optional<std::stop_token> claimed;
        for (int tries = 0; !claimed; ++tries) {
            auto begun = attached
                ? agent_jobs::begin_awaited(cap, agent_jobs::Info{info}, agent_jobs::kMaxBackground)
                : agent_jobs::begin_limited(cap, agent_jobs::Info{info}, agent_jobs::kMaxBackground);
            if (begun.over_limit) return over_limit();
            claimed = std::move(begun.stop);
            if (claimed) break;
            // Another call resumed it first (parallel calls, or the user
            // carrying it on): this prompt becomes a message to that run.
            if (auto sent = steer_run(ctx, sreq); !sent.empty()) return sent;
            // Not running either: it has just ended, and the call that
            // waited for it is reading its report. That takes a moment, and
            // then the run is this call's to carry on.
            using namespace std::chrono_literals;
            const auto cancel = ctx.merged_stop();
            if (tries == 3 || !agent_jobs::wait_read(cap, cancel->get_token(), id, 5s)) {
                is_error = true;
                if (ctx.cancelled()) return "task: cancelled";
                return "task: " + id + " has just finished and its report is still being "
                       "read; send this again.";
            }
        }
        std::optional<agent_jobs::Awaiting> awaiting;
        if (attached) awaiting.emplace(cap, id, agent_jobs::Awaiting::adopt);
        std::stop_token stop = std::move(*claimed);
        // Started by the main conversation: once it ends the user can carry
        // it on from inside its view, its report going where this one does.
        if (ctx.depth == 0) {
            agent_jobs::set_origin(cap, id, {.reader = ctx.reader, .conversation = ctx.conversation,
                                             .workspace = ctx.workspace, .project = ctx.project,
                                             .extra_roots = ctx.extra_roots,
                                             .commit_trailers = ctx.commit_trailers});
        }

        Launch l;
        l.req               = std::move(req);
        l.history           = std::move(st.history);
        l.model_override    = std::move(st.model_override);
        l.provider_override = std::move(st.provider_override);
        l.model_source      = std::move(st.model_source);
        l.session_id        = id;
        l.effort            = st.effort;
        l.reader            = ctx.reader;
        l.agent_id          = ctx.agent_id;
        l.conversation      = ctx.conversation;
        l.commit_trailers   = ctx.commit_trailers;
        l.workspace         = ctx.workspace;
        l.extra_roots       = ctx.extra_roots;
        l.project           = ctx.project;
        l.depth             = ctx.depth;
        l.deadline          = ctx.deadline;
        l.stop              = std::move(stop);
        l.user_followup     = user_followup_of(l.req.prompt);
        try {
            ::xibe::util::run_isolated_detached("subagent.run",
                [](const maya::unlocked& c, std::stop_token pool, Launch l) {
                    run_detached(c, std::move(pool), std::move(l));
                }, std::move(l));
        } catch (const std::exception& e) {
            // No thread behind the entry: end it now, or the card spins and
            // an attached relay waits forever.
            agent_jobs::finish(cap, id, agent_jobs::State::Failed,
                               std::string{"could not start: "} + e.what());
            is_error = true;
            return "task: the subagent could not start (" + std::string{e.what()} + ").";
        }

        if (sreq.background)
            return "Started " + id + " (" + type_name + ") in the background. Keep "
                   "working or answer the user; its report arrives as a message when "
                   "it finishes, so don't wait for it, poll it, or ask it to hurry. "
                 + how_to_reach(id) + "\nsession_id: " + id;
        return relay(ctx, id, is_error);
    }

    // An attached run: wait for it, showing its progress on this call's card,
    // until it ends, the user moves it to the background, or the call is
    // cancelled (which stops it, as Esc always has). The caller holds the
    // run's Awaiting: until this has read the report, the entry is not
    // dropped to make room, and not replaced by a follow-up run.
    static std::string relay(const CallContext& ctx, const std::string& id, bool& is_error) {
        using namespace std::chrono_literals;
        const auto& cap = ctx.capability();
        std::uint64_t seen = static_cast<std::uint64_t>(-1);
        std::string last_feed;
        std::size_t last_kids = 0;
        std::optional<std::chrono::steady_clock::time_point> stop_asked;
        constexpr auto kWindDown = 10s;
        // Besides the run's own changes, two things end a wait below, both
        // events: the call's cancel and Ctrl+B. The wait used to be cut into
        // 100 ms slices to notice the cancel, ten wakeups a second for every
        // attached run however quiet.
        const auto cancel = ctx.merged_stop();
        std::stop_source either;
        const std::stop_callback on_cancel{cancel->get_token(), [&either] { either.request_stop(); }};
        const std::stop_callback on_background{ctx.background, [&either] { either.request_stop(); }};
        // The entry is copied only when it changed.
        std::optional<agent_jobs::Info> info;
        for (;;) {
            auto moved = agent_jobs::find_if_moved(cap, id, seen);
            if (moved.gone || (!moved.info && !info)) {
                is_error = true;
                return "task: the subagent run was lost";
            }
            if (moved.info) {
                info = std::move(moved.info);
                seen = info->rev;
                // Only what moved: a transcript or model bump alone leaves
                // the card as it is.
                if (info->feed != last_feed || info->children.size() != last_kids) {
                    last_feed = info->feed;
                    last_kids = info->children.size();
                    if (ctx.children && !info->children.empty()) ctx.children(info->children);
                    if (!info->feed.empty()) ctx.emit(info->feed);
                }
            }
            // Ctrl+B on the main screen (#167): the same move as b in ^D.
            if (!info->background && ctx.background.stop_requested()
                && agent_jobs::move_to_background(cap, id))
                continue;   // re-read: the branch below reports it
            // Background first: a run moved there is reported through the
            // inbox even if it ended a moment later (finish_and_get).
            if (info->background)
                return "The user moved " + id + " (" + info->agent_type + ") to the "
                       "background; it keeps working. Its report arrives as a message "
                       "when it finishes, so don't wait or poll for it. " + how_to_reach(id)
                     + "\nsession_id: " + id;
            if (info->state != agent_jobs::State::Running) {
                is_error = info->state != agent_jobs::State::Done;
                return info->report;
            }
            if (!stop_asked && ctx.cancelled()) {
                (void)agent_jobs::stop(cap, id);
                stop_asked = std::chrono::steady_clock::now();
            }
            // A stopped run leaves within a step; one that doesn't (a tool
            // stuck in a syscall) must not hold the cancelled turn.
            const auto asked_for = stop_asked ? std::chrono::steady_clock::now() - *stop_asked
                                              : std::chrono::steady_clock::duration::zero();
            if (stop_asked && asked_for > kWindDown) {
                is_error = true;
                return "subagent cancelled: " + id + " is still winding down";
            }
            // Only this run's own changes end the wait (another run's
            // progress used to wake every waiting call), and the cancel and
            // Ctrl+B end it at once. A token that has already fired is not
            // waited on again: after the cancel the wait is for the run to
            // leave, and after a Ctrl+B that moved nothing, for the cancel.
            if (stop_asked)
                agent_jobs::wait_moved(cap, {}, id, seen,
                    std::chrono::ceil<std::chrono::milliseconds>(kWindDown - asked_for) + 1ms);
            else
                agent_jobs::wait_moved(cap,
                    ctx.background.stop_requested() ? cancel->get_token() : either.get_token(),
                    id, seen, 30s);
        }
    }

    // The run itself, on its own thread.
    static void run_detached(const maya::unlocked& cap, std::stop_token pool, Launch l) {
        const std::string id = l.session_id;
        CallContext c;
        c.cap.set(std::addressof(cap));
        c.reader          = l.reader;
        c.agent_id        = l.agent_id;
        c.conversation    = l.conversation;
        c.commit_trailers = l.commit_trailers;
        c.workspace       = l.workspace;
        c.extra_roots     = l.extra_roots;
        c.project         = l.project;
        c.depth           = l.depth;
        c.deadline        = l.deadline;
        c.cancel          = {l.stop, pool};
        RunStats st;
        st.history           = std::move(l.history);
        st.model_override    = std::move(l.model_override);
        st.provider_override = std::move(l.provider_override);
        st.model_source      = std::move(l.model_source);
        st.session_id        = id;
        st.effort            = l.effort;

        // The card's feed and nested calls go to the registry; whoever shows
        // the run (its task card while attached, the Agents panel) reads
        // them there. Both arrive on the run's thread, children first. The
        // model it really runs on is known from its first request on.
        auto kids = std::make_shared<std::vector<ToolUse::Child>>();
        c.children = [kids](std::vector<ToolUse::Child> v) { *kids = std::move(v); };
        c.progress = [kids, id, &st, shown = std::string{}](std::string_view feed) mutable {
            maya::thread_root([&](const maya::unlocked& u) {
                if (!st.model.empty() && st.model != shown) {
                    shown = st.model;
                    agent_jobs::set_model(u, id, shown);
                }
                agent_jobs::set_feed(u, id, std::string{feed}, *kids);
            });
        };

        bool is_error = false;
        std::string report;
        // Everything from here to finish_and_get is fenced: the task call
        // waiting on this run only returns when the entry leaves Running, so
        // a throw that skipped finish_and_get (a disk error saving the
        // transcript, a non-std exception from the run) left its card
        // spinning until Esc. Every step may fail; the run still finishes.
        auto fenced = [](auto&& f) { try { f(); } catch (...) {} };
        fenced([&] {
            // On screen from the first frame: what it was asked.
            std::vector<Message> opening = st.history;
            Message ask;
            ask.role = Role::User;
            ask.text = l.req.prompt;
            opening.push_back(std::move(ask));
            agent_jobs::set_transcript(cap, id, std::move(opening));
        });
        try {
            XibeSubagentRunner runner;
            report = runner.run_with_stats(c, l.req, is_error, &st);
        } catch (const std::exception& e) {
            is_error = true;
            report = std::string{"[subagent failed: "} + e.what() + "]";
        } catch (...) {
            is_error = true;
            report = "[subagent failed: unknown error]";
        }
        fenced([&] {
            if (!st.model.empty()) agent_jobs::set_model(cap, id, st.model);
            if (!st.final_thread.messages.empty())
                agent_jobs::set_transcript(cap, id, transcript_snapshot(st.final_thread.messages, st.model, &st));
        });
        fenced([&] { save_finished(l.req, st); });

        using agent_jobs::State;
        const State state = l.stop.stop_requested() ? State::Stopped
                          : is_error                ? State::Failed
                                                    : State::Done;
        // Ended and read in one step: a move to the background can't slip
        // between them, so exactly one of the waiting call and the inbox
        // delivers the report.
        const auto info = agent_jobs::finish_and_get(cap, id, state, report);
        if (!info || !info->background) return;   // the call that waits reads it

        // Detached: the report goes to the conversation that started it.
        bg_jobs::Done d;
        d.id         = id;
        d.command    = info->agent_type + ": " + info->title;
        d.code       = state == State::Done ? 0 : 1;
        d.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - info->started).count();
        d.reader       = l.reader;
        d.conversation = l.conversation;
        d.notice       = background_notice(*info, state, info->report, d.elapsed_ms, l.user_followup);
        bg_jobs::post(cap, std::move(d));
    }

    static std::string background_notice(const agent_jobs::Info& info, agent_jobs::State state,
                                         const std::string& report, std::int64_t elapsed_ms,
                                         const std::string& user_followup = {}) {
        using agent_jobs::State;
        const char* verb = state == State::Done    ? "finished"
                         : state == State::Stopped ? "was stopped"
                                                   : "ended without finishing";
        std::string out = "[background] subagent " + info.id + " (" + info.agent_type
            + ": " + info.title + ") " + verb + " after "
            + agent_jobs::format_elapsed(std::chrono::milliseconds{elapsed_ms}) + ".";
        // What the user told it directly, so whoever reads the report knows
        // why it may differ from what was asked.
        if (!user_followup.empty()) {
            std::string t = user_followup.substr(0, 600);
            if (t.size() < user_followup.size()) t += "\xe2\x80\xa6";
            out += "\nThe user went inside it after it finished and asked:\n- " + t;
        }
        std::string told;
        for (const auto& n : info.notes) {
            if (n.from != agent_jobs::From::User) continue;
            std::string t = n.text.substr(0, 300);
            if (t.size() < n.text.size()) t += "\xe2\x80\xa6";
            told += "\n- " + t;
        }
        if (!told.empty()) out += "\nThe user messaged it while it ran:" + told;
        // The thread shows the user this report as its own card. Without
        // this the reply read it back to them almost word for word.
        if (state == State::Done)
            out += "\nThe user can already read this report in the thread; don't repeat it. Say what it "
                   "means for their request, or carry on with the work.";
        out += "\n\n" + report;
        return out;
    }

    std::string run_with_stats(const mt::Call& call, const mt::SubagentRequest& sreq,
                               bool& is_error, RunStats* stats) {
        return run_with_stats(context_of(call), sreq, is_error, stats);
    }

    // `ctx` is the enclosing call's context: its progress card, cancel and
    // the depth/deadline of the subagents around it.
    std::string run_with_stats(const CallContext& ctx, const mt::SubagentRequest& sreq,
                               bool& is_error, RunStats* stats) {
        is_error = false;
        auto cfg = subagent::current();
        if (!cfg.installed || cfg.model.empty()
            || (!cfg.stream && auth::is_empty(cfg.auth))) {
            is_error = true;
            return "subagents are unavailable in this context (no model/stream wired)";
        }
        if (ctx.depth >= subagent::kMaxDepth) {
            is_error = true;
            return "subagent depth limit reached — a subagent cannot spawn "
                   "further subagents at this nesting level";
        }


        // Held for the whole run: a rescan of the agent files can't free it.
        const ResolvedAgent resolved = resolve_agent_type(sreq.agent_type);
        const AgentType& type = *resolved;

        Thread thread;
        if (stats) thread.messages = stats->history;
        {
            Message user;
            user.role = Role::User;
            user.text = sreq.prompt;
            // A fresh `xibe run` starts knowing the machine: the cwd's
            // entries, the tools on PATH and the ones missing, CPUs, memory,
            // disk. Meta-Harness measured it saves the first 2-5 turns of
            // `ls` / `which python3`; our runs spent them too, and one wrote
            // code for a Python that was not installed. XIBE_RUN_PROBE=0 off.
            const char* probe_env = std::getenv("XIBE_RUN_PROBE");
            if (stats && stats->headless && ctx.depth == 0 && stats->history.empty()
                && !(probe_env && probe_env[0] == '0')) {
                std::error_code ec;
                const auto cwd = std::filesystem::current_path(ec);
                if (!ec) user.text += "\n\n" + tools::headless::environment_probe(cwd);
            }
            thread.messages.push_back(std::move(user));
        }

        int turns = 0;
        std::string log;   // the activity feed; the card header is `live`'s status line
        std::string last_error;
        // Give this subagent its OWN read-dedup context for the whole run.
        //
        // `read` answers a repeat of the same (path, range) with "refer to
        // the earlier tool_result" — true only for the context that received
        // those bytes. Its memory is keyed by reader, so without this scope a
        // subagent inherits the PARENT's entries and is refused files it has
        // never seen. That is not theoretical: a coder subagent spent all 23
        // of its turns re-requesting one file, got the sentinel every time,
        // and made zero edits. RAII-restored so nesting can't leak the id.
        //
        // The id is a PROCESS-WIDE COUNTER, not `&thread`. A stack address
        // looks unique and is not: subagents run on isolated worker threads,
        // and sequential runs of the same role reuse the same stack, so
        // `&thread` came out byte-identical every time (measured: six
        // sequential threads, one address). Two explorers in a row therefore
        // shared a context and the second was refused every file the first
        // had read — reintroducing, for the sequential case, exactly the bug
        // this scope exists to prevent.
        static std::atomic<std::uint64_t> subagent_run_seq{0};
        const std::string run_reader = "subagent:" + std::string{type.name} + ":"
            + std::to_string(subagent_run_seq.fetch_add(1, std::memory_order_relaxed));
        // Transient stream failures (429/529 brown-out, TLS reset, transport
        // hiccup) are RETRIED with backoff instead of aborting the whole
        // subagent — "task fails a lot" was mostly one flaky completion
        // killing an otherwise healthy loop. Consecutive counter: any
        // successful completion resets it.
        constexpr int kMaxStreamRetries = 3;
        int stream_failures = 0;
        int cutoffs = 0;   // consecutive output-limit cut-offs (recovered, max 2)
        int overflow_prunes = 0;   // window overflows answered by clearing old outputs
        bool routed_fallback = false;   // the router's pick 404'd; now on the parent model
        bool cutoff_window_full = false;   // the last cut-off was the context window
        // Wall-clock ceiling for the WHOLE run, independent of turns.
        //
        // kMaxTurns bounds how many completions a subagent may take; it
        // bounds nothing about how long each one takes. The per-stream
        // budget is 30 min total with a 90 s idle timeout, and idle only
        // fires on true silence — a gateway that dribbles a keepalive every
        // 60 s and never finishes is "healthy" to every layer below. Stack
        // the ladder up and the loop's real ceiling was 80 turns x 3 retries
        // x 30 min, i.e. days. What the user sees is a `task` card that
        // never comes back and a parent turn wedged behind it.
        //
        // 30 minutes is chosen against the work, not the transport: a large
        // review or a coder's several build/fix cycles on a C++ tree takes
        // longer than the 15 minutes this used to be. A subagent still
        // going at 30 minutes is stuck, not thorough. Like the turn cap
        // this is a CEILING, not a quota: a run that finishes in 20 s costs
        // nothing, and only runs that would otherwise have hung pay it.
        //
        // On expiry the loop STOPS and reports what it has, exactly as the
        // turn cap does — partial findings beat a hang, and the is_error
        // flag below keeps it from rendering as a green success.
        //
        // Overridable by XIBE_SUBAGENT_MAX_SECONDS so the behaviour is
        // TESTABLE. A 15-minute constant cannot be exercised by a test
        // suite, and an untested stop path is one that quietly stops
        // working — which is how the read-context scope regressed. The env
        // var is read once per run; unset or unparseable means the default.
        const auto max_wall_clock = stats && stats->wall ? *stats->wall
                                                         : subagent::default_wall_limit();
        // NESTED runs inherit the enclosing deadline rather than starting a
        // fresh one — see subagent::DeadlineScope for why (kMaxDepth is 2, so
        // a per-run clock would make the real bound depth x the advertised
        // one). The thread-local itself lives in subagent.cpp, which is the
        // TU allowed to hold it.
        const auto own_deadline =
            subagent::RunClock::now() + max_wall_clock;
        const auto run_deadline =
            ctx.deadline ? std::min(*ctx.deadline, own_deadline) : own_deadline;
        // Publish this run so teardown can find it. Without this, shutdown
        // asks the TOOL thread to stop (run_tool's probe) but nothing waits
        // for the provider stream to unwind, and main() can return while
        // this loop is still inside cfg.stream() — which holds the provider
        // objects by reference off main's stack. The registration's
        // destructor latches "done", which is what shutdown_running() waits
        // on. See subagent::RunRegistration.
        const subagent::RunRegistration run_reg;
        // The context this run's own tool calls get: one level deeper, its
        // own reader, the tighter deadline, and cancelled when either the
        // parent call or this run is.
        CallContext child = ctx;
        // Copying a context drops its capability on purpose (a copy could
        // outlive or out-travel the call). `child` does neither: it lives on
        // this frame, inside the very call that proved the capability, on
        // the same thread — so carry it over explicitly. Without this every
        // provider/auth callback below throws "tool callback outside a
        // dispatched call" and the subagent can never run.
        child.cap.set(ctx.cap.get());
        child.depth    = ctx.depth + 1;
        child.reader   = run_reader;
        child.agent_id = stats ? stats->session_id : std::string{};
        child.deadline = run_deadline;
        child.active_skills.clear();
        // The parent's plan is not this run's: tool_search calls get the round's.
        child.search_scope.reset();
        child.cancel.push_back(run_reg.token());
        bool deadline_hit = false;
        // Repeat breaker (same rule as the parent's doom-loop breaker): the
        // identical call failing 3x IN A ROW means the loop is stuck, and so
        // does one that keeps succeeding with the same output (measured: 80
        // identical `read`s from a local model before the turn budget ran
        // out). A streak is consecutive and, for successes, output-sensitive:
        // it used to count per arguments over the whole run, so `pytest`
        // failing four times across a debug session (edits between) stopped
        // the run as "same call failed 4x", and process_poll on a long job
        // was told to "do something different" while it was still printing.
        tools::headless::RepeatGuard repeat;
        // Headless runs (`xibe run`, top level): the time checks sent so
        // far, and whether the review before finishing was sent.
        const bool headless_top = stats && stats->headless && ctx.depth == 0;
        int time_checks = 0;
        int persists = [] {
            const char* e = std::getenv("XIBE_RUN_PERSIST");
            return e && e[0] == '0' ? 3 : 0;
        }();
        bool unverified_sent = false;
        bool review_gated = [] {
            const char* e = std::getenv("XIBE_RUN_REVIEW");
            return e && e[0] == '0';
        }();
        std::string review_draft;
        bool review_edited = false;
        bool doomed = false;
        // Why the loop guard stopped the run, for the report and the status:
        // a model re-running a call that already works is a model that is
        // done and fumbling the exit, not a failed task.
        enum class DoomWhy { None, Failing, Repeating, Environment };
        DoomWhy doom_why = DoomWhy::None;
        std::string doom_detail;
        // Consecutive calls the environment could not start (spawn errors).
        int spawn_failures = 0;
        // A hook said continue:false: end the run after this turn's tools.
        bool hook_stopped = false;
        // Set once we've told the model it's out of budget and must write its
        // final report NOW. Prevents a thorough agent from exploring straight
        // into the turn cap and never emitting a report (the loop below then
        // salvages a stale early narration line instead of a real answer).
        bool wrapup_nudged = false;
        // The finish gate for unseen background jobs has fired (once a run).
        bool jobs_gated = false;
        // The finish gate for a claimed run no command backs has fired.
        bool claim_gated = false;
        // The finish gate for "it works" on work nothing could run has fired.
        bool unrun_gated = false;

        // Turn budget for THIS role. A read-only sweep converges quickly; an
        // implementation loop (edit → build → read errors → fix → re-run) is
        // structurally longer, and starving it produces the "ran out of
        // turns, made zero edits" report rather than the work.
        const int max_turns = (stats && stats->max_turns > 0)
                                  ? stats->max_turns
                                  : subagent::max_turns_for(type.read_only);

        // What the card shows on top while the run works: role, turn of
        // budget, tool calls so far, elapsed. The feed below it is only ever
        // shown as its last few lines, so without a header pinned to every
        // update the user saw eight lines of `✓ read ...` and no idea whether
        // the run was at turn 3 or turn 70, or how long it had been going.
        // `live` is the enclosing context with its progress sink wrapped; it
        // stays on this frame and thread, so it may carry the capability.
        const auto run_started = std::chrono::steady_clock::now();
        CallContext live = ctx;
        live.cap.set(ctx.cap.get());
        // This run's own deadline, not the enclosing one: the stream watcher
        // cuts at it (run_one_completion reads ctx.deadline).
        live.deadline = run_deadline;
        // The structured twin of the feed: one Child per tool call, sent
        // with every progress update so the card can draw real nested cards.
        std::vector<ToolUse::Child> children;
        // The agent view's transcript (#156): published when the shape
        // changes (a message, a tool call starting or ending, the reply in
        // flight starting) and at most every 250 ms otherwise; the words of
        // the reply in flight reach it between snapshots (append_live).
        // Registered runs only.
        std::size_t shown_shape = static_cast<std::size_t>(-1);
        auto shown_at = std::chrono::steady_clock::time_point{};
        live.progress = [&, parent = ctx.progress, publish = ctx.children](std::string_view feed) {
            if (stats && !stats->session_id.empty() && ctx.cap.get()) {
                std::size_t settled = 0;
                for (const auto& c : children)
                    if (c.state != ToolUse::Child::State::Running) ++settled;
                const std::size_t shape = thread.messages.size() * 1000003u
                                        + children.size() * 1009u + settled
                                        + (stats->live.msg ? 7u + stats->live.msg->tool_calls.size() * 31u : 0u);
                const auto now = std::chrono::steady_clock::now();
                if (shape != shown_shape || now - shown_at >= std::chrono::milliseconds{250}) {
                    shown_shape = shape;
                    shown_at    = now;
                    auto snap = transcript_snapshot(thread.messages, stats->model, stats, &children);
                    if (stats->live.msg)
                        agent_jobs::set_transcript_live(ctx.capability(), stats->session_id, std::move(snap));
                    else
                        agent_jobs::set_transcript(ctx.capability(), stats->session_id, std::move(snap));
                    agent_jobs::set_usage(ctx.capability(), stats->session_id, usage_of(*stats));
                }
            }
            if (publish) {
                // The card draws only the newest few; older calls just count
                // toward "⋯ N earlier", and ^O lists them one row each. Ship
                // them without output and with only their short args (path,
                // pattern, command -- what the row names), so a long run
                // doesn't copy megabytes of old output or file bodies on
                // every update.
                constexpr std::size_t kFullKids = 8;
                auto slim = [](const nlohmann::json& a) {
                    if (!a.is_object()) return nlohmann::json{};
                    nlohmann::json s = nlohmann::json::object();
                    for (auto it = a.begin(); it != a.end(); ++it) {
                        const auto& v = it.value();
                        if (v.is_string() ? v.get_ref<const std::string&>().size() <= 256
                                          : (v.is_number() || v.is_boolean()))
                            s[it.key()] = v;
                    }
                    return s;
                };
                std::vector<ToolUse::Child> out;
                out.reserve(children.size());
                const std::size_t full_from =
                    children.size() > kFullKids ? children.size() - kFullKids : 0;
                for (std::size_t i = 0; i < children.size(); ++i) {
                    const auto& c = children[i];
                    if (i >= full_from) { out.push_back(c); continue; }
                    out.push_back(ToolUse::Child{c.id, c.name, slim(c.args), c.state, {}, c.ms});
                }
                publish(std::move(out));
            }
            if (!parent) return;
            int calls = 0;
            const std::size_t first_new = stats ? stats->history.size() : 0;
            for (std::size_t i = first_new; i < thread.messages.size(); ++i)
                calls += static_cast<int>(thread.messages[i].tool_calls.size());
            const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - run_started).count();
            std::string head = "\xe2\x97\x86 " + std::string{type.name}
                + " \xc2\xb7 turn " + std::to_string(std::max(turns, 1)) + "/"
                + std::to_string(max_turns) + " \xc2\xb7 " + std::to_string(calls)
                + (calls == 1 ? " tool" : " tools") + " \xc2\xb7 "
                + (secs >= 60 ? std::to_string(secs / 60) + "m " : std::string{})
                + std::to_string(secs % 60) + "s";
            // Everything the agent has thought and written this run (earlier
            // turns + the reply streaming now, which arrives in `feed`). It
            // only ever grows, so the card can show its newest lines live
            // -- the outcome types out instead of appearing all at once --
            // without the window ever shrinking. Walked newest first: only
            // the tail is sent, however long the run gets.
            const agent_feed::Reply now = agent_feed::split_reply(feed);
            agent_feed::Prose prose;
            prose.said(now.said);
            prose.thought(now.thought);
            for (std::size_t i = thread.messages.size(); i-- > first_new && !prose.full();) {
                const auto& msg = thread.messages[i];
                if (msg.role != Role::Assistant) continue;
                prose.said(msg.text);
                if (stats)
                    if (const auto t = stats->thoughts.find(i); t != stats->thoughts.end())
                        prose.thought(t->second.first);
            }
            parent(agent_feed::compose(head, now.log, prose));
        };

        // A tool's own output (a build's log, ripgrep's JSON, a nested
        // agent's feed) is not this card's feed. It used to be written
        // straight to the card, so the status row and everything the agent
        // had said vanished for as long as a tool printed, and a nested
        // agent's calls replaced this agent's in the list. The card keeps
        // its own; a tool that prints is still a sign of life, so the feed
        // is sent again (its clock moves, the host's stall net sees
        // progress). Only from this thread: the feed reads this frame.
        child.children = {};
        if (ctx.progress) {
            child.progress = [&, self = std::this_thread::get_id(),
                              last = std::chrono::steady_clock::time_point{}](std::string_view) mutable {
                if (std::this_thread::get_id() != self) return;
                const auto now = std::chrono::steady_clock::now();
                if (now - last < std::chrono::milliseconds{250}) return;
                last = now;
                live.emit(log);
            };
        }

        // A hook this run starts dies with it (Esc on the parent, a stopped
        // or timed-out run) instead of running out its own timeout.
        const auto hook_stop = [&] {
            CallContext hc;
            hc.cancel = ctx.cancel;
            hc.cancel.push_back(run_reg.token());
            return hc.merged_stop();
        }();

        // Summarise the run so far and go on from the summary, as /compact
        // does for the main conversation: the window is full and clearing
        // old tool outputs no longer frees enough. Wire-only, like /compact:
        // the transcript keeps every message, a CompactionRecord says the
        // model now sees the summary in place of them (wire_messages_for).
        // Used to end the run on context_full, throwing away its work.
        int compactions_done = 0;
        auto compact_run = [&](std::string_view why) -> bool {
            if (compactions_done >= 2 || ctx.cancelled() || run_reg.cancelled()) return false;
            if (!thread.compactions.empty()
                && thread.compactions.back().up_to_index >= thread.messages.size())
                return false;   // nothing new since the last summary
            ++compactions_done;
            log += "\n  \xe2\x86\xbb ";
            log += why;
            log += " \xe2\x80\x94 summarising the run so far";
            live.emit(log);
            const long long window = stats && stats->context_window > 0
                ? stats->context_window
                : xibe::catalog_context_window_for(cfg.model);
            Thread sum;
            sum.messages = app::cmd::compaction_request_messages(
                thread, static_cast<int>(window > 0 ? window : 128'000));
            std::string sum_log = log;   // its text streams here, not into the feed
            bool sum_full = false;
            const bool was_full = stats && stats->context_full;
            const auto sr = run_one_completion(
                sum, cfg, type, sum_log, live, &run_reg, stats, &sum_full, max_turns,
                std::chrono::duration_cast<std::chrono::seconds>(max_wall_clock),
                /*no_tools=*/true);
            std::string summary;
            if (sr.ok() && !sum.messages.empty() && sum.messages.back().role == Role::Assistant)
                summary = app::cmd::summary_from_reply(sum.messages.back().text);
            if (summary.empty()) {
                if (stats) stats->context_full = was_full;
                log += " (failed)";
                live.emit(log);
                AGT_LOG(Tool, Warn, "subagent.compact_failed", "err={}",
                        sr.error.value_or("empty summary"));
                return false;
            }
            Thread::CompactionRecord rec;
            rec.up_to_index = thread.messages.size();
            rec.summary     = std::move(summary);
            thread.compactions.push_back(std::move(rec));
            if (stats) {
                stats->context_full      = false;
                stats->last_input_tokens = 0;   // the next request measures anew
            }
            AGT_LOG(Tool, Info, "subagent.compacted", "messages={} window={}",
                    thread.messages.size(), window);
            return true;
        };

        while (turns < max_turns && !doomed && !hook_stopped) {
            // Wall-clock stop, checked at the top of every turn. Placed here
            // rather than in the while() condition so `deadline_hit` is set
            // before the loop exits and the report below can say WHICH
            // ceiling ended the run — "out of turns" and "out of time" call
            // for different fixes from whoever reads it.
            if (std::chrono::steady_clock::now() >= run_deadline) {
                deadline_hit = true;
                break;
            }
            // Shutdown asked us to stop. Checked here as well as inside the
            // stream (via the cancel bridge) so a run between turns — not
            // holding a stream at all — still leaves promptly instead of
            // starting one more completion that teardown then waits on.
            if (run_reg.cancelled()) break;
            ++turns;
            if (stats) {
                stats->turns = turns - 1;   // completed so far; the next is turns
                if (stats->events && ctx.depth == 0)
                    emit_event({{"ev", "turn"}, {"turn", turns}});
            }

            // FINAL-TURN NUDGE: when the remaining budget is nearly spent,
            // inject a synthetic user message ordering the model to stop
            // running tools and write its report. Without this the agent
            // spends its last completion on yet another tool call, hits the
            // cap mid-investigation, and returns no final text at all.
            //
            // The lead time scales with the budget: one turn's warning is
            // enough for a short read sweep, but a write role deep in an
            // edit→build→fix cycle needs room to land what it started (finish
            // the current edit, re-run the build) before summarising. Too
            // early wastes budget; too late produces the very "ran out of
            // turns with nothing to show" report this exists to prevent.
            //
            // The same nudge also fires on TIME. A subagent can be at turn 6
            // of 80 and still out of budget — a few slow builds or a
            // dribbling gateway is all it takes — and without this it hits
            // the deadline mid-tool-call and returns no report at all, which
            // is exactly the failure the turn-based nudge prevents. Two
            // minutes is the same shape of lead: enough to land the current
            // step and summarise, not enough to start something new.
            const bool near_deadline =
                std::chrono::steady_clock::now() + std::chrono::minutes(2)
                    >= run_deadline;
            const int wrapup_lead = max_turns >= 48 ? 3 : 1;
            if (!wrapup_nudged
                && (turns >= max_turns - wrapup_lead || near_deadline)
                && !thread.messages.empty()
                && thread.messages.back().role != Role::User) {
                Message nudge;
                nudge.role = Role::User;
                nudge.text =
                    "You are almost out of turn budget. Finish or abandon the "
                    "step you are on — do not start anything new — then write "
                    "your FINAL report as a plain text message: a complete, "
                    "self-contained answer to the task using everything you "
                    "have gathered so far. If you did not complete the task, "
                    "say so plainly and state exactly what remains.";
                thread.messages.push_back(std::move(nudge));
                wrapup_nudged = true;
            }

            // Time checks for a headless run: at half and three quarters of
            // its clock. Models plan as if time were free; the harnesses at
            // the top of Terminal-Bench all warn them (LangChain measured
            // it), and our own runs timed out mid-work with nothing landed.
            if (headless_top && !wrapup_nudged && !thread.messages.empty()
                && thread.messages.back().role != Role::User) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - run_started);
                if (auto note = tools::headless::time_check(
                        elapsed,
                        std::chrono::duration_cast<std::chrono::seconds>(max_wall_clock),
                        time_checks)) {
                    Message m;
                    m.role = Role::User;
                    m.text = std::move(*note);
                    thread.messages.push_back(std::move(m));
                }
            }

            // Background jobs this run started (process_start) that ended
            // since the last turn: tell the model, as the TUI does, so it
            // need not poll. Only while the run goes on; it is not extended.
            if (!thread.messages.empty() && thread.messages.back().role != Role::User) {
                std::string text;
                for (auto& d : bg_jobs::take(ctx.capability(), run_reader)) {
                    if (!text.empty()) text += "\n\n";
                    text += bg_jobs::format_notice(d);
                }
                if (!text.empty()) {
                    Message note;
                    note.role = Role::User;
                    note.text = std::move(text);
                    thread.messages.push_back(std::move(note));
                }
            }

            // Messages sent to this run while it worked (#156): the parent's
            // task(session_id, prompt), or the user's from the Agents panel.
            // Read at a turn boundary, never mid-tool, like the user's own
            // queued messages in the main conversation.
            if (stats && !stats->session_id.empty()) {
                auto notes = agent_jobs::take_unread(ctx.capability(), stats->session_id);
                if (!notes.empty()) {
                    std::string text = agent_jobs::format_notes(notes);
                    if (!thread.messages.empty() && thread.messages.back().role == Role::User) {
                        thread.messages.back().text += "\n\n" + text;
                    } else {
                        Message note;
                        note.role = Role::User;
                        note.text = std::move(text);
                        thread.messages.push_back(std::move(note));
                    }
                    for (const auto& n : notes) {
                        std::string first = n.text.substr(0, n.text.find('\n'));
                        if (first.size() > 72) {
                            std::size_t cut = 72;
                            while (cut > 0 && (static_cast<unsigned char>(first[cut]) & 0xC0) == 0x80) --cut;
                            first = first.substr(0, cut) + "\xe2\x80\xa6";
                        }
                        log += "\n  \xe2\x86\x90 ";   // ←
                        log += n.from == agent_jobs::From::User ? "you: " : "parent: ";
                        log += first;
                    }
                    live.emit(log);
                }
            }

            // Near the end of the window: clear old tool outputs before the
            // run dies of a full context (domain/tool_prune.hpp). The last
            // request's measured prompt says how close it is.
            if (stats && stats->context_window > 0
                && stats->last_input_tokens > stats->context_window * 7 / 10) {
                if (const auto pr = tool_prune::prune(thread.messages); pr.cleared > 0) {
                    log += "\n  \xe2\x86\xbb cleared " + std::to_string(pr.cleared)
                         + " old tool outputs to make room";
                    live.emit(log);
                    AGT_LOG(Tool, Info, "subagent.prune",
                            "cleared={} freed={} last_prompt={} window={}",
                            pr.cleared, pr.freed_bytes, stats->last_input_tokens,
                            stats->context_window);
                } else if (stats->last_input_tokens > stats->context_window * 85 / 100) {
                    // Nothing left to clear and still nearly full: summarise
                    // now rather than send a request that won't fit.
                    (void)compact_run("context nearly full");
                }
            }

            // The review edited a file or a check failed: there is something
            // to fix, and that gets the run's own effort back. After an edit
            // the message it was confirming is out of date too.
            if (review_gated && (!review_draft.empty() || (stats && stats->light_review)))
                for (auto it = thread.messages.rbegin();
                     it != thread.messages.rend() && it->role == Role::Assistant; ++it)
                    for (const auto& tc : it->tool_calls) {
                        const auto* sp = tools::spec::lookup(tc.name.value);
                        const auto eff = sp ? sp->effects : tools::EffectSet{};
                        if (!tools::headless::review_found_work(tc.is_failed(), eff)) continue;
                        if (stats) stats->light_review = false;
                        if (!tc.is_failed()) {
                            review_draft.clear();
                            review_edited = true;
                        }
                    }

            SearchScope round_scope;
            provider::StreamResult stream_result =
                run_one_completion(thread, cfg, type, log, live, &run_reg, stats, &cutoff_window_full,
                                   max_turns,
                                   std::chrono::duration_cast<std::chrono::seconds>(max_wall_clock),
                                   /*no_tools=*/false, &children, &round_scope);

            if (!stream_result.ok()) {
                const std::string err = stream_result.error.value_or("stream failed");
                last_error = err;
                if (stats && provider::is_context_overflow(err)) stats->context_full = true;
                const auto error_class = stream_result.cancelled()
                    ? provider::ErrorClass::Cancelled
                    : provider::classify_stream_error(err,
                                                       stream_result.http_status);
                const bool empty_completion =
                    err == "provider returned an empty completion";
                const bool retryable = !stream_result.non_replayable
                    && (empty_completion
                        || error_class == provider::ErrorClass::Transient
                        || error_class == provider::ErrorClass::RateLimit);
                // A partial assistant message can contain unpaired tool calls
                // and must never be replayed on retry or reported as complete.
                if (!thread.messages.empty()
                    && thread.messages.back().role == Role::Assistant)
                    thread.messages.pop_back();
                // The window overflowed: clear old tool outputs, harder the
                // second time, and send it again instead of ending the run.
                const bool overflowed = provider::is_context_overflow(err)
                    || (stream_result.stop == StopReason::MaxTokens && cutoff_window_full);
                if (overflowed && !ctx.cancelled() && overflow_prunes < 2) {
                    const auto pr = tool_prune::prune(
                        thread.messages, overflow_prunes == 0 ? 40 * 1024 : 8 * 1024,
                        /*min_free_bytes=*/1);
                    ++overflow_prunes;
                    if (pr.cleared > 0) {
                        if (stats) stats->context_full = false;
                        log += "\n  \xe2\x86\xbb context full \xe2\x80\x94 cleared "
                             + std::to_string(pr.cleared) + " old tool outputs, retrying";
                        live.emit(log);
                        last_error.clear();
                        continue;
                    }
                }
                // Nothing left to clear: summarise the run and go on from
                // the summary instead of ending it on a full window.
                if (overflowed && compact_run("context full")) {
                    overflow_prunes = 0;   // a fresh window gets its own prunes
                    last_error.clear();
                    continue;
                }
                // Cut at the time limit mid-reply: out of time, not broken.
                // Same exit as the check at the top of the turn.
                if (err == kStreamDeadlineCut) {
                    last_error.clear();
                    deadline_hit = true;
                    break;
                }
                // CUT OFF at the output limit: the turn is lost, the RUN is
                // not. This used to end the whole subagent -- 49 turns of
                // reading thrown away because one `write` was too long to
                // stream. Tell the model what happened and let it redo the
                // step smaller. Twice in a row means it can't, so stop then.
                // (A full CONTEXT window is different: nothing smaller fits,
                // so that still ends the run.)
                if (stream_result.stop == StopReason::MaxTokens
                    && !cutoff_window_full
                    && !ctx.cancelled() && ++cutoffs <= 2) {
                    // Spent on thinking: the step needs room, not splitting.
                    // The retry already carries the bigger limit.
                    if (stats && stats->thought_cutoff) {
                        log += "\n  \xe2\x86\xbb thinking used the whole output limit \xe2\x80\x94 retrying with more room";
                        live.emit(log);
                        last_error.clear();
                        --turns;
                        continue;
                    }
                    log += "\n  \xe2\x86\xbb reply hit the output limit \xe2\x80\x94 asking for a smaller step";
                    live.emit(log);
                    Message note;
                    note.role = Role::User;
                    note.text =
                        "Your previous reply was cut off at the output limit and "
                        "was discarded, including any tool call in it. Redo that "
                        "step in smaller pieces: split a large `write` into a "
                        "short `write` plus `edit`s, send fewer edits per call, "
                        "and keep prose short.";
                    thread.messages.push_back(std::move(note));
                    last_error.clear();
                    continue;
                }
                if (stream_result.stop == StopReason::MaxTokens && cutoffs > 2) {
                    log += "\n  \xe2\x9a\xa0 cut off at the output limit 3\xc3\x97 \xe2\x80\x94 stopping";
                    live.emit(log);
                    break;   // the tools-off final report below still runs
                }
                // The ROUTER picked a cheaper model (nobody named one) and the
                // provider doesn't serve it: the catalogue can list a model the
                // account no longer has (the bundled claude-sonnet-4-5 404'd
                // every explorer). Finish on the parent model, which is known
                // to work, instead of failing the delegation.
                if (stats && stats->model_override.empty() && !routed_fallback
                    && stream_result.http_status == 404
                    && !ctx.cancelled()
                    && xibe::wire_model_id(stats->model) != xibe::wire_model_id(cfg.model)) {
                    routed_fallback = true;
                    log += "\n  \xe2\x86\xbb " + stats->model + " isn't available here \xe2\x80\x94 using "
                         + xibe::wire_model_id(cfg.model);
                    live.emit(log);
                    stats->model_override = xibe::wire_model_id(cfg.model);
                    last_error.clear();
                    continue;
                }
                if (!retryable || error_class == provider::ErrorClass::Cancelled
                    || ctx.cancelled()) {
                    is_error = true;
                    if (error_class == provider::ErrorClass::Cancelled
                        || ctx.cancelled())
                        last_error = "subagent cancelled: " + err;
                    break;
                }
                ++stream_failures;
                if (stream_failures > kMaxStreamRetries) {
                    log += "\n  ⚠ stream failed "
                         + std::to_string(stream_failures) + "× — giving up: "
                         + err;
                    live.emit(log);
                    break;
                }
                // A RETRY-AFTER MEASURED IN HOURS IS A QUOTA, NOT A BURST
                // LIMIT. A burst limit clears in seconds and retrying is
                // right; a plan quota does not clear until it resets, so
                // every attempt is guaranteed to fail with the message the
                // FIRST response already carried.
                //
                // Measured: Yolo-Auto's free tier answers
                // `retry-after: 29410` (8h, to 00:00 UTC) with
                // type=insufficient_quota. Clamping that to 30s turned "you
                // are out until midnight" into three pointless waits and 95
                // seconds of wall clock before giving up with the same text.
                // Same reasoning as the interactive reducer — see
                // kRetryAfterTerminalSeconds in provider/error_class.hpp.
                if (stream_result.retry_after
                    && stream_result.retry_after->count()
                           > provider::kRetryAfterTerminalSeconds) {
                    log += "\n  \xe2\x9a\xa0 " + err;
                    live.emit(log);
                    break;
                }
                // Honor server guidance, but cap it so a hostile/mistaken
                // Retry-After cannot pin a task worker indefinitely.
                constexpr auto kMaxRetryAfter = std::chrono::seconds{30};
                auto wait = stream_result.retry_after
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::min(*stream_result.retry_after, kMaxRetryAfter))
                    : provider::backoff_with_jitter(error_class,
                                                    stream_failures - 1);
                log += "\n  ↻ retry " + std::to_string(stream_failures)
                     + "/" + std::to_string(kMaxStreamRetries)
                     + " in " + std::to_string(std::max<long long>(1, (wait.count() + 500) / 1000))
                     + "s (" + err + ")";
                live.emit(log);
                if (ctx.wait(wait, run_reg.token())) {
                    // Stopped while it waited: out the way every other
                    // cancel goes, so what it found so far, and the session
                    // id to carry it on, still arrive as its report. It
                    // used to return one bare line from here.
                    is_error = true;
                    last_error = "subagent cancelled while waiting to retry: " + err;
                    break;
                }
                --turns;
                continue;
            }
            stream_failures = 0;
            cutoffs = 0;
            last_error.clear();

            Message& asst = thread.messages.back();
            bool ran_a_tool = false;
            // PARALLEL CALLS. A model that batches independent calls into
            // one turn (the prompt asks it to) used to have them run one
            // after another. Calls that neither write nor run anything (no
            // WriteFs/Exec: reads, searches, web_fetch, web_search; the rule
            // the main loop's scheduler uses) run side by side; the serial
            // loop below takes each precomputed result exactly where it would
            // have called execute(), so every bit of its bookkeeping (feed
            // lines, hooks, result caps, loop breakers) is unchanged.
            //
            // In waves, in call order: a wave is the stretch of such calls up
            // to the next one that writes or runs something, started when the
            // serial loop reaches it. So [edit a, read a] reads a after the
            // edit (one up-front pass used to read it before), and [read,
            // read, shell, read, read] runs as two pairs. process_* calls
            // keep their order (a poll needs its start to have run). Skipped
            // when PreToolUse hooks are configured: a hook may rewrite or
            // deny a call, and must see it before it runs.
            std::vector<std::optional<ExecResult>> prefetched(asst.tool_calls.size());
            std::vector<long long> prefetched_ms(asst.tool_calls.size(), 0);
            std::vector<char> in_wave(asst.tool_calls.size(), 0);
            const bool may_prefetch = asst.tool_calls.size() >= 2
                && tools::hooks::pre_tool_matchers(IoAccess::grant()).empty();
            enum class Wave : std::uint8_t { Join, Pass, Stop };
            const auto wave_role = [&](const ToolUse& tc) {
                // Calls that won't execute (settled, bad args, not offered)
                // are passed over; the serial loop fails them as before.
                if (tc.is_terminal() || tc.args.is_null()) return Wave::Pass;
                const auto def = tools::find(tc.name.value);
                if (!def) return Wave::Stop;   // unknown effects: assume the worst
                if (!subagent_tool_allowed(*def, type, stats)) return Wave::Pass;
                if (tc.name.value.starts_with("process_")) return Wave::Stop;
                if (tc.name.value == "shell" && tc.args.is_object())
                    if (const auto c = tc.args.find("command");
                        c != tc.args.end() && c->is_string()
                        && tools::util::shell_only_reads(c->get_ref<const std::string&>()))
                        return Wave::Join;   // `ls`, `git log`, `grep | head`
                tools::EffectSet eff = def->effects;
                if (const auto* sp = tools::spec::lookup(tc.name.value)) eff = sp->effects;
                using tools::Effect;
                return eff.has(Effect::WriteFs) || eff.has(Effect::Exec) ? Wave::Stop
                                                                         : Wave::Join;
            };
            const auto run_wave = [&](std::size_t from) {
                std::vector<std::size_t> idx;
                for (std::size_t k = from; k < asst.tool_calls.size(); ++k) {
                    const auto role = wave_role(asst.tool_calls[k]);
                    if (role == Wave::Stop) break;
                    in_wave[k] = 1;
                    if (role == Wave::Join) idx.push_back(k);
                }
                if (idx.size() >= 2 && !child.cancelled()) {
                    // Only the `skill` tool reads the active set.
                    std::vector<std::string> skills_now;
                    for (auto k : idx)
                        if (asst.tool_calls[k].name.value == "skill") {
                            skills_now = skills::active_in(::xibe::visible_text(thread));
                            break;
                        }
                    constexpr std::size_t kMaxParallel = 8;
                    const auto owner = std::this_thread::get_id();
                    const maya::unlocked& owner_cap = child.capability();
                    // Same deadline as the serial pass: a read still going
                    // at the run's time limit is stopped like Esc stops it.
                    auto plv = maya::co_owned<Liveness>::make();
                    const std::stop_token past_deadline = plv->trip.get_token();
                    (void)run_watched(owner_cap, plv, std::chrono::milliseconds{0}, run_deadline,
                                      [&] {
                    maya::parallel_for(owner_cap, idx.size(),
                                       std::min(idx.size(), kMaxParallel),
                        [&](std::size_t j) {
                            const std::size_t k = idx[j];
                            const auto& tc = asst.tool_calls[k];
                            CallContext tool_ctx = child;
                            tool_ctx.cancel.push_back(past_deadline);
                            tool_ctx.progress = {};   // the feed is written by the serial pass
                            tool_ctx.active_skills = skills_now;
                            if (tools::plan::reads_scope(tc.name.value))
                                tool_ctx.search_scope = round_scope;
                            const auto run = [&](const maya::unlocked& cap) {
                                const auto t0 = std::chrono::steady_clock::now();
                                prefetched[k] = tool::DynamicDispatch::execute(
                                    cap, tc.name.value, tc.args, tool_ctx);
                                prefetched_ms[k] = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0).count();
                            };
                            // parallel_for runs one share on THIS thread, which
                            // already holds the call's capability; a helper
                            // thread starts holding no lock and takes a root.
                            if (std::this_thread::get_id() == owner) run(owner_cap);
                            else maya::thread_root(run);
                        });
                        return 0;
                    });
                }
            };
            if (!asst.tool_calls.empty()) {
                const auto now = std::chrono::steady_clock::now();
                for (auto& tc : asst.tool_calls) {
                    if (child.cancelled()) {
                        is_error = true;
                        last_error = "subagent cancelled before local tool execution";
                        if (stats) stats->cancelled = true;
                        doomed = true;
                        break;
                    }
                    if (const auto k = static_cast<std::size_t>(&tc - asst.tool_calls.data());
                        may_prefetch && !in_wave[k])
                        run_wave(k);
                    // Already settled by an external agent (StreamObservedToolResult).
                    if (tc.is_terminal()) continue;
                    if (tc.args.is_null()) {
                        if (stats) { ++stats->tool_calls; ++stats->tool_errors; }
                        std::string why = "tool args failed to parse \xe2\x80\x94 re-emit the call "
                                          "with complete, valid JSON arguments";
                        if (auto hint = util::raw_call_wrapper_hint(tc.args_streaming);
                            !hint.empty())
                            why += ". " + hint;
                        std::string{}.swap(tc.args_streaming);
                        tc.status = ToolUse::Failed{now, now, std::move(why)};
                        settle_feed_line(log, tc, "\xe2\x9c\x97", "\xe2\x80\x94 bad arguments");
                        settle_child(&children, tc, false, "bad arguments", 0);
                        live.emit(log);
                        // A parse failure still counts as a tool ROUND-TRIP:
                        // the model sees the error tool_result and can
                        // re-emit. Without this the loop broke out on the
                        // first bad-args call and the whole task died.
                        ran_a_tool = true;
                        continue;
                    }
                    // Only tools this run was offered may run. A model can
                    // still name one it wasn't given (read-only, --no-network).
                    if (const auto def = tools::find(tc.name.value);
                        def && !subagent_tool_allowed(*def, type, stats)) {
                        if (stats) { ++stats->tool_calls; ++stats->tool_errors; }
                        tc.status = ToolUse::Failed{now, now,
                            "tool '" + tc.name.value + "' is not available in this run"};
                        settle_feed_line(log, tc, "\xe2\x9c\x97", "\xe2\x80\x94 not allowed in this run");
                        settle_child(&children, tc, false, "not allowed in this run", 0);
                        live.emit(log);
                        emit_tool_event(tc.name.value, 0, false, "not allowed in this run",
                                        tc.args.dump());
                        ran_a_tool = true;
                        continue;
                    }
                    ran_a_tool = true;
                    // PreToolUse hooks, like the interactive loop. Nobody can
                    // answer a prompt here, so "ask" denies, as in Claude
                    // Code's -p mode; the model reads why.
                    std::string hook_context;
                    {
                        using P = tools::hooks::PreToolDecision::Permission;
                        auto pre = tools::hooks::run_pre_tool(tc.name.value, tc.args, tc.id.value,
                                                              {}, hook_stop->get_token());
                        if (pre.updated_args) tc.args = std::move(*pre.updated_args);
                        hook_context = std::move(pre.additional_context);
                        if (pre.permission == P::Deny || pre.permission == P::Ask) {
                            if (stats) { ++stats->tool_calls; ++stats->tool_errors; }
                            const std::string why = pre.permission == P::Deny
                                ? "blocked by PreToolUse hook: " + pre.reason
                                : "a PreToolUse hook asked for confirmation, and nobody can "
                                  "answer in this run" + (pre.reason.empty() ? "" : ": " + pre.reason);
                            tc.status = ToolUse::Failed{now, now, why};
                            settle_feed_line(log, tc, "\xe2\x9c\x97", "\xe2\x80\x94 blocked by hook");
                            settle_child(&children, tc, false, why, 0);
                            live.emit(log);
                            emit_tool_event(tc.name.value, 0, false, "blocked by hook", tc.args.dump());
                            if (pre.stop) hook_stopped = true;
                            continue;
                        }
                        if (pre.stop) hook_stopped = true;
                    }
                    const auto t_start = std::chrono::steady_clock::now();
                    const std::size_t call_index = static_cast<std::size_t>(&tc - asst.tool_calls.data());
                    // The subagent's own context: deeper, its own reader and
                    // deadline, the parent's card for live output (as before).
                    CallContext tool_ctx = child;
                    // Only the `skill` tool reads it, so only it pays for the
                    // scan of the whole thread (once per call was quadratic).
                    tool_ctx.active_skills.clear();
                    if (tc.name.value == "skill")
                        tool_ctx.active_skills = skills::active_in(::xibe::visible_text(thread));
                    if (tools::plan::reads_scope(tc.name.value))
                        tool_ctx.search_scope = round_scope;
                    // Attribution names the model that wrote this turn.
                    if (!tool_ctx.commit_trailers.empty() && !thread.messages.empty())
                        tool_ctx.commit_trailers = {attribution_trailer(
                            thread.messages.back().served_model.value)};
                    const bool was_prefetched = call_index < prefetched.size()
                                                && prefetched[call_index].has_value();
                    auto res = was_prefetched
                        ? std::move(*prefetched[call_index])
                        : [&] {
                              // A tool still running at the run's deadline is
                              // stopped the way Esc stops it; the turn after
                              // then ends the run at the top-of-turn check.
                              auto tlv = maya::co_owned<Liveness>::make();
                              tool_ctx.cancel.push_back(tlv->trip.get_token());
                              return run_watched(child.capability(), tlv,
                                                 std::chrono::milliseconds{0}, run_deadline,
                                                 [&] {
                                  return tool::DynamicDispatch::execute(
                                      child.capability(), tc.name.value, tc.args, tool_ctx);
                              });
                          }();
                    // Same tool.exec record the main loop emits, so a headless
                    // `xibe run` and a subagent turn are as diagnosable as
                    // an interactive one. A failing tool is Warn (and therefore
                    // in the crash flight recorder) with the args that caused
                    // it — the evidence that was missing while Copilot's tool
                    // calls were arriving empty.
                    //
                    // No seq= here, unlike the reducer's copy: exec_seq is
                    // minted by cmd::next_tool_exec_seq() to let the reducer
                    // drop results from a superseded turn, and this path has no
                    // reducer and no turn to supersede — it runs each call to
                    // completion in order. Matching on name+args is enough.
                    const auto t_ms = was_prefetched ? prefetched_ms[call_index] :
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t_start).count();
                    const std::string err_text =
                        res ? std::string{"-"}
                            : std::string{tools::to_string(res.error().kind)}
                                  + ": " + res.error().detail;
                    // Args go through logx::body(), which bounds them to a
                    // 4 KB head unless XIBE_LOG_BODIES is set — same
                    // treatment the wire channel and the reducer's
                    // tool.dispatch/tool.exec pair give user data. It is a SIZE
                    // bound, not a redaction: a short args blob still appears in
                    // full, which is what you want when diagnosing a tool call.
                    // What it prevents is one edit tool call with a 2 MB payload
                    // becoming 2 MB of log. This line used to pass the dump
                    // straight through with no bound at all.
                    AGT_LOGL(Tool, res ? ::xibe::logx::Level::Debug
                                       : ::xibe::logx::Level::Warn,
                             "tool.exec", "name={} ms={} ok={} err={} args={}",
                             tc.name.value, t_ms, res ? 1 : 0, err_text,
                             ::xibe::logx::body(tc.args.dump()));
                    // The same facts as the log line above, but on stderr and
                    // machine-readable — a sandboxed harness never sees the
                    // log file. See emit_tool_event for why args are hashed.
                    emit_tool_event(tc.name.value, t_ms, static_cast<bool>(res),
                                    res ? std::string_view{}
                                        : std::string_view{err_text},
                                    tc.args.dump());
                    if (stats) {
                        ++stats->tool_calls;
                        if (!res) ++stats->tool_errors;
                    }
                    // PostToolUse: may replace the output or add to it.
                    {
                        auto post = tools::hooks::run_post_tool(
                            tc.name.value, tc.args, res ? res->text : res.error().detail,
                            !res, tc.id.value, {}, t_ms, hook_stop->get_token());
                        if (res && post.updated_output) res->text = std::move(*post.updated_output);
                        if (!post.additional_context.empty()) {
                            if (!hook_context.empty()) hook_context += "\n";
                            hook_context += post.additional_context;
                        }
                        if (post.stop) hook_stopped = true;
                    }
                    if (!hook_context.empty()) {
                        if (res) res->text += "\n\n[hook] " + hook_context;
                        else res.error().detail += "\n\n[hook] " + hook_context;
                    }
                    if (res) {
                        // A subagent sees each result as the parent would:
                        // the full 64 KiB budget. It used to be cut to an 8
                        // KiB head+tail the moment it was stored, so a
                        // reviewer never saw the middle of most files and
                        // read the same file again and again, or reported on
                        // code it had not seen. Cost is the transports' job:
                        // the history is append-only, so old results are
                        // re-read from the prompt cache at 0.1x, and settled
                        // ones fade in batches (wire::plan_results).
                        std::string capped = provider::wire::cap_tool_result(
                            res->text, provider::wire::kToolResultFullBudget);
                        tc.status = ToolUse::Done{now, now, std::move(capped), std::move(res->images)};
                        settle_feed_line(log, tc, "\xe2\x9c\x93", feed_duration(t_ms));
                        settle_child(&children, tc, true, tc.output(), t_ms);
                        // Identical SUCCEEDING call with the same output:
                        // nudge at 3 (the usual shape is a finished task
                        // being re-verified), stop at 6. The run then still
                        // writes its final report.
                        std::string ok_key = tc.name.value + '\0'
                            + (tc.args.is_null() ? std::string{} : tc.args.dump());
                        spawn_failures = 0;
                        const auto seen = repeat.succeeded(
                            ok_key, tools::headless::hash_text(tc.output()));
                        if (seen == tools::headless::RepeatGuard::Verdict::Nudge) {
                            tc.status = ToolUse::Done{now, now, std::string{tc.output()}
                                + "\n\n[xibe loop guard] You have made this exact call "
                                  "3 times and got the same result. If the task is done, "
                                  "stop calling tools and write your final answer now; "
                                  "otherwise do something different."};
                        }
                        if (seen == tools::headless::RepeatGuard::Verdict::Stop) {
                            doomed = true;
                            doom_why = DoomWhy::Repeating;
                            log += "\n  \xe2\x9a\xa0 same call repeated 6\xc3\x97 "
                                   "with identical results \xe2\x80\x94 stopping";
                        }
                    } else {
                        const bool env = res.error().kind == ErrorKind::Spawn;
                        std::string why = res.error().render();
                        // Identical failing call: nudge on the 3rd, stop on
                        // the 4th (the model ignored the nudge). A command
                        // the environment could not START is not the model
                        // looping: those are counted apart, any call, and
                        // stop the run with a reason that says so.
                        std::string key = tc.name.value + '\0'
                            + (tc.args.is_null() ? std::string{} : tc.args.dump());
                        if (env) {
                            if (++spawn_failures >= 3) {
                                doomed = true;
                                doom_why = DoomWhy::Environment;
                                doom_detail = res.error().detail;
                                log += "\n  \xe2\x9a\xa0 commands can't start here (3\xc3\x97) \xe2\x80\x94 stopping";
                            }
                        } else {
                            spawn_failures = 0;
                            const auto seen = repeat.failed(key);
                            if (seen == tools::headless::RepeatGuard::Verdict::Nudge)
                                why += "\n\n[xibe loop guard] This exact call has now failed 3 "
                                       "times in a row. Do not repeat it: change the arguments, "
                                       "try a different approach, or if the task is already "
                                       "done, stop and write your final answer.";
                            if (seen == tools::headless::RepeatGuard::Verdict::Stop) {
                                doomed = true;
                                doom_why = DoomWhy::Failing;
                                log += "\n  \xe2\x9a\xa0 same call failed 4\xc3\x97 \xe2\x80\x94 stopping";
                            }
                        }
                        tc.status = ToolUse::Failed{now, now, why};
                        settle_feed_line(log, tc, "\xe2\x9c\x97", feed_reason(res.error().render()));
                        settle_child(&children, tc, false, res.error().render(), t_ms);
                    }
                    live.emit(log);
                }
            }

            // stream-json: one tool result per settled call, in call order.
            if (stats && stats->observer && stats->observer->tool_result && ctx.depth == 0) {
                for (const auto& tc : asst.tool_calls) {
                    if (!tc.is_terminal()) continue;
                    try {
                        stats->observer->tool_result({
                            .tool_use_id = tc.id.value,
                            .name        = tc.name.value,
                            .content     = tc.output(),
                            .is_error    = !tc.is_done(),
                        });
                    } catch (...) {}
                }
            }

            if (!ran_a_tool) {
                // A message arrived while it wrote what would have been its
                // answer: it reads that first instead of ending on a reply
                // that never saw it.
                if (stats && !stats->session_id.empty() && !wrapup_nudged
                    && !ctx.cancelled() && !run_reg.cancelled()
                    && agent_jobs::has_unread(ctx.capability(), stats->session_id))
                    continue;
                // It is ending while a job it started (a test run its shell
                // timeout moved to the background) is still going, or ended
                // unseen. Seen live: gpt-4.1 backgrounded a hung `make test`
                // and answered "all tests pass" -- a wrong fix shipped as a
                // verified one. Once per run, and only with turns left: a
                // job that should outlive the run (a server) is allowed, the
                // model just has to say so.
                if (!jobs_gated && !wrapup_nudged && turns < max_turns
                    && !ctx.cancelled() && !run_reg.cancelled()) {
                    const auto open = bg_jobs::open_for(ctx.capability(), run_reader);
                    if (!open.empty()) {
                        jobs_gated = true;
                        std::string text =
                            "[xibe] Before you finish: background jobs you started have "
                            "not reported a result you have seen.\n";
                        for (const auto& o : open)
                            text += "- " + o.id + " `" + o.command + "`: "
                                  + (o.ended ? "finished, see below" : "STILL RUNNING") + "\n";
                        for (auto& d : bg_jobs::take(ctx.capability(), run_reader))
                            text += "\n" + bg_jobs::format_notice(d) + "\n";
                        text += "\nDo not claim a result you have not seen. If your answer "
                                "depends on one of these (tests, a build), get its result "
                                "first: process_poll with a large wait_ms, or stop it and "
                                "re-run it with a larger timeout (a test that never ends "
                                "may be your own bug, e.g. an infinite loop). If a job is "
                                "meant to keep running (a server), say so in your answer.";
                        Message note;
                        note.role = Role::User;
                        note.text = std::move(text);
                        thread.messages.push_back(std::move(note));
                        continue;
                    }
                }
                // It presents a program's output, or "all tests pass", and
                // no command ran in this run (#165: "output from a temporary
                // script" that was a hand trace, and a wrong one). Once per
                // run: it runs the thing, or says the result is a trace.
                if (!claim_gated && !wrapup_nudged && turns < max_turns
                    && !ctx.cancelled() && !run_reg.cancelled()) {
                    const auto claim = run_claims::claimed_run(asst.text);
                    const bool ran_a_command = [&] {
                        for (const auto& msg : thread.messages)
                            for (const auto& tc : msg.tool_calls) {
                                if (!tc.is_terminal()) continue;
                                const auto def = tools::find(tc.name.value);
                                tools::EffectSet eff = def ? def->effects : tools::EffectSet{};
                                if (const auto* sp = tools::spec::lookup(tc.name.value)) eff = sp->effects;
                                if (eff.has(tools::Effect::Exec)) return true;
                            }
                        return false;
                    }();
                    if (!claim.empty() && !ran_a_command) {
                        claim_gated = true;
                        Message note;
                        note.role = Role::User;
                        note.text =
                            "[xibe] Your answer presents a run (\"" + claim + "\"), but no "
                            "command ran in this session, so that output was never seen. If "
                            "you can run it, run it now and report what it actually prints. "
                            "Otherwise rewrite the answer without output or results you did "
                            "not see, and say plainly that it is a manual trace.";
                        thread.messages.push_back(std::move(note));
                        continue;
                    }
                }
                // It calls the work working, and a program it needed was
                // never found here (#159: "node: not found", then "complete
                // and playable" with bots that could never fire). Once per
                // run: it re-reads the logic and says it only read it.
                if (!unrun_gated && !wrapup_nudged && turns < max_turns
                    && !ctx.cancelled() && !run_reg.cancelled()) {
                    auto text = tools::unrun_work_note(thread.messages, 0, asst.text);
                    if (!text.empty()) {
                        unrun_gated = true;
                        Message note;
                        note.role = Role::User;
                        note.text = std::move(text);
                        thread.messages.push_back(std::move(note));
                        continue;
                    }
                }
                // A headless run that says it gave up while a good part of
                // its clock is left goes back to work, up to three times. Our
                // Terminal-Bench runs stopped like this with 3/4 of the time
                // unused ("The task is not complete. I did not recover the
                // key" at 6 of 30 minutes); an unfinished task scores zero.
                // One that stops on a result it says it never checked goes
                // back too, to find a check (extract-elf: a guessed load base,
                // "could not confirm", at 36 s of 15 minutes).
                const bool unfinished = headless_top && tools::headless::says_unfinished(asst.text);
                const bool unverified = headless_top && !unfinished && !unverified_sent
                                     && tools::headless::says_unverified(asst.text);
                if (headless_top && persists < 3 && !wrapup_nudged && turns < max_turns
                    && !ctx.cancelled() && !run_reg.cancelled()
                    && (unfinished || unverified)) {
                    const auto now_t = std::chrono::steady_clock::now();
                    const auto left = std::chrono::duration_cast<std::chrono::seconds>(
                        run_deadline - now_t);
                    const auto wall_s =
                        std::chrono::duration_cast<std::chrono::seconds>(max_wall_clock);
                    if (tools::headless::worth_persisting(left, wall_s)) {
                        ++persists;
                        unverified_sent = unverified_sent || unverified;
                        Message note;
                        note.role = Role::User;
                        note.text = tools::headless::persist_note(left, wall_s, unverified);
                        thread.messages.push_back(std::move(note));
                        continue;
                    }
                }
                // A headless run's first try at finishing gets the task back
                // with a checklist, once. The common failure in our traces and
                // in every published Terminal-Bench harness write-up is the
                // same: it wrote a solution, reread it, judged it fine and
                // stopped. Terminus-KIRA and LangChain both gate completion
                // like this. Only for a run that changed or ran something and
                // still has the turns and minutes to act on it.
                if (headless_top && !review_gated && !wrapup_nudged && turns < max_turns
                    && std::chrono::steady_clock::now() + std::chrono::minutes(3) < run_deadline
                    && !ctx.cancelled() && !run_reg.cancelled()) {
                    const bool acted = [&] {
                        for (const auto& msg : thread.messages)
                            for (const auto& tc : msg.tool_calls) {
                                if (!tc.is_terminal()) continue;
                                const auto def = tools::find(tc.name.value);
                                tools::EffectSet eff = def ? def->effects : tools::EffectSet{};
                                if (const auto* sp = tools::spec::lookup(tc.name.value)) eff = sp->effects;
                                if (eff.has(tools::Effect::Exec) || eff.has(tools::Effect::WriteFs))
                                    return true;
                            }
                        return false;
                    }();
                    if (acted) {
                        review_gated = true;
                        const bool brief = tools::headless::brief_review(
                            std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - run_started),
                            turns);
                        if (brief) review_draft = thread.messages.back().text;
                        if (stats) stats->light_review = brief;
                        Message note;
                        note.role = Role::User;
                        note.text = tools::headless::completion_review(sreq.prompt, brief);
                        thread.messages.push_back(std::move(note));
                        continue;
                    }
                }
                // The review came back as a bare CONFIRMED: the message it
                // confirmed is the report (the review used to have the model
                // write it again, a third of the wall on a 20 s task).
                if (tools::headless::confirms_review(thread.messages.back().text)) {
                    if (!review_draft.empty()) {
                        thread.messages.back().text = std::exchange(review_draft, {});
                    } else if (std::exchange(review_edited, false) && turns < max_turns
                               && !ctx.cancelled() && !run_reg.cancelled()) {
                        // It edited files and still answered in one word:
                        // the report has to say what it changed.
                        Message note;
                        note.role = Role::User;
                        note.text = "[xibe] You changed files during that check, so your earlier "
                                    "message is out of date. Write the final message in full now: "
                                    "what you changed and how you verified it. No tool calls.";
                        thread.messages.push_back(std::move(note));
                        continue;
                    }
                }
                break;   // final text answer (or nothing left to do)
            }
        }

        // Extract the report. The AUTHORITATIVE report is the text of the
        // FINAL assistant turn — the message the model wrote last, after all
        // its tool work. We do NOT walk backward to the first non-empty text:
        // an agent that explored straight into the turn cap has its last few
        // turns as pure tool calls (empty .text), and a naive reverse-walk
        // would resurrect its turn-1 narration ("I'll start by mapping...")
        // and pass it off as a finished report. That was the real bug: a
        // 24-turn run returning its opening sentence instead of an answer.
        std::string report;
        bool salvaged_stale = false;
        // NO FINAL PROSE because a budget ran out mid-work (turn cap, clock,
        // a cut-off we couldn't recover)? One last completion with NO tools
        // on the wire turns everything the run learned into a report. Without
        // it the parent got an activity log and "may be an early, incomplete
        // note" -- 49 turns of reading, nothing to show for it. Skipped when
        // the run was cancelled or blocked by a hook, when the provider itself
        // is failing (last_error set by a stream error), and for a run that
        // already ended on prose.
        const bool ended_without_prose = thread.messages.empty()
            || thread.messages.back().role != Role::Assistant
            || thread.messages.back().text.empty();
        // The model ended the run itself: its last turn is prose with no tool
        // calls, and it wasn't told to wrap up first. Taken before the forced
        // report below rewrites the thread. A run that does this ON its last
        // allowed turn finished; it did not run out (`xibe run --max-turns 1
        // "say ok"` answered and exited 1). Prose written after the "almost
        // out of turn budget" nudge is the budget talking, not a finish.
        const bool natural_finish = !ended_without_prose
            && thread.messages.back().tool_calls.empty()
            && !wrapup_nudged;
        // A cut-off that ended the run (the third in a row) left last_error
        // set to it; any OTHER last_error is the provider failing, where one
        // more request would fail the same way.
        const bool ended_on_cutoff = cutoffs > 2;
        if (ended_without_prose && !hook_stopped && !ctx.cancelled() && !run_reg.cancelled()
            && (last_error.empty() || ended_on_cutoff)
            && (turns >= max_turns || deadline_hit || ended_on_cutoff || doomed)) {
            // Settle any tool call the last turn left without a result, so
            // the request is well-formed.
            if (!thread.messages.empty() && thread.messages.back().role == Role::Assistant)
                for (auto& tc : thread.messages.back().tool_calls)
                    if (!tc.is_terminal()) {
                        const auto now = std::chrono::steady_clock::now();
                        tc.status = ToolUse::Failed{now, now, "not run: the subagent's budget ran out"};
                    }
            Message ask;
            ask.role = Role::User;
            ask.text =
                "Your budget is used up and tools are no longer available. Write "
                "your FINAL report now, as plain text, from what you already "
                "know: what you changed (files) or found (file:line), what you "
                "verified, and exactly what is left undone and why.";
            thread.messages.push_back(std::move(ask));
            log += "\n  \xe2\x9c\x8e writing the final report";
            live.emit(log);
            bool cwf = false;
            const auto fin = run_one_completion(
                thread, cfg, type, log, live, &run_reg, stats, &cwf, max_turns,
                std::chrono::duration_cast<std::chrono::seconds>(max_wall_clock),
                /*no_tools=*/true);
            if (!fin.ok() && !thread.messages.empty()
                && thread.messages.back().role == Role::Assistant) {
                // Cut at the report's own limit: what it wrote is still the
                // best answer there is, so keep it and say it is cut.
                auto& last = thread.messages.back();
                if (fin.error.value_or("") == kStreamDeadlineCut && !last.text.empty()
                    && last.tool_calls.empty())
                    last.text += "\n\n[report cut off at the time limit]";
                else
                    thread.messages.pop_back();
            }
            // A real report arrived: the run ends on prose, and a cut-off that
            // stopped the tool loop is no longer what the caller needs to
            // hear first. (Turn/clock exhaustion is still flagged below.)
            if (fin.ok() && ended_on_cutoff) last_error.clear();
        }
        if (ctx.on_subagent_done) {
            try { ctx.on_subagent_done(thread); } catch (...) {}
        }
        if (!thread.messages.empty()
            && thread.messages.back().role == Role::Assistant
            && !thread.messages.back().text.empty()) {
            // Clean finish: the model's last act was to write prose.
            report = thread.messages.back().text;
        } else {
            // No final text (ran out of budget mid-tool, or last turn was
            // tool-only). Salvage the most recent EARLIER assistant text as a
            // partial, but mark it stale so the banner below tells the caller
            // this is not a proper final report. Never reach into resumed
            // history: that answer belongs to an earlier run.
            const std::size_t first_new = stats ? stats->history.size() : 0;
            for (std::size_t i = thread.messages.size(); i-- > first_new;) {
                const auto& msg = thread.messages[i];
                if (msg.role == Role::Assistant && !msg.text.empty()) {
                    report = msg.text;
                    salvaged_stale = true;
                    break;
                }
            }
        }

        // Budget exhaustion is a FAILURE MODE even when the last turn
        // happened to produce clean prose. The old gate here was
        // `report.empty() || salvaged_stale`, so an agent that spent every
        // turn and then wrote a tidy "## OUTCOME — Task NOT completed, I made
        // zero edits" fell through all of it: no banner, is_error never set,
        // and the UI rendered a green ✓ DONE over a self-declared failure.
        // Observed exactly that. Treat hitting the cap as a reportable
        // condition in its own right.
        const bool budget_exhausted = (turns >= max_turns && !natural_finish) || deadline_hit;
        if (stats) {
            const bool clean_finish = !report.empty() && !salvaged_stale;
            stats->turns            = turns;
            stats->deadline_hit     = deadline_hit && !natural_finish;
            stats->budget_exhausted = turns >= max_turns && !natural_finish;
            stats->doomed           = doomed;
            stats->doom_kind        = static_cast<int>(doom_why);
            stats->doom_detail      = doom_detail;
            stats->clean_finish     = clean_finish;
            stats->last_error       = last_error;
            if (ctx.cancelled() || run_reg.cancelled()) stats->cancelled = true;
            stats->answer = report;
            stats->final_thread = thread;
        }

        if (report.empty() || salvaged_stale) {
            std::string why;
            if (!last_error.empty())
                why = "[subagent failed: " + last_error + "]";
            else if (hook_stopped)
                why = "[subagent stopped by a hook (continue:false)]";
            else if (doomed && doom_why == DoomWhy::Environment)
                why = "[subagent stopped: commands could not be started in this "
                      "environment (" + doom_detail + ")]";
            else if (doomed && doom_why == DoomWhy::Repeating)
                why = "[subagent stopped: it kept repeating the same successful "
                      "call without writing an answer]";
            else if (doomed)
                why = "[subagent stopped: the same tool call kept failing after "
                      "a warning]";
            else if (deadline_hit)
                // Named separately from the turn cap on purpose: "out of
                // time" and "out of turns" point at different causes (a slow
                // or stalling backend vs a task too big for the budget) and
                // the reader can only act on the difference if we say which.
                why = "[subagent hit its wall-clock limit without producing a "
                      "final report \xe2\x80\x94 the summary below is incomplete]";
            else if (budget_exhausted)
                why = "[subagent hit its turn budget without producing a final "
                      "report \xe2\x80\x94 the summary below is incomplete]";
            else
                why = "[subagent finished without a final text report]";
            // The activity feed goes to the PARENT model, which pays context
            // for every line: the last dozen steps say where the run was; the
            // whole log (a ⚙ and a ✓ line per call, 100+ lines for a long run)
            // only crowded out the parent's own work.
            std::string tail_log;
            {
                constexpr int kKeepLines = 12;
                std::size_t at = log.size();
                int n = 0;
                while (at > 0 && n <= kKeepLines) {
                    at = log.rfind('\n', at - 1);
                    if (at == std::string::npos) { at = 0; break; }
                    ++n;
                }
                tail_log = (at > 0 ? std::string{"  \xe2\x8b\xaf\n"} : std::string{})
                         + log.substr(at == 0 ? 0 : at + 1);
            }
            if (salvaged_stale) {
                // We have partial prose from an earlier turn: surface the
                // banner, then the salvaged text, then the activity log.
                report = why + "\n\nLast text the subagent produced (may be an "
                             "early, incomplete note):\n" + report
                       + (tail_log.empty() ? std::string{}
                                           : "\n\nLast steps:\n" + tail_log);
            } else {
                report = tail_log.empty() ? why : (why + "\n\nLast steps:\n" + tail_log);
            }
            // A bare error (no salvageable report) propagates as an error so
            // the shell tags the tool_result is_error.
            if (!last_error.empty()) is_error = true;
            // Neither a doom-loop abort nor an exhausted budget produced the
            // work that was asked for. Both are failures; say so.
            if (doomed || budget_exhausted) is_error = true;
        } else if (budget_exhausted) {
            // Ran out of budget but signed off cleanly. The prose is worth
            // keeping — it is the agent's own account of how far it got — but
            // it must not be mistaken for success by the caller or the UI.
            //
            // Says WHICH budget for the same reason the empty-report branch
            // above does. A run stopped by the clock while it happened to be
            // writing prose used to land here and be labelled "turn budget",
            // pointing whoever read it at the wrong fix.
            report = (deadline_hit
                          ? "[subagent hit its wall-clock limit \xe2\x80\x94 the task "
                            "may be incomplete; verify before relying on it]"
                          : "[subagent hit its turn budget \xe2\x80\x94 the task may "
                            "be incomplete; verify before relying on it]")
                   + std::string{"\n\n"} + report;
            is_error = true;
        }

        // A subagent that NARRATES its own failure must not be reported as a
        // success. The model is the authority on whether it did the work, and
        // when it says it didn't, believing the exit path over the text is how
        // a "zero edits made" report ends up rendered as ✓ DONE.
        if (!is_error && subagent_self_reported_failure(report)) {
            is_error = true;
        }

        std::ostringstream out;
        out << "Subagent report (" << type.name << ", " << turns << " turn"
            << (turns == 1 ? "" : "s");
        if (stats && stats->tool_calls > 0)
            out << ", " << stats->tool_calls << (stats->tool_calls == 1 ? " tool" : " tools");
        out << "):\n";
        if (!type.mode_note.empty())
            out << "tools: " << type.mode_note << "\n";
        // What the parent needs before it reads a word of the report: did it
        // finish, and how to continue it if not.
        if (stats && !stats->session_id.empty()) {
            std::string why;
            if (!last_error.empty())                        why = "provider error";
            else if (deadline_hit)                          why = "time limit";
            else if (budget_exhausted)                      why = "turn limit";
            else if (doomed)                                why = "stopped by the loop guard";
            else if (hook_stopped)                          why = "stopped by a hook";
            else if (ctx.cancelled() || run_reg.cancelled()) why = "cancelled";
            else if (is_error)                              why = "it reports the task incomplete";
            out << "outcome: " << (why.empty() ? std::string{"complete"} : "partial (" + why + ")")
                << "\nsession_id: " << stats->session_id;
            if (!stats->model.empty()) {
                out << "\nmodel: " << stats->model;
                if (!stats->model_source.empty()) out << " (" << stats->model_source << ")";
            }
            out << "\n";
            if (!why.empty() && why != "cancelled")
                out << "To finish it, call task with this session_id and say only what "
                       "remains; it keeps everything it has done.\n";
        }
        out << "\n" << report;
        return out.str();
    }
};

} // namespace

void install_host_backends(::mcp::tools::HostServices& svc) {
    svc.memory    = std::make_shared<XibeMemoryStore>();
    svc.skills    = std::make_shared<XibeSkillResolver>();
    svc.retriever = std::make_shared<XibeDocRetriever>();
    svc.code_retriever = std::make_shared<XibeCodeRetriever>();
    svc.subagent  = std::make_shared<XibeSubagentRunner>();
    // svc.todo intentionally left null: the mcp todo shell renders identical
    // text to the native tool with no host state needed, and xibe's TUI
    // parses the rendered text — there is no structured sink to feed.
}

bool is_known_agent_type(std::string_view name) {
    // resolve_agent_type() answers with `general` for anything it doesn't
    // recognise, so "did it match" has to be asked by IDENTITY, not by
    // whether a result came back. Comparing the returned name to the
    // requested one is exactly that question, and it stays correct as
    // built-ins and user agents come and go because it reuses the same
    // resolver rather than a second copy of the list.
    if (name.empty()) return false;
    return resolve_agent_type(name)->name == name;
}

std::string known_agent_types() {
    std::string out;
    for (std::string_view n :
         {"general", "explorer", "reviewer", "tester", "coder"}) {
        if (!out.empty()) out += ", ";
        out.append(n);
    }
    // User-defined roles are real answers to --agent, so a user who wrote
    // one should see it listed rather than be told their own agent is
    // invalid-looking.
    try {
        for (const auto& ua : user_agents()->types) {
            out += ", ";
            out += ua->name;
        }
    } catch (...) {
        // Listing user agents is a nicety; never fail an error message.
    }
    return out;
}

std::string_view status_name(OneShotResult::Status s) noexcept {
    using S = OneShotResult::Status;
    switch (s) {
        case S::Ok:            return "ok";
        case S::Failed:        return "failed";
        case S::TurnLimit:     return "turn_limit";
        case S::Timeout:       return "timeout";
        case S::ProviderError: return "provider_error";
        case S::Cancelled:     return "cancelled";
        case S::Unavailable:   return "unavailable";
        case S::NotFound:      return "not_found";
        case S::ContextFull:   return "context_full";
    }
    return "failed";
}

OneShotResult run_one_shot(const maya::unlocked& cap, const OneShotOptions& opts) {
    // Same loop as the task tool, driven from main() at depth 0.
    using S = OneShotResult::Status;
    const auto t0 = std::chrono::steady_clock::now();
    OneShotResult out;
    out.agent = opts.agent_type.empty() ? "general" : opts.agent_type;

    CallContext ctx;
    // `xibe run` drives the subagent loop straight from main(), not via
    // DynamicDispatch, so nothing else sets the capability. Without it every
    // provider/auth callback throws "tool callback outside a dispatched call"
    // and the process aborts before the first request. `ctx` lives on this
    // frame, on main's thread, inside the call that proved `cap`.
    ctx.cap.set(std::addressof(cap));
    if (opts.cancel.stop_possible()) ctx.cancel.push_back(opts.cancel);
    mt::Call top{};
    const HostCall host{&ctx, nullptr};
    top.host = &host;

    XibeSubagentRunner runner;
    if (auto why = runner.unavailable_reason(top); !why.empty()) {
        out.status = S::Unavailable;
        out.error  = std::move(why);
        return out;
    }
    RunStats st;
    st.max_turns  = opts.max_turns;
    if (opts.timeout.count() > 0) st.wall = opts.timeout;
    st.read_only  = opts.read_only;
    st.no_network = opts.no_network;
    st.events     = opts.events;
    st.headless   = true;
    st.observer   = opts.observer;
    if (!opts.effort.empty()) st.effort = effort_from_wire(opts.effort);

    // --resume: continue a saved run (threads/runs/, kept out of the thread
    // list), or one of your threads by id. "last" is the newest run; with no
    // run saved yet it is the newest thread, as it was before runs moved out.
    Thread prior;
    bool in_list = false;   // resumed from the thread list: save it back there
    if (!opts.resume.empty()) {
        const Io io = IoAccess::grant();
        std::optional<Thread> got;
        if (opts.resume == "last") {
            got = persistence::load_newest_run_thread(io);
            if (!got) {
                auto all = persistence::load_all_threads(io, cap);
                auto newest = std::max_element(all.begin(), all.end(),
                    [](const Thread& a, const Thread& b) { return a.updated_at < b.updated_at; });
                if (newest != all.end()) {
                    got = persistence::load_thread_by_id(io, cap, newest->id);
                    in_list = got.has_value();
                }
            }
        } else if (is_safe_file_id(opts.resume)) {
            got = persistence::load_run_thread(io, ThreadId{opts.resume});
            if (!got) {
                got = persistence::load_thread_by_id(io, cap, ThreadId{opts.resume});
                in_list = got.has_value();
            }
        }
        if (!got) {
            out.status = S::NotFound;
            out.error  = opts.resume == "last" ? "no saved thread to resume"
                                                : "no thread with id " + opts.resume;
            return out;
        }
        prior = std::move(*got);
        st.history = prior.messages;
        std::vector<std::string> transcripts;
        for (const auto& msg : prior.messages)
            if (msg.fork_note && !msg.fork_transcript.empty())
                transcripts.push_back(msg.fork_transcript);
        if (!transcripts.empty())
            ::xibe::tools::util::allow_fork_transcripts(
                IoAccess::grant(), persistence::threads_dir(), transcripts);
    }

    // One id for the run: the gateway session id (#118) and the id the
    // thread is saved under. A resumed run keeps its thread's.
    const bool fresh = prior.id.value.empty();
    if (fresh) prior.id = persistence::new_id();
    ctx.conversation = prior.id.value;
    out.session_id   = prior.id.value;
    // #59: the same setting as the TUI. The run loop names each turn's own
    // model, so this only switches it on.
    try {
        if (persistence::load_settings(IoAccess::grant()).commit_attribution)
            ctx.commit_trailers = {attribution_trailer({})};
    } catch (...) { /* unreadable settings: commits stay plain */ }

    mt::SubagentRequest sreq;
    sreq.prompt     = opts.prompt;
    sreq.agent_type = out.agent;
    bool is_error = false;
    std::string report = runner.run_with_stats(top, sreq, is_error, &st);

    // Save what happened so it can be resumed. A run that never reached the
    // model has nothing new to keep. A new run goes to threads/runs/, out of
    // the thread list; one of your threads continued here stays yours.
    if ((opts.save || !opts.resume.empty())
        && st.final_thread.messages.size() > st.history.size()) {
        Thread t = std::move(prior);
        if (fresh) {
            t.title      = persistence::title_from_first_message(opts.prompt);
            t.created_at = std::chrono::system_clock::now();
        }
        t.messages   = std::move(st.final_thread.messages);
        t.updated_at = std::chrono::system_clock::now();
        bool saved = true;
        if (in_list) persistence::save_thread(IoAccess::grant(), cap, t);
        else saved = persistence::save_run_thread(IoAccess::grant(), t);
        if (saved) out.thread_id = t.id.value;
    }

    out.model         = st.model;
    out.turns         = st.turns;
    out.tool_calls    = st.tool_calls;
    out.tool_errors   = st.tool_errors;
    out.input_tokens  = st.input_tokens;
    out.output_tokens = st.output_tokens;
    out.last_input_tokens = st.last_input_tokens;
    out.context_window    = st.context_window;
    out.cache_read_tokens     = st.cache_read_tokens;
    out.cache_creation_tokens = st.cache_creation_tokens;
    out.api_ms                = st.api_ms;
    out.text          = st.answer;
    out.duration_ms   = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count();

    // Most specific cause first: a cancel shows up as an error too.
    if (st.cancelled || opts.cancel.stop_requested()) {
        out.status = S::Cancelled;
        out.error  = "cancelled";
    } else if (st.deadline_hit) {
        out.status = S::Timeout;
        out.error  = "hit the time limit before finishing";
    } else if (st.context_full) {
        out.status = S::ContextFull;
        out.error  = "context window full";
        if (st.context_window > 0)
            out.error += " (" + std::to_string(st.context_window) + " tokens"
                       + (st.last_input_tokens > 0
                              ? ", last prompt " + std::to_string(st.last_input_tokens)
                              : std::string{})
                       + ")";
        if (!st.last_error.empty()
            && st.last_error.rfind("context window full", 0) != 0)
            out.error += ": " + st.last_error;
        out.error += ". give the model a bigger context, or a smaller task";
    } else if (!st.last_error.empty()) {
        out.status = S::ProviderError;
        out.error  = st.last_error;
    } else if (st.budget_exhausted) {
        out.status = S::TurnLimit;
        out.error  = "hit the turn limit (" + std::to_string(st.turns) + ") before finishing";
    } else if (st.doomed && st.doom_kind == 2 && st.clean_finish) {
        // It kept re-running a call that already worked (the usual shape:
        // the task is done and the model keeps verifying), was stopped, and
        // then wrote its answer. That is a finished task with a clumsy exit,
        // not a failure; the exit code says so and the note says what
        // happened.
        out.status = S::Ok;
    } else if (st.doomed && st.doom_kind == 3) {
        out.status = S::Failed;
        out.error  = "commands could not be started in this environment"
                   + (st.doom_detail.empty() ? std::string{} : ": " + st.doom_detail);
    } else if (st.doomed && st.doom_kind == 2) {
        out.status = S::Failed;
        out.error  = "kept repeating the same tool call without answering";
    } else if (st.doomed) {
        out.status = S::Failed;
        out.error  = "the same tool call kept failing after a warning";
    } else if (is_error) {
        out.status = S::Failed;
        out.error  = "the agent said it did not finish the task (after "
                   + std::to_string(st.turns) + " turns, "
                   + std::to_string(st.tool_errors) + " of "
                   + std::to_string(st.tool_calls) + " tool calls failed); its last "
                     "message is on stdout";
    } else if (out.text.empty()) {
        // Not an error by the runner's rules, but a script gets nothing.
        out.status = S::Failed;
        out.error  = "finished without a text answer";
    }
    // A run that never got into the loop (bad config) only has the report.
    if (!out.ok() && out.error.empty()) out.error = report;
    return out;
}

// ── Proactive retrieval (SOTA active-RAG / FLARE / Self-RAG) ────────────
namespace {

// TRUE when the memory record behind `mem_path` is ALREADY rendered in the
// system prompt's <learned-memory> block —
// injecting it again via <retrieved-context> would spend context tokens on
// bytes the model can already see. Asks prefill for the ids a prompt with
// `shown` sections shows (the one selection rule) and caches the set,
// invalidated by the same (size,mtime) stat the RAG epoch uses.
bool memory_fact_in_prompt_(const std::string& mem_path, prefill::SectionSet shown) {
    // The index stores memory as "memory://<id>" and split_uri hands back
    // "<id>"; a "<scope>/<id>" form keeps working too.
    const auto slash = mem_path.rfind('/');
    const std::string id = slash == std::string::npos ? mem_path : mem_path.substr(slash + 1);
    if (id.empty()) return false;

    struct PromptIds { std::uint64_t stamp = ~0ULL; std::unordered_set<std::string> ids; };
    // Replaced whole when the memory files change: a snapshot, no lock.
    static maya::snapshot<PromptIds> cache;

    std::uint64_t now_stamp = 1469598103934665603ULL;
    auto mix = [&now_stamp](std::uint64_t v) {
        now_stamp = (now_stamp ^ v) * 1099511628211ULL;
    };
    for (auto scope : {memory::Scope::User, memory::Scope::Project}) {
        std::error_code ec;
        auto p = memory::path_for(scope);
        if (p.empty()) continue;
        mix(static_cast<std::uint64_t>(
            fs::exists(p, ec) ? fs::file_size(p, ec) : 0));
        auto t = fs::last_write_time(p, ec);
        mix(ec ? 0ULL
               : static_cast<std::uint64_t>(t.time_since_epoch().count()));
    }

    // The sections are part of the key: the same files show no fact at all
    // when the prompt leaves learned memory out.
    mix(shown.has(prefill::Section::LearnedMemory) ? 1ULL : 0ULL);

    // Fresh: answer from the cache. Stale: reload outside the lock.
    if (const auto c = cache.load(); c->stamp == now_stamp) return c->ids.count(id) > 0;

    std::unordered_set<std::string> ids;
    for (auto& i : prefill::learned_ids_in_prompt(shown)) ids.insert(std::move(i));
    const bool in = ids.count(id) > 0;
    cache.store(PromptIds{now_stamp, std::move(ids)});
    return in;
}

// Cross-turn de-duplication for PROACTIVE injection: a passage a block in
// THIS thread's wire view already carries is not injected again. The caller
// derives the set from the thread (proactive_seen_keys), so it is per thread,
// forgets what a compaction summarised away, and holds no global state: an
// abandoned worker, a new thread or a thread switch cannot leak into it.
bool proactive_seen_(const std::unordered_set<std::string>& seen, const std::string& key) {
    return seen.contains(key);
}

} // namespace

// Runs the SAME XibeDocRetriever the search_docs tool uses, but out of
// band — before the model sees the turn — and only surfaces its result when
// confidence clears a HIGH bar (higher than the tool's LOW floor: we're
// spending the user's context-window tokens unprompted, so the hit must be
// Read the confidence bar for UNPROMPTED injection. The tool's LOW floor is
// 0.25; we inject only well above it. Tunable via XIBE_RAG_PROACTIVE_MIN.
namespace {
double proactive_min_conf_() {
    // The confidence is now CRAG's CALIBRATED relevance grade (a real
    // model-free evaluator), not the old raw fusion score. CRAG grades a
    // genuinely-relevant retrieval in the ~0.3–0.6 band, so the unprompted
    // injection bar defaults to 0.35 — high enough to skip noise, low enough
    // that a solidly-relevant hit reaches the model.
    //
    // Source of truth is the retriever's LIVE config (which folds in the
    // persisted RAG picker settings). An explicit XIBE_RAG_PROACTIVE_MIN
    // still wins so a shell override is honoured for a one-off run.
    double min_conf = 0.35;
    try { min_conf = shared_retriever().snapshot_config().proactive_min_conf; }
    catch (...) { /* keep default */ }
    if (const char* mc = std::getenv("XIBE_RAG_PROACTIVE_MIN"); mc && mc[0]) {
        // Any non-negative value is honoured; a bar above 1.0 is a
        // legitimate "never inject" switch (confidence is clamped to [0,1]).
        if (const auto v = ::xibe::util::parse_num<double>(mc); v && *v >= 0) min_conf = *v;
    }
    return min_conf;
}

// The corpus-side bar for proactive injection (see run_proactive_funnel_).
// 0.35 of the most the question could score, from rag-cpp's measurements on a
// real history: 157 of 160 past injections fall under it. Env overrides are
// for a one-off run; 0 turns the bar off.
double proactive_min_support_() {
    const auto d = ::xibe::util::env_num<double>("XIBE_RAG_PROACTIVE_SUPPORT");
    return (d && *d >= 0) ? *d : 0.35;
}

std::size_t proactive_min_terms_() {
    return ::xibe::util::env_num<std::size_t>("XIBE_RAG_PROACTIVE_TERMS").value_or(3);
}

// The proactive retrieval funnel body: run the retriever, gate on confidence,
// skip passages `seen` (already on this thread's wire), build the v2
// <retrieved-context> block. Pure in its inputs: no dedup state to commit.
// Never throws (best-effort).
std::optional<ProactiveHit>
run_proactive_funnel_(const std::string& query, prefill::SectionSet shown, int k,
                      double min_conf, const std::unordered_set<std::string>& seen) {
  try {
    mt::DocQuery q;
    q.query = query;
    q.k     = k > 0 ? k : 3;
    std::string mode, err;
    // Proactive retrieval is explicit opt-in and already runs on an isolated
    // worker, so use the complete index once. The old cold-index shortcut could
    // silently search only skills/memory and miss the document that triggered
    // the knowledge-shaped query.
    XibeDocRetriever::Coverage cov;
    auto passages = XibeDocRetriever::retrieve_with_coverage(q, mode, err, cov);
    if (!err.empty() || passages.empty()) return std::nullopt;

    // Does the corpus answer this question at all? The confidence below is
    // normalized per query, so its top hit sits near 1 for ANY query (all 160
    // injections in one user's history scored 0.90-0.96). lexical_support is
    // the best BM25 score over the most the query could score, on the same
    // scale for every corpus. Short questions are skipped: with one or two
    // terms a single common word can carry the ratio. Unmeasured: don't inject.
    if (cov.query_terms < proactive_min_terms_()
        || cov.support < proactive_min_support_())
        return std::nullopt;

    // Recover the confidence the pipeline computed (mode carries
    // ", confidence 0.NN"). If we can't parse it, be conservative and
    // don't inject.
    double conf = -1.0;
    if (auto p = mode.find("confidence "); p != std::string::npos) {
        const std::string_view rest = std::string_view{mode}.substr(p + 11);
        const auto end = rest.find_first_not_of("0123456789.");
        conf = ::xibe::util::parse_num<double>(rest.substr(0, end)).value_or(-1.0);
    }
    if (conf < min_conf) return std::nullopt;

    // Candidate passages in rank order, each with its cross-turn dedup key.
    namespace rc = ::xibe::retrieved_context;
    std::vector<rc::Passage> candidates;
    std::vector<std::string> candidate_keys;
    // F7 measurement: what the cross-turn dedup holds back (key@rank).
    std::string held;
    int held_n = 0, mem_skip = 0, rank = -1;
    for (const auto& p : passages) {
        ++rank;
        // CONTEXT-ECONOMY: memory facts already rendered in the system
        // prompt's <learned-memory> block would be pure double-spend —
        // the model can see them. Drop a memory passage only when the
        // prompt this turn is sent with shows its record. (Docs/skills/MCP
        // passages are never in the system prompt — always kept.)
        if (p.source == "memory" && memory_fact_in_prompt_(p.path, shown)) {
            ++mem_skip;
            continue;
        }

        // An unknown source has no provenance the block can state honestly.
        const std::string tag = p.source.empty() ? std::string{"docs"} : p.source;
        const auto source = rc::equiv::string_to_source(tag);
        if (!source) {
            ::xibe::util::dbglog("proactive.unknown_source", tag);
            continue;
        }

        // CROSS-TURN DEDUP: don't re-inject a passage a block on this
        // thread's wire already carries — context spend for zero new signal.
        // Keyed exactly as seen_keys reads a stored block back.
        rc::Passage cand{*source, p.path, p.line_start, p.text};
        std::string key = rc::passage_key(rc::normalise(cand));
        if (proactive_seen_(seen, key)) {
            held += (held_n++ ? "," : "") + key + "@" + std::to_string(rank);
            continue;
        }
        candidates.push_back(std::move(cand));
        candidate_keys.push_back(std::move(key));
    }
    // One line per retrieval that reaches the dedup, whether or not a block
    // is sent. q is FNV-1a of the probe, to join the line to its thread
    // offline; '~' marks a passage cut by the cap.
    const auto log_funnel = [&](std::span<const rc::Passage> kept, std::size_t cap,
                                std::size_t bytes) {
        std::uint64_t h = 14695981039346656037ULL;
        for (const char c : query) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
        std::string sent;
        int cut = 0;
        for (std::size_t i = 0; i < kept.size(); ++i) {
            const bool whole = kept[i].text == candidates[i].text;
            cut += whole ? 0 : 1;
            sent += (i ? "," : "") + candidate_keys[i] + (whole ? "" : "~");
        }
        AGT_LOG(Rag, Info, "proactive.funnel",
                "q={:016x} conf={:.2f} cap={} retrieved={} mem_skip={} held_n={} cand={} sent_n={} cut={} "
                "bytes={} held=[{}] sent=[{}]",
                h, conf, cap, passages.size(), mem_skip, held_n, candidates.size(), kept.size(), cut,
                bytes, held, sent);
    };
    if (candidates.empty()) {   // everything deduped away
        log_funnel({}, 0, 0);
        return std::nullopt;
    }

    // Independent ceiling on UNPROMPTED spend. The user didn't ask for this
    // block, so it must stay cheap even when the retriever returns rich
    // passages. Cap the whole assembled block; default ~6KiB (~1.5k tok),
    // roughly half the on-demand tool budget. Tunable via
    // XIBE_RAG_PROACTIVE_BYTES.
    std::size_t cap = 6 * 1024;
    try {
        int cfg_bytes = shared_retriever().snapshot_config().proactive_bytes;
        if (cfg_bytes > 0)
            cap = std::clamp<std::size_t>(static_cast<std::size_t>(cfg_bytes),
                                          1024, 32 * 1024);
    } catch (...) {}
    cap = ::xibe::util::env_num<std::size_t>("XIBE_RAG_PROACTIVE_BYTES",
                                                cap, 1024, 32 * 1024);

    // Whole passages while they fit, then at most one fragment. Only whole
    // passages count as seen: a fragment may come back in full next time.
    const auto kept = rc::fit(candidates, cap);
    if (kept.empty()) {
        log_funnel({}, cap, 0);
        return std::nullopt;
    }
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < kept.size(); ++i)
        if (kept[i].text == candidates[i].text) keys.push_back(candidate_keys[i]);
    const int n = static_cast<int>(kept.size());
    std::string block = rc::render(kept);
    log_funnel(kept, cap, block.size());
    return ProactiveHit{std::move(block), conf, n, std::move(keys)};
  } catch (...) {
    return std::nullopt;   // proactive retrieval is best-effort, never fatal
  }
}
} // namespace

// Compatibility entry point: one funnel run.
std::optional<ProactiveHit> proactive_retrieve(const std::string& query,
                                               prefill::SectionSet shown, int k,
                                               const std::unordered_set<std::string>& seen) {
    return proactive_retrieve_blocking(query, shown, k, seen);
}

// Full funnel for the isolated worker owned by the app.
std::optional<ProactiveHit>
proactive_retrieve_blocking(const std::string& query, prefill::SectionSet shown, int k,
                            const std::unordered_set<std::string>& seen) {
    return run_proactive_funnel_(query, shown, k, proactive_min_conf_(), seen);
}

namespace subagent {
// Provenance query for the task card (declared in subagent.hpp). Resolves the
// type through the SAME lookup the runner uses, then maps its origin to a
// stable label. Unknown → "builtin" (no tag shown). Defined at end-of-TU so
// it doesn't shadow the subagent::current() calls used earlier in the file.
std::string_view agent_origin(Io, std::string_view name) noexcept {
    const ResolvedAgent r = resolve_agent_type(name);
    switch (r->origin) {
        case AgentOrigin::User:    return "user";
        case AgentOrigin::Project: return "project";
        case AgentOrigin::Builtin: break;
    }
    return "builtin";
}

bool agent_tool_allowed(Io, std::string_view name, std::string_view tool) {
    const ResolvedAgent r = resolve_agent_type(name);
    const auto def = tools::find(std::string{tool});
    return def && subagent_tool_allowed(*def, *r, nullptr);
}
}  // namespace subagent

} // namespace xibe::tools
