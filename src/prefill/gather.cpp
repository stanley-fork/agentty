// xibe::prefill::gather - reads the world compose() needs. See gather.hpp.

#include "xibe/prefill/gather.hpp"

#include "xibe/prefill/user_files.hpp"
#include "xibe/tool/memory_store.hpp"
#include "xibe/tool/skills.hpp"
#include "xibe/tool/util/fs_helpers.hpp"   // workspace_root / project_root: AGENTS.md anchor and walk start
#include "xibe/tool/util/sandbox.hpp"      // is_active / config_snapshot / degraded_walls
#include "xibe/util/dbglog.hpp"

#include <maya/core/target.hpp>   // MAYA_OS_WINDOWS: localtime_s
#include <maya/runtime.hpp>
#include <algorithm>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>

namespace xibe::prefill {

namespace {

// The user's instruction files are read on every turn (up to six of them,
// each capped at 64 KiB): sub-millisecond on a local SSD, 30-100 ms on an
// NFS home. They rarely change mid-session, so the body is cached by path and
// mtime: one stat per file when nothing changed. Bounded by the handful of
// paths read here. A lock-free snapshot: the prompt is built on the stream
// worker and needs no capability.
[[nodiscard]] std::string read_memory_cached(const std::filesystem::path& p) {
    // Keyed on plain values (path string, mtime ticks) so they cross into
    // guarded<T> as Sendable arguments.
    struct Entry {
        std::int64_t mtime = 0;
        std::string  content;
    };
    using Cache = std::unordered_map<std::string, Entry>;
    static maya::snapshot<Cache> cache;

    std::string     key = p.string();
    std::error_code ec;
    const auto      mt = std::filesystem::last_write_time(p, ec);

    if (ec) {
        // Missing or unreadable: drop the entry so a re-creation is seen.
        if (cache.load()->contains(key))
            (void)cache.update([](const Cache& old, const std::string& k) {
                Cache c = old;
                c.erase(k);
                return c;
            }, std::move(key));
        return {};
    }
    const std::int64_t now_mtime = mt.time_since_epoch().count();

    {
        const auto c = cache.load();
        auto it = c->find(key);
        if (it != c->end() && it->second.mtime == now_mtime) return it->second.content;
    }

    // Read with nothing held, so a slow NFS read does not block other paths.
    std::string body = read_capped_file(p);
    (void)cache.update([](const Cache& old, const std::string& k, const Entry& e) {
        Cache c = old;
        c[k] = e;
        return c;
    }, std::move(key), Entry{now_mtime, body});
    return body;
}

// One scope's records, pared to the prompt's byte budget by select_for_prompt
// (pinned first, then by hits and recency); the rest stay on disk.
[[nodiscard]] tools::memory::PromptSelection select(std::vector<tools::memory::Record> rs) {
    if (rs.empty()) return {};
    return tools::memory::select_for_prompt(std::move(rs));
}

[[nodiscard]] LearnedMemory learned_of(std::vector<tools::memory::Record> rs) {
    auto picked = select(std::move(rs));
    LearnedMemory out;
    out.dropped = picked.dropped;
    out.lines.reserve(picked.records.size());
    for (const auto& r : picked.records) out.lines.push_back(tools::memory::render_for_prompt(r));
    return out;
}

// Today's local date for the <environment> block, e.g. "2026-12-21
// (Monday)". Models otherwise guess from their training cutoff: "latest"
// versions, changelog dates and copyright years all come out a year or two
// behind. "" if the clock can't be read.
[[nodiscard]] std::string local_date() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if MAYA_OS_WINDOWS
    if (localtime_s(&tm, &t) != 0) return {};
#else
    if (!localtime_r(&t, &tm)) return {};
#endif
    char buf[40];
    if (std::strftime(buf, sizeof buf, "%Y-%m-%d (%A)", &tm) == 0) return {};
    return buf;
}

// current_path().string() narrows a wide Windows path through the ANSI code
// page, so a non-ASCII path would poison the prompt's UTF-8; u8string() does
// not. A cwd that cannot be read is left out rather than failing the turn.
[[nodiscard]] std::string cwd_utf8() {
    try {   // totality-exception: current_path throws filesystem_error
        auto u8 = std::filesystem::current_path().u8string();
        return {reinterpret_cast<const char*>(u8.data()), u8.size()};
    } catch (const std::exception& e) {
        util::dbglog("prefill.gather.cwd", e.what());
    } catch (...) {
        util::dbglog("prefill.gather.cwd", "non-std exception");
    }
    return {};
}

[[nodiscard]] std::optional<SandboxFacts> sandbox_facts() {
    namespace sb = tools::util::sandbox;
    if (!sb::is_active()) return std::nullopt;
    const auto cfg = sb::config_snapshot();
    SandboxFacts f;
    f.net_mode = cfg->net_mode;
    f.allow_hosts = cfg->allow_hosts;
    for (const auto& w : sb::degraded_walls()) f.host_limits.push_back(sb::degraded_meaning(w));
    if (sb::host_signs_commits())
        f.host_limits.emplace_back(
            "git commits are signed here (commit.gpgsign) and the signing key is masked "
            "in the sandbox, so `git commit` fails with a key or gpg error. Don't add "
            "--no-gpg-sign or change the config yourself: say so, and let the user "
            "commit from their own terminal or tell you unsigned commits are fine");
    f.per_command_tmp = sb::per_command_tmp();
    f.toolchain_caches = sb::toolchain_caches_on();
    return f;
}

} // namespace

Inputs gather(Io io, SectionSet on) {
    using S = Section;
    Inputs in;
    if (on.has(S::Environment)) {
        in.cwd = cwd_utf8();
        in.date = local_date();
        if (on.has(S::SandboxStanza)) in.sandbox = sandbox_facts();
    }
    if (on.has(S::AgentsMd))
        in.agents_md = read_agents_md(tools::util::workspace_root(), tools::util::project_root(),
                                      resolve_global_agents_md(&read_memory_cached), &read_memory_cached);
    if (on.has(S::ClaudeMd)) {
        // Same paths as Claude Code: ~/.claude/CLAUDE.md, ./CLAUDE.md with
        // ./.claude/CLAUDE.md, and ./CLAUDE.local.md.
        const auto user_path = resolve_user_claude_md();
        in.claude_user = user_path.empty() ? std::string{} : read_memory_cached(user_path);
        in.claude_project = join_project_claude_md(
            read_memory_cached(std::filesystem::path{kProjectClaudeMd[0]}),
            read_memory_cached(std::filesystem::path{kProjectClaudeMd[1]}));
        in.claude_local = read_memory_cached(std::filesystem::path{"CLAUDE.local.md"});
    }
    if (on.has(S::LearnedMemory)) {
        in.learned_user    = learned_of(tools::memory::load_recent_user());
        in.learned_project = learned_of(tools::memory::load_recent_project());
    }
    if (on.has(S::Skills)) in.skills = tools::skills::catalog_block(io);
    return in;
}

Inputs gather_pinned(Io io, SectionSet on, std::string_view pin_key) {
    if (pin_key.empty()) return gather(io, on);
    struct Pinned {
        SectionSet    on;
        Inputs        in;
        std::uint64_t seq = 0;   // newer = larger; the oldest goes first
    };
    using Pins = std::unordered_map<std::string, Pinned>;
    static maya::snapshot<Pins> pins;

    std::string key{pin_key};
    {
        const auto p = pins.load();
        if (auto it = p->find(key); it != p->end() && it->second.on == on) return it->second.in;
    }
    Inputs in = gather(io, on);
    (void)pins.update([](const Pins& old, const std::string& k, const Pinned& e) {
        Pins p = old;
        std::uint64_t newest = 0;
        for (const auto& [_, v] : p) newest = std::max(newest, v.seq);
        auto& slot = p[k];
        slot = e;
        slot.seq = newest + 1;
        while (p.size() > kMaxPinned) {
            auto oldest = p.begin();
            for (auto it = p.begin(); it != p.end(); ++it)
                if (it->second.seq < oldest->second.seq) oldest = it;
            p.erase(oldest);
        }
        return p;
    }, std::move(key), Pinned{on, in, 0});
    return in;
}

std::vector<std::string> learned_ids_in_prompt(SectionSet shown) {
    std::vector<std::string> ids;
    if (!shown.has(Section::LearnedMemory)) return ids;
    for (auto load : {&tools::memory::load_recent_user, &tools::memory::load_recent_project})
        for (const auto& r : select(load()).records) ids.push_back(r.id);
    return ids;
}

std::string default_system_prompt(Io io, bool lean, const Reach& reach) {
    Composition c = lean ? Composition{Identity::Xibe, kLeanSections, {}}
                         : Composition{default_config().identity, default_config().sections, {}};
    c.reach = reach;
    return compose(c, gather(io, c.sections));
}

std::string system_prompt_with_overlay(Io io, std::string_view provider_id, bool lean,
                                       const Reach& reach) {
    return with_overlay(default_system_prompt(io, lean, reach), provider_id);
}

} // namespace xibe::prefill
