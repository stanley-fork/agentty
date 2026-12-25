---
title: Background work
description: Commands and subagents that keep running while you and the agent carry on. Move work to the background, watch it, read all of its output, and see what happens when it ends.
nav_section: User Manual
nav_order: 22
slug: background
---

**Background work keeps running while you and the agent carry on.** A dev server, a slow test run, a subagent searching the codebase: the conversation doesn't wait for it, and when it ends its result is posted in the thread.

:::clip background-move

That is the whole idea. The rest of this page is the details.

## Three things to recognise

```
  ↗  Shell          npm run dev
     ↗ Started in the background as proc-2 · ^D to watch          ← it left

  › type a message…
     ↗ explorer 1m 12s · npm run dev 12m  ^D                      ← it is running

  ↙ BACKGROUND   Command failed  proc-3 · 16:42                   ← it came back
  ✗  Shell   3.0s  npm test  ·  exit 1
     FAIL login
```

- **`↗` means it left.** The call that started the work is marked `↗` instead of `✓`. The line under it says why it left and what it is called.
- **The composer names what is running**, with the same `↗`. [[Ctrl+D]] opens the list.
- **`↙ BACKGROUND` means it came back.** A card with that strip on top is the result: what happened, the same name, and when.

Two kinds of work can run in the background:

- a **command**, shown as `$ npm run dev`. The agent calls it `proc-2`.
- a **subagent**, shown by its type, `explorer`. The agent calls it `sa-1b1a8`.

Everything else (reads, edits, searches, the agent's own reply) always runs in the conversation.

## Move it to the background

Press [[Ctrl+B]] when the agent is waiting on something slow. The work keeps running, and the agent carries on without it.

- **It moves the work. Nothing else.** What you are typing stays in the box, with its cursor.
- **Messages you already sent go in.** Anything you queued with [[Enter]] was waiting behind that work, so the agent reads it next.
- **It always answers.** A line at the bottom says what moved and what happens next, or why nothing could move.

So to ask a question while a build runs: type it, [[Enter]], [[Ctrl+B]]. That is what the recording at the top does.

You don't have to remember the key. After a few seconds of waiting, the empty composer offers it: `` `npm test` running 42s · ctrl+b to background it``. It is also **Move to background** in [[Ctrl+K]], and `/background`. In tmux, where [[Ctrl+B]] is the prefix, press it twice.

[[Ctrl+B]] moves everything the conversation is waiting on. To move only one of several, press [[b]] on its row in [[Ctrl+D]], or go inside a subagent and press [[Ctrl+B]] there.

### Other ways work gets there

| What | How | Its card says |
|---|---|---|
| A command | The agent starts it that way (a dev server, a watcher) | `Started in the background as proc-2` |
| A command | It is still running when its time limit runs out. It isn't killed, it moves | `Not done after 2m · in the background as proc-2` |
| A command | You press [[Ctrl+B]], or [[b]] on its row | `You moved it to the background as proc-2` |
| A subagent | You ask for something "in the background" | `Started in the background as sa-1b1a8` |
| A subagent | You press [[Ctrl+B]], or [[b]] on its row | `You moved it to the background as sa-1b1a8` |
| A subagent | You write to one that has finished, from inside it | It carries on in the background |

## Watch it

[[Ctrl+D]] opens **Background**: everything that is running, and what has finished.

:::clip background-panel

The list is grouped by what you can do about each row:

- **The turn is waiting on:** a command or a subagent the agent is waiting for. [[b]] moves it to the background, and the cursor stays on it.
- **Running in the background:** nothing waits for these. Oldest first, so a new one joins the bottom and the rows you are looking at don't move.
- **Finished:** how each ended (`✓`, `✗`, the exit code) and the last thing it printed. Newest first.

What a key did, or why it did nothing, is said in the list itself.

Under the list, the selected row shows what it is doing right now and what happens when it ends.

| Key | Does |
|---|---|
| [[↑]] / [[↓]] | Select a row |
| [[Enter]] | A command: open all of its output. A subagent: go inside it |
| [[b]] | Move the selected command or subagent to the background |
| [[Ctrl+B]] | Move everything the turn is waiting on, as it does outside the list |
| [[x]] twice | Stop the selected one. The agent is told you stopped it |
| [[Esc]] | Close |

Looking takes nothing from the agent. It still reads the same output.

## Read all of its output

The row in [[Ctrl+D]] shows a command's newest few lines. For all of it, press [[Enter]] on the row.

- **It is live.** While the command runs, the view follows the newest line. Scroll up to read, [[End]] to follow again.
- **It is everything.** It reads the command's log file: the newest 256 KB. A longer log starts with a line that says how much came before and where the whole file is.
- **It is searchable.** [[/]] searches, [[y]] copies once the command has ended.
- **[[Esc]]** goes back to the list.

The same view is in [[Ctrl+O]], the output viewer, from anywhere. Running commands are pinned at the top of its list, marked `● LIVE`. A new tool call in the conversation never moves you off a command you are watching.

## Subagents in the background

Ask for something "in the background" and the agent starts a subagent that works while you carry on.

:::clip background-subagent

- **Go inside it.** [[Enter]] on its row in [[Ctrl+D]] opens its whole conversation as it happens. Type to send it a message. [[Esc]] goes back to the list, on its row, and leaves it running.
- **Its report arrives by itself**, as a `↙ BACKGROUND` card, and the agent reads it.
- **A subagent the agent is waiting on** can be moved there: [[Ctrl+B]], or [[b]] on its row.

[Subagents](/docs/subagents#background-subagents) has the rest.

## When it ends

- **You** get the `↙ BACKGROUND` card in the thread, and its row in [[Ctrl+D]] moves to Finished.
- **The agent** gets a command's exit code and its last 20 lines, or a subagent's report. It doesn't have to keep checking.
- **If the agent is busy**, the result or the report goes in at its next step, and a line at the bottom tells you at once: `✗ exit 1 in the background · ^D · npm test`, or `✓ explorer finished`.
- **If you're in another window**, your terminal tells you: a desktop notification in kitty, Ghostty, WezTerm, iTerm2, foot, Warp and urxvt, and the bell everywhere else, tmux included. **Background alerts** in [[Ctrl+K]] → Settings picks the bell always, or neither.
- **If the agent is idle**, it starts a turn and reacts. For commands you can change that: **Background commands** in [[Ctrl+K]] → Settings can only post the result, or say nothing.
- **Work started in another thread** reports there, when you open that thread.

## Limits

- Up to **4 background subagents** at once. A fifth is refused, with the names of the running ones. A subagent can't start background subagents of its own.
- Up to **32 commands** at once. The last 16 finished ones stay in the list.
- Work that moved to the background can't be moved back. The agent can still wait on a command.
- A command the agent started with `on_timeout:"kill"` is meant to stop at its time limit and can't be moved. [[Ctrl+B]] says so, and so does its row in the list.
- A command the turn is still waiting on is part of the turn: it stops when you stop the turn, not with [[x]].
- **Commands end when xibe does.** Quitting with one running names it and asks first.
- [[Esc]] cancels the turn, not the background work. A subagent the turn was waiting on is stopped.
- In `xibe run` and over ACP there is no thread to report to, so a background subagent runs to the end like an ordinary one. Background commands work there: their result goes in with the next tool result.
