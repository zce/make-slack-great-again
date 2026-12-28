// Backend — what a messaging service implements (the demo fixture now, the
// Slack Web API + Socket Mode later). A backend writes everything it learns
// into the Store it was given; the UI never sees payloads, only Store
// changes. Calls return at once; `done` runs later on the UI thread, never
// re-entrantly from inside the call (a network round trip never completes
// synchronously, and callers rely on that ordering).
#pragma once

#include "app/model/store.h"
#include "base/time.h"

#include "prim/fn.h"
#include <string>
#include <string_view>
#include <vector>

namespace model {

class Backend {
public:
    using Done = prim::Fn<void(bool ok, const std::string &error)>;

    explicit Backend(Store &store) : _store(store) {}
    virtual ~Backend()                  = default;
    Backend(const Backend &)            = delete;
    Backend &operator=(const Backend &) = delete;

    // Signs in and loads the workspace, me, users and conversations.
    virtual void connect(Done done)                              = 0;
    // The page of top-level messages before `before` (0 = the newest page).
    // Messages arrive in the Store (Prepend / Append); the conversation's
    // hasMoreBefore says whether another page exists.
    virtual void loadHistory(ConvRef conv, Ts before, Done done) = 0;
    // A thread's replies (the root stays in the conversation's list).
    virtual void loadThread(ConvRef conv, Ts root, Done done)    = 0;
    // What the user is looking at (kNoConv: nothing; thread 0: the channel).
    // Poll-driven backends refresh it more often (the foreground poll).
    virtual void setActiveConversation(ConvRef conv, Ts thread) { (void)conv, (void)thread; }

    // Posts mrkdwn. A pending copy appears in the Store at once; it turns
    // into the confirmed message (pending = false) when the server answers.
    // threadTs != 0 posts a reply.
    virtual void send(ConvRef conv, std::string text, Ts threadTs, Done done) = 0;
    // The same with local files attached (absolute paths; text may be
    // empty). The pending copy shows the files at once. Default: a backend
    // that cannot upload yet sends the text alone.
    virtual void sendWithFiles(
        ConvRef conv, std::string text, Ts threadTs, std::vector<std::string> files, Done done
    ) {
        send(conv, std::move(text), threadTs, std::move(done));
    }
    // User-initiated retry is only permitted for a definite rejection.
    virtual bool retryFailedMessage(ConvRef conv, Ts local) {
        (void)conv;
        (void)local;
        return false;
    }
    virtual void markRead(ConvRef conv, Ts ts) = 0;
    // What follows, down to searchPage(), defaults to nothing for a backend
    // without it: no-ops; openDm gives kNoConv, searchPage finds nothing.
    virtual void edit(ConvRef conv, Ts ts, std::string text);
    virtual void remove(ConvRef conv, Ts ts);
    // A long-running job this backend owns (an upload) can be stopped.
    virtual bool canStopJob(ConvRef, const std::string &jobId) const {
        (void)jobId;
        return false;
    }
    virtual void stopJob(ConvRef, const std::string &jobId) { (void)jobId; }
    virtual void react(ConvRef conv, Ts ts, std::string_view name, bool add);
    // "Mark unread": the read cursor moves back to just before ts.
    virtual void markUnread(ConvRef conv, Ts ts);
    virtual void setStarred(ConvRef conv, bool starred);
    // Muting silences a conversation (no notifications, no badge).
    virtual void setMuted(ConvRef conv, bool muted);
    virtual void setNotifyLevel(ConvRef conv, NotifyLevel level);
    // Leaves a channel, closes a DM (it comes back with the next message or
    // openDm). member = false.
    virtual void leave(ConvRef conv);
    // The DM with `user` (opened or created); done gets kNoConv on failure.
    virtual void openDm(UserRef user, prim::Fn<void(ConvRef)> done);
    // A group DM (Slack's mpdm) with `users`, me implied: an existing group of
    // exactly those people is reopened, never remade. One user is a DM (that
    // is what openDm does). done gets kNoConv on failure.
    virtual void openDmGroup(const std::vector<UserRef> &users, prim::Fn<void(ConvRef)> done);
    virtual void setPinned(ConvRef conv, Ts ts, bool pinned);
    virtual void setSaved(ConvRef conv, Ts ts, bool saved);
    // Deletes a file from a message (own or as an admin).
    virtual void deleteFile(ConvRef conv, Ts ts, const std::string &fileId);
    // "Remove preview" on an own message (Capabilities::removePreview):
    // strips attachment `attachmentId` (Slack's positional id, 1-based) for
    // everyone; on success the Store's message loses it. Default: fails.
    virtual void deleteAttachment(ConvRef conv, Ts ts, int attachmentId, Done done) {
        (void)conv, (void)ts, (void)attachmentId;
        if (done)
            done(false, "not supported");
    }
    // A file's bytes (a File's source(): an http(s) URL of this service) to
    // `toPath`, with the service's credentials; the write happens off the UI
    // thread. Local paths never come here: the
    // screens copy those themselves (screens/common/downloads.h). Default,
    // for backends without remote files: fails at once.
    virtual void downloadFile(const std::string &url, std::string toPath, Done done) {
        (void)url, (void)toPath;
        if (done)
            done(false, "not supported");
    }
    // "Remind me": a saved item with a due time (epoch secs); 0 removes it.
    virtual void setReminder(ConvRef conv, Ts ts, int64_t dueSecs);

    // "Find a channel" / "Create a channel": joins a listed channel, or
    // creates one (name already lower-cased and dashed). done(conv, "") once
    // it is a member conversation in the Store, done(kNoConv, why) else.
    using ConvDone = prim::Fn<void(ConvRef, const std::string &error)>;
    virtual void joinChannel(ConvRef conv, ConvDone done) {
        (void)conv;
        if (done)
            done(kNoConv, "not supported");
    }
    virtual void createChannel(std::string name, bool isPrivate, ConvDone done) {
        (void)name, (void)isPrivate;
        if (done)
            done(kNoConv, "not supported");
    }
    // "Find a channel" opened: the channels I'm not in, fetched into the
    // Store as non-members (a Roster change) where the roster lacks them.
    virtual void loadChannelDirectory() {}

    // Slash commands a conversation offers (the composer's "/" list).
    struct Command {
        std::string name, desc, usage;
        bool        local = false; // runLocalCommand answers it; nothing is sent
        // Where it comes from, the row's label: "Slack" or an app's name.
        std::string source;
        // Its picture (a Slack app's icon); "" = the service's: the Slack
        // mark for Slack's own (source "Slack"), else the workspace's.
        std::string icon;
        bool        app = false; // a Slack app's: an initial chip when it has no icon
    };
    virtual std::vector<Command> commands(ConvRef) { return {}; }
    // Moves whenever commands(c) would answer differently, so the "/" list
    // needn't copy them per keystroke; 0 = unknown, ask commands() each time.
    virtual uint64_t             commandsRevision(ConvRef) { return 0; }
    // A local command: rows for a dialog (/status), a conversation to open
    // (/clear), or why it can't run. thread: the root it was typed in (0:
    // the channel) — what it posts goes there.
    struct LocalResult {
        std::vector<std::pair<std::string, std::string>> status;
        ConvRef                                          open = kNoConv;
        std::string                                      error;
    };
    // Called exactly once, always, even though most commands have nothing
    // to answer with: done(form, "") when it opens a form to fill in (show
    // it; then submitForm or closeForm) — a workspace or app command, not
    // only msga's own, can answer this way; done({}, "") otherwise, once
    // it's run (or failed — LocalResult::error is still how that's shown).
    using FormDone = prim::Fn<void(Form form, std::string error)>;
    virtual LocalResult runLocalCommand(
        ConvRef,
        Ts                 thread,
        const std::string &name,
        const std::string &args,
        FormDone           done = nullptr
    ) {
        (void)thread, (void)name, (void)args;
        if (done)
            done({}, {});
        return {};
    }
    // "Delete message" where deleting depends on more than authorship.
    virtual bool                 canDeleteMessage(ConvRef, Ts) const { return true; }
    // A message's button (Message extras' buttons) pressed. A button the
    // service won't let this client press (Slack's legacy attachment
    // buttons, a token without the internal API) fails with
    // kUnpressableButton.
    static constexpr const char *kUnpressableButton = "unpressable_button";
    virtual void pressButton(ConvRef conv, Ts ts, const std::string &buttonId, Done done) {
        (void)conv, (void)ts, (void)buttonId;
        if (done)
            done(false, "not supported");
    }
    // "Name conversation…": a name only this client shows ("" = the
    // service's own again).
    virtual void setLocalName(ConvRef conv, std::string name) {
        _store.updateConversation(conv, [&](Conversation &c) { c.localName = std::move(name); });
    }
    // The sidebar's own sections (Capabilities::customSections,
    // Store::sections). Every edit shows in the Store at once. These defaults
    // keep the sections in this client (sectionsChanged() saves them); a
    // service that has them (Slack) sends each edit on.
    // createSection: a new section at the top, holding `first` (kNoConv: empty).
    virtual void createSection(std::string name, std::string emoji, ConvRef first);
    virtual void updateSection(const std::string &id, std::string name, std::string emoji);
    // Its conversations go back to their own sections.
    virtual void deleteSection(const std::string &id);
    // Into section `id` ("" = out of its section). A conversation is in one
    // place only: moving a starred one unstars it, starring one takes it out
    // of its section (leaveSection).
    virtual void moveToSection(ConvRef conv, const std::string &id);
    // One place up (step -1) or down (+1) among the sections.
    virtual void moveSection(const std::string &id, int step);
    // The signed-in user is typing in conv (thread 0 = the channel). Call
    // repeatedly while typing; backends rate-limit the outgoing event.
    virtual void userTyping(ConvRef conv, Ts threadTs);

    // What the service can do: the UI shows a control only where it works
    // (the fields the shell gates on).
    struct Capabilities {
        bool huddles          = false; // header huddle button, sidebar huddle pills
        bool replyBroadcast   = false; // "Also send to channel" under the thread composer
        bool scheduledSend    = false; // the composer's schedule-send chevron
        bool memberList       = false; // the header's members button opens the list
        bool threadsView      = false; // the sidebar's "Threads" entry
        bool activityView     = false; // the sidebar's "Activity" entry
        bool messageReminders = false; // "Saved messages" (while something is saved)
        bool presence         = true;  // presence dots, the footer's presence toggle
        bool selfStatus       = true;  // "Manage status" in the footer's avatar menu
        bool profileContact   = true;  // "Manage profile" has email and phone
        bool slashCommands    = false; // the composer's "/" list (commands())
        bool canvases         = false; // the header's canvas tab (the canvas calls)
        bool bookmarks        = false; // the header's Bookmarks tab (loadBookmarks)
        bool sharedFiles      = false; // the header's Files tab (loadConversationFiles)
        bool fileUpload       = false; // Forward re-uploads a message's files (else: links)
        bool removePreview    = false; // deleteAttachment: a link preview's "Remove preview"
        bool sidebarTheme     = false; // loadSidebarTheme: Settings' "Use my Slack theme"
        bool customSections   = false; // the sidebar's own sections (createSection…)
        bool vips             = false; // the sidebar's "VIP unreads" section
        bool groupDms         = false; // People's "New group DM" (openDmGroup)
        bool workflows        = false; // featured/bookmarked workflows start (startWorkflow)
        bool send             = true;  // can post messages (a read-only cached workspace cannot)
    };
    virtual Capabilities capabilities() const { return {}; }

    // The service it talks to. The UI shows that service's mark (its logo)
    // where it stands for the service (the emoji picker's custom emoji):
    // screens/common/service_mark.h maps it to the icon, so a new service
    // adds itself here and its logo there.
    enum class Service : uint8_t { Other, Slack, Mattermost };
    virtual Service service() const { return Service::Other; }

    // How I look to others: phantom away = away only
    // because no official client holds a connection.
    struct SelfPresence {
        bool loaded = false, active = false, online = false, manualAway = false;
        bool phantomAway() const { return loaded && !active && !online && !manualAway; }
    };
    virtual SelfPresence selfPresence() const { return {}; }
    // Someone's presence asked for now (a DM or their profile card just
    // opened), not on the poll's next round; the Store follows.
    virtual void         requestPresence(UserRef u) { (void)u; }
    // away = true forces "away" (the footer's toggle); false = automatic.
    virtual void         setPresence(bool away, Done done) { (void)away, (void)done; }
    // The presence link: a connection the app holds so
    // the service counts it as a running client — Slack shows you active
    // only while one is up. Settings → General → Presence, in its order.
    enum class PresenceMode : uint8_t {
        WhileRunning, // held as long as the app runs
        WhileUsing,   // dropped after 30 minutes without input
        Native,       // none: left to the official apps
    };
    // Where the link stands (the footer's presence tooltip says why).
    enum class PresenceLink : uint8_t {
        Off,         // Native, or a service without one
        Connecting,  // being (re)established
        Active,      // up: the service counts us as connected
        Idle,        // WhileUsing dropped it; any input brings it back
        Unavailable, // the service refused it for these credentials
    };
    // People's names (Settings → Appearance → Names, in its order): as the
    // account's own preference in the service says (full names where it
    // has none), or always full / display names. setNamesMode: the backend
    // sets Store::setRealNames from it.
    enum class NamesMode : uint8_t { Service, Full, Display };
    virtual void         setPresenceMode(PresenceMode mode) { (void)mode; }
    virtual void         setNamesMode(NamesMode mode) { (void)mode; }
    virtual PresenceLink presenceLink() const { return PresenceLink::Off; }
    // Real input in the app (a click, a key, a scroll; the shell throttles
    // it to one call per 20 s): the WhileUsing idle clock and the service's
    // own activity signal.
    virtual void         noteUserActivity() {}
    // Whether the main window shows (false: hidden to the tray or
    // minimised). Hidden, a backend polls only what notifies; true until
    // told otherwise.
    virtual void         setWindowVisible(bool visible) { (void)visible; }
    // My status: emoji shortcode (no colons, "" = none), text, expiry (epoch
    // secs, 0 = never). Success updates my User in the Store.
    virtual void         setStatus(std::string emoji, std::string text, int64_t expiry, Done done) {
        (void)emoji, (void)text, (void)expiry, (void)done;
    }
    // My profile (the footer's "Manage profile"): what users.profile.get
    // returns, a change of it, and a new photo (a local image path).
    struct MyProfile {
        std::string displayName, realName, email, phone, avatar;
    };
    virtual void loadMyProfile(prim::Fn<void(MyProfile)> done) {
        const User &me = _store.user(_store.me);
        MyProfile   p{me.displayName, std::string(me.label()), me.email, {}, me.avatar};
        if (done)
            done(std::move(p));
    }
    virtual void updateProfile(std::string name, std::string email, std::string phone, Done done) {
        (void)name, (void)email, (void)phone;
        if (done)
            done(false, "not supported");
    }
    virtual void setPhoto(std::string path, Done done) {
        (void)path;
        if (done)
            done(false, "not supported");
    }

    // ── Custom emoji ────────────────────────────────────────────────────────
    // Whether the emoji picker offers "Add emoji": not at all (`shown`
    // false), or greyed out with `blocked` saying why (a tooltip).
    struct EmojiUpload {
        bool        shown = false;
        std::string blocked; // "": it can be used
    };
    virtual EmojiUpload emojiUpload() const { return {}; }
    // Adds the picture at `path` as the workspace's custom emoji `name`; once
    // done, the Store's custom emoji have it. An error is the service's own
    // ("error_name_taken"…) or "file_unreadable".
    virtual void        addEmoji(std::string name, std::string path, Done done) {
        (void)name, (void)path;
        if (done)
            done(false, "not supported");
    }
    // A thread reply that also appears in the channel ("Also send to channel").
    virtual void sendBroadcast(ConvRef conv, std::string text, Ts threadTs, Done done) {
        send(conv, std::move(text), threadTs, std::move(done));
    }
    // The same with files attached.
    virtual void sendFilesBroadcast(
        ConvRef conv, std::string text, Ts threadTs, std::vector<std::string> files, Done done
    ) {
        sendWithFiles(conv, std::move(text), threadTs, std::move(files), std::move(done));
    }
    // Posts at `postAt` (epoch secs) instead of now; a thread reply when
    // `threadTs` is set.
    virtual void
    scheduleMessage(ConvRef conv, std::string text, Ts threadTs, int64_t postAt, Done done) {
        (void)conv, (void)text, (void)threadTs, (void)postAt, (void)done;
    }
    // The composer's message with Block Kit `blocks` (a JSON array: the
    // rich_text block mrkdwn::compose builds for lists) next to its mrkdwn
    // `text`, which the pending copy shows. A service without blocks sends
    // the text alone (the defaults).
    virtual void sendBlocks(
        ConvRef conv, std::string text, std::string blocks, Ts threadTs, bool broadcast, Done done
    ) {
        (void)blocks;
        if (broadcast)
            sendBroadcast(conv, std::move(text), threadTs, std::move(done));
        else
            send(conv, std::move(text), threadTs, std::move(done));
    }
    virtual void editBlocks(ConvRef conv, Ts ts, std::string text, std::string blocks) {
        (void)blocks;
        edit(conv, ts, std::move(text));
    }
    virtual void scheduleBlocks(
        ConvRef conv, std::string text, std::string blocks, Ts threadTs, int64_t postAt, Done done
    ) {
        (void)blocks;
        scheduleMessage(conv, std::move(text), threadTs, postAt, std::move(done));
    }
    // The messages still waiting to be posted, listed into the Store again
    // (Store::setScheduled): the Scheduled messages page asks when it opens.
    virtual void refreshScheduled() {}
    // Cancels one (Store::ScheduledItem::id); the Store drops it once the
    // service agrees.
    virtual void cancelScheduled(const std::string &id, Done done) {
        (void)id;
        if (done)
            done(false, "not_supported");
    }
    // Everyone in a channel or group DM (the header's member list); `error`
    // is the service's reason when the list couldn't be loaded.
    using MembersDone = prim::Fn<void(std::vector<UserRef> members, std::string error)>;
    virtual void loadMembers(ConvRef conv, MembersDone done) {
        (void)conv;
        if (done)
            done({}, {});
    }
    // A GIF search service of the backend's own (the demo's stand-in GIPHY);
    // without one the composer's picker asks for a GIPHY key. An empty query
    // is "trending".
    struct Gif {
        std::string url, preview, title; // local paths or URLs
        int         width = 0, height = 0;
    };
    virtual bool gifSearchAvailable() const { return false; }
    virtual void searchGifs(std::string query, prim::Fn<void(std::vector<Gif>)> done) {
        (void)query;
        if (done)
            done({});
    }

    // ── Channel canvases ────────────────────────────────────────────────────
    // A conversation's canvas is Conversation::canvasId / canvasTitle; these
    // calls keep both up to date in the Store. Slack has no read API for a
    // canvas: content arrives as the HTML its file serves (blocks carrying
    // section ids), and is written back as canvas markdown (real markdown,
    // not mrkdwn).
    // canvases.edit's operations: the title, the whole document, or one
    // section (a section diff; ids from the HTML's blocks).
    struct CanvasChange {
        enum class Op : uint8_t {
            Rename,
            ReplaceAll,
            ReplaceSection,
            DeleteSection,
            InsertBefore,
            InsertAfter,
        };
        Op          op = Op::ReplaceAll;
        std::string markdown;  // Rename: the new title; DeleteSection: unused
        std::string sectionId; // the *Section / Insert* ops
    };
    enum class CanvasState : uint8_t {
        Ok,       // there (title and link may still be "" after a passing failure)
        Gone,     // deleted, though the conversation still names it
        NoAccess, // there, but this account may not view it
    };
    // Looks the conversation's canvas up (conversations.info); done(fileId),
    // "" = none.
    virtual void loadChannelCanvas(ConvRef conv, prim::Fn<void(std::string fileId)> done) {
        if (done)
            done(
                conv < _store.conversationCount() ? _store.conversation(conv).canvasId
                                                  : std::string()
            );
    }
    // The canvas's title (the tab) and permalink ("Copy link").
    using CanvasMetaDone =
        prim::Fn<void(std::string title, std::string permalink, CanvasState state)>;
    virtual void loadCanvasMeta(const std::string &fileId, CanvasMetaDone done) {
        (void)fileId;
        if (done)
            done({}, {}, CanvasState::Ok);
    }
    // The canvas as HTML; error "" on success.
    using CanvasHtmlDone = prim::Fn<void(std::string html, std::string error)>;
    virtual void loadCanvasContent(const std::string &fileId, CanvasHtmlDone done) {
        (void)fileId;
        if (done)
            done({}, "not_supported");
    }
    // Creates the conversation's canvas with `markdown` in it; done(fileId,
    // "") or done("", error) ("…already_exists": it had one we didn't know).
    using CanvasCreated = prim::Fn<void(std::string fileId, std::string error)>;
    virtual void createChannelCanvas(ConvRef conv, std::string markdown, CanvasCreated done) {
        (void)conv, (void)markdown;
        if (done)
            done({}, "not_supported");
    }
    // Applies the changes in order; stops at the first failure.
    virtual void
    editCanvas(const std::string &fileId, std::vector<CanvasChange> changes, Done done) {
        (void)fileId, (void)changes;
        if (done)
            done(false, "not_supported");
    }
    // For everyone, for good (Slack has no undo).
    virtual void deleteCanvas(const std::string &fileId, Done done) {
        (void)fileId;
        if (done)
            done(false, "not_supported");
    }

    // ── Bookmarks and files ────────────────────────────────────────────────
    // The conversation's bookmarks, in its order: links, and bookmarked
    // workflows (Bookmark::workflow set; the Workflows tab's), no pins.
    // ok = false: the list couldn't be read (the tab keeps what it showed).
    using BookmarksDone = prim::Fn<void(bool ok, std::vector<Bookmark> bookmarks)>;
    virtual void loadBookmarks(ConvRef conv, BookmarksDone done) {
        (void)conv;
        if (done)
            done(true, {});
    }

    // ── Workflows and their forms (Capabilities::workflows) ───────────────
    // A conversation's featured workflows are Conversation::featuredWorkflows
    // (refreshed by loadChannelCanvas's look as it opens); its bookmarked ones
    // come with loadBookmarks.
    //
    // A workflow's title and description, as it is now (a bookmark keeps
    // the title it had when bookmarked). done never runs after the backend
    // is gone; an empty title: unknown.
    virtual void lookUpWorkflow(const std::string &trigger, prim::Fn<void(WorkflowLink)> done) {
        if (done)
            done({trigger, {}, {}});
    }
    // Starts a workflow from `conv`. done(form, "") when it opens a form to
    // fill in (show it; then submitForm or closeForm); done({}, "") when it
    // runs without one; done({}, error) when it didn't start (error says
    // why, for the banner).
    virtual void startWorkflow(ConvRef conv, const std::string &trigger, FormDone done) {
        (void)conv, (void)trigger;
        if (done)
            done({}, "not_supported");
    }
    // What a submit came to: the form's next step (next.id set: show it in
    // place of this one), the fields the service refused (one message per
    // field, "" = fine; the form stays), a failure (error), or none of these:
    // done, the form goes.
    struct FormResult {
        Form                     next;
        std::vector<std::string> fieldErrors;
        std::string              error;
    };
    // The answers, one per form field (FormField order). Sent once, never
    // retried: a repeat would run the workflow's next step twice. The
    // required fields are the caller's to check: the service takes an empty
    // one (and posts it).
    virtual void
    submitForm(const Form &form, std::vector<FormAnswer> answers, prim::Fn<void(FormResult)> done) {
        (void)form, (void)answers;
        if (done)
            done({{}, {}, "not_supported"});
    }
    // The form is dismissed (Close, ×, Escape): the workflow stops waiting.
    virtual void closeForm(const Form &form) { (void)form; }
    // One page of the files shared in the conversation, newest first (page
    // 1 first). nextPage 0 = the last page; error "" on success.
    struct FilesPage {
        std::vector<SharedFile> files;
        int                     nextPage = 0;
        std::string             error;
    };
    // Default, for backends whose Store holds everything: the files of the
    // Store's messages and replies, newest first, in one page.
    virtual void loadConversationFiles(ConvRef conv, int page, prim::Fn<void(FilesPage)> done);

    using FileDone = prim::Fn<void(File, const std::string &)>;
    virtual void loadFile(const std::string &id, FileDone done) {
        (void)id;
        if (done)
            done({}, "not_supported");
    }

    // The message in conv that first shared the file (thread: its root when it
    // is a reply); ts 0: none found.
    virtual void findFileMessage(
        ConvRef /*conv*/, const std::string & /*id*/, prim::Fn<void(Ts ts, Ts thread)> done
    ) {
        done(0, 0);
    }

    // One message by ts — top-level, a thread root or a reply — as a copy, for
    // what the loaded history may not hold (the Saved messages page's
    // previews). ok = false: gone, or not readable.
    // Default, for backends whose Store holds everything: the Store's copy,
    // answered at once.
    using MessageDone = prim::Fn<void(bool ok, Message m)>;
    virtual void loadMessage(ConvRef conv, Ts ts, MessageDone done) {
        const Message *m = _store.findMessage(conv, ts);
        if (done)
            done(m != nullptr, m ? m->clone() : Message());
    }

    // ── Links ───────────────────────────────────────────────────────────────
    // A message's link as this service's own apps open it (Copy link,
    // sharing). Default: the Store's, Slack's shape.
    virtual std::string messageLink(ConvRef conv, Ts ts, Ts thread) const {
        return _store.permalink(conv, ts, thread);
    }
#ifdef MSGA_MULTIBACKEND
    // Where a link into this workspace leads: a channel (ts 0), or a message
    // and its thread's root (0: not a reply). False, `done` never called,
    // when the URL isn't one of this workspace's; else `done` once, with an
    // error when it can't be found. Default: none are (Slack's links go
    // through the shell's own parser; only Mattermost resolves its own).
    struct LinkTarget {
        ConvRef conv = kNoConv;
        Ts      ts = 0, thread = 0;
    };
    using LinkDone = prim::Fn<void(LinkTarget, const std::string &error)>;
    virtual bool resolveLink(const std::string &url, LinkDone done) {
        (void)url;
        (void)done;
        return false;
    }
#endif

    struct SearchHit {
        ConvRef     conv   = kNoConv;
        Ts          ts     = 0;
        Ts          thread = 0; // non-zero: a reply in that thread
        std::string text;       // the message's mrkdwn (it may not be loaded)
        UserRef     user   = kNoUser; // sender, if known
        std::string sender;     // fallback from the server (e.g. a removed user)
    };
    struct SearchPage {
        std::vector<SearchHit> hits;
        std::string           nextCursor; // Slack's opaque next_cursor; empty at end
        std::string           error;      // nonempty on API/transport failure, never an empty success
    };
    using SearchPageDone = prim::Fn<void(SearchPage)>;
    // One page of messages containing `query`, newest first. Use "*" for the
    // first page, then pass the previous page's nextCursor unchanged. With
    // `onlyIn` set, only that conversation's messages: backends narrow the
    // query server-side where they can and filter the hits to it either way.
    // A backend without search answers an empty page.
    virtual void searchPage(
        std::string query, std::string cursor, SearchPageDone done, ConvRef onlyIn = kNoConv
    );

    // The sidebar's "Threads" page (Capabilities::threadsView):
    // the threads I follow, newest activity first. Copies,
    // not Store data: a root may be far older than the loaded history.
    struct FollowedThread {
        ConvRef              conv = kNoConv;
        Message              root;          // with its reply count and participants
        std::vector<Message> latestReplies; // the last few, oldest first
        Ts                   lastRead = 0;  // my read cursor inside the thread
    };
    struct ThreadsView {
        std::vector<FollowedThread> threads;
        int                         totalUnreadReplies = 0;
        bool                        hasMore            = false;
        std::string                 nextCursor; // the next call's `cursor`
        std::string                 error;      // ok = false: Slack's error code, if any
    };
    // One page ("" = the first). ok = false: unavailable, or it failed.
    using ThreadsViewDone = prim::Fn<void(bool ok, ThreadsView page)>;
    virtual void loadThreadsView(std::string cursor, ThreadsViewDone done) {
        (void)cursor;
        if (done)
            done(false, {});
    }
    // My read cursor in a followed thread moves to ts (best effort).
    virtual void markThreadRead(ConvRef conv, Ts root, Ts ts) { (void)conv, (void)root, (void)ts; }
    // The Threads page's "Mark all as read": every followed thread with
    // unread replies is read up to its newest one, and the Threads entry
    // (with the rail dot and app badge it lights) goes dark at once. done
    // (ok = false: the service refused; its next count brings the unread
    // state back).
    virtual void markAllThreadsRead(prim::Fn<void(bool ok)> done) {
        if (done)
            done(true);
    }
    // "Mark unread" on a reply: the thread's read cursor moves back to just
    // before ts, so the thread is unread again from that reply (the Threads
    // entry, the Threads page); the channel's own cursor stays. Only where
    // canMarkThreadUnread says so (a followed thread, where the service
    // keeps a cursor for it).
    virtual bool canMarkThreadUnread(ConvRef conv, Ts root) const {
        (void)conv, (void)root;
        return false;
    }
    virtual void markThreadUnread(ConvRef conv, Ts root, Ts ts) {
        (void)conv, (void)root, (void)ts;
    }

    // The sidebar's "Activity" page (Capabilities::activityView): what
    // notified me, newest first — mentions, thread replies, reactions to my
    // messages, direct messages, posts in channels on "All new posts".
    // Copies, not Store data.
    struct ActivityItem {
        enum class Kind : uint8_t { Mention, Thread, Reaction, Dm, Channel };
        // The service's handle on the item (setActivityRead).
        std::string key, type, feedTs;
        Kind        kind   = Kind::Mention;
        bool        unread = false;
        ConvRef     conv   = kNoConv;
        Ts          ts     = 0;       // the message
        Ts          thread = 0;       // its thread's root (a Thread item: the thread)
        UserRef     actor  = kNoUser; // who reacted (a Reaction)
        std::string reaction;         // the emoji's name (a Reaction)
        int         count = 0;        // new messages it stands for (a DM, a thread)
        Message     message;          // ts 0: it couldn't be loaded
    };
    // The page's tabs.
    enum class ActivityFilter : uint8_t { All, Dms, Mentions, Threads };
    struct ActivityFeed {
        std::vector<ActivityItem> items;
        std::string               nextCursor; // "" = no more
        std::string               error;      // ok = false: the service's error code, if any
    };
    // One page ("" = the first); unreadOnly: the unread items alone.
    using ActivityDone = prim::Fn<void(bool ok, ActivityFeed page)>;
    virtual void
    loadActivity(ActivityFilter filter, bool unreadOnly, std::string cursor, ActivityDone done) {
        (void)filter, (void)unreadOnly, (void)cursor;
        if (done)
            done(false, {});
    }
    // Marks an item read or unread in the feed (best effort).
    virtual void setActivityRead(const ActivityItem &item, bool read) { (void)item, (void)read; }

    // A thread I follow (started, replied in, subscribed)
    // — its replies are important (notify, badge).
    virtual bool threadFollowed(ConvRef conv, Ts root) const {
        (void)conv, (void)root;
        return false;
    }
    // Following a thread by hand, kept in the service so its other clients
    // agree: "Get notified about new replies" on any thread (even one I
    // never replied in), "Turn off notifications for replies" on one I
    // follow (even one I started). canFollowThread: where the service keeps
    // that (root: the thread's root, which may have no replies yet).
    virtual bool canFollowThread(ConvRef conv, Ts root) const {
        (void)conv, (void)root;
        return false;
    }
    // At once here (threadFollowed answers the new state), then in the
    // service; a refusal puts it back.
    virtual void setThreadFollowed(ConvRef conv, Ts root, bool follow) {
        (void)conv, (void)root, (void)follow;
    }
    // A user known only by id (a placeholder): looked up;
    // the Store fills the record in when it answers.
    virtual void resolveUser(UserRef u) { (void)u; }

    // A channel a message mentions that the roster doesn't list:
    // its name lands in Store::setChannelName, once.
    virtual void resolveChannel(const std::string &id) { (void)id; }

    // The account's own theme in the service (Capabilities::sidebarTheme):
    // Slack's redesign theme JSON and/or the
    // legacy comma-separated sidebar colours ("" each when absent).
    struct SidebarTheme {
        std::string iaTheme, legacyValues;
    };
    virtual void loadSidebarTheme(prim::Fn<void(SidebarTheme, std::string error)> done) {
        if (done)
            done({}, "not_supported");
    }

    // The service's clock (epoch secs): the sidebar's relevance window ends
    // here. The fake workspace answers the moment its fixture is anchored to.
    virtual int64_t nowSecs() const { return base::nowSecs(); }

    Store &store() { return _store; }

    // Something the user should hear about that no call is waiting for:
    // the shell's error banner. Set by whoever puts the backend on screen.
    prim::Fn<void(const std::string &message)> onError;
    // A message reminder went off: its saved item
    // (Store::findSaved) carries the preview. Set like onError. False when
    // delivery is paused (DND, mute, notifications off): the backend keeps
    // the reminder due and retries it.
    prim::Fn<bool(ConvRef conv, Ts ts)> onReminderDue;
    // commands() answers differently now (a list asked for arrived): an open
    // "/" list follows. Set like onError.
    prim::Fn<void()>                    onCommandsChanged;

protected:
    // The local sections changed (the defaults above): saved by a backend
    // that keeps them.
    virtual void sectionsChanged() {}
    // A starred conversation leaves its section (see moveToSection).
    void         leaveSection(ConvRef conv);

    Store &_store;
};

} // namespace model
