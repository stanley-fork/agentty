#pragma once
// bg_wait — the waits on the background registries (agent_jobs.hpp,
// bg_jobs.hpp), and the few calls only their own waiters make.
//
// Apart from those two headers on purpose: Msg includes them, so a new
// declaration there rebuilds everything.
//
// Every wait here ends AT ONCE when its stop token is requested. The streams
// that watch background work used to slice a plain timed wait so they would
// notice their stop within half a second, and quitting xibe then took up to
// that long, waiting for a watcher that was asleep.

#include <chrono>
#include <cstdint>
#include <stop_token>
#include <string>

#include <maya/runtime.hpp>

#include "xibe/tool/agent_jobs.hpp"

namespace xibe::tools::agent_jobs {

// Until the registry's revision passes `since`, `stop` is requested, or `d`
// elapses. Returns the revision seen. The revision moves with every run's
// card (state, feed, model, messages), not with streamed text.
[[nodiscard]] std::uint64_t wait_past(const maya::unlocked& cap, std::stop_token stop,
                                      std::uint64_t since, std::chrono::milliseconds d);

// Until run `id`'s OWN entry moves off `rev` (or is gone), `stop` is
// requested, or `d` elapses. What an attached `task` call waits on: another
// run's progress doesn't end this wait.
void wait_moved(const maya::unlocked& cap, std::stop_token stop, const std::string& id,
                std::uint64_t rev, std::chrono::milliseconds d);

// What a viewer of a run's conversation waits on: streamed text, a new
// transcript snapshot, a message queued or read, a run starting or ending.
// Returns the counter seen (start from 0).
[[nodiscard]] std::uint64_t wait_view_past(const maya::unlocked& cap, std::stop_token stop,
                                           std::uint64_t since, std::chrono::milliseconds d);

// An attached `task` call is waiting to read run `id`'s report. While it is,
// the run's entry is neither dropped to make room nor replaced by a new run
// of the same id: a follow-up that started in the instant between the run
// ending and its caller reading the report used to take the report with it.
// Counted, and released by the destructor.
class Awaiting {
public:
    Awaiting(const maya::unlocked& cap, std::string id);
    // The count begin_awaited already took: only the release is this one's.
    struct adopt_t {};
    static constexpr adopt_t adopt{};
    Awaiting(const maya::unlocked& cap, std::string id, adopt_t);
    ~Awaiting();
    Awaiting(const Awaiting&)            = delete;
    Awaiting& operator=(const Awaiting&) = delete;
private:
    const maya::unlocked& cap_;
    std::string           id_;
};

// begin_limited for a run its caller will wait on: the caller is counted as
// awaiting in the step that starts the run, so there is no moment in which
// the run can end and be started again before its caller is counted. Adopt
// the count with Awaiting{cap, id, Awaiting::adopt} when `stop` is set.
[[nodiscard]] Begun begin_awaited(const maya::unlocked& cap, Info info,
                                  std::size_t max_background);

// Until run `id` can be started again: its report has been read by every
// call that waited for it (or it is running, or gone). What a follow-up that
// arrives in that instant waits out, instead of being turned away. False
// when `stop` or `d` ended the wait first.
[[nodiscard]] bool wait_read(const maya::unlocked& cap, std::stop_token stop,
                             const std::string& id, std::chrono::milliseconds d);

}  // namespace xibe::tools::agent_jobs

namespace xibe::tools::bg_jobs {

// wait_jobs_past (bg_jobs.hpp) that a stop ends at once.
[[nodiscard]] std::uint64_t wait_jobs_past(const maya::unlocked& cap, std::stop_token stop,
                                           std::uint64_t since, std::chrono::milliseconds d);

// How the user's stop of a job (stop_by_user) came out. The stop goes through
// process_stop, which forgets the job's own end report on the way in; if the
// job turned out to have ended by itself, that report has to be put back or
// the model never hears the job ended.
enum class UserStop : std::uint8_t {
    Stopped,       // the user's stop ended it: the caller reports that
    EndedItself,   // it had already ended: its own report stands
    Failed,        // the session was gone (the model stopped it first)
};
void settle_user_stop(const maya::unlocked& cap, const std::string& id, UserStop how);

}  // namespace xibe::tools::bg_jobs
