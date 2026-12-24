// accounts_registry_test — the named per-provider account store.
//
// Exercises the registry layer (list/upsert/get/remove/set_active/active_label)
// in a sandboxed XDG_CONFIG_HOME so it never touches real credentials. The
// provider-specific snapshot/activate adapters need live credential files and
// are covered indirectly by the reducer; here we lock the pure registry
// semantics that the switcher UI depends on.

#include <maya/core/target.hpp>
#include "agtest_cap.hpp"
#include "xibe/auth/accounts.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#if !MAYA_OS_WINDOWS
#include <sys/wait.h>
#include <unistd.h>   // getpid, fork
#endif

#include "agtest.hpp"

namespace fs = std::filesystem;
namespace acc = xibe::auth::accounts;

TEST_CASE("accounts registry list/upsert/get/remove/set_active") {
    // Sandbox: a PID-unique config dir so the suite stays hermetic under -j.
    auto root = fs::temp_directory_path() /
                ("xibe_accounts_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    ::setenv("XIBE_HOME", root.c_str(), 1);
    ::setenv("HOME", root.c_str(), 1);
    // Keystore is opt-in (XIBE_USE_KEYSTORE); leaving it unset keeps the
    // pure file/crypt path, which is what we want to exercise here.
    ::unsetenv("XIBE_USE_KEYSTORE");

    // Empty registry.
    CHECK(acc::list(::xibe::IoAccess::grant()).empty(), "fresh registry lists nothing");
    CHECK(acc::active_label(::xibe::IoAccess::grant(), "anthropic").empty(), "no active label initially");
    CHECK(!acc::get(::xibe::IoAccess::grant(), "anthropic", "work").has_value(), "get on empty is nullopt");

    // Upsert two Anthropic accounts + one ChatGPT.
    CHECK(acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "work",     R"({"method":"oauth"})"), "upsert work");
    CHECK(acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "personal", R"({"method":"api_key"})"), "upsert personal");
    CHECK(acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "chatgpt",   "team",     R"({"account_id":"acc_123"})"), "upsert chatgpt");

    // The most recent upsert per provider is active.
    CHECK(acc::active_label(::xibe::IoAccess::grant(), "anthropic") == "personal", "newest upsert is active (anthropic)");
    CHECK(acc::active_label(::xibe::IoAccess::grant(), "chatgpt")   == "team",     "chatgpt active label");

    // list_for scopes by provider.
    CHECK(acc::list_for(::xibe::IoAccess::grant(), "anthropic").size() == 2, "two anthropic accounts");
    CHECK(acc::list_for(::xibe::IoAccess::grant(), "chatgpt").size()   == 1, "one chatgpt account");
    CHECK(acc::list(::xibe::IoAccess::grant()).size() == 3, "three accounts total");

    // get returns the stored secret.
    auto w = acc::get(::xibe::IoAccess::grant(), "anthropic", "work");
    CHECK(w.has_value() && w->secret == R"({"method":"oauth"})", "get returns work secret");

    // Persistence: a fresh read (new process would re-read the file) sees them.
    // We simulate by re-reading through list() which re-parses accounts.json.
    CHECK(acc::path().find("accounts.json") != std::string::npos, "registry path is accounts.json");
    CHECK(fs::exists(acc::path()), "accounts.json written to disk");

    // Switch active explicitly.
    CHECK(acc::set_active(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "work"), "set_active work");
    CHECK(acc::active_label(::xibe::IoAccess::grant(), "anthropic") == "work", "active is now work");
    CHECK(!acc::set_active(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "ghost"), "set_active on missing fails");

    // Upsert existing updates secret + bumps active, doesn't duplicate.
    CHECK(acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "work", R"({"method":"oauth","v":2})"), "re-upsert work");
    CHECK(acc::list_for(::xibe::IoAccess::grant(), "anthropic").size() == 2, "no duplicate row after re-upsert");
    auto w2 = acc::get(::xibe::IoAccess::grant(), "anthropic", "work");
    CHECK(w2 && w2->secret.find("\"v\":2") != std::string::npos, "secret updated in place");

    // Remove the active account → newest remaining is promoted.
    CHECK(acc::remove(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "work"), "remove active work");
    CHECK(acc::get(::xibe::IoAccess::grant(), "anthropic", "work") == std::nullopt, "work is gone");
    CHECK(acc::active_label(::xibe::IoAccess::grant(), "anthropic") == "personal", "personal promoted to active");
    CHECK(acc::list_for(::xibe::IoAccess::grant(), "anthropic").size() == 1, "one anthropic account left");

    // Remove the last one → active label clears.
    CHECK(acc::remove(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "personal"), "remove personal");
    CHECK(acc::list_for(::xibe::IoAccess::grant(), "anthropic").empty(), "no anthropic accounts left");
    CHECK(acc::active_label(::xibe::IoAccess::grant(), "anthropic").empty(), "active label cleared when empty");

    // ChatGPT slot untouched by anthropic churn.
    CHECK(acc::list_for(::xibe::IoAccess::grant(), "chatgpt").size() == 1, "chatgpt account still present");

    // Reject empty provider/label.
    CHECK(!acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "", "x", "s"), "upsert rejects empty provider");
    CHECK(!acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "", "s"), "upsert rejects empty label");

    fs::remove_all(root);
}

// A registry that is there but can't be read (sealed on another machine,
// damaged) parsed as empty, and the next change wrote that one change over
// every saved account.
TEST_CASE("accounts registry: an unreadable file is kept, not replaced by one account") {
    auto root = fs::temp_directory_path() /
                ("xibe_accounts_u_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    ::setenv("XIBE_HOME", root.c_str(), 1);
    ::setenv("HOME", root.c_str(), 1);
    ::unsetenv("XIBE_USE_KEYSTORE");

    const fs::path reg = acc::path();
    fs::create_directories(reg.parent_path());
    const std::string old = "not a registry this xibe can read";
    { std::ofstream(reg, std::ios::binary) << old; }

    CHECK(acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "work", R"({"method":"oauth"})"),
          "a new account can still be saved");
    CHECK(acc::list(::xibe::IoAccess::grant()).size() == 1, "and reads back");

    auto copies = [&] {
        std::vector<fs::path> out;
        const std::string prefix = reg.filename().string() + ".unreadable-";
        for (const auto& e : fs::directory_iterator(reg.parent_path()))
            if (e.path().filename().string().starts_with(prefix)) out.push_back(e.path());
        return out;
    };
    const auto kept = copies();
    CHECK(kept.size() == 1, "the unreadable file is kept beside the new one");
    if (!kept.empty()) {
        std::ifstream in{kept.front(), std::ios::binary};
        const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(got == old, "byte for byte");
    }

    // The registry reads fine now: later changes keep nothing aside.
    CHECK(acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "anthropic", "home", R"({"method":"api_key"})"),
          "second upsert");
    CHECK(copies().size() == 1, "no second copy once the file is readable");
    CHECK(acc::list(::xibe::IoAccess::grant()).size() == 2, "both accounts are there");

    fs::remove_all(root);
}

// Several xibe windows logging into accounts at once. Before the registry
// took a cross-process section, each read accounts.json, added its slot and
// renamed its copy over the others' (through ONE shared ".tmp" name, so two
// could even write the same temp): the losers' accounts silently vanished.
#if !MAYA_OS_WINDOWS
TEST_CASE("accounts registry: concurrent processes never lose an account") {
    auto root = fs::temp_directory_path() /
                ("xibe_accounts_x_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    ::setenv("XIBE_HOME", root.c_str(), 1);
    ::setenv("HOME", root.c_str(), 1);
    ::unsetenv("XIBE_USE_KEYSTORE");

    constexpr int kWriters = 6;
    constexpr int kEach    = 8;
    std::vector<::pid_t> kids;
    for (int w = 0; w < kWriters; ++w) {
        const ::pid_t pid = ::fork();
        if (pid == 0) {
            bool ok = true;
            for (int i = 0; i < kEach; ++i)
                ok = acc::upsert(::xibe::IoAccess::grant(), agtest::cap(), "anthropic",
                                 "w" + std::to_string(w) + "-" + std::to_string(i),
                                 R"({"method":"api_key"})") && ok;
            ::_exit(ok ? 0 : 1);
        }
        if (pid > 0) kids.push_back(pid);
    }
    int failed = 0;
    for (::pid_t p : kids) {
        int st = 0;
        ::waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ++failed;
    }
    CHECK(failed == 0, "every writer's upserts reported success");
    const auto n = acc::list_for(::xibe::IoAccess::grant(), "anthropic").size();
    const std::string survived = "all " + std::to_string(kWriters * kEach)
                               + " accounts survived (got " + std::to_string(n) + ")";
    CHECK(n == kWriters * kEach, survived);
    std::size_t temps = 0;
    for (const auto& e : fs::recursive_directory_iterator(root))
        if (e.path().filename().string().find(".tmp") != std::string::npos) ++temps;
    CHECK(temps == 0, "no temp files left behind");

    fs::remove_all(root);
}
#endif
