// sandbox_disposable_test — where `--sandbox auto` means off.
//
// A container, or `xibe run` as root (how agent benchmarks and cloud boxes
// run), is already the isolation, and per-command wrapping there costs
// tasks their /tmp, their localhost and their background servers. The
// detection itself reads the host; what is pinned here is the override a
// harness uses, and that the masks follow an explicit off.

#include <cstdlib>
#include <string>

#include <maya/core/target.hpp>
#include "agtest.hpp"

#include "xibe/tool/util/sandbox.hpp"
#include "xibe/tool/util/handoff_gate.hpp"
#include "xibe/domain/sandbox_config.hpp"

namespace sb = xibe::tools::util::sandbox;

#if !MAYA_OS_WINDOWS
TEST_CASE("sandbox: XIBE_HOST_DISPOSABLE overrides host detection") {
    ::setenv("XIBE_HOST_DISPOSABLE", "1", 1);
    CHECK(!sb::disposable_host().empty());
    ::setenv("XIBE_HOST_DISPOSABLE", "0", 1);
    CHECK(sb::disposable_host().empty());
    ::unsetenv("XIBE_HOST_DISPOSABLE");
}
#endif

TEST_CASE("sandbox: the unbounded-files switch round-trips") {
    CHECK(!sb::files_unbounded());
    sb::set_files_unbounded(true);
    CHECK(sb::files_unbounded());
    sb::set_files_unbounded(false);
    CHECK(!sb::files_unbounded());
}

TEST_CASE("sandbox: a disposable run's home is the task's, the user's masks stay") {
    // `xibe run` in a container: "put the key in ~/.ssh" is the task, and
    // the file tools refused it while the shell did it anyway.
    xibe::sandbox_cfg::Config cfg;
    cfg.deny_paths = {"/srv/private"};
    auto has = [](const auto& roots, std::string_view p) {
        for (const auto& r : roots)
            if (r.generic_string() == p) return true;
        return false;
    };
    CHECK(!sb::disposable_run());
    auto dev = xibe::tools::util::handoff::mask_roots(cfg, "/w", "/home/u");
    CHECK(has(dev, "/home/u/.ssh"));
    CHECK(has(dev, "/srv/private"));
    sb::set_disposable_run(true);
    auto box = xibe::tools::util::handoff::mask_roots(cfg, "/w", "/home/u");
    sb::set_disposable_run(false);
    CHECK_FALSE(has(box, "/home/u/.ssh"));
    CHECK(has(box, "/srv/private"));
}
