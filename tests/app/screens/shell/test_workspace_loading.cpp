// Workspace startup through Accounts, the headless shell and a local Slack server.
#include "app/cache/workspace_cache.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#include "app/screens/messages/thread_panel.h"
#ifdef MSGA_MULTIBACKEND
#include "app/mattermost/api.h"
#include "app/mattermost/backend.h"
#endif
#include "base/time.h"
#include "screens/shell/accounts.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#include <algorithm>

TEST("workspace loading: offline state, per-workspace retries and recovery") {
    if (fakeslack::server().empty())
        return;
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":[{"__partial":true},{"__delay":0.6,"ok":true,"user_id":"UME"}],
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
    const auto          saveWorkspace = [&](const char *prefix) {
        slack::Credentials c;
        c.teamId = prefix + std::to_string(base::monotonicMs());
        c.token  = "xoxc-fixture";
        c.cookie = "xoxd-fixture";
        auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const auto first = saveWorkspace("TLOAD1"), second = saveWorkspace("TLOAD2");
    accounts.store().setActive(first);
    accounts.start();
    auto &list         = *static_cast<screens::MessageList *>(sh.messagesView());
    using State        = screens::MessageList::State;
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 5000;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };

    accounts.networkChanged(false);
    CHECK(list.state() == State::Reconnecting);
    accounts.networkChanged(true);
    CHECK(list.state() == State::Loading);
    REQUIRE(waitFor([&] { return list.state() == State::Reconnecting; }));
    accounts.switchTo(second);
    CHECK(list.state() == State::Loading);
    accounts.switchTo(first);
    CHECK(list.state() == State::Reconnecting);
    REQUIRE(waitFor([&] { return !sh.waiting(); }));
    CHECK(ctx.store().findConversation("C1") != model::kNoConv);
    accounts.networkChanged(false);
    CHECK(list.state() != State::Reconnecting);

    accounts.signOut(second);
    accounts.signOut(first);
}

namespace {

struct LinkStartup {
    std::string                error, browser;
    std::unique_ptr<ui::App>   app = ui::App::create(&error);
    model::Store               blank;
    model::NullBackend         none{blank};
    screens::ImageCache        images{app->platform()};
    screens::Context           ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings            settings;
    ui::Window                 win{plat::WindowDesc{.size = {1100, 700}}};
    shell::Shell               sh{ctx, win, settings, {}};
    net::Client                client{app->platform()};
    shell::Accounts            accounts{ctx, sh, win, settings, {}, none, client, {}};

    LinkStartup() {
        sh.onSwitchWorkspace = [this](const std::string &key) { accounts.switchTo(key); };
        ctx.openUrl = [this](const std::string &url) { browser = url; };
        fakeslack::ctl("POST", "/_ctl/reset");
        fakeslack::set(R"({
            "auth.test":{"ok":true,"user_id":"UME"},
            "users.conversations":{"ok":true,"channels":[
                {"id":"C0THREAD","name":"general","is_member":true}]}
        })");
    }

    std::string save(const std::string &host) {
        slack::Credentials c;
        c.teamId       = "T" + std::to_string(accounts.store().all().size()) +
                         std::to_string(base::monotonicMs());
        c.workspaceUrl = "https://" + host + ".slack.com/";
        c.token        = "xoxp-fixture";
        auto rec       = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    }

    bool until(prim::FnRef<bool()> ready) {
        const double end = app->nowMs() + 6000;
        while (browser.empty() && !ready() && app->nowMs() < end)
            app->pump(2);
        return browser.empty() && ready();
    }
};

bool showsTarget(screens::MessageList &list) {
    constexpr model::Ts target = 1797900000654321;
    if (!list.visible() || !list.flashing(target))
        return false;
    for (int i = std::max(0, list.list().firstVisible()); i <= list.list().lastVisible(); ++i) {
        const auto &item = list.items()[size_t(i)];
        if (item.kind == screens::MessageList::ItemKind::Message && item.ts == target)
            return true;
    }
    return false;
}

} // namespace

TEST("permalinks: cold launch finds an uncached reply in the first or a staggered workspace") {
    if (fakeslack::server().empty())
        return;
    for (bool background : {false, true}) {
        LinkStartup e;
        fakeslack::set(R"({
            "conversations.history":{"ok":true,"messages":[
                {"ts":"1798000000.000001","user":"UME","text":"Recent channel row"}]},
            "conversations.replies?cursor=next":{"ok":true,"messages":[
                {"ts":"1797900000.654321","thread_ts":"1797400000.123456","user":"UME","text":"Target"},
                {"ts":"1797900000.654322","thread_ts":"1797400000.123456","user":"UME","text":"Next"}]}
        })");
        std::string page = R"({"conversations.replies":{"ok":true,"has_more":true,
            "response_metadata":{"next_cursor":"next"},"messages":[
            {"ts":"1797400000.123456","user":"UME","text":"Old parent","reply_count":51})";
        for (int i = 1; i < 50; ++i)
            page += R"(,{"ts":")" + std::to_string(1797400000 + i) +
                    R"(.000000","thread_ts":"1797400000.123456","user":"UME","text":"Earlier"})";
        fakeslack::set(page + "]}}");

        const auto first  = background ? e.save("first") : std::string();
        const auto target = e.save("fixture-2");
        e.accounts.store().setActive(background ? first : target);
        e.accounts.start();
        // As in main: after start(), before the first frame or connection.
        REQUIRE(e.sh.openLink("https://fixture-2.slack.com/archives/C0THREAD/"
                              "p1797900000654321?thread_ts=1797400000.123456"));
        auto &list = static_cast<screens::ThreadPanel *>(e.sh.threadPanel())->list();
        REQUIRE(e.until([&] { return e.sh.threadOpen() && showsTarget(list); }));
        CHECK_STR(e.accounts.store().active(), target);
        CHECK(e.sh.current() == e.ctx.store().findConversation("C0THREAD"));
        CHECK(list.threadRoot() == 1797400000123456);
        CHECK(e.ctx.store().indexOf(e.sh.current(), list.threadRoot()) == SIZE_MAX);
        const fakeslack::Log log;
        // The foreground poll may additionally probe the root with limit=1.
        CHECK(log.count("conversations.replies", "cursor", "next") == 1);
        CHECK_STR(log.get("conversations.replies")["form"]["ts"].str(), "1797400000.123456");
        e.accounts.signOut(target);
        if (background)
            e.accounts.signOut(first);
    }
}

TEST("permalinks: an expired initial workspace cannot drop a link to a different workspace") {
    if (fakeslack::server().empty())
        return;
    LinkStartup e;
    fakeslack::set(R"({
        "auth.test":[{"ok":false,"error":"invalid_auth"},{"ok":true,"user_id":"UME"}],
        "conversations.history":{"ok":true,"messages":[
            {"ts":"1797900000.654321","user":"UME","text":"Target"}]}
    })");
    const auto first  = e.save("first");
    const auto target = e.save("fixture-2");
    e.accounts.store().setActive(first);
    e.accounts.start();
    REQUIRE(e.sh.openLink("https://fixture-2.slack.com/archives/C0THREAD/p1797900000654321"));
    auto &list = *static_cast<screens::MessageList *>(e.sh.messagesView());
    REQUIRE(e.until([&] { return showsTarget(list); }));
    CHECK_STR(e.accounts.store().active(), target);
    e.accounts.signOut(target);
    e.accounts.signOut(first);
}

TEST("permalinks: a cached channel target survives a disjoint first page on restart") {
    if (fakeslack::server().empty())
        return;
    LinkStartup     e;
    fakeslack::Hold head("head");
    const auto      target = e.save("fixture-2");
    {
        model::Store          saved;
        cache::WorkspaceCache disk(
            e.app->platform(), saved, cache::WorkspaceCache::dirFor(e.app->platform(), target)
        );
        json::Document meta;
        disk.load(&meta);
        model::Conversation channel;
        channel.id            = "C0THREAD";
        channel.name          = "general";
        channel.hasMoreBefore = false;
        const auto conv       = saved.addConversation(std::move(channel));
        disk.track(conv);
        model::Message row;
        row.ts   = 1797900000654321;
        row.text = "Target";
        saved.addMessage(conv, std::move(row));
        disk.setLastConversation(conv);
        disk.close(true);
    }
    std::string page = R"({"conversations.history":{"ok":true,"__hold":"head",
        "has_more":true,"messages":[)";
    for (int i = 49; i >= 0; --i) {
        page += R"({"ts":")" + std::to_string(1798000000 + i) +
                R"(.000000","user":"UME","text":"Newer channel post"})";
        if (i)
            page += ',';
    }
    fakeslack::set(page + R"(]},"conversations.history?latest=1798000000.000000":{
        "ok":true,"has_more":false,"messages":[
            {"ts":"1797900000.654321","user":"UME","text":"Target"}]}})");
    e.accounts.store().setActive(target);
    e.accounts.start();
    REQUIRE(e.sh.openLink("https://fixture-2.slack.com/archives/C0THREAD/p1797900000654321"));
    auto &list = *static_cast<screens::MessageList *>(e.sh.messagesView());
    // The cached row can render before the HTTP worker reaches the gate.
    REQUIRE(e.until([&] {
        return showsTarget(list) && fakeslack::Log().count("conversations.history") > 0;
    }));
    head.releaseNow();
    REQUIRE(e.until([&] {
        return e.ctx.store().conversation(e.sh.current()).messages.size() == 51 && showsTarget(list);
    }));
    CHECK_FALSE(e.sh.threadOpen());
    CHECK(fakeslack::Log().count("conversations.history", "latest", "1798000000.000000") == 1);
    e.accounts.signOut(target);
}

#ifdef MSGA_MULTIBACKEND
TEST("permalinks: losing the active Mattermost session preserves a pending Slack link") {
    if (fakeslack::server().empty())
        return;
    LinkStartup e;
    fakeslack::set(R"({"conversations.history":{"ok":true,"messages":[
        {"ts":"1797900000.654321","user":"UME","text":"Target"}]}})");
    mattermost::Credentials c;
    c.server = fakeslack::server();
    c.token  = "fixture-token";
    c.userId = "U1";
    c.teamId = "TMMSTART";
    const auto first = mattermost::toRecord(c);
    e.accounts.store().save(first);
    const auto target = e.save("fixture-2");
    e.accounts.store().setActive(first.key());
    e.accounts.start();
    REQUIRE(e.ctx.store().workspaceId == c.teamId);
    REQUIRE(e.sh.openLink("https://fixture-2.slack.com/archives/C0THREAD/p1797900000654321"));
    REQUIRE(!e.sh.pendingSlackLink().empty());
    auto lost = static_cast<mattermost::Backend &>(e.ctx.backend()).onAuthLost;
    lost("invalid_auth");
    auto &list = *static_cast<screens::MessageList *>(e.sh.messagesView());
    REQUIRE(e.until([&] { return showsTarget(list); }));
    CHECK_STR(e.accounts.store().active(), target);
    e.accounts.signOut(target);
    e.accounts.signOut(first.key());
}

TEST("workspace loading: a Mattermost account's last team signed out takes its DM sort along") {
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store            blank;
    model::NullBackend      none(blank);
    screens::ImageCache     images(app->platform());
    screens::Context        ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings         settings;
    ui::Window              win(plat::WindowDesc{});
    shell::Shell            sh(ctx, win, settings, {});
    net::Client             client(app->platform());
    shell::Accounts         accounts(ctx, sh, win, settings, {}, none, client, {});
    mattermost::Credentials c;
    c.server            = "https://chat.example.com";
    c.token             = "tok";
    c.userId            = "U1";
    const auto saveTeam = [&](const char *team) {
        c.teamId = team;
        auto rec = mattermost::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const auto        first = saveTeam("TMMSORT1"), second = saveTeam("TMMSORT2");
    const std::string scope = mattermost::directScope(c);
    settings.sidebarSorts.push_back({scope, "#direct", "alpha"});
    const auto kept = [&] {
        return std::any_of(
            settings.sidebarSorts.begin(), settings.sidebarSorts.end(), [&](auto &p) {
                return p.workspace == scope;
            }
        );
    };
    accounts.signOut(first);
    CHECK(kept()); // the other team still shares it
    accounts.signOut(second);
    CHECK_FALSE(kept());
}
#endif
