#include "xibe/prefill/policy.hpp"

#include <cstdlib>

#include "xibe/provider/openai/transport.hpp"
#include "xibe/prefill/compose.hpp"
#include "xibe/prefill/gather.hpp"
#include "xibe/prefill/blocks/headless.hpp"
#include "xibe/prefill/blocks/subagent.hpp"
#include "xibe/prefill/tool_mentions.hpp"
#include "xibe/provider/selection.hpp"

namespace xibe::prefill {

std::string system_prompt_for(Io io, const provider::Selection& selection,
                              const prefill::Reach& reach, std::string_view pin_key) {
    // An ACP backend is a delegated agent, not a model wire transport. Its
    // session owns instructions; provider::Request.system_prompt is ignored.
    if (selection.kind == provider::Kind::ExternalAcp) return {};

    // ChatGPT/Codex carries a localhost:0 sentinel Endpoint because its
    // long-lived transport does not use the generic endpoint at all. Its
    // registry capability must win before localhost detection.
    const bool openai = selection.kind == provider::Kind::OpenAI;
    const bool chatgpt = openai && selection.is_oauth_native();

    // Compact prompting is a model/endpoint capability decision, not a
    // provider-brand decision. Keep it for self-hosted servers (Ollama's
    // native API, or an OpenAI-compatible one), where small models
    // benefit from short imperative instructions. "Self-hosted" means a
    // server YOU run -- loopback, a LAN box (192.168.x.x, gpu-box,
    // *.local), a tailnet -- the same rule the window probe uses. It used
    // to be loopback-only, so a llama.cpp/vLLM on another machine fed
    // gpt-oss the long hosted prompt and none of the local action rules
    // (#91).
    if (openai && !chatgpt && uses_local_prompt(selection)) {
        const auto c = prefill::apply_profile({}, prefill::Profile::Local);
        return compose({c.identity, c.sections, {}, false, reach},
                       gather_pinned(io, c.sections, pin_key));
    }

    // Every hosted model receives the shared agent/tool/RAG policy plus its
    // provider overlay. Provider adapters only decide how this string is
    // encoded on their wire.
    Composition c{default_config().identity, default_config().sections, {}};
    c.reach = reach;
    return with_overlay(compose(c, gather_pinned(io, c.sections, pin_key)),
                        !openai ? "anthropic" : chatgpt ? "chatgpt" : "openai");
}

std::string system_prompt_for(Io io, const provider::Selection& selection,
                              const prefill::Config& config,
                              std::string_view custom_identity,
                              const prefill::Reach& reach,
                              std::string_view pin_key) {
    if (selection.kind == provider::Kind::ExternalAcp) return {};
    const Composition c{config.identity, config.sections, custom_identity,
                        !prefill::advertises_tools(config), reach};
    return with_overlay(compose(c, gather_pinned(io, c.sections, pin_key)),
                        selection.kind != provider::Kind::OpenAI ? "anthropic"
                        : selection.is_oauth_native()            ? "chatgpt"
                                                                 : "openai");
}

PrefillPin parse_prefill_pin(const char* env_value) {
    if (env_value == nullptr || *env_value == '\0') return {};
    if (auto p = prefill::parse_profile(env_value)) return {p, {}};
    return {std::nullopt, env_value};
}

const PrefillPin& prefill_pin() noexcept {
    static const PrefillPin pin = parse_prefill_pin(std::getenv("XIBE_PREFILL_PROFILE"));
    return pin;
}

prefill::Config effective_prefill(const prefill::Config& stored) {
    if (const auto& p = prefill_pin().pinned) return prefill::apply_profile(stored, *p);
    return stored;
}

bool uses_local_prompt(const provider::Selection& selection, std::string_view model_id) {
    return provider::runs_locally(selection) && !is_large_open_model(model_id);
}

bool is_local_model(const provider::Selection& selection, std::string_view model_id) {
    if (!uses_local_prompt(selection, model_id)) return false;
    return !(model_id.ends_with("-cloud") || model_id.ends_with(":cloud"));
}

std::string local_prefill_notice(const provider::Selection& selection, std::string_view model_id,
                                 const prefill::Config& effective, bool pinned) {
    if (!is_local_model(selection, model_id)) return {};
    if (prefill::detect_profile(effective) == prefill::Profile::Local) return {};
    std::string name = model_id.empty() ? std::string{"this model"} : std::string{model_id};
    // Where to act comes FIRST: the status row clips at its right edge, and
    // the old wording (reason first, 120 columns of it) ended in
    // "Settings → …" on every terminal narrower than that.
    return (pinned ? std::string{"XIBE_PREFILL_PROFILE pins the prefill profile; Local"}
                   : std::string{"Settings \xe2\x86\x92 Prefill \xe2\x86\x92 Profile: Local"})
         + " usually suits " + name + ", a local model";
}

std::string local_system_prompt(Io io, const prefill::Reach& reach) {
    const auto c = prefill::apply_profile({}, prefill::Profile::Local);
    return compose({c.identity, c.sections, {}, false, reach},
                   gather(io, c.sections));
}

// The budget line names tools only where the subagent can call them, so the
// marks must parse: checked when this file compiles.
static_assert(mentions::fault(blocks::kSubagentBudget).empty());

std::string subagent_prompt(Io io, const provider::Selection& selection, std::string_view role,
                            bool read_only, int max_turns, std::chrono::seconds wall,
                            const prefill::Reach& reach, std::string_view model_id) {
    // A local model gets the same compact prompt (with its "do the work,
    // never refuse a big task" rules) the main turn gives it. The lean hosted
    // prompt left `xibe run` and every subagent on a small local model
    // without them, which is the refusal in #91.
    std::string out = uses_local_prompt(selection, model_id) ? local_system_prompt(io, reach)
                                                             : default_system_prompt(io, /*lean=*/true, reach);
    out += "\n\n<subagent>\n";
    out += role;
    out += "\n\n";
    out += blocks::kSubagentRules;
    out += "\n\nBUDGET: at most " + std::to_string(max_turns) + " turns and "
         + std::to_string(wall.count() / 60) + " minutes."
         + mentions::render(blocks::kSubagentBudget, reach);
    if (read_only) {
        out += "\n\n";
        out += blocks::kSubagentReadOnly;
    }
    out += "\n</subagent>";
    return out;
}

std::string headless_prompt(Io io, const provider::Selection& selection, std::string_view role,
                            bool custom_role, bool read_only, int max_turns,
                            std::chrono::seconds wall, const prefill::Reach& reach,
                            std::string_view model_id) {
    // The main prompt's working sections plus the project's own instructions,
    // which every other headless harness reads too. Not output-formatting:
    // nothing renders this run's answer.
    static constexpr SectionSet kHeadless = [] {
        SectionSet s = detail::kBuildSections;
        s.set(Section::OutputFormatting, false);
        return s;
    }();
    std::string out;
    if (uses_local_prompt(selection, model_id)) {
        out = local_system_prompt(io, reach);
    } else {
        const Composition c{Identity::Xibe, kHeadless, {}, false, reach};
        out = compose(c, gather(io, c.sections));
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    out += "\n\n";
    out += blocks::kHeadlessRules;
    if (custom_role) {
        out += "\n\n";
        out += role;
    }
    out += "\n\nBUDGET: at most " + std::to_string(max_turns) + " turns and "
         + std::to_string(wall.count() / 60) + " minutes."
         + mentions::render(blocks::kSubagentBudget, reach);
    if (read_only) {
        out += "\n\n";
        out += blocks::kSubagentReadOnly;
    }
    return out;
}

} // namespace xibe::prefill
