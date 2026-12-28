#include "app/model/backend_slot.h"
#include "app/model/null_backend.h"
#include "app/model/store.h"
#include "app/model/store_slot.h"
#include "support/test.h"

#include <algorithm>
#include <utility>

using namespace model;

namespace {

Message msg(Ts ts, UserRef u, std::string text = "hi", Ts thread = 0) {
    Message m;
    m.ts       = ts;
    m.user     = u;
    m.text     = std::move(text);
    m.threadTs = thread;
    return m;
}

std::vector<Message> page(std::initializer_list<Ts> tss, UserRef u) {
    std::vector<Message> v;
    for (Ts t : tss)
        v.push_back(msg(t, u));
    return v;
}

struct Recorder {
    std::vector<Change> log;
    Store::Observer     fn() {
        return [this](const Change &c) { log.push_back(c); };
    }
};

struct Fixture {
    Store   s;
    UserRef me, mira;
    ConvRef c;
    Fixture() {
        User a;
        a.id   = "U1";
        a.name = "me";
        me     = s.addUser(a);
        s.me   = me;
        User b;
        b.id   = "U2";
        b.name = "mira";
        mira   = s.addUser(b);
        Conversation conv;
        conv.id   = "C1";
        conv.name = "general";
        c         = s.addConversation(std::move(conv));
    }
};

} // namespace

TEST("store: an old thread parent stays out of channel history") {
    Fixture f;
    const Ts root   = parseTs("1792674458.384049");
    const Ts recent = parseTs("1793819000.000001");
    f.s.addPage(f.c, page({recent}, f.mira));
    Recorder r;
    f.s.observe(f.c, r.fn());

    f.s.setThreadRoot(f.c, msg(root, f.mira, "old parent"));
    const Message *parent = f.s.findMessage(f.c, root);
    REQUIRE(parent != nullptr);
    CHECK_STR(parent->text, "old parent");
    CHECK(f.s.indexOf(f.c, root) == SIZE_MAX);
    CHECK(f.s.conversation(f.c).messages.size() == 1);
    REQUIRE(!r.log.empty());
    CHECK(r.log.back().thread == root); // only a thread list changes

    // Ordinary history can eventually page back to this root without a
    // duplicate or a change to the existing channel paging boundary.
    f.s.addPage(f.c, page({root}, f.mira));
    CHECK(f.s.indexOf(f.c, root) != SIZE_MAX);
    CHECK(f.s.findMessage(f.c, root) == &f.s.conversation(f.c).messages.front());
    CHECK(f.s.conversation(f.c).messages.size() == 2);
}

TEST("store: removing a thread-only parent does not erase channel history") {
    Fixture f;
    const Ts root = parseTs("1792674458.384049");
    const Ts recent = parseTs("1793819000.000001");
    f.s.addPage(f.c, page({recent}, f.mira));
    f.s.setThreadRoot(f.c, msg(root, f.mira, "root"));
    REQUIRE(f.s.removeMessage(f.c, root));
    CHECK(f.s.findMessage(f.c, root) == nullptr);
    CHECK(f.s.conversation(f.c).messages.size() == 1);
    CHECK(f.s.conversation(f.c).messages.front().ts == recent);
}

TEST("store: a composer draft is kept per conversation and thread") {
    Fixture        f;
    const uint64_t rev = f.s.localRevision();
    f.s.setDraft(f.c, 0, "half a thought", {"/tmp/a"});
    REQUIRE(f.s.draft(f.c, 0));
    CHECK_STR(f.s.draft(f.c, 0)->html, "half a thought");
    CHECK(f.s.draft(f.c, 0)->files == std::vector<std::string>{"/tmp/a"});
    CHECK(f.s.localRevision() > rev);
    CHECK_FALSE(f.s.draft(f.c, 1)); // another thread, another draft
    const uint64_t same = f.s.localRevision();
    f.s.setDraft(f.c, 0, "half a thought", {"/tmp/a"});
    CHECK(f.s.localRevision() == same); // the same draft again: nothing moved
    f.s.setDraft(f.c, 0, {}, {});
    CHECK_FALSE(f.s.draft(f.c, 0));
}

TEST("store: history trimming preserves the visible anchor and pagination") {
    Fixture f;
    f.s.setVisibleConversation(f.c);
    f.s.setVisibleRange(f.c, 250);
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 1000; });
    std::vector<Message> history;
    for (Ts ts = 1; ts <= 300; ++ts)
        history.push_back(msg(ts, f.mira));
    f.s.addPage(f.c, std::move(history));

    CHECK(f.s.historyBytes() > 0);
    CHECK(f.s.trimOldestHistory() > 0);
    const Conversation &visible = f.s.conversation(f.c);
    CHECK(visible.messages.front().ts == 150);
    CHECK(visible.messages.back().ts == 300);
    CHECK(f.s.findMessage(f.c, 250) != nullptr);
    CHECK(visible.hasMoreBefore);
}

TEST("store: global LRU trims the oldest conversation first") {
    Fixture f;
    Conversation second;
    second.id = "C2";
    second.name = "random";
    const ConvRef c2 = f.s.addConversation(std::move(second));
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 1000; });
    f.s.updateConversation(c2, [](Conversation &c) { c.lastRead = 1000; });

    auto history = [&](Ts first) {
        std::vector<Message> messages;
        for (Ts ts = first; ts < first + 60; ++ts)
            messages.push_back(msg(ts, f.mira));
        return messages;
    };
    f.s.setVisibleConversation(f.c);
    f.s.addPage(f.c, history(1));
    f.s.setVisibleConversation(c2);
    f.s.addPage(c2, history(101));
    f.s.setVisibleConversation(kNoConv);

    CHECK(f.s.oldestReclaimableHistory() != UINT64_MAX);
    CHECK(f.s.trimOldestHistory() > 0);
    CHECK(f.s.conversation(f.c).messages.size() == Store::kHistoryWarmMessages);
    CHECK(f.s.conversation(c2).messages.size() == 60);
}

TEST("store: external links in shared files count toward the history budget") {
    const std::string url = "https://example.com/" + std::string(1024, 'a');
    const auto bytes = [&](bool external) {
        Fixture f;
        Message m = msg(1, f.mira);
        File    file;
        if (external)
            file.external = url;
        m.extras().files.push_back(file);
        m.extras().attachments.emplace_back().files.push_back(std::move(file));
        f.s.addMessage(f.c, std::move(m));
        return f.s.historyBytes();
    };
    CHECK(bytes(true) >= bytes(false) + 2 * 1024);
}

TEST("store: cold conversations keep their warm tail until pressure requires release") {
    Fixture f;
    f.s.setVisibleConversation(f.c);
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 1000; });
    f.s.addPage(f.c, page({1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, f.mira));
    f.s.setVisibleConversation(kNoConv);

    CHECK(f.s.trimOldestHistory() == 0);
    CHECK(f.s.conversation(f.c).messages.size() == 10);
    CHECK(f.s.trimOldestHistory(true) > 0);
    CHECK(f.s.conversation(f.c).messages.empty());
}

TEST("store: unread and unconfirmed history is never evicted") {
    Fixture f;
    f.s.setVisibleConversation(f.c);
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 1000; });
    std::vector<Message> history;
    for (Ts ts = 1; ts <= 300; ++ts) {
        Message m = msg(ts, f.mira);
        if (ts == 25)
            m.delivery = DeliveryState::Uncertain;
        history.push_back(std::move(m));
    }
    f.s.addPage(f.c, std::move(history));
    f.s.setVisibleConversation(kNoConv);
    CHECK(f.s.trimOldestHistory() > 0);
    CHECK(f.s.findMessage(f.c, 25) != nullptr);

    Fixture unread;
    unread.s.setVisibleConversation(unread.c);
    unread.s.addPage(unread.c, page({1, 2, 3}, unread.mira));
    unread.s.setVisibleConversation(kNoConv);
    CHECK(unread.s.trimOldestHistory() == 0);
    CHECK(unread.s.conversation(unread.c).messages.size() == 3);
}

TEST("store: confirmed cold threads are released but pending replies survive") {
    Fixture f;
    f.s.setVisibleConversation(f.c);
    f.s.addPage(f.c, page({100}, f.mira));
    std::vector<Message> replies;
    replies.push_back(msg(101, f.mira, "reply", 100));
    f.s.addPage(f.c, std::move(replies));
    CHECK(f.s.replies(f.c, 100) != nullptr);
    f.s.setVisibleConversation(kNoConv);
    CHECK(f.s.trimOldestHistory() > 0);
    CHECK(f.s.replies(f.c, 100) == nullptr);

    Fixture pending;
    pending.s.setVisibleConversation(pending.c);
    pending.s.addPage(pending.c, page({100}, pending.mira));
    Message unsent = msg(102, pending.me, "pending", 100);
    unsent.delivery = DeliveryState::Uncertain;
    std::vector<Message> pendingReplies;
    pendingReplies.push_back(std::move(unsent));
    pending.s.addPage(pending.c, std::move(pendingReplies));
    pending.s.setVisibleConversation(kNoConv);
    CHECK(pending.s.trimOldestHistory() == 0);
    REQUIRE(pending.s.replies(pending.c, 100) != nullptr);
    CHECK(pending.s.replies(pending.c, 100)->size() == 1);
}

TEST("store: pinned and saved thread messages survive cold-thread trimming") {
    Fixture f;
    f.s.setVisibleConversation(f.c);

    auto addThread = [&](Ts rootTs, Ts replyTs, bool pinned, bool saved) {
        Message root = msg(rootTs, f.mira);
        root.replyCount = 1;
        std::vector<Message> roots;
        roots.push_back(std::move(root));
        f.s.addPage(f.c, std::move(roots));

        Message reply = msg(replyTs, f.mira, "reply", rootTs);
        reply.pinned = pinned;
        reply.saved = saved;
        std::vector<Message> replies;
        replies.push_back(std::move(reply));
        f.s.addPage(f.c, std::move(replies));
    };

    addThread(100, 101, false, false);
    addThread(200, 201, true, false);
    addThread(300, 301, false, true);
    f.s.setVisibleConversation(kNoConv);

    CHECK(f.s.trimOldestHistory() > 0);
    CHECK(f.s.replies(f.c, 100) == nullptr);
    REQUIRE(f.s.replies(f.c, 200) != nullptr);
    REQUIRE(f.s.replies(f.c, 300) != nullptr);
}

TEST("store: a whole sections list stays whole; telling it alone is a change") {
    Store s;
    int   metas = 0;
    s.observe(Store::kAnyConv, [&](const Change &ch) { metas += ch.kind == ChangeKind::Meta; });
    const Store::Section work = {"S1", "Work", "", {}};
    CHECK_FALSE(s.sectionsComplete());
    s.setSections({work}); // made here before the list came
    CHECK_FALSE(s.sectionsComplete());
    CHECK(metas == 1);
    const uint64_t rev = s.sectionsRevision();
    s.setSectionsSnapshot({work}, {}); // the same list, now known whole
    CHECK(s.sectionsComplete());
    CHECK(s.sectionsRevision() > rev);
    CHECK(metas == 2);
    s.setSectionsSnapshot({work}, {}); // nothing new
    CHECK(metas == 2);
    s.setSections({}); // an edit of the whole list keeps it whole
    CHECK(s.sectionsComplete());
    CHECK(s.sections().empty());
    const uint64_t confirmed = s.sectionsConfirmedRevision();
    s.clear();
    CHECK_FALSE(s.sectionsComplete());
    CHECK(s.sectionsConfirmedRevision() == confirmed); // monotonic across clear
}

TEST("store: a local section edit keeps the redacted ids") {
    Store s;
    const Store::Section work = {"S1", "Work", "", {}};
    s.setSectionsSnapshot({work}, {"S_HIDDEN"});
    CHECK(s.sectionRedacted("S_HIDDEN"));
    CHECK(s.sectionsComplete());
    s.setSections({work, {"S2", "Later", "", {}}});
    CHECK(s.sectionRedacted("S_HIDDEN"));
    CHECK(s.sectionsComplete());
    s.setSectionsSnapshot({work}, {});
    CHECK_FALSE(s.sectionRedacted("S_HIDDEN"));
}

TEST("store: ts strings round-trip as micros") {
    CHECK(parseTs("1758445200.123456") == 1758445200123456);
    CHECK(parseTs("1758445200.1") == 1758445200100000);
    CHECK(parseTs("1758445200") == 1758445200000000);
    CHECK(parseTs("x") == 0);
    CHECK(parseTs("1.1234567") == 0);
    CHECK_STR(formatTs(1758445200000007), "1758445200.000007");
}

TEST("store: cloning a message preserves every field") {
    Message original;
    original.ts          = 100;
    original.threadTs    = 90;
    original.latestReply = 110;
    original.user        = 5;
    original.pinnedBy    = 3;
    original.replyCount  = 4;
    original.text        = "hello <@U3>";
    original.edited      = true;
    original.pinned      = true;
    original.saved       = true;
    original.pending     = true;
    original.delivery    = DeliveryState::Uncertain;
    original.sendId      = "client-1";
    original.sendError   = "timed out";
    original.replyUsers  = {5, 3};
    original.reactions.push_back(Reaction{"tada", 2, {5, 3}});
    original.extras().subtype = "bot_message";

    const Message copy = original.clone();
    CHECK(copy.ts == original.ts);
    CHECK(copy.threadTs == original.threadTs);
    CHECK(copy.latestReply == original.latestReply);
    CHECK(copy.user == original.user);
    CHECK(copy.pinnedBy == original.pinnedBy);
    CHECK(copy.replyCount == original.replyCount);
    CHECK_STR(copy.text, original.text);
    CHECK(copy.edited == original.edited);
    CHECK(copy.pinned == original.pinned);
    CHECK(copy.saved == original.saved);
    CHECK(copy.pending == original.pending);
    CHECK(copy.delivery == original.delivery);
    CHECK_STR(copy.sendId, original.sendId);
    CHECK_STR(copy.sendError, original.sendError);
    CHECK(copy.replyUsers == original.replyUsers);
    CHECK(copy.reactions == original.reactions);
    CHECK(copy == original);
}

TEST("store: cloning a message deep-copies its extras") {
    Message original;
    original.ts           = 200;
    MessageExtras &extras = original.extras();
    extras.subtype        = "bot_message";
    extras.botName        = "buildbot";
    extras.files.push_back(File{});
    extras.files.back().name = "build.log";
    extras.attachments.push_back(Attachment{});
    extras.attachments.back().title = "Build";
    extras.attachments.back().fields.push_back(AttachmentField{"status", "failed"});
    extras.buttons.push_back(Button{});
    extras.buttons.back().label = "Open";
    extras.blocks.push_back(Block{});
    extras.blocks.back().text = "details";
    extras.huddle.attendees.push_back(3);
    extras.sendBlocks    = "[]";
    extras.sendBroadcast = true;

    Message copy = original.clone();
    REQUIRE(copy.extra);
    CHECK(copy == original);
    CHECK(copy.extra != original.extra);

    copy.extra->subtype                        = "changed";
    copy.extra->botName                        = "changed";
    copy.extra->files[0].name                  = "changed";
    copy.extra->attachments[0].title           = "changed";
    copy.extra->attachments[0].fields[0].value = "changed";
    copy.extra->buttons[0].label               = "changed";
    copy.extra->blocks[0].text                 = "changed";
    copy.extra->huddle.attendees[0]            = 4;
    copy.extra->sendBlocks                     = "changed";
    copy.extra->sendBroadcast                  = false;

    CHECK_STR(original.extra->subtype, "bot_message");
    CHECK_STR(original.extra->botName, "buildbot");
    CHECK_STR(original.extra->files[0].name, "build.log");
    CHECK_STR(original.extra->attachments[0].title, "Build");
    CHECK_STR(original.extra->attachments[0].fields[0].value, "failed");
    CHECK_STR(original.extra->buttons[0].label, "Open");
    CHECK_STR(original.extra->blocks[0].text, "details");
    CHECK(original.extra->huddle.attendees[0] == 3);
    CHECK_STR(original.extra->sendBlocks, "[]");
    CHECK(original.extra->sendBroadcast);
    CHECK_FALSE(copy == original);
}

TEST("store: cloning a message without extras leaves extras absent") {
    Message original;
    original.ts       = 300;
    original.text     = "plain";
    original.pinnedBy = 3;
    original.saved    = true;

    const Message copy = original.clone();
    CHECK_FALSE(original.extra);
    CHECK_FALSE(copy.extra);
    CHECK(copy.ts == original.ts);
    CHECK_STR(copy.text, original.text);
    CHECK(copy.pinnedBy == original.pinnedBy);
    CHECK(copy.saved);
    CHECK(copy == original);
}

TEST("store: users are interned and merged in place") {
    Store   s;
    UserRef ghost = s.internUser("U9");
    CHECK(s.user(ghost).placeholder);
    CHECK(s.internUser("U9") == ghost);
    User u;
    u.id          = "U9";
    u.name        = "nine";
    u.displayName = "Nine";
    CHECK(s.addUser(u) == ghost); // same ref: messages keep pointing at it
    CHECK_FALSE(s.user(ghost).placeholder);
    CHECK(s.user(ghost).label() == "Nine");
    CHECK(s.findUser("nope") == kNoUser);
    CHECK(s.user(kNoUser).id.empty());
}

TEST("store: re-adding an unchanged conversation (a roster reload) emits nothing") {
    Store s;
    for (const char *id : {"C1", "C2", "D1"}) {
        Conversation c;
        c.id   = id;
        c.name = id;
        s.addConversation(std::move(c));
    }
    {
        std::vector<Message> page(1);
        page[0].ts   = 5;
        page[0].text = "kept";
        s.addPage(0, std::move(page));
    }
    int meta = 0, roster = 0;
    s.observe(Store::kAnyConv, [&](const Change &ch) {
        meta += ch.kind == ChangeKind::Meta;
        roster += ch.kind == ChangeKind::Roster;
    });
    // The reload: the same metadata again, no messages.
    for (ConvRef r = 0; r < 3; ++r) {
        const Conversation &cur = s.conversation(r);
        Conversation        c;
        c.id     = cur.id;
        c.name   = cur.name;
        c.latest = cur.latest;
        s.addConversation(std::move(c));
    }
    CHECK(meta == 0);
    CHECK(roster == 0);
    CHECK(s.conversation(0).messages.size() == 1); // the loaded messages stay
    // A real change is still news, once.
    Conversation c;
    c.id    = "C2";
    c.name  = "C2";
    c.topic = "new topic";
    s.addConversation(std::move(c));
    CHECK(meta == 1);
    CHECK(s.conversation(1).topic == "new topic");
}

TEST("store: user revisions tell profile changes from presence flips") {
    Store s;
    User  a, b;
    a.id             = "UA";
    a.name           = "a";
    b.id             = "UB";
    b.name           = "b";
    const UserRef ra = s.addUser(a);
    const UserRef rb = s.addUser(b);
    s.usersChanged();
    const uint64_t p0 = s.profileRevision(), q0 = s.presenceRevision(), t0 = s.textRevision();
    CHECK(s.userRevision(ra) == p0 && s.userRevision(rb) == p0);
    // A presence flip: the presence revision moves, the profile one doesn't.
    s.user(ra).active = true;
    s.usersChanged();
    CHECK(s.profileRevision() == p0);
    CHECK(s.presenceRevision() != q0);
    // Nothing changed: nothing moves.
    const uint64_t q1 = s.presenceRevision();
    s.usersChanged();
    CHECK(s.profileRevision() == p0 && s.presenceRevision() == q1);
    // A name: only that user's revision moves.
    s.user(rb).displayName = "Bee";
    s.usersChanged();
    CHECK(s.profileRevision() > p0);
    CHECK(s.userRevision(rb) == s.profileRevision());
    CHECK(s.userRevision(ra) == p0);
    // A new user counts as changed.
    const UserRef rc = s.internUser("UC");
    s.usersChanged();
    CHECK(s.userRevision(rc) == s.profileRevision());
    // Emoji and channel names are text, not users.
    s.setCustomEmoji("party", "https://e/p.png");
    s.setChannelName("C9", "nine");
    CHECK(s.textRevision() != t0);
}

TEST("store: messagesRevision moves with every change to a conversation's messages") {
    Fixture        f;
    const uint64_t r0 = f.s.messagesRevision(f.c);
    f.s.addMessage(f.c, msg(100, f.mira, "hello"));
    const uint64_t r1 = f.s.messagesRevision(f.c);
    CHECK(r1 != r0);
    f.s.setReaction(f.c, 100, "wave", f.me, true);
    const uint64_t r2 = f.s.messagesRevision(f.c);
    CHECK(r2 != r1);
    f.s.addMessage(f.c, msg(200, f.mira, "a reply", 100)); // a thread's reply
    const uint64_t r3 = f.s.messagesRevision(f.c);
    CHECK(r3 != r2);
    f.s.removeMessage(f.c, 100);
    const uint64_t r4 = f.s.messagesRevision(f.c);
    CHECK(r4 != r3);
    // Meta alone (unread, topic) isn't a message change.
    f.s.updateConversation(f.c, [](Conversation &x) { x.topic = "t"; });
    CHECK(f.s.messagesRevision(f.c) == r4);
    // After a clear no earlier value comes back for the same ConvRef.
    f.s.clear();
    Conversation again;
    again.id         = "C1";
    const ConvRef c2 = f.s.addConversation(std::move(again));
    f.s.addMessage(c2, msg(100, f.s.internUser("U2"), "hello"));
    const uint64_t r5 = f.s.messagesRevision(c2);
    for (uint64_t old : {r0, r1, r2, r3, r4})
        CHECK(r5 != old);
}

TEST("store: usersTouched re-hashes only the users addUser touched") {
    Store s;
    User  a, b, c;
    a.id = "UA";
    b.id = "UB";
    c.id = "UC";
    s.addUser(a);
    const UserRef rb = s.addUser(b);
    s.addUser(c);
    s.usersChanged();
    const uint64_t p0      = s.profileRevision();
    // b changed in place without saying so; a users page brings a again.
    s.user(rb).displayName = "Bee";
    a.displayName          = "Ay";
    const UserRef ra       = s.addUser(a);
    int           emits    = 0;
    const auto    id       = s.observe(Store::kAnyConv, [&](const Change &ch) {
        emits += ch.kind == ChangeKind::Users;
    });
    s.usersTouched();
    s.unobserve(id);
    CHECK(emits == 1);
    CHECK(s.profileRevision() > p0);
    CHECK(s.userRevision(ra) == s.profileRevision());
    CHECK(s.userRevision(rb) == p0); // not looked at: only touched users are
}

TEST("store: pages prepend, append and insert with the right change kinds") {
    Fixture  f;
    Recorder r;
    f.s.observe(f.c, r.fn());
    f.s.addPage(f.c, page({300, 100, 200}, f.mira)); // any order in, sorted
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Append);
    CHECK(r.log[0].count == 3);
    const auto &msgs = f.s.conversation(f.c).messages;
    CHECK((msgs[0].ts == 100 && msgs[1].ts == 200 && msgs[2].ts == 300));

    r.log.clear();
    std::vector<Message> next = page({50, 10, 250, 200, 400}, f.mira);
    next[3].text              = "edited"; // 200 changed
    f.s.addPage(f.c, std::move(next));
    // 200 existed (Update), 10/50 older (Prepend 2), 250 middle (Insert), 400 newer (Append 1)
    REQUIRE(r.log.size() == 4);
    CHECK((r.log[0].kind == ChangeKind::Update && r.log[0].ts == 200));
    CHECK((r.log[1].kind == ChangeKind::Prepend && r.log[1].count == 2));
    CHECK((r.log[2].kind == ChangeKind::Insert && r.log[2].ts == 250));
    CHECK((r.log[3].kind == ChangeKind::Append && r.log[3].count == 1));
    CHECK(msgs.size() == 7);
    CHECK(f.s.indexOf(f.c, 250) == 4);
    CHECK(f.s.indexOf(f.c, 999) == SIZE_MAX);
    CHECK(f.s.conversation(f.c).latest == 400);
    for (size_t i = 1; i < msgs.size(); ++i)
        CHECK(msgs[i - 1].ts < msgs[i].ts);
}

TEST("store: a refetched page emits Update only for messages that changed") {
    Fixture f;
    auto    full = [&] {
        std::vector<Message> v = page({100, 200, 300}, f.mira);
        v[1].reactions.push_back(Reaction{"tada", 1, {f.me}});
        v[2].extras().files.push_back(File{});
        v[2].extras().files.back().id = "F1";
        return v;
    };
    f.s.addPage(f.c, full());
    Recorder r;
    f.s.observe(f.c, r.fn());
    // The 5 s poll's head page, unchanged: nothing at all.
    f.s.addPage(f.c, full());
    CHECK(r.log.empty());
    // No extras and empty extras are the same message.
    std::vector<Message> same = page({100}, f.mira);
    same[0].extras();
    f.s.addPage(f.c, std::move(same));
    CHECK(r.log.empty());
    // A reaction and a file name moved: exactly those two.
    std::vector<Message> moved      = full();
    moved[1].reactions[0].count     = 2;
    moved[2].extras().files[0].name = "a.png";
    f.s.addPage(f.c, std::move(moved));
    REQUIRE(r.log.size() == 2);
    CHECK((r.log[0].kind == ChangeKind::Update && r.log[0].ts == 200));
    CHECK((r.log[1].kind == ChangeKind::Update && r.log[1].ts == 300));
    CHECK(f.s.findMessage(f.c, 300)->files()[0].name == "a.png");
    // A reminder still fires its own Update (and moves the local revision the
    // workspace cache saves meta.json on).
    r.log.clear();
    const uint64_t local = f.s.localRevision();
    f.s.setReminderAt(f.c, 200, 1234);
    REQUIRE(r.log.size() == 1);
    CHECK((r.log[0].kind == ChangeKind::Update && r.log[0].ts == 200));
    CHECK(f.s.localRevision() != local);
    CHECK(f.s.reminderAt(f.c, 200) == 1234);
}

TEST("store: addConversations merges a whole roster with one Roster emit") {
    Store s;
    int   roster = 0, meta = 0;
    s.observe(Store::kAnyConv, [&](const Change &ch) {
        roster += ch.kind == ChangeKind::Roster;
        meta += ch.kind == ChangeKind::Meta;
    });
    std::vector<Conversation> all;
    for (const char *id : {"C1", "C2", "C3", "D1"}) {
        Conversation c;
        c.id   = id;
        c.name = id;
        all.push_back(std::move(c));
    }
    s.addConversations(std::move(all));
    CHECK(roster == 1);
    CHECK(meta == 0);
    CHECK(s.conversationCount() == 4);
    CHECK(s.findConversation("D1") == 3);
    // A reload with one renamed and one new: one Roster, one Meta.
    std::vector<Conversation> again;
    for (const char *id : {"C1", "C2", "C3", "D1", "C4"}) {
        Conversation c;
        c.id   = id;
        c.name = std::string(id) == "C2" ? "renamed" : id;
        again.push_back(std::move(c));
    }
    s.addConversations(std::move(again));
    CHECK(roster == 2);
    CHECK(meta == 1);
    CHECK(s.conversation(s.findConversation("C2")).name == "renamed");
    // Nothing new, nothing changed: silence.
    std::vector<Conversation> none;
    Conversation              c;
    c.id   = "C1";
    c.name = "C1";
    none.push_back(std::move(c));
    s.addConversations(std::move(none));
    CHECK(roster == 2 && meta == 1);
}

TEST("store: usersChanged(u) re-hashes only that user") {
    Store s;
    User  a, b;
    a.id             = "UA";
    b.id             = "UB";
    const UserRef ra = s.addUser(a);
    const UserRef rb = s.addUser(b);
    s.usersChanged();
    const uint64_t p0     = s.profileRevision();
    // Changed in place and named: that user's revision moves.
    s.user(ra).statusText = "lunch";
    s.usersChanged(ra);
    CHECK(s.profileRevision() > p0);
    CHECK(s.userRevision(ra) == s.profileRevision());
    CHECK(s.userRevision(rb) == p0);
    // Only the named user is looked at: another's in-place change waits for
    // a full usersChanged().
    const uint64_t p1     = s.profileRevision();
    s.user(rb).statusText = "away";
    s.usersChanged(ra);
    CHECK(s.profileRevision() == p1);
    s.usersChanged();
    CHECK(s.userRevision(rb) == s.profileRevision());
    // addUser counts as touched (the merge of a fetched profile).
    User b2       = s.user(rb);
    b2.title      = "CTO";
    const auto p2 = s.profileRevision();
    s.usersChanged(s.addUser(b2));
    CHECK(s.profileRevision() > p2);
    CHECK(s.userRevision(rb) == s.profileRevision());
    CHECK(s.userRevision(ra) == p1);
}

TEST("store: textChangesSince lists changed channels, emoji and groups") {
    Store                          s;
    const uint64_t                 t0 = s.textRevision();
    std::vector<Store::TextChange> out;
    CHECK(s.textChangesSince(t0, &out));
    CHECK(out.empty());
    s.setChannelName("C9", "nine");
    s.setCustomEmoji("party", "https://e/p.png");
    REQUIRE(s.textChangesSince(t0, &out));
    REQUIRE(out.size() == 2);
    CHECK((out[0].kind == Store::TextChange::Kind::Channel && out[0].id == "C9"));
    CHECK((out[1].kind == Store::TextChange::Kind::Emoji && out[1].id == "party"));
    // Since the channel only: the emoji.
    const uint64_t t1 = s.textRevision();
    s.replaceCustomEmoji({{"party", "https://e/p2.png"}, {"yay", "alias:party"}});
    out.clear();
    REQUIRE(s.textChangesSince(t1, &out));
    REQUIRE(out.size() == 2); // party changed, yay new (any order)
    // Groups: added, then one edited.
    const uint64_t t2 = s.textRevision();
    s.setUsergroups({{"S1", "devs", "Devs", {"UA"}}, {"S2", "ops", "Ops", {}}});
    s.setUsergroups({{"S1", "devs", "Devs", {"UA"}}, {"S2", "ops", "Ops!", {}}});
    out.clear();
    REQUIRE(s.textChangesSince(t2, &out));
    REQUIRE(out.size() == 3);
    CHECK(out[2].id == "S2");
    // clear() has no ids: unlisted.
    const uint64_t t3 = s.textRevision();
    s.clear();
    out.clear();
    CHECK_FALSE(s.textChangesSince(t3, &out));
    CHECK(s.textChangesSince(s.textRevision(), &out));
}

TEST("store: saved items stay in their order as they change") {
    Store s;
    s.setSavedItem(0, 10, true, 0, 100);   // bookmark, older
    s.setSavedItem(0, 20, true, 0, 200);   // bookmark, newer
    s.setSavedItem(0, 30, true, 5000, 50); // reminder
    s.setSavedItem(0, 40, true, 4000, 60); // sooner reminder
    const std::vector<Store::SavedItem> &v = s.savedList();
    REQUIRE(v.size() == 4);
    CHECK((v[0].ts == 40 && v[1].ts == 30 && v[2].ts == 20 && v[3].ts == 10));
    s.setSavedItem(0, 10, true, 1000); // becomes the soonest reminder
    CHECK(s.savedList()[0].ts == 10);
    CHECK(s.savedList()[3].ts == 20);
}

TEST("store: history append is not a live message arrival") {
    Fixture  f;
    Recorder r;
    f.s.observe(f.c, r.fn());

    f.s.addPage(f.c, page({100}, f.mira));
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Append);
    CHECK_FALSE(r.log[0].isArrival());

    r.log.clear();
    f.s.addMessage(f.c, msg(300, f.mira, "new"));
    REQUIRE(r.log.size() >= 1);
    CHECK(r.log[0].kind == ChangeKind::Append);
    CHECK(r.log[0].isArrival());

    r.log.clear();
    f.s.addMessage(f.c, msg(200, f.mira, "late"));
    REQUIRE(r.log.size() >= 1);
    CHECK(r.log[0].kind == ChangeKind::Insert);
    CHECK(r.log[0].isArrival());

    r.log.clear();
    f.s.addPage(f.c, page({400}, f.mira));
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Append);
    CHECK_FALSE(r.log[0].isArrival());
    r.log.clear();
    f.s.addPage(f.c, page({350}, f.mira));
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Insert);
    CHECK_FALSE(r.log[0].isArrival());

    r.log.clear();
    f.s.addPage(f.c, page({50}, f.mira));
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Prepend);
    CHECK_FALSE(r.log[0].isArrival());

    r.log.clear();
    f.s.announceReply(f.c, msg(500, f.mira, "reply", 100));
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Arrived);
    CHECK(r.log[0].isArrival());
}

TEST("store: live messages count unread and mentions, markRead recounts") {
    Fixture  f;
    Recorder r;
    f.s.observe(f.c, r.fn());
    f.s.addMessage(f.c, msg(100, f.mira, "hello"));
    f.s.addMessage(f.c, msg(200, f.mira, "hey <@U1> look"));
    f.s.addMessage(f.c, msg(300, f.me, "mine"));
    f.s.addMessage(f.c, msg(400, f.mira, "<!here> standup"));
    const auto &c = f.s.conversation(f.c);
    CHECK(c.unread == 3);
    CHECK(c.mentions == 2);
    CHECK(r.log[0].kind == ChangeKind::Append);
    CHECK(r.log[1].kind == ChangeKind::Meta);
    f.s.markRead(f.c, 200);
    CHECK(c.unread == 1);
    CHECK(c.mentions == 1);
    f.s.markRead(f.c, 400);
    CHECK(c.unread == 0);
    CHECK(c.mentions == 0);
    // Out-of-order live message: Insert, not Append.
    r.log.clear();
    f.s.addMessage(f.c, msg(250, f.mira));
    CHECK((r.log[0].kind == ChangeKind::Insert && r.log[0].ts == 250));
}

TEST("store: mentionsMe matches Slack's rule") {
    Fixture f;
    CHECK(f.s.mentionsMe("<@U1>"));
    CHECK(f.s.mentionsMe("hi <@U1|me>"));
    CHECK_FALSE(f.s.mentionsMe("<@U12>")); // a longer id is someone else
    CHECK(f.s.mentionsMe("<!channel>"));
    CHECK(f.s.mentionsMe("<!everyone>"));
    CHECK_FALSE(f.s.mentionsMe("<!subteam^S1|@eng>"));
    f.s.myGroups.push_back("S1");
    CHECK(f.s.mentionsMe("<!subteam^S1|@eng>"));
    CHECK(f.s.mentionsMe("<!subteam^S1>"));
    CHECK_FALSE(f.s.mentionsMe("plain"));
}

TEST("store: mention keywords are whole words, in any case or as written") {
    Fixture f;
    CHECK_FALSE(f.s.mentionsMe("lead them back to bed"));
    // Mattermost's: my username (any case), my first name (as written).
    f.s.setMentionKeywords({"bed", " ", "Bed"}, {"Andrew"});
    CHECK(f.s.mentionsMe("lead them back to bed"));
    CHECK(f.s.mentionsMe("BED time"));
    CHECK(f.s.mentionsMe("bed."));
    CHECK(f.s.mentionsMe("(bed)"));
    CHECK_FALSE(f.s.mentionsMe("bedroom")); // inside a longer word
    CHECK_FALSE(f.s.mentionsMe("abed"));
    CHECK_FALSE(f.s.mentionsMe("bed_time")); // '_' joins a word
    CHECK_FALSE(f.s.mentionsMe(
        "b\xC3\xA9"
        "d bed\xC3\xA9"
    )); // nor a non-ASCII letter
    CHECK(f.s.mentionsMe("hi Andrew"));
    CHECK_FALSE(f.s.mentionsMe("hi andrew")); // first name: as written
    // Not inside links or code, as the services leave them out.
    CHECK_FALSE(f.s.mentionsMe("https://bed.wtf/g/2mam.gif"));
    CHECK_FALSE(f.s.mentionsMe("see www.bed.example and http://x.y/bed"));
    CHECK_FALSE(f.s.mentionsMe("<https://bed.wtf/x|the bed link>"));
    CHECK_FALSE(f.s.mentionsMe("run `bed` or ```\nbed\n```"));
    CHECK(f.s.mentionsMe("https://bed.wtf/x for bed")); // the word after the URL
    CHECK(f.s.mentionsMe("`code` then bed"));
    CHECK(f.s.mentionsMe("it`s bed time")); // an unclosed backtick isn't code
    // Where they stand: the longest at each place, in order.
    f.s.setMentionKeywords({"bed", "bed time"}, {});
    std::vector<std::pair<size_t, size_t>> spans;
    f.s.mentionKeywordSpans("bed time and bed", spans);
    REQUIRE(spans.size() == 2);
    CHECK((spans[0] == std::pair<size_t, size_t>{0, 8}));
    CHECK((spans[1] == std::pair<size_t, size_t>{13, 16}));
    // None: back to Slack's rule alone.
    f.s.setMentionKeywords({}, {});
    CHECK_FALSE(f.s.hasMentionKeywords());
    CHECK_FALSE(f.s.mentionsMe("bed"));
}

TEST("store: mention keywords clear with the workspace") {
    Fixture f;
    f.s.setMentionKeywords({"bed"}, {"Andrew"});
    CHECK(f.s.hasMentionKeywords());
    CHECK(f.s.mentionsMe("bed"));
    f.s.clear();
    CHECK_FALSE(f.s.hasMentionKeywords());
    CHECK_FALSE(f.s.mentionsMe("bed"));
    CHECK_FALSE(f.s.mentionsMe("Andrew"));
}

TEST("store: thread replies update their root") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    Recorder r;
    f.s.observe(f.c, r.fn());
    f.s.addMessage(f.c, msg(150, f.me, "reply", 100));
    const Message *root = f.s.findMessage(f.c, 100);
    REQUIRE(root);
    CHECK(root->replyCount == 1);
    CHECK(root->latestReply == 150);
    CHECK(root->replyUsers.size() == 1);
    REQUIRE(r.log.size() == 2);
    CHECK((r.log[0].kind == ChangeKind::Append && r.log[0].thread == 100 && r.log[0].count == 1));
    CHECK((r.log[1].kind == ChangeKind::Update && r.log[1].thread == 0 && r.log[1].ts == 100));
    // Replies are not unread top-level messages.
    CHECK(f.s.conversation(f.c).unread == 0);
    REQUIRE(f.s.replies(f.c, 100));
    CHECK(f.s.replies(f.c, 100)->size() == 1);
    CHECK(f.s.findMessage(f.c, 150)->isReply());
    CHECK(f.s.indexOf(f.c, 150, 100) == 0);

    r.log.clear();
    CHECK(f.s.removeMessage(f.c, 150));
    CHECK(f.s.findMessage(f.c, 100)->replyCount == 0);
    CHECK((r.log[0].kind == ChangeKind::Remove && r.log[0].thread == 100 && r.log[0].ts == 150));
    CHECK((r.log[1].kind == ChangeKind::Update && r.log[1].ts == 100));
}

TEST("store: a hidden thread stays hidden until a newer reply, mine too") {
    Fixture f;
    f.s.addPage(f.c, page({100, 200}, f.mira));
    f.s.addMessage(f.c, msg(150, f.mira, "reply", 100));
    Recorder r;
    f.s.observe(f.c, r.fn());
    const uint64_t rev = f.s.localRevision();
    f.s.setThreadHidden(f.c, 100, true);
    CHECK(f.s.threadHidden(f.c, 100));
    CHECK_FALSE(f.s.threadHidden(f.c, 200));
    CHECK(f.s.localRevision() > rev);
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Meta);
    CHECK((f.s.hiddenThreads(f.c) == std::vector<Ts>{100}));
    f.s.setThreadHidden(f.c, 100, true); // already: nothing
    CHECK(r.log.size() == 1);
    // A reaction or an edit doesn't bring it back; a reply of mine does.
    f.s.updateMessage(f.c, 100, [](Message &m) { m.edited = true; });
    CHECK(f.s.threadHidden(f.c, 100));
    f.s.addMessage(f.c, msg(300, f.me, "back to it", 100));
    CHECK_FALSE(f.s.threadHidden(f.c, 100));
    CHECK(f.s.hiddenThreads(f.c).empty());
    // Hidden again: up to the newest reply now.
    f.s.setThreadHidden(f.c, 100, true);
    CHECK(f.s.threadHidden(f.c, 100));
    REQUIRE(f.s.hiddenThreadMarks().size() == 1);
    CHECK(f.s.hiddenThreadMarks()[0].value == 300);
    f.s.setThreadHidden(f.c, 100, false);
    CHECK_FALSE(f.s.threadHidden(f.c, 100));
    CHECK(f.s.hiddenThreadMarks().empty());
    // A root that isn't loaded stays hidden (the cache's marks at a start).
    f.s.setThreadHidden(f.c, 900, true, 950);
    CHECK(f.s.threadHidden(f.c, 900));
    CHECK(f.s.hiddenThreadMarks()[0].value == 950);
    // At most kMaxHiddenThreads: the oldest goes.
    for (Ts t = 1; t <= Ts(Store::kMaxHiddenThreads); ++t)
        f.s.setThreadHidden(f.c, 10000 + t, true, 0);
    CHECK(f.s.hiddenThreadMarks().size() == Store::kMaxHiddenThreads);
    CHECK_FALSE(f.s.threadHidden(f.c, 900));
    f.s.clear();
    CHECK(f.s.hiddenThreadMarks().empty());
}

TEST("store: a saved message kept beside the history has its saved mark") {
    Fixture f;
    f.s.addPage(f.c, page({500, 600}, f.mira));
    f.s.setSaved(f.c, 100, true, 0, 5); // before the message is loaded
    f.s.setThreadRoot(f.c, msg(100, f.mira, "old"));
    f.s.setThreadRoot(f.c, msg(200, f.mira, "not saved"));
    CHECK(f.s.findMessage(f.c, 100)->saved);
    CHECK_FALSE(f.s.findMessage(f.c, 200)->saved);
}

TEST("store: a broadcast reply is a channel row of its original thread") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 100; });
    Message broadcast          = msg(200, f.mira, "broadcast", 100);
    broadcast.extras().subtype = "thread_broadcast";
    Recorder r;
    f.s.observe(f.c, r.fn());

    f.s.addMessage(f.c, std::move(broadcast));
    const Message *m = f.s.findMessage(f.c, 200);
    REQUIRE(m != nullptr);
    CHECK(m->isReply() && m->isBroadcast());
    CHECK(m->threadTs == 100);
    CHECK(f.s.conversation(f.c).messages.size() == 2);
    CHECK(f.s.indexOf(f.c, 200) == 1);             // its own channel row
    CHECK(f.s.indexOf(f.c, 200, 100) == SIZE_MAX); // not stored as a thread
    CHECK(f.s.replies(f.c, 100) == nullptr);       // and no thread was invented
    const Message *root = f.s.findMessage(f.c, 100);
    REQUIRE(root != nullptr);
    CHECK(root->replyCount == 1 && root->latestReply == 200);
    CHECK(f.s.conversation(f.c).unread == 1);
    const auto timeline = f.s.threadTimeline(f.c, 100);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline[0]->ts == 200);

    // A realtime update reaches both the channel row and the thread view.
    r.log.clear();
    CHECK(f.s.updateMessage(f.c, 200, [](Message &x) { x.text = "edited broadcast"; }));
    CHECK_STR(f.s.findMessage(f.c, 200)->text, "edited broadcast");
    CHECK(std::any_of(r.log.begin(), r.log.end(), [](const Change &c) {
        return c.kind == ChangeKind::Update && c.thread == 0 && c.ts == 200;
    }));
    CHECK(std::any_of(r.log.begin(), r.log.end(), [](const Change &c) {
        return c.kind == ChangeKind::Update && c.thread == 100 && c.ts == 200;
    }));

    // Deleting it leaves the root in place and drops the reply count.
    CHECK(f.s.removeMessage(f.c, 200));
    CHECK(f.s.conversation(f.c).messages.size() == 1);
    CHECK(f.s.findMessage(f.c, 100)->replyCount == 0);
    CHECK(f.s.threadTimeline(f.c, 100).empty());
    CHECK(f.s.conversation(f.c).unread == 0);
}

TEST("store: a loaded thread reply becomes a broadcast without duplication") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 100; });
    std::vector<Message> thread;
    thread.push_back(msg(200, f.mira, "reply", 100));
    f.s.addPage(f.c, std::move(thread));
    f.s.updateMessage(f.c, 100, [](Message &root) {
        root.replyCount  = 1;
        root.latestReply = 200;
    });
    REQUIRE(f.s.replies(f.c, 100) && f.s.replies(f.c, 100)->size() == 1);
    CHECK(f.s.indexOf(f.c, 200) == SIZE_MAX);

    Message broadcast          = msg(200, f.mira, "broadcast reply", 100);
    broadcast.extras().subtype = "thread_broadcast";
    f.s.addMessage(f.c, std::move(broadcast));
    CHECK(f.s.indexOf(f.c, 200) != SIZE_MAX);
    CHECK(f.s.replies(f.c, 100)->empty()); // moved out of the thread collection
    const auto timeline = f.s.threadTimeline(f.c, 100);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline[0]->isBroadcast());
    const Message *root = f.s.findMessage(f.c, 100);
    REQUIRE(root != nullptr);
    CHECK(root->replyCount == 1); // the same logical reply, not a second one
    CHECK(root->latestReply == 200);
    CHECK(f.s.conversation(f.c).unread == 1);

    // A repeated event updates that one row, and changes nothing else.
    Message again          = msg(200, f.mira, "edited broadcast", 100);
    again.extras().subtype = "thread_broadcast";
    f.s.addMessage(f.c, std::move(again));
    CHECK(f.s.conversation(f.c).messages.size() == 2);
    CHECK(f.s.replies(f.c, 100)->empty());
    CHECK(f.s.threadTimeline(f.c, 100).size() == 1);
    CHECK(f.s.findMessage(f.c, 100)->replyCount == 1);
    CHECK(f.s.conversation(f.c).unread == 1);
    CHECK_STR(f.s.findMessage(f.c, 200)->text, "edited broadcast");

    CHECK(f.s.removeMessage(f.c, 200));
    CHECK(f.s.conversation(f.c).messages.size() == 1);
    CHECK(f.s.findMessage(f.c, 100)->replyCount == 0);
    CHECK(f.s.threadTimeline(f.c, 100).empty());
    CHECK(f.s.conversation(f.c).unread == 0);
}

TEST("store: a broadcast from history replaces a thread copy and stays canonical") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    std::vector<Message> thread;
    thread.push_back(msg(300, f.mira, "thread v1", 100));
    f.s.addPage(f.c, std::move(thread));
    f.s.updateMessage(f.c, 100, [](Message &r) {
        r.replyCount  = 1;
        r.latestReply = 300;
    });
    REQUIRE(f.s.indexOf(f.c, 300) == SIZE_MAX);
    REQUIRE(f.s.replies(f.c, 100) && f.s.replies(f.c, 100)->size() == 1);

    // Channel history later carries the same reply as a broadcast.
    Message fromHistory          = msg(300, f.mira, "broadcast v2", 100);
    fromHistory.extras().subtype = "thread_broadcast";
    std::vector<Message> historyPage;
    historyPage.push_back(std::move(fromHistory));
    f.s.addPage(f.c, std::move(historyPage));
    CHECK(f.s.indexOf(f.c, 300) != SIZE_MAX);
    CHECK(f.s.replies(f.c, 100)->empty());
    REQUIRE(f.s.threadTimeline(f.c, 100).size() == 1);
    CHECK_STR(f.s.findMessage(f.c, 300)->text, "broadcast v2");

    // Thread loading comes later with the same reply, at a newer revision.
    Message fromThread          = msg(300, f.mira, "broadcast v3", 100);
    fromThread.extras().subtype = "thread_broadcast";
    std::vector<Message> repliesPage;
    repliesPage.push_back(std::move(fromThread));
    f.s.addPage(f.c, std::move(repliesPage));
    CHECK(f.s.replies(f.c, 100)->empty());
    CHECK(f.s.conversation(f.c).messages.size() == 2);
    CHECK_STR(f.s.findMessage(f.c, 300)->text, "broadcast v3");
    const auto timeline = f.s.threadTimeline(f.c, 100);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline[0]->ts == 300);
    CHECK_STR(timeline[0]->text, "broadcast v3");
    CHECK(f.s.findMessage(f.c, 100)->replyCount == 1);
}

TEST("store: a partial broadcast reference keeps the thread reply's content") {
    Fixture f;
    const Ts root = 100, replyTs = 200;
    f.s.addPage(f.c, page({root}, f.mira));
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 100; });

    Message reply = msg(replyTs, f.mira, "thread v1", root);
    File    file;
    file.id   = "F1";
    file.name = "report.pdf";
    reply.extras().files.push_back(file);
    Attachment card;
    card.title = "deployment";
    reply.extras().attachments.push_back(card);
    Button button;
    button.id    = "approve";
    button.label = "Approve";
    reply.extras().buttons.push_back(button);
    reply.reactions.push_back(Reaction{"tada", 1, {f.me}});
    std::vector<Message> thread;
    thread.push_back(std::move(reply));
    f.s.addPage(f.c, std::move(thread));
    f.s.updateMessage(f.c, root, [](Message &r) {
        r.replyCount  = 1;
        r.latestReply = 200;
    });

    // History's thread_broadcast is a reference: it cannot carry the files,
    // attachments, buttons or reactions the complete thread reply has.
    Message reference          = msg(replyTs, f.mira, "thread v2", root);
    reference.extras().subtype = "thread_broadcast";
    reference.extras().threadParentText = "parent";
    std::vector<Message> history;
    history.push_back(std::move(reference));
    f.s.addPage(f.c, std::move(history));

    const Message *m = f.s.findMessage(f.c, replyTs);
    REQUIRE(m != nullptr);
    CHECK(m->isBroadcast());
    CHECK_STR(m->text, "thread v2"); // what the reference does carry is newer
    REQUIRE(m->files().size() == 1);
    CHECK_STR(m->files()[0].name, "report.pdf");
    REQUIRE(m->attachments().size() == 1);
    CHECK_STR(m->attachments()[0].title, "deployment");
    REQUIRE(m->extra->buttons.size() == 1);
    CHECK_STR(m->extra->buttons[0].id, "approve");
    REQUIRE(m->reactions.size() == 1);
    CHECK_STR(m->reactions[0].name, "tada");
    CHECK(f.s.replies(f.c, root)->empty());
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);

    // A later partial history refresh keeps them too.
    Message again          = msg(replyTs, f.mira, "thread v3", root);
    again.extras().subtype = "thread_broadcast";
    std::vector<Message> next;
    next.push_back(std::move(again));
    f.s.addPage(f.c, std::move(next));
    CHECK(f.s.findMessage(f.c, replyTs)->files().size() == 1);
    CHECK(f.s.findMessage(f.c, replyTs)->attachments().size() == 1);
    CHECK(f.s.findMessage(f.c, replyTs)->reactions.size() == 1);

    // The complete thread page is authoritative: content removed there goes.
    Message complete = msg(replyTs, f.mira, "thread v4", root);
    std::vector<Message> completeThread;
    completeThread.push_back(std::move(complete));
    f.s.addPage(f.c, std::move(completeThread), Store::PageSource::ThreadReplies);
    m = f.s.findMessage(f.c, replyTs);
    REQUIRE(m != nullptr);
    CHECK(!m->isBroadcast());
    CHECK(m->files().empty() && m->attachments().empty() && m->reactions.empty());
    CHECK(f.s.indexOf(f.c, replyTs) == SIZE_MAX);
    REQUIRE(f.s.replies(f.c, root));
    CHECK(f.s.replies(f.c, root)->size() == 1);
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);
    CHECK(f.s.conversation(f.c).unread == 0);
}

TEST("store: a thread page unbroadcasts without deleting the reply") {
    Fixture f;
    const Ts root = 100, replyTs = 200;
    f.s.addPage(f.c, page({root}, f.mira));
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 100; });
    std::vector<Message> thread;
    thread.push_back(msg(replyTs, f.mira, "reply", root));
    f.s.addPage(f.c, std::move(thread));
    f.s.updateMessage(f.c, root, [](Message &r) {
        r.replyCount  = 1;
        r.latestReply = 200;
    });

    Message broadcast          = msg(replyTs, f.mira, "reply", root);
    broadcast.extras().subtype = "thread_broadcast";
    f.s.addMessage(f.c, std::move(broadcast));
    REQUIRE(f.s.findMessage(f.c, replyTs)->isBroadcast());
    CHECK(f.s.conversation(f.c).unread == 1);
    CHECK(f.s.replies(f.c, root)->empty());

    // "Remove reply from channel": the complete thread answer has the same
    // reply without the broadcast subtype.
    std::vector<Message> unbroadcast;
    unbroadcast.push_back(msg(replyTs, f.mira, "reply v2", root));
    f.s.addPage(f.c, std::move(unbroadcast), Store::PageSource::ThreadReplies);
    const Message *m = f.s.findMessage(f.c, replyTs);
    REQUIRE(m != nullptr);
    CHECK(!m->isBroadcast());
    CHECK(m->threadTs == root);
    CHECK_STR(m->text, "reply v2");
    CHECK(f.s.indexOf(f.c, replyTs) == SIZE_MAX);
    REQUIRE(f.s.replies(f.c, root));
    CHECK(f.s.replies(f.c, root)->size() == 1);
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);
    CHECK(f.s.findMessage(f.c, root)->latestReply == replyTs);
    CHECK(f.s.conversation(f.c).unread == 0);

    // Broadcasting it again moves the same logical reply back to the channel.
    Message rebroadcast          = msg(replyTs, f.mira, "reply v3", root);
    rebroadcast.extras().subtype = "thread_broadcast";
    std::vector<Message> broadcastPage;
    broadcastPage.push_back(std::move(rebroadcast));
    f.s.addPage(f.c, std::move(broadcastPage), Store::PageSource::ThreadReplies);
    m = f.s.findMessage(f.c, replyTs);
    REQUIRE(m != nullptr);
    CHECK(m->isBroadcast());
    CHECK(f.s.indexOf(f.c, replyTs) != SIZE_MAX);
    CHECK(f.s.replies(f.c, root)->empty());
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);
    CHECK(f.s.threadTimeline(f.c, root).size() == 1);

    // Deleting the underlying reply removes the channel row with it.
    CHECK(f.s.removeMessage(f.c, replyTs));
    CHECK(f.s.findMessage(f.c, replyTs) == nullptr);
    CHECK(f.s.conversation(f.c).messages.size() == 1);
    CHECK(f.s.findMessage(f.c, root)->replyCount == 0);
    CHECK(f.s.findMessage(f.c, root)->latestReply == 0);
    CHECK(f.s.threadTimeline(f.c, root).empty());
}

TEST("store: updateMessage moves a revoked broadcast back into its thread") {
    Fixture f;
    const Ts root = 100, replyTs = 200;
    f.s.addPage(f.c, page({root}, f.mira));
    f.s.updateConversation(f.c, [](Conversation &c) { c.lastRead = 100; });
    Message broadcast          = msg(replyTs, f.mira, "broadcast", root);
    broadcast.extras().subtype = "thread_broadcast";
    f.s.addMessage(f.c, std::move(broadcast));
    REQUIRE(f.s.findMessage(f.c, replyTs)->isBroadcast());
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);
    Recorder r;
    f.s.observe(f.c, r.fn());

    // An authoritative update without the subtype revokes the channel copy.
    CHECK(f.s.updateMessage(f.c, replyTs, [](Message &m) {
        m.extras().subtype.clear();
        m.threadTs = 100;
    }));
    const Message *m = f.s.findMessage(f.c, replyTs);
    REQUIRE(m != nullptr);
    CHECK(!m->isBroadcast());
    CHECK(f.s.indexOf(f.c, replyTs) == SIZE_MAX);
    REQUIRE(f.s.replies(f.c, root));
    CHECK(f.s.replies(f.c, root)->size() == 1);
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);
    CHECK(f.s.conversation(f.c).unread == 0);
    CHECK(std::any_of(r.log.begin(), r.log.end(), [](const Change &c) {
        return c.kind == ChangeKind::Remove && c.thread == 0 && c.ts == 200;
    }));

    // The reverse transition moves it back, makes the channel row news and
    // tells the channel list to insert it.
    r.log.clear();
    CHECK(f.s.updateMessage(f.c, replyTs, [](Message &m) {
        m.extras().subtype = "thread_broadcast";
        m.threadTs         = 100;
    }));
    m = f.s.findMessage(f.c, replyTs);
    REQUIRE(m != nullptr);
    CHECK(m->isBroadcast());
    CHECK(f.s.indexOf(f.c, replyTs) != SIZE_MAX);
    CHECK(f.s.replies(f.c, root)->empty());
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);
    CHECK(f.s.conversation(f.c).unread == 1);
    CHECK(std::any_of(r.log.begin(), r.log.end(), [](const Change &c) {
        return (c.kind == ChangeKind::Append || c.kind == ChangeKind::Insert) && c.thread == 0 &&
               (c.ts == 200 || c.count == 1);
    }));
}

TEST("store: a live broadcast reference keeps the reply's rich content") {
    Fixture f;
    const Ts root = 100, replyTs = 200;
    f.s.addPage(f.c, page({root}, f.mira));
    std::vector<Message> thread;
    Message              reply = msg(replyTs, f.mira, "thread", root);
    reply.extras().files.push_back(File{});
    reply.extras().files.back().id = "F1";
    thread.push_back(std::move(reply));
    f.s.addPage(f.c, std::move(thread));
    f.s.updateMessage(f.c, root, [](Message &r) {
        r.replyCount  = 1;
        r.latestReply = 200;
    });

    Message event          = msg(replyTs, f.mira, "thread edited", root);
    event.extras().subtype = "thread_broadcast";
    f.s.addMessage(f.c, std::move(event));
    const Message *m = f.s.findMessage(f.c, replyTs);
    REQUIRE(m != nullptr);
    CHECK(m->isBroadcast());
    CHECK_STR(m->text, "thread edited");
    REQUIRE(m->files().size() == 1);
    CHECK_STR(m->files()[0].id, "F1");
    CHECK(f.s.replies(f.c, root)->empty());
    CHECK(f.s.findMessage(f.c, root)->replyCount == 1);
}

TEST("store: reactions, updates and removal notify with the ts") {
    Fixture f;
    f.s.addPage(f.c, page({100, 200}, f.mira));
    Recorder r;
    f.s.observe(f.c, r.fn());
    CHECK(f.s.setReaction(f.c, 100, "tada", f.me, true));
    CHECK(f.s.setReaction(f.c, 100, "tada", f.mira, true));
    CHECK(f.s.setReaction(f.c, 100, "tada", f.me, true)); // twice: no double count
    const Message *m = f.s.findMessage(f.c, 100);
    REQUIRE(m->reactions.size() == 1);
    CHECK(m->reactions[0].count == 2);
    CHECK(f.s.reactedByMe(m->reactions[0]));
    CHECK(f.s.setReaction(f.c, 100, "tada", f.me, false));
    CHECK_FALSE(f.s.reactedByMe(m->reactions[0]));
    CHECK(f.s.setReaction(f.c, 100, "tada", f.mira, false));
    CHECK(m->reactions.empty());
    for (const auto &ch : r.log)
        CHECK((ch.kind == ChangeKind::Update && ch.ts == 100));
    CHECK_FALSE(f.s.setReaction(f.c, 999, "x", f.me, true));

    r.log.clear();
    CHECK(f.s.removeMessage(f.c, 100));
    CHECK((r.log[0].kind == ChangeKind::Remove && r.log[0].ts == 100));
    CHECK(f.s.conversation(f.c).messages.size() == 1);
}

TEST("store: observers filter by conversation and survive self-removal") {
    Fixture      f;
    Conversation other;
    other.id               = "C2";
    const ConvRef     c2   = f.s.addConversation(std::move(other));
    int               mine = 0, any = 0, second = 0;
    Store::ObserverId self = 0;
    f.s.observe(f.c, [&](const Change &ch) {
        if (ch.kind != ChangeKind::Roster)
            ++mine;
    });
    f.s.observe(Store::kAnyConv, [&](const Change &) { ++any; });
    self = f.s.observe(c2, [&](const Change &) {
        ++second;
        f.s.unobserve(self); // removing itself mid-dispatch is safe
        f.s.observe(c2, [&](const Change &) { second += 100; }); // joins after this dispatch
    });
    f.s.addMessage(c2, msg(100, f.mira)); // Append + Meta
    CHECK(mine == 0);
    CHECK(second == 101); // the self-remover once, then the new observer on Meta
    CHECK(any == 2);
    f.s.addMessage(f.c, msg(100, f.mira));
    CHECK(mine == 2);
    CHECK(second == 101);
}

TEST("store: typing indicators end with the author's message") {
    Fixture  f;
    Recorder r;
    f.s.observe(f.c, r.fn());
    f.s.setTyping(f.c, f.mira, 0, true);
    f.s.setTyping(f.c, f.mira, 0, true); // refresh: no event
    CHECK(f.s.typing(f.c).size() == 1);
    CHECK(r.log.size() == 1);
    f.s.setTyping(f.c, f.me, 0, true); // never show myself
    CHECK(f.s.typing(f.c).size() == 1);
    f.s.addMessage(f.c, msg(100, f.mira));
    CHECK(f.s.typing(f.c).empty());
    CHECK(r.log.back().kind == ChangeKind::Typing);
}

TEST("store: emoji resolution: skin tones, Unicode, raw glyphs, then custom aliases") {
    Store s;
    s.setCustomEmoji("partyparrot", "/img/parrot.gif");
    s.setCustomEmoji("myparrot", "alias:partyparrot");
    s.setCustomEmoji("thumbs", "alias:+1");
    s.setCustomEmoji("loopy", "alias:loopy");
    CHECK_STR(s.emojiFor("rocket").unicode, "🚀");
    CHECK_STR(s.emojiFor("+1::skin-tone-2").unicode, "👍🏻");
    CHECK_STR(s.emojiFor("partyparrot").image, "/img/parrot.gif");
    CHECK_STR(s.emojiFor("myparrot").image, "/img/parrot.gif");
    CHECK_STR(s.emojiFor("thumbs").unicode, "👍");
    CHECK_STR(s.emojiFor("👍").unicode, "👍"); // Teams sends the glyph
    CHECK_STR(
        s.emojiFor("myparrot::skin-tone-3").image, "/img/parrot.gif"
    ); // custom base ignores tone
    CHECK_FALSE(s.emojiFor("loopy").resolved());
    CHECK_STR(
        s.emojiFor("parrot").unicode, "🦜"
    ); // standard names win over custom ones // bounded alias walk
    CHECK_FALSE(s.emojiFor("unknown").resolved());
}

TEST("store: display names for DMs and groups") {
    Fixture      f;
    Conversation dm;
    dm.id           = "D1";
    dm.kind         = ConvKind::Dm;
    dm.dmUser       = f.mira;
    const ConvRef d = f.s.addConversation(std::move(dm));
    CHECK_STR(f.s.displayName(d), "mira");
    f.s.user(f.mira).displayName = "Mira Okafor";
    CHECK_STR(f.s.displayName(d), "Mira Okafor");
    Conversation g;
    g.id      = "G1";
    g.kind    = ConvKind::Group;
    g.members = {f.mira, f.me};
    CHECK_STR(f.s.displayName(f.s.addConversation(std::move(g))), "Mira Okafor");
    CHECK_STR(f.s.displayName(f.c), "general");
}

TEST("store: names resolve per mode, falling back to the other name, then the handle") {
    const auto shown = [](const char *real, const char *profile, bool realNames) {
        User u;
        u.id          = "U1";
        u.name        = "meg";
        u.displayName = "kept";
        u.realName    = real;
        u.profileName = profile;
        u.resolveName(realNames);
        return u.displayName;
    };
    CHECK_STR(shown("Meg Ryan", "Meg", true), "Meg Ryan");
    CHECK_STR(shown("Meg Ryan", "Meg", false), "Meg");
    CHECK_STR(shown("Meg Ryan", "", false), "Meg Ryan"); // no display name: the full name
    CHECK_STR(shown("", "Meg", true), "Meg");            // no full name: the display name
    CHECK_STR(shown("", "", true), "kept");              // neither: the backend's own
    CHECK_STR(shown("", "", false), "kept");
    // A mention is the display name in both modes.
    User u;
    u.name        = "meg";
    u.realName    = "Meg Ryan";
    u.profileName = "Meg";
    u.resolveName(true);
    CHECK_STR(u.label(), "Meg Ryan");
    CHECK_STR(u.mentionLabel(), "Meg");
    u.profileName.clear();
    u.resolveName(true);
    CHECK_STR(u.mentionLabel(), "Meg Ryan");
    User bare; // an agent session or a bot: only displayName
    bare.name        = "claude";
    bare.displayName = "Claude";
    CHECK_STR(bare.mentionLabel(), "Claude");
}

TEST("store: setRealNames re-resolves every user and repaints once") {
    Store s;
    User  a, b, agent;
    a.id = "UA", a.name = "meg", a.realName = "Meg Ryan", a.profileName = "Meg";
    b.id = "UB", b.name = "tom", b.realName = "Tom Hanks"; // no display name
    agent.id = "UC", agent.name = "claude", agent.displayName = "Claude";
    const UserRef ra = s.addUser(a), rb = s.addUser(b), rc = s.addUser(agent);
    Conversation  dm;
    dm.id           = "D1";
    dm.kind         = ConvKind::Dm;
    dm.dmUser       = ra;
    const ConvRef d = s.addConversation(std::move(dm));
    s.usersChanged();
    CHECK(s.realNames());
    CHECK_STR(s.displayName(d), "Meg Ryan");
    Recorder r;
    s.observe(Store::kAnyConv, r.fn());
    const uint64_t p0 = s.profileRevision(), m0 = s.metaRevision();
    s.setRealNames(false);
    CHECK_STR(s.user(ra).displayName, "Meg");
    CHECK_STR(s.user(rb).displayName, "Tom Hanks");
    CHECK_STR(s.user(rc).displayName, "Claude");
    CHECK_STR(s.displayName(d), "Meg");
    REQUIRE(r.log.size() == 1);
    CHECK(r.log[0].kind == ChangeKind::Users);
    CHECK(s.profileRevision() > p0 && s.metaRevision() > m0);
    CHECK(s.userRevision(ra) == s.profileRevision());
    CHECK(s.userRevision(rc) < s.profileRevision()); // unchanged
    // The same mode again: nothing. A user added now resolves in it.
    s.setRealNames(false);
    CHECK(r.log.size() == 1);
    User late;
    late.id = "UD", late.name = "rita", late.realName = "Rita Wilson", late.profileName = "Rita";
    CHECK_STR(s.user(s.addUser(late)).displayName, "Rita");
    s.setRealNames(true);
    CHECK_STR(s.user(s.findUser("UD")).displayName, "Rita Wilson");
    CHECK_STR(s.user(ra).displayName, "Meg Ryan");
}

TEST("store: mark unread moves the read cursor back and recounts") {
    Fixture f;
    f.s.addPage(f.c, page({100, 200, 300}, f.mira));
    f.s.markRead(f.c, 300);
    CHECK(f.s.conversation(f.c).unread == 0);
    Recorder r;
    f.s.observe(f.c, r.fn());
    f.s.markUnread(f.c, 200); // "Mark unread" on the middle message
    CHECK(f.s.conversation(f.c).lastRead == 199);
    CHECK(f.s.conversation(f.c).unread == 2);
    REQUIRE(!r.log.empty());
    CHECK(r.log.back().kind == ChangeKind::Meta);
    f.s.markRead(f.c, 300);
    CHECK(f.s.conversation(f.c).unread == 0);
}

TEST("store: links follow the workspace URL; replies name their thread") {
    Fixture f;
    f.s.workspaceId = "T1";
    CHECK_STR(f.s.workspaceLink(), "https://app.slack.com/client/T1/");
    CHECK_STR(f.s.conversationLink(f.c), "https://slack.com/archives/C1");
    CHECK_STR(
        f.s.permalink(f.c, 1758445200123456), "https://slack.com/archives/C1/p1758445200123456"
    );
    f.s.workspaceUrl = "https://acme.slack.com";
    CHECK_STR(f.s.workspaceLink(), "https://acme.slack.com/");
    CHECK_STR(
        f.s.permalink(f.c, 1758445200123456, 1758445100000001),
        "https://acme.slack.com/archives/C1/p1758445200123456?thread_ts=1758445100.000001&cid=C1"
    );
    f.s.clear();
    CHECK(f.s.workspaceUrl.empty() && !f.s.workspaceMuted);
}

TEST("store: a closed DM reopens with its next message") {
    Fixture      f;
    Conversation d;
    d.id             = "D1";
    d.kind           = ConvKind::Dm;
    d.dmUser         = f.mira;
    d.member         = false;
    const ConvRef dm = f.s.addConversation(std::move(d));
    f.s.addMessage(dm, msg(500, f.mira));
    CHECK(f.s.conversation(dm).member);
}

// ── StoreSlot: the screens' Store, retargeted on a workspace switch ─────────

TEST("store slot: observers move to the new Store and hear Roster then Users") {
    Store a, b;
    a.addConversation({.id = "C1", .name = "one"});
    b.addConversation({.id = "C2", .name = "two"});
    StoreSlot               slot(a);
    Recorder                views, pinned;
    const Store::ObserverId id = slot.observe(Store::kAnyConv, views.fn());
    b.observe(Store::kAnyConv, pinned.fn()); // b's own (a background workspace's)
    CHECK(&slot() == &a);
    a.updateConversation(0, [](Conversation &c) { c.topic += "!"; });
    REQUIRE(views.log.size() == 1);
    CHECK(views.log[0].kind == ChangeKind::Meta);

    views.log.clear();
    slot.setTarget(b);
    CHECK(&slot() == &b);
    REQUIRE(views.log.size() == 2);
    CHECK(views.log[0].kind == ChangeKind::Roster);
    CHECK(views.log[1].kind == ChangeKind::Users);
    CHECK(pinned.log.empty()); // a switch is news for the views only

    // a's changes no longer reach the views; b's do, and b's own observer too.
    views.log.clear();
    a.updateConversation(0, [](Conversation &c) { c.topic += "!"; });
    CHECK(views.log.empty());
    b.updateConversation(0, [](Conversation &c) { c.topic += "!"; });
    CHECK(views.log.size() == 1);
    CHECK(pinned.log.size() == 1);

    // The slot's id unobserves wherever the observer lives now.
    slot.unobserve(id);
    views.log.clear();
    b.updateConversation(0, [](Conversation &c) { c.topic += "!"; });
    CHECK(views.log.empty());
    slot.setTarget(a); // nobody left to tell
    CHECK(views.log.empty());
}

TEST("store: a ref the Store lacks reads as an empty conversation") {
    Store s;
    CHECK(s.conversation(kNoConv).messages.empty());
    CHECK(s.conversation(3).id.empty()); // a ref kept from another Store
    s.conversation(3).name = "lost";     // lands in scratch, not past the end
    CHECK(s.conversation(3).name.empty());
    CHECK(std::as_const(s).conversation(3).threads.empty());
    CHECK(s.conversationCount() == 0);
}

TEST("store slot: an observer may unobserve itself while hearing the switch") {
    Store a, b;
    b.addConversation({.id = "C1"});
    StoreSlot         slot(a);
    int               heard = 0;
    Store::ObserverId id    = 0;
    id                      = slot.observe(Store::kAnyConv, [&](const Change &) {
        ++heard;
        slot.unobserve(id);
    });
    slot.setTarget(b);
    CHECK(heard == 1); // Roster, then gone before Users
    b.updateConversation(0, [](Conversation &c) { c.topic += "!"; });
    CHECK(heard == 1);
}

TEST("backend: calls a service lacks default to nothing") {
    Store       s;
    NullBackend b{s};
    ConvRef     dm = 7;
    b.openDm(1, [&](ConvRef c) { dm = c; });
    CHECK(dm == kNoConv);
    int hits = -1;
    b.searchPage("x", "*", [&](Backend::SearchPage page) { hits = int(page.hits.size()); });
    CHECK(hits == 0);
    hits = -1;
    b.searchPage("x", "next", [&](Backend::SearchPage page) { hits = int(page.hits.size()); });
    CHECK(hits == 0);
    b.edit(0, 1, "x"); // no-ops
    b.setPinned(0, 1, true);
    b.userTyping(0, 0);
    CHECK(s.conversationCount() == 0);
}

TEST("backend slot: searchPage follows the active target") {
    struct SearchBackend : NullBackend {
        std::string identity;
        SearchBackend(Store &store, std::string identity)
            : NullBackend(store), identity(std::move(identity)) {}
        void searchPage(std::string, std::string cursor, SearchPageDone done, ConvRef) override {
            SearchPage page;
            page.hits.resize(1);
            page.hits[0].text = identity;
            page.nextCursor  = cursor;
            if (done) done(std::move(page));
        }
    };
    Store         s;
    SearchBackend first{s, "first"}, second{s, "second"};
    BackendSlot        slot{first};
    Backend::SearchPage result;
    slot().searchPage("q", "*", [&](Backend::SearchPage page) { result = std::move(page); });
    REQUIRE(result.hits.size() == 1);
    CHECK_STR(result.hits[0].text, "first");
    CHECK_STR(result.nextCursor, "*");
    slot.setTarget(second);
    result = {};
    slot().searchPage("q", "next", [&](Backend::SearchPage page) { result = std::move(page); });
    REQUIRE(result.hits.size() == 1);
    CHECK_STR(result.hits[0].text, "second");
    CHECK_STR(result.nextCursor, "next");
}

TEST("backend slot: retryFailedMessage follows the active target") {
    struct RetryBackend : NullBackend {
        bool    result;
        int     calls = 0;
        ConvRef conv  = kNoConv;
        Ts      local = 0;
        RetryBackend(Store &store, bool result) : NullBackend(store), result(result) {}
        bool retryFailedMessage(ConvRef c, Ts ts) override {
            ++calls;
            conv  = c;
            local = ts;
            return result;
        }
    };
    Store        s;
    RetryBackend first{s, true}, second{s, false};
    BackendSlot slot{first};
    CHECK(slot().retryFailedMessage(11, 22));
    CHECK(first.calls == 1);
    CHECK(first.conv == 11);
    CHECK(first.local == 22);
    CHECK(second.calls == 0);

    slot.setTarget(second);
    CHECK(!slot().retryFailedMessage(33, 44));
    CHECK(first.calls == 1);
    CHECK(second.calls == 1);
    CHECK(second.conv == 33);
    CHECK(second.local == 44);
}

TEST("store: ended statuses are cleared, lasting and future ones stay") {
    Store s;
    User  ended, later, forever;
    ended.id = "UA", later.id = "UB", forever.id = "UC";
    for (User *u : {&ended, &later, &forever}) {
        u->statusEmoji = "calendar";
        u->statusText  = "In a meeting";
    }
    ended.statusExpiry = 1000;
    later.statusExpiry = 2000;
    const UserRef ra = s.addUser(ended), rb = s.addUser(later), rc = s.addUser(forever);
    s.usersChanged();
    int users = 0;
    s.observe(Store::kAnyConv, [&](const Change &ch) { users += ch.kind == ChangeKind::Users; });
    const uint64_t p0 = s.profileRevision();
    CHECK(!s.clearEndedStatuses(999));
    CHECK(users == 0);
    CHECK(s.clearEndedStatuses(1000));
    CHECK(users == 1);
    CHECK(s.user(ra).statusText.empty() && s.user(ra).statusEmoji.empty());
    CHECK(s.user(ra).statusExpiry == 0);
    CHECK(s.userRevision(ra) > p0);
    CHECK(s.user(rb).statusText == "In a meeting" && s.userRevision(rb) == p0);
    CHECK(!s.clearEndedStatuses(1999));
    CHECK(s.clearEndedStatuses(5000));
    CHECK(s.user(rb).statusText.empty());
    CHECK(s.user(rc).statusText == "In a meeting");
}

TEST("store: an edit or a read that changed nothing emits no Meta") {
    Fixture f;
    f.s.addMessage(f.c, msg(100, f.mira));
    Recorder r;
    f.s.observe(f.c, r.fn());
    f.s.updateConversation(f.c, [](Conversation &c) { c.starred = false; });
    f.s.markRead(f.c, 100);
    REQUIRE(r.log.size() == 1);
    f.s.markRead(f.c, 100);
    f.s.markRead(f.c, 50);
    CHECK(r.log.size() == 1);
    f.s.updateConversation(f.c, [](Conversation &c) { c.starred = true; });
    CHECK(r.log.size() == 2);
    CHECK(r.log.back().kind == ChangeKind::Meta);
}

TEST("store: setSaved sets the flag, the reminder and the item with one Update") {
    Fixture f;
    f.s.addMessage(f.c, msg(100, f.mira));
    Recorder r;
    f.s.observe(f.c, r.fn());
    f.s.setSaved(f.c, 100, true, 1900000000);
    CHECK(f.s.findMessage(f.c, 100)->saved);
    CHECK(f.s.reminderAt(f.c, 100) == 1900000000);
    REQUIRE(f.s.findSaved(f.c, 100));
    CHECK(f.s.findSaved(f.c, 100)->due == 1900000000);
    CHECK(r.log.size() == 1);
    f.s.setSaved(f.c, 100, true, 1900000000);
    CHECK(r.log.size() == 1);
    f.s.setSaved(f.c, 100, false, 1900000000);
    CHECK_FALSE(f.s.findMessage(f.c, 100)->saved);
    CHECK(f.s.reminderAt(f.c, 100) == 0);
    CHECK_FALSE(f.s.findSaved(f.c, 100));
    CHECK(r.log.size() == 2);
}

TEST("store: a broadcast reply is one logical message in the channel and thread view") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    Message b = msg(200, f.me, "both", 100);
    b.extras().subtype = "thread_broadcast";
    f.s.addMessage(f.c, std::move(b));
    REQUIRE(f.s.conversation(f.c).messages.size() == 2);
    auto *m = f.s.findMessage(f.c, 200);
    REQUIRE(m != nullptr);
    CHECK(m->isBroadcast() && m->threadTs == 100);
    CHECK(f.s.findMessage(f.c, 100)->replyCount == 1);
    CHECK((f.s.replies(f.c, 100) == nullptr || f.s.replies(f.c, 100)->empty()));
    auto timeline = f.s.threadTimeline(f.c, 100);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline[0]->ts == 200);
    // Changes on it reach both views; there is never a second stored copy.
    Recorder r;
    f.s.observe(f.c, r.fn());
    CHECK(f.s.setReaction(f.c, 200, "tada", f.me, true));
    CHECK(f.s.findMessage(f.c, 200)->reactions.size() == 1);
    f.s.setSaved(f.c, 200, true);
    CHECK(f.s.findMessage(f.c, 200)->saved);
    CHECK(f.s.updateMessage(f.c, 200, [](Message &x) { x.text = "edited"; }));
    timeline = f.s.threadTimeline(f.c, 100);
    REQUIRE(timeline.size() == 1);
    CHECK_STR(timeline[0]->text, "edited");
    CHECK(f.s.removeMessage(f.c, 200));
    CHECK(f.s.conversation(f.c).messages.size() == 1);
    CHECK(f.s.threadTimeline(f.c, 100).empty());
    CHECK(f.s.findMessage(f.c, 100)->replyCount == 0);
}

TEST("store: a history page's broadcast updates one canonical row and its thread view") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    std::vector<Message> polled;
    Message b = msg(200, f.mira, "both", 100);
    b.extras().subtype = "thread_broadcast";
    polled.push_back(std::move(b));
    f.s.addPage(f.c, std::move(polled));
    CHECK(f.s.conversation(f.c).messages.size() == 2);
    auto timeline = f.s.threadTimeline(f.c, 100);
    REQUIRE(timeline.size() == 1);
    CHECK_STR(timeline[0]->text, "both");
    std::vector<Message> edited;
    Message b2 = msg(200, f.mira, "both edited", 100);
    b2.extras().subtype = "thread_broadcast";
    edited.push_back(std::move(b2));
    f.s.addPage(f.c, std::move(edited));
    CHECK(f.s.conversation(f.c).messages.size() == 2);
    timeline = f.s.threadTimeline(f.c, 100);
    REQUIRE(timeline.size() == 1);
    CHECK_STR(timeline[0]->text, "both edited");
}

TEST("store: trimHistory keeps the newest and every unread, drops quiet old threads") {
    Fixture              f;
    std::vector<Message> msgs;
    for (Ts t = 1; t <= 300; ++t)
        msgs.push_back(msg(t * 10, f.mira));
    f.s.addPage(f.c, std::move(msgs));
    f.s.markRead(f.c, 2900); // 10 unread: 2910..3000
    REQUIRE(f.s.conversation(f.c).unread == 10);
    // A quiet thread on an old root, a moving one on another old root, one
    // on a root that stays.
    f.s.addMessage(f.c, msg(15, f.mira, "quiet reply", 10));
    f.s.addMessage(f.c, msg(5000, f.mira, "recent reply", 20));
    f.s.addMessage(f.c, msg(2995, f.mira, "kept root's reply", 2990));
    Recorder r;
    f.s.observe(Store::kAnyConv, r.fn());
    std::vector<Ts>     dropped;
    // keep 5: but the 10 unread stay.
    const size_t        gone = f.s.trimHistory(f.c, 5, 1000, &dropped);
    const Conversation &c    = f.s.conversation(f.c);
    CHECK(c.messages.size() == 10);
    CHECK(c.messages.front().ts == 2910);
    CHECK(c.unread == 10);
    CHECK(c.hasMoreBefore);
    CHECK(gone == 289 + 1); // 290 older ones but root 20 (kept beside its thread), reply 15
    CHECK(f.s.replies(f.c, 10) == nullptr);     // quiet: gone
    REQUIRE(f.s.replies(f.c, 20) != nullptr);   // still moving: stays
    CHECK(f.s.findMessage(f.c, 20) != nullptr); // its root beside it
    CHECK(f.s.replies(f.c, 2990) != nullptr);   // its root stays
    CHECK(std::find(dropped.begin(), dropped.end(), 15) != dropped.end());
    CHECK(std::find(dropped.begin(), dropped.end(), 10) != dropped.end());
    CHECK(std::find(dropped.begin(), dropped.end(), 20) == dropped.end());
    CHECK(dropped.size() == gone);
    bool reset = false;
    for (const Change &ch : r.log)
        reset |= ch.kind == ChangeKind::Reset && ch.conv == f.c;
    CHECK(reset);
    // Nothing more to drop: no emit.
    r.log.clear();
    CHECK(f.s.trimHistory(f.c, 5, 1000) == 0);
    CHECK(r.log.empty());
}

TEST("store: trimHistory keeps a pending send and reclaims older history") {
    Fixture              f;
    std::vector<Message> msgs;
    for (Ts t = 1; t <= 100; ++t)
        msgs.push_back(msg(t * 10, f.mira));
    f.s.addPage(f.c, std::move(msgs));
    f.s.markRead(f.c, 1000);
    Message mine = msg(2000, f.me, "sending");
    mine.pending = true;
    f.s.addMessage(f.c, std::move(mine));
    CHECK(f.s.trimHistory(f.c, 5, 0) == 96);
    REQUIRE(f.s.conversation(f.c).messages.size() == 5);
    CHECK(f.s.conversation(f.c).messages.back().pending);
}

TEST("store: trimHistory protects failed, uncertain, pinned, saved and pending messages in place") {
    for (const auto kind : {0, 1, 2, 3, 4}) {
        Fixture              f;
        std::vector<Message> msgs;
        for (Ts t = 1; t <= 100; ++t)
            msgs.push_back(msg(t * 10, f.mira));
        if (kind == 0)
            msgs[49].delivery = DeliveryState::Failed;
        else if (kind == 1)
            msgs[49].delivery = DeliveryState::Uncertain;
        else if (kind == 2)
            msgs[49].pinned = true;
        else if (kind == 3)
            msgs[49].saved = true;
        else
            msgs[49].pending = true;
        f.s.addPage(f.c, std::move(msgs));
        f.s.markRead(f.c, 1000);
        // The 49 older messages before the protected one are reclaimable; the
        // protected message and everything after it stay.
        CHECK(f.s.trimHistory(f.c, 5, 0) == 49);
        REQUIRE(f.s.conversation(f.c).messages.size() == 51);
        CHECK(f.s.conversation(f.c).messages.front().ts == 500);
        const Message &kept = f.s.conversation(f.c).messages.front();
        CHECK(
            kind == 0   ? kept.delivery == DeliveryState::Failed
            : kind == 1 ? kept.delivery == DeliveryState::Uncertain
            : kind == 2 ? kept.pinned
            : kind == 3 ? kept.saved
                        : kept.pending
        );
    }
}

TEST("store: the idle sweep skips a watched conversation and a short one") {
    Fixture      f;
    Conversation other;
    other.id         = "C2";
    const ConvRef c2 = f.s.addConversation(std::move(other));
    Conversation  small;
    small.id         = "C3";
    const ConvRef c3 = f.s.addConversation(std::move(small));
    for (ConvRef ref : {f.c, c2}) {
        std::vector<Message> msgs;
        for (Ts t = 1; t <= Ts(Store::kTrimOver) + 10; ++t)
            msgs.push_back(msg(t * 10, f.mira));
        f.s.addPage(ref, std::move(msgs));
        f.s.markRead(ref, 1'000'000);
    }
    f.s.addPage(c3, page({10, 20, 30}, f.mira));
    f.s.markRead(c3, 1'000'000);
    const Store::ObserverId shown = f.s.observe(f.c, [](const Change &) {});
    CHECK(f.s.watched(f.c));
    CHECK(!f.s.watched(c2));
    std::vector<std::pair<ConvRef, Ts>> dropped;
    f.s.trimIdleHistory(0, &dropped);
    CHECK(f.s.conversation(f.c).messages.size() == Store::kTrimOver + 10);
    CHECK(f.s.conversation(c2).messages.size() == Store::kTrimKeep);
    CHECK(f.s.conversation(c3).messages.size() == 3);
    CHECK(dropped.size() == Store::kTrimOver + 10 - Store::kTrimKeep);
    CHECK(!dropped.empty() && dropped.front().first == c2);
    f.s.unobserve(shown);
    CHECK(!f.s.watched(f.c));
}

TEST("store: saved changes move the local revision only when something changed") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    const uint64_t rev0 = f.s.localRevision();
    f.s.setSavedItem(f.c, 100, true, 0, 5);
    CHECK(f.s.localRevision() > rev0);
    CHECK(f.s.findSaved(f.c, 100) != nullptr);
    const uint64_t rev1 = f.s.localRevision();
    f.s.setSavedItem(f.c, 100, true, 0, 5);
    CHECK(f.s.localRevision() == rev1);
    f.s.setSavedItem(f.c, 100, true, 1000, 5);
    CHECK(f.s.localRevision() > rev1);
    const uint64_t rev2 = f.s.localRevision();
    f.s.setReminderFired(f.c, 100, true);
    CHECK(f.s.findSaved(f.c, 100)->fired);
    CHECK(f.s.localRevision() > rev2);
    const uint64_t rev3 = f.s.localRevision();
    f.s.setReminderFired(f.c, 100, true);
    CHECK(f.s.localRevision() == rev3);
    Message m = msg(100, f.mira, "changed");
    f.s.setSavedPreview(f.c, 100, &m);
    CHECK_STR(f.s.findSaved(f.c, 100)->text, "changed");
    CHECK(f.s.localRevision() > rev3);
    const uint64_t rev4 = f.s.localRevision();
    f.s.setSavedPreview(f.c, 100, &m);
    CHECK(f.s.localRevision() == rev4);
    f.s.setSavedItem(f.c, 100, false);
    CHECK(f.s.findSaved(f.c, 100) == nullptr);
    CHECK(f.s.localRevision() > rev4);
    const uint64_t rev5 = f.s.localRevision();
    f.s.setReminderFired(f.c, 100, true);
    CHECK(f.s.localRevision() == rev5);
}

TEST("store: clear drops drafts, saved items, marks, arrived and DirectElsewhere") {
    Fixture f;
    f.s.addPage(f.c, page({100}, f.mira));
    f.s.setDraft(f.c, 0, "draft", {"/tmp/a"});
    f.s.setSavedItem(f.c, 100, true, 123, 5);
    f.s.setReminderAt(f.c, 100, 456);
    f.s.setThreadMuted(f.c, 100, true);
    f.s.setThreadHidden(f.c, 100, true, 0);
#ifdef MSGA_MULTIBACKEND
    f.s.setDirectElsewhere(true);
    f.s.directScope = "mattermost:https://chat.example.com|U1";
    REQUIRE(f.s.directElsewhere());
    REQUIRE(!f.s.directScope.empty());
#endif
    Recorder r;
    f.s.observe(Store::kAnyConv, r.fn());
    bool          arrivedCleared = false;
    const Message m              = msg(100, f.mira, "reply", 50);
    f.s.observe(Store::kAnyConv, [&](const Change &ch) {
        if (ch.kind == ChangeKind::Arrived) {
            f.s.clear();
            arrivedCleared = f.s.arrived() == nullptr;
        }
    });
    f.s.announceReply(f.c, m);
    CHECK(arrivedCleared);
    CHECK(f.s.drafts().empty());
    CHECK(f.s.savedList().empty());
    CHECK(f.s.reminders().empty());
    CHECK(f.s.mutedThreads().empty());
    CHECK(f.s.hiddenThreadMarks().empty());
    CHECK(f.s.conversationCount() == 0);
    CHECK(f.s.arrived() == nullptr);
#ifdef MSGA_MULTIBACKEND
    CHECK_FALSE(f.s.directElsewhere());
    CHECK(f.s.directScope.empty());
#endif
    bool roster = false, users = false, reset = false;
    for (const Change &ch : r.log) {
        roster = roster || ch.kind == ChangeKind::Roster;
        users  = users || ch.kind == ChangeKind::Users;
        reset  = reset || ch.kind == ChangeKind::Reset;
    }
    CHECK(roster);
    CHECK(users);
    CHECK_FALSE(reset);
}

TEST("store: resolved channel names and linked authors are bounded and clear") {
    Fixture f;
    f.s.setChannelName("C0", "zero");
    for (int i = 1; i <= 5000; ++i)
        f.s.setChannelName("C" + std::to_string(i), "name " + std::to_string(i));
    CHECK(f.s.channelName("C0") == nullptr); // evicted when the cache hit its cap
    REQUIRE(f.s.channelName("C5000") != nullptr);
    CHECK_STR(*f.s.channelName("C5000"), "name 5000");
    CHECK(f.s.channelName("C4000") != nullptr); // recent entries survive the cap

    f.s.setLinkedAuthor("C1", "100", f.mira);
    for (int i = 1; i <= 5000; ++i)
        f.s.setLinkedAuthor("C1", std::to_string(1000 + i), f.mira);
    CHECK(f.s.linkedAuthor("C1", "100") == kNoUser);
    CHECK(f.s.linkedAuthor("C1", "4000") == f.mira); // recent entries survive the cap
    CHECK(f.s.linkedAuthor("C1", "6000") == f.mira);

    f.s.clear();
    CHECK(f.s.channelName("C5000") == nullptr);
    CHECK(f.s.linkedAuthor("C1", "6000") == kNoUser);
}
