---
title: Environment variables
description: Every environment variable xibe reads — what it does, what it defaults to, and when you'd actually reach for it.
nav_section: Advanced
nav_order: 56
slug: environment
---

This page lists every environment variable xibe reads. Most people never
set any of them: xibe runs fine with none.

Use them for one-off overrides, debugging and scripted runs. For lasting
preferences, use [settings](/docs/configuration) ([[Ctrl+S]]) instead.

## Commonly used

| Variable | What it does |
|----------|--------------|
| `XIBE_HOME` | Moves all xibe state. Default `~/.xibe`. |
| `XIBE_LOG` | Sets how much goes to the log, e.g. `debug` or `warn,wire=trace`. |
| `ANTHROPIC_API_KEY`, `OPENAI_API_KEY`, ... | Provider API keys. See [Providers & models](#providers-models). |
| `XIBE_OLLAMA_HOST` | Where your Ollama server is. Default `http://localhost:11434`. |
| `XIBE_POOL_IDLE_TTL` | Lower it if answers fail with `h2 socket hangup`. |
| `XIBE_CODEX_CLIENT_VERSION` | Set a newer version if the ChatGPT model list is empty. |

The full list follows, grouped by what each variable affects.

:::tip Debugging something right now?
Start with [`XIBE_LOG`](#diagnostics). In a non-release build everything is
already logged to `~/.xibe/logs/xibe.log` with no variable set at all.
:::

## Diagnostics

One log, one switch. See **[Logging & diagnostics](/docs/logging)** for the
channel list and line format.

| Variable | Effect |
|----------|--------|
| `XIBE_LOG` | The diagnostic filter. `trace` · `debug` · `info` · `warn` · `error` · `off`, plus `channel=level` overrides (`warn,wire=trace`) and `rotate=off` to keep the whole log in one file. **Release builds default to `warn`** (~2 lines per healthy session) so `xibe diagnostics` works with no setup; non-release builds default to everything. |
| `XIBE_LOG_BODIES` | Include payloads (wire bodies, tool args) in the log. Off by default — these carry user data. |
| `XIBE_TRACE_TOOLS` | Older spelling of `--events jsonl`; `=1` selects the same stream. Prefer the flag — it shows up in `--help`. |
| `XIBE_RAG_TRACE` | Fold rag-cpp's per-stage trace into the retrieval `mode` string shown on the tool card. On by default; `=0` disables. |
| `XIBE_NO_STDERR_REDIRECT` | Keep subsystem stderr (MCP servers, sandbox) on the terminal instead of capturing it. Debug-only — it will scribble over the TUI. |
| `XIBE_SANDBOX` | `auto`, `on` or `off`: the same as `--sandbox`, which wins when both are given. |
| `XIBE_HOST_DISPOSABLE` | `1`: treat this machine as a throwaway box (a VM xibe can't recognise), so `--sandbox auto` turns the sandbox off. `0`: never, even in a container. See **[Sandboxing](/docs/sandboxing#containers-ci-boxes-and-benchmarks)**. |
| `XIBE_STARTUP_TRACE` | A file path. Each startup stage appends `+12.3 ms  name` to it, timed from launch, so you can see where launch time goes. Unset: no cost. |
| `MIMALLOC_PURGE_DELAY` | mimalloc's own knob. xibe sets it to `0` (give freed memory back to the OS at once) unless you set it. |

## Providers & models

| Variable | Effect |
|----------|--------|
| `ANTHROPIC_API_KEY` · `OPENAI_API_KEY` · `GROQ_API_KEY` · `OPENROUTER_API_KEY` · `TOGETHER_API_KEY` · `CEREBRAS_API_KEY` · `DEEPSEEK_API_KEY` · `XAI_API_KEY` · `MISTRAL_API_KEY` · `GEMINI_API_KEY` / `GOOGLE_API_KEY` · `FIREWORKS_API_KEY` · `OPENCODE_API_KEY` | Per-provider API keys. Each provider also falls back to `OPENAI_API_KEY` where its wire is OpenAI-compatible. Keys saved via `xibe login` take precedence. |
| `CLAUDE_CODE_OAUTH_TOKEN` | Use an existing Claude Code OAuth token instead of signing in. |
| `XIBE_API_HOST` / `XIBE_OAUTH_HOST` | Point the Anthropic wire at a different API / OAuth host (gateways, enterprise proxies). |
| `XIBE_OLLAMA_HOST` | Ollama base URL. Default `http://localhost:11434`. |
| `XIBE_OLLAMA_NUM_CTX` · `XIBE_OLLAMA_NUM_PREDICT` · `XIBE_OLLAMA_TEMPERATURE` | Override Ollama's context window, output cap, and sampling temperature. Otherwise xibe picks per model. |
| `XIBE_MAX_OUTPUT_TOKENS` | Cap `max_tokens` on every request (mirrors Claude Code's knob). Useful against a provider that rejects large output budgets. |
| `XIBE_MAX_SKILLS` | Override the tier-1 skill catalog cap (default 64, clamped to 8–4096). Beats `Settings → Skills`, where `0` means unlimited. Lower it for small-context models, raise it for large skill libraries. |
| `XIBE_FORCE_EFFORT` | Force a reasoning-effort tier for every turn, overriding what the model's capabilities imply. For A/B-ing effort, not everyday use. |
| `XIBE_CHATGPT_DEVICE_AUTH` | Use the device-code flow for ChatGPT sign-in instead of the loopback browser flow — for headless or remote machines. |
| `XIBE_CODEX_CLIENT_VERSION` | The Codex CLI version xibe reports to ChatGPT, as `x.y.z`. The server sends fewer models (or none) to versions it thinks are old. If the ChatGPT picker is empty, set a newer version. Other formats are ignored. |
| `XIBE_NO_PREWARM` | Skip the TLS/connection prewarm at startup. |
| `XIBE_POOL_IDLE_TTL` | How many seconds an idle HTTP/2 connection may be reused. Default 90, or 450 behind a SOCKS proxy; `0` turns pooling off. **If answers fail with `h2 socket hangup (server accepted request; not replayed automatically)`, lower it.** That error means a proxy, VPN or CDN closed the connection first. Set this below your network's idle timeout and xibe re-dials quietly instead. `grep http.stream_hangup` in the log shows the idle age of each hangup. |
| `XIBE_FORCE_REMOTE` | No effect since 0.9.42: there is no separate remote cadence any more. Still accepted. |

## Smart Mode

Off by default and a byte-for-byte no-op when off — see
**[Smart Mode](/docs/smart-mode)**.

| Variable | Effect |
|----------|--------|
| `XIBE_SMART_MODE` | Session pin for the master switch: `1` on, `0` off, for this process only. Never persisted (safe for CI). |
| `XIBE_SMART_NO_INTERNAL` | Keep engine-internal calls (compaction summary, thread title) on the main model instead of the Utility slot. |
| `XIBE_SMART_NO_SUBAGENTS` · `XIBE_SMART_NO_ORCHESTRATE` | Disable subagent delegation / orchestration independently. For bisecting a routing problem. |
| `XIBE_SMART_COMPLEX_THRESHOLD` · `XIBE_SMART_DEEP_MARGIN` · `XIBE_SMART_BIAS_CLAMP` | Router tuning: complexity cut-off, deep-work margin, and the clamp on learned bias. Defaults are measured; change them only with a benchmark. |
| `XIBE_SMART_ROUTE_MAIN` | On by default. `0` stops routing the main turn by complexity: every turn runs on the Strategic model and only its *effort* changes. |
| `XIBE_SMART_MAIN_FLOOR` | The cheapest role the main turn may be routed to: `utility` (default — the full ladder), `implementation` (never cheaper than the mid model), or `strategic` (never route down; equivalent to `XIBE_SMART_ROUTE_MAIN=0`). Raise it if simple turns are being answered too thinly. |

## Context window

xibe finds a model's context window in three places, most specific first:
**your override**, what the provider **advertised**, and what the **model id**
implies. If none of them knows, it uses 200k.

Most setups need nothing here, because the `/v1/models` listing is read for `model_info.max_input_tokens` (LiteLLM),
`context_length` and `top_provider.context_length` (OpenRouter),
`max_model_len` (vLLM), and `n_ctx` (llama.cpp). Where a row advertises both
a catalog window and the serving endpoint's, the **serving** one wins, since it
is the one that rejects an over-long prompt.

Some gateways report no window at all (OpenAI's own `/v1/models` has only
`{id, object, created, owned_by}`). Then the picker shows `auto` and the turn
uses the default. For that case:

> | Variable | Effect |
> |---|---|
> | `XIBE_MAX_CONTEXT_TOKENS` | The window to assume when nothing else knows one. Spelled to mirror Claude Code's `CLAUDE_CODE_MAX_CONTEXT_TOKENS`, so it is guessable if you have hit this before. |

It is checked **last**, after the catalog, the probe and the model id. It is
global, so it only applies when nothing better is known. In practice you need
it only for a private gateway serving a model id no catalog lists.

## Retrieval (RAG)

Full detail in **[Retrieval](/docs/retrieval)**. Nothing here is needed: with
Ollama running and `qwen3-embedding:0.6b` or `nomic-embed-text` pulled, search
by meaning turns on by itself. `xibe diagnostics` shows what is in use.

| Variable | Effect |
|----------|--------|
| `XIBE_DOCS_DIR` | Folder `search_docs` indexes. Default `./docs`, then `./.xibe/knowledge`. Skills and memory are searched either way. |
| `XIBE_EMBED_BACKEND` | `auto` (default: a local Ollama if found), `ollama`, `openai` (any OpenAI-compatible endpoint), `llamacpp`, `gguf`, `onnx`, or `off` (keyword only). |
| `XIBE_EMBED_MODEL` | Embedding model. On `auto`, xibe uses `qwen3-embedding:0.6b` when it's pulled, else `nomic-embed-text`. |
| `XIBE_EMBED_ENDPOINT` · `XIBE_EMBED_PATH` · `XIBE_EMBED_API_KEY` | Where a non-Ollama embedder lives (`https://host:port`), its request path, and its key. |
| `XIBE_EMBED_MODEL_PATH` · `XIBE_EMBED_TOKENIZER` | Model file (and ONNX tokenizer) for the in-process backends. |
| `XIBE_EMBED_PREFIX` | `0` stops xibe adding the query/document prefixes some models were trained with (nomic, e5, mxbai, arctic). |
| `XIBE_RAG_PERSIST` | Keep indexes on disk so restarts are warm and edits update in place. On by default; `=0` disables. |
| `XIBE_RAG_LEARN` | Nudge ranking toward passages you go on to open. Off by default. |
| `XIBE_RAG_PROACTIVE` · `XIBE_RAG_PROACTIVE_MIN` · `XIBE_RAG_PROACTIVE_SUPPORT` · `XIBE_RAG_PROACTIVE_TERMS` · `XIBE_RAG_PROACTIVE_BYTES` | Pre-turn auto-retrieval and its thresholds. Off by default; persist it in `/settings` → *Proactive retrieval (RAG)*. |
| `XIBE_RAG_EXPAND` · `XIBE_RAG_HYDE` · `XIBE_RAG_GEN_MODEL` | LLM-assisted recall (multi-query, HyDE) via a small local model. Opt-in. |
| `XIBE_RAG_PRF` · `XIBE_RAG_GRAPH` · `XIBE_RAG_CORRECT` | Pseudo-relevance feedback, GraphRAG, corrective retry. Opt-in. |
| `XIBE_RAG_BM25_WEIGHT` · `XIBE_RAG_DENSE_WEIGHT` · `XIBE_RAG_FUSION` · `XIBE_RAG_ADAPTIVE` | Hybrid weighting and fusion: `convex` (default, adapts per query) or `rrf` (uses the two weights). |
| `XIBE_RAG_MMR` · `XIBE_RAG_MMR_LAMBDA` · `XIBE_RAG_DEDUP` · `XIBE_RAG_DEDUP_THRESHOLD` | Diversity and near-duplicate suppression in results. Both on by default. |
| `XIBE_RAG_CODE_RERANK` · `XIBE_RAG_SPLIT_IDENT` | `search_code`'s code-aware rerank and identifier splitting. On by default; `=0` turns one off (for A/B tests). |
| `XIBE_RAG_AUTOCUT` · `XIBE_RAG_AUTOCUT_SENSITIVITY` · `XIBE_RAG_RELEVANCE_FLOOR` | Drop weak tail results automatically. On by default. |
| `XIBE_RAG_CONTEXTUAL` · `XIBE_RAG_EXTRACTIVE` · `XIBE_RAG_STITCH` · `XIBE_RAG_CORRECT` · `XIBE_RAG_PRF` · `XIBE_RAG_GRAPH` | Individual retrieval stages (contextual headers, extractive compression, chunk stitching, correction, pseudo-relevance feedback, graph expansion). |
| `XIBE_RAG_MEMORY` · `XIBE_RAG_SKILLS` · `XIBE_RAG_MCP` | Include learned memory / skills / MCP resources in the index. |
| `XIBE_RAG_OUTPUT_BYTES` · `XIBE_RAG_BUDGET_GAMMA` · `XIBE_RAG_CONF_BUDGET_FLOOR` | Output size budget and how it scales with confidence. |
| `XIBE_RAG_MEASURE` | Emit retrieval quality metrics — for benchmarking. |

## Tools, MCP & ACP

| Variable | Effect |
|----------|--------|
| `XIBE_MCP_CONFIG` | Path to the MCP server config. Otherwise `~/.xibe` then `./.xibe`. |
| `XIBE_MCP_ALLOW_PROJECT` | Allow a project-local `.xibe/mcp.json` to add servers. Off by default — a repo you clone should not silently gain tool servers. |
| `XIBE_MCP_TIMEOUT_MS` · `XIBE_MCP_CONNECT_TIMEOUT_MS` | Per-call and initial-connect timeouts for MCP servers. |
| `XIBE_MCP_TOOL_BUDGET` | Most tools (built-in plus plugin) one request loads. Past it, plugin tools load on demand through `tool_search`; none are hidden. Default is the provider's limit: 128 on OpenAI-style providers, none on Anthropic. `0` removes the cap; bad values keep the default. |
| `XIBE_TOOL_PROFILE` | `lean`, `full` or `auto`: which built-in tools ride every request, for this run only. Overrides Settings → Tool profile. See [Tool profiles](/docs/tools#tool-profiles-what-rides-every-request). |
| `XIBE_PREFILL_PROFILE` | `none`, `chat`, `draft`, `refine`, `build`, `local` or `xibe`: what each TUI turn sends before your prompt, for this run only. Never saved; Settings → Prefill is locked while it is set. Any other value pins nothing: the saved profile applies, and the Prefill pane names the bad value. |
| `XIBE_MCP_CLIENT_ID` | OAuth client id for MCP servers that require one. |
| `XIBE_SUBAGENT_MAX_SECONDS` | Time limit in seconds for one `task` subagent run. Default 900 (15 min); values outside 1–86399 keep the default. It catches a backend that keeps a stream open without finishing. When time runs out, the subagent reports what it has, marked incomplete. For `xibe run`, `--timeout` overrides it. |
| `XIBE_ACP_AGENTS` | Path to the ACP agent config (same precedence chain as MCP). |
| `XIBE_ACP_ALLOW_PROJECT` | Allow a project-local ACP agent config. Off by default, same reasoning as MCP. |
| `XIBE_NO_HOOKS` | Disable all lifecycle hooks for this run. |
| `XIBE_HOOK_EVENT` · `XIBE_HOOK_TOOL` · `XIBE_HOOK_PAYLOAD_FILE` · `XIBE_PROJECT_DIR` · `CLAUDE_PROJECT_DIR` | **Set by xibe for your hook**, not by you: the event name, the tool name, a file holding the JSON payload (also sent on stdin), and the project folder. See **[Hooks](/docs/hooks)**. |

## Security & storage

| Variable | Effect |
|----------|--------|
| `XIBE_HOME` | Root for all xibe state (credentials, threads, settings, logs). Default `~/.xibe`. Point it at a scratch dir to sandbox a session. |
| `XIBE_THREADS_DIR` | Conversation history. Default `<root>/threads`. Kept 0700. |
| `XIBE_CREDENTIALS_DIR` | Sign-ins and API keys. Default `<root>/credentials`. Kept 0700. |
| `XIBE_STATE_DIR` | Approval hashes for project MCP servers, hooks and skills. Default `<root>/state`. |
| `XIBE_CACHE_DIR` | Refetchable data, the model catalog and update stamps. Default `<root>/cache`. Safe to delete. |
| `XIBE_LOGS_DIR` | Diagnostic logs. Default `<root>/logs`. |
| `XIBE_SANDBOX_CACHE_DIR` | Where sandboxed commands keep their own toolchain caches (Go, pip, npm, cargo, Gradle…), one folder per project. Default `$XDG_CACHE_HOME/xibe/sandbox`, else `~/.cache/xibe/sandbox`. `off` turns them off. See **[Sandboxing](/docs/sandboxing#toolchain-caches)**. |
| `XIBE_PROJECT_DIR` | The per-project root. Default `<project>/.xibe`. Each project gets its own subfolder under it. |
| `XIBE_RAG_DIR` | Search indexes. Default `<project root>/cache`. Safe to delete, the next search rebuilds. |
| `XIBE_PROJECT_STATE_DIR` | Search feedback. Default `<project root>/state`. |
| `XIBE_THREADS_KEEP_DAYS` | Delete threads idle this many days, once a day. Unset keeps everything. |
| `XIBE_ENCRYPT_PASSPHRASE` / `XIBE_PASSPHRASE` | Passphrase for the encrypted credential store — for headless machines where no prompt is possible. |
| `XIBE_USE_KEYSTORE` | Use the OS keychain for credentials instead of the file store. |
| `XIBE_KDF` | Key-derivation parameters for the credential store. Change only if you know why. |
| `XIBE_TLS_PINS` | Pin TLS certificates for provider hosts. |
| `XIBE_INSECURE` | **Disable TLS verification.** For debugging a proxy with a self-signed cert. Never leave it set. |
| `XIBE_SOCKS_PROXY` | Route provider traffic through a SOCKS proxy. See **[Proxies](/docs/proxies)**. |
| `SSL_CERT_FILE` · `SSL_CERT_DIR` · `CURL_CA_BUNDLE` | Standard OpenSSL root-store overrides. |
| `XIBE_AIRGAP_SSH` | SSH target for airgap mode. See **[Airgap](/docs/airgap)**. |
| `XIBE_NO_SSH_THROTTLE` | No effect since 0.9.42: SSH no longer changes how xibe renders or animates, so there is nothing to turn off. Still accepted. |
| `XIBE_NO_UPDATE_CHECK` | Disable the background update check (also implied by airgap mode). |

### Keeping config local and bulk elsewhere

`XIBE_HOME` moves everything. The per-directory variables move one thing
each, usually the parts that grow:

```sh
export XIBE_THREADS_DIR=/mnt/data/xibe/threads
export XIBE_LOGS_DIR=/mnt/data/xibe/logs
```

Use `xibe config move threads /mnt/data/xibe/threads` to bring
existing data along; it prints the export line to add.

See [Storage](/docs/storage) for every file and how long it stays.

### Retrieval indexes are per-project

`XIBE_RAG_DIR` works differently. A retrieval index belongs to the source
tree that built it and is useless anywhere else. So indexes live in
`<project>/.xibe`, not under `XIBE_HOME`. Only `XIBE_RAG_DIR` and
`XIBE_PROJECT_DIR` move them.

They are the largest thing xibe writes per project. On the xibe repo
itself they take 31 MB (code) and 7 MB (docs). If your code is on a roomy
disk, there is nothing to do. If not:

```sh
export XIBE_RAG_DIR=/mnt/data/xibe/rag
```

With this set, each project gets its own subfolder (`myrepo-04b42962/`), so
two checkouts never share one file.

The "project" is the nearest parent directory that contains `.git`,
`.xibe`, `.hg` or `.svn`, **not** the directory you started in. So
`cd src/ && xibe` reuses the index at the repo root.

#### Superseded indexes are reclaimed

Each index filename includes a tag for the embedding backend that built it
(`rag_code.e45ba1de.ragdb`). This stops xibe from mixing vectors from
different backends, but each switch adds a new file.

After writing an index, xibe deletes old variants. It keeps the current
one and the most recent previous one, so switching back and forth between two
backends doesn't force a full rebuild. Old untagged indexes are deleted, since
no current build can read them.

Two safety limits: variants less than an hour old are left alone, because
another xibe process may be writing them. And if any file in the folder
can't be checked, nothing is deleted.

Details worth knowing:

- A **relative** value is resolved against the root, not your current
  directory — `XIBE_LOGS_DIR=logs2` always means `~/.xibe/logs2`.
- An **empty** value counts as unset, so an exported-but-blank variable
  relocates nothing.
- If a directory **can't be created** (unmounted drive, a file in the way),
  xibe prints one warning and falls back to the default rather than losing
  the data silently.
- An overridden threads directory is forced to `0700`, because conversation
  history is as sensitive as the credentials it used to sit beside.

Symlinking the subdirectories works too, and predates these variables:
`ln -s /mnt/data/xibe-logs ~/.xibe/logs`.

## Paste

Each overrides one row of Settings → Paste for this run (it wins over
`settings.json`, locks the row in the pane, and is never saved). Full table with
defaults: **[Configuration → Paste](/docs/configuration#paste)**.

| Variable | Effect |
|----------|--------|
| `XIBE_PASTE_FORWARDS` | `0` stops reading the laptop's clipboard through a forwarded agent over ssh. |
| `XIBE_PASTE_DISPLAY` | `0` stops reading this machine's own clipboard. |
| `XIBE_PASTE_TERMINAL` | `auto` · `osc5522` · `osc52` · `off`: how (or whether) to ask the terminal for the clipboard. |
| `XIBE_PASTE_SERVER_CLIPBOARD` | `1`: over ssh, fall back to the server's own clipboard. |
| `XIBE_PASTE_DECODE_TEXT` | `0`: paste `richpaste:1:` lines as text instead of the image or file they carry. |
| `XIBE_PASTE_MAX_MB` | Largest paste read, in MB. |
| `XIBE_PASTE_INLINE_KB` | A copied text file up to this many KB pastes as its text; `0` always saves it. |
| `XIBE_PASTE_SAVE_DIR` | Where pasted files are saved. |
| `XIBE_PASTE_SOCKET` | Ask only this agent socket. |

## Interface

| Variable | Effect |
|----------|--------|
| `XIBE_GRID` | Grid-protocol rendering for cooperating hosts. `=0` opts out. (`XIBE_EMACS_GRID` is the legacy name.) |
| `XIBE_EDITOR` | The editor [[Ctrl+E]] opens the prompt in, as a shell command (`nvim`, `code --wait`). A GUI editor needs its wait flag (`code --wait`, `subl -w`, `zed --wait`, `mate -w`, `open -W -n -t`); without it the editor returns at once and the edit is lost. Wins over `EDITOR`; with neither set, [[Ctrl+E]] says so. |
| `XIBE_HOST` | Declare the cooperating host explicitly rather than autodetecting. |
| `XIBE_PAINTED_CARET` | `=1` draws the caret manually — for terminals with broken cursor-visibility handling. |
| `XIBE_REVEAL` | Master switch for the streaming reveal effect. **On by default everywhere, tmux included**; `0`/`false`/`off`/`no` turns it off, anything else forces it on. Set it to `0` if your terminal/multiplexer combination ghosts the live tail. |
| `XIBE_REVEAL_TYPEWRITER` | The typewriter clip alone — text arriving character-by-character. ANDed with `XIBE_REVEAL`; same default and same truthiness rule. |
| `XIBE_REVEAL_DECORATE` | The decorative overlay on the revealing tail alone. ANDed with `XIBE_REVEAL`; same default and same truthiness rule. |
| `XIBE_NO_REVEAL_GLIDE` | `=1` disables the bounded **end-of-turn glide** (the visible catch-up when a turn finishes) and restores the immediate finish. Not the reveal animation itself — that's `XIBE_REVEAL`. The glide needs synchronized-output support; it runs over SSH too. |
| `XIBE_REPLAY_ROWS` | Rows of history redrawn into scrollback on open and resize, overriding Appearance → **Scrollback**. `0` turns the redraw off. |
| `XIBE_FROZEN_COLLAPSE` | `=1` opts **in** to collapsing frozen turns. Off by default. |
| `XIBE_NO_TRANSFORMS` | Disable output transforms. |

## Development & testing

Not for normal use. Listed so a reader of the source isn't left guessing.

| Variable | Effect |
|----------|--------|
| `XIBE_STRICT_TEST_ROOT` · `XIBE_TEST_FAKE_PASSWD_HOME` | Test-harness isolation: enforce a sandboxed user root and fake the passwd home lookup. |
| `XIBE_UNDER_TEST` | Set by the test mains before anything renders: arms the user-root tripwire so a test can never touch the real `~/.xibe`. |

## Variables xibe *reads* from your environment

Standard variables consulted for platform behaviour, listed for completeness:
`HOME` / `USERPROFILE` / `HOMEDRIVE` + `HOMEPATH` · `XDG_CONFIG_HOME` ·
`APPDATA` · `PATH` · `USER` / `USERNAME` · `SUDO_USER` · `HOSTNAME` ·
`COLUMNS` / `LINES` · `DISPLAY` / `WAYLAND_DISPLAY` / `XDG_SESSION_TYPE` ·
`SSH_CONNECTION` / `SSH_CLIENT` / `SSH_TTY` / `SSH_AUTH_SOCK` ·
`MOSH_CONNECTION` / `MOSH_KEY` / `MOSH_SERVER_PID` · `INSIDE_EMACS`.

Other tools' locations, so their files are found where they are:

| Variable | Used for |
|----------|----------|
| `CODEX_HOME` | Where Codex keeps its sessions, `AGENTS.md` and `config.toml`. Default `~/.codex`. See [Coming from Codex or Claude Code](/docs/switching). |
| `CLAUDE_CONFIG_DIR` | Where Claude Code keeps its sessions (`projects/`) and personal `CLAUDE.md`. Default `~/.claude`. |
