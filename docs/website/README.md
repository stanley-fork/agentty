# Website docs — source of truth for xibe.ai/docs

Every file in this directory is **one page** on <https://xibe.ai/docs>. The
site (repo `xibe-ai/xibe.ai`) fetches this directory at build time and renders
each `.md` through a dynamic route — there are no hand-written page components on
the site anymore. Edit docs *here*, next to the code.

Deploys are driven by a **GitHub webhook** on this repo pointed at
`https://xibe.ai/_deploy-hook`, handled by the `xibe-deploy-hook`
service on the web host: it pulls this directory, rebuilds, and reloads nginx.
A systemd timer re-runs the same deploy every 30 minutes as a backstop, so the
site also picks up anything it fetches live from GitHub (release version,
binary sizes, star count) without a push.

There is deliberately NO workflow in this repo that deploys the site. There was
one — it sent a `repository_dispatch` and needed a `SITE_DISPATCH_TOKEN` that
was never set, so it logged "skipping site dispatch" and exited 0 on every run
for months. A green check that does nothing is worse than no check, and the
webhook had been doing the real work the whole time.

## File → page mapping

- `index.md` → `/docs`
- `installation.md` → `/docs/installation`
- `<name>.md` → `/docs/<name>`

## Frontmatter (required)

```yaml
---
title: Quick Start                 # page <h1> + <title> + sidebar label
description: One-line summary.      # <meta description> + og
nav_section: Getting Started       # sidebar group (see order below)
nav_order: 30                      # position within the group (ascending)
slug: quick-start                  # URL segment; omit on index.md (empty = /docs)
---
```

`nav_section` must be one of, in this order:
`Getting Started`, `User Manual`, `Tools`, `Advanced`, `Help`.
The sidebar, prev/next, and breadcrumb are all derived from frontmatter — adding
a page is just adding a file with correct `nav_section` + `nav_order`.

## Markdown dialect

Standard Markdown (headings, lists, tables, fenced code, links, bold/italic,
blockquote, hr) **plus** these site extensions:

- **Keys:** `[[Ctrl+K]]` → a `<kbd>` chip. Use for every keyboard shortcut.
- **Callouts:** a fenced block with `:::`
  ```
  :::tip
  Bring your own model: an API key, a local Ollama model, or Claude OAuth.
  :::
  ```
  Types: `:::note`, `:::tip`, `:::warn`. Optional label: `:::warn Heads up`.
- **Template tokens** (substituted at build time from the live release/stats data):
  - `{{version}}` → e.g. `0.2.8`
  - `{{versionLabel}}` → e.g. `v0.2.8`
  - `{{sizeMB}}` → e.g. `13.6 MB`
  - `{{coldStartMs}}` → e.g. `~2 ms`
  - `{{installOneLiner}}` → the curl one-liner
  - `{{installOneLinerWindows}}` → the PowerShell one-liner
  - `{{github}}`, `{{releasesLatest}}`
- **Directives** for the few pieces of dynamic UI that can't be prose:
  - `:::release-table` on its own line → the per-platform download table
    (name/size/sha256), rendered from the live release data.
  - `:::clip <id>` on its own line → that recording of the real xibe, shown in
    the page with its title and caption and playing in place (the site repo's
    `scripts/demo-clips.mjs` defines the clips; `RECORDINGS.md` there says how
    to add one). `[text](clip:<id>)` plays the same clip on hover instead. A
    clip that isn't recorded renders nothing.

## Internal links

Link to other docs with root-relative paths: `[Authentication](/docs/authentication)`.
Anchor links to a heading on the same page: `[jump](#some-heading)` — heading ids
are the slugified heading text (lowercase, non-word → `-`).

## Static files (`static/`)

Files in `static/` are served as-is at the site root, not rendered:

- `static/paste.html` → <https://xibe.ai/paste>: the images-as-text page
  from [Clipboard & Images](/docs/clipboard). It must be byte-identical to
  `xibe paste page` (the page encodes, xibe decodes); the
  `paste_page_sync` test (`ctest -L static`) fails when they drift. Regenerate
  with `xibe paste page > docs/website/static/paste.html`.
- `static/install.ps1` → <https://xibe.ai/install.ps1>: the Windows
  installer (`irm https://xibe.ai/install.ps1 | iex`). The POSIX one is the
  repo-root `install.sh`, which the site serves at <https://xibe.ai/install.sh>.

The site's deploy copies `static/*` into its `public/`, so a file here is live
after the next deploy.

## Headings

Do **not** put an `# H1` in the body — the page renders the `title` from
frontmatter as the `<h1>`. Start the body at `## H2`. Every `## H2` gets an
auto-generated `id` for the on-page table of contents.
