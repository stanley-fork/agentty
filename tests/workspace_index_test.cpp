// SPDX-License-Identifier: Apache-2.0
//
// workspace_index_test.cpp — locks the composer @/# picker logic: the
// fuzzy file filter, frecency ranking (recently-referenced files float to
// the top), and the non-blocking ready-probe contract. The disk walk
// itself isn't unit-tested (it needs a real tree); we test the pure
// filter + frecency layer that runs on every keystroke.

#include "xibe/workspace/files.hpp"

#include <doctest/doctest.h>
#include "agtest.hpp"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

using xibe::filter_files;
using xibe::note_file_referenced;

TEST_CASE("filter_files: fuzzy subsequence match") {
    std::vector<std::string> files = {
        "src/runtime/app/update/composer.cpp",
        "src/workspace/files.cpp",
        "include/xibe/workspace/files.hpp",
        "README.md",
    };

    // Empty query returns everything.
    CHECK(filter_files(files, "").size() == files.size());

    // "files" matches both files.cpp and files.hpp, not composer/README.
    auto m = filter_files(files, "files");
    CHECK(m.size() == 2);
    for (auto i : m) CHECK(files[i].find("files.") != std::string::npos);

    // Subsequence across separators: "wsfiles" hits workspace/files.
    auto m2 = filter_files(files, "wsfiles");
    CHECK(!m2.empty());
    CHECK(files[m2[0]].find("workspace/files") != std::string::npos);

    // No match → empty.
    CHECK(filter_files(files, "zzzznotathing").empty());
}

TEST_CASE("filter_files: frecency floats referenced files to the top") {
    std::vector<std::string> files = {
        "a/alpha.cpp",
        "b/beta.cpp",
        "c/gamma.cpp",
    };

    // No frecency yet: empty-query order is the input (alphabetic) order.
    {
        auto m = filter_files(files, "");
        REQUIRE(m.size() == 3);
        CHECK(files[m[0]] == "a/alpha.cpp");
    }

    // Reference gamma, then beta. beta is most-recent → ranks first,
    // gamma second, alpha (never referenced) last.
    note_file_referenced("c/gamma.cpp");
    note_file_referenced("b/beta.cpp");
    {
        auto m = filter_files(files, "");
        REQUIRE(m.size() == 3);
        CHECK(files[m[0]] == "b/beta.cpp");    // most recent
        CHECK(files[m[1]] == "c/gamma.cpp");   // next
        CHECK(files[m[2]] == "a/alpha.cpp");   // never referenced
    }

    // Re-referencing gamma moves it back to the front (dedupe + hoist).
    note_file_referenced("c/gamma.cpp");
    {
        auto m = filter_files(files, "");
        REQUIRE(m.size() == 3);
        CHECK(files[m[0]] == "c/gamma.cpp");
    }

    // Frecency also breaks ties within a fuzzy query: both *.cpp match
    // ".cpp"; the recently-referenced one should rank ahead.
    {
        auto m = filter_files(files, "cpp");
        REQUIRE(m.size() == 3);
        // gamma was referenced last → first among the .cpp matches.
        CHECK(files[m[0]] == "c/gamma.cpp");
    }
}

#include "xibe/tool/util/fs_helpers.hpp"
#include "xibe/workspace/symbols.hpp"
#include "xibe/tool/util/subprocess.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>

// The load-bearing "smart" behaviour: a git-DIRTY file outranks everything
// else in a blank `@`, even a frecency entry — because the file you're
// editing right now is almost always the one you want. Builds a real tiny
// git repo so build_git_signals() (git status --porcelain) has something
// to read.
TEST_CASE("filter_files: git-dirty files lead the working set") {
    namespace fs = std::filesystem;
    auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path repo = fs::temp_directory_path() /
                    ("xibe_gitrank_" + std::to_string(nonce));
    fs::create_directories(repo);
    auto sh = [&](const std::string& c) {
        (void)xibe::tools::util::run_command_s(
            "cd " + repo.string() + " && " + c, 8192, std::chrono::seconds{15});
    };
    auto write = [&](const std::string& rel, const std::string& body) {
        std::ofstream f(repo / rel); f << body;
    };

    sh("git init -q && git config user.email t@t && git config user.name t");
    write("clean_a.cpp", "int a() { return 1; }\n");
    write("clean_b.cpp", "int b() { return 2; }\n");
    write("hot.cpp",     "int hot() { return 3; }\n");
    sh("git add -A && git commit -qm init");
    // Now dirty ONE file after the commit.
    write("hot.cpp", "int hot() { return 3; } // edited\n");

    // Point project_root at the fixture and rebuild the git signal map
    // synchronously (refresh_git_signals reads git status against the
    // current project root — deterministic, no prewarm-ordering race).
    auto prev = fs::current_path();
    const auto prev_ws = xibe::tools::util::project_root();
    fs::current_path(repo);
    xibe::tools::util::set_workspace_root(::xibe::IoAccess::grant(), repo);
    xibe::refresh_git_signals();

    std::vector<std::string> files = {
        "clean_a.cpp", "clean_b.cpp", "hot.cpp",
    };
    auto m = filter_files(files, "");
    REQUIRE(m.size() == 3);
    // hot.cpp is the only modified file → it must lead, ahead of the
    // alphabetically-earlier clean_a/clean_b.
    CHECK(files[m[0]] == "hot.cpp");
    CHECK(xibe::file_git_tag("hot.cpp") == xibe::GitTag::Modified);

    // Restore BOTH cwd and the workspace root before deleting the fixture —
    // see the sibling test below for why leaving a deleted path in
    // project_root() breaks a LATER test's bwrap sandbox rather than this one.
    fs::current_path(prev);
    xibe::tools::util::set_workspace_root(::xibe::IoAccess::grant(), prev_ws);
    std::error_code ec;
    fs::remove_all(repo, ec);
}

TEST_CASE("symbol matcher: one declaration per language, comments skipped") {
    using xibe::symbol_on_line;
    CHECK(symbol_on_line("class Foo {") == "Foo");
    CHECK(symbol_on_line("  enum class Color : int {") == "Color");
    CHECK(symbol_on_line("namespace xibe {") == "xibe");
    CHECK(symbol_on_line("typedef unsigned long u64;") == "u64");
    CHECK(symbol_on_line("static int helper(int a, int b) {") == "helper");
    CHECK(symbol_on_line("std::string name() const") == "");    // tail isn't `{` or EOL
    CHECK(symbol_on_line("void run()") == "run");
    CHECK(symbol_on_line("def handle(self, x):") == "handle");
    CHECK(symbol_on_line("export async function load() {") == "load");
    CHECK(symbol_on_line("func (s *Server) Serve() error {") == "Serve");
    CHECK(symbol_on_line("type Handler interface {") == "Handler");
    CHECK(symbol_on_line("pub(crate) fn parse(input: &str) -> Ast {") == "parse");
    CHECK(symbol_on_line("    // fn not_this()") == "");
    CHECK(symbol_on_line("x = f(1);") == "");
    CHECK(symbol_on_line(std::string(600, 'a') + " f() {") == "");   // minified
}

TEST_CASE("prewarm walk bails promptly when cancelled") {
    namespace fs = std::filesystem;
    // A directory with enough files that an uncancelled full scan is
    // measurable, so a prompt return proves the cancel actually short-circuits.
    auto root = fs::temp_directory_path() /
        ("xibe_prewarm_cancel_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    // Enough that walking them costs many times what a cancelled prewarm
    // does (two git probes and one check): the bound below sits ~5x from
    // either side.
    constexpr int kFiles = 6000;
    for (int i = 0; i < kFiles; ++i) {
        std::ofstream(root / ("f" + std::to_string(i) + ".cpp"))
            << "int f" << i << "(){return " << i << ";}\n";
    }
    auto prev = fs::current_path();
    const auto prev_ws = xibe::tools::util::project_root();
    fs::current_path(root);
    xibe::tools::util::set_workspace_root(::xibe::IoAccess::grant(), root);

    // Stop BEFORE kicking the walk: the loop's first check sees it and bails
    // almost immediately. It must not scan all the files.
    //
    // Measured as the CPU the walk used, on a thread of its own, against the
    // CPU a bare walk of the same tree costs in this build on this machine.
    // The prewarm drops whatever thread runs it to SCHED_IDLE (it must lose
    // every race with real work), so the old wall-clock bound on the
    // caller's thread measured how busy the machine was: on a loaded box the
    // idle-class thread waited seconds for a core and the check failed with
    // nothing scanned. It was also too loose to notice a full scan, which
    // took ~60 ms against the 1000 it allowed. Its own thread keeps
    // that priority from sticking to the rest of this process, too.
    std::stop_source stop;
    stop.request_stop();

    std::int64_t work_us = -1, yardstick_us = -1;
    std::thread walker([&] {
        const auto cpu_us = [] {
#if MAYA_OS_POSIX
            timespec ts{};
            ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
            return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000 + ts.tv_nsec / 1000;
#else
            return static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
        };
        auto t0 = cpu_us();
        maya::thread_root([&](const maya::unlocked& cap) {
            xibe::prewarm_workspace_files(stop.get_token());
            xibe::prewarm_workspace_symbols(cap, stop.get_token());
        });
        work_us = cpu_us() - t0;

        // The yardstick: visit every entry once, as the file walk does.
        t0 = cpu_us();
        std::error_code ec;
        std::size_t seen = 0;
        for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
            (void)fs::relative(e.path(), root, ec);
            ++seen;
        }
        yardstick_us = cpu_us() - t0;
        CHECK(seen == static_cast<std::size_t>(kFiles));
    });
    walker.join();
    MESSAGE("cancelled prewarm: " << work_us << " us of CPU; one walk of the tree: "
            << yardstick_us << " us");
    CHECK(work_us >= 0);
    // The real prewarm walks the tree twice (files, then symbols): ~2.7x the
    // yardstick when it is not cancelled. Cancelled, it must cost well under
    // one walk.
    CHECK(work_us * 2 < yardstick_us);

    // Restore BOTH pieces of global state before deleting the tree.
    //
    // cwd was already restored here; the workspace root was not — so this
    // test used to leave `project_root()` pointing at a directory it then
    // deleted. Any later test that builds a sandbox from the workspace root
    // (hooks_gate, via bwrap's bind mounts) then failed with
    // "bwrap: Can't find source path /tmp/xibe_prewarm_cancel_...",
    // but ONLY when run in-suite after this one — which is why it passed in
    // isolation and looked like an unrelated flake.
    fs::current_path(prev);
    xibe::tools::util::set_workspace_root(::xibe::IoAccess::grant(), prev_ws);
    std::error_code ec;
    fs::remove_all(root, ec);
}
