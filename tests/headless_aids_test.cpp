// headless_aids_test — what `xibe run` adds around the model.
//
// The repeat guard used to count calls per arguments over the whole run: a
// `pytest` failing four times across a debug session (edits between)
// stopped the run as a loop, and process_poll on a job still printing was
// told to do something different. A streak is now consecutive and, for
// successes, output-sensitive. Time checks and the review before finishing
// are once-each notes; the probe reads the machine without spawning.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "agtest.hpp"

#include "xibe/tool/headless_aids.hpp"

namespace hl = xibe::tools::headless;
using V = hl::RepeatGuard::Verdict;
using namespace std::chrono_literals;

TEST_CASE("repeat guard: a failing test run with edits between is not a loop") {
    hl::RepeatGuard g;
    for (int i = 0; i < 10; ++i) {
        CHECK(g.failed("shell|pytest -x") == V::None);
        CHECK(g.succeeded("edit|fix " + std::to_string(i), hl::hash_text("ok")) == V::None);
    }
}

TEST_CASE("repeat guard: the same failure in a row nudges at 3, stops at 4") {
    hl::RepeatGuard g;
    CHECK(g.failed("k") == V::None);
    CHECK(g.failed("k") == V::None);
    CHECK(g.failed("k") == V::Nudge);
    CHECK(g.failed("k") == V::Stop);
}

TEST_CASE("repeat guard: polling a job that is still printing is waiting") {
    hl::RepeatGuard g;
    for (int i = 0; i < 20; ++i)
        CHECK(g.succeeded("process_poll|{id:1}",
                          hl::hash_text("running (" + std::to_string(i * 30) + "s)")) == V::None);
}

TEST_CASE("repeat guard: the same call and the same result nudges at 3, stops at 6") {
    hl::RepeatGuard g;
    const auto h = hl::hash_text("same");
    CHECK(g.succeeded("read|a", h) == V::None);
    CHECK(g.succeeded("read|a", h) == V::None);
    CHECK(g.succeeded("read|a", h) == V::Nudge);
    CHECK(g.succeeded("read|a", h) == V::None);
    CHECK(g.succeeded("read|a", h) == V::None);
    CHECK(g.succeeded("read|a", h) == V::Stop);
    // A different call starts a new streak.
    CHECK(g.succeeded("read|b", h) == V::None);
}

TEST_CASE("repeat guard: a success between failures resets the failure streak") {
    hl::RepeatGuard g;
    CHECK(g.failed("k") == V::None);
    CHECK(g.failed("k") == V::None);
    CHECK(g.succeeded("k", 1) == V::None);
    CHECK(g.failed("k") == V::None);
}

TEST_CASE("time checks: at half and three quarters, once each, not for short runs") {
    int fired = 0;
    CHECK_FALSE(hl::time_check(100s, 3min, fired).has_value());   // short run: wrap-up only
    CHECK_FALSE(hl::time_check(5min, 20min, fired).has_value());
    auto half = hl::time_check(10min, 20min, fired);
    REQUIRE(half.has_value());
    CHECK(half->find("10 of 20 minutes") != std::string::npos);
    CHECK(fired == 1);
    CHECK_FALSE(hl::time_check(11min, 20min, fired).has_value());
    auto late = hl::time_check(15min, 20min, fired);
    REQUIRE(late.has_value());
    CHECK(late->find("about 5 left") != std::string::npos);
    CHECK_FALSE(hl::time_check(19min, 20min, fired).has_value());

    // Both due at once (one long tool call): only the later one is sent.
    int both = 0;
    auto skip = hl::time_check(16min, 20min, both);
    REQUIRE(skip.has_value());
    CHECK(skip->find("Land what you have") != std::string::npos);
    CHECK(both == 2);
}

TEST_CASE("completion review: carries the task and the checklist") {
    const auto note = hl::completion_review("Write the answer to /app/out.txt");
    CHECK(note.find("<task>\nWrite the answer to /app/out.txt\n</task>") != std::string::npos);
    CHECK(note.find("exact paths") != std::string::npos);
    CHECK(note.find("by running it") != std::string::npos);
}

TEST_CASE("environment probe: lists the cwd, tools and machine without spawning") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "xibe_probe_test";
    fs::remove_all(dir);
    fs::create_directories(dir / "src");
    std::ofstream(dir / "main.db") << "x";
    const auto p = hl::environment_probe(dir);
    fs::remove_all(dir);
    CHECK(p.starts_with("<environment-probe>\n"));
    CHECK(p.find("main.db, src/") != std::string::npos);
    CHECK(p.find("on PATH: ") != std::string::npos);
    CHECK(p.ends_with("</environment-probe>"));
}
