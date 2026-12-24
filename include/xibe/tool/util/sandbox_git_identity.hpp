#pragma once
// The one file of the host's git config a Minimal-scope sandbox is shown:
// `<workspace>/.xibe/cache/git-identity`, holding `body` ([user] name and
// email). Written by the host, outside the sandbox, so the path is checked
// first: a `.xibe` or `.xibe/cache` that is a symlink, or resolves outside
// the workspace, is refused and nothing is created. Returns the file's path,
// or nullopt when `body` is empty or the file cannot be safely written.

#include <optional>
#include <string>

namespace xibe::tools::util::sandbox {

[[nodiscard]] std::optional<std::string> write_git_identity_file(const std::string& workspace,
                                                                 const std::string& body);

} // namespace xibe::tools::util::sandbox
