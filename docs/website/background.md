---
title: Background work
description: Commands and subagents that keep running while you and the agent carry on. How work gets to the background, where to watch it, and what happens when it ends.
nav_section: User Manual
nav_order: 22
slug: background
---

**Background work keeps running while you and the agent carry on.** A dev server, a long build, a subagent mapping the codebase: the turn doesn't wait for it, and when it ends its result is posted in the thread.

There are two kinds, and everything on this page is the same for both:

- a **command** (shown as `$ npm run dev`, known to the agent as `proc-2`)
- a **subagent** (shown by its type, `explorer`, known to the agent as `sa-1b1a8`)

Nothing else runs in the background. Reads, edits, searches and the model's own turn always run in the conversation.

## The whole thing in one screen

```
  ↗  Shell          npm run dev
     ↗ Started in the background as proc-2 · ^D to watch          ← it left

  › type a message…
     ↗ explorer 1m 12s · npm run dev 12m  ^D                      ← it is running

  ↙ BACKGROUND   Command failed  proc-3 · 16:42                   ← it came back
  ✗  Shell   3.0s  npm test  ·  exit 1
     FAIL login
```

- **`↗` means it left.** The call that started the work is marked `↗` instead of `✓`, and one line under it says why it left and what it is called.
- **The composer names what is running**, with the same `↗`, and [[Ctrl+D]] opens it.
- **`↙ BACKGROUND` means it came back.** A card with that strip on top is the result: what happened, the same name, and when.

## How work gets there

| What | How | The card says |
|---|---|---|
| A command | The agent starts it that way (a dev server, a watcher) | `Started in the background as proc-2` |
| A command | It is still running when its time limit runs out. It is not killed, it moves | `Not done after 2m · in the background as proc-2` |
| A command | You press [[Ctrl+B]] while the turn is waiting on it | `You moved it to the background as proc-2` |
| A subagent | You ask for work "in the background" and the agent starts one | `Started in the background as sa-1b1a8` |
| A subagent | You press [[Ctrl+B]] while the turn is waiting on it (on the main screen or inside it), or [[b]] on its row in [[Ctrl+D]] | `You moved it to the background as sa-1b1a8` |
| A subagent | You write to one that has finished, from inside it | It carries on in the background |

You don't need to remember [[Ctrl+B]]. After a few seconds of waiting, the empty composer names what is running and offers it: `` `npm test` running 42s · ctrl+b to background it``.

[[Ctrl+B]] moves work and does nothing else:

- **It moves everything the turn is waiting on**, because the turn is only free once nothing holds it. To move one subagent of several, press [[b]] on its row in [[Ctrl+D]], or go inside it and press [[Ctrl+B]] there.
- **Messages you queued with [[Enter]] go in right away.** They were waiting behind the same work.
- **It never sends what is in the box.** A half-typed message stays put. Press [[Enter]] when it's ready.
- **It always answers.** The toast says what moved and what happens next, or why nothing could move.

In tmux with the default prefix, press [[Ctrl+B]] twice, or type `/background`.

## Ctrl+D: the one place to look

[[Ctrl+D]] opens **Background**. It groups everything by what you can do about it:

```
┌────────────────── Background · 3 running ──────────────────┐
│  THE TURN IS WAITING ON                                    │
│  ⠋ coder     Fix the login test                       41s  │
│  RUNNING IN THE BACKGROUND                                 │
│  ⠋ explorer  Map the auth flow                     2m 13s  │
│  ⠋ $ npm run dev   ready on :5173                     12m  │
│  FINISHED                                                  │
│  ✗ $ npm test   exit 1   FAIL login                3m ago  │
└────────────────────────────────────────────────────────────┘
```

- **The turn is waiting on:** a subagent the agent is waiting for. [[b]] moves it to the background so the turn carries on.
- **Running in the background:** nothing waits for these.
- **Finished:** how each ended (`✓`, `✗`, exit code) and the last thing it printed.

Under the list, the selected row shows what it is doing right now and what happens next.

| Key | Does |
|---|---|
| [[↑]] / [[↓]] | Select a row |
| [[Enter]] | On a command: open all of its output, live. On a subagent: [go inside it](/docs/subagents#background-subagents) |
| [[b]] | Move the selected subagent to the background. On a row that is already there, it says so |
| [[x]] twice | Stop the selected one. The agent is told you stopped it |
| [[Esc]] | Close |

Looking takes nothing from the agent. It still reads the same output.

## Reading all of a command's output

The row in [[Ctrl+D]] shows a command's newest few lines. For all of it, press [[Enter]] on the row, or [[Ctrl+O]] from anywhere: a background command is in the output viewer like any other call.

- **Live.** While it runs, the view follows the newest line. Scroll up to read, [[End]] to follow again, [[/]] to search, [[y]] to copy once it has ended.
- **Everything.** It reads the command's log file, not the few lines on its card: up to the newest 256 KB. A longer log starts with a line saying how much came before and where the whole file is.
- **It stays put.** Running commands are pinned at the top of the [[Ctrl+O]] list. When one ends, you stay on it, and once its `↙ BACKGROUND` card is in the thread it takes the card's place in the list with the full log.
- **Nothing pulls you away.** A new tool call in the conversation doesn't move you off a command you are watching.
- **[[Esc]]** goes back to [[Ctrl+D]] if you came from there.

A subagent's equivalent is going inside it: [[Enter]] on its row shows its whole conversation as it happens.

## When it ends

- **You** get the `↙ BACKGROUND` card in the thread, and the row in [[Ctrl+D]] moves to Finished. [[Ctrl+O]] opens the whole output or report.
- **The agent** gets a command's exit code and its last 20 lines, or a subagent's report. It doesn't have to poll.
- **If the agent is working**, the result goes in with its next step, and a toast tells you at once (`✗ exit 1 in the background · ^D · npm test`).
- **If the agent is idle**, a subagent's report is posted and the agent reads it. For a command, the **Background commands** setting ([[Ctrl+K]] → Settings) decides: start a turn so the agent reacts (the default), only post the result, or say nothing.
- **Work started in another thread** reports there, when you open that thread.

## Limits

- Up to **4 background subagents** at once. A fifth is refused, with the names of the running ones. A subagent can't start background subagents of its own.
- Up to **32 commands** at once. The last 16 finished ones stay in the list.
- A command started with `on_timeout:"kill"` runs in the conversation on purpose and can't be moved; [[Ctrl+B]] says so.
- Work that moved to the background can't be moved back. The agent can still wait on a command with `process_poll`.
- **Commands end when xibe does.** Quitting with one running names it and asks first.
- [[Esc]] cancels the turn, not the background work. A subagent the turn was waiting on is stopped.
- In `xibe run` and over ACP there is no thread to report to, so a background subagent runs to the end like an ordinary one. Background commands work there: their result goes in with the next tool result.
