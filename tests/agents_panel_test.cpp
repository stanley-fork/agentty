// The Agents panel (#156): rows, the selected agent's detail, the message
// box and the keys, rendered for real, plus the reducer's arms and the
// composer's ◆ chip. Set XIBE_SHOW_FRAMES=1 to print the frames.

#include "agtest.hpp"

#include "xibe/runtime/app/update.hpp"
#include "xibe/runtime/app/subscribe.hpp"
#include "xibe/runtime/app/deps.hpp"
#include "xibe/runtime/model.hpp"
#include "xibe/runtime/view/panels.hpp"
#include "xibe/runtime/view/composer.hpp"
#include "xibe/runtime/panel/agents.hpp"
#include "xibe/runtime/view/look.hpp"
#include "xibe/runtime/view/thread/turn/turn.hpp"
#include "xibe/runtime/view/thread/thread.hpp"
#include "xibe/runtime/view/status_bar/title_chip.hpp"
#include "xibe/runtime/view/status_bar/phase_chip.hpp"
#include "xibe/runtime/view/shown.hpp"
#include "xibe/runtime/view/agent_report.hpp"
#include "xibe/runtime/view/thread/conversation.hpp"

#include <maya/widget/xibe/turn.hpp>

#include <maya/print.hpp>
#include <maya/render/canvas.hpp>
#include <maya/render/renderer.hpp>
#include <maya/style/theme.hpp>
#include <maya/widget/xibe/app_layout.hpp>
#include "xibe/runtime/view/changes_strip.hpp"
#include "xibe/runtime/view/status_bar/status_bar.hpp"
#include "xibe/runtime/view/view.hpp"
#include <maya/core/render_context.hpp>
#include "xibe/runtime/view/helpers.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace pn = xibe::ui::panel;
namespace aj = xibe::tools::agent_jobs;
using namespace xibe;
using namespace std::chrono_literals;

namespace {

store::Settings g_settings;

void install_stub_deps() {
    app::install_deps(app::Deps{
        .stream         = [](const maya::unlocked&, auto, auto) {},
        .save_thread    = [](const auto&) {},
        .delete_thread  = [](const auto&) {},
        .load_threads   = [] { return std::vector<Thread>{}; },
        .load_thread    = [](const auto&) -> std::optional<Thread> { return std::nullopt; },
        .load_settings  = [] { return g_settings; },
        .save_settings  = [](const store::Settings& x) { g_settings = x; },
        .new_thread_id  = [] { return ThreadId{}; },
        .title_from     = [](std::string_view t) { return std::string{t}; },
        .auth           = auth::AuthHeader{auth::ApiKeyHeader{std::string{}}},
    });
}

bool has(const std::string& s, std::string_view n) { return s.find(n) != std::string::npos; }

bool pa_has(const std::vector<aj::Info>& agents, const std::string& id) {
    for (const auto& a : agents)
        if (a.id == id) return true;
    return false;
}

std::string frame(const Model& m, int w = 100) {
    auto out = maya::render_to_string(ui::agents_panel(m), w);
    if (std::getenv("XIBE_SHOW_FRAMES")) std::printf("%s\n\n", out.c_str());
    return out;
}

std::vector<aj::Info> sample() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<aj::Info> v;
    aj::Info a;
    a.id = "sa-1b1a8"; a.agent_type = "explorer"; a.title = "Map the auth flow";
    a.model = "claude-sonnet-4-5"; a.background = true; a.state = aj::State::Running;
    a.started = now - 133s;
    a.feed = "\xe2\x97\x86 explorer \xc2\xb7 turn 7/64 \xc2\xb7 14 tools \xc2\xb7 2m 13s\n"
             "  \xe2\x9c\x93 read src/auth/login.cpp\n"
             "\xee\x80\x9e" "The login flow starts in handle_login(), which\n"
             "checks the session cookie before the token.";
    ToolUse::Child c1; c1.id = "c1"; c1.name = "read";
    c1.args = nlohmann::json{{"path", "src/auth/login.cpp"}};
    c1.state = ToolUse::Child::State::Done; c1.ms = 180;
    ToolUse::Child c2; c2.id = "c2"; c2.name = "grep";
    c2.args = nlohmann::json{{"pattern", "refresh_token"}};
    c2.state = ToolUse::Child::State::Running;
    a.children = {c1, c2};
    a.notes = {aj::Note{aj::From::User, "also check the refresh path", true},
               aj::Note{aj::From::User, "and the logout handler", false}};
    v.push_back(a);

    aj::Info b;
    b.id = "sa-2c2b9"; b.agent_type = "coder"; b.title = "Fix the login test";
    b.state = aj::State::Running; b.started = now - 41s;
    v.push_back(b);

    aj::Info c;
    c.id = "sa-3d3ca"; c.agent_type = "reviewer"; c.title = "Review the diff";
    c.background = true; c.state = aj::State::Done;
    c.started = now - 400s; c.ended = now - 180s;
    c.report = "Subagent report (reviewer, 9 turns):\noutcome: complete\n"
               "session_id: sa-3d3ca\n\nNo blocking issues. Two nits in auth.cpp.";
    v.push_back(c);
    return v;
}

// The whole screen (transcript, agent window, composer, status bar), as text.
std::string screen(const Model& m, int width = 100, int height = 40) {
    maya::RenderContext ctx{width, height, maya::render_generation(), /*auto_height=*/true};
    maya::RenderContextGuard guard(ctx);
    auto root = ui::view(m);
    maya::StylePool pool;
    maya::Canvas canvas(width, height, &pool);
    canvas.clear();
    maya::render_tree(root, canvas, pool, maya::theme::native, true);
    std::string out;
    for (int y = 0; y <= canvas.max_content_row(); ++y) {
        std::string line;
        for (int x = 0; x < width; ++x) {
            const char32_t ch = canvas.get(x, y).character;
            if (ch) line += ui::utf8_encode(ch);
            else line += ' ';
        }
        while (!line.empty() && line.back() == ' ') line.pop_back();
        out += line + "\n";
    }
    if (std::getenv("XIBE_SHOW_FRAMES")) std::printf("%s\n", out.c_str());
    return out;
}

Model open_with(std::vector<aj::Info> agents) {
    Model m;
    auto [m1, c1] = app::update(std::move(m), Msg{AgentsChanged{std::move(agents)}});
    auto [m2, c2] = app::update(std::move(m1), Msg{OpenAgents{}});
    return std::move(m2);
}

// The sample, with the cursor on the explorer (the background runner).
Model open_on_explorer() {
    Model m = app::update(open_with(sample()), Msg{AgentsMove{+1}}).first;
    REQUIRE(m.ui.panel.get<pn::Agents>()->selected == "sa-1b1a8");
    return m;
}

}  // namespace

TEST_CASE("agents panel: empty state says how to start one") {
    install_stub_deps();
    Model m = open_with({});
    const auto f = frame(m);
    CHECK(has(f, "Background"));
    CHECK(has(f, "Nothing is running in the background"));
    CHECK(has(f, "ctrl+b"));
    CHECK(has(f, "Esc"));
}

TEST_CASE("agents panel: rows, detail, message box") {
    install_stub_deps();
    Model m = open_with(sample());
    const auto* p = m.ui.panel.get<pn::Agents>();
    REQUIRE(p);
    CHECK(p->selected == "sa-2c2b9");   // the top row: what the turn is waiting on
    m = app::update(std::move(m), Msg{AgentsMove{+1}}).first;
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "sa-1b1a8");
    const auto f = frame(m);
    CHECK(has(f, "Background \xc2\xb7 2 running"));   // one name, whatever is in it
    // Grouped by what you can do about it, in this order.
    REQUIRE(has(f, "THE TURN IS WAITING ON"));
    REQUIRE(has(f, "RUNNING IN THE BACKGROUND"));
    REQUIRE(has(f, "FINISHED"));
    CHECK(f.find("THE TURN IS WAITING ON") < f.find("coder"));
    CHECK(f.find("coder") < f.find("RUNNING IN THE BACKGROUND"));
    CHECK(f.find("RUNNING IN THE BACKGROUND") < f.find("explorer"));
    CHECK(f.find("explorer") < f.find("FINISHED"));
    CHECK(f.find("FINISHED") < f.find("reviewer"));
    CHECK(has(f, "explorer"));
    CHECK(has(f, "Map the auth flow"));
    CHECK(has(f, "Its report is posted when it finishes"));   // what happens next
    CHECK(has(f, "1 queued"));
    CHECK(has(f, "turn 7/64"));
    CHECK(has(f, "claude-sonnet-4-5"));
    CHECK(has(f, "login.cpp"));
    CHECK(has(f, "checks the session cookie"));
    CHECK(has(f, "also check the refresh path"));
    CHECK(has(f, "delivered"));
    CHECK(has(f, "queued for its next step"));
    CHECK(has(f, "go inside"));
    CHECK(has(f, "x stop"));
    CHECK_FALSE(has(f, "b background"));   // already in the background
}

TEST_CASE("agents panel: an attached runner offers ^B, a finished one its report") {
    install_stub_deps();
    Model m1 = open_with(sample());
    CHECK(m1.ui.panel.get<pn::Agents>()->selected == "sa-2c2b9");
    const auto f = frame(m1);
    CHECK(has(f, "b background"));
    CHECK(has(f, "starting"));
    auto [m2, c2] = app::update(std::move(m1), Msg{AgentsMove{+2}});
    CHECK(m2.ui.panel.get<pn::Agents>()->selected == "sa-3d3ca");
    const auto g = frame(m2);
    CHECK(has(g, "done"));
    CHECK(has(g, "No blocking issues"));
    CHECK_FALSE(has(g, "outcome:"));       // the header block isn't the report
    CHECK_FALSE(has(g, "x stop"));
    auto [m3, c3] = app::update(std::move(m2), Msg{AgentsMove{+9}});
    CHECK(m3.ui.panel.get<pn::Agents>()->selected == "sa-3d3ca");   // clamped
}

TEST_CASE("agents panel: an agent that is only thinking shows the thought, not 'starting'") {
    install_stub_deps();
    auto agents = sample();
    for (auto& a : agents)
        if (a.id == "sa-2c2b9")
            a.feed = "\xe2\x97\x86 coder \xc2\xb7 turn 1/80 \xc2\xb7 0 tools \xc2\xb7 41s\n"
                     "\n\xee\x80\x9e"
                     "\xee\x80\x9f" "The test fails on the cookie path.\n"
                     "\xee\x80\x9f" "Read login_test.cpp before touching the handler.";
    Model m = open_with(std::move(agents));
    REQUIRE(m.ui.panel.get<pn::Agents>()->selected == "sa-2c2b9");
    const auto f = frame(m);
    CHECK(has(f, "turn 1/80"));
    CHECK(has(f, "The test fails on the cookie path."));
    CHECK(has(f, "Read login_test.cpp before touching the handler."));
    CHECK_FALSE(has(f, "starting"));
    CHECK_FALSE(has(f, "\xee\x80\x9f"));   // the mark is never drawn
}

TEST_CASE("agents panel: the two-press stop") {
    install_stub_deps();
    Model m = open_on_explorer();
    auto [m3, c3] = app::update(std::move(m), Msg{AgentsStop{}});
    CHECK(m3.ui.panel.get<pn::Agents>()->confirm_stop);
    CHECK(c3.is_none());
    CHECK(has(frame(m3), "x again to stop explorer"));
    auto [m4, c4] = app::update(std::move(m3), Msg{AgentsStop{}});
    CHECK_FALSE(m4.ui.panel.get<pn::Agents>()->confirm_stop);
    CHECK_FALSE(c4.is_none());
    auto [m5, c5] = app::update(std::move(m4), Msg{CloseAgents{}});
    CHECK_FALSE(m5.ui.panel.get<pn::Agents>());
}

TEST_CASE("agents panel: b moves what the turn waits on, and answers on every row") {
    install_stub_deps();
    Model m = open_with(sample());
    REQUIRE(m.ui.panel.get<pn::Agents>()->selected == "sa-2c2b9");   // coder: the turn waits on it
    auto [m1, c1] = app::update(std::move(m), Msg{AgentsBackground{}});
    CHECK_FALSE(c1.is_none());
    CHECK(has(m1.s.status, "\xe2\x86\x97 moved to the background \xc2\xb7 its report arrives when it's done \xc2\xb7 coder"));
    // Already there, or over: the key says so rather than doing nothing.
    Model m2 = app::update(std::move(m1), Msg{AgentsMove{+1}}).first;
    m2 = app::update(std::move(m2), Msg{AgentsBackground{}}).first;
    CHECK(has(m2.s.status, "explorer is already in the background"));
    // The list covers the status row, so the answer is said in the list.
    CHECK(has(frame(m2), "explorer is already in the background"));
    Model m3 = app::update(std::move(m2), Msg{AgentsMove{+9}}).first;
    m3 = app::update(std::move(m3), Msg{AgentsBackground{}}).first;
    CHECK(has(m3.s.status, "reviewer has finished"));
}

TEST_CASE("agents: inside one the turn waits on, Ctrl+B moves that one") {
    install_stub_deps();
    const maya::KeyEvent ctrl_b{maya::CharKey{U'b'}, {.ctrl = true}, {}};
    Model m = app::update(open_with(sample()), Msg{OpenAgentView{"sa-2c2b9"}}).first;   // coder
    REQUIRE(m.ui.agent_view);
    CHECK(has(screen(m), "ctrl+b background \xc2\xb7 esc back"));   // the footer offers it
    m.ui.composer.text = "a note for coder";
    auto key = app::on_key(m, ctrl_b);
    REQUIRE(key);
    auto [m1, c1] = app::update(std::move(m), std::move(*key));
    CHECK_FALSE(c1.is_none());
    CHECK(has(m1.s.status, "moved to the background \xc2\xb7 its report arrives when it's done \xc2\xb7 coder"));
    CHECK(m1.ui.composer.text == "a note for coder");   // the box is never sent
    CHECK(m1.ui.agent_view);                             // and you stay where you were

    // One already in the background: no offer, and the key says why.
    Model e = app::update(open_with(sample()), Msg{OpenAgentView{"sa-1b1a8"}}).first;
    CHECK_FALSE(has(screen(e), "ctrl+b background"));
    e = app::update(std::move(e), Msg{MoveToBackground{}}).first;
    CHECK(has(e.s.status, "explorer is already in the background"));
    Model r = app::update(open_with(sample()), Msg{OpenAgentView{"sa-3d3ca"}}).first;
    r = app::update(std::move(r), Msg{MoveToBackground{}}).first;
    CHECK(has(r.s.status, "reviewer has finished"));
}

TEST_CASE("agents: going inside an agent shows its conversation, and Esc comes back") {
    install_stub_deps();
    Model m = open_on_explorer();
    m.ui.composer.text = "half-written main draft";
    // Enter in ^D goes inside the selected agent.
    auto [m1, c1] = app::update(std::move(m), Msg{AgentsSend{}});
    REQUIRE(m1.ui.agent_view);
    CHECK(m1.ui.agent_view->id == "sa-1b1a8");
    CHECK_FALSE(m1.ui.panel.get<pn::Agents>());
    CHECK(m1.ui.composer.text.empty());                 // the agent's own box
    CHECK(c1.is_none());                                // a window: nothing of the main screen moves
    CHECK(ui::title_chip_config(m1).title == "Map the auth flow");
    CHECK(has(screen(m1), "\xe2\x97\x86 explorer \xc2\xb7 Map the auth flow"));   // the window's label
    CHECK(has(screen(m1), "esc back"));                 // its footer: the keys
    CHECK_FALSE(has(screen(m1), "message explorer"));  // no composer under it
    CHECK(has(ui::composer_config(m1).placeholder_text, "message explorer"));

    // Its transcript arrives and is what the window draws; the transcript
    // under it stays the main thread's.
    tools::agent_jobs::Transcript t;
    t.rev = 3; t.live = true;
    Message ask; ask.role = Role::User; ask.text = "Map the auth flow in src/auth.";
    Message said; said.role = Role::Assistant; said.text = "Starting with login.cpp.";
    t.messages = {ask, said};
    auto [m2, c2] = app::update(std::move(m1), Msg{AgentTranscript{"sa-1b1a8", t}});
    CHECK(m2.ui.agent_view->thread.messages.size() == 2);
    CHECK(ui::shown(m2).messages.empty());              // outside the window: the main thread
    CHECK_FALSE(ui::viewing_agent(m2));
    {
        ui::AgentPass pass;
        CHECK(ui::viewing_agent(m2));
        CHECK(ui::shown(m2).messages.size() == 2);
    }
    const auto conv = screen(m2);
    CHECK(has(conv, "Map the auth flow in src/auth."));
    CHECK(has(conv, "Starting with login.cpp."));

    // The composer talks to it: the message queues under its transcript.
    m2.ui.composer.text = "also check the refresh path";
    m2.ui.composer.cursor = static_cast<int>(m2.ui.composer.text.size());
    auto [m3, c3] = app::update(std::move(m2), Msg{ComposerEnter{}});
    CHECK(m3.ui.composer.text.empty());
    CHECK(m3.ui.agent_view->queued.size() == 1);
    CHECK_FALSE(c3.is_none());
    CHECK(m3.d.current.messages.empty());               // nothing went to the main thread

    // Esc goes back to the list it was opened from, on its row, and gives
    // the main draft back.
    auto [m4, c4] = app::update(std::move(m3), Msg{CloseAgentView{}});
    CHECK_FALSE(m4.ui.agent_view);
    CHECK(m4.ui.composer.text == "half-written main draft");
    CHECK(c4.is_none());                                // the window closes; nothing else moves
    REQUIRE(m4.ui.panel.get<pn::Agents>());
    CHECK(m4.ui.panel.get<pn::Agents>()->selected == "sa-1b1a8");
    CHECK(has(frame(m4), "Map the auth flow"));
    // And Esc there closes it: the main screen, as before any of this.
    auto [m5, c5] = app::update(std::move(m4), Msg{CloseAgents{}});
    CHECK_FALSE(m5.ui.panel.get<pn::Agents>());
    CHECK_FALSE(m5.ui.agent_view);
}

TEST_CASE("agents: the window scrolls through a long agent conversation") {
    install_stub_deps();
    Model m = open_on_explorer();
    auto [m1, c1] = app::update(std::move(m), Msg{AgentsSend{}});
    tools::agent_jobs::Transcript t;
    t.rev = 1; t.live = true;
    Message ask; ask.role = Role::User; ask.text = "Map it.";
    t.messages.push_back(ask);
    for (int i = 0; i < 40; ++i) {
        Message said; said.role = Role::Assistant;
        said.text = "Paragraph " + std::to_string(i) + " of what it found.";
        t.messages.push_back(said);
        Message u; u.role = Role::User; u.text = "more " + std::to_string(i);
        t.messages.push_back(u);
    }
    auto [m2, c2] = app::update(std::move(m1), Msg{AgentTranscript{"sa-1b1a8", t}});
    const auto tail = screen(m2);
    CHECK(has(tail, "more 39"));                        // the newest rows
    CHECK_FALSE(has(tail, "Map it."));
    CHECK(has(tail, "earlier rows"));                   // how much is above
    CHECK(has(tail, "scroll"));                         // the keys, in the window's footer
    CHECK(has(tail, "type to message"));
    // No composer under the window until the user starts a message.
    CHECK(ui::composer_covered(m2));
    CHECK_FALSE(has(tail, "it reads it before its next step"));
    REQUIRE(m2.ui.agent_view->scroll.max > 0);          // written back at paint

    // ↑ scrolls three rows, ↓ back; Shift+↑ a page.
    auto press = [](Model mm, maya::KeyEvent ev) {
        auto msg = app::on_key(mm, ev);
        REQUIRE(msg);
        return std::move(app::update(std::move(mm), std::move(*msg)).first);
    };
    const maya::KeyEvent up{maya::SpecialKey::Up, {}, {}};
    const maya::KeyEvent down{maya::SpecialKey::Down, {}, {}};
    m2 = press(std::move(m2), up);
    CHECK(m2.ui.agent_view->scroll.up == 3);
    m2 = press(std::move(m2), up);
    CHECK(m2.ui.agent_view->scroll.up == 6);
    m2 = press(std::move(m2), down);
    CHECK(m2.ui.agent_view->scroll.up == 3);
    maya::KeyEvent shift_up = up;
    shift_up.mods.shift = true;
    m2 = press(std::move(m2), shift_up);
    CHECK(m2.ui.agent_view->scroll.up == 3 + std::max(1, m2.ui.agent_view->scroll.page));
    m2 = press(std::move(m2), maya::KeyEvent{maya::SpecialKey::End, {}, {}});
    CHECK(m2.ui.agent_view->scroll.up == 0);

    // Typing uncovers the composer, and then the arrows are the draft's.
    m2.ui.composer.text = "also";
    m2.ui.composer.cursor = 4;
    CHECK_FALSE(ui::composer_covered(m2));
    if (auto msg = app::on_key(m2, up))
        m2 = std::move(app::update(std::move(m2), std::move(*msg)).first);
    CHECK(m2.ui.agent_view->scroll.up == 0);
    m2.ui.composer.text.clear();
    m2.ui.composer.cursor = 0;

    auto [m3, c3] = app::update(std::move(m2), Msg{AgentViewScroll{kAgentScrollEnd}});
    CHECK(m3.ui.agent_view->scroll.up == m3.ui.agent_view->scroll.max);
    const auto top = screen(m3);
    CHECK_FALSE(has(top, "more 39"));
    CHECK(has(top, "newer rows"));
    auto [m4, c4] = app::update(std::move(m3), Msg{AgentViewScroll{-kAgentScrollEnd}});
    CHECK(m4.ui.agent_view->scroll.up == 0);
    CHECK(has(screen(m4), "more 39"));
}

TEST_CASE("agents: inside an agent there's no welcome screen, and the status bar is its state") {
    install_stub_deps();
    Model m = open_on_explorer();
    auto [m1, c1] = app::update(std::move(m), Msg{AgentsSend{}});
    REQUIRE(m1.ui.agent_view);
    // Before its transcript lands: a quiet row, never the main splash.
    const auto s = screen(m1);
    CHECK_FALSE(has(s, "calm middleware"));
    CHECK_FALSE(has(s, "type to begin"));
    CHECK(has(s, "opening its conversation"));
    CHECK(has(s, "working"));                          // its state, not the main "Ready"
    CHECK_FALSE(has(s, "Ready"));
    CHECK(ui::phase_chip_config(m1).verb == "working");
    // An assistant reply without its own model names the agent's.
    tools::agent_jobs::Transcript t;
    t.rev = 1; t.live = true;
    Message ask; ask.role = Role::User; ask.text = "Map it.";
    Message said; said.role = Role::Assistant; said.text = "On it.";
    t.messages = {ask, said};
    auto [m2, c2] = app::update(std::move(m1), Msg{AgentTranscript{"sa-1b1a8", t}});
    CHECK(has(screen(m2), "Sonnet"));

    // Inside the finished reviewer: done.
    auto [m3, c3] = app::update(std::move(m2), Msg{OpenAgentView{"sa-3d3ca"}});
    CHECK(ui::phase_chip_config(m3).verb == "done");
}

TEST_CASE("agents panel: a report's preview is plain text, not raw markdown") {
    install_stub_deps();
    auto agents = sample();
    agents[2].report = "Subagent report (reviewer, 2 turns):\noutcome: complete\n\n"
                       "**Outcome:** `a.txt` is the only file.\n- Directories: `.git/`\n## Notes";
    agents[2].resumable = true;
    Model m = open_with(agents);
    auto [m1, c1] = app::update(std::move(m), Msg{AgentsMove{+2}});
    const auto f = frame(m1);
    CHECK(has(f, "Outcome: a.txt is the only file."));
    CHECK(has(f, "\xe2\x80\xa2 Directories: .git/"));
    CHECK_FALSE(has(f, "**"));
    CHECK_FALSE(has(f, "`"));
    CHECK_FALSE(has(f, "## "));
    CHECK(has(f, "Go inside to carry it on"));
}

TEST_CASE("agents: writing to a finished agent carries it on") {
    install_stub_deps();
    auto agents = sample();
    agents[2].resumable = true;                         // the finished reviewer
    Model m;
    auto [m0, c0] = app::update(std::move(m), Msg{AgentsChanged{agents}});
    auto [m1, c1] = app::update(std::move(m0), Msg{OpenAgentView{"sa-3d3ca"}});
    REQUIRE(m1.ui.agent_view);
    CHECK(has(ui::composer_config(m1).placeholder_text, "carry it on"));
    m1.ui.composer.text = "and the tests?";
    m1.ui.composer.cursor = static_cast<int>(m1.ui.composer.text.size());
    auto [m2, c2] = app::update(std::move(m1), Msg{ComposerEnter{}});
    CHECK(m2.ui.composer.text.empty());
    CHECK(m2.ui.agent_view->queued == std::vector<std::string>{"and the tests?"});
    CHECK_FALSE(c2.is_none());                          // the resume
    // Refused: the words come back to the box, with the reason.
    auto [m3, c3] = app::update(std::move(m2), Msg{AgentResumeFailed{"sa-3d3ca", "its conversation wasn't kept"}});
    CHECK(m3.ui.agent_view->queued.empty());
    CHECK(m3.ui.composer.text == "and the tests?");
    CHECK(has(m3.s.status, "wasn't kept"));

    // Not resumable (a nested one): a toast, the draft stays.
    agents[2].resumable = false;
    auto [m4, c4] = app::update(std::move(m3), Msg{AgentsChanged{agents}});
    auto [m5, c5] = app::update(std::move(m4), Msg{ComposerEnter{}});
    CHECK(m5.ui.agent_view->queued.empty());
    CHECK(has(m5.s.status, "has finished"));
}

TEST_CASE("agents: Esc goes back the way you came, never to a view you didn't open") {
    install_stub_deps();
    auto agents = sample();
    aj::Info kid;
    kid.id = "sa-kid"; kid.parent = "sa-1b1a8"; kid.agent_type = "reviewer";
    kid.title = "Check the parser"; kid.state = aj::State::Running;
    kid.started = std::chrono::steady_clock::now();
    agents.push_back(kid);
    const auto selected = [](const Model& m) {
        const auto* p = m.ui.panel.get<pn::Agents>();
        return p ? p->selected : std::string{"(no panel)"};
    };

    // Straight into a nested agent from the list on the main screen. Esc
    // used to open its parent's conversation, which was never on screen.
    Model m;
    auto [m0, c0] = app::update(std::move(m), Msg{AgentsChanged{agents}});
    auto [m1, c1] = app::update(std::move(m0), Msg{OpenAgentView{"sa-kid"}});
    REQUIRE(m1.ui.agent_view);
    CHECK(m1.ui.agent_view->path == std::vector<std::string>{"sa-1b1a8"});
    CHECK(has(screen(m1), "\xe2\x97\x86 explorer \xe2\x80\xba reviewer"));   // the way in
    auto [m2, c2] = app::update(std::move(m1), Msg{CloseAgentView{}});
    CHECK_FALSE(m2.ui.agent_view);                    // not the parent's view
    CHECK(selected(m2) == "sa-kid");                  // the list, on its row
    auto [m3, c3] = app::update(std::move(m2), Msg{CloseAgents{}});
    CHECK_FALSE(m3.ui.agent_view);
    CHECK(selected(m3) == "(no panel)");

    // Into one agent, then from inside it into another: each Esc undoes
    // one step. view B -> list over A -> A -> list over main -> main.
    auto [a1, d1] = app::update(std::move(m3), Msg{OpenAgentView{"sa-1b1a8"}});
    auto [a2, d2] = app::update(std::move(a1), Msg{OpenAgents{}});
    REQUIRE(a2.ui.agent_view);                        // the list opens over the agent
    auto [a3, d3] = app::update(std::move(a2), Msg{OpenAgentView{"sa-kid"}});
    REQUIRE(a3.ui.agent_view);
    CHECK(a3.ui.agent_view->id == "sa-kid");
    CHECK(selected(a3) == "(no panel)");
    auto [a4, d4] = app::update(std::move(a3), Msg{CloseAgentView{}});
    REQUIRE(a4.ui.agent_view);
    CHECK(a4.ui.agent_view->id == "sa-1b1a8");        // what was under the list
    CHECK(selected(a4) == "sa-kid");
    auto [a5, d5] = app::update(std::move(a4), Msg{CloseAgents{}});
    REQUIRE(a5.ui.agent_view);
    CHECK(a5.ui.agent_view->id == "sa-1b1a8");
    CHECK(selected(a5) == "(no panel)");
    auto [a6, d6] = app::update(std::move(a5), Msg{CloseAgentView{}});
    CHECK_FALSE(a6.ui.agent_view);
    CHECK(selected(a6) == "sa-1b1a8");
    auto [a7, d7] = app::update(std::move(a6), Msg{CloseAgents{}});
    CHECK_FALSE(a7.ui.agent_view);
    CHECK(selected(a7) == "(no panel)");

    // The agent you were inside rolled off the list meanwhile: the list
    // still opens, on a row that exists.
    auto [g1, e1] = app::update(std::move(a7), Msg{OpenAgentView{"sa-kid"}});
    agents.pop_back();
    auto [g2, e2] = app::update(std::move(g1), Msg{AgentsChanged{agents}});
    auto [g3, e3] = app::update(std::move(g2), Msg{CloseAgentView{}});
    CHECK_FALSE(g3.ui.agent_view);
    REQUIRE(g3.ui.panel.get<pn::Agents>());
    CHECK(pa_has(agents, selected(g3)));

    // The tree: the reviewer sits under the explorer.
    agents.push_back(kid);
    Model t;
    auto [t0, f0] = app::update(std::move(t), Msg{AgentsChanged{agents}});
    auto [m4, c4] = app::update(std::move(t0), Msg{OpenAgents{}});
    const auto f = frame(m4);
    CHECK(has(f, "\xe2\x94\x94\xe2\x94\x80 reviewer"));
}

TEST_CASE("agents panel: the selection follows its agent across snapshots") {
    install_stub_deps();
    Model m1 = open_with(sample());   // the cursor starts on the coder
    auto agents = sample();
    agents.erase(agents.begin());   // the explorer rolled off
    auto [m2, c2] = app::update(std::move(m1), Msg{AgentsChanged{agents}});
    CHECK(m2.ui.panel.get<pn::Agents>()->selected == "sa-2c2b9");
    agents.erase(agents.begin());   // and the coder
    auto [m3, c3] = app::update(std::move(m2), Msg{AgentsChanged{agents}});
    CHECK(m3.ui.panel.get<pn::Agents>()->selected == "sa-3d3ca");
}

TEST_CASE("agents panel: narrow terminals keep the frame") {
    install_stub_deps();
    Model m = open_with(sample());
    CHECK(has(frame(m, 56), "stop"));   // the arrows' hint goes first
    for (int w : {60, 80, 140}) {
        const auto f = frame(m, w);
        CHECK(has(f, "explorer"));
        CHECK(has(f, "Esc"));
    }
}

TEST_CASE("agents: the composer's chip counts working agents, keeps time, and turns amber on a queued message") {
    install_stub_deps();
    Model m;
    CHECK(ui::composer_config(m).agents.empty());
    auto [m1, c1] = app::update(std::move(m), Msg{AgentsChanged{sample()}});
    const auto cfg = ui::composer_config(m1);
    CHECK(cfg.agents.starts_with("2 agents "));
    CHECK((cfg.agents.ends_with("s") || cfg.agents.ends_with("m")));   // "… 45s", a clock
    CHECK(cfg.agents_key == "^D");                      // the door to them
    CHECK(cfg.agents_glyph == ui::mark::external);      // one of them is in the background
    CHECK(cfg.agents_color == maya::look::ink::warn);   // the explorer has an unread message
    const auto box = maya::render_to_string(maya::Composer{cfg}.build(), 100);
    if (std::getenv("XIBE_SHOW_FRAMES")) std::printf("%s\n", box.c_str());
    CHECK(has(box, "\xe2\x86\x97 2 agents"));   // ↗: one of them is in the background
    CHECK(has(box, "^D"));
    // Work going on is never hidden for want of room: the chip gets short.
    CHECK(cfg.agents_short == "2");
    for (int w = 30; w <= 100; ++w) {
        const auto narrow = maya::render_to_string(maya::Composer{cfg}.build(), w);
        INFO("width " << w << "\n" << narrow);
        CHECK(has(narrow, "\xe2\x86\x97 2"));
    }
    // A working agent keeps a slow clock running even when nothing else moves.
    CHECK(app::subs_key(m1).agents_working);
}

TEST_CASE("agents panel: an attached runner says the turn waits on it") {
    install_stub_deps();
    Model m1 = open_with(sample());   // opens on it: it is the top row
    CHECK(has(frame(m1), "The turn is waiting on it"));
}

TEST_CASE("agents: a report lands as a background card, not a user bubble") {
    install_stub_deps();
    Model m;
    // The card is built without view(), which is what sets the look: run
    // alone (as ctest runs it) this test drew the other look, which has no
    // duration on the row, and failed.
    maya::look::set_shape(m.d.ui().shape);
    Message u;
    u.role = Role::User;
    u.text = "[background] subagent sa-1b1a8 (explorer: Map the auth flow) finished after 3m 12s.\n"
             "The user messaged it while it ran:\n- also check the refresh path\n\n"
             "Subagent report (explorer, 9 turns):\noutcome: complete\nsession_id: sa-1b1a8\n\n"
             "Login starts in handle_login() (src/auth/login.cpp:42).\nRefresh is in token.cpp:88.\n"
             "l3\nl4\nl5\nl6\nl7";
    m.d.current.messages.push_back(u);
    const auto cfg = ui::turn_config(m.d.current.messages[0], 0, 1, m);
    CHECK(cfg.label == "Agent finished");
    CHECK_FALSE(cfg.from_user);
    const auto out = maya::render_to_string(maya::Turn{cfg}.build(), 100);
    if (std::getenv("XIBE_SHOW_FRAMES")) std::printf("%s\n", out.c_str());
    CHECK(has(out, "BACKGROUND   Agent finished  sa-1b1a8"));
    // Under that, the same card a subagent gets in the foreground.
    CHECK(has(out, "Agent"));
    CHECK(has(out, "explorer"));
    CHECK(has(out, "Map the auth flow"));
    CHECK(has(out, "9 turns"));
    CHECK(has(out, "3m12s"));
    CHECK(has(out, "also check the refresh path"));
    CHECK(has(out, "You told it while it ran:"));   // the reader is "the user"
    CHECK_FALSE(has(out, "The user messaged"));
    CHECK(has(out, "handle_login()"));
    CHECK_FALSE(has(out, "outcome:"));
    CHECK_FALSE(has(out, "[background]"));
    CHECK(has(out, "l7"));                 // short reports are shown whole
    CHECK_FALSE(has(out, "more line"));
}

TEST_CASE("agents: a finished agent's card shows its report as markdown, not the runner's header") {
    install_stub_deps();
    const std::string raw =
        "Subagent report (explorer, 6 turns):\noutcome: complete\nsession_id: sa-2961f\n"
        "model: claude-sonnet-5-5\n\n"
        "## agent_timeline\n\nThree parts: a **timeline builder**, a dispatcher, `*_body` renderers.\n\n"
        "| File | Purpose |\n|---|---|\n| agent_timeline.cpp | the panel |\n| task_body.cpp | the card |\n\n"
        "## Findings\n\n- one\n- two\n\n## Risks\n\n- r1\n- r2\n- r3\n- r4\n- r5\n- r6\n\nlast words";
    // The helpers, on their own.
    const std::string md = ui::agent_report_markdown(raw);
    CHECK(md.starts_with("## agent_timeline"));
    CHECK_FALSE(has(md, "session_id"));
    const auto [head, more] = ui::report_window(md, 12);
    CHECK(more > 0);
    CHECK_FALSE(head.ends_with("\n"));
    CHECK(ui::agent_report_markdown("[subagent hit its turn budget]\n\nfound\n\nLast steps:\n  x", true)
          == "found");

    Model m;
    Message u; u.role = Role::User; u.text = "map it";
    m.d.current.messages.push_back(u);
    Message a; a.role = Role::Assistant;
    ToolUse t;
    t.id = ToolCallId{"t1"};
    t.name = ToolName{"task"};
    t.args = nlohmann::json{{"agent_type", "explorer"}, {"display_description", "Map it"}, {"prompt", "map"}};
    const auto now = std::chrono::steady_clock::now();
    t.status = ToolUse::Done{now - 30s, now, raw};
    a.tool_calls.push_back(std::move(t));
    m.d.current.messages.push_back(std::move(a));
    const auto out = maya::render_to_string(maya::Conversation{ui::conversation_config(m)}.build(), 100);
    if (std::getenv("XIBE_SHOW_FRAMES")) std::printf("%s\n", out.c_str());
    CHECK_FALSE(has(out, "outcome:"));
    CHECK_FALSE(has(out, "session_id"));
    CHECK_FALSE(has(out, "## "));                 // headings drawn, not printed
    CHECK_FALSE(has(out, "**"));
    CHECK_FALSE(has(out, "|---"));
    CHECK(has(out, "agent_timeline"));
    CHECK(has(out, "timeline builder"));
    CHECK(has(out, "task_body.cpp"));            // the table's rows
    CHECK(has(out, "more lines \xc2\xb7 ^O to read"));
    CHECK_FALSE(has(out, "last words"));          // past the glance

    // A table of long cells wraps to several rows each: the glance is
    // budgeted in drawn rows, not source lines.
    std::string wordy = "Subagent report (explorer, 5 turns):\noutcome: complete\n\n| File | Purpose |\n|---|---|\n";
    for (int i = 0; i < 8; ++i)
        wordy += "| file" + std::to_string(i) + ".cpp | " + std::string(200, 'w') + " |\n";
    const auto [glance, hidden] = ui::report_window(ui::agent_report_markdown(wordy), 16);
    CHECK(hidden > 0);
    int table_rows = 0;
    for (std::size_t p = 0; (p = glance.find("| file", p)) != std::string::npos; ++p) ++table_rows;
    CHECK(table_rows >= 1);
    CHECK(table_rows <= 4);
}

// XIBE_PROBE_REPORT=<file>: render that report text as its card (by hand);
// XIBE_PROBE_WIDTH sets the columns.
TEST_CASE("agents: probe a real report card") {
    const char* path = std::getenv("XIBE_PROBE_REPORT");
    if (!path) return;
    install_stub_deps();
    std::FILE* f = std::fopen(path, "rb");
    REQUIRE(f);
    std::string text;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    std::fclose(f);
    Model m;
    Message u;
    u.role = Role::User;
    u.text = text;
    m.d.current.messages.push_back(u);
    const auto cfg = ui::turn_config(m.d.current.messages[0], 0, 1, m);
    const char* w = std::getenv("XIBE_PROBE_WIDTH");
    std::printf("%s\n", maya::render_to_string(maya::Turn{cfg}.build(), w ? std::atoi(w) : 100).c_str());
}

// A sealed (hash-keyed) turn whose report list wraps right at the edge used to
// lay out a row short: a blank row opened under the header and the card's last
// row was cut off.
TEST_CASE("agents: a frozen report card keeps its rows at every width") {
    install_stub_deps();
    std::string text =
        "[background] subagent sa-1 (explorer: List the dirs) finished after 15s.\n"
        "The user can already read this report in the thread; don't repeat it. Say what it "
        "means for their request, or carry on with the work.\n\n"
        "Subagent report (explorer, 4 turns):\noutcome: complete\nsession_id: sa-1\n\n"
        "- `.agentty/` \xe2\x80\x94 project-local agent state: `memory.jsonl` (persistent agent memory), "
        "a lock file and a cache. It is git-ignored.\n";
    for (int i = 0; i < 30; ++i) text += "- `d" + std::to_string(i) + "/` \xe2\x80\x94 thing.\n";
    Model m;
    Message u;
    u.role = Role::User;
    u.text = text;
    m.d.current.messages.push_back(u);
    for (std::uint8_t shape = 0; shape < maya::look::kShapeCount; ++shape) {
        const maya::look::ShapeScope in_shape{shape};
        for (int w = 100; w <= 140; ++w) {
            auto cfg = ui::turn_config(m.d.current.messages[0], 0, 1, m);
            cfg.hash_id = maya::CacheIdBuilder{}.add(std::string_view{"report"})
                              .add(static_cast<std::uint64_t>(w)).build();
            const auto out = maya::render_to_string(maya::Turn{cfg}.build(), w);
            INFO("shape " << int(shape) << " width " << w << "\n" << out);
            CHECK(has(out, "more lines"));
            CHECK_FALSE(has(out, "\n\n\n"));
            CHECK_FALSE(has(out, "already read"));   // for the model, not the reader
        }
    }
}

TEST_CASE("agents: a report goes to the thread that started the agent") {
    install_stub_deps();
    g_settings.background_notify = "message";   // post it, don't start a turn
    Model m;
    m.d.persisted.background_notify = "message";
    m.d.current.id = ThreadId{"t-here"};
    auto [m1, c1] = app::update(std::move(m), Msg{BackgroundJobDone{
        "sa-1", "[background] subagent sa-1 (explorer: x) finished after 1s.\n\nok", true, "t-here"}});
    REQUIRE(m1.d.current.messages.size() == 1);
    CHECK(m1.d.current.messages[0].text.starts_with("[background] subagent sa-1"));

    // Started in another thread: parked for it, and the user is told.
    auto [m2, c2] = app::update(std::move(m1), Msg{BackgroundJobDone{
        "sa-2", "[background] subagent sa-2 (coder: y) finished after 1s.\n\nok", true, "t-other"}});
    CHECK(m2.d.current.messages.size() == 1);
    CHECK(m2.d.parked_agent_reports["t-other"].size() == 1);
    CHECK(has(m2.s.status, "waiting in another thread"));

    // "off" silences process exits, not the work the agent asked for.
    m2.d.persisted.background_notify = "off";
    auto [m3, c3] = app::update(std::move(m2), Msg{BackgroundJobDone{
        "sa-3", "[background] subagent sa-3 (coder: z) finished after 1s.\n\nok", true, ""}});
    CHECK(m3.d.current.messages.size() == 2);
}

// ── Background commands in the same panel ─────────────────────────────

namespace {
std::vector<tools::bg_jobs::Job> sample_jobs() {
    const auto now = maya::anim_now();   // other tests skew it; the view reads it too
    tools::bg_jobs::Job bad;
    bad.id = "proc-1"; bad.command = "npm test"; bad.running = false; bad.code = 1;
    bad.started = now - 100s; bad.ended = now - 60s; bad.tail = "ok 1\nFAIL login\n";
    tools::bg_jobs::Job dev;
    dev.id = "proc-2"; dev.command = "npm run dev"; dev.log = "/tmp/xibe-proc/2.log";
    dev.started = now - 75s;
    return {bad, dev};
}
Model step(Model m, Msg msg) { return app::update(std::move(m), std::move(msg)).first; }
std::vector<std::string> pa_ids(const Model& m) { return ui::panel::agents::row_ids(m.d.agents, m.d.jobs); }
}  // namespace

TEST_CASE("background panel: commands sit under the agents, with their output") {
    install_stub_deps();
    Model m = step(open_with({}), Msg{JobsChanged{sample_jobs()}});
    // The one that is running, though it started later.
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "proc-2");
    CHECK(app::subs_key(m).job_logs.contains("proc-2"));
    CHECK(app::agents_animating(m));   // its spinner and clock move
    CHECK(has(frame(m), "No output yet."));
    std::vector<std::string> out;
    for (int i = 1; i <= 20; ++i) out.push_back("line " + std::to_string(i) + ";");
    out.push_back("listening on :5173");
    m = step(std::move(m), Msg{JobLogs{{{"proc-2", out}}}});
    auto f = frame(m);
    CHECK(has(f, "Background \xc2\xb7 1 running"));
    CHECK(has(f, "RUNNING IN THE BACKGROUND"));
    CHECK(has(f, "FINISHED"));
    CHECK_FALSE(has(f, "THE TURN IS WAITING ON"));       // nothing holds the turn up
    CHECK(has(f, "$ npm test   exit 1   FAIL login"));   // "$": a command, not an agent
    CHECK(has(f, "$ npm run dev   listening on :5173"));   // its row says how it's doing
    CHECK(has(f, "Its result is posted when it ends"));
    CHECK(has(f, "exit 1"));
    CHECK(has(f, "x stop"));
    CHECK_FALSE(has(f, "go inside"));
    // Enter: all of its output, in the viewer (its own test, below).
    CHECK_FALSE(has(f, "line 16;"));
    CHECK(has(f, "all output"));

    m = step(std::move(m), Msg{AgentsMove{+1}});
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "proc-1");
    f = frame(m);
    CHECK(has(f, "FAIL login"));                 // no log file: its reported tail
    CHECK(has(f, "listening on :5173"));         // the server's row is still live
    CHECK_FALSE(has(f, "x stop"));

    // With agents too, one cursor walks both: running work of either kind
    // comes before anything that has ended, and what ended last is first there.
    auto agents = sample();
    agents[0].started = maya::anim_now() - 133s;   // the jobs' clock (sample_jobs)
    agents[2].ended   = maya::anim_now() - 180s;
    m = step(std::move(m), Msg{AgentsChanged{std::move(agents)}});
    CHECK((pa_ids(m) == std::vector<std::string>{"sa-2c2b9", "sa-1b1a8", "proc-2", "proc-1", "sa-3d3ca"}));
    m = step(std::move(m), Msg{AgentsMove{-1000}});
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "sa-2c2b9");
    m = step(std::move(m), Msg{AgentsMove{+1000}});
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "sa-3d3ca");
    // x on one that is over says so: no key is silent.
    m = step(std::move(m), Msg{AgentsStop{}});
    CHECK_FALSE(m.ui.panel.get<pn::Agents>()->confirm_stop);
    CHECK(has(frame(m), "reviewer has already finished"));
    CHECK(app::subs_key(step(std::move(m), Msg{CloseAgents{}})).job_logs.empty());
}

TEST_CASE("background panel: Enter on a command opens all of its output, live") {
    install_stub_deps();
    Model m = step(open_with({}), Msg{JobsChanged{sample_jobs()}});
    m = step(std::move(m), Msg{JobLogs{{{"proc-2", {"line 39;", "line 40;"}}}}});   // the panel's few
    m = step(std::move(m), Msg{AgentsSend{}});
    const auto* o = m.ui.panel.get<pn::ToolOutput>();
    REQUIRE(o);
    CHECK(o->viewing);                                   // straight onto it
    REQUIRE(o->index < static_cast<int>(o->entries.size()));
    const auto& e = o->entries[static_cast<std::size_t>(o->index)];
    CHECK(tool_output::entry_key(e) == "proc-2");
    CHECK(e.is_live);
    CHECK(e.pinned);
    CHECK(has(e.output, "line 40;"));                    // what the panel had, until the read
    CHECK(has(e.trailing, "background"));
    // The whole log is read while the viewer is open, the ended job's too
    // (it has no file here, so only the running one).
    const auto key = app::subs_key(m);
    CHECK(key.job_logs_full);
    CHECK(key.job_logs.contains("proc-2"));
    std::vector<std::string> all;
    for (int i = 1; i <= 400; ++i) all.push_back("line " + std::to_string(i) + ";");
    m = step(std::move(m), Msg{JobLogs{{{"proc-2", all}}}});
    o = m.ui.panel.get<pn::ToolOutput>();
    REQUIRE(o);
    CHECK(has(o->entries[static_cast<std::size_t>(o->index)].output, "line 1;\nline 2;"));
    CHECK(has(o->entries[static_cast<std::size_t>(o->index)].output, "line 400;"));
    // It ends: you stay on it, and it stops being live.
    auto jobs = sample_jobs();
    jobs[1].running = false; jobs[1].code = 0; jobs[1].ended = jobs[1].started + 80s;
    m = step(std::move(m), Msg{JobsChanged{jobs}});
    o = m.ui.panel.get<pn::ToolOutput>();
    REQUIRE(o);
    CHECK(tool_output::entry_key(o->entries[static_cast<std::size_t>(o->index)]) == "proc-2");
    CHECK_FALSE(o->entries[static_cast<std::size_t>(o->index)].is_live);
    CHECK(has(o->entries[static_cast<std::size_t>(o->index)].output, "line 400;"));
    // Esc: back to the panel, on its row, not to the list of outputs.
    m = step(std::move(m), Msg{CloseToolOutput{}});
    REQUIRE(m.ui.panel.get<pn::Agents>());
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "proc-2");
}

TEST_CASE("output viewer: background commands are pinned on top, and never take the cursor") {
    install_stub_deps();
    Model m;
    m = step(std::move(m), Msg{JobsChanged{sample_jobs()}});
    m = step(std::move(m), Msg{OpenToolOutput{}});
    const auto* o = m.ui.panel.get<pn::ToolOutput>();
    REQUIRE(o);                                          // nothing in the thread, yet not empty
    REQUIRE(o->entries.size() == 2);
    CHECK(tool_output::entry_key(o->entries[0]) == "proc-2");   // running first
    CHECK(o->entries[0].is_live);
    CHECK(tool_output::entry_key(o->entries[1]) == "proc-1");   // ended, no card in the thread
    CHECK(o->entries[1].failed);
    CHECK(has(o->entries[1].trailing, "exit 1"));
    CHECK(has(o->entries[1].output, "FAIL login"));
    CHECK_FALSE(o->following);                           // watching a server isn't watching the turn
    CHECK(tool_output::top_index(o->entries) == 0);      // nothing else to be the top
    auto f = maya::render_to_string(ui::tool_output_panel(m), 100);
    CHECK(has(f, "LIVE"));
    CHECK(has(f, "npm run dev"));
    // A call of the turn lands under them, and that is where ^O puts the cursor.
    std::vector<tool_output::Entry> es = o->entries;
    tool_output::Entry call;
    call.name = "read"; call.title = "Read"; call.call.id = ToolCallId{"t1"};
    es.push_back(call);
    CHECK(tool_output::top_index(es) == 2);
}

TEST_CASE("background panel: stopping a command takes two presses") {
    install_stub_deps();
    Model m = step(open_with({}), Msg{JobsChanged{sample_jobs()}});
    m = step(std::move(m), Msg{AgentsStop{}});
    CHECK(m.ui.panel.get<pn::Agents>()->confirm_stop);
    CHECK(has(frame(m), "x again to stop npm run dev"));
    // It ended by itself in between: nothing is armed any more.
    auto jobs = sample_jobs();
    jobs[1].running = false; jobs[1].code = 0; jobs[1].ended = std::chrono::steady_clock::now();
    m = step(std::move(m), Msg{JobsChanged{jobs}});
    CHECK_FALSE(m.ui.panel.get<pn::Agents>()->confirm_stop);
    // One the agent stopped isn't a failure.
    jobs[1].code = 143; jobs[1].let_go = true;
    m = step(std::move(m), Msg{JobsChanged{jobs}});
    CHECK(has(frame(m), "stopped by the agent"));
    CHECK_FALSE(has(frame(m), "exit 143"));
}

TEST_CASE("background: the chip names commands, and quitting with one running asks once") {
    install_stub_deps();
    Model m = step(Model{}, Msg{JobsChanged{sample_jobs()}});
    CHECK(ui::composer_config(m).agents == "npm run dev 1m");
    CHECK(ui::composer_config(m).agents_glyph == ui::mark::external);   // the cards' own mark
    CHECK(ui::composer_config(m).agents_key == "^D");
    CHECK_FALSE(app::subs_key(m).agents_working);   // not the once-a-second clock
    CHECK(app::subs_key(m).jobs_running);
    const Model both = step(step(Model{}, Msg{JobsChanged{sample_jobs()}}), Msg{AgentsChanged{sample()}});
    CHECK(has(ui::composer_config(both).agents, "npm"));
    CHECK(ui::composer_config(both).agents.starts_with("2 agents"));
    // On a real screen, at several widths, the chip is there.
    for (int w : {70, 100, 160}) CHECK(has(screen(m, w), "npm run"));

    m = step(std::move(m), Msg{Quit{}});
    // The key first: the bar cuts from the right, and a long command's
    // name used to push it off the row.
    CHECK(m.s.status.starts_with("^C again to quit and stop `npm run dev`"));
    CHECK(m.d.quit_armed_until > m.now);
    auto q = step(step(step(Model{}, Msg{JobsChanged{sample_jobs()}}), Msg{AgentsChanged{sample()}}), Msg{Quit{}});
    CHECK(q.s.status.starts_with("^C again to quit and stop a subagent and `npm run dev`"));
}

// ── What the turn is waiting on, when that is a command ────────────────────

namespace {
// A turn whose one call is a shell command still running.
Model waiting_on(nlohmann::json args, std::string printed = {}) {
    Model m;
    Message user;
    user.role = Role::User;
    user.text = "run the tests";
    m.d.current.messages.push_back(std::move(user));
    Message asst;
    asst.role = Role::Assistant;
    ToolUse sh;
    sh.id   = ToolCallId{"call-1"};
    sh.name = ToolName{"shell"};
    sh.args = std::move(args);
    ToolUse::Running r{std::chrono::steady_clock::now() - 12s};
    r.progress_text = std::move(printed);
    sh.status = std::move(r);
    asst.tool_calls.push_back(std::move(sh));
    m.d.current.messages.push_back(std::move(asst));
    m.s.phase = phase::ExecutingTool{phase::Active{}};
    return step(std::move(m), Msg{OpenAgents{}});
}
const maya::KeyEvent kCtrlB{maya::CharKey{U'b'}, {.ctrl = true}, {}};
}  // namespace

TEST_CASE("background panel: a command the turn waits on is listed, and b moves it") {
    install_stub_deps();
    Model m = waiting_on({{"command", "npm test"}}, "ok 1\nok 2\n");
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "call-1");
    auto f = frame(m);
    CHECK_FALSE(has(f, "Nothing is running"));   // something plainly is
    CHECK(has(f, "Background \xc2\xb7 1 running"));
    CHECK(has(f, "THE TURN IS WAITING ON"));
    CHECK(has(f, "$ npm test"));
    CHECK(has(f, "ok 2"));                         // what it printed last
    CHECK(has(f, "b moves it to the background"));
    CHECK(has(f, "b background"));
    CHECK(has(f, "all output"));
    CHECK_FALSE(has(f, "x stop"));                 // it stops with the turn

    // x says how it does stop, where you are looking.
    m = step(std::move(m), Msg{AgentsStop{}});
    CHECK_FALSE(m.ui.panel.get<pn::Agents>()->confirm_stop);
    CHECK(has(frame(m), "it stops with the turn"));

    // Enter: all of what it has printed, and Esc comes back to its row.
    {
        Model v = step(waiting_on({{"command", "npm test"}}, "ok 1\nok 2\n"), Msg{AgentsSend{}});
        const auto* o = v.ui.panel.get<pn::ToolOutput>();
        REQUIRE(o);
        CHECK(o->viewing);
        CHECK(has(o->entries[static_cast<std::size_t>(o->index)].output, "ok 2"));
        v = step(std::move(v), Msg{CloseToolOutput{}});
        REQUIRE(v.ui.panel.get<pn::Agents>());
        CHECK(v.ui.panel.get<pn::Agents>()->selected == "call-1");
    }

    // b: the same as Ctrl+B. The answer is in the list, without the way to
    // the place you are already in.
    m = step(std::move(m), Msg{AgentsBackground{}});
    REQUIRE(m.d.detaching.size() == 1);
    CHECK(m.d.detaching.front() == "call-1");
    f = frame(m);
    CHECK(has(f, "moved to the background"));
    CHECK(has(f, "`npm test`"));
    CHECK_FALSE(has(f, "^D to watch"));
    m = step(std::move(m), Msg{AgentsBackground{}});
    CHECK(m.d.detaching.size() == 1);
    CHECK(has(frame(m), "already moving to the background"));

    // It becomes proc-2: the cursor goes with it, not to the top row.
    m = step(std::move(m), Msg{ToolExecOutput{ToolCallId{"call-1"},
        std::string{"Output so far:\n\n```\nok 1\nok 2\n```\n\n[the user moved this to the background "
                    "after 12s so the conversation can go on. It is still running as background "
                    "session proc-2. You will be told when it ends]"}}});
    aj::Info other;
    other.id = "sa-9"; other.agent_type = "explorer"; other.title = "Map it";
    other.background = true; other.state = aj::State::Running;
    other.started = std::chrono::steady_clock::now() - 300s;
    m = step(std::move(m), Msg{AgentsChanged{{other}}});
    m = step(std::move(m), Msg{JobsChanged{sample_jobs()}});
    CHECK(m.ui.panel.get<pn::Agents>()->selected == "proc-2");
    CHECK(has(frame(m), "RUNNING IN THE BACKGROUND"));
}

TEST_CASE("background panel: Ctrl+B in the list is the same key as everywhere") {
    install_stub_deps();
    Model m = waiting_on({{"command", "npm test"}});
    m.ui.composer.queued.push_back({"what does parse() return?", {}});
    const auto msg = app::on_key(m, kCtrlB);
    REQUIRE(msg);
    m = step(std::move(m), *msg);
    CHECK(m.d.detaching.size() == 1);
    CHECK(m.ui.composer.queued.front().steer);   // what was waiting behind it goes in
    CHECK(has(frame(m), "your queued message goes in now"));

    // Started to stop at its time limit: listed all the same, and it says why not.
    Model k = waiting_on({{"command", "npm test"}, {"on_timeout", "kill"}});
    auto f = frame(k);
    CHECK(has(f, "$ npm test"));
    CHECK(has(f, "so it can't move"));
    CHECK_FALSE(has(f, "b background"));
    k = step(std::move(k), Msg{AgentsBackground{}});
    CHECK(k.d.detaching.empty());
    CHECK(has(frame(k), "can't move"));

    // What the status row said before the list opened isn't an answer to
    // anything here; the same words in reply to a key are.
    Model s = waiting_on({{"command", "npm test"}, {"on_timeout", "kill"}});
    s = step(std::move(s), Msg{CloseAgents{}});
    s.s.status = "copied 3 lines";
    s.s.status_until = maya::anim_now() + 5s;
    REQUIRE(s.s.status_active(maya::anim_now()));
    s = step(std::move(s), Msg{OpenAgents{}});
    CHECK_FALSE(has(frame(s), "copied 3 lines"));
    s = step(std::move(s), Msg{AgentsBackground{}});
    CHECK(has(frame(s), "can't move"));
    s = step(std::move(s), Msg{AgentsMove{+1}});   // moving on dismisses it
    CHECK_FALSE(has(frame(s), "`npm test` can't move"));
    s = step(std::move(s), Msg{AgentsBackground{}});
    CHECK(has(frame(s), "`npm test` can't move"));
}

TEST_CASE("background panel: agents and commands share one order") {
    namespace pa = ui::panel::agents;
    const auto now = std::chrono::steady_clock::now();
    const auto agent = [&](const char* id, bool running, int started, int ended) {
        aj::Info a;
        a.id = id; a.agent_type = "explorer"; a.background = true;
        a.state = running ? aj::State::Running : aj::State::Done;
        a.started = now - std::chrono::seconds{started};
        a.ended = now - std::chrono::seconds{ended};
        return a;
    };
    const auto job = [&](const char* id, bool running, int started, int ended) {
        tools::bg_jobs::Job j;
        j.id = id; j.command = "make"; j.running = running;
        j.started = now - std::chrono::seconds{started};
        j.ended = now - std::chrono::seconds{ended};
        return j;
    };
    // Running: oldest first, so a new one joins the bottom and nothing you
    // are looking at moves. Ended: newest first.
    const std::vector<aj::Info> agents{agent("sa-new", true, 5, 0), agent("sa-old", true, 90, 0),
                                       agent("sa-done", false, 400, 30)};
    const std::vector<tools::bg_jobs::Job> jobs{job("proc-1", true, 40, 0), job("proc-2", false, 300, 10),
                                                job("proc-3", false, 300, 200)};
    const std::vector<std::string> want{"sa-old", "proc-1", "sa-new", "proc-2", "sa-done", "proc-3"};
    CHECK(pa::row_ids(agents, jobs) == want);
    // What holds the turn up is above all of it.
    const std::vector<pa::Held> held{{"call-1", "npm test", now - 2s, true, ""}};
    CHECK(pa::row_ids(agents, jobs, held).front() == "call-1");
    CHECK(pa::default_selection(agents, jobs, held) == "call-1");
}

TEST_CASE("background: the chip fits its room and never hides how many there are") {
    const auto now = std::chrono::steady_clock::now();
    std::vector<tools::bg_jobs::Job> jobs;
    for (const char* c : {"npm run dev", "cmake --build build -j12", "cargo watch"}) {
        tools::bg_jobs::Job j;
        j.id = "proc-" + std::to_string(jobs.size()); j.command = c;
        j.started = now - std::chrono::minutes{125 - 60 * static_cast<int>(jobs.size())};
        jobs.push_back(j);
    }
    namespace pa = ui::panel::agents;
    CHECK(pa::jobs_chip(jobs, now, 200)
          == "npm run dev 2h 5m \xc2\xb7 cmake --build build -j12 1h 5m \xc2\xb7 cargo watch 5m");
    CHECK(pa::jobs_chip(jobs, now, 24).ends_with(" +2"));
    CHECK(pa::jobs_chip(jobs, now, 24).starts_with("npm run dev"));
    CHECK(pa::jobs_chip({}, now, 24).empty());
}
