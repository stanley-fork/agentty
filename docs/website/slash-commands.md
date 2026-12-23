---
title: Slash Commands
description: Author reusable prompt macros as Markdown files and invoke them from the composer as /name — with argument substitution. Claude Code compatible.
nav_section: Tools
nav_order: 55
slug: slash-commands
---

A slash command is a saved prompt you run from the composer as `/name [arguments]`. To make one, drop a Markdown file in `.xibe/commands/`. When you submit, the file's text (with your arguments filled in) replaces what you typed, and the turn runs as if you'd written it all. Use it for tasks you ask for often, like "review this file for security issues" or "write a commit message for the staged diff".

The [command palette](/docs/keybindings) ([[Ctrl+K]]) is different: it runs app *actions* like New Thread. The common actions can be typed as `/name` too (see below).

## Authoring a command

Drop a Markdown file in `.xibe/commands/` (project) or `~/.xibe/commands/` (all projects). The file name is the command name; the body is the prompt template.

```markdown
---
description: Review a file for security issues.   # optional
argument-hint: <file> [focus]                     # optional
---
Review $1 for security problems, focusing on $2.
Full request: $ARGUMENTS
```

Save that as `.xibe/commands/review.md` and type `/review auth.cpp tokens`. The model receives *"Review auth.cpp for security problems, focusing on tokens…"*.

| Frontmatter | Meaning |
|-------------|---------|
| `description` | one-line summary shown in the `/` menu (falls back to the body's first line) |
| `argument-hint` | usage hint shown under the menu for the selected command, e.g. `<file> [focus]` |

Both are optional. A file with no frontmatter is all body.

## Argument substitution

Placeholders are replaced at submit time:

| Placeholder | Expands to |
|-------------|-----------|
| `$ARGUMENTS` | everything you typed after `/name `, verbatim |
| `$1` … `$9` | whitespace-split positional words (`$2` of `a b c` is `b`; later words are not re-joined) |
| `$$` | a literal dollar sign (escape hatch) |

A placeholder with no matching argument becomes an empty string, so a command still works with fewer arguments than it uses.

## Invoking

Type `/` at the start of the composer. A menu opens right above the composer and filters as you type. What you type stays in the composer the whole time.

The menu lists everything you can run by name, in this order:

- built-in actions: `/new`, `/compact`, `/model`, `/rename <title>`, `/fork`, `/rewind`, `/review`, `/threads`, `/settings`, `/tools`, `/login`, `/background`, `/goal <objective>`, `/loop <message>`, `/quit`
- your commands (this page)
- [skills](/docs/skills): `/name task` loads the skill and runs the task with it
- MCP server prompts: `/name args`, filled in from the prompt's arguments

A name taken by an earlier group wins, so a command file called `new.md` doesn't replace `/new`.

Keys while it's open:

| Key | Does |
|-----|------|
| [[Tab]] | fill in the selected name and a space, ready for arguments |
| [[Enter]] | run it if what you typed is a full name, otherwise fill it in like Tab |
| [[Up]] / [[Down]], [[Ctrl+P]] / [[Ctrl+N]] | pick a row |
| [[Esc]] | hide the menu and keep the text |

Enter never runs a guess. If the name you typed isn't a known one, the menu closes by itself and the text is sent as a normal message, so starting a message with a path like `/etc/hosts` works.

The same names work over [ACP](/docs/acp) and with `xibe run "/name args"`.

## Keep going until it's done: `/goal`

`/goal make the test suite pass` sets an objective and starts work on it (in the terminal app). Each time a turn ends, a cheap model reviews what happened in that round, using only evidence it can see (command output, test results, file contents; the agent saying it's done doesn't count), and answers:

- **done**: the goal is met; xibe stops and says why.
- **continue**: xibe sends the next round with the reviewer's note and next step. Your draft in the composer is left alone.
- **blocked**: it needs you (a decision, a credential, a manual step); the goal pauses.

The loop pauses after 50 rounds, after three rounds in a row that make no progress (no tool ran, or the same thing is still missing), when you press [[Esc]], or when you ask it to stop. `/goal pause`, `/goal resume` and `/goal clear` control it; `/goal` alone shows where it stands. The goal is saved with the thread and comes back paused after a restart.

## Namespacing

Subfolders add a prefix with `:`. `.xibe/commands/git/fixup.md` runs as `/git:fixup`. You can nest up to three levels (`a:b:c`).

## Discovery & precedence

xibe looks in six folders. If two commands have the same name, the **first** one found wins (project beats user):

```text
<cwd>/.xibe/commands/<name>.md      # project
<cwd>/.agents/commands/<name>.md
<cwd>/.claude/commands/<name>.md       # Claude Code compatible
~/.xibe/commands/<name>.md          # user (all projects)
~/.agents/commands/<name>.md
~/.claude/commands/<name>.md
```

:::tip
Because xibe reads `.claude/commands/`, your existing **Claude Code slash commands work unchanged**: same file format, same `$ARGUMENTS` / `$1` placeholders, same subfolder prefixes.
:::

Changes are picked up right away, so editing a command doesn't need a restart. Limits: 128 commands, 64 KiB each.

## Browsing commands in the app

Type `/` to see them all. Settings → **Slash commands** also lists every command and where it came from (project or user). To author one, create the `.md` file. The [[Ctrl+K]] palette shows each action's `/name` next to it.

## Related

- [Skills](/docs/skills) — model-invoked capability packs (same lenient Markdown + frontmatter format, different purpose: the *model* pulls a skill in; *you* fire a slash command).
- [Subagents](/docs/subagents) — delegate a whole task to an isolated agent.
- [Keybindings](/docs/keybindings) — the command palette for app actions.
