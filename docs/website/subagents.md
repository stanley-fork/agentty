---
title: Subagents
description: Delegate a self-contained task to an autonomous subagent with its own context window — it works in isolation and returns one tight report, so the main thread never fills up with exploration.
nav_section: Tools
nav_order: 50
slug: subagents
---

A **subagent** is a fresh agent that does one self-contained task on its own and sends back a short report. Use one for a big investigation, like "map how auth works across these 12 files". The subagent has its **own context window** and its own tools, so its reading and tool output never fill up your main conversation. Only the report comes back.

Subagents run through the built-in **`task` tool**. The model starts one by itself when a job is worth splitting off, and you can also ask for one ("spawn an explorer to map the render pipeline").

## Built-in agent types

Each type is a role with a tailored system prompt and a tool allowlist. `general` is the default.

| Type | Role | Access |
|------|------|--------|
| **`explorer`** | Map and explain a codebase region — trace call sites, cite exact file:line | read-only |
| **`reviewer`** | Critically review code/changes — bugs, edge cases, races, security; prioritised findings | read-only |
| **`tester`** | Reproduce, run, and diagnose — build/run tests, report root cause with the failing assertion | read + run (no prod edits) |
| **`coder`** | Implement a change end-to-end, verify it builds | read + write |
| **`general`** | Complete any delegated task with whatever tools fit (default) | full toolset |

Read-only types (`explorer`, `reviewer`) are physically prevented from writing files, running commands, or reaching the network — the sandbox rejects any tool with a write/exec/net effect, so a review can't accidentally mutate your tree.

:::tip
Fan out. Because each subagent is isolated, the model can launch several in parallel — three explorers over three subsystems — and merge their reports, without any of them polluting each other's or the parent's context.
:::

## Custom agent types

Drop a Markdown file in `.xibe/agents/` (project) or `~/.xibe/agents/` (all projects). The **body is the role's system prompt**; optional frontmatter configures its sandbox:

```markdown
---
description: Reviews SQL migrations for safety.   # shown in the catalog
tools: read grep glob list_dir                    # optional allowlist (space-separated)
read-only: true                                   # optional effect gate
model: claude-sonnet-4-5                          # optional; or `inherit`
effort: low                                       # optional reasoning effort
---
Your role: MIGRATION REVIEWER. Check every migration for destructive
operations, missing transactions, and non-idempotent DDL. Report each
issue with the file and line and a safer rewrite.
```

| Field | Meaning |
|-------|---------|
| `description` | one-line summary for the subagents catalog and the `task` tool's type list |
| `tools` | space-separated allowlist — the agent may use only these tools (omit for all) |
| `read-only` | `true` blocks every write/exec/net tool, exactly like `explorer`/`reviewer` |
| `model` | the model this agent runs on (an exact id from your provider), or `inherit` for your current model. Same key as Claude Code's agent files |
| `effort` | `off`, `low`, `medium`, `high`, `xhigh` or `max`; omitted means as hard as your turn (at most `low` for a read-only agent on the explorer role) |
| *(body)* | the role prompt the subagent runs under |

The file name (without `.md`) is the type name you pass as `agent_type`. Search roots, project first: `.xibe/agents`, `.agents/agents`, `.claude/agents`, then the same three under your home directory. **Built-ins always win** — a `general.md` can't silently replace the built-in `general`. Files are picked up live (no restart); up to 32 custom agents, 32 KiB each.

:::note
A persona defined in a **project** `.xibe/agents/` can ride in on a cloned repo, and its role prompt steers a subagent that wields real (sandboxed) tools. That's a lower risk than a plugin — an agent names no command, its tools stay gated, and it runs only when invoked — so it isn't blocked, just **surfaced**: the task card tags a project-defined agent as `project agent` so an injected persona is never invisible. Built-in and your own `~/.xibe` agents show no tag. See [Plugin Trust](/docs/plugin-trust#a-related-case-project-defined-agents).
:::

A project agent's `model` and `effort` apply only once you have approved that file, so a cloned repo can't pick an expensive model for you.

## Managing subagents in the app

[[Ctrl+K]] → **Subagents** lists every agent type with the model it runs on. **Enter** on a row opens the model picker and the model you pick is used for that type from then on; **d** puts the row back on the automatic choice. The first row, **every subagent**, sets a default for all types without their own. Choices are saved in `settings.json`:

```json
"subagents": {
  "*":        { "model": "claude-sonnet-5-5" },
  "explorer": { "model": "claude-haiku-5-5", "effort": "low" },
  "reviewer": { "model": "claude-opus-5-5" }
}
```

## How a subagent runs

- **Isolated & autonomous.** It never sees the parent conversation and can't ask it questions — it works from the task prompt alone, makes a reasonable assumption on ambiguity (and notes it), then stops and writes a tight, evidence-cited report. The report is the *only* thing the parent receives.
- **Reports start with the outcome.** Every report opens with `outcome: complete` or `outcome: partial (turn limit | time limit | …)`, a `session_id`, and the model it ran on.
- **Resumable.** Passing that `session_id` back to `task` continues the same subagent with everything it already read and did, so a partial run is finished with a short "what remains" message instead of starting over. Sessions last for the xibe process; a follow-up keeps the model the session started with.
- **Bounded, per role.** A turn budget sized to the work: **64 turns** for read-only roles (explorer, reviewer), **80** for write roles (coder, tester, general), and 30 minutes of wall-clock time. These are ceilings, not quotas — an agent that finishes in five turns costs five. Tool results are kept at the same size the main conversation gets; cost is held down by the prompt cache, not by hiding output from the agent.
- **Thinks like your turn.** A subagent without a configured effort reasons as hard as the turn that started it. Explorers (and your own read-only agents) stop at `low`: they search and read, and deep thinking on every step mostly makes a fan-out slow. Set `effort` to change it.
- **Prompt-cached.** The heavy shared prefix (system prompt + tool schemas + accumulated results) is cached across the subagent's turns, so a long investigation doesn't re-pay for its prefix every turn.
- **Gated twice.** A role only sees the tools it's allowed, and a call to any other tool is refused when it arrives, so a read-only role can't write even if the model names a tool it wasn't offered.
- **Same prompt rules as the main turn.** On a model you run yourself (a local or LAN server), a subagent gets the short local-model prompt the main turn uses, with its "do the work with tools, don't refuse a big task" rules. See [Providers › The prompt local models get](/docs/providers#the-prompt-local-models-get).
- **Rate limits.** A short rate limit is retried up to 3 times, waiting what the provider asks for (at most 30 s). If the provider says to wait more than 15 minutes, that's a quota, and the subagent stops and reports it instead of waiting.
- **You can see it work.** Its card shows a line for each call, the last three lines of what it is thinking (marked **✦**, dimmed) and writing, and a progress row: how much of the turn budget is used, the time so far, the turn and the tool count. The thinking shows from the first second, before any call, so a model that reasons for a minute first doesn't look stuck. The clock keeps moving while it waits on its model or a long command. With **Thinking** set to hidden in [Appearance](/docs/interface#appearance), the card shows only what it writes.

`xibe run` is this same loop with your prompt as the task, so everything here applies to it too. See [xibe run](/docs/cli#xibe-run).

## Background subagents

A subagent doesn't have to hold up the conversation. Ask for work "in the background" and the agent starts it with `task(background: true)`: the call returns at once (its card is marked `↗ Started in the background as sa-…`), the agent keeps talking with you, and the report arrives in the thread as a card marked **↙ BACKGROUND Agent finished** when the subagent finishes. The agent then reads it and carries on, the same way it reacts to a finished background command. [Background work](/docs/background) has the whole picture for both kinds; this section is what is particular to subagents.

:::clip background-subagent

- **Go inside one.** A subagent is xibe running inside xibe. [[Ctrl+D]] lists every subagent this session started, as a tree (a subagent's own subagents sit under it), grouped by whether the turn is waiting on it, it runs in the background, or it has finished, with what the selected one is doing right now. [[Enter]] takes you inside it: its conversation opens in a window over the transcript, with the same cards as the main thread (its task, its replies, its tool calls). The main conversation carries on underneath and your terminal's scrollback stays its own. The window covers the composer too, its title shows where you are, and [[↑]]/[[↓]] scroll it. Start typing and the composer comes back to talk to it: it reads your message before its next step, even if it was about to finish. [[Esc]] goes back to the list you came from, on that agent's row, and leaves it running. From a command's output it does the same.
- **Carry one on.** Inside a subagent that has finished, write to it: it picks up where it left off, in the background, and its new report arrives in the thread like any other.
- **Move one to the background.** A subagent that is holding up the turn can be sent to the background with [[b]] on its row in [[Ctrl+D]], with [[Ctrl+B]] from inside it, or with [[Ctrl+B]] on the main screen (which moves everything the turn is waiting on, a long shell command included, see [Move running work to the background](/docs/keybindings#move-running-work-to-the-background)). The turn carries on, and the report arrives later like any other.
- **Stop one.** [[x]] twice in [[Ctrl+D]] stops the selected agent. What it found so far still arrives as its report.
- **The agent can steer them too.** `task(session_id, prompt)` on a running subagent sends it a message instead of starting a new one, and `task(session_id, stop: true)` stops it.
- **Up to four at once.** A fifth background start is refused with the ids of the running ones. A subagent can't start background subagents of its own.
- The composer shows **↗ explorer 1m 12s ^D** (or **↗ 3 agents 4m 05s ^D**) while any subagent is working, with **◆** in place of **↗** while the only one is a subagent the turn is waiting on; the clock keeps ticking through a long build or a slow model, so a quiet agent never looks frozen. It turns amber while one has a message it hasn't read yet. A report for another thread waits there and arrives when you open it.
- Inside a working agent, its reply types out as it streams, a request still waiting on the model shows as thinking, a running tool's card has its clock going, and the status bar shows that agent's context, cache and speed, not the main turn's.
- On the main thread, [[Esc]] cancels the turn, not the background agents. A subagent the turn was *waiting* on is stopped, as before.

Background runs need somewhere for the report to go, so they are a TUI feature. In `xibe run` and over ACP a `background` call runs to the end first, as an ordinary subagent.

## Background commands

A command runs in the background when the agent starts it that way (`process_start`: a dev server, a watcher), when a `shell` call outlives its `timeout`, or when you press [[Ctrl+B]] on one that is holding up the turn. All three are the same thing afterwards, and its card says which it was (`↗ Not done after 2m · in the background as proc-2`). The composer always names what is running (`↗ npm run dev 12m · cargo watch 3m +1 ^D`), and [[Ctrl+D]] lists it with the subagents, each row starting with `$`. [Background work](/docs/background) has the whole picture; the details:

:::clip background-panel

- **Watch them.** Each row shows how long the command has been running and the last line it printed. The selected one shows its newest output as it is written; [[Enter]] opens all of it in the output viewer, live, with scroll and search ([[Ctrl+O]] lists it too). A log longer than 256 KB says how much came before and names the file (up to 64 MiB). Looking doesn't take anything from the agent: it still reads the same output with `process_poll`.
- **Stop one.** [[x]] twice stops it. The agent is told that you stopped it, and no turn starts for it.
- **When it ends** it gets a card in the thread like any other command, with a **↙ BACKGROUND** strip on top that says what happened, the same `proc-2`, and when it arrived: `✓` or `✗`, how long it took, its exit code and the end of its output ([[Ctrl+O]] shows the rest). Its row in [[Ctrl+D]] moves to Finished, with the exit code and its last line, and the agent gets the code and the last 20 lines. If the agent is working, that rides its next step and a toast tells you at once; if it's idle, the **Background commands** setting decides (start a turn, only post it, or say nothing). A command started in another thread reports there, when you open that thread.
- **Limits.** At most 32 sessions at a time; the last 16 finished ones stay in the list. Commands end when xibe does, so quitting with one running asks first.

## Which model a subagent runs on

The first of these that applies wins (the same order Claude Code and Zed use):

1. a `model` the `task` call names, when you asked for one in the conversation ("review this with opus");
2. the agent file's `model:` (`inherit` = your current model);
3. Settings → Subagents for that agent type;
4. Settings → Subagents → **every subagent**;
5. the automatic choice: read-only roles (`explorer`, `reviewer`) run **one tier below** your model, write roles keep your model. With [Smart Mode](/docs/smart-mode) subagent routing on, each role uses your pinned role slots instead (explorer → Utility, reviewer → Strategic, coder/tester/general → Implementation).

A model you named (in the call, the agent file or Settings) that isn't available on your provider is an error that names the ones that are; xibe never quietly swaps it. Only the automatic choice falls back: if your provider doesn't serve the cheaper model it picked, the subagent finishes on your model and its log says so.

## Related

- [Smart Mode](/docs/smart-mode) — role-based routing that decides which model each subagent runs on.
- [Tools](/docs/tools) — the tools a subagent can be allowed.
- [Sandboxing & permissions](/docs/sandboxing) — how read-only enforcement and tool gating work.
