// Per-message effort on the Anthropic wire: effort moves from turn to turn
// without moving the cached prefix. The invariant that matters is the last
// test: what an earlier request sent is, byte for byte, the start of what
// the next one sends, so the cache it wrote is read back.

#include "agtest.hpp"

#include "xibe/domain/catalog.hpp"
#include "xibe/provider/anthropic/effort_plan.hpp"
#include "xibe/provider/anthropic/transport.hpp"

#include <optional>
#include <regex>
#include <string>
#include <vector>

namespace {

using namespace xibe;
namespace pa = xibe::provider::anthropic;

Message user(std::string text, std::optional<std::string> effort = std::nullopt) {
    Message m;
    m.role = Role::User;
    m.text = std::move(text);
    m.turn_effort = std::move(effort);
    return m;
}
Message reply(std::string text) {
    Message m;
    m.role = Role::Assistant;
    m.text = std::move(text);
    return m;
}

// Every Claude level passes through; off is the lowest level.
std::string level(std::string_view e) { return e.empty() ? "low" : std::string{e}; }

std::string wire(const std::vector<Message>& msgs, std::string_view current) {
    const auto plan = pa::plan_effort(msgs, current, level);
    return pa::messages_json_string(Thread{ThreadId{""}, "", msgs, {}, {}},
                                    /*include_thinking=*/true, std::nullopt, &plan.before);
}

// Cache pins roll forward every request; the cache matches on content, so
// compare without them.
std::string unpinned(std::string s) {
    static const std::regex pin{R"(,"cache_control":\{[^}]*\})"};
    return std::regex_replace(s, pin, "");
}

} // namespace

TEST_CASE("effort plan: a single turn sets the top level and adds nothing") {
    const std::vector<Message> msgs{user("hi")};
    const auto p = pa::plan_effort(msgs, "high", level);
    CHECK(p.top == "high");
    CHECK(p.changes == 0);
}

TEST_CASE("effort plan: the top level is the first turn's, and changes ride markers") {
    const std::vector<Message> msgs{user("plan it", "high"), reply("ok"),
                                    user("yes", "low"), reply("done"),
                                    user("why does it deadlock?")};
    const auto p = pa::plan_effort(msgs, "max", level);
    CHECK(p.top == "high");
    CHECK(p.before[0].empty());
    CHECK(p.before[2] == "low");
    CHECK(p.before[4] == "max");
    CHECK(p.changes == 2);
}

TEST_CASE("effort plan: off is the lowest level, and repeats add nothing") {
    const std::vector<Message> msgs{user("a", "low"), reply("."), user("b", ""), reply("."),
                                    user("c")};
    const auto p = pa::plan_effort(msgs, "", level);
    CHECK(p.top == "low");
    CHECK(p.changes == 0);
}

TEST_CASE("effort plan: turns saved before stamping set nothing") {
    const std::vector<Message> msgs{user("old"), reply("."), user("older"), reply("."),
                                    user("new")};
    const auto p = pa::plan_effort(msgs, "medium", level);
    CHECK(p.top == "medium");
    CHECK(p.changes == 0);
}

TEST_CASE("effort plan: a thread that never reasons keeps the plain off wire") {
    const std::vector<Message> off{user("a", ""), reply("."), user("b")};
    CHECK_FALSE(pa::any_effort(off, ""));
    CHECK(pa::any_effort(off, "low"));
    const std::vector<Message> once{user("a", "high"), reply("."), user("b")};
    CHECK(pa::any_effort(once, ""));
}

TEST_CASE("effort wire: a marker is an empty system message and moves no cache pin") {
    const std::vector<Message> msgs{user("a", "high"), reply("."), user("b", "low"),
                                    reply("."), user("c")};
    const auto with = wire(msgs, "low");
    CHECK(with.find(R"({"role":"system","content":[],"output_config":{"effort":"low"}})")
          != std::string::npos);
    // Without the marker, the bytes are exactly what the plain wire sends:
    // same messages, same pins.
    const std::string marker = R"(,{"role":"system","content":[],"output_config":{"effort":"low"}})";
    std::string stripped = with;
    stripped.erase(stripped.find(marker), marker.size());
    CHECK(stripped == pa::messages_json_string(Thread{ThreadId{""}, "", msgs, {}, {}}, true));
}

TEST_CASE("effort wire: an effort change keeps the earlier request as a byte prefix") {
    // Request 1: turn 1 at high. Request 2: the same, answered and stamped,
    // then turn 2 at low. Request 3: turn 3 at max.
    std::vector<Message> msgs{user("plan the migration")};
    const std::string r1 = unpinned(wire(msgs, "high"));
    msgs.front().turn_effort = "high";
    msgs.push_back(reply("here is the plan"));
    msgs.push_back(user("yes"));
    const std::string r2 = unpinned(wire(msgs, "low"));
    msgs.back().turn_effort = "low";
    msgs.push_back(reply("done"));
    msgs.push_back(user("why did step 2 fail?"));
    const std::string r3 = unpinned(wire(msgs, "max"));

    auto open = [](const std::string& s) { return s.substr(0, s.size() - 1); };  // drop ']'
    CHECK(r2.starts_with(open(r1)));
    CHECK(r3.starts_with(open(r2)));
}

TEST_CASE("per-message effort: the models Anthropic lists, and only those") {
    using MC = ModelCapabilities;
    for (auto id : {"claude-opus-5-5", "claude-opus-5", "claude-sonnet-5-5",
                    "claude-haiku-5-5", "claude-fable-5-1", "claude-fable-5-2",
                    "claude-mythos-5-1"}) {
        INFO("model = " << id);
        CHECK(MC::from_id(id).supports_effort_per_message());
    }
    for (auto id : {"claude-fable-5", "claude-mythos-5", "claude-sonnet-5",
                    "claude-opus-4-8", "claude-sonnet-4-6", "claude-haiku-4-5",
                    "gpt-5.6-luna"}) {
        INFO("model = " << id);
        CHECK_FALSE(MC::from_id(id).supports_effort_per_message());
    }
}

TEST_CASE("live thinking: the models whose summary comes late, until one refuses") {
    using MC = ModelCapabilities;
    for (auto id : {"claude-opus-5-6", "claude-sonnet-5-6", "claude-opus-5-6[1m]"})
        CHECK(MC::from_id(id).summary_after_thinking());
    for (auto id : {"claude-opus-5-5", "claude-sonnet-5-5", "claude-haiku-5-5", "gpt-5.6-luna"})
        CHECK_FALSE(MC::from_id(id).summary_after_thinking());
    CHECK_FALSE(live_thinking_rejected("claude-opus-5-6"));
    learn_no_live_thinking("claude-opus-5-6");
    CHECK(live_thinking_rejected("claude-opus-5-6"));
    CHECK_FALSE(live_thinking_rejected("claude-sonnet-5-6"));
}

TEST_CASE("per-message effort: a model that refused it is remembered") {
    CHECK_FALSE(per_message_effort_rejected("claude-opus-5-5"));
    learn_no_per_message_effort("claude-opus-5-5");
    CHECK(per_message_effort_rejected("claude-opus-5-5"));
    CHECK_FALSE(per_message_effort_rejected("claude-sonnet-5-5"));
}
