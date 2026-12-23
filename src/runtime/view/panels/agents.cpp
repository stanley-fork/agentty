// agents.cpp — the Agents panel (^D, #156).
//
// The switcher for subagents, the way ^J is for threads: every agent this
// session started, as a tree (an agent's own subagents under it), what the
// selected one is doing right now, and Enter to go inside it. Inside, the
// screen is its conversation, drawn by the main transcript code, and the
// composer talks to it.
//
//   ╭─────────────── Agents · 2 running ────────────────╮
//   │  RUNNING                                          │
//   │ ▌⠋ explorer   map the auth flow      ↗ 2m 13s     │
//   │  ⠋ └ reviewer check the parser            41s     │
//   │  FINISHED                                         │
//   │  ✓ coder      fix the login test  done · 3m ago   │
//   │ ───────────────────────────────────────────────── │
//   │  map the auth flow                                │
//   │  explorer · sonnet · turn 7/64 · 14 tools         │
//   │  ✓ Read   src/auth/login.cpp              180ms   │
//   │     ┊ The login flow starts in handle_login() …   │
//   │  Enter go inside · ↑↓ agent · b bg · x stop · Esc │
//   ╰───────────────────────────────────────────────────╯
//
// The rows are the registry snapshot on the Model (AgentsChanged); nothing
// here reads the registry itself.

#include "panels_prologue.hpp"

#include "xibe/runtime/panel/agents.hpp"
#include "xibe/runtime/view/agent_report.hpp"
#include "xibe/runtime/view/look.hpp"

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

// The feed's pieces: its first line is the runner's status header
// ("◆ explorer · turn 3/64 · 14 tools · 2m 3s"); what the agent has written
// follows a U+E01E marker.
struct Feed {
    std::string turn_tools;            // "turn 3/64 · 14 tools"
    std::vector<std::string> said;     // its newest prose lines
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

    constexpr std::string_view kSaid = "\xee\x80\x9e";
    if (const auto p = feed.rfind(kSaid); p != std::string_view::npos) {
        std::string_view said = feed.substr(p + kSaid.size());
        std::vector<std::string_view> lines;
        for (std::size_t at = 0; at <= said.size();) {
            const auto e = said.find('\n', at);
            const auto line = said.substr(at, e == std::string_view::npos ? e : e - at);
            if (line.find_first_not_of(" \t") != std::string_view::npos) lines.push_back(line);
            if (e == std::string_view::npos) break;
            at = e + 1;
        }
        constexpr std::size_t kSaidRows = 3;
        const std::size_t from = lines.size() > kSaidRows ? lines.size() - kSaidRows : 0;
        for (std::size_t i = from; i < lines.size(); ++i) f.said.push_back(plain_line(lines[i]));
    }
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
    row.leading_style = a.state == State::Running ? fg_of(fg) : fg_of(text_secondary);

    // Most telling first: the cell is cut from the right when space runs out.
    std::string tail;
    if (a.state == State::Running) {
        if (a.background) tail += std::string{mark::external} + " ";
        tail += elapsed(now - a.started);
        if (const auto n = unread(a); n > 0)
            tail += " \xc2\xb7 " + std::to_string(n) + " queued";
    } else {
        tail += std::string{tools::agent_jobs::state_name(a.state)} + " \xc2\xb7 " + ago(a.ended, now);
    }
    row.trailing       = std::move(tail);
    row.trailing_style = a.state == State::Running && a.background ? fg_of(info) : fg_dim(muted);
    return row;
}

// The selected agent, under the list: what it's doing, what it said, what
// it was told.
void agent_detail(std::vector<Element>& out, const Info& a, std::chrono::steady_clock::time_point now) {
    const Feed f = parse_feed(a.feed);
    out.push_back(pane::Lede{a.title});
    std::string facts = a.agent_type;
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
        // What it has written, on the rail its calls' output uses.
        for (const auto& line : f.said)
            out.push_back(pane::ChildOutput{.text = line});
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

// The name in full ink, then what it last printed, dim: every job's state
// readable without selecting it.
Panel::Item job_row(const pa::Job& j, const std::vector<std::string>& log,
                    std::chrono::steady_clock::time_point now) {
    Panel::Item row;
    row.badge = j.running ? spinner() : j.stopped() ? std::string{mark::stop}
              : j.failed() ? std::string{mark::fail} : std::string{mark::ok};
    row.badge_style = fg_bold(j.running ? info : j.stopped() ? muted : j.failed() ? danger : success);
    const std::string name = pa::short_name(j, 36);
    row.leading = name;
    if (j.running && !log.empty()) row.leading += "   " + one_line(log.back());
    row.leading_style = fg_dim(muted);
    for (int i = 0; i < static_cast<int>(name.size()); ++i) row.highlight.push_back(i);
    row.highlight_fg = j.running ? fg : text_secondary;
    row.trailing = j.running ? elapsed(now - j.started) : job_outcome(j) + " \xc2\xb7 " + ago(j.ended, now);
    row.trailing_style = fg_dim(muted);
    return row;
}

// The selected command: what it is, how it stands, its newest output.
void job_detail(std::vector<Element>& out, const Model& m, const pa::Job& j,
                const std::vector<std::string>& log, bool expanded) {
    const std::string name = tools::bg_jobs::job_name(j.command);
    const std::string full = one_line(j.command);
    out.push_back(pane::Lede{name});
    if (full != name) out.push_back(pane::Note{"$ " + full});
    std::string facts = j.id;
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
    // Expanded: what the terminal has room for beside the list and chrome.
    const std::size_t kRows = expanded
        ? static_cast<std::size_t>(std::clamp(panel_terminal_rows() - 24, 6, 40)) : 5;
    // Without a log file, an ended job still has the tail it reported.
    const auto lines = log.empty() && !j.running ? tools::bg_jobs::last_lines(j.tail, kRows) : log;
    for (std::size_t i = lines.size() > kRows ? lines.size() - kRows : 0; i < lines.size(); ++i)
        out.push_back(pane::ChildOutput{.text = lines[i], .failed = j.failed()});
    if (lines.empty())
        out.push_back(pane::Note{j.running ? "No output yet." : "It printed nothing."});
    if (!j.log.empty() && (expanded || !j.running)) out.push_back(pane::Help{"Full output: " + j.log});
}

}  // namespace

Element agents_panel(const Model& m) {
    const auto* p = m.ui.panel.get<pn::Agents>();
    if (!p) return maya::Panel::empty();
    const auto now  = maya::anim_now();
    const auto rows = pa::ordered(m.d.agents);
    const std::size_t running = pa::running(m.d.agents, /*background_only=*/false);
    const Info* sel = pa::find(m.d.agents, p->selected);
    const auto jobs = pa::ordered_jobs(m.d.jobs);
    const std::size_t running_jobs = pa::running_jobs(m.d.jobs);
    const pa::Job* job = sel ? nullptr : pa::find_job(m.d.jobs, p->selected);

    Panel::Config cfg;
    cfg.header_rule = false;
    // "Agents" while there are only agents; both kinds share the wider name.
    cfg.title = jobs.empty() && !rows.empty() ? " Agents " : " Background ";
    if (const auto n = running + running_jobs; n > 0)
        cfg.title += "\xc2\xb7 " + std::to_string(n) + " running ";
    cfg.accent    = role_brand_alt;
    cfg.min_width = kPanelWide;
    cfg.scroll    = nullptr;

    if (rows.empty() && jobs.empty()) {
        cfg.prebuilt.push_back(pane::Empty{
            "Nothing is running in the background.",
            "Ask for work \"in the background\", or press ctrl+b while a command holds up the turn."});
        cfg.viewport_h = 2;
    } else {
        std::size_t type_w = 0;
        for (const auto* a : rows)
            type_w = std::max(type_w, a->agent_type.size()
                                      + 3 * static_cast<std::size_t>(pa::depth(m.d.agents, *a)));
        bool in_finished = false;
        if (!rows.empty() && rows.front()->state == State::Running)
            cfg.items.push_back(section_header(SectionHeader{"Running", info}));
        for (const auto* a : rows) {
            if (a->state != State::Running && !in_finished && pa::depth(m.d.agents, *a) == 0) {
                cfg.items.push_back(section_header(SectionHeader{"Finished", muted}));
                in_finished = true;
            }
            if (sel == a) cfg.selected = static_cast<int>(cfg.items.size());
            auto row = agent_row(*a, now, type_w, pa::depth(m.d.agents, *a));
            // The one you are inside right now.
            row.active = m.ui.agent_view && m.ui.agent_view->id == a->id;
            cfg.items.push_back(std::move(row));
        }
        if (!jobs.empty())
            cfg.items.push_back(section_header(SectionHeader{"Commands", running_jobs > 0 ? info : muted}));
        static const std::vector<std::string> kNoLog;
        const auto log_of = [&](const pa::Job& j) -> const std::vector<std::string>& {
            const auto it = p->logs.find(j.id);
            return it != p->logs.end() ? it->second : kNoLog;
        };
        for (const auto* j : jobs) {
            if (job == j) cfg.selected = static_cast<int>(cfg.items.size());
            cfg.items.push_back(job_row(*j, log_of(*j), now));
        }
        cfg.viewport_h = std::min(static_cast<int>(cfg.items.size()), 9);
    }
    // The spinners and the elapsed clocks move on their own.
    if (running + running_jobs > 0) maya::anim::keep_animating_after(100);

    if (sel) {
        cfg.footer.push_back(pane::Rule{});
        agent_detail(cfg.footer, *sel, now);
    } else if (job) {
        cfg.footer.push_back(pane::Rule{});
        const auto it = p->logs.find(job->id);
        job_detail(cfg.footer, m, *job, it != p->logs.end() ? it->second : std::vector<std::string>{},
                   p->expanded);
    }

    const bool live = (sel && sel->state == State::Running) || (job && job->running);
    if (p->confirm_stop && (sel || job))
        cfg.note = "x again to stop " + (sel ? sel->agent_type : pa::short_name(*job, 36))
                 + " \xc2\xb7 any other key cancels";

    cfg.footer.push_back(pane::Gap{});
    std::vector<Hint> keys;
    if (sel) keys.push_back({"Enter", "go inside", 5, role_brand_alt});
    if (job) keys.push_back({"Enter", p->expanded ? "less output" : "more output", 5, role_brand_alt});
    if (rows.size() + jobs.size() > 1)
        keys.push_back({mark::updown, jobs.empty() ? "agent" : "select", 4});
    if (live && sel && !sel->background) keys.push_back({"b", "background", 4, info});
    if (live) keys.push_back({"x", p->confirm_stop ? "confirm stop" : "stop", 3, danger});
    keys.push_back({"Esc", "close", 4});
    cfg.footer.push_back(key_hints(std::move(keys)));

    return Panel{std::move(cfg)}.build();
}

}  // namespace xibe::ui
