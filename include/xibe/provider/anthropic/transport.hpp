#pragma once
// xibe::provider::anthropic — the wire layer that talks to api.anthropic.com.
// Impersonates the Claude Code CLI on the wire so OAuth tokens are accepted;
// see memory/project_claude_code_wire.md for the full header/body contract.

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json_fwd.hpp>  // only json signatures below; full type lives in transport.cpp

#include "xibe/auth/auth.hpp"
#include "xibe/domain/catalog.hpp"
#include "xibe/domain/conversation.hpp"
#include "xibe/io/http.hpp"
#include "xibe/provider/provider.hpp"   // provider::ToolSpec, provider::Request, lower_shared
#include "xibe/runtime/msg.hpp"
#include "xibe/util/io.hpp"

namespace xibe::provider {
// Forward-decl: the shared stream-epilogue outcome (stream_epilogue.hpp).
struct StreamResult;
}

namespace xibe::provider::anthropic {

// Re-export the typed credential from the auth domain. Keeping it in
// `auth::` (not duplicated here) lets the abstract `provider::Request`
// hold it without dragging an anthropic-specific header in.
using auth::AuthHeader;
using auth::ApiKeyHeader;
using auth::BearerHeader;
using auth::make_auth_header;
using auth::is_empty;

// The tool spec is provider-agnostic: same shape on every wire (name,
// description, JSON schema, eager-streaming flag). Aliased to the shared
// provider::ToolSpec rather than re-declared, so the abstract request's tools
// move straight into an anthropic::Request with no per-field conversion (see
// provider::lower_shared). One type, one source of truth.
using ToolSpec = provider::ToolSpec;

struct Request {
    std::string model;
    std::string system_prompt;
    std::vector<Message> messages;
    std::vector<ToolSpec> tools;
    // Always set by AnthropicProvider from provider::Request (which owns the
    // default). No initializer here — keeping one risks the same silent-
    // override bug that masked the cap on long write/edit calls.
    int max_tokens;

    // Typed credential. The variant arm IS the header name; there's no
    // way to send (Bearer-token, "x-api-key") or vice versa because
    // build_request_headers does std::visit and the two arms emit
    // different header names.
    AuthHeader auth;

    // Per-turn retry attempt count, copied from provider::Request.
    // Stamped on the wire as x-stainless-retry-count. Default 0.
    int retry_count = 0;

    // Reasoning effort wire value ("low".."max"), copied from
    // provider::Request and already clamped to the model's capability.
    // Empty = no thinking (default). Non-empty makes run_stream_sync send
    // adaptive thinking + output_config.effort and replay thinking blocks.
    std::string effort;
    // Copied from provider::Request: when true AND effort is on, request
    // VISIBLE thinking (interleaved-thinking beta) so thinking deltas reach
    // the wire instead of being redacted. See beta_values_for.
    bool show_reasoning = false;
    // The user hid reasoning (Appearance ▸ Thinking is Hidden). Kept apart
    // from show_reasoning, which is also false on an off turn: per-message
    // effort holds the thinking display fixed for the thread, so it needs
    // the user's choice, not the turn's.
    bool reasoning_hidden = false;
    // Copied from provider::Request: live titles over a late summary.
    bool reasoning_live = true;
};

using EventSink = std::function<void(Msg)>;

// Runs a streaming request synchronously on the calling thread. Each SSE event
// is dispatched through `sink` as a Msg. Returns a StreamResult naming how the
// turn ended (the terminal Msg is derived from the same classification).
// `cancel` is polled at frame boundaries; tripping it sends RST_STREAM and
// returns within ~200 ms with a StreamError("cancelled") if no cleaner
// terminal event has arrived first.
provider::StreamResult run_stream_sync(Request req, EventSink sink,
                                       http::CancelTokenPtr cancel = {});

// Build the Anthropic-shaped messages array from our Thread.
[[nodiscard]] nlohmann::json build_messages(const Thread& t);

// Same as build_messages but emits the raw JSON string directly (hot
// path; avoids the json tree round-trip). Applies the per-result wire
// byte-budget cap on tool outputs. Exposed for tests.
//
// `wire_tools`: the names in this request's `tools` (empty: it sends none).
// A tool_search result becomes tool_reference blocks only when every name it
// loaded is among them; otherwise it goes as text, since a reference to an
// undefined tool fails the request. nullopt skips the check (tests, shim).
//
// `effort_before`: per message, an effort level to set just before it via an
// effort-only system message ("" = none). See effort_plan.hpp.
[[nodiscard]] std::string messages_json_string(
    const Thread& t, bool include_thinking = false,
    const std::optional<std::vector<std::string>>& wire_tools = std::nullopt,
    const std::vector<std::string>* effort_before = nullptr);

// Fetch available models from Anthropic API. Takes the typed AuthHeader
// so the model-list endpoint shares the same header-vs-token discipline
// as the streaming path.
[[nodiscard]] std::vector<ModelInfo> list_models(Io io, const AuthHeader& auth);

// TEST SEAM: drive the SSE event parser directly. Feeds each (event, data)
// pair through the same dispatch_event() the live on_chunk path uses and
// returns the exact Msg sequence the reducer would see. Lets a golden test
// pin the SSE→Msg behavior so the parser can be refactored (e.g. split into
// its own module) with a byte/shape guarantee — mirrors the ChatGPT /
// OpenAI providers' parse_sse_for_test.
[[nodiscard]] std::vector<Msg> parse_sse_for_test(
    const std::vector<std::pair<std::string, std::string>>& events);

} // namespace xibe::provider::anthropic
