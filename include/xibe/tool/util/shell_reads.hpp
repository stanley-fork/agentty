#pragma once
// Which shell commands only look.
//
// The schedulers treat every `shell` call as Exec: it runs alone, in order. A
// model that opens with [ls -la, git log, grep -rn x src, find / -name y] then
// pays for each in turn, though no order is needed between them.
//
// shell_only_reads() says yes only when EVERY simple command of the line is on
// a short list of programs that read files and print, with none of the flags
// that write or run something else, no redirection to a file, no substitution
// and no background job. `cd` is not on it: the shell tool keeps the new
// directory for the next call. Anything it can't parse is a no, which costs
// only the old serial order.
//
// It decides ORDER only. Permissions, hooks and the sandbox never ask it.

#include <string_view>

namespace xibe::tools::util {

[[nodiscard]] bool shell_only_reads(std::string_view command);

} // namespace xibe::tools::util
