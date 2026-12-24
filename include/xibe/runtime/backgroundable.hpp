#pragma once
// backgroundable — which of the main turn's running calls Ctrl+B can move to
// the background (#167). One answer for the key, the reducer and the hint,
// so the hint never offers what the key would refuse.
//
//   shell   still running, and not on_timeout:"kill" (that form runs in the
//           foreground on purpose and has no session to hand off to)
//   task    an attached subagent (not one already started in the background,
//           a steer, or a stop: those return at once)
//
// The key moves work and nothing else: it frees the turn from everything it
// is waiting on, so messages already queued (sent with Enter) go in, and the
// draft still in the box stays there. Inside a subagent's view it means the
// one on screen (viewed_attached).
#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "xibe/runtime/model.hpp"
#include "xibe/runtime/panel/agents.hpp"
#include "xibe/runtime/view/look.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/background_card.hpp"

namespace xibe::ui {

struct Backgroundable {
    const ToolUse* call = nullptr;
    bool           agent = false;   // a subagent, not a shell
    std::chrono::steady_clock::time_point since{};
};

[[nodiscard]] inline bool can_background(const ToolUse& tc) noexcept {
    if (!tc.is_running() || !tc.args.is_object()) return false;
    const auto str = [&](const char* k) -> std::string_view {
        auto it = tc.args.find(k);
        return it != tc.args.end() && it->is_string() ? std::string_view{it->get_ref<const std::string&>()}
                                                      : std::string_view{};
    };
    const auto truthy = [&](const char* k) {
        auto it = tc.args.find(k);
        return it != tc.args.end() && it->is_boolean() && it->get<bool>();
    };
    if (tc.name.value == "shell") return str("on_timeout") != "kill";
    if (tc.name.value == "task")
        return !truthy("background") && !truthy("stop") && str("session_id").empty();
    return false;
}

// The running calls of the main turn (the unfrozen tail) that Ctrl+B would
// move, minus those it already asked to move. Empty while idle or inside a
// subagent's view (that screen's keys talk to the subagent).
[[nodiscard]] inline std::vector<Backgroundable> backgroundable(const Model& m) {
    std::vector<Backgroundable> out;
    if (!m.s.active() || m.ui.agent_view) return out;
    // Walk back through the current turn (to the message that opened it):
    // only its calls can still be running.
    const auto& msgs = m.d.current.messages;
    for (std::size_t i = msgs.size(); i-- > 0;) {
        if (msgs[i].opens_turn()) break;
        for (const auto& tc : msgs[i].tool_calls) {
            if (!can_background(tc)) continue;
            if (std::ranges::find(m.d.detaching, tc.id.value) != m.d.detaching.end()) continue;
            const auto* r = std::get_if<ToolUse::Running>(&tc.status);
            const auto since = r && r->executing_since.time_since_epoch().count() != 0
                ? r->executing_since : tc.started_at();
            out.push_back({&tc, tc.name.value == "task", since});
        }
    }
    return out;
}

// The commands the main turn is waiting on, oldest first: the Background
// list shows them above everything else (panel/agents.hpp Held). All of
// them, movable or not: what holds the turn up is the question.
[[nodiscard]] inline std::vector<panel::agents::Held> held_commands(const Model& m) {
    std::vector<panel::agents::Held> out;
    if (!m.s.active()) return out;
    const auto& msgs = m.d.current.messages;
    for (std::size_t i = msgs.size(); i-- > 0;) {
        if (msgs[i].opens_turn()) break;
        for (const auto& tc : msgs[i].tool_calls) {
            const auto* r = std::get_if<ToolUse::Running>(&tc.status);
            if (!r || tc.name.value != "shell" || !tc.args.is_object()) continue;
            const auto cmd = tc.args.find("command");
            if (cmd == tc.args.end() || !cmd->is_string()) continue;
            out.push_back({tc.id.value, cmd->get<std::string>(),
                           r->executing_since.time_since_epoch().count() != 0 ? r->executing_since
                                                                              : tc.started_at(),
                           can_background(tc), r->progress_text});
        }
    }
    std::ranges::stable_sort(out, {}, &panel::agents::Held::since);
    return out;
}

// The row the Background list's cursor is on. The stored id, while it is
// listed. A command that was holding the turn and has moved is followed to
// the job it became (its card says "as proc-2"), and kept until that job is
// listed; anything else that left the list hands the cursor to the top row.
[[nodiscard]] inline std::string background_selection(const Model& m, std::string_view selected,
                                                      const std::vector<panel::agents::Held>& held) {
    namespace pa = panel::agents;
    if (pa::find(m.d.agents, selected) || pa::find_job(m.d.jobs, selected)
        || pa::find_held(held, selected))
        return std::string{selected};
    const auto& msgs = m.d.current.messages;
    for (std::size_t i = msgs.size(); !selected.empty() && i-- > 0;) {
        for (const auto& tc : msgs[i].tool_calls) {
            if (tc.id.value != selected) continue;
            const std::string went = background_departure(tc);
            if (const auto at = went.find("proc-"); at != std::string::npos) {
                auto end = at + 5;
                while (end < went.size() && went[end] >= '0' && went[end] <= '9') ++end;
                const std::string id = went.substr(at, end - at);
                return pa::find_job(m.d.jobs, id) ? id : std::string{selected};
            }
            return pa::default_selection(m.d.agents, m.d.jobs, held);
        }
        if (msgs[i].opens_turn()) break;
    }
    return pa::default_selection(m.d.agents, m.d.jobs, held);
}

// How the toast and the hint name a call: the subagent's description or
// type, or the command's first line, short.
[[nodiscard]] inline std::string background_label(const ToolUse& tc) {
    const auto get = [&](const char* k) -> std::string {
        if (!tc.args.is_object()) return {};
        auto it = tc.args.find(k);
        return it != tc.args.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    std::string s = tc.name.value == "task"
        ? (get("display_description").empty() ? get("agent_type") : get("display_description"))
        : get("command");
    if (s.empty()) s = tc.name.value == "task" ? "the subagent" : "the command";
    if (auto nl = s.find('\n'); nl != std::string::npos) s = s.substr(0, nl) + "\xe2\x80\xa6";
    if (s.size() > 40) {
        std::size_t cut = 39;
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
        s = s.substr(0, cut) + "\xe2\x80\xa6";
    }
    return s;
}

// The subagent on screen (Ctrl+D, Enter), if something is still waiting on
// it: inside its view, that is what Ctrl+B moves.
[[nodiscard]] inline const tools::agent_jobs::Info* viewed_attached(const Model& m) {
    if (!m.ui.agent_view) return nullptr;
    for (const auto& a : m.d.agents)
        if (a.id == m.ui.agent_view->id)
            return a.state == tools::agent_jobs::State::Running && !a.background ? &a : nullptr;
    return nullptr;
}

// The toast for a move: what happened, what comes next, which one. In that
// order because the bar cuts from the right, and the name is on the card
// anyway.
[[nodiscard]] inline std::string moved_toast(std::size_t n, std::string_view next,
                                             std::string_view which = {}) {
    std::string s = std::string{mark::external} + " "
                  + (n > 1 ? std::to_string(n) + " " : std::string{}) + "moved to the background";
    if (!next.empty())  s += " \xc2\xb7 " + std::string{next};
    if (!which.empty()) s += " \xc2\xb7 " + std::string{which};
    return s;
}

// Why Ctrl+B moved nothing, for the toast. "Nothing is running" is only
// true when idle; said while a command is plainly on screen it reads as a
// broken key.
[[nodiscard]] inline std::string why_not_backgroundable(const Model& m) {
    // Inside a subagent the key means the one on screen.
    if (const auto& v = m.ui.agent_view) {
        for (const auto& a : m.d.agents)
            if (a.id == v->id)
                return a.state != tools::agent_jobs::State::Running
                    ? a.agent_type + " has finished \xc2\xb7 nothing to move"
                    : a.agent_type + " is already in the background";
        return "that agent is no longer in the list \xc2\xb7 Esc goes back";
    }
    if (!m.s.active()) return "nothing is running that can move to the background";
    const ToolUse* other = nullptr;
    const auto& msgs = m.d.current.messages;
    for (std::size_t i = msgs.size(); i-- > 0;) {
        if (msgs[i].opens_turn()) break;
        for (const auto& tc : msgs[i].tool_calls) {
            if (!tc.is_running()) continue;
            if (std::ranges::find(m.d.detaching, tc.id.value) != m.d.detaching.end())
                return "already moving to the background";
            if (tc.name.value == "shell")   // on_timeout:"kill": no session to hand off to
                return "`" + background_label(tc) + "` can't move \xc2\xb7 it was started to stop at "
                       "its time limit";
            other = &tc;
        }
    }
    if (other) return "only a running command or subagent can move to the background";
    return "nothing to move \xc2\xb7 the agent is writing, not waiting on a command";
}

} // namespace xibe::ui
