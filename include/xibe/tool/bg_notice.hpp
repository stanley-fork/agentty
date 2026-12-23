#pragma once
// The background notices the model reads (bg_jobs.hpp writes a job's, the
// subagent runner writes a report's), read back so the user can be shown a
// card instead of that text.
//
// They reach a transcript two ways: as a message of their own ("[background]
// …", one or more, a blank line apart), and, for a job that ends mid-turn,
// in front of the next tool result.
//
// Its own header, not part of bg_jobs.hpp: only the few files that draw or
// skip these need it.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xibe::tools::bg_notice {

inline constexpr std::string_view kTag   = "[background] ";
inline constexpr std::string_view kJob   = "[background] job ";
inline constexpr std::string_view kAgent = "[background] subagent ";

// Is this message a notice, not something the user wrote?
[[nodiscard]] inline bool is_notice(std::string_view text) noexcept {
    return text.starts_with(kJob) || text.starts_with(kAgent);
}

struct Notice {
    enum class End { Finished, Failed, Stopped };
    bool               agent = false;
    End                end = End::Finished;
    std::string        id;          // "proc-3", "sa-1b1a8"
    std::string        what;        // the command; an agent's task title
    std::string        type;        // an agent's type
    std::optional<int> code;        // a job's exit code, when known
    float              seconds = 0; // how long it ran; 0: not said
    std::string        told;        // what the user told an agent, for the reader
    std::string        output;      // a job's last output; an agent's report
};

struct Parsed {
    std::vector<Notice> notices;
    std::size_t         used = 0;   // bytes of the text the notices cover
};

// A whole message of notices: each runs to the next one or the end.
[[nodiscard]] Parsed parse_message(std::string_view text);

// The job notices in front of a tool result. Stops at the first byte that
// isn't one, so `text.substr(used)` is the call's own output. A notice whose
// end can't be told from the output after it is left alone.
[[nodiscard]] Parsed parse_prefix(std::string_view text);

}  // namespace xibe::tools::bg_notice
