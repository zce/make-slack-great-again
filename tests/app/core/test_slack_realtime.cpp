// SlackBackend's realtime half against the local fake Slack, WebSockets
// included (tests/support/fake_slack.py /ws/…): Socket Mode envelopes, acks and
// events into the Store, the overlapping recycle, contention, the reconnect
// backfill (resyncUnreads), the polls a push workspace skips, the OAuth
// token refresh, and the RTM presence link. Nothing here talks to the real
// Slack.
#include "app/cache/workspace_cache.h"
#include "app/slack/rtm_presence.h"
#include "app/slack/slack_json.h"
#include "app/slack/slack_backend.h"
#include "app/slack/socket_mode.h"
#include "support/fake_slack_server.h"
#include "base/json.h"
#include "base/str.h"
#include "support/test.h"
#include "base/time.h"
#include "plat/plat.h"
#include "plat/testing.h"

#include <cstdlib>
#include <memory>
#include <string>

#ifndef _WIN32

namespace {

using fakeslack::app;
using fakeslack::count;
using fakeslack::ctl;
using fakeslack::Log;
using fakeslack::pumpFor;
using fakeslack::pumpUntil;
using fakeslack::script;
using fakeslack::set;
using model::ConvRef;
using model::kNoConv;
using model::Ts;
using Link = model::Backend::PresenceLink;
using Mode = model::Backend::PresenceMode;

// A server frame on the newest open Socket Mode socket.
bool push(const std::string &frame, std::string_view conn = {}) {
    std::string body = "{\"text\":";
    json::escapeString(body, frame);
    if (!conn.empty()) {
        body += ",\"conn\":";
        json::escapeString(body, conn);
    }
    body += '}';
    json::Document d;
    d.parse(ctl("POST", "/_ctl/ws/send", std::move(body)).body, nullptr);
    return d.root()["ok"].boolean();
}

// An events_api envelope for workspace `team`.
std::string envelope(const std::string &id, const std::string &event, const char *team = "T1") {
    return str::concat(
        {R"({"type":"events_api","envelope_id":")",
         id,
         R"(","payload":{"team_id":")",
         team,
         R"(","event":)",
         event,
         "}}"}
    );
}

const char *kWorkspace = R"({
 "auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
               "url": "https://lumen.slack.com/"},
 "users.list": {"ok": true, "members": [
     {"id": "UME", "name": "me", "profile": {"real_name": "Me Myself"}},
     {"id": "UMIRA", "name": "mira", "profile": {"real_name": "Mira Okafor"}}],
   "response_metadata": {"next_cursor": ""}},
 "users.conversations": {"ok": true, "channels": [
     {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
     {"id": "D1", "is_im": true, "user": "UMIRA"}],
   "response_metadata": {"next_cursor": ""}},
 "conversations.info?channel=D1": {"ok": true, "channel": {"id": "D1", "is_im": true,
     "user": "UMIRA", "unread_count": 4, "last_read": "1700000000.000000",
     "latest": {"ts": "1700000500.000000"}}},
 "conversations.info?channel=G9": {"ok": true, "channel": {"id": "G9", "is_mpim": true,
     "name": "mpdm-me--mira-1", "is_member": true, "unread_count": 7}},
 "conversations.info?channel=CX": {"ok": false, "error": "channel_not_found"},
 "stars.list": {"ok": true, "items": []},
 "emoji.list": {"ok": true, "emoji": {}},
 "usergroups.list": {"ok": true, "usergroups": []},
 "users.getPresence": {"ok": true, "presence": "away", "online": false},
 "conversations.history": {"ok": true, "messages": [], "has_more": false}
})";

struct Env {
    model::Store                         store;
    net::Client                          client{app()};
    std::shared_ptr<slack::SocketMode>   socket;
    std::unique_ptr<slack::SlackBackend> be;
    std::string                          lostAuth;
    int                                  parallel = 0;
    std::vector<slack::Credentials>      saved;

    // session: an xoxc workspace (no socket); else OAuth, with Socket Mode
    // when `realtime`.
    // `extra`: standing answers set before the backend exists (its first
    // calls may go out while a later ctl() pumps the loop).
    // `speed`: MSGA_SLACK_TEST_SPEEDUP (default 100x).
    explicit Env(
        bool               session  = false,
        bool               realtime = true,
        slack::Credentials cr       = {},
        const char        *extra    = nullptr,
        const char        *speed    = "100"
    ) {
        base::test::setEnv("MSGA_SLACK_TEST_SPEEDUP", speed);
        ctl("POST", "/_ctl/reset");
        set(kWorkspace);
        if (extra)
            set(extra);
        cr.token            = cr.token.empty() ? (session ? "xoxc-test" : "xoxp-test") : cr.token;
        cr.cookie           = session ? "xoxd-test" : "";
        cr.teamId           = "T1";
        be                  = std::make_unique<slack::SlackBackend>(store, app(), client, cr);
        be->onAuthLost      = [this](const std::string &e) { lostAuth = e; };
        be->onParallelUsage = [this] { ++parallel; };
        be->onCredentialsChanged = [this](const slack::Credentials &c) { saved.push_back(c); };
        be->setAppConfig({"cid", "csecret", "xapp-test"});
        if (realtime) {
            socket = std::make_shared<slack::SocketMode>(app(), client, "xapp-test");
            slack::SocketMode::Timing t;
            t.backoffMs    = 20;
            t.backoffMaxMs = 200;
            socket->setTimingForTest(t);
            be->setRealtime(socket);
        }
    }
    ~Env() {
        be.reset();
        socket.reset();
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
    bool live() {
        return pumpUntil([&] { return socket->connected() && count("ws-open") > 0; }, 5000);
    }
    ConvRef conv(const char *id) const { return store.findConversation(id); }
};

// The newest open RTM socket's id ("" if none).
std::string openRtm() {
    json::Document d;
    d.parse(ctl("GET", "/_ctl/ws").body, nullptr);
    std::string id;
    for (json::Value c : d.root())
        if (c["open"].boolean() && c["conn"].str().substr(0, 4) == "rtm-")
            id = std::string(c["conn"].str());
    return id;
}

// A server frame on the newest open RTM socket.
void sendRtm(std::string_view frame) {
    std::string body = R"({"conn":")" + openRtm() + R"(","text":)";
    json::escapeString(body, frame);
    body += '}';
    ctl("POST", "/_ctl/ws/send", std::move(body));
}

// ws:rtm frames whose text contains `needle`.
int rtmFrames(std::string_view needle) {
    const Log l;
    int       n = 0;
    for (json::Value r : l.entries())
        n += r["method"].str() == "ws:rtm" &&
             r["form"]["text"].str().find(needle) != std::string_view::npos;
    return n;
}

bool haveServer() {
    if (!fakeslack::server().empty())
        return true;
    std::fprintf(stderr, "  skip: no fake Slack (python3 missing)\n");
    return false;
}

} // namespace

TEST("slack realtime: socket mode opens with the app token, acks and delivers a message") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    CHECK(e.be->hasRealtimePush());
    // apps.connections.open carries the xapp token, not the workspace's.
    CHECK_STR(std::string(Log().get("apps.connections.open")["auth"].str()), "Bearer xapp-test");
    const ConvRef c = e.conv("C1");
    REQUIRE(push(envelope(
        "env-1",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"hi <@UME>","ts":"1800000000.000100"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, model::parseTs("1800000000.000100")); }));
    CHECK(e.store.conversation(c).unread == 1 && e.store.conversation(c).mentions == 1);
    // Acked by envelope id.
    REQUIRE(pumpUntil([&] { return Log().frame("ws:sm", R"("envelope_id":"env-1")"); }));
    // The same envelope again (a redelivery) changes nothing.
    REQUIRE(push(envelope(
        "env-1",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"hi <@UME>","ts":"1800000000.000100"})"
    )));
    pumpFor(150);
    CHECK(e.store.conversation(c).unread == 1);
}

TEST("slack realtime: a muted DM still counts its unread badge") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef dm = e.conv("D1");
    REQUIRE(dm != kNoConv);
    // Let the one-time conversations.info enrichment land first: after that
    // its old snapshot cannot resurrect the unread we clear below.
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread >= 4; }, 3000));
    e.store.markRead(dm, model::parseTs("1800000000.000050"));
    e.store.updateConversation(dm, [](model::Conversation &c) {
        c.muted    = true;
        c.unread   = 0;
        c.mentions = 0;
    });
    const Ts ts = model::parseTs("1800000000.000100");
    REQUIRE(push(envelope(
        "env-muted-dm",
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"muted but important",)"
        R"("ts":"1800000000.000100"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(dm, ts) != nullptr; }));
    CHECK(e.store.conversation(dm).unread == 1);
    CHECK(e.store.conversation(dm).mentions == 1); // a DM's unread is a red badge
}

TEST("slack realtime: a message read as it lands (the open, focused chat) leaves no badge") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c  = e.conv("C1");
    // The shell's observer: a new message on screen is read at once.
    const auto    id = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::Append && !ch.thread)
            e.be->markRead(c, e.store.conversation(c).messages.back().ts);
    });
    REQUIRE(push(envelope(
        "env-r1",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"hi <@UME>","ts":"1800000000.000100"})"
    )));
    const Ts ts = model::parseTs("1800000000.000100");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts); }));
    e.store.unobserve(id);
    CHECK(e.store.conversation(c).lastRead == ts);
    CHECK(e.store.conversation(c).unread == 0);
    CHECK(e.store.conversation(c).mentions == 0);
    CHECK(e.store.conversation(c).latest == ts);
    // Not read (the window in the background): it counts.
    REQUIRE(push(envelope(
        "env-r2",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"again","ts":"1800000000.000200"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, model::parseTs("1800000000.000200")); }));
    CHECK(e.store.conversation(c).unread == 1);
}

TEST("slack realtime: a reply to a thread I started is followed, its root unloaded") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    REQUIRE(push(envelope(
        "env-p1",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"done","ts":"1800000000.000300",)"
        R"("thread_ts":"1800000000.000050","parent_user_id":"UME"})"
    )));
    REQUIRE(pumpUntil([&] { return e.be->threadFollowed(c, root); }));
    // Someone else's thread: not followed.
    REQUIRE(push(envelope(
        "env-p2",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"ok","ts":"1800000000.000400",)"
        R"("thread_ts":"1800000000.000060","parent_user_id":"UMIRA"})"
    )));
    pumpFor(150);
    CHECK(!e.be->threadFollowed(c, model::parseTs("1800000000.000060")));
}

TEST("slack realtime: a loaded thread reply becomes a broadcast when its event arrives") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    const Ts      ts   = model::parseTs("1800000000.000300");
    const auto    mira = e.store.findUser("UMIRA");

    model::Message rootMsg;
    rootMsg.ts          = root;
    rootMsg.threadTs    = root;
    rootMsg.user        = mira;
    rootMsg.text        = "root";
    rootMsg.replyCount  = 1;
    rootMsg.latestReply = ts;
    std::vector<model::Message> history;
    history.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(history));
    model::Message reply;
    reply.ts       = ts;
    reply.threadTs = root;
    reply.user     = mira;
    reply.text     = "reply";
    std::vector<model::Message> replies;
    replies.push_back(std::move(reply));
    e.store.addPage(c, std::move(replies));
    e.store.updateConversation(c, [root](model::Conversation &x) { x.lastRead = root; });
    REQUIRE(e.store.replies(c, root) && e.store.replies(c, root)->size() == 1);
    CHECK(e.store.indexOf(c, ts) == SIZE_MAX);

    const std::string event =
        R"({"type":"message","subtype":"thread_broadcast","channel":"C1","user":"UMIRA",)"
        R"("text":"reply","ts":"1800000000.000300","thread_ts":"1800000000.000050"})";
    REQUIRE(push(envelope("env-b1", event)));
    REQUIRE(pumpUntil([&] { return e.store.indexOf(c, ts) != SIZE_MAX; }));
    const model::Message *m = e.store.findMessage(c, ts);
    REQUIRE(m != nullptr);
    CHECK(m->isBroadcast() && !m->pending);
    CHECK(e.store.replies(c, root)->empty());
    CHECK(e.store.threadTimeline(c, root).size() == 1);
    CHECK(e.store.findMessage(c, root)->replyCount == 1);
    CHECK(e.store.conversation(c).unread == 1);
    CHECK(e.store.conversation(c).latest == ts);

    // A redelivered broadcast event finds the channel row already there.
    REQUIRE(push(envelope("env-b2", event)));
    pumpFor(150);
    CHECK(e.store.conversation(c).messages.size() == 2);
    CHECK(e.store.replies(c, root)->empty());
    CHECK(e.store.findMessage(c, root)->replyCount == 1);
    CHECK(e.store.conversation(c).unread == 1);
}

TEST("slack realtime: a partial broadcast update keeps the complete reply's content") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    const Ts      ts   = model::parseTs("1800000000.000300");
    const auto    mira = e.store.findUser("UMIRA");

    model::Message rootMsg;
    rootMsg.ts          = root;
    rootMsg.threadTs    = root;
    rootMsg.user        = mira;
    rootMsg.text        = "root";
    rootMsg.latestReply = ts;
    std::vector<model::Message> history;
    history.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(history));

    model::Message reply;
    reply.ts          = ts;
    reply.threadTs    = root;
    reply.user        = mira;
    reply.text        = "reply";
    reply.saved       = true;
    reply.reactions.push_back(model::Reaction{"tada", 1, {e.store.me}});
    model::File file;
    file.id   = "F1";
    file.name = "report.pdf";
    reply.extras().files.push_back(file);
    model::Attachment card;
    card.title = "deployment";
    reply.extras().attachments.push_back(card);
    model::Button button;
    button.id    = "approve";
    button.label = "Approve";
    reply.extras().buttons.push_back(button);
    model::Block block;
    block.kind = model::Block::Kind::Header;
    block.text = "Deployment";
    reply.extras().blocks.push_back(block);
    std::vector<model::Message> thread;
    thread.push_back(std::move(reply));
    e.store.addPage(c, std::move(thread));
    e.store.updateMessage(c, root, [](model::Message &r) { r.replyCount = 1; });

    // Broadcast the complete reply into the channel.
    model::Message broadcast;
    broadcast.ts       = ts;
    broadcast.threadTs = root;
    broadcast.user     = mira;
    broadcast.text     = "reply";
    broadcast.saved    = true;
    broadcast.reactions.push_back(model::Reaction{"tada", 1, {e.store.me}});
    broadcast.extras().files.push_back(file);
    broadcast.extras().attachments.push_back(card);
    broadcast.extras().buttons.push_back(button);
    broadcast.extras().blocks.push_back(block);
    broadcast.extras().subtype = "thread_broadcast";
    e.store.addMessage(c, std::move(broadcast));
    REQUIRE(e.store.findMessage(c, ts)->isBroadcast());

    // Even with a new edited.ts, the broadcast payload is still a reference.
    REQUIRE(push(envelope(
        "env-partial-broadcast",
        R"({"type":"message","subtype":"message_changed","channel":"C1","message":{)"
        R"("type":"message","subtype":"thread_broadcast","user":"UMIRA","text":"reply edited",)"
        R"("ts":"1800000000.000300","thread_ts":"1800000000.000050",)"
        R"("edited":{"user":"UMIRA","ts":"1800000001.000000"},)"
        R"("root":{"type":"message","ts":"1800000000.000050","user":"UMIRA","text":"root"}},)"
        R"("previous_message":{"type":"message","ts":"1800000000.000300","user":"UMIRA",)"
        R"("text":"reply","thread_ts":"1800000000.000050"}})"
    )));
    REQUIRE(pumpUntil(
        [&] { return e.store.findMessage(c, ts)->text == "reply edited"; }
    ));
    const model::Message *m = e.store.findMessage(c, ts);
    CHECK(m->isBroadcast() && m->threadTs == root);
    CHECK(m->edited);
    CHECK(m->saved);
    REQUIRE(m->files().size() == 1);
    CHECK_STR(m->files()[0].name, "report.pdf");
    REQUIRE(m->attachments().size() == 1);
    CHECK_STR(m->attachments()[0].title, "deployment");
    REQUIRE(m->extra->buttons.size() == 1);
    CHECK_STR(m->extra->buttons[0].id, "approve");
    REQUIRE(m->extra->blocks.size() == 1);
    CHECK_STR(m->extra->blocks[0].text, "Deployment");
    REQUIRE(m->reactions.size() == 1);

    // The complete thread answer is authoritative and removes the content.
    script("conversations.replies", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1800000000.000050", "thread_ts": "1800000000.000050",
         "user": "UMIRA", "text": "root", "reply_count": 1,
         "latest_reply": "1800000000.000300"},
        {"type": "message", "ts": "1800000000.000300", "thread_ts": "1800000000.000050",
         "subtype": "thread_broadcast", "user": "UMIRA", "text": "reply authoritative"}]}
    ])");
    bool called = false, ok = false;
    e.be->loadThread(c, root, [&](bool o, const std::string &) {
        called = true;
        ok     = o;
    });
    REQUIRE(pumpUntil([&] { return called; }) && ok);
    m = e.store.findMessage(c, ts);
    REQUIRE(m != nullptr);
    CHECK(m->isBroadcast() && m->threadTs == root);
    CHECK_STR(m->text, "reply authoritative");
    CHECK(m->saved);
    CHECK(m->files().empty() && m->attachments().empty() && m->extra->buttons.empty() &&
          m->extra->blocks.empty() && m->reactions.empty());
    CHECK(e.store.findMessage(c, root)->replyCount == 1);
}

TEST("slack realtime: a deleted broadcast stays in its thread when the reply exists") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    const Ts      ts   = model::parseTs("1800000000.000300");
    const auto    mira = e.store.findUser("UMIRA");

    model::Message rootMsg;
    rootMsg.ts          = root;
    rootMsg.threadTs    = root;
    rootMsg.user        = mira;
    rootMsg.text        = "root";
    rootMsg.latestReply = ts;
    std::vector<model::Message> history;
    history.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(history));
    model::Message broadcast;
    broadcast.ts               = ts;
    broadcast.threadTs         = root;
    broadcast.user             = mira;
    broadcast.text             = "reply";
    broadcast.extras().subtype = "thread_broadcast";
    e.store.addMessage(c, std::move(broadcast));
    REQUIRE(e.store.findMessage(c, ts)->isBroadcast());

    // "Remove reply from channel" surfaced as a deletion, but the thread
    // still has the reply (without the broadcast subtype).
    script("conversations.replies", R"([
      {"ok": true, "messages": [
        {"type": "message", "ts": "1800000000.000300", "thread_ts": "1800000000.000050",
         "user": "UMIRA", "text": "reply edited",
         "files": [{"id": "F1", "name": "report.pdf", "mimetype": "application/pdf",
                    "url_private": "https://files/report.pdf"}]}]}
    ])");
    REQUIRE(push(envelope(
        "env-del-broadcast",
        R"({"type":"message","subtype":"message_deleted","channel":"C1",)"
        R"("deleted_ts":"1800000000.000300",)"
        R"("previous_message":{"ts":"1800000000.000300","thread_ts":"1800000000.000050"}})"
    )));
    REQUIRE(pumpUntil([&] {
        const model::Message *m = e.store.findMessage(c, ts);
        return m && !m->isBroadcast() && e.store.indexOf(c, ts) == SIZE_MAX;
    }));
    const model::Message *m = e.store.findMessage(c, ts);
    CHECK(m->threadTs == root);
    CHECK_STR(m->text, "reply edited");
    REQUIRE(m->files().size() == 1);
    CHECK(e.store.replies(c, root) && e.store.replies(c, root)->size() == 1);
    CHECK(e.store.findMessage(c, root)->replyCount == 1);
    CHECK(e.store.conversation(c).messages.size() == 1);
}

TEST("slack realtime: a deleted broadcast is removed when the thread confirms deletion") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    const Ts      ts   = model::parseTs("1800000000.000300");
    const auto    mira = e.store.findUser("UMIRA");

    model::Message rootMsg;
    rootMsg.ts       = root;
    rootMsg.threadTs = root;
    rootMsg.user     = mira;
    rootMsg.text     = "root";
    std::vector<model::Message> history;
    history.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(history));
    model::Message broadcast;
    broadcast.ts               = ts;
    broadcast.threadTs         = root;
    broadcast.user             = mira;
    broadcast.text             = "reply";
    broadcast.extras().subtype = "thread_broadcast";
    e.store.addMessage(c, std::move(broadcast));
    e.store.markRead(c, ts);
    REQUIRE(e.store.findMessage(c, ts)->isBroadcast());

    // The complete thread no longer has the reply.
    script("conversations.replies", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1800000000.000050", "thread_ts": "1800000000.000050",
         "user": "UMIRA", "text": "root", "reply_count": 0}]}
    ])");
    REQUIRE(push(envelope(
        "env-del-broadcast-gone",
        R"({"type":"message","subtype":"message_deleted","channel":"C1",)"
        R"("deleted_ts":"1800000000.000300",)"
        R"("previous_message":{"ts":"1800000000.000300","subtype":"thread_broadcast",)"
        R"("thread_ts":"1800000000.000050"}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts) == nullptr; }));
    CHECK(e.store.conversation(c).messages.size() == 1);
    CHECK(e.store.findMessage(c, root)->replyCount == 0);
    CHECK(e.store.findMessage(c, root)->latestReply == 0);
    CHECK(e.store.conversation(c).unread == 0);
    CHECK(e.store.threadTimeline(c, root).empty());
}

TEST("slack realtime: a failed broadcast deletion check retries and settles once") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    const Ts      ts   = model::parseTs("1800000000.000300");
    const auto    mira = e.store.findUser("UMIRA");

    model::Message rootMsg;
    rootMsg.ts       = root;
    rootMsg.threadTs = root;
    rootMsg.user     = mira;
    rootMsg.text     = "root";
    std::vector<model::Message> history;
    history.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(history));
    model::Message broadcast;
    broadcast.ts               = ts;
    broadcast.threadTs         = root;
    broadcast.user             = mira;
    broadcast.text             = "reply";
    broadcast.extras().subtype = "thread_broadcast";
    e.store.addMessage(c, std::move(broadcast));
    e.store.markRead(c, ts);
    REQUIRE(e.store.findMessage(c, ts)->isBroadcast());

    // One unreadable answer, then the reply still exists in its thread.
    script("conversations.replies", R"([
      {"ok": false, "error": "lookup_failed"},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1800000000.000300", "thread_ts": "1800000000.000050",
         "user": "UMIRA", "text": "reply still here"}]}
    ])");
    const int before = count("conversations.replies");
    REQUIRE(push(envelope(
        "env-del-broadcast-retry",
        R"({"type":"message","subtype":"message_deleted","channel":"C1",)"
        R"("deleted_ts":"1800000000.000300",)"
        R"("previous_message":{"ts":"1800000000.000300","subtype":"thread_broadcast",)"
        R"("thread_ts":"1800000000.000050"}})"
    )));
    REQUIRE(pumpUntil([&] {
        const model::Message *m = e.store.findMessage(c, ts);
        return m && !m->isBroadcast() && e.store.indexOf(c, ts) == SIZE_MAX;
    }));
    const model::Message *m = e.store.findMessage(c, ts);
    CHECK_STR(m->text, "reply still here");
    CHECK(e.store.replies(c, root) && e.store.replies(c, root)->size() == 1);
    CHECK(e.store.findMessage(c, root)->replyCount == 1);
    CHECK(e.store.conversation(c).unread == 0);
    CHECK(count("conversations.replies") - before == 2);
    // The settled state is not polled again, and a redelivered event leaves
    // the thread reply alone.
    pumpFor(200);
    CHECK(count("conversations.replies") - before == 2);
    REQUIRE(push(envelope(
        "env-del-broadcast-retry-duplicate",
        R"({"type":"message","subtype":"message_deleted","channel":"C1",)"
        R"("deleted_ts":"1800000000.000300",)"
        R"("previous_message":{"ts":"1800000000.000300","subtype":"thread_broadcast",)"
        R"("thread_ts":"1800000000.000050"}})"
    )));
    pumpFor(150);
    CHECK(e.store.findMessage(c, ts) != nullptr);
    CHECK(e.store.findMessage(c, ts)->threadTs == root);
    CHECK(e.store.findMessage(c, root)->replyCount == 1);
}

TEST("slack realtime: edits, deletions, reactions, presence, users and marks") {
    if (!haveServer())
        return;
    Env e;
    // The presence poll agrees with the pushed presence_change below: on a
    // slow machine its answer can land after the event and win.
    set(R"({"users.getPresence": {"ok": true, "presence": "active", "online": true}})");
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c  = e.conv("C1");
    const Ts      ts = model::parseTs("1800000000.000200");
    REQUIRE(push(envelope(
        "a",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"v1","ts":"1800000000.000200"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts); }));
    // A normal message is replaced by its edit, rich content included.
    e.store.updateMessage(c, ts, [](model::Message &m) {
        model::File file;
        file.id = "F1";
        m.extras().files.push_back(file);
        model::Attachment card;
        card.title = "preview";
        m.extras().attachments.push_back(card);
        model::Button button;
        button.id = "open";
        m.extras().buttons.push_back(button);
        m.reactions.push_back(model::Reaction{"tada", 1, {}});
    });
    REQUIRE(push(envelope(
        "b",
        R"({"type":"message","subtype":"message_changed","channel":"C1","message":{"type":"message","user":"UMIRA","text":"v2","ts":"1800000000.000200","edited":{"ts":"1"}}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts)->text == "v2"; }));
    CHECK(e.store.findMessage(c, ts)->edited);
    CHECK(e.store.findMessage(c, ts)->files().empty());
    CHECK(e.store.findMessage(c, ts)->attachments().empty());
    CHECK(!e.store.findMessage(c, ts)->extra || e.store.findMessage(c, ts)->extra->buttons.empty());
    CHECK(e.store.findMessage(c, ts)->reactions.empty());
    REQUIRE(push(envelope(
        "c",
        R"({"type":"reaction_added","user":"UMIRA","reaction":"tada","item":{"type":"message","channel":"C1","ts":"1800000000.000200"}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts)->reactions.size() == 1; }));
    CHECK(e.store.findMessage(c, ts)->reactions[0].count == 1);
    REQUIRE(push(envelope(
        "d",
        R"({"type":"reaction_removed","user":"UMIRA","reaction":"tada","item":{"type":"message","channel":"C1","ts":"1800000000.000200"}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts)->reactions.empty(); }));
    REQUIRE(push(envelope(
        "e",
        R"({"type":"message","subtype":"message_deleted","channel":"C1","deleted_ts":"1800000000.000200","previous_message":{"ts":"1800000000.000200"}})"
    )));
    REQUIRE(pumpUntil([&] { return !e.store.findMessage(c, ts); }));
    // Presence, DND, a profile change (presence kept), a read mark.
    const auto mira = e.store.findUser("UMIRA");
    REQUIRE(
        push(envelope("f", R"({"type":"presence_change","user":"UMIRA","presence":"active"})"))
    );
    REQUIRE(pumpUntil([&] { return e.store.user(mira).active; }));
    REQUIRE(push(envelope(
        "g", R"({"type":"dnd_updated_user","user":"UMIRA","dnd_status":{"dnd_enabled":true}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.user(mira).dnd; }));
    REQUIRE(push(envelope(
        "h",
        R"({"type":"user_change","user":{"id":"UMIRA","name":"mira","profile":{"real_name":"Mira O."}}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.user(mira).displayName == "Mira O."; }));
    CHECK(e.store.user(mira).active && e.store.user(mira).dnd);
    REQUIRE(push(envelope(
        "i",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000001.000000","unread_count_display":0,"mention_count_display":0})"
    )));
    REQUIRE(pumpUntil([&] {
        return e.store.conversation(c).lastRead == model::parseTs("1800000001.000000");
    }));
    // A user group change reloads the groups (debounced).
    const int groups = count("usergroups.list");
    REQUIRE(push(envelope("j", R"({"type":"subteam_members_changed","subteam_id":"S1"})")));
    REQUIRE(pumpUntil([&] { return count("usergroups.list") > groups; }, 3000));
}

TEST("slack realtime: a delayed pre-mark marked event cannot undo a local Mark unread") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    std::vector<model::Message> page;
    for (const char *ts : {"1800000000.000100", "1800000000.000200", "1800000000.000300"}) {
        model::Message x;
        x.ts   = model::parseTs(ts);
        x.user = e.store.findUser("UMIRA");
        x.text = "message";
        page.push_back(std::move(x));
    }
    e.store.addPage(c, std::move(page));
    e.store.markRead(c, model::parseTs("1800000000.000300"));
    e.be->markUnread(c, model::parseTs("1800000000.000200"));
    REQUIRE(pumpUntil([&] { return count("conversations.mark") >= 1; }, 3000));
    pumpFor(100);
    REQUIRE(e.store.conversation(c).lastRead == model::parseTs("1800000000.000200") - 1);
    // The event was generated before the Mark unread but arrives after its
    // confirmation. Its cursor (300) is above the local mark, so cursor
    // comparison alone cannot reject it; the hold must.
    REQUIRE(push(envelope(
        "marked-delayed-pre-mark",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000000.000300",)"
        R"("unread_count_display":0,"mention_count_display":0})"
    )));
    pumpFor(150);
    CHECK(e.store.conversation(c).lastRead == model::parseTs("1800000000.000200") - 1);
    CHECK(e.store.conversation(c).unread > 0);
}

namespace {

bool setMarkedHold(Env &e, ConvRef &c) {
    c = e.conv("C1");
    if (c == kNoConv)
        return false;
    std::vector<model::Message> page;
    for (const char *ts : {"1800000000.000100", "1800000000.000200", "1800000000.000250",
                           "1800000000.000300"}) {
        model::Message x;
        x.ts   = model::parseTs(ts);
        x.user = e.store.findUser("UMIRA");
        x.text = "message";
        page.push_back(std::move(x));
    }
    e.store.addPage(c, std::move(page));
    e.store.markRead(c, model::parseTs("1800000000.000300"));
    return true;
}

void setRosterRead(Ts lastRead) {
    const std::string body = str::concat(
        {R"({"users.conversations": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
               "latest": "1800000000.000300", "last_read": ")",
         model::formatTs(lastRead),
         R"("}
            ], "response_metadata": {"next_cursor": ""}}})"}
    );
    set(body);
}

} // namespace

TEST("slack realtime: a refused Mark unread releases its hold") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    ConvRef c;
    REQUIRE(setMarkedHold(e, c));
    script("conversations.mark", R"([{"ok": false, "error": "channel_not_found"}])");
    e.be->markUnread(c, model::parseTs("1800000000.000200"));
    REQUIRE(pumpUntil([&] { return count("conversations.mark") >= 1; }, 3000));
    pumpFor(200);
    CHECK(e.store.conversation(c).lastRead == model::parseTs("1800000000.000200") - 1);
    // The failed write no longer blocks an authoritative marked event.
    REQUIRE(push(envelope(
        "marked-after-refused-mark",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000000.000300",)"
        R"("unread_count_display":0,"mention_count_display":0})"
    )));
    REQUIRE(pumpUntil(
        [&] { return e.store.conversation(c).lastRead == model::parseTs("1800000000.000300"); },
        3000
    ));
}

TEST("slack realtime: a rejected marked event requests roster reconciliation") {
    if (!haveServer())
        return;
    Env e; // OAuth: client.counts is unavailable; the roster is the fallback.
    REQUIRE(e.connect());
    REQUIRE(e.live());
    ConvRef c = kNoConv;
    REQUIRE(setMarkedHold(e, c));
    e.be->markUnread(c, model::parseTs("1800000000.000200"));
    REQUIRE(pumpUntil([&] { return count("conversations.mark") >= 1; }, 3000));
    pumpFor(100);
    setRosterRead(model::parseTs("1800000000.000250"));
    const int rosters = count("users.conversations");
    // The event is rejected because of the hold, and requests one roster
    // reconciliation without a manual reload.
    REQUIRE(push(envelope(
        "marked-reconcile",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000000.000300",)"
        R"("unread_count_display":0,"mention_count_display":0})"
    )));
    REQUIRE(pumpUntil([&] { return count("users.conversations") > rosters; }, 3000));
    REQUIRE(pumpUntil(
        [&] {
            const auto &x = e.store.conversation(c);
            return x.lastRead == model::parseTs("1800000000.000250") && x.unread == 1;
        },
        3000
    ));
}

TEST("slack realtime: a pre-confirmation marked event schedules a fresh reconciliation") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    ConvRef c = kNoConv;
    REQUIRE(setMarkedHold(e, c));
    // Keep the mark write pending so the first roster request is started
    // before its confirmation.
    script("conversations.mark", R"([{"ok": true, "__delay": 2.0}])");
    e.be->markUnread(c, model::parseTs("1800000000.000200"));
    REQUIRE(e.store.conversation(c).lastRead == model::parseTs("1800000000.000200") - 1);
    setRosterRead(model::parseTs("1800000000.000250"));
    const int rosters = count("users.conversations");
    REQUIRE(push(envelope(
        "marked-before-confirm",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000000.000300",)"
        R"("unread_count_display":0,"mention_count_display":0})"
    )));
    // The pre-confirmation roster request exists, but cannot release the
    // hold; the confirmation then asks for a fresh one.
    REQUIRE(pumpUntil([&] { return count("users.conversations") > rosters; }, 1500));
    CHECK(e.store.conversation(c).lastRead == model::parseTs("1800000000.000200") - 1);
    pumpFor(2300);
    REQUIRE(pumpUntil(
        [&] {
            const auto &x = e.store.conversation(c);
            return x.lastRead == model::parseTs("1800000000.000250") && x.unread == 1;
        },
        5000
    ));
}

TEST("slack realtime: full roster reconciliation releases the hold") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    ConvRef c = kNoConv;
    REQUIRE(setMarkedHold(e, c));
    e.be->markUnread(c, model::parseTs("1800000000.000200"));
    REQUIRE(pumpUntil([&] { return count("conversations.mark") >= 1; }, 3000));
    pumpFor(100);
    // Partial read: the cursor advances, the 300 message and the hold stay.
    setRosterRead(model::parseTs("1800000000.000250"));
    REQUIRE(push(envelope(
        "marked-partial",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000000.000300",)"
        R"("unread_count_display":0,"mention_count_display":0})"
    )));
    REQUIRE(pumpUntil(
        [&] {
            const auto &x = e.store.conversation(c);
            return x.lastRead == model::parseTs("1800000000.000250") && x.unread == 1;
        },
        3000
    ));
    // The partial snapshot is one-shot: it must not keep polling the roster
    // merely because the hold is still there.
    const int afterPartial = count("users.conversations");
    pumpFor(400);
    CHECK(count("users.conversations") == afterPartial);
    // A full read releases the hold.
    setRosterRead(model::parseTs("1800000000.000300"));
    REQUIRE(push(envelope(
        "marked-full",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000000.000300",)"
        R"("unread_count_display":0,"mention_count_display":0})"
    )));
    REQUIRE(pumpUntil(
        [&] {
            const auto &x = e.store.conversation(c);
            return x.lastRead == model::parseTs("1800000000.000300") && x.unread == 0;
        },
        3000
    ));
    // With no hold, a subsequent marked event applies immediately.
    REQUIRE(push(envelope(
        "marked-after-release",
        R"({"type":"channel_marked","channel":"C1","ts":"1800000000.000350",)"
        R"("unread_count_display":0,"mention_count_display":0})"
    )));
    REQUIRE(pumpUntil(
        [&] { return e.store.conversation(c).lastRead == model::parseTs("1800000000.000350"); },
        3000
    ));
}

TEST("slack realtime: new channels and group DMs join the list; foreign events don't") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    // A group DM nobody announced: its first message fetches it, then counts.
    REQUIRE(push(envelope(
        "a",
        R"({"type":"message","channel":"G9","user":"UMIRA","text":"yo","ts":"1800000000.000300"})"
    )));
    REQUIRE(pumpUntil([&] { return e.conv("G9") != kNoConv; }));
    REQUIRE(pumpUntil([&] {
        return e.store.findMessage(e.conv("G9"), model::parseTs("1800000000.000300"));
    }));
    // conversations.info's unread_count (7) is not taken: the replay counts.
    CHECK(e.store.conversation(e.conv("G9")).unread == 1);
    {
        // The count is opt-in on conversations.info; the header shows it.
        bool      withCount = false;
        const Log log;
        for (json::Value r : log.entries())
            withCount |= r["method"].str() == "conversations.info" &&
                         r["form"]["channel"].str() == "G9" &&
                         r["form"]["include_num_members"].str() == "true";
        CHECK(withCount);
    }
    // channel_created joins it.
    REQUIRE(push(envelope(
        "b", R"({"type":"channel_created","channel":{"id":"C7","name":"launch","is_channel":true}})"
    )));
    REQUIRE(pumpUntil([&] { return e.conv("C7") != kNoConv; }));
    // Another workspace's events (the socket is the app's): nothing fetched,
    // nothing added.
    const int infos = count("conversations.info");
    REQUIRE(push(envelope(
        "c",
        R"({"type":"message","channel":"CZ","user":"UX","text":"x","ts":"1800000000.000400"})",
        "T2"
    )));
    REQUIRE(push(
        envelope("d", R"({"type":"channel_created","channel":{"id":"C8","name":"other"}})", "T2")
    ));
    pumpFor(200);
    CHECK(e.conv("CZ") == kNoConv && e.conv("C8") == kNoConv);
    CHECK(count("conversations.info") == infos);
    // Ours but dead (channel_not_found): asked once, then remembered.
    REQUIRE(push(envelope(
        "e", R"({"type":"message","channel":"CX","user":"UX","text":"1","ts":"1800000000.000500"})"
    )));
    REQUIRE(pumpUntil([&] { return count("conversations.info") == infos + 1; }));
    pumpFor(100);
    REQUIRE(push(envelope(
        "f", R"({"type":"message","channel":"CX","user":"UX","text":"2","ts":"1800000000.000600"})"
    )));
    pumpFor(200);
    CHECK(count("conversations.info") == infos + 1);
}

TEST("slack realtime: a message opens a closed DM again") {
    if (!haveServer())
        return;
    Env e(false, true, {}, R"({"conversations.close": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(e.store.conversation(d).member);
    e.be->leave(d); // "Close conversation": conversations.close
    CHECK_FALSE(e.store.conversation(d).member);
    REQUIRE(pumpUntil([&] { return count("conversations.close") == 1; }));
    pumpFor(100);
    REQUIRE(!e.store.conversation(d).member); // Slack closed it
    REQUIRE(push(envelope(
        "env-dm",
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"back","ts":"1800000000.000700"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, model::parseTs("1800000000.000700")); }));
    CHECK(e.store.conversation(d).member);
}

TEST("slack realtime: a message reopening a closed DM counts its unread badge") {
    if (!haveServer())
        return;
    Env e(false, true, {}, R"({"conversations.close": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    // Let the one-time conversations.info enrichment land first: its old
    // snapshot must not resurrect the unread we clear below.
    REQUIRE(pumpUntil([&] { return e.store.conversation(d).unread >= 4; }, 3000));
    e.store.updateConversation(d, [](model::Conversation &c) {
        c.unread   = 0;
        c.mentions = 0;
    });
    e.be->leave(d);
    REQUIRE(pumpUntil([&] { return count("conversations.close") == 1; }));
    pumpFor(100);
    REQUIRE(!e.store.conversation(d).member);
    REQUIRE(e.store.conversation(d).unread == 0);
    REQUIRE(e.store.conversation(d).mentions == 0);
    REQUIRE(push(envelope(
        "env-dm-unread",
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"back with news","ts":"1800000000.000700"})"
    )));
    const Ts ts = model::parseTs("1800000000.000700");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, ts) != nullptr; }));
    CHECK(e.store.conversation(d).member);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
}

TEST("slack realtime: a closed DM's unloaded thread reply reopens and counts it") {
    if (!haveServer())
        return;
    Env e(false, true, {}, R"({"conversations.close": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return e.store.conversation(d).unread >= 4; }, 3000));
    const model::UserRef mira = e.store.findUser("UMIRA");
    const Ts      root = model::parseTs("1800000000.000100");
    model::Message rootMsg;
    rootMsg.ts       = root;
    rootMsg.threadTs = root;
    rootMsg.user     = mira;
    rootMsg.text     = "dm root";
    std::vector<model::Message> page;
    page.push_back(std::move(rootMsg));
    e.store.addPage(d, std::move(page));
    e.store.updateConversation(d, [root](model::Conversation &c) {
        c.unread   = 0;
        c.mentions = 0;
        c.lastRead = root;
    });
    e.be->leave(d);
    REQUIRE(pumpUntil([&] { return count("conversations.close") == 1; }));
    pumpFor(100);
    REQUIRE(!e.store.conversation(d).member);
    REQUIRE(e.store.replies(d, root) == nullptr);
    const Ts        replyTs = model::parseTs("1800000000.000700");
    int             arrived = 0;
    bool            memberAtArrival = false;
    const auto      obs = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::Arrived && ch.ts == replyTs) {
            ++arrived;
            memberAtArrival = e.store.conversation(d).member;
        }
    });
    const std::string event =
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"dm thread reply",)"
        R"("ts":"1800000000.000700","thread_ts":"1800000000.000100"})";
    REQUIRE(push(envelope("env-dm-thread-unloaded", event)));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, root)->replyCount == 1; }));
    CHECK(arrived == 1);
    CHECK(memberAtArrival);
    CHECK(e.store.conversation(d).member);
    CHECK(e.store.conversation(d).latest >= replyTs);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    // A redelivery does not count again.
    REQUIRE(push(envelope("env-dm-thread-unloaded-dup", event)));
    pumpFor(150);
    CHECK(e.store.findMessage(d, root)->replyCount == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a closed DM's loaded thread reply reopens and counts it") {
    if (!haveServer())
        return;
    Env e(false, true, {}, R"({"conversations.close": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return e.store.conversation(d).unread >= 4; }, 3000));
    const model::UserRef mira = e.store.findUser("UMIRA");
    const Ts      root = model::parseTs("1800000000.000100");
    const Ts      prev = model::parseTs("1800000000.000300");
    model::Message rootMsg;
    rootMsg.ts          = root;
    rootMsg.threadTs    = root;
    rootMsg.user        = mira;
    rootMsg.text        = "dm root";
    rootMsg.replyCount  = 1;
    rootMsg.latestReply = prev;
    model::Message prevMsg;
    prevMsg.ts       = prev;
    prevMsg.threadTs = root;
    prevMsg.user     = mira;
    prevMsg.text     = "earlier reply";
    std::vector<model::Message> page;
    page.push_back(std::move(rootMsg));
    page.push_back(std::move(prevMsg));
    e.store.addPage(d, std::move(page));
    REQUIRE(e.store.replies(d, root) && e.store.replies(d, root)->size() == 1);
    e.store.updateConversation(d, [root](model::Conversation &c) {
        c.unread   = 0;
        c.mentions = 0;
        c.lastRead = root;
    });
    e.be->leave(d);
    REQUIRE(pumpUntil([&] { return count("conversations.close") == 1; }));
    pumpFor(100);
    REQUIRE(!e.store.conversation(d).member);
    const Ts   replyTs = model::parseTs("1800000000.000700");
    int        arrived = 0;
    bool       memberAtArrival = false;
    const auto obs = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::Append && ch.live && ch.thread == root) {
            ++arrived;
            memberAtArrival = e.store.conversation(d).member;
        }
    });
    REQUIRE(push(envelope(
        "env-dm-thread-loaded",
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"dm thread reply",)"
        R"("ts":"1800000000.000700","thread_ts":"1800000000.000100"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, replyTs) != nullptr; }));
    CHECK(arrived == 1);
    CHECK(memberAtArrival);
    CHECK(e.store.conversation(d).member);
    CHECK(e.store.conversation(d).latest >= replyTs);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    CHECK(e.store.replies(d, root)->size() == 2);
    CHECK(e.store.findMessage(d, root)->replyCount == 2);
    CHECK(e.store.findMessage(d, root)->latestReply == replyTs);
    // The redelivered event finds the loaded reply and counts nothing more.
    REQUIRE(push(envelope(
        "env-dm-thread-loaded-dup",
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"dm thread reply",)"
        R"("ts":"1800000000.000700","thread_ts":"1800000000.000100"})"
    )));
    pumpFor(150);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a roster reload without activity fields keeps cached and swept badges") {
    if (!haveServer())
        return;
    Env e(false, false); // OAuth: no client.counts; the roster is the fallback
    // Cached badge before the roster arrives (as WorkspaceCache restores it).
    model::Conversation cached;
    cached.id       = "C1";
    cached.name     = "general";
    cached.member   = true;
    cached.lastRead = model::parseTs("1800000000.000100");
    cached.latest   = model::parseTs("1800000000.000200");
    cached.unread   = 2;
    cached.mentions = 1;
    e.store.addConversation(std::move(cached));
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1"), dm = e.conv("D1");
    REQUIRE(c != kNoConv && dm != kNoConv);
    // The roster carries no latest/last_read/unread/mention fields: the
    // cached channel activity must stay as it was, not turn into zeros.
    const Ts cachedRead = model::parseTs("1800000000.000100");
    const Ts cachedLatest = model::parseTs("1800000000.000200");
    CHECK(e.store.conversation(c).lastRead == cachedRead);
    CHECK(e.store.conversation(c).latest == cachedLatest);
    CHECK(e.store.conversation(c).unread == 2);
    CHECK(e.store.conversation(c).mentions == 1);
    // The OAuth DM sweep fills the DM badge from conversations.info.
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread == 4; }, 5000));
    CHECK(e.store.conversation(dm).mentions == 4);
    const Ts dmRead = e.store.conversation(dm).lastRead;
    // A periodic roster reload (still without activity fields) must not wipe
    // either the cached channel or the swept DM.
    const int lists = count("users.conversations");
    REQUIRE(pumpUntil([&] { return count("users.conversations") > lists; }, 5000));
    pumpFor(150);
    CHECK(e.store.conversation(c).lastRead == cachedRead);
    CHECK(e.store.conversation(c).latest == cachedLatest);
    CHECK(e.store.conversation(c).unread == 2);
    CHECK(e.store.conversation(c).mentions == 1);
    CHECK(e.store.conversation(dm).lastRead == dmRead);
    CHECK(e.store.conversation(dm).unread == 4);
    CHECK(e.store.conversation(dm).mentions == 4);
}

TEST("slack realtime: an empty OAuth conversation's first roster activity polls and injects") {
    if (!haveServer())
        return;
    // OAuth: no client.counts and no Socket Mode, so the roster is the only
    // activity source. Slow enough that the next roster lands well before
    // the background rotation could poll the channel on its own.
    Env e(false, false, {}, nullptr, "15");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(e.store.conversation(c).latest == 0);
    REQUIRE(e.store.conversation(c).unread == 0);
    set(R"({
      "users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
         "latest": "1800000100.000000", "last_read": "1700000000.000000",
         "unread_count": 2, "mention_count": 1},
        {"id": "D1", "is_im": true, "user": "UMIRA"}
      ], "response_metadata": {"next_cursor": ""}},
      "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first in empty channel",
         "ts": "1800000101.000000"}
      ]}
    })");
    auto historyPolls = [] {
        const Log l;
        int       n = 0;
        for (json::Value r : l.entries())
            n += r["method"].str() == "conversations.history" &&
                 r["form"]["channel"].str() == "C1";
        return n;
    };
    const int rosters = count("users.conversations");
    const int polls   = historyPolls();
    REQUIRE(pumpUntil([&] { return count("users.conversations") > rosters; }, 8000));
    // 0 -> real activity is a moved baseline, not first sight: poll at once.
    REQUIRE(pumpUntil([&] { return historyPolls() > polls; }, 1500));
    const Ts injected = model::parseTs("1800000101.000000");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, injected) != nullptr; }, 3000));
    CHECK(e.store.conversation(c).latest >= model::parseTs("1800000100.000000"));
    CHECK(e.store.conversation(c).unread >= 1);
    CHECK(e.store.conversation(c).mentions == 1);
}

TEST("slack realtime: a thread reply below the read floor adds no unread or mentions") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const auto mira = e.store.findUser("UMIRA");
    // A channel mention reply at the floor: the unloaded root still gets the
    // reply, but the channel's unread/mentions do not move.
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    const Ts      floor = model::parseTs("1800000000.000300");
    model::Message rootMsg;
    rootMsg.ts       = root;
    rootMsg.threadTs = root;
    rootMsg.user     = mira;
    rootMsg.text     = "root";
    std::vector<model::Message> page;
    page.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(page));
    e.store.updateConversation(c, [root](model::Conversation &x) { x.lastRead = root; });
    e.be->markThreadRead(c, root, floor); // OAuth: records the local floor only
    REQUIRE(e.store.conversation(c).unread == 0);
    REQUIRE(e.store.conversation(c).mentions == 0);
    REQUIRE(e.store.unreadThreads() == 0);
    const std::string oldReply =
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"late <@UME>",)"
        R"("ts":"1800000000.000300","thread_ts":"1800000000.000050"})";
    REQUIRE(push(envelope("env-floor-old", oldReply)));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, root)->replyCount == 1; }));
    CHECK(e.store.findMessage(c, root)->latestReply == floor);
    CHECK(e.store.conversation(c).unread == 0);
    CHECK(e.store.conversation(c).mentions == 0);
    CHECK(e.store.unreadThreads() == 0);
    // A reply past the floor is new news and still counts.
    REQUIRE(push(envelope(
        "env-floor-new",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"new <@UME>",)"
        R"("ts":"1800000000.000400","thread_ts":"1800000000.000050"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.conversation(c).unread == 1; }));
    CHECK(e.store.conversation(c).mentions == 1);
    CHECK(e.store.findMessage(c, root)->replyCount == 2);
    // A DM thread: the same floor gate keeps a late reply from badging the DM.
    const ConvRef dm = e.conv("D1");
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread >= 4; }, 5000));
    e.store.updateConversation(dm, [](model::Conversation &x) {
        x.unread   = 0;
        x.mentions = 0;
    });
    const Ts dmRoot  = model::parseTs("1800000000.000060");
    const Ts dmFloor = model::parseTs("1800000000.000500");
    model::Message dmRootMsg;
    dmRootMsg.ts       = dmRoot;
    dmRootMsg.threadTs = dmRoot;
    dmRootMsg.user     = mira;
    dmRootMsg.text     = "dm root";
    std::vector<model::Message> dmPage;
    dmPage.push_back(std::move(dmRootMsg));
    e.store.addPage(dm, std::move(dmPage));
    e.store.updateConversation(dm, [dmRoot](model::Conversation &x) { x.lastRead = dmRoot; });
    e.be->markThreadRead(dm, dmRoot, dmFloor);
    REQUIRE(e.store.conversation(dm).unread == 0);
    REQUIRE(e.store.conversation(dm).mentions == 0);
    REQUIRE(push(envelope(
        "env-floor-dm-old",
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"late dm reply",)"
        R"("ts":"1800000000.000500","thread_ts":"1800000000.000060"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(dm, dmRoot)->replyCount == 1; }));
    CHECK(e.store.conversation(dm).unread == 0);
    CHECK(e.store.conversation(dm).mentions == 0);
    REQUIRE(push(envelope(
        "env-floor-dm-new",
        R"({"type":"message","channel":"D1","user":"UMIRA","text":"new dm reply",)"
        R"("ts":"1800000000.000600","thread_ts":"1800000000.000060"})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread == 1; }));
    CHECK(e.store.conversation(dm).mentions == 1);
    CHECK(e.store.findMessage(dm, dmRoot)->replyCount == 2);
}

TEST("slack realtime: a redelivered unloaded thread reply is dropped") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000050");
    model::Message rootMsg;
    rootMsg.ts       = root;
    rootMsg.threadTs = root;
    rootMsg.user     = e.store.findUser("UMIRA");
    rootMsg.text     = "root";
    std::vector<model::Message> history;
    history.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(history));
    REQUIRE(e.store.findMessage(c, root) != nullptr);
    REQUIRE(e.store.replies(c, root) == nullptr);
    const Ts replyTs = model::parseTs("1800000000.000300");
    int arrived = 0;
    const auto obs = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::Arrived && ch.ts == replyTs)
            ++arrived;
    });
    const std::string event =
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"thread reply",)"
        R"("ts":"1800000000.000300","thread_ts":"1800000000.000050"})";
    REQUIRE(push(envelope("env-thread-1", event)));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, root)->replyCount == 1; }));
    CHECK(arrived == 1);
    // The same event again (redelivered / seen twice): still one reply.
    REQUIRE(push(envelope("env-thread-2", event)));
    pumpFor(150);
    CHECK(e.store.findMessage(c, root)->replyCount == 1);
    CHECK(arrived == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a disconnect warning brings up an overlapping replacement") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    REQUIRE(push(R"({"type":"disconnect","reason":"warning"})"));
    REQUIRE(pumpUntil([&] { return count("ws-open") == 2 && e.socket->socketsForTest() == 1; }));
    CHECK(count("apps.connections.open") == 2);
    // The new socket delivers; the old one is gone.
    REQUIRE(push(envelope(
        "z",
        R"({"type":"message","channel":"C1","user":"UMIRA","text":"after","ts":"1800000000.000700"})"
    )));
    REQUIRE(pumpUntil([&] {
        return e.store.findMessage(e.conv("C1"), model::parseTs("1800000000.000700"));
    }));
    CHECK(pumpUntil([&] {
        json::Document d;
        d.parse(ctl("GET", "/_ctl/ws").body, nullptr);
        int n = 0;
        for (json::Value s : d.root())
            n += s["open"].boolean();
        return n == 1;
    }));
    // refresh_requested: the socket is closed on purpose and replaced.
    REQUIRE(push(R"({"type":"disconnect","reason":"refresh_requested"})"));
    REQUIRE(pumpUntil([&] { return count("ws-open") == 3 && e.socket->connected(); }));
    CHECK(e.parallel == 0);
}

TEST("slack realtime: the watchdog keeps the socket alive with pings, never closing on silence") {
    if (!haveServer())
        return;
    Env                       e;
    slack::SocketMode::Timing t;
    t.watchdogMs = 40; // staleMs stays 50 s: no suspend gap in a test
    t.backoffMs  = 20;
    e.socket->setTimingForTest(t);
    REQUIRE(e.connect());
    REQUIRE(e.live());
    // Slack never pongs them (the fake does; it changes nothing): pings go
    // out tick after tick on the one socket, which stays.
    REQUIRE(pumpUntil([&] { return count("ws-ping") >= 3; }, 5000));
    CHECK(e.socket->connected());
    CHECK(count("ws-open") == 1);
    CHECK(count("apps.connections.open") == 1);
}

TEST("slack realtime: the network coming back reconnects a dropped socket at once") {
    if (!haveServer())
        return;
    // The socket alone: a backend's safety poll would reconnect it too.
    Env                       e(false, false);
    slack::SocketMode         sock(app(), e.client, "xapp-test");
    slack::SocketMode::Timing t;
    t.backoffMs = t.backoffMaxMs = 60'000; // a retry the test would never see
    sock.setTimingForTest(t);
    std::vector<bool> connectivity;
    sock.onConnectionChanged = [&](bool connected) { connectivity.push_back(connected); };
    sock.start();
    REQUIRE(pumpUntil([&] { return sock.connected(); }, 5000));
    CHECK(connectivity == std::vector<bool>{true});
    // The OS reports the network the way main.cpp hands it on (headless
    // plat's fake reachability source).
    plat::App &pa = app();
    pa.setEventHandler([&](const plat::Event &ev) {
        if (ev.type == plat::EventType::NetworkChanged)
            sock.networkChanged(ev.online);
    });
    plat::TestHooks *hooks = pa.testHooks();
    REQUIRE(hooks);
    // Online while connected: a ping, nothing else.
    REQUIRE(hooks->simulateSystemEvent(plat::EventType::NetworkChanged, true));
    REQUIRE(pumpUntil([&] { return count("ws-ping") >= 1; }));
    CHECK(count("ws-open") == 1);
    CHECK(connectivity == std::vector<bool>{true}); // a ping is not a disconnect
    // The network drops the socket; the backoff would wait a minute.
    ctl("POST", "/_ctl/ws/close", R"({"code": 1001})");
    REQUIRE(pumpUntil([&] { return !sock.connected(); }));
    CHECK(connectivity == (std::vector<bool>{true, false}));
    REQUIRE(hooks->simulateSystemEvent(plat::EventType::NetworkChanged, false));
    pumpFor(150);
    CHECK(count("ws-open") == 1); // offline: nothing to do
    REQUIRE(hooks->simulateSystemEvent(plat::EventType::NetworkChanged, true));
    REQUIRE(pumpUntil([&] { return count("ws-open") == 2 && sock.connected(); }, 3000));
    CHECK(count("apps.connections.open") == 2);
    CHECK(connectivity == (std::vector<bool>{true, false, true}));
    pa.setEventHandler({});
    sock.stop();
}

TEST("slack realtime: contention raises the parallel-usage notice once") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    CHECK(e.parallel == 0); // alone in the pool
    // Another device joins the app's pool: the next hello counts it.
    ctl("POST", "/_ctl/ws/opt", R"({"ws_extra": 1})");
    REQUIRE(push(R"({"type":"disconnect","reason":"refresh_requested"})"));
    REQUIRE(pumpUntil([&] { return e.parallel == 1; }));
    // Throttled: another contended hello within the window says nothing.
    REQUIRE(pumpUntil([&] { return count("ws-open") == 2 && e.socket->connected(); }));
    REQUIRE(push(R"({"type":"disconnect","reason":"refresh_requested"})"));
    REQUIRE(pumpUntil([&] { return count("ws-open") == 3 && e.socket->connected(); }));
    pumpFor(100);
    CHECK(e.parallel == 1);
}

TEST("slack realtime: the session DM activity sweep reconciles unread counts") {
    if (!haveServer())
        return;
    Env e(false, false); // OAuth: no client.counts or Socket Mode
    REQUIRE(e.connect());
    const ConvRef dm = e.conv("D1");
    REQUIRE(dm != kNoConv);
    REQUIRE(pumpUntil([&] { return count("conversations.info") > 0; }, 5000));
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread == 4; }, 5000));
    CHECK(e.store.conversation(dm).mentions == 4);
    CHECK(e.store.conversation(dm).lastRead == model::parseTs("1700000000.000000"));
}

TEST("slack realtime: a reconnect backfills the roster and the DM badges") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef dm = e.conv("D1");
    REQUIRE(dm != kNoConv);
    // OAuth's initial roster enrichment also reads conversations.info. Wait
    // for that snapshot, then change the fake answer so this test verifies
    // that reconnect resync applies the newer unread count.
    REQUIRE(pumpUntil(
        [&] {
            return count("conversations.info") > 0 && e.store.conversation(dm).unread == 4;
        },
        5000
    ));
    const int lists = count("users.conversations");
    set(R"({
      "conversations.info?channel=D1": {"ok": true, "channel": {
        "id": "D1", "is_im": true, "user": "UMIRA",
        "unread_count": 7, "last_read": "1700000000.000000",
        "latest": {"ts": "1700000500.000000"}
      }}
    })");
    // Slack drops the socket: a later hello is a reconnect after a gap.
    ctl("POST", "/_ctl/ws/close", R"({"code": 1001})");
    REQUIRE(pumpUntil([&] { return count("ws-open") == 2 && e.socket->connected(); }));
    REQUIRE(pumpUntil([&] { return count("users.conversations") > lists; }));
    // resyncUnreads: conversations.info on the DM, merged upward.
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread == 7; }, 5000));
    CHECK(e.store.conversation(dm).mentions == 7);
    CHECK(e.store.conversation(dm).lastRead == model::parseTs("1700000000.000000"));
}

TEST("slack realtime: reconnect resync clears DMs read on another client") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef dm = e.conv("D1");
    REQUIRE(dm != kNoConv);

    const auto reconnect = [&](int opens) {
        ctl("POST", "/_ctl/ws/close", R"({"code": 1001})");
        REQUIRE(pumpUntil([&] { return count("ws-open") == opens && e.socket->connected(); }));
    };

    reconnect(2);
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread == 4; }, 5000));
    CHECK(e.store.conversation(dm).mentions == 4);
    const int firstSweep = count("conversations.info");

    // Another Slack client reads the DM after our first reconnect. The next
    // server snapshot must clear the stale local badge, not max it forever.
    set(R"({"conversations.info?channel=D1": {"ok": true, "channel": {
        "id": "D1", "is_im": true, "user": "UMIRA",
        "unread_count": 0, "mention_count": 0,
        "last_read": "1700000600.000000",
        "latest": {"ts": "1700000600.000000"}
    }}})");
    pumpFor(1400); // the reconnect unread sweep is throttled to two minutes
    reconnect(3);
    REQUIRE(pumpUntil([&] { return count("conversations.info") > firstSweep; }, 5000));
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).lastRead ==
                                    model::parseTs("1700000600.000000"); }, 5000));
    CHECK(e.store.conversation(dm).unread == 0);
    CHECK(e.store.conversation(dm).mentions == 0);
}

TEST("slack realtime: reconnect resync clears a DM read remotely after local Mark unread") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef dm = e.conv("D1");
    REQUIRE(dm != kNoConv);

    const auto reconnect = [&](int opens) {
        ctl("POST", "/_ctl/ws/close", R"({"code": 1001})");
        REQUIRE(pumpUntil([&] { return count("ws-open") == opens && e.socket->connected(); }));
    };

    // OAuth initial sweep fills the DM badge. Mark unread locally, wait for
    // conversations.mark to be confirmed, then have another client read it.
    reconnect(2);
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread == 4; }, 5000));
    const Ts target = model::parseTs("1700000200.000000");
    e.be->markUnread(dm, target);
    REQUIRE(pumpUntil([&] { return count("conversations.mark") >= 1; }, 5000));
    pumpFor(150); // the confirmation callback has run
    CHECK(e.store.conversation(dm).lastRead == target - 1);
    const int firstSweep = count("conversations.info");

    set(R"({"conversations.info?channel=D1": {"ok": true, "channel": {
        "id": "D1", "is_im": true, "user": "UMIRA",
        "unread_count": 0, "mention_count": 0,
        "last_read": "1700000600.000000",
        "latest": {"ts": "1700000600.000000"}
    }}})");
    pumpFor(1400); // the reconnect unread sweep is throttled to two minutes
    reconnect(3);
    REQUIRE(pumpUntil([&] { return count("conversations.info") > firstSweep; }, 5000));
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).lastRead ==
                                    model::parseTs("1700000600.000000"); }, 5000));
    CHECK(e.store.conversation(dm).unread == 0);
    CHECK(e.store.conversation(dm).mentions == 0);
}

TEST("slack realtime: a stale DM conversations.info answer cannot resurrect a local read") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef dm = e.conv("D1");
    REQUIRE(dm != kNoConv);
    const auto reconnect = [&](int opens) {
        ctl("POST", "/_ctl/ws/close", R"({"code": 1001})");
        REQUIRE(pumpUntil([&] { return count("ws-open") == opens && e.socket->connected(); }));
    };
    reconnect(2);
    REQUIRE(pumpUntil([&] { return e.store.conversation(dm).unread == 4; }, 5000));

    const Ts latest = model::parseTs("1700000500.000000");
    e.be->markRead(dm, latest);
    REQUIRE(e.store.conversation(dm).lastRead == latest);
    CHECK(e.store.conversation(dm).unread == 0);

    // A conversations.info taken before the local read arrives during the
    // reconnect sweep: it cannot restore the old cursor or the badge.
    script("conversations.info", R"([{"ok": true, "__delay": 0.5, "channel": {
        "id": "D1", "is_im": true, "user": "UMIRA",
        "unread_count": 4, "mention_count": 4,
        "last_read": "1700000000.000000",
        "latest": {"ts": "1700000500.000000"}
    }}])");
    pumpFor(1400); // the reconnect unread sweep is throttled to two minutes
    const int before = count("conversations.info");
    reconnect(3);
    REQUIRE(pumpUntil([&] { return count("conversations.info") > before; }, 5000));
    pumpFor(1200); // the delayed stale answer lands
    CHECK(e.store.conversation(dm).lastRead == latest);
    CHECK(e.store.conversation(dm).unread == 0);
    CHECK(e.store.conversation(dm).mentions == 0);
}

TEST("slack realtime: a reconnect soon after a full DM sweep asks only the most active") {
    if (!haveServer())
        return;
    // 30 DMs: more than a short sweep takes.
    std::string list = R"({"users.conversations": {"ok": true, "channels": [)";
    for (int i = 0; i < 30; ++i)
        list += str::concat(
            {i ? "," : "",
             R"({"id": "D)",
             str::number(100 + i),
             R"(", "is_im": true, "user": "U)",
             str::number(100 + i),
             "\"}"}
        );
    list += R"(], "response_metadata": {"next_cursor": ""}}})";
    Env e(false, true, {}, list.c_str());
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const auto reconnect = [&](int opens) {
        ctl("POST", "/_ctl/ws/close", R"({"code": 1001})");
        REQUIRE(pumpUntil([&] { return count("ws-open") == opens && e.socket->connected(); }));
    };
    // A sweep's calls past `from`: waited for (the paced lane stalls under
    // load), then a quiet spell for any beyond them.
    const auto swept = [](int from, int expect) {
        pumpUntil([&] { return count("conversations.info") - from >= expect; }, 5000);
        pumpFor(300);
        return count("conversations.info") - from;
    };
    // The DM activity sweep after connect first.
    int infos = swept(0, 30);
    REQUIRE(infos == 30);
    reconnect(2);
    CHECK(swept(infos, 30) == 30); // the first: every DM
    // Past the 2 min gap (1.2 s here), inside the full sweep's 10 min (6 s).
    pumpFor(1000);
    infos = count("conversations.info");
    reconnect(3);
    CHECK(swept(infos, 24) == 24);
}

TEST("slack realtime: user group events patch the groups; only the unclear reload them") {
    if (!haveServer())
        return;
    Env e(false, true, {}, R"({"usergroups.list": {"ok": true, "usergroups": [
        {"id": "S1", "handle": "eng", "name": "Eng", "users": ["UMIRA"]}]}})");
    REQUIRE(e.connect());
    REQUIRE(e.live());
    REQUIRE(pumpUntil([&] { return e.store.findUsergroup("S1") != nullptr; }, 3000));
    CHECK(e.store.myGroups.empty());
    const int lists = count("usergroups.list");
    REQUIRE(push(envelope("a", R"({"type":"subteam_self_added","subteam_id":"S1"})")));
    REQUIRE(pumpUntil([&] { return e.store.myGroups.size() == 1; }));
    REQUIRE(push(envelope(
        "b",
        R"({"type":"subteam_updated","subteam":{"id":"S1","handle":"core","name":"Core","date_delete":0}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.findUsergroup("S1")->handle == "core"; }));
    CHECK(e.store.findUsergroup("S1")->mine); // no member list in it: kept
    REQUIRE(push(envelope(
        "c",
        R"({"type":"subteam_created","subteam":{"id":"S9","handle":"ops","name":"Ops","date_delete":0,"users":["UME"]}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.myGroups.size() == 2; }));
    REQUIRE(push(envelope(
        "d",
        R"({"type":"subteam_members_changed","subteam_id":"S9","added_users":[],"removed_users":["UME"]})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.myGroups.size() == 1; }));
    REQUIRE(push(envelope("e", R"({"type":"subteam_self_removed","subteam_id":"S1"})")));
    REQUIRE(pumpUntil([&] { return e.store.myGroups.empty(); }));
    pumpFor(200); // past the reload's debounce (20 ms here)
    CHECK(count("usergroups.list") == lists);
    // A group we don't hold: read them all again.
    REQUIRE(push(envelope("f", R"({"type":"subteam_self_added","subteam_id":"S5"})")));
    REQUIRE(pumpUntil([&] { return count("usergroups.list") > lists; }, 3000));
}

TEST("slack realtime: an away author posting is probed once, not per message") {
    if (!haveServer())
        return;
    Env e;
    e.be->setWindowVisible(false); // no presence rounds: only the probes count
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const auto probes = [] {
        int       n = 0;
        const Log l;
        for (json::Value r : l.entries())
            n += r["method"].str() == "users.getPresence" && r["form"]["user"].str() == "UMIRA";
        return n;
    };
    pumpFor(200);
    const int before = probes();
    for (int i = 0; i < 3; ++i) {
        REQUIRE(push(envelope(
            str::concat({"m", str::number(i)}),
            str::concat(
                {R"({"type":"message","channel":"C1","user":"UMIRA","text":"hi","ts":"18000000)",
                 str::number(10 + i),
                 R"(.000100"})"}
            )
        )));
        pumpFor(100);
    }
    REQUIRE(pumpUntil([&] {
        return e.store.findMessage(e.conv("C1"), model::parseTs("1800000012.000100")) != nullptr;
    }));
    CHECK(probes() - before == 1);
    // Another workspace's message is not mapped: its author stays unknown here.
    REQUIRE(push(envelope(
        "x",
        R"({"type":"message","channel":"CZ","user":"UFOREIGN","text":"x","ts":"1800000020.000100"})",
        "T2"
    )));
    pumpFor(200);
    CHECK(e.store.findUser("UFOREIGN") == model::kNoUser);
}

TEST("slack realtime: a push workspace polls only as a safety net") {
    if (!haveServer())
        return;
    {
        Env e;
        REQUIRE(e.connect());
        REQUIRE(e.live());
        const int lists = count("users.conversations");
        pumpFor(1500); // 2.5 roster gaps at 100× speed
        CHECK(count("users.conversations") == lists);
    }
    {
        Env e(false, false);
        REQUIRE(e.connect());
        CHECK_FALSE(e.be->hasRealtimePush());
        const int lists = count("users.conversations");
        REQUIRE(pumpUntil([&] { return count("users.conversations") > lists; }, 3000));
    }
    {
        // A session workspace never takes the app's socket.
        Env e(true, true);
        CHECK_FALSE(e.be->hasRealtimePush());
        REQUIRE(e.connect());
        pumpFor(100);
        CHECK(count("apps.connections.open") == 0);
    }
}

TEST("slack realtime: a missed message re-establishes the socket") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    e.be->setActiveConversation(e.conv("C1"), 0);
    // The open chat's poll finds what the socket never pushed.
    set(R"({"conversations.history": {"ok": true, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first", "ts": "1800000000.000800"}],
        "has_more": false}})");
    REQUIRE(pumpUntil(
        [&] { return e.store.findMessage(e.conv("C1"), model::parseTs("1800000000.000800")); }, 5000
    ));
    set(R"({"conversations.history": {"ok": true, "messages": [
        {"type": "message", "user": "UMIRA", "text": "missed", "ts": "1800000000.000900"},
        {"type": "message", "user": "UMIRA", "text": "first", "ts": "1800000000.000800"}],
        "has_more": false}})");
    REQUIRE(pumpUntil(
        [&] { return e.store.findMessage(e.conv("C1"), model::parseTs("1800000000.000900")); }, 5000
    ));
    REQUIRE(pumpUntil([&] { return count("apps.connections.open") == 2; }));
    REQUIRE(pumpUntil([&] { return e.socket->connected() && e.socket->socketsForTest() == 1; }));
}

TEST("slack realtime: a rejected token is refreshed once and the call re-issued") {
    if (!haveServer())
        return;
    slack::Credentials cr;
    cr.refreshToken = "xoxe-1";
    Env e(false, false, cr);
    script("auth.test", R"([{"ok": false, "error": "invalid_auth"}])");
    set(R"({"oauth.v2.access": {"ok": true, "access_token": "xoxp-new", "refresh_token": "xoxe-2",
            "expires_in": 43200}})");
    REQUIRE(e.connect());
    CHECK(e.lostAuth.empty());
    Log log;
    REQUIRE(log.count("oauth.v2.access") == 1);
    const json::Value form = log.get("oauth.v2.access")["form"];
    CHECK_STR(std::string(form["grant_type"].str()), "refresh_token");
    CHECK_STR(std::string(form["client_id"].str()), "cid");
    CHECK_STR(std::string(form["client_secret"].str()), "csecret");
    CHECK_STR(std::string(form["refresh_token"].str()), "xoxe-1");
    // auth.test went again, with the new token; so does everything after.
    CHECK(log.count("auth.test") == 2);
    CHECK_STR(std::string(log.get("auth.test", 1)["auth"].str()), "Bearer xoxp-new");
    CHECK_STR(std::string(log.get("users.list")["auth"].str()), "Bearer xoxp-new");
    // Persisted through the owner.
    REQUIRE(e.saved.size() == 1);
    CHECK_STR(e.saved[0].token, "xoxp-new");
    CHECK_STR(e.saved[0].refreshToken, "xoxe-2");
    CHECK(e.saved[0].expiresAt > base::nowSecs() + 43000);
}

TEST(
    "slack realtime: calls wait while the token refreshes; a late rejection doesn't refresh again"
) {
    if (!haveServer())
        return;
    slack::Credentials cr;
    cr.refreshToken = "xoxe-1";
    Env e(false, false, cr);
    REQUIRE(e.connect());
    const ConvRef c1 = e.conv("C1"), d1 = e.conv("D1");
    REQUIRE(c1 != kNoConv && d1 != kNoConv);
    // The token is refused; the refresh takes a while to answer. The second
    // call, out on the old token too, hears so only after the refresh
    // started: it must not spend the next refresh token.
    set(R"({"oauth.v2.access": {"ok": true, "access_token": "xoxp-new", "refresh_token": "xoxe-2",
            "expires_in": 43200, "__delay": 0.4}})");
    script("stars.add", R"([{"ok": false, "error": "invalid_auth"},
                            {"ok": false, "error": "invalid_auth", "__delay": 0.15},
                            {"ok": true}])");
    e.be->setStarred(c1, true);
    e.be->setStarred(d1, true);
    REQUIRE(pumpUntil([&] { return Log().count("oauth.v2.access") == 1; }));
    // Issued during the refresh: held, then sent on the new token.
    e.be->setStarred(c1, false);
    REQUIRE(pumpUntil([&] { return Log().count("stars.add") == 4; }, 5000));
    REQUIRE(pumpUntil([&] { return Log().count("stars.remove") == 1; }, 5000));
    pumpFor(200);
    Log log;
    CHECK(log.count("oauth.v2.access") == 1);
    for (int i = 2; i < 4; ++i)
        CHECK_STR(std::string(log.get("stars.add", i)["auth"].str()), "Bearer xoxp-new");
    CHECK_STR(std::string(log.get("stars.remove")["auth"].str()), "Bearer xoxp-new");
    CHECK(e.lostAuth.empty());
}

TEST("slack realtime: a dead refresh token signs out; a transient failure doesn't") {
    if (!haveServer())
        return;
    slack::Credentials cr;
    cr.refreshToken = "xoxe-1";
    {
        Env e(false, false, cr);
        script("auth.test", R"([{"ok": false, "error": "token_expired"}])");
        set(R"({"oauth.v2.access": {"ok": false, "error": "invalid_refresh_token"}})");
        bool        called = false;
        std::string err;
        e.be->connect([&](bool, const std::string &x) {
            called = true;
            err    = x;
        });
        REQUIRE(pumpUntil([&] { return called && !e.lostAuth.empty(); }));
        CHECK_STR(e.lostAuth, "invalid_refresh_token");
        CHECK_STR(err, "token_expired"); // what the call itself got: a dead sign-in
    }
    {
        Env e(false, false, cr);
        script("auth.test", R"([{"ok": false, "error": "invalid_auth"}])");
        set(R"({"oauth.v2.access": {"ok": false, "error": "internal_error"}})");
        std::string err;
        bool        called = false;
        e.be->connect([&](bool, const std::string &x) {
            called = true;
            err    = x;
        });
        REQUIRE(pumpUntil([&] { return called; }));
        CHECK_STR(err, "token_refresh_failed");
        pumpFor(100);
        CHECK(e.lostAuth.empty());
    }
    {
        // Still rejected after a "successful" refresh: no second refresh.
        Env e(false, false, cr);
        script("auth.test", R"([{"ok": false, "error": "invalid_auth"},
                                {"ok": false, "error": "invalid_auth"}])");
        set(R"({"oauth.v2.access": {"ok": true, "access_token": "xoxp-new"}})");
        bool called = false;
        e.be->connect([&](bool, const std::string &) { called = true; });
        REQUIRE(pumpUntil([&] { return called && !e.lostAuth.empty(); }));
        CHECK(count("oauth.v2.access") == 1);
        CHECK_STR(e.lostAuth, "invalid_auth");
    }
}

TEST("slack realtime: a token close to expiry is refreshed ahead of time") {
    if (!haveServer())
        return;
    slack::Credentials cr;
    cr.refreshToken = "xoxe-1";
    cr.expiresAt    = base::nowSecs() + 600; // inside the 1 h window
    Env e(
        false,
        false,
        cr,
        R"({"oauth.v2.access": {"ok": true, "access_token": "xoxp-new", "expires_in": 43200}})"
    );
    REQUIRE(pumpUntil([&] { return e.saved.size() == 1; }));
    CHECK_STR(e.be->auth().token, "xoxp-new");
    // Healthy now: the periodic check leaves it alone.
    pumpFor(1500);
    CHECK(count("oauth.v2.access") == 1);
}

TEST("slack realtime: the presence link holds an RTM socket with the d cookie") {
    if (!haveServer())
        return;
    Env                 e(true, false);
    slack::RtmPresence *rtm = e.be->presenceLinkForTest();
    REQUIRE(rtm != nullptr);
    CHECK(e.be->presenceLink() == Link::Off);
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
    Log log;
    CHECK_STR(std::string(log.get("ws-open")["cookie"].str()), "d=xoxd-test");
    CHECK_STR(std::string(log.get("rtm.connect")["auth"].str()), "Bearer xoxc-test");
    // Active at once: a tickle right after hello.
    REQUIRE(pumpUntil([&] { return Log().frame("ws:rtm", "tickle"); }));
    // Native drops it.
    e.be->setPresenceMode(Mode::Native);
    CHECK(e.be->presenceLink() == Link::Off);
    CHECK_FALSE(rtm->connected());
    // An OAuth workspace has none.
    Env o(false, false);
    CHECK(o.be->presenceLinkForTest() == nullptr);
}

TEST("slack realtime: RTM typing is sent, received and expires") {
    if (!haveServer())
        return;
    Env e(true, false);
    REQUIRE(e.connect());
    const ConvRef c = e.conv("D1");
    REQUIRE(c != kNoConv);
    const auto mira = e.store.findUser("UMIRA");
    REQUIRE(mira != model::kNoUser);
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
    const std::string conn(Log().get("ws-open")["form"]["conn"].str());
    REQUIRE(str::startsWith(conn, "rtm-"));
    REQUIRE(push(R"({"type":"user_typing","channel":"D1","user":"UMIRA"})", conn));
    REQUIRE(pumpUntil([&] { return !e.store.typing(c).empty(); }));
    CHECK(e.store.typing(c)[0].user == mira);
    CHECK(e.store.typing(c)[0].thread == 0);
    e.be->userTyping(c, 0);
    REQUIRE(pumpUntil([&] { return Log().frame("ws:rtm", R"("type":"typing")"); }));
    REQUIRE(pumpUntil([&] { return e.store.typing(c).empty(); }, 2000));
    // Native mode deliberately doesn't open an RTM socket just for typing.
    e.be->setPresenceMode(Mode::Native);
    e.be->userTyping(c, 0);
    CHECK(e.be->presenceLink() == Link::Off);
}

TEST("slack realtime: DND schedule is distinct from active presence") {
    json::Document d;
    REQUIRE(d.parse(
        std::string(R"({"dnd_enabled":true,"next_dnd_start_ts":150,"next_dnd_end_ts":250})"),
        nullptr
    ));
    CHECK_FALSE(slack::mapjson::dndPaused(d.root(), 149));
    CHECK(slack::mapjson::dndPaused(d.root(), 150));
    CHECK(slack::mapjson::dndPaused(d.root(), 249));
    CHECK_FALSE(slack::mapjson::dndPaused(d.root(), 250));
    REQUIRE(d.parse(std::string(R"({"snooze_enabled":true,"dnd_enabled":false})"), nullptr));
    CHECK(slack::mapjson::dndPaused(d.root(), 300));
}

TEST("slack realtime: the presence link reconnects without pongs and idles while unused") {
    if (!haveServer())
        return;
    Env                        e(true, false);
    slack::RtmPresence        *rtm = e.be->presenceLinkForTest();
    slack::RtmPresence::Timing t;
    t.pingMs         = 30;
    t.reconnectMinMs = 20;
    t.reconnectMaxMs = 100;
    t.idleMs         = 400;
    rtm->setTimingForTest(t);
    ctl("POST", "/_ctl/ws/opt", R"({"rtm_nopong": true})");
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
    // Two unanswered pings: a fresh rtm.connect.
    REQUIRE(pumpUntil([&] { return count("rtm.connect") >= 2; }, 5000));
    ctl("POST", "/_ctl/ws/opt", R"({"rtm_nopong": false})");
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active && rtm->connected(); }));
    // WhileUsing: no input for idleMs drops it; input brings it back.
    e.be->setPresenceMode(Mode::WhileUsing);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Idle; }, 5000));
    CHECK_FALSE(rtm->connected());
    e.be->noteUserActivity();
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
}

TEST("slack realtime: the presence link streams Slack Connect partners' presence") {
    if (!haveServer())
        return;
    // UEXT is a Slack Connect DM partner: not in users.list, and
    // users.getPresence answers user_not_found for them.
    Env e(true, false, {}, R"({
     "users.conversations": {"ok": true, "channels": [
         {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
         {"id": "D1", "is_im": true, "user": "UMIRA"},
         {"id": "D2", "is_im": true, "user": "UEXT"}],
       "response_metadata": {"next_cursor": ""}},
     "users.info?user=UEXT": {"ok": true, "user": {"id": "UEXT", "name": "ext",
         "profile": {"real_name": "Ext Partner"}}},
     "users.getPresence?user=UEXT": {"ok": false, "error": "user_not_found"}
    })");
    REQUIRE(e.connect());
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
    // The full set, the external partner only (Mira answers getPresence).
    REQUIRE(pumpUntil([&] { return rtmFrames(R"("presence_sub")") > 0; }, 5000));
    CHECK(rtmFrames(R"({"type":"presence_sub","ids":["UEXT"]})") == 1);
    // Their presence_change, single and batched.
    const model::UserRef ext = e.store.findUser("UEXT");
    REQUIRE(ext != model::kNoUser);
    CHECK_FALSE(e.store.user(ext).active);
    sendRtm(R"({"type":"presence_change","user":"UEXT","presence":"active"})");
    REQUIRE(pumpUntil([&] { return e.store.user(ext).active; }));
    sendRtm(R"({"type":"presence_change","users":["UEXT"],"presence":"away"})");
    REQUIRE(pumpUntil([&] { return !e.store.user(ext).active; }));
    // Unchanged set: not re-sent per presence round.
    pumpFor(1500);
    CHECK(rtmFrames(R"("presence_sub")") == 1);
    // A new socket subscribes to nobody: the set goes again after its hello.
    ctl("POST", "/_ctl/ws/close", R"({"conn":")" + openRtm() + R"(","code":1001})");
    REQUIRE(pumpUntil([&] { return rtmFrames(R"("presence_sub")") == 2; }, 5000));
}

TEST("slack realtime: a message frame on the presence link polls its conversation at once") {
    if (!haveServer())
        return;
    // A session workspace: message delivery is polling, but the presence
    // socket already receives every message event — it brings the poll
    // forward instead of waiting out the cadence.
    Env e(true, false);
    REQUIRE(e.connect());
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    e.be->setActiveConversation(c, 0);
    // Hidden window: the tick's own poll of the open chat is a minute out
    // (600 ms at this suite's speed), so a poll inside that window is the
    // frame's doing.
    e.be->setWindowVisible(false);
    auto histCount = [](const char *channel) {
        const Log l;
        int       n = 0;
        for (json::Value r : l.entries())
            n += r["method"].str() == "conversations.history" &&
                 r["form"]["channel"].str() == channel;
        return n;
    };
    // Prime: one poll lands, so the next tick poll is a full gap away.
    const int primed = histCount("C1");
    REQUIRE(pumpUntil([&] { return histCount("C1") > primed; }, 3000));
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000400.000000", "user": "UMIRA",
               "text": "over the socket"}]}})");
    const int before = histCount("C1");
    sendRtm(
        R"({"type":"message","channel":"C1","user":"UMIRA","ts":"1700000400.000000","text":"over the socket"})"
    );
    REQUIRE(pumpUntil([&] { return histCount("C1") > before; }, 300));
    REQUIRE(pumpUntil(
        [&] { return e.store.findMessage(c, model::parseTs("1700000400.000000")) != nullptr; }, 3000
    ));
    // A frame for a conversation we don't have polls nothing.
    const int known = histCount("C1");
    sendRtm(
        R"({"type":"message","channel":"C404","user":"UMIRA","ts":"1700000500.000000","text":"boo"})"
    );
    pumpFor(250);
    CHECK(histCount("C1") == known);
}

TEST("slack realtime: a background message frame brings client.counts forward") {
    if (!haveServer())
        return;
    const char *counts = R"({
      "client.counts": {"ok": true,
        "channels": [{"id": "C1", "latest": "1700000000.000000",
                      "last_read": "1700000000.000000", "has_unreads": false}],
        "ims": [{"id": "D1", "latest": "1700000000.000000",
                 "last_read": "1700000000.000000", "dm_count": 0, "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts, "10");
    REQUIRE(e.connect());
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
    const ConvRef open = e.conv("C1"), other = e.conv("D1");
    REQUIRE(open != kNoConv && other != kNoConv);
    e.be->setActiveConversation(open, 0);
    // Past the 3 s socket arrival gap (300 ms at 10x) and still before the
    // routine 10 s client.counts poll (1 s at 10x).
    REQUIRE(pumpUntil([&] { return count("client.counts") >= 1; }, 3000));
    pumpFor(350);
    set(R"({
      "client.counts": {"ok": true,
        "channels": [{"id": "C1", "latest": "1700000000.000000",
                      "last_read": "1700000000.000000", "has_unreads": false}],
        "ims": [{"id": "D1", "latest": "1700000400.000000",
                 "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}],
        "mpims": []},
      "conversations.history?channel=D1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1700000400.000000", "user": "UMIRA",
         "text": "for the other chat"}]}
    })");
    const int before = count("client.counts");
    sendRtm(
        R"({"type":"message","channel":"D1","user":"UMIRA","ts":"1700000400.000000","text":"for the other chat"})"
    );
    REQUIRE(pumpUntil([&] { return count("client.counts") > before; }, 450));
    REQUIRE(pumpUntil(
        [&] { return e.store.findMessage(other, model::parseTs("1700000400.000000")) != nullptr; }, 3000
    ));
}

TEST("slack realtime: the presence link keeps teammates' statuses current (issue #272)") {
    if (!haveServer())
        return;
    // A session workspace: no Socket Mode, so the RTM link is the only push.
    Env e(true, false);
    REQUIRE(e.connect());
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Active; }));
    const model::UserRef mira = e.store.findUser("UMIRA");
    REQUIRE(mira != model::kNoUser);
    sendRtm(
        R"({"type":"user_status_changed","user":{"id":"UMIRA","name":"mira","profile":{"real_name":"Mira","status_text":"Lunch","status_emoji":":taco:"}}})"
    );
    REQUIRE(pumpUntil([&] { return e.store.user(mira).statusText == "Lunch"; }));
    CHECK(e.store.user(mira).statusEmoji == "taco");
    // Cleared elsewhere: a user_change without a status.
    sendRtm(
        R"({"type":"user_change","user":{"id":"UMIRA","name":"mira","profile":{"real_name":"Mira"}}})"
    );
    REQUIRE(pumpUntil([&] { return e.store.user(mira).statusText.empty(); }));
    CHECK(e.store.user(mira).statusEmoji.empty());
    // Someone we don't hold isn't interned.
    sendRtm(
        R"({"type":"user_change","user":{"id":"UNOBODY","name":"x","profile":{"real_name":"X"}}})"
    );
    pumpFor(300);
    CHECK(e.store.findUser("UNOBODY") == model::kNoUser);
}

TEST("slack realtime: rtm.connect refusing the token makes the link unavailable") {
    if (!haveServer())
        return;
    Env e(true, false);
    set(R"({"rtm.connect": {"ok": false, "error": "not_allowed_token_type"}})");
    e.be->setPresenceMode(Mode::WhileRunning);
    REQUIRE(pumpUntil([&] { return e.be->presenceLink() == Link::Unavailable; }));
    pumpFor(200);
    CHECK(count("rtm.connect") == 1); // given up, not retried into a rate limit
}

TEST("slack realtime: a huddle_thread starts a live huddle, its edit ends it") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(e.live());
    const ConvRef c = e.conv("C1");
    REQUIRE(push(envelope(
        "h-1",
        R"({"type":"message","subtype":"huddle_thread","channel":"C1","ts":"1800000000.000700",
            "text":"","room":{"call_family":"huddle","huddle_link":"https://app.slack.com/huddle/T1/C1",
            "participants":["UMIRA"],"date_start":1800000000,"date_end":0}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.conversation(c).huddleActive; }));
    CHECK_STR(e.store.conversation(c).huddleLink, "https://app.slack.com/huddle/T1/C1");
    // The message itself arrives too: a huddle row (no Slackbot author).
    const model::Message *m = e.store.findMessage(c, model::parseTs("1800000000.000700"));
    REQUIRE(m && m->isHuddle());
    CHECK(!m->extra->huddle.ended);
    // Slack edits it when the huddle ends (date_end as a string).
    REQUIRE(push(envelope(
        "h-2",
        R"({"type":"message","subtype":"message_changed","channel":"C1",
            "message":{"type":"message","subtype":"huddle_thread","ts":"1800000000.000700","text":"",
            "room":{"call_family":"huddle","participants":[],"participant_history":["UMIRA","UME"],
                    "date_start":1800000000,"date_end":"1800000600"}}})"
    )));
    REQUIRE(pumpUntil([&] { return !e.store.conversation(c).huddleActive; }));
    m = e.store.findMessage(c, model::parseTs("1800000000.000700"));
    REQUIRE(m && m->isHuddle());
    CHECK(m->extra->huddle.ended);
    CHECK(m->extra->huddle.attendees.size() == 2);
}

TEST("slack realtime: a conversation found dead is never looked up again, across restarts") {
    if (!haveServer())
        return;
    cache::WorkspaceCache::remove(app(), "slack:T1");
    {
        Env e;
        e.be->openCache(cache::WorkspaceCache::dirFor(app(), "slack:T1"));
        REQUIRE(e.connect());
        REQUIRE(e.live());
        REQUIRE(push(envelope(
            "d-1",
            R"({"type":"message","channel":"CX","user":"UX","text":"1","ts":"1800000000.000800"})"
        )));
        REQUIRE(pumpUntil([&] { return e.be->isDead("CX"); }));
    }
    Env e;
    e.be->openCache(cache::WorkspaceCache::dirFor(app(), "slack:T1"));
    REQUIRE(e.connect());
    REQUIRE(e.live());
    REQUIRE(push(envelope(
        "d-2",
        R"({"type":"message","channel":"CX","user":"UX","text":"2","ts":"1800000000.000900"})"
    )));
    fakeslack::pumpFor(200);
    // (the DM sweep may ask about D1; nothing asks about CX)
    int       asked = 0;
    const Log log; // outlives the loop (a temporary in the range would not)
    for (json::Value r : log.entries())
        asked += r["method"].str() == "conversations.info" && r["form"]["channel"].str() == "CX";
    CHECK(asked == 0);
    e.be.reset();
    cache::WorkspaceCache::remove(app(), "slack:T1");
}


TEST("slack realtime: an empty conversation's first counts move delivers the message") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "100");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(e.store.conversation(d).latest == 0);
    REQUIRE(e.store.conversation(d).unread == 0);
    REQUIRE(pumpUntil([&] { return Log().count("client.counts") >= 1; }, 1000));
    pumpFor(50);
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts ts = model::parseTs("1800000100.000000");
    set(R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "1800000100.000000",
                 "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}],
        "mpims": []},
      "conversations.history?channel=D1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm",
         "ts": "1800000100.000000"}]}
    })");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, ts) != nullptr; }, 3000));
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    CHECK(e.store.conversation(d).latest == ts);
    pumpFor(300);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: an empty OAuth conversation's first roster activity at the new ts delivers") {
    if (!haveServer())
        return;
    Env e(false, false);
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(e.store.conversation(c).latest == 0);
    int        arrivals = 0;
    const auto obs      = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == c)
            ++arrivals;
    });
    const Ts ts = model::parseTs("1800000100.000000");
    set(R"({
      "users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
         "latest": "1800000100.000000", "last_read": "1700000000.000000",
         "unread_count": 1},
        {"id": "D1", "is_im": true, "user": "UMIRA"}],
       "response_metadata": {"next_cursor": ""}},
      "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first in empty channel",
         "ts": "1800000100.000000"}]}
    })");
    e.be->reloadConversationsForTest();
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts) != nullptr; }, 3000));
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(c).unread == 1);
    CHECK(e.store.conversation(c).mentions == 0);
    CHECK(e.store.conversation(c).latest == ts);
    e.store.unobserve(obs);
}

TEST("slack realtime: background rotation delivers the first message of an empty chat") {
    if (!haveServer())
        return;
    Env e(
        false,
        false,
        {},
        R"({"users.conversations": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true}],
            "response_metadata": {"next_cursor": ""}}})",
        "200"
    );
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(e.store.conversation(c).latest == 0);
    int        arrivals = 0;
    const auto obs      = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == c)
            ++arrivals;
    });
    // First background rotation: an empty page primes (and confirms empty).
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "C1") >= 1; }, 1500
    ));
    pumpFor(100);
    REQUIRE(e.store.findMessage(c, model::parseTs("1800000200.000000")) == nullptr);
    const Ts ts = model::parseTs("1800000200.000000");
    set(R"({
      "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first here",
         "ts": "1800000200.000000"}]}
    })");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts) != nullptr; }, 3000));
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(c).unread == 1);
    CHECK(e.store.conversation(c).mentions == 0);
    CHECK(e.store.conversation(c).latest == ts);
    // The next rotation sees the same message and must not deliver it again.
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "C1") >= 3; }, 2500
    ));
    pumpFor(100);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(c).unread == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a priming background poll does not swallow the first roster activity") {
    if (!haveServer())
        return;
    Env e(
        false,
        false,
        {},
        R"({"users.conversations": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true}],
            "response_metadata": {"next_cursor": ""}},
            "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "user": "UMIRA", "text": "first after empty",
               "ts": "1800000300.000000"}]}})",
        "200"
    );
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(e.store.conversation(c).latest == 0);
    int        arrivals = 0;
    const auto obs      = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == c)
            ++arrivals;
    });
    // The first background rotation sees the non-empty page and only primes.
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "C1") >= 1; }, 2500
    ));
    pumpFor(100);
    const Ts ts = model::parseTs("1800000300.000000");
    CHECK(e.store.findMessage(c, ts) == nullptr);
    // The roster then reports its first real activity from the zero baseline.
    set(R"({"users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
         "latest": "1800000300.000000", "last_read": "1700000000.000000", "unread_count": 1}],
      "response_metadata": {"next_cursor": ""}}})");
    e.be->reloadConversationsForTest();
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts) != nullptr; }, 3000));
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(c).unread == 1);
    CHECK(e.store.conversation(c).mentions == 0);
    CHECK(e.store.conversation(c).latest == ts);
    pumpFor(200);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(c).unread == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a priming poll does not swallow counts activity for an unloaded chat") {
    if (!haveServer())
        return;
    const std::string extra = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []},
      "users.conversations": {"ok": true, "channels": [],
        "response_metadata": {"next_cursor": ""}},
      "conversations.history?channel=D1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm in unloaded chat",
         "ts": "1800000400.000000"}]}
    })";
    Env e(true, false, {}, extra.c_str(), "200");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return Log().count("client.counts") >= 1; }, 1000));
    pumpFor(50);
    REQUIRE(e.conv("D1") == kNoConv);
    // Hold the next zero counts answer across the background priming poll.
    script(
        "client.counts",
        R"([{"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "0",
            "last_read": "0", "dm_count": 0, "has_unreads": false}],
            "mpims": [], "__delay": 2.0}])"
    );
    set(R"({"users.conversations": {"ok": true, "channels": [
        {"id": "D1", "is_im": true, "user": "UMIRA", "latest": "0", "last_read": "0",
         "dm_count": 0, "has_unreads": false}],
      "response_metadata": {"next_cursor": ""}}})");
    e.be->reloadConversationsForTest();
    REQUIRE(pumpUntil([&] { return e.conv("D1") != kNoConv; }, 1000));
    const ConvRef d = e.conv("D1");
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "D1") >= 1; }, 2500
    ));
    pumpFor(100);
    const Ts    ts = model::parseTs("1800000400.000000");
    CHECK(e.store.findMessage(d, ts) == nullptr);
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    // The first non-zero counts snapshot is authoritative: the DM is unread.
    set(R"({"client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "1800000400.000000",
                 "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}],
        "mpims": []}})");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, ts) != nullptr; }, 5000));
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    CHECK(e.store.conversation(d).latest == ts);
    pumpFor(300);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a zero activity baseline does not announce old read history") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "100");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return Log().count("client.counts") >= 1; }, 1000));
    pumpFor(50);
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts old1 = model::parseTs("1700000100.000000");
    const Ts old2 = model::parseTs("1700000200.000000");
    const Ts ts   = model::parseTs("1800000100.000000");
    set(R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "1800000100.000000",
                 "last_read": "1700000200.000000", "dm_count": 1, "has_unreads": true}],
        "mpims": []},
      "conversations.history?channel=D1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "new dm", "ts": "1800000100.000000"},
        {"type": "message", "user": "UMIRA", "text": "read", "ts": "1700000200.000000"},
        {"type": "message", "user": "UMIRA", "text": "older", "ts": "1700000100.000000"}]}
    })");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, ts) != nullptr; }, 3000));
    CHECK(arrivals == 1);
    CHECK(e.store.findMessage(d, old1) == nullptr);
    CHECK(e.store.findMessage(d, old2) == nullptr);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: queued empty activity keeps the earliest floor") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "50");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return count("client.counts") >= 1; }, 1000));
    e.be->setWindowVisible(false);
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts t1 = model::parseTs("1800000100.000000");
    const Ts t2 = model::parseTs("1800000200.000000");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [], "__delay": 1.0},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "second dm", "ts": "1800000200.000000"},
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}]}
    ])");
    script("client.counts", R"([
      {"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "1800000100.000000",
        "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}], "mpims": [],
       "__delay": 0.25},
      {"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "1800000200.000000",
        "last_read": "1700000000.000000", "dm_count": 2, "has_unreads": true}], "mpims": []}
    ])");
    const int counts = count("client.counts");
    e.be->setActiveConversation(d, 0);
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "D1") >= 1; }, 1500
    ));
    REQUIRE(pumpUntil([&] { return count("client.counts") >= counts + 2; }, 2000));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, t2) != nullptr; }, 3000));
    pumpFor(150);
    CHECK(e.store.findMessage(d, t1) != nullptr);
    CHECK(arrivals == 2);
    CHECK(e.store.conversation(d).unread == 2);
    CHECK(e.store.conversation(d).mentions == 2);
    e.store.unobserve(obs);
}

TEST("slack realtime: switching away keeps a queued empty-conversation poll") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "50");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1"), c1 = e.conv("C1");
    REQUIRE(d != kNoConv && c1 != kNoConv);
    REQUIRE(pumpUntil([&] { return count("client.counts") >= 1; }, 1000));
    e.be->setWindowVisible(false);
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts t1 = model::parseTs("1800000100.000000");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [], "__delay": 0.6},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}]},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}]}
    ])");
    script("client.counts", R"([
      {"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "1800000100.000000",
        "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}], "mpims": [],
       "__delay": 0.25}
    ])");
    const int counts = count("client.counts");
    e.be->setActiveConversation(d, 0);
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "D1") >= 1; }, 1500
    ));
    REQUIRE(pumpUntil(
        [&] { return count("client.counts") > counts && e.store.conversation(d).latest == t1; },
        2000
    ));
    e.be->setActiveConversation(c1, 0); // switch away while the empty poll is queued
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, t1) != nullptr; }, 3000));
    pumpFor(150);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: stale background empty poll still delivers when the chat opens") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "100");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return count("client.counts") >= 1; }, 1000));
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts t1 = model::parseTs("1800000100.000000");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}],
       "__delay": 0.6}
    ])");
    script("client.counts", R"([
      {"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "1800000100.000000",
        "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}], "mpims": []}
    ])");
    const int counts = count("client.counts");
    REQUIRE(pumpUntil(
        [&] { return count("client.counts") > counts && e.store.conversation(d).latest == t1; },
        2000
    ));
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "D1") >= 1; }, 1500
    ));
    e.be->setActiveConversation(d, 0); // the conversation opens while the answer is out
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, t1) != nullptr; }, 3000));
    pumpFor(150);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: an open empty chat's counts race leaves one unread and one arrival") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "50");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return count("client.counts") >= 1; }, 1000));
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts t1 = model::parseTs("1800000100.000000");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}],
       "__delay": 0.8},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}]}
    ])");
    script("client.counts", R"([
      {"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "1800000100.000000",
        "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}], "mpims": [],
       "__delay": 0.25}
    ])");
    const int counts = count("client.counts");
    e.be->setActiveConversation(d, 0);
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "D1") >= 1; }, 1500
    ));
    REQUIRE(pumpUntil(
        [&] { return count("client.counts") > counts && e.store.conversation(d).latest == t1; },
        2000
    ));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, t1) != nullptr; }, 3000));
    pumpFor(300);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a failed empty-conversation poll retries and delivers once") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "100");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return count("client.counts") >= 1; }, 1000));
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts t1 = model::parseTs("1800000100.000000");
    script("conversations.history", R"([
      {"ok": false, "error": "channel_not_found"},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}]}
    ])");
    script("client.counts", R"([
      {"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "1800000100.000000",
        "last_read": "1700000000.000000", "dm_count": 1, "has_unreads": true}], "mpims": []}
    ])");
    const int counts = count("client.counts");
    REQUIRE(pumpUntil(
        [&] { return count("client.counts") > counts && e.store.conversation(d).latest == t1; },
        2000
    ));
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "D1") >= 1; }, 1500
    ));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, t1) != nullptr; }, 3000));
    pumpFor(300);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: an empty OAuth channel confirms empty promptly and delivers its first message") {
    if (!haveServer())
        return;
    Env e(
        false,
        false,
        {},
        R"({"users.conversations": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
              {"id": "D1", "is_im": true, "user": "UMIRA"}],
            "response_metadata": {"next_cursor": ""}}})",
        "100"
    );
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    // The empty confirmation does not wait for the two-minute background rotation.
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "C1") >= 1; }, 700
    ));
    pumpFor(50);
    int        arrivals = 0;
    const auto obs      = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == c)
            ++arrivals;
    });
    const Ts ts = model::parseTs("1800000100.000000");
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first", "ts": "1800000100.000000"}]}})");
    e.be->setActiveConversation(c, 0);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts) != nullptr; }, 3000));
    pumpFor(150);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(c).unread == 1);
    CHECK(e.store.conversation(c).mentions == 0);
    e.store.unobserve(obs);
}

TEST("slack realtime: missing last_read on an unknown OAuth baseline does not deliver old history") {
    if (!haveServer())
        return;
    const char *extra = R"({
      "users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
        {"id": "D1", "is_im": true, "user": "UMIRA"}],
       "response_metadata": {"next_cursor": ""}},
      "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "old two", "ts": "1700000200.000000"},
        {"type": "message", "user": "UMIRA", "text": "old one", "ts": "1700000100.000000"}]}
    })";
    Env e(false, false, {}, extra, "100");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(e.store.conversation(c).latest == 0);
    int        arrivals = 0;
    const auto obs      = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == c)
            ++arrivals;
    });
    const Ts old1   = model::parseTs("1700000100.000000");
    const Ts old2   = model::parseTs("1700000200.000000");
    const Ts latest = model::parseTs("1800000100.000000");
    set(R"({"users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
         "latest": "1800000100.000000", "unread_count": 1},
        {"id": "D1", "is_im": true, "user": "UMIRA"}],
      "response_metadata": {"next_cursor": ""}}})");
    e.be->reloadConversationsForTest();
    REQUIRE(pumpUntil([&] { return e.store.conversation(c).latest == latest; }, 3000));
    pumpFor(200);
    CHECK(arrivals == 0);
    CHECK(e.store.findMessage(c, old1) == nullptr);
    CHECK(e.store.findMessage(c, old2) == nullptr);
    e.store.unobserve(obs);
}

TEST("slack realtime: a valid last_read on an OAuth roster still delivers new activity") {
    if (!haveServer())
        return;
    const char *extra = R"({
      "users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
        {"id": "D1", "is_im": true, "user": "UMIRA"}],
       "response_metadata": {"next_cursor": ""}},
      "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "new", "ts": "1800000100.000000"},
        {"type": "message", "user": "UMIRA", "text": "read", "ts": "1700000300.000000"},
        {"type": "message", "user": "UMIRA", "text": "old", "ts": "1700000200.000000"}]}
    })";
    Env e(false, false, {}, extra, "100");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(e.store.conversation(c).latest == 0);
    int        arrivals = 0;
    const auto obs      = e.store.observe(c, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == c)
            ++arrivals;
    });
    const Ts old  = model::parseTs("1700000200.000000");
    const Ts read = model::parseTs("1700000300.000000");
    const Ts ts   = model::parseTs("1800000100.000000");
    set(R"({"users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
         "latest": "1800000100.000000", "last_read": "1700000300.000000", "unread_count": 1},
        {"id": "D1", "is_im": true, "user": "UMIRA"}],
      "response_metadata": {"next_cursor": ""}}})");
    e.be->reloadConversationsForTest();
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, ts) != nullptr; }, 3000));
    pumpFor(150);
    CHECK(arrivals == 1);
    CHECK(e.store.findMessage(c, old) == nullptr);
    CHECK(e.store.findMessage(c, read) == nullptr);
    CHECK(e.store.conversation(c).unread == 1);
    CHECK(e.store.conversation(c).mentions == 0);
    e.store.unobserve(obs);
}

TEST("slack realtime: a confirmed empty conversation still delivers a message with zero last_read") {
    if (!haveServer())
        return;
    const char *counts0 = R"({
      "client.counts": {"ok": true, "channels": [],
        "ims": [{"id": "D1", "latest": "0", "last_read": "0", "dm_count": 0,
                 "has_unreads": false}],
        "mpims": []}
    })";
    Env e(true, false, {}, counts0, "100");
    REQUIRE(e.connect());
    const ConvRef d = e.conv("D1");
    REQUIRE(d != kNoConv);
    REQUIRE(pumpUntil([&] { return count("client.counts") >= 1; }, 1000));
    int        arrivals = 0;
    const auto obs      = e.store.observe(d, [&](const model::Change &ch) {
        if (ch.isArrival() && ch.conv == d)
            ++arrivals;
    });
    const Ts t1 = model::parseTs("1800000100.000000");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "user": "UMIRA", "text": "first dm", "ts": "1800000100.000000"}]}
    ])");
    script("client.counts", R"([
      {"ok": true, "channels": [], "ims": [{"id": "D1", "latest": "1800000100.000000",
        "last_read": "0", "dm_count": 1, "has_unreads": true}], "mpims": []}
    ])");
    const int counts = count("client.counts");
    REQUIRE(pumpUntil(
        [&] { return count("client.counts") > counts && e.store.conversation(d).latest == t1; },
        2000
    ));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(d, t1) != nullptr; }, 3000));
    pumpFor(150);
    CHECK(arrivals == 1);
    CHECK(e.store.conversation(d).unread == 1);
    CHECK(e.store.conversation(d).mentions == 1);
    e.store.unobserve(obs);
}

TEST("slack realtime: a slow open-chat poll does not stack across ticks") {
    if (!haveServer())
        return;
    Env e(true, false, {}, nullptr, "200");
    REQUIRE(e.connect());
    pumpFor(100);
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    const int base = Log().count("conversations.history", "channel", "C1");
    fakeslack::Hold hold("hold-open-chat");
    script(
        "conversations.history",
        R"([{"ok": true, "has_more": false, "messages": [], "__hold": "hold-open-chat"}])"
    );
    e.be->setActiveConversation(c, 0);
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "C1") > base; }, 1500
    ));
    const int held = Log().count("conversations.history", "channel", "C1");
    pumpFor(400); // several 25 ms fg polls while the answer is still out
    CHECK(Log().count("conversations.history", "channel", "C1") == held);
    hold.releaseNow();
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "C1") > held; }, 2500
    ));
}

TEST("slack realtime: a slow thread feed poll does not stack across ticks") {
    if (!haveServer())
        return;
    Env e(
        true,
        false,
        {},
        R"({"subscriptions.thread.getView": {"ok": true, "threads": [],
                                               "total_unread_replies": 0, "__hold": "hold-thread-feed"}})",
        "100"
    );
    fakeslack::Hold hold("hold-thread-feed");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") >= 1; }, 1500));
    const int held = count("subscriptions.thread.getView");
    pumpFor(500); // more than two 200 ms feed periods while the first is out
    CHECK(count("subscriptions.thread.getView") == held);
    hold.releaseNow();
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") > held; }, 2500));
}

TEST("slack realtime: a slow periodic roster reload does not stack") {
    if (!haveServer())
        return;
    Env e(false, false, {}, nullptr, "200");
    REQUIRE(e.connect());
    fakeslack::Hold hold("hold-roster");
    script(
        "users.conversations",
        R"([{"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
              {"id": "D1", "is_im": true, "user": "UMIRA"}],
            "response_metadata": {"next_cursor": ""}, "__hold": "hold-roster"}])"
    );
    const int base = count("users.conversations");
    REQUIRE(pumpUntil([&] { return count("users.conversations") > base; }, 1500));
    const int held = count("users.conversations");
    pumpFor(450); // past a 300 ms OAuth roster period while it is out
    CHECK(count("users.conversations") == held);
    hold.releaseNow();
    REQUIRE(pumpUntil([&] { return count("users.conversations") > held; }, 2000));
}

TEST("slack realtime: slow periodic saved and star refreshes do not stack") {
    if (!haveServer())
        return;
    Env e(true, false, {}, nullptr, "500");
    REQUIRE(e.connect());
    pumpFor(100);
    for (const char *method : {"saved.list", "stars.list", "drafts.list"}) {
        const int         base    = count(method);
        fakeslack::Hold   hold("hold-saved");
        const std::string answers = R"([{"ok": true, "__hold": "hold-saved"}])";
        script(method, answers.c_str());
        REQUIRE(pumpUntil([&] { return count(method) > base; }, 1500));
        const int held = count(method);
        pumpFor(750); // past a 600 ms periodic gap while the answer is out
        CHECK(count(method) == held);
        hold.releaseNow();
        REQUIRE(pumpUntil([&] { return count(method) > held; }, 2000));
    }
}

TEST("slack realtime: a slow periodic sections list does not stack") {
    if (!haveServer())
        return;
    Env e(true, false, {}, nullptr, "500");
    REQUIRE(e.connect());
    pumpFor(100);
    const int base = count("users.channelSections.list");
    fakeslack::Hold hold("hold-sections");
    script(
        "users.channelSections.list",
        R"([{"ok": true, "channel_sections": [], "__hold": "hold-sections"}])"
    );
    REQUIRE(pumpUntil([&] { return count("users.channelSections.list") > base; }, 1500));
    const int held = count("users.channelSections.list");
    pumpFor(750);
    CHECK(count("users.channelSections.list") == held);
    hold.releaseNow();
    REQUIRE(pumpUntil([&] { return count("users.channelSections.list") > held; }, 2000));
}

TEST("slack realtime: hidden Socket Mode workspace still polls self DND") {
    if (!haveServer())
        return;
    Env e(
        false, true, {},
        R"({"dnd.teamInfo": {"ok": true, "users": {"UME": {"dnd_enabled": true}}}})", "100"
    );
    REQUIRE(e.connect());
    REQUIRE(e.live());
    REQUIRE(e.be->hasRealtimePush());
    const model::UserRef me = e.store.me;
    REQUIRE(me != model::kNoUser);
    REQUIRE(pumpUntil([&] { return e.store.user(me).dnd; }, 3000));
    // Another client resumed while this window is hidden: a hidden push
    // workspace must still poll my DND on its own.
    e.store.user(me).dnd = false;
    e.store.usersChanged(me);
    e.be->setWindowVisible(false);
    const int before = Log().count("dnd.teamInfo");
    REQUIRE(pumpUntil([&] { return Log().count("dnd.teamInfo") > before; }, 4000));
    REQUIRE(pumpUntil([&] { return e.store.user(me).dnd; }, 1000));
}

TEST("slack realtime: an old DND poll does not overwrite a realtime dnd_updated") {
    if (!haveServer())
        return;
    Env e(
        false, true, {},
        R"({"dnd.teamInfo": {"ok": true, "users": {"UME": {"dnd_enabled": false}}}})", "10"
    );
    REQUIRE(e.connect());
    REQUIRE(e.live());
    pumpFor(50);
    const model::UserRef me = e.store.me;
    REQUIRE(me != model::kNoUser);
    const int before = Log().count("dnd.teamInfo");
    fakeslack::Hold hold("hold-old-dnd");
    script("dnd.teamInfo", R"([
        {"__hold":"hold-old-dnd","ok":true,"users":{"UME":{"dnd_enabled":false}}}])");
    e.be->pollDndForTest();
    REQUIRE(pumpUntil([&] { return Log().count("dnd.teamInfo") > before; }, 1000));
    REQUIRE(e.be->dndInFlightForTest());
    REQUIRE(push(envelope(
        "dnd-new",
        R"({"type":"dnd_updated","user":"UME","dnd_status":{"dnd_enabled":true}})"
    )));
    REQUIRE(pumpUntil([&] { return e.store.user(me).dnd; }, 1000));
    hold.releaseNow();
    REQUIRE(pumpUntil([&] { return !e.be->dndInFlightForTest(); }, 1000));
    CHECK(e.store.user(me).dnd);
}

#endif
