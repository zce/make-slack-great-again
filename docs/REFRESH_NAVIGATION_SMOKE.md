# Refresh, connectivity and deep-link smoke test

Automated tests exercise URL parsing, navigation, the headless UI and startup
against a local Slack server. Browser handoff, the desktop's registered handler
and a real Slack session need separate checks.

## Message permalink scenarios

Success means the **exact message row** is visible and briefly highlighted in the
right workspace, conversation and (for a reply) thread. Check again after history,
thread and cache refreshes finish. A date divider, the parent alone or the channel
opened at the bottom does not count. Loading old history must not replay notifications.

Use two signed-in workspaces A and B. Record a root, two replies in different parts
of a long thread and an older channel message. Include a thread whose parent predates
the cached channel history. Substitute real values for these synthetic examples:

```sh
msga 'https://fixture-2.slack.com/archives/C0THREAD/p1797900000654321?thread_ts=1797400000.123456'
msga 'slack://channel?team=TSECOND&id=C0THREAD&message=1797900000.654321&thread_ts=1797400000.123456'
```

Both name reply `1797900000.654321` in thread `1797400000.123456`. The channel in
the path suffices; adding `&cid=C0THREAD` must give the same result.

### Entry and destination matrix

Run root and reply cases for each launch state. The last column identifies the
relevant automated suite or manual check. Desktop checks require the actual launcher.

| Case | Variants | Expected result | Check |
| --- | --- | --- | --- |
| External delivery | Browser → desktop handler; direct HTTPS argument; `slack://channel`; `msga://channel` and `msga://<host>/archives` | One navigation per activation. Compare the actual transferred timestamps with the direct URL. | Desktop |
| Cold launch | Empty cache or previous chat restored; start in tray on/off | Window opens. Explicit target wins over the saved chat, unread boundary and first layout. | `workspace_loading_tests`, `messages_anchoring`, desktop |
| During startup | Target connecting, queued behind another workspace, or ready first; A expired (Slack or Mattermost), B valid; same channel ID in A and B; renamed workspace | Wait for the named workspace and use its authenticated host. Unrelated connections and automatic restoration cannot redirect the request. | `workspace_loading_tests`, `shell_tests` |
| Running | Foreground, minimized, hidden in tray; same or different channel, workspace or thread; narrow or wide window | Restore the window, switch as needed and reveal the row. Repeat after scrolling away. | `shell_tests`, desktop |
| Current view | Messages, Files, Canvas, Activity, Threads, Saved, inline or full-width thread; mobile channel list after Back | Reveal Messages or the requested thread, including a link back to the same conversation; preserve drafts. | `shell_tests`, `shortcut_tests`, `mobile_tests`, desktop |
| Source | Plain and labelled in-app links, chips, forwarded cards, search, Saved, notifications | The same coordinates lead to the same row. | `shell_tests`, `messages_actions`, `messages_blocks` |
| URL | Workspace host, team, `app.slack.com/client/<team>/<channel>/p…`, extra parameters, escaped timestamps, optional `cid` | Respect microseconds. A thread-only native route opens the root; an HTTPS root with its own `thread_ts` is a channel target. | `core_mrkdwn`, `shell_tests` |
| Conversation | Public or private member channel, Slack Connect, DM, group DM, hidden sidebar row | Use the ID in the selected workspace. Never join a channel implicitly. | `shell_tests`, desktop |
| Channel history | Visible, off screen, empty first page, several pages back, request in flight | Page backwards contiguously. Stop on exhaustion, failure or a stationary boundary. An isolated old post found by timestamp opens in the thread viewer. | `messages_loading`, `shell_tests` |
| Cache replacement | The latest server page overlaps the cache, or starts after its newest post; channel and thread requests finish in either order | Keep the open thread available. An older broadcast must not move the paging boundary: scroll up and verify a post between that reply and the new page, then the broadcast itself. | `core_slack_cache`, `workspace_loading_tests` |
| Thread history | Both cached, root only, reply only, neither cached, partial thread, later page, broadcast | Load by parent timestamp and locate by reply timestamp. Fill gaps around a cached reply without losing it. A broadcast without thread metadata can use its channel row. | `core_slack_read`, `messages_loading`, `workspace_loading_tests`, `shell_tests` |
| Reply pagination | Cursor, `has_more` without a cursor, failed or repeated page | Follow the cursor when supplied, otherwise advance the exclusive `oldest` timestamp. A stalled time boundary, failed page or the 400-page safety limit must preserve previously loaded replies and report failure. | `core_slack_read`, `workspace_loading_tests` |
| Missing thread hint | Cached reply or server lookup by message timestamp | Use the actual parent when known. Never substitute a nearby message. | `shell_tests` |
| Interleaving | Rapid A → B links in the same thread, Ctrl+J, scroll away from a cached row, close during load, late success/failure | Most recent explicit navigation wins. An older answer cannot remove the newer reply or undo an edit. No later flash, jump or stale error for a cancelled request. | `core_slack_read`, `shell_tests`, `shortcut_tests`, `messages_loading` |
| Connectivity | Slow account, delayed pages, offline then reconnect, throttling, failed page and retry | Retry retains the target across keyboard focus changes. If a poll replaces the empty channel error with messages, resume the link automatically. On refresh failure keep cached content readable. | `workspace_loading_tests`, `core_slack_read`, `messages_loading`, desktop |
| Unavailable | Deleted message, missing reply/root, unknown or ambiguous workspace, expired session, conversation absent from the roster, nonmember channel | Error, reconnect state or browser fallback. Never open another workspace or re-launch a custom URI in a loop. | `shell_tests`, `expired_workspace_tests`, desktop |
| Invalid input | Wrong host, conflicting `cid`, malformed timestamps, duplicate `thread_ts` or `cid` in an archives URL | Reject malformed permalinks without jumping to another message. | `core_mrkdwn`, `shell_tests` |

### Repeatable checks

With `MSGA_BUILD_TESTS=ON` and Python 3 available, run from the build directory:

```sh
ctest --output-on-failure -R '^(core_mrkdwn|core_slack_read|core_slack_cache|core_slack_features|core_slack_write|messages_loading|messages_anchoring|shell_tests|shortcut_tests|mobile_tests|workspace_loading_tests|expired_workspace_tests)$'
```

The startup tests pass the URL to the shell before the first frame, load a
second page of replies and check both the exact row and its highlight. Another
case opens a cached post, holds the latest history page until the first jump,
then verifies the same post after cache replacement. Repeat the older broadcast
check after opening Threads and after a refused delete. If a new mention appears
in the thread count before the reply is available, expect one notification when
the reply arrives and none for earlier mentions.

### Desktop acceptance

1. Fully quit MSGA. Open an uncached multi-page reply in B while A is the saved
   workspace. Repeat with B saved and a different last chat, then from the tray and
   while the first launch is still connecting.
2. Pass the quoted HTTPS argument directly, then open the same target through the
   browser and both custom schemes. Check single-instance forwarding, activation,
   position and highlight. On Linux, repeat a second activation while the desktop
   entry is still being installed. A browser may hand off a different URI; MSGA
   only sees what the launcher forwards.
3. While one reply loads, request another, then switch channels manually. Repeat
   while offline and reconnect. Verify no old destination takes over.
4. Repeat with an inaccessible target and an expired session. Check the error or
   browser destination and verify there is no implicit join or repeated launch.

On Linux, `gio mime x-scheme-handler/slack` and `gio mime x-scheme-handler/msga`
report the selected applications. With MSGA selected, use `gio open` on each
quoted custom URI to exercise the desktop handoff separately from the browser.
If the browser transfers only a channel ID, the app can open that channel but
cannot identify a message. If it transfers only `thread_ts`, check the parent.
An exact reply needs its own timestamp.

Record platform, route, launch/cache state, transferred parameter names, which view
opened, whether the exact row stayed visible, and any error. Omit private workspace
names, message bodies, tokens and cookies from reports.

## Overview refresh and connectivity

1. Open Activity, Threads, Saved messages and Scheduled messages. Click the titlebar refresh; confirm new content appears without page layout changes.
2. Throttle the network; double-click Refresh. Confirm one request in flight and the icon returning to normal after success/failure.
3. Populate Activity/Threads, then disconnect. Refresh and confirm existing cards remain, an in-page error plus Retry is visible, and Retry succeeds once connectivity returns.
4. Switch overview tabs while a request is in flight. Confirm the prior response cannot overwrite the current tab. Switch workspaces while a request is in flight and confirm old workspace data never appears.
5. Disconnect the OS network and verify Offline; restore and verify it disappears. For Socket Mode, drop the WebSocket, verify Reconnecting after an established connection, then verify recovery. A single failed HTTP API request must not show Offline.
6. Confirm drafts remain editable while offline, no new recurring network requests are introduced, and socket reconnection still follows the existing backoff logic.

CI jobs GCC / Clang / CTest and Linux Preview are independent of these live checks. Do not interpret parser or headless tests as browser/desktop E2E coverage.
