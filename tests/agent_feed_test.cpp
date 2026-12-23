// agent_feed_test — what a running subagent's card is sent, and how it reads.
//
// The bug this pins: a model that reasons before its first tool call sent its
// card a status line and nothing else, so a minute of thinking looked like a
// hang. The feed's prose now carries the thinking (each line marked), and the
// card draws its newest lines under the status row.

#include <span>
#include <string>
#include <string_view>

#include "agtest.hpp"

#include "xibe/domain/ui_live.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/agent_timeline.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/tool_body_preview.hpp"   // task_trailer
#include "xibe/tool/agent_feed.hpp"
#include "xibe/tool/util/utf8.hpp"

namespace af = xibe::tools::agent_feed;
using namespace xibe;

namespace {

constexpr std::string_view kStatus = "\xe2\x97\x86 coder \xc2\xb7 turn 2/80 \xc2\xb7 1 tool \xc2\xb7 12s";

bool has(std::string_view s, std::string_view n) { return s.find(n) != std::string_view::npos; }

ToolUse running_task(std::string feed) {
    ToolUse t;
    t.id   = ToolCallId{"t1"};
    t.name = ToolName{"task"};
    ToolUse::Running r;
    r.started_at    = std::chrono::steady_clock::now();
    r.progress_text = std::move(feed);
    t.status = std::move(r);
    return t;
}

// The reader's Appearance choice, put back when the test ends.
struct Thinking {
    ui_prefs::Prefs was = ui_prefs::current();
    explicit Thinking(ui_prefs::Thinking t) {
        auto p = was;
        p.thinking = t;
        ui_prefs::publish(p);
    }
    ~Thinking() { ui_prefs::publish(was); }
};

}  // namespace

TEST_CASE("agent feed: a reply's snapshot carries what it wrote and what it thinks") {
    const std::string snap = af::reply_snapshot("\n  \xe2\x9c\x93 read a.cpp", "Reading it now.",
                                                "The splice looks wrong.\nCheck the bounds.");
    const af::Reply r = af::split_reply(snap);
    CHECK(r.log == "\n  \xe2\x9c\x93 read a.cpp");
    CHECK(r.said == "Reading it now.");
    CHECK(r.thought == "The splice looks wrong.\nCheck the bounds.");

    // Nothing but the call log: the snapshot is the log.
    CHECK(af::reply_snapshot("\n  \xe2\x97\x8b grep x", "", "") == "\n  \xe2\x97\x8b grep x");
    // Thinking before anything else: the commonest "is it stuck?" moment.
    const std::string first_snap = af::reply_snapshot("", "", "Where to start?");
    const af::Reply first = af::split_reply(first_snap);
    CHECK(first.log.empty());
    CHECK(first.said.empty());
    CHECK(first.thought == "Where to start?");
    // The mark only counts at a line start; inside the words it is content.
    const std::string odd = std::string{"a "} + std::string{af::kThoughtMark} + " b";
    const std::string odd_snap = af::reply_snapshot("", odd, "");
    CHECK(af::split_reply(odd_snap).said == odd);
}

TEST_CASE("agent feed: the prose is oldest first, with every thinking line marked") {
    af::Prose p;   // built newest first
    p.said("Now the tests.");
    p.thought("Which test covers it?\n\nedit_test, probably.");
    p.said("The splice is in place.");
    p.thought("Start with the splice.");
    const std::string feed = af::compose(kStatus, "\n  \xe2\x9c\x93 edit a.cpp", p);

    const af::Parts parts = af::split(feed);
    CHECK(parts.status == kStatus.substr(af::kStatusMark.size()));
    CHECK(parts.log == "  \xe2\x9c\x93 edit a.cpp");
    const auto all = af::newest_lines(parts.prose, 10);
    REQUIRE(all.size() == 5u);
    CHECK(all[0].text == "Start with the splice.");   CHECK(all[0].thought);
    CHECK(all[1].text == "The splice is in place.");  CHECK(!all[1].thought);
    CHECK(all[2].text == "Which test covers it?");    CHECK(all[2].thought);
    CHECK(all[3].text == "edit_test, probably.");     CHECK(all[3].thought);   // the blank line is gone
    CHECK(all[4].text == "Now the tests.");           CHECK(!all[4].thought);

    // The newest three, and the same with thinking left out.
    const auto three = af::newest_lines(parts.prose, 3);
    REQUIRE(three.size() == 3u);
    CHECK(three[0].text == "Which test covers it?");
    const auto said = af::newest_lines(parts.prose, 3, /*with_thought=*/false);
    REQUIRE(said.size() == 2u);
    CHECK(said[0].text == "The splice is in place.");
    CHECK(said[1].text == "Now the tests.");
}

TEST_CASE("agent feed: a feed without a status line, or without prose, still splits") {
    // What older fixtures and a subagent's own tool output look like.
    const af::Parts raw = af::split("  \xe2\x9c\x93 read a.cpp\n\xee\x80\x9eIt starts in main().");
    CHECK(raw.status.empty());
    CHECK(raw.log == "  \xe2\x9c\x93 read a.cpp");
    CHECK(raw.prose == "It starts in main().");
    const std::string only_feed = std::string{kStatus} + "\n";
    const af::Parts only = af::split(only_feed);
    CHECK(!only.status.empty());
    CHECK(only.log.empty());
    CHECK(only.prose.empty());
    CHECK(af::newest_lines(only.prose, 3).empty());
}

TEST_CASE("agent feed: as plain text for an editor, with no private marks") {
    af::Prose p;
    p.said("Now the tests.");
    p.thought("Which test covers it?");
    const std::string feed = af::compose(kStatus, "\n  \xe2\x9c\x93 edit a.cpp", p);
    const std::string text = af::plain(feed);
    CHECK(text == std::string{kStatus} + "\n  \xe2\x9c\x93 edit a.cpp\n\n"
                  "\xe2\x9c\xa6 Which test covers it?\nNow the tests.");
    CHECK(!has(text, af::kProseMark));
    CHECK(!has(text, af::kThoughtMark));
    // Nothing but a status line: just that.
    const std::string only = std::string{kStatus} + "\n";
    CHECK(af::plain(only) == kStatus);
}

TEST_CASE("agent feed: a long run never pushes its status line out of the update") {
    // The UI keeps the last kProgressKeep bytes of a tool's progress and the
    // registry the last kMax of a feed. The feed used to send its whole call
    // log first, so after a few hundred calls the cut took the status line:
    // the card lost its turn/time row.
    std::string log, thinking, said;
    for (int i = 0; i < 2000; ++i) log += "\n  \xe2\x9c\x93 read src/some/long/path/file_" + std::to_string(i) + ".cpp";
    // Short lines: the worst case for the marks each one carries.
    for (int i = 0; i < 4000; ++i) thinking += "t" + std::to_string(i % 10) + "\n";
    for (int i = 0; i < 2000; ++i) said += "Sentence number " + std::to_string(i) + " of the narration.\n";
    const std::string snap = af::reply_snapshot(log, said, thinking);
    const af::Reply now = af::split_reply(snap);
    af::Prose p;
    p.said(now.said);
    p.thought(now.thought);
    for (int i = 0; i < 50 && !p.full(); ++i) { p.said(said); p.thought(thinking); }
    const std::string feed = af::compose(kStatus, now.log, p);
    CHECK(feed.size() <= af::kMax);
    CHECK(af::kMax <= tools::util::kProgressKeep);
    CHECK(tools::util::progress_tail(feed).starts_with(af::kStatusMark));
    const af::Parts parts = af::split(feed);
    // The newest of each survived the cut.
    CHECK(has(parts.log, "file_1999.cpp"));
    const auto lines = af::newest_lines(parts.prose, 3);
    REQUIRE(lines.size() == 3u);
    CHECK(lines[2].text == "Sentence number 1999 of the narration.");
    // However much it thinks, what it SAID is still there for a reader who
    // hides thinking.
    CHECK(af::newest_lines(parts.prose, 3, false).size() == 3u);
}

TEST_CASE("task card: thinking shows under the status row before the first call") {
    Thinking shown{ui_prefs::Thinking::Collapsed};
    af::Prose p;
    p.thought("The retry path has two exits.\nWhich one skips the **finish** call?");
    const ToolUse t = running_task(af::compose(kStatus, "", p));
    const auto rows = ui::task_trailer(t);
    REQUIRE(rows.size() == 2u);
    CHECK(rows[0].thought);
    CHECK(rows[0].text == "The retry path has two exits.");
    CHECK(rows[1].text == "Which one skips the finish call?");   // markdown marks cleaned
}

TEST_CASE("task card: three rows at most, the newest, thinking and saying in order") {
    Thinking shown{ui_prefs::Thinking::Collapsed};
    af::Prose p;
    p.said("Found it: run_detached.");
    p.thought("one\ntwo\nthree\nfour");
    const auto rows = ui::task_trailer(running_task(af::compose(kStatus, "", p)));
    REQUIRE(rows.size() == 3u);
    CHECK(rows[0].text == "three");                    CHECK(rows[0].thought);
    CHECK(rows[1].text == "four");                     CHECK(rows[1].thought);
    CHECK(rows[2].text == "Found it: run_detached.");  CHECK(!rows[2].thought);
}

TEST_CASE("task card: Appearance's hidden thinking hides it here too") {
    af::Prose p;
    p.said("Found it.");
    p.thought("private musing");
    const ToolUse t = running_task(af::compose(kStatus, "", p));
    {
        Thinking hidden{ui_prefs::Thinking::Hidden};
        const auto rows = ui::task_trailer(t);
        REQUIRE(rows.size() == 1u);
        CHECK(rows[0].text == "Found it.");
    }
    Thinking shown{ui_prefs::Thinking::Shown};
    CHECK(ui::task_trailer(t).size() == 2u);
}

TEST_CASE("task card: a long thought shows its end, where the words arrive") {
    Thinking shown{ui_prefs::Thinking::Collapsed};
    std::string para;
    for (int i = 0; i < 60; ++i) para += "word" + std::to_string(i) + " ";
    para += "LATEST_WORDS";
    af::Prose p;
    p.thought(para);
    const auto rows = ui::task_trailer(running_task(af::compose(kStatus, "", p)));
    REQUIRE(rows.size() == 1u);
    CHECK(rows[0].text.starts_with("\xe2\x80\xa6 "));   // … then a whole word
    CHECK(rows[0].text.ends_with("LATEST_WORDS"));
    CHECK(!has(rows[0].text, "word0 "));
    // Outside a render pass the width is maya's 80-column default.
    std::size_t cells = 0;
    for (char c : rows[0].text) cells += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    CHECK(cells <= 80u - 16u);
    // What it SAYS keeps its beginning: a finished sentence reads from its start.
    af::Prose q;
    q.said(para);
    const auto said = ui::task_trailer(running_task(af::compose(kStatus, "", q)));
    REQUIRE(said.size() == 1u);
    CHECK(said[0].text.starts_with("word0 "));
}

TEST_CASE("task card: a settled call has no trailer") {
    af::Prose p;
    p.thought("still here?");
    ToolUse t = running_task(af::compose(kStatus, "", p));
    t.settle_done(std::chrono::steady_clock::now(), "report");
    CHECK(ui::task_trailer(t).empty());
}

namespace {
ToolUse::Child child(std::string id, std::string name, ToolUse::Child::State st) {
    ToolUse::Child c;
    c.id = std::move(id);
    c.name = std::move(name);
    c.args = nlohmann::json{{"path", "src/a.cpp"}};
    c.state = st;
    return c;
}
std::string body_text(const ToolUse& t) {
    return ui::tool_body_preview_config(t).text;
}
}  // namespace

TEST_CASE("task card: a retry notice rides the progress row once calls are nested") {
    // With nested rows the log isn't drawn, so a run waiting out a rate
    // limit showed nothing for half a minute.
    af::Prose none;
    ToolUse t = running_task(af::compose(
        kStatus, "\n  \xe2\x9c\x93 read src/a.cpp\n  \xe2\x86\xbb retry 2/3 in 8s (HTTP 529: overloaded)", none));
    t.children = {child("c1", "read", ToolUse::Child::State::Done)};
    const std::string waiting = body_text(t);
    CHECK(has(waiting, "turn 2/80"));
    CHECK(has(waiting, "\xe2\x86\xbb retry 2/3 in 8s (HTTP 529: overloaded)"));
    CHECK(waiting.find('\n') == std::string::npos);   // one row: the card's height doesn't change

    // The next call replaces it: the notice is only the newest thing.
    ToolUse next = running_task(af::compose(
        kStatus, "\n  \xe2\x86\xbb retry 2/3 in 8s (HTTP 529: overloaded)\n  \xe2\x97\x8b grep TODO", none));
    next.children = {child("c1", "read", ToolUse::Child::State::Done),
                     child("c2", "grep", ToolUse::Child::State::Running)};
    CHECK(!has(body_text(next), "retry"));
}

TEST_CASE("task card: a settled card has no spinning rows") {
    // A row can still be marked running when the card settles: the agent was
    // moved to the background mid-call, or stopped mid-call. Nothing will
    // update it again, so its spinner turned forever.
    const auto kids_of = [](const ToolUse& t) {
        const auto cfg = ui::agent_timeline_config(std::span<const ToolUse>{&t, 1}, 0, maya::Color{});
        REQUIRE(cfg.events.size() == 1);
        REQUIRE(cfg.events[0].children);
        return *cfg.events[0].children;
    };
    af::Prose none;
    ToolUse t = running_task(af::compose(kStatus, "", none));
    t.children = {child("c1", "read", ToolUse::Child::State::Done),
                  child("c2", "grep", ToolUse::Child::State::Running)};
    // While it runs, the row runs.
    CHECK(kids_of(t)[1].status == maya::AgentEventStatus::Running);

    ToolUse moved = t;
    moved.settle_done(std::chrono::steady_clock::now(),
                      "The user moved sa-1b1a8 (explorer) to the background; it keeps working.");
    const auto away = kids_of(moved);
    CHECK(away[0].status == maya::AgentEventStatus::Done);
    CHECK(away[1].status == maya::AgentEventStatus::Detached);   // the work went on elsewhere

    ToolUse ended = t;
    ended.settle_failed(std::chrono::steady_clock::now(), "[subagent stopped]");
    CHECK(kids_of(ended)[1].status == maya::AgentEventStatus::Cancelled);
}
