// SPDX-License-Identifier: Apache-2.0
//
// update_check_test.cpp — locks the self-update machinery's pure logic:
// version comparison (the gate for "is an update available"), platform
// asset naming, and the cache-staleness rule (a cache written by an older
// binary must not survive the update it announced).

#include <maya/core/target.hpp>
#include "xibe/util/update.hpp"

#include <doctest/doctest.h>

using xibe::update::version_less;
using xibe::update::platform_asset;
using xibe::update::current_version;

TEST_CASE("version_less: dotted semver ordering") {
    // Strictly newer.
    CHECK(version_less("0.3.0", "0.3.1"));
    CHECK(version_less("0.3.0", "0.4.0"));
    CHECK(version_less("0.3.9", "0.10.0"));   // numeric, not lexicographic
    CHECK(version_less("0.9.9", "1.0.0"));

    // Equal / older — never "available".
    CHECK(!version_less("0.3.0", "0.3.0"));
    CHECK(!version_less("0.3.1", "0.3.0"));
    CHECK(!version_less("1.0.0", "0.9.9"));

    // Leading v tolerated on either side (GitHub tags are vX.Y.Z).
    CHECK(version_less("v0.3.0", "v0.3.1"));
    CHECK(version_less("0.3.0", "v0.3.1"));
    CHECK(!version_less("v0.3.1", "0.3.1"));

    // Missing components are zero.
    CHECK(version_less("0.3", "0.3.1"));
    CHECK(!version_less("0.3.0", "0.3"));

    // Trailing junk after the numeric triple is ignored (pre-release tags
    // compare as their base — conservative: 0.4.0-rc1 counts as 0.4.0).
    CHECK(version_less("0.3.0", "0.4.0-rc1"));

    // Garbage never crashes and compares as 0.0.0.
    CHECK(!version_less("garbage", "0.0.0"));
    CHECK(version_less("garbage", "0.0.1"));
}

TEST_CASE("platform_asset matches release naming") {
    // Whatever platform this test runs on, the asset must be one of the
    // names the release workflow actually publishes.
    auto a = platform_asset();
    CHECK(!a.empty());
    CHECK(a.starts_with("xibe-"));
}

TEST_CASE("a package manager's install is never replaced in place") {
    using xibe::update::managed_install_reason;
    // Homebrew: Apple silicon, Intel (under /usr/local, which is otherwise
    // allowed) and Linuxbrew. The path is the resolved binary, not the
    // bin/ symlink.
    CHECK(managed_install_reason("/opt/homebrew/Cellar/xibe/0.9.84/bin/xibe").contains("brew upgrade"));
    CHECK(managed_install_reason("/usr/local/Cellar/xibe/0.9.84/bin/xibe").contains("brew upgrade"));
    CHECK(managed_install_reason("/home/linuxbrew/.linuxbrew/Cellar/xibe/0.9.84/bin/xibe").contains("brew upgrade"));
    CHECK(!managed_install_reason("/usr/bin/xibe").empty());
    CHECK(!managed_install_reason("/nix/store/abc-xibe-0.9.84/bin/xibe").empty());
    // Hand installs stay updatable.
    CHECK(managed_install_reason("/usr/local/bin/xibe").empty());
    CHECK(managed_install_reason("/home/me/.local/bin/xibe").empty());
}

TEST_CASE("sha256_from_sums: only an exact, well-formed line names an asset") {
    using xibe::update::sha256_from_sums;
    const std::string a(64, 'a'), b(64, 'B'), c(64, 'c');
    const std::string sums =
        a + "  xibe-linux-x86_64.tar.gz\n" +
        b + " *xibe-linux-x86_64\r\n" +
        c + "  xibe-linux-aarch64\n" +
        "short  xibe-macos-arm64\n" +
        std::string(64, 'z') + "  xibe-windows-x86_64.exe\n";
    // Exact name, not a prefix of a longer one; hex comes back lowercase;
    // binary-mode `*` and CRLF are tolerated.
    CHECK(sha256_from_sums(sums, "xibe-linux-x86_64") == std::string(64, 'b'));
    CHECK(sha256_from_sums(sums, "xibe-linux-aarch64") == c);
    CHECK(sha256_from_sums(c + "  xibe-linux-aarch64", "xibe-linux-aarch64") == c);
    // Absent, malformed or non-hex: no checksum, so nothing gets installed.
    CHECK(sha256_from_sums(sums, "xibe-macos-arm64").empty());
    CHECK(sha256_from_sums(sums, "xibe-windows-x86_64.exe").empty());
    CHECK(sha256_from_sums(sums, "xibe-linux").empty());
    CHECK(sha256_from_sums("", "xibe-linux-x86_64").empty());
    CHECK(sha256_from_sums("<html>Not Found</html>", "xibe-linux-x86_64").empty());
}

TEST_CASE("current_version is the compiled-in triple") {
    auto v = current_version();
    CHECK(!v.empty());
    // Shape: digits.digits.digits (the project() version).
    int dots = 0;
    for (char c : v) if (c == '.') ++dots;
    CHECK(dots == 2);
}

#include "xibe/auth/auth.hpp"
#include "xibe/util/user_root.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

TEST_CASE("cached_check: fresh cache honoured, stale/foreign rejected") {
    namespace fs = std::filesystem;
    // Sandbox the user root FIRST: this case writes update_check.json, and
    // without an $XIBE_HOME override that lands in the developer's real
    // ~/.xibe/cache. (The user-root tripwire aborts the binary if a test
    // reaches the real root — see util/user_root.cpp.)
    const auto sandbox = fs::temp_directory_path() /
        ("xibe_update_check_" + std::to_string(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count()));
    std::error_code sec;
    fs::create_directories(sandbox, sec);
#if MAYA_OS_WINDOWS
    _putenv_s("XIBE_HOME", sandbox.string().c_str());
#else
    ::setenv("XIBE_HOME", sandbox.string().c_str(), 1);
#endif

    // update_check.json moved to the cache/ subdir in the single-root
    // consolidation (see util/user_root.hpp); write where cached_check()
    // now reads, not the old config_dir root.
    const auto cache = xibe::util::user_cache_dir() / "update_check.json";
    auto now_s = std::chrono::duration_cast<std::chrono::seconds>(
                     std::chrono::system_clock::now().time_since_epoch())
                     .count();
    auto write = [&](const std::string& body) {
        std::ofstream f(cache, std::ios::trunc);
        f << body;
    };

    // 1. Fresh cache written by THIS binary version → honoured.
    write("{\"checked_at\":" + std::to_string(now_s) +
          ",\"current\":\"" + current_version() + "\"," +
          "\"latest\":\"99.0.0\",\"target\":\"99.0.0\",\"url\":\"u\",\"update_available\":true}");
    auto c = xibe::update::cached_check();
    REQUIRE(c.has_value());
    CHECK(c->update_available);
    CHECK(c->latest == "99.0.0");
    CHECK(c->target == "99.0.0");

    // 1b. A cache from before `target` existed → rejected. Its
    //     update_available meant "a newer tag exists", which is the claim
    //     #119 showed is not "you can install it".
    write("{\"checked_at\":" + std::to_string(now_s) +
          ",\"current\":\"" + current_version() + "\"," +
          "\"latest\":\"99.0.0\",\"url\":\"u\",\"update_available\":true}");
    CHECK(!xibe::update::cached_check().has_value());

    // 1c. "still building" goes stale in minutes, not a day: the release is
    //     about to become installable and must not stay hidden until tomorrow.
    write("{\"checked_at\":" + std::to_string(now_s - 30 * 60) +
          ",\"current\":\"" + current_version() + "\"," +
          "\"latest\":\"99.0.0\",\"target\":\"\",\"pending\":true,\"url\":\"u\","
          "\"update_available\":false}");
    CHECK(!xibe::update::cached_check().has_value());

    // 2. Cache written by a DIFFERENT (older) binary → rejected: after an
    //    update the new binary must not re-announce the delta it just closed.
    write("{\"checked_at\":" + std::to_string(now_s) +
          ",\"current\":\"0.0.1\"," +
          "\"latest\":\"99.0.0\",\"target\":\"99.0.0\",\"url\":\"u\",\"update_available\":true}");
    CHECK(!xibe::update::cached_check().has_value());

    // 3. Expired cache (>24h) → rejected.
    write("{\"checked_at\":" + std::to_string(now_s - 90'000) +
          ",\"current\":\"" + current_version() + "\"," +
          "\"latest\":\"99.0.0\",\"target\":\"99.0.0\",\"url\":\"u\",\"update_available\":true}");
    CHECK(!xibe::update::cached_check().has_value());

    // 4. Corrupt JSON → rejected, no throw.
    write("{not json");
    CHECK(!xibe::update::cached_check().has_value());

    // Teardown: drop the sandbox. Nothing outside it was touched, so
    // there is no real cache to restore (the pre-isolation version of
    // this test save/restored the developer's actual update stamp).
    fs::remove_all(sandbox, sec);
}
