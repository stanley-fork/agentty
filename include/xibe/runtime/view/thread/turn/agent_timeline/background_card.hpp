#pragma once
// Finished background work as cards. A job or subagent that ended is drawn
// by the SAME builders as a tool call: its notice becomes a throwaway
// ToolUse, so a card for something that finished later looks like a card for
// something that finished at once, in every shape and theme.

#include <string>
#include <string_view>
#include <vector>

#include "xibe/domain/conversation.hpp"
#include "xibe/tool/bg_notice.hpp"

namespace xibe::ui {

// The ToolUse name of a finished job's card. Not a tool: nothing calls it.
inline constexpr std::string_view kBackgroundJob = "background_job";

// `owner` (the message or call that carries the notice) keys the cards.
[[nodiscard]] std::vector<ToolUse> background_cards(
    const std::vector<tools::bg_notice::Notice>& notices, std::string_view owner);

// The jobs whose end arrived with this call's result.
[[nodiscard]] std::vector<ToolUse> background_cards_landed(const ToolUse& tc);

// "Command finished", "2 commands finished, 1 failed", "Agent report".
[[nodiscard]] std::string background_label(const std::vector<tools::bg_notice::Notice>& notices);

// Did this call leave its work running in the background? Its card is then
// settled but not done.
[[nodiscard]] bool went_to_background(const ToolUse& tc);

// What such a call had printed by then, without the tool's notes to the model.
[[nodiscard]] std::string output_before_background(const ToolUse& tc);

// process_poll / process_stop: "proc-2 running (5s)" and the output alone.
struct SessionReply {
    std::string state;    // "running 5s", "exit 1", "stopped"; empty: not that shape
    std::string output;
};
[[nodiscard]] SessionReply session_reply(const ToolUse& tc);

}  // namespace xibe::ui
