#pragma once
// The whole of a background command's output, for reading it live (^O).
// bg_jobs::log_tail gives the panel its few newest lines; this gives the
// reader everything the stored-output cap allows.

#include <cstddef>
#include <string>
#include <vector>

#include "xibe/tool/bg_jobs.hpp"

namespace xibe::tools::bg_jobs {

// How much of a log the reader holds: what any tool's stored output may be.
inline constexpr std::size_t kLogWindow = 256 * 1024;

// The newest kLogWindow bytes of a job's log as clean lines (log_tail's
// cleaning; blank lines kept). When the log is longer, the first line says
// how much came before and where the whole of it is, in the form the
// viewer shows as a cut marker.
[[nodiscard]] std::vector<std::string> log_text(Io, const std::string& path);

}  // namespace xibe::tools::bg_jobs
