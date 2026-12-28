#include "screens/shell/accounts.h"

#include "app/cache/workspace_cache.h"
#include "app/identity.h"
#include "app/model/jobs.h"
#include "app/model/types.h"
#include "app/slack/oauth.h"
#include "app/slack/session.h"
#include "app/slack/slack_backend.h"
#include "app/slack/socket_mode.h"
#include "app/slack/web_api.h"
#ifdef MSGA_MULTIBACKEND
#include "app/mattermost/backend.h"
#include "app/mattermost/session.h"
#endif
#include "base/crypto.h"
#include "base/file.h"
#include "base/log.h"
#include "base/i18n.h"
#include "base/str.h"
#include "net/net.h"
#include "screens/common/message_text.h"
#include "screens/common/remote_images.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "screens/shell/shell_dialogs.h"
#include "screens/shell/signin_dialogs.h"
#include "screens/shell/slack_deep_link.h"
#include "ui/controls.h"

#include <algorithm>
#include <cstdlib>
#include <utility>
#include "prim/fn.h"

namespace shell {

using i18n::tr;

namespace {

constexpr int kRetryMs   = 15000; // offline at start: try again
// The background workspaces start one at a time after the open one, spaced
// wide enough that each one's first sync (users, conversations, unreads) is
// not a burst on top of the others'.
constexpr int kStaggerMs = 1500;

// The service a Multibackend build adds; the name is kept here so a Standard
// build can recognize (and explain) a record it cannot open without
// compiling any Mattermost code into it.
constexpr const char *kMattermostServiceName = "mattermost";

// The service menu's ids (addChoices/add): the macOS app menu lists them too.
enum : int { kAddSlack = 1, kAddMattermost };

// The services this build runs. A Standard build keeps the records of a
// Multibackend build's other services but cannot open them.
bool knownService(const std::string &service) {
    if (service == slack::kService)
        return true;
#ifdef MSGA_MULTIBACKEND
    if (service == kMattermostServiceName)
        return true;
#endif
    return false;
}

// The server's workspace icon, downloaded once: named by its URL, so a new
// icon is a new file (and never a stale decoded copy).
std::string iconCachePath(plat::App &app, const std::string &url) {
    const std::string dir = identity::cacheDir(app);
    if (dir.empty() || url.empty())
        return {};
    const auto digest = crypto::sha256(url);
    return file::join(
        dir,
        str::concat({"workspace-icons/", crypto::hex(crypto::bytes(digest)).substr(0, 24), ".img"})
    );
}

// Legacy Claude and unknown records may still exist in the workspace store.
// Never activate them or let them hide a workspace this build can run.
std::string selectedWorkspace(const auth::WorkspaceStore &store) {
    if (const auto *active = store.find(store.active()); active && knownService(active->service))
        return active->key();
    for (const auto &record : store.all())
        if (knownService(record.service))
            return record.key();
    return {};
}

// A signed-out workspace: its Store and cached messages, no requests.
class CachedWorkspaceBackend final : public model::NullBackend {
public:
    CachedWorkspaceBackend(plat::App &app, model::Store &store, const std::string &key)
        : NullBackend(store), _cache(app, store, cache::WorkspaceCache::dirFor(app, key)) {}

    // Nothing tells who is online now, a status can't be set, and it can't post.
    Capabilities capabilities() const override {
        Capabilities c;
        c.presence = c.selfStatus = false;
        c.send     = false;
        return c;
    }

    void setActiveConversation(model::ConvRef conv, model::Ts) override {
        _cache.loadMessages(conv);
    }

    void loadHistory(model::ConvRef conv, model::Ts, Done done) override {
        _store.updateConversation(conv, [](model::Conversation &c) { c.hasMoreBefore = false; });
        if (done)
            done(true, {});
    }

    void loadThread(model::ConvRef, model::Ts, Done done) override {
        if (done)
            done(true, {});
    }

private:
    cache::WorkspaceCache _cache;
};

} // namespace

struct Accounts::Running {
    uint64_t                        serial = 0;
    std::string                     key;
    model::Store                    store; // before backend: it outlives it
    std::unique_ptr<model::Backend> backend;
    slack::SlackBackend            *slack = nullptr; // backend, a Slack workspace
#ifdef MSGA_MULTIBACKEND
    mattermost::Backend *mattermost = nullptr; // backend, a Mattermost team
#endif
    plat::TimerId   retryTimer     = 0;
    net::RequestId  iconReq        = 0;
    model::ConvRef  lastOpen       = model::kNoConv; // shown when it was left
    bool            live           = false;          // connected once
    bool            connectionLost = false;
    bool            needsSignIn    = false; // signed out: the cache only
};

Accounts::Accounts(
    screens::Context &ctx,
    Shell            &shell,
    ui::Window       &win,
    Settings         &settings,
    prim::Fn<void()>  saveSettings,
    model::Backend   &none,
    net::Client      &client,
    std::string       storePath
)
    : _ctx(ctx), _shell(shell), _win(win), _settings(settings),
      _saveSettings(std::move(saveSettings)), _client(client), _store(std::move(storePath)),
      _none(none), _blank(ctx.store()) {
    imageAuth();
}

template <class T>
void Accounts::releaseLater(std::unique_ptr<T> &p) {
    if (!p)
        return;
    _dying->push_back(std::shared_ptr<T>(std::move(p)));
    _ctx.app.platform().post([weak = std::weak_ptr(_dying)] {
        if (const auto dying = weak.lock())
            std::exchange(*dying, {}).clear(); // moved out first: one's end may add another
    });
}

Accounts::~Accounts() {
    if (_signinPrompt)
        _win.closePopup(_signinPrompt);
    if (auto sock = _socketMode.lock())
        sock->onConnectionChanged = nullptr;
    plat::App &pa = _ctx.app.platform();
    // The screens let go first (their observers move to the blank Store):
    // as on every switch, nothing may point into the old Store when the slot
    // wakes them, or the open chat rebuilds from refs the blank one lacks.
    if (_ctx.remote)
        _ctx.remote->setAuth({}); // it captured a backend
    if (_active)
        _shell.leaveWorkspace(); // drafts stashed, the open chat and thread closed
    _ctx.backend.setTarget(_none);
    _ctx.store.setTarget(_blank);
    _active = nullptr;
    for (const auto &r : _running)
        // Quitting keeps OS notification routes for the next launch's click.
        shutdown(*r, true, true); // what changed in the last second too
    if (_staggerTimer)
        pa.cancelTimer(_staggerTimer);
    if (_migration && _migration->req)
        _client.cancel(_migration->req);
    // When the process goes on (tests and embedded Apps), workers must not
    // post to an App that is about to be destroyed. Normal production exit
    // stops background delivery first and does not wait for its workers.
    if (!model::backgroundStopped())
        model::waitBackground();
    _running.clear();
    std::exchange(*_dying, {}).clear();
}

void Accounts::start() {
    const std::string selected = selectedWorkspace(_store);
    if (selected.empty())
        showSignedOut();
    else
        activate(selected);
    // The rest still connect — badges and notifications must not
    // depend on clicking each one — one at a time after the open one.
    for (const auth::WorkspaceRecord &r : _store.all())
        if (knownService(r.service) && !r.hasKey(_activeKey))
            _pending.push_back(r.key());
    startNext();
}

void Accounts::startNext() {
    if (_staggerTimer || _pending.empty())
        return;
    _staggerTimer = _ctx.app.platform().addTimer(kStaggerMs, false, [this] {
        _staggerTimer = 0;
        // Gone, or opened by hand meanwhile: ensure() is a no-op then.
        while (!_pending.empty()) {
            const std::string key = _pending.front();
            _pending.erase(_pending.begin());
            if (!find(key) && ensure(key))
                break;
        }
        startNext();
    });
}

std::vector<ui::MenuItem> Accounts::addChoices() const {
    // Slack and, in a Multibackend build, Mattermost. Teams and IMAP are not part
    // of this app.
    std::vector<ui::MenuItem> items;
    items.push_back({kAddSlack, "Slack"});
#ifdef MSGA_MULTIBACKEND
    items.push_back({kAddMattermost, "Mattermost"});
#endif
    return items;
}

void Accounts::add(int id) {
    // After the menu has gone, before a browser opens.
    _ctx.app.platform().post([this, id] {
        if (id == kAddSlack)
            connectSlack();
#ifdef MSGA_MULTIBACKEND
        else if (id == kAddMattermost)
            connectMattermost();
#endif
    });
}

void Accounts::promptAdd(ui::PointF anchor) {
    ui::Menu::popupAt(_win, anchor, addChoices(), [this](int id) { add(id); });
}

#ifdef MSGA_MULTIBACKEND
void Accounts::connectMattermost() {
    showMattermostSignInDialog(
        _ctx, _win, _client, [this](std::vector<mattermost::Credentials> creds) {
            if (creds.empty())
                return;
            std::vector<std::string> keys;
            for (const auto &c : creds) {
                auth::WorkspaceRecord rec = mattermost::toRecord(c);
                keys.push_back(rec.key());
                _store.save(std::move(rec));
            }
            _store.setActive(keys.front());
            for (const auto &k : keys)
                restart(k); // signed in again: a running one starts over on its new token
            activate(keys.front());
            for (size_t i = 1; i < keys.size(); ++i) // the other teams run in the background
                ensure(keys[i]);
        }
    );
}
#endif

void Accounts::connectSlack() {
    // A session is the default way in; the dialog's link falls back to OAuth.
    sessionDialog(true);
}

void Accounts::sessionDialog(bool appKeysLink) {
    SessionImportHooks h;
    h.imported = [this](std::vector<slack::Credentials> c) { addSessionWorkspaces(std::move(c)); };
    if (appKeysLink)
        h.useAppKeys = [this] { loginWithAppKeys(); };
    showSessionImportDialog(_ctx, _win, _client, std::move(h));
}

void Accounts::addSessionWorkspaces(std::vector<slack::Credentials> creds) {
    if (creds.empty())
        return;
    // Connecting with a session puts the app in session mode (the mode
    // follows how you connect).
    if (!_settings.slackSession) {
        _settings.slackSession = true;
        if (_saveSettings)
            _saveSettings();
    }
    std::vector<std::string> added;
    for (const auto &c : creds) {
        auth::WorkspaceRecord rec = slack::toRecord(c);
        added.push_back(rec.key());
        _store.save(std::move(rec));
    }
    const std::string first = added.front();
    _store.setActive(first);

    // The account's `d` cookie rotates on every browser sign-in, which stales
    // the other session workspaces' token + cookie. Re-mint theirs from the
    // stored URL with the new cookie (a workspace stored without a URL has to
    // be imported again once).
    const std::string               cookie = creds.front().cookie;
    std::vector<slack::TeamSession> stale;
    for (const auto &r : _store.all()) {
        if (r.service != slack::kService)
            continue;
        bool justAdded = false;
        for (const auto &k : added)
            justAdded = justAdded || r.hasKey(k);
        const slack::Credentials c = slack::fromRecord(r);
        if (justAdded || c.cookie.empty() || c.workspaceUrl.empty() || c.cookie == cookie)
            continue;
        slack::TeamSession t;
        t.workspaceUrl = c.workspaceUrl;
        t.teamId       = c.teamId;
        t.teamName     = c.teamName;
        t.iconUrl      = c.iconUrl;
        stale.push_back(std::move(t));
    }
    // Signed in again: a running one starts over on its new credentials.
    for (const auto &k : added)
        restart(k);
    if (stale.empty()) {
        activate(first);
        return;
    }
    // Keep what each workspace looked like when this run began: a workspace
    // signed out or changed meanwhile must not be written back by the late
    // answer, and a manual switch must not be undone.
    std::vector<std::pair<std::string, std::string>> before;
    for (const auto &r : _store.all())
        before.emplace_back(r.key(), r.auth);
    const uint64_t gen = ++_remintGen;
    _remint = std::make_unique<slack::TokenDeriver>(_client);
    _remint->run(
        cookie,
        std::move(stale),
        [this, first, gen, before = std::move(before)](
            std::vector<slack::Credentials> valid, std::string
        ) {
            if (gen != _remintGen)
                return;
            const auto oldAuth = [&before](const std::string &key) -> const std::string * {
                for (const auto &b : before)
                    if (b.first == key)
                        return &b.second;
                return nullptr;
            };
            for (const auto &c : valid) {
                auth::WorkspaceRecord rec = slack::toRecord(c);
                const std::string     key = rec.key();
                const auto           *cur = _store.find(key);
                if (const std::string *old = oldAuth(key)) {
                    if (!cur || cur->auth != *old)
                        continue; // removed or changed meanwhile
                } else if (cur) {
                    continue; // appeared meanwhile: don't overwrite it
                }
                if (cur) { // keep metadata refreshed meanwhile
                    rec.displayName = cur->displayName;
                    rec.iconUrl     = cur->iconUrl;
                }
                _store.save(std::move(rec));
                restart(key);
            }
            releaseLater(_remint);
            // Usually the newly added workspace becomes active; if the user
            // switched somewhere else meanwhile, leave their choice alone.
            if (_store.find(first) && _store.active() == first)
                activate(first);
        }
    );
}

void Accounts::loginWithAppKeys() {
    const slack::AppConfig cfg = slack::appConfig(
        _settings.slackClientId, _settings.slackClientSecret, _settings.slackAppToken
    );
            releaseLater(_oauth);
    _oauth = std::make_unique<slack::OAuthFlow>(_ctx.app.platform(), _client, cfg);
    _oauth->start([this](slack::Credentials c, std::string error) {
        releaseLater(_oauth);
        if (!error.empty()) {
            // A user's cancel is not an error.
            if (error != "cancelled")
                showMessage(_win, tr("Login failed"), error);
            return;
        }
        // OAuth sign-in ⇒ app-keys mode (live push), the mode following how
        // you connect.
        if (_settings.slackSession) {
            _settings.slackSession = false;
            if (_saveSettings)
                _saveSettings();
        }
        adoptRecord(slack::toRecord(c));
    });
}

void Accounts::adoptRecord(auth::WorkspaceRecord rec) {
    const std::string key = rec.key();
    _store.save(std::move(rec));
    _store.setActive(key);
    restart(key);
    activate(key);
}

void Accounts::updateLoadingConnection() {
    if (_active)
        _shell.setWorkspaceConnectionLost(
            _networkOffline || _active->connectionLost
        );
}

void Accounts::networkChanged(bool online) {
    _networkOffline = !online;
    updateLoadingConnection();
    if (auto sock = _socketMode.lock())
        sock->networkChanged(online);
    updateConnectionNotice();
}

void Accounts::updateConnectionNotice() {
    if (_networkOffline) {
        _shell.setConnectionNotice(Shell::ConnectionNotice::Offline);
        return;
    }
    auto sock = _socketMode.lock();
    _shell.setConnectionNotice(
        sock && _socketEverConnected && !sock->connected()
            ? Shell::ConnectionNotice::Reconnecting
            : Shell::ConnectionNotice::None
    );
}

bool Accounts::handleUrl(std::string_view url) {
    if (_oauth && _oauth->handleCallback(url))
        return true;
    const std::string host = slackSigninWorkspace(url);
    if (host.empty())
        return false;

    if (_signinPrompt) {
        if (host == _signinHost)
            return true;
        _win.closePopup(_signinPrompt); // it names another workspace
    }
    _signinHost = host;
    resolveSignin();
    return true;
}

void Accounts::resolveSignin() {
    if (_signinHost.empty())
        return;
    bool connecting = false;
    for (const auto &rec : _store.all()) {
        if (rec.service != slack::kService)
            continue;
        const std::string key = rec.key();
        const Running    *r   = find(key);
        // Signed out, or neither running nor about to: its credentials are
        // dead, sign in again.
        if (r ? r->needsSignIn : std::find(_pending.begin(), _pending.end(), key) == _pending.end())
            continue;
        // The server's own once auth.test has answered, what sign-in stored until then.
        const std::string url = r && !r->store.workspaceUrl.empty()
                                    ? r->store.workspaceUrl
                                    : slack::fromRecord(rec).workspaceUrl;
        net::Url          workspace;
        if (workspace.parse(url) && workspace.host == _signinHost) {
            _signinHost.clear();
            _win.closePopup(_signinPrompt); // signed in while it was up
            switchTo(key);
            return;
        }
        // An OAuth workspace's record has no address: only the server's.
        connecting = connecting || (url.empty() && !(r && r->live));
    }
    if (connecting || _signinPrompt)
        return; // asked again as each one connects or goes away
    // A browser sign-in can be cancelled or belong to another workspace.
    // Keep the active workspace until Slack completes our own OAuth flow. One
    // already under way may have been abandoned in the browser: offer a new one.
    auto d = ui::Dialog::confirm(
        tr("Sign in to Slack"),
        i18n::arg(tr("Choose %1 when Slack asks which workspace to authorize."), _signinHost),
        tr("Continue to Slack"),
        ui::Button::Kind::Primary,
        ui::themed(ui::C::FormText)
    );
    d->onAccepted = [this] { loginWithAppKeys(); };
    d->onClosed   = [this] {
        _signinPrompt = nullptr;
        _signinHost.clear();
    };
    _signinPrompt = _win.showPopup(std::move(d));
}

Accounts::Running *Accounts::find(const std::string &key) const {
    for (const auto &r : _running)
        if (r->key == key)
            return r.get();
    return nullptr;
}

Accounts::Running *Accounts::bySerial(uint64_t serial) const {
    for (const auto &r : _running)
        if (r->serial == serial)
            return r.get();
    return nullptr;
}

// The workspace's backend over a Store of its own,
// watched by the shell from now on; what its cache kept shows before the
// network answers (badges before the first poll), then connect merges.
Accounts::Running *Accounts::ensure(const std::string &key) {
    if (Running *r = find(key))
        return r;
    const auth::WorkspaceRecord *rec = _store.find(key);
    if (!rec || !knownService(rec->service))
        return nullptr;
    plat::App &pa          = _ctx.app.platform();
    auto       r           = std::make_unique<Running>();
    r->serial              = ++_serial;
    r->key                 = key;
    model::Store &st       = r->store;
    // What the record knows shows at once; connect() fills in the rest.
    st.workspaceId         = rec->id;
    st.workspaceName       = rec->displayName;
    st.workspaceMuted      = rec->muted;
    const uint64_t serial  = r->serial;
    // The error banner shows for the active workspace only.
    auto           onError = [this, serial](const std::string &message) {
        if (Running *x = bySerial(serial); x && x == _active)
            _shell.showError(message);
    };
    if (rec->service == slack::kService) {
        const std::string cached = iconCachePath(pa, rec->iconUrl);
        st.workspaceIcon = !cached.empty() && file::exists(cached) ? cached : std::string();
        auto backend =
            std::make_unique<slack::SlackBackend>(st, pa, _client, slack::fromRecord(*rec));
        backend->onConnectionLostChanged = [this, serial](bool lost) {
            if (Running *x = bySerial(serial)) {
                x->connectionLost = lost;
                if (x == _active)
                    updateLoadingConnection();
            }
        };
        // Dead credentials found by any later call: the same as at connect().
        backend->onAuthLost = [this, serial](const std::string &error) { authLost(serial, error); };
        // A refresh rotated the token: this workspace's record keeps the new
        // one. A retired backend (restart, conversion, auth loss) must not
        // write its late answer over the replacement's credentials.
        backend->onCredentialsChanged = [this, key, serial](const slack::Credentials &c) {
            if (Running *x = bySerial(serial); !x || x->key != key)
                return;
            if (const auth::WorkspaceRecord *rec = _store.find(key)) {
                auth::WorkspaceRecord updated = *rec;
                updated.auth                  = slack::toRecord(c).auth;
                _store.save(std::move(updated));
            }
        };
        backend->setAppConfig(
            slack::appConfig(
                _settings.slackClientId, _settings.slackClientSecret, _settings.slackAppToken
            )
        );
        // Like the error banner, it shows for the active workspace only.
        backend->onParallelUsage = [this, serial] {
            if (Running *x = bySerial(serial); x && x == _active)
                _shell.showParallelUsage();
        };
        backend->onError       = onError;
        backend->onReminderDue = [this, serial](model::ConvRef conv, model::Ts ts) {
            if (Running *x = bySerial(serial))
                return _shell.notifyReminderDue(x->key, x->store, conv, ts);
            return true; // the workspace went away; nothing left to retry
        };
        // Every OAuth workspace on these app keys shares the one socket.
        if (!backend->credentials().sessionAuth())
            backend->setRealtime(socketMode());
        backend->setPresenceMode(model::Backend::PresenceMode(_settings.presence));
        backend->setNamesMode(model::Backend::NamesMode(_settings.names));
        backend->setWindowVisible(_shell.windowVisible()); // started while hidden: polls slowly
        r->slack   = backend.get();
        r->backend = std::move(backend);
    }
#ifdef MSGA_MULTIBACKEND
    else if (rec->service == kMattermostServiceName) {
        const mattermost::Credentials creds   = mattermost::fromRecord(*rec);
        auto                          backend = std::make_unique<mattermost::Backend>(
            st,
            pa,
            _client,
            creds,
            mattermost::Session::forAccount(_mattermostSessions, pa, _client, creds)
        );
        backend->onAuthLost = [this, serial](const std::string &error) { authLost(serial, error); };
        backend->onError    = onError;
        backend->setWindowVisible(_shell.windowVisible());
        r->mattermost = backend.get();
        r->backend    = std::move(backend);
    }
#endif
    else {
        return nullptr;
    }
    Running *raw = r.get();
    _running.push_back(std::move(r));
    imageAuth(); // a workspace signing in is the usual cure for a failed picture
    _shell.attachWorkspace(key, raw->store, *raw->backend);
    if (raw->slack)
        raw->slack->openCache(cache::WorkspaceCache::dirFor(pa, key));
#ifdef MSGA_MULTIBACKEND
    if (raw->mattermost)
        raw->mattermost->openCache(cache::WorkspaceCache::dirFor(pa, key));
#endif
    connect(serial);
    return raw;
}

// The app's one Socket Mode socket, shared by every
// workspace on these app keys (Slack spreads events over all of an app's
// sockets) and closed with the last of them. None in session mode — the
// hard off switch that keeps a build's app keys off the shared pool. The
// token: Settings, then SLACK_XAPP_TOKEN (dev), then the build's.
std::shared_ptr<slack::SocketMode> Accounts::socketMode() {
    if (_settings.slackSession)
        return nullptr;
    if (auto live = _socketMode.lock())
        return live;
    std::string xapp(str::trim(_settings.slackAppToken));
    if (xapp.empty())
        if (const char *env = std::getenv("SLACK_XAPP_TOKEN"))
            xapp = std::string(str::trim(env));
    if (xapp.empty())
        xapp = slack::appConfig({}, {}, {}).appToken;
    LOG_INFO(
        "accounts",
        "Socket Mode: xapp token prefix = %s",
        xapp.empty() ? "(empty)" : (xapp.substr(0, 12) + "\xE2\x80\xA6").c_str()
    );
    if (xapp.empty())
        return nullptr;
    auto sock   = std::make_shared<slack::SocketMode>(_ctx.app.platform(), _client, xapp);
    _socketMode = sock;
    sock->onConnectionChanged = [this](bool connected) {
        if (connected)
            _socketEverConnected = true;
        updateConnectionNotice();
    };
    return sock;
}

void Accounts::shutdown(Running &r, bool keepCache, bool keepNotifications) {
    _shell.detachWorkspace(r.key, keepNotifications);
    if (r.retryTimer)
        _ctx.app.platform().cancelTimer(r.retryTimer);
    if (r.iconReq)
        _client.cancel(r.iconReq);
    if (r.slack)
        r.slack->closeCache(keepCache);
#ifdef MSGA_MULTIBACKEND
    if (r.mattermost)
        r.mattermost->closeCache(keepCache);
#endif
}

void Accounts::drop(Running *r, bool keepCache) {
    if (!r)
        return;
    if (r == _active)
        showSignedOut(); // the screens let go of it first
    // A kept cache is a restart/session loss: notification routes stay for
    // the cached workspace. Only a real removal withdraws them.
    shutdown(*r, keepCache, keepCache);
    for (auto it = _running.begin(); it != _running.end(); ++it)
        if (it->get() == r) {
            std::unique_ptr<Running> dying = std::move(*it);
            _running.erase(it);
            releaseLater(dying);
            return;
        }
}

void Accounts::restart(const std::string &key) {
    Running *r = find(key);
    if (!r)
        return;
    const bool open = r == _active;
    drop(r, true);
    if (open)
        activate(key);
    else
        ensure(key);
}

// The open workspace leaves the screens (it keeps
// running in the background), `key`'s takes its place — started first if
// it wasn't — and its last chat opens again.
void Accounts::activate(const std::string &key) {
    const uint64_t gen = ++_activateGen;
    Running       *r   = ensure(key);
    if (gen != _activateGen)
        return;
    if (!r) {
        // A workspace that can't be opened never leaves the window without
        // one: stay in the open one, else the signed-out page.
        if (!_active)
            showSignedOut();
        // A Mattermost record from a Multibackend build: say why this build
        // can't open it. Legacy Claude/unknown records stay silent.
        if (const auth::WorkspaceRecord *rec = _store.find(key);
            rec && rec->service == kMattermostServiceName)
            showMessage(
                _win,
                rec->displayName,
                tr("This workspace needs an MSGA build with Mattermost support to open it.")
            );
        return;
    }
    _store.setActive(key);
    if (r == _active) {
        refreshRail();
        return;
    }
    if (_active) {
        _active->lastOpen = _shell.current();
        _active->backend->setActiveConversation(model::kNoConv, 0); // no foreground poll
        _shell.leaveWorkspace(); // drafts stashed, nothing points into its Store
        if (gen != _activateGen)
            return;
    }
    // The backend first: the views the Store's slot wakes ask it what it can do.
    _ctx.backend.setTarget(*r->backend);
    // Before the slot wakes the views: their downloads go out with r's
    // credentials, and failures from before it was on screen are retried.
    _active = r;
    imageAuth();
    _ctx.store.setTarget(r->store);
    _activeKey = key;
    refreshRail();
    _shell.setWorkspaceNeedsSignIn(r->needsSignIn);
    if (gen != _activateGen || _active != r)
        return;
    _shell.setSignedIn(true);
    if (gen != _activateGen || _active != r)
        return;
    updateConnectionNotice();
    _shell.setLive(r->live);
    if (gen != _activateGen || _active != r)
        return;
    updateLoadingConnection();
    _shell.workspaceChanged();
    if (gen != _activateGen || _active != r)
        return;
    restoreLast(*r);
}

bool Accounts::restoreLast(Running &r) {
    if constexpr (ui::kMobile)
        return false; // a phone starts on the channel list
    model::ConvRef last = r.lastOpen;
    if (last == model::kNoConv) {
        if (r.slack)
            last = r.slack->lastConversation();
#ifdef MSGA_MULTIBACKEND
        else if (r.mattermost)
            last = r.mattermost->lastConversation();
#endif
    }
    if (last >= r.store.conversationCount() || !r.store.conversation(last).member)
        return false;
    _shell.open(last);
    return true;
}

void Accounts::connect(uint64_t serial) {
    Running *r = bySerial(serial);
    if (!r)
        return;
    r->backend->connect([this, serial](bool ok, const std::string &error) {
        Running *r = bySerial(serial);
        if (!r)
            return;
        if (ok) {
            // Keep the record's name and icon in step with the server's.
            if (const auth::WorkspaceRecord *rec = _store.find(r->key)) {
                const std::string &icon = r->store.workspaceIcon;
                // None at all: the server's picture was removed.
                if (rec->displayName != r->store.workspaceName ||
                    (screens::RemoteImages::isRemote(icon) && rec->iconUrl != icon) ||
                    (icon.empty() && !rec->iconUrl.empty())) {
                    auth::WorkspaceRecord x = *rec;
                    x.displayName           = r->store.workspaceName;
                    if (screens::RemoteImages::isRemote(icon) || icon.empty())
                        x.iconUrl = icon;
                    _store.save(std::move(x));
                    refreshRail();
                }
            }
            fetchIcon(*r);
            const bool first = !r->live;
            r->live          = true;
            // A Slack link that arrived before this workspace was ready is
            // opened now (Shell's pending link): before the last chat is
            // restored, which then yields to it.
            _shell.setWorkspaceLive(r->key, true);
            if (r == _active) {
                _shell.workspaceChanged();
                _shell.setLive(true);
                if (first && _shell.current() == model::kNoConv && _shell.pendingSlackLink().empty())
                    restoreLast(*r);
            }
            resolveSignin();
            return;
        }
        if (slack::SlackBackend::authError(error)) {
            authLost(serial, error);
            return;
        }
        if (!r->slack) {
            r->connectionLost = slack::isConnectionError(error);
            if (r == _active)
                updateLoadingConnection();
        }
        // Offline or Slack unreachable: keep the workspace, try again.
        LOG_WARN("accounts", "%s: connect failed (%s), retrying", r->key.c_str(), error.c_str());
        r->retryTimer = _ctx.app.platform().addTimer(kRetryMs, false, [this, serial] {
            if (Running *x = bySerial(serial)) {
                x->retryTimer = 0;
                connect(serial);
            }
        });
    });
}

// The credentials are dead (signed out by the server): the record stays
// (signing in again replaces it), and so does a Slack workspace, read-only
// from its cache.
void Accounts::authLost(uint64_t serial, const std::string &error) {
    Running *r = bySerial(serial);
    if (!r)
        return;
    LOG_WARN("accounts", "%s: signed out (%s)", r->key.c_str(), error.c_str());
    const std::string workspaceName = r->store.workspaceName;
    const std::string key           = r->key;
    // Leaving an expired session clears the view's pending navigation.
    // A launch link may still be waiting for another workspace to connect.
    const bool        open = r == _active;
    const std::string link = open ? _shell.pendingSlackLink() : std::string();
    if (!r->slack) {
        drop(r, true);
        if (!link.empty())
            _shell.openSlackLink(link);
        _shell.notifySessionExpired(workspaceName, key);
        resolveSignin();
        return;
    }
    // Reopen the expired workspace on its cache to retire views waiting on
    // the old backend.
    if (open)
        showSignedOut();
    if (r->lastOpen == model::kNoConv)
        r->lastOpen = r->slack->lastConversation();
    shutdown(*r, true, true);
    releaseLater(r->backend);
    r->slack       = nullptr;
    r->retryTimer  = 0;
    r->iconReq     = 0;
    r->serial      = ++_serial; // ignore callbacks from the retired backend
    r->live        = false;
    r->needsSignIn = true;
    r->backend = std::make_unique<CachedWorkspaceBackend>(_ctx.app.platform(), r->store, r->key);
    // The cached workspace stays in the shell's running set: readable, in the
    // quick switcher/rail, and observed again, while Forward skips it because
    // its backend cannot send.
    _shell.attachWorkspace(r->key, r->store, *r->backend);
    imageAuth();
    if (open) {
        activate(r->key);
        if (!link.empty())
            _shell.openSlackLink(link);
    }
    _shell.notifySessionExpired(workspaceName, key);
    resolveSignin();
}

void Accounts::fetchIcon(Running &r) {
    plat::App        &pa  = _ctx.app.platform();
    const std::string url = r.store.workspaceIcon;
    if (!screens::RemoteImages::isRemote(url))
        return;
    const std::string path = iconCachePath(pa, url);
    if (path.empty())
        return;
    if (file::exists(path)) {
        r.store.workspaceIcon = path;
        if (&r == _active)
            _shell.workspaceChanged();
        return;
    }
    net::Request req;
    req.url = url;
#ifdef MSGA_MULTIBACKEND
    // A Mattermost team's picture is behind its server's token.
    if (r.mattermost && r.mattermost->ownsUrl(url))
        r.mattermost->addAuthHeader(req.headers);
#endif
    if (r.iconReq)
        _client.cancel(r.iconReq);
    const uint64_t serial = r.serial;
    r.iconReq = _client.send(std::move(req), [this, serial, url, path](net::Response resp) {
        Running *x = bySerial(serial);
        if (!x)
            return;
        x->iconReq = 0;
        if (!resp.ok() || resp.body.empty() || !file::writeAtomic(path, resp.body))
            return;
        if (x->store.workspaceIcon == url) {
            x->store.workspaceIcon = path;
            refreshRail(); // its tile, open or not
            if (x == _active)
                _shell.workspaceChanged();
        }
    });
}

// Downloads of Slack's files carry their workspace's token (and d cookie),
// per workspace: the team in a file URL's path
// picks the running workspace, the one on screen answers for the rest of
// Slack's hosts — background workspaces' notification pictures and files
// shown across workspaces included.
void Accounts::imageAuth() {
    if (!_ctx.remote)
        return;
    _ctx.remote->setAuth([this](const std::string &url, std::vector<net::Header> &h) {
        std::vector<slack::TeamAuth> signedIn;
        for (const auto &r : _running)
            if (r->slack)
                signedIn.push_back({r->slack->credentials().teamId, &r->slack->auth()});
        const slack::SlackBackend *open = _active ? _active->slack : nullptr;
        if (const slack::Auth *a =
                slack::downloadAuth(url, signedIn, open ? &open->auth() : nullptr))
            slack::addAuthHeaders(h, *a);
#ifdef MSGA_MULTIBACKEND
        for (const auto &r : _running) // a Mattermost server's pictures need its token
            if (r->mattermost && r->mattermost->ownsUrl(url)) {
                r->mattermost->addAuthHeader(h);
                break;
            }
#endif
    });
}

// The screens show no workspace: the rail stays,
// nothing selected; the background workspaces keep running.
void Accounts::showSignedOut() {
    ++_activateGen; // an activation still in flight must not continue after this
    if (_active) {
        _active->lastOpen = _shell.current();
        _active->backend->setActiveConversation(model::kNoConv, 0);
    }
    _shell.leaveWorkspace();
    _ctx.backend.setTarget(_none);
    _ctx.store.setTarget(_blank);
    _active = nullptr;
    _activeKey.clear();
    refreshRail();
    _shell.setWorkspaceNeedsSignIn(false);
    _shell.setSignedIn(false);
}

void Accounts::importSession() {
    sessionDialog(false);
}

int Accounts::oauthSlackWorkspaces() const {
    int n = 0;
    for (const auto &r : _store.all())
        n += r.service == slack::kService && slack::fromRecord(r).cookie.empty();
    return n;
}

void Accounts::convertToSession() {
    if (_migration)
        return;
    // The `d` cookie is per account: any session workspace's will do.
    auto m      = std::make_unique<Migration>();
    m->gen      = ++_migrationGen;
    for (const auto &r : _store.all()) {
        if (r.service != slack::kService)
            continue;
        m->snapshots.emplace_back(r.key(), r.auth);
        slack::Credentials c = slack::fromRecord(r);
        if (!c.cookie.empty()) {
            if (m->cookie.empty())
                m->cookie = c.cookie;
        } else {
            m->items.push_back(std::move(c));
        }
    }
    if (m->cookie.empty()) {
        showMessage(
            _win,
            tr("Convert to session"),
            tr("Add one workspace with your Slack session first \xE2\x80\x94 its cookie is "
               "reused for the rest.")
        );
        return;
    }
    if (m->items.empty()) {
        showMessage(
            _win, tr("Convert to session"), tr("All Slack workspaces already use your session.")
        );
        return;
    }
    _migration = std::move(m);
    migrateNext();
}

void Accounts::migrateNext() {
    if (!_migration)
        return;
    Migration &m = *_migration;
    if (m.index >= m.items.size()) {
        if (m.resolved.empty()) {
            migrateDone({}, m.lastError.empty() ? "no_workspaces" : m.lastError);
            return;
        }
        m.deriver = std::make_unique<slack::TokenDeriver>(_client);
        const uint64_t gen = m.gen;
        m.deriver->run(
            m.cookie,
            std::move(m.resolved),
            [this, gen](std::vector<slack::Credentials> valid, std::string error) {
                if (!_migration || _migration->gen != gen)
                    return;
                std::unique_ptr<slack::TokenDeriver> deriver =
                    std::move(_migration->deriver);
                releaseLater(deriver);
                migrateDone(std::move(valid), error);
            }
        );
        return;
    }
    const slack::Credentials item = m.items[m.index];
    const uint64_t          gen   = m.gen;
    // team.info with the workspace's current token gives its domain.
    m.req                         = slack::apiCall(
        _client,
        {item.token, {}},
        "team.info",
        {},
        [this, item, gen](const json::Document &doc, const std::string &err) {
            if (!_migration || _migration->gen != gen)
                return;
            Migration &mm = *_migration;
            mm.req        = 0;
            if (err.empty()) {
                const std::string_view domain = doc.root()["team"]["domain"].str();
                if (!domain.empty()) {
                    slack::TeamSession t;
                    t.workspaceUrl = str::concat({"https://", domain, ".slack.com"});
                    t.teamId       = item.teamId;
                    t.teamName     = item.teamName;
                    t.iconUrl      = item.iconUrl;
                    mm.resolved.push_back(std::move(t));
                } else {
                    mm.lastError = "no_domain";
                }
            } else {
                mm.lastError = err;
            }
            ++mm.index;
            migrateNext();
        }
    );
}

void Accounts::migrateDone(std::vector<slack::Credentials> converted, const std::string &error) {
    std::unique_ptr<Migration> m = std::move(_migration);
    if (converted.empty()) {
        showMessage(
            _win,
            tr("Convert to session"),
            i18n::arg(tr("Couldn't convert your workspaces: %1"), error)
        );
        return;
    }
    const auto oldAuth = [&m](const std::string &key) -> const std::string * {
        if (!m)
            return nullptr;
        for (const auto &s : m->snapshots)
            if (s.first == key)
                return &s.second;
        return nullptr;
    };
    // Skip targets removed or changed during the conversion (signed out,
    // already converted to a session, re-signed-in).
    std::vector<std::string> convertedKeys;
    for (const auto &c : converted) {
        auth::WorkspaceRecord rec = slack::toRecord(c);
        const std::string     key = rec.key();
        const auto           *cur = _store.find(key);
        if (const std::string *old = oldAuth(key)) {
            if (!cur || !slack::fromRecord(*cur).cookie.empty() || cur->auth != *old)
                continue;
        } else if (cur) {
            continue; // appeared meanwhile: don't overwrite it
        }
        _store.save(std::move(rec));
        convertedKeys.push_back(key);
    }
    if (convertedKeys.empty())
        return; // all targets went away meanwhile: don't flip the connection mode
    if (!_settings.slackSession) {
        _settings.slackSession = true;
        if (_saveSettings)
            _saveSettings();
    }
    // Each converted workspace still running starts over in session mode on
    // its new credentials; the user's current active workspace is untouched.
    for (const std::string &k : convertedKeys)
        if (find(k))
            restart(k);
}

void Accounts::refreshRail() {
    plat::App                    &pa = _ctx.app.platform();
    std::vector<Shell::Workspace> list;
    for (const auth::WorkspaceRecord &r : _store.all()) {
        if (!knownService(r.service))
            continue; // Keep persisted Claude/unknown workspaces without showing or deleting them.
        Shell::Workspace w;
        w.key   = r.key();
        w.id    = r.id;
        w.name  = r.displayName;
        w.muted = r.muted;
        if (const std::string cached = iconCachePath(pa, r.iconUrl);
            !cached.empty() && file::exists(cached))
            w.icon = cached; // downloaded while it was open
        list.push_back(std::move(w));
    }
    _shell.setWorkspaces(std::move(list), _activeKey);
}

void Accounts::switchTo(const std::string &key) {
    if (key != _activeKey && _store.find(key) && knownService(_store.find(key)->service)) {
        activate(key);
    }
}

void Accounts::reorder(const std::vector<std::string> &keys) {
    _store.setOrder(keys);
    refreshRail();
}

void Accounts::setMuted(const std::string &key, bool muted) {
    const std::string k = key.empty() ? _activeKey : key;
    if (!_store.find(k))
        return;
    _store.setMuted(k, muted);
    if (Running *r = find(k))
        r->store.workspaceMuted = muted;
    refreshRail();
}

// The workspace stops, its record, custom icon,
// cache and drafts go; the open one hands the screens to the next.
void Accounts::signOut(const std::string &key) {
    const std::string            k   = key.empty() ? _activeKey : key;
    const auth::WorkspaceRecord *rec = k.empty() ? nullptr : _store.find(k);
    if (!rec)
        return;
    const bool open = k == _activeKey;
    removeCustomWorkspaceIcon(_ctx.app.platform(), rec->id);
    if (Running *r = find(k))
        drop(r, false);
    else
        _shell.detachWorkspace(k, false); // never attached: still clear its notification routes
    cache::WorkspaceCache::remove(_ctx.app.platform(), k); // its drafts go with it
    _shell.purgeHistory(k);
    _shell.forgetSidebarPrefs(k);
#ifdef MSGA_MULTIBACKEND
    // The account's last team on its server: the DMs' shared prefs go too.
    if (rec->service == kMattermostServiceName) {
        const std::string scope = mattermost::directScope(mattermost::fromRecord(*rec));
        if (std::none_of(_store.all().begin(), _store.all().end(), [&](const auto &r) {
                return r.key() != k && r.service == kMattermostServiceName &&
                       mattermost::directScope(mattermost::fromRecord(r)) == scope;
            }))
            _shell.forgetSidebarPrefs(scope);
    }
#endif
    _store.remove(k);
    std::erase(_pending, k);
    if (open) {
        if (const std::string next = selectedWorkspace(_store); !next.empty())
            activate(next);
        else
            refreshRail();
    } else {
        refreshRail();
    }
    resolveSignin();
}

void Accounts::signOut() {
    signOut(std::string());
}

} // namespace shell
