// SlackBackend's write side against a local fake Slack (tests/support/fake_slack.py):
// the optimistic Store changes, the exact Web API calls, the lost-answer
// reconcile that must never post twice, uploads, search mapping. Nothing
// here talks to the real Slack: MSGA_SLACK_API_BASE points every call at
// the fake before the first one is made.
#include "app/model/jobs.h"
#include "app/model/upload_jobs.h"
#include "app/slack/slack_backend.h"
#include "support/fake_slack_server.h"
#include "base/file.h"
#include "base/json.h"
#include "base/process.h"
#include "base/str.h"
#include "support/test.h"
#include "net/net.h"
#include "plat/plat.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#ifndef _WIN32
#include <unistd.h>

namespace {

using model::ConvRef;
using model::Ts;

using fakeslack::app;
using fakeslack::ctl;
using fakeslack::Log;
using fakeslack::pumpFor;
using fakeslack::pumpUntil;
using fakeslack::script;
using fakeslack::server;

// A signed-in session workspace with #general, a DM and one older message.
struct Env {
    model::Store                         store;
    net::Client                          client{app()};
    std::unique_ptr<slack::SlackBackend> be;
    ConvRef                              general = model::kNoConv, dm = model::kNoConv;
    model::UserRef                       me = model::kNoUser, mira = model::kNoUser;
    Ts                                   old = 0; // my message in #general

    explicit Env(bool oauthOnly = false) {
        ctl("POST", "/_ctl/reset");
        model::User u;
        u.id     = "UME";
        u.name   = "me";
        me       = store.addUser(u);
        store.me = me;
        u.id     = "UMIRA";
        u.name   = "mira";
        mira     = store.addUser(u);
        model::Conversation c;
        c.id    = "C1";
        c.name  = "general";
        general = store.addConversation(std::move(c));
        model::Conversation d;
        d.id     = "D1";
        d.kind   = model::ConvKind::Dm;
        d.dmUser = mira;
        dm       = store.addConversation(std::move(d));
        model::Message m;
        m.ts = old = model::parseTs("1700000000.000100");
        m.user     = me;
        m.text     = "first";
        std::vector<model::Message> page;
        page.push_back(std::move(m));
        store.addPage(general, std::move(page));
        slack::Credentials cr;
        cr.token  = oauthOnly ? "xoxp-oauth" : "xoxc-test";
        cr.cookie = oauthOnly ? "" : "xoxd-test";
        cr.teamId = "T1";
        be        = std::make_unique<slack::SlackBackend>(store, app(), client, cr);
    }
    const model::Message *last(ConvRef c) const {
        const auto &ms = store.conversation(c).messages;
        return ms.empty() ? nullptr : &ms.back();
    }
};

struct Result {
    bool                 called = false, ok = false;
    std::string          err;
    model::Backend::Done cb() {
        return [this](bool o, const std::string &e) {
            called = true;
            ok     = o;
            err    = e;
        };
    }
};

bool haveServer() {
    if (!server().empty())
        return true;
    std::fprintf(stderr, "  skip: no python3 for the fake Slack\n");
    return false;
}

#if !defined(__APPLE__)
// A download request the fake saw, and the credentials it carried.
struct DownloadHit {
    bool        found = false;
    std::string path, auth, cookie;
};

// `redirect`: the /redirect request itself; otherwise only a file request
// (the redirect's path also carries the target it was about to send).
DownloadHit downloadHit(const Log &log, std::string_view needle, bool redirect = false) {
    for (json::Value e : log.entries()) {
        const std::string_view path = e["form"]["path"].str();
        if (e["method"].str() != "download" || path.find(needle) == std::string_view::npos)
            continue;
        if (!redirect && !path.starts_with("/files-pri/"))
            continue;
        return {
            true, std::string(path), std::string(e["auth"].str()), std::string(e["cookie"].str())
        };
    }
    return {};
}

// The fake's Slack file hosts over HTTPS while it lives. NO_PROXY keeps
// localhost (the "external provider") direct; files.slack.com and the CDN
// go through its CONNECT proxy.
struct ProxyEnv {
    std::string httpsLower, httpsUpper, noLower, noUpper, cert;
    explicit ProxyEnv(const fakeslack::TlsProxy &tls)
        : httpsLower(base::env("https_proxy")), httpsUpper(base::env("HTTPS_PROXY")),
          noLower(base::env("no_proxy")), noUpper(base::env("NO_PROXY")),
          cert(base::env("SSL_CERT_FILE")) {
        base::test::setEnv("https_proxy", tls.proxy);
        base::test::setEnv("HTTPS_PROXY", tls.proxy);
        base::test::setEnv("no_proxy", "localhost,127.0.0.1");
        base::test::setEnv("NO_PROXY", "localhost,127.0.0.1");
        base::test::setEnv("SSL_CERT_FILE", tls.ca);
    }
    ~ProxyEnv() {
        base::test::restoreEnv("https_proxy", httpsLower);
        base::test::restoreEnv("HTTPS_PROXY", httpsUpper);
        base::test::restoreEnv("no_proxy", noLower);
        base::test::restoreEnv("NO_PROXY", noUpper);
        base::test::restoreEnv("SSL_CERT_FILE", cert);
    }
};
#endif

} // namespace

TEST("slack write: send shows a pending copy, then the server's message") {
    if (!haveServer())
        return;
    Env    e;
    Result r;
    e.be->send(e.general, "hi <@UMIRA> & co", 0, r.cb());
    const model::Message *p = e.last(e.general);
    REQUIRE(p && p->pending);
    CHECK(p->user == e.me && p->text == "hi <@UMIRA> & co");
    const Ts local = p->ts;
    CHECK(!r.called); // never from inside the call
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    Log log;
    REQUIRE(log.count("chat.postMessage") == 1);
    json::Value req = log.get("chat.postMessage");
    CHECK_STR(req["form"]["channel"].str(), "C1");
    CHECK_STR(req["form"]["text"].str(), "hi <@UMIRA> & co");
    CHECK(!req["form"].has("thread_ts"));
    CHECK_STR(req["auth"].str(), "Bearer xoxc-test");
    CHECK_STR(req["cookie"].str(), "d=xoxd-test");
    CHECK(req["ctype"].str().substr(0, 33) == "application/x-www-form-urlencoded");
    const model::Message *m = e.last(e.general);
    REQUIRE(m);
    CHECK(!m->pending && m->ts != local && !e.store.findMessage(e.general, local));
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    CHECK(e.store.conversation(e.general).lastRead == m->ts); // my post reads up to it
}

TEST("slack write: a broadcast reply carries thread_ts and reply_broadcast") {
    if (!haveServer())
        return;
    Env    e;
    Result r;
    e.be->sendBroadcast(e.general, "also here", e.old, r.cb());
    const model::Message *pending = e.last(e.general);
    REQUIRE(pending && pending->pending);
    CHECK(pending->isBroadcast() && pending->threadTs == e.old);
    CHECK(e.store.replies(e.general, e.old) == nullptr);

    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    Log         log;
    json::Value req = log.get("chat.postMessage");
    CHECK(req["form"]["thread_ts"].str() == model::formatTs(e.old));
    CHECK_STR(req["form"]["reply_broadcast"].str(), "true");
    // The fake's chat.postMessage answer omits the thread_broadcast subtype
    // and the reply broadcast intent must still survive confirmation.
    const model::Message *m = e.last(e.general);
    REQUIRE(m != nullptr);
    CHECK(!m->pending && m->isBroadcast() && m->threadTs == e.old);
    CHECK_STR(m->text, "also here");
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 1);
    CHECK(
        e.store.replies(e.general, e.old) == nullptr || e.store.replies(e.general, e.old)->empty()
    );
    const auto timeline = e.store.threadTimeline(e.general, e.old);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline[0]->ts == m->ts && timeline[0]->isBroadcast());
}

TEST("slack write: a reconciled broadcast keeps its broadcast identity") {
    if (!haveServer())
        return;
    Env e;
    // The post lands, but its answer is lost. The scan returns Slack's
    // stored message, which also lacks the thread_broadcast subtype.
    script("chat.postMessage", R"([{"__partial":true,"__deliver":true}])");
    Result r;
    e.be->sendBroadcast(e.general, "also recovered", e.old, r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }, 8000));
    CHECK(r.ok);
    Log log;
    CHECK_STR(log.order(), "chat.postMessage,conversations.replies");
    const model::Message *m = e.last(e.general);
    REQUIRE(m != nullptr);
    CHECK(!m->pending && m->isBroadcast() && m->threadTs == e.old);
    CHECK_STR(m->text, "also recovered");
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 1);
    CHECK(
        e.store.replies(e.general, e.old) == nullptr || e.store.replies(e.general, e.old)->empty()
    );
    const auto timeline = e.store.threadTimeline(e.general, e.old);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline[0]->ts == m->ts && timeline[0]->isBroadcast());
}


TEST("slack write: a rejected broadcast remains a single failed copy for explicit retry") {
    if (!haveServer())
        return;
    Env e;
    script("chat.postMessage", R"([{"ok":false,"error":"restricted_action"}])");
    Result r;
    e.be->sendBroadcast(e.general, "also here", e.old, r.cb());
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(!r.ok);
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    const model::Message *failed = e.last(e.general);
    REQUIRE(failed != nullptr);
    CHECK(failed->delivery == model::DeliveryState::Failed);
    CHECK(failed->isBroadcast() && failed->threadTs == e.old);
    const Ts failedTs = failed->ts;
    auto timeline = e.store.threadTimeline(e.general, e.old);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline.front()->ts == failedTs);
    CHECK(e.be->retryFailedMessage(e.general, failedTs));
    REQUIRE(pumpUntil([&] {
        const model::Message *x = e.last(e.general);
        return !e.store.findMessage(e.general, failedTs) && Log().count("chat.postMessage") == 2 &&
               x && !x->pending && x->ts != failedTs;
    }));
    const model::Message *m = e.last(e.general);
    REQUIRE(m != nullptr);
    CHECK(!m->pending && m->isBroadcast() && m->threadTs == e.old);
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 1);
    timeline = e.store.threadTimeline(e.general, e.old);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline.front()->ts == m->ts);
}

TEST("slack write: a broadcast reply with files — a session shares them once, to both") {
    if (!haveServer())
        return;
    Env               e;
    const std::string path = file::join(base::env("HOME"), "both.txt");
    REQUIRE(file::writeAtomic(path, "both"));
    Result r;
    e.be->sendFilesBroadcast(e.general, "see *this*", e.old, {path}, r.cb());
    const model::Message *p = e.last(e.general);
    REQUIRE(p && p->pending && p->files().size() == 1);
    CHECK(p->isBroadcast() && p->threadTs == e.old);
    const Ts local = p->ts;
    const auto pendingTimeline = e.store.threadTimeline(e.general, e.old);
    REQUIRE(pendingTimeline.size() == 1);
    CHECK(pendingTimeline.front()->ts == local && pendingTimeline.front()->pending);
    REQUIRE(pumpUntil([&] { return !e.store.findMessage(e.general, local); }));
    CHECK(r.ok);
    Log         log;
    json::Value done = log.get("files.completeUploadExternal")["form"];
    CHECK(!done.has("channel_id") && !done.has("thread_ts") && !done.has("initial_comment"));
    REQUIRE(log.count("files.share") == 1);
    json::Value share = log.get("files.share")["form"];
    CHECK_STR(share["files"].str(), "F0001");
    CHECK_STR(share["channel"].str(), "C1");
    CHECK(share["thread_ts"].str() == model::formatTs(e.old));
    CHECK_STR(share["broadcast"].str(), "true");
    CHECK(share["blocks"].str().find(R"("bold":true)") != std::string_view::npos);
    CHECK(log.count("chat.postMessage") == 0);
    CHECK(log.count("chat.update") == 0);
    const model::Message *m = e.last(e.general);
    REQUIRE(m && !m->pending && m->extra);
    CHECK(m->isBroadcast() && m->threadTs == e.old);
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 1);
    const auto timeline = e.store.threadTimeline(e.general, e.old);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline.front()->ts == m->ts && !timeline.front()->pending);
    // A lost answer is recovered from history and never asked again.
    script("files.share", R"([{"__partial": true, "__deliver": true}])");
    Result lost;
    e.be->sendFilesBroadcast(e.general, "again", e.old, {path}, lost.cb());
    REQUIRE(pumpUntil([&] { return lost.called; }, 5000));
    CHECK(lost.ok);
    pumpFor(300);
    CHECK(Log().count("files.share") == 2);
    CHECK(e.store.conversation(e.general).messages.size() == 3);
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 2);
    const auto both = e.store.threadTimeline(e.general, e.old);
    REQUIRE(both.size() == 2);
}

TEST("slack write: a broadcast reply with files — an app shares in the thread, then broadcasts it") {
    if (!haveServer())
        return;
    Env               e(true);
    const std::string path = file::join(base::env("HOME"), "both.txt");
    REQUIRE(file::writeAtomic(path, "both"));
    std::vector<std::string> errors;
    e.be->onError = [&](const std::string &msg) { errors.push_back(msg); };
    script("chat.update", R"([{"ok": true}, {"ok": false, "error": "cant_update_message"}])");
    e.be->sendFilesBroadcast(e.general, "look", e.old, {path}, nullptr);
    REQUIRE(pumpUntil([&] { return Log().count("chat.update") == 1; }, 5000));
    pumpFor(100);
    Log log;
    CHECK(log.count("files.share") == 0);
    CHECK(log.count("files.completeUploadExternal") == 1);
    json::Value done = log.get("files.completeUploadExternal")["form"];
    CHECK(done["thread_ts"].str() == model::formatTs(e.old));
    const model::Message *m = e.last(e.general);
    REQUIRE(m && !m->pending && m->extra);
    CHECK(m->isBroadcast() && m->threadTs == e.old);
    json::Value up = log.get("chat.update")["form"];
    CHECK(up["ts"].str() == model::formatTs(m->ts));
    CHECK(!up.has("text")); // no content change may ride a broadcast
    CHECK_STR(up["reply_broadcast"].str(), "true");
    CHECK(errors.empty());
    // Refused: the reply stays in its thread only, and the banner says so.
    e.be->sendFilesBroadcast(e.general, "more", e.old, {path}, nullptr);
    REQUIRE(pumpUntil([&] { return !errors.empty(); }, 5000));
    CHECK(errors.size() == 1);
    pumpFor(50);
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    const auto *replies = e.store.replies(e.general, e.old);
    REQUIRE(replies && replies->size() == 1);
    CHECK_STR(replies->front().text, "more");
    CHECK(replies->front().subtype().empty());
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 2);
    const auto timeline = e.store.threadTimeline(e.general, e.old);
    REQUIRE(timeline.size() == 2);
    CHECK_STR(timeline.back()->text, "more");
    // Slack wants the text after all: once more, with it.
    script("chat.update", R"([{"ok": false, "error": "no_text"}, {"ok": true}])");
    e.be->sendFilesBroadcast(e.general, "third", e.old, {path}, nullptr);
    REQUIRE(pumpUntil([&] { return Log().count("chat.update") == 4; }, 5000));
    pumpFor(50);
    CHECK_STR(Log().get("chat.update", 3)["form"]["text"].str(), "third");
    CHECK(errors.size() == 1);
    CHECK(e.store.conversation(e.general).messages.size() == 3);
    // Deleted before Slack answered: gone, and no banner about the channel.
    script("chat.update", R"([{"ok": false, "error": "message_not_found"}])");
    e.be->sendFilesBroadcast(e.general, "fourth", e.old, {path}, nullptr);
    REQUIRE(pumpUntil([&] {
        const model::Message *x = e.last(e.general);
        return x && x->text == "fourth" && !x->pending;
    }, 5000));
    e.be->remove(e.general, e.last(e.general)->ts);
    REQUIRE(pumpUntil([&] { return Log().count("chat.update") == 5; }, 5000));
    pumpFor(100);
    CHECK(errors.size() == 1);
    CHECK(e.store.conversation(e.general).messages.size() == 3);
}

TEST("slack write: a refused delete puts a broadcast reply back where it was") {
    if (!haveServer())
        return;
    Env    e;
    Result r;
    e.be->sendBroadcast(e.general, "both", e.old, r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }));
    const Ts ts = e.last(e.general)->ts;
    script("chat.delete", R"([{"ok":false,"error":"cant_delete_message"}])");
    e.be->remove(e.general, ts);
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 0);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(e.general, ts) != nullptr; }));
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    CHECK(e.store.findMessage(e.general, ts)->isBroadcast());
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 1);
    CHECK(e.store.findMessage(e.general, e.old)->latestReply == ts);
    // Its thread not loaded: only the channel's copy was here.
    const Ts                    root = ts - 5;
    const Ts                    ts2  = ts + 1;
    std::vector<model::Message> page;
    model::Message              copy;
    copy.ts                 = ts2;
    copy.threadTs           = root;
    copy.user               = e.me;
    copy.text               = "older";
    copy.extras().subtype   = "thread_broadcast";
    page.push_back(std::move(copy));
    e.store.addPage(e.general, std::move(page));
    script("chat.delete", R"([{"ok":false,"error":"cant_delete_message"}])");
    e.be->remove(e.general, ts2);
    CHECK(!e.store.findMessage(e.general, ts2));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(e.general, ts2) != nullptr; }));
    CHECK(e.store.replies(e.general, root) == nullptr);
    const model::Message *back = e.store.findMessage(e.general, ts2);
    REQUIRE(back != nullptr);
    CHECK(back->isBroadcast() && back->threadTs == root);

    // An ordinary thread reply too: a refused delete restores its root's latest reply.
    Result r2;
    e.be->send(e.general, "in thread", e.old, r2.cb());
    REQUIRE(pumpUntil([&] { return r2.called; }));
    const model::Message *rootMessage = e.store.findMessage(e.general, e.old);
    REQUIRE(rootMessage != nullptr);
    const Ts replyTs = rootMessage->latestReply;
    REQUIRE(replyTs != 0);
    script("chat.delete", R"([{"ok":false,"error":"cant_delete_message"}])");
    e.be->remove(e.general, replyTs);
    CHECK(!e.store.findMessage(e.general, replyTs));
    CHECK(e.store.findMessage(e.general, e.old)->latestReply < replyTs);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(e.general, replyTs) != nullptr; }));
    CHECK(e.store.findMessage(e.general, e.old)->latestReply == replyTs);
}

TEST("permalinks: a refused delete keeps an old broadcast outside channel history") {
    if (!haveServer())
        return;
    Env      e;
    const Ts root = e.old - 100, reply = e.old - 50;
    model::Message parent;
    parent.ts          = root;
    parent.replyCount  = 1;
    parent.latestReply = reply;
    e.store.setThreadRoot(e.general, std::move(parent));
    model::Message m;
    m.ts               = reply;
    m.threadTs         = root;
    m.user             = e.me;
    m.extras().subtype = "thread_broadcast";
    std::vector<model::Message> page;
    page.push_back(std::move(m));
    e.store.addPage(e.general, std::move(page), model::Store::PageSource::ThreadReplies);
    REQUIRE(e.store.indexOf(e.general, reply, root) != SIZE_MAX);
    script("chat.delete", R"([{"ok":false,"error":"cant_delete_message"}])");
    e.be->remove(e.general, reply);
    CHECK(!e.store.findMessage(e.general, reply));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(e.general, reply) != nullptr; }));
    CHECK(e.store.findMessage(e.general, reply)->isBroadcast());
    CHECK(e.store.indexOf(e.general, reply, root) != SIZE_MAX);
    CHECK(e.store.conversation(e.general).messages.front().ts == e.old);
}

TEST("slack write: a refused delete restores server-known root reply state") {
    if (!haveServer())
        return;
    Env e;
    // The root knows a newer reply the Store never loaded; only an older
    // broadcast reply is loaded here.
    const Ts earlier = model::parseTs("1700000000.000050");
    const Ts newer   = model::parseTs("1800000000.000099");
    model::Message broadcast;
    broadcast.ts               = earlier;
    broadcast.threadTs         = e.old;
    broadcast.user             = e.mira;
    broadcast.text             = "hi <@UME>";
    broadcast.extras().subtype = "thread_broadcast";
    e.store.addMessage(e.general, std::move(broadcast));
    e.store.updateMessage(e.general, e.old, [&](model::Message &r) {
        r.replyCount  = 5;
        r.latestReply = newer;
        r.replyUsers  = {e.mira, e.me};
    });
    REQUIRE(e.store.conversation(e.general).unread == 1);
    REQUIRE(e.store.conversation(e.general).mentions == 1);

    script("chat.delete", R"([{"ok":false,"error":"cant_delete_message"}])");
    e.be->remove(e.general, earlier);
    CHECK(e.store.findMessage(e.general, earlier) == nullptr);
    // Optimistically removing an earlier reply must not move latestReply back
    // from the newer reply the server already reported.
    CHECK(e.store.findMessage(e.general, e.old)->latestReply == newer);
    CHECK(e.store.findMessage(e.general, e.old)->replyCount == 4);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(e.general, earlier) != nullptr; }));
    const model::Message *root = e.store.findMessage(e.general, e.old);
    REQUIRE(root != nullptr);
    CHECK(root->replyCount == 5);
    CHECK(root->latestReply == newer);
    REQUIRE(root->replyUsers.size() == 2);
    CHECK(root->replyUsers[0] == e.mira);
    CHECK(root->replyUsers[1] == e.me);
    CHECK(e.store.conversation(e.general).unread == 1);
    CHECK(e.store.conversation(e.general).mentions == 1);

    // A successful delete keeps the newer server-known latestReply and drops
    // only the deleted reply.
    e.be->remove(e.general, earlier);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(e.general, earlier) == nullptr; }));
    pumpFor(80);
    root = e.store.findMessage(e.general, e.old);
    REQUIRE(root != nullptr);
    CHECK(root->replyCount == 4);
    CHECK(root->latestReply == newer);
    CHECK(e.store.conversation(e.general).unread == 0);
}

TEST("slack write: replying in a thread follows it") {
    if (!haveServer())
        return;
    Env      e;
    const Ts root = model::parseTs("1690000000.000100"); // someone's, not loaded
    CHECK(!e.be->threadFollowed(e.general, root));
    e.be->send(e.general, "on it", root, nullptr);
    CHECK(e.be->threadFollowed(e.general, root)); // at once, before the answer
    Result r;
    e.be->send(e.general, "top level", 0, r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(!e.be->threadFollowed(e.general, 0));
}

TEST("slack write: following by hand — subscriptions.thread.add / remove, at once, in order") {
    if (!haveServer())
        return;
    Env      e;
    const Ts root = model::parseTs("1690000000.000100"); // someone's, not loaded
    CHECK(e.be->canFollowThread(e.general, root));
    CHECK_FALSE(e.be->canFollowThread(e.general, 0));
    CHECK_FALSE(e.be->canFollowThread(model::ConvRef(99), root));
    // "Get notified about new replies" on a thread I never replied in.
    CHECK(!e.be->threadFollowed(e.general, root));
    e.be->setThreadFollowed(e.general, root, true);
    CHECK(e.be->threadFollowed(e.general, root)); // at once, before the answer
    REQUIRE(pumpUntil([&] { return Log().count("subscriptions.thread.add") == 1; }));
    const Log   addLog;
    json::Value add = addLog.get("subscriptions.thread.add")["form"];
    CHECK_STR(add["channel"].str(), "C1");
    CHECK(add["thread_ts"].str() == model::formatTs(root));
    // "Turn off notifications for replies" on one I started.
    CHECK(e.be->threadFollowed(e.general, e.old));
    e.be->setThreadFollowed(e.general, e.old, false);
    CHECK(!e.be->threadFollowed(e.general, e.old));
    REQUIRE(pumpUntil([&] { return Log().count("subscriptions.thread.remove") == 1; }));
    const Log   rmLog;
    json::Value rm = rmLog.get("subscriptions.thread.remove")["form"];
    CHECK(rm["thread_ts"].str() == model::formatTs(e.old));
    pumpFor(100);
    CHECK(!e.be->threadFollowed(e.general, e.old)); // Slack took it: it stays off
    // Already so: nothing is sent.
    e.be->setThreadFollowed(e.general, e.old, false);
    pumpFor(100);
    CHECK(Log().count("subscriptions.thread.remove") == 1);
    // Replying follows it again, as in Slack.
    e.be->send(e.general, "back in", e.old, nullptr);
    CHECK(e.be->threadFollowed(e.general, e.old));
}

TEST("slack write: following flip-flops coalesce; a refusal puts it back") {
    if (!haveServer())
        return;
    Env      e;
    const Ts root = model::parseTs("1690000000.000100");
    // On, then off and on again while the add is out: the last wish equals
    // what is in flight, so nothing more is sent.
    script("subscriptions.thread.add", R"([{"ok": true, "__delay": 0.3}])");
    e.be->setThreadFollowed(e.general, root, true);
    REQUIRE(pumpUntil([&] { return Log().count("subscriptions.thread.add") == 1; }));
    e.be->setThreadFollowed(e.general, root, false);
    CHECK(!e.be->threadFollowed(e.general, root));
    e.be->setThreadFollowed(e.general, root, true);
    pumpFor(500);
    Log log;
    CHECK(log.count("subscriptions.thread.add") == 1);
    CHECK(log.count("subscriptions.thread.remove") == 0);
    CHECK(e.be->threadFollowed(e.general, root));
    // A refusal: back as it was, and still offered.
    script("subscriptions.thread.remove", R"([{"ok": false, "error": "thread_not_found"}])");
    e.be->setThreadFollowed(e.general, root, false);
    CHECK(!e.be->threadFollowed(e.general, root));
    REQUIRE(pumpUntil([&] { return e.be->threadFollowed(e.general, root); }));
    CHECK(e.be->canFollowThread(e.general, root));
    // The method itself refused: no following by hand any more.
    script("subscriptions.thread.remove", R"([{"ok": false, "error": "unknown_method"}])");
    e.be->setThreadFollowed(e.general, root, false);
    REQUIRE(pumpUntil([&] { return e.be->threadFollowed(e.general, root); }));
    CHECK_FALSE(e.be->canFollowThread(e.general, root));
}

TEST("slack write: a refused reply restores the thread's unfollowed state") {
    if (!haveServer())
        return;
    Env      e;
    const Ts root = e.old; // my message, initially followed
    e.be->setThreadFollowed(e.general, root, false);
    REQUIRE(!e.be->threadFollowed(e.general, root));
    script("chat.postMessage", R"([{"ok": false, "error": "cannot_reply_to_message"}])");
    Result r;
    e.be->send(e.general, "nope", root, r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(!r.ok);
    CHECK_FALSE(e.be->threadFollowed(e.general, root));
    CHECK_FALSE(e.be->canMarkThreadUnread(e.general, root));
}

TEST("slack write: a user follow during a refused reply is not undone") {
    if (!haveServer())
        return;
    Env      e;
    const Ts root = e.old;
    e.be->setThreadFollowed(e.general, root, false);
    REQUIRE(!e.be->threadFollowed(e.general, root));
    script(
        "chat.postMessage",
        R"([{"ok": false, "error": "cannot_reply_to_message", "__delay": 0.3}])"
    );
    Result r;
    e.be->send(e.general, "nope", root, r.cb());
    e.be->setThreadFollowed(e.general, root, true); // newer user decision
    REQUIRE(pumpUntil([&] { return r.called; }, 8000));
    CHECK(!r.ok);
    CHECK(e.be->threadFollowed(e.general, root));
}

TEST("slack write: an uncertain reply keeps the optimistic follow") {
    if (!haveServer())
        return;
    Env      e;
    const Ts root = e.old;
    e.be->setThreadFollowed(e.general, root, false);
    REQUIRE(!e.be->threadFollowed(e.general, root));
    script("chat.postMessage", R"([{"__partial":true}])");
    Result r;
    e.be->send(e.general, "maybe", root, r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }, 8000));
    CHECK(!r.ok);
    CHECK(e.be->threadFollowed(e.general, root));
}

TEST("slack write: following controls the thread Mark unread gate") {
    if (!haveServer())
        return;
    Env e;
    // My own thread is followed, so its reply cursor can move back.
    CHECK(e.be->canMarkThreadUnread(e.general, e.old));
    e.be->setThreadFollowed(e.general, e.old, false);
    CHECK_FALSE(e.be->threadFollowed(e.general, e.old));
    CHECK_FALSE(e.be->canMarkThreadUnread(e.general, e.old));
    e.be->setThreadFollowed(e.general, e.old, true);
    CHECK(e.be->threadFollowed(e.general, e.old));
    CHECK(e.be->canMarkThreadUnread(e.general, e.old));
    REQUIRE(pumpUntil([&] { return Log().count("subscriptions.thread.add") == 1; }));
}

TEST("slack write: a lost answer to a delivered post reconciles, never posts twice") {
    if (!haveServer())
        return;
    Env e;
    script("chat.postMessage", R"([{"__partial":true,"__deliver":true}])");
    Result r;
    e.be->send(e.general, "a & b <c>", 0, r.cb()); // stored escaped: the scan unescapes
    REQUIRE(pumpUntil([&] { return r.called; }, 8000));
    CHECK(r.ok);
    pumpFor(300); // nothing else may follow
    Log log;
    CHECK_STR(log.order(), "chat.postMessage,conversations.history");
    CHECK(log.get("conversations.history")["form"]["oldest"].str() == model::formatTs(e.old));
    const model::Message *m = e.last(e.general);
    REQUIRE(m);
    CHECK(!m->pending && e.store.conversation(e.general).messages.size() == 2);
}

TEST("slack write: uncertain post is not retransmitted without confirmation") {
    if (!haveServer())
        return;
    Env e;
    script("chat.postMessage", R"([{"__partial":true}])");
    Result r;
    e.be->send(e.general, "retry me", 0, r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }, 8000));
    CHECK(!r.ok);
    Log log;
    CHECK(log.count("chat.postMessage") == 1);
    CHECK(log.count("conversations.history") >= 1);
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    CHECK(!e.last(e.general)->pending);
    CHECK(e.last(e.general)->delivery == model::DeliveryState::Uncertain);
    CHECK(!e.be->retryFailedMessage(e.general, e.last(e.general)->ts));
}

TEST("slack write: identical consecutive messages reconcile by request id, not text") {
    if (!haveServer())
        return;
    Env e;
    Result first;
    e.be->send(e.general, "same message", 0, first.cb());
    REQUIRE(pumpUntil([&] { return first.called; }));
    CHECK(first.ok);
    script("chat.postMessage", R"([{"__partial":true,"__deliver":true}])");
    Result second;
    e.be->send(e.general, "same message", 0, second.cb());
    REQUIRE(pumpUntil([&] { return second.called; }, 8000));
    CHECK(second.ok);
    Log log;
    CHECK(log.count("chat.postMessage") == 2);
    CHECK(log.count("conversations.history") >= 1);
    CHECK(e.store.conversation(e.general).messages.size() == 3);
    for (const model::Message &m : e.store.conversation(e.general).messages)
        CHECK(m.delivery == model::DeliveryState::Confirmed);
}

TEST("slack write: rejected send remains available for explicit retry") {
    if (!haveServer())
        return;
    Env e;
    script("chat.postMessage", R"([{"ok":false,"error":"not_in_channel"}])");
    Result r;
    e.be->send(e.general, "nope", 0, r.cb());
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(!r.ok);
    CHECK_STR(r.err, "not_in_channel");
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    REQUIRE(e.last(e.general));
    CHECK(e.last(e.general)->delivery == model::DeliveryState::Failed);
    const Ts failed = e.last(e.general)->ts;
    CHECK(e.be->retryFailedMessage(e.general, failed));
    REQUIRE(pumpUntil([&] {
        return !e.store.findMessage(e.general, failed) && Log().count("chat.postMessage") == 2;
    }));
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    CHECK(!e.be->retryFailedMessage(e.general, failed));
}

TEST("slack write: destroying the backend settles an in-flight send as uncertain") {
    if (!haveServer())
        return;
    Env e;
    fakeslack::Hold hold("hold-send-destroy");
    script(
        "chat.postMessage",
        R"([{"__hold":"hold-send-destroy","ok":true,"ts":"1780000000.000001","message":{"text":"in flight","user":"UME"}}])"
    );
    int         calls = 0;
    bool        ok    = true;
    std::string err;
    e.be->send(e.general, "in flight", 0, [&](bool o, const std::string &why) {
        ++calls;
        ok  = o;
        err = why;
    });
    const model::Message *p = e.last(e.general);
    REQUIRE(p && p->pending);
    const Ts local = p->ts;
    REQUIRE(pumpUntil([&] { return Log().count("chat.postMessage") == 1; }));
    e.be.reset();
    CHECK(calls == 0); // delivered later, never synchronously from teardown
    const model::Message *m = e.store.findMessage(e.general, local);
    REQUIRE(m != nullptr);
    CHECK(!m->pending);
    CHECK(m->delivery == model::DeliveryState::Uncertain);
    CHECK(!m->sendError.empty());
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    hold.releaseNow();
    REQUIRE(pumpUntil([&] { return calls == 1; }, 1000));
    pumpFor(100);
    CHECK(calls == 1);
    CHECK_FALSE(ok);
    CHECK_STR(err, "cancelled");
}

TEST("slack write: destroying the backend settles an in-flight upload and ends its job") {
    if (!haveServer())
        return;
    Env               e;
    const std::string path = file::join(base::env("HOME"), "in-flight-upload.txt");
    REQUIRE(file::writeAtomic(path, "slow upload bytes"));
    fakeslack::Hold hold("hold-upload-destroy");
    script("upload", R"([{"__hold":"hold-upload-destroy"}])");
    int         calls = 0;
    bool        ok    = true;
    std::string err;
    e.be->sendWithFiles(e.general, "look", 0, {path}, [&](bool o, const std::string &why) {
        ++calls;
        ok  = o;
        err = why;
    });
    const model::Message *p = e.last(e.general);
    REQUIRE(p && p->pending && p->files().size() == 1);
    const Ts local = p->ts;
    REQUIRE(pumpUntil([&] { return Log().count("upload") == 1; }));
    CHECK(model::jobs().count() == 1);
    e.be.reset();
    CHECK(calls == 0);
    const model::Message *m = e.store.findMessage(e.general, local);
    REQUIRE(m != nullptr);
    CHECK(!m->pending);
    CHECK(m->delivery == model::DeliveryState::Uncertain);
    CHECK(!m->sendError.empty());
    CHECK(model::jobs().count() == 0);
    hold.releaseNow();
    REQUIRE(pumpUntil([&] { return calls == 1; }, 1000));
    pumpFor(100);
    CHECK(calls == 1);
    CHECK_FALSE(ok);
    CHECK_STR(err, "cancelled");
    CHECK(Log().count("files.completeUploadExternal") == 0);
}

TEST("slack write: undo while in flight deletes the server copy when it lands") {
    if (!haveServer())
        return;
    Env    e;
    Result r;
    e.be->send(e.general, "oops", 0, r.cb());
    const Ts local = e.last(e.general)->ts;
    e.be->remove(e.general, local);
    CHECK(!e.store.findMessage(e.general, local));
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(!r.ok);
    REQUIRE(pumpUntil([&] { return Log().count("chat.delete") == 1; }));
    Log log; // the server's ts, never the local one
    CHECK(model::parseTs(log.get("chat.delete")["form"]["ts"].str()) != 0);
    CHECK(log.get("chat.delete")["form"]["ts"].str() != model::formatTs(local));
    CHECK(e.store.conversation(e.general).messages.size() == 1);
    // Undo after confirmation names the local ts too: mapped to the server's.
    Result r2;
    e.be->send(e.general, "again", 0, r2.cb());
    const Ts local2 = e.last(e.general)->ts;
    REQUIRE(pumpUntil([&] { return r2.called; }));
    const Ts server2 = e.last(e.general)->ts;
    e.be->remove(e.general, local2);
    REQUIRE(pumpUntil([&] { return Log().count("chat.delete") == 2; }));
    CHECK(Log().get("chat.delete", 1)["form"]["ts"].str() == model::formatTs(server2));
    CHECK(!e.store.findMessage(e.general, server2));
}

TEST("slack write: edit, delete and react update the Store and send the right params") {
    if (!haveServer())
        return;
    Env e;
    e.be->edit(e.general, e.old, "second");
    CHECK(e.store.findMessage(e.general, e.old)->text == "second");
    CHECK(e.store.findMessage(e.general, e.old)->edited);
    e.be->react(e.general, e.old, "tada", true);
    REQUIRE(e.store.findMessage(e.general, e.old)->reactions.size() == 1);
    // Two independent requests: either can reach Slack first.
    REQUIRE(pumpUntil([&] {
        const Log l;
        return l.count("chat.update") == 1 && l.count("reactions.add") == 1;
    }));
    Log         log;
    json::Value up = log.get("chat.update")["form"];
    CHECK_STR(up["channel"].str(), "C1");
    CHECK(up["ts"].str() == model::formatTs(e.old));
    CHECK_STR(up["text"].str(), "second");
    // Its text is mrkdwn, as chat.postMessage's is: chat.update's own
    // default ("client") would escape a <url|label> into literal brackets.
    CHECK_STR(up["parse"].str(), "none");
    json::Value ra = log.get("reactions.add")["form"];
    CHECK_STR(ra["channel"].str(), "C1");
    CHECK(ra["timestamp"].str() == model::formatTs(e.old));
    CHECK_STR(ra["name"].str(), "tada");
    // Refused: everything goes back.
    script("chat.update", R"([{"ok":false,"error":"cant_update_message"}])");
    script("reactions.remove", R"([{"ok":false,"error":"no_permission"}])");
    e.be->edit(e.general, e.old, "third");
    e.be->react(e.general, e.old, "tada", false);
    CHECK(e.store.findMessage(e.general, e.old)->reactions.empty());
    REQUIRE(pumpUntil([&] {
        const model::Message *m = e.store.findMessage(e.general, e.old);
        return m->text == "second" && m->reactions.size() == 1;
    }));
    // Delete: gone at once; refused, it comes back and the banner says why.
    std::vector<std::string> errors;
    e.be->onError = [&](const std::string &m) { errors.push_back(m); };
    script("chat.delete", R"([{"ok":false,"error":"cant_delete_message"}])");
    e.be->remove(e.general, e.old);
    CHECK(!e.store.findMessage(e.general, e.old));
    REQUIRE(pumpUntil([&] { return e.store.findMessage(e.general, e.old) != nullptr; }));
    CHECK(e.store.conversation(e.general).unread == 0);
    REQUIRE(errors.size() == 1);
    CHECK_STR(errors.front(), "Couldn't delete the message: cant_delete_message");
    e.be->remove(e.general, e.old);
    REQUIRE(pumpUntil([&] { return Log().count("chat.delete") == 2; }));
    pumpFor(100);
    CHECK(!e.store.findMessage(e.general, e.old));
    CHECK(Log().get("chat.delete", 1)["form"]["ts"].str() == model::formatTs(e.old));
}

TEST("slack write: a reaction on a Store-absent fixed copy still reaches Slack") {
    if (!haveServer())
        return;
    Env e;
    const Ts missing = model::parseTs("1700000500.000100");
    e.be->react(e.general, missing, "tada", true);
    REQUIRE(pumpUntil([&] { return Log().count("reactions.add") == 1; }));
    {
        const Log         log;
        const json::Value form = log.get("reactions.add")["form"];
        CHECK_STR(form["channel"].str(), "C1");
        CHECK(form["timestamp"].str() == model::formatTs(missing));
        CHECK_STR(form["name"].str(), "tada");
    }
    CHECK(e.store.findMessage(e.general, missing) == nullptr);
    e.be->react(e.general, missing, "tada", false);
    REQUIRE(pumpUntil([&] { return Log().count("reactions.remove") == 1; }));
}

TEST("slack write: reactions, stars and marks outlast lost connections, 429s and gateway pages") {
    if (!haveServer())
        return;
    Env e;
    script("reactions.add", R"([
      {"__partial": true},
      {"__status": 429, "__headers": {"Retry-After": "1"}, "ok": false, "error": "ratelimited"},
      {"__status": 502, "__raw": "<html><body>Bad gateway</body></html>"},
      {"ok": true}
    ])");
    e.be->react(e.general, e.old, "tada", true);
    REQUIRE(pumpUntil([&] { return Log().count("reactions.add") == 4; }, 8000));
    pumpFor(100);
    CHECK(Log().count("reactions.add") == 4);
    CHECK(e.store.findMessage(e.general, e.old)->reactions.size() == 1); // kept
    script("stars.add", R"([{"__status": 503, "__raw": "Service Unavailable"}, {"ok": true}])");
    e.be->setStarred(e.dm, true);
    REQUIRE(pumpUntil([&] { return Log().count("stars.add") == 2; }, 5000));
    CHECK(e.store.conversation(e.dm).starred);
    script("conversations.mark", R"([{"__partial": true}, {"ok": true}])");
    e.be->markRead(e.general, e.old);
    REQUIRE(pumpUntil([&] { return Log().count("conversations.mark") == 2; }, 5000));
    // A refusal still rolls back, and is not retried.
    script("reactions.remove", R"([{"ok":false,"error":"no_permission"}])");
    e.be->react(e.general, e.old, "tada", false);
    REQUIRE(pumpUntil([&] {
        return e.store.findMessage(e.general, e.old)->reactions.size() == 1;
    }));
    pumpFor(100);
    CHECK(Log().count("reactions.remove") == 1);
}

TEST("slack write: add then remove during the add's retry stays in order, ends without it") {
    if (!haveServer())
        return;
    Env e;
    // The add's first try is lost and its retry is slow: the remove that
    // follows must wait for it, not overtake it.
    script("reactions.add", R"([{"__partial": true}, {"ok": true, "__delay": 0.3}])");
    e.be->react(e.general, e.old, "tada", true);
    REQUIRE(pumpUntil([&] { return Log().count("reactions.add") >= 1; }));
    e.be->react(e.general, e.old, "tada", false);
    e.be->react(e.general, e.old, "tada", true); // flip-flops coalesce to the last wish
    e.be->react(e.general, e.old, "tada", false);
    CHECK(e.store.findMessage(e.general, e.old)->reactions.empty());
    REQUIRE(pumpUntil([&] { return Log().count("reactions.remove") == 1; }, 5000));
    pumpFor(300);
    Log log;
    CHECK(log.count("reactions.add") == 2);
    CHECK(log.count("reactions.remove") == 1);
    CHECK_STR(log.order().substr(log.order().rfind("reactions.")), "reactions.remove");
    CHECK(e.store.findMessage(e.general, e.old)->reactions.empty());
    // A wish equal to what is in flight sends nothing more.
    e.be->react(e.general, e.old, "tada", true);
    e.be->react(e.general, e.old, "tada", false);
    e.be->react(e.general, e.old, "tada", true);
    REQUIRE(pumpUntil([&] { return Log().count("reactions.add") == 3; }));
    pumpFor(300);
    CHECK(Log().count("reactions.add") == 3 && Log().count("reactions.remove") == 1);
    CHECK(e.store.findMessage(e.general, e.old)->reactions.size() == 1);
}

TEST("slack write: read cursors — conversations.mark, thread marks, mark unread") {
    if (!haveServer())
        return;
    Env            e;
    model::Message reply;
    reply.ts       = e.old + 50;
    reply.threadTs = e.old;
    reply.user     = e.mira;
    std::vector<model::Message> page;
    page.push_back(std::move(reply));
    e.store.addPage(e.general, std::move(page));
    e.be->markRead(e.general, e.old);
    CHECK(e.store.conversation(e.general).lastRead == e.old);
    e.be->markRead(e.general, e.old); // read already: no second call
    e.be->markRead(e.general, e.old + 50);
    e.be->markUnread(e.general, e.old);
    CHECK(e.store.conversation(e.general).lastRead == e.old - 1);
    REQUIRE(pumpUntil([&] { return Log().count("conversations.mark") == 2; }));
    pumpFor(100);
    Log log;
    CHECK(log.count("conversations.mark") == 2);
    CHECK(log.get("conversations.mark")["form"]["ts"].str() == model::formatTs(e.old));
    CHECK(log.get("conversations.mark", 1)["form"]["ts"].str() == model::formatTs(e.old - 1));
    json::Value tm = log.get("subscriptions.thread.mark")["form"];
    CHECK(tm["thread_ts"].str() == model::formatTs(e.old));
    CHECK(tm["ts"].str() == model::formatTs(e.old + 50));
}

TEST("slack write: a refused thread Mark unread restores the pre-mark thread state") {
    if (!haveServer())
        return;
    Env                         e;
    std::vector<model::Message> page;
    for (Ts d : {50, 80}) {
        model::Message reply;
        reply.ts       = e.old + d;
        reply.threadTs = e.old;
        reply.user     = e.mira;
        page.push_back(std::move(reply));
    }
    e.store.addPage(e.general, std::move(page));
    script("subscriptions.thread.mark", R"([{"ok": true}, {"ok": false, "error": "unavailable"}])");
    e.be->markThreadRead(e.general, e.old, e.old + 80);
    CHECK(e.store.unreadThreads() == 0);
    e.be->markThreadUnread(e.general, e.old, e.old + 50);
    CHECK(e.store.unreadThreads() == 1);
    REQUIRE(pumpUntil([&] { return Log().count("subscriptions.thread.mark") == 2; }, 3000));
    REQUIRE(pumpUntil([&] { return e.store.unreadThreads() == 0; }, 3000));
}

TEST("slack write: a broadcast reply as the newest channel message marks the channel read") {
    if (!haveServer())
        return;
    Env            e;
    model::Message broadcast;
    broadcast.ts               = e.old + 50;
    broadcast.threadTs         = e.old;
    broadcast.user             = e.mira;
    broadcast.text             = "broadcast <@UME>";
    broadcast.extras().subtype = "thread_broadcast";
    e.store.addMessage(e.general, std::move(broadcast));
    REQUIRE(e.store.conversation(e.general).unread == 1);
    REQUIRE(e.store.conversation(e.general).mentions == 1);
    e.be->markRead(e.general, e.old + 50);
    CHECK(e.store.conversation(e.general).lastRead == e.old + 50);
    CHECK(e.store.conversation(e.general).unread == 0);
    CHECK(e.store.conversation(e.general).mentions == 0);
    REQUIRE(pumpUntil([&] { return Log().count("conversations.mark") == 1; }, 3000));
    pumpFor(100);
    Log log;
    CHECK(log.count("conversations.mark") == 1);
    CHECK_STR(log.get("conversations.mark")["form"]["ts"].str(), model::formatTs(e.old + 50));
    CHECK(log.count("subscriptions.thread.mark") == 0);
    // The explicit thread-read path stays a thread cursor, not a channel mark.
    e.be->markThreadRead(e.general, e.old, e.old + 50);
    REQUIRE(pumpUntil([&] { return Log().count("subscriptions.thread.mark") == 1; }, 3000));
    pumpFor(100);
    {
        Log after;
        CHECK(after.count("conversations.mark") == 1);
        CHECK_STR(
            after.get("subscriptions.thread.mark")["form"]["ts"].str(),
            model::formatTs(e.old + 50)
        );
        CHECK(e.store.conversation(e.general).lastRead == e.old + 50);
    }
}

TEST("slack write: Mark unread on a reply — subscriptions.thread.mark read=0, after the read") {
    if (!haveServer())
        return;
    Env                         e;
    std::vector<model::Message> page;
    for (Ts d : {50, 80}) {
        model::Message reply;
        reply.ts       = e.old + d;
        reply.threadTs = e.old;
        reply.user     = e.mira;
        page.push_back(std::move(reply));
    }
    e.store.addPage(e.general, std::move(page));
    // My thread (I started it): its cursor is mine to move; an unknown one's isn't.
    CHECK(e.be->canMarkThreadUnread(e.general, e.old));
    CHECK_FALSE(e.be->canMarkThreadUnread(e.general, e.old + 999));
    e.be->markThreadRead(e.general, e.old, e.old + 80);
    CHECK(e.store.unreadThreads() == 0);
    e.be->markThreadUnread(e.general, e.old, e.old + 50);
    CHECK(e.store.unreadThreads() == 1);                  // the Threads entry
    CHECK(e.store.conversation(e.general).lastRead == 0); // the channel's cursor stays
    REQUIRE(pumpUntil([&] { return Log().count("subscriptions.thread.mark") == 2; }));
    pumpFor(100);
    Log log;
    CHECK(log.count("subscriptions.thread.mark") == 2);
    CHECK(log.count("conversations.mark") == 0);
    // One at a time, in the order asked: the read, then the unread.
    json::Value rd = log.get("subscriptions.thread.mark")["form"];
    CHECK(rd["ts"].str() == model::formatTs(e.old + 80));
    CHECK(rd["read"].str().empty());
    json::Value un = log.get("subscriptions.thread.mark", 1)["form"];
    CHECK(un["channel"].str() == "C1");
    CHECK(un["thread_ts"].str() == model::formatTs(e.old));
    CHECK(un["ts"].str() == model::formatTs(e.old + 49));
    CHECK(un["read"].str() == "0");
    // Read again up to its newest: the entry goes.
    e.be->markThreadRead(e.general, e.old, e.old + 80);
    CHECK(e.store.unreadThreads() == 0);
}

TEST("slack write: an upload goes URL, bytes, complete, then replaces the pending copy") {
    if (!haveServer())
        return;
    Env               e;
    const std::string path = file::join(base::env("HOME"), "upload-test.txt");
    REQUIRE(file::writeAtomic(path, "hello file"));
    Result r;
    e.be->sendWithFiles(e.general, "look", 0, {path}, r.cb());
    const model::Message *p = e.last(e.general);
    REQUIRE(p && p->pending && p->files().size() == 1);
    CHECK_STR(p->files()[0].name, "upload-test.txt");
    const Ts                    local = p->ts;
    // Its job is in the footer's task list at once.
    CHECK(model::jobs().count() == 1);
    REQUIRE(!model::jobs().descriptions().empty());
    CHECK(model::jobs().descriptions()[0].find("Uploading upload-test.txt") == 0);
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    REQUIRE(pumpUntil([&] { return !e.store.findMessage(e.general, local); }));
    CHECK(model::jobs().count() == 0);
    Log log;
    CHECK_STR(
        log.order(),
        "files.getUploadURLExternal,upload,files.completeUploadExternal,conversations.history"
    );
    CHECK_STR(log.get("files.getUploadURLExternal")["form"]["filename"].str(), "upload-test.txt");
    CHECK_STR(log.get("files.getUploadURLExternal")["form"]["length"].str(), "10");
    CHECK(log.get("upload")["len"].integer() == 10);
    CHECK(log.get("upload")["auth"].str().empty()); // pre-signed: no token
    json::Value done = log.get("files.completeUploadExternal")["form"];
    CHECK_STR(done["channel_id"].str(), "C1");
    CHECK_STR(done["initial_comment"].str(), "look");
    CHECK_STR(done["files"].str(), R"([{"id":"F0001","title":"upload-test.txt"}])");
    const model::Message *m = e.last(e.general);
    REQUIRE(m);
    CHECK(!m->pending && m->ts != local);
    CHECK(e.store.conversation(e.general).messages.size() == 2);
    // A failed upload retains the ghost and files for user recovery.
    std::vector<std::string> errors;
    e.be->onError = [&](const std::string &msg) { errors.push_back(msg); };
    script("files.completeUploadExternal", R"([{"ok":false,"error":"not_in_channel"}])");
    Result bad;
    e.be->sendWithFiles(e.general, "again", 0, {path}, bad.cb());
    REQUIRE(pumpUntil([&] { return bad.called; }));
    CHECK(!bad.ok);
    REQUIRE(errors.size() == 1);
    CHECK_STR(errors[0], "Upload failed: You're not a member of this channel.");
    REQUIRE(e.last(e.general));
    CHECK(e.last(e.general)->delivery == model::DeliveryState::Failed);
    CHECK(e.last(e.general)->files().size() == 1);
    CHECK(model::jobs().count() == 0);
}

TEST("slack write: an upload's job fills its progress and says which files weren't sent") {
    if (!haveServer())
        return;
    Env               e;
    const std::string a = file::join(base::env("HOME"), "a.txt");
    const std::string b = file::join(base::env("HOME"), "b.txt");
    REQUIRE(file::writeAtomic(a, std::string(200 * 1024, 'a')));
    REQUIRE(file::writeAtomic(b, "small"));
    std::vector<std::string> errors;
    e.be->onError = [&](const std::string &msg) { errors.push_back(msg); };
    script("upload", R"([{"__len": 5, "__status": 413}])"); // a goes up, b is refused
    std::vector<std::string> jobLines;
    const auto watch = model::jobs().observe([&] {
        const std::vector<std::string> d = model::jobs().descriptions();
        if (!d.empty())
            jobLines.push_back(d.front());
    });
    Result r;
    e.be->sendWithFiles(e.general, "two", 0, {a, b}, r.cb());
    REQUIRE(model::jobs().count() == 1);
    REQUIRE(pumpUntil([&] { return r.called; }));
    model::jobs().unobserve(watch);
    CHECK(r.ok); // a was shared
    const std::string shared(Log().get("files.completeUploadExternal")["form"]["files"].str());
    CHECK(shared.find("\"title\":\"a.txt\"") != std::string::npos);
    CHECK(shared.find("b.txt") == std::string::npos);
    REQUIRE(!jobLines.empty());
    CHECK(jobLines.front().find("Uploading 2 files") == 0);
    bool sawBytes = false, sawSeparator = false;
    for (const std::string &line : jobLines) {
        sawBytes     = sawBytes || line.find(" of ") != std::string::npos;
        sawSeparator = sawSeparator || line.find("\xC2\xB7") != std::string::npos;
    }
    CHECK(sawBytes);
    CHECK(sawSeparator);
    CHECK(model::jobs().count() == 0);
    REQUIRE(errors.size() == 1);
    CHECK_STR(errors[0], "Some files weren't sent: b.txt: the file is too large");
}

TEST("slack write: Stop on an upload's job stops its bytes, and nothing is shared") {
    if (!haveServer())
        return;
    Env               e;
    const std::string path = file::join(base::env("HOME"), "slow.txt");
    REQUIRE(file::writeAtomic(path, "slow bytes"));
    script("upload", R"([{"__delay": 2}])");
    Result r;
    e.be->sendWithFiles(e.general, "wait", 0, {path}, r.cb());
    const model::Message *p = e.last(e.general);
    REQUIRE(p && p->pending);
    const Ts          local = p->ts;
    const std::string id    = model::UploadJobs::key(1);
    CHECK(model::jobs().count() == 1);
    CHECK(e.be->canStopJob(e.general, id));
    CHECK_FALSE(e.be->canStopJob(e.general, "upload:999"));
    REQUIRE(pumpUntil([&] { return Log().count("upload") == 1; })); // the bytes are going
    e.be->stopJob(e.general, id);
    CHECK(r.called);
    CHECK(!r.ok);
    CHECK(!e.store.findMessage(e.general, local));
    CHECK_FALSE(e.be->canStopJob(e.general, id));
    CHECK(model::jobs().count() == 0);
    pumpFor(2500); // the held answer would have come by now
    CHECK(Log().count("files.completeUploadExternal") == 0);}

TEST("slack write: a forwarded file is downloaded, then uploaded") {
    if (!haveServer())
        return;
    Env               e;
    const std::string dir = file::join(base::env("HOME"), "forward-test");
    REQUIRE(file::makeDirs(dir));
    const std::string to = file::join(dir, "photo.png");
    Result            got;
    e.be->downloadFile(server() + "/files-pri/T1-F9/photo.png", to, got.cb());
    REQUIRE(pumpUntil([&] { return got.called; }));
    CHECK(got.ok);
    std::string bytes;
    REQUIRE(file::readAll(to, &bytes));
    CHECK_STR(bytes, "bytes of photo.png");
    // The copy goes up as my own upload; the pending copy shows it at once,
    // while the bytes are read off the UI thread.
    Result sent;
    e.be->sendWithFiles(e.general, "", 0, {to}, sent.cb());
    const model::Message *p = e.last(e.general);
    REQUIRE(p && p->pending && p->files().size() == 1);
    CHECK_STR(p->files()[0].name, "photo.png");
    REQUIRE(pumpUntil([&] { return sent.called; }));
    CHECK(sent.ok);
    Log log;
    CHECK(
        log.order().rfind(
            "download,files.getUploadURLExternal,upload,files.completeUploadExternal", 0
        ) == 0
    );
    // Plain http in this fixture: no Slack credentials may go to it. The
    // HTTPS path's credentials are checked by the file-download tests.
    CHECK_STR(log.get("download")["auth"].str(), "");
    CHECK_STR(log.get("download")["cookie"].str(), "");
    CHECK_STR(log.get("files.getUploadURLExternal")["form"]["filename"].str(), "photo.png");
    CHECK_STR(log.get("files.getUploadURLExternal")["form"]["length"].str(), "18");
    CHECK_STR(log.get("upload")["body"].str(), "bytes of photo.png");
    CHECK_STR(
        log.get("files.completeUploadExternal")["form"]["files"].str(),
        R"([{"id":"F0001","title":"photo.png"}])"
    );
}

TEST("slack write: an upload of files that can't be read fails, and nothing is sent") {
    if (!haveServer())
        return;
    Env    e;
    Result r;
    e.be->sendWithFiles(
        e.general, "look", 0, {file::join(base::env("HOME"), "no-such-file.txt")}, r.cb()
    );
    REQUIRE(e.last(e.general) && e.last(e.general)->pending); // the pending copy, at once
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(!r.ok);
    CHECK(e.store.conversation(e.general).messages.size() == 2); // retained copy
    CHECK(!e.last(e.general)->pending);
    CHECK(e.last(e.general)->delivery == model::DeliveryState::Failed);
    CHECK(Log().count("files.getUploadURLExternal") == 0);
}

TEST("slack write: search maps channel, ts and thread; unknown channels are skipped") {
    if (!haveServer())
        return;
    Env e;
    script(
        "search.messages",
        R"([{"ok":true,"messages":{"matches":[
            {"channel":{"id":"C1"},"ts":"1700000001.000200","permalink":"https://x/p1"},
            {"channel":{"id":"D1"},"ts":"1700000002.000300",
             "permalink":"https://x/archives/D1/p1700000002000300?thread_ts=1700000000.000100&cid=D1"},
            {"channel":{"id":"C404"},"ts":"1700000003.000400"}]},
            "response_metadata":{"next_cursor":"search-page-2"}}])"
    );
    model::Backend::SearchPage initial;
    bool                       got = false;
    e.be->searchPage("hello world", "*", [&](model::Backend::SearchPage result) {
        initial = std::move(result);
        got     = true;
    });
    REQUIRE(pumpUntil([&] { return got; }));
    REQUIRE(initial.hits.size() == 2);
    CHECK(initial.hits[0].conv == e.general &&
          initial.hits[0].ts == model::parseTs("1700000001.000200"));
    CHECK(initial.hits[0].thread == 0);
    CHECK(initial.hits[1].conv == e.dm &&
          initial.hits[1].thread == model::parseTs("1700000000.000100"));
    const Log   log;
    json::Value q = log.get("search.messages")["form"];
    CHECK_STR(q["query"].str(), "hello world");
    CHECK_STR(q["sort"].str(), "timestamp");
    CHECK_STR(q["cursor"].str(), "*");

    // The next page must use Slack's opaque cursor, not a page number.
    script(
        "search.messages",
        R"([{"ok":true,"messages":{"matches":[
            {"channel":{"id":"C1"},"ts":"1699999999.000100","permalink":"https://x/p2"}]},
            "response_metadata":{"next_cursor":""}}])"
    );
    slack::SlackBackend::SearchPage page;
    bool pageDone = false;
    e.be->searchPage("hello world", "search-page-2", [&](auto result) {
        page = std::move(result);
        pageDone = true;
    });
    REQUIRE(pumpUntil([&] { return pageDone; }));
    CHECK(page.error.empty());
    CHECK(page.nextCursor.empty());
    REQUIRE(page.hits.size() == 1);
    CHECK(page.hits[0].ts == model::parseTs("1699999999.000100"));
    CHECK_STR(Log().get("search.messages", 1)["form"]["cursor"].str(), "search-page-2");
}

TEST("slack write: scoped search narrows channels and filters hits") {
    if (!haveServer())
        return;
    Env e;
    script(
        "search.messages",
        R"([{"ok":true,"messages":{"matches":[
            {"channel":{"id":"C1"},"ts":"1700000001.000200","text":"general hit"},
            {"channel":{"id":"D1"},"ts":"1700000002.000300","text":"dm hit"}]},
            "response_metadata":{"next_cursor":"scoped-next"}}])"
    );
    model::Backend::SearchPage page;
    bool                       got = false;
    e.be->searchPage("hello", "*", [&](model::Backend::SearchPage result) {
        page = std::move(result);
        got  = true;
    }, e.general);
    REQUIRE(pumpUntil([&] { return got; }));
    REQUIRE(page.hits.size() == 1);
    CHECK(page.hits[0].conv == e.general);
    CHECK_STR(page.nextCursor, "scoped-next");
    Log         log;
    json::Value q = log.get("search.messages")["form"];
    CHECK_STR(q["query"].str(), "hello in:#general");
    CHECK_STR(q["count"].str(), "100");
    CHECK_STR(q["cursor"].str(), "*");

    script(
        "search.messages",
        R"([{"ok":true,"messages":{"matches":[
            {"channel":{"id":"C1"},"ts":"1700000001.000200"},
            {"channel":{"id":"D1"},"ts":"1700000002.000300"}]},
            "response_metadata":{"next_cursor":""}}])"
    );
    page = {};
    got  = false;
    e.be->searchPage("hello", "scoped-next", [&](model::Backend::SearchPage result) {
        page = std::move(result);
        got  = true;
    }, e.dm);
    REQUIRE(pumpUntil([&] { return got; }));
    REQUIRE(page.hits.size() == 1);
    CHECK(page.hits[0].conv == e.dm);
    Log secondLog;
    q = secondLog.get("search.messages", 1)["form"];
    CHECK_STR(q["query"].str(), "hello");
    CHECK_STR(q["count"].str(), "100");
    CHECK_STR(q["cursor"].str(), "scoped-next");
}

TEST("slack write: search reports API errors separately from empty results") {
    if (!haveServer())
        return;
    Env e;
    script("search.messages", R"([{"ok":false,"error":"invalid_query"}])");
    model::Backend::SearchPage page;
    bool got = false;
    e.be->searchPage("invalid search query", "*", [&](auto result) {
        page = std::move(result);
        got = true;
    });
    REQUIRE(pumpUntil([&] { return got; }));
    CHECK_STR(page.error, "invalid_query");
    CHECK(page.hits.empty());
    CHECK(page.nextCursor.empty());
}

TEST("slack write: save and remind use saved.*; a rejection rolls back") {
    if (!haveServer())
        return;
    Env e;
    e.be->setReminder(e.general, e.old, 1900000000);
    CHECK(e.store.reminderAt(e.general, e.old) == 1900000000);
    CHECK(e.store.findMessage(e.general, e.old)->saved);
    e.be->setSaved(e.general, e.old, false);
    CHECK(e.store.reminderAt(e.general, e.old) == 0);
    REQUIRE(pumpUntil([&] { return Log().count("saved.delete") == 1; }));
    Log         log;
    json::Value add = log.get("saved.add")["form"];
    CHECK_STR(add["item_type"].str(), "message");
    CHECK_STR(add["item_id"].str(), "C1");
    CHECK(add["ts"].str() == model::formatTs(e.old));
    CHECK_STR(add["date_due"].str(), "1900000000");
    std::vector<std::string> errors; // the banner says why the tint went
    e.be->onError = [&](const std::string &m) { errors.push_back(m); };
    script("saved.add", R"([{"ok":false,"error":"not_allowed"}])");
    e.be->setSaved(e.general, e.old, true);
    CHECK(e.store.findMessage(e.general, e.old)->saved);
    REQUIRE(pumpUntil([&] { return !e.store.findMessage(e.general, e.old)->saved; }));
    CHECK(!Log().get("saved.add", 1)["form"].has("date_due")); // a plain bookmark
    REQUIRE(errors.size() == 1);
    CHECK_STR(errors[0], "Couldn't save the message: not_allowed");
}

TEST(
    "slack write: schedule send — a session schedules a draft, a token uses "
    "chat.scheduleMessage"
) {
    if (!haveServer())
        return;
    Env    e;
    Result r;
    // Session tokens: chat.scheduleMessage answers not_allowed_token_type,
    // so it is the web client's dated draft, its body a rich_text block.
    e.be->scheduleMessage(e.general, "*later* <@UMIRA>", 0, 1900000000, r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    Log         log;
    json::Value d = log.get("drafts.create")["form"];
    CHECK(log.count("chat.scheduleMessage") == 0);
    CHECK_STR(d["date_scheduled"].str(), "1900000000");
    CHECK_STR(d["destinations"].str(), R"([{"channel_id":"C1"}])");
    CHECK_STR(d["file_ids"].str(), "[]");
    CHECK_STR(d["is_from_composer"].str(), "true");
    const std::string id(d["client_msg_id"].str());
    CHECK(id.size() == 36 && id[14] == '4' && id[8] == '-' && id[23] == '-');
    CHECK(id.find_first_of("ABCDEF") == std::string::npos);
    CHECK(d["blocks"].str().find(R"("type":"rich_text")") != std::string_view::npos);
    CHECK(d["blocks"].str().find(R"("user_id":"UMIRA")") != std::string_view::npos);
    CHECK(d["blocks"].str().find(R"("bold":true)") != std::string_view::npos);
    // A thread reply names its thread; a fresh id each time.
    Result t;
    e.be->scheduleMessage(e.general, "in thread", e.old, 1900000000, t.cb());
    REQUIRE(pumpUntil([&] { return t.called; }));
    Log         log2;
    json::Value d2 = log2.get("drafts.create", 1)["form"];
    CHECK(
        d2["destinations"].str() ==
        str::concat({R"([{"channel_id":"C1","thread_ts":")", model::formatTs(e.old), R"("}])"})
    );
    CHECK(d2["client_msg_id"].str() != id);
    // A rejection says why.
    std::vector<std::string> errors;
    e.be->onError = [&](const std::string &m) { errors.push_back(m); };
    script("drafts.create", R"([{"ok":false,"error":"attached_draft_exists"}])");
    Result f;
    e.be->scheduleMessage(e.general, "again", 0, 1900000000, f.cb());
    REQUIRE(pumpUntil([&] { return f.called; }));
    CHECK_FALSE(f.ok);
    REQUIRE(errors.size() == 1);
    CHECK_STR(
        errors[0],
        "Couldn't schedule message: Slack has an unsent draft in this conversation. Send or "
        "clear it first."
    );

    // A token workspace (no cookie): the public method.
    slack::Credentials cr;
    cr.token  = "xoxp-test";
    cr.teamId = "T1";
    slack::SlackBackend tok(e.store, app(), e.client, cr);
    Result              p;
    tok.scheduleMessage(e.general, "later", 0, 1900000000, p.cb());
    REQUIRE(pumpUntil([&] { return p.called; }));
    Log         log3;
    json::Value s = log3.get("chat.scheduleMessage")["form"];
    CHECK_STR(s["channel"].str(), "C1");
    CHECK_STR(s["text"].str(), "later");
    CHECK_STR(s["post_at"].str(), "1900000000");
}

TEST("slack write: scheduled messages — a session lists dated drafts and cancels one") {
    if (!haveServer())
        return;
    Env e;
    // Undated drafts are plain drafts; sent or deleted ones may linger.
    script(
        "drafts.list",
        R"([{"ok":true,"drafts":[
            {"id":"Dr2","last_updated_ts":"1700000001.5","date_scheduled":1900000500,
             "destinations":[{"channel_id":"D1"}],
             "blocks":[{"type":"rich_text","elements":[{"type":"rich_text_section",
               "elements":[{"type":"text","text":"later"}]}]}]},
            {"id":"Dr1","last_updated_ts":"1700000000.123456","date_scheduled":"1900000000",
             "destinations":[{"channel_id":"C1","thread_ts":"1700000000.000100"}],
             "blocks":[{"type":"rich_text","elements":[{"type":"rich_text_section",
               "elements":[{"type":"text","text":"in thread"}]}]}]},
            {"id":"Dr3","last_updated_ts":"1","date_scheduled":0,
             "destinations":[{"channel_id":"C1"}],"blocks":[]},
            {"id":"Dr4","last_updated_ts":"1","date_scheduled":1900000000,"is_sent":true,
             "destinations":[{"channel_id":"C1"}],"blocks":[]}
        ]}])"
    );
    e.be->refreshScheduled();
    REQUIRE(pumpUntil([&] { return e.store.hasScheduled(); }));
    const auto &l = e.store.scheduled();
    REQUIRE(l.size() == 2);
    CHECK_STR(l[0].id, "Dr1"); // soonest first
    CHECK(l[0].conv == e.general);
    CHECK(l[0].thread == e.old);
    CHECK(l[0].threadKnown);
    CHECK(l[0].at == 1900000000);
    CHECK_STR(l[0].text, "in thread");
    CHECK_STR(l[1].id, "Dr2");
    CHECK(l[1].conv == e.dm);
    CHECK(l[1].thread == 0);
    CHECK_STR(Log().get("drafts.list")["form"]["is_active"].str(), "true");

    // Cancel: drafts.delete with the version padded to 7 decimals; the
    // Store drops it.
    Result r;
    e.be->cancelScheduled("Dr1", r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    {
        Log         log;
        json::Value d = log.get("drafts.delete")["form"];
        CHECK_STR(d["draft_id"].str(), "Dr1");
        CHECK_STR(d["client_last_updated_ts"].str(), "1700000000.1234560");
    }
    CHECK(std::none_of(e.store.scheduled().begin(), e.store.scheduled().end(), [](const auto &s) {
        return s.id == "Dr1";
    }));

    // Edited elsewhere meanwhile: once more with a newer version, then gone.
    model::Store::ScheduledItem it;
    it.id      = "Dr9";
    it.version = "1700000000.5";
    it.conv    = e.general;
    it.at      = 1900000000;
    REQUIRE(pumpUntil([&] { return Log().count("drafts.list") == 2; }));
    pumpFor(50);
    e.store.setScheduled({it});
    script("drafts.delete", R"([{"ok":false,"error":"draft_has_conflict"}])");
    Result c;
    e.be->cancelScheduled("Dr9", c.cb());
    REQUIRE(pumpUntil([&] { return c.called; }));
    CHECK(c.ok);
    {
        Log log;
        CHECK(log.count("drafts.delete") == 3);
        const std::string v(log.get("drafts.delete", 2)["form"]["client_last_updated_ts"].str());
        CHECK(v.size() == 18 && v[10] == '.' && v > "1700000000.5000000");
    }
    CHECK_FALSE(e.store.hasScheduled());

    // A refusal says why and keeps it.
    std::vector<std::string> errors;
    e.be->onError = [&](const std::string &m) { errors.push_back(m); };
    REQUIRE(pumpUntil([&] { return Log().count("drafts.list") == 3; }));
    pumpFor(50);
    e.store.setScheduled({it});
    script("drafts.delete", R"([{"ok":false,"error":"ratelimited_custom"}])");
    script("drafts.list", R"([{"ok":true,"drafts":[{"id":"Dr9","last_updated_ts":"1700000000.5",
        "date_scheduled":1900000000,"destinations":[{"channel_id":"C1"}],"blocks":[]}]}])");
    Result f;
    e.be->cancelScheduled("Dr9", f.cb());
    REQUIRE(pumpUntil([&] { return f.called; }));
    CHECK_FALSE(f.ok);
    CHECK(e.store.hasScheduled());
    REQUIRE(errors.size() == 1);
    CHECK_STR(errors[0], "Couldn't cancel the scheduled message: ratelimited_custom");
}

TEST("slack write: scheduled messages — a token lists and cancels Slack's scheduled messages") {
    if (!haveServer())
        return;
    Env                e;
    slack::Credentials cr;
    cr.token  = "xoxp-test";
    cr.teamId = "T1";
    slack::SlackBackend tok(e.store, app(), e.client, cr);
    script(
        "chat.scheduledMessages.list",
        R"([{"ok":true,"scheduled_messages":[
            {"id":"Q1","channel_id":"C1","post_at":1900000000,"text":"*hi*"}]}])"
    );
    tok.refreshScheduled();
    REQUIRE(pumpUntil([&] { return e.store.hasScheduled(); }));
    const auto &l = e.store.scheduled();
    REQUIRE(l.size() == 1);
    CHECK_STR(l[0].id, "Q1");
    CHECK(l[0].conv == e.general);
    CHECK_FALSE(l[0].threadKnown); // the list doesn't say: no Send now
    CHECK_STR(l[0].text, "*hi*");
    // Gone already (sent meanwhile): dropped all the same.
    script(
        "chat.deleteScheduledMessage", R"([{"ok":false,"error":"invalid_scheduled_message_id"}])"
    );
    Result r;
    tok.cancelScheduled("Q1", r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }));
    Log         log;
    json::Value d = log.get("chat.deleteScheduledMessage")["form"];
    CHECK_STR(d["channel"].str(), "C1");
    CHECK_STR(d["scheduled_message_id"].str(), "Q1");
    CHECK_FALSE(e.store.hasScheduled());
}

TEST("slack write: pins, stars, leave, members, DMs") {
    if (!haveServer())
        return;
    Env e;
    e.be->setPinned(e.general, e.old, true);
    CHECK(e.store.findMessage(e.general, e.old)->pinned);
    CHECK(e.store.findMessage(e.general, e.old)->pinnedBy == e.me);
    script("stars.add", R"([{"ok":false,"error":"channel_not_found"}])");
    e.be->setStarred(e.general, true);
    CHECK(e.store.conversation(e.general).starred);
    e.be->leave(e.dm); // a DM closes
    CHECK(!e.store.conversation(e.dm).member);
    std::vector<model::UserRef> members;
    bool                        gotMembers = false;
    e.be->loadMembers(e.general, [&](std::vector<model::UserRef> m, std::string) {
        members    = std::move(m);
        gotMembers = true;
    });
    ConvRef opened = model::kNoConv - 1;
    e.be->openDm(e.mira, [&](ConvRef c) { opened = c; }); // closed: reopened
    REQUIRE(pumpUntil([&] {
        return gotMembers && opened != model::kNoConv - 1 &&
               !e.store.conversation(e.general).starred;
    }));
    REQUIRE(members.size() == 3);                            // two pages
    CHECK(e.store.conversation(e.general).memberCount == 3); // the header's count
    CHECK(e.store.user(members[2]).id == "U3");
    CHECK(opened == e.store.findConversation("D0NEW")); // the fake's answer
    REQUIRE(opened != model::kNoConv);
    CHECK(e.store.conversation(opened).dmUser == e.mira);
    Log log;
    CHECK(log.get("pins.add")["form"]["timestamp"].str() == model::formatTs(e.old));
    CHECK_STR(log.get("conversations.close")["form"]["channel"].str(), "D1");
    CHECK_STR(log.get("conversations.members", 1)["form"]["cursor"].str(), "page2");
    CHECK_STR(log.get("conversations.open")["form"]["users"].str(), "UMIRA");
    // A refusal reaches the error banner as is.
    std::string banner;
    e.be->onError = [&](const std::string &m) { banner = m; };
    script("conversations.open", R"([{"ok":false,"error":"cannot_dm_bot"}])");
    const model::UserRef three = e.store.findUser("U3");
    REQUIRE(three != model::kNoUser);
    opened = model::kNoConv - 1;
    e.be->openDm(three, [&](ConvRef c) { opened = c; });
    REQUIRE(pumpUntil([&] { return opened != model::kNoConv - 1; }));
    CHECK(opened == model::kNoConv);
    CHECK_STR(banner, "cannot_dm_bot");
    e.be->onError = nullptr;
}

TEST("slack write: a group DM opens with the others' ids, or reuses an open one") {
    if (!haveServer())
        return;
    Env         e;
    model::User u;
    u.id                        = "UJONAS";
    u.name                      = "jonas";
    const model::UserRef jonas  = e.store.addUser(u);
    u.id                        = "UPRIYA";
    u.name                      = "priya";
    const model::UserRef priya  = e.store.addUser(u);
    ConvRef              opened = model::kNoConv - 1;
    // Me and a repeat are dropped; the rest go as one comma list, and the
    // answer is a new group of exactly us.
    script("conversations.open", R"([{"ok":true,"channel":{"id":"G0NEW"}}])");
    e.be->openDmGroup({jonas, e.me, priya, jonas}, [&](ConvRef c) { opened = c; });
    REQUIRE(pumpUntil([&] { return opened != model::kNoConv - 1; }));
    REQUIRE(opened == e.store.findConversation("G0NEW"));
    const model::Conversation &g = e.store.conversation(opened);
    CHECK(g.kind == model::ConvKind::Group);
    CHECK(g.member);
    CHECK(g.members.size() == 3);
    CHECK(std::find(g.members.begin(), g.members.end(), e.me) != g.members.end());
    {
        Log log;
        CHECK(log.count("conversations.open") == 1);
        CHECK_STR(log.get("conversations.open")["form"]["users"].str(), "UJONAS,UPRIYA");
    }
    // The same people again, in another order: the open group, no call.
    opened = model::kNoConv - 1;
    e.be->openDmGroup({priya, jonas}, [&](ConvRef c) { opened = c; });
    REQUIRE(pumpUntil([&] { return opened != model::kNoConv - 1; }));
    CHECK(opened == e.store.findConversation("G0NEW"));
    CHECK(Log().count("conversations.open") == 1);
    // A closed one is asked for, and comes back open.
    e.store.updateConversation(opened, [](model::Conversation &c) { c.member = false; });
    script("conversations.open", R"([{"ok":true,"channel":{"id":"G0NEW"}}])");
    opened = model::kNoConv - 1;
    e.be->openDmGroup({jonas, priya}, [&](ConvRef c) { opened = c; });
    REQUIRE(pumpUntil([&] { return opened != model::kNoConv - 1; }));
    CHECK(opened == e.store.findConversation("G0NEW"));
    CHECK(e.store.conversation(opened).member);
    CHECK(Log().count("conversations.open") == 2);
    // One person is a DM; nobody but me is nothing, without a call.
    opened = model::kNoConv - 1;
    e.be->openDmGroup({e.me}, [&](ConvRef c) { opened = c; });
    REQUIRE(pumpUntil([&] { return opened != model::kNoConv - 1; }));
    CHECK(opened == model::kNoConv);
    CHECK(Log().count("conversations.open") == 2);
    // A refusal reaches the error banner as is.
    std::string banner;
    e.be->onError = [&](const std::string &m) { banner = m; };
    script("conversations.open", R"([{"ok":false,"error":"too_many_users"}])");
    opened = model::kNoConv - 1;
    e.be->openDmGroup({jonas, e.mira}, [&](ConvRef c) { opened = c; });
    REQUIRE(pumpUntil([&] { return opened != model::kNoConv - 1; }));
    CHECK(opened == model::kNoConv);
    CHECK_STR(banner, "too_many_users");
    e.be->onError = nullptr;
}

TEST("slack write: status, profile and photo") {
    if (!haveServer())
        return;
    Env    e;
    Result st;
    e.be->setStatus("palm_tree", "Away", 1900000000, st.cb());
    REQUIRE(pumpUntil([&] { return st.called; }));
    CHECK(st.ok);
    CHECK(e.store.user(e.me).statusEmoji == "palm_tree" && e.store.user(e.me).statusText == "Away");
    CHECK(e.store.user(e.me).statusExpiry == 1900000000);
    model::Backend::MyProfile p;
    bool                      loaded = false;
    e.be->loadMyProfile([&](model::Backend::MyProfile x) {
        p      = std::move(x);
        loaded = true;
    });
    REQUIRE(pumpUntil([&] { return loaded; }));
    CHECK(p.displayName == "Me" && p.email == "me@example.com" && p.phone == "123");
    CHECK_STR(p.avatar, "https://img/192.png");
    Result up;
    e.be->updateProfile("New me", "me@example.com", "123", up.cb()); // only the name changed
    REQUIRE(pumpUntil([&] { return up.called; }));
    CHECK(up.ok && e.store.user(e.me).displayName == "New me");
    const std::string photo = file::join(base::env("HOME"), "me.png");
    REQUIRE(file::writeAtomic(photo, "not really a png"));
    Result ph;
    e.be->setPhoto(photo, ph.cb());
    REQUIRE(pumpUntil([&] { return ph.called; }));
    CHECK(ph.ok);
    CHECK_STR(e.store.user(e.me).avatar, "https://img/new512.png");
    Log log;
    CHECK_STR(
        log.get("users.profile.set")["form"]["profile"].str(),
        R"({"status_text":"Away","status_emoji":":palm_tree:","status_expiration":1900000000})"
    );
    CHECK_STR(
        log.get("users.profile.set", 1)["form"]["profile"].str(), R"({"display_name":"New me"})"
    );
    json::Value set = log.get("users.setPhoto");
    CHECK_STR(set["form"]["filename"].str(), "me.png");
    CHECK_STR(set["form"]["field"].str(), "image");
    CHECK(set["ctype"].str().substr(0, 19) == "multipart/form-data");
    CHECK_STR(set["auth"].str(), "Bearer xoxc-test");
    CHECK(set["len"].integer() > int64_t(std::string_view("not really a png").size()));
    // A failure also reaches the banner, with the re-auth hint.
    std::vector<std::string> errors;
    e.be->onError = [&](const std::string &m) { errors.push_back(m); };
    script("users.profile.set", R"([{"ok":false,"error":"missing_scope"}])");
    Result bad;
    e.be->updateProfile("Newer me", "me@example.com", "123", bad.cb());
    REQUIRE(pumpUntil([&] { return bad.called; }));
    CHECK(!bad.ok);
    REQUIRE(errors.size() == 1);
    CHECK_STR(
        errors[0],
        "Could not update profile: missing_scope \xE2\x80\x94 sign in to this workspace again "
        "to grant the new permission"
    );
}

TEST("slack write: emoji.add uploads a custom emoji, then the list is read again") {
    if (!haveServer())
        return;
    Env e;
    // A browser session can add one; an OAuth sign-in sees it greyed out.
    CHECK(e.be->emojiUpload().shown);
    CHECK(e.be->emojiUpload().blocked.empty());
    {
        slack::Credentials oauth;
        oauth.token  = "xoxp-test";
        oauth.teamId = "T1";
        model::Store        st;
        slack::SlackBackend app2(st, app(), e.client, oauth);
        CHECK(app2.emojiUpload().shown);
        CHECK_FALSE(app2.emojiUpload().blocked.empty());
    }
    const std::string pic = file::join(base::env("HOME"), "party.gif");
    REQUIRE(file::writeAtomic(pic, "GIF89a not really"));
    script("emoji.list", R"([{"ok":true,"emoji":{"party_cat":"https://emoji/party_cat.gif"}}])");
    Result add;
    e.be->addEmoji("party_cat", pic, add.cb());
    REQUIRE(pumpUntil([&] { return add.called; }));
    CHECK(add.ok);
    // Done only once the list read again has it (the picker that comes back
    // looks for it straight away).
    CHECK_FALSE(e.store.emojiFor("party_cat").image.empty());
    Log         log;
    json::Value sent = log.get("emoji.add");
    CHECK_STR(sent["form"]["name"].str(), "party_cat");
    CHECK_STR(sent["form"]["mode"].str(), "data");
    CHECK_STR(sent["form"]["field"].str(), "image");
    CHECK_STR(sent["form"]["filename"].str(), "party.gif");
    CHECK_STR(sent["auth"].str(), "Bearer xoxc-test");
    // Slack's refusal comes back as its own error.
    script("emoji.add", R"([{"ok":false,"error":"error_name_taken"}])");
    Result taken;
    e.be->addEmoji("party_cat", pic, taken.cb());
    REQUIRE(pumpUntil([&] { return taken.called; }));
    CHECK_FALSE(taken.ok);
    CHECK_STR(taken.err, "error_name_taken");
    // A file that isn't there: no request at all.
    Result missing;
    e.be->addEmoji("ghost", "/no/such/file.png", missing.cb());
    REQUIRE(pumpUntil([&] { return missing.called; }));
    CHECK_STR(missing.err, "file_unreadable");
}

TEST("slack write: presence — away or auto, then the re-polled snapshot answers") {
    if (!haveServer())
        return;
    Env e;
    script(
        "users.getPresence",
        R"([{"ok":true,"presence":"away","online":false,"manual_away":true},
            {"ok":true,"presence":"away","online":false,"manual_away":false}])"
    );
    Result away;
    e.be->setPresence(true, away.cb());
    REQUIRE(pumpUntil([&] { return away.called; }));
    CHECK(away.ok);
    // Answered only once the snapshot is in, so the footer settles on it.
    CHECK(e.be->selfPresence().loaded && e.be->selfPresence().manualAway);
    CHECK_FALSE(e.store.user(e.me).active);
    Result automatic;
    e.be->setPresence(false, automatic.cb());
    REQUIRE(pumpUntil([&] { return automatic.called; }));
    CHECK(automatic.ok && !e.be->selfPresence().manualAway);
    CHECK(e.be->selfPresence().phantomAway()); // no official client holds a socket
    Log log;
    CHECK_STR(
        log.order(), "users.setPresence,users.getPresence,users.setPresence,users.getPresence"
    );
    CHECK_STR(log.get("users.setPresence")["form"]["presence"].str(), "away");
    CHECK_STR(log.get("users.setPresence", 1)["form"]["presence"].str(), "auto");
    // A rejection says why and polls nothing.
    script("users.setPresence", R"([{"ok":false,"error":"missing_scope"}])");
    Result no;
    e.be->setPresence(true, no.cb());
    REQUIRE(pumpUntil([&] { return no.called; }));
    CHECK(!no.ok && no.err == "missing_scope");
    CHECK(Log().count("users.getPresence") == 2);
}

TEST("slack write: canvases — look-up, meta, content, create, edit one change per call, delete") {
    if (!haveServer())
        return;
    Env e;
    using Change = model::Backend::CanvasChange;
    script("conversations.info", R"([{"ok":true,"channel":{"id":"C1","name":"general",
        "properties":{"canvas":{"file_id":"FC1"}}}}])");
    std::string id = "-";
    e.be->loadChannelCanvas(e.general, [&](std::string f) { id = f; });
    REQUIRE(pumpUntil([&] { return id != "-"; }));
    CHECK_STR(id, "FC1");
    CHECK_STR(e.store.conversation(e.general).canvasId, "FC1");

    script("files.info", R"([{"ok":true,"file":{"title":"Plan","permalink":"https://x/FC1"}}])");
    std::string title, link;
    bool        meta = false;
    e.be->loadCanvasMeta("FC1", [&](std::string t, std::string l, model::Backend::CanvasState) {
        title = t, link = l, meta = true;
    });
    REQUIRE(pumpUntil([&] { return meta; }));
    CHECK_STR(title, "Plan");
    CHECK_STR(link, "https://x/FC1");
    CHECK_STR(e.store.conversation(e.general).canvasTitle, "Plan");

    // The content: files.info's url_private. This fixture's is plain http, so
    // it gets no credentials (the download boundary; https Slack hosts keep
    // them); the body is served either way.
    script(
        "files.info",
        (R"([{"ok":true,"file":{"url_private":")" + server() + R"(/files-pri/T1-FC1/canvas"}}])")
            .c_str()
    );
    std::string html, herr = "-";
    e.be->loadCanvasContent("FC1", [&](std::string h, std::string err) { html = h, herr = err; });
    REQUIRE(pumpUntil([&] { return herr != "-"; }));
    CHECK_STR(herr, "");
    CHECK(html.find("<p id=\"a\">Hello</p>") != std::string::npos);
    CHECK_STR(Log().get("download")["auth"].str(), "");
    CHECK_STR(Log().get("download")["cookie"].str(), "");

    // A rename then a whole-document replace: two canvases.edit calls.
    Result r;
    e.be->editCanvas(
        "FC1", {{Change::Op::Rename, "Roadmap"}, {Change::Op::ReplaceAll, "# Hi"}}, r.cb()
    );
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    {
        Log log;
        CHECK(log.count("canvases.edit") == 2);
        json::Document a, b;
        REQUIRE(
            a.parse(std::string(log.get("canvases.edit", 0)["form"]["changes"].str()), nullptr)
        );
        REQUIRE(
            b.parse(std::string(log.get("canvases.edit", 1)["form"]["changes"].str()), nullptr)
        );
        CHECK_STR(a.root()[0]["operation"].str(), "rename");
        CHECK_STR(a.root()[0]["title_content"]["markdown"].str(), "Roadmap");
        CHECK_STR(b.root()[0]["operation"].str(), "replace");
        CHECK_STR(b.root()[0]["document_content"]["markdown"].str(), "# Hi");
        CHECK_STR(log.get("canvases.edit")["form"]["canvas_id"].str(), "FC1");
    }
    CHECK_STR(e.store.conversation(e.general).canvasTitle, "Roadmap");

    Result del;
    e.be->deleteCanvas("FC1", del.cb());
    REQUIRE(pumpUntil([&] { return del.called; }));
    CHECK(del.ok);
    CHECK(e.store.conversation(e.general).canvasId.empty());
    CHECK(e.store.conversation(e.general).canvasTitle.empty());

    // Created with its markdown; the Store names it until the rename.
    script("conversations.canvases.create", R"([{"ok":true,"canvas_id":"FC2"}])");
    std::string created, cerr = "-";
    e.be->createChannelCanvas(e.general, "Body", [&](std::string f, std::string err) {
        created = f, cerr = err;
    });
    REQUIRE(pumpUntil([&] { return cerr != "-"; }));
    CHECK_STR(created, "FC2");
    CHECK_STR(e.store.conversation(e.general).canvasId, "FC2");
    json::Document dc;
    REQUIRE(dc.parse(
        std::string(Log().get("conversations.canvases.create")["form"]["document_content"].str()),
        nullptr
    ));
    CHECK_STR(dc.root()["markdown"].str(), "Body");
    CHECK_STR(Log().get("conversations.canvases.create")["form"]["channel_id"].str(), "C1");
}

TEST("slack: bookmarks are the links and workflows in rank order; a failed list says so") {
    if (!haveServer())
        return;
    Env e;
    script("bookmarks.list", R"([{"ok":true,"bookmarks":[
        {"id":"Bk1","type":"pinned_message","title":null,"link":"","emoji":null,"rank":"5"},
        {"id":"Bk2","type":"link","title":"Retro","link":"https://miro.com/b","emoji":null,
         "icon_url":"https://miro.com/i.png","rank":"u","parent_id":null},
        {"id":"Bk3","type":"link","title":"Test env &amp; more","link":"https://app.asana.com/0/1",
         "emoji":":rocket:","icon_url":null,"rank":"G","parent_id":"Bk9"},
        {"id":"Bk4","type":"shortcut","title":"Give a Shoutout!",
         "link":"https://slack.com/shortcuts/Ft1/x","rank":"g"}]},
        {"ok":false,"error":"missing_scope"}])");
    bool                         called = false, ok = false;
    std::vector<model::Bookmark> got;
    e.be->loadBookmarks(e.general, [&](bool k, std::vector<model::Bookmark> b) {
        called = true, ok = k, got = std::move(b);
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK(ok);
    REQUIRE(got.size() == 3); // no pins marker
    CHECK_STR(got[0].id, "Bk3");
    CHECK_STR(got[0].title, "Test env & more");
    CHECK_STR(got[0].emoji, ":rocket:");
    CHECK(got[0].workflow.empty());
    // The workflow, its trigger read from the link.
    CHECK_STR(got[1].id, "Bk4");
    CHECK_STR(got[1].workflow, "Ft1");
    CHECK_STR(got[2].title, "Retro");
    CHECK_STR(got[2].link, "https://miro.com/b");
    CHECK_STR(got[2].iconUrl, "https://miro.com/i.png");
    CHECK_STR(Log().get("bookmarks.list")["form"]["channel_id"].str(), "C1");
    // An older OAuth token without bookmarks:read.
    called = false;
    e.be->loadBookmarks(e.general, [&](bool k, std::vector<model::Bookmark> b) {
        called = true, ok = k, got = std::move(b);
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK_FALSE(ok);
    CHECK(got.empty());
}

TEST("slack: a conversation's files come a page at a time, newest first") {
    if (!haveServer())
        return;
    Env e;
    script("files.list", R"([{"ok":true,"files":[
        {"id":"F1","name":"a.png","mimetype":"image/png","pretty_type":"PNG","user":"UMIRA",
         "created":1700000000,"size":10,"url_private":"https://f/a","thumb_360":"https://t/a",
         "original_w":10,"original_h":10,"permalink":"https://p/a"},
         {"id":"F2","name":"b.pdf","mimetype":"application/pdf","pretty_type":"PDF","user":"UME",
          "created":1700000100,"size":2048,"url_private":"https://f/b","permalink":"https://p/b",
          "is_external":true,"external_url":"https://example.com/files/b.pdf"}],
         "paging":{"count":50,"total":5,"page":1,"pages":2}},
         {"ok":true,"files":[
          {"id":"F0","name":"c.txt","user":"UNEW","created":1600000002,
           "is_external":true,"external_url":"file:///tmp/document","permalink":"https://p/c"},
          {"id":"F3","name":"d.txt","created":1600000001,"is_external":true,
           "external_url":"https:///document","permalink":"https://p/d"},
          {"id":"F4","name":"e.txt","created":1600000000,"external_url":"https://example.com/e",
           "url_private":"https://f/e"}],
          "paging":{"count":50,"total":5,"page":2,"pages":2}}])");
    model::Backend::FilesPage page;
    bool                      called = false;
    e.be->loadConversationFiles(e.general, 1, [&](model::Backend::FilesPage p) {
        called = true, page = std::move(p);
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK_STR(page.error, "");
    REQUIRE(page.files.size() == 2);
    CHECK_STR(page.files[0].file.id, "F2"); // the newer first
    CHECK(page.files[0].user == e.me);
    CHECK(page.files[0].created == 1700000100);
    CHECK_STR(page.files[0].file.permalink, "https://p/b");
    CHECK_STR(page.files[0].file.webUrl(), "https://example.com/files/b.pdf");
    CHECK_STR(page.files[0].file.source(), "https://f/b");
    CHECK(page.files[1].user == e.mira);
    CHECK_STR(page.files[1].file.path, "https://t/a"); // an image shows its thumb
    CHECK(page.nextPage == 2);
    {
        Log log;
        CHECK_STR(log.get("files.list")["form"]["channel"].str(), "C1");
        CHECK_STR(log.get("files.list")["form"]["page"].str(), "1");
    }
    called = false;
    e.be->loadConversationFiles(e.general, 2, [&](model::Backend::FilesPage p) {
        called = true, page = std::move(p);
    });
    REQUIRE(pumpUntil([&] { return called; }));
    REQUIRE(page.files.size() == 3);
    CHECK_STR(page.files[0].file.id, "F0");
    CHECK(page.files[0].user != model::kNoUser); // someone the roster doesn't have yet
    CHECK_STR(page.files[0].file.webUrl(), "https://p/c");
    CHECK_STR(page.files[1].file.webUrl(), "https://p/d");
    CHECK_STR(page.files[2].file.webUrl(), "https://f/e");
    CHECK(page.nextPage == 0);
    CHECK_STR(Log().get("files.list", 1)["form"]["page"].str(), "2");
}

TEST("slack write: a file on another host is downloaded without the workspace's credentials") {
    if (!haveServer())
        return;
    // The same fake, by a name that isn't the API's: a remote file's address.
    std::string  other = server();
    const size_t at    = other.find("127.0.0.1");
    REQUIRE(at != std::string::npos);
    other.replace(at, 9, "localhost");
    const std::string dir = file::join(base::env("HOME"), "remote-file-test");
    REQUIRE(file::makeDirs(dir));
    Env    e;
    Result r;
    e.be->downloadFile(other + "/files-pri/T1-F1/photo.bin", file::join(dir, "photo.bin"), r.cb());
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    Log log;
    CHECK_STR(log.get("download")["auth"].str(), "");
    CHECK_STR(log.get("download")["cookie"].str(), "");
}

TEST("slack: a file's message is its first share in the conversation") {
    if (!haveServer())
        return;
    Env e;
    script("files.info", R"([{"ok":true,"file":{"id":"F1","name":"a.png","shares":{
        "public":{"C9":[{"ts":"1700000001.000100"}],
                  "C1":[{"ts":"1700000300.000100"},
                        {"ts":"1700000200.000100","thread_ts":"1700000100.000100"}]}}}},
        {"ok":true,"file":{"id":"F2","shares":{
        "private":{"C1":[{"ts":"1700000400.000100","thread_ts":"1700000400.000100"}]}}}},
        {"ok":true,"file":{"id":"F3","shares":{"public":{"C9":[{"ts":"1700000001.000100"}]}}}}])");
    model::Ts  ts = 0, thread = 0;
    const auto find = [&](const char *id) {
        bool called = false;
        e.be->findFileMessage(e.general, id, [&](model::Ts t, model::Ts root) {
            called = true, ts = t, thread = root;
        });
        REQUIRE(pumpUntil([&] { return called; }));
    };
    find("F1"); // a reply
    CHECK(ts == model::parseTs("1700000200.000100"));
    CHECK(thread == model::parseTs("1700000100.000100"));
    CHECK_STR(Log().get("files.info")["form"]["file"].str(), "F1");
    find("F2"); // a thread's root is a message of the channel
    CHECK(ts == model::parseTs("1700000400.000100"));
    CHECK(thread == 0);
    find("F3"); // shared elsewhere only
    CHECK(ts == 0);
}

#if !defined(__APPLE__)
// A Slack-hosted download still carries the workspace's credentials. The
// fake's HTTPS file host is behind its CONNECT proxy, so the request really
// is HTTPS to files.slack.com: the received headers are what is checked.
TEST("slack write: a Slack file download carries the token and d cookie") {
    if (!haveServer())
        return;
    const fakeslack::TlsProxy &tls = fakeslack::tlsProxy();
    if (tls.proxy.empty()) {
        std::fprintf(stderr, "  skip: %s\n", tls.error.c_str());
        return;
    }
    ProxyEnv          env(tls);
    Env               e;
    const std::string dir = base::test::makeTempDir("msga-slack-download-");
    REQUIRE(!dir.empty());
    const std::string to = file::join(dir, "photo.bin");
    Result            r;
    e.be->downloadFile("https://files.slack.com/files-pri/T1-F1/photo.bin", to, r.cb());
    CHECK_FALSE(r.called); // never inside the call
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    std::string got;
    REQUIRE(file::readAll(to, &got));
    REQUIRE(got.size() == 1024);
    CHECK_FALSE(file::exists(to + ".part")); // streamed there, then renamed
    for (size_t i = 0; i < got.size(); ++i)
        if (uint8_t(got[i]) != i % 256) {
            CHECK(false);
            break;
        }
    const Log         log;
    const DownloadHit hit = downloadHit(log, "photo.bin");
    REQUIRE(hit.found);
    CHECK_STR(hit.path, "/files-pri/T1-F1/photo.bin");
    CHECK_STR(hit.auth, "Bearer xoxc-test");
    CHECK(hit.cookie.find("d=xoxd-test") != std::string::npos);

    // An error status: a failure, nothing written.
    Result            miss;
    const std::string none = file::join(dir, "none.bin");
    e.be->downloadFile("https://files.slack.com/files-pri/T1-F2/missing", none, miss.cb());
    REQUIRE(pumpUntil([&] { return miss.called; }));
    CHECK_FALSE(miss.ok);
    CHECK_STR(miss.err, "http 404");
    CHECK_FALSE(file::exists(none));
    CHECK_FALSE(file::exists(none + ".part"));
    // The backend gone before the answer: done still runs (the caller's
    // background job ends), as a failure.
    Result gone;
    e.be->downloadFile(
        "https://files.slack.com/files-pri/T1-F3/late.bin", file::join(dir, "late.bin"), gone.cb()
    );
    e.be.reset();
    REQUIRE(pumpUntil([&] { return gone.called; }));
    CHECK_FALSE(gone.ok);
    CHECK_STR(gone.err, "cancelled");
}

// An OAuth workspace has no session cookie: only its Bearer token goes.
TEST("slack write: an OAuth Slack file download carries only its Bearer token") {
    if (!haveServer())
        return;
    const fakeslack::TlsProxy &tls = fakeslack::tlsProxy();
    if (tls.proxy.empty()) {
        std::fprintf(stderr, "  skip: %s\n", tls.error.c_str());
        return;
    }
    ProxyEnv          env(tls);
    Env               e(true);
    const std::string dir = base::test::makeTempDir("msga-slack-oauth-");
    REQUIRE(!dir.empty());
    Result r;
    e.be->downloadFile(
        "https://files.slack.com/files-pri/T1-F1/oauth.bin", file::join(dir, "oauth.bin"), r.cb()
    );
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok);
    const Log         log;
    const DownloadHit hit = downloadHit(log, "oauth.bin");
    REQUIRE(hit.found);
    CHECK_STR(hit.auth, "Bearer xoxp-oauth");
    CHECK_STR(hit.cookie, "");
}

// A file's url_private is not proof it lives on Slack: an external file's
// points at its provider. Only Slack's own https hosts may see the token
// and the d cookie; the public CDN and plain http never do.
TEST("slack write: external, CDN and plain-http downloads carry no credentials") {
    if (!haveServer())
        return;
    const fakeslack::TlsProxy &tls = fakeslack::tlsProxy();
    if (tls.proxy.empty()) {
        std::fprintf(stderr, "  skip: %s\n", tls.error.c_str());
        return;
    }
    ProxyEnv          env(tls);
    Env               e;
    const std::string dir = base::test::makeTempDir("msga-slack-external-");
    REQUIRE(!dir.empty());
    // An arbitrary third-party https host (the fake's TLS server, direct).
    Result r;
    e.be->downloadFile(
        "https://localhost:" + std::to_string(tls.port) + "/files-pri/T1-F1/provider.bin",
        file::join(dir, "provider.bin"),
        r.cb()
    );
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok); // it serves without auth; the bytes are still downloaded
    {
        const Log         log;
        const DownloadHit hit = downloadHit(log, "provider.bin");
        REQUIRE(hit.found);
        CHECK_STR(hit.auth, "");
        CHECK_STR(hit.cookie, "");
    }
    // Slack's public CDN (files.slack-edge.com) needs none.
    Result cdn;
    e.be->downloadFile(
        "https://files.slack-edge.com/files-pri/T1-F1/cdn.bin", file::join(dir, "cdn.bin"), cdn.cb()
    );
    REQUIRE(pumpUntil([&] { return cdn.called; }));
    CHECK(cdn.ok);
    {
        const Log         log;
        const DownloadHit hit = downloadHit(log, "cdn.bin");
        REQUIRE(hit.found);
        CHECK_STR(hit.auth, "");
        CHECK_STR(hit.cookie, "");
    }
    // Plain http: never, even when the host name looks like a file.
    Result http;
    e.be->downloadFile(
        server() + "/files-pri/T1-F1/http.bin", file::join(dir, "http.bin"), http.cb()
    );
    REQUIRE(pumpUntil([&] { return http.called; }));
    CHECK(http.ok);
    {
        const Log         log;
        const DownloadHit hit = downloadHit(log, "http.bin");
        REQUIRE(hit.found);
        CHECK_STR(hit.auth, "");
        CHECK_STR(hit.cookie, "");
    }
    // Invalid URLs do not reach the network at all.
    Result bad;
    e.be->downloadFile("file:///tmp/nope", file::join(dir, "nope"), bad.cb());
    REQUIRE(pumpUntil([&] { return bad.called; }));
    CHECK_FALSE(bad.ok);
    CHECK_STR(bad.err, "url");
    CHECK_FALSE(file::exists(file::join(dir, "nope")));
}

// A Slack-hosted file can redirect anywhere. The first request carries the
// credentials; the redirected request to another host must not.
TEST("slack write: a Slack file redirect cannot forward credentials") {
    if (!haveServer())
        return;
    const fakeslack::TlsProxy &tls = fakeslack::tlsProxy();
    if (tls.proxy.empty()) {
        std::fprintf(stderr, "  skip: %s\n", tls.error.c_str());
        return;
    }
    ProxyEnv          env(tls);
    Env               e;
    const std::string dir = base::test::makeTempDir("msga-slack-redirect-");
    REQUIRE(!dir.empty());
    const std::string target =
        "https://localhost:" + std::to_string(tls.port) + "/files-pri/T1-F1/redirected.bin";
    Result r;
    e.be->downloadFile(
        "https://files.slack.com/redirect?to=" + net::percentEncode(target),
        file::join(dir, "redirected.bin"),
        r.cb()
    );
    REQUIRE(pumpUntil([&] { return r.called; }));
    CHECK(r.ok); // the other https host serves it without credentials
    {
        const Log         log;
        const DownloadHit first  = downloadHit(log, "/redirect?", true);
        const DownloadHit second = downloadHit(log, "redirected.bin");
        REQUIRE(first.found);
        REQUIRE(second.found);
        CHECK_STR(first.auth, "Bearer xoxc-test");
        CHECK(first.cookie.find("d=xoxd-test") != std::string::npos);
        CHECK_STR(second.auth, "");
        CHECK_STR(second.cookie, "");
    }
    // An https -> http redirect is not followed at all: the 302 comes back,
    // and the plain-http server never sees the request.
    Result downgrade;
    e.be->downloadFile(
        "https://files.slack.com/redirect?to=" +
            net::percentEncode(server() + "/files-pri/T1-F1/downgrade.bin"),
        file::join(dir, "downgrade.bin"),
        downgrade.cb()
    );
    REQUIRE(pumpUntil([&] { return downgrade.called; }));
    CHECK_FALSE(downgrade.ok);
    CHECK_STR(downgrade.err, "http 302");
    const Log log;
    CHECK_FALSE(downloadHit(log, "downgrade.bin").found);
}
#endif // !__APPLE__

TEST("slack: on Grid the org's methods go with the org token and the workspace's team_id") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    net::Client client{app()};
    slack::Auth a{"xoxc-ws", "xoxd-c"};
    a.orgToken       = "xoxc-org";
    a.orgTeamId      = "T1";
    int        done  = 0;
    const auto count = [&done](const json::Document &, const std::string &) { ++done; };
    slack::apiCall(client, a, "client.counts", {}, count);
    slack::apiCall(client, a, "subscriptions.thread.getView", "limit=10&team_id=T9", count);
    slack::apiCall(client, a, "conversations.history", "channel=C1", count);
    // Answered first: concurrent calls reach the log in any order, and the
    // two client.counts entries below are told apart by position.
    REQUIRE(pumpUntil([&] { return done == 3; }));
    slack::Auth plain{"xoxc-ws", "xoxd-c"}; // off Grid: no org token
    slack::apiCall(client, plain, "client.counts", {}, count);
    REQUIRE(pumpUntil([&] { return done == 4; }));
    const Log log;
    // Concurrent API calls may reach the fake server in either order.
    // Match responses by token instead of relying on arrival order.
    const json::Value firstCount = log.get("client.counts", 0);
    const json::Value secondCount = log.get("client.counts", 1);
    const bool firstIsOrg = firstCount["auth"].str() == "Bearer xoxc-org";
    const json::Value counts = firstIsOrg ? firstCount : secondCount;
    CHECK_STR(counts["auth"].str(), "Bearer xoxc-org");
    CHECK_STR(counts["cookie"].str(), "d=xoxd-c");
    CHECK_STR(counts["form"]["team_id"].str(), "T1");
    // A caller's own team_id stays, never a second one.
    const json::Value view = log.get("subscriptions.thread.getView");
    CHECK_STR(view["auth"].str(), "Bearer xoxc-org");
    CHECK_STR(view["form"]["team_id"].str(), "T9");
    CHECK_STR(view["form"]["limit"].str(), "10");
    // Every other method is untouched.
    const json::Value history = log.get("conversations.history");
    CHECK_STR(history["auth"].str(), "Bearer xoxc-ws");
    CHECK(history["form"]["team_id"].str().empty());
    const json::Value offGrid = firstIsOrg ? secondCount : firstCount;
    CHECK_STR(offGrid["auth"].str(), "Bearer xoxc-ws");
    CHECK(offGrid["form"]["team_id"].str().empty());
}

#endif // !_WIN32
