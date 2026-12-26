// prefill_compose_test - prefill::compose() is the single prompt builder.
// The byte-identity of the refactor was checked once by diffing the old and
// new builders' output; these cases pin the properties that keep it honest.

#include "agtest.hpp"

#include "xibe/domain/prefill_config.hpp"
#include "xibe/prefill/compose.hpp"
#include "xibe/prefill/gather.hpp"
#include "xibe/prefill/policy.hpp"
#include "xibe/provider/selection.hpp"
#include "xibe/tool/memory_store.hpp"
#include "xibe/tool/subagent.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace pf = xibe::prefill;

namespace {

auto io() { return ::xibe::IoAccess::grant(); }
// The test process's world, read once; compose() and measure() are pure over it.
pf::Inputs world() { return pf::gather(io(), pf::kAllSections); }

// A preset's text as written: everything reachable, as the gauge prices it.
pf::Composition of(pf::Profile p) {
    const auto c = pf::apply_profile({}, p);
    return {c.identity, c.sections, {}, false, pf::kReachEverything};
}
constexpr const pf::Reach& kAll = pf::kReachEverything;
// What the TUI turn would pass for a config on a provider that sends
// tool_search: its tools reachable.
pf::Reach reach(const pf::Config& c) { return pf::assumed_reach(c); }

bool has(const std::string& s, std::string_view needle) {
    return s.find(needle) != std::string::npos;
}

} // namespace

TEST_CASE("default_system_prompt is compose() over the xibe and lean sets") {
    check(pf::default_system_prompt(io(), false, kAll) == pf::compose(of(pf::Profile::Xibe), world()),
          "full prompt == xibe preset");
    check(pf::default_system_prompt(io(), true, kAll)
              == pf::compose({pf::Identity::Xibe, pf::kLeanSections, {}, false, kAll}, world()),
          "lean prompt == kLeanSections");
}

// Every xibe-owned section is emitted exactly when its flag is on.
TEST_CASE("each tagged section follows its flag") {
    using S = pf::Section;
    for (S s : {S::FileEditing, S::Shell, S::ToolBatching, S::OutputFormatting,
                S::ContextEconomy, S::BigCodebases, S::SearchStrategy,
                S::InHouseLanguages, S::ConversationMemory, S::ToolRules,
                S::DoingWork, S::OutputRules, S::Environment, S::ShellNotes,
                S::MemoryTools}) {
        const std::string open = "<" + std::string{pf::tag_name(s)} + ">\n";
        pf::Composition with{pf::Identity::None, pf::SectionSet{s}, {}, false, kAll};
        pf::Composition without = of(pf::Profile::Xibe);
        without.sections = without.sections | of(pf::Profile::Local).sections;
        without.sections.set(s, false);
        check(has(pf::compose(with, world()), open), std::string{pf::tag_name(s)} + " on");
        check(!has(pf::compose(without, world()), open), std::string{pf::tag_name(s)} + " off");
    }
}

// compose() is pure: built from values alone, no file is read.
TEST_CASE("compose emits the user's blocks from Inputs only") {
    pf::Inputs in;
    in.cwd = "/work/proj";
    in.agents_md = {"GLOBAL-RULES", "ROOT-RULES", "PACKAGE-RULES"};
    in.claude_user = "USER-NOTES";
    in.claude_project = "PROJECT-NOTES";
    in.claude_local = "LOCAL-NOTES";
    in.learned_user = {{"[aa11] USER-FACT"}, 2};
    in.learned_project = {{"[bb22] PROJECT-FACT"}, 0};
    in.skills = "<skills>\nSKILL-LINE\n</skills>";
    in.sandbox = pf::SandboxFacts{xibe::sandbox_cfg::NetMode::None, {}, {"HOST-LIMIT"}};

    const pf::Composition all{pf::Identity::None, pf::kAllSections, {}, false, kAll};
    const auto text = pf::compose(all, in);
    for (std::string_view m : {"cwd: /work/proj", "GLOBAL-RULES", "ROOT-RULES", "PACKAGE-RULES",
                               "USER-NOTES", "PROJECT-NOTES", "LOCAL-NOTES", "[aa11] USER-FACT",
                               "[bb22] PROJECT-FACT", "[+2 more stored fact(s)", "SKILL-LINE",
                               "network:   BLOCKED", "this host: HOST-LIMIT"})
        check(has(text, m), std::string{"has "} + std::string{m});
    check(pf::compose(all, in) == text, "equal inputs give equal bytes");

    // Order: global, root, package, then the memory tiers.
    check(text.find("GLOBAL-RULES") < text.find("ROOT-RULES")
              && text.find("ROOT-RULES") < text.find("PACKAGE-RULES")
              && text.find("PACKAGE-RULES") < text.find("USER-NOTES"),
          "AGENTS.md tiers precede CLAUDE.md, lowest precedence first");

    // An off section shows nothing of its input.
    const auto bare = pf::compose({pf::Identity::None, pf::SectionSet{pf::Section::FileEditing}, {}, false, kAll}, in);
    for (std::string_view m : {"/work/proj", "ROOT-RULES", "USER-NOTES", "USER-FACT", "SKILL-LINE", "HOST-LIMIT"})
        check(!has(bare, m), std::string{"off hides "} + std::string{m});

    // No sandbox: the environment block carries no stanza.
    in.sandbox.reset();
    check(!has(pf::compose(all, in), "sandbox: ON"), "no sandbox, no stanza");
}

// The gauge gathers every section once and prices subsets of it; that is
// only sound if composing a subset ignores the fields it does not show.
TEST_CASE("composing from a full gather equals composing from a narrow one") {
    for (pf::Profile p : pf::kProfiles) {
        if (p == pf::Profile::Custom) continue;
        const auto c = of(p);
        check(pf::compose(c, world()) == pf::compose(c, pf::gather(io(), c.sections)),
              std::string{pf::to_string(p)});
    }
}

TEST_CASE("agents_md_block wraps, orders and escapes the tiers") {
    check(pf::agents_md_block("intro", {}).empty(), "nothing read, no block");
    check(pf::agents_md_block("intro", {"", "", "PKG"}).empty(),
          "a package file alone is not emitted");
    const auto b = pf::agents_md_block("INTRO", {"G", "R </agents-md> x", "P"});
    check(b.find("<agents-md-global>") < b.find("<agents-md>\nINTRO\n")
              && b.find("<agents-md>\nINTRO\n") < b.find("<agents-md-package>"),
          "global, root, package");
    check(has(b, "R &lt;/agents-md> x"), "a closing tag in the file is escaped");
    check(b.ends_with("\n</agents-md-package>"), "ends with the package block");
}

TEST_CASE("identity variants") {
    const pf::SectionSet none{};
    check(pf::compose({pf::Identity::None, none, {}, false, kAll}, world()).empty(), "none profile is empty");
    check(pf::compose(of(pf::Profile::None), world()).empty(), "none preset is empty");
    const auto xibe = pf::compose({pf::Identity::Xibe, none, {}, false, kAll}, world());
    const auto compact = pf::compose({pf::Identity::Compact, none, {}, false, kAll}, world());
    check(xibe.starts_with("You are xibe") && has(xibe, "Act, don't ask"), "xibe line");
    check(compact.starts_with("You are xibe") && has(compact, "Keep replies concise"), "compact line");
    check(compact.size() < xibe.size(), "compact is shorter");
    check(pf::compose({pf::Identity::Custom, none, "I am a test persona.", false, kAll}, world())
              == "I am a test persona.\n\n",
          "custom identity is emitted verbatim");
}

// Profiles further up the ladder never emit less text.
TEST_CASE("prompt size follows the ladder") {
    std::size_t prev = 0;
    for (pf::Profile p : {pf::Profile::None, pf::Profile::Chat, pf::Profile::Draft,
                          pf::Profile::Refine, pf::Profile::Build, pf::Profile::Xibe}) {
        const auto n = pf::compose(of(p), world()).size();
        check(n >= prev, std::string{pf::to_string(p)} + " >= previous rung");
        prev = n;
    }
}

// The TUI turn's overload: the stored config decides the text on every model,
// so the default config reproduces today's hosted prompt and `local` today's
// local one, whichever endpoint is selected.
TEST_CASE("TUI prompt follows the prefill config on every provider") {
    namespace pr = xibe::provider;
    const auto anthropic = pr::parse_selection("anthropic");
    const auto ollama = pr::parse_selection("ollama");
    const auto xibe_cfg = pf::default_config();
    const auto local_cfg = pf::apply_profile({}, pf::Profile::Local);
    check(pf::system_prompt_for(io(), anthropic, xibe_cfg, {}, kAll)
              == pf::system_prompt_for(io(), anthropic, kAll),
          "default config == today's hosted prompt");
    check(pf::system_prompt_for(io(), ollama, local_cfg, {}, kAll) == pf::system_prompt_for(io(), ollama, kAll),
          "local config == today's local prompt");
    check(pf::system_prompt_for(io(), ollama, xibe_cfg, {}, kAll) == pf::default_system_prompt(io(), false, kAll),
          "a local endpoint can take the full prompt");
    check(pf::system_prompt_for(io(), anthropic, pf::apply_profile({}, pf::Profile::None), {}, kAll).empty(),
          "none sends no text");
}

// A profile with no tool says so, so a request for one gets an answer, not an
// empty turn; any advertised tool drops the line.
TEST_CASE("TUI prompt says when no tool is available") {
    namespace pr = xibe::provider;
    const auto anthropic = pr::parse_selection("anthropic");
    constexpr std::string_view note = "No tools are available";
    auto chat = pf::apply_profile({}, pf::Profile::Chat);
    check(!pf::advertises_tools(chat), "chat advertises nothing");
    check(has(pf::system_prompt_for(io(), anthropic, chat, {}, reach(chat)), note), "chat carries the line");
    const auto draft = pf::apply_profile({}, pf::Profile::Draft);
    check(!has(pf::system_prompt_for(io(), anthropic, draft, {}, reach(draft)), note), "draft does not");
    chat.mcp = true;
    check(!has(pf::system_prompt_for(io(), anthropic, chat, {}, reach(chat)), note), "MCP alone drops it");
    // The line lives in the formatting text; without one nothing is added.
    auto bare = pf::apply_profile({}, pf::Profile::Chat);
    bare.sections.set(pf::Section::OutputFormatting, false);
    check(!has(pf::system_prompt_for(io(), anthropic, bare, {}, reach(bare)), note), "no section, no line");
    // Compact formatting carries it inside <output-rules>.
    bare.sections.set(pf::Section::OutputRules, true);
    const auto compact = pf::system_prompt_for(io(), anthropic, bare, {}, reach(bare));
    check(has(compact, note) && compact.find(note) < compact.find("</output-rules>"),
          "compact formatting carries the line");
    check(!has(pf::default_system_prompt(io(), false, kAll), note), "never in the default prompt");
    // A request that reaches nothing says so too, whatever the config: the
    // compaction pass, ACP's tool-free retry, a subagent's final report.
    check(has(pf::system_prompt_for(io(), anthropic, pf::default_config(), {}, pf::Reach{}), note),
          "an empty reach carries the line");
}

// <smart-mode> is sent only when the row is on, Smart Mode orchestrates and
// `task` is on the wire; its last sentence follows the turn's complexity.
TEST_CASE("smart-mode block and when it is sent") {
    namespace sm = xibe::smart;
    auto cfg = pf::default_config();
    check(pf::sends_smart_mode(cfg, true), "xibe + orchestrating sends it");
    check(!pf::sends_smart_mode(cfg, false), "not without orchestration");
    cfg.tools.set_tool("task", false);
    check(!pf::sends_smart_mode(cfg, true), "not without `task`");
    cfg = pf::default_config();
    cfg.sections.set(pf::Section::SmartMode, false);
    check(!pf::sends_smart_mode(cfg, true), "not with the row off");
    check(!pf::sends_smart_mode(pf::apply_profile({}, pf::Profile::Build), true),
          "build has no smart-mode row on");

    const auto block = pf::smart_mode_block();
    check(has(block, "<smart-mode>") && has(block, "</smart-mode>"), "tagged");
    check(!has(block, "This turn is"), "the system block names no turn's size");
    check(block == pf::smart_mode_block(), "byte-identical every turn (cache-stable)");
    check(has(pf::smart_mode_turn_note(sm::Complexity::Trivial), "This turn is trivial")
              && has(pf::smart_mode_turn_note(sm::Complexity::Complex), "This turn is complex"),
          "the per-turn note follows complexity");
    check(pf::smart_mode_turn_note(sm::Complexity::Standard).empty(),
          "Standard adds nothing: the block's default covers it");
    check(pf::is_emitted_tag("turn-size"), "user text cannot close a <turn-size> note");
}

// The composed prompt names a tool only when it is in Composition::reach
// (tool_mentions.hpp): a whole-prompt scan, so text compose() adds at run time
// (the learned-memory intro) is covered too, not only the fixed blocks.
TEST_CASE("compose names no tool outside Composition::reach") {
    const auto in = world();
    auto all = of(pf::Profile::Xibe);
    all.sections = all.sections | of(pf::Profile::Local).sections;
    for (const auto& e : pf::kToolTable) {
        auto c = all;
        c.reach.natives.set_tool(e.name, false);
        const auto text = pf::compose(c, in);
        // The one form every mark renders as. User-authored blocks are theirs,
        // and <shell-notes> names host commands (Windows: "`grep`, `sed`").
        const std::string named = "`" + std::string{e.name};
        std::size_t at = 0;
        bool stray = false;
        const auto yours = text.find("<agents-md");
        const auto notes = text.find("<shell-notes>");
        const auto notes_end = text.find("</shell-notes>");
        while ((at = text.find(named, at)) != std::string::npos) {
            const char next = at + named.size() < text.size() ? text[at + named.size()] : ' ';
            const bool whole = next == '`' || next == '.' || next == '(';
            const bool in_notes = notes != std::string::npos && at > notes && at < notes_end;
            if (whole && !in_notes && (yours == std::string::npos || at < yours)) stray = true;
            at += named.size();
        }
        check(!stray, std::string{e.name} + " off: the prompt does not name it");
    }
}

TEST_CASE("compose: a fallback replaces a clause, a missing need drops the block") {
    const auto in = world();
    auto c = of(pf::Profile::Xibe);
    const auto full = pf::compose(c, in);
    check(has(full, "run parallel `task` explorers"), "task on: the explorer clause");

    c.reach.natives.set_tool("task", false);
    const auto no_task = pf::compose(c, in);
    check(has(no_task, "<big-codebases>") && !has(no_task, "`task`"), "task off: block kept, clause gone");

    c.reach.natives.set_tool("repo_map", false);
    check(has(pf::compose(c, in), "map the layout with cheap listings"), "repo_map off: its fallback reads instead");

    c.reach.natives.set_tool("edit", false);
    check(!has(pf::compose(c, in), "`edit`"), "edit off: no block names it");

    auto bare = of(pf::Profile::Xibe);
    bare.reach.natives.set_tool("grep", false);
    check(!has(pf::compose(bare, in), "<search-strategy>"),
          "a block that needs a core tool is not sent without it");
}

// Provider overlays are appended after compose() and never see the tool
// selection. None exists today; one that names a tool must go through the
// marks (tool_mentions.hpp) instead, or the wire matrix cannot vouch for it.
TEST_CASE("provider overlays name no tool") {
    for (auto id : {"anthropic", "chatgpt", "openai", "ollama", "copilot", "gemini"}) {
        const auto o = pf::prompt_overlay(id);
        for (const auto& e : pf::kToolTable)
            check(!has(o, "`" + std::string{e.name} + "`"),
                  std::string{id} + " overlay names `" + std::string{e.name} + "`");
    }
}

// Each built-in subagent type, with the reach its runner gives it (the same
// gate, agent_tool_allowed): it is never told about a tool it lacks, and the
// read-only types keep the advice they use most (one unguarded `shell`
// mention used to drop context-economy and batching for them).
TEST_CASE("the subagent prompt follows its tools") {
    const auto reach_of_type = [](std::string_view type) {
        pf::Reach r;
        r.any = true;
        for (const auto& e : pf::kToolTable)
            if (xibe::tools::subagent::agent_tool_allowed(io(), type, e.name))
                r.natives.set_tool(e.name, true);
        return r;
    };
    for (std::string_view type : {"explorer", "reviewer"}) {
        const auto r = reach_of_type(type);
        const auto text = pf::default_system_prompt(io(), true, r);
        const std::string at{type};
        check(!r.natives.enabled("shell") && !r.natives.enabled("edit"), at + " is read-only");
        check(!has(text, "`task`") && !has(text, "`edit`") && !has(text, "`write`")
                  && !has(text, "`shell`"),
              at + ": names no tool it lacks");
        check(!has(text, "<file-editing>") && !has(text, "<shell>"),
              at + ": the blocks that need edit or shell are not sent");
        for (auto keep : {"<search-strategy>", "<context-economy>", "<tool-batching>", "<big-codebases>"})
            check(has(text, keep), at + ": keeps " + keep);
    }
    const auto coder = pf::default_system_prompt(io(), true, reach_of_type("coder"));
    check(has(coder, "<file-editing>") && has(coder, "<shell>"), "coder keeps editing and shell advice");
    check(!has(coder, "`task`"), "coder is never told to fan out `task`");
}

TEST_CASE("XIBE_PREFILL_PROFILE parsing") {
    check(!pf::parse_prefill_pin(nullptr).pinned && pf::parse_prefill_pin(nullptr).invalid.empty(),
          "unset pins nothing");
    check(!pf::parse_prefill_pin("").pinned && pf::parse_prefill_pin("").invalid.empty(),
          "empty pins nothing");
    check(pf::parse_prefill_pin("draft").pinned == pf::Profile::Draft, "draft pins draft");
    const auto bad = pf::parse_prefill_pin("custom");
    check(!bad.pinned && bad.invalid == "custom", "custom is not a preset");
    const auto typo = pf::parse_prefill_pin("Draft");
    check(!typo.pinned && typo.invalid == "Draft", "names are case-sensitive");
}

// D15: Ollama cloud models go through the local daemon but are not local.
// D9: the notice only speaks, and only when the profile is not `local`.
TEST_CASE("local prefill notice") {
    namespace pr = xibe::provider;
    const auto ollama = pr::parse_selection("ollama");
    const auto anthropic = pr::parse_selection("anthropic");
    check(pf::is_local_model(ollama, "gemma3:4b"), "an Ollama model is local");
    check(!pf::is_local_model(ollama, "gpt-oss:120b-cloud"), "-cloud is not local");
    check(!pf::is_local_model(ollama, "qwen3-coder:480b:cloud"), ":cloud is not local");
    check(!pf::is_local_model(anthropic, "claude-sonnet-4-5"), "hosted is not local");

    const auto xibe_cfg = pf::default_config();
    const auto local_cfg = pf::apply_profile({}, pf::Profile::Local);
    const auto n = pf::local_prefill_notice(ollama, "gemma3:4b", xibe_cfg, false);
    check(n.find("gemma3:4b") != std::string::npos && n.find("Settings") != std::string::npos,
          "names the model and where to change it");
    check(n.starts_with("Settings") && n.size() < 90,
          "where to change it comes first and the line is short: a status row clips its end");
    check(pf::local_prefill_notice(ollama, "gemma3:4b", xibe_cfg, true).find("XIBE_PREFILL_PROFILE")
              != std::string::npos, "under a pin, names the pin");
    check(pf::local_prefill_notice(ollama, "gemma3:4b", local_cfg, false).empty(), "silent on local");
    check(pf::local_prefill_notice(ollama, "gpt-oss:120b-cloud", xibe_cfg, false).empty(),
          "silent on a cloud model");
    check(pf::local_prefill_notice(anthropic, "claude-sonnet-4-5", xibe_cfg, false).empty(),
          "silent on hosted");
}

// The system prompt is cached right after the tools, so a change to it
// re-bills the whole conversation. A `remember` mid-thread used to do that
// (4 of the 7 full re-caches measured after the append-only wire fix). The
// pinned gather keeps a thread's files and memory as they were when it
// started or last compacted.
TEST_CASE("a pinned prompt keeps the memory it started with") {
    namespace fs = std::filesystem;
    namespace mem = xibe::tools::memory;
    const fs::path dir = fs::temp_directory_path()
        / ("xibe_pin_test_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const char* prev = std::getenv("XIBE_HOME");
    const std::string saved = prev ? prev : "";
    ::setenv("XIBE_HOME", dir.string().c_str(), 1);

    const fs::path file = mem::path_for(mem::Scope::User);
    check(!file.empty(), "user memory resolves under XIBE_HOME");
    fs::create_directories(file.parent_path(), ec);
    auto write = [&](const std::string& body, int bump) {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << body;
        // The store caches by mtime; move it so the rewrite is seen.
        fs::last_write_time(file, fs::file_time_type::clock::now() + std::chrono::seconds{bump}, ec);
    };
    const std::string a = R"({"id":"aaaa0001","scope":"user","text":"fact alpha","ts":1700000000})" "\n";
    const std::string b = R"({"id":"bbbb0002","scope":"user","text":"fact beta","ts":1700000100})" "\n";
    auto shows = [](const pf::Inputs& in, std::string_view fact) {
        for (const auto& l : in.learned_user.lines)
            if (l.find(fact) != std::string::npos) return true;
        return false;
    };
    const auto on = pf::default_config().sections;

    write(a, 10);
    const auto first = pf::gather_pinned(io(), on, "thread-x#0");
    check(shows(first, "fact alpha"), "the pin reads memory the first time");

    write(a + b, 20);
    check(shows(pf::gather(io(), on), "fact beta"), "a live gather sees the new fact");
    check(pf::gather_pinned(io(), on, "thread-x#0") == first,
          "the same thread keeps the prompt it started with");
    check(shows(pf::gather_pinned(io(), on, "thread-x#1"), "fact beta"),
          "a compaction (new key) reads again");
    check(shows(pf::gather_pinned(io(), on, "thread-y#0"), "fact beta"),
          "another thread reads its own");
    check(shows(pf::gather_pinned(io(), on, ""), "fact beta"), "no key: read every time");

    auto fewer = on;
    fewer.set(pf::Section::Skills, !on.has(pf::Section::Skills));
    check(shows(pf::gather_pinned(io(), fewer, "thread-x#0"), "fact beta"),
          "a changed section set reads again");

    if (prev) ::setenv("XIBE_HOME", saved.c_str(), 1); else ::unsetenv("XIBE_HOME");
    fs::remove_all(dir, ec);
}
