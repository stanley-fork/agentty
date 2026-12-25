// agents.cpp — the Background panel (^D, #156).
//
// Everything that works beside the conversation, in one list grouped by what
// you can do about it: what the turn is waiting on, what runs in the
// background, what has ended. Subagents (a tree: an agent's own subagents
// under it) and commands ("$ …") share the groups. Under the list, what the
// selected one is doing right now; Enter goes inside an agent, where the
// screen is its conversation and the composer talks to it.
//
//   ╭───────────── Background · 3 running ──────────────╮
//   │  THE TURN IS WAITING ON                           │
//   │ ▌⠋ coder      fix the login test          41s     │
//   │  RUNNING IN THE BACKGROUND                        │
//   │  ⠋ explorer   map the auth flow        2m 13s     │
//   │  ⠋ $ npm run dev   ready on :5173         12m     │
//   │  FINISHED                                         │
//   │  ✗ $ npm test   exit 1   FAIL login    3m ago     │
//   │ ───────────────────────────────────────────────── │
//   │  fix the login test                               │
//   │  Agent sa-1a2b · coder · sonnet · turn 7/64       │
//   │  ✓ Read   src/auth/login.cpp              180ms   │
//   │  Enter go inside · ↑↓ select · b bg · x stop · Esc│
//   ╰───────────────────────────────────────────────────╯
//
// The rows are the registry snapshot on the Model (AgentsChanged); nothing
// here reads the registry itself.

#include "panels_prologue.hpp"

#include "xibe/domain/ui_live.hpp"
#include "xibe/runtime/backgroundable.hpp"
#include "xibe/runtime/panel/agents.hpp"
#include "xibe/runtime/view/agent_report.hpp"
#include "xibe/runtime/view/look.hpp"
#include "xibe/tool/agent_feed.hpp"

#include <maya/core/motion.hpp>
#include <maya/widget/xibe/rows.hpp>

#include <string>
#include <string_view>

namespace xibe::ui {

namespace {

namespace pa = xibe::ui::panel::agents;
using pa::Info;
using pa::State;

std::string spinner() {
    constexpr auto f = maya::detail::get_spinner_frames<maya::SpinnerStyle::Dots>();
    return std::string{f.frames[maya::anim::frame_index(
        static_cast<std::size_t>(f.count), static_cast<double>(f.interval) * 1000.0)]};
}

std::string elapsed(std::chrono::steady_clock::duration d) {
    return tools::agent_jobs::format_elapsed(d);
}

// "3m ago" for a run that ended.
std::string ago(std::chrono::steady_clock::time_point t, std::chrono::steady_clock::time_point now) {
    const auto s = std::chrono::duration_cast<std::chrono::seconds>(now - t).count();
    if (s < 10)   return "just now";
    if (s < 60)   return std::to_string(s) + "s ago";
    if (s < 3600) return std::to_string(s / 60) + "m ago";
    return std::to_string(s / 3600) + "h ago";
}

std::size_t unread(const Info& a) {
    std::size_t n = 0;
    for (const auto& note : a.notes) if (!note.read) ++n;
    return n;
}

// The feed's pieces (tools::agent_feed): its first line is the runner's
// status header ("◆ explorer · turn 3/64 · 14 tools · 2m 3s"); what the
// agent has thought and written follows.
struct Feed {
    std::string turn_tools;            // "turn 3/64 · 14 tools"
    struct Said { std::string text; bool thought = false; };
    std::vector<Said> said;            // its newest prose lines
};

std::string plain_line(std::string_view line);

Feed parse_feed(std::string_view feed) {
    Feed f;
    const auto nl = feed.find('\n');
    const std::string_view head = feed.substr(0, nl);
    constexpr std::string_view kDot = " \xc2\xb7 ";
    std::vector<std::string_view> parts;
    for (std::size_t at = 0;;) {
        const auto p = head.find(kDot, at);
        parts.push_back(head.substr(at, p == std::string_view::npos ? p : p - at));
        if (p == std::string_view::npos) break;
        at = p + kDot.size();
    }
    if (parts.size() >= 3)
        f.turn_tools = std::string{parts[1]} + std::string{kDot} + std::string{parts[2]};

    constexpr std::size_t kSaidRows = 3;
    const bool thoughts = ui_prefs::current().thinking != ui_prefs::Thinking::Hidden;
    for (const auto& ln : tools::agent_feed::newest_lines(tools::agent_feed::split(feed).prose,
                                                          kSaidRows, thoughts))
        f.said.push_back({plain_line(ln.text), ln.thought});
    return f;
}

// One line of markdown as the plain text a one-row preview can show: no
// emphasis or code marks, a bullet for a list item, no heading hashes.
std::string plain_line(std::string_view line) {
    std::size_t lead = line.find_first_not_of(' ');
    if (lead == std::string_view::npos) return {};
    std::string out(line.substr(0, lead));
    line.remove_prefix(lead);
    if (line.starts_with("- ") || line.starts_with("* ")) {
        out += std::string{mark::bullet} + " ";
        line.remove_prefix(2);
    } else {
        std::size_t h = 0;
        while (h < line.size() && line[h] == '#') ++h;
        if (h > 0 && h < line.size() && line[h] == ' ') line.remove_prefix(h + 1);
    }
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '`') continue;
        if ((line[i] == '*' || line[i] == '_') && i + 1 < line.size() && line[i + 1] == line[i]) {
            ++i;
            continue;
        }
        out += line[i];
    }
    return out;
}

// The first lines of a finished run's report.
std::vector<std::string> report_head(std::string_view raw, std::size_t rows) {
    std::vector<std::string> out;
    // Past the runner's header block: that part is for the model.
    const std::string md = agent_report_markdown(raw, /*drop_steps=*/true);
    const std::string_view r = md;
    for (std::size_t at = 0; at <= r.size() && out.size() < rows;) {
        const auto e = r.find('\n', at);
        const auto line = r.substr(at, e == std::string_view::npos ? e : e - at);
        // Table rules and code fences say nothing on one row.
        const auto t = line.find_first_not_of(" \t");
        if (t != std::string_view::npos && !line.substr(t).starts_with("```")
            && line.find_first_not_of(" |-:") != std::string_view::npos)
            out.push_back(plain_line(line));
        if (e == std::string_view::npos) break;
        at = e + 1;
    }
    return out;
}

maya::Color state_hue(State s) {
    switch (s) {
        case State::Running: return info;
        case State::Done:    return success;
        case State::Failed:  return danger;
        case State::Stopped: return muted;
    }
    return muted;
}

std::string state_badge(State s) {
    switch (s) {
        case State::Running: return spinner();
        case State::Done:    return mark::ok;
        case State::Failed:  return mark::fail;
        case State::Stopped: return mark::stop;
    }
    return mark::off;
}

Panel::Item agent_row(const Info& a, std::chrono::steady_clock::time_point now,
                      std::size_t type_w, int depth) {
    Panel::Item row;
    row.badge       = state_badge(a.state);
    row.badge_style = fg_bold(state_hue(a.state));
    // A subagent's own subagents hang under it, like its calls nest.
    std::string indent;
    std::size_t indent_cols = 0;
    for (int d = 1; d < depth; ++d) { indent += "   "; indent_cols += 3; }
    if (depth > 0) { indent += mark::branch_end; indent_cols += 3; }   // └─
    std::string type = a.agent_type;
    if (type.size() + indent_cols < type_w) type.append(type_w - type.size() - indent_cols, ' ');
    row.leading = indent + type + "  " + a.title;
    // The agent type in the agents ink, the task in plain text: you pick by
    // what it is doing, and the type says who is doing it.
    for (int i = 0; i < static_cast<int>(a.agent_type.size()); ++i)
        row.highlight.push_back(static_cast<int>(indent.size()) + i);
    row.highlight_fg  = role_brand_alt;
    row.leading_style = fg_of(fg);

    // Most telling first: the cell is cut from the right when space runs out.
    // Which group it sits in says whether the turn waits on it.
    std::string tail;
    if (a.state == State::Running) {
        tail += elapsed(now - a.started);
        if (const auto n = unread(a); n > 0)
            tail += " \xc2\xb7 " + std::to_string(n) + " queued";
    } else {
        tail += std::string{tools::agent_jobs::state_name(a.state)} + " \xc2\xb7 " + ago(a.ended, now);
    }
    row.trailing       = std::move(tail);
    row.trailing_style = fg_dim(muted);
    return row;
}

// The selected agent, under the list: what it's doing, what it said, what
// it was told.
void agent_detail(std::vector<Element>& out, const Info& a, std::chrono::steady_clock::time_point now) {
    const Feed f = parse_feed(a.feed);
    out.push_back(pane::Lede{a.title});
    std::string facts = "Agent " + a.id + " \xc2\xb7 " + a.agent_type;   // the id its cards carry
    if (!a.model.empty()) facts += " \xc2\xb7 " + a.model;
    if (a.state == State::Running && !f.turn_tools.empty()) facts += " \xc2\xb7 " + f.turn_tools;
    out.push_back(pane::Note{std::move(facts)});
    if (a.state == State::Running && !a.background)
        out.push_back(pane::Note{"The turn is waiting on it. b moves it to the background.",
                                 /*warn=*/true});

    if (a.state == State::Running) {
        // Its newest calls, one row each, exactly as its task card draws them.
        constexpr std::size_t kCalls = 4;
        const std::size_t n = a.children.size();
        const std::size_t from = n > kCalls ? n - kCalls : 0;
        if (from > 0)
            out.push_back(pane::More{static_cast<int>(from), "earlier call"});
        for (std::size_t k = from; k < n; ++k) {
            const ToolUse kt = child_as_tool_use(a.children[k], a.started);
            using CS = pane::ChildCall::State;
            const auto st = a.children[k].state;
            const std::int64_t ms = a.children[k].ms;
            out.push_back(pane::ChildCall{
                .state = st == ToolUse::Child::State::Done   ? CS::Done
                       : st == ToolUse::Child::State::Failed ? CS::Failed : CS::Running,
                .name = tool_display_name(kt.name.value),
                .hue = tool_category_color(kt.name.value),
                .detail = tool_timeline_detail(kt),
                .duration = ms <= 0 ? std::string{}
                          : ms < 1000 ? std::to_string(ms) + "ms"
                          : std::to_string(ms / 1000) + "." + std::to_string((ms % 1000) / 100) + "s",
            });
        }
        if (a.children.empty() && f.said.empty())
            out.push_back(pane::Pending{"starting", spinner()});
        // What it has thought and written, on the rail its calls' output uses.
        for (const auto& line : f.said)
            out.push_back(pane::ChildOutput{.text = line.text, .thought = line.thought});
        // What happens next, said where the question is asked.
        if (a.background && a.parent.empty())
            out.push_back(pane::Help{"The conversation carries on. Its report is posted when it finishes."});
    } else {
        const auto took = elapsed(a.ended - a.started);
        using K = pane::Status::Kind;
        out.push_back(a.state == State::Done
            ? pane::Status{std::string{mark::ok} + " done", " in " + took, K::Ok}
            : a.state == State::Failed
            ? pane::Status{std::string{mark::fail} + " ended without finishing", " after " + took, K::Error}
            : pane::Status{std::string{mark::stop} + " stopped", " after " + took, K::Quiet});
        for (const auto& line : report_head(a.report, 4))
            out.push_back(pane::ChildOutput{.text = line, .failed = a.state == State::Failed});
        std::string where = a.parent.empty() && a.background ? "Its report went to the conversation."
                          : a.parent.empty()                 ? "Its report went back to xibe."
                          : "Its report went back to the agent that started it.";
        if (a.resumable) where += " Go inside to carry it on.";
        out.push_back(pane::Help{std::move(where)});
    }

    // What it was told while it worked, newest last.
    constexpr std::size_t kNotes = 3;
    const std::size_t nn = a.notes.size();
    for (std::size_t k = nn > kNotes ? nn - kNotes : 0; k < nn; ++k) {
        const auto& note = a.notes[k];
        std::string who = note.from == tools::agent_jobs::From::User ? "you" : "main agent";
        out.push_back(pane::Words{{
            {std::string{"  "} + mark::back + " " + who + "  ", pane::Words::Lead},
            {note.text, pane::Words::Value},
            {note.read ? "  \xc2\xb7 delivered" : "  \xc2\xb7 queued for its next step",
             pane::Words::Plain},
        }});
    }
    (void)now;
}

// ── Background commands ───────────────────────────────────────────────

std::string one_line(std::string s) {
    for (auto& c : s) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    return s;
}

// "exit 0", "exit 137", "stopped", "ended" when the host can't say.
std::string job_outcome(const pa::Job& j) {
    if (j.stopped()) return "stopped";
    return j.code ? "exit " + std::to_string(*j.code) : std::string{"ended"};
}

// "$" says it is a command, then the name in full ink, how it ended in that
// outcome's colour, then what it last printed, dim: every command's state
// readable without selecting it.
Panel::Item job_row(const pa::Job& j, const std::vector<std::string>& log,
                    std::chrono::steady_clock::time_point now) {
    Panel::Item row;
    row.badge = j.running ? spinner() : j.stopped() ? std::string{mark::stop}
              : j.failed() ? std::string{mark::fail} : std::string{mark::ok};
    row.badge_style = fg_bold(j.running ? info : j.stopped() ? muted : j.failed() ? danger : success);
    const auto add = [&](const std::string& s, maya::Style st) {
        const std::size_t from = row.leading.size();
        row.leading += s;
        row.spans.push_back({from, row.leading.size(), st});
    };
    add("$ ", fg_dim(muted));
    add(pa::short_name(j, static_cast<std::size_t>(std::clamp(panel_terminal_cols() / 2 - 10, 22, 70))),
        fg_of(fg));
    if (!j.running)
        add("   " + job_outcome(j), fg_of(j.stopped() ? muted : j.failed() ? danger : success));
    const auto last = !log.empty() ? log : tools::bg_jobs::last_lines(j.tail, 1);
    if (!last.empty()) add("   " + one_line(last.back()), fg_dim(muted));
    row.leading_style = fg_dim(muted);
    row.trailing = j.running ? elapsed(now - j.started) : ago(j.ended, now);
    row.trailing_style = fg_dim(muted);
    return row;
}

// The selected command: what it is, how it stands, its newest output.
void job_detail(std::vector<Element>& out, const Model& m, const pa::Job& j,
                const std::vector<std::string>& log) {
    const std::string name = tools::bg_jobs::job_name(j.command);
    const std::string full = one_line(j.command);
    out.push_back(pane::Lede{name});
    if (full != name) out.push_back(pane::Note{"$ " + full});
    std::string facts = "Command " + j.id;
    if (!j.reader.empty()) facts += " \xc2\xb7 started by a subagent";
    else if (!j.conversation.empty() && j.conversation != m.d.current.id.value)
        facts += " \xc2\xb7 started in another thread";
    out.push_back(pane::Note{std::move(facts)});
    if (!j.running) {
        const auto took = elapsed(j.ended - j.started);
        using K = pane::Status::Kind;
        out.push_back(j.stopped()
            ? pane::Status{std::string{mark::stop} + (j.by_user ? " stopped by you" : " stopped by the agent"),
                           " after " + took, K::Quiet}
            : j.failed()
            ? pane::Status{std::string{mark::fail} + " " + job_outcome(j), " after " + took, K::Error}
            : pane::Status{std::string{mark::ok} + " " + job_outcome(j), " after " + took, K::Ok});
    }
    // The newest few lines; Enter opens all of it.
    const std::size_t kRows = 5;
    // Without a log file, an ended job still has the tail it reported.
    const auto lines = log.empty() && !j.running ? tools::bg_jobs::last_lines(j.tail, kRows) : log;
    for (std::size_t i = lines.size() > kRows ? lines.size() - kRows : 0; i < lines.size(); ++i)
        out.push_back(pane::ChildOutput{.text = lines[i], .failed = j.failed()});
    if (lines.empty())
        out.push_back(pane::Note{j.running ? "No output yet." : "It printed nothing."});
    if (!j.log.empty() && !j.running) out.push_back(pane::Help{"Full output: " + j.log});
    // What happens next, said where the question is asked.
    if (j.running && j.reader.empty()
        && (j.conversation.empty() || j.conversation == m.d.current.id.value))
        out.push_back(pane::Help{m.d.persisted.background_notify == "off"
            ? "The conversation carries on. The agent checks on it itself."
            : "The conversation carries on. Its result is posted when it ends."});
}

// ── Commands the turn is waiting on ────────────────────────────────────

// The same row as a background command's: "$", the name, what it last printed.
Panel::Item held_row(const pa::Held& h, std::chrono::steady_clock::time_point now) {
    Panel::Item row;
    row.badge = spinner();
    row.badge_style = fg_bold(warn);
    const auto add = [&](const std::string& s, maya::Style st) {
        const std::size_t from = row.leading.size();
        row.leading += s;
        row.spans.push_back({from, row.leading.size(), st});
    };
    add("$ ", fg_dim(muted));
    add(pa::short_name(h, static_cast<std::size_t>(std::clamp(panel_terminal_cols() / 2 - 10, 22, 70))),
        fg_of(fg));
    if (const auto last = tools::bg_jobs::last_lines(h.output, 1); !last.empty())
        add("   " + one_line(last.back()), fg_dim(muted));
    row.leading_style = fg_dim(muted);
    row.trailing = elapsed(now - h.since);
    row.trailing_style = fg_dim(muted);
    return row;
}

void held_detail(std::vector<Element>& out, const pa::Held& h) {
    const std::string name = tools::bg_jobs::job_name(h.command);
    const std::string full = one_line(h.command);
    out.push_back(pane::Lede{name});
    if (full != name) out.push_back(pane::Note{"$ " + full});
    out.push_back(pane::Note{h.movable
        ? "The turn is waiting on it. b moves it to the background."
        : "The turn is waiting on it. It was started to stop at its time limit, so it can't move.",
        /*warn=*/true});
    const auto lines = tools::bg_jobs::last_lines(h.output, 5);
    for (const auto& l : lines) out.push_back(pane::ChildOutput{.text = l});
    if (lines.empty()) out.push_back(pane::Note{"No output yet."});
}

std::string_view section_title(pa::Section s) {
    switch (s) {
        case pa::Section::Waiting:  return "The turn is waiting on";
        case pa::Section::Running:  return "Running in the background";
        case pa::Section::Finished: return "Finished";
    }
    return {};
}

}  // namespace

Element agents_panel(const Model& m) {
    const auto* p = m.ui.panel.get<pn::Agents>();
    if (!p) return maya::Panel::empty();
    const auto now  = maya::anim_now();
    const auto held = held_commands(m);
    const auto rows = pa::layout(m.d.agents, m.d.jobs, held);
    const std::size_t running = pa::running(m.d.agents, /*background_only=*/false);
    // The cursor's row; the top one while what it was on is leaving the list.
    std::string at = background_selection(m, p->selected, held);
    if (!pa::find(m.d.agents, at) && !pa::find_job(m.d.jobs, at) && !pa::find_held(held, at))
        at = pa::default_selection(m.d.agents, m.d.jobs, held);
    const Info* sel = pa::find(m.d.agents, at);
    const std::size_t running_jobs = pa::running_jobs(m.d.jobs);
    const pa::Job* job = sel ? nullptr : pa::find_job(m.d.jobs, at);
    const pa::Held* hold = sel || job ? nullptr : pa::find_held(held, at);

    Panel::Config cfg;
    cfg.header_rule = false;
    // One name for the one place, whatever is in it.
    cfg.title = " Background ";
    if (const auto n = running + running_jobs + held.size(); n > 0)
        cfg.title += "\xc2\xb7 " + std::to_string(n) + " running ";
    cfg.accent    = role_background;
    cfg.min_width = kPanelWide;
    cfg.scroll    = nullptr;

    if (rows.empty()) {
        cfg.prebuilt.push_back(pane::Empty{
            "Nothing is running in the background.",
            "Work that keeps going while you and the agent carry on shows up here. Ask for it "
            "\"in the background\", or press ctrl+b while the agent waits on a command or a subagent."});
        cfg.viewport_h = 2;
    } else {
        std::size_t type_w = 0;
        for (const auto& r : rows)
            if (r.agent)
                type_w = std::max(type_w, r.agent->agent_type.size() + 3 * static_cast<std::size_t>(r.depth));
        static const std::vector<std::string> kNoLog;
        const auto log_of = [&](const pa::Job& j) -> const std::vector<std::string>& {
            const auto it = p->logs.find(j.id);
            return it != p->logs.end() ? it->second : kNoLog;
        };
        const pa::Row* prev = nullptr;
        for (const auto& r : rows) {
            if (!prev || prev->section != r.section)
                cfg.items.push_back(section_header(SectionHeader{
                    std::string{section_title(r.section)},
                    r.section == pa::Section::Waiting ? warn
                    : r.section == pa::Section::Running ? role_background : muted}));
            prev = &r;
            if ((r.agent && sel == r.agent) || (r.job && job == r.job) || (r.held && hold == r.held))
                cfg.selected = static_cast<int>(cfg.items.size());
            if (r.held) {
                cfg.items.push_back(held_row(*r.held, now));
            } else if (r.agent) {
                auto row = agent_row(*r.agent, now, type_w, r.depth);
                // The one you are inside right now.
                row.active = m.ui.agent_view && m.ui.agent_view->id == r.agent->id;
                cfg.items.push_back(std::move(row));
            } else {
                cfg.items.push_back(job_row(*r.job, log_of(*r.job), now));
            }
        }
        cfg.viewport_h = std::min(static_cast<int>(cfg.items.size()), 10);
    }
    // The spinners and the elapsed clocks move on their own.
    if (running + running_jobs + held.size() > 0) maya::anim::keep_animating_after(100);

    if (hold) {
        cfg.footer.push_back(pane::Rule{});
        held_detail(cfg.footer, *hold);
    } else if (sel) {
        cfg.footer.push_back(pane::Rule{});
        agent_detail(cfg.footer, *sel, now);
    } else if (job) {
        cfg.footer.push_back(pane::Rule{});
        const auto it = p->logs.find(job->id);
        job_detail(cfg.footer, m, *job, it != p->logs.end() ? it->second : std::vector<std::string>{});
    }

    const bool live = (sel && sel->state == State::Running) || (job && job->running);
    if (p->confirm_stop && (sel || job)) {
        cfg.note = "x again to stop " + (sel ? sel->agent_type : pa::short_name(*job, 36))
                 + " \xc2\xb7 any other key cancels";
    } else if (!m.s.status.empty() && m.s.status != "ready" && m.s.status != p->status_before
               && m.s.status_active(now)) {
        // The list covers the status row, so what a key answered, and what
        // ended meanwhile, is said here. Without the way to the place you
        // are already in.
        std::string said = m.s.status;
        for (std::string_view here : {" \xc2\xb7 ^D to watch", " \xc2\xb7 ^D to go inside", " \xc2\xb7 ^D"})
            if (const auto i = said.find(here); i != std::string::npos) said.erase(i, here.size());
        cfg.note = std::move(said);
    }

    cfg.footer.push_back(pane::Gap{});
    std::vector<Hint> keys;
    if (sel) keys.push_back({"Enter", "go inside", 5, role_brand_alt});
    if (job || hold) keys.push_back({"Enter", "all output", 5, role_brand_alt});
    if (rows.size() > 1) keys.push_back({mark::updown, "select", 3});
    if ((live && sel && !sel->background) || (hold && hold->movable))
        keys.push_back({"b", "background", 4, info});
    if (live) keys.push_back({"x", p->confirm_stop ? "confirm stop" : "stop", 4, danger});
    keys.push_back({"Esc", "close", 4});
    cfg.footer.push_back(key_hints(std::move(keys)));

    return Panel{std::move(cfg)}.build();
}

}  // namespace xibe::ui
