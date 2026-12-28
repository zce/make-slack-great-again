// Expired sessions keep the cache available after the network backend stops.
#include "app/cache/workspace_cache.h"
#include "app/model/jobs.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#include "base/file.h"
#include "base/time.h"
#include "plat/testing.h"
#include "screens/shell/accounts.h"
#include "screens/shell/composer.h"
#include "screens/shell/quick_switcher.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "support/fake_slack_server.h"
#include "support/test.h"
#include "ui/controls.h"
#include "ui/form_factor.h"

#include <algorithm>

TEST("expired workspace: the cached channel and thread stay available and read-only") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"ok":false,"error":"invalid_auth"},
            "conversations.history":{"ok":false,"error":"invalid_auth"},
            "conversations.replies":{"ok":false,"error":"invalid_auth"}
        })")
            .ok()
    );

    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    const auto          saveWorkspace = [&](std::string prefix) {
        slack::Credentials c;
        c.teamId = prefix + std::to_string(base::monotonicMs());
        c.token  = "xoxc-fixture";
        c.cookie = "xoxd-fixture";
        auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const auto          first = saveWorkspace("TEXPIRED1"), second = saveWorkspace("TEXPIRED2");
    constexpr model::Ts ts = 1780000000000010;
    {
        model::Store          saved;
        cache::WorkspaceCache disk(
            app->platform(), saved, cache::WorkspaceCache::dirFor(app->platform(), first)
        );
        json::Document metadata;
        disk.load(&metadata);
        for (const char *id : {"CFIRST", "CSECOND"}) {
            model::Conversation channel;
            channel.id            = id;
            channel.name          = id;
            channel.hasMoreBefore = false;
            const auto conv       = saved.addConversation(std::move(channel));
            disk.track(conv);
            model::Message msg;
            msg.ts   = ts;
            msg.text = "Already cached";
            saved.addMessage(conv, std::move(msg));
        }
        disk.setLastConversation(saved.findConversation("CFIRST"));
        disk.close(true);
    }
    accounts.store().setActive(first);
    accounts.start();
    auto      &cached = ctx.store();
    const auto conv = cached.findConversation("CFIRST"), other = cached.findConversation("CSECOND");
    REQUIRE(conv != model::kNoConv);
    REQUIRE(other != model::kNoConv);

    const auto waitForExpired = [&] {
        const double end = app->nowMs() + 5000;
        while (!sh.workspaceNeedsSignIn() && app->nowMs() < end)
            app->pump(2);
        return sh.workspaceNeedsSignIn();
    };
    REQUIRE(waitForExpired());
    CHECK(sh.signedIn());
    CHECK(!sh.waiting());
    CHECK(&ctx.store() == &cached);
    const auto liveHas = [&](const std::string &key) {
        const auto ws = sh.liveWorkspaces();
        return std::any_of(ws.begin(), ws.end(), [&](const auto &w) { return w.key == key; });
    };
    const auto liveStore = [&](const std::string &key) -> model::Store * {
        for (const auto &w : sh.liveWorkspaces())
            if (w.key == key)
                return w.store;
        return nullptr;
    };
    CHECK(liveHas(first));
    CHECK(liveStore(first) == &cached);
    if constexpr (ui::kMobile) {
        CHECK(sh.current() == model::kNoConv); // a phone starts on the channel list
        sh.open(conv);
    } else {
        CHECK(sh.current() == conv);
    }
    CHECK(cached.findMessage(conv, ts) != nullptr);
    CHECK(!sh.composer().enabled());
    CHECK(cached.findMessage(other, ts) == nullptr);
    sh.open(other);
    CHECK(cached.findMessage(other, ts) != nullptr);
    CHECK(!sh.composer().enabled());
    sh.open(conv);
    CHECK(!sh.composer().enabled());
    sh.open(conv); // opened again, it stays locked
    CHECK(!sh.composer().enabled());
    sh.openThread(conv, ts);
    CHECK(!sh.threadComposer()->enabled());
    sh.closeThread();
    sh.openThread(conv, ts); // the same thread again
    CHECK(!sh.threadComposer()->enabled());
    app->setUserTextScale(1.25f); // builds the open thread again
    for (int i = 0; i < 5; ++i)
        app->pump(2);
    CHECK(!sh.threadComposer()->enabled());

    accounts.switchTo(second);
    REQUIRE(waitForExpired());
    CHECK(sh.signedIn());
    CHECK(!sh.waiting());
    CHECK(&ctx.store() != &cached);
    CHECK(liveHas(first));
    CHECK(liveHas(second));
    CHECK(liveStore(first) == &cached);
    CHECK(liveStore(second) == &ctx.store());
    // The background expired workspace is still observed: its rail dot follows.
    cached.updateConversation(conv, [](model::Conversation &c) {
        c.latest   = base::nowMicros();
        c.unread   = 1;
        c.mentions = 1;
    });
    for (int i = 0; i < 100 && sh.workspaceDot(first) == 0; ++i)
        app->pump(5);
    CHECK(sh.workspaceDot(first) != 0);
    // The quick switcher reaches the cached workspace's conversations.
    sh.showQuickSwitcher();
    shell::QuickSwitcher *qs = sh.quickSwitcher();
    REQUIRE(qs != nullptr);
    qs->field().setText("CFIRST");
    for (int i = 0; i < 50 && qs->results().empty(); ++i)
        app->pump(5);
    CHECK(!qs->results().empty());
    win.closeAllPopups();
    app->pump(2);
    accounts.switchTo(first);
    CHECK(&ctx.store() == &cached);
    if constexpr (ui::kMobile) {
        CHECK(sh.current() == model::kNoConv);
        sh.open(conv);
    } else {
        CHECK(sh.current() == conv);
    }
    CHECK(sh.workspaceNeedsSignIn());
    CHECK(!sh.composer().enabled());

    // A sign-in link to it offers to sign in again, not its cached copy.
    cached.workspaceUrl = "https://expired.slack.com/";
    CHECK(accounts.handleUrl("https://expired.slack.com/ssb/redirect"));
    REQUIRE(win.topPopup());
    static_cast<ui::Dialog *>(win.topPopup())->reject();
    const std::string firstCache  = cache::WorkspaceCache::dirFor(app->platform(), first);
    const std::string secondCache = cache::WorkspaceCache::dirFor(app->platform(), second);
    accounts.signOut(second);
    for (int i = 0; i < 20; ++i)
        app->pump(2);
    CHECK_FALSE(file::exists(secondCache));
    accounts.signOut(first);
    for (int i = 0; i < 20; ++i)
        app->pump(2);
    CHECK_FALSE(file::exists(firstCache));
}

TEST("expired workspace: a load cut short by the sign-out doesn't leave the chat loading") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"__delay":0.3,"ok":false,"error":"invalid_auth"},
            "conversations.history":{"__delay":3,"ok":true,"messages":[]},
            "conversations.replies":{"__delay":3,"ok":true,"messages":[]}
        })")
            .ok()
    );

    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    slack::Credentials  c;
    c.teamId       = "TEXPIRED3" + std::to_string(base::monotonicMs());
    c.token        = "xoxc-fixture";
    c.cookie       = "xoxd-fixture";
    const auto rec = slack::toRecord(c);
    const auto key = rec.key();
    accounts.store().save(rec);
    {
        model::Store          saved;
        cache::WorkspaceCache disk(
            app->platform(), saved, cache::WorkspaceCache::dirFor(app->platform(), key)
        );
        json::Document metadata;
        disk.load(&metadata);
        model::Conversation channel;
        channel.id   = "CNEW"; // known, never opened: nothing of it is cached
        channel.name = "new";
        disk.setLastConversation(saved.addConversation(std::move(channel)));
        disk.close(true);
    }
    accounts.store().setActive(key);
    accounts.start();
    auto &list         = *static_cast<screens::MessageList *>(sh.messagesView());
    using State        = screens::MessageList::State;
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 2500;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    if constexpr (ui::kMobile) {
        const model::ConvRef cachedConv = ctx.store().findConversation("CNEW");
        REQUIRE(cachedConv != model::kNoConv);
        sh.open(cachedConv);
    }
    REQUIRE(sh.current() != model::kNoConv);
    CHECK(list.state() == State::Loading);
    REQUIRE(waitFor([&] { return sh.workspaceNeedsSignIn(); }));
    if constexpr (ui::kMobile) {
        // A phone starts on the channel list; reopening the cached chat must
        // not stay on the interrupted load's spinner.
        CHECK(sh.current() == model::kNoConv);
        const model::ConvRef cachedConv = ctx.store().findConversation("CNEW");
        REQUIRE(cachedConv != model::kNoConv);
        sh.open(cachedConv);
    }
    CHECK(waitFor([&] { return list.state() == State::Empty; }));
    CHECK(!sh.composer().enabled());
    accounts.signOut(key);
}


TEST("expired workspace: a session loss keeps notification routes; sign-out withdraws them") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"ok":true,"team_id":"TNOTIFY","team":"Notify Co","user_id":"UME","url":"https://notify.slack.com/"},
            "users.conversations":{"ok":true,"channels":[{"id":"C1","name":"general","is_member":true}]}
        })")
            .ok()
    );
    fakeslack::script("users.setPresence", R"([{"ok":false,"error":"invalid_auth"}])");

    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    plat::TestHooks *hooks = app->platform().testHooks();
    REQUIRE(hooks);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    const std::string   dir = base::test::makeTempDir("msga_notify_expired_");
    REQUIRE(!dir.empty());
    const std::string notifyPath = file::join(dir, "notifications.json");
    ui::Window        win(plat::WindowDesc{});
    shell::Shell      sh(ctx, win, settings, {}, notifyPath);
    net::Client       client(app->platform());
    shell::Accounts   accounts(ctx, sh, win, settings, {}, none, client, {});
    slack::Credentials c;
    c.teamId = "TNOTIFY" + std::to_string(base::monotonicMs());
    c.token  = "xoxc-fixture";
    c.cookie = "xoxd-fixture";
    const auto rec = slack::toRecord(c);
    const auto key = rec.key();
    accounts.store().save(rec);
    accounts.store().setActive(key);
    accounts.start();
    const auto waitFor = [&](auto condition, int ms = 5000) {
        const double end = app->nowMs() + ms;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    REQUIRE(waitFor([&] {
        return sh.signedIn() && !sh.waiting() && ctx.store().findConversation("C1") != model::kNoConv;
    }));
    model::User other;
    other.id          = "UOTHER";
    other.name        = "other";
    other.displayName = "Other";
    const model::UserRef otherRef = ctx.store().addUser(std::move(other));
    model::Conversation  dm;
    dm.id     = "DNOTIFY";
    dm.kind   = model::ConvKind::Dm;
    dm.dmUser = otherRef;
    dm.name   = "other";
    const model::ConvRef dmRef = ctx.store().addConversation(std::move(dm));
    const uint64_t       before = hooks->maxNotificationId();
    model::Message       msg;
    msg.ts   = base::nowMicros() + 1000;
    msg.user = otherRef;
    msg.text = "hello there";
    ctx.store().addMessage(dmRef, std::move(msg));
    REQUIRE(waitFor([&] { return hooks->maxNotificationId() > before; }));
    const uint64_t id = hooks->maxNotificationId();
    plat::TestHooks::NotificationProbe probe;
    REQUIRE(hooks->notificationProbe(id, &probe));
    const std::string idText = "\"id\":" + std::to_string(id);
    REQUIRE(waitFor([&] {
        std::string text;
        return file::readAll(notifyPath, &text) && text.find(idText) != std::string::npos;
    }));
    ctx.backend().setPresence(false, nullptr);
    REQUIRE(waitFor([&] { return sh.workspaceNeedsSignIn(); }));
    const auto live = sh.liveWorkspaces();
    CHECK(std::any_of(live.begin(), live.end(), [&](const auto &w) { return w.key == key; }));
    for (int i = 0; i < 50; ++i)
        app->pump(10);
    CHECK(hooks->notificationProbe(id, &probe));
    {
        std::string text;
        CHECK(file::readAll(notifyPath, &text) && text.find(idText) != std::string::npos);
    }
    accounts.signOut(key);
    REQUIRE(waitFor([&] { return !hooks->notificationProbe(id, &probe); }));
    REQUIRE(waitFor([&] {
        std::string text;
        return !file::readAll(notifyPath, &text) || text.find(idText) == std::string::npos;
    }));
}

TEST("expired workspace: a session loss settles an in-flight send") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"ok":true,"team_id":"TINFLIGHT","team":"In Flight Co","user_id":"UME","url":"https://inflight.slack.com/"},
            "users.conversations":{"ok":true,"channels":[{"id":"C1","name":"general","is_member":true}]}
        })")
            .ok()
    );
    fakeslack::script(
        "chat.postMessage",
        R"([{"__delay":0.6,"ok":true,"ts":"1780000000.000001","message":{"text":"late","user":"UME"}}])"
    );
    fakeslack::script("users.setPresence", R"([{"ok":false,"error":"invalid_auth"}])");

    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    slack::Credentials  c;
    c.teamId = "TINFLIGHT" + std::to_string(base::monotonicMs());
    c.token  = "xoxc-fixture";
    c.cookie = "xoxd-fixture";
    const auto rec = slack::toRecord(c);
    const auto key = rec.key();
    accounts.store().save(rec);
    accounts.store().setActive(key);
    accounts.start();
    const auto waitFor = [&](auto condition, int ms = 5000) {
        const double end = app->nowMs() + ms;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    REQUIRE(waitFor([&] {
        return sh.signedIn() && !sh.waiting() && ctx.store().findConversation("C1") != model::kNoConv;
    }));
    const model::ConvRef conv = ctx.store().findConversation("C1");
    REQUIRE(conv != model::kNoConv);
    int         calls = 0;
    bool        ok    = true;
    std::string sendErr;
    ctx.backend().send(conv, "in flight", 0, [&](bool o, const std::string &why) {
        ++calls;
        ok      = o;
        sendErr = why;
    });
    const model::Message *pending = &ctx.store().conversation(conv).messages.back();
    REQUIRE(pending && pending->pending);
    const model::Ts local = pending->ts;
    REQUIRE(waitFor([&] { return fakeslack::Log().count("chat.postMessage") == 1; }));
    ctx.backend().setPresence(false, nullptr);
    REQUIRE(waitFor([&] { return sh.workspaceNeedsSignIn(); }));
    REQUIRE(waitFor([&] { return calls > 0; }));
    for (int i = 0; i < 70; ++i)
        app->pump(10);
    CHECK(calls == 1);
    CHECK_FALSE(ok);
    CHECK_STR(sendErr, "cancelled");
    const model::Message *m = ctx.store().findMessage(conv, local);
    REQUIRE(m != nullptr);
    CHECK(!m->pending);
    CHECK(m->delivery == model::DeliveryState::Uncertain);
    CHECK(!m->sendError.empty());
}

TEST("expired workspace: a read-only cached workspace is not a Forward target") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":[
                {"ok":true,"team_id":"TLIVEFWD","team":"Live Forward Co","user_id":"UME","url":"https://live.slack.com/"},
                {"ok":false,"error":"invalid_auth"}
            ],
            "users.conversations":{"ok":true,"channels":[{"id":"C1","name":"general","is_member":true}]}
        })")
            .ok()
    );

    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    const auto          saveWorkspace = [&](const char *team, const char *name) {
        slack::Credentials c;
        c.teamId    = std::string(team) + std::to_string(base::monotonicMs());
        c.teamName  = name;
        c.token     = "xoxc-fixture";
        c.cookie    = "xoxd-fixture";
        auto rec    = slack::toRecord(c);
        const auto key = rec.key();
        accounts.store().save(std::move(rec));
        return key;
    };
    const std::string liveKey = saveWorkspace("TLIVEFWD", "Live Forward Co");
    const std::string oldKey  = saveWorkspace("TOLDFWD", "Old Forward Co");
    accounts.store().setActive(liveKey);
    accounts.start();
    const auto waitFor = [&](auto condition, int ms = 5000) {
        const double end = app->nowMs() + ms;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    REQUIRE(waitFor([&] {
        return sh.signedIn() && !sh.waiting() && ctx.store().findConversation("C1") != model::kNoConv;
    }));
    const auto oldAttached = [&] {
        const auto ws = sh.liveWorkspaces();
        for (const auto &w : ws)
            if (w.key == oldKey && w.backend && !w.backend->capabilities().send)
                return true;
        return false;
    };
    REQUIRE(waitFor(oldAttached, 5000));
    const model::ConvRef conv = ctx.store().findConversation("C1");
    REQUIRE(conv != model::kNoConv);
    model::Message msg;
    msg.ts   = base::nowMicros() + 2000;
    msg.user = ctx.store().me;
    msg.text = "forward me";
    ctx.store().addMessage(conv, std::move(msg));
    const model::Ts ts = ctx.store().conversation(conv).messages.back().ts;
    ctx.forwardMessage(conv, ts, {});
    app->pump(5);
    ui::Popup *dlg = win.topPopup();
    REQUIRE(dlg != nullptr);
    prim::Fn<ui::View *(ui::View *, std::string_view)> named =
        [&](ui::View *v, std::string_view name) -> ui::View * {
        if (v->accessibleName() == name)
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = named(v->child(i), name))
                return f;
        return nullptr;
    };
    CHECK(named(dlg, "Live Forward Co") == nullptr); // only one sendable target: no picker
    CHECK(named(dlg, "Old Forward Co") == nullptr);
}

TEST("expired workspace: destroying Accounts does not stop later background delivery") {
    REQUIRE(!fakeslack::server().empty());
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    {
        model::Store        blank;
        model::NullBackend  none(blank);
        screens::ImageCache images(app->platform());
        screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
        shell::Settings     settings;
        ui::Window          win(plat::WindowDesc{});
        shell::Shell        sh(ctx, win, settings, {});
        net::Client         client(app->platform());
        shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    }
    bool called = false;
    model::runInBackground(app->platform(), [] {}, [&] { called = true; });
    const double end = app->nowMs() + 3000;
    while (!called && app->nowMs() < end)
        app->pump(2);
    CHECK(called);
}

TEST("expired workspace: a pending notification switched during activation leaves the workspace consistent") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "users.list":{"ok":true,"members":[{"id":"UME","name":"me"}],"response_metadata":{"next_cursor":""}},
            "users.getPresence":{"ok":true,"presence":"active"},
            "stars.list":{"ok":true,"items":[]},
            "emoji.list":{"ok":true,"emoji":{}},
            "usergroups.list":{"ok":true,"usergroups":[]},
            "conversations.history":{"ok":true,"has_more":false,"messages":[]}
        })")
            .ok()
    );
    fakeslack::script(
        "auth.test",
        R"([
            {"ok":true,"team_id":"TPENDA","team":"Pending A","user_id":"UME","url":"https://pending-a.slack.com/"},
            {"__delay":0.9,"ok":true,"team_id":"TPENDB","team":"Pending B","user_id":"UME","url":"https://pending-b.slack.com/"}
        ])"
    );
    fakeslack::script(
        "users.conversations",
        R"([
            {"ok":true,"channels":[
                {"id":"CA0","name":"ca0","is_channel":true,"is_member":true},
                {"id":"CA1","name":"ca1","is_channel":true,"is_member":true}],
             "response_metadata":{"next_cursor":""}},
            {"ok":true,"channels":[
                {"id":"CB0","name":"cb0","is_channel":true,"is_member":true},
                {"id":"CB1","name":"cb1","is_channel":true,"is_member":true},
                {"id":"CB2","name":"cb2","is_channel":true,"is_member":true}],
             "response_metadata":{"next_cursor":""}}
        ])"
    );
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    const std::string   dir = base::test::makeTempDir("msga_pending_activate_");
    REQUIRE(!dir.empty());
    const std::string path = file::join(dir, "notifications.json");
    const auto        saveRecord = [&](const char *team, const char *name) {
        slack::Credentials c;
        c.teamId    = std::string(team) + std::to_string(base::monotonicMs());
        c.teamName  = name;
        c.token     = "xoxc-fixture";
        c.cookie    = "xoxd-fixture";
        return slack::toRecord(c);
    };
    const auth::WorkspaceRecord recA = saveRecord("TPENDA", "Pending A");
    const auth::WorkspaceRecord recB = saveRecord("TPENDB", "Pending B");
    const std::string           keyA = recA.key(), keyB = recB.key();
    const auto                  seedCache = [&](
        const std::string &key, const std::vector<std::string> &ids, const std::string &last
    ) {
        model::Store          saved;
        cache::WorkspaceCache disk(
            app->platform(), saved, cache::WorkspaceCache::dirFor(app->platform(), key)
        );
        json::Document metadata;
        disk.load(&metadata);
        for (const std::string &id : ids) {
            model::Conversation c;
            c.id            = id;
            c.name          = id;
            c.member        = true;
            c.hasMoreBefore = false;
            saved.addConversation(std::move(c));
        }
        disk.setLastConversation(saved.findConversation(last));
        disk.close(true);
    };
    // B's cache lacks CB0 (the target arrives with its roster) and remembers
    // CB1 as its last chat; A remembers CA1 (index 1).
    seedCache(keyA, {"CA0", "CA1"}, "CA1");
    seedCache(keyB, {"CB1", "CB2"}, "CB1");
    const int64_t now = base::nowSecs();
    const std::string route =
        std::string(R"({"nextId":50,"entries":[{"id":49,"key":")") + keyB +
        R"(","convId":"CB0","postedAt":)" + std::to_string(now) + R"(}]})";
    REQUIRE(file::writeAtomic(path, route, 0600));
    ui::Window     win(plat::WindowDesc{});
    shell::Shell   sh(ctx, win, settings, {}, path);
    net::Client    client(app->platform());
    shell::Accounts accounts(ctx, sh, win, settings, {}, none, client, {});
    sh.onSwitchWorkspace = [&accounts](const std::string &key) { accounts.switchTo(key); };
    accounts.store().save(recA);
    accounts.store().save(recB);
    accounts.store().setActive(keyA);
    accounts.start();
    const auto waitFor = [&](auto condition, int ms = 5000) {
        const double end = app->nowMs() + ms;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    // A's initial roster is consumed before the click; then the click targets
    // B while its roster/target conversation is still missing (pending).
    REQUIRE(waitFor([&] { return fakeslack::Log().count("users.conversations") >= 1; }, 2000));
    app->pump(5);
    plat::Event click;
    click.type = plat::EventType::NotificationActivated;
    click.id   = 49;
    sh.handleAppEvent(click);
    if constexpr (ui::kMobile) {
        REQUIRE(waitFor([&] {
            return accounts.store().active() == keyB &&
                   ctx.store().findConversation("CB1") != model::kNoConv;
        }, 1000));
    } else {
        REQUIRE(waitFor([&] {
            const model::ConvRef cur = sh.current();
            return cur != model::kNoConv && ctx.store().conversation(cur).id == "CB1";
        }, 1000));
    }
    // The user switches back to A while the click for B is still pending:
    // A's activation must not open A's cached last-conversation index in B.
    accounts.switchTo(keyA);
    for (int i = 0; i < 100; ++i)
        app->pump(2);
    const auto live = sh.liveWorkspaces();
    const auto findLive = [&](const std::string &key) -> const shell::Shell::LiveWorkspace * {
        for (const auto &w : live)
            if (w.key == key)
                return &w;
        return nullptr;
    };
    const auto *b = findLive(keyB);
    REQUIRE(b != nullptr);
    CHECK(b->store == &ctx.store());
    // Still B's own last chat (CB1), not CB2 opened from A's ConvRef; the
    // click route is still pending because CB0 has not arrived yet. A phone
    // stays on its channel list until that target arrives.
    if constexpr (ui::kMobile)
        CHECK(sh.current() == model::kNoConv);
    else
        CHECK_STR(ctx.store().conversation(sh.current()).id, "CB1");
    sh.saveState(true);
    std::string savedText;
    REQUIRE(file::readAll(path, &savedText));
    CHECK(savedText.find(R"("id":49)") != std::string::npos);
    // B connects and its roster brings CB0: the pending click now lands on it
    // and its route is consumed once.
    REQUIRE(waitFor([&] {
        const model::ConvRef cur = sh.current();
        return cur != model::kNoConv && ctx.store().conversation(cur).id == "CB0" &&
               ctx.store().me != model::kNoUser;
    }, 5000));
    CHECK_STR(ctx.store().conversation(sh.current()).id, "CB0");
    sh.saveState(true);
    REQUIRE(file::readAll(path, &savedText));
    CHECK(savedText.find(R"("id":49)") == std::string::npos);
}

TEST("expired workspace: signing out an unattached workspace withdraws its notification route") {
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    plat::TestHooks *hooks = app->platform().testHooks();
    REQUIRE(hooks);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    const std::string   dir = base::test::makeTempDir("msga_notify_unattached_accounts_");
    REQUIRE(!dir.empty());
    const std::string path = file::join(dir, "notifications.json");
    slack::Credentials c;
    c.teamId = "TUNATTACHED" + std::to_string(base::monotonicMs());
    c.token  = "xoxc-fixture";
    c.cookie = "xoxd-fixture";
    const auto rec = slack::toRecord(c);
    const auto key = rec.key();
    const int64_t now = base::nowSecs();
    const std::string text =
        std::string(R"({"nextId":12,"entries":[{"id":11,"key":")") + key +
        R"(","convId":"CGONE","postedAt":)" + std::to_string(now) + R"(}]})";
    REQUIRE(file::writeAtomic(path, text, 0600));
    ui::Window     win(plat::WindowDesc{});
    shell::Shell   sh(ctx, win, settings, {}, path);
    net::Client    client(app->platform());
    shell::Accounts accounts(ctx, sh, win, settings, {}, none, client, {});
    accounts.store().save(rec);
    plat::Notification n;
    n.title = "Unattached";
    n.body  = "notice";
    REQUIRE(app->platform().notify(11, n));
    plat::TestHooks::NotificationProbe probe;
    REQUIRE(hooks->notificationProbe(11, &probe));
    accounts.signOut(key);
    CHECK(!hooks->notificationProbe(11, &probe));
    sh.saveState(true);
    std::string saved;
    REQUIRE(file::readAll(path, &saved));
    CHECK(saved.find(R"("id":11)") == std::string::npos);
    CHECK(saved.find(key) == std::string::npos);
}

TEST("expired workspace: forwarding with only read-only workspaces says so") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"ok":false,"error":"invalid_auth"},
            "users.conversations":{"ok":false,"error":"invalid_auth"}
        })")
            .ok()
    );
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    slack::Credentials c;
    c.teamId = "TFWDONLY" + std::to_string(base::monotonicMs());
    c.token  = "xoxc-fixture";
    c.cookie = "xoxd-fixture";
    const auto rec = slack::toRecord(c);
    const auto key = rec.key();
    accounts.store().save(rec);
    {
        model::Store          saved;
        cache::WorkspaceCache disk(
            app->platform(), saved, cache::WorkspaceCache::dirFor(app->platform(), key)
        );
        json::Document metadata;
        disk.load(&metadata);
        model::Conversation channel;
        channel.id            = "C1";
        channel.name          = "general";
        channel.hasMoreBefore = false;
        const auto conv       = saved.addConversation(std::move(channel));
        disk.track(conv);
        model::Message msg;
        msg.ts   = 1780000000000099;
        msg.text = "cached";
        saved.addMessage(conv, std::move(msg));
        disk.setLastConversation(conv);
        disk.close(true);
    }
    accounts.store().setActive(key);
    accounts.start();
    const auto waitFor = [&](auto condition, int ms = 5000) {
        const double end = app->nowMs() + ms;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    REQUIRE(waitFor([&] {
        return sh.signedIn() && !sh.waiting() && ctx.store().findConversation("C1") != model::kNoConv;
    }));
    REQUIRE(waitFor([&] { return sh.workspaceNeedsSignIn(); }));
    const model::ConvRef conv = ctx.store().findConversation("C1");
    REQUIRE(conv != model::kNoConv);
    const auto live = sh.liveWorkspaces();
    REQUIRE(!live.empty());
    for (const auto &w : live)
        CHECK(w.backend && !w.backend->capabilities().send);
    sh.open(conv); // load the cached messages (a phone does not restore the last chat)
    const model::Ts ts = ctx.store().conversation(conv).messages.back().ts;
    ctx.forwardMessage(conv, ts, {});
    app->pump(5);
    CHECK(win.topPopup() == nullptr);
    CHECK(sh.errorBanner()->visible());
    CHECK_STR(sh.errorBanner()->text(), "You can't forward messages in a read-only workspace.");
}

TEST("expired workspace: a hidden session-expired notification routes to the workspace and reconnect state") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "users.list":{"ok":true,"members":[{"id":"UME","name":"me"}],
                          "response_metadata":{"next_cursor":""}},
            "users.getPresence":{"ok":true,"presence":"active"},
            "stars.list":{"ok":true,"items":[]},
            "emoji.list":{"ok":true,"emoji":{}},
            "usergroups.list":{"ok":true,"usergroups":[]},
            "conversations.history":{"ok":true,"has_more":false,"messages":[]}
        })")
            .ok()
    );
    fakeslack::script(
        "auth.test",
        R"([
            {"ok":true,"team_id":"TSEB","team":"Active B","user_id":"UME","url":"https://active-b.slack.com/"},
            {"ok":true,"team_id":"TSEA","team":"Expired A","user_id":"UME","url":"https://expired-a.slack.com/"}
        ])"
    );
    fakeslack::script(
        "users.conversations",
        R"([
            {"ok":true,"channels":[{"id":"CB1","name":"bchan","is_channel":true,"is_member":true}],
             "response_metadata":{"next_cursor":""}},
            {"ok":true,"channels":[{"id":"CA1","name":"achan","is_channel":true,"is_member":true}],
             "response_metadata":{"next_cursor":""}}
        ])"
    );
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    plat::TestHooks *hooks = app->platform().testHooks();
    REQUIRE(hooks);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    const std::string   dir = base::test::makeTempDir("msga_session_expired_route_");
    REQUIRE(!dir.empty());
    const std::string notifyPath = file::join(dir, "notifications.json");
    ui::Window        win(plat::WindowDesc{});
    shell::Shell      sh(ctx, win, settings, {}, notifyPath);
    net::Client       client(app->platform());
    shell::Accounts   accounts(ctx, sh, win, settings, {}, none, client, {});
    sh.onSwitchWorkspace = [&accounts](const std::string &key) { accounts.switchTo(key); };
    const auto        saveWorkspace = [&](const char *team, const char *name) {
        slack::Credentials c;
        c.teamId    = std::string(team) + std::to_string(base::monotonicMs());
        c.teamName  = name;
        c.token     = "xoxc-fixture";
        c.cookie    = "xoxd-fixture";
        const auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const std::string keyB = saveWorkspace("TSEB", "Active B");
    const std::string keyA = saveWorkspace("TSEA", "Expired A");
    accounts.store().setActive(keyB);
    accounts.start();
    const auto waitFor = [&](auto condition, int ms = 5000) {
        const double end = app->nowMs() + ms;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    const auto storeOf = [&](const std::string &key) -> model::Store * {
        for (const auto &w : sh.liveWorkspaces())
            if (w.key == key)
                return w.store;
        return nullptr;
    };
    const auto backendOf = [&](const std::string &key) -> model::Backend * {
        for (const auto &w : sh.liveWorkspaces())
            if (w.key == key)
                return w.backend;
        return nullptr;
    };
    REQUIRE(waitFor(
        [&] {
            model::Store *b = storeOf(keyB), *a = storeOf(keyA);
            return b && a && b->findConversation("CB1") != model::kNoConv &&
                   a->findConversation("CA1") != model::kNoConv && &ctx.store() == b;
        },
        7000
    ));
    model::Store   *storeA = storeOf(keyA);
    model::Backend *beA    = backendOf(keyA);
    REQUIRE(storeA != nullptr && beA != nullptr);
    REQUIRE(sh.hideToTray());
    REQUIRE(!sh.windowVisible());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({"users.setPresence":{"ok":false,"error":"invalid_auth"}})")
            .ok()
    );
    const uint64_t before = hooks->maxNotificationId();
    beA->setPresence(false, nullptr);
    REQUIRE(waitFor([&] { return hooks->maxNotificationId() > before; }, 5000));
    const uint64_t                     id = hooks->maxNotificationId();
    plat::TestHooks::NotificationProbe probe;
    REQUIRE(hooks->notificationProbe(id, &probe));
    CHECK_STR(probe.title, "Session expired");
    CHECK(probe.body.find("Expired A") != std::string::npos);
    sh.saveState(true);
    std::string savedRoute;
    REQUIRE(file::readAll(notifyPath, &savedRoute));
    CHECK(savedRoute.find("\"sessionExpired\":true") != std::string::npos);
    plat::Event closed;
    closed.type = plat::EventType::NotificationClosed;
    closed.id   = id;
    sh.handleAppEvent(closed);
    plat::Event click;
    click.type = plat::EventType::NotificationActivated;
    click.id   = id;
    sh.handleAppEvent(click);
    REQUIRE(waitFor(
        [&] { return sh.workspaceNeedsSignIn() && &ctx.store() == storeA; }, 5000
    ));
    CHECK(sh.windowVisible());
    sh.saveState(true);
    std::string saved;
    REQUIRE(file::readAll(notifyPath, &saved));
    CHECK(saved.find("\"id\":" + std::to_string(id)) == std::string::npos);
}
