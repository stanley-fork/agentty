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
#include "xibe/tool/spec.hpp"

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
    const auto note = hl::completion_review("Write the answer to /app/out.txt", false);
    CHECK(note.find("<task>\nWrite the answer to /app/out.txt\n</task>") != std::string::npos);
    CHECK(note.find("exact paths") != std::string::npos);
    CHECK(note.find("by running it") != std::string::npos);
    CHECK(note.find("build output you made in the task's directories") != std::string::npos);
    CHECK(note.find("by rereading your code.\n- It holds") != std::string::npos);
    CHECK(note.find("write your final message again in full") != std::string::npos);
    CHECK(note.find("CONFIRMED") == std::string::npos);
}

TEST_CASE("completion review: only a short run gets the one-word way out") {
    using std::chrono::seconds;
    CHECK(hl::brief_review(seconds(20), 5));
    CHECK(hl::brief_review(seconds(59), 8));
    CHECK_FALSE(hl::brief_review(seconds(60), 5));
    CHECK_FALSE(hl::brief_review(seconds(20), 9));
    const auto note = hl::completion_review("Write the answer to /app/out.txt", true);
    CHECK(note.find("exact paths") != std::string::npos);
    CHECK(note.find("already ran on the final version counts") != std::string::npos);
    CHECK(note.find("reply with only the word CONFIRMED") != std::string::npos);
}

TEST_CASE("completion review: an edit or a failed check means there is work") {
    using xibe::tools::Effect;
    using xibe::tools::EffectSet;
    auto effects = [](std::string_view tool) {
        const auto* sp = xibe::tools::spec::lookup(tool);
        REQUIRE(sp);
        return sp->effects;
    };
    CHECK_FALSE(hl::review_found_work(false, effects("read")));
    CHECK_FALSE(hl::review_found_work(false, effects("shell")));
    CHECK(hl::review_found_work(true, effects("shell")));
    CHECK(hl::review_found_work(false, effects("edit")));
    CHECK(hl::review_found_work(false, effects("write")));
}

TEST_CASE("completion review: a bare CONFIRMED keeps the earlier message") {
    CHECK(hl::confirms_review("CONFIRMED"));
    CHECK(hl::confirms_review("  **Confirmed.**\n"));
    CHECK(hl::confirms_review("`CONFIRMED`"));
    CHECK_FALSE(hl::confirms_review(""));
    CHECK_FALSE(hl::confirms_review("CONFIRMED, but I also fixed the parser."));
    CHECK_FALSE(hl::confirms_review("Not confirmed"));
    CHECK_FALSE(hl::confirms_review("I merged the commit into master and verified it."));
}

TEST_CASE("give-up detection: the real give-ups are caught, finished reports are not") {
    CHECK(hl::says_unfinished("The task is not complete. I did not recover the key, and "
                              "`/app/plaintexts.txt` does not exist."));
    CHECK(hl::says_unfinished("I didn\xe2\x80\x99t finish the migration."));
    CHECK(hl::says_unfinished("The required output is missing."));
    CHECK_FALSE(hl::says_unfinished("The model is saved at /app/model.bin and scores 0.64."));
    CHECK_FALSE(hl::says_unfinished("Fixed the parser; all 12 tests pass. I did not modify the "
                                    "tests."));
}

TEST_CASE("give-up gate: only with 5 minutes and a quarter of the clock left") {
    CHECK(hl::worth_persisting(23min, 30min));
    CHECK(hl::worth_persisting(8min, 30min));
    CHECK_FALSE(hl::worth_persisting(7min, 30min));     // under a quarter
    CHECK_FALSE(hl::worth_persisting(4min, 10min));     // under 5 minutes
    const auto note = hl::persist_note(23min, 30min);
    CHECK(note.find("about 23 of 30 minutes") != std::string::npos);
    CHECK(note.find("different approach") != std::string::npos);
    const auto check = hl::persist_note(14min, 15min, true);
    CHECK(check.find("not verified, and about 14 of 15 minutes") != std::string::npos);
    CHECK(check.find("independent way") != std::string::npos);
}

TEST_CASE("unverified detection: a guess it never checked, not an honest caveat-free report") {
    CHECK(hl::says_unverified("I wrote `/app/extract.js`, but I could not confirm its values "
                              "match the reference, so the first success criterion is "
                              "unverified."));
    CHECK(hl::says_unverified("I couldn\xe2\x80\x99t verify the output against a real run."));
    CHECK_FALSE(hl::says_unverified("Verified: `pytest -q` passes 14 tests and the output "
                                    "matches expected.csv byte for byte."));
    CHECK_FALSE(hl::says_unverified("Fixed the parser; all 12 tests pass."));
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

TEST_CASE("environment probe: names the OS, unfetched apt lists and PEP 668") {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "xibe_pkg_probe_test";
    fs::remove_all(root);
    fs::create_directories(root / "etc");
    fs::create_directories(root / "usr/bin");
    fs::create_directories(root / "var/lib/apt/lists/partial");
    fs::create_directories(root / "usr/lib/python3.12");
    std::ofstream(root / "etc/os-release") << "NAME=\"Ubuntu\"\nPRETTY_NAME=\"Ubuntu 24.04.3 LTS\"\n";
    std::ofstream(root / "usr/bin/apt-get") << "x";
    std::ofstream(root / "usr/lib/python3.12/EXTERNALLY-MANAGED") << "x";
    const auto bare = hl::package_notes(root);
    CHECK(bare.find("os: Ubuntu 24.04.3 LTS\n") != std::string::npos);
    CHECK(bare.find("run `apt-get update` once") != std::string::npos);
    CHECK(bare.find("--break-system-packages") != std::string::npos);

    std::ofstream(root / "var/lib/apt/lists/archive.ubuntu.com_ubuntu_dists_noble_main_binary-amd64_Packages") << "x";
    fs::remove(root / "usr/lib/python3.12/EXTERNALLY-MANAGED");
    const auto ready = hl::package_notes(root);
    fs::remove_all(root);
    CHECK(ready == "os: Ubuntu 24.04.3 LTS\n");
}
