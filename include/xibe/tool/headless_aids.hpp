#pragma once
// headless_aids — what the `xibe run` loop adds around the model when no one
// is watching: the repeat guard, time checks, the review before it stops,
// and a probe of the machine for its first message. The decisions are pure
// (tested in tests/headless_aids_test.cpp); the loop in
// mcp_tools_backends.cpp applies them.
//
// Why these exist: the harnesses at the top of Terminal-Bench 2 (Terminus-
// KIRA, Meta-Harness, LangChain's deepagents) each report the same few wins
// over the bare loop: a checklist before completion, time-budget warnings,
// and a snapshot of the environment up front. Our own traces showed the
// fourth: the repeat guard counted a `pytest` run four times across a debug
// session (with edits between) as a loop, and stopped the run.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "xibe/tool/effects.hpp"

namespace xibe::tools::headless {

// The run of IDENTICAL consecutive calls. A call with other arguments (an
// edit between two test runs) ends the streak; a success only extends it
// when its output is the same as last time (process_poll on a job that is
// still printing is waiting, not looping).
class RepeatGuard {
public:
    enum class Verdict { None, Nudge, Stop };
    // Nudge on the 3rd identical success, stop on the 6th.
    Verdict succeeded(std::string_view key, std::uint64_t output_hash);
    // Nudge on the 3rd identical failure in a row, stop on the 4th.
    Verdict failed(std::string_view key);

private:
    std::string   key_;
    std::uint64_t out_ = 0;
    bool          ok_ = false;
    int           n_ = 0;
};

// FNV-1a, for RepeatGuard's output_hash.
[[nodiscard]] std::uint64_t hash_text(std::string_view s) noexcept;

// The time check due now, if any: once at half the wall clock and once at
// three quarters, for runs of at least 4 minutes (shorter ones only get the
// loop's two-minute wrap-up). `fired` counts the checks already sent and is
// advanced when one is returned.
[[nodiscard]] std::optional<std::string> time_check(std::chrono::seconds elapsed,
                                                    std::chrono::seconds wall, int& fired);

// The note sent once when a headless run first tries to finish: the task
// again and the checklist to hold the work against.
// `brief` lets it answer in one word when nothing needs fixing.
[[nodiscard]] std::string completion_review(std::string_view task, bool brief);

// Is this run short enough for the brief review? On a run under a minute
// the full one was 30% of the wall clock and the brief one solved as many
// (Terminal-Bench 2, 20 quick tasks x3). On longer runs the full one is
// 4-7% of the time, and the brief one tended to confirm without checking:
// 31/48 solved against 35/48 on 24 harder tasks.
[[nodiscard]] bool brief_review(std::chrono::seconds elapsed, int turns);

// Is the reply to that review the bare confirmation it asks for when
// nothing changed ("CONFIRMED")? Then the run keeps the final message it
// already wrote instead of paying for the model to write it twice.
[[nodiscard]] bool confirms_review(std::string_view reply);

// Does a call made during the review mean it found something to fix: it
// failed, or it edits files? A shell command that worked is a check. The
// review thinks at low effort until then.
[[nodiscard]] constexpr bool review_found_work(bool failed, EffectSet effects) noexcept {
    return failed || (effects.has(Effect::WriteFs) && !effects.has(Effect::Exec));
}

// Does a final message say the task is not done ("The task is not
// complete. I did not recover the key")? Our runs gave up like that with
// three quarters of their time left; the loop sends them back to work.
[[nodiscard]] bool says_unfinished(std::string_view answer);

// Does it say the result was never checked ("I could not confirm its values
// match", "unverified")? A run wrote a guess like that at 36 s of 15 minutes
// and stopped; the loop sends it back to find a check.
[[nodiscard]] bool says_unverified(std::string_view answer);

// The note for a run that gave up (or, with `unverified`, stopped on an
// unchecked result) with `left` of `wall` still to go.
[[nodiscard]] std::string persist_note(std::chrono::seconds left, std::chrono::seconds wall,
                                       bool unverified = false);

// Whether that much time is still worth sending it back for: at least 5
// minutes and a quarter of the clock.
[[nodiscard]] bool worth_persisting(std::chrono::seconds left, std::chrono::seconds wall);

// Facts about the machine the run is on, read without spawning anything:
// the working directory's entries, which common tools are on PATH (and
// which are not), CPUs, memory, free disk, GPU devices, user.
[[nodiscard]] std::string environment_probe(const std::filesystem::path& cwd);

// The probe's OS and package-manager lines, read under `root`: the
// distro, apt lists that were never fetched (`apt-get install` fails until
// `apt-get update`), and a system Python that refuses pip (PEP 668). Runs
// spent a failed install and a retry on each.
[[nodiscard]] std::string package_notes(const std::filesystem::path& root);

}  // namespace xibe::tools::headless
