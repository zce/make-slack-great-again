// SlackBackend's read side (see slack_backend.h): connect (identity, roster,
// users, emoji, user groups, stars, saved items), history and threads, and
// the polling that stands in for realtime.
//
// A workspace with Socket Mode push (app keys: slack_realtime.cpp) polls
// only as a safety net (hasRealtimePush):
// no roster/counts/threads polls, and a poll that finds a message the
// socket should have pushed re-establishes it. The open-chat cadence is
// 5 s / 60 s (session / app keys — conversations.history is 1/min for unlisted apps).
#include "app/slack/slack_backend.h"

#include "app/cache/workspace_cache.h"
#include "app/model/timers.h"
#include "app/slack/slack_json.h"
#include "base/i18n.h"
#include "base/log.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "net/net.h"
#include "plat/plat.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <tuple>
#include <unordered_set>
#include <utility>
#include "prim/fn.h"
#include "prim/sort.h"

namespace slack {

using model::ConvRef;
using model::kNoConv;
using model::kNoUser;
using model::Ts;
using model::UserRef;

namespace {

// A message the server can be expected to return in history/thread pages.
// Local failed/uncertain copies are kept for recovery and must never be
// treated as server-deleted just because a page does not contain them.
bool serverCopy(const model::Message &m) {
    return !m.pending && m.delivery == model::DeliveryState::Confirmed;
}

// The realtime health check's cadences. The roster reloads every minute
// only where it is the activity source (no client.counts: OAuth, or counts
// given up on); with counts it reloads when a snapshot names a conversation
// the roster lacks (a new DM or channel) or drops a member one (left or
// closed elsewhere), at most every kRosterSoonestGapMs, and otherwise every
// kRosterFallbackGapMs for renames and topics.
constexpr int64_t     kRosterReloadGapMs      = 60'000;
constexpr int64_t     kRosterSoonestGapMs     = 10'000;
constexpr int64_t     kRosterFallbackGapMs    = 15 * 60'000;
constexpr int64_t     kDirectoryGapMs         = 10 * 60'000; // the channel browser's list
constexpr int64_t     kCountsPollGapMs        = 10'000;
constexpr int64_t     kArrivedFgGapMs         = 1'000; // the open chat, socket-triggered
constexpr int64_t     kArrivedCountsGapMs     = 3'000; // client.counts, socket-triggered
constexpr int64_t     kThreadsPollGapMs       = 20'000;
constexpr int64_t     kBackgroundPollGapMs    = 2 * 60'000;
constexpr int64_t     kPresencePollGapMs      = 60'000;
constexpr int64_t     kAwayProbeGapMs         = 5 * 60'000; // a posting "away" author, per user
// The open chat of a session workspace while the window is hidden: client.counts
// still brings it forward the moment it moves (applyActivity).
constexpr int64_t     kHiddenOpenPollGapMs    = 60'000;
constexpr int64_t     kSelfPresenceGapMs      = 60'000; // _selfPresenceTimer
constexpr int64_t     kStarredGapMs           = 5 * 60'000;
constexpr int64_t     kSavedGapMs             = 5 * 60'000; // kRemindersRefreshGapMs
constexpr int64_t     kScheduledGapMs         = 5 * 60'000; // ones scheduled elsewhere
constexpr int64_t     kScheduledSentSlackMs   = 15'000;     // re-list this long after one is due
constexpr int64_t     kUsersRefreshGapMs      = 24 * 60 * 60'000;
// Ended statuses (status_expiration): no request, only the Store's clock.
constexpr int64_t     kStatusSweepGapMs       = 30'000;
// The shell's history budget handles idle retention across attached stores.
// A VIP list edited in another client (no realtime event reaches a session
// workspace): rarely changed, so slower than stars and sections.
constexpr int64_t     kVipsGapMs              = 15 * 60'000;
constexpr int64_t     kLookupRetryTransientMs = 10 * 60'000; // a failed users.info after a 5xx
constexpr int64_t     kDmSweepGapSecs         = 12 * 3600;   // across restarts, via the cache
constexpr int         kOffRosterProbeMs       = 90'000;
constexpr int         kPacedMs                = 1200; // the _infoApi background lane
constexpr int         kPresenceHot = 8, kPresenceRotate = 4;
constexpr int         kMaxDiffPolls = 8, kCountsFailureLimit = 3;
constexpr int         kMaxThreadInjects = 12, kMaxThreadBacklog = 3;
// subscriptions.thread.getTimestamps as the web client asks it; a card of
// that feed shows up to kSubThreadReplies of its replies.
constexpr const char *kSubsForm =
    "mode=all_subscriptions&limit=10&priority_mode=all&fetch_threads_state=false";
constexpr const char *kSubThreadReplies = "10";
// Lost connections and gateway pages: 10 tries back off 0, 1, 2 … 60 s, about
// four minutes in all (bounded, so a long outage surfaces as an error).
constexpr int         kMaxUserReprobes = 20, kMaxTransientRetries = 6, kMaxTransportRetries = 10;
// Slack Connect DM partners: no user_change ever reaches us for them, and
// calendar statuses switch on the hour and half hour. Their profiles are read
// again a minute past each (wall clock), up to this many per pass (the
// longest unread first) on their own budget.
constexpr int         kMaxPartnerReprobes = 50;
constexpr int64_t     kReprobeSlotSecs = 30 * 60, kReprobeSlotLagSecs = 60;
constexpr const char *kHistoryLimit            = "50";
constexpr int64_t     kRateLimitNoticeGapMs    = 15'000;
// A reminder more than a week overdue is marked fired without a
// notification; the alarm sleeps at most 6 h at a time.
constexpr int64_t     kMaxReminderLatenessSecs = 7 * 24 * 3600;
constexpr int64_t     kMaxReminderSleepSecs    = 6 * 3600;
// A paused/unmuted/notifications-off reminder backs off (bounded) rather
// than spinning on its past due time.
constexpr int64_t     kReminderRetryMinMs      = 5'000;
constexpr int64_t     kReminderRetryMaxMs      = 60'000;
// The thread export's backstop: 400 pages × 50 replies is far beyond any
// real thread; past it the cursor is looping.
constexpr int         kMaxThreadPages          = 400;
// Unloaded-thread replies already announced: a redelivered event must not
// bump the root's reply count or announce a second time.
constexpr size_t      kMaxAnnouncedReplies     = 2000;
// Per-thread state kept for the run (followed threads are also persisted):
// past twice this many, the threads with the oldest roots go.
constexpr size_t      kMaxFollowed = 200, kMaxThreadState = 500;

// A user id's prefix only (U…, W… on Enterprise Grid), not its full shape.
bool hasUserIdPrefix(std::string_view id) {
    return id.size() > 1 && (id[0] == 'U' || id[0] == 'W');
}

std::string threadKey(ConvRef c, Ts root) {
    return str::concat({str::number(c), ":", str::number(root)});
}

// threadKey's parts back.
ConvRef keyConv(const std::string &k) {
    return ConvRef(std::atoll(k.c_str()));
}
Ts keyTs(const std::string &k) {
    const size_t colon = k.find(':');
    return colon == std::string::npos ? 0 : Ts(std::atoll(k.c_str() + colon + 1));
}

// The root ts below which thread-keyed state goes so that `keep` of the
// threads remain; 0 while there are no more than 2 × keep.
Ts pruneCut(std::vector<Ts> roots, size_t keep) {
    if (roots.size() <= 2 * keep)
        return 0;
    std::nth_element(roots.begin(), roots.end() - long(keep), roots.end());
    return roots[roots.size() - keep];
}

// A thread-keyed set's or map's key.
const std::string &entryKey(const std::string &k) {
    return k;
}
template <class V>
const std::string &entryKey(const std::pair<const std::string, V> &kv) {
    return kv.first;
}

// Drops the keys of `m`'s threads below pruneCut that `drop` agrees to;
// false while it holds no more than 2 × keep.
template <class C, class Drop>
bool pruneThreads(C &m, size_t keep, Drop drop) {
    if (m.size() <= 2 * keep)
        return false;
    std::vector<Ts> roots;
    roots.reserve(m.size());
    for (const auto &e : m)
        roots.push_back(keyTs(entryKey(e)));
    const Ts cut = pruneCut(std::move(roots), keep);
    std::erase_if(m, [&](const auto &e) { return keyTs(entryKey(e)) < cut && drop(entryKey(e)); });
    return true;
}

} // namespace

struct SlackBackend::Read {
    explicit Read(SlackBackend &b);
    ~Read();

    SlackBackend &b;
    model::Store &s;
    const bool    session;   // xoxc + cookie
    int64_t       speed = 1; // MSGA_SLACK_TEST_SPEEDUP: tests compress every delay

    // ── Plumbing ────────────────────────────────────────────────────────────
    enum class Lane : uint8_t { Normal, Background };
    struct Call {
        std::string      method, form;
        ApiDone          done;
        int              attempt = 0;
        Lane             lane    = Lane::Normal;
        bool             quiet   = false; // a 429 waits without the banner
        prim::Fn<bool()> stale;           // see call()
    };
    model::OneShotTimers                     timers{b._app}; // pending one-shots
    plat::TimerId                            tickTimer = 0;
    std::deque<Call>                         paced;
    // The queued (not yet issued) paced calls by method + form: a repeat
    // joins the queued one instead of costing another request. Deque
    // references survive push_back/pop_front of other elements.
    std::unordered_map<std::string, Call *>  pacedByKey;
    bool                                     pacedBusy     = false;
    // Normal-lane calls not yet answered (in flight, backing off or waiting
    // out a 429): the paced lane holds while any is.
    int                                      normalPending = 0;
    std::unordered_map<std::string, int64_t> readyAt; // per-method 429 cooldown

    int64_t now() const { return base::monotonicMs() * speed; }
    void    later(int64_t ms, prim::Fn<void()> fn);
    void    call(
        std::string      method,
        std::string      form,
        ApiDone          done,
        Lane             lane  = Lane::Normal,
        bool             quiet = false,
        // Background only: asked when the call's turn comes; true drops it
        // (done hears "cancelled") without spending the lane's slot.
        prim::Fn<bool()> stale = nullptr
    );
    void issue(Call c);
    void pumpPaced();
    struct Pager {
        std::string                         method, form, key;
        prim::Fn<void(const json::Value &)> onPage;
        prim::Fn<void(const std::string &)> onDone;
        int                                 maxPages = 0, pages = 0; // 0: no cap
        Ts                                  oldestReply = 0;
        Lane                                lane  = Lane::Normal;
        bool                                quiet = false;
    };
    // maxPages > 0: a backstop against a cursor loop (a server repeating the
    // same next_cursor forever); reaching it fails with "page_limit". quiet:
    // a load nobody waits on, whose 429s only wait (no banner).
    void paginate(
        std::string                         method,
        std::string                         form,
        std::string                         key,
        prim::Fn<void(const json::Value &)> onPage,
        prim::Fn<void(const std::string &)> onDone,
        int                                 maxPages = 0,
        Lane                                lane     = Lane::Normal,
        bool                                quiet    = false
    );
    void        pageFrom(std::shared_ptr<Pager> p, std::string cursor);
    std::string teamForm(std::initializer_list<std::pair<std::string_view, std::string_view>> kv);
    std::string threadsForm(std::string form);
    bool        threadsRefused(const std::string &err, bool sentTeam, bool sentSubs);
    void        applyApiBase(std::string_view workspaceUrl);

    // Both halves of a Grid roster can be retrying independently.
    std::unordered_set<std::string> unreachableBootMethods;

    // ── Connect and the roster ──────────────────────────────────────────────
    Backend::Done connectDone;
    int           connectPending = 0;
    std::string   connectError;
    bool          usersLoaded = false, usersLoading = false, convsLoaded = false, started = false;
    int           conversationsInFlight = 0;
    bool          convListRestricted = false, dmActivitySwept = false;
    bool          directoryLoading = false; // loadChannelDirectory
    int64_t       lastDirectory    = 0;     // now() of its last complete list

    int64_t lastRateNotice = -1; // the rate-limit banner, at most every 15 s
    void    noteRateLimited(const std::string &method, int64_t secs);

    void loadUsers(prim::Fn<void(const std::string &)> done, Lane lane = Lane::Normal);

    void                          startLoads();
    void                          connectSettled();
    void                          mergeUsers(std::vector<model::User> users);
    void                          noteOffRoster(const std::unordered_set<std::string> &inSnapshot);
    void                          loadConversations(prim::Fn<void(const std::string &)> done);
    void loadViaWebClient(
        prim::Fn<void(const std::string &)> done,
        uint64_t                                 markEpochAtStart,
        uint64_t                                 confirmEpochAtStart
    );
    void loadChannelDirectory();
    void applyRoster(
        std::vector<model::Conversation> convs,
        uint64_t                         markEpochAtStart,
        uint64_t                         confirmEpochAtStart
    );
    void                          fixGroupMembers();
    void                          enrichDmActivity();
    // `then` once the list is in (or failed): emoji.add's success waits for it.
    void                          loadEmoji(prim::Fn<void()> then = nullptr);
    void                          loadUsergroups();
    void                          loadCommands();
    std::vector<Backend::Command> serverCommands;     // commands.list (session tokens)
    uint64_t                      commandsRev    = 1; // moves with serverCommands
    bool                          commandsLoaded = false;

    // ── Names (setNamesMode) ────────────────────────────────────────────────
    // Slack's "Names" preference as last read (mapjson::namesOverride /
    // namesDefault); bootDefault: the default came from client.userBoot
    // (Grid: it, not team.prefs.get, is the workspace's). savedNames: the
    // last decided answer (mapjson::realNamesFrom) the cache kept, shown
    // until this run's prefs decide.
    NamesMode namesMode     = NamesMode::Service;
    int       namesOverride = mapjson::kNoPref, namesDefault = mapjson::kNoPref;
    int       savedNames  = mapjson::kNoPref;
    bool      bootDefault = false;
    bool      namesAsked  = false; // loadNames ran
    bool      prefsBusy   = false; // loadNames' users.prefs.get not answered yet
    void      loadNames();
    void      bootNames(const json::Value &boot); // a client.userBoot answer
    void      applyNames();
    // ── VIP (users.prefs.get's vip_users: with Names at connect, then alone) ─
    int64_t   lastVips = 0;
    void      refreshVips();
    // A users.prefs.get answer: the VIP list, then the mutes (epoch: the
    // mute epoch when it was asked).
    void      applyPrefs(const json::Value &prefs, uint64_t epoch);

    // ── Users ───────────────────────────────────────────────────────────────
    std::unordered_set<std::string>          pendingUsers, presenceUnavailable, offRoster;
    bool                                     dndUnavailable = false, dndInFlight = false;
    uint64_t                                 dndEpoch = 0;
    std::unordered_map<std::string, int64_t> probedAt;
    // users.info/bots.info lookups that failed (user_not_found, a deleted or
    // invisible account) or answered no user: not asked again until the
    // stored now() value (a day; 10 min after a transient Slack error), or
    // every 5 s poll of a channel showing their posts would re-request them.
    std::unordered_map<std::string, int64_t> lookupRetryAt;
    SelfPresence                             self;
    int                                      selfPresenceInFlight = 0;
    size_t                                   presenceIdx = 0;
    std::vector<int64_t> awayProbeAt; // by UserRef: now() of the last away-author probe

    // Lookups queued on the paced lane, not issued yet: an interactive ask
    // for one of them goes out at once and the queued one drops.
    std::unordered_set<std::string> slowLookups;

    void fetchUserIfNeeded(UserRef u, Lane lane = Lane::Normal);
    void fetchMissingDmUsers();
    void resolveAuthors(const std::vector<model::Message> &page);
    // `partners`: the half-hourly pass, DM partners too (see
    // kMaxPartnerReprobes); otherwise only the daily refresh.
    void reprobeOffRoster(bool partners = false);
    // round: part of a sweep (pollDmPresence), dropped if the window hides
    // before its turn on the paced lane.
    void requestPresence(UserRef u, bool background, bool round = false);
    void pollDmPresence();
    void pollDnd(const std::vector<UserRef> &users);
    void refreshSelfPresence(prim::Fn<void()> then = {});

    // ── Stars and saved items (server snapshots, diffed) ────────────────────
    bool                                     starsUnavailable = false, starsPrimed = false;
    bool                                     starsInFlight = false, savedInFlight = false;
    std::unordered_set<std::string>          serverStars;
    bool                                     savedUnavailable = false, savedPrimed = false;
    std::unordered_map<std::string, int64_t> serverSaved; // "conv:ts" → due (0 = none)
    // Locally cancelled saved items not yet seen absent from saved.list:
    // keep them removed instead of resurrecting from a stale answer.
    std::unordered_set<std::string>          localUnsaved;
    void                                     refreshStarred();
    void                                     refreshSaved();
    void                                     noteLocalSaved(ConvRef c, Ts ts, bool saved);

    // ── Sidebar sections (users.channelSections.*, session tokens only) ─────
    bool                                         sectionsUnavailable = false;
    int64_t                                      lastSections        = 0;
    int                                          sectionWrites       = 0; // edits in flight
    bool                                         sectionsStale = false;   // a list waits on them
    uint64_t                                     sectionMutationGen  = 0; // edits started
    uint64_t                                     sectionListRequest  = 0; // newest list request
    int                                          sectionListsInFlight = 0;
    // Slack's own sections by type ("channels", "direct_messages",
    // "recent_apps"): where a conversation taken out of its section goes.
    std::unordered_map<std::string, std::string> systemSections;
    struct SectionsRequest {
        uint64_t                             request = 0, gen = 0;
        std::string                          cursor;
        std::vector<mapjson::SectionRecord> records;
    };
    void refreshSections();
    void refreshSectionsPage(std::shared_ptr<SectionsRequest> req);
    void sectionWriteDone(const std::string &err);

    // ── Scheduled messages (the sidebar's "Scheduled messages") ─────────────
    bool     scheduledUnavailable = false, scheduledInFlight = false, scheduledAgain = false;
    int64_t  lastScheduled        = 0;
    uint64_t scheduledWake        = 0; // the due-time re-list armed last
    void     refreshScheduled();

    // ── Message reminders ───────────────────────────────────────────────────
    plat::TimerId reminderTimer = 0;
    struct DeferredReminder {
        int64_t due      = 0;
        int     failures = 0;
        int64_t retryAt  = 0; // now() units when the next attempt is due
    };
    std::unordered_map<std::string, DeferredReminder> reminderDeferred;
    std::unordered_set<std::string>                   reminderAttempting;
    void                                              armReminders();
    void                                              fireDueReminders();
    void announceReminder(ConvRef c, Ts ts, int64_t due);

    // ── Dead conversations: channel_not_found for us —
    // another workspace's over the shared socket, a dead DM. Persisted.
    std::unordered_set<std::string> dead;
    void                            markDead(const std::string &id);
    void                            markAlive(const std::string &id);
    void                            reconcileDead();

    // ── DMs and group DMs closed here ("Close conversation"), with when (as
    // a message ts: nothing older reopens one). Slack's listings still carry
    // a closed one, so a reload keeps it off the list until something newer
    // comes. Persisted.
    std::unordered_map<std::string, Ts> closed;
    void                                keepClosed(model::Conversation &fresh, ConvRef r);
    void                                reopenIfNewer(ConvRef r, Ts latest);

    // ── Mentioned channels the roster lacks ─────────────────────────────────
    std::unordered_set<std::string> pendingChannels;

    // ── Huddles ─────────────────────────────────────────────────────────────
    // A head page's newest huddle_thread room (the first page's check):
    // never clears a live huddle (an older page may hold a long-ended one).
    void applyHuddleRoom(ConvRef c, const json::Value &messages);

    // ── History and threads ─────────────────────────────────────────────────
    std::vector<model::Message> mapPage(ConvRef c, const json::Value &arr, bool topLevel);
    void                        loadThreadPages(ConvRef c, Ts root, bool live, Backend::Done done);
    // Interactive loads and polls can overlap. Only a newer *successful*
    // snapshot supersedes an earlier one. Forget the key after the last answer.
    struct ThreadLoads {
        uint64_t issued = 0, applied = 0;
        int      pending = 0;
    };
    std::unordered_map<std::string, ThreadLoads> threadLoads;
    // A broadcast gone from the channel may have been unbroadcast (its thread
    // reply still exists) or deleted. conversations.replies is the authority;
    // read it before removing the logical message.
    void reconcileMissingBroadcasts(ConvRef c, const std::vector<Ts> &missing);
    std::unordered_set<std::string> broadcastReconciling;
    // The open thread whose root the head page no longer carries: its root
    // alone (limit 1) tells whether latest_reply moved.
    void                        checkThreadTip(ConvRef c, Ts root);
    Ts                          newestHeldReply(ConvRef c, Ts root) const;

    // ── Polling (the realtime health check) ─────────────────────────────────
    ConvRef         openConv   = kNoConv;
    Ts              openThread = 0;
    Ts              openThreadHistory = 0;
    void            rememberThreadHistory();
    int64_t         lastRoster = 0, lastCounts = 0, lastThreads = 0, lastFg = 0, lastBg = 0;
    int64_t         lastPresence = 0, lastSelf = 0, lastDnd = 0, lastStarred = 0;
    int64_t         lastSaved = 0, lastUsers = 0;
    int64_t         lastStatusSweep = 0;
    bool            visible         = true; // the window shows (setWindowVisible)
    int64_t         reprobeSlot     = -1;   // the half hour of the last partner re-probe
    // By ConvRef (0: none yet): the newest ts a poll saw (baselineOf), and
    // the revision of the last poll that landed.
    std::vector<Ts> pollBaseline;
    std::vector<uint64_t> completedPoll;
    // A conversation known to have no messages yet: its first message is
    // news (not an unscanned old-history page to prime silently).
    std::unordered_set<std::string> knownEmpty;
    // A zero baseline from a roster fallback whose activity fields were
    // missing ("unknown"), not a confirmed empty conversation. A later
    // latest without a read cursor must not deliver the old head page.
    std::unordered_set<std::string> unknownZero;
    // Unknown-zero conversations to confirm with a history page promptly
    // after connect, one per tick (bounded load, no two-minute wait).
    std::deque<std::string>         emptyChecks;
    std::unordered_set<std::string> emptyCheckQueued;
    // One conversations.history poll at a time per conversation; a request
    // arriving meanwhile is folded into one deferred poll.
    struct QueuedPoll {
        bool pending = false, foreground = false, fromEmpty = false;
        Ts   hint = 0, covered = 0, floor = 0;
    };
    // A first-message delivery not yet covered by a successful history poll.
    // It survives role changes, stale responses and failed requests; its
    // earliest floor is never raised by later activity hints.
    struct PendingDelivery {
        bool    active   = false;
        Ts      floor    = 0, covered = 0;
        int     failures = 0;
        int64_t retryAt  = 0;
    };
    std::vector<char>            pollInFlight;
    std::vector<QueuedPoll>      pollQueued;
    std::vector<PendingDelivery> pendingDelivery;
    void                         finishConversationPoll(ConvRef c);
    void                         notePendingDelivery(ConvRef c, Ts floor, Ts covered);
    void                         deliverySucceeded(
        ConvRef c, bool delivering, Ts floor, Ts covered
    );
    void deliveryFailed(ConvRef c);
    void confirmNextEmpty();
    void setKnownEmpty(const std::string &id, bool empty);
    void queueEmptyCheck(const std::string &id);
    int64_t               lastArrived  = 0; // the open chat's last socket-triggered poll
    uint64_t              pollRevision = 0;
    Ts                   &baselineOf(ConvRef c);
    size_t                bgIdx             = 0;
    bool                  countsUnavailable = false, countsDisabled = false, activityPrimed = false;
    bool                  countsInFlight = false; // one snapshot at a time: no older answer wins
    int                   countsFailures = 0;
    std::unordered_map<std::string, mapjson::Counts> activity;
    // A local "Mark unread" holds its cursor until the write is confirmed
    // and a counts answer taken after that confirmation arrives. Without it
    // an old snapshot (the cursor from before the mark) would read the chat
    // again. Thread marks have the same guard in threadUnreadPending.
    struct UnreadMark {
        Ts       cursor = 0, target = 0;
        uint64_t epoch = 0, confirmedEpoch = 0;
    };
    std::unordered_map<std::string, UnreadMark> unreadMarks;
    uint64_t                                    unreadMarkEpoch = 0, unreadMarkConfirmedEpoch = 0;
    void                                        noteUnreadMark(ConvRef c, Ts target);
    void                                        confirmUnreadMark(ConvRef c, Ts target, bool ok);
    void                                        releaseUnreadMark(ConvRef c, Ts ts);
    bool                                        acceptMarkedEvent(ConvRef c, Ts ts);
    void                                        applyActivity(
        const std::vector<mapjson::Counts> &snapshot,
        bool                                fromCounts,
        uint64_t                            markEpochAtStart,
        uint64_t                            confirmEpochAtStart
    );
    // A counts snapshot named a conversation the roster lacks, or dropped
    // a member one: reload the roster soon. rosterAsked: the unknown ids
    // that already asked once (one the reload doesn't bring asks no more).
    bool                                             rosterWanted = false;
    // A marked event rejected by a local unread hold asks for one roster
    // reconciliation even while a healthy Socket Mode connection suppresses
    // periodic roster polling.
    bool                                             markedReconcileWanted = false;
    bool                                             markedReconcileRequestPreConfirm = false;
    std::unordered_set<std::string>                  rosterAsked;
    bool        threadsUnavailable = false, threadsPrimed = false, threadsPollInFlight = false;
    std::string threadsError;           // the refusal that gave up on the feed
    bool        threadsViaSubs = false; // getView refused: the feed is getTimestamps
    std::unordered_map<std::string, Ts>       threadBaseline;
    // Replies announced while their thread was not loaded (threadKey + ts),
    // bounded FIFO: the Store holds no copy of them to reject a redelivery.
    std::unordered_set<std::string> announcedReplies;
    std::deque<std::string>         announcedOrder;
    std::unordered_set<std::string>           followed; // threads I started, replied in, or follow
    // Threads I stopped following ("Turn off notifications for replies",
    // here or on another client), key → when (a ts): a reply in one I
    // started no longer follows it, and only my own reply after that does.
    std::unordered_map<std::string, Ts>       unfollowed;
    // Any actual follow/unfollow transition, or a reply send's optimistic
    // follow: a refused send restores the state only if nothing newer happened.
    uint64_t                                  followEpoch = 0;
    // Follow changes made here, key → the first feed poll whose answer may
    // overrule them (kHeld while the write is out): a poll sent before
    // Slack took the change still shows the old state.
    static constexpr uint64_t                 kHeld = UINT64_MAX;
    std::unordered_map<std::string, uint64_t> followHeld;
    uint64_t                                  feedSent = 0; // feed polls sent so far
    bool                                      feedOwns(const std::string &key, uint64_t sent);
    // Followed, or one I started (parent_user_id) that I didn't unfollow.
    bool isFollowed(const std::string &key, bool parentIsMe) const {
        return followed.count(key) || (parentIsMe && !unfollowed.count(key));
    }
    // Followed threads with an
    // unread reply (key → its newest), and how far I read each one.
    std::unordered_map<std::string, Ts> unreadThreads, threadReadFloor;
    // The feed's read cursor last passed on (Store::threadRead): a thread
    // read on another client takes its notifications back here too.
    std::unordered_map<std::string, Ts> threadReadSeen;
    // A local Mark unread whose server cursor has not come back yet. While
    // set, an old feed answer must not clear the unread state.
    struct ThreadUnreadPending {
        Ts       target         = 0;
        uint64_t confirmedEpoch = 0;
        // State before this optimistic mark, restored if the write fails.
        Ts       prevFloor    = 0;
        bool     prevHadFloor = false;
        bool     prevUnread   = false;
        Ts       prevNewest   = 0;
    };
    std::unordered_map<std::string, ThreadUnreadPending> threadUnreadPending;
    // Per thread, when its last local Mark unread was issued; and globally,
    // when any mark was issued / a thread-mark write was confirmed. A feed
    // request carries both epochs so only the affected thread is guarded and
    // a write confirmation can release that guard.
    std::unordered_map<std::string, uint64_t> threadUnreadMarkEpoch;
    uint64_t                                  threadUnreadEpoch = 0;
    uint64_t                                  threadUnreadConfirmedEpoch = 0;
    void threadMarkConfirmed(ConvRef c, Ts root, Ts target, bool ok);
    void noteUnreadThreadReply(ConvRef c, Ts root, Ts ts);
    void                                threadRead(ConvRef c, Ts root, Ts upTo);
    void                                threadUnread(ConvRef c, Ts root, Ts to);
    void                                publishUnreadThreads();
    bool                                follow(const std::string &key); // true: newly followed
    void                                unfollow(const std::string &key);
    void                                pruneThreadState();

    void tick();
    void pollUnreadCounts();
    void pollConversation(
        ConvRef c,
        bool    foreground,
        Ts      hint      = 0,
        bool    fromEmpty = false,
        Ts      covered   = 0,
        Ts      floor     = 0
    );
    // A message event on the presence socket: the open chat is polled now,
    // any other brings client.counts forward (its diff polls what moved,
    // within its budget). The frame itself is not applied.
    void pollArrived(ConvRef c);
    int  headPagesMapped = 0; // the open chat's, mapped (headPagesMappedForTest)
    // The open chat's last applied head page: its body's hash and the
    // conversation's messagesRevision() right after. The same answer over the
    // same messages would change nothing, so it isn't mapped again.
    struct AppliedPage {
        ConvRef  conv = model::kNoConv;
        uint64_t hash = 0, messages = 0;
    } lastHead;
    void pollThreadReplies();
    void pollThreadSubs();
    bool feedThread(
        const std::string &key,
        ConvRef            c,
        Ts                 root,
        Ts                 newest,
        Ts                 lastRead,
        bool               priming,
        uint64_t           sent,
        Ts                &baseline,
        uint64_t           unreadEpochAtStart,
        uint64_t           confirmEpochAtStart
    );
    void announceReplies(
        const std::string           &key,
        ConvRef                      c,
        Ts                           baseline,
        Ts                           newest,
        std::vector<model::Message> &replies,
        const std::vector<char>     &parentIsMe,
        int                         &injected
    );
    void    threadSubsPage(std::string cursor, ThreadsViewDone done);
    void    cacheThreadSnapshot(const FollowedThread &thread);
    void    loadSubThread(const mapjson::ThreadSub &t, prim::Fn<void(FollowedThread)> done);
    ConvRef nextBackgroundTarget();
    bool    inject(ConvRef c, model::Message m, bool parentIsMe, bool countUnread = true);
    void    carryLocal(model::Conversation &fresh, const model::Conversation &old) const;

    // ── The workspace cache ─────────────────────────────────────────────────
    int64_t sweepAt = 0; // the last DM activity sweep (unix secs)
    int64_t usersAt = 0; // the last complete users.list (unix secs)
    void    loadExtras(const json::Value &x);
    void    saveExtras(json::Writer &w);
    void    extrasChanged() {
        if (cache)
            cache->extrasChanged();
    }
    void                                   refreshCachedHead(ConvRef c, Ts cachedNewest);
    // Last: destroyed first, its final write still sees every member above.
    std::unique_ptr<cache::WorkspaceCache> cache;
};

// ── Plumbing ────────────────────────────────────────────────────────────────

SlackBackend::Read::Read(SlackBackend &b) : b(b), s(b.store()), session(b._creds.sessionAuth()) {
    speed          = testSpeedup();
    // OAuth workspaces have no client.counts (no activity
    // snapshot for them): the roster diff is the activity source.
    countsDisabled = !session;
    applyApiBase(b._creds.workspaceUrl);
}

SlackBackend::Read::~Read() {
    for (plat::TimerId id : {tickTimer, reminderTimer})
        if (id)
            b._app.cancelTimer(id);
}

void SlackBackend::Read::later(int64_t ms, prim::Fn<void()> fn) {
    // Clamped to what the timer takes: a due time weeks away (a scheduled
    // message) would otherwise wrap and fire at once. It re-arms then.
    timers.after(int(std::clamp<int64_t>(ms / speed, 0, INT32_MAX)), std::move(fn));
}

void SlackBackend::Read::call(
    std::string      method,
    std::string      form,
    ApiDone          done,
    Lane             lane,
    bool             quiet,
    prim::Fn<bool()> stale
) {
    Call c{std::move(method), std::move(form), std::move(done), 0, lane, quiet, std::move(stale)};
    if (lane == Lane::Normal) {
        ++normalPending;
        issue(std::move(c));
        return;
    }
    // Background sweeps (conversations.info, users.getPresence, users.info)
    // trickle out one per 1.2 s so a sweep of a busy workspace stays under
    // its rate tier and never crowds out what the user is waiting for.
    std::string key = str::concat({c.method, "\n", c.form});
    if (const auto it = pacedByKey.find(key); it != pacedByKey.end()) {
        // The same call is already waiting (a presence round while the lane
        // is held): one request answers both callers.
        Call &queued = *it->second;
        if (!c.stale)
            queued.stale = nullptr; // this caller wants it whatever happens
        if (c.done) {
            if (!queued.done) {
                queued.done = std::move(c.done);
            } else {
                queued.done = [a = std::move(queued.done), b = std::move(c.done)](
                                  const json::Document &doc, const std::string &err
                              ) {
                    a(doc, err);
                    b(doc, err);
                };
            }
        }
        return;
    }
    paced.push_back(std::move(c));
    pacedByKey.emplace(std::move(key), &paced.back());
    pumpPaced();
}

void SlackBackend::Read::pumpPaced() {
    // Interactive work first: the lane only moves while no Normal call is
    // outstanding (one merely cooling down on a 429 still holds it).
    if (pacedBusy || normalPending > 0)
        return;
    while (!paced.empty() && paced.front().stale && paced.front().stale()) {
        pacedByKey.erase(str::concat({paced.front().method, "\n", paced.front().form}));
        Call dropped = std::move(paced.front());
        paced.pop_front();
        if (dropped.done)
            dropped.done(json::Document(), "cancelled");
    }
    if (paced.empty())
        return;
    pacedBusy = true;
    pacedByKey.erase(str::concat({paced.front().method, "\n", paced.front().form}));
    Call next = std::move(paced.front());
    paced.pop_front();
    issue(std::move(next));
    later(kPacedMs, [this] {
        pacedBusy = false;
        pumpPaced();
    });
}

void SlackBackend::Read::issue(Call c) {
    // Slack throttles per method: only this method waits out Retry-After.
    if (const auto it = readyAt.find(c.method); it != readyAt.end() && it->second > now()) {
        const int64_t wait = it->second - now();
        later(wait, [this, c = std::move(c)]() mutable { issue(std::move(c)); });
        return;
    }
    const std::string method = c.method, form = c.form;
    const bool        quiet = c.quiet;
    b.issueApi(
        method,
        form,
        [this, c = std::move(c)](const json::Document &doc, const std::string &err) mutable {
            // Only the account and roster gate the workspace loading screen.
            if (b.onConnectionLostChanged &&
                (c.method == "auth.test" ||
                 (connectDone && (c.method == "users.conversations" ||
                                  c.method == "client.userBoot" || c.method == "im.list")))) {
                const bool wasLost = !unreachableBootMethods.empty();
                if (isConnectionError(err))
                    unreachableBootMethods.insert(c.method);
                else if (doc.root().has("ok"))
                    unreachableBootMethods.erase(c.method);
                const bool lost = !unreachableBootMethods.empty();
                if (lost != wasLost)
                    b.onConnectionLostChanged(lost);
            }
            if (err == "ratelimited") {
                const int64_t secs = std::max<int64_t>(doc.root()["retry_after"].integer(1), 1);
                LOG_INFO(
                    "slack", "%s rate-limited, retrying in %llds", c.method.c_str(), (long long)secs
                );
                readyAt[c.method] = now() + secs * 1000;
                later(secs * 1000, [this, c = std::move(c)]() mutable { issue(std::move(c)); });
                return;
            }
            // Transient Slack errors and lost connections: a bounded backoff
            // then the caller hears it. Reads retry a lost answer too (5xx on
            // idempotent calls).
            const bool transient = isTransientSlackError(err) && c.attempt < kMaxTransientRetries;
            const bool transport = isTransportError(err) && c.attempt < kMaxTransportRetries;
            if (transient || transport) {
                const int64_t delay = c.attempt == 0 ? 0 : retryBackoffMs(c.attempt - 1);
                ++c.attempt;
                later(delay, [this, c = std::move(c)]() mutable { issue(std::move(c)); });
                return;
            }
            const bool held  = c.lane == Lane::Normal && --normalPending == 0;
            const auto alive = b._alive; // `done` may end the backend
            if (c.done)
                c.done(doc, err);
            if (held && *alive)
                pumpPaced();
        },
        false,
        quiet
    );
}

// Rate limited: the error banner names the first method that
// tripped, at most once per 15 s.
void SlackBackend::Read::noteRateLimited(const std::string &method, int64_t secs) {
    const int64_t t = now();
    if (lastRateNotice >= 0 && t - lastRateNotice < kRateLimitNoticeGapMs)
        return;
    lastRateNotice = t;
    if (b.onError)
        b.onError(
            i18n::arg(
                i18n::trn(
                    "Slack is rate-limiting requests (%1) \xE2\x80\x94 retrying in %n second.",
                    "Slack is rate-limiting requests (%1) \xE2\x80\x94 retrying in %n seconds.",
                    secs
                ),
                method
            )
        );
}

void SlackBackend::Read::paginate(
    std::string                         method,
    std::string                         form,
    std::string                         key,
    prim::Fn<void(const json::Value &)> onPage,
    prim::Fn<void(const std::string &)> onDone,
    int                                 maxPages,
    Lane                                lane,
    bool                                quiet
) {
    auto p      = std::make_shared<Pager>(Pager{
        std::move(method), std::move(form), std::move(key), std::move(onPage), std::move(onDone)
    });
    p->maxPages = maxPages;
    p->lane     = lane;
    p->quiet    = quiet;
    pageFrom(std::move(p), {});
}

void SlackBackend::Read::pageFrom(std::shared_ptr<Pager> p, std::string cursor) {
    if (p->maxPages > 0 && ++p->pages > p->maxPages) {
        p->onDone("page_limit");
        return;
    }
    std::string form = p->form;
    if (p->oldestReply)
        addParam(form, "oldest", model::formatTs(p->oldestReply));
    if (!cursor.empty())
        addParam(form, "cursor", cursor);
    call(
        p->method,
        std::move(form),
        [this, p](const json::Document &doc, const std::string &err) {
            if (!err.empty()) {
                p->onDone(err);
                return;
            }
            const json::Value root = doc.root();
            p->onPage(root[p->key]);
            const std::string_view next = root["response_metadata"]["next_cursor"].str();
            if (next.empty()) {
                if (p->method != "conversations.replies" || !root["has_more"].boolean()) {
                    p->onDone({});
                    return;
                }
                // Time-paged replies arrive oldest first. Never reconcile a
                // partial result as a complete thread if the boundary stalls.
                Ts newest = 0;
                for (const json::Value m : root[p->key])
                    newest = std::max(newest, model::parseTs(m["ts"].str()));
                if (newest <= p->oldestReply) {
                    p->onDone("incomplete_thread");
                    return;
                }
                p->oldestReply = newest;
            }
            if (p->lane == Lane::Normal && !paced.empty())
                // A long listing lets the paced lane in between its pages
                // (it only moves while no Normal call is outstanding).
                later(0, [this, p, next = std::string(next)] { pageFrom(p, next); });
            else
                pageFrom(p, std::string(next));
        },
        p->lane,
        p->quiet
    );
}

// team_id is required for an org-level (Enterprise Grid) token and ignored
// for a workspace one, so it always goes with the listing methods.
std::string SlackBackend::Read::teamForm(
    std::initializer_list<std::pair<std::string_view, std::string_view>> kv
) {
    std::string        f    = net::formEncode(kv);
    const std::string &team = s.workspaceId.empty() ? b._creds.teamId : s.workspaceId;
    if (!team.empty())
        addParam(f, "team_id", team);
    return f;
}

// The feed's form: on Grid, once refused without it, with team_id.
std::string SlackBackend::Read::threadsForm(std::string form) {
    if (b._threadsTeamId)
        form.append("&").append(teamForm({}));
    return form;
}

// Slack said no to the feed itself (not the network, a throttle, a hiccup
// or dead credentials).
namespace {
bool isFeedRefusal(const std::string &err) {
    return !err.empty() && err != "cancelled" && err != "ratelimited" && !isTransportError(err) &&
           !isTransientSlackError(err) && !isAuthError(err);
}
} // namespace

// A refusal of the feed (issue #118). On Grid a session token may resolve
// in the org: a method-level refusal goes once more with team_id. Then
// getView gives way to getTimestamps, which today's web client reads
// instead; only a method-level refusal of that gives up on the feed.
// sentTeam / sentSubs: what the refused call was (one sent before a
// switch, the poll's and the page's crossing, still retries). true: try
// again.
bool SlackBackend::Read::threadsRefused(const std::string &err, bool sentTeam, bool sentSubs) {
    if (!isFeedRefusal(err))
        return false;
    if (b._grid && !sentTeam && isMethodUnavailable(err)) {
        b._threadsTeamId = true;
        return true;
    }
    if (!sentSubs) {
        if (!threadsViaSubs)
            LOG_INFO("slack", "the thread feed falls back to subscriptions.thread.getTimestamps");
        threadsViaSubs = true;
        return true;
    }
    if (!isMethodUnavailable(err))
        return false;
    threadsUnavailable = true;
    threadsError       = err;
    return false;
}

// A session token resolves in the context of the host it is called on; on
// slack.com a Grid token lands in the org and is refused workspace methods
// (issue #49). OAuth tokens are workspace-scoped: slack.com is fine.
void SlackBackend::Read::applyApiBase(std::string_view workspaceUrl) {
    if (!session)
        return;
    if (std::string base = hostApiBase(workspaceUrl); !base.empty())
        b._auth.base = std::move(base);
}

// ── Connect ─────────────────────────────────────────────────────────────────

void SlackBackend::connect(Done done) {
    _read->call(
        "auth.test",
        {},
        [this, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (!err.empty()) {
                LOG_WARN("slack", "%s: auth.test: %s", _creds.teamId.c_str(), err.c_str());
                if (done)
                    done(false, err);
                return;
            }
            const json::Value o  = doc.root();
            _store.workspaceId   = std::string(o["team_id"].str(_creds.teamId));
            _store.workspaceName = std::string(o["team"].str(_creds.teamName));
            _store.workspaceUrl  = std::string(o["url"].str(_creds.workspaceUrl));
            // The icon is the one sign-in stored (team.info, image_88).
            if (_store.workspaceIcon.empty())
                _store.workspaceIcon = _creds.iconUrl;
            // auth.test's url is the authoritative host (stored credentials may
            // predate workspaceUrl or carry a stale one).
            _read->applyApiBase(_store.workspaceUrl);
            const bool wasGrid = _grid;
            _grid              = o.has("enterprise_id");
            if (_grid) {
                // A refusal latched before this answer proved the workspace
                // is Grid would have retried with team_id: make the next
                // Activity load do so instead of answering from the latch.
                if (!wasGrid && _activityUnavailable) {
                    _activityUnavailable = false;
                    _activityError.clear();
                    _activityTeamId = true;
                }
                LOG_INFO(
                    "slack",
                    "%s is part of Enterprise Grid org %.*s",
                    _store.workspaceId.c_str(),
                    int(o["enterprise_id"].str().size()),
                    o["enterprise_id"].str().data()
                );
            }
            _store.me          = _store.internUser(o["user_id"].str());
            _read->connectDone = std::move(done);
            _read->startLoads();
        }
    );
}

void SlackBackend::Read::startLoads() {
    // In this order: self presence, conversations (then emoji), stars,
    // users, user groups, saved items. A users.list less than a day old
    // stands in the cache: no new one (a big org's takes hours), people it
    // lacks are looked up one by one (fetchUserIfNeeded), and the daily
    // refresh brings the rest.
    const bool cachedUsers = usersAt > 0 && base::nowSecs() - usersAt < kUsersRefreshGapMs / 1000;
    connectPending         = cachedUsers ? 1 : 2;
    connectError.clear();
    refreshSelfPresence();
    loadConversations([this](const std::string &err) {
        if (!err.empty()) {
            connectError = err;
        } else if (connectDone) {
            // The conversation list is what the window waits for (its column
            // shows the moment it arrives); users.list may take many
            // pages more, and names fill in as it lands.
            Backend::Done done = std::move(connectDone);
            connectDone        = nullptr;
            done(true, {});
        }
        connectSettled();
    });
    if (cachedUsers) {
        usersLoaded = true;
        for (const auto &[id, at] : probedAt) // the cached off-roster users
            offRoster.insert(id);
        later(kOffRosterProbeMs, [this] { reprobeOffRoster(); });
    } else {
        loadUsers([this](const std::string &) { connectSettled(); });
    }
    refreshStarred();
    refreshSections();
    loadUsergroups();
    refreshSaved();
    loadCommands();
    loadNames();
}

void SlackBackend::Read::connectSettled() {
    if (--connectPending > 0)
        return;
    Backend::Done done = std::move(connectDone);
    connectDone        = nullptr;
    if (!convsLoaded) {
        // No roster: the caller retries connect (nothing to render yet).
        if (done)
            done(false, connectError.empty() ? std::string("no_conversations") : connectError);
        return;
    }
    if (done)
        done(true, {});
    if (started)
        return;
    started         = true;
    const int64_t t = now();
    lastRoster = lastUsers = lastStarred = lastSaved = lastScheduled = lastSelf = lastPresence = t;
    lastBg                                                                                     = t;
    // The daily users.list counts from the last one, this run's or the cache's.
    if (usersAt > 0)
        lastUsers = t - std::max<int64_t>(base::nowSecs() - usersAt, 0) * 1000 * speed;
    // The first activity snapshot seeds the unread badges at once (the
    // cache may already have them); presence starts with the hot set.
    pollUnreadCounts();
    lastCounts = t;
    pollDmPresence();
    // After the roster: the list names its conversations by id.
    refreshScheduled();
    loadEmoji();
    // The safety timer: min(15 s, the open-chat cadence).
#ifdef __EMSCRIPTEN__
    const bool often = true; // no socket in a browser: asking is all there is
#else
    const bool often = session;
#endif
    const int tickMs = int((often ? 5'000 : 15'000) / speed);
    tickTimer        = b._app.addTimer(std::max(tickMs, 1), true, [this] { tick(); });
    if (countsDisabled && !b.hasRealtimePush() && !emptyChecks.empty())
        later(0, [this] { confirmNextEmpty(); });
}

void SlackBackend::Read::loadUsers(prim::Fn<void(const std::string &)> done, Lane lane) {
    // Each page lands as it comes (a big org's roster takes many pages, and
    // one that gives up keeps the pages before it); who is off the roster is
    // only known once the last page is in.
    // On Grid users.list is the whole org's directory, not the workspace's:
    // walking all of it got the session revoked within seconds (issue #139).
    // One page there, a partial roster (nobody is taken off it); the people
    // it misses are looked up on the paced lane (fetchMissingDmUsers,
    // resolveAuthors).
    const bool grid = b._grid;
    auto       seen = std::make_shared<std::unordered_set<std::string>>();
    usersLoading    = true;
    paginate(
        "users.list",
        teamForm({{"limit", grid ? "1000" : "200"}}),
        "members",
        [this, seen](const json::Value &arr) {
            std::vector<model::User> page;
            for (const json::Value u : arr) {
                model::User m = mapjson::toUser(u);
                if (!m.id.empty()) {
                    seen->insert(m.id);
                    page.push_back(std::move(m));
                }
            }
            mergeUsers(std::move(page));
        },
        [this, seen, grid, done = std::move(done)](std::string err) {
            usersLoading       = false;
            const bool partial = grid && err == "page_limit";
            if (partial) {
                err.clear();
                // Those the page brought need no daily users.info of their own.
                for (const std::string &id : *seen) {
                    offRoster.erase(id);
                    probedAt.erase(id);
                }
            }
            if (!err.empty()) {
                LOG_WARN("slack", "users.list: %s", err.c_str());
            } else {
                if (!partial)
                    noteOffRoster(*seen);
                usersLoaded = true;
                usersAt     = base::nowSecs();
                extrasChanged();
                fetchMissingDmUsers();
                fixGroupMembers();
                later(kOffRosterProbeMs, [this] { reprobeOffRoster(); });
            }
            done(err);
        },
        grid ? 1 : 0,
        lane,
        true // a throttled page just waits it out: no banner
    );
}

// A users.list page merges: its rows win, known enrichment fills their gaps,
// and users it omits are kept (Slack Connect peers are never in users.list;
// departed members come back as deleted rows, not absences).
void SlackBackend::Read::mergeUsers(std::vector<model::User> users) {
    if (users.empty())
        return;
    for (model::User &u : users) {
        if (const UserRef r = s.findUser(u.id); r != kNoUser) {
            const model::User &old = s.user(r);
            if (!old.placeholder) {
                if (u.avatar.empty())
                    u.avatar = old.avatar;
                if (u.displayName.empty()) { // no name at all: the known ones
                    u.displayName = old.displayName;
                    u.realName    = old.realName;
                    u.profileName = old.profileName;
                }
                if (u.name.empty())
                    u.name = old.name;
            }
        }
        // Presence may already have answered for a user only interned so far.
        b.mergeUser(std::move(u));
    }
    s.usersTouched();
}

// The whole users.list is in: known users it never named are off the roster.
void SlackBackend::Read::noteOffRoster(const std::unordered_set<std::string> &inSnapshot) {
    if (inSnapshot.empty())
        return; // an empty snapshot says nothing
    std::unordered_set<std::string> off;
    for (size_t i = 0; i < s.userCount(); ++i) {
        const model::User &u = s.user(UserRef(i));
        if (!u.placeholder && !inSnapshot.count(u.id))
            off.insert(u.id);
    }
    offRoster = std::move(off);
    for (auto it = probedAt.begin(); it != probedAt.end();)
        it = offRoster.count(it->first) ? std::next(it) : probedAt.erase(it);
}

void SlackBackend::Read::loadConversations(prim::Fn<void(const std::string &)> done) {
    const uint64_t markEpochAtStart    = unreadMarkEpoch;
    const uint64_t confirmEpochAtStart = unreadMarkConfirmedEpoch;
    ++conversationsInFlight;
    auto finish = [this, done = std::move(done)](const std::string &err) mutable {
        if (conversationsInFlight > 0)
            --conversationsInFlight;
        if (done)
            done(err);
    };
    if (convListRestricted) {
        loadViaWebClient(std::move(finish), markEpochAtStart, confirmEpochAtStart);
        return;
    }
    auto acc = std::make_shared<std::vector<model::Conversation>>();
    // users.conversations: only what I'm in (conversations.list pages through
    // every public channel of the workspace — thousands in a big one — on its
    // tight Tier 2; the channel browser asks for those: loadChannelDirectory).
    paginate(
        "users.conversations",
        teamForm(
            {{"types", "public_channel,private_channel,im,mpim"},
             {"exclude_archived", "true"},
             {"limit", "1000"}}
        ),
        "channels",
        [this, acc](const json::Value &arr) {
            for (const json::Value c : arr) {
                model::Conversation m = mapjson::toConversation(c, s);
                if (!m.id.empty())
                    acc->push_back(std::move(m));
            }
        },
        [this,
         acc,
         finish = std::move(finish),
         markEpochAtStart,
         confirmEpochAtStart](const std::string &err) mutable {
            if (err == "enterprise_is_restricted") {
                // Grid: the listings are never served to a session token.
                if (!convListRestricted)
                    LOG_INFO(
                        "slack", "users.conversations restricted (Grid): client.userBoot + im.list"
                    );
                convListRestricted = true;
                loadViaWebClient(std::move(finish), markEpochAtStart, confirmEpochAtStart);
                return;
            }
            if (!err.empty()) {
                LOG_WARN("slack", "users.conversations: %s", err.c_str());
                finish(err);
                return;
            }
            applyRoster(std::move(*acc), markEpochAtStart, confirmEpochAtStart);
            finish({});
        }
    );
}

// The channel browser's list: the workspace's public channels, which the
// roster (mine only) lacks. Those I'm not in are kept as non-members; mine
// stay the roster's. At most every kDirectoryGapMs; none on Grid session
// tokens (conversations.list is refused there).
void SlackBackend::Read::loadChannelDirectory() {
    if (convListRestricted || directoryLoading ||
        (lastDirectory && now() - lastDirectory < kDirectoryGapMs))
        return;
    directoryLoading = true;
    auto acc         = std::make_shared<std::vector<model::Conversation>>();
    paginate(
        "conversations.list",
        teamForm({{"types", "public_channel"}, {"exclude_archived", "true"}, {"limit", "1000"}}),
        "channels",
        [this, acc](const json::Value &arr) {
            for (const json::Value c : arr)
                if (model::Conversation m = mapjson::toConversation(c, s); !m.id.empty())
                    acc->push_back(std::move(m));
        },
        [this, acc](const std::string &err) {
            directoryLoading = false;
            if (!err.empty()) {
                LOG_WARN("slack", "conversations.list: %s", err.c_str());
                return;
            }
            lastDirectory = now();
            std::vector<model::Conversation> others;
            for (model::Conversation &m : *acc) {
                const ConvRef r = s.findConversation(m.id);
                if (r != kNoConv && s.conversation(r).member)
                    continue; // the roster's (joined meanwhile, too)
                m.member = false;
                if (r != kNoConv)
                    carryLocal(m, s.conversation(r));
                others.push_back(std::move(m));
            }
            s.addConversations(std::move(others));
        },
        0,
        Lane::Normal,
        true // nobody waits on it: a 429 only waits
    );
}

// How Slack's own client boots: client.userBoot (joined channels and MPDMs)
// + im.list (every DM; userBoot only carries the open ones). Both halves
// must land, or the roster would be replaced by half of itself.
void SlackBackend::Read::loadViaWebClient(
    prim::Fn<void(const std::string &)> done,
    uint64_t                                 markEpochAtStart,
    uint64_t                                 confirmEpochAtStart
) {
    struct Acc {
        std::vector<model::Conversation>    convs;
        int                                 pending = 2;
        std::string                         error;
        prim::Fn<void(const std::string &)> done;
    };
    auto acc  = std::make_shared<Acc>();
    acc->done = std::move(done);
    auto add  = [this, acc](const json::Value &arr) {
        for (const json::Value c : arr)
            if (!c["is_archived"].boolean()) // userBoot has no exclude_archived
                if (model::Conversation m = mapjson::toConversation(c, s); !m.id.empty())
                    acc->convs.push_back(std::move(m));
    };
    auto finish = [this, acc, markEpochAtStart, confirmEpochAtStart](const std::string &err) {
        if (!err.empty())
            acc->error = err;
        if (--acc->pending > 0)
            return;
        if (acc->error.empty())
            applyRoster(std::move(acc->convs), markEpochAtStart, confirmEpochAtStart);
        acc->done(acc->error);
    };
    call(
        "client.userBoot",
        "min_channel_updated=0",
        [this, add, finish, epoch = b._muteEpoch](
            const json::Document &doc, const std::string &err
        ) {
            if (err.empty()) {
                add(doc.root()["channels"]);
                b.applyMutedChannels(doc.root()["prefs"], epoch);
                bootNames(doc.root());
            } else {
                LOG_WARN("slack", "client.userBoot: %s", err.c_str());
            }
            finish(err);
        }
    );
    paginate(
        "im.list",
        "get_latest=true&get_read_state=true&limit=1000",
        "ims",
        add,
        [finish](const std::string &err) {
            if (!err.empty())
                LOG_WARN("slack", "im.list: %s", err.c_str());
            finish(err);
        }
    );
}

// ── Names ───────────────────────────────────────────────────────────────────

void SlackBackend::setNamesMode(NamesMode mode) {
    Read &r     = *_read;
    r.namesMode = mode;
    r.applyNames();
    // Switched to Slack's own while connected: ask it now, unless the
    // connect's ask is still on its way (its answer reads the mode then).
    if (mode == NamesMode::Service && !r.namesAsked && r.started && !r.prefsBusy)
        r.loadNames();
}

// Names and VIP share one users.prefs.get call, once per connect:
// - VIP applies unconditionally -- nothing else fetches vip_users.
// - Names only applies in Service mode (then team.prefs.get too, unless an
//   override or client.userBoot's default already decided it), the mode
//   at the answer: switching to Service while it is on its way asks no
//   second time (setNamesMode waits for it).
// Background lane: after what the connect itself waits on.
void SlackBackend::Read::loadNames() {
    if (!session)
        return;
    if (namesMode == NamesMode::Service)
        namesAsked = true;
    lastVips  = now();
    prefsBusy = true;
    call(
        "users.prefs.get",
        {},
        [this, epoch = b._muteEpoch](const json::Document &doc, const std::string &err) {
            prefsBusy = false;
            if (!err.empty()) {
                LOG_WARN("slack", "users.prefs.get: %s", err.c_str());
                return;
            }
            const json::Value prefs = doc.root()["prefs"];
            applyPrefs(prefs, epoch);
            if (namesMode != NamesMode::Service)
                return;
            namesAsked    = true;
            namesOverride = mapjson::namesOverride(prefs);
            applyNames();
            if (namesOverride != 0 || bootDefault)
                return;
            call(
                "team.prefs.get",
                {},
                [this](const json::Document &doc, const std::string &err) {
                    if (!err.empty()) {
                        LOG_WARN("slack", "team.prefs.get: %s", err.c_str());
                        return;
                    }
                    if (bootDefault) // userBoot answered meanwhile: it wins
                        return;
                    namesDefault = mapjson::namesDefault(doc.root()["prefs"]);
                    applyNames();
                },
                Lane::Background
            );
        },
        Lane::Background
    );
}

// client.userBoot (the Grid roster) carries both prefs: the user's, and the
// workspace's in team.prefs or in its workspaces[] entry.
void SlackBackend::Read::bootNames(const json::Value &boot) {
    if (const int o = mapjson::namesOverride(boot["prefs"]); o != mapjson::kNoPref)
        namesOverride = o;
    int d = mapjson::namesDefault(boot["team"]["prefs"]);
    for (const json::Value w : boot["workspaces"])
        if (d == mapjson::kNoPref && w["id"].str() == s.workspaceId)
            d = mapjson::namesDefault(w["prefs"]);
    if (d != mapjson::kNoPref) {
        namesDefault = d;
        bootDefault  = true;
    }
    applyNames();
}

void SlackBackend::Read::applyNames() {
    bool real = namesMode != NamesMode::Display;
    if (namesMode == NamesMode::Service) {
        const int decided = mapjson::realNamesFrom(namesOverride, namesDefault);
        if (decided != mapjson::kNoPref && decided != savedNames) {
            savedNames = decided;
            extrasChanged();
        }
        real = savedNames != 0; // not decided yet, nor ever before: full names
    }
    s.setRealNames(real);
}

// The VIP list and mutes again: a change made in Slack shows within
// kVipsGapMs.
void SlackBackend::Read::refreshVips() {
    lastVips = now();
    if (!session)
        return;
    call(
        "users.prefs.get",
        {},
        [this, epoch = b._muteEpoch](const json::Document &doc, const std::string &err) {
            if (err.empty())
                applyPrefs(doc.root()["prefs"], epoch);
        },
        Lane::Background
    );
}

// Sets every user's vip flag from this run's list, clearing anyone dropped
// from it, then hands the mutes on. Interns ids first: a VIP nobody has
// messaged yet still counts. A set: up to 300 VIPs against a Grid roster
// of many thousands.
void SlackBackend::Read::applyPrefs(const json::Value &prefs, uint64_t epoch) {
    // My keywords (Preferences → Notifications → "My keywords"): words that
    // mention me without an @, comma-separated, any case, a phrase allowed.
    {
        std::vector<std::string> words;
        const std::string_view   all = prefs["highlight_words"].str();
        size_t                   at  = 0;
        while (at <= all.size()) {
            const size_t comma = std::min(all.find(',', at), all.size());
            if (const std::string_view w = str::trim(all.substr(at, comma - at)); !w.empty())
                words.emplace_back(w);
            at = comma + 1;
        }
        s.setMentionKeywords(std::move(words), {});
    }
    const std::vector<std::string>       ids = mapjson::vipUsers(prefs);
    std::unordered_set<std::string_view> vips;
    for (const std::string &id : ids)
        if (vips.insert(id).second)
            s.internUser(id);
    bool changed = false;
    for (model::UserRef r = 0; r < s.userCount(); ++r) {
        model::User &u = s.user(r);
        const bool   v = vips.count(u.id) != 0;
        changed        = changed || u.vip != v;
        u.vip          = v;
    }
    if (changed)
        s.usersChanged();
    b.applyMutedChannels(prefs, epoch);
}

// users.prefs.get's muted_channels: the web client's mute list, and the only
// place a channel's mute is exposed (the conversation object's is_muted is
// not in the public API). It is authoritative once it arrives: carryLocal
// and every later roster apply it, so an unmute in Slack clears here too.
// An answer to a call sent before the last mute change here, or while the
// mute write is busy, is stale: it is dropped (the write reads its own).
void SlackBackend::applyMutedChannels(const json::Value &prefs, uint64_t epoch) {
    std::vector<std::string> ids;
    if (!mapjson::mutedChannels(prefs, ids) || epoch != _muteEpoch || muteWriting())
        return;
    adoptMuted(
        std::unordered_set<std::string>(
            std::make_move_iterator(ids.begin()), std::make_move_iterator(ids.end())
        )
    );
    restyleMutes();
}

// Slack's list becomes the known one. The first time on this workspace,
// mutes the cache kept from before the sync (set here, never in Slack) stay
// on as local ones instead of being wiped, and are not pushed to Slack
// unasked; unmuting one here retires it. A mute Slack holds is Slack's.
void SlackBackend::adoptMuted(std::unordered_set<std::string> list) {
    _mutedConvs    = std::move(list);
    _mutedKnown    = true;
    _muteLocalOnly = false;
    bool save = false, first = false;
    if (!_muteSynced) {
        _muteSynced = save = first = true;
        for (const std::string &id : _mutedCached)
            if (!_mutedConvs.count(id))
                _mutedLocal.insert(id);
        _mutedCached.clear();
    }
    // Mutes made while the account showed no list are local ones, too.
    for (const std::string &id : _mutedOffline)
        if (!_mutedConvs.count(id))
            _mutedLocal.insert(id);
    save = save || !_mutedOffline.empty();
    _mutedOffline.clear();
    for (auto it = _mutedLocal.begin(); it != _mutedLocal.end();)
        if (_mutedConvs.count(*it)) {
            it   = _mutedLocal.erase(it);
            save = true;
        } else {
            ++it;
        }
    if (save)
        mutesSaved(first);
}

// A conversation's mute: a wish Slack has not confirmed yet, else Slack's
// list and the local ones once known, else `fallback`.
bool SlackBackend::mutedNow(const std::string &id, bool fallback) const {
    if (const bool *want = muteWish(id))
        return *want;
    if (!_mutedKnown)
        return fallback;
    return _mutedConvs.count(id) != 0 || _mutedLocal.count(id) != 0;
}

void SlackBackend::restyleMutes() {
    for (ConvRef r = 0; r < _store.conversationCount(); ++r) {
        const model::Conversation &c     = _store.conversation(r);
        const bool                 muted = mutedNow(c.id, c.muted);
        if (c.muted != muted)
            _store.updateConversation(r, [muted](model::Conversation &x) { x.muted = muted; });
    }
}

// first: the sync's first list, written out now: a quit before the next
// write would take the cache's flags, Slack's mutes by then, for local ones.
void SlackBackend::mutesSaved(bool first) {
    _read->extrasChanged();
    if (first && _read->cache)
        _read->cache->flush();
}

// A fresh look at Slack's list (a mute write failed before any was read).
void SlackBackend::rereadMutes() {
    _read->refreshVips();
}

// A roster reload: what the API cannot
// tell (local badges, notify level, cursors, members, local name) survives a
// reload; mute follows users.prefs.get's list once that has answered.
void SlackBackend::Read::applyRoster(
    std::vector<model::Conversation> convs,
    uint64_t                         markEpochAtStart,
    uint64_t                         confirmEpochAtStart
) {
    // The roster's own numbers are the activity source once client.counts is
    // unavailable (OAuth, or given up on) — taken before the local merge.
    std::vector<mapjson::Counts> serverActivity;
    if (countsDisabled)
        for (const model::Conversation &c : convs)
            serverActivity.push_back({c.id, c.latest, c.lastRead, c.unread, c.mentions});

    std::unordered_set<std::string> listed;
    for (model::Conversation &fresh : convs) {
        listed.insert(fresh.id);
        const ConvRef r = s.findConversation(fresh.id);
        if (r != kNoConv) {
            carryLocal(fresh, s.conversation(r));
        } else {
            if (starsPrimed && serverStars.count(fresh.id))
                fresh.starred = true; // stars.list answered before the roster did
            fresh.muted = b.mutedNow(fresh.id, fresh.muted);
        }
        keepClosed(fresh, r);
    }
    s.addConversations(std::move(convs)); // a cold start: one Roster emit, not one per row
    // The list is replaced: what is no longer listed (left, archived) is
    // no longer a member conversation.
    for (ConvRef r = 0; r < s.conversationCount(); ++r)
        if (s.conversation(r).member && !listed.count(s.conversation(r).id))
            s.updateConversation(r, [](model::Conversation &c) { c.member = false; });
    convsLoaded = true;
    reconcileDead();
    if (!serverActivity.empty())
        applyActivity(serverActivity, false, markEpochAtStart, confirmEpochAtStart);
    fixGroupMembers();
    fetchMissingDmUsers();
    enrichDmActivity();
}

// A DM closed here stays off the list; open here again since (its next
// message, or + opened it) or newer than the close, it is open.
void SlackBackend::Read::keepClosed(model::Conversation &fresh, ConvRef r) {
    const auto it = closed.find(fresh.id);
    if (it == closed.end())
        return;
    if ((r != kNoConv && s.conversation(r).member) || fresh.latest > it->second) {
        closed.erase(it);
        extrasChanged();
    } else {
        fresh.member = false;
    }
}

// Activity newer than a close here: Slack opened the conversation again.
void SlackBackend::Read::reopenIfNewer(ConvRef r, Ts latest) {
    const auto it = closed.find(s.conversation(r).id);
    if (it == closed.end() || latest <= it->second)
        return;
    closed.erase(it);
    extrasChanged();
    s.updateConversation(r, [](model::Conversation &x) { x.member = true; });
}

void SlackBackend::closedHere(ConvRef c, bool on) {
    if (c >= _store.conversationCount())
        return; // the workspace was cleared while the write was out
    const model::Conversation &cv = _store.conversation(c);
    if (on) // the close's moment: what the store has may not be loaded yet
        _read->closed[cv.id] = std::max(cv.latest, Ts(nowSecs()) * 1000000);
    else
        _read->closed.erase(cv.id);
    _read->extrasChanged();
}

void SlackBackend::Read::carryLocal(
    model::Conversation &fresh, const model::Conversation &old
) const {
    // A local Mark unread owns its cursor until a trusted applyActivity
    // snapshot decides. A roster/info merge must not advance it while the
    // hold exists, even if the response is newer than the last snapshot.
    if (unreadMarks.count(fresh.id)) {
        fresh.unread   = old.unread;
        fresh.mentions = old.mentions;
        fresh.lastRead = old.lastRead;
    } else {
        fresh.unread   = std::max(fresh.unread, old.unread);
        fresh.mentions = std::max(fresh.mentions, old.mentions);
        fresh.lastRead = std::max(fresh.lastRead, old.lastRead);
    }
    fresh.starred = fresh.starred || old.starred; // stars.list decides
    if (fresh.notify == model::NotifyLevel::Default)
        fresh.notify = old.notify; // no read API for the per-channel level
    // Once users.prefs.get's muted_channels answered, it decides (Slack can
    // unmute, too); before it, the cache's local flag stands.
    fresh.muted = b.mutedNow(fresh.id, fresh.muted || old.muted);
    if (fresh.localName.empty())
        fresh.localName = old.localName;
    if (fresh.members.empty())
        fresh.members = old.members;
    if (!fresh.extShared)
        fresh.extShared = old.extShared; // some roster/info responses omit this flag
    fresh.latest = std::max(fresh.latest, old.latest);
    if (fresh.canvasTitle.empty()) { // conversations.list omits properties
        fresh.canvasTitle = old.canvasTitle;
        fresh.canvasId    = old.canvasId;
    }
    if (fresh.featuredWorkflows.empty()) // the same: conversations.info decides
        fresh.featuredWorkflows = old.featuredWorkflows;
    if (fresh.memberCount == 0)
        fresh.memberCount = old.memberCount;
    // The list carries no room: a live huddle stays until its end is seen
    // (the reload's merge).
    if (old.huddleActive && !fresh.huddleActive) {
        fresh.huddleActive       = true;
        fresh.huddleLink         = old.huddleLink;
        fresh.huddleParticipants = old.huddleParticipants;
    }
}

// conversations.list leaves a group DM's members out; they are read
// from the "mpdm-alice--bob-1" name. The Store names groups by members.
void SlackBackend::Read::fixGroupMembers() {
    if (!usersLoaded)
        return;
    std::unordered_map<std::string, UserRef> byHandle;
    for (ConvRef r = 0; r < s.conversationCount(); ++r) {
        const model::Conversation &c = s.conversation(r);
        if (c.kind != model::ConvKind::Group || !c.members.empty() ||
            !str::startsWith(c.name, "mpdm-"))
            continue;
        if (byHandle.empty())
            for (size_t i = 0; i < s.userCount(); ++i)
                if (!s.user(UserRef(i)).name.empty())
                    byHandle.emplace(s.user(UserRef(i)).name, UserRef(i));
        std::string_view n = std::string_view(c.name).substr(5);
        if (const size_t dash = n.rfind('-');
            dash != std::string_view::npos && dash + 1 < n.size() &&
            std::all_of(n.begin() + dash + 1, n.end(), [](char ch) {
                return ch >= '0' && ch <= '9';
            }))
            n = n.substr(0, dash);
        std::vector<UserRef> members;
        while (!n.empty()) {
            const size_t     sep    = n.find("--");
            std::string_view handle = n.substr(0, sep);
            if (const auto it = byHandle.find(std::string(handle)); it != byHandle.end())
                members.push_back(it->second);
            n = sep == std::string_view::npos ? std::string_view() : n.substr(sep + 2);
        }
        if (s.me != kNoUser && std::find(members.begin(), members.end(), s.me) == members.end())
            members.push_back(s.me);
        if (members.size() > 1)
            s.updateConversation(r, [&](model::Conversation &x) {
                x.members = std::move(members);
            });
    }
}

// conversations.list carries no last_read / latest, so DMs and MPDMs get them
// from conversations.info on the paced lane. Only needed without
// client.counts (which reports them for everything); once per run at most.
void SlackBackend::Read::enrichDmActivity() {
    if (!countsDisabled || dmActivitySwept)
        return;
    dmActivitySwept = true;
    // One sweep per 12 h across restarts (the cache keeps the stamp
    // and the cursors it found).
    if (base::nowSecs() - sweepAt < kDmSweepGapSecs)
        return;
    const std::vector<std::string> ids       = b.directConversationIds();
    auto                           remaining = std::make_shared<size_t>(ids.size());
    for (const std::string &id : ids)
        b.sweepInfo(id, [this, id, remaining](
                            model::Conversation *info, uint64_t markEpochAtStart,
                            uint64_t confirmEpochAtStart
                        ) {
            if (--*remaining == 0) { // every call settled: the sweep is done
                sweepAt = base::nowSecs();
                extrasChanged();
            }
            if (!info)
                return;
            b.reconcileDirectConversation(id, *info, markEpochAtStart, confirmEpochAtStart);
            if (info->latest > 0 && knownEmpty.count(id)) {
                setKnownEmpty(id, false);
                unknownZero.erase(id);
            }
            if (const ConvRef r = s.findConversation(id); r != kNoConv)
                reopenIfNewer(r, info->latest);
        });
}

// The DMs and group DMs a conversations.info sweep reads, 1:1 first; the
// dead are left out, and so is a DM whose peer was deactivated (it answers
// channel_not_found).
std::vector<std::string> SlackBackend::directConversationIds() const {
    std::vector<std::string> ids;
    for (int pass = 0; pass < 2; ++pass)
        for (ConvRef r = 0; r < _store.conversationCount(); ++r) {
            const model::Conversation &c = _store.conversation(r);
            if (c.kind != (pass ? model::ConvKind::Group : model::ConvKind::Dm) || isDead(c.id))
                continue;
            if (c.kind == model::ConvKind::Dm && _store.user(c.dmUser).deleted)
                continue;
            ids.push_back(c.id);
        }
    return ids;
}

// One conversations.info of a sweep, on the paced lane: channel_not_found
// marks it dead; `done` gets the mapped channel, or null on any failure.
void SlackBackend::sweepInfo(
    const std::string &id,
    prim::Fn<void(model::Conversation *info, uint64_t markEpoch, uint64_t confirmEpoch)> done
) {
    const uint64_t markEpochAtStart    = _read->unreadMarkEpoch;
    const uint64_t confirmEpochAtStart = _read->unreadMarkConfirmedEpoch;
    _read->call(
        "conversations.info",
        net::formEncode({{"channel", id}}),
        [this, id, done = std::move(done), markEpochAtStart, confirmEpochAtStart](
            const json::Document &doc, const std::string &err
        ) {
            if (err == "channel_not_found")
                markDead(id);
            if (!err.empty()) {
                done(nullptr, markEpochAtStart, confirmEpochAtStart);
                return;
            }
            model::Conversation info = mapjson::toConversation(doc.root()["channel"], _store);
            done(&info, markEpochAtStart, confirmEpochAtStart);
        },
        Read::Lane::Background
    );
}

void SlackBackend::reloadEmoji(prim::Fn<void()> then) {
    _read->loadEmoji(std::move(then));
}

void SlackBackend::Read::loadEmoji(prim::Fn<void()> then) {
    call("emoji.list", {}, [this, then](const json::Document &doc, const std::string &err) {
        if (!err.empty()) {
            LOG_WARN("slack", "emoji.list: %s", err.c_str());
            if (then)
                then();
            return;
        }
        // name → image URL, or "alias:other" (resolved by the Store). The
        // whole set: one removed since the last load goes.
        std::unordered_map<std::string, std::string> all;
        for (const json::Value e : doc.root()["emoji"])
            all.emplace(std::string(e.key()), std::string(e.str()));
        s.replaceCustomEmoji(std::move(all));
        s.usersChanged(); // repaint: emoji in names, statuses and messages
        if (cache)
            cache->emojiChanged();
        if (then)
            then();
    });
}

void SlackBackend::Read::loadUsergroups() {
    // Every group with its handle and name
    // (mentions show "@handle"); include_users: a mention of a group I
    // belong to counts as a mention.
    call(
        "usergroups.list",
        teamForm({{"include_users", "1"}}),
        [this](const json::Document &doc, const std::string &err) {
            if (!err.empty()) // missing_scope on an older OAuth token: the cache stays
                return;
            // Only whether I am in each: the member lists themselves are
            // not kept (a big org's run to millions of ids).
            const std::string                   &meId = s.user(s.me).id;
            std::vector<model::Store::Usergroup> groups;
            for (const json::Value g : doc.root()["usergroups"]) {
                model::Store::Usergroup x;
                x.id     = std::string(g["id"].str());
                x.handle = std::string(g["handle"].str());
                x.name   = std::string(g["name"].str());
                for (const json::Value u : g["users"])
                    if (!meId.empty() && u.str() == meId) {
                        x.mine = true;
                        break;
                    }
                if (!x.id.empty())
                    groups.push_back(std::move(x));
            }
            // An empty snapshot says nothing (the cache stays).
            if (groups.empty() || groups == s.usergroups())
                return;
            s.setUsergroups(std::move(groups)); // the workspace cache keeps them
        }
    );
}

// The workspace's slash commands (an array, or an
// object keyed by name); session tokens only (OAuth answers
// not_allowed_token_type).
void SlackBackend::Read::loadCommands() {
    if (!session)
        return;
    call("commands.list", {}, [this](const json::Document &doc, const std::string &err) {
        if (!err.empty()) {
            if (err != "not_allowed_token_type" && err != "cancelled")
                LOG_WARN("slack", "commands.list: %s", err.c_str());
            return;
        }
        std::vector<Backend::Command> out;
        for (const json::Value c : doc.root()["commands"]) {
            Backend::Command x;
            std::string_view name = c["name"].str();
            if (name.empty())
                name = c.key();
            if (!name.empty() && name.front() == '/')
                name.remove_prefix(1);
            if (name.empty())
                continue;
            x.name  = std::string(name);
            x.desc  = std::string(c["desc"].str());
            x.usage = std::string(c["usage"].str());
            x.local = true; // run by runLocalCommand (chat.command), never sent as text
            // The row label: "App · <name>" for an app's, "Slack" else.
            x.app   = c["type"].str() == "app";
            if (x.app) {
                const std::string_view appName = c["app_name"].str();
                x.source = appName.empty() ? std::string(i18n::tr("App"))
                                           : str::concat({i18n::tr("App"), " \xC2\xB7 ", appName});
                x.icon   = std::string(c["icon_url"].str());
                if (x.icon.empty())
                    x.icon = mapjson::firstIcon(c["icons"]);
            } else {
                x.source = "Slack";
            }
            out.push_back(std::move(x));
        }
        serverCommands = std::move(out);
        ++commandsRev;
        commandsLoaded = true;
    });
}

// ── Users ───────────────────────────────────────────────────────────────────

// users.info for someone users.list never lists (Slack Connect peers, USLACK,
// deactivated accounts; on Grid, everyone past its one page). A sweep asks
// on the paced lane (Lane::Background): hundreds of lookups at once got a
// Grid session revoked about 30 calls in (issue #139).
void SlackBackend::Read::fetchUserIfNeeded(UserRef ref, Lane lane) {
    if (ref == kNoUser || !s.user(ref).placeholder)
        return;
    const std::string id   = s.user(ref).id;
    const bool        bot  = id.size() > 1 && id[0] == 'B';
    const bool        slow = lane == Lane::Background;
    // No isSlackSystemUser skip: users.list omits USLACK and USLACKBOT, and
    // this one users.info is what names them ("Slack", its logo). Once
    // resolved they are no longer placeholders, so they are never re-asked.
    if (pendingUsers.count(id)) {
        // Still waiting on the paced lane and now wanted on screen: asked
        // at once, the queued one drops.
        if (slow || !slowLookups.erase(id))
            return;
    } else {
        if (const auto it = lookupRetryAt.find(id); it != lookupRetryAt.end() && now() < it->second)
            return;
        if (!bot && !hasUserIdPrefix(id))
            return;
        pendingUsers.insert(id);
        if (slow)
            slowLookups.insert(id);
    }
    // Dropped from the paced lane when taken over or resolved another way
    // (a users.list page, an interactive lookup) before its turn.
    prim::Fn<bool()> stale;
    if (slow)
        stale = [this, id] {
            const UserRef r = s.findUser(id);
            return !slowLookups.count(id) || r == kNoUser || !s.user(r).placeholder;
        };
    // A bot id (a bot post without a profile) resolves through bots.info.
    call(
        bot ? "bots.info" : "users.info",
        net::formEncode({{bot ? "bot" : "user", id}}),
        [this, id, bot, slow](const json::Document &doc, const std::string &err) {
            // Taken over by an interactive lookup: that one answers.
            if (slow && !slowLookups.erase(id))
                return;
            pendingUsers.erase(id);
            // A lost connection or a cancel says nothing about the id: the
            // next page asks again. Anything else waits out the backoff.
            if (err == "cancelled" || isTransportError(err))
                return;
            if (!err.empty()) {
                const bool transient = isTransientSlackError(err);
                lookupRetryAt[id] =
                    now() + (transient ? kLookupRetryTransientMs : kUsersRefreshGapMs);
                return;
            }
            lookupRetryAt.erase(id);
            model::User u;
            if (bot) {
                const json::Value o = doc.root()["bot"];
                u.id                = id;
                u.name = u.displayName = std::string(o["name"].str());
                u.avatar               = mapjson::firstIcon(o["icons"]);
                u.bot                  = true;
            } else {
                u = mapjson::toUser(doc.root()["user"]);
                if (u.id.empty()) {
                    lookupRetryAt[id] = now() + kUsersRefreshGapMs;
                    return;
                }
                offRoster.insert(u.id); // only the daily re-probe refreshes it
                probedAt[u.id] = now();
                extrasChanged();
            }
            s.usersChanged(b.mergeUser(std::move(u)));
        },
        lane,
        false,
        std::move(stale)
    );
}

// DM partners and group DM members the roster lacks, on the paced lane: the
// most recently active DMs first, then the group DMs.
void SlackBackend::Read::fetchMissingDmUsers() {
    if (!usersLoaded)
        return; // every peer would look missing; the users load calls again
    std::vector<std::pair<Ts, UserRef>> dms;
    std::vector<UserRef>                members;
    for (ConvRef r = 0; r < s.conversationCount(); ++r) {
        const model::Conversation &c = s.conversation(r);
        if (c.kind == model::ConvKind::Dm)
            dms.emplace_back(c.latest, c.dmUser);
        else if (c.kind == model::ConvKind::Group)
            members.insert(members.end(), c.members.begin(), c.members.end());
    }
    prim::sort(dms.begin(), dms.end(), [](const auto &a, const auto &b) {
        return a.first > b.first;
    });
    for (const auto &[latest, u] : dms)
        fetchUserIfNeeded(u, Lane::Background);
    for (UserRef u : members)
        fetchUserIfNeeded(u, Lane::Background);
}

// Authors the roster doesn't know.
void SlackBackend::Read::resolveAuthors(const std::vector<model::Message> &page) {
    if (!usersLoaded)
        return;
    for (const model::Message &m : page) {
        fetchUserIfNeeded(m.user);
        if (m.isHuddle()) // a huddle row's attendees too
            for (UserRef u : m.extra->huddle.attendees)
                fetchUserIfNeeded(u);
        if (m.extra && !m.extra->call.id.empty()) // a call card's people too
            for (UserRef u : m.extra->call.people)
                fetchUserIfNeeded(u);
    }
}

// Users known only through users.info (Slack Connect peers are never in
// users.list) get a daily refresh, oldest first, capped per pass, on the
// paced lane; DM partners among them, with `partners`, a half-hourly one on
// a budget of their own.
void SlackBackend::Read::reprobeOffRoster(bool partners) {
    const int64_t                   t = now();
    std::unordered_set<std::string> dmPeers;
    if (partners)
        for (ConvRef r = 0; r < s.conversationCount(); ++r) {
            const model::Conversation &c = s.conversation(r);
            if (c.kind == model::ConvKind::Dm && c.dmUser != kNoUser && c.dmUser != s.me)
                dmPeers.insert(s.user(c.dmUser).id);
        }
    std::vector<std::pair<int64_t, std::string>> due, peers;
    for (const std::string &id : offRoster) {
        if (!hasUserIdPrefix(id) || mapjson::isSlackSystemUser(id) || pendingUsers.count(id))
            continue;
        const auto    it   = probedAt.find(id);
        const int64_t last = it == probedAt.end() ? 0 : it->second;
        if (dmPeers.count(id))
            peers.emplace_back(last, id);
        else if (it == probedAt.end() || t - last >= kUsersRefreshGapMs)
            due.emplace_back(last, id);
    }
    prim::sort(due.begin(), due.end());
    if (due.size() > size_t(kMaxUserReprobes))
        due.resize(kMaxUserReprobes);
    prim::sort(peers.begin(), peers.end());
    if (peers.size() > size_t(kMaxPartnerReprobes))
        peers.resize(kMaxPartnerReprobes);
    due.insert(due.end(), peers.begin(), peers.end());
    if (!due.empty())
        extrasChanged();
    for (const auto &[last, id] : due) {
        probedAt[id] = t; // at request time: a failure waits a day
        call(
            "users.info",
            net::formEncode({{"user", id}}),
            [this](const json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return;
                model::User u = mapjson::toUser(doc.root()["user"]);
                if (u.id.empty() || s.findUser(u.id) == kNoUser)
                    return;
                s.usersChanged(b.mergeUser(std::move(u)));
            },
            Lane::Background
        );
    }
}

// users.getPresence answers internal_error for bots,
// system accounts and users not presence-visible to us — skip those, and
// stop sweeping someone after a failed sweep probe.
void SlackBackend::Read::requestPresence(UserRef ref, bool background, bool round) {
    const model::User &u = s.user(ref);
    if (ref == kNoUser || u.placeholder || u.bot || mapjson::isSlackSystemUser(u.id))
        return;
    if (background && presenceUnavailable.count(u.id))
        return;
    const std::string id = u.id;
    if (!background)
        pollDnd({ref}); // a newly opened DM needs its DND status promptly
    call(
        "users.getPresence",
        net::formEncode({{"user", id}}),
        [this, id, background](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                if (background)
                    presenceUnavailable.insert(id);
                return;
            }
            presenceUnavailable.erase(id);
            const bool    active = doc.root()["presence"].str() == "active";
            const UserRef r      = s.findUser(id);
            if (r == kNoUser || s.user(r).active == active)
                return; // unchanged: no repaint per sweep
            s.user(r).active = active;
            s.usersChanged(r);
        },
        background ? Lane::Background : Lane::Normal,
        false,
        // Others' presence draws only in the window: a round still queued
        // when it hides goes unsent (showing it again starts a round).
        round ? prim::Fn<bool()>([this] { return !visible; }) : prim::Fn<bool()>()
    );
}

// The 8 most recently active DM partners every
// round, plus a rotating window of 4 over the rest.
void SlackBackend::Read::pollDmPresence() {
    std::vector<std::pair<Ts, UserRef>> dms;
    for (ConvRef r = 0; r < s.conversationCount(); ++r) {
        const model::Conversation &c = s.conversation(r);
        if (c.kind == model::ConvKind::Dm && c.dmUser != kNoUser && c.dmUser != s.me)
            dms.emplace_back(c.latest, c.dmUser);
    }
    prim::sort(dms.begin(), dms.end(), [](const auto &a, const auto &b) {
        return a.first > b.first;
    });
    // Partners users.getPresence won't answer for (Slack Connect): the
    // presence link streams theirs (session workspaces holding it).
    std::vector<std::string> subs;
    for (const auto &[ts, ref] : dms) {
        const model::User &u = s.user(ref);
        if (!u.bot && (offRoster.count(u.id) || presenceUnavailable.count(u.id)))
            subs.push_back(u.id);
    }
    b.subscribePresence(std::move(subs));
    const size_t n = dms.size(), hot = std::min<size_t>(kPresenceHot, n);
    std::vector<UserRef> selected;
    selected.reserve(kPresenceHot + kPresenceRotate);
    for (size_t i = 0; i < hot; ++i) {
        requestPresence(dms[i].second, true, true);
        selected.push_back(dms[i].second);
    }
    const size_t rest = n - hot;
    if (rest == 0) {
        presenceIdx = 0;
    } else {
        presenceIdx %= rest;
        const size_t batch = std::min<size_t>(kPresenceRotate, rest);
        for (size_t i = 0; i < batch; ++i) {
            const UserRef u = dms[hot + (presenceIdx + i) % rest].second;
            requestPresence(u, true, true);
            selected.push_back(u);
        }
        presenceIdx = (presenceIdx + batch) % rest;
    }
    pollDnd(selected);
}

void SlackBackend::Read::pollDnd(const std::vector<UserRef> &users) {
    if (dndUnavailable || dndInFlight)
        return;
    lastDnd = now();
    std::vector<std::string> ids;
    auto add = [&](UserRef ref) {
        if (ref == kNoUser)
            return;
        const model::User &u = s.user(ref);
        if (!u.id.empty() && !u.bot && !u.placeholder &&
            std::find(ids.begin(), ids.end(), u.id) == ids.end())
            ids.push_back(u.id);
    };
    add(s.me); // keep the footer's DND current even if the pause changed elsewhere
    for (UserRef u : users)
        add(u);
    if (ids.empty())
        return;
    std::string joined;
    for (const std::string &id : ids) {
        if (!joined.empty())
            joined += ',';
        joined += id;
    }
    dndInFlight          = true;
    const uint64_t epoch = dndEpoch;
    call(
        "dnd.teamInfo",
        net::formEncode({{"users", joined}}),
        [this, epoch](const json::Document &doc, const std::string &err) {
            dndInFlight = false;
            if (!err.empty()) {
                if (err == "missing_scope" || err == "not_allowed_token_type" ||
                    err == "method_deprecated" || err == "deprecated_endpoint" ||
                    err == "no_permission")
                    dndUnavailable = true;
                return;
            }
            if (epoch != dndEpoch)
                return; // /dnd or a realtime update changed DND while this was out
            int changed = 0;
            for (const json::Value status : doc.root()["users"]) {
                const UserRef ref = s.findUser(status.key());
                if (ref == kNoUser)
                    continue;
                const bool paused = mapjson::dndPaused(status, base::nowSecs());
                if (s.user(ref).dnd != paused) {
                    s.user(ref).dnd = paused;
                    ++changed;
                }
            }
            if (changed)
                s.usersChanged();
        },
        Lane::Background
    );
}

void SlackBackend::Read::refreshSelfPresence(prim::Fn<void()> then) {
    // No "user": Slack answers the rich self snapshot (online, manual_away…).
    ++selfPresenceInFlight;
    call(
        "users.getPresence",
        {},
        [this, then = std::move(then)](const json::Document &doc, const std::string &err) {
            if (selfPresenceInFlight > 0)
                --selfPresenceInFlight;
            if (err == "cancelled")
                return;
            if (err.empty()) {
                const json::Value  o    = doc.root();
                const SelfPresence prev = self;
                self.loaded             = true;
                self.active             = o["presence"].str() == "active";
                self.online             = o["online"].boolean();
                self.manualAway         = o["manual_away"].boolean();
                bool changed = !prev.loaded || prev.active != self.active ||
                               prev.online != self.online || prev.manualAway != self.manualAway;
                if (s.me != kNoUser && s.user(s.me).active != self.active) {
                    s.user(s.me).active = self.active;
                    changed             = true;
                }
                // My presence is a value the footer follows: a new
                // manual_away alone must reach it too.
                if (changed && s.me != kNoUser)
                    s.usersChanged(s.me);
            }
            if (then)
                then();
        }
    );
}

// ── Stars and saved items ───────────────────────────────────────────────────

// stars.list is the only read path for conversation stars. Only rows whose
// SERVER state moved since the previous snapshot change, which
// never fights a local toggle still on its way.
void SlackBackend::Read::refreshStarred() {
    if (starsInFlight)
        return;
    lastStarred = now();
    if (starsUnavailable)
        return;
    starsInFlight = true;
    auto ids = std::make_shared<std::vector<std::string>>();
    paginate(
        "stars.list",
        "limit=200",
        "items",
        [ids](const json::Value &items) { mapjson::starredConversationIds(items, *ids); },
        [this, ids](const std::string &err) {
            starsInFlight = false;
            if (!err.empty()) {
                if (isMethodUnavailable(err))
                    starsUnavailable = true;
                return;
            }
            std::unordered_set<std::string> now(ids->begin(), ids->end());
            for (ConvRef r = 0; r < s.conversationCount(); ++r) {
                const std::string &id   = s.conversation(r).id;
                const bool         star = now.count(id) > 0;
                if (starsPrimed && star == (serverStars.count(id) > 0))
                    continue;
                if (s.conversation(r).starred != star)
                    s.updateConversation(r, [star](model::Conversation &c) { c.starred = star; });
            }
            serverStars = std::move(now);
            starsPrimed = true;
        }
    );
}

// users.channelSections.list (session tokens only): the custom sidebar
// sections. Never while an edit of ours is in flight: the list could predate
// it (sectionWriteDone lists again once they are all in). The endpoint pages
// with a top-level `cursor`; every page is accumulated before a confirmed
// snapshot replaces the Store.
void SlackBackend::Read::refreshSections() {
    lastSections = now();
    if (!session || sectionsUnavailable)
        return;
    if (sectionWrites > 0) {
        sectionsStale = true;
        return;
    }
    if (sectionListsInFlight > 0 && !sectionsStale)
        return;
    sectionsStale = false; // this request is the pending refresh
    auto req      = std::make_shared<SectionsRequest>();
    req->request  = ++sectionListRequest;
    req->gen      = sectionMutationGen;
    ++sectionListsInFlight;
    refreshSectionsPage(std::move(req));
}

void SlackBackend::Read::refreshSectionsPage(std::shared_ptr<SectionsRequest> req) {
    std::string form;
    if (!req->cursor.empty())
        form = "cursor=" + net::percentEncode(req->cursor);
    call(
        "users.channelSections.list",
        std::move(form),
        [this, req = std::move(req)](const json::Document &doc, const std::string &err) mutable {
            const auto finish = [this] {
                if (sectionListsInFlight > 0)
                    --sectionListsInFlight;
            };
            // A newer request (or an already discarded one) owns the answer.
            if (req->request != sectionListRequest) {
                finish();
                return; // discard only: the newer request will handle it
            }
            if (!err.empty()) {
                finish();
                if (isMethodUnavailable(err))
                    sectionsUnavailable = true;
                sectionsStale = true; // the tick retries; no tight loop
                return;
            }
            if (req->gen != sectionMutationGen || sectionWrites > 0) {
                finish();
                sectionsStale = true;
                if (sectionWrites == 0)
                    refreshSections();
                return;
            }
            if (!doc.root().has("channel_sections") || !doc.root()["channel_sections"].isArray()) {
                finish();
                sectionsStale = true;
                return;
            }
            mapjson::appendSections(doc.root(), req->records);
            const std::string next(doc.root()["cursor"].str());
            if (!next.empty()) {
                if (next == req->cursor) { // a server repeating a cursor
                    finish();
                    sectionsStale = true;
                    return;
                }
                req->cursor = next;
                refreshSectionsPage(std::move(req));
                return;
            }
            // The last page: the whole section list is now known.
            finish();
            std::vector<model::Store::Section> list;
            std::unordered_set<std::string>    redacted;
            systemSections.clear();
            mapjson::toSections(req->records, list, systemSections, redacted);
            s.setSectionsSnapshot(std::move(list), std::move(redacted));
            sectionsStale = false;
        }
    );
}

void SlackBackend::Read::sectionWriteDone(const std::string &err) {
    if (sectionWrites > 0)
        --sectionWrites;
    if (!err.empty() && err != "cancelled")
        LOG_WARN("slack", "users.channelSections: %s", err.c_str());
    // A refused edit is undone by Slack's own list.
    if (!err.empty())
        sectionsStale = true;
    if (sectionWrites == 0 && sectionsStale)
        refreshSections();
}

// The edits: shown in the Store at once (the local defaults), then sent; a
// refused one is set right by the list that follows it.
namespace {
// [{"channel_section_id":…,"channel_ids":[…]}] (bulkUpdate's insert/remove).
std::string sectionChannels(const std::string &section, const std::string &channel) {
    json::Writer w;
    w.beginArray().beginObject();
    w.key("channel_section_id").value(section);
    w.key("channel_ids").beginArray().value(channel).endArray();
    w.endObject().endArray();
    return w.str();
}
} // namespace

void SlackBackend::sectionCall(
    std::string_view method, std::string form, prim::Fn<void(const json::Document &)> onOk
) {
    ++_read->sectionWrites;
    ++_read->sectionMutationGen;
    if (_read->sectionListsInFlight > 0)
        _read->sectionsStale = true; // that list predates this edit
    api(method,
        std::move(form),
        [this, onOk = std::move(onOk)](const json::Document &doc, const std::string &err) {
            if (err.empty() && onOk)
                onOk(doc);
            if (!err.empty() && err != "cancelled" && onError)
                onError(i18n::arg(i18n::tr("Couldn't change the sidebar sections: %1"), err));
            if (err != "cancelled")
                _read->sectionWriteDone(err);
        });
}

void SlackBackend::createSection(std::string name, std::string emoji, ConvRef first) {
    std::string form;
    addParam(form, "name", name);
    // This undocumented endpoint requires the emoji key even when no emoji
    // is selected. Omitting it returns invalid_arguments; an empty value is valid.
    addParam(form, "emoji", emoji);
    // The id is Slack's: the section shows once it answers.
    sectionCall(
        "users.channelSections.create",
        std::move(form),
        [this, name, emoji, first](const json::Document &doc) {
            const std::string id(doc.root()["channel_section_id"].str());
            if (id.empty())
                return;
            std::vector<model::Store::Section> all = _store.sections();
            all.insert(all.begin(), model::Store::Section{id, name, emoji, {}});
            _store.setSections(std::move(all));
            _read->sectionsStale = true; // a list brings its place in Slack's chain
            if (first != kNoConv)
                moveToSection(first, id);
        }
    );
}

// users.channelSections.set: the section's name and emoji (both always:
// one not sent is cleared), and with `next` its place. A rename must not
// send next_channel_section_id (invalid_arguments). Afterwards Slack's
// list sets the chain right.
void SlackBackend::setSection(const std::string &id, std::string_view next) {
    const model::Store::Section *sec = _store.findSection(id);
    if (!sec)
        return;
    std::string form;
    addParam(form, "channel_section_id", id);
    addParam(form, "name", sec->name);
    addParam(form, "emoji", sec->emoji);
    if (!next.empty())
        addParam(form, "next_channel_section_id", next);
    sectionCall("users.channelSections.set", std::move(form), [this](const json::Document &) {
        _read->sectionsStale = true;
    });
}

void SlackBackend::updateSection(const std::string &id, std::string name, std::string emoji) {
    Backend::updateSection(id, std::move(name), std::move(emoji));
    setSection(id, {});
}

void SlackBackend::deleteSection(const std::string &id) {
    Backend::deleteSection(id);
    sectionCall(
        "users.channelSections.delete", net::formEncode({{"channel_section_id", id}}),
        [this](const json::Document &) { _read->sectionsStale = true; }
    );
}

void SlackBackend::moveToSection(ConvRef conv, const std::string &id) {
    if (conv >= _store.conversationCount())
        return;
    const model::Conversation   &cv      = _store.conversation(conv);
    const std::string            channel = cv.id;
    const model::Store::Section *from    = _store.sectionOf(channel);
    const std::string            old     = from ? from->id : std::string();
    if (old == id)
        return;
    // Out of a custom section: put Slack Connect conversations back in
    // Slack's own slack_connect system section, not ordinary Channels/DMs.
    std::string to = id;
    if (to.empty()) {
        const bool app = cv.kind == model::ConvKind::Dm && cv.dmUser != model::kNoUser &&
                         _store.user(cv.dmUser).bot;
        const char *defaultType =
            app ? "recent_apps" : cv.isDirect() ? "direct_messages" : "channels";
        auto it = _read->systemSections.find(
            cv.extShared.value_or(false) && !app ? "slack_connect" : defaultType
        );
        if (it == _read->systemSections.end())
            it = _read->systemSections.find(defaultType); // older API responses
        if (it != _read->systemSections.end())
            to = it->second;
    }
    Backend::moveToSection(conv, id);
    std::string form;
    if (!to.empty())
        addParam(form, "insert", sectionChannels(to, channel));
    if (!old.empty())
        addParam(form, "remove", sectionChannels(old, channel));
    sectionCall("users.channelSections.channels.bulkUpdate", std::move(form), {});
}

void SlackBackend::moveSection(const std::string &id, int step) {
    // Slack chains its sections: one step up puts this one before its upper
    // neighbour; one down puts the lower neighbour before it.
    const auto &all = _store.sections();
    size_t      i   = 0;
    while (i < all.size() && all[i].id != id)
        ++i;
    const int64_t j = int64_t(i) + step;
    if (i >= all.size() || j < 0 || j >= int64_t(all.size()))
        return;
    const std::string other = all[size_t(j)].id;
    const std::string first = step < 0 ? id : other, second = step < 0 ? other : id;
    Backend::moveSection(id, step);
    setSection(first, second);
}

// saved.list (session tokens only): "save for later"
// items and their due times, diffed against the previous snapshot as above.
void SlackBackend::Read::refreshSaved() {
    if (savedInFlight)
        return;
    lastSaved = now();
    if (!session || savedUnavailable)
        return;
    savedInFlight = true;
    call(
        "saved.list",
        "limit=50&filter=saved",
        [this](const json::Document &doc, const std::string &err) {
            savedInFlight = false;
            if (!err.empty()) {
                if (isMethodUnavailable(err))
                    savedUnavailable = true;
                return;
            }
            std::unordered_map<std::string, int64_t>      fresh;
            std::vector<std::tuple<ConvRef, Ts, int64_t>> refs; // + date_created
            for (const json::Value it : doc.root()["saved_items"]) {
                if (it["item_type"].str() != "message" || it["state"].str() == "completed" ||
                    it["is_archived"].boolean())
                    continue;
                const ConvRef c  = s.findConversation(it["item_id"].str());
                const Ts      ts = model::parseTs(it["ts"].str());
                if (c == kNoConv || !ts)
                    continue;
                fresh[threadKey(c, ts)] = it["date_due"].integer();
                refs.emplace_back(c, ts, it["date_created"].integer());
            }
            auto apply = [this](ConvRef c, Ts ts, bool saved, int64_t due, int64_t savedAt) {
                s.setSaved(c, ts, saved, due, savedAt); // + the Saved messages page
            };
            for (const auto &[c, ts, created] : refs) {
                const std::string k     = threadKey(c, ts);
                const auto        it    = serverSaved.find(k);
                const bool        known = it != serverSaved.end();
                const auto       *item  = s.findSaved(c, ts);
                const bool        have  = item != nullptr;
                if (localUnsaved.count(k))
                    continue; // cancelled here: a stale server answer must not resurrect it
                if (known && !have)
                    continue; // locally removed a confirmed item: keep it removed
                if (known && have && item->due != it->second && fresh[k] == it->second)
                    continue; // local reminder change waits until the server catches up
                if (!savedPrimed || !known || it->second != fresh[k] || !have)
                    apply(c, ts, true, fresh[k], created);
            }
            for (const auto &[k, due] : serverSaved)
                if (!fresh.count(k)) {
                    apply(keyConv(k), keyTs(k), false, 0, 0);
                    localUnsaved.erase(k);
                }
            serverSaved = std::move(fresh);
            savedPrimed = true;
            extrasChanged();
            armReminders();
        }
    );
}

void SlackBackend::Read::noteLocalSaved(ConvRef c, Ts ts, bool saved) {
    const std::string k = threadKey(c, ts);
    if (saved)
        localUnsaved.erase(k);
    else
        localUnsaved.insert(k);
}

// The messages still waiting to be posted. A session lists the web client's
// dated drafts (drafts.list; chat.scheduledMessages.list refuses its token),
// a token Slack's scheduled messages. Either way the list replaces the
// Store's, and a re-list follows each due time so a sent one goes.
void SlackBackend::Read::refreshScheduled() {
    if (scheduledInFlight) {
        scheduledAgain = true;
        return;
    }
    lastScheduled = now();
    if (scheduledUnavailable)
        return;
    scheduledInFlight = true;
    const bool        drafts = session;
    const char *const method = drafts ? "drafts.list" : "chat.scheduledMessages.list";
    call(
        method,
        drafts ? "is_active=true&limit=100" : "limit=100",
        [this, drafts, method](const json::Document &doc, const std::string &err) {
            scheduledInFlight = false;
            const auto again  = [this] {
                if (!scheduledAgain)
                    return;
                scheduledAgain = false;
                refreshScheduled();
            };
            if (!err.empty()) {
                if (isMethodUnavailable(err)) {
                    LOG_INFO(
                        "slack", "%s: %s, not listing scheduled messages", method, err.c_str()
                    );
                    scheduledUnavailable = true;
                }
                again();
                return;
            }
            const auto secs = mapjson::epochSecs; // a number or a string
            std::vector<model::Store::ScheduledItem> items;
            for (const json::Value d : doc.root()[drafts ? "drafts" : "scheduled_messages"]) {
                model::Store::ScheduledItem it;
                if (drafts) {
                    // Only dated drafts are scheduled; a sent or deleted one
                    // may linger in the list.
                    it.at = secs(d["date_scheduled"]);
                    if (it.at <= 0 || d["is_sent"].boolean() || d["is_deleted"].boolean())
                        continue;
                    const json::Value dest = d["destinations"][0];
                    it.id                  = std::string(d["id"].str());
                    it.version             = std::string(d["last_updated_ts"].str());
                    it.conv                = s.findConversation(dest["channel_id"].str());
                    it.thread              = model::parseTs(dest["thread_ts"].str());
                    it.text                = mapjson::blocksToMrkdwn(d["blocks"]);
                } else {
                    // No thread in this list: a reply can't be sent early.
                    it.id          = std::string(d["id"].str());
                    it.at          = secs(d["post_at"]);
                    it.conv        = s.findConversation(d["channel_id"].str());
                    it.threadKnown = false;
                    it.text        = std::string(d["text"].str());
                }
                if (!it.id.empty() && it.conv != kNoConv)
                    items.push_back(std::move(it));
            }
            int64_t soonest = 0;
            for (const auto &it : items)
                if (!soonest || it.at < soonest)
                    soonest = it.at;
            s.setScheduled(std::move(items));
            if (soonest) {
                const uint64_t wake = ++scheduledWake;
                const int64_t  ms   = std::max<int64_t>(
                    (soonest - base::nowSecs()) * 1000 + kScheduledSentSlackMs,
                    kScheduledSentSlackMs
                );
                later(ms, [this, wake] {
                    if (wake == scheduledWake)
                        refreshScheduled();
                });
            }
            again();
        }
    );
}

void SlackBackend::refreshScheduled() {
    _read->refreshScheduled();
}

// ── Message reminders ───────────────────────────────────────────────────────

// Wake at the nearest due reminder (or deferred retry) not fired yet:
// future due times sleep at most 6 h; deferred ones follow their bounded
// backoff instead of spinning on a past due time.
void SlackBackend::Read::armReminders() {
    if (reminderTimer)
        b._app.cancelTimer(reminderTimer);
    reminderTimer = 0;
    // Forget deferred state for items that are gone, fired or rescheduled.
    for (auto it = reminderDeferred.begin(); it != reminderDeferred.end();) {
        const ConvRef c = keyConv(it->first);
        const Ts      ts = keyTs(it->first);
        const model::Store::SavedItem *saved =
            c < s.conversationCount() ? s.findSaved(c, ts) : nullptr;
        if (!saved || saved->fired || saved->due <= 0 || saved->due != it->second.due)
            it = reminderDeferred.erase(it);
        else
            ++it;
    }
    const int64_t tWall = base::nowSecs();
    const int64_t tNow  = now();
    int64_t       wait  = 0;
    auto          consider = [&](int64_t ms) {
        if (ms < 1)
            ms = 1;
        if (!wait || ms < wait)
            wait = ms;
    };
    for (const model::Store::SavedItem &it : s.savedList()) {
        if (it.due <= 0 || it.fired)
            continue;
        const std::string key = threadKey(it.conv, it.ts);
        if (reminderAttempting.count(key))
            continue;
        if (it.due > tWall) {
            const int64_t secs = std::clamp<int64_t>(it.due - tWall, 1, kMaxReminderSleepSecs);
            consider(secs * 1000);
        } else if (const auto d = reminderDeferred.find(key); d != reminderDeferred.end()) {
            consider(d->second.retryAt - tNow);
        } else {
            consider(1000); // due without an attempt pending: fire soon
        }
    }
    if (!wait)
        return;
    const int64_t realMs = std::clamp<int64_t>(wait / speed, 1, INT32_MAX);
    reminderTimer = b._app.addTimer(int(realMs), false, [this] {
        reminderTimer = 0;
        fireDueReminders();
    });
}

// Each due reminder is announced (unless it is over a week late — a machine
// that was off — which goes quietly) and only marked fired once delivery
// actually happened. A paused/disabled/muted delivery leaves it due for a
// bounded retry, and a quiet late one is saved immediately. The item stays
// listed either way.
void SlackBackend::Read::fireDueReminders() {
    const int64_t                              t    = base::nowSecs();
    const int64_t                              mono = now();
    // A copy: marking one fired reorders the Store's list.
    const std::vector<model::Store::SavedItem> items = s.savedList();
    bool                                       changed = false;
    for (const model::Store::SavedItem &it : items) {
        if (it.due <= 0 || it.fired || it.due > t)
            continue;
        const std::string key = threadKey(it.conv, it.ts);
        if (reminderAttempting.count(key))
            continue;
        if (t - it.due > kMaxReminderLatenessSecs) {
            reminderDeferred.erase(key);
            s.setReminderFired(it.conv, it.ts, true);
            changed = true;
            continue;
        }
        if (const auto d = reminderDeferred.find(key); d != reminderDeferred.end()) {
            if (d->second.due != it.due) {
                reminderDeferred.erase(d);
            } else if (d->second.retryAt > mono) {
                continue;
            }
        }
        reminderAttempting.insert(key);
        announceReminder(it.conv, it.ts, it.due);
    }
    // Even a week-late reminder fired quietly must persist its fired state.
    if (changed)
        extrasChanged();
    armReminders();
}

// The notification wants the message's text; a reminder whose preview isn't
// known looks it up first (once), then reports the delivery result back.
void SlackBackend::Read::announceReminder(ConvRef c, Ts ts, int64_t due) {
    const std::string key = threadKey(c, ts);
    const auto        finish = [this, c, ts, key, due](bool delivered) {
        reminderAttempting.erase(key);
        if (c < s.conversationCount()) {
            const model::Store::SavedItem *saved = s.findSaved(c, ts);
            if (saved && !saved->fired && saved->due == due) {
                if (delivered) {
                    reminderDeferred.erase(key);
                    s.setReminderFired(c, ts, true);
                    extrasChanged();
                } else {
                    DeferredReminder &d = reminderDeferred[key];
                    if (d.due != due) {
                        d          = DeferredReminder{};
                        d.due      = due;
                    }
                    if (d.failures < 6)
                        ++d.failures;
                    const int64_t delay = std::min<int64_t>(
                        kReminderRetryMaxMs,
                        kReminderRetryMinMs << std::min(d.failures - 1, 4)
                    );
                    d.retryAt = now() + delay;
                }
            } else {
                reminderDeferred.erase(key);
            }
        } else {
            reminderDeferred.erase(key);
        }
        armReminders();
    };
    auto deliver = [this, c, ts, key, due, finish]() {
        if (c >= s.conversationCount() || !s.findSaved(c, ts)) {
            finish(true);
            return;
        }
        bool delivered = true;
        if (b.onReminderDue) {
            auto fn   = b.onReminderDue;
            delivered = fn(c, ts);
        }
        finish(delivered);
    };
    const model::Store::SavedItem *it = s.findSaved(c, ts);
    if (!it) {
        reminderAttempting.erase(key);
        armReminders();
        return;
    }
    if (it->previewed) {
        deliver();
        return;
    }
    if (const model::Message *m = s.findMessage(c, ts)) {
        s.setSavedPreview(c, ts, m);
        extrasChanged();
        deliver();
        return;
    }
    b.loadMessage(c, ts, [this, c, ts, deliver](bool ok, model::Message m) mutable {
        if (c < s.conversationCount() && s.findSaved(c, ts)) {
            s.setSavedPreview(c, ts, ok ? &m : nullptr);
            extrasChanged();
        }
        deliver();
    });
}

// ── Dead conversations ──────────────────────────────────────────────────────

void SlackBackend::Read::markDead(const std::string &id) {
    if (!id.empty() && dead.insert(id).second)
        extrasChanged();
}

void SlackBackend::Read::markAlive(const std::string &id) {
    if (dead.erase(id))
        extrasChanged();
}

// A fresh roster revives what it lists — a DM
// only once its peer is known and not deactivated.
void SlackBackend::Read::reconcileDead() {
    if (dead.empty())
        return;
    for (ConvRef r = 0; r < s.conversationCount(); ++r) {
        const model::Conversation &c = s.conversation(r);
        if (!c.member || !dead.count(c.id))
            continue;
        if (c.kind == model::ConvKind::Dm) {
            const model::User &u = s.user(c.dmUser);
            if (u.placeholder || u.deleted)
                continue;
        }
        markAlive(c.id);
    }
}

// ── Huddles ─────────────────────────────────────────────────────────────────

void SlackBackend::Read::applyHuddleRoom(ConvRef c, const json::Value &messages) {
    mapjson::HuddleRoom h;
    if (c >= s.conversationCount() || !mapjson::newestHuddleRoom(messages, s, h))
        return;
    b.setHuddle(c, h.active, std::move(h.link), std::move(h.participants));
}

void SlackBackend::setHuddle(
    ConvRef c, bool active, std::string link, std::vector<UserRef> participants
) {
    if (c >= _store.conversationCount())
        return;
    const model::Conversation &x = _store.conversation(c);
    if (x.huddleActive == active && x.huddleLink == link && x.huddleParticipants == participants)
        return;
    _store.updateConversation(c, [&](model::Conversation &y) {
        y.huddleActive       = active;
        y.huddleLink         = std::move(link);
        y.huddleParticipants = std::move(participants);
    });
}

// A thread I follow, or
// one I started.
bool SlackBackend::threadFollowed(ConvRef c, Ts root) const {
    const std::string key = threadKey(c, root);
    if (_read->followed.count(key))
        return true;
    if (_read->unfollowed.count(key))
        return false;
    const model::Message *r = _store.findMessage(c, root);
    return r && _store.me != kNoUser && r->user == _store.me;
}

// subscriptions.thread.add / remove: internal methods, session tokens only,
// while Slack takes them.
bool SlackBackend::canFollowThread(ConvRef c, Ts root) const {
    return c < _store.conversationCount() && root && _creds.sessionAuth() && !_followUnavailable;
}

void SlackBackend::resolveUser(UserRef u) {
    _read->fetchUserIfNeeded(u);
}

void SlackBackend::resolveUserForTest(UserRef u, bool background) {
    _read->fetchUserIfNeeded(u, background ? Read::Lane::Background : Read::Lane::Normal);
}

void SlackBackend::requestPresence(UserRef u) {
    if (u != kNoUser && u != _store.me)
        _read->requestPresence(u, false);
}

// ── Mentioned channels ──────────────────────────────────────────────────────

void SlackBackend::resolveChannel(const std::string &id) {
    Read &r = *_read;
    if (id.empty() || _store.findConversation(id) != kNoConv || _store.channelName(id) ||
        !r.pendingChannels.insert(id).second)
        return;
    r.call(
        "conversations.info",
        net::formEncode({{"channel", id}}),
        [this, id](const json::Document &doc, const std::string &err) {
            _read->pendingChannels.erase(id); // a passing failure tries again later
            if (err == "channel_not_found") {
                _store.setChannelName(id, {});
                return;
            }
            const std::string_view name = doc.root()["channel"]["name"].str();
            if (err.empty() && !name.empty())
                _store.setChannelName(id, std::string(name));
        },
        Read::Lane::Background
    );
}

// ── History and threads ─────────────────────────────────────────────────────

// Maps a page (any order) oldest first. History pages are top-level lists,
// except that a thread_broadcast reply appears there too while keeping its
// thread_ts: Slack shows that reply in the channel and in its original
// thread. Local state the server doesn't echo (my saved flag) carries over.
std::vector<model::Message>
SlackBackend::Read::mapPage(ConvRef c, const json::Value &arr, bool topLevel) {
    std::vector<model::Message> page;
    page.reserve(arr.size());
    for (const json::Value v : arr) {
        model::Message m = mapjson::toMessage(v, s);
        if (!m.ts)
            continue;
        if (topLevel && m.isReply() && !m.isBroadcast())
            m.threadTs = 0;
        if (const model::Message *old = s.findMessage(c, m.ts)) {
            m.saved = old->saved;
            m.preserveBroadcastContext(*old);
        } else
            m.saved = s.findSaved(c, m.ts) != nullptr;
        page.push_back(std::move(m));
    }
    model::sortByTs(page);
    page.erase(
        std::unique(
            page.begin(),
            page.end(),
            [](const model::Message &a, const model::Message &b) { return a.ts == b.ts; }
        ),
        page.end()
    );
    return page;
}

void SlackBackend::loadHistory(ConvRef conv, Ts before, Done done) {
    const std::string &id = convId(conv);
    if (id.empty()) {
        _app.post([done, alive = _alive] {
            if (*alive && done)
                done(false, "channel_not_found");
        });
        return;
    }
    // Paging with next_cursor or `latest` (exclusive) gives the same page.
    std::string form = net::formEncode({{"channel", id}, {"limit", kHistoryLimit}});
    if (before)
        form.append(str::concat({"&latest=", model::formatTs(before), "&inclusive=false"}));
    else if (conv == _read->openConv)
        _read->lastFg = _read->now(); // the open chat's head: the poll waits its turn
    _read->call(
        "conversations.history",
        std::move(form),
        [this, conv, before, done = std::move(done)](
            const json::Document &doc, const std::string &err
        ) {
            if (!err.empty()) {
                LOG_WARN("slack", "conversations.history: %s", err.c_str());
                if (done)
                    done(false, err);
                return;
            }
            std::vector<model::Message> page = _read->mapPage(conv, doc.root()["messages"], true);
            _read->resolveAuthors(page);
            if (!before)
                _read->applyHuddleRoom(conv, doc.root()["messages"]);
            const bool more  = doc.root()["has_more"].boolean();
            const bool empty = page.empty();
            _store.addPage(conv, std::move(page));
            const std::string id = _store.conversation(conv).id;
            if (empty) {
                if (_store.conversation(conv).latest == 0) {
                    _read->setKnownEmpty(id, true);
                    _read->unknownZero.erase(id);
                }
            } else {
                _read->setKnownEmpty(id, false);
            }
            if (_store.conversation(conv).hasMoreBefore != more)
                _store.updateConversation(conv, [more](model::Conversation &c) {
                    c.hasMoreBefore = more;
                });
            if (done)
                done(true, {});
        }
    );
}

void SlackBackend::loadThread(ConvRef conv, Ts root, Done done) {
    _read->loadThreadPages(conv, root, false, std::move(done));
}

// conversations.replies, every page (oldest first; the first row is the
// root). live: a refresh of the open thread — replies that are new to us are
// delivered as live messages (badges, reply counters).
void SlackBackend::Read::loadThreadPages(ConvRef c, Ts root, bool live, Backend::Done done) {
    const std::string &id = b.convId(c);
    if (id.empty() || !root) {
        if (done)
            later(0, [done] { done(false, "thread_not_found"); });
        return;
    }
    struct Acc {
        std::vector<model::Message> replies;
        model::Message              rootMsg;
        bool                        haveRoot = false;
        std::vector<char>           parentIsMe; // per reply
        // A live refresh's pre-refresh baseline: what was already known
        // before the thread load's own response can update the Store root.
        Ts                          liveBase = 0;
    };
    const auto key     = threadKey(c, root);
    auto      &loads   = threadLoads[key];
    const auto request = ++loads.issued;
    ++loads.pending;
    auto acc = std::make_shared<Acc>();
    if (live) {
        rememberThreadHistory();
        acc->liveBase = std::max(newestHeldReply(c, root), openThreadHistory);
    }
    paginate(
        "conversations.replies",
        net::formEncode({{"channel", id}, {"ts", model::formatTs(root)}, {"limit", kHistoryLimit}}),
        "messages",
        [this, c, root, acc](const json::Value &arr) {
            // A copy: toMessage may intern a user, which moves the users.
            const std::string me = s.user(s.me).id;
            for (const json::Value v : arr) {
                model::Message m = mapjson::toMessage(v, s);
                if (m.ts == root) {
                    acc->rootMsg  = std::move(m);
                    acc->haveRoot = true;
                } else if (m.ts) {
                    m.threadTs                = root;
                    const model::Message *old = s.findMessage(c, m.ts);
                    m.saved                   = old ? old->saved : s.findSaved(c, m.ts) != nullptr;
                    acc->parentIsMe.push_back(!me.empty() && v["parent_user_id"].str() == me);
                    acc->replies.push_back(std::move(m));
                }
            }
        },
        [this, c, root, live, acc, key, request, done = std::move(done)](const std::string &err) {
            auto      &loads = threadLoads[key];
            const bool stale = request < loads.applied;
            if (!stale && err.empty())
                loads.applied = request;
            if (!--loads.pending)
                threadLoads.erase(key);
            if (stale) {
                // The caller can use the newer timeline already in the Store.
                if (done)
                    done(true, {});
                return;
            }
            if (!err.empty()) {
                LOG_WARN("slack", "conversations.replies: %s", err.c_str());
                if (done)
                    done(false, err);
                return;
            }
            if (c >= s.conversationCount()) { // the Store was cleared meanwhile
                if (done)
                    done(false, "channel_not_found");
                return;
            }
            resolveAuthors(acc->replies);
            // Every page was read, so the set is complete: a reply we hold
            // that the server no longer has was deleted elsewhere.
            std::vector<const model::Message *> have = s.threadTimeline(c, root);
            Ts                                  newest = 0;
            for (size_t i = have.size(); i-- > 0;)
                if (serverCopy(*have[i])) {
                    newest = have[i]->ts;
                    break;
                }
            if (!have.empty()) {
                std::vector<Ts> fetched, gone;
                fetched.reserve(acc->replies.size());
                for (const model::Message &x : acc->replies)
                    fetched.push_back(x.ts);
                prim::sort(fetched.begin(), fetched.end());
                for (const model::Message *m : have)
                    if (serverCopy(*m) &&
                        !std::binary_search(fetched.begin(), fetched.end(), m->ts))
                        gone.push_back(m->ts);
                for (Ts ts : gone)
                    s.removeMessage(c, ts);
            }
            // Also exclude replies loaded while the request was in flight.
            // With no baseline the first response is history, not arrivals.
            const Ts floor = std::max(newest, acc->liveBase);
            if (live && floor)
                for (size_t i = 0; i < acc->replies.size(); ++i) {
                    const auto &reply = acc->replies[i];
                    // A broadcast older than the channel page is history
                    // even when the thread's last known reply is older still.
                    if (reply.ts <= floor ||
                        (reply.isBroadcast() && s.conversation(c).canPageTo(reply.ts)))
                        continue;
                    inject(c, reply.clone(), acc->parentIsMe[i]);
                }
            if (!acc->replies.empty())
                s.addPage(c, std::move(acc->replies), model::Store::PageSource::ThreadReplies);
            // A root in the loaded history gets its thread fields refreshed;
            // an older one is kept beside the replies for the thread view.
            // Applied after the arrivals so its authoritative reply_count is
            // not incremented again by addMessage.
            if (acc->haveRoot) {
                std::vector<model::Message> one;
                one.push_back(std::move(acc->rootMsg));
                resolveAuthors(one);
                s.setThreadRoot(c, std::move(one.front()));
            }
            if (done)
                done(true, {});
        },
        kMaxThreadPages
    );
}

void SlackBackend::Read::reconcileMissingBroadcasts(ConvRef c, const std::vector<Ts> &missing) {
    for (Ts ts : missing) {
        const model::Message *m = s.findMessage(c, ts);
        if (!m || !serverCopy(*m))
            continue;
        if (!m->isBroadcast()) {
            s.removeMessage(c, ts);
            continue;
        }
        const std::string key = threadKey(c, m->threadTs);
        if (!broadcastReconciling.insert(key).second)
            continue;
        // A history page cannot say whether the channel copy was removed or
        // the whole reply was deleted. The complete thread answer can.
        loadThreadPages(c, m->threadTs, false, [this, key](bool, const std::string &) {
            broadcastReconciling.erase(key);
        });
    }
}

// A cached broadcast may be just one of many replies known at open. Freeze
// the first available root tip: later polls can announce a new latest_reply
// several polls before conversations.replies actually returns its body.
void SlackBackend::Read::rememberThreadHistory() {
    if (!openThread || openThreadHistory)
        return;
    if (const model::Message *root = s.findMessage(openConv, openThread))
        openThreadHistory = root->latestReply ? root->latestReply : root->replyCount ? 0 : root->ts;
}

void SlackBackend::setActiveConversation(ConvRef conv, Ts thread) {
    Read &r = *_read;
    if (r.openConv != conv) {
        // The newly opened chat is polled on the next tick (the shared
        // cooldown resets, so hopping between chats can't starve one).
        r.lastFg = 0;
    }
    if (r.openConv != conv || r.openThread != thread)
        r.openThreadHistory = 0;
    r.openConv   = conv;
    r.openThread = thread;
    r.rememberThreadHistory();
    if (!r.cache || conv == kNoConv || conv >= _store.conversationCount())
        return;
    // Opening a conversation: the cached messages show at once, the network
    // page is merged in when it comes (which is this open's head fetch: the
    // poll waits its turn); and this is the chat to reopen.
    r.cache->setLastConversation(conv);
    if (const Ts newest = r.cache->loadMessages(conv)) {
        r.lastFg = r.now();
        r.refreshCachedHead(conv, newest);
    }
}

// ── The workspace cache ─────────────────────────────────────────────────────

bool SlackBackend::openCache(std::string dir) {
    Read &r = *_read;
    if (r.cache)
        return false;
    r.cache             = std::make_unique<cache::WorkspaceCache>(_app, _store, std::move(dir));
    r.cache->saveExtras = [&r](json::Writer &w) { r.saveExtras(w); };
    json::Document meta;
    const bool     warm = r.cache->load(&meta);
    if (warm)
        r.loadExtras(meta.root()["x"]);
    // Mutes cached before Slack's list was ever read here were set in this
    // app: kept local when the first list doesn't have them (adoptMuted).
    if (warm && !_muteSynced)
        for (ConvRef c = 0; c < _store.conversationCount(); ++c)
            if (_store.conversation(c).muted)
                _mutedCached.insert(_store.conversation(c).id);
    // A cache written before toUser flagged them still says is_bot=false.
    for (const char *id : {"USLACKBOT", "USLACK"})
        if (const UserRef u = _store.findUser(id); u != kNoUser)
            _store.user(u).bot = true;
    return warm;
}

void SlackBackend::closeCache(bool keep) {
    if (_read->cache)
        _read->cache->close(keep);
}

ConvRef SlackBackend::lastConversation() const {
    return _read->cache ? _store.findConversation(_read->cache->lastConversation()) : kNoConv;
}

bool SlackBackend::connecting() const {
    return _read->connectPending > 0;
}

// A saved item's preview as meta.json keeps it: the card shows one line, so
// a long message is cut (at a character, never inside a <@U…> token).
namespace {
std::string previewText(const std::string &text) {
    constexpr size_t kMax = 600;
    if (text.size() <= kMax)
        return text;
    size_t       n    = utf8::truncateAt(text, kMax);
    const size_t open = text.rfind('<', n);
    if (open != std::string::npos && text.find('>', open) >= n)
        n = open;
    return text.substr(0, n);
}
} // namespace

// What only this backend knows, kept in meta.json's "x": the saved items
// (the saved flag of a message not loaded yet, and
// what to unsave when the server's list drops it), the threads I follow
// (a reply right after a start still badges as a followed-thread one), when
// each off-roster user was last re-probed, the DM activity sweep, and the
// DMs closed here.
void SlackBackend::Read::saveExtras(json::Writer &w) {
    const auto conv = [this](const std::string &k) -> const std::string & {
        return b.convId(keyConv(k));
    };
    // The Store holds the current saved/reminder state, including optimistic
    // changes not yet in saved.list; serverSaved stays the diff baseline for
    // refreshSaved.
    w.key("saved").beginArray();
    for (const model::Store::SavedItem &it : s.savedList()) {
        if (it.conv >= s.conversationCount() || it.ts <= 0)
            continue;
        const std::string &id = s.conversation(it.conv).id;
        if (id.empty())
            continue;
        w.beginArray().value(id).value(int64_t(it.ts)).value(it.due);
        w.value(it.savedAt).value(it.fired);
        // Reminder previews: what the message said, so the Saved page and a
        // due reminder show it without fetching it again.
        if (it.previewed) {
            w.value(previewText(it.text))
                .value(it.author != kNoUser ? s.user(it.author).id : std::string())
                .value(int64_t(it.thread))
                .value(it.botName)
                .value(it.botAvatar);
        }
        w.endArray();
    }
    // The server-confirmed baseline and local cancellations are separate from
    // the Store's (possibly optimistic) saved items, so a warm restart's
    // first saved.list removes only what the server had confirmed and keeps
    // local-only saves/reminders until they are confirmed or cancelled.
    w.endArray().key("savedServer").beginArray();
    for (const auto &[k, due] : serverSaved)
        if (!conv(k).empty())
            w.beginArray().value(conv(k)).value(int64_t(keyTs(k))).value(due).endArray();
    w.endArray().key("savedCancelled").beginArray();
    for (const std::string &k : localUnsaved)
        if (!conv(k).empty())
            w.beginArray().value(conv(k)).value(int64_t(keyTs(k))).endArray();
    w.endArray().key("followed").beginArray();
    for (const std::string &k : followed)
        if (!conv(k).empty())
            w.beginArray().value(conv(k)).value(int64_t(keyTs(k))).endArray();
    w.endArray().key("unfollowed").beginArray();
    for (const auto &[k, at] : unfollowed)
        if (!conv(k).empty())
            w.beginArray().value(conv(k)).value(int64_t(keyTs(k))).value(int64_t(at)).endArray();
    // Probe times run on the monotonic clock (now()); disk keeps unix secs.
    const int64_t t = now(), wall = base::nowSecs();
    w.endArray().key("probed").beginArray();
    for (const auto &[id, at] : probedAt)
        w.beginArray().value(id).value(wall - (t - at) / (1000 * speed)).endArray();
    w.endArray().key("sweep").value(sweepAt);
    w.key("users").value(usersAt);
    if (savedNames != mapjson::kNoPref)
        w.key("names").value(int64_t(savedNames));
    w.key("dead").beginArray();
    for (const std::string &id : dead)
        w.value(id);
    w.endArray().key("closed").beginArray();
    for (const auto &[id, at] : closed)
        w.beginArray().value(id).value(int64_t(at)).endArray();
    w.endArray().key("empty").beginArray();
    for (const std::string &id : knownEmpty) {
        const ConvRef r = s.findConversation(id);
        if (r != kNoConv && s.conversation(r).latest == 0)
            w.value(id);
    }
    w.endArray();
    if (b._muteSynced) { // Slack's mute list was read here once: the local leftovers
        w.key("mute").beginObject().key("synced").value(true).key("local").beginArray();
        for (const std::string &id : b._mutedLocal)
            w.value(id);
        w.endArray().endObject();
    }
}

void SlackBackend::Read::loadExtras(const json::Value &x) {
    // An older cache without savedServer has only the saved list: treat it as
    // the server baseline so the first saved.list can clear items removed on
    // another client instead of keeping them as permanent ghosts.
    const bool hasSavedServer = x["savedServer"].isArray();
    for (const json::Value v : x["saved"])
        if (const ConvRef c = s.findConversation(v[0].str()); c != kNoConv && v[1].integer()) {
            const Ts ts = v[1].integer();
            // Saved messages lists it before the first saved.list answers.
            s.setSavedItem(c, ts, true, v[2].integer(), v[3].integer());
            if (!hasSavedServer)
                serverSaved[threadKey(c, ts)] = v[2].integer();
            if (v[4].boolean())
                s.setReminderFired(c, ts, true);
            if (v[5].isString()) {
                model::Message m;
                m.ts       = ts;
                m.threadTs = v[7].integer();
                m.text     = v[5].str();
                if (!v[6].str().empty())
                    m.user = s.internUser(v[6].str());
                if (!v[8].str().empty() || !v[9].str().empty()) {
                    m.extra            = std::make_unique<model::MessageExtras>();
                    m.extra->botName   = v[8].str();
                    m.extra->botAvatar = v[9].str();
                }
                s.setSavedPreview(c, m.ts, &m);
            }
        }
    if (hasSavedServer)
        for (const json::Value v : x["savedServer"])
            if (const ConvRef c = s.findConversation(v[0].str()); c != kNoConv && v[1].integer())
                serverSaved[threadKey(c, v[1].integer())] = v[2].integer();
    if (x["savedCancelled"].isArray())
        for (const json::Value v : x["savedCancelled"])
            if (const ConvRef c = s.findConversation(v[0].str()); c != kNoConv && v[1].integer())
                localUnsaved.insert(threadKey(c, v[1].integer()));
    for (const json::Value v : x["followed"])
        if (const ConvRef c = s.findConversation(v[0].str()); c != kNoConv && v[1].integer())
            followed.insert(threadKey(c, v[1].integer()));
    for (const json::Value v : x["unfollowed"])
        if (const ConvRef c = s.findConversation(v[0].str()); c != kNoConv && v[1].integer())
            if (std::string k = threadKey(c, v[1].integer()); !followed.count(k))
                unfollowed[std::move(k)] = v[2].integer();
    const int64_t t = now(), wall = base::nowSecs();
    for (const json::Value v : x["probed"])
        if (!v[0].str().empty())
            probedAt[std::string(v[0].str())] =
                t - std::max<int64_t>(wall - v[1].integer(), 0) * 1000 * speed;
    sweepAt = x["sweep"].integer();
    usersAt = x["users"].integer();
    if (const int64_t n = x["names"].integer(mapjson::kNoPref); n == 0 || n == 1) {
        savedNames = int(n);
        applyNames();
    }
    for (const json::Value v : x["dead"])
        if (!v.str().empty())
            dead.emplace(v.str());
    for (const json::Value v : x["closed"])
        if (s.findConversation(v[0].str()) != kNoConv) // the gone ones drop out
            closed[std::string(v[0].str())] = v[1].integer();
    for (const json::Value v : x["empty"])
        if (!v.str().empty()) {
            const ConvRef c = s.findConversation(v.str());
            if (c == kNoConv ||
                (s.conversation(c).latest == 0 && s.conversation(c).messages.empty()))
                knownEmpty.emplace(v.str());
        }
    if (x["mute"]["synced"].boolean()) {
        b._muteSynced = true;
        for (const json::Value v : x["mute"]["local"])
            if (!v.str().empty())
                b._mutedLocal.emplace(v.str());
    }
    armReminders();
}

// The head page of a conversation shown from the cache: what the server no longer has inside the
// page's span was deleted while we were away, and a cached run that doesn't reach the page is cut
// loose — kept, it would leave a hole that paging from its oldest message could never fill, so it
// goes and paging starts from the head. Only messages that came from the cache are judged (ts at
// most cachedNewest); anything that arrived live since is left alone.
void SlackBackend::Read::refreshCachedHead(ConvRef c, Ts cachedNewest) {
    s.updateConversation(c, [](model::Conversation &x) { x.refreshingHead = true; });
    call(
        "conversations.history",
        net::formEncode({{"channel", b.convId(c)}, {"limit", kHistoryLimit}}),
        [this, c, cachedNewest](const json::Document &doc, const std::string &err) {
            if (!err.empty() || c >= s.conversationCount()) {
                s.updateConversation(c, [](model::Conversation &x) { x.refreshingHead = false; });
                return;
            }
            std::vector<model::Message> page = mapPage(c, doc.root()["messages"], true);
            const bool                  more = doc.root()["has_more"].boolean();
            applyHuddleRoom(c, doc.root()["messages"]);
            const auto inPage = [&page](Ts ts) {
                const auto it = std::lower_bound(
                    page.begin(), page.end(), ts, [](const model::Message &m, Ts t) {
                        return m.ts < t;
                    }
                );
                return it != page.end() && it->ts == ts;
            };
            const Ts lo      = page.empty() ? INT64_MAX : page.front().ts;
            bool     overlap = false;
            for (const model::Message &m : s.conversation(c).messages)
                overlap = overlap ||
                          (serverCopy(m) && m.ts <= cachedNewest && inPage(m.ts));
            const bool      cut = more && !page.empty() && !overlap;
            std::vector<Ts> detach, gone;
            for (const model::Message &m : s.conversation(c).messages) {
                if (!serverCopy(m) || inPage(m.ts))
                    continue;
                // An earlier thread response may have brought a broadcast
                // newer than the cache but still behind the new page.
                if (cut && m.ts < lo && (m.isBroadcast() || (c == openConv && m.ts == openThread)))
                    detach.push_back(m.ts);
                else if (m.ts <= cachedNewest && (m.ts >= lo || !more || cut))
                    gone.push_back(m.ts);
            }
            for (Ts ts : detach)
                s.detachThreadMessage(c, ts);
            if (!gone.empty())
                reconcileMissingBroadcasts(c, gone);
            resolveAuthors(page);
            if (!page.empty()) {
                Ts &base = baselineOf(c);
                base     = std::max(base, page.back().ts);
            }
            s.addPage(c, std::move(page));
            s.updateConversation(c, [cut, more](model::Conversation &x) {
                if (cut || !more)
                    x.hasMoreBefore = more;
                x.refreshingHead = false;
            });
        }
    );
}

// ── Polling ─────────────────────────────────────────────────────────────────

void SlackBackend::Read::tick() {
    if (b._authLost)
        return;
    const int64_t t = now();
    // (1) The socket (if any) is still connected: a no-op while healthy.
    b.realtimeTick();
    const bool    push      = b.hasRealtimePush();
    // (0) No push: reload the roster ourselves (new DMs and channels). A
    // push workspace hears of them (and backfills on a reconnect). A marked
    // event rejected by a local unread hold asks for one roster
    // reconciliation even over a healthy push socket; it does not turn on
    // periodic roster polling.
    const int64_t rosterGap = countsDisabled ? kRosterReloadGapMs : kRosterFallbackGapMs;
    const bool    periodicRoster =
        !push &&
        (t - lastRoster >= rosterGap || (rosterWanted && t - lastRoster >= kRosterSoonestGapMs));
    const bool reconcileRoster =
        push && markedReconcileWanted && t - lastRoster >= kRosterSoonestGapMs;
    if ((periodicRoster || reconcileRoster) && conversationsInFlight == 0) {
        lastRoster = t;
        if (periodicRoster)
            rosterWanted = false;
        if (reconcileRoster) {
            markedReconcileWanted             = false;
            markedReconcileRequestPreConfirm = false;
            for (const auto &entry : unreadMarks)
                if (entry.second.confirmedEpoch == 0) {
                    markedReconcileRequestPreConfirm = true;
                    break;
                }
        }
        loadConversations([](const std::string &) {});
    }
    pruneThreadState();
    if (countsDisabled && !b.hasRealtimePush())
        confirmNextEmpty();
    // (0b) One request reports every conversation's activity.
    if (!push && !countsDisabled && t - lastCounts >= kCountsPollGapMs) {
        lastCounts = t;
        pollUnreadCounts();
    }
    // (0c) Thread replies move no channel's `latest`: only the feed sees them.
    if (!push && session && !threadsUnavailable && !threadsPollInFlight &&
        t - lastThreads >= kThreadsPollGapMs) {
        lastThreads = t;
        pollThreadReplies();
    }
    // (2) The open chat; hidden, client.counts brings it forward when it
    // moves (applyActivity).
#ifdef __EMSCRIPTEN__
    const int64_t appGap = visible ? 10'000 : kHiddenOpenPollGapMs; // no socket in a browser
#else
    const int64_t appGap = 60'000; // the socket brings the news, this is the backstop
#endif
    const int64_t fgGap = !session ? appGap : visible ? 5'000 : kHiddenOpenPollGapMs;
    if (openConv != kNoConv && t - lastFg >= fgGap) {
        lastFg = t;
        pollConversation(openConv, true);
    }
    // Retry first-message deliveries whose history poll failed (bounded
    // exponential backoff; the open chat's own poll already carries them).
    for (ConvRef c = 0; c < ConvRef(pendingDelivery.size()) && c < s.conversationCount();
         ++c) {
        PendingDelivery &d = pendingDelivery[c];
        if (!d.active || c == openConv || d.retryAt > t || !s.conversation(c).member)
            continue;
        pollConversation(c, false);
    }
    // (2b) Renames and avatars: a day after the last users.list.
    if (!usersLoading && t - lastUsers >= kUsersRefreshGapMs) {
        lastUsers = t;
        // Names are there already: behind whatever the user waits for.
        loadUsers([](const std::string &) {}, usersLoaded ? Lane::Background : Lane::Normal);
        loadUsergroups();
    } else if (!usersLoaded && !usersLoading && t - lastUsers >= kRosterReloadGapMs) {
        // users.list never came (a flaky start outlasted its retries):
        // without it nobody gets a name, so again at the roster cadence.
        lastUsers = t;
        loadUsers([](const std::string &) {});
    }
    // (2c) Statuses whose end passed: Slack clears them silently for anyone
    // whose user_change never reaches us (Slack Connect).
    if (t - lastStatusSweep >= kStatusSweepGapMs) {
        lastStatusSweep = t;
        s.clearEndedStatuses(b.nowSecs());
    }
    // (2d) Calendar statuses switch on the hour and half hour, and Slack
    // Connect partners' never reach us: a minute past, their profiles are
    // read again. Not at launch (the first slot only marks the time), and
    // not while the window is hidden (a slot missed then runs when shown).
    if (const int64_t slot = (b.nowSecs() - kReprobeSlotLagSecs) / kReprobeSlotSecs;
        reprobeSlot < 0) {
        reprobeSlot = slot;
    } else if (visible && usersLoaded && slot != reprobeSlot) {
        reprobeSlot = slot;
        reprobeOffRoster(true);
    }
    if (t - lastSaved >= kSavedGapMs)
        refreshSaved();
    if (t - lastScheduled >= kScheduledGapMs)
        refreshScheduled();
    if (t - lastStarred >= kStarredGapMs)
        refreshStarred();
    if (t - lastSections >= kStarredGapMs)
        refreshSections();
    if (session && t - lastVips >= kVipsGapMs)
        refreshVips();
    // Others' presence draws only in the window: none while it is hidden
    // (showing it again asks at once: setWindowVisible).
    if (visible && t - lastPresence >= kPresencePollGapMs) {
        lastPresence = t;
        pollDmPresence();
    }
    // Self DND is a notification gate while hidden too. Poll only me on the
    // normal cadence: do not drag the DM presence round (or every partner)
    // along just to notice a pause changed in another client.
    if (!visible && t - lastDnd >= kPresencePollGapMs)
        pollDnd({});
    if (selfPresenceInFlight == 0 && t - lastSelf >= kSelfPresenceGapMs) {
        lastSelf = t;
        refreshSelfPresence();
    }
    // Background rotation over the other member conversations.
    if (t - lastBg >= kBackgroundPollGapMs) {
        lastBg = t;
        if (const ConvRef bg = nextBackgroundTarget(); bg != kNoConv)
            pollConversation(bg, false);
    }
}

// Most recently active first, but a cursor walks the whole list so quiet
// channels get their turn too.
ConvRef SlackBackend::Read::nextBackgroundTarget() {
    std::vector<ConvRef> cands;
    for (ConvRef r = 0; r < s.conversationCount(); ++r)
        if (s.conversation(r).member && r != openConv)
            cands.push_back(r);
    if (cands.empty())
        return kNoConv;
    prim::sort(cands.begin(), cands.end(), [this](ConvRef a, ConvRef b2) {
        return s.conversation(a).latest > s.conversation(b2).latest;
    });
    bgIdx %= cands.size();
    return cands[bgIdx++];
}

void SlackBackend::Read::pollUnreadCounts() {
    if (countsDisabled || countsUnavailable || countsInFlight)
        return;
    const uint64_t markEpochAtStart    = unreadMarkEpoch;
    const uint64_t confirmEpochAtStart = unreadMarkConfirmedEpoch;
    countsInFlight                     = true;
    call(
        "client.counts",
        {},
        [this, markEpochAtStart, confirmEpochAtStart](
            const json::Document &doc, const std::string &err
        ) {
            countsInFlight = false;
            if (err.empty()) {
                countsFailures = 0;
                applyActivity(
                    mapjson::toCounts(doc.root()), true, markEpochAtStart, confirmEpochAtStart
                );
                // The Activity entry: the feed's unread items (activity_v2).
                if (session)
                    s.setUnreadActivity(mapjson::activityUnread(doc.root()));
                return;
            }
            if (isMethodUnavailable(err))
                countsUnavailable = true;
            // A blip must not cost the mechanism; a few failures in a row do.
            if (countsUnavailable || ++countsFailures >= kCountsFailureLimit) {
                LOG_WARN(
                    "slack",
                    "client.counts unavailable (%s): falling back to the roster diff",
                    err.c_str()
                );
                countsDisabled = true;
                activity.clear();
                unknownZero.clear();
                activityPrimed = false;
            }
        }
    );
}

void SlackBackend::Read::noteUnreadMark(ConvRef c, Ts target) {
    if (c >= s.conversationCount() || target <= 0)
        return;
    unreadMarks[s.conversation(c).id] =
        UnreadMark{target - 1, target, ++unreadMarkEpoch, 0};
}

bool SlackBackend::directConversationHeld(
    const std::string &id, uint64_t markEpochAtStart, uint64_t confirmEpochAtStart
) const {
    if (!_read)
        return false;
    const auto it = _read->unreadMarks.find(id);
    if (it == _read->unreadMarks.end())
        return false;
    const Read::UnreadMark &mark = it->second;
    const bool beforeMark    = markEpochAtStart < mark.epoch;
    const bool beforeConfirm = mark.confirmedEpoch == 0 || confirmEpochAtStart < mark.confirmedEpoch;
    return beforeMark || beforeConfirm;
}

void SlackBackend::releaseDirectConversationHold(
    const std::string &id, model::Ts lastRead, model::Ts covered
) {
    if (!_read)
        return;
    const auto it = _read->unreadMarks.find(id);
    if (it != _read->unreadMarks.end() &&
        lastRead >= std::max(it->second.target, covered))
        _read->unreadMarks.erase(it);
}

void SlackBackend::Read::confirmUnreadMark(ConvRef c, Ts target, bool ok) {
    if (c >= s.conversationCount())
        return;
    const auto it = unreadMarks.find(s.conversation(c).id);
    if (it == unreadMarks.end() || it->second.target != target)
        return;
    if (!ok) {
        // The write was refused: release the hold so remote reads/counts can
        // reconcile the local optimistic cursor instead of being blocked.
        unreadMarks.erase(it);
        markedReconcileWanted = true;
        return;
    }
    it->second.confirmedEpoch = ++unreadMarkConfirmedEpoch;
    // A roster request that started before this confirmation may be in
    // flight. It cannot speak for the mark, so ask again for a request that
    // starts after the confirmation.
    if (markedReconcileRequestPreConfirm) {
        markedReconcileWanted             = true;
        markedReconcileRequestPreConfirm = false;
    }
}

void SlackBackend::Read::releaseUnreadMark(ConvRef c, Ts ts) {
    if (c >= s.conversationCount())
        return;
    const auto it = unreadMarks.find(s.conversation(c).id);
    if (it != unreadMarks.end() && ts > it->second.cursor)
        unreadMarks.erase(it);
}

// RTM marked events carry no generation time or sequence relative to our
// Mark unread write: even a cursor above the local mark can be the pre-mark
// cursor arriving late. While the hold exists, reject the event before it
// can touch the Store; counts (or the roster fallback) reconciles.
bool SlackBackend::Read::acceptMarkedEvent(ConvRef c, Ts ts) {
    if (c >= s.conversationCount())
        return false;
    const auto it = unreadMarks.find(s.conversation(c).id);
    if (it == unreadMarks.end())
        return true;
    // A marked event has no generation time or sequence relative to our
    // write: a cursor above the local mark can still be the pre-mark cursor
    // arriving late. While the local Mark unread is held, only a counts
    // snapshot (or the roster fallback) taken after confirmation may decide.
    (void)ts;
    // Healthy Socket Mode suppresses periodic roster polling. Ask for one
    // reconciliation instead of permanently losing the remote read.
    if (b.hasRealtimePush())
        markedReconcileWanted = true;
    return false;
}

// An activity snapshot: fold the cursors in, seed the badges of
// conversations seen for the first time, and poll the ones that moved since
// the previous snapshot. The channel's has_unreads is a boolean hint while
// mention_count (and an IM's dm_count) are exact; a snapshot's counts only
// cover messages up to its `latest`, so live messages past that stay added.
// A local Mark unread owns its cursor until a counts answer taken after the
// write was confirmed can speak for it.
void SlackBackend::Read::applyActivity(
    const std::vector<mapjson::Counts> &snapshot,
    bool                                fromCounts,
    uint64_t                            markEpochAtStart,
    uint64_t                            confirmEpochAtStart
) {
    if (snapshot.empty())
        return;
    const bool priming = !activityPrimed;
    activityPrimed     = true;
    if (fromCounts) {
        // The roster follows the snapshot: an id it lacks (a new DM or
        // channel, asked once), or a member one the snapshot dropped (left or
        // closed elsewhere), brings a reload.
        std::unordered_set<std::string> listed;
        for (const mapjson::Counts &c : snapshot) {
            listed.insert(c.id);
            if (s.findConversation(c.id) == kNoConv && !dead.count(c.id) &&
                rosterAsked.insert(c.id).second)
                rosterWanted = true;
        }
        for (auto it = activity.begin(); it != activity.end();) {
            if (listed.count(it->first)) {
                ++it;
                continue;
            }
            const ConvRef r = s.findConversation(it->first);
            if (r != kNoConv && s.conversation(r).member)
                rosterWanted = true;
            it = activity.erase(it);
        }
    }
    struct Moved {
        ConvRef         conv;
        mapjson::Counts prev, now;
        bool            allowEmpty = true;
    };
    std::vector<Moved> moved;
    for (const mapjson::Counts &c : snapshot) {
        const auto       it         = activity.find(c.id);
        const bool       firstSeen  = priming || it == activity.end();
        // The roster fallback (users.conversations) carries no activity
        // fields: an all-zero entry means "missing", not "read and empty".
        // Keep local cursors/badges and any newer baseline; seed a zero
        // baseline on first sight so later real activity is a move and polls.
        const bool allZero = !c.latest && !c.lastRead && !c.unread && !c.mentions;
        if (!fromCounts && allZero) {
            if (firstSeen) {
                activity[c.id] = c;
                if (!knownEmpty.count(c.id)) {
                    unknownZero.insert(c.id);
                    if (const ConvRef r = s.findConversation(c.id);
                        r != kNoConv && s.conversation(r).member)
                        queueEmptyCheck(c.id);
                }
            }
            continue;
        }
        const auto       markIt     = unreadMarks.find(c.id);
        const bool       hasMark    = markIt != unreadMarks.end();
        const UnreadMark mark       = hasMark ? markIt->second : UnreadMark{};
        const bool       beforeMark = hasMark && markEpochAtStart < mark.epoch;
        const bool       beforeConfirm =
            hasMark && (mark.confirmedEpoch == 0 || confirmEpochAtStart < mark.confirmedEpoch);
        // A request started after the local Mark unread was confirmed may
        // legitimately move the server cursor back below the previous
        // snapshot (another client read part of the way), as long as it is
        // still past the local mark target. A request before either point
        // cannot speak for the mark and stays under the old stale rule.
        const bool freshAfterMark = hasMark && !beforeMark && !beforeConfirm;
        // A late answer from before the previous one: its cursor and latest
        // are older, so it cannot describe the present. Keep the newer state.
        const bool stale =
            !firstSeen && (c.latest < it->second.latest ||
                           (c.lastRead < it->second.lastRead && !freshAfterMark));
        const bool knownEmptyBefore = knownEmpty.count(c.id) != 0;
        const bool unknownZeroBefore = unknownZero.count(c.id) != 0;
        const ConvRef r = s.findConversation(c.id);
        if (!stale) {
            if (c.latest == 0) {
                if (fromCounts && r != kNoConv && s.conversation(r).latest == 0 &&
                    s.conversation(r).messages.empty()) {
                    setKnownEmpty(c.id, true);
                    unknownZero.erase(c.id);
                }
            } else {
                setKnownEmpty(c.id, false);
                unknownZero.erase(c.id);
            }
        }
        if (r != kNoConv && !stale) {
            reopenIfNewer(r, c.latest); // a closed DM with newer activity opens again
            const model::Conversation &x = s.conversation(r);
            // The mark's own echo (or an older cursor) repeats local state;
            // anything newer needs a request taken after the write landed,
            // or it may be the pre-mark snapshot.
            const bool held =
                beforeMark || beforeConfirm || (hasMark && c.lastRead <= mark.cursor);
            if (held) {
                // Keep the manual unread; only a newer server latest moves so
                // the next poll/arrival is not mistaken for old history.
                if (c.latest > x.latest)
                    s.updateConversation(r, [&](model::Conversation &y) {
                        y.latest = std::max(y.latest, c.latest);
                    });
            } else if (!(firstSeen && r == openConv)) {
                const bool     direct      = x.isDirect();
                const Ts       readThrough = std::max(x.lastRead, c.lastRead);
                const Ts       covered     = c.latest;
                uint32_t       baseUnread = 0, baseMentions = 0;
                uint32_t       withinUnread = 0, withinMentions = 0;
                uint32_t       removedUnread = 0, removedMentions = 0;
                uint32_t       addedUnread = 0, addedMentions = 0;
                if (readThrough < covered) {
                    if (direct) // an IM's dm_count is exact
                        baseUnread = c.unread;
                    else // a channel's has_unreads says only "at least one"
                        baseUnread = c.unread ? 1 : 0;
                    baseMentions = c.mentions;
                }
                for (const model::Message &m : x.messages) {
                    if (!serverCopy(m) || (s.me != kNoUser && m.user == s.me) ||
                        (m.isReply() && !m.isBroadcast()))
                        continue;
                    const bool mention = s.mentionsMe(m.text);
                    if (m.ts <= covered) {
                        if (m.ts > readThrough) {
                            ++withinUnread;
                            if (mention)
                                ++withinMentions;
                        } else if (m.ts > c.lastRead && c.lastRead < readThrough) {
                            // The server counted it as unread; this client
                            // has already read it (auto-read, a jump).
                            ++removedUnread;
                            if (mention)
                                ++removedMentions;
                        }
                    } else if (m.ts > readThrough) {
                        // Arrived after the snapshot was taken: the server
                        // counts do not cover it.
                        ++addedUnread;
                        if (mention)
                            ++addedMentions;
                    }
                }
                baseUnread  = baseUnread > removedUnread ? baseUnread - removedUnread : 0;
                baseMentions =
                    baseMentions > removedMentions ? baseMentions - removedMentions : 0;
                // A channel's has_unreads says there is something past the
                // server cursor; knowing some loaded ones were read does not
                // prove the rest are (they may not be loaded).
                if (!direct && readThrough < covered && c.unread)
                    baseUnread = std::max(baseUnread, 1u);
                const uint32_t unread =
                    std::max(baseUnread, withinUnread) + addedUnread;
                // A DM's unread messages are all red-badge items.
                const uint32_t mentions =
                    direct ? unread : std::max(baseMentions, withinMentions) + addedMentions;
                const Ts lastRead = std::max(x.lastRead, c.lastRead);
                if (c.latest > x.latest || lastRead > x.lastRead || unread != x.unread ||
                    mentions != x.mentions)
                    s.updateConversation(r, [&](model::Conversation &y) {
                        y.latest   = std::max(y.latest, c.latest);
                        y.lastRead = std::max(y.lastRead, lastRead);
                        y.unread   = unread;
                        y.mentions = mentions;
                    });
                // A trusted answer past the mark means another client read
                // further; its cursor wins from here. Re-find it: the Store
                // update above ran observers synchronously.
                // Keep the RTM guard until an authoritative snapshot has
                // read the mark target and everything this client knows is
                // newer. A qualified partial read (e.g. 250 with a 300
                // message still unread) must not make a late pre-mark 300
                // event trusted.
                if (const auto after = unreadMarks.find(c.id);
                    after != unreadMarks.end() &&
                    lastRead >= std::max(after->second.target, std::max(x.latest, c.latest)))
                    unreadMarks.erase(after);
            }
        }
        if (firstSeen) {
            activity[c.id] = c;
            continue;
        }
        if (stale)
            continue; // keep the previous answer as the baseline
        const mapjson::Counts prev = it->second;
        if (c.latest > prev.latest || c.unread > prev.unread || c.mentions > prev.mentions) {
            const bool fromZero   = prev.latest == 0;
            const bool allowEmpty =
                !fromZero || !unknownZeroBefore || knownEmptyBefore || c.lastRead > 0;
            moved.push_back({r, prev, c, allowEmpty});
        } else {
            it->second = c;
        }
    }
    prim::sort(moved.begin(), moved.end(), [](const Moved &a, const Moved &b2) {
        return a.now.latest > b2.now.latest;
    });
    int budget = kMaxDiffPolls;
    for (const Moved &m : moved) {
        const model::Conversation *c = m.conv == kNoConv ? nullptr : &s.conversation(m.conv);
        const bool mutedQuiet = c && (c->muted || c->notify == model::NotifyLevel::Nothing) &&
                                m.now.mentions <= m.prev.mentions;
        // The open chat also comes forward: its tick poll may already have a
        // baseline at the snapshot's latest, which would miss a first message.
        if (!c || !c->member || mutedQuiet) {
            activity[m.now.id] = m.now;
            continue;
        }
        if (budget-- <= 0)
            break; // left stale on purpose: still "moved" next time
        activity[m.now.id] = m.now;
        const bool fromZero = m.prev.latest == 0;
        if (fromZero && !m.allowEmpty)
            continue; // missing fields + no read cursor: the old page is not news
        Ts floor = m.prev.latest;
        if (fromZero)
            floor = std::max(
                {m.prev.latest, s.conversation(m.conv).lastRead, m.now.lastRead}
            );
        const bool fg = m.conv == openConv;
        if (fg)
            lastFg = now();
        if (fromZero)
            pollConversation(m.conv, fg, 0, true, m.now.latest, floor);
        else
            pollConversation(m.conv, fg, floor, false, m.now.latest);
    }
}

Ts &SlackBackend::Read::baselineOf(ConvRef c) {
    if (pollBaseline.size() <= c)
        pollBaseline.resize(c + 1, 0);
    return pollBaseline[c];
}

// The head page of a conversation; what is
// newer than the baseline arrives as live messages. Foreground (the open
// chat) also merges the whole page (edits, reactions, reply counts, a buried
// gap), detects deletions and refreshes an open thread whose root moved.
int SlackBackend::headPagesMappedForTest() const {
    return _read ? _read->headPagesMapped : 0;
}

void SlackBackend::onSessionMessage(ConvRef c) {
    if (_read)
        _read->pollArrived(c);
}

void SlackBackend::Read::pollArrived(ConvRef c) {
    if (b._authLost || b.hasRealtimePush())
        return; // signed out, or the push delivers it
    const int64_t t = now();
    if (c == openConv) {
        if (t - lastArrived < kArrivedFgGapMs)
            return;               // a burst: that poll's answer (or the next tick) covers it
        lastArrived = lastFg = t; // the tick's own poll waits its turn again
        pollConversation(c, true);
    } else if (!countsDisabled && t - lastCounts >= kArrivedCountsGapMs) {
        // One call for every conversation: its diff skips the muted and polls
        // what moved (the baseline hint included) at most kMaxDiffPolls a time.
        lastCounts = t;
        pollUnreadCounts();
    }
}

void SlackBackend::Read::setKnownEmpty(const std::string &id, bool empty) {
    const bool changed =
        empty ? knownEmpty.insert(id).second : knownEmpty.erase(id) > 0;
    if (changed)
        extrasChanged();
}

void SlackBackend::Read::queueEmptyCheck(const std::string &id) {
    if (b.hasRealtimePush() || id.empty() || !emptyCheckQueued.insert(id).second)
        return;
    emptyChecks.push_back(id);
}

void SlackBackend::Read::confirmNextEmpty() {
    while (!emptyChecks.empty()) {
        const std::string id = std::move(emptyChecks.front());
        emptyChecks.pop_front();
        emptyCheckQueued.erase(id);
        const ConvRef c = s.findConversation(id);
        if (c == kNoConv || !s.conversation(c).member)
            continue;
        if (s.conversation(c).latest != 0 || !s.conversation(c).messages.empty() ||
            knownEmpty.count(id))
            continue;
        const auto it = activity.find(id);
        if (it == activity.end() || it->second.latest != 0)
            continue;
        pollConversation(c, c == openConv);
        return; // one confirmation per tick: bounded background load
    }
}

void SlackBackend::Read::notePendingDelivery(ConvRef c, Ts floor, Ts covered) {
    if (pendingDelivery.size() <= size_t(c))
        pendingDelivery.resize(size_t(c) + 1);
    PendingDelivery &d = pendingDelivery[c];
    if (!d.active) {
        d          = {};
        d.active   = true;
        d.floor    = floor;
        d.covered  = covered;
        return;
    }
    d.floor   = std::min(d.floor, floor);
    d.covered = std::max(d.covered, covered);
}

void SlackBackend::Read::deliverySucceeded(
    ConvRef c, bool delivering, Ts floor, Ts covered
) {
    if (!delivering || c >= pendingDelivery.size())
        return;
    PendingDelivery &d = pendingDelivery[c];
    if (!d.active)
        return;
    if (floor <= d.floor && covered >= d.covered)
        d = {};
}

void SlackBackend::Read::deliveryFailed(ConvRef c) {
    if (c >= pendingDelivery.size() || !pendingDelivery[c].active)
        return;
    PendingDelivery &d = pendingDelivery[c];
    ++d.failures;
    const int64_t shift = std::min(d.failures - 1, 6);
    const int64_t delay = std::min<int64_t>(300'000, 5'000LL << shift);
    d.retryAt           = now() + delay;
}

void SlackBackend::Read::finishConversationPoll(ConvRef c) {
    if (c < pollInFlight.size())
        pollInFlight[c] = 0;
    if (c >= pollQueued.size())
        return;
    const QueuedPoll q = pollQueued[c];
    if (!q.pending)
        return;
    pollQueued[c] = {};
    if (c >= s.conversationCount())
        return;
    const bool pendingActive =
        c < pendingDelivery.size() && pendingDelivery[c].active;
    const bool keepFirst =
        q.fromEmpty || pendingActive || knownEmpty.count(s.conversation(c).id) > 0;
    const bool roleMismatch = q.foreground ? openConv != c : openConv == c;
    if (roleMismatch && !keepFirst)
        return;
    const bool fg = keepFirst ? (openConv == c) : q.foreground;
    later(0, [this, c, q, fg] {
        if (c >= s.conversationCount())
            return;
        pollConversation(c, fg, q.hint, q.fromEmpty, q.covered, q.floor);
    });
}

void SlackBackend::Read::pollConversation(
    ConvRef c, bool foreground, Ts hint, bool fromEmpty, Ts covered, Ts floor
) {
    if (c >= s.conversationCount())
        return;
    if (fromEmpty)
        notePendingDelivery(c, floor, covered);
    if (pollInFlight.size() <= size_t(c))
        pollInFlight.resize(size_t(c) + 1, 0);
    if (pollQueued.size() <= size_t(c))
        pollQueued.resize(size_t(c) + 1);
    if (pollInFlight[c]) {
        QueuedPoll &q = pollQueued[c];
        q.pending    = true;
        q.foreground = q.foreground || foreground;
        if (fromEmpty) {
            if (q.fromEmpty)
                q.floor = std::min(q.floor, floor);
            else
                q.floor = floor;
            q.fromEmpty = true;
        }
        q.hint    = std::max(q.hint, hint);
        q.covered = std::max(q.covered, covered);
        return;
    }
    if (pendingDelivery.size() <= size_t(c))
        pendingDelivery.resize(size_t(c) + 1);
    PendingDelivery &pending = pendingDelivery[c];
    const bool       delivering = fromEmpty || pending.active;
    Ts               reqFloor   = floor;
    Ts               reqCovered = covered;
    if (delivering) {
        reqFloor   = pending.floor;
        reqCovered = std::max(covered, pending.covered);
    }
    const bool knownEmptyNow = knownEmpty.count(s.conversation(c).id) != 0;
    Ts         lastKnown     = c < pollBaseline.size() ? pollBaseline[c] : 0;
    if (delivering) {
        // An activity diff from a zero baseline (or a confirmation-empty
        // conversation's first activity) is authoritative: everything past
        // its earliest floor is new, even if a priming poll advanced
        // pollBaseline through the same page before this diff arrived.
        lastKnown = reqFloor;
    } else if (!lastKnown) {
        if (hint)
            lastKnown = hint;
        else if (!knownEmptyNow)
            lastKnown = s.conversation(c).latest;
    }
    // Never scanned: record the head without injecting (that page is old news).
    // A conversation known to be empty is not an unscanned history: its first
    // message (and an activity diff from a zero baseline) is news.
    const bool     priming  = !lastKnown && !delivering && !knownEmptyNow;
    const uint64_t revision = ++pollRevision;
    pollInFlight[c]         = 1;
    pollQueued[c]           = {};
    // The newest message held as the request leaves: anything newer arrived
    // while it was out, so the page can't speak for it.
    Ts             held     = 0;
    for (const model::Message &m : s.conversation(c).messages)
        if (serverCopy(m))
            held = std::max(held, m.ts);
    const bool deliverySensitive = delivering || knownEmptyNow;
    call(
        "conversations.history",
        net::formEncode({{"channel", b.convId(c)}, {"limit", kHistoryLimit}}),
        [this,
         c,
         foreground,
         lastKnown,
         priming,
         revision,
         held,
         covered,
         delivering,
         reqFloor,
         reqCovered,
         deliverySensitive](
            const json::Document &doc, const std::string &err
        ) {
            struct Finish {
                Read  *read;
                ConvRef c;
                ~Finish() { read->finishConversationPoll(c); }
            } finish{this, c};
            if (!err.empty()) {
                if (delivering && c < s.conversationCount())
                    deliveryFailed(c);
                return;
            }
            if (c >= s.conversationCount())
                return;
            // Stale intent: the open chat moved on (foreground), or this one
            // became the open chat (the foreground poll covers it now). A
            // first-message delivery still completes; it only skips the
            // foreground-only merge and deletion checks.
            const bool roleStale = foreground ? openConv != c : openConv == c;
            if (roleStale && !deliverySensitive)
                return;
            const bool fg = foreground && !roleStale;
            if (completedPoll.size() <= c)
                completedPoll.resize(c + 1, 0);
            if (revision < completedPoll[c])
                return;
            completedPoll[c]    = revision;
            // Unchanged on both sides: nothing to do. Not with a thread open:
            // its catch-up re-reads and root checks run from this answer.
            const uint64_t hash = doc.sourceHash();
            if (fg && !openThread && hash && lastHead.conv == c && lastHead.hash == hash &&
                lastHead.messages == s.messagesRevision(c) && !delivering)
                return;
            if (fg) {
                lastHead = {};
                ++headPagesMapped;
            }
            std::vector<model::Message> page = mapPage(c, doc.root()["messages"], true);
            applyHuddleRoom(c, doc.root()["messages"]);
            if (!page.empty())
                baselineOf(c) = page.back().ts;
            const std::string id = s.conversation(c).id;
            if (page.empty()) {
                if (s.conversation(c).latest == 0) {
                    setKnownEmpty(id, true);
                    unknownZero.erase(id);
                }
            } else {
                setKnownEmpty(id, false);
            }
            if (priming && !fg)
                return;
            resolveAuthors(page);
            bool missed = false;
            if (!priming) {
                Ts counted = covered;
                if (const auto it = activity.find(id); it != activity.end())
                    counted = std::max(counted, it->second.latest);
                for (const model::Message &m : page)
                    if (m.ts > lastKnown) {
                        const bool countUnread = !counted || m.ts > counted;
                        missed = inject(c, m.clone(), false, countUnread) || missed;
                    }
            }
            deliverySucceeded(c, delivering, reqFloor, reqCovered);
            // The socket should have pushed that: it is compromised and
            // re-established (throttled). On a poll-only workspace
            // this poll IS the delivery, not a miss.
            if (missed && b.hasRealtimePush())
                b.realtimeMissed();
            if (!fg || page.empty())
                return;
            // Deleted elsewhere: held from the page's oldest on, but not on
            // it (the page is sorted: mapPage). Judged against what we hold,
            // not an earlier page, so a deletion the socket never brought (or
            // made while another chat was open) goes on the first poll too.
            const Ts        oldest = page.front().ts;
            std::vector<Ts> gone;
            for (const model::Message &m : s.conversation(c).messages) {
                if (!serverCopy(m) || m.ts < oldest || m.ts > held)
                    continue;
                const auto at = std::lower_bound(
                    page.begin(), page.end(), m.ts, [](const model::Message &x, Ts t) {
                        return x.ts < t;
                    }
                );
                if (at == page.end() || at->ts != m.ts)
                    gone.push_back(m.ts);
            }
            if (!gone.empty())
                reconcileMissingBroadcasts(c, gone);
            // An open thread: its root's latest_reply moving is the cue to
            // re-read the replies. A root off the page is asked for alone.
            if (openThread) {
                const auto it = std::lower_bound(
                    page.begin(), page.end(), openThread, [](const model::Message &m, Ts t) {
                        return m.ts < t;
                    }
                );
                const model::Message *root =
                    it != page.end() && it->ts == openThread ? &*it : nullptr;
                const Ts newest = newestHeldReply(c, openThread);
                if (!root)
                    checkThreadTip(c, openThread);
                else if (
                    (root->latestReply ? root->latestReply : root->ts) !=
                    (newest ? newest : root->ts)
                )
                    loadThreadPages(c, openThread, true, nullptr);
            }
            s.addPage(c, std::move(page));
            if (!openThread)
                lastHead = {c, hash, s.messagesRevision(c)};
        }
    );
}

// Thread replies (subscriptions.thread.getView, session tokens):
// the one endpoint that reports thread replies workspace-wide.
void SlackBackend::Read::pollThreadReplies() {
    if (threadsViaSubs) {
        pollThreadSubs();
        return;
    }
    if (threadsPollInFlight)
        return;
    threadsPollInFlight               = true;
    const uint64_t unreadEpochAtStart = threadUnreadEpoch;
    const uint64_t confirmEpochAtStart = threadUnreadConfirmedEpoch;
    call(
        "subscriptions.thread.getView",
        threadsForm("limit=10&priority_mode=all"),
        [this,
         sentTeam = b._threadsTeamId,
         sent     = ++feedSent,
         unreadEpochAtStart,
         confirmEpochAtStart](const json::Document &doc, const std::string &err) {
            threadsPollInFlight = false;
            if (!err.empty()) {
                if (isFeedRefusal(err)) {
                    LOG_WARN("slack", "subscriptions.thread.getView: %s", err.c_str());
                    threadsRefused(err, sentTeam, false); // the retry rides the next tick
                }
                return;
            }
            const bool priming = !threadsPrimed;
            threadsPrimed      = true;
            int injected       = 0;
            for (const json::Value t : doc.root()["threads"]) {
                mapjson::FeedThread ft;
                if (!mapjson::toFeedThread(t, s, ft)) {
                    // Unfollowed on another client: here too.
                    if (!ft.subscribed && ft.conv != kNoConv && ft.root) {
                        const std::string key = threadKey(ft.conv, ft.root);
                        if (feedOwns(key, sent) && b.threadFollowed(ft.conv, ft.root))
                            unfollow(key);
                    }
                    continue;
                }
                const std::string key    = threadKey(ft.conv, ft.root);
                const Ts          newest = ft.replies.empty() ? 0 : ft.replies.back().ts;
                Ts                baseline;
                if (feedThread(
                        key, ft.conv, ft.root, newest, ft.lastRead, priming, sent, baseline,
                        unreadEpochAtStart, confirmEpochAtStart
                    ))
                    announceReplies(
                        key, ft.conv, baseline, newest, ft.replies, ft.parentIsMe, injected
                    );
            }
            // "All clear" from the server (the count is threads, not replies).
            // A local Mark unread still waiting for its cursor survives both
            // an old answer and the server's all-clear.
            if (doc.root()["total_unread_replies"].integer() == 0 &&
                unreadEpochAtStart == threadUnreadEpoch) {
                for (auto it = unreadThreads.begin(); it != unreadThreads.end();) {
                    if (threadUnreadPending.count(it->first))
                        ++it;
                    else
                        it = unreadThreads.erase(it);
                }
            }
            publishUnreadThreads();
        }
    );
}

// One thread of either feed: followed, its watch pulled, the Threads
// entry's unread state; baseline: where its news starts. false: none to
// announce (it has nothing past its read cursor yet).
bool SlackBackend::Read::feedThread(
    const std::string &key,
    ConvRef            c,
    Ts                 root,
    Ts                 newest,
    Ts                 lastRead,
    bool               priming,
    uint64_t           sent,
    Ts                &baseline,
    uint64_t           unreadEpochAtStart,
    uint64_t           confirmEpochAtStart
) {
    // The feed IS the subscription list (but not over a change of mine
    // Slack may not have had yet).
    if (feedOwns(key, sent))
        follow(key);
    const auto mark = threadUnreadMarkEpoch.find(key);
    const bool staleRead = mark != threadUnreadMarkEpoch.end() &&
                           unreadEpochAtStart < mark->second;
    if (!staleRead) {
        const auto it = threadUnreadPending.find(key);
        if (it != threadUnreadPending.end()) {
            const bool confirmedBefore =
                it->second.confirmedEpoch != 0 &&
                confirmEpochAtStart >= it->second.confirmedEpoch;
            // The echo of the mark itself is always safe. A later cursor is
            // only safe once this client's write has been confirmed.
            if (lastRead == it->second.target ||
                (confirmedBefore && lastRead > it->second.target))
                threadUnreadPending.erase(it);
        }
    }
    const bool protectedUnread = staleRead || threadUnreadPending.count(key) != 0;
    // Read on some client (here or elsewhere): its notifications go. The
    // feed's cursor is authoritative both ways when no local Mark unread is
    // pending: another client's Mark unread moves seen and the late-event
    // floor back with it. An answer older than a local Mark unread is not
    // such a read.
    if (!protectedUnread) {
        Ts &seen  = threadReadSeen[key];
        Ts &floor = threadReadFloor[key];
        if (lastRead > seen) {
            seen      = lastRead;
            // Remember the read floor here too: a delayed live/reply event
            // delivered outside the feed (an open thread's catch-up, a
            // redelivered event) must not badge/count a reply already read.
            floor     = std::max(floor, lastRead);
            s.threadRead(c, root, lastRead);
        } else if (lastRead < seen) {
            // A remote Mark unread: roll both the cursor and the floor back
            // so late replies past the new cursor count as unread again.
            // Shell treats a lower ThreadRead as a rollback, not a new read.
            seen  = lastRead;
            floor = lastRead;
            s.threadRead(c, root, lastRead);
        } else if (floor < lastRead) {
            floor = lastRead;
        }
    }
    // The Threads entry: the feed's own read cursor or mine, whichever is
    // further; a pending local Mark unread keeps its lower floor.
    const Ts floor = protectedUnread ? threadReadFloor[key]
                                     : std::max(lastRead, threadReadFloor[key]);
    if (newest > floor && !s.threadMuted(c, root) && followed.count(key))
        unreadThreads[key] = newest;
    else if (!protectedUnread)
        unreadThreads.erase(key);
    baseline = 0;
    if (const auto it = threadBaseline.find(key); it != threadBaseline.end())
        baseline = it->second;
    if (!baseline) {
        // First page of the run primes; a thread that shows up
        // later uses its own read cursor as the floor.
        baseline = priming ? newest : floor;
        if (!baseline) {
            threadBaseline[key] = newest;
            return false;
        }
    }
    // The feed's read cursor can advance on another client independently
    // of our last poll. Replies already read there are not new deliveries.
    baseline = std::max(baseline, floor);
    return true;
}

// The replies past a thread's baseline are delivered (at most the newest
// few of a backlog, kMaxThreadInjects a round); the baseline moves to
// newest.
void SlackBackend::Read::announceReplies(
    const std::string           &key,
    ConvRef                      c,
    Ts                           baseline,
    Ts                           newest,
    std::vector<model::Message> &replies,
    const std::vector<char>     &parentIsMe,
    int                         &injected
) {
    size_t unseen = 0;
    for (const model::Message &r : replies)
        unseen += r.ts > baseline;
    if (unseen > size_t(kMaxThreadBacklog))
        baseline = replies[replies.size() - kMaxThreadBacklog - 1].ts;
    Ts reached = newest;
    for (size_t i = 0; i < replies.size(); ++i) {
        const Ts ts = replies[i].ts;
        if (ts <= baseline)
            continue;
        if (injected >= kMaxThreadInjects) {
            reached = baseline; // the rest drains next tick
            break;
        }
        if (!s.findMessage(c, ts)) {
            inject(c, std::move(replies[i]), parentIsMe[i]);
            ++injected;
        }
        baseline = std::max(baseline, ts);
    }
    threadBaseline[key] = std::max(baseline, reached);
}

// The getTimestamps feed (where getView is refused) carries no messages:
// only a thread whose newest message moved past its baseline costs a
// conversations.replies for the news.
void SlackBackend::Read::pollThreadSubs() {
    if (threadsPollInFlight)
        return;
    threadsPollInFlight               = true;
    const uint64_t unreadEpochAtStart = threadUnreadEpoch;
    const uint64_t confirmEpochAtStart = threadUnreadConfirmedEpoch;
    call(
        "subscriptions.thread.getTimestamps",
        threadsForm(kSubsForm),
        [this,
         sentTeam = b._threadsTeamId,
         sent     = ++feedSent,
         unreadEpochAtStart,
         confirmEpochAtStart](const json::Document &doc, const std::string &err) {
            threadsPollInFlight = false;
            if (!err.empty()) {
                if (isFeedRefusal(err)) {
                    LOG_WARN("slack", "subscriptions.thread.getTimestamps: %s", err.c_str());
                    threadsRefused(err, sentTeam, true);
                }
                return;
            }
            const bool priming = !threadsPrimed;
            threadsPrimed      = true;
            auto injected      = std::make_shared<int>(0);
            for (const json::Value v : doc.root()["subscriptions"]) {
                mapjson::ThreadSub t;
                if (!mapjson::toThreadSub(v, s, t))
                    continue;
                const std::string key = threadKey(t.conv, t.root);
                Ts                baseline;
                if (!feedThread(
                        key, t.conv, t.root, t.latest, t.lastRead, priming, sent, baseline,
                        unreadEpochAtStart, confirmEpochAtStart
                    ))
                    continue;
                if (t.latest <= baseline) {
                    threadBaseline[key] = baseline;
                    continue;
                }
                call(
                    "conversations.replies",
                    net::formEncode(
                        {{"channel", b.convId(t.conv)},
                         {"ts", model::formatTs(t.root)},
                         {"oldest", model::formatTs(baseline)},
                         {"limit", kHistoryLimit}}
                    ),
                    [this, key, t, baseline, injected](
                        const json::Document &doc, const std::string &err
                    ) {
                        if (!err.empty() || t.conv >= s.conversationCount())
                            return; // the next tick asks again
                        // A copy: toMessage may intern a user, which moves
                        // the users.
                        const std::string           me = s.user(s.me).id;
                        std::vector<model::Message> replies;
                        std::vector<char>           parentIsMe;
                        for (const json::Value r : doc.root()["messages"]) {
                            model::Message m = mapjson::toMessage(r, s);
                            if (!m.ts || m.ts == t.root || m.ts <= baseline)
                                continue;
                            m.threadTs = t.root;
                            parentIsMe.push_back(!me.empty() && r["parent_user_id"].str() == me);
                            replies.push_back(std::move(m));
                        }
                        // Read or announced meanwhile: from there.
                        const Ts from = std::max(baseline, threadBaseline[key]);
                        announceReplies(
                            key, t.conv, from, t.latest, replies, parentIsMe, *injected
                        );
                    }
                );
            }
            publishUnreadThreads();
        }
    );
}

// A live reply in a thread I follow (or one
// that mentions me) lights the Threads entry until I read up to it.
void SlackBackend::Read::noteUnreadThreadReply(ConvRef c, Ts root, Ts ts) {
    const std::string key = threadKey(c, root);
    if (ts <= threadReadFloor[key])
        return;
    Ts &newest = unreadThreads[key];
    newest     = std::max(newest, ts);
    publishUnreadThreads();
}

// The floor (and the poll's baseline) move up to
// upTo; the thread is read once its newest unread reply is.
void SlackBackend::Read::threadRead(ConvRef c, Ts root, Ts upTo) {
    const std::string key = threadKey(c, root);
    threadUnreadPending.erase(key);
    Ts               &f   = threadReadFloor[key];
    f                     = std::max(f, upTo);
    Ts &base              = threadBaseline[key];
    base                  = std::max(base, upTo);
    if (const auto it = unreadThreads.find(key); it != unreadThreads.end() && it->second <= upTo)
        unreadThreads.erase(it);
    publishUnreadThreads();
    s.threadRead(c, root, upTo);
}

// A subscriptions.thread.mark answer for one local Mark unread. Confirming
// only the matching target lets a later feed release the guard.
void SlackBackend::Read::threadMarkConfirmed(ConvRef c, Ts root, Ts target, bool ok) {
    const std::string key = threadKey(c, root);
    const auto        it  = threadUnreadPending.find(key);
    if (it == threadUnreadPending.end() || it->second.target != target)
        return;
    if (!ok) {
        // Refused: release the guard and restore the thread's pre-mark state.
        if (it->second.prevHadFloor)
            threadReadFloor[key] = it->second.prevFloor;
        else
            threadReadFloor.erase(key);
        if (it->second.prevUnread)
            unreadThreads[key] = it->second.prevNewest;
        else
            unreadThreads.erase(key);
        threadUnreadPending.erase(it);
        publishUnreadThreads();
        return;
    }
    it->second.confirmedEpoch = ++threadUnreadConfirmedEpoch;
}

// "Mark unread" on a reply: the floor goes back to `to` (just before the
// reply) and the thread lights the Threads entry again, up to its newest
// reply. The baseline stays: what was announced isn't announced again.
void SlackBackend::markThreadConfirmed(ConvRef c, Ts root, Ts target, bool ok) {
    _read->threadMarkConfirmed(c, root, target, ok);
}

void SlackBackend::Read::threadUnread(ConvRef c, Ts root, Ts to) {
    const std::string key         = threadKey(c, root);
    const uint64_t    epoch       = ++threadUnreadEpoch;
    const auto        floorIt     = threadReadFloor.find(key);
    const auto        unreadIt    = unreadThreads.find(key);
    ThreadUnreadPending pending;
    pending.target         = to;
    pending.prevHadFloor   = floorIt != threadReadFloor.end();
    pending.prevFloor      = pending.prevHadFloor ? floorIt->second : 0;
    pending.prevUnread     = unreadIt != unreadThreads.end();
    pending.prevNewest     = pending.prevUnread ? unreadIt->second : 0;
    threadUnreadMarkEpoch[key] = epoch;
    threadUnreadPending[key]   = pending;
    threadReadFloor[key]       = to;
    Ts &newest                 = unreadThreads[key];
    newest                     = std::max({newest, newestHeldReply(c, root), to + 1});
    publishUnreadThreads();
}

void SlackBackend::Read::publishUnreadThreads() {
    // Keep the per-conversation split: the Workspace/App badge compares a
    // conversation's thread attention with its DM/mention count, rather
    // than adding the same reply twice. A conversation mute does not clear
    // this; a thread mute does.
    std::unordered_map<ConvRef, int> counts;
    std::unordered_map<ConvRef, Ts>  latest;
    for (const auto &[k, ts] : unreadThreads) {
        const ConvRef c = keyConv(k);
        if (s.threadMuted(c, keyTs(k)))
            continue;
        ++counts[c];
        Ts &newest = latest[c];
        newest     = std::max(newest, ts);
    }
    std::vector<std::pair<ConvRef, int>> list(counts.begin(), counts.end());
    std::vector<std::pair<ConvRef, Ts>>  newest(latest.begin(), latest.end());
    s.setUnreadThreadCounts(std::move(list), std::move(newest));
}

// Cache one item from the Threads feed in the Store's thread-only structures.
// This keeps message actions on the page on the same canonical model as the
// thread panel without inserting an old parent into channel history.
void SlackBackend::Read::cacheThreadSnapshot(const FollowedThread &thread) {
    if (thread.conv >= s.conversationCount() || !thread.root.ts || thread.root.isReply())
        return;

    model::Message root = thread.root.clone();
    root.threadTs       = root.ts;
    if (s.indexOf(thread.conv, root.ts) != SIZE_MAX) {
        s.updateMessage(thread.conv, root.ts, [&root](model::Message &current) {
            current.replyCount  = root.replyCount;
            current.latestReply = root.latestReply;
            current.replyUsers  = root.replyUsers;
            current.threadTs    = root.ts;
        });
    } else {
        s.setThreadRoot(thread.conv, std::move(root));
    }

    std::vector<model::Message> replies;
    replies.reserve(thread.latestReplies.size());
    for (const model::Message &reply : thread.latestReplies) {
        if (!reply.ts || reply.ts == root.ts)
            continue;
        model::Message cached = reply.clone();
        cached.threadTs       = root.ts;
        if (const model::Message *old = s.findMessage(thread.conv, cached.ts))
            cached.saved = old->saved;
        replies.push_back(std::move(cached));
    }
    // addPage routes replies by threadTs; it does not advance channel latest,
    // recount channel unreads, or announce these snapshots as live arrivals.
    s.addPage(thread.conv, std::move(replies), model::Store::PageSource::ThreadSnapshot);
}

// One page of the
// Threads page's feed (the endpoint the poll above reads).
void SlackBackend::loadThreadsView(std::string cursor, ThreadsViewDone done) {
    Read *r = _read;
    if (!r->session || r->threadsUnavailable) {
        r->later(0, [r, done = std::move(done)] {
            ThreadsView failed;
            failed.error = r->threadsError;
            if (done)
                done(false, std::move(failed));
        });
        return;
    }
    if (r->threadsViaSubs) {
        r->threadSubsPage(
            std::move(cursor),
            [r, done = std::move(done)](bool ok, ThreadsView page) mutable {
                if (ok)
                    for (const FollowedThread &thread : page.threads)
                        r->cacheThreadSnapshot(thread);
                if (done)
                    done(ok, std::move(page));
            }
        );
        return;
    }
    std::string form = "limit=10&priority_mode=all"; // every followed thread
    // Continuation is the previous answer's max_ts (no next_cursor here).
    if (!cursor.empty())
        addParam(form, "current_ts", cursor);
    r->call(
        "subscriptions.thread.getView",
        r->threadsForm(std::move(form)),
        [this, r, cursor, sentTeam = _threadsTeamId, done = std::move(done)](
            const json::Document &doc, const std::string &err
        ) mutable {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                LOG_WARN("slack", "subscriptions.thread.getView: %s", err.c_str());
                // Given up on only for a method-level refusal, never a transport failure.
                // A later page of getView can't go on in getTimestamps.
                if (r->threadsRefused(err, sentTeam, false) &&
                    (cursor.empty() || !r->threadsViaSubs)) {
                    loadThreadsView(std::move(cursor), std::move(done));
                    return;
                }
                ThreadsView failed;
                failed.error = err;
                if (done)
                    done(false, std::move(failed));
                return;
            }
            model::Store     &s    = r->s;
            const json::Value root = doc.root();
            ThreadsView       page;
            page.totalUnreadReplies = int(root["total_unread_replies"].integer());
            page.hasMore            = root["has_more"].boolean();
            page.nextCursor         = std::string(root["max_ts"].str());
            for (const json::Value t : root["threads"]) {
                mapjson::FeedThread ft;
                if (!mapjson::toFeedThread(t, s, ft))
                    continue;
                FollowedThread f;
                f.conv          = ft.conv;
                f.root          = mapjson::toMessage(t["root_msg"], s);
                f.lastRead      = ft.lastRead;
                f.latestReplies = std::move(ft.replies);
                if (!f.root.ts)
                    continue;
                page.threads.push_back(std::move(f));
            }
            for (const FollowedThread &thread : page.threads)
                r->cacheThreadSnapshot(thread);
            if (done)
                done(true, std::move(page));
        }
    );
}

// A page of the getTimestamps feed: the threads (no messages), then one
// card each from loadSubThread, in the feed's order.
void SlackBackend::Read::threadSubsPage(std::string cursor, ThreadsViewDone done) {
    std::string form = kSubsForm;
    if (!cursor.empty())
        addParam(form, "cursor", cursor);
    call(
        "subscriptions.thread.getTimestamps",
        threadsForm(std::move(form)),
        [this, cursor, sentTeam = b._threadsTeamId, done = std::move(done)](
            const json::Document &doc, const std::string &err
        ) mutable {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                LOG_WARN("slack", "subscriptions.thread.getTimestamps: %s", err.c_str());
                if (threadsRefused(err, sentTeam, true)) {
                    b.loadThreadsView(std::move(cursor), std::move(done));
                    return;
                }
                ThreadsView failed;
                failed.error = err;
                if (done)
                    done(false, std::move(failed));
                return;
            }
            struct Acc {
                ThreadsView     page;
                size_t          pending = 0;
                ThreadsViewDone done;
            };
            auto acc  = std::make_shared<Acc>();
            acc->done = std::move(done);
            acc->page.nextCursor =
                std::string(doc.root()["response_metadata"]["next_cursor"].str());
            acc->page.hasMore = !acc->page.nextCursor.empty();
            std::vector<mapjson::ThreadSub> subs;
            for (const json::Value v : doc.root()["subscriptions"]) {
                mapjson::ThreadSub t;
                if (mapjson::toThreadSub(v, s, t))
                    subs.push_back(t);
            }
            if (subs.empty()) {
                if (acc->done)
                    acc->done(true, std::move(acc->page));
                return;
            }
            acc->page.threads.resize(subs.size());
            acc->pending = subs.size();
            for (size_t i = 0; i < subs.size(); ++i)
                loadSubThread(subs[i], [acc, i](FollowedThread f) {
                    acc->page.threads[i] = std::move(f);
                    if (--acc->pending)
                        return;
                    // One that couldn't be read is left out.
                    std::erase_if(acc->page.threads, [](const FollowedThread &x) {
                        return !x.root.ts;
                    });
                    if (acc->done)
                        acc->done(true, std::move(acc->page));
                });
        }
    );
}

// One card of the getTimestamps feed from one conversations.replies: the
// root and the unread replies, or the newest one of a read thread (a
// root the answer leaves out is asked for alone). A failure answers an
// empty one.
void SlackBackend::Read::loadSubThread(
    const mapjson::ThreadSub &t, prim::Fn<void(FollowedThread)> done
) {
    const bool unread = t.latest > t.lastRead;
    const Ts   from   = unread ? std::max(t.lastRead, t.root) : t.latest;
    call(
        "conversations.replies",
        net::formEncode(
            {{"channel", b.convId(t.conv)},
             {"ts", model::formatTs(t.root)},
             {"oldest", model::formatTs(from)},
             {"inclusive", unread ? "0" : "1"},
             {"limit", kSubThreadReplies}}
        ),
        [this, t, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            FollowedThread f;
            if (!err.empty() || t.conv >= s.conversationCount()) {
                if (done)
                    done(std::move(f));
                return;
            }
            f.conv     = t.conv;
            f.lastRead = t.lastRead;
            for (const json::Value v : doc.root()["messages"]) {
                model::Message m = mapjson::toMessage(v, s);
                if (m.ts == t.root) {
                    f.root = std::move(m);
                } else if (m.ts) {
                    m.threadTs = t.root;
                    f.latestReplies.push_back(std::move(m));
                }
            }
            if (f.root.ts) {
                if (done)
                    done(std::move(f));
                return;
            }
            auto held = std::make_shared<FollowedThread>(std::move(f));
            b.loadMessage(
                t.conv, t.root, [held, done = std::move(done)](bool ok, model::Message root) {
                    if (ok)
                        held->root = std::move(root);
                    if (done)
                        done(std::move(*held));
                }
            );
        }
    );
}

// conversations.replies answers for any ts in the
// conversation — a plain message and a thread root come back as
// messages[0] (limit 1 cuts the rest of the thread), and a reply's own ts
// returns just that reply, which conversations.history never lists.
void SlackBackend::loadMessage(ConvRef conv, Ts ts, MessageDone done) {
    Read              *r  = _read;
    const std::string &id = convId(conv);
    if (id.empty() || !ts) {
        r->later(0, [done = std::move(done)] {
            if (done)
                done(false, {});
        });
        return;
    }
    r->call(
        "conversations.replies",
        net::formEncode({{"channel", id}, {"ts", model::formatTs(ts)}, {"limit", "1"}}),
        [r, ts, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (err.empty())
                for (const json::Value v : doc.root()["messages"]) {
                    model::Message m = mapjson::toMessage(v, r->s);
                    if (m.ts != ts)
                        continue; // a thread root came back instead of the reply
                    if (done)
                        done(true, std::move(m));
                    return;
                }
            if (done)
                done(false, {});
        },
        Read::Lane::Background
    );
}

// A message that arrived: into the Store as a live message, then the badge
// by these rules — every DM message is a red badge,
// a muted conversation badges only mentions and followed-thread replies,
// plain channel thread replies don't badge the channel.
bool SlackBackend::Read::inject(ConvRef c, model::Message m, bool parentIsMe, bool countUnread) {
    if (c >= s.conversationCount())
        return false;
    if (const model::Message *known = s.findMessage(c, m.ts)) {
        // A loaded ordinary thread reply may later be broadcast. Let that
        // event move it into the channel. An older broadcast held with its
        // thread is already seen even before channel history reaches it.
        if (!m.isBroadcast() || known->isBroadcast() || s.indexOf(c, m.ts) != SIZE_MAX)
            return false;
    }
    const bool own            = s.me != kNoUser && m.user == s.me;
    const Ts   root           = m.isReply() ? m.threadTs : 0;
    const bool channelVisible = !root || m.isBroadcast(); // a broadcast has a channel row
    if (own && !m.sendId.empty()) {
        // A client's exact request id is stronger than matching text: two
        // consecutive identical messages are independent sends. Also retire
        // an unconfirmed copy recovered after a restart if an echo confirms it.
        const std::vector<model::Message> *list =
            root && !channelVisible ? s.replies(c, root) : &s.conversation(c).messages;
        if (list)
            for (const model::Message &local : *list)
                if (local.delivery != model::DeliveryState::Confirmed &&
                    local.sendId == m.sendId) {
                    // Keep an in-flight ghost for Undo and let Write::confirm
                    // retire it when chat.postMessage answers.
                    if (local.delivery == model::DeliveryState::Sending)
                        return false;
                    s.removeMessage(c, local.ts);
                    break;
                }
    }
    const Ts          ts      = m.ts;
    const UserRef     author  = m.user;
    const bool        mention = s.mentionsMe(m.text);
    const std::string key     = root ? threadKey(c, root) : std::string();
    // Replying subscribes, as Slack does (again, after an unfollow: a reply
    // newer than it); a thread I started (parent_user_id) is followed
    // whether or not its root is loaded, unless I unfollowed it.
    if (root && own) {
        if (const auto it = unfollowed.find(key); it == unfollowed.end() || m.ts > it->second)
            follow(key);
    } else if (root && parentIsMe && !unfollowed.count(key)) {
        follow(key);
    }
    // Someone held as away just posted: one probe instead of waiting a round
    // (at most one per user per kAwayProbeGapMs: a busy channel's away
    // poster would ask on every message).
    if (!own && author != kNoUser && !s.user(author).active) {
        if (awayProbeAt.size() <= author)
            awayProbeAt.resize(author + 1, 0);
        int64_t &at = awayProbeAt[author];
        if (!at || now() - at >= kAwayProbeGapMs) {
            at = now();
            requestPresence(author, true);
        }
    }

    const model::Conversation &cv      = s.conversation(c);
    uint32_t                   unread0 = cv.unread, mentions0 = cv.mentions;
    const Ts                   lastRead = cv.lastRead;
    // A thread-only reply at or below the thread's read floor is already
    // read on some client: update the root/reply bookkeeping, but do not add
    // channel unread/mentions (a broadcast belongs to the channel cursor).
    const bool                 threadRead = root && !channelVisible && ts <= threadReadFloor[key];
    // A new message reopens a closed DM (Store::addMessage sets member), so
    // it counts as unread even though the conversation was closed here.
    bool counted =
        countUnread && !own && !threadRead && (cv.member || cv.isDirect()) && ts > lastRead;
    const bool                 isDm  = cv.isDirect();
    const bool                 muted = cv.muted || cv.notify == model::NotifyLevel::Nothing;
    // A new live reply in a closed DM (loaded or not) brings it back before
    // the arrival observers and the notification gate see it.
    const auto reopenDirect = [&] {
        if (own || !root || !cv.isDirect())
            return;
        const auto closedIt = closed.find(cv.id);
        if (closedIt != closed.end()) {
            closed.erase(closedIt);
            extrasChanged();
        }
        s.updateConversation(c, [&](model::Conversation &x) {
            x.member = true;
            x.latest = std::max(x.latest, ts);
        });
    };

    if (root && !channelVisible && !s.replies(c, root)) {
        // The Store keeps no copy of a reply in an unloaded thread, so the
        // findMessage() check above cannot see a redelivery of this exact
        // message. Remember what we announced; the map is bounded FIFO.
        const std::string announced = str::concat({key, "\x1F", std::to_string(ts)});
        if (!announcedReplies.insert(announced).second)
            return false;
        announcedOrder.push_back(announced);
        if (announcedOrder.size() > kMaxAnnouncedReplies) {
            announcedReplies.erase(announcedOrder.front());
            announcedOrder.pop_front();
        }
        reopenDirect();
        // The thread isn't loaded: count the reply on its root only (the
        // panel reads the whole thread when it opens).
        s.updateMessage(c, root, [&](model::Message &r) {
            ++r.replyCount;
            r.latestReply = std::max(r.latestReply, ts);
            if (author != kNoUser && r.replyUsers.size() < 5 &&
                std::find(r.replyUsers.begin(), r.replyUsers.end(), author) == r.replyUsers.end())
                r.replyUsers.push_back(author);
        });
        // Still news: what notifies.
        s.announceReply(c, m);
    } else {
        reopenDirect();
        s.addMessage(c, std::move(m));
        // The open, focused chat marks it read as it
        // lands (the shell's observer, inside addMessage). The Store has
        // recounted; count on top of that, and not this message.
        if (const model::Conversation &x = s.conversation(c); x.lastRead != lastRead) {
            unread0   = x.unread;
            mentions0 = x.mentions;
            counted   = counted && ts > x.lastRead;
        }
    }

    // A reply in a thread I follow, or one that
    // mentions me, makes the Threads entry unread.
    if (!own && root && !s.threadMuted(c, root) && (isFollowed(key, parentIsMe) || mention))
        noteUnreadThreadReply(c, root, ts);

    uint32_t du = 0, dm = 0;
    if (counted) {
        const bool threadMuted = root && s.threadMuted(c, root);
        const bool following   = !threadMuted && root && isFollowed(key, parentIsMe);
        // A followed thread reply that is not broadcast is thread attention,
        // not a channel unread/mention: the Threads entry and the per-
        // conversation thread count carry it. An explicit mention, a DM or a
        // broadcast still counts on the conversation too (attention takes
        // the larger of the two, so it is not added twice).
        const bool followingOnly = !channelVisible && root && following && !mention && !isDm;
        if (!channelVisible && root && !mention && !following && (threadMuted || !isDm)) {
            // lives in the thread, not the channel
        } else if (!muted) {
            if (!followingOnly) {
                du = 1;
                dm = isDm || mention;
            }
        } else if (isDm || mention) {
            // Muted still badges a DM or a mention; an ordinary muted channel
            // post stays quiet. A followed thread reply has its own attention.
            du = dm = 1;
        }
    }
    const model::Conversation &now = s.conversation(c);
    if (now.unread != unread0 + du || now.mentions != mentions0 + dm || now.latest < ts)
        s.updateConversation(c, [&](model::Conversation &x) {
            x.unread   = unread0 + du;
            x.mentions = mentions0 + dm;
            x.latest   = std::max(x.latest, ts); // replies too: list relevance
        });
    return true;
}

void SlackBackend::setWindowVisible(bool v) {
    Read &r = *_read;
    if (r.visible == v)
        return;
    r.visible = v;
    // Shown again: the open chat and the presence dots at the next tick.
    if (v)
        r.lastFg = r.lastPresence = 0;
#ifdef __EMSCRIPTEN__ // a page in the background stands still: catch up now
    if (v && r.started)
        r.later(0, [&r] { r.tick(); });
#endif
}

// ── For the realtime half ───────────────────────────────────────────────────

bool SlackBackend::deliver(ConvRef c, model::Message m, bool parentIsMe) {
    return _read->inject(c, std::move(m), parentIsMe);
}

void SlackBackend::followThread(ConvRef c, Ts root) {
    if (root)
        _read->follow(threadKey(c, root));
}

// A reply's optimistic follow is not the only thing that can move this
// thread's state; a refusal restores it only when nothing newer happened.
uint64_t SlackBackend::followEpoch() const { return _read->followEpoch; }

void SlackBackend::noteFollowActivity() { ++_read->followEpoch; }

// Undo a reply send's optimistic follow locally. Slack never took the reply,
// so no subscriptions.thread.remove is sent.
void SlackBackend::restoreThreadFollowed(ConvRef c, Ts root, bool on) {
    if (!root)
        return;
    const std::string key = threadKey(c, root);
    if (on)
        _read->follow(key);
    else
        _read->unfollow(key);
}

bool SlackBackend::Read::follow(const std::string &key) {
    const bool wasOff = unfollowed.erase(key) > 0;
    if (!followed.insert(key).second) {
        if (wasOff) {
            ++followEpoch;
            extrasChanged();
        }
        return false;
    }
    ++followEpoch;
    extrasChanged();
    return true;
}

// Not followed any more, even one I started: its replies stop notifying
// and badging, and the Threads entry lets go of it.
void SlackBackend::Read::unfollow(const std::string &key) {
    const bool wasFollowed = followed.erase(key) > 0;
    const bool wasOff      = unfollowed.count(key) != 0;
    unfollowed[key]        = base::nowMicros();
    if (wasFollowed || !wasOff)
        ++followEpoch;
    if (unreadThreads.erase(key))
        publishUnreadThreads();
    extrasChanged();
}

// A feed answer may set this thread's follow state: no change of mine is
// out, or the poll went after Slack took it.
bool SlackBackend::Read::feedOwns(const std::string &key, uint64_t sent) {
    const auto it = followHeld.find(key);
    if (it == followHeld.end())
        return true;
    if (sent < it->second)
        return false;
    followHeld.erase(it);
    return true;
}

// "Get notified about new replies" / "Turn off notifications for replies":
// here at once, held against the feed until Slack answers.
void SlackBackend::setFollowLocal(ConvRef c, Ts root, bool on) {
    const std::string key  = threadKey(c, root);
    _read->followHeld[key] = Read::kHeld;
    if (on)
        _read->follow(key);
    else
        _read->unfollow(key);
}

// Slack answered the change: the feed polls sent from now on overrule it.
void SlackBackend::followSettled(ConvRef c, Ts root) {
    if (const auto it = _read->followHeld.find(threadKey(c, root)); it != _read->followHeld.end())
        it->second = _read->feedSent + 1;
}

// The thread state that would otherwise grow for the whole run: the followed
// set (persisted: the newest kMaxFollowed roots once it doubled), and the
// feed's per-thread baselines and read floors (ones I still follow or
// with an unread reply stay).
void SlackBackend::Read::pruneThreadState() {
    const auto any = [](const std::string &) { return true; };
    if (pruneThreads(followed, kMaxFollowed, any))
        extrasChanged();
    if (pruneThreads(unfollowed, kMaxFollowed, any))
        extrasChanged();
    // Settled changes to threads the feed never showed again.
    if (followHeld.size() > kMaxThreadState)
        std::erase_if(followHeld, [](const auto &kv) { return kv.second != kHeld; });
    const auto pruneMap = [&](auto &m) {
        if (m.size() <= 2 * kMaxThreadState)
            return;
        std::vector<Ts> roots;
        for (const auto &[k, ts] : m)
            roots.push_back(keyTs(k));
        const Ts cut = pruneCut(std::move(roots), kMaxThreadState);
        std::erase_if(m, [&](const auto &kv) {
            return keyTs(kv.first) < cut && !followed.count(kv.first) &&
                   !unreadThreads.count(kv.first);
        });
    };
    pruneMap(threadBaseline);
    pruneMap(threadReadFloor);
    pruneMap(threadReadSeen);
    pruneMap(threadUnreadPending);
    pruneMap(threadUnreadMarkEpoch);
}

// The newest server-confirmed reply of a loaded thread (0: none).
Ts SlackBackend::Read::newestHeldReply(ConvRef c, Ts root) const {
    const std::vector<const model::Message *> have = s.threadTimeline(c, root);
    for (size_t i = have.size(); i-- > 0;)
        if (serverCopy(*have[i]))
            return have[i]->ts;
    return 0;
}

// conversations.replies with limit 1 answers the root alone (with its
// latest_reply): a quiet thread costs this one small call per poll instead
// of every page of it.
void SlackBackend::Read::checkThreadTip(ConvRef c, Ts root) {
    call(
        "conversations.replies",
        net::formEncode({{"channel", b.convId(c)}, {"ts", model::formatTs(root)}, {"limit", "1"}}),
        [this, c, root](const json::Document &doc, const std::string &err) {
            if (!err.empty() || openConv != c || openThread != root)
                return; // a failure waits for the next poll; a closed thread, for nothing
            for (const json::Value v : doc.root()["messages"]) {
                const model::Message r = mapjson::toMessage(v, s);
                if (r.ts != root)
                    continue;
                const Ts newest = newestHeldReply(c, root);
                if ((r.latestReply ? r.latestReply : r.ts) != (newest ? newest : r.ts))
                    loadThreadPages(c, root, true, nullptr);
                return;
            }
        }
    );
}

ConvRef SlackBackend::mergeConversation(model::Conversation fresh) {
    if (const ConvRef r = _store.findConversation(fresh.id); r != kNoConv)
        _read->carryLocal(fresh, _store.conversation(r));
    return _store.addConversation(std::move(fresh));
}

UserRef SlackBackend::mergeUser(model::User fresh) {
    if (const UserRef r = _store.findUser(fresh.id); r != kNoUser) {
        fresh.active = _store.user(r).active;
        fresh.dnd    = _store.user(r).dnd;
    }
    return _store.addUser(std::move(fresh));
}

void SlackBackend::reloadConversations() {
    _read->loadConversations([](const std::string &) {});
}

void SlackBackend::loadChannelDirectory() {
    _read->loadChannelDirectory();
}

void SlackBackend::backfillOpen() {
    if (_read->openConv != kNoConv) {
        _read->lastFg = _read->now();
        _read->pollConversation(_read->openConv, true);
    }
}

void SlackBackend::reloadUsergroups() {
    _read->loadUsergroups();
}

std::vector<model::Backend::Command> SlackBackend::serverCommands() const {
    return _read->serverCommands;
}

uint64_t SlackBackend::commandsRev() const {
    return _read->commandsRev;
}

void SlackBackend::rearmReminders() {
    _read->armReminders();
}

void SlackBackend::savedChanged() {
    if (!_read)
        return;
    _read->extrasChanged();
    rearmReminders();
}

void SlackBackend::savedChangedLocal(ConvRef conv, Ts ts, bool saved) {
    if (_read)
        _read->noteLocalSaved(conv, ts, saved);
}

void SlackBackend::noteRateLimited(const std::string &method, int64_t secs) {
    _read->noteRateLimited(method, secs);
}

bool SlackBackend::isDead(const std::string &id) const {
    return _read->dead.count(id) > 0;
}

void SlackBackend::markDead(const std::string &id) {
    _read->markDead(id);
}

void SlackBackend::markAlive(const std::string &id) {
    _read->markAlive(id);
}

void SlackBackend::noteUnreadMark(ConvRef c, Ts target) {
    _read->noteUnreadMark(c, target);
}

void SlackBackend::confirmUnreadMark(ConvRef c, Ts target, bool ok) {
    _read->confirmUnreadMark(c, target, ok);
}

void SlackBackend::releaseUnreadMark(ConvRef c, Ts ts) {
    _read->releaseUnreadMark(c, ts);
}

bool SlackBackend::acceptMarkedEvent(ConvRef c, Ts ts) {
    return _read->acceptMarkedEvent(c, ts);
}

void SlackBackend::threadRead(ConvRef c, Ts root, Ts upTo) {
    _read->threadRead(c, root, upTo);
}

// Slack has no call for all of them: each thread the Threads entry counts
// is marked up to its newest reply, as opening it would. That includes
// threads the feed no longer lists (read on another client, a mention in
// one I don't follow), which nothing else clears.
void SlackBackend::markAllThreadsRead(prim::Fn<void(bool ok)> done) {
    std::vector<std::pair<std::string, Ts>> unread(
        _read->unreadThreads.begin(), _read->unreadThreads.end()
    );
    for (const auto &[key, newest] : unread)
        markThreadRead(keyConv(key), keyTs(key), newest);
    _read->unreadThreads.clear(); // what markThreadRead skipped (a gone conversation)
    _read->publishUnreadThreads();
    if (done)
        done(true);
}

void SlackBackend::threadUnread(ConvRef c, Ts root, Ts to) {
    _read->threadUnread(c, root, to);
}

void SlackBackend::readPages(
    std::string                         method,
    std::string                         form,
    std::string                         key,
    prim::Fn<void(const json::Value &)> onPage,
    prim::Fn<void(const std::string &)> onDone
) {
    _read->paginate(
        std::move(method), std::move(form), std::move(key), std::move(onPage), std::move(onDone)
    );
}

void SlackBackend::readCall(std::string method, std::string form, ApiDone done, bool background) {
    _read->call(
        std::move(method),
        std::move(form),
        std::move(done),
        background ? Read::Lane::Background : Read::Lane::Normal
    );
}

// ── Contract odds and ends ──────────────────────────────────────────────────

SlackBackend::Read *SlackBackend::newRead(SlackBackend &b) {
    return new Read(b);
}

void SlackBackend::deleteRead(Read *r) {
    delete r;
}

// The capabilities, for the fields the shell gates on.
model::Backend::Capabilities SlackBackend::capabilities() const {
    Capabilities c;
    c.huddles          = true;
    c.replyBroadcast   = true;
    c.scheduledSend    = true;                 // chat.scheduleMessage
    c.memberList       = true;                 // conversations.members
    c.threadsView      = _creds.sessionAuth(); // subscriptions.thread.getView: xoxc only
    c.activityView     = _creds.sessionAuth(); // activity.feed: xoxc only
    c.messageReminders = _creds.sessionAuth(); // saved.*: xoxc only
    c.presence         = true;                 // polled users.getPresence
    c.selfStatus       = true;
    c.canvases         = true;
    c.bookmarks        = true;                 // bookmarks.list
    c.sharedFiles      = true;                 // files.list?channel=
    c.fileUpload       = true;                 // files.getUploadURLExternal
    c.removePreview    = _creds.sessionAuth(); // chat.deleteAttachment: internal, xoxc only
    c.slashCommands    = true;                 // the built-ins, commands.list, chat.command
    c.sidebarTheme     = _creds.sessionAuth(); // users.prefs.get: xoxc only
    c.customSections   = _creds.sessionAuth(); // users.channelSections.*: xoxc only
    c.vips             = _creds.sessionAuth(); // users.prefs.get's vip_users: xoxc only
    c.groupDms         = true;                 // conversations.open with several users
    c.workflows        = _creds.sessionAuth(); // workflows.triggers.trip + the RTM link: xoxc only
    return c;
}

void SlackBackend::refreshSelfPresence(prim::Fn<void()> then) {
    _read->refreshSelfPresence(std::move(then));
}

model::Backend::SelfPresence SlackBackend::selfPresence() const {
    return _read->self;
}

int64_t SlackBackend::nowSecs() const {
    return _nowSecsForTest ? _nowSecsForTest : base::nowSecs();
}

void SlackBackend::noteDndChanged() {
    if (_read)
        ++_read->dndEpoch;
}

void SlackBackend::pollDndForTest() {
    if (_read)
        _read->pollDnd({});
}

bool SlackBackend::dndInFlightForTest() const {
    return _read && _read->dndInFlight;
}

} // namespace slack
