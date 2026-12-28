# MSGA fork product decisions and divergence boundaries

This document is the authoritative record of the **long-term product behavior**
MSGA maintains differently from upstream `punarinta/make-slack-great-again`.
It exists so an upstream sync can decide quickly what must be preserved and
what is free to follow upstream. It is intentionally organized by product
behavior, not by commit history or current implementation structure.

- **[README](../README.md)** — project introduction, usage, build, maintenance,
  CI and release operations.
- **This document** — product decisions, removed scope and divergence
  boundaries.
- **[.opencode/skills/msga-upstream-sync.md](../.opencode/skills/msga-upstream-sync.md)**
  — synchronization method, decision hierarchy, conflict/verification process.

A decision below is a product contract, not a freeze on implementation. Follow
upstream's architecture, data model, lifecycle, tests and tooling whenever the
observable behavior and documented constraints remain intact. If evidence
shows an entry here is stale, update this document together with the behavior.

## Maintaining this document

- Add or update an entry only when the fork intentionally chooses long-term
  user-visible behavior, a durable system constraint, explicit removed scope,
  or a fork-owned operational contract.
- Do not add entries for ordinary technical adaptations, file moves, helper
  extraction or implementation details that follow upstream.
- When upstream adds equivalent or better behavior, re-evaluate the entry:
  adopt upstream and delete the fork implementation where possible; adapt only
  the minimum required to preserve an explicit decision.
- When implementation changes without product behavior changing, update code
  and tests, not this document's decisions.
- Keep this document concise. Historical audit ledgers belong in the audit PR
  or review notes, not here.

Decision terms used by the sync workflow: **ADOPT**, **ADAPT**,
**PRESERVE-STRONGER**, **OMIT-REMOVED-SCOPE**. See the sync Skill for their
meaning and use.

## 1. Product scope and removed functionality

### 1.1 Slack-focused scope (OMIT-REMOVED-SCOPE)

**Decision.** MSGA is a Slack client. Upstream's Claude Code workspaces, agent
sessions, agent-only workflows/UI, voice input and dictation are deliberately
removed. This is a permanent product boundary, not a temporary adaptation.

**Must stay true:**

- No Claude Code/agent/voice source directories, tests, UI entries, menu items,
  shortcuts, settings, hooks, assets, dependencies or bundled voice features
  return during a sync.
- Keep Slack-native functionality that merely shares terminology: Slack's
  **Agents & apps** section, app-provided slash commands, bot messages,
  playable Slack audio attachments and Slack-provided transcripts/VTT tracks.
- Keep **Summarize down** (discussion summaries through configured Anthropic
  and OpenAI-compatible providers). It is not an agent runtime.
- Legacy Claude/unknown workspace records in `workspaces.json` are ignored by
  Accounts and preserved rather than silently deleted. This is data
  compatibility, not an active integration.
- The standalone `plat::audio::Recorder` platform API and the audio
  dependencies behind retained playback stay unless a separate dependency
  audit proves otherwise; no client feature invokes microphone capture.
- Upstream commits that mix removed scope with general improvements must be
  split: omit only the removed paths and keep the unrelated improvements.

**Evidence:** `docs/ARCHITECTURE.md#fork-feature-boundary`,
`src/app/screens/shell/accounts.cpp`, `tests/app/core/test_slack_*`,
`tests/app/screens/settings/test_settings.cpp`.

### 1.2 Mattermost is optional, not standard scope

**Decision.** Upstream's Mattermost backend remains available only in builds
configured with `MSGA_MULTIBACKEND=ON`. Standard fork releases remain
Slack-only.

**Must stay true:** Standard builds carry no Mattermost runtime code and ignore
persisted Mattermost records; Multibackend builds support one session per
server and shared per-account workspace lifecycle. Fork release artifacts never
publish a `-multi` build. Upstream Mattermost improvements are adopted by
default inside the guarded build.

**Evidence:** `src/app/mattermost/`, `src/app/screens/shell/accounts.cpp`,
`tests/app/mattermost/`, `README.md#optional-mattermost-support`.

### 1.3 Upgrade compatibility from pre-settings builds is retired

**Decision.** MSGA follows upstream's removal of the temporary importer for
pre-`settings.json` versions and the handoff to builds using the old
single-instance socket/pipe. All fork releases start from the current settings,
workspace and cache formats.

**Must stay true:**

- `base/old_settings` remains only as the historical credential store used by
  macOS/Linux/Windows secret backends, as upstream keeps it.
- No dead `MSGA_LEGACY_IMPORT` build option, `src/app/legacy` tree or
  pre-instance-IPC handoff compatibility layer should be reintroduced without
  a new explicit product decision.
- Existing current-format cache records remain backward-compatible; see §5.2.

**Retirement/revisit condition:** if migrating data from a discontinued older
app becomes an explicit requirement, restore upstream's historical importer as
a bounded one-time migration instead of growing permanent compatibility code.

## 2. Shell, sidebar, settings and visual behavior

### 2.1 MSGA shell layout and visual design

**Decision.** Preserve MSGA's compact single-sidebar shell: window chrome,
titlebar, sidebar/activity layout, message pane, spacing, typography, scrolling,
visual hierarchy, profile/navigation actions and established interaction
patterns.

**Must stay true:** Upstream feature additions are integrated into the existing
MSGA presentation instead of copying an upstream redesign. Existing window
rounding/shadow, Wayland decoration handling and layout geometry are
product/visual decisions. The MSGA title strip is part of the single-sidebar
surface and follows the sidebar/nav gradient; upstream's separate custom
title-bar pin is not painted as a separate bar. Preserve desktop keyboard
focus and layout choices while adopting compatible upstream focus/navigation
capabilities.

**Follow upstream freely:** internal widget implementation, rendering fixes,
accessibility semantics not already fixed by an MSGA decision, and new
compatible controls styled with MSGA's visual language.

**Evidence:** `src/app/screens/shell/shell.cpp`, `sidebar.cpp`,
`nav_chrome.cpp`, `docs/DESKTOP_UX_SMOKE.md`, `tests/app/screens/shell/`.

### 2.2 Sidebar semantics, sections and workspace-specific state

**Decision.** MSGA keeps stronger sidebar behavior than upstream:

- VIP unreads stay pinned in their established position and cannot be
  collapsed.
- Collapsed sections may reveal unread rows (and keep a selected conversation
  visible after it becomes read); opening an already-revealed row must not
  expand the whole section. Expand only when the target row is not visible.
- Custom Sections, drag/drop ordering and workspace-specific section ordering
  are fork features. The local section order does not rewrite Slack's
  server-side section chain; a reset action restores default order.
- Workspace-specific collapse state, collapsed-unread preferences and section
  sort preferences are persisted with cleanup for deleted custom sections.
- Externals stay discoverable beyond the relevance window and keep their
  established placement; muted conversations show the bell-off indicator while
  important DM unread/mention badges remain visible.
- Drafts remain in upstream's fixed position below VIP unreads and are not
  draggable or part of manual order.
- Adopt upstream's keyed collapse persistence, unread-only scopes,
  DMs/External-first setting and manual-order reset path. An explicit manual
  workspace order takes precedence over the upstream order setting.

**Evidence:** `src/app/screens/shell/sidebar.cpp`,
`sidebar_model.cpp`, `tests/app/screens/shell/test_sidebar_model.cpp`,
`test_shell.cpp`.

### 2.3 Message actions, menus and hover toolbar

**Decision.** Preserve MSGA's message menu grouping, ordering, placement,
selected-text copy behavior and hover toolbar actions/layout. Adopt compatible
upstream actions (Reply in thread, Mark unread, Save for later, Copy link,
Forward, file reactions, message selection/keyboard support) into that
structure.

**Must stay true:** No duplicate menu entries, no restored Ask-agent/agent
branch entries, no nested "Reply in thread" on a reply, and no removal of
**Summarize down**. Menu expectations are behavior tests, not permission to
revert to an obsolete implementation detail.

**Evidence:** `src/app/screens/messages/message_list.cpp`,
`rows.cpp`, `src/app/screens/shell/context_menus.cpp`,
`tests/app/screens/messages/test_messages.cpp`.

### 2.4 Settings information architecture and applying changes

**Decision.** MSGA uses its existing settings pages: **General** (renamed from
upstream's System), **Appearance**, **Notifications**, **AI assistance**,
**Storage**, **About** (including Version & Updates and Diagnostics/App
memory). Ordinary settings apply immediately; explicit Save buttons remain only
where an operation needs confirmation/restart (Slack app credentials, custom
editor actions such as API provider setup).

**Must stay true:** Upstream settings capabilities (attention, notification
popups, badge/rail dots, start in tray, downloads folder, language tables,
appearance) are added to the appropriate MSGA page without restoring removed
agent/voice fields. User-facing guidance (README/SETUP_SLACK/credentials help)
says **Settings → General**, not upstream's old System page. Settings writes
remain background-serialized with teardown lifetime guards.

**Evidence:** `src/app/screens/settings/`, `src/app/screens/shell/settings.*`,
`tests/app/screens/settings/test_settings.cpp`,
`test_settings_model.cpp`.

### 2.5 UI and code font families

**Decision.** MSGA keeps two editable font fields (**Font family** and
**Code font family**) persisted as `fontFamily`/`monoFamily`. The list is the
installed non-colour families including monospace/CJK faces (wider than
upstream's single UI-only candidate list). Exact user casing is preserved, an
unavailable family shows an inline warning and falls back safely, and changes
apply before views/layouts are created on the next launch. Loading an existing
settings file falls back to upstream's `uiFont` key when `fontFamily` is absent.

**Follow upstream freely:** the `text::uiFamilies()`/`text::defaultUiFamily()`/
`text::setUiFamily()` API naming, font cache/default-family internals and
matching rules. The fork extension is `text::setMonoFamily()`. Do not adopt
upstream's single App-font dropdown or live restyle as part of an ordinary
sync; that would change a documented MSGA setting behavior.

**Retirement condition:** revisit only if MSGA decides to drop code-font
selection or restart-only application.

**Evidence:** `src/text/fonts.cpp`, `src/text/text.h`,
`src/app/screens/settings/settings_dialog.cpp`,
`tests/text/text_tests.cpp`, `tests/app/screens/settings/test_settings.cpp`.

### 2.6 Linux desktop integration

**Decision.** Preserve fork-specific desktop polish: auto-hiding overlay
scrollbars (including sidebar), Wayland window rounding/themed shadow,
`QT_WAYLAND_DISABLE_WINDOWDECORATION=1` title-strip handling, single `msga`
component under Linux XDG data/cache/config directories, hardened desktop-entry
path escaping and `Icon=msga` (theme icon rather than an absolute path).

**Must stay true:** Linux data/cache paths use `.../msga`, not upstream's
`msga/MSGA`; desktop entry arguments escape quotes/backslashes/percent signs
and preserve `%u`. The XDG path change is not auto-migrated from the old
layout (documented in `identity.h`).

**Evidence:** `src/app/identity.cpp`, `src/app/screens/shell/desktop_entry.cpp`,
`src/plat/src/wayland/`, `tests/app/screens/shell/test_identity.cpp`,
`docs/DESKTOP_UX_SMOKE.md`.

## 3. Search, links and navigation

### 3.1 Unified QuickSwitcher search

**Decision.** `Ctrl/Cmd+K` searches globally and `Ctrl/Cmd+F` starts scoped to
the current conversation, both in the single unified QuickSwitcher popup.
Conversation/person suggestions and message results share that compact popup;
message search uses Slack `search.messages` with Slack's cursor pagination
per workspace, loads more as the message list scrolls, retries the exact failed
cursor, rejects stale generations, and supports Slack search operators and
scoped search. It is not a full search center, local index or file-content
search.

**Must stay true:**

- Upstream's separate `MessageSearch` overlay stays removed; do not maintain
  two search UIs.
- Backend API remains a server-backed paged search contract
  (`Backend::searchPage` with cursor and optional conversation scope), not a
  second local message database.
- Keep the compact popup design, highlighted previews and MSGA's conversation
  scope chip. Adopt compatible backend search fixes/security/UI semantics into
  QuickSwitcher rather than restoring upstream's overlay.

**Retirement condition:** only an explicit UX decision to adopt upstream's
separate search panel; otherwise preserve this stronger unified search.

**Evidence:** `src/app/screens/shell/quick_switcher.cpp`,
`src/app/model/backend.h`, `src/app/slack/slack_actions.cpp`,
`tests/app/screens/shell/test_shell.cpp`,
`tests/app/core/test_slack_features.cpp`.

### 3.2 Slack/MSGA links and permalink navigation

**Decision.** Accept Slack HTTPS message permalinks, `msga://` aliases for the
same routes, `msga://thread/<channel>/<ts>`, and Slack native
`open`/`channel`/`user`/`app`/`file`/`share-file` routes under
`slack://` and `msga://`. Use upstream's
`shell::parseSlackDeepLink`/desktop URI implementation as the base, with MSGA's
`msga://` alias translation and stricter permalink parser.

**Must stay true:**

- `mrkdwn::parseMessageLink` accepts only HTTPS Slack workspace hosts, valid
  Slack ids/timestamps, at most one `thread_ts` and `cid`, and matching
  percent-encoding; unknown query parameters are ignored rather than breaking
  a valid destination. No userinfo or non-default ports.
- Navigation waits for the named workspace during startup, loads cached/remote
  history and thread replies in order, opens the exact root/reply, highlights
  the target, rechecks after cache refresh and keeps the destination through
  Retry/focus/recovery until a newer link or manual navigation supersedes it.
- Direct message jumps (links, search hits) page back without a confirmation
  dialog and fall back to `loadMessage` for an isolated old message; jumps to
  a thread root retain the bounded look-back confirmation.
- Do not register MSGA as the default handler for every HTTPS link.

**Evidence:** `src/app/screens/shell/slack_deep_link.cpp`,
`src/app/mrkdwn/mrkdwn.cpp`, `src/app/screens/shell/shell.cpp`,
`tests/app/core/test_mrkdwn.cpp`, `tests/app/screens/shell/test_shell.cpp`,
`docs/REFRESH_NAVIGATION_SMOKE.md`.

### 3.3 Keyboard navigation and shortcuts

**Decision.** Keep MSGA's shortcut set and labels, including
`Alt+Shift+Up/Down` unread navigation through the shared sidebar navigation
path (including unread rows in collapsed sections), `Ctrl/Cmd+J` jump to first
unread message, `Ctrl/Cmd+F` scoped search, `Ctrl/Cmd+Shift+A` save, and the
close-panel shortcut. Adopt upstream's compatible navigation additions
(`Alt+Up/Down` sidebar rows, pane focus/Tab navigation, message list
selection/Arrow/Enter/Shift+F10, workspace `Ctrl/Cmd+1..9`, Threads shortcut)
into MSGA's focus model.

**Must stay true:** No duplicate conflicting bindings, no restored shortcuts
for removed agent prompt history, voice input, idle-session removal or Ask
agent, and no help-panel duplication.

**Evidence:** `src/app/screens/shell/shortcuts.cpp`,
`src/app/screens/shell/shell.cpp`,
`tests/app/screens/shell/test_shortcuts.cpp`.

## 4. Messages, threads, read state and notifications

### 4.1 Thread broadcasts and Threads feed

**Decision.** MSGA keeps one logical copy of a thread broadcast in the Store:
authoritative thread replies and channel copies are reconciled instead of
maintaining conflicting duplicates. Preserve the fork's broadcast
creation/edit/delete/refresh semantics and the compact fixed-card menu on the
Threads page (Activity/Saved use the full message menu). Adopt upstream
follow/unfollow, thread mentions, unread filter/Mark all read and thread view
actions.

**Must stay true:** No duplicate broadcast rows or lost channel/thread
context; older broadcast replies remain reachable in their thread until
channel history reaches them; deleted/updated broadcast reconciliation remains
bounded and retry-safe.

**Evidence:** `src/app/model/store.cpp`, `src/app/slack/slack_realtime.cpp`,
`src/app/screens/shell/threads_page.cpp`,
`tests/app/core/test_slack_realtime.cpp`,
`tests/app/screens/messages/test_messages.cpp`.

### 4.2 Read/unread, DND and badge rules

**Decision.** Unread is data state; notification delivery and badge/highlight
are separate policy outputs. Preserve the Slack-parity rules established by
MSGA's notification/unread audit:

- Mute/DND pauses notification delivery, not unread state; muted DMs/mentions
  still produce important badges/highlights and muted channels keep mention
  counts.
- `client.counts` exact/lower-bound semantics, local Mark-unread epochs and
  optimistic holds protect local reads from stale server snapshots.
- Threads auto-read only while focused and the newest reply is visible; thread
  read floors apply consistently to notifications, counts and live inject.
- DM/group-DM unread reconcile after remote reads; thread-only unread feeds
  workspace/tray/app badges without double counting.
- Activity/Saved/Threads actions preserve their read/rollback semantics.

**Evidence:** `docs/ARCHITECTURE.md`, `src/app/screens/shell/shell_notify.cpp`, `shell.cpp`,
`src/app/model/store.cpp`, `tests/app/core/test_slack_read.cpp`,
`tests/app/screens/shell/test_shell.cpp`.

### 4.3 Outgoing message and upload reliability

**Decision.** Preserve MSGA's stronger failed-message lifecycle:

- Failed outgoing messages remain visible with original content, files,
  error/recovery actions and backend retry; only definite rejections are
  retriable.
- Unconfirmed deliveries become **Uncertain** and are never auto-resent;
  pending/uncertain/failed sends survive restart and reconcile via
  `client_msg_id`/idempotency keys. History/thread/cache reconciliation and
  missing-message sweeps never treat local failed/uncertain copies as
  server-deleted, and a refused Mark-unread write releases its local guard
  instead of blocking later authoritative reads.
- Upload progress, partial failures and retry/failure state remain available;
  MSGA presents upload progress in the sidebar footer task list
  (`model::jobs`) while running and failed/uncertain state on the message in
  the timeline, rather than restoring upstream's agent-coupled header job UI.
  The Backend upload-stop API may remain for backend parity, but no separate
  header job popover is required.

**Follow upstream freely:** transport retries, upload protocol, cancellation
plumbing and failure messages, provided failed/uncertain semantics stay.

**Evidence:** `src/app/model/upload_jobs.*`, `src/app/slack/slack_actions.cpp`,
`src/app/mattermost/backend.cpp`, `tests/app/core/test_slack_write.cpp`,
`tests/app/screens/shell/test_shell.cpp`.

### 4.4 Notification persistence, lifecycle and click routing

**Decision.** Preserve MSGA's notification persistence, deduplication,
retention, click-route recording/replay and independent huddle/reminder
lifecycles. Adopt compatible upstream notification behavior: read-state
withdrawal for ordinary message notifications, optional pop-ups, notify once
until read, keep-in-place, attention setting and app/rail badge levels.

**Must stay true:** Withdrawing a message notification on read must not end a
huddle or reminder notification lifecycle; reading/loading history or opening a
permalink must not replay a desktop notification; persisted click routes
survive NotificationClosed, cold start and roster loading; no watched-thread or
agent notification hooks return.

**Evidence:** `src/app/screens/shell/shell_notify.cpp`, `shell_notify_model.*`,
`tests/app/screens/shell/test_shell.cpp`.

### 4.5 Realtime presence, DND and typing

**Decision.** Keep MSGA's RTM presence/typing extension: `user_typing` frames
show typing indicators with expiry leases and outgoing typing sends are
rate-limited; active/paused presence and DND status are richer than upstream.
Session sign-in still uses polling for message delivery; the RTM connection is
for presence/typing/workflow behavior, not a replacement message transport.

**Must stay true:** Presence/typing callbacks clear on disconnect/teardown;
no agent "thinking" typing state or agent notification branches return; adopt
upstream presence-link, status, Slack Connect presence and message-frame poll
improvements.

**Evidence:** `src/app/slack/rtm_presence.*`, `slack_realtime.cpp`,
`src/app/screens/shell/typing_indicator.*`,
`tests/app/core/test_slack_realtime.cpp`.

## 5. Data, cache, security and reliability

### 5.1 Workspace isolation and asynchronous lifetimes

**Decision.** Keep the documented ownership contracts in
`docs/ARCHITECTURE.md#asynchronous-lifetime-contracts`: Store is the single
workspace data owner; Accounts/BackendSlot/StoreSlot isolate workspaces;
posted callbacks carry lifetime tokens (`postWhileAlive`); requests/timers use
owner cancellation; background workers own data and never touch UI objects;
cache/notification writes are serialized so stale workers cannot overwrite
newer snapshots; teardown order is explicit.

**Follow upstream freely:** internals/refactors that preserve those contracts.
New async code must add regression coverage for stale-result and destruction
paths.

**Evidence:** `docs/ARCHITECTURE.md`, `src/app/model/`,
`src/app/screens/shell/accounts.cpp`, `tests/app/core/`,
`tests/app/screens/shell/`.

### 5.2 Cache compatibility and offline state

**Decision.** Preserve MSGA's extended workspace cache fields and recovery
behavior: backward-compatible trailing optional fields, retry failed writes on
flush/close, newer-write-wins content hashing, `close(false)` discards queued
writes, offline/expired workspace attachment, empty-conversation persistence,
Saved/reminder optimistic state. Adopt upstream's cache identity
(`workspace.json`) and compatible new cache fields. Cache records keep the
upstream-compatible prefix with MSGA fields appended; the reader also accepts
old upstream and earlier fork positional layouts (including `broadcastRoot`
conversion) without a version-bump data loss. A legacy cache without
`savedServer` uses its saved list as the server baseline so the first
`saved.list` clears items removed elsewhere; newer caches keep optimistic
local entries separate from that baseline. Reading is one-way compatible:
older MSGA builds cannot read the new appended layout, so downgrading requires
clearing the workspace cache. Keep the stricter Linux
`isOurDir` check (no symlinks, owner-only mode, writable/accessible).

**Evidence:** `src/app/cache/workspace_cache.cpp`,
`src/app/screens/shell/accounts.cpp`,
`src/plat/src/freedesktop/instance.cpp`,
`tests/app/core/test_slack_cache.cpp`.

### 5.3 History retention profile

**Decision.** Preserve MSGA's process-wide soft message-history budget with
Compact/Balanced/Generous profiles (16/12, 32/24, 64/48 MiB, 75% low-water),
viewport-anchor preservation and protection of unread/pinned/saved/pending/
open-thread content. Upstream's fixed-threshold idle-history trimming is not
wired over this model.

**Evidence:** `src/app/screens/shell/settings.h` (`messageHistoryBudget`),
`src/app/model/store.cpp`, `tests/app/core/test_store.cpp`,
`test_mem_stats.cpp`.

### 5.4 Download credential boundary

**Decision.** Keep MSGA's stronger credential boundary: file downloads send
Slack authentication only to Slack-owned hosts (and Mattermost credentials
only to their server), never blindly to arbitrary API-origin/CDN URLs. Do not
import an upstream helper that sends credentials to a non-Slack API origin just
because the URL came from an API response.

**Evidence:** `src/app/slack/slack_actions.cpp`, `tests/app/core/test_slack*`,
`src/app/screens/messages/message_list.cpp`.

## 6. Platform, networking and releases

### 6.1 Linux proxy support

**Decision.** Preserve the fork's Linux proxy implementation and documented
precedence: environment variables (`https_proxy`, `http_proxy`,
`all_proxy`, `no_proxy`, lowercase first), then GNOME GSettings manual/none;
HTTP forward proxy for HTTP/WS, CONNECT for HTTPS/WSS, SOCKS5/SOCKS5H
tunneling; PAC/WPAD and proxy authentication are unsupported and report an
observable error; never silently fall back to direct when a proxy was selected.
Other platforms keep native OS proxy handling.

**Evidence:** `src/net/posix/proxy.*`, `src/net/posix/`, `tests/net/test_net.cpp`,
`README.md#network-proxy-on-linux`.

### 6.2 Windows, Flatpak and packaging boundaries

**Decision.** Fork releases are Linux x86_64 (Ubuntu 24.04 dynamic) and Windows
x86_64 (MinGW portable static executable, no installer). Keep local Flatpak
build files/runtime support and upstream portability fixes, but fork does not
publish upstream macOS packages, signed Flatpak repository, Homebrew cask,
FlatPark packaging or upstream release scripts. Upstream's optional
LTO/Clang Windows tooling may be adopted when compatible, but fork CI remains
the release authority.

**Evidence:** `.github/workflows/ci.yml`, `.github/workflows/release.yml`,
`scripts/release.*`, `packaging/flatpak/`, `README.md#releases`.

### 6.3 Versioning, CI and release contract

**Decision.** `MSGA_VERSION` in `version.cmake` follows upstream's integer
application/runtime compatibility version (currently 55); do not change it to
publish a fork release. Fork GitHub Release tags use an independent manual
SemVer sequence. `MSGA_SELF_UPDATE` stays OFF by default and in CI/release/Nix
builds; never import upstream release automation that can replace fork builds.

**Must stay true:**

- Releases are manually dispatched on `dev` and reuse production artifacts
  from a successful push-triggered CI run for the exact selected commit; validate
  workflow path, repository, branch, SHA and checksums; never publish preview
  artifacts or rebuild silently.
- CI keeps GCC tests/build + Linux production artifact, Clang compile (and
  tests on dev pushes), Multibackend build/filtered tests, Windows MinGW
  static release validation (including font/runtime DLL import checks) +
  Multibackend compile, and memory ASan/LSan + scheduled soak validation.
  Keep workflow files, README CI/release docs, portable workflow scripts and
  release-provenance tests in sync; do not hardcode a stale job list in the
  sync Skill.
- Upstream updates are merged through real merge commits with upstream
  ancestry preserved; no automated upstream-sync workflow writes to `dev`.

**Evidence:** `version.cmake`, `.github/workflows/`,
`tests/workflows/test-release-provenance.sh`, `README.md#maintaining-this-fork`.

## 7. Temporary and historical differences

These are technical/historical differences, not permanent product decisions:

- The temporary pre-settings importer and old-instance handoff were removed in
  favor of upstream's cleanup (§1.3).
- Fork-specific duplicate Slack URL parsers were retired in favor of upstream's
  `shell::parseSlackDeepLink` plus the `msga://` alias (§3.2).
- Upstream's separate `MessageSearch` overlay is intentionally removed in
  favor of QuickSwitcher search (§3.1); upstream files stay deleted.
- `BrowseList` was extracted from upstream's agent-coupled session dialogs so
  Slack channel/people pickers build without Claude code.
- The retained summary/LLM client carries no removed agent or voice code;
  custom server URL normalization stays in upstream's `llm/wire` module.
- Upload background-job rings/header popovers are not restored; progress
  lives in the footer task list and failed/uncertain state in the message
  timeline (§4.3).
- FlatPark/upstream release scripts and packaging were intentionally not
  imported (§6.2).
- Internal font API names follow upstream while MSGA keeps its broader two-font
  product behavior (§2.5).

## 8. Verification map

Before considering a sync or convergence change complete, run the relevant
risk-based checks from the Skill. High-value automated anchors:

- Full Linux GCC and Clang builds/CTest; Multibackend build with Mattermost
  tests; `MSGA_MOBILE=ON` `mobile_tests`; i18n `check`/generated catalog
  consistency.
- Product behavior suites: `shell_tests`, `test_shortcuts`, `settings_tests`,
  `messages_tests`, `core_slack_read`, `core_slack_realtime`,
  `core_slack_write`, `core_slack_cache`, `core_slack_features`,
  `text_ui_family`/`text_ui_font_family`/`text_mono_font_family`,
  `identity_tests`, `test-release-provenance.sh`, dependency/license checks.
- Manual/platform checks where automation cannot cover them:
  `docs/REFRESH_NAVIGATION_SMOKE.md`, `docs/DESKTOP_UX_SMOKE.md`, real
  Wayland/Windows/macOS desktop runs, actual Slack workspace links and
  notifications.
