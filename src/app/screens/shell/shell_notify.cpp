// The shell's desktop notifications: new messages (maybeNotify with its
// gates, waiting for the people named to resolve), huddles starting
// (huddleChanged) and message reminders going off (notifyReminderDue).
// Notification deduplication and its persisted click routes live here too.
// Shell members kept apart from shell.cpp; the clicks are handleAppEvent's.
#include "app/media/sounds.h"
#include "app/model/jobs.h"
#include "app/screens/common/message_rules.h"
#include "app/screens/common/message_text.h"
#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/message_list_model.h"
#endif
#include "base/i18n.h"
#include "base/file.h"
#include "base/json.h"
#include "base/log.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "screens/shell/header.h"
#include "screens/shell/shell.h"
#include "screens/shell/shell_dialogs.h"
#include "screens/shell/shell_notify_model.h"
#include "screens/shell/standin.h"

#include <algorithm>
#include <mutex>
#include <utility>

using i18n::tr;
using model::ConvRef;
using model::kNoConv;
using model::kNoUser;
using model::Ts;

namespace shell {

namespace {

constexpr int    kNotifyResolveStep  = 150; // ms between tries to resolve names
constexpr int    kNotifyResolveTries = 10;
constexpr size_t kMaxBody            = 100;
constexpr int    kNotifyTimeoutMs    = 5000;

// A month unclicked is never going to be clicked, and only the newest
// clicks matter: keeps the file (and _notified) small on a chatty workspace.
constexpr int64_t kNotifyMaxAgeSecs = 30 * 86400;
constexpr size_t  kNotifyMaxEntries = 500;

// notifications.json writes land in the order they were asked for: a late
// worker never overwrites a newer file (as settings.cpp does for settings).
std::mutex                                g_notifiedMutex;
std::unordered_map<std::string, uint64_t> g_notifiedWritten;
uint64_t                                  g_notifiedAsked = 0; // UI thread

bool writeNotified(const std::string &path, const std::string &text, uint64_t n) {
    std::lock_guard<std::mutex> lock(g_notifiedMutex);
    uint64_t                   &done = g_notifiedWritten[path];
    if (n <= done)
        return true;
    done = n;
    return file::writeAtomic(path, text, 0600);
}

// Thread read floors are policy memory only: once the map passes this many
// entries (many threads read in one run), the oldest are dropped.
constexpr size_t kMaxThreadReadFloors = 4096;
constexpr size_t kMaxAlertedUnread    = 4096;

std::string threadReadKey(const std::string &key, const std::string &convId, Ts root) {
    return str::concat({key, "\x1F", convId, "\x1F", std::to_string(root)});
}

// The body's cap: 97 characters and "…".
std::string capped(std::string_view s) {
    return utf8::ellipsize(s, kMaxBody, kMaxBody - 3);
}

// The preview: the text, else what the attachments say.
std::string preview(const model::Store &st, const model::Message &m) {
    std::string text(str::trim(screens::plainText(st, m.text)));
    if (!text.empty())
        return text;
    std::string out;
    for (const model::Attachment &a : m.attachments())
        for (const std::string &p : screens::attachmentTexts(st, a))
            out += (out.empty() ? "" : " \xC2\xB7 ") + p;
    return out;
}

// A name for a notification: the display name, else the handle; "Someone"
// for a user not resolved (yet).
std::string personName(const model::Store &st, model::UserRef u) {
    const model::User &x = st.user(u);
    if (u == kNoUser || x.placeholder || x.label().empty())
        return tr("Someone");
    return std::string(x.label());
}

// The author as the chat names it (a bot's own name), else personName.
std::string senderName(const model::Store &st, const model::Message &m) {
    const std::string_view a = screens::authorName(st, m);
    if (!a.empty() && a != st.user(m.user).label())
        return std::string(a); // the bot's name, not the user's
    return personName(st, m.user);
}

// A user id's prefix only (U…, W… on Enterprise Grid), not its full shape.
bool hasUserIdPrefix(std::string_view id) {
    return id.size() > 1 && (id[0] == 'U' || id[0] == 'W');
}

// DND / a notification schedule pauses delivery only: unread state and
// badges keep moving underneath. The self User's dnd flag is maintained by
// the realtime dnd_updated events and the /dnd command.
bool notificationsPaused(const model::Store &st) {
    return st.me != kNoUser && st.user(st.me).dnd;
}

} // namespace

void Shell::loadNotified() {
    // Seed from the clock, not 1, when nothing's persisted yet:
    // - first run: only matters once, every later run resumes from disk.
    // - tests: many Shells share one backend/process; a fixed 1 would
    //   collide with ids an earlier test's Shell already used.
    _nextNotifyId = uint64_t(base::nowMicros());
    if (_notifyPath.empty())
        return;
    std::string    text;
    json::Document d;
    if (!file::readAll(_notifyPath, &text) || !d.parse(std::move(text), nullptr))
        return;
    const json::Value root = d.root();
    if (const int64_t next = root["nextId"].integer(); next > 0)
        _nextNotifyId = uint64_t(next);
    for (const json::Value &e : root["entries"]) {
        Notified n;
        n.key                                  = json::owned(e["key"]);
        n.convId                               = json::owned(e["convId"]);
        n.root                                 = Ts(e["root"].integer());
        n.ts                                   = Ts(e["ts"].integer());
        n.join                                 = json::owned(e["join"]);
        n.postedAt                             = e["postedAt"].integer();
        n.onRead                               = e["onRead"].boolean();
        n.onChannel                            = e["onChannel"].boolean();
        n.sessionExpired                       = e["sessionExpired"].boolean();
        _notified[uint64_t(e["id"].integer())] = std::move(n);
    }
    pruneNotified();
}

void Shell::pruneNotified() {
    const int64_t horizon = base::nowSecs() - kNotifyMaxAgeSecs;
    std::erase_if(_notified, [&](const auto &e) { return e.second.postedAt < horizon; });
    if (_notified.size() > kNotifyMaxEntries) {
        // The newest kNotifyMaxEntries stay; ids grow with time, so the oldest
        // are the smallest.
        std::vector<uint64_t> ids;
        ids.reserve(_notified.size());
        for (const auto &[id, n] : _notified)
            ids.push_back(id);
        const auto cut = ids.end() - ptrdiff_t(kNotifyMaxEntries);
        std::nth_element(ids.begin(), cut, ids.end());
        for (auto it = ids.begin(); it != cut; ++it)
            _notified.erase(*it);
    }
    // A pending click needs its route; pruning one invalidates it.
    std::vector<uint64_t> orphaned;
    for (const auto &[id, p] : _pendingNotifications)
        if (!_notified.count(id))
            orphaned.push_back(id);
    for (const uint64_t id : orphaned)
        dropPendingNotification(id);
}

void Shell::saveNotifiedSoon() {
    if (_notifySaveTimer || _notifyPath.empty())
        return;
    _notifySaveTimer = _ctx.app.addTimer(kStateSaveDelayMs, false, [this] {
        _notifySaveTimer = 0;
        // Built here, written on a worker (in order with every other write).
        model::runInBackground(
            _ctx.app.platform(),
            [path = _notifyPath, text = notifiedFileText(), n = ++g_notifiedAsked] {
                if (!writeNotified(path, text, n))
                    LOG_WARN("shell", "could not save %s", path.c_str());
            },
            [] {}
        );
    });
}

void Shell::saveNotifiedNow() {
    if (_notifySaveTimer)
        _ctx.app.cancelTimer(std::exchange(_notifySaveTimer, 0));
    if (!_notifyPath.empty() && !writeNotified(_notifyPath, notifiedFileText(), ++g_notifiedAsked))
        LOG_WARN("shell", "could not save %s", _notifyPath.c_str());
}

std::string Shell::notifiedFileText() {
    pruneNotified();
    json::Writer w;
    w.beginObject();
    w.key("nextId").value(int64_t(_nextNotifyId));
    w.key("entries").beginArray();
    for (const auto &[id, n] : _notified) {
        if (n.pending)
            continue; // not posted yet; nothing to click after a restart
        w.beginObject();
        w.key("id").value(int64_t(id));
        w.key("key").value(n.key);
        w.key("convId").value(n.convId);
        if (n.root)
            w.key("root").value(int64_t(n.root));
        if (n.ts)
            w.key("ts").value(int64_t(n.ts));
        if (!n.join.empty())
            w.key("join").value(n.join);
        w.key("postedAt").value(n.postedAt);
        if (n.onRead)
            w.key("onRead").value(true);
        if (n.onChannel)
            w.key("onChannel").value(true);
        if (n.sessionExpired)
            w.key("sessionExpired").value(true);
        w.endObject();
    }
    w.endArray();
    w.endObject();
    return w.str();
}

uint64_t Shell::nextNotifyId() {
    // Saved along with the entry it goes to (postNotification), or at quit.
    return _nextNotifyId++;
}

// The workspace's name in front ("Team · …") when it isn't the one on
// screen.
std::string Shell::teamTitle(const model::Store &st, const std::string &key, std::string title) {
    if (key.empty() || (key == _activeKey && _signedIn))
        return title;
    std::string team = st.workspaceName;
    for (const Workspace &w : _workspaces)
        if (w.key == key && !w.name.empty())
            team = w.name;
    return team.empty() ? title : str::concat({team, " \xC2\xB7 ", title});
}

// A picture from the avatar cache (none this time while it downloads; the
// next notification has it), masked into the rounded square on every
// platform. One on disk but not decoded yet is waited for (the worker
// decodes it; never this thread).
void Shell::notificationImage(std::vector<std::string> paths, prim::Fn<void(plat::Image)> fn) {
    std::erase_if(paths, [](const std::string &p) { return p.empty(); });
    if (paths.empty()) {
        fn({});
        return;
    }
    const std::string first = std::move(paths.front());
    paths.erase(paths.begin());
    // Avatars never calls back once gone, and it goes with this Shell.
    _avatars.whenReady(
        first, 64, [this, rest = std::move(paths), fn = std::move(fn)](Avatars::Picture b) mutable {
            if (b && !b->empty())
                fn(roundedNotificationImage(*b));
            else
                notificationImage(std::move(rest), std::move(fn));
        }
    );
}

std::string Shell::workspaceIconFor(const model::Store &st) const {
    return workspaceIcon(_ctx.app.platform(), st.workspaceId, st.workspaceIcon);
}

// The OS notification, where there is a notifier (Windows falls back to a
// tray balloon by itself); 0 = none shown. Callers play the chime either way,
// also for a tray balloon. We pick the id (persisted, never reused -- see
// nextNotifyId), not the backend: a backend only knows about this run.
uint64_t Shell::post(const plat::Notification &n) {
    plat::App &pa = _ctx.app.platform();
    if (!pa.notificationsAvailable())
        return 0;
    const uint64_t id = nextNotifyId();
    return pa.notify(id, n) ? id : 0;
}

void Shell::postNotification(plat::Notification n, std::vector<std::string> pics, Notified where) {
    // Pop-ups off: the sound alone, nothing shown, nothing to click or
    // take back later.
    if (!_settings.notifyPopups) {
        if (_settings.notifySound)
            sounds::play(_ctx.app.platform(), _settings.soundId);
        return;
    }
    n.timeoutMs    = kNotifyTimeoutMs;
    // The chosen sound is ours to play; whether the OS plays its own is
    // sounds.h's call.
    n.silent       = sounds::kSilentNotifications;
    where.postedAt = base::nowSecs();
    plat::App &pa  = _ctx.app.platform();
    // Reserve the id and record the click route before the picture decodes:
    // a message read (or a workspace leaving) during that worker turn must
    // be able to take this notification back before it ever appears.
    const uint64_t id = pa.notificationsAvailable() ? nextNotifyId() : 0;
    if (id) {
        where.pending = true;
        _notified[id] = std::move(where);
    }
    notificationImage(std::move(pics), [this, id, n = std::move(n)](plat::Image img) mutable {
        n.image = std::move(img);
        if (id) {
            const auto it = _notified.find(id);
            if (it == _notified.end())
                return; // read or detached while the picture was on its way
            if (_ctx.app.platform().notify(id, n)) {
                it->second.pending = false;
                saveNotifiedSoon();
            } else {
                _notified.erase(it);
            }
        }
        if (_settings.notifySound)
            sounds::play(_ctx.app.platform(), _settings.soundId);
    });
}

model::NotifyLevel Shell::defaultLevel() const {
    return _settings.notifyLevel == 1 ? model::NotifyLevel::Mentions : model::NotifyLevel::All;
}

// Muted is Nothing, Default follows Settings.
model::NotifyLevel Shell::effectiveLevel(const model::Conversation &c) const {
    return c.effectiveNotify(defaultLevel());
}

// Announce only actual arrivals: live Append/Insert or an Arrived reply
// to an unloaded thread. Historical addPage also emits Append/Insert for UI
// rendering, but must never trigger desktop notifications.
void Shell::messagesArrived(model::Store &st, const std::string &key, const model::Change &ch) {
    if (ch.conv >= st.conversationCount())
        return;
    if (ch.kind == model::ChangeKind::Arrived) {
        if (const model::Message *m = st.arrived())
            maybeNotify(st, key, ch.conv, *m, true);
        return;
    }
    if (!ch.live)
        return;
    if (ch.kind == model::ChangeKind::Insert) {
        if (const model::Message *m = st.findMessage(ch.conv, ch.ts))
            maybeNotify(st, key, ch.conv, *m, true);
        return;
    }
    if (ch.kind != model::ChangeKind::Append)
        return;
    const std::vector<model::Message> *list =
        ch.thread ? st.replies(ch.conv, ch.thread) : &st.conversation(ch.conv).messages;
    if (!list)
        return;
    for (size_t i = list->size() - std::min<size_t>(ch.count, list->size()); i < list->size(); ++i)
        maybeNotify(st, key, ch.conv, (*list)[i], true);
}

// The gates, in order, then the notification.
void Shell::maybeNotify(
    model::Store &st, const std::string &key, ConvRef conv, const model::Message &m, bool allowDefer
) {
    model::Backend &be = backendFor(st);
    if (conv >= st.conversationCount())
        return;
    if (model::tsSecs(m.ts) < be.nowSecs() - kMaxNotifyAgeSecs)
        return; // too old: a backfill, not news
    if (st.workspaceMuted || notificationsPaused(st))
        return;
#ifdef MSGA_HAVE_MESSAGES
    if (screens::isMine(st, m) || m.pending)
#else
    if ((st.me != kNoUser && m.user == st.me) || m.pending)
#endif
        return;
    // System lines (joins, leaves, topic changes) are shown but never
    // announced.
    if (screens::isSystem(m))
        return;
    // On screen: this workspace, this conversation, the window focused.
    if (&st == &_ctx.store() && _signedIn && reading() && conv == _current)
        return;
    const model::Conversation &c = st.conversation(conv);
    // A live delivery may already have been read on another client.
    // A broadcast reply is a channel row too, so the channel cursor covers
    // it; an independent thread reply has its own read cursor.
    const bool channelVisible = !m.isReply() || m.isBroadcast();
    if (channelVisible && m.ts <= c.lastRead)
        return;
    if (!c.member || effectiveLevel(c) == model::NotifyLevel::Nothing)
        return;
    if (c.isDirect() && st.directElsewhere())
        return; // another workspace lists it too, and announces it
    const Ts   root    = m.isReply() ? m.threadTs : 0;
    const bool mention = st.mentionsMe(m.text);
    if (root && st.threadMuted(conv, root) && !mention)
        return;
    // Read on some client: a late event or a deferred name lookup must not
    // alert once the thread cursor has reached this reply.
    if (root && m.ts <= threadReadFloor(key, c.id, root))
        return;
    const bool followed  = root && be.threadFollowed(conv, root);
    const bool important = c.isDirect() || mention || followed;
    if (effectiveLevel(c) != model::NotifyLevel::All && !important)
        return;

    // Settings → Ask for attention: its own switch, so before the
    // notifications' master one. allowDefer: once a message, not again when
    // the names below resolve.
#ifndef __APPLE__ // in the tray there is nothing to flag; a Dock icon stays
    const bool bounce = important && allowDefer && _settings.requestAttention &&
                        !_win.isActive() && !_hidden;
#else
    const bool bounce = important && allowDefer && _settings.requestAttention && !_win.isActive();
#endif

    // Once until read: the first message alerts, the rest wait for the
    // read. Claimed before the names resolve and before requestAttention, so
    // a suppressed repeat neither bounces the window nor notifies. Only when
    // this message has a delivery or attention path: a silent message must
    // not consume the hold. A deferred claim stays provisional until its
    // delivery path really runs; a paused re-entry rolls it back.
    // Huddles own their notification path and keep their behavior.
    const bool canPost = _settings.notifications &&
                         ((_settings.notifyPopups &&
                           _ctx.app.platform().notificationsAvailable()) ||
                          _settings.notifySound);
    const bool claimPath = !m.isHuddle() && (bounce || canPost);
    std::string alertTag;
    if (!m.isHuddle()) {
        if (!_settings.notifyOnceUntilRead) {
            if (_settings.notifications || bounce)
                _alertedUnread.clear();
        } else if (claimPath) {
            alertTag = str::concat({key, "\x1F", c.id, "\x1F", std::to_string(root)});
            const int64_t now = base::nowSecs();
            pruneAlertedUnread(now);
            const auto it       = _alertedUnread.find(alertTag);
            const bool hasEntry = it != _alertedUnread.end();
            // Same claim re-entering (e.g. a deferred re-notify): neither a
            // repeat to suppress nor a new claim to record.
            const bool sameMsg  = hasEntry && it->second.ts == m.ts;
            if (!sameMsg && shouldSuppressRepeatAlert(
                                hasEntry,
                                hasEntry ? it->second.ts : 0,
                                hasEntry ? it->second.at : 0,
                                now,
                                c.lastRead,
                                !channelVisible
                            ))
                return;
            if (!sameMsg) {
                _alertedUnread[alertTag] = {m.ts, now, channelVisible, false};
                if (_alertedUnread.size() > kMaxAlertedUnread)
                    pruneAlertedUnread(now);
            }
        }
    }
    const auto commitAlert = [&] {
        if (alertTag.empty() || !_settings.notifyOnceUntilRead)
            return;
        const auto it = _alertedUnread.find(alertTag);
        if (it != _alertedUnread.end() && it->second.ts == m.ts)
            it->second.delivered = true;
    };
    const auto dropUndeliveredAlert = [&] {
        if (alertTag.empty() || !_settings.notifyOnceUntilRead)
            return;
        const auto it = _alertedUnread.find(alertTag);
        if (it != _alertedUnread.end() && it->second.ts == m.ts && !it->second.delivered)
            _alertedUnread.erase(it);
    };

    if (bounce) {
        _win.native().requestAttention();
        commitAlert();
    }
    // Huddles notify on their own.
    if (!_settings.notifications || m.isHuddle())
        return;

    // The author and raw mentions resolved
    // first (at most ~1.5 s), so the text names people.
    if (allowDefer) {
        std::vector<model::UserRef> pending;
        auto                        want = [&](model::UserRef u) {
            if (u != kNoUser && st.user(u).placeholder && hasUserIdPrefix(st.user(u).id) &&
                std::find(pending.begin(), pending.end(), u) == pending.end())
                pending.push_back(u);
        };
        want(m.user);
        for (size_t i = m.text.find("<@"); i != std::string::npos; i = m.text.find("<@", i + 2)) {
            const size_t end = m.text.find_first_of(">|", i + 2);
            if (end != std::string::npos && m.text[end] == '>') // a labelled one reads fine
                if (const model::UserRef u = st.findUser(m.text.substr(i + 2, end - i - 2));
                    u != kNoUser)
                    want(u);
        }
        if (!pending.empty()) {
            for (model::UserRef u : pending)
                be.resolveUser(u);
            auto copy = std::make_shared<model::Message>(m.clone());
            notifyWhenUsersResolve(&st, key, conv, std::move(copy), std::move(pending), 0);
            return;
        }
    }

    // Settings may have changed while the names were resolving: still no
    // real popup or sound means no delivery and no consumed claim.
    if (!((_settings.notifyPopups && _ctx.app.platform().notificationsAvailable()) ||
          _settings.notifySound)) {
        dropUndeliveredAlert();
        return;
    }
    const std::string  sender = senderName(st, m);
    plat::Notification n;
    std::string        body = preview(st, m);
    if (c.isDirect()) {
        n.title = sender;
    } else {
        n.title = "#" + c.name;
        body    = str::concat({sender, ": ", body});
    }
    n.title = teamTitle(st, key, std::move(n.title));
    n.body  = capped(body);
    // DMs: the author's picture as the chat shows it (else a bot post's
    // own); channels: the workspace's.
    std::vector<std::string> pics;
    if (c.isDirect())
        pics = {screens::authorAvatar(st, m), m.extra ? m.extra->botAvatar : std::string()};
    else
        pics = {workspaceIconFor(st)};
    postNotification(
        std::move(n), std::move(pics), {key, c.id, root, m.ts, {}, 0, true, channelVisible}
    );
    commitAlert();
}

void Shell::pruneAlertedUnread(int64_t now) {
    if (_alertedUnread.empty())
        return;
    std::erase_if(_alertedUnread, [now](const auto &e) {
        return now - e.second.at >= kNotifyOnceExpirySecs;
    });
    if (_alertedUnread.size() <= kMaxAlertedUnread)
        return;
    // Full of live claims: keep the newer half, like the thread floors.
    std::vector<std::pair<int64_t, std::string>> order;
    order.reserve(_alertedUnread.size());
    for (const auto &e : _alertedUnread)
        order.emplace_back(e.second.at, e.first);
    const size_t cut = order.size() / 2;
    std::nth_element(order.begin(), order.begin() + ptrdiff_t(cut), order.end());
    for (size_t i = 0; i < cut; ++i)
        _alertedUnread.erase(order[i].second);
}

void Shell::noteThreadRead(
    const std::string &key, const std::string &convId, Ts root, Ts upTo
) {
    if (!root || !upTo)
        return;
    ThreadReadFloor &f = _threadReadFloors[threadReadKey(key, convId, root)];
    // The cursor can move back when another client marks the thread unread;
    // a late reply past the new cursor is news again.
    f.ts               = upTo;
    f.at               = base::nowSecs();
    if (_threadReadFloors.size() <= kMaxThreadReadFloors)
        return;
    const int64_t horizon = base::nowSecs() - 24 * 3600;
    std::erase_if(_threadReadFloors, [horizon](const auto &e) { return e.second.at < horizon; });
    if (_threadReadFloors.size() <= kMaxThreadReadFloors)
        return;
    // Still full (thousands of threads read within a day): drop the oldest
    // half. A floor only matters for a pending timer or a late event, which
    // are seconds old, so this is well beyond their useful life.
    std::vector<std::pair<int64_t, std::string>> order;
    order.reserve(_threadReadFloors.size());
    for (const auto &e : _threadReadFloors)
        order.emplace_back(e.second.at, e.first);
    const size_t cut = order.size() / 2;
    std::nth_element(order.begin(), order.begin() + ptrdiff_t(cut), order.end());
    for (size_t i = 0; i < cut; ++i)
        _threadReadFloors.erase(order[i].second);
}

Ts Shell::threadReadFloor(const std::string &key, const std::string &convId, Ts root) const {
    if (!root)
        return 0;
    const auto it = _threadReadFloors.find(threadReadKey(key, convId, root));
    return it == _threadReadFloors.end() ? 0 : it->second.ts;
}

// Read on any client: the conversation's top-level messages up to its read
// cursor, or a thread's replies up to ch.ts. Huddles and reminders stay.
void Shell::withdrawRead(const model::Store &st, const std::string &key, const model::Change &ch) {
    if (ch.conv >= st.conversationCount())
        return;
    const model::Conversation &c      = st.conversation(ch.conv);
    const bool                 thread = ch.kind == model::ChangeKind::ThreadRead;
    const Ts                   root   = thread ? ch.thread : 0;
    const Ts                   upTo   = thread ? ch.ts : c.lastRead;
    if (!upTo)
        return;
    // Remember the thread cursor even when there is no notification to take
    // back yet: a delayed live event or a deferred name resolution may arrive
    // after the gate check that preceded this read. A lower ThreadRead is a
    // remote Mark unread: move the floor back but do not treat it as a new
    // read to withdraw notifications.
    bool threadRollback = false;
    if (thread) {
        threadRollback = upTo < threadReadFloor(key, c.id, root);
        noteThreadRead(key, c.id, root, upTo);
        if (threadRollback)
            return;
    }
    // A thread's read lifts its "once until read" hold; a channel read drops
    // its channel-visible claims (top-level and broadcast replies), never a
    // thread-only reply's claim.
    if (!_alertedUnread.empty()) {
        if (thread) {
            const auto it = _alertedUnread.find(
                str::concat({key, "\x1F", c.id, "\x1F", std::to_string(root)})
            );
            if (it != _alertedUnread.end() && isAlertCoveredByRead(it->second.ts, upTo))
                _alertedUnread.erase(it);
        } else {
            const std::string prefix = str::concat({key, "\x1F", c.id, "\x1F"});
            for (auto it = _alertedUnread.begin(); it != _alertedUnread.end();) {
                if (it->first.starts_with(prefix) && it->second.onChannel &&
                    isAlertCoveredByRead(it->second.ts, upTo))
                    it = _alertedUnread.erase(it);
                else
                    ++it;
            }
        }
    }
    if (_notified.empty())
        return;
    std::vector<uint64_t> gone;
    for (const auto &[id, n] : _notified) {
        const bool match = thread ? n.root == root : (n.root == 0 || n.onChannel);
        if (n.onRead && n.ts <= upTo && match && n.convId == c.id && n.key == key)
            gone.push_back(id);
    }
    if (gone.empty())
        return;
    plat::App &pa = _ctx.app.platform();
    for (const uint64_t id : gone) {
        dropPendingNotification(id);
        const auto it = _notified.find(id);
        if (it == _notified.end())
            continue;
        if (!it->second.pending)
            pa.withdrawNotification(id);
        _notified.erase(it);
    }
    saveNotifiedSoon();
}

void Shell::notifyWhenUsersResolve(
    model::Store                   *st,
    const std::string              &key,
    ConvRef                         conv,
    std::shared_ptr<model::Message> m,
    std::vector<model::UserRef>     pending,
    int                             tries
) {
    auto id = std::make_shared<plat::TimerId>(0);
    *id     = _ctx.app.addTimer(
        kNotifyResolveStep,
        false,
        [this, id, st, key, conv, m = std::move(m), pending = std::move(pending), tries]() mutable {
            std::erase(_resolveTimers, *id);
            // The workspace went away meanwhile: nothing to say.
            if (!storeAlive(st) || conv >= st->conversationCount())
                return;
            std::erase_if(pending, [st](model::UserRef u) {
                return u >= st->userCount() || !st->user(u).placeholder;
            });
            if (pending.empty() || tries + 1 >= kNotifyResolveTries) {
                maybeNotify(*st, key, conv, *m, false);
                // The alert may have stopped at a gate (DND, mute, window
                // focus, notifications off): a provisional claim must not
                // silence a later message in the same spot.
                if (!_alertedUnread.empty()) {
                    const Ts          root = m->isReply() ? m->threadTs : 0;
                    const std::string tag  = str::concat(
                        {key, "\x1F", st->conversation(conv).id, "\x1F", std::to_string(root)}
                    );
                    const auto it = _alertedUnread.find(tag);
                    if (it != _alertedUnread.end() && it->second.ts == m->ts &&
                        !it->second.delivered)
                        _alertedUnread.erase(it);
                }
            } else
                notifyWhenUsersResolve(st, key, conv, std::move(m), std::move(pending), tries + 1);
        }
    );
    _resolveTimers.push_back(*id);
}

// Once per huddle start (the conversation's Meta
// with huddleActive), never for one I'm in, a channel's only on "All new
// posts"; the banner covers the open conversation.
void Shell::huddleChanged(model::Store &st, const std::string &key, ConvRef conv) {
    if (conv >= st.conversationCount())
        return;
    const model::Conversation &c = st.conversation(conv);
    if (!c.huddleActive && _notifiedHuddles.empty())
        return; // the usual Meta: nothing to forget (and no tag to make)
    const std::string tag = str::concat({key, "\x1F", c.id});
    if (!c.huddleActive) {
        _notifiedHuddles.erase(tag);
        return;
    }
    if (_notifiedHuddles.count(tag))
        return;
    model::Backend &be = backendFor(st);
    if (notificationsPaused(st) || !shouldNotifyHuddleStart(
                                       c,
                                       effectiveLevel(c),
                                       _settings.notifications,
                                       _settings.notifyHuddles,
                                       st.workspaceMuted,
                                       be.capabilities().huddles,
                                       st.me
                                   ))
        return;
    _notifiedHuddles.insert(tag);
    if (&st == &_ctx.store() && _signedIn && reading() && conv == _current)
        return; // the banner says it
    const auto          &ps      = c.huddleParticipants;
    const model::UserRef starter = ps.empty() ? kNoUser : ps.front();
    const std::string    name    = personName(st, starter);
    plat::Notification   n;
    std::string          pic;
    if (c.isDirect()) {
        n.title = name;
        n.body  = tr("Started a huddle");
        pic     = st.user(starter).avatar;
    } else {
        n.title = "#" + c.name;
        n.body  = i18n::arg(tr("%1 started a huddle"), name);
        pic     = workspaceIconFor(st);
    }
    n.title          = teamTitle(st, key, std::move(n.title));
    n.actions        = {{"join", tr("Join")}};
    std::string join = c.huddleLink.empty() ? huddleJoinUrl(st, conv) : c.huddleLink;
    postNotification(std::move(n), {std::move(pic)}, {key, c.id, 0, 0, std::move(join)});
}

// Only the master switch, DND and workspace mute gate it; the click opens
// the message itself (its thread for a reply) and flashes it. False leaves
// the reminder due in the backend until delivery is possible.
bool Shell::notifyReminderDue(const std::string &key, model::Store &st, ConvRef conv, Ts ts) {
    if (!_settings.notifications || notificationsPaused(st) || st.workspaceMuted)
        return false;
    if (conv >= st.conversationCount())
        return true;
    const model::Store::SavedItem *it = st.findSaved(conv, ts);
    if (!it)
        return true;
    const model::Conversation &c = st.conversation(conv);
    std::string                where;
    if (c.kind == model::ConvKind::Dm) {
        where = personName(st, c.dmUser);
    } else if (c.kind == model::ConvKind::Group) {
        // Its own name, else up to three of the others.
        where = c.localName;
        for (size_t i = 0, n = 0; c.localName.empty() && i < c.members.size() && n < 3; ++i)
            if (c.members[i] != st.me) {
                where += (n++ ? ", " : "") + personName(st, c.members[i]);
                backendFor(st).resolveUser(c.members[i]);
            }
    } else {
        where = "#" + c.name;
    }
    plat::Notification n;
    n.title            = where.empty() ? std::string(tr("Reminder"))
                                       : i18n::arg(tr("Reminder \xE2\x80\x94 %1"), where);
    n.title            = teamTitle(st, key, std::move(n.title));
    std::string author = it->author != kNoUser && !st.user(it->author).placeholder
                             ? std::string(st.user(it->author).label())
                             : it->botName;
    if (it->author != kNoUser && st.user(it->author).placeholder)
        backendFor(st).resolveUser(it->author);
    // The snippet: the text simplified, at most 120 characters.
    std::string snippet = str::simplified(screens::plainText(st, it->text));
    snippet.resize(utf8::prefixBytes(snippet, 120));
    std::string body =
        snippet.empty() ? std::string(tr("You asked to be reminded about a message.")) : snippet;
    if (!author.empty() && !snippet.empty())
        body = str::concat({author, ": ", body});
    n.body = capped(body);
    // The author's picture, a bot's, the DM peer's, the workspace's: the
    // first that has one.
    std::vector<std::string> pics;
    if (it->author != kNoUser)
        pics.push_back(st.user(it->author).avatar);
    pics.push_back(it->botAvatar);
    if (c.kind == model::ConvKind::Dm)
        pics.push_back(st.user(c.dmUser).avatar);
    pics.push_back(workspaceIconFor(st));
    postNotification(std::move(n), std::move(pics), {key, c.id, it->thread, ts, {}});
    return true;
}

} // namespace shell
