---
title: Keybindings
description: The complete xibe keymap.
nav_section: User Manual
nav_order: 20
slug: keybindings
---

Every key xibe understands. The first table has the keys you'll use most; the rest are grouped by where they work.

## Most used

| Key | Action |
|---|---|
| [[Enter]] | Send the message (while a turn runs, it's queued) |
| [[Shift+Enter]] | New line in the composer |
| [[Esc]] | Cancel the current turn, reject a permission, or close a panel. It never quits. A cancelled reply keeps what it had written, marked `[interrupted by user]` |
| [[Ctrl+C]] | Quit (the only quit key) |
| [[Ctrl+K]] | Command palette |
| [[Ctrl+/]] | Model picker |
| [[Ctrl+J]] | Thread list |
| [[Ctrl+N]] | New thread |
| [[S-Tab]] | Cycle permission profile (Write → Ask → Minimal) |
| [[Ctrl+R]] | [Review pending diffs](clip:diff-review) |
| [[Ctrl+V]] / [[Alt+V]] | Paste from the clipboard, including images |

## Global

These work from the main screen.

| Key | Action |
|---|---|
| [[Ctrl+K]] | Command palette |
| [[Ctrl+J]] | Thread list (opens at the current thread). Includes your [Codex and Claude Code sessions](/docs/switching) |
| [[Ctrl+N]] | New thread |
| [[Alt+←/→]] | Switch to the next thread (← newer, → older) |
| [[Ctrl+←/→]] | Same, but only on an empty composer with no turn running |
| [[Ctrl+/]] | Model picker: one fuzzy list of every model from every provider you're signed into. [[Enter]] switches provider and model together |
| [[Ctrl+Tab]] | Swap back to the previous model you used (works across providers) |
| [[Ctrl+P]] | Provider picker (add or switch backends, hosts, accounts) |
| [[Ctrl+S]] | Smart Mode overlay (routing + learning) |
| [[Ctrl+T]] | Todo / plan view |
| [[Ctrl+D]] | [Background](/docs/background): every subagent and command at work, grouped by whether the turn is waiting on it, it runs in the background, or it has finished. Watch one, go inside a subagent, or stop either |
| [[Ctrl+G]] | Run a code block from the newest reply on your real terminal |
| [[Ctrl+R]] | [Review pending diffs](clip:diff-review) |
| [[Ctrl+O]] | Tool output viewer: browse the full output of past tool calls, and of background commands while they run |
| [[Ctrl+U]] | On an empty composer: read thinking blocks in full, newest first. If a retrieved-context card is live, it expands or collapses that card instead |
| [[Ctrl+L]] | Stats: tokens, cache, tools, latency for this thread |
| [[Ctrl+Y]] | Redraw the screen (inside the composer [[Ctrl+Y]] is redo) |
| [[Ctrl+E]] | Edit the prompt in `$XIBE_EDITOR` or `$EDITOR` |
| [[Ctrl+B]] | [Move to the background](#move-running-work-to-the-background) the shell command or subagent that is holding up the turn. It never sends what is in the box |
| [[S-Tab]] | Cycle permission profile (Write → Ask → Minimal) |
| [[Ctrl+C]] | Quit |

**Open keys also close.** Press a panel's own key again to close it: [[Ctrl+P]] closes the provider picker, [[Ctrl+K]] the palette, [[Ctrl+S]] Smart Mode, and so on. The two pickers link to each other: [[Ctrl+P]] in the model picker jumps to the provider picker, and [[Ctrl+/]] in the provider picker jumps back. Inside the model picker, [[Ctrl+/]] narrows the list to the highlighted row's provider (press again to clear) and [[Ctrl+F]] marks a favorite.

**The model picker.** Type `son` for every Sonnet or `gpt` for every GPT. A **recent** section at the top holds the models you switch between. Providers you aren't signed into show as dim **sign in to …** rows that open login. Use [[Ctrl+P]] when you want to manage backends rather than pick a model.

**Esc steps back one level.** In a multi-step flow (provider picker → **Custom host…** → host input → API-key prompt), [[Esc]] goes back one step and keeps what you typed. The footer shows `Esc back` when there's a step to go back to, `Esc cancel` when there isn't.

:::note
**If [[Ctrl+/]] or [[Ctrl+Tab]] do nothing, your terminal can't send them.** Older terminals can't encode these chords (on most, `Ctrl`+`Tab` is the same byte as `Tab`). xibe turns on the **kitty keyboard protocol** at startup, so they work on kitty, Ghostty, WezTerm, foot, Konsole, recent xterm/Alacritty, iTerm2 3.5+ and **Blink Shell** on iOS. Where they don't (notably **mosh**, some minimal iOS SSH apps), type **`/model`** (or `/swap`) in the composer, or pick **"Switch model"** / **"Swap to previous model"** from [[Ctrl+K]]. Set `MAYA_NO_KITTY_KEYBOARD=1` to turn the protocol off.
:::

## Composer

The composer is a readline-style editor.

### Submit & compose

| Key | Action |
|---|---|
| [[Enter]] | Send the message (or, while streaming, queue it) |
| [[Shift+Enter]] | Insert a newline |
| [[Alt+Enter]] | Insert a newline (for terminals that don't send Shift+Enter). On an empty composer with messages queued behind a running turn, it [steers](#queue-behavior) them in instead |
| [[Ctrl+E]] | Open the prompt in `$XIBE_EDITOR` (else `$EDITOR`); saving and quitting puts the edited text back. Not available while the prompt has attachment chips |
| [[/]] | At the start of a line: open the `/` command menu. [[↑]]/[[↓]] or [[Ctrl+P]]/[[Ctrl+N]] move, [[Tab]] completes, [[Enter]] completes a partial name or runs an exact one, [[Esc]] hides it |
| [[@]] | At a word boundary: open the file picker; inserts an `@file` chip |
| [[#]] | At a word boundary: open the symbol picker; inserts a `#symbol` chip |

### Cursor motion

| Key | Action |
|---|---|
| [[←]] / [[→]] | Move one character (an attachment chip counts as one) |
| [[Ctrl+←]] / [[Ctrl+→]] | Move one word (a run of punctuation counts as one). On an empty composer with no turn running, they switch threads instead |
| [[Home]] / [[End]] | Jump to start / end of the buffer |

### Editing

| Key | Action |
|---|---|
| [[Backspace]] | Delete the character (or whole chip) before the cursor |
| [[Delete]] | Delete the character (or whole chip) after the cursor |
| [[Ctrl+W]] | Delete the word before the cursor |
| [[Alt+D]] | Delete the word after the cursor |
| [[Ctrl+U]] | Delete to start of line (on an empty composer it opens the thinking reader, see Global) |
| [[Alt+K]] | Delete to end of line |
| [[Ctrl+Z]] | Undo, a word at a time |
| [[Ctrl+Y]] / [[Ctrl+Shift+Z]] | Redo |
| [[Ctrl+V]] / [[Alt+V]] | Paste from the clipboard: an image becomes an image chip, a copied file becomes its text or saved path, text stays text |

Undo groups a run of typing into one step, so one [[Ctrl+Z]] after a paste gets you back to before the paste.

Delete-to-end is [[Alt+K]], not the usual readline [[Ctrl+K]], because [[Ctrl+K]] always opens the palette.

Some terminals take [[Ctrl+V]] for their own paste (Windows Terminal does). [[Alt+V]] works in every terminal. A terminal's own paste (an empty bracketed paste, or a pasted `richpaste:1:` line) also lands as the image or file. Over **ssh**, run `xibe paste setup` once on your laptop and [[Ctrl+V]] reads the laptop's clipboard. See [Clipboard & Images](/docs/clipboard); each route can be turned on or off in Settings → Paste.

### History & queue

| Key | Action |
|---|---|
| [[↑]] | On an empty composer: bring back queued messages (if any), else step back through your earlier messages |
| [[↓]] | Step forward through history toward your draft |
| [[Alt+↑]] | Edit queued messages one at a time (newest first) |
| [[Alt+↓]] | Step back out of the queue editor toward your draft |
| [[Alt+Backspace]] | Drop the most recently queued message (empty composer, not editing the queue) |
| [[Alt+Enter]] | **Steer**: on an empty composer while a turn runs, send the queued messages in at the next step instead of when the turn ends |

## Queue behavior

Typing while a turn runs **queues** your message instead of interrupting. Three ways to change the queue:

- **[[Alt+Enter]] on an empty composer** steers: every queued message goes in at the turn's **next step** instead of waiting for the turn to end. Nothing is cut off. A running tool finishes, and the model reads your message along with its result before it decides what to do next. The preview rows change to `steering · read before the next step`, and in the transcript the message is tagged `steered mid-turn`. If the model is writing its final answer and doesn't call another tool, the message is sent as soon as it finishes, like a normal queued message. When no turn is running, [[Alt+Enter]] sends the queue straight away.
- **[[↑]] on an empty composer** pulls *every* queued message back into the box at once (one per line). This empties the queue, so send again to re-queue.
- **[[Alt+↑]] / [[Alt+↓]]** step through the queue **one message at a time**. [[Enter]] puts the edited message back in its place. This works even with text in the composer.

While messages are waiting, the composer placeholder shows `alt+↵ steer in now · ↑ edit — type to queue another…`.

:::note
Windows Terminal uses [[Alt+Enter]] for full screen by default. To steer (or insert newlines with it), unbind it under Settings → Actions, or add `{ "command": "unbound", "keys": "alt+enter" }` to your `settings.json`.
:::

## Move running work to the background

When the agent is waiting on a long shell command (a build, a test suite) or a subagent and you want it to get on with something else, press [[Ctrl+B]]. The work keeps running, but the turn stops waiting for it:

:::clip background-move

- **A shell command** moves to the background, the same as when its `timeout` runs out. Its card says `↗ You moved it to the background as proc-2`. The agent gets the output so far, can check it with `process_poll`, and is told the exit code and last output when it ends.
- **A subagent** moves to the background, the same as [[b]] in [[Ctrl+D]]. Its report arrives in the thread when it finishes.
- **Messages you already sent go in right away.** Anything you queued with [[Enter]] was waiting behind the same work, so the agent reads it next.
- **The box is left alone.** A half-typed message stays where it is, with its cursor. To ask something while a build runs: type it, [[Enter]] (it queues), [[Ctrl+B]] (it goes in). Either order works; after [[Ctrl+B]], [[Enter]] sends as usual.

It moves everything the turn is waiting on, because the turn is only free once nothing holds it. To move one of several, press [[b]] on its row in [[Ctrl+D]], or go inside a subagent and press [[Ctrl+B]] there: inside a subagent the key means the one on screen, and the footer offers it (`ctrl+b background · esc back`) whenever something is waiting on that agent.

You don't need to remember the key. After a few seconds of waiting, the empty composer names what's running and for how long (`` `npm test` running 42s · ctrl+b to background it``), and while you type the footer reads `↵ queues · then ctrl+b sends it now`. It's also in the command palette ([[Ctrl+K]]) as **Move to background**, or type `/background`. A toast confirms the move and says what happens next (`↗ moved to the background · your queued message goes in now · npm test`). When nothing is running, [[Ctrl+B]] just says so. When something is running that it can't move, it says why: a command started with `on_timeout:"kill"` runs in the foreground on purpose, and a subagent that is already in the background or has finished has nothing left to move.

:::note tmux
[[Ctrl+B]] is tmux's default prefix, so tmux keeps the first press. Press it twice, or use `/background`.
:::

## Repeat a message

`/loop <message>` sends the message, then sends it again after every finished turn ("fix the next failing test"). While it runs the composer shows the message, locked, and a `⟳ LOOP ×3` chip counts the rounds. If a turn fails, the loop waits before it tries again. [[Esc]] stops the turn and the loop; **Stop looping** in [[Ctrl+K]] lets the turn finish first. To work towards something that can be checked, use [`/goal`](/docs/slash-commands) instead: it stops by itself when it's done.

## Thread list ([[Ctrl+J]])

| Key | Action |
|---|---|
| type | Filter by title or first message |
| [[↑]] / [[↓]] | Move |
| [[Home]] / [[End]], or [[Shift+↑]] / [[Shift+↓]] | Jump to the top / bottom |
| [[PgUp]] / [[PgDn]] | Move a page |
| [[Tab]] / [[S-Tab]] | Cycle the list: all → this folder → Codex & Claude. Empty lists are skipped |
| [[←]] / [[→]] | Scroll the preview one turn; [[Shift+←]] / [[Shift+→]] go to the first / latest |
| [[Enter]] | Open. On a Codex or Claude Code session, import it and continue here |
| [[Ctrl+R]] | Rename the highlighted thread |
| [[Ctrl+D]] | Delete it (press twice; any other key cancels) |
| [[Ctrl+N]] | Start a new thread |
| [[Esc]] | Clear the filter; press again to close |

## Review pane ([[Ctrl+R]])

When the agent has edited files, [[Ctrl+R]] opens the review pane. The edits are already on disk; the pane lets you keep or undo each one.

| Key | Action |
|-----|--------|
| [[↑]] / [[↓]] | Move between hunks |
| [[←]] / [[→]] or [[S-Tab]] / [[Tab]] | Previous / next file |
| [[Enter]], [[y]] or [[Ctrl+Y]] | Accept the current hunk (keep it) |
| [[n]] or [[Ctrl+N]] | Reject the current hunk (revert it) |
| [[PgDn]] / [[PgUp]] or [[Ctrl+D]] / [[Ctrl+U]] | Scroll inside a hunk taller than the view |
| [[Ctrl+A]] | Accept all: keep every change |
| [[Ctrl+X]] | Reject all: revert every file (press twice to confirm) |
| [[Esc]] / [[Ctrl+R]] | Close: keeps accepted and undecided hunks, reverts rejected ones |

:::warn
**[[Esc]] keeps, it does not cancel.** Closing keeps every hunk you didn't decide on (the edit is already live). The footer says `Esc keep all` / `keep rest` / `apply` so you know what will happen. To throw away *everything*, use [[Ctrl+X]].
:::

## Tool output viewer ([[Ctrl+O]])

| Key | Action |
|---|---|
| [[↑]] / [[↓]] (or [[j]] / [[k]]) | Move in the list, or scroll the open output |
| [[PgUp]] / [[PgDn]], [[Space]] | Scroll a page |
| [[Enter]] | Open the highlighted output |
| [[←]] / [[→]] | Previous / next entry |
| [[/]] or [[Ctrl+F]] | Search; [[n]] / [[N]] next / previous match |
| [[t]] | Jump to the newest |
| [[y]] / [[Ctrl+Y]] | Copy |
| [[Esc]] | Back to the list, or close |
| [[Ctrl+O]] | Close |

Background commands are in the list too, pinned on top with a `● LIVE` badge while they run. Opening one shows all of its output, following the newest line as it is printed; scroll up to read and [[End]] to follow again. The cursor still starts on the turn's newest call, so [[Ctrl+O]] [[Enter]] is the last output as before, and a new tool call never pulls you away from a command you are watching. See [Background work](/docs/background#read-all-of-its-output).

The thinking reader ([[Ctrl+U]]) uses the same keys; [[Ctrl+U]] closes it.

## Background ([[Ctrl+D]])

[Background work](/docs/background) shows it in use.

| Key | Action |
|---|---|
| [[↑]] / [[↓]] | Select an agent or a background command |
| [[Enter]] | Go inside an agent: its conversation in a window over the transcript, the composer talks to it. On a command: all of its output, live, in the [output viewer](#tool-output-viewer-ctrlo) |
| [[b]] | Move the selected agent or command to the background, so the turn waiting on it carries on. [[Ctrl+B]] moves everything the turn waits on |
| [[x]] | Stop the selected agent or command (press twice). An agent's report still arrives |
| [[Esc]] or [[Ctrl+D]] | Close |

Inside an agent its window covers the composer: [[↑]] / [[↓]] scroll it three rows, [[Shift+↑]] / [[Shift+↓]] or [[PgUp]] / [[PgDn]] a page, [[Home]] / [[End]] to the oldest / newest. Typing brings the composer back and [[Enter]] sends your message to the agent (it reads it before its next step); with a draft, [[Ctrl+Home]] / [[Ctrl+End]] still jump. [[Esc]] goes back to the list, on the row you opened, and leaves the agent running; [[Esc]] again closes the list.

## Code blocks ([[Ctrl+G]])

| Key | Action |
|---|---|
| [[1]]–[[9]] | Pick a block |
| [[Ctrl+E]] / [[e]] | Edit the block before running |
| [[Ctrl+Y]] / [[y]] | Copy the block |
| [[Ctrl+G]] | Close |

On the result screen, [[Ctrl+A]] / [[a]] attaches the output to your next message and [[Ctrl+Y]] / [[y]] copies it.

## Palette-only actions

Some actions have no key. Open them from the command palette ([[Ctrl+K]]):

- **Rewind to checkpoint** opens a picker with a diff preview over every checkpointed turn (git repo, no turn running). See [Checkpoints & rewind](/docs/threads#checkpoints-rewind).
- **Fork thread** starts a fresh thread from the current one with almost no context; the old transcript is read only when needed. Use it when the context window is full. See [Forking a Thread](/docs/fork).
