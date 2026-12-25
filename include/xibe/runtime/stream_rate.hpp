#pragma once
// What the tok/s readout and its graph measure right now: the answer once it
// is arriving, the reasoning until then. One rule for the reducer that
// samples it and the view that draws it.

#include <chrono>
#include <cstddef>
#include <optional>

#include "xibe/runtime/model.hpp"

namespace xibe {

struct StreamRate {
    std::chrono::steady_clock::time_point since;   // when this output began
    std::size_t bytes    = 0;                      // so far, 4 to a token
    bool        thinking = false;
};

// nullopt: nothing is being produced (waiting for the first token, or
// between the reasoning and the answer).
[[nodiscard]] inline std::optional<StreamRate> stream_rate(const Model& m) {
    const phase::Active* a = active_ctx(m.s.phase);
    if (!a || !m.s.is_streaming()) return std::nullopt;
    constexpr std::chrono::steady_clock::time_point kUnset{};
    if (a->first_delta_at != kUnset)
        return StreamRate{a->first_delta_at, a->live_delta_bytes, false};
    if (a->first_reasoning_at == kUnset || m.d.current.messages.empty()) return std::nullopt;
    const Message& msg = m.d.current.messages.back();
    if (msg.role != Role::Assistant || !msg.thinking_open()) return std::nullopt;
    // The provider's count over the text's length: what it sends can be a
    // few titles for thousands of tokens.
    const std::size_t counted = msg.telemetry ? msg.telemetry->reasoning_tokens : 0;
    const std::size_t bytes   = counted ? counted * 4 : msg.reasoning_display_text().size();
    if (bytes == 0) return std::nullopt;
    return StreamRate{a->first_reasoning_at, bytes, true};
}

} // namespace xibe
