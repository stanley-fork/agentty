#pragma once
// The Agents panel's view of the registry snapshot (Domain::agents): the
// row order and the counts. Shared by the reducer (cursor moves) and the
// view (rows, the composer chip), so the two can never disagree about which
// agent is "the next one down".

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "xibe/tool/agent_jobs.hpp"
#include "xibe/tool/bg_jobs.hpp"

namespace xibe::ui::panel::agents {

using Info  = tools::agent_jobs::Info;
using State = tools::agent_jobs::State;

[[nodiscard]] inline const Info* find(const std::vector<Info>& all, std::string_view id);

// Running first, oldest first: a new run joins the bottom, so the rows you
// are looking at never jump. Then finished runs, newest first. An agent's
// own subagents follow it, indented (a tree, like the calls nest).
[[nodiscard]] inline std::vector<const Info*> ordered(const std::vector<Info>& all) {
    auto by_rank = [](const Info* a, const Info* b) {
        const bool ra = a->state == State::Running, rb = b->state == State::Running;
        if (ra != rb) return ra;
        if (ra) return a->started < b->started;
        return a->ended > b->ended;
    };
    std::vector<const Info*> roots;
    for (const auto& a : all)
        if (a.parent.empty() || !find(all, a.parent)) roots.push_back(&a);
    std::stable_sort(roots.begin(), roots.end(), by_rank);
    std::vector<const Info*> out;
    out.reserve(all.size());
    auto add = [&](auto&& self, const Info* a, int guard) -> void {
        out.push_back(a);
        if (guard > 16) return;
        std::vector<const Info*> kids;
        for (const auto& k : all)
            if (k.parent == a->id) kids.push_back(&k);
        std::stable_sort(kids.begin(), kids.end(), by_rank);
        for (const auto* k : kids) self(self, k, guard + 1);
    };
    for (const auto* r : roots) add(add, r, 0);
    return out;
}

[[nodiscard]] inline const Info* find(const std::vector<Info>& all, std::string_view id) {
    for (const auto& a : all)
        if (a.id == id) return &a;
    return nullptr;
}

// The agents above `id`, outermost first (empty for one the main
// conversation started). Bounded: a cycle can't hang the UI.
[[nodiscard]] inline std::vector<std::string> ancestors(const std::vector<Info>& all,
                                                        std::string_view id) {
    std::vector<std::string> up;
    const Info* a = find(all, id);
    for (int guard = 0; a && !a->parent.empty() && guard < 16; ++guard) {
        up.insert(up.begin(), a->parent);
        a = find(all, a->parent);
    }
    return up;
}

// How deep `a` sits under the main conversation (0: started by it).
[[nodiscard]] inline int depth(const std::vector<Info>& all, const Info& a) {
    return static_cast<int>(ancestors(all, a.id).size());
}

[[nodiscard]] inline std::size_t running(const std::vector<Info>& all, bool background_only) {
    std::size_t n = 0;
    for (const auto& a : all)
        if (a.state == State::Running && (!background_only || a.background)) ++n;
    return n;
}

// ── Background commands, listed under the agents ───────────────────────
using Job = tools::bg_jobs::Job;

[[nodiscard]] inline const Job* find_job(const std::vector<Job>& all, std::string_view id) {
    for (const auto& j : all)
        if (j.id == id) return &j;
    return nullptr;
}

// The same order as the agents: running oldest first, then ended newest first.
[[nodiscard]] inline std::vector<const Job*> ordered_jobs(const std::vector<Job>& all) {
    std::vector<const Job*> out;
    out.reserve(all.size());
    for (const auto& j : all) out.push_back(&j);
    std::stable_sort(out.begin(), out.end(), [](const Job* a, const Job* b) {
        if (a->running != b->running) return a->running;
        return a->running ? a->started < b->started : a->ended > b->ended;
    });
    return out;
}

[[nodiscard]] inline std::size_t running_jobs(const std::vector<Job>& all) {
    return static_cast<std::size_t>(std::count_if(all.begin(), all.end(),
                                                  [](const Job& j) { return j.running; }));
}

// The command as a person says it, cut to about `cols` columns.
[[nodiscard]] inline std::string short_name(const Job& j, std::size_t cols) {
    std::string s = tools::bg_jobs::job_name(j.command);
    if (s.size() <= cols) return s;
    std::size_t cut = cols > 1 ? cols - 1 : 0;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    while (cut > 0 && s[cut - 1] == ' ') --cut;
    return s.substr(0, cut) + "\xe2\x80\xa6";
}

// "12m", "2h 5m"; empty in the first minute. Minutes only: the chip's clock
// ticks slowly, so seconds would stand still.
[[nodiscard]] inline std::string minutes(std::chrono::steady_clock::duration d) {
    const auto m = std::chrono::duration_cast<std::chrono::minutes>(d).count();
    if (m < 1)  return {};
    if (m < 60) return std::to_string(m) + "m";
    return std::to_string(m / 60) + "h" + (m % 60 ? " " + std::to_string(m % 60) + "m" : "");
}

// The composer's chip: the running commands by name, oldest first, as many
// as fit in `room` columns, then "+N". The first is always named.
[[nodiscard]] inline std::string jobs_chip(const std::vector<Job>& all,
                                           std::chrono::steady_clock::time_point now,
                                           std::size_t room) {
    const std::size_t n = running_jobs(all);
    std::string out;
    std::size_t shown = 0;
    for (const auto* j : ordered_jobs(all)) {
        if (!j->running) break;
        std::string one = short_name(*j, std::clamp<std::size_t>(room / (n > 1 ? 2 : 1), 8, 28));
        if (const auto t = minutes(now - j->started); !t.empty()) one += " " + t;
        if (shown > 0 && out.size() + one.size() + 7 > room) break;
        if (shown > 0) out += " \xc2\xb7 ";
        out += one;
        ++shown;
    }
    if (shown < n) out += " +" + std::to_string(n - shown);
    return out;
}

// The panel's rows, top to bottom, grouped by what you can do about them:
// what the turn is waiting on (b frees the turn), what runs in the background,
// what has ended. Agents and commands share a group; an agent's own
// subagents stay under it, whatever their state.
enum class Section : std::uint8_t { Waiting, Running, Finished };

struct Row {
    Section     section = Section::Finished;
    const Info* agent   = nullptr;   // one of the two is set
    const Job*  job     = nullptr;
    int         depth   = 0;
};

[[nodiscard]] inline std::vector<Row> layout(const std::vector<Info>& agents,
                                             const std::vector<Job>& jobs) {
    std::vector<Row> out;
    out.reserve(agents.size() + jobs.size());
    const auto tree = ordered(agents);
    const auto cmds = ordered_jobs(jobs);
    for (const Section s : {Section::Waiting, Section::Running, Section::Finished}) {
        Section under = Section::Finished;
        for (const auto* a : tree) {
            const bool root = a->parent.empty() || !find(agents, a->parent);
            if (root)
                under = a->state != State::Running ? Section::Finished
                      : a->background              ? Section::Running : Section::Waiting;
            if (under == s) out.push_back({s, a, nullptr, root ? 0 : depth(agents, *a)});
        }
        for (const auto* j : cmds)
            if (s == (j->running ? Section::Running : Section::Finished))
                out.push_back({s, nullptr, j, 0});
    }
    return out;
}

// Every row's id, top to bottom: what the cursor walks.
[[nodiscard]] inline std::vector<std::string> row_ids(const std::vector<Info>& agents,
                                                      const std::vector<Job>& jobs) {
    std::vector<std::string> out;
    for (const auto& r : layout(agents, jobs)) out.push_back(r.agent ? r.agent->id : r.job->id);
    return out;
}

// Where the cursor goes when nothing (or a vanished run) is selected: the
// top row, which is the most pressing one (what holds the turn up, else what
// is running, else what ended last).
[[nodiscard]] inline std::string default_selection(const std::vector<Info>& agents,
                                                   const std::vector<Job>& jobs) {
    const auto ids = row_ids(agents, jobs);
    return ids.empty() ? std::string{} : ids.front();
}

}  // namespace xibe::ui::panel::agents
