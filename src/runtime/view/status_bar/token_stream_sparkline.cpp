#include "xibe/runtime/view/status_bar/token_stream_sparkline.hpp"
#include <maya/core/anim_clock.hpp>   // anim_now: the frame clock

#include <algorithm>
#include <chrono>
#include <vector>

#include "xibe/runtime/stream_rate.hpp"
#include "xibe/runtime/view/palette.hpp"

namespace xibe::ui {

namespace {

// Pull the rate ring buffer out in chronological (oldest → newest) order.
std::vector<float> ordered_rate_history(const StreamState& s) {
    std::vector<float> out;
    out.reserve(StreamState::kRateSamples);
    if (s.rate_history_full) {
        for (std::size_t i = 0; i < StreamState::kRateSamples; ++i) {
            const auto idx = (s.rate_history_pos + i) % StreamState::kRateSamples;
            out.push_back(s.rate_history[idx]);
        }
    } else {
        for (std::size_t i = 0; i < s.rate_history_pos; ++i)
            out.push_back(s.rate_history[i]);
    }
    return out;
}

} // namespace

maya::TokenStreamSparkline::Config token_stream_sparkline_config(const Model& m) {
    const bool is_streaming = m.s.is_streaming() && m.s.active();

    auto hist = ordered_rate_history(m.s);
    auto now  = maya::anim_now();
    // The current sub-turn's live output, reasoning included; nullopt means
    // nothing is arriving → we'll fall back to the historical sparkline.
    const auto src = stream_rate(m);
    long long ts_ms = src
        ? std::chrono::duration_cast<std::chrono::milliseconds>(
              now - src->since).count()
        : 0;
    double approx_tok = src ? static_cast<double>(src->bytes) / 4.0 : 0.0;

    // Pick the displayed rate: live during streaming (after a 250 ms
    // warm-up so the first frame isn't a divide-by-tiny-time spike),
    // freeze on most recent sample otherwise (so the number doesn't
    // decay during tool execution), 0 before any data. While streaming
    // we show the Motion-smoothed value — .get() self-ticks on the shared
    // frame clock and keeps frames armed while gliding — so the readout
    // glides instead of strobing frame-to-frame.
    float disp_rate;
    if (is_streaming && ts_ms >= 250) {
        disp_rate = static_cast<float>(m.s.disp_rate.get());
    } else if (!hist.empty()) {
        disp_rate = hist.back();
    } else {
        disp_rate = 0.0f;
    }

    maya::TokenStreamSparkline::Config cfg;
    cfg.rate    = disp_rate;
    cfg.total   = static_cast<int>(approx_tok);
    cfg.history = std::move(hist);
    cfg.color   = highlight;
    cfg.live    = is_streaming;
    return cfg;
}

} // namespace xibe::ui
