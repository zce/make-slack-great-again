#include "app/screens/messages/image_cache.h"
#include "app/slack/slack_backend.h"
#include "base/process.h"
#include "base/str.h"
#include "plat/testing.h"
#include "screens/shell/accounts.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "screens/shell/slack_deep_link.h"
#include "support/fake_slack_server.h"
#include "support/test.h"
#include "ui/controls.h"

#if !defined(__APPLE__)
namespace {

// The fake Slack's TLS proxy serves the workspace root boot page (table "boot")
// for the session-token flows.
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

ui::View *findView(ui::View *v, const prim::FnRef<bool(ui::View *)> &pred) {
    if (pred(v))
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findView(v->child(i), pred))
            return f;
    return nullptr;
}

bool importSessionViaDialog(
    ui::App &app, ui::Window &win, shell::Accounts &accounts, const std::string &cookie,
    const std::string &workspace
) {
    accounts.importSession();
    app.pump(2);
    auto *dlg = static_cast<ui::Dialog *>(win.topPopup());
    if (!dlg)
        return false;
    auto *toggle = static_cast<ui::Label *>(findView(dlg, [](ui::View *v) {
        return v->role() == ui::Role::Text &&
               v->accessibleName() == "Paste a session cookie instead";
    }));
    if (toggle && toggle->onLink)
        toggle->onLink(1);
    app.pump(2);
    auto *cookieField = static_cast<ui::TextField *>(findView(dlg, [](ui::View *v) {
        return v->role() == ui::Role::TextInput && v->childCount() > 0 &&
               v->accessibleName() == "xoxd-\xE2\x80\xA6";
    }));
    auto *workspaceField = static_cast<ui::TextField *>(findView(dlg, [](ui::View *v) {
        return v->role() == ui::Role::TextInput && v->childCount() > 0 &&
               v->accessibleName() == "myteam.slack.com";
    }));
    auto *add = static_cast<ui::Clickable *>(findView(dlg, [](ui::View *v) {
        return v->role() == ui::Role::Button && v->accessibleName() == "Add workspace";
    }));
    if (!cookieField || !workspaceField || !add || !add->onClick)
        return false;
    cookieField->setText(cookie);
    workspaceField->setText(workspace);
    add->onClick();
    app.pump(2);
    return true;
}

bool waitLocal(ui::App &app, const prim::Fn<bool()> &condition, int ms = 5000) {
    const double end = app.nowMs() + ms;
    while (!condition() && app.nowMs() < end)
        app.pump(2);
    return condition();
}

void pumpLocal(ui::App &app, int ms) {
    const double end = app.nowMs() + ms;
    while (app.nowMs() < end)
        app.pump(2);
}

} // namespace
#endif

TEST("sign-in handoff: accept only a workspace HTTPS desktop redirect") {
    using shell::slackSigninWorkspace;
    CHECK(
        slackSigninWorkspace("https://fixture-2.slack.com/ssb/redirect") == "fixture-2.slack.com"
    );
    CHECK(
        slackSigninWorkspace("HTTPS://FIXTURE-2.SLACK.COM:443/ssb/redirect?q=value#ignored") ==
        "fixture-2.slack.com"
    );
    for (const char *url :
         {"http://team.slack.com/ssb/redirect",
          "https://team.slack.com:8443/ssb/redirect",
          "https://app.slack.com/ssb/redirect",
          "https://signin.slack.com/ssb/redirect",
          "https://slack.com/ssb/redirect",
          "https://team.slack.com.example/ssb/redirect",
          "https://x.team.slack.com/ssb/redirect",
          "https://-team.slack.com/ssb/redirect",
          "https://team.slack.com/ssb/redirect/more",
          "https://team.slack.com/archives/C1",
          "slack://open?team=T1",
          "msga://oauth/callback"})
        CHECK(slackSigninWorkspace(url).empty());
}

TEST("sign-in handoff: cancellation keeps the workspace and approval opens Slack authorization") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":{"ok":true,"team_id":"TEXISTING","user_id":"UME","url":"https://existing.slack.com/"},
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
    settings.slackClientId = "fixture-id";
    ui::Window         win(plat::WindowDesc{});
    shell::Shell       sh(ctx, win, settings, {});
    net::Client        client(app->platform());
    shell::Accounts    accounts(ctx, sh, win, settings, {}, none, client, {});
    slack::Credentials c;
    c.teamId       = "TEXISTING";
    c.token        = "xoxp-fixture";
    const auto rec = slack::toRecord(c);
    accounts.store().save(rec);
    accounts.store().setActive(rec.key());
    accounts.start();
    const double end = app->nowMs() + 5000;
    while ((ctx.store().workspaceUrl.empty() || sh.waiting()) && app->nowMs() < end)
        app->pump(2);
    REQUIRE(ctx.store().workspaceUrl == "https://existing.slack.com/");
    REQUIRE(!sh.waiting());
    REQUIRE(accounts.handleUrl("https://existing.slack.com/ssb/redirect"));
    REQUIRE(!win.topPopup());

    const auto *existing = &ctx.store();
    const char *url      = "https://second.slack.com/ssb/redirect?next=https://example.invalid";
    auto       *previous = win.showPopup(std::make_unique<ui::Dialog>("Fixture"));
    REQUIRE(accounts.handleUrl(url));
    auto *prompt = static_cast<ui::Dialog *>(win.topPopup());
    REQUIRE(prompt && prompt != previous);
    CHECK(accounts.handleUrl(url));
    CHECK(win.topPopup() == prompt);
    prompt->reject();
    REQUIRE(win.topPopup() == previous);
    win.closePopup(previous);
    CHECK(&ctx.store() == existing);
    CHECK(accounts.store().active() == rec.key());
    std::string opened;
    CHECK(!app->platform().testHooks()->lastOpenedUrl(&opened));

    REQUIRE(accounts.handleUrl(url));
    prompt = static_cast<ui::Dialog *>(win.topPopup());
    REQUIRE(prompt);
    prompt->accept();
    REQUIRE(app->platform().testHooks()->lastOpenedUrl(&opened));
    CHECK(opened.starts_with("https://slack.com/oauth/v2/authorize?"));
    CHECK(opened.find("example.invalid") == std::string::npos);
    CHECK(accounts.store().active() == rec.key());
    CHECK(accounts.store().all().size() == 1);

    // The browser tab may have been closed: the link offers another try, and a
    // link to another workspace replaces the prompt.
    CHECK(accounts.handleUrl(url));
    prompt = static_cast<ui::Dialog *>(win.topPopup());
    REQUIRE(prompt);
    CHECK(accounts.handleUrl("https://third.slack.com/ssb/redirect"));
    REQUIRE(win.topPopup());
    CHECK(win.topPopup() != prompt);
    static_cast<ui::Dialog *>(win.topPopup())->reject();
    CHECK(!win.topPopup());
    accounts.signOut(rec.key());
}

TEST("sign-in handoff: a link that launches msga waits for the workspaces to connect") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":{"__delay":0.3,"ok":true,"user_id":"UME","url":"https://existing.slack.com/"},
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
    const auto          saveWorkspace = [&](const char *team, const char *url) {
        slack::Credentials c;
        c.teamId       = team;
        c.token        = "xoxp-fixture";
        c.workspaceUrl = url;
        const auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    // The first one's address is unknown until it connects; the second one's is
    // stored, and it has not even started.
    const auto first  = saveWorkspace("TCOLD1", "");
    const auto second = saveWorkspace("TCOLD2", "https://stored.slack.com/");
    accounts.store().setActive(first);
    accounts.start();
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 5000;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };

    REQUIRE(accounts.handleUrl("https://stored.slack.com/ssb/redirect"));
    CHECK(accounts.store().active() == second);
    CHECK(!win.topPopup());

    REQUIRE(accounts.handleUrl("https://existing.slack.com/ssb/redirect"));
    CHECK(!win.topPopup()); // not offered while the first one is connecting
    REQUIRE(waitFor([&] { return accounts.store().active() == first; }));
    CHECK(!win.topPopup());

    accounts.signOut(second);
    accounts.signOut(first);
}

TEST("sign-in handoff: a new workspace is offered once the others have connected") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":{"__delay":0.3,"ok":true,"user_id":"UME","url":"https://existing.slack.com/"}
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
    c.teamId       = "TCOLD3";
    c.token        = "xoxp-fixture";
    const auto rec = slack::toRecord(c);
    accounts.store().save(rec);
    accounts.store().setActive(rec.key());
    accounts.start();

    REQUIRE(accounts.handleUrl("https://second.slack.com/ssb/redirect"));
    CHECK(!win.topPopup());
    const double end = app->nowMs() + 5000;
    while (!win.topPopup() && app->nowMs() < end)
        app->pump(2);
    REQUIRE(win.topPopup());
    static_cast<ui::Dialog *>(win.topPopup())->reject();
    accounts.signOut(rec.key());
}


#if !defined(__APPLE__)
TEST("sign-in handoff: a remint does not resurrect a workspace signed out meanwhile") {
    REQUIRE(!fakeslack::server().empty());
    const fakeslack::TlsProxy &tls = fakeslack::tlsProxy();
    if (tls.proxy.empty()) {
        std::fprintf(stderr, "  skip: %s\n", tls.error.c_str());
        return;
    }
    ProxyEnv proxy(tls);
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "boot":{"__raw":"<script>{\"api_token\":\"xoxc-derived\"}</script>"},
            "users.conversations":{"ok":true,"channels":[]}
        })")
            .ok()
    );
    fakeslack::script(
        "auth.test",
        R"([
        {"ok":true,"team_id":"TSTALE","team":"Stale Co","user_id":"UME","url":"https://files.slack.com/"},
        {"ok":true,"team_id":"TNEW","team":"New Co","user_id":"UME","url":"https://files.slack.com/"},
        {"__hold":"hold-remint-stale","ok":true,"team_id":"TSTALE","team":"Stale Co","user_id":"UME","url":"https://files.slack.com/"},
        {"ok":true,"team_id":"TNEW","team":"New Co","user_id":"UME","url":"https://files.slack.com/"}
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
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    fakeslack::Hold     hold("hold-remint-stale");
    slack::Credentials  stale;
    stale.teamId       = "TSTALE";
    stale.teamName     = "Stale Co";
    stale.token        = "xoxc-old";
    stale.cookie       = "xoxd-old";
    stale.workspaceUrl = "https://files.slack.com";
    stale.iconUrl      = "https://example.test/stale.png";
    const auto recS = slack::toRecord(stale);
    const auto keyS = recS.key();
    accounts.store().save(recS);
    accounts.store().setActive(keyS);
    accounts.start();
    REQUIRE(waitLocal(*app, [&] { return sh.signedIn() && !sh.waiting(); }));
    REQUIRE(importSessionViaDialog(*app, win, accounts, "xoxd-new", "files.slack.com"));
    const std::string keyN = "slack:TNEW";
    REQUIRE(waitLocal(*app, [&] { return accounts.store().find(keyN) != nullptr; }));
    REQUIRE(waitLocal(*app, [&] { return fakeslack::Log().count("auth.test") >= 3; }));
    accounts.signOut(keyS);
    hold.releaseNow();
    REQUIRE(waitLocal(*app, [&] { return !accounts.remintPending(); }));
    CHECK(accounts.store().find(keyS) == nullptr);
    CHECK(accounts.store().find(keyN) != nullptr);
    accounts.signOut(keyN);
}

TEST("sign-in handoff: a remint does not steal an active workspace the user switched to") {
    REQUIRE(!fakeslack::server().empty());
    const fakeslack::TlsProxy &tls = fakeslack::tlsProxy();
    if (tls.proxy.empty()) {
        std::fprintf(stderr, "  skip: %s\n", tls.error.c_str());
        return;
    }
    ProxyEnv proxy(tls);
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "boot":{"__raw":"<script>{\"api_token\":\"xoxc-derived\"}</script>"},
            "users.conversations":{"ok":true,"channels":[]}
        })")
            .ok()
    );
    fakeslack::script(
        "auth.test",
        R"([
        {"ok":true,"team_id":"TSTALE","team":"Stale Co","user_id":"UME","url":"https://files.slack.com/"},
        {"ok":true,"team_id":"TNEW","team":"New Co","user_id":"UME","url":"https://files.slack.com/"},
        {"__hold":"hold-remint-switch","ok":true,"team_id":"TSTALE","team":"Stale Co","user_id":"UME","url":"https://files.slack.com/"},
        {"ok":true,"team_id":"TX","team":"X Co","user_id":"UME","url":"https://files.slack.com/"}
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
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    fakeslack::Hold     hold("hold-remint-switch");
    slack::Credentials  stale;
    stale.teamId       = "TSTALE";
    stale.teamName     = "Stale Co";
    stale.token        = "xoxc-old";
    stale.cookie       = "xoxd-old";
    stale.workspaceUrl = "https://files.slack.com";
    stale.iconUrl      = "https://example.test/stale.png";
    const auto recS = slack::toRecord(stale);
    const auto keyS = recS.key();
    accounts.store().save(recS);
    accounts.store().setActive(keyS);
    accounts.start();
    REQUIRE(waitLocal(*app, [&] { return sh.signedIn() && !sh.waiting(); }));

    slack::Credentials other;
    other.teamId       = "TX";
    other.teamName     = "X Co";
    other.token        = "xoxc-x";
    other.cookie       = "xoxd-x";
    other.workspaceUrl = "https://files.slack.com";
    other.iconUrl      = "https://example.test/x.png";
    const auto recX = slack::toRecord(other);
    const auto keyX = recX.key();
    accounts.store().save(recX);

    REQUIRE(importSessionViaDialog(*app, win, accounts, "xoxd-new", "files.slack.com"));
    const std::string keyN = "slack:TNEW";
    REQUIRE(waitLocal(*app, [&] { return accounts.store().find(keyN) != nullptr; }));
    REQUIRE(waitLocal(*app, [&] { return fakeslack::Log().count("auth.test") >= 3; }));
    const auto liveStore = [&](const std::string &key) -> model::Store * {
        for (const auto &w : sh.liveWorkspaces())
            if (w.key == key)
                return w.store;
        return nullptr;
    };
    accounts.switchTo(keyX);
    REQUIRE(waitLocal(*app, [&] {
        return accounts.store().active() == keyX && liveStore(keyX) != nullptr;
    }));
    hold.releaseNow();
    REQUIRE(waitLocal(*app, [&] {
        const auto *r = accounts.store().find(keyS);
        return r && slack::fromRecord(*r).cookie == "xoxd-new";
    }));
    CHECK(accounts.store().active() == keyX);
    CHECK(&ctx.store() == liveStore(keyX));
    CHECK(liveStore(keyN) == nullptr);
    accounts.signOut(keyX);
    accounts.signOut(keyN);
    accounts.signOut(keyS);
}

TEST("sign-in handoff: converting to session skips removed or already-session targets") {
    REQUIRE(!fakeslack::server().empty());
    const fakeslack::TlsProxy &tls = fakeslack::tlsProxy();
    if (tls.proxy.empty()) {
        std::fprintf(stderr, "  skip: %s\n", tls.error.c_str());
        return;
    }
    ProxyEnv proxy(tls);
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "boot":{"__raw":"<script>{\"api_token\":\"xoxc-derived\"}</script>"}
        })")
            .ok()
    );
    fakeslack::script(
        "team.info",
        R"([
        {"__hold":"hold-convert","ok":true,"team":{"domain":"files"}},
        {"ok":true,"team":{"domain":"files"}},
        {"ok":true,"team":{"domain":"files"}}
        ])"
    );
    fakeslack::script(
        "auth.test",
        R"([
        {"ok":true,"team_id":"TA","team":"A Co","url":"https://files.slack.com/"},
        {"ok":true,"team_id":"TB","team":"B Co","url":"https://files.slack.com/"},
        {"ok":true,"team_id":"TC","team":"C Co","url":"https://files.slack.com/"}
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
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    fakeslack::Hold     hold("hold-convert");
    slack::Credentials  session;
    session.teamId       = "TS";
    session.teamName     = "Session Co";
    session.token        = "xoxc-session";
    session.cookie       = "xoxd-shared";
    session.workspaceUrl = "https://files.slack.com";
    session.iconUrl      = "https://example.test/s.png";
    const auto recS = slack::toRecord(session);
    const auto keyS = recS.key();
    accounts.store().save(recS);
    const auto addOAuth = [&](const char *team, const char *name) {
        slack::Credentials c;
        c.teamId   = team;
        c.teamName = name;
        c.token    = str::concat({"xoxp-", team});
        c.iconUrl  = "https://example.test/oauth.png";
        auto rec   = slack::toRecord(c);
        const auto key = rec.key();
        accounts.store().save(std::move(rec));
        return key;
    };
    const std::string keyA = addOAuth("TA", "A Co");
    const std::string keyB = addOAuth("TB", "B Co");
    const std::string keyC = addOAuth("TC", "C Co");
    accounts.store().setActive(keyS);
    accounts.convertToSession();
    REQUIRE(waitLocal(*app, [&] { return fakeslack::Log().count("team.info") >= 1; }));
    accounts.signOut(keyB);
    slack::Credentials manual;
    manual.teamId       = "TA";
    manual.teamName     = "A Co";
    manual.token        = "xoxc-manual";
    manual.cookie       = "xoxd-manual";
    manual.workspaceUrl = "https://files.slack.com";
    manual.iconUrl      = "https://example.test/manual.png";
    accounts.store().save(slack::toRecord(manual));
    hold.releaseNow();
    REQUIRE(waitLocal(*app, [&] {
        const auto *r = accounts.store().find(keyC);
        return r && slack::fromRecord(*r).cookie == "xoxd-shared";
    }, 8000));
    const auto *a = accounts.store().find(keyA);
    REQUIRE(a != nullptr);
    CHECK_STR(slack::fromRecord(*a).cookie, "xoxd-manual");
    CHECK_STR(slack::fromRecord(*a).token, "xoxc-manual");
    CHECK(accounts.store().find(keyB) == nullptr);
    const auto *c = accounts.store().find(keyC);
    REQUIRE(c != nullptr);
    CHECK_STR(slack::fromRecord(*c).cookie, "xoxd-shared");
    CHECK(settings.slackSession);
    CHECK(accounts.store().active() == keyS);
}

TEST("sign-in handoff: a retired backend's late token refresh cannot overwrite new credentials") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"ok":true,"team_id":"TROT","team":"Rot Co","user_id":"UME",
                         "url":"https://files.slack.com/"},
            "users.conversations":{"ok":true,"channels":[],"response_metadata":{"next_cursor":""}}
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

    slack::Credentials oldCreds;
    oldCreds.teamId       = "TROT";
    oldCreds.teamName     = "Rot Co";
    oldCreds.token        = "xoxp-old";
    oldCreds.refreshToken = "xoxe-1";
    oldCreds.workspaceUrl = "https://files.slack.com/";
    oldCreds.iconUrl      = "https://example.test/rot.png";
    const auto rec = slack::toRecord(oldCreds);
    const auto key = rec.key();
    accounts.store().save(rec);
    accounts.store().setActive(key);
    accounts.start();
    REQUIRE(waitLocal(*app, [&] { return sh.signedIn() && !sh.waiting(); }));
    const auto slackBackend = [&](const std::string &k) -> slack::SlackBackend * {
        for (const auto &w : sh.liveWorkspaces())
            if (w.key == k)
                return static_cast<slack::SlackBackend *>(w.backend);
        return nullptr;
    };
    slack::SlackBackend *oldBe = slackBackend(key);
    REQUIRE(oldBe != nullptr);
    REQUIRE(bool(oldBe->onCredentialsChanged));

    // Retire the old running workspace and sign in again on fresh credentials
    // before its deferred destruction runs.
    accounts.signOut(key);
    slack::Credentials fresh = oldCreds;
    fresh.token              = "xoxp-fresh";
    fresh.refreshToken       = "xoxe-2";
    fresh.cookie             = "xoxd-fresh";
    fresh.workspaceUrl       = "https://files2.slack.com/";
    accounts.store().save(slack::toRecord(fresh));
    accounts.store().setActive(key);
    accounts.start();
    slack::SlackBackend *liveBe = slackBackend(key);
    REQUIRE(liveBe != nullptr);
    REQUIRE(liveBe != oldBe);

    // A late refresh from the retired backend must not write back its token.
    slack::Credentials stale = oldCreds;
    stale.token              = "xoxp-stale";
    stale.refreshToken       = "xoxe-9";
    stale.cookie             = "xoxd-old";
    stale.expiresAt          = base::nowSecs() + 43200;
    oldBe->onCredentialsChanged(stale);
    const auto *nowRec = accounts.store().find(key);
    REQUIRE(nowRec != nullptr);
    slack::Credentials now = slack::fromRecord(*nowRec);
    CHECK_STR(now.token, "xoxp-fresh");
    CHECK_STR(now.refreshToken, "xoxe-2");
    CHECK_STR(now.cookie, "xoxd-fresh");

    // A live backend's refresh still saves the rotated credentials.
    slack::Credentials rotated = fresh;
    rotated.token              = "xoxp-rotated";
    rotated.refreshToken       = "xoxe-3";
    rotated.expiresAt          = base::nowSecs() + 43200;
    REQUIRE(bool(liveBe->onCredentialsChanged));
    liveBe->onCredentialsChanged(rotated);
    nowRec = accounts.store().find(key);
    REQUIRE(nowRec != nullptr);
    now = slack::fromRecord(*nowRec);
    CHECK_STR(now.token, "xoxp-rotated");
    CHECK_STR(now.refreshToken, "xoxe-3");
    pumpLocal(*app, 50);
    accounts.signOut(key);
}
#endif
