// agents.cpp — the Agents panel reducer (#156).
//
// The panel is a window onto the subagent registry (tools::agent_jobs): the
// snapshot arrives as AgentsChanged and is kept on the Model; everything the
// user does to a run (message it, move it to the background, stop it) is a
// Cmd, because the registry lives off the UI thread. Nothing here waits.

#include "xibe/runtime/app/update/internal.hpp"
#include "xibe/runtime/app/update.hpp"

#include <algorithm>
#include <utility>

#include <maya/core/overload.hpp>

#include "xibe/runtime/app/cmd_factory.hpp"
#include "xibe/runtime/backgroundable.hpp"
#include "xibe/runtime/panel/agents.hpp"
#include "xibe/runtime/view/helpers.hpp"

namespace pn = xibe::ui::panel;
namespace pa = xibe::ui::panel::agents;

namespace xibe::app::detail {

using namespace xibe::msg;

namespace {

// Put the cursor where it is drawn (backgroundable.hpp): on its row while
// that is listed, else on the job a moved command became, else on top.
// `acting`: a key that gets an answer, which is news even if it reads the
// same as the last one.
pn::Agents* settled_panel(Model& m, const std::vector<pa::Held>& held, bool acting = false) {
    auto* p = m.ui.panel.get<pn::Agents>();
    if (p) p->selected = ui::background_selection(m, p->selected, held);
    if (p && acting) p->status_before.clear();
    return p;
}

}  // namespace

Cmd agent_view_send(Model& m) {
    auto& v = m.ui.agent_view;
    if (!v) return Cmd::none();
    std::string text = m.ui.composer.text;
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n')) text.pop_back();
    std::size_t lead = 0;
    while (lead < text.size() && (text[lead] == ' ' || text[lead] == '\n')) ++lead;
    text.erase(0, lead);
    if (text.empty()) return Cmd::none();
    const auto* a = pa::find(m.d.agents, v->id);
    if (!a) return set_status_toast(m, "That agent is no longer in the list \xc2\xb7 Esc to go back");
    const bool running = a->state == pa::State::Running;
    if (!running && !a->resumable)
        return set_status_toast(m, a->agent_type
            + " has finished \xc2\xb7 Esc, then ask xibe to follow up and it picks up where it left off");
    reset_composer_draft(m.ui.composer);
    // Shown at once as queued under its transcript; the stream replaces it
    // with the real turn when the agent reads it.
    v->queued.push_back(text);
    // A finished one carries on in the background, its report going to the
    // conversation that started it.
    if (!running) return cmd::agent_resume(v->id, std::move(text));
    return cmd::agent_steer(v->id, std::move(text));
}

Cmd agents_update(Model& m, msg::AgentsMsg am) {
    return std::visit(maya::overload{
        [&](OpenAgents) -> Cmd {
            pn::Agents pane{};
            pane.selected = pa::default_selection(m.d.agents, m.d.jobs, ui::held_commands(m));
            pane.status_before = m.s.status;
            m.ui.panel.descend(std::move(pane));
            return Cmd::none();
        },
        [&](CloseAgents) -> Cmd {
            ascend(m);
            return Cmd::none();
        },
        [&](AgentsMove e) -> Cmd {
            const auto held = ui::held_commands(m);
            auto* p = settled_panel(m, held);
            if (!p) return Cmd::none();
            const auto rows = pa::row_ids(m.d.agents, m.d.jobs, held);
            if (rows.empty()) return Cmd::none();
            int at = 0;
            for (std::size_t i = 0; i < rows.size(); ++i)
                if (rows[i] == p->selected) at = static_cast<int>(i);
            const int n = static_cast<int>(rows.size());
            at = std::clamp(at + e.delta, 0, n - 1);
            const auto& to = rows[static_cast<std::size_t>(at)];
            p->selected     = to;
            p->confirm_stop = false;
            p->status_before = m.s.status;   // what was said was about the row you left
            return Cmd::none();
        },
        [&](AgentsSend) -> Cmd {
            // Enter: go inside the selected agent.
            const auto held = ui::held_commands(m);
            auto* p = settled_panel(m, held, /*acting=*/true);
            // A command has no inside: Enter opens the whole of its output in
            // the viewer (^O), live while it runs. Esc comes back here.
            const bool is_job = p && pa::find_job(m.d.jobs, p->selected);
            if (is_job || (p && pa::find_held(held, p->selected))) {
                p->confirm_stop = false;
                const std::string id = p->selected;
                auto entries = collect_viewer_entries(m);   // seeded from this panel's lines
                int at = -1;
                for (std::size_t i = 0; i < entries.size(); ++i)
                    if (tool_output::entry_key(entries[i]) == id) at = static_cast<int>(i);
                if (at < 0) return set_status_toast(m, "it hasn't printed anything");
                tool_output::Open open{std::move(entries), at, true};
                open.direct = true;
                // Until the whole log is read, a few ms from now.
                if (is_job) open.job_text[id] = open.entries[static_cast<std::size_t>(at)].output;
                m.ui.panel.descend(pn::ToolOutput{std::move(open)});
                m.ui.tool_viewer_scroll.y = 0;
                m.ui.tool_viewer_tail = true;
                return Cmd::none();
            }
            if (!p || !pa::find(m.d.agents, p->selected)) return Cmd::none();
            return agents_update(m, msg::AgentsMsg{OpenAgentView{p->selected}});
        },
        [&](AgentsStop) -> Cmd {
            const auto held = ui::held_commands(m);
            auto* p = settled_panel(m, held, /*acting=*/true);
            if (!p) return Cmd::none();
            // Part of the turn, not background work: it stops with the turn.
            if (pa::find_held(held, p->selected))
                return set_status_toast(m, "it stops with the turn \xc2\xb7 Esc twice from here "
                                           "\xc2\xb7 or b to move it to the background",
                                        std::chrono::seconds{5});
            if (const auto* j = pa::find_job(m.d.jobs, p->selected)) {
                if (!j->running)
                    return set_status_toast(m, "`" + pa::short_name(*j, 36) + "` has already ended");
                if (!p->confirm_stop) {
                    p->confirm_stop = true;
                    return Cmd::none();
                }
                p->confirm_stop = false;
                return cmd::job_stop(j->id);
            }
            const auto* a = pa::find(m.d.agents, p->selected);
            if (!a) return Cmd::none();
            if (a->state != pa::State::Running)
                return set_status_toast(m, a->agent_type + " has already finished");
            // Two presses: a stop throws away the rest of the run's work.
            if (!p->confirm_stop) {
                p->confirm_stop = true;
                return Cmd::none();
            }
            p->confirm_stop = false;
            return cmd::agent_stop(a->id);
        },
        [&](AgentsBackground) -> Cmd {
            const auto held = ui::held_commands(m);
            auto* p = settled_panel(m, held, /*acting=*/true);
            if (!p) return Cmd::none();
            p->confirm_stop = false;
            // Every row answers, so the key never looks dead.
            if (const auto* h = pa::find_held(held, p->selected)) {
                const std::string name = "`" + pa::short_name(*h, 36) + "`";
                if (std::ranges::find(m.d.detaching, h->id) != m.d.detaching.end())
                    return set_status_toast(m, name + " is already moving to the background");
                if (!h->movable)
                    return set_status_toast(m, name + " can't move \xc2\xb7 it was started to stop "
                                                      "at its time limit");
                // The one thing holding the turn: exactly Ctrl+B, with the
                // messages queued behind it going in.
                if (const auto all = ui::backgroundable(m); all.size() == 1 && all.front().call->id.value == h->id)
                    return composer_update(m, msg::ComposerMsg{MoveToBackground{}});
                m.d.detaching.push_back(h->id);
                return Cmd::batch(cmd::detach_calls({h->id}),
                                  set_status_toast(m, ui::moved_toast(1, "", name), std::chrono::seconds{5}));
            }
            if (p->selected.empty())
                return set_status_toast(m, "nothing is running that can move to the background");
            if (const auto* j = pa::find_job(m.d.jobs, p->selected))
                return set_status_toast(m, "`" + pa::short_name(*j, 36) + "` "
                    + (j->running ? "is already in the background" : "has finished \xc2\xb7 nothing to move"));
            const auto* a = pa::find(m.d.agents, p->selected);
            if (!a) return Cmd::none();
            if (a->state != pa::State::Running)
                return set_status_toast(m, a->agent_type + " has finished \xc2\xb7 nothing to move");
            if (a->background) return set_status_toast(m, a->agent_type + " is already in the background");
            return Cmd::batch(cmd::agent_to_background(a->id),
                              set_status_toast(m, ui::moved_toast(1, "its report arrives when it's done",
                                                                  a->agent_type),
                                               std::chrono::seconds{5}));
        },
        [&](AgentsChanged& e) -> Cmd {
            m.d.agents = std::move(e.agents);
            ++m.d.agents_rev;
            (void)settled_panel(m, ui::held_commands(m));
            if (auto& v = m.ui.agent_view) {
                // Not in the list any more (a long-finished run dropped to
                // make room): it isn't working, whatever it showed last.
                const auto* a = pa::find(m.d.agents, v->id);
                v->live = a && a->state == pa::State::Running;
            }
            return Cmd::none();
        },
        [&](JobsChanged& e) -> Cmd {
            m.d.jobs = std::move(e.jobs);
            ++m.d.agents_rev;
            if (auto* p = settled_panel(m, ui::held_commands(m))) {
                // It ended between the two presses: nothing left to confirm.
                if (const auto* j = pa::find_job(m.d.jobs, p->selected); j && !j->running)
                    p->confirm_stop = false;
            }
            // A command started or ended while its output is being read.
            resync_live_tool_viewer(m);
            return Cmd::none();
        },
        [&](JobLogs& e) -> Cmd {
            // Merged: a job that just ended leaves the stream, not the screen.
            if (auto* p = m.ui.panel.get<pn::Agents>())
                for (auto& [id, lines] : e.lines)
                    p->logs[id] = std::move(lines);
            // The output viewer: the whole of each log, and its entries rebuilt.
            else if (auto* o = m.ui.panel.get<pn::ToolOutput>()) {
                for (const auto& [id, lines] : e.lines) {
                    std::string text;
                    for (const auto& l : lines) {
                        if (!text.empty()) text += '\n';
                        text += l;
                    }
                    o->job_text[id] = std::move(text);
                }
                std::erase_if(o->job_text, [&](const auto& kv) {
                    return !pa::find_job(m.d.jobs, kv.first);
                });
                resync_live_tool_viewer(m);
            }
            return Cmd::none();
        },
        [&](OpenAgentView& e) -> Cmd {
            if (!pa::find(m.d.agents, e.id)) return Cmd::none();
            m.ui.panel.close<pn::Agents>();
            if (m.ui.agent_view && m.ui.agent_view->id == e.id) return Cmd::none();
            // The main composer's draft waits for the way back out.
            std::string main_draft = m.ui.agent_view ? std::move(m.ui.agent_view->main_draft)
                                                     : std::move(m.ui.composer.text);
            // Opened from inside another agent: Esc goes back to that one.
            std::vector<std::string> back;
            if (m.ui.agent_view) {
                back = std::move(m.ui.agent_view->back);
                back.push_back(m.ui.agent_view->id);
            }
            reset_composer_draft(m.ui.composer);
            Model::UI::AgentView v;
            v.id         = e.id;
            v.path       = pa::ancestors(m.d.agents, e.id);
            v.back       = std::move(back);
            v.thread.id  = ThreadId{e.id};
            v.live       = pa::find(m.d.agents, e.id)->state == pa::State::Running;
            v.main_draft = std::move(main_draft);
            m.ui.agent_view = std::move(v);
            // A window over the transcript: the main screen and its
            // scrollback are left exactly as they are.
            return Cmd::none();
        },
        [&](CloseAgentView) -> Cmd {
            if (!m.ui.agent_view) return Cmd::none();
            // Esc goes BACK: to the Background panel, on the row Enter was
            // pressed on, over whatever was on screen then. It used to step
            // "up" instead -- to the agent's parent, a view you may never
            // have opened, or straight to the main screen with the list you
            // came from gone.
            const std::string left = m.ui.agent_view->id;
            auto back = std::move(m.ui.agent_view->back);
            // One since dropped from the list has no view to return to.
            while (!back.empty() && !pa::find(m.d.agents, back.back())) back.pop_back();
            if (!back.empty()) {
                auto& v = *m.ui.agent_view;
                const std::string to = std::move(back.back());
                back.pop_back();
                reset_composer_draft(m.ui.composer);
                v.id   = to;
                v.path = pa::ancestors(m.d.agents, to);
                v.back = std::move(back);
                v.thread = Thread{};
                v.thread.id = ThreadId{to};
                v.rev = 0;
                v.queued.clear();
                v.scroll = {};
                v.live = pa::find(m.d.agents, to)->state == pa::State::Running;
            } else {
                std::string draft = std::move(m.ui.agent_view->main_draft);
                m.ui.agent_view.reset();
                reset_composer_draft(m.ui.composer);
                m.ui.composer.text   = std::move(draft);
                m.ui.composer.cursor = static_cast<int>(m.ui.composer.text.size());
                // The window closes; the transcript under it never moved.
            }
            pn::Agents pane{};
            pane.selected = pa::find(m.d.agents, left)
                ? left : pa::default_selection(m.d.agents, m.d.jobs, ui::held_commands(m));
            pane.status_before = m.s.status;
            m.ui.panel.descend(std::move(pane));
            return Cmd::none();
        },
        [&](AgentViewScroll e) -> Cmd {
            auto& v = m.ui.agent_view;
            if (!v) return Cmd::none();
            auto& s = v->scroll;
            if (e.pages >= kAgentScrollEnd)        s.up = s.max;   // oldest
            else if (e.pages <= -kAgentScrollEnd)  s.up = 0;       // newest
            else s.up = std::clamp(s.up + e.pages * std::max(1, s.page) + e.rows,
                                   0, std::max(0, s.max));
            return Cmd::none();
        },
        [&](AgentTranscript& e) -> Cmd {
            auto& v = m.ui.agent_view;
            if (!v || v->id != e.id) return Cmd::none();
            if (e.t.gone) { v->live = false; return Cmd::none(); }
            v->thread.messages = std::move(e.t.messages);
            v->rev    = e.t.rev;
            v->live   = e.t.live;
            v->queued = std::move(e.t.queued);
            return Cmd::none();
        },
        [&](AgentResumeFailed& e) -> Cmd {
            // Its preview goes; the words go back in the box to try again.
            if (auto& v = m.ui.agent_view; v && v->id == e.id && !v->queued.empty()) {
                if (m.ui.composer.text.empty()) {
                    m.ui.composer.text   = std::move(v->queued.back());
                    m.ui.composer.cursor = static_cast<int>(m.ui.composer.text.size());
                }
                v->queued.pop_back();
            }
            return set_status_toast(m, "Couldn't carry it on: " + e.why);
        },
    }, am);
}

}  // namespace xibe::app::detail
