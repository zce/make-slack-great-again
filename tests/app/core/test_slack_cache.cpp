// The workspace cache (app/cache/workspace_cache.h) under SlackBackend,
// against the local fake Slack: a cold start writes it, a warm start shows
// it before any answer and then merges the network's, cached history meets
// the head page without holes or ghosts, the wipes, and damaged files.
#include "app/cache/workspace_cache.h"
#include "app/model/jobs.h"
#include "app/slack/slack_backend.h"
#include "support/fake_slack_server.h"
#include "base/file.h"
#include "base/json.h"
#include "base/time.h"
#include "support/test.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

// The write-queue tests below need only a platform and a temp directory, not
// the fake Slack server: keep them buildable on every platform.
plat::App &plainApp() {
#ifndef _WIN32
    return fakeslack::app();
#else
    static std::unique_ptr<plat::App> a = plat::App::create();
    return *a;
#endif
}

std::string plainCacheDir() {
    return cache::WorkspaceCache::dirFor(plainApp(), "slack:T1");
}

void plainWipe() {
    cache::WorkspaceCache::remove(plainApp(), "slack:T1");
}

} // namespace

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using fakeslack::app;
using fakeslack::count;
using fakeslack::ctl;
using fakeslack::pumpFor;
using fakeslack::pumpUntil;
using fakeslack::script;
using fakeslack::set;
using model::ConvRef;
using model::kNoConv;
using model::Ts;

const char *kWorkspace = R"({
 "auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
               "url": "https://lumen.slack.com/"},
 "users.list": {"ok": true, "members": [
     {"id": "UME", "name": "me", "profile": {"real_name": "Me Myself"}},
     {"id": "UMIRA", "name": "mira", "profile": {"real_name": "Mira Okafor",
                                                 "image_72": "https://a/mira72.png"}}],
   "response_metadata": {"next_cursor": ""}},
 "users.conversations": {"ok": true, "channels": [
     {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
      "topic": {"value": "Company news"}},
     {"id": "D1", "is_im": true, "user": "UMIRA"}],
   "response_metadata": {"next_cursor": ""}},
 "emoji.list": {"ok": true, "emoji": {"party": "https://e/party.png", "yay": "alias:party"}},
 "usergroups.list": {"ok": true, "usergroups": [{"id": "S1", "users": ["UME"]}]},
 "users.getPresence": {"ok": true, "presence": "active"},
 "conversations.history": {"ok": true, "has_more": false, "messages": [
     {"type": "message", "ts": "1700000003.000000", "user": "UMIRA", "text": "third",
      "reactions": [{"name": "tada", "count": 1, "users": ["UME"]}]},
     {"type": "message", "ts": "1700000002.000000", "user": "UME", "text": "second"},
     {"type": "message", "ts": "1700000001.000000", "user": "UMIRA", "text": "first",
      "files": [{"id": "F1", "name": "cat.png", "mimetype": "image/png",
                 "url_private": "https://files/cat.png", "original_w": 16, "original_h": 9},
                {"id": "F2", "name": "Terms", "pretty_type": "Google Docs", "is_external": true,
                 "external_url": "https://docs.google.com/document/d/X/edit"}]}]}
})";

std::string cacheDir() {
    return cache::WorkspaceCache::dirFor(app(), "slack:T1");
}

// One backend on a Store, cache opened by hand (as the accounts controller
// does at activation).
struct Env {
    model::Store                         store;
    net::Client                          client{app()};
    std::unique_ptr<slack::SlackBackend> be;
    std::vector<std::pair<ConvRef, Ts>>  due;
    bool                                 warm = false;
    bool                                 reminderPaused = false;
    int                                  reminderAttempts = 0;

    explicit Env(bool reset = true) {
        base::test::setEnv("MSGA_SLACK_TEST_SPEEDUP", "100");
        if (reset) {
            ctl("POST", "/_ctl/reset");
            set(kWorkspace);
        }
        slack::Credentials cr;
        cr.token  = "xoxc-test";
        cr.cookie = "xoxd-test";
        cr.teamId = "T1";
        be                = std::make_unique<slack::SlackBackend>(store, app(), client, cr);
        be->onReminderDue = [this](ConvRef c, Ts ts) {
            ++reminderAttempts;
            if (reminderPaused)
                return false;
            due.emplace_back(c, ts);
            return true;
        };
        warm              = be->openCache(cacheDir());
    }
    ~Env() {
        be.reset(); // the last write happens here
        base::test::unsetEnv("MSGA_SLACK_TEST_SPEEDUP");
    }
    bool connect() {
        bool called = false, ok = false;
        be->connect([&](bool o, const std::string &) {
            called = true;
            ok     = o;
        });
        return pumpUntil([&] { return called && !be->connecting(); }) && ok;
    }
    ConvRef                    conv(const char *id) const { return store.findConversation(id); }
    const model::Conversation &c(const char *id) const { return store.conversation(conv(id)); }
};

bool haveServer() {
    if (!fakeslack::server().empty())
        return true;
    std::fprintf(stderr, "  skip: no fake Slack (python3 missing)\n");
    return false;
}

void wipe() {
    cache::WorkspaceCache::remove(app(), "slack:T1");
}

// A cold start that opened #general, read its history and quit.
void coldStart() {
    wipe();
    Env e;
    REQUIRE(!e.warm);
    REQUIRE(e.connect());
    const ConvRef general = e.conv("C1");
    REQUIRE(general != kNoConv);
    e.be->setActiveConversation(general, 0);
    bool done = false;
    e.be->loadHistory(general, 0, [&](bool, const std::string &) { done = true; });
    REQUIRE(pumpUntil([&] { return done; }));
    REQUIRE(pumpUntil([&] { return !e.store.emojiFor("yay").image.empty(); }, 3000));
    REQUIRE(pumpUntil([&] { return e.store.myGroups.size() == 1; }, 3000));
    // Local state the server never echoes back.
    e.store.updateConversation(e.conv("D1"), [](model::Conversation &x) {
        x.localName = "Mira (design)";
    });
    e.store.setThreadMuted(general, model::parseTs("1700000002.000000"), true);
    e.store.setThreadHidden(general, model::parseTs("1700000002.000000"), true, 42);
    e.store.setDraft(general, 0, "half a thought", {"/tmp/a.txt"});
}

} // namespace

TEST("slack cache: a cold start writes it, a warm start shows it before the network answers") {
    if (!haveServer())
        return;
    coldStart();
    const std::string dir = cacheDir();
    for (const char *f :
         {"roster.json", "users.json", "emoji.json", "meta.json", "messages/C1.json"})
        CHECK(file::exists(file::join(dir, f)));

    std::string workspace;
    REQUIRE(file::readAll(file::join(dir, "workspace.json"), &workspace));
    json::Document identity;
    REQUIRE(identity.parse(workspace));
    CHECK_STR(identity.root()["id"].str(), "T1");
    CHECK_STR(identity.root()["name"].str(), "Lumen");
    CHECK_STR(identity.root()["host"].str(), "lumen.slack.com");

    // While we were away: a new channel, a message deleted and one added.
    // And a slow Slack: auth.test takes its time.
    ctl("POST", "/_ctl/reset");
    set(kWorkspace);
    set(
        R"({"auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
                          "__delay": 0.6},
            "users.conversations": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
              {"id": "C3", "name": "design", "is_channel": true, "is_member": true},
              {"id": "D1", "is_im": true, "user": "UMIRA"}],
            "response_metadata": {"next_cursor": ""}},
            "conversations.history": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000004.000000", "user": "UMIRA", "text": "fourth"},
              {"type": "message", "ts": "1700000003.000000", "user": "UMIRA", "text": "third"},
              {"type": "message", "ts": "1700000001.000000", "user": "UMIRA", "text": "first"}]}})"
    );
    Env e(false);
    REQUIRE(e.warm);
    // Everything below is in the Store before a single answer arrived (the
    // loop has not even run).
    REQUIRE(e.conv("C1") != kNoConv && e.conv("D1") != kNoConv);
    CHECK_STR(e.c("C1").topic, "Company news");
    CHECK_STR(e.store.displayName(e.conv("D1")), "Mira (design)");
    CHECK_STR(e.store.user(e.store.findUser("UMIRA")).avatar, "https://a/mira72.png");
    CHECK(!e.store.user(e.store.findUser("UMIRA")).placeholder);
    CHECK_STR(e.store.user(e.store.me).id, "UME");
    CHECK_STR(e.store.emojiFor("yay").image, "https://e/party.png");
    REQUIRE(e.store.myGroups.size() == 1);
    CHECK(e.store.threadMuted(e.conv("C1"), model::parseTs("1700000002.000000")));
    CHECK(e.store.threadHidden(e.conv("C1"), model::parseTs("1700000002.000000")));
    REQUIRE(e.store.hiddenThreadMarks().size() == 1);
    CHECK(e.store.hiddenThreadMarks()[0].value == 42); // the newest reply it was hidden at
    // The draft the composer was holding when the app was closed.
    REQUIRE(e.store.draft(e.conv("C1"), 0));
    CHECK_STR(e.store.draft(e.conv("C1"), 0)->html, "half a thought");
    CHECK((e.store.draft(e.conv("C1"), 0)->files == std::vector<std::string>{"/tmp/a.txt"}));
    // The chat that was open, and its messages the moment it opens again.
    CHECK(e.be->lastConversation() == e.conv("C1"));
    e.be->setActiveConversation(e.conv("C1"), 0);
    const model::Conversation &general = e.c("C1");
    REQUIRE(general.messages.size() == 3);
    CHECK(!general.hasMoreBefore); // the cache held the whole history
    CHECK_STR(general.messages[0].text, "first");
    REQUIRE(general.messages[0].files().size() == 2);
    CHECK_STR(general.messages[0].files()[0].path, "https://files/cat.png");
    CHECK_STR(general.messages[0].files()[1].external, "https://docs.google.com/document/d/X/edit");
    REQUIRE(general.messages[2].reactions.size() == 1);
    CHECK(general.messages[2].reactions[0].users[0] == e.store.me);
    CHECK(general.messages[1].user == e.store.me);
    CHECK_STR(general.messages[1].text, "second");

    // Then the network, merged in; local state survives it.
    REQUIRE(e.connect());
    CHECK(e.conv("C3") != kNoConv);
    CHECK_STR(e.store.displayName(e.conv("D1")), "Mira (design)");
    REQUIRE(pumpUntil(
        [&] {
            return e.c("C1").messages.size() == 3 && e.c("C1").messages.back().text == "fourth";
        },
        3000
    ));
    CHECK_STR(e.c("C1").messages[1].text, "third"); // "second" was deleted
}

TEST("slack cache: a broadcast reply keeps its thread context across a restart") {
    if (!haveServer())
        return;
    wipe();
    const Ts root = model::parseTs("1700000100.000100");
    const Ts ts   = model::parseTs("1700000300.000300");
    {
        Env e;
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        e.be->setActiveConversation(c, 0); // tracked: its messages go to the cache
        set(R"({"conversations.history": {"ok": true, "has_more": false, "messages": [
          {"type": "message", "ts": "1700000300.000300", "thread_ts": "1700000100.000100",
           "subtype": "thread_broadcast", "user": "UMIRA", "text": "broadcast reply",
           "root": {"type": "message", "ts": "1700000100.000100", "user": "UME",
                    "text": "original topic"}},
          {"type": "message", "ts": "1700000100.000100", "thread_ts": "1700000100.000100",
           "user": "UME", "text": "original topic", "reply_count": 1,
           "latest_reply": "1700000300.000300"}]}})");
        bool done = false;
        e.be->loadHistory(c, 0, [&](bool, const std::string &) { done = true; });
        REQUIRE(pumpUntil([&] { return done; }));
        const auto &messages = e.c("C1").messages;
        REQUIRE(messages.size() == 2);
        CHECK(messages.back().isBroadcast() && messages.back().threadTs == root);
    } // closes the cache after the broadcast was written

    Env e(false);
    REQUIRE(e.warm);
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    e.be->setActiveConversation(c, 0);
    const auto &messages = e.c("C1").messages;
    REQUIRE(messages.size() == 2);
    const model::Message &broadcast = messages.back();
    CHECK(broadcast.ts == ts && broadcast.isBroadcast());
    CHECK(broadcast.threadTs == root);
    REQUIRE(broadcast.extra);
    CHECK_STR(broadcast.extra->threadParentText, "original topic");
}

TEST("slack cache: an invited channel_join keeps its inviter across a restart") {
    if (!haveServer())
        return;
    wipe();
    const Ts ts = model::parseTs("1700000400.000400");
    {
        Env e;
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        e.be->setActiveConversation(c, 0);
        set(R"({"conversations.history": {"ok": true, "has_more": false, "messages": [
          {"type": "message", "ts": "1700000400.000400", "subtype": "channel_join",
           "user": "UMIRA", "inviter": "UME", "text": "<@UMIRA> has joined the channel"}]}})");
        bool done = false;
        e.be->loadHistory(c, 0, [&](bool, const std::string &) { done = true; });
        REQUIRE(pumpUntil([&] { return done; }));
        REQUIRE(e.c("C1").messages.size() == 1);
        CHECK(e.c("C1").messages[0].extra->inviter == e.store.findUser("UME"));
    }
    Env e(false);
    REQUIRE(e.warm);
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    e.be->setActiveConversation(c, 0);
    REQUIRE(e.c("C1").messages.size() == 1);
    const model::Message &join = e.c("C1").messages[0];
    CHECK(join.ts == ts);
    REQUIRE(join.extra);
    CHECK(join.extra->inviter != model::kNoUser);
    CHECK_STR(e.store.user(join.extra->inviter).id, "UME");
}

TEST("slack cache: files from an older cache still open their Slack page") {
    wipe();
    const std::string dir = cacheDir();
    REQUIRE(file::writeAtomic(file::join(dir, "roster.json"), R"({"v":1,"c":[["C1","general"]]})"));
    // The old positional File record ends at transcriptVtt, with no external URL.
    REQUIRE(file::writeAtomic(file::join(dir, "messages/C1.json"), R"({"v":1,"m":[
        [1700000001000000,0,0,"UME","",0,"shared",0,[],[],
         ["","","",[["F1","terms.txt","text/plain","Plain text","https://files/terms.txt",
                    "","",0,0,0,0,"","https://t.slack.com/files/UME/F1","","",""]]]]]})"));
    model::Store s;
    cache::WorkspaceCache wc(app(), s, dir);
    REQUIRE(wc.load(nullptr));
    const ConvRef c = s.findConversation("C1");
    REQUIRE(wc.loadMessages(c) != 0);
    REQUIRE(s.conversation(c).messages.size() == 1);
    const auto &files = s.conversation(c).messages[0].files();
    REQUIRE(files.size() == 1);
    CHECK(files[0].external.empty());
    CHECK_STR(files[0].webUrl(), "https://t.slack.com/files/UME/F1");
    wc.close(false);
    wipe();
}

TEST("slack cache: reads upstream positional records and legacy fork records") {
    wipe();
    const std::string dir = cacheDir();
    const Ts          root = 1700000100000000;
    const Ts          bcast = 1700000200000000;
    // Upstream roster record: extShared in flags bit 4, workflows last.
    REQUIRE(file::writeAtomic(
        file::join(dir, "roster.json"),
        R"({"v":1,"c":[["C1","general","",0,"",[],1,0,0,0,0,12,0,"","","",[["evt","Workflow title"]]]]})"
    ));
    // Upstream message: call fields, then broadcastRoot, no fork trailer.
    REQUIRE(file::writeAtomic(
        file::join(dir, "messages/C1.json"),
        R"({"v":1,"more":false,"m":[[1700000200000000,0,0,"UMIRA","",0,"hi",0,[],[],["thread_broadcast","","",[],[],[],"",[],[],0,0,0,"call-1","Zoom","555","",[],0,0,1,1700000100000000]]]})"
    ));
    {
        model::Store s;
        cache::WorkspaceCache wc(app(), s, dir);
        REQUIRE(wc.load(nullptr));
        const ConvRef c = s.findConversation("C1");
        REQUIRE(c != kNoConv);
        CHECK(s.conversation(c).extShared.has_value());
        CHECK(s.conversation(c).extShared.value_or(false));
        REQUIRE(s.conversation(c).featuredWorkflows.size() == 1);
        CHECK_STR(s.conversation(c).featuredWorkflows[0].trigger, "evt");
        CHECK_STR(s.conversation(c).featuredWorkflows[0].title, "Workflow title");
        REQUIRE(wc.loadMessages(c) != 0);
        REQUIRE(s.conversation(c).messages.size() == 1);
        const model::Message &m = s.conversation(c).messages[0];
        CHECK(m.ts == bcast);
        CHECK(m.threadTs == root);
        CHECK(m.isBroadcast());
        REQUIRE(m.extra);
        CHECK_STR(m.extra->call.id, "call-1");
        CHECK_STR(m.extra->call.name, "Zoom");
        wc.close(false);
    }
    wipe();
    // Legacy fork record: shared byte before workflows; fork fields before call.
    REQUIRE(file::writeAtomic(
        file::join(dir, "roster.json"),
        R"({"v":1,"c":[["C2","random","",0,"",[],1,0,0,0,0,4,0,"","","",2,[["evt2","Second"]]]]})"
    ));
    REQUIRE(file::writeAtomic(
        file::join(dir, "messages/C2.json"),
        R"({"v":1,"more":false,"m":[[1700000300000000,0,0,"UMIRA","",0,"old",0,[],[],["","","",[],[],[],"",[],[],0,0,0,"[]",1,"parent","UMIRA","oldcall","Old call","id","",[],0,0,0],2,"req","err"]]})"
    ));
    {
        model::Store s;
        cache::WorkspaceCache wc(app(), s, dir);
        REQUIRE(wc.load(nullptr));
        const ConvRef c = s.findConversation("C2");
        REQUIRE(c != kNoConv);
        CHECK(s.conversation(c).extShared.has_value());
        CHECK(s.conversation(c).extShared.value_or(false));
        REQUIRE(s.conversation(c).featuredWorkflows.size() == 1);
        CHECK_STR(s.conversation(c).featuredWorkflows[0].title, "Second");
        REQUIRE(wc.loadMessages(c) != 0);
        REQUIRE(s.conversation(c).messages.size() == 1);
        const model::Message &m = s.conversation(c).messages[0];
        CHECK(m.delivery == model::DeliveryState::Failed);
        CHECK_STR(m.sendId, "req");
        CHECK_STR(m.sendError, "err");
        REQUIRE(m.extra);
        CHECK_STR(m.extra->sendBlocks, "[]");
        CHECK(m.extra->sendBroadcast);
        CHECK_STR(m.extra->threadParentText, "parent");
        CHECK_STR(m.extra->call.id, "oldcall");
        wc.close(false);
    }
    wipe();
    // Early upstream records: extShared in the flags word, with neither the
    // featured-workflows array nor the fork trailing shared byte.
    REQUIRE(file::writeAtomic(
        file::join(dir, "roster.json"),
        R"({"v":1,"c":[["C3","external","",0,"",[],1,0,0,0,0,12,0,"","",""],["C4","internal","",0,"",[],1,0,0,0,0,4,0,"","",""]]})"
    ));
    {
        model::Store s;
        cache::WorkspaceCache wc(app(), s, dir);
        REQUIRE(wc.load(nullptr));
        const ConvRef ext = s.findConversation("C3");
        REQUIRE(ext != kNoConv);
        REQUIRE(s.conversation(ext).extShared.has_value());
        CHECK(s.conversation(ext).extShared.value());
        CHECK(s.conversation(ext).featuredWorkflows.empty());
        const ConvRef in = s.findConversation("C4");
        REQUIRE(in != kNoConv);
        REQUIRE(s.conversation(in).extShared.has_value());
        CHECK_FALSE(s.conversation(in).extShared.value());
        CHECK(s.conversation(in).featuredWorkflows.empty());
        wc.close(false);
    }
    wipe();
}

TEST("slack cache: a thread turned off by hand stays off after a restart") {
    if (!haveServer())
        return;
    coldStart();
    const Ts          root = model::parseTs("1700000002.000000"); // my message
    const std::string meta = file::join(cacheDir(), "meta.json");
    {
        Env e(false);
        REQUIRE(e.warm);
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        if (!e.be->threadFollowed(c, root))
            e.be->setThreadFollowed(c, root, true);
        REQUIRE(e.be->threadFollowed(c, root));
        script("subscriptions.thread.remove", R"([{"ok": true}])");
        e.be->setThreadFollowed(c, root, false);
        CHECK_FALSE(e.be->threadFollowed(c, root));
        // The cache keeps the off state, not just the in-memory set.
        REQUIRE(pumpUntil(
            [&] {
                std::string    text;
                json::Document d;
                return file::readAll(meta, &text) && d.parse(std::move(text), nullptr) &&
                       d.root()["x"]["unfollowed"].size() > 0;
            },
            3000
        ));
    }
    Env again(false);
    REQUIRE(again.warm);
    const ConvRef c = again.conv("C1");
    REQUIRE(c != kNoConv);
    CHECK_FALSE(again.be->threadFollowed(c, root));
}

TEST("slack cache: in-flight and failed outgoing copies survive restart safely") {
    if (!haveServer())
        return;
    wipe();
    const Ts inflightTs = model::parseTs("1790000000.000100");
    const Ts failedTs = model::parseTs("1790000001.000100");
    const Ts replyTs = model::parseTs("1790000002.000100");
    const Ts rootTs = model::parseTs("1700000002.000000");
    {
        Env e;
        REQUIRE(e.connect());
        const ConvRef conv = e.conv("C1");
        REQUIRE(conv != kNoConv);
        e.be->setActiveConversation(conv, 0);

        model::Message inflight;
        inflight.ts = inflightTs;
        inflight.user = e.store.me;
        inflight.text = "awaiting confirmation";
        inflight.pending = true;
        inflight.delivery = model::DeliveryState::Sending;
        inflight.sendId = "request-one";
        e.store.addMessage(conv, std::move(inflight));

        model::Message failed;
        failed.ts = failedTs;
        failed.user = e.store.me;
        failed.text = "not sent";
        failed.delivery = model::DeliveryState::Failed;
        failed.sendId = "request-two";
        failed.sendError = "not_in_channel";
        failed.extras().sendBlocks = "[]";
        e.store.addMessage(conv, std::move(failed));

        model::Message reply;
        reply.ts = replyTs;
        reply.threadTs = rootTs;
        reply.user = e.store.me;
        reply.text = "reply delivery unknown";
        reply.delivery = model::DeliveryState::Uncertain;
        reply.sendId = "request-three";
        e.store.addMessage(conv, std::move(reply));
    }
    {
        Env e(false);
        REQUIRE(e.warm);
        const ConvRef conv = e.conv("C1");
        REQUIRE(conv != kNoConv);
        e.be->setActiveConversation(conv, 0);
        const model::Message *inflight = e.store.findMessage(conv, inflightTs);
        REQUIRE(inflight);
        CHECK(inflight->delivery == model::DeliveryState::Uncertain);
        CHECK(!inflight->pending);
        CHECK_STR(inflight->sendId, "request-one");
        const model::Message *failed = e.store.findMessage(conv, failedTs);
        REQUIRE(failed);
        CHECK(failed->delivery == model::DeliveryState::Failed);
        CHECK_STR(failed->sendError, "not_in_channel");
        CHECK_STR(failed->extra->sendBlocks, "[]");
        const model::Message *reply = e.store.findMessage(conv, replyTs);
        REQUIRE(reply);
        CHECK(reply->delivery == model::DeliveryState::Uncertain);
        CHECK(reply->threadTs == rootTs);
        CHECK_STR(reply->sendId, "request-three");
    }
}

TEST("slack cache: external connection state survives a warm start") {
    if (!haveServer())
        return;
    wipe();
    {
        Env e;
        REQUIRE(e.connect());
        REQUIRE(e.conv("C1") != kNoConv && e.conv("D1") != kNoConv);
        e.store.updateConversation(e.conv("C1"), [](model::Conversation &c) {
            c.extShared = true;
        });
        e.store.updateConversation(e.conv("D1"), [](model::Conversation &c) {
            c.extShared = false;
        });
    } // flush the roster, including both true and explicit false
    {
        Env e(false);
        REQUIRE(e.warm);
        CHECK(e.c("C1").extShared.value_or(false));
        CHECK(e.c("D1").extShared.has_value());
        CHECK_FALSE(e.c("D1").extShared.value_or(true));
    }
}

TEST("slack cache: a presence flip doesn't re-serialise users.json; a profile change does") {
    if (!haveServer())
        return;
    wipe();
    // The slow cadence shortened before connecting: a read cursor moving
    // while connecting would otherwise start a 60 s timer the profile
    // change below then waits for.
    cache::WorkspaceCache::setSlowDelayForTest(2500);
    Env e;
    // Mira's presence is ours to flip: the sweep stops asking after a failure.
    set(R"({"users.getPresence?user=UMIRA": {"ok": false, "error": "internal_error"}})");
    REQUIRE(e.connect());
    const std::string path = file::join(cacheDir(), "users.json");
    REQUIRE(pumpUntil([&] { return file::exists(path); }, 5000));
    fakeslack::pumpFor(3000); // the first presence round and the slow-cadence writes settle
    std::string before;
    REQUIRE(file::readAll(path, &before));
    const model::UserRef mira = e.store.findUser("UMIRA");
    REQUIRE(mira != model::kNoUser);

    // Presence only, waited past the 1 s write throttle: no write.
    e.store.user(mira).active = !e.store.user(mira).active;
    e.store.usersChanged();
    fakeslack::pumpFor(1500);
    std::string after;
    REQUIRE(file::readAll(path, &after));
    CHECK(after == before);

    // A profile change waits for the slow cadence (shortened above), not
    // the 1 s throttle; then it is written (with the presence it carries).
    e.store.user(mira).displayName = "Mira O.";
    e.store.usersChanged();
    fakeslack::pumpFor(1500);
    REQUIRE(file::readAll(path, &after));
    CHECK(after == before);
    REQUIRE(pumpUntil(
        [&] {
            std::string now;
            return file::readAll(path, &now) && now != before;
        },
        5000
    ));
    cache::WorkspaceCache::setSlowDelayForTest(0);
    std::string profile;
    REQUIRE(file::readAll(path, &profile));
    CHECK(profile.find("Mira O.") != std::string::npos);

    // Quitting saves the last presence: the next start's dots.
    e.store.user(mira).active = !e.store.user(mira).active;
    e.store.usersChanged();
    e.be.reset();
    std::string closed;
    REQUIRE(file::readAll(path, &closed));
    CHECK(closed != profile);
}

TEST("slack cache: a cached run the head page doesn't reach is replaced, not left with a hole") {
    if (!haveServer())
        return;
    coldStart();
    ctl("POST", "/_ctl/reset");
    set(kWorkspace);
    // Many messages since: the head page starts after the cached ones.
    set(
        R"({"conversations.history": {"ok": true, "has_more": true, "messages": [
              {"type": "message", "ts": "1700000200.000000", "user": "UMIRA", "text": "new 2"},
              {"type": "message", "ts": "1700000100.000000", "user": "UMIRA", "text": "new 1"}]}})"
    );
    Env e(false);
    REQUIRE(e.warm);
    e.be->setActiveConversation(e.conv("C1"), 0);
    const model::Conversation &general = e.c("C1");
    REQUIRE(general.messages.size() == 3);
    REQUIRE(pumpUntil([&] { return general.messages.size() == 2; }, 3000));
    CHECK_STR(general.messages[0].text, "new 1");
    CHECK(general.hasMoreBefore); // paging continues from the head page down
}

TEST("permalinks: an old broadcast cannot skip channel history in either response order") {
    if (!haveServer())
        return;
    for (bool threadFirst : {false, true}) {
        coldStart();
        Env e;
        REQUIRE(e.warm);
        fakeslack::Hold head("head");
        set(R"({
            "conversations.history":{"__hold":"head","ok":true,"has_more":true,"messages":[
                {"ts":"1700000200.000000","user":"UME","text":"New head"}]},
            "conversations.history?latest=1700000200.000000":{"ok":true,"has_more":true,"messages":[
                {"ts":"1700000150.000000","user":"UME","text":"Between"},
                {"ts":"1700000100.000000","thread_ts":"1700000002.000000",
                 "subtype":"thread_broadcast","user":"UMIRA","text":"Shared"}]},
            "conversations.replies":{"ok":true,"messages":[
                {"ts":"1700000002.000000","user":"UME","text":"second","reply_count":1},
                {"ts":"1700000100.000000","thread_ts":"1700000002.000000",
                 "subtype":"thread_broadcast","user":"UMIRA","text":"Shared"}]}
        })");
        const ConvRef c     = e.conv("C1");
        const Ts      root  = model::parseTs("1700000002.000000");
        const Ts      reply = model::parseTs("1700000100.000000");
        e.be->setActiveConversation(c, root);
        const auto &channel = e.c("C1");
        REQUIRE(channel.refreshingHead);
        REQUIRE(pumpUntil([] { return fakeslack::Log().count("conversations.history") > 0; }));
        const auto releaseHead = [&] {
            head.releaseNow();
            return pumpUntil([&] { return !channel.refreshingHead; });
        };
        if (!threadFirst)
            REQUIRE(releaseHead());
        bool loaded = false;
        e.be->loadThread(c, root, [&](bool ok, const std::string &) { loaded = ok; });
        REQUIRE(pumpUntil([&] { return loaded; }));
        if (threadFirst)
            REQUIRE(releaseHead());
        REQUIRE(e.store.findMessage(c, root));
        REQUIRE(e.store.threadTimeline(c, root).size() == 1);
        CHECK(e.store.threadTimeline(c, root).front()->ts == reply);
        REQUIRE(!channel.messages.empty() && channel.hasMoreBefore);
        REQUIRE(channel.messages.front().ts == model::parseTs("1700000200.000000"));

        // Page from the same boundary that the message list uses.
        loaded = false;
        e.be->loadHistory(c, channel.messages.front().ts, [&](bool ok, const std::string &) {
            loaded = ok;
        });
        REQUIRE(pumpUntil([&] { return loaded; }));
        CHECK(e.store.indexOf(c, model::parseTs("1700000150.000000")) != SIZE_MAX);
        CHECK(e.store.indexOf(c, reply) != SIZE_MAX);
        CHECK(e.store.threadTimeline(c, root).size() == 1);
    }
}

TEST("permalinks: a late channel head cannot delete a loaded thread outside the page") {
    if (!haveServer())
        return;
    coldStart();
    Env e;
    REQUIRE(e.warm);
    fakeslack::Hold head("head");
    set(R"({
        "conversations.history":{"__hold":"head","ok":true,"has_more":true,"messages":[
            {"ts":"1700000200.000000","user":"UME","text":"New head"}]},
        "conversations.replies":{"ok":true,"messages":[
            {"ts":"1700000002.000000","user":"UME","text":"second","reply_count":1},
            {"ts":"1700000199.000001","user":"UMIRA","thread_ts":"1700000002.000000","text":"Linked"}]}
    })");
    const ConvRef c     = e.conv("C1");
    const Ts      root  = model::parseTs("1700000002.000000");
    const Ts      reply = model::parseTs("1700000199.000001");
    e.be->setActiveConversation(c, 0);
    REQUIRE(e.store.indexOf(c, root) != SIZE_MAX);
    e.be->setActiveConversation(c, root);
    bool loaded = false;
    e.be->loadThread(c, root, [&](bool ok, const std::string &) { loaded = ok; });
    REQUIRE(pumpUntil([&] {
        return loaded && fakeslack::Log().count("conversations.history") > 0;
    }));
    REQUIRE(e.store.findMessage(c, reply));
    head.releaseNow();
    REQUIRE(pumpUntil([&] { return e.c("C1").messages.size() == 1; }));
    CHECK_STR(e.c("C1").messages.front().text, "New head");
    CHECK(e.c("C1").hasMoreBefore);
    CHECK(e.store.indexOf(c, root) == SIZE_MAX);
    CHECK(e.store.findMessage(c, root));
    CHECK(e.store.findMessage(c, reply));
}

TEST("slack cache: reminder previews persist, so a restart doesn't fetch them again") {
    if (!haveServer())
        return;
    wipe();
    const Ts ts = model::parseTs("1800000000.000100");
    {
        Env e;
        set(R"({"saved.list": {"ok": true, "saved_items": [
                  {"item_type": "message", "item_id": "C1", "ts": "1800000000.000100",
                   "date_due": 0, "date_created": 1}]},
                "conversations.replies?ts=1800000000.000100": {"ok": true, "messages": [
                  {"type": "message", "ts": "1800000000.000100", "user": "UMIRA",
                   "text": "the report <@UME>"}]}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(pumpUntil([&] { return e.store.findSaved(c, ts) != nullptr; }, 5000));
        // What the Saved page does for a card it has no preview for.
        bool loaded = false;
        e.be->loadMessage(c, ts, [&](bool ok, model::Message m) {
            e.store.setSavedPreview(c, ts, ok ? &m : nullptr);
            loaded = true;
        });
        REQUIRE(pumpUntil([&] { return loaded; }));
        REQUIRE(e.store.findSaved(c, ts)->previewed);
    }
    Env e(false);
    REQUIRE(e.warm);
    // Before any answer: the item, with what its message said.
    const model::Store::SavedItem *it = e.store.findSaved(e.conv("C1"), ts);
    REQUIRE(it);
    CHECK(it->previewed);
    CHECK_STR(it->text, "the report <@UME>");
    CHECK(it->author == e.store.findUser("UMIRA"));
    CHECK(it->thread == 0);
}

TEST("slack cache: user groups have a file of their own") {
    if (!haveServer())
        return;
    coldStart();
    const std::string dir    = cacheDir();
    const std::string groups = file::join(dir, "usergroups.json");
    const std::string meta   = file::join(dir, "meta.json");
    std::string       text;
    REQUIRE(file::readAll(groups, &text));
    CHECK(text.find("\"S1\"") != std::string::npos);
    REQUIRE(file::readAll(meta, &text));
    CHECK(text.find("\"ug\"") == std::string::npos);
    {
        Env e(false);
        REQUIRE(e.warm);
        CHECK(e.store.findUsergroup("S1") != nullptr);
        // A reminder is app-local: meta.json follows it.
        e.store.setReminderAt(e.conv("C1"), model::parseTs("1700000002.000000"), 1900000000);
        REQUIRE(pumpUntil(
            [&] {
                return file::readAll(meta, &text) && text.find("1900000000") != std::string::npos;
            },
            3000
        ));
    }
    Env again(false);
    REQUIRE(again.warm);
    CHECK(again.store.findUsergroup("S1") != nullptr);
    CHECK(
        again.store.reminderAt(again.conv("C1"), model::parseTs("1700000002.000000")) == 1900000000
    );
}

TEST("slack cache: a roster record is written when it changed, not for every Meta") {
    if (!haveServer())
        return;
    coldStart();
    const std::string roster = file::join(cacheDir(), "roster.json");
    Env               e(false);
    REQUIRE(e.warm);
    // A Meta that roster.json doesn't hold (a huddle) leaves it as it is.
    e.store.updateConversation(e.conv("C1"), [](model::Conversation &x) { x.huddleActive = true; });
    fakeslack::pumpFor(1500);
    std::string before;
    REQUIRE(file::readAll(roster, &before));
    // One it does (a local name) is written.
    e.store.updateConversation(e.conv("C1"), [](model::Conversation &x) {
        x.localName = "General (renamed here)";
    });
    REQUIRE(pumpUntil(
        [&] {
            std::string now;
            return file::readAll(roster, &now) &&
                   now.find("General (renamed here)") != std::string::npos;
        },
        3000
    ));
    // And it still reads back.
    e.be.reset();
    Env warm(false);
    REQUIRE(warm.warm);
    CHECK_STR(warm.c("C1").localName, "General (renamed here)");
    CHECK_STR(warm.c("C1").topic, "Company news");
}

TEST("slack cache: read cursors and badges wait for the slow cadence, or a flush") {
    wipe();
    const std::string roster = file::join(cacheDir(), "roster.json");
    const auto        read   = [&] {
        std::string text;
        file::readAll(roster, &text);
        return text;
    };
    {
        model::Store          s;
        cache::WorkspaceCache wc(app(), s, cacheDir());
        REQUIRE(!wc.load(nullptr)); // cold: observing from here
        model::Conversation c;
        c.id     = "C1";
        c.name   = "general";
        c.member = true;
        s.addConversation(std::move(c));
        wc.flush();
        model::waitBackground(); // the worker's write landed
        const std::string before = read();
        REQUIRE(before.find("general") != std::string::npos);

        // What every new message moves: not on the 1 s throttle.
        const ConvRef ref = s.findConversation("C1");
        s.updateConversation(ref, [](model::Conversation &x) {
            x.latest = model::parseTs("1700000005.000000");
            x.unread = 3;
        });
        fakeslack::pumpFor(1500);
        model::waitBackground();
        CHECK(read() == before);
        // A record change is (and takes the cursors along).
        s.updateConversation(ref, [](model::Conversation &x) { x.topic = "News"; });
        REQUIRE(pumpUntil([&] { return read().find("News") != std::string::npos; }, 3000));

        // The slow cadence writes cursors by themselves too.
        cache::WorkspaceCache::setSlowDelayForTest(300);
        const std::string topic = read();
        s.updateConversation(ref, [](model::Conversation &x) { x.mentions = 2; });
        REQUIRE(pumpUntil([&] { return read() != topic; }, 3000));
        cache::WorkspaceCache::setSlowDelayForTest(0);

        // And close() writes what is pending, itself.
        s.updateConversation(ref, [](model::Conversation &x) { x.unread = 4; });
    }
    model::Store          s;
    cache::WorkspaceCache wc(app(), s, cacheDir());
    REQUIRE(wc.load(nullptr));
    const model::Conversation &c = s.conversation(s.findConversation("C1"));
    CHECK_STR(c.topic, "News");
    CHECK(c.unread == 4);
    CHECK(c.mentions == 2);
    CHECK(c.latest == model::parseTs("1700000005.000000"));
    wc.close(false);
    wipe();
}

TEST("slack cache: user groups keep whether I am in them, not their members") {
    wipe();
    const std::string dir    = cacheDir();
    const std::string groups = file::join(dir, "usergroups.json");
    const auto        put    = [&](const char *name, const char *text) {
        REQUIRE(file::writeAtomic(file::join(dir, name), text));
    };
    // A cache from before: members, not the bit.
    put("roster.json", R"({"v":1,"c":[["C1","general"]]})");
    put("meta.json", R"({"v":1,"me":"UME","groups":["S7"]})");
    put("usergroups.json",
        R"({"v":1,"g":[["S7","eng","Eng",["UX","UME"]],["S8","ops","Ops",["UX"]]]})");
    {
        model::Store          s;
        cache::WorkspaceCache wc(app(), s, dir);
        REQUIRE(wc.load(nullptr));
        REQUIRE(s.myGroups.size() == 1);
        CHECK_STR(s.myGroups[0], "S7");
        REQUIRE(s.findUsergroup("S7"));
        CHECK(s.findUsergroup("S7")->mine);
        CHECK(s.findUsergroup("S7")->users.empty());
        CHECK(!s.findUsergroup("S8")->mine);
        s.setUsergroups(s.usergroups()); // a reload: written in the new form
    }
    std::string text;
    REQUIRE(file::readAll(groups, &text));
    CHECK(text.find("\"UX\"") == std::string::npos);
    CHECK(text.find("\"eng\"") != std::string::npos);
    {
        model::Store          s;
        cache::WorkspaceCache wc(app(), s, dir);
        REQUIRE(wc.load(nullptr));
        REQUIRE(s.myGroups.size() == 1);
        CHECK_STR(s.myGroups[0], "S7");
        CHECK_STR(s.findUsergroup("S8")->handle, "ops");
    }
    // Junk records read as nothing, never a crash.
    put("usergroups.json", R"({"v":1,"g":[[1,2,3,4,5],7,[]]})");
    {
        model::Store          s;
        cache::WorkspaceCache wc(app(), s, dir);
        REQUIRE(wc.load(nullptr));
        CHECK(s.usergroups().empty()); // meta.json's own list stays
        wc.close(false);
    }
    wipe();
}

TEST("slack cache: the Settings walks run on a worker") {
    if (!haveServer())
        return;
    coldStart();
    int64_t bytes = -1;
    cache::WorkspaceCache::diskBytesAsync(app(), [&](int64_t n) { bytes = n; });
    REQUIRE(pumpUntil([&] { return bytes >= 0; }, 3000));
    CHECK(bytes == cache::WorkspaceCache::diskBytes(app()));
    CHECK(bytes > 0);
    bool cleared = false;
    {
        Env e(false);
        REQUIRE(e.warm);
        cache::WorkspaceCache::clearAllAsync(app(), [&] { cleared = true; });
        REQUIRE(pumpUntil([&] { return cleared; }, 3000));
        e.store.updateConversation(e.conv("C1"), [](model::Conversation &x) { x.localName = "x"; });
    } // an open cache writes nothing after the clear
    CHECK(!file::exists(cacheDir()));
}

TEST("slack cache: sign-out and Clear cache wipe it; an open cache then writes nothing") {
    if (!haveServer())
        return;
    coldStart();
    const std::string dir = cacheDir();
    REQUIRE(file::exists(file::join(dir, "roster.json")));
    CHECK(cache::WorkspaceCache::diskBytes(app()) > 0);
    wipe(); // the accounts controller's sign-out
    CHECK(!file::exists(dir));
    CHECK(cache::WorkspaceCache::diskBytes(app()) == 0);

    coldStart();
    {
        Env e(false);
        REQUIRE(e.warm);
        cache::WorkspaceCache::clearAll(app()); // Settings → Clear cache
        CHECK(!file::exists(dir));
        e.store.updateConversation(e.conv("C1"), [](model::Conversation &x) { x.localName = "x"; });
        e.be->setActiveConversation(e.conv("D1"), 0);
    } // destroyed: would write now
    CHECK(!file::exists(dir));
    Env cold(false);
    CHECK(!cold.warm); // the next start is a cold one
}

TEST("slack cache: damaged or foreign files are ignored safely") {
    if (!haveServer())
        return;
    const std::string dir = cacheDir();
    const auto        put = [&](const char *name, const char *text) {
        REQUIRE(file::writeAtomic(file::join(dir, name), text));
    };
    wipe();
    put("roster.json", "{\"v\":1,\"c\":[[\"C1\",\"gen");
    {
        Env e(false);
        CHECK(!e.warm);
        CHECK(e.store.conversationCount() == 0);
    }
    wipe();
    put("roster.json", "{\"v\":99,\"c\":[[\"C1\",\"general\"]]}");
    {
        Env e(false);
        CHECK(!e.warm);
    }
    // A usable roster with odd values, everything else broken.
    wipe();
    put("roster.json",
        "{\"v\":1,\"c\":[[\"C1\",\"general\",\"\",77,\"\",{},\"x\",1,1,1,1,1,"
        "200],[],[\"\"],7,\"nope\"]}");
    put("users.json", "garbage");
    put("meta.json", "{\"v\":1,\"me\":5,\"muted\":[[\"CX\",1],7],\"rem\":{\"a\":1}}");
    put("emoji.json", "{\"v\":1,\"e\":[1,2]}");
    put("messages/C1.json", "{\"v\":1,\"m\":[[0],[\"bad\"],[1700000001000000,1,2,3,4,5,6,7,8,9]]}");
    {
        Env e(false);
        REQUIRE(e.warm);
        REQUIRE(e.store.conversationCount() == 1);
        const model::Conversation &c = e.c("C1");
        CHECK(c.kind == model::ConvKind::Channel);      // 77 is no kind
        CHECK(c.notify == model::NotifyLevel::Default); // nor is 200 a level
        CHECK(e.store.me == model::kNoUser);
        e.be->setActiveConversation(e.conv("C1"), 0);
        // Only the record with a real ts survives; the junk fields default.
        REQUIRE(c.messages.size() == 1);
        CHECK(!c.messages[0].isReply());
    }
    wipe();
}

TEST("slack cache: both names and Slack's Names answer show before the network does") {
    if (!haveServer())
        return;
    wipe();
    ctl("POST", "/_ctl/reset");
    set(kWorkspace);
    set(R"({"users.list": {"ok": true, "members": [
              {"id": "UME", "name": "me", "profile": {"real_name": "Me Myself"}},
              {"id": "UMIRA", "name": "mira",
               "profile": {"real_name": "Mira Okafor", "display_name": "Mira"}}],
            "response_metadata": {"next_cursor": ""}},
            "users.prefs.get": {"ok": true, "prefs": {"display_real_names_override": -1}}})");
    {
        Env e(false);
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] { return !e.store.realNames(); }, 3000));
        CHECK_STR(e.store.displayName(e.conv("D1")), "Mira");
    }
    // Next start, Slack slow to answer: display names from the first frame.
    set(R"({"auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "__delay": 0.6}})");
    Env e(false);
    REQUIRE(e.warm);
    CHECK(!e.store.realNames());
    const model::User &mira = e.store.user(e.store.findUser("UMIRA"));
    CHECK_STR(mira.realName, "Mira Okafor");
    CHECK_STR(mira.profileName, "Mira");
    CHECK_STR(e.store.displayName(e.conv("D1")), "Mira");
    // Full names chosen here: the cached names re-resolve.
    e.be->setNamesMode(model::Backend::NamesMode::Full);
    CHECK_STR(e.store.displayName(e.conv("D1")), "Mira Okafor");
    wipe();
}

TEST("slack cache: mutes set here before Slack's list was read stay, and only here") {
    if (!haveServer())
        return;
    wipe();
    ctl("POST", "/_ctl/reset");
    set(kWorkspace);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {}}})");
    {
        Env e(false);
        REQUIRE(e.connect());
        // What a build without the sync kept: a mute Slack never heard of.
        e.store.updateConversation(e.conv("C1"), [](model::Conversation &c) { c.muted = true; });
    }
    // The first start that reads Slack's list (D1 muted there): the old
    // mute stays, and nothing is written to Slack for it.
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "D1"}},
            "users.prefs.set": {"ok": true}})");
    {
        Env e(false);
        REQUIRE(e.warm);
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] { return e.c("D1").muted; }, 3000));
        CHECK(e.c("C1").muted);
        CHECK(count("users.prefs.set") == 0);
    }
    // Next start: still kept (meta.json), and an unmute here retires it with
    // no write either (Slack's list never had it).
    {
        Env e(false);
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] { return e.c("D1").muted; }, 3000));
        CHECK(e.c("C1").muted);
        const int gets = count("users.prefs.get");
        e.be->setMuted(e.conv("C1"), false);
        // The unmute's read (another of the connect's own may land too).
        REQUIRE(pumpUntil([&] { return count("users.prefs.get") > gets; }, 5000));
        fakeslack::pumpFor(150);
        CHECK(!e.c("C1").muted);
        CHECK(count("users.prefs.set") == 0);
    }
    // Gone for good; Slack's unmute of D1 now shows too.
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": ""}}})");
    {
        Env e(false);
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] { return !e.c("D1").muted; }, 3000));
        CHECK(!e.c("C1").muted);
    }
    wipe();
}

TEST("slack cache: unmuting a local-only mute holds even when Slack refuses the batch") {
    if (!haveServer())
        return;
    wipe();
    ctl("POST", "/_ctl/reset");
    set(kWorkspace);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {}}})");
    {
        Env e(false);
        REQUIRE(e.connect());
        e.store.updateConversation(e.conv("C1"), [](model::Conversation &c) { c.muted = true; });
    }
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "D1"}},
            "users.prefs.set": {"ok": false, "error": "invalid_prefs"}})");
    Env e(false);
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.c("D1").muted; }, 3000));
    REQUIRE(e.c("C1").muted); // local-only
    // A first cycle out (D1), then C1's unmute in one batch with a real
    // change (D1 again), which Slack refuses.
    e.be->setMuted(e.conv("D1"), false);
    e.be->setMuted(e.conv("D1"), true);
    e.be->setMuted(e.conv("D1"), false);
    e.be->setMuted(e.conv("C1"), false);
    REQUIRE(pumpUntil([&] { return count("users.prefs.set") == 2; }, 5000));
    fakeslack::pumpFor(200);
    CHECK(e.c("D1").muted);  // Slack refused: its list stands
    CHECK(!e.c("C1").muted); // never needed Slack
    wipe();
}

TEST("slack cache: a users.list under a day old stands in; a warm start lists no users") {
    if (!haveServer())
        return;
    coldStart();
    ctl("POST", "/_ctl/reset");
    set(kWorkspace);
    // A DM with someone the cached list never had.
    set(R"({"users.conversations": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
              {"id": "D1", "is_im": true, "user": "UMIRA"},
              {"id": "D2", "is_im": true, "user": "UNEW"}],
            "response_metadata": {"next_cursor": ""}},
            "users.info?user=UNEW": {"ok": true, "user": {"id": "UNEW", "name": "new",
                                     "profile": {"real_name": "New Hire"}}}})");
    Env e(false);
    REQUIRE(e.warm);
    REQUIRE(e.connect());
    CHECK_STR(e.store.user(e.store.findUser("UMIRA")).realName, "Mira Okafor");
    // Looked up alone, without waiting for a whole users.list.
    REQUIRE(pumpUntil([&] { return !e.store.user(e.c("D2").dmUser).placeholder; }, 3000));
    CHECK_STR(e.store.displayName(e.conv("D2")), "New Hire");
    CHECK(count("users.list") == 0);
    wipe();
}

// Slack's listings still carry a closed IM: the close is ours to remember.
TEST("slack cache: a DM closed here stays closed across restarts until something newer comes") {
    if (!haveServer())
        return;
    wipe();
    {
        Env e;
        set(R"({"conversations.close": {"ok": true}})");
        REQUIRE(e.connect());
        REQUIRE(e.c("D1").member);
        e.be->leave(e.conv("D1"));
        REQUIRE(pumpUntil([&] { return count("conversations.close") == 1; }));
    }
    {
        Env e(false); // users.conversations still lists D1
        REQUIRE(e.warm);
        REQUIRE(e.connect());
        CHECK_FALSE(e.c("D1").member);
    }
    // A message came while away: the listing's latest is past the close.
    set(R"({"users.conversations": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
              {"id": "D1", "is_im": true, "user": "UMIRA", "latest": "4000000000.000100"}],
            "response_metadata": {"next_cursor": ""}}})");
    {
        Env e(false);
        REQUIRE(e.connect());
        CHECK(e.c("D1").member);
    }
    set(kWorkspace); // no latest again: reopened, it isn't closed again
    set(R"({"client.counts": {"ok": true, "channels": [], "mpims": [], "ims": []}})");
    {
        Env e(false);
        REQUIRE(e.connect());
        CHECK(e.c("D1").member);
        // Closed again; client.counts then shows a newer message: open at once.
        e.be->leave(e.conv("D1"));
        REQUIRE(pumpUntil([&] { return count("conversations.close") == 2; }));
        CHECK_FALSE(e.c("D1").member);
        set(R"({"client.counts": {"ok": true, "channels": [], "mpims": [], "ims": [
                  {"id": "D1", "latest": "4000000000.000200", "dm_count": 1}]}})");
        REQUIRE(pumpUntil([&] { return e.c("D1").member; }, 5000));
    }
    {
        Env e(false); // ...and stays open across a restart
        REQUIRE(e.connect());
        CHECK(e.c("D1").member);
    }
    wipe();
}

// Slack refused the close: the DM is back and nothing is remembered.
TEST("slack cache: a refused close is forgotten") {
    if (!haveServer())
        return;
    wipe();
    {
        Env e;
        set(R"({"conversations.close": {"ok": false, "error": "not_allowed"}})");
        REQUIRE(e.connect());
        e.be->leave(e.conv("D1"));
        REQUIRE(pumpUntil([&] { return count("conversations.close") >= 1 && e.c("D1").member; }));
    }
    Env e(false);
    REQUIRE(e.connect());
    CHECK(e.c("D1").member);
    wipe();
}

TEST("slack read: connect is done once the conversations are in, users may follow") {
    if (!haveServer())
        return;
    wipe();
    ctl("POST", "/_ctl/reset");
    set(kWorkspace);
    set(R"({"users.list": {"ok": true, "members": [
              {"id": "UMIRA", "name": "mira", "profile": {"real_name": "Mira Okafor"}}],
            "response_metadata": {"next_cursor": ""}, "__delay": 0.8}})");
    Env  e(false);
    bool called = false, ok = false;
    e.be->connect([&](bool o, const std::string &) {
        called = true;
        ok     = o;
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK(ok);
    CHECK(e.be->connecting()); // users.list is still on its way
    REQUIRE(e.conv("D1") != kNoConv);
    CHECK(e.store.user(e.c("D1").dmUser).placeholder);
    REQUIRE(pumpUntil([&] { return !e.be->connecting(); }, 5000));
    CHECK_STR(e.store.displayName(e.conv("D1")), "Mira Okafor");
    wipe();
}

TEST("slack cache: an empty cached conversation with more=false restores that state") {
    wipe();
    {
        model::Store          s;
        cache::WorkspaceCache wc(app(), s, cacheDir());
        REQUIRE(!wc.load(nullptr));
        model::Conversation c;
        c.id     = "C1";
        c.name   = "general";
        c.member = true;
        s.addConversation(std::move(c));
        wc.flush();
        model::waitBackground();
        wc.close(false);
    }
    const std::string msgPath = file::join(cacheDir(), "messages/C1.json");
    REQUIRE(file::writeAtomic(msgPath, R"({"v":1,"more":false,"m":[],"r":[]})"));
    {
        model::Store          s;
        cache::WorkspaceCache wc(app(), s, cacheDir());
        REQUIRE(wc.load(nullptr));
        const ConvRef c = s.findConversation("C1");
        REQUIRE(c != kNoConv);
        CHECK(s.conversation(c).hasMoreBefore);
        wc.loadMessages(c);
        CHECK_FALSE(s.conversation(c).hasMoreBefore);
        wc.close(false);
    }
    wipe();
}

TEST("slack cache: an opened empty conversation persists and stays empty") {
    if (!haveServer())
        return;
    wipe();
    {
        Env e;
        set(R"({"conversations.history": {"ok": true, "has_more": false, "messages": []}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        e.be->setActiveConversation(c, 0);
        bool done = false;
        e.be->loadHistory(c, 0, [&](bool, const std::string &) { done = true; });
        REQUIRE(pumpUntil([&] { return done; }));
        CHECK(!e.c("C1").hasMoreBefore);
    }
    const std::string msgPath = file::join(cacheDir(), "messages/C1.json");
    REQUIRE(file::exists(msgPath));
    {
        Env again(false);
        REQUIRE(again.warm);
        const ConvRef c = again.conv("C1");
        REQUIRE(c != kNoConv);
        again.be->setActiveConversation(c, 0);
        CHECK(!again.c("C1").hasMoreBefore);
    }
    wipe();
}

TEST("slack cache: optimistic saved items and reminders persist before saved.list refreshes") {
    if (!haveServer())
        return;
    wipe();
    const Ts      bookmark = model::parseTs("1700000001.000000");
    const Ts      reminder = model::parseTs("1700000002.000000");
    const int64_t due      = base::nowSecs() + 3600;
    {
        Env e;
        set(R"({"saved.list": {"ok": true, "saved_items": []}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        e.be->setSaved(c, bookmark, true);
        e.be->setReminder(c, reminder, due);
        REQUIRE(e.store.findSaved(c, bookmark));
        REQUIRE(e.store.findSaved(c, reminder));
        CHECK(e.store.findSaved(c, reminder)->due == due);
        REQUIRE(pumpUntil([&] { return count("saved.add") >= 2; }));
        fakeslack::pumpFor(100);
        CHECK(e.store.savedList().size() == 2);
    }
    {
        Env again(false);
        REQUIRE(again.warm);
        const ConvRef c = again.conv("C1");
        REQUIRE(c != kNoConv);
        const model::Store::SavedItem *bm = again.store.findSaved(c, bookmark);
        REQUIRE(bm);
        CHECK(bm->due == 0);
        CHECK(bm->savedAt > 0);
        CHECK(!bm->fired);
        const model::Store::SavedItem *rm = again.store.findSaved(c, reminder);
        REQUIRE(rm);
        CHECK(rm->due == due);
        CHECK(again.store.reminderAt(c, reminder) == due);
        CHECK(!rm->fired);
    }
    wipe();
}

TEST("slack cache: optimistic saved items survive the first saved.list after a warm start") {
    if (!haveServer())
        return;
    wipe();
    const Ts      confirmed = model::parseTs("1800000000.000100");
    const Ts      bookmark  = model::parseTs("1700000001.000000");
    const Ts      reminder  = model::parseTs("1700000002.000000");
    const int64_t duePast   = base::nowSecs() - 1;
    {
        Env e;
        set(R"({"saved.list": {"ok": true, "saved_items": [
                  {"item_type": "message", "item_id": "C1", "ts": "1800000000.000100",
                   "date_due": 0, "date_created": 1}]}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        REQUIRE(pumpUntil([&] { return e.store.findSaved(c, confirmed) != nullptr; }, 5000));
        bool loaded = false;
        e.be->loadHistory(c, 0, [&](bool, const std::string &) { loaded = true; });
        REQUIRE(pumpUntil([&] { return loaded; }));
        e.be->setSaved(c, bookmark, true);
        e.be->setReminder(c, reminder, duePast);
        REQUIRE(e.store.findSaved(c, bookmark));
        REQUIRE(e.store.findSaved(c, reminder));
        REQUIRE(pumpUntil([&] { return count("saved.add") >= 2; }));
        REQUIRE(pumpUntil([&] {
            const auto *it = e.store.findSaved(c, reminder);
            return it && it->fired;
        }, 3000));
        CHECK(!e.due.empty());
        fakeslack::pumpFor(100);
        CHECK(e.store.savedList().size() == 3);
    }
    {
        Env again(false);
        REQUIRE(again.warm);
        const ConvRef c = again.conv("C1");
        REQUIRE(c != kNoConv);
        const auto *bm = again.store.findSaved(c, bookmark);
        REQUIRE(bm);
        CHECK(bm->due == 0);
        const auto *rm = again.store.findSaved(c, reminder);
        REQUIRE(rm);
        CHECK(rm->fired);
        CHECK(again.store.findSaved(c, confirmed) != nullptr);
        // First saved.list after the warm start lacks both optimistic items
        // and updates the server-confirmed item authoritatively.
        const int before = count("saved.list");
        set(R"({"saved.list": {"ok": true, "saved_items": [
                  {"item_type": "message", "item_id": "C1", "ts": "1800000000.000100",
                   "date_due": 1900000000, "date_created": 2}]}})");
        REQUIRE(again.connect());
        REQUIRE(pumpUntil(
            [&] {
                const auto *it = again.store.findSaved(c, confirmed);
                return count("saved.list") > before && it && it->due == 1900000000;
            },
            5000
        ));
        fakeslack::pumpFor(150);
        bm = again.store.findSaved(c, bookmark);
        REQUIRE(bm);
        CHECK(bm->due == 0);
        rm = again.store.findSaved(c, reminder);
        REQUIRE(rm);
        CHECK(rm->fired);
        CHECK(again.store.reminderAt(c, reminder) == duePast);
        CHECK(again.due.empty());
    }
    {
        Env third(false);
        REQUIRE(third.warm);
        const ConvRef c = third.conv("C1");
        REQUIRE(c != kNoConv);
        const auto *bm = third.store.findSaved(c, bookmark);
        REQUIRE(bm);
        CHECK(bm->due == 0);
        const auto *rm = third.store.findSaved(c, reminder);
        REQUIRE(rm);
        CHECK(rm->fired);
    }
    wipe();
}

namespace {

// Remove one top-level key (with its array/object value) from compact JSON.
std::string dropJsonKey(std::string text, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\":";
    const size_t      pos    = text.find(needle);
    if (pos == std::string::npos)
        return text;
    size_t i     = pos + needle.size();
    int    depth = 0;
    bool   inStr = false, esc = false;
    size_t end = i;
    for (; i < text.size(); ++i) {
        const char ch = text[i];
        if (inStr) {
            if (esc)
                esc = false;
            else if (ch == '\\')
                esc = true;
            else if (ch == '"')
                inStr = false;
            continue;
        }
        if (ch == '"') {
            inStr = true;
            continue;
        }
        if (ch == '[' || ch == '{')
            ++depth;
        else if (ch == ']' || ch == '}') {
            --depth;
            if (depth == 0) {
                end = i + 1;
                break;
            }
        }
    }
    size_t start = pos, after = end;
    while (after < text.size() && (text[after] == ' ' || text[after] == '\n'))
        ++after;
    if (after < text.size() && text[after] == ',') {
        ++after;
        while (after < text.size() && (text[after] == ' ' || text[after] == '\n'))
            ++after;
    } else {
        while (start > 0 && (text[start - 1] == ' ' || text[start - 1] == '\n'))
            --start;
        if (start > 0 && text[start - 1] == ',')
            --start;
    }
    text.erase(start, after - start);
    return text;
}

} // namespace

TEST("slack cache: a legacy saved list is the baseline for saved.list reconciliation") {
    if (!haveServer())
        return;
    wipe();
    const Ts ts = model::parseTs("1800000000.000100");
    {
        Env e;
        set(R"({"saved.list": {"ok": true, "saved_items": [
                  {"item_type": "message", "item_id": "C1", "ts": "1800000000.000100",
                   "date_due": 0, "date_created": 1}]}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        REQUIRE(pumpUntil([&] { return e.store.findSaved(c, ts) != nullptr; }, 5000));
        fakeslack::pumpFor(100);
    }
    const std::string metaPath = file::join(cacheDir(), "meta.json");
    std::string       meta;
    REQUIRE(file::readAll(metaPath, &meta));
    REQUIRE(meta.find("\"savedServer\"") != std::string::npos);
    const std::string legacy = dropJsonKey(meta, "savedServer");
    REQUIRE(legacy.find("\"savedServer\"") == std::string::npos);
    REQUIRE(file::writeAtomic(metaPath, legacy));
    {
        Env again(false);
        REQUIRE(again.warm);
        const ConvRef c = again.conv("C1");
        REQUIRE(c != kNoConv);
        REQUIRE(again.store.findSaved(c, ts) != nullptr);
        const int before = count("saved.list");
        set(R"({"saved.list": {"ok": true, "saved_items": []}})");
        REQUIRE(again.connect());
        REQUIRE(pumpUntil([&] { return count("saved.list") > before; }, 5000));
        REQUIRE(pumpUntil([&] { return again.store.findSaved(c, ts) == nullptr; }, 5000));
        fakeslack::pumpFor(100);
        CHECK(again.store.findSaved(c, ts) == nullptr);
        CHECK(again.store.reminderAt(c, ts) == 0);
    }
    wipe();
}

TEST("slack cache: unsaving a server-listed item does not resurrect it") {
    if (!haveServer())
        return;
    wipe();
    const Ts ts = model::parseTs("1800000000.000100");
    {
        Env e;
        set(R"({"saved.list": {"ok": true, "saved_items": [
                  {"item_type": "message", "item_id": "C1", "ts": "1800000000.000100",
                   "date_due": 0, "date_created": 1}]}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(pumpUntil([&] { return e.store.findSaved(c, ts) != nullptr; }, 5000));
        e.be->setSaved(c, ts, false);
        CHECK(e.store.findSaved(c, ts) == nullptr);
        REQUIRE(pumpUntil([&] { return count("saved.delete") >= 1; }));
        fakeslack::pumpFor(100);
    }
    {
        Env again(false);
        REQUIRE(again.warm);
        const ConvRef c = again.conv("C1");
        REQUIRE(c != kNoConv);
        CHECK(again.store.findSaved(c, ts) == nullptr);
        CHECK(again.store.reminderAt(c, ts) == 0);
        // Even if the server still lists it on the first refresh after the
        // warm start, a locally unsaved item must not come back.
        const int before = count("saved.list");
        REQUIRE(again.connect());
        REQUIRE(pumpUntil([&] { return count("saved.list") > before; }, 5000));
        fakeslack::pumpFor(150);
        CHECK(again.store.findSaved(c, ts) == nullptr);
        CHECK(again.store.reminderAt(c, ts) == 0);
    }
    wipe();
}

TEST("slack cache: a rejected save rolls back and persists no ghost") {
    if (!haveServer())
        return;
    wipe();
    const Ts ts = model::parseTs("1700000002.000000");
    {
        Env e;
        set(R"({"saved.list": {"ok": true, "saved_items": []}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        bool loaded = false;
        e.be->loadHistory(c, 0, [&](bool, const std::string &) { loaded = true; });
        REQUIRE(pumpUntil([&] { return loaded; }));
        script("saved.add", R"([{"ok":false,"error":"not_allowed"}])");
        e.be->setReminder(c, ts, 1900000000);
        REQUIRE(e.store.findSaved(c, ts) != nullptr);
        REQUIRE(pumpUntil([&] { return e.store.findSaved(c, ts) == nullptr; }));
        CHECK(e.store.reminderAt(c, ts) == 0);
        REQUIRE(e.store.findMessage(c, ts));
        CHECK_FALSE(e.store.findMessage(c, ts)->saved);
    }
    {
        Env again(false);
        REQUIRE(again.warm);
        const ConvRef c = again.conv("C1");
        REQUIRE(c != kNoConv);
        CHECK(again.store.findSaved(c, ts) == nullptr);
        CHECK(again.store.reminderAt(c, ts) == 0);
    }
    wipe();
}

TEST("slack cache: a paused reminder stays unfired across a restart and fires once after resume") {
    if (!haveServer())
        return;
    wipe();
    const int64_t now = base::nowSecs();
    const std::string answers = str::concat(
        {R"({"saved.list": {"ok": true, "saved_items": [
            {"item_type": "message", "item_id": "C1", "ts": "1800000000.000100", "date_due": )",
         str::number(now - 1),
         R"(, "date_created": 1}]},
          "conversations.replies?ts=1800000000.000100": {"ok": true, "messages": [
            {"type": "message", "ts": "1800000000.000100", "user": "UMIRA",
             "text": "paused report"}]}})"}
    );
    const Ts ts = model::parseTs("1800000000.000100");
    {
        Env e;
        set(answers);
        e.reminderPaused = true;
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        REQUIRE(pumpUntil([&] { return e.reminderAttempts > 0; }, 3000));
        REQUIRE(pumpUntil([&] { return e.store.findSaved(c, ts) != nullptr; }, 3000));
        pumpFor(100);
        const model::Store::SavedItem *it = e.store.findSaved(c, ts);
        REQUIRE(it);
        CHECK(!it->fired);
        CHECK(it->due == now - 1);
        CHECK(e.due.empty());
    }
    {
        Env e;
        e.reminderPaused = true;
        REQUIRE(e.warm);
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        const model::Store::SavedItem *it = e.store.findSaved(c, ts);
        REQUIRE(it);
        CHECK(!it->fired);
        set(answers);
        e.reminderPaused = false;
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] { return e.due.size() == 1; }, 3000));
        CHECK(e.due[0].first == c);
        CHECK(e.due[0].second == ts);
        it = e.store.findSaved(c, ts);
        REQUIRE(it);
        CHECK(it->fired);
        pumpFor(150);
        CHECK(e.due.size() == 1);
    }
    {
        Env e(false);
        REQUIRE(e.warm);
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        const model::Store::SavedItem *it = e.store.findSaved(c, ts);
        REQUIRE(it);
        CHECK(it->fired);
    }
    wipe();
}

TEST("slack cache: a quietly fired overdue reminder stays fired after a restart") {
    if (!haveServer())
        return;
    wipe();
    const std::string dir = cacheDir();
    {
        model::Store          s;
        cache::WorkspaceCache wc(app(), s, dir);
        REQUIRE(!wc.load(nullptr));
        model::Conversation c;
        c.id     = "C1";
        c.name   = "general";
        c.member = true;
        s.addConversation(std::move(c));
        wc.flush();
        model::waitBackground();
        wc.close(false);
    }
    const Ts      ts  = model::parseTs("1800000000.000200");
    const int64_t due = base::nowSecs() - 8 * 86400;
    REQUIRE(file::writeAtomic(
        file::join(dir, "meta.json"),
        R"({"v":1,"me":"","last":"","groups":[],"muted":[],"rem":[],"hidden":[],"drafts":[],
            "x":{"saved":[["C1",)" +
            std::to_string(ts) + "," + std::to_string(due) + R"(,1,false]]}})"
    ));
    {
        Env e(false);
        REQUIRE(e.warm);
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        REQUIRE(pumpUntil(
            [&] {
                const model::Store::SavedItem *it = e.store.findSaved(c, ts);
                return it && it->fired;
            },
            3000
        ));
    }
    {
        Env again(false);
        REQUIRE(again.warm);
        const ConvRef c = again.conv("C1");
        REQUIRE(c != kNoConv);
        const model::Store::SavedItem *it = again.store.findSaved(c, ts);
        REQUIRE(it);
        CHECK(it->fired);
    }
    wipe();
}

TEST("slack cache: a reminder set here arms without waiting for saved.list") {
    if (!haveServer())
        return;
    wipe();
    {
        Env e;
        set(R"({"saved.list": {"ok": true, "saved_items": []}})");
        REQUIRE(e.connect());
        const ConvRef c = e.conv("C1");
        REQUIRE(c != kNoConv);
        bool loaded = false;
        e.be->loadHistory(c, 0, [&](bool, const std::string &) { loaded = true; });
        REQUIRE(pumpUntil([&] { return loaded; }));
        const Ts ts = model::parseTs("1700000003.000000");
        REQUIRE(e.store.findMessage(c, ts));
        e.be->setReminder(c, ts, base::nowSecs() - 1);
        REQUIRE(pumpUntil([&] { return !e.due.empty(); }, 3000));
        CHECK(e.due[0].first == c);
        CHECK(e.due[0].second == ts);
        const model::Store::SavedItem *it = e.store.findSaved(c, ts);
        REQUIRE(it);
        CHECK(it->fired);
    }
    wipe();
}

#endif

TEST("slack cache: failed file writes are retried on flush and close(true)") {
    plainWipe();
    const std::string dir      = plainCacheDir();
    const std::string metaPath = file::join(dir, "meta.json");
    const std::string msgPath  = file::join(dir, "messages/C1.json");
    {
        model::Store          s;
        cache::WorkspaceCache wc(plainApp(), s, dir);
        REQUIRE(!wc.load(nullptr));
        model::User me;
        me.id   = "UME";
        me.name = "me";
        s.me    = s.addUser(me);
        model::Conversation c;
        c.id     = "C1";
        c.name   = "general";
        c.member = true;
        const model::ConvRef ref = s.addConversation(std::move(c));
        s.setDraft(ref, 0, "first draft", {});
        wc.loadMessages(ref); // opens/tracks C1
        model::Message m;
        m.ts   = model::parseTs("1700000001.000000");
        m.user = s.me;
        m.text = "hello";
        std::vector<model::Message> page;
        page.push_back(std::move(m));
        s.addPage(ref, std::move(page));
        REQUIRE(file::makeDirs(metaPath));
        REQUIRE(file::makeDirs(msgPath));
        wc.flush();
        model::waitBackground();
        CHECK(file::isDir(metaPath));
        CHECK(file::isDir(msgPath));
        REQUIRE(file::remove(metaPath));
        wc.flush(); // no new dirty bits: the failed meta is retried
        model::waitBackground();
        std::string text;
        REQUIRE(file::readAll(metaPath, &text));
        CHECK(text.find("first draft") != std::string::npos);
        CHECK(file::isDir(msgPath)); // still blocked: kept for the next try
        REQUIRE(file::remove(msgPath));
        wc.close(true);
    }
    std::string text;
    REQUIRE(file::readAll(metaPath, &text));
    CHECK(text.find("first draft") != std::string::npos);
    REQUIRE(file::readAll(msgPath, &text));
    CHECK(text.find("hello") != std::string::npos);
    plainWipe();

    // Newer bytes for a path whose earlier write failed replace the failed ones.
    {
        model::Store          s;
        cache::WorkspaceCache wc(plainApp(), s, plainCacheDir());
        REQUIRE(!wc.load(nullptr));
        model::Conversation c;
        c.id     = "C1";
        c.name   = "general";
        c.member = true;
        const model::ConvRef ref = s.addConversation(std::move(c));
        s.setDraft(ref, 0, "stale-draft", {});
        REQUIRE(file::makeDirs(metaPath));
        wc.flush();
        model::waitBackground();
        REQUIRE(file::isDir(metaPath));
        s.setDraft(ref, 0, "fresh-draft", {});
        REQUIRE(file::remove(metaPath));
        wc.flush();
        model::waitBackground();
        std::string meta;
        REQUIRE(file::readAll(metaPath, &meta));
        CHECK(meta.find("fresh-draft") != std::string::npos);
        CHECK(meta.find("stale-draft") == std::string::npos);
        wc.close(false);
    }
    plainWipe();
}

TEST("slack cache: close(true) retries a failed final write once") {
    plainWipe();
    const std::string dir      = plainCacheDir();
    const std::string metaPath = file::join(dir, "meta.json");
    {
        model::Store          s;
        model::Conversation   c;
        c.id     = "C1";
        c.name   = "general";
        c.member = true;
        s.addConversation(std::move(c));
        cache::WorkspaceCache wc(plainApp(), s, dir);
        REQUIRE(!wc.load(nullptr)); // observe, then only meta is dirty
        wc.extrasChanged();
        struct ResetFailures {
            ~ResetFailures() { cache::WorkspaceCache::setFailWritesForTest(0); }
        } reset;
        cache::WorkspaceCache::setFailWritesForTest(1);
        wc.close(true);
    }
    model::waitBackground();
    std::string text;
    REQUIRE(file::readAll(metaPath, &text));
    CHECK(text.find("\"v\"") != std::string::npos);
    plainWipe();
}

TEST("slack cache: a stale failed write cannot overwrite newer bytes") {
    plainWipe();
    const std::string dir      = plainCacheDir();
    const std::string metaPath = file::join(dir, "meta.json");
    struct Gate {
        std::mutex              mutex;
        std::condition_variable cv;
        int                     calls     = 0;
        bool                    release1  = false;
        bool                    release2  = false;
        bool waitFor(int n, int ms = 5000) {
            std::unique_lock lock(mutex);
            return cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return calls >= n; });
        }
        void enter(std::string_view name) {
            if (name != "meta.json")
                return;
            std::unique_lock lock(mutex);
            const int        n = ++calls;
            cv.notify_all();
            if (n == 1)
                cv.wait(lock, [&] { return release1; });
            else if (n == 2)
                cv.wait(lock, [&] { return release2; });
        }
        void releaseFirst() {
            {
                std::lock_guard lock(mutex);
                release1 = true;
            }
            cv.notify_all();
        }
        void releaseSecond() {
            {
                std::lock_guard lock(mutex);
                release2 = true;
            }
            cv.notify_all();
        }
        void releaseAll() {
            {
                std::lock_guard lock(mutex);
                release1 = release2 = true;
            }
            cv.notify_all();
        }
    };
    auto gate = std::make_shared<Gate>();
    model::Store          s;
    cache::WorkspaceCache wc(plainApp(), s, dir);
    struct Cleanup {
        std::shared_ptr<Gate> gate;
        ~Cleanup() {
            if (gate)
                gate->releaseAll();
            cache::WorkspaceCache::setWriteHookForTest(nullptr);
            cache::WorkspaceCache::setFailWritesForTest(0);
            model::waitBackground();
        }
    } cleanup{gate};
    REQUIRE(!wc.load(nullptr));
    cache::WorkspaceCache::setWriteHookForTest(
        [gate](std::string_view name) { gate->enter(name); }
    );
    model::Conversation c;
    c.id     = "C1";
    c.name   = "general";
    c.member = true;
    const model::ConvRef ref = s.addConversation(std::move(c));
    s.setDraft(ref, 0, "stale-draft", {});
    wc.flush(); // queues roster and meta; meta v1 blocks in the write hook
    REQUIRE(gate->waitFor(1));
    // v1 is in flight; queue v2 for the same file while it is out of the queue.
    s.setDraft(ref, 0, "fresh-draft", {});
    wc.flush();
    // Let v1 fail; the worker then pops v2 and blocks in the write hook.
    cache::WorkspaceCache::setFailWritesForTest(1);
    gate->releaseFirst();
    REQUIRE(gate->waitFor(2));
    // Flushing while v2 is in flight must not put the stale v1 failure back.
    wc.flush();
    gate->releaseSecond();
    // close(true) waits out the worker and drains anything still queued.
    wc.close(true);
    model::waitBackground();
    std::string text;
    REQUIRE(file::readAll(metaPath, &text));
    CHECK(text.find("fresh-draft") != std::string::npos);
    CHECK(text.find("stale-draft") == std::string::npos);
    plainWipe();
}

TEST("slack cache: close(false) drops queued writes and stops the writer") {
    plainWipe();
    const std::string dir      = plainCacheDir();
    const std::string metaPath = file::join(dir, "meta.json");
    REQUIRE(file::makeDirs(dir));
    struct Gate {
        std::mutex              mutex;
        std::condition_variable cv;
        int                     writes     = 0;
        bool                    released   = false;
        bool                    atCloseWait = false;
        bool waitForWrite(int n, int ms = 5000) {
            std::unique_lock lock(mutex);
            return cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return writes >= n; });
        }
        void enter(std::string_view name) {
            (void)name;
            std::unique_lock lock(mutex);
            ++writes;
            cv.notify_all();
            cv.wait_for(lock, std::chrono::seconds(10), [&] { return released; });
        }
        void atClose() {
            {
                std::lock_guard lock(mutex);
                atCloseWait = true;
                released    = true;
            }
            cv.notify_all();
        }
        void releaseAll() {
            {
                std::lock_guard lock(mutex);
                released = true;
            }
            cv.notify_all();
        }
    };
    auto gate = std::make_shared<Gate>();
    struct Cleanup {
        std::shared_ptr<Gate> gate;
        ~Cleanup() {
            if (gate)
                gate->releaseAll();
            cache::WorkspaceCache::setWriteHookForTest(nullptr);
            cache::WorkspaceCache::setCloseHookForTest(nullptr);
            cache::WorkspaceCache::setFailWritesForTest(0);
            model::waitBackground();
        }
    } cleanup{gate};
    {
        model::Store          s;
        cache::WorkspaceCache wc(plainApp(), s, dir);
        REQUIRE(!wc.load(nullptr));
        model::Conversation c;
        c.id     = "C1";
        c.name   = "general";
        c.member = true;
        const model::ConvRef ref = s.addConversation(std::move(c));
        s.setDraft(ref, 0, "must not be written", {});
        cache::WorkspaceCache::setWriteHookForTest(
            [gate](std::string_view name) { gate->enter(name); }
        );
        cache::WorkspaceCache::setCloseHookForTest([gate] { gate->atClose(); });
        wc.flush(); // queues roster and meta; roster blocks in the write hook
        REQUIRE(gate->waitForWrite(1));
        wc.close(false); // marks closed, drops meta, releases and waits for roster
        {
            std::lock_guard lock(gate->mutex);
            CHECK(gate->atCloseWait);
            CHECK(gate->writes == 1); // only the in-flight roster write reached the hook
        }
        // close(false) returned only after the in-flight writer retired.
        CHECK(file::exists(file::join(dir, "roster.json")));
        CHECK_FALSE(file::exists(metaPath));
        model::waitBackground();
    }
    model::waitBackground();
    {
        std::lock_guard lock(gate->mutex);
        CHECK(gate->writes == 1); // no hook (or write) happened after close returned
    }
    CHECK_FALSE(file::exists(metaPath));
    plainWipe();
}
