// The keyboard (app/screens/shell/shortcuts.h), driven
// through plat's TestHooks key injection on the headless backend: the table
// itself, every window-scope shortcut, the composer's formatting and send
// keys, and bindings that must not exist.
#include "app/fake/fake_backend.h"
#include "base/file.h"
#include "support/test.h"
#include "base/time.h"
#include "plat/testing.h"
#include "base/utf8.h"
#include "screens/common/message_text.h"
#include "screens/settings/settings_dialog.h"
#include "ui/controls.h"
#include "ui/widgets.h"
#include "screens/shell/activity_page.h"
#include "screens/shell/composer.h"
#include "screens/shell/context_menus.h"
#include "screens/shell/files_page.h"
#include "screens/shell/header.h"
#include "screens/shell/quick_switcher.h"
#include "screens/shell/shell.h"
#include "screens/shell/threads_page.h"
#include "screens/shell/shortcuts.h"

#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/emoji_picker.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#endif

#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>

using namespace model;
using shell::shortcuts::Id;
using K = plat::Key;

namespace {

ui::App &app() {
    static std::unique_ptr<ui::App> a = [] {
        std::string err;
        auto        p = ui::App::create(&err);
        if (!p)
            std::fprintf(stderr, "ui::App::create: %s\n", err.c_str());
        return p;
    }();
    return *a;
}

plat::TestHooks &hooks() {
    return *app().platform().testHooks();
}

void pump(int n = 10) {
    for (int i = 0; i < n; ++i)
        app().pump(2);
}

template <class F>
bool until(F done, int ms = 3000) {
    const double end = app().nowMs() + ms;
    while (!done()) {
        if (app().nowMs() > end)
            return false;
        app().pump(2);
    }
    return true;
}

void typeInto(ui::Window &w, const char *text) {
    plat::Event te;
    te.type   = plat::EventType::TextInput;
    te.window = &w.native();
    te.text   = text;
    w.handle(te);
    pump(2);
}

void press(ui::Window &w, plat::Key k) {
    app().platform().testHooks()->injectKey(w.native(), k, true);
    app().platform().testHooks()->injectKey(w.native(), k, false);
    pump(2);
}

ui::View *findButton(ui::View *v, std::string_view name) {
    if (v->accessibleName() == name && v->role() == ui::Role::Button)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findButton(v->child(i), name))
            return f;
    return nullptr;
}

ui::View *findNamed(ui::View *v, std::string_view name) {
    if (v->accessibleName() == name)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findNamed(v->child(i), name))
            return f;
    return nullptr;
}

// Tab (Window::focusNext) until focus lands on target; false when target is
// not in the focus order (hidden, disabled or not focusable).
bool tabTo(ui::Window &w, ui::View *target) {
    if (w.focusView() == target)
        return true;
    ui::View *first = nullptr;
    for (int i = 0; i < 1000; ++i) {
        w.focusNext(false);
        ui::View *f = w.focusView();
        if (!f)
            return false;
        if (f == target)
            return true;
        if (!first) {
            first = f;
        } else if (f == first) {
            return false; // wrapped round without it
        }
    }
    return false;
}

struct SearchBackend : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;

    struct Pending {
        std::string query, cursor;
        model::Backend::SearchPageDone done;
        model::ConvRef onlyIn = model::kNoConv;
    };
    bool deferSearch = false;
    std::vector<Pending> pending;
    bool deferDm = false;
    std::function<void(ConvRef)> pendingDm;
    bool deferJoin = false;
    prim::Fn<void(ConvRef, const std::string &)> pendingJoin;
    bool deferDmGroup = false;
    prim::Fn<void(ConvRef)> pendingDmGroup;
    bool deferLoadMessage = false;
    prim::Fn<void(bool, model::Message)> pendingLoadMessage;
    bool deferCreate = false;
    prim::Fn<void(ConvRef, const std::string &)> pendingCreate;
    int joinCalls    = 0;
    int dmCalls      = 0;
    int dmGroupCalls = 0;
    int createCalls  = 0;

    void openDm(UserRef user, prim::Fn<void(ConvRef)> done) override {
        ++dmCalls;
        if (deferDm)
            pendingDm = std::move(done);
        else
            fake::FakeBackend::openDm(user, std::move(done));
    }
    void openDmGroup(const std::vector<UserRef> &users, prim::Fn<void(ConvRef)> done) override {
        ++dmGroupCalls;
        if (deferDmGroup)
            pendingDmGroup = std::move(done);
        else
            fake::FakeBackend::openDmGroup(users, std::move(done));
    }
    void joinChannel(model::ConvRef c, model::Backend::ConvDone done) override {
        ++joinCalls;
        if (deferJoin)
            pendingJoin = std::move(done);
        else
            fake::FakeBackend::joinChannel(c, std::move(done));
    }
    void createChannel(std::string name, bool isPrivate, model::Backend::ConvDone done) override {
        ++createCalls;
        if (deferCreate)
            pendingCreate = std::move(done);
        else
            fake::FakeBackend::createChannel(std::move(name), isPrivate, std::move(done));
    }
    void loadMessage(model::ConvRef c, model::Ts ts, model::Backend::MessageDone done) override {
        if (deferLoadMessage)
            pendingLoadMessage = std::move(done);
        else
            fake::FakeBackend::loadMessage(c, ts, std::move(done));
    }
    prim::Fn<void(ActivityFilter, bool, std::string, ActivityDone)> onLoadActivity;
    void loadActivity(
        ActivityFilter filter, bool unreadOnly, std::string cursor, ActivityDone done
    ) override {
        if (onLoadActivity) {
            onLoadActivity(filter, unreadOnly, std::move(cursor), std::move(done));
            return;
        }
        fake::FakeBackend::loadActivity(filter, unreadOnly, std::move(cursor), std::move(done));
    }
    prim::Fn<void(std::string, ThreadsViewDone)> onLoadThreadsView;
    void loadThreadsView(std::string cursor, ThreadsViewDone done) override {
        if (onLoadThreadsView) {
            onLoadThreadsView(std::move(cursor), std::move(done));
            return;
        }
        fake::FakeBackend::loadThreadsView(std::move(cursor), std::move(done));
    }

    void searchPage(std::string query, std::string cursor,
                    model::Backend::SearchPageDone done,
                    model::ConvRef onlyIn = model::kNoConv) override {
        if (!deferSearch) {
            fake::FakeBackend::searchPage(
                std::move(query), std::move(cursor), std::move(done), onlyIn
            );
            return;
        }
        pending.push_back({std::move(query), std::move(cursor), std::move(done), onlyIn});
    }

    void respond(size_t index, model::Backend::SearchPage page) {
        auto done = std::move(pending.at(index).done);
        if (done) done(std::move(page));
    }
};

struct Harness {
    Store     store;
    SearchBackend backend{store, app().platform()};
#ifdef MSGA_HAVE_MESSAGES
    screens::ImageCache images{app().platform()};
    screens::Context    ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
#else
    alignas(16) char noCache[16]{};
    screens::Context ctx{
        app(), store, backend, *reinterpret_cast<screens::ImageCache *>(noCache), {}, {}, {}, {}, {}
    };
#endif
    shell::Settings               settings;
    std::unique_ptr<ui::Window>   win;
    std::unique_ptr<shell::Shell> sh;
    int                           closeRequests = 0;

    explicit Harness(int fontSize = 1) {
        settings.fontSize = fontSize;
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        // By the clock: pump() returns early on every post from a worker
        // thread, so a count of pumps can run out before the connect.
        const int64_t end = base::monotonicMs() + 10000;
        while (!done && base::monotonicMs() < end)
            app().pump(5);
        plat::WindowDesc d;
        d.size                = {1200, 800};
        d.decorations         = plat::Decorations::Custom;
        win                   = std::make_unique<ui::Window>(d);
        win->onCloseRequested = [this] { ++closeRequests; };
        sh                    = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        sh->open(store.findConversation("C0DESIGN"));
        pump();
    }
    ~Harness() {
        shell::shortcuts::setCtrlEnterSends(false);
        app().setUserTextScale(1); // the App outlives every case
    }
    ConvRef conv(const char *id) const { return store.findConversation(id); }

    // A key with portable modifiers (shortcuts::Ctrl = the primary key).
    void chord(uint8_t mods, K k) { chordIn(*win, mods, k); }
    void chordIn(ui::Window &w, uint8_t mods, K k) {
        const K       ctrl   = plat::primaryMod() == plat::ModSuper ? K::SuperLeft : K::ControlLeft;
        const K       held[] = {ctrl, K::AltLeft, K::ShiftLeft};
        const uint8_t bit[]  = {
            shell::shortcuts::Ctrl, shell::shortcuts::Alt, shell::shortcuts::Shift
        };
        for (int i = 0; i < 3; ++i)
            if (mods & bit[i])
                hooks().injectKey(w.native(), held[i], true);
        hooks().injectKey(w.native(), k, true);
        hooks().injectKey(w.native(), k, false);
        for (int i = 3; i-- > 0;)
            if (mods & bit[i])
                hooks().injectKey(w.native(), held[i], false);
        pump(10);
    }
    void             key(K k) { chord(0, k); }
    shell::Composer &composer() { return sh->composer(); }
    ui::TextEdit    &edit() { return sh->composer().edit(); }
};

constexpr uint8_t kCtrl = shell::shortcuts::Ctrl, kShift = shell::shortcuts::Shift,
                  kAlt = shell::shortcuts::Alt;

} // namespace

// ── The table ───────────────────────────────────────────────────────────────

TEST("shortcuts: one row per action, the help panel's rows in order") {
    using namespace shell::shortcuts;
    REQUIRE(tableSize() == size_t(Id::Count));
    for (size_t i = 0; i < size_t(Id::Count); ++i)
        CHECK(def(Id(i)).id == Id(i));
    const char *help[] = {
        "Open settings",
        "Search",
        "Previous channel or DM",
        "Next channel or DM",
        "Threads",
        "Close right panel",
        "Save for later",        "Send message",
        "New line in message",
        "Edit last message",
        "Bold",
        "Italic",
        "Strikethrough",
        "Inline code",
        "Insert link",
        "Attach file",
        "Emoji picker",
        "Cancel / exit edit",
        "Undo send",
        "Previous unread conversation",
        "Next unread conversation",
        "Jump to first unread message",
    };
    size_t n = 0;
    for (size_t i = 0; i < tableSize(); ++i)
        if (table()[i].inHelp) {
            REQUIRE(n < std::size(help));
            CHECK_STR(table()[i].label, help[n]);
            ++n;
        }
    CHECK(n == std::size(help));
}

TEST("shortcuts: no two window-scope bindings share a key") {
    using namespace shell::shortcuts;
    std::vector<Keys> seen;
    for (size_t i = 0; i < tableSize(); ++i) {
        if (table()[i].scope != Scope::Window)
            continue;
        Keys         b[2];
        const size_t n = bindings(table()[i].id, b);
        CHECK(n >= 1);
        for (size_t j = 0; j < n; ++j) {
            for (const Keys &s : seen)
                CHECK_FALSE(s.key == b[j].key && s.mods == b[j].mods);
            seen.push_back(b[j]);
        }
    }
}

TEST("shortcuts: tooltips and chips spell the keys per platform") {
    using namespace shell::shortcuts;
#ifdef __APPLE__
    CHECK_STR(
        tip("Bold", Id::Bold),
        "Bold (\xE2\x8C\x98"
        "B)"
    );
#else
    CHECK_STR(tip("Bold", Id::Bold), "Bold (Ctrl+B)");
    CHECK_STR(nativeKeys(Id::CodeBlock), "Ctrl+Alt+Shift+C");
    CHECK_STR(nativeKeys(Id::EmojiPicker), "Ctrl+Shift+\\");
    CHECK_STR(nativeKeys(Id::OpenSettings), "Ctrl+,");
    CHECK_STR(nativeKeys(Id::SearchMessages), "Ctrl+F");
#endif
    CHECK_STR(nativeKeys(Id::EditLastMessage), "\xE2\x86\x91");
    CHECK_STR(nativeKeys(Id::CancelOrExitEdit), "Esc");
    CHECK_STR(nativeKeys(Id::SendMessage), "Enter");
    // The Ctrl+Enter option swaps send and newline.
    setCtrlEnterSends(true);
    const auto chips = keyChips(Id::SendMessage);
    REQUIRE(chips.size() == 2);
    CHECK_STR(chips[1], "Enter");
    CHECK_STR(keyChips(Id::NewLine)[0], "Enter");
    setCtrlEnterSends(false);
    CHECK(keyChips(Id::NewLine).size() == 2); // Shift + Enter
    // Close is the platform's own close key set, which differs per platform.
    Keys         b[2];
    const size_t n = bindings(Id::CloseFrontmost, b);
#if defined(_WIN32)
    CHECK(n == 2 && b[0].key == K::F4 && b[1].key == K::W);
#elif defined(__APPLE__)
    CHECK(n == 2 && b[0].key == K::W && b[1].key == K::F4);
#else
    CHECK(n == 1 && b[0].key == K::W && b[0].mods == Ctrl);
#endif
}

// ── Window scope ────────────────────────────────────────────────────────────

TEST("shortcuts: Ctrl+K opens the switcher once, Enter opens the pick, Ctrl+W closes it") {
    Harness h;
    REQUIRE(h.edit().focused()); // the composer holds focus
    h.chord(kCtrl, K::K);
    auto *sw = h.sh->quickSwitcher();
    REQUIRE(sw != nullptr);
    CHECK(h.win->topPopup() == sw);
    h.chord(kCtrl, K::K); // not over itself
    CHECK(h.sh->quickSwitcher() == sw);
    // Ctrl+B in its field is no formatting key.
    h.chord(kCtrl, K::B);
    CHECK_FALSE(sw->field().formatActive(ui::TextEdit::Bold));
    h.chord(0, K::E); // headless types US text for letters
    h.chord(0, K::N);
    h.chord(0, K::G);
    REQUIRE(!sw->results().empty());
    const ConvRef want = sw->results()[0];
    h.chord(kShift, K::Enter); // any modifiers
    pump();
    CHECK(h.sh->current() == want);
    CHECK(h.sh->quickSwitcher() == nullptr);

    h.chord(kCtrl, K::K);
    REQUIRE(h.sh->quickSwitcher() != nullptr);
    h.chord(kCtrl, K::W);
    pump();
    CHECK(h.sh->quickSwitcher() == nullptr);
    CHECK(h.closeRequests == 0); // the dialog went, not the window
}

TEST("switcher: after the wheel scrolls its results, Down still moves the pick") {
    Harness h;
    // The list must overflow its viewport for a wheel to scroll it: the fixture's
    // conversations alone fit.
    for (int i = 0; i < 24; ++i) {
        model::Conversation c;
        c.id   = "C0SCROLL" + std::to_string(i);
        c.name = "scroll-" + std::to_string(i);
        c.kind = model::ConvKind::Channel;
        h.store.addConversation(std::move(c));
    }
    h.chord(kCtrl, K::K);
    auto *sw = h.sh->quickSwitcher();
    REQUIRE(sw != nullptr);
    pump();
    REQUIRE(sw->results().size() > 2);
    const ui::RectF  r  = sw->windowRect();
    const ui::PointF at = {r.x + r.w / 2, r.y + r.h / 2};
    ui::View        *v  = h.win->viewAt(at);
    while (v && v->role() != ui::Role::List)
        v = v->parent();
    REQUIRE(v != nullptr);
    auto &list = *static_cast<ui::ScrollArea *>(v);
    REQUIRE(list.canScroll());
    hooks().injectPointerMove(h.win->native(), {at.x, at.y});
    hooks().injectScroll(h.win->native(), 0, 1);
    for (int i = 0; i < 100 && list.scrollOffset() < 4; ++i)
        app().pump(8);
    list.stopScrolling();
    REQUIRE(list.scrollOffset() >= 4);
    REQUIRE(sw->field().focused());
    h.key(K::Down);
    const ConvRef want = sw->results()[1];
    h.key(K::Enter);
    pump();
    CHECK(h.sh->current() == want);
}

TEST("switcher: PageUp/PageDown scroll its overflowing results") {
    Harness h;
    for (int i = 0; i < 24; ++i) {
        model::Conversation c;
        c.id   = "C0PAGE" + std::to_string(i);
        c.name = "page-" + std::to_string(i);
        c.kind = model::ConvKind::Channel;
        h.store.addConversation(std::move(c));
    }
    h.chord(kCtrl, K::K);
    auto *sw = h.sh->quickSwitcher();
    REQUIRE(sw != nullptr);
    pump();
    const ui::RectF  r  = sw->windowRect();
    const ui::PointF at = {r.x + r.w / 2, r.y + r.h / 2};
    ui::View        *v  = h.win->viewAt(at);
    while (v && v->role() != ui::Role::List)
        v = v->parent();
    REQUIRE(v != nullptr);
    auto &list = *static_cast<ui::ScrollArea *>(v);
    REQUIRE(list.canScroll());
    REQUIRE(sw->field().focused());
    const float start = list.scrollOffset();
    h.key(K::PageDown);
    for (int i = 0; i < 100 && list.scrollOffset() <= start + 1; ++i)
        app().pump(8);
    list.stopScrolling();
    const float after = list.scrollOffset();
    REQUIRE(after > start + 1);
    CHECK(sw->field().focused());
    CHECK_STR(sw->field().text(), "");
    h.key(K::PageUp);
    for (int i = 0; i < 100 && list.scrollOffset() >= after - 1; ++i)
        app().pump(8);
    list.stopScrolling();
    CHECK(list.scrollOffset() < after - 1);
    CHECK(sw->field().focused());
    CHECK_STR(sw->field().text(), "");
}

TEST("shortcuts: Settings in a window of its own leaves the main one in use") {
    Harness h;
    h.sh->settingsInWindow = true;
    h.chord(kCtrl, K::Comma);
    settings::SettingsDialog *d = h.sh->settingsDialog();
    REQUIRE(d != nullptr);
    ui::Window *sw = h.sh->settingsWindow();
    REQUIRE(sw != nullptr);
    CHECK(sw != h.win.get());
    CHECK(sw->topPopup() == d);
    CHECK(h.win->topPopup() == nullptr); // nothing over the main window
    // The panel is the whole window: no backdrop, no margin.
    const ui::SizeF size = settings::SettingsDialog::panelSize();
    CHECK(sw->size().w == size.w);
    CHECK(sw->size().h == size.h);
    CHECK(d->panel()->frame().x == 0);
    CHECK(d->panel()->frame().y == 0);
    CHECK(d->panel()->frame().w == size.w);
    CHECK(d->panel()->frame().h == size.h);
    h.chord(kCtrl, K::Comma); // already open: the same one
    CHECK(h.sh->settingsDialog() == d);
    CHECK(h.sh->settingsWindow() == sw);

    // The main window's Ctrl+W closes the main window, not Settings.
    h.chord(kCtrl, K::W);
    CHECK(h.closeRequests == 1);
    CHECK(h.sh->settingsDialog() == d);
    // Settings' own Ctrl+W closes it, and its window goes too.
    h.chordIn(*sw, kCtrl, K::W);
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.sh->settingsWindow() == nullptr);

    // Its close button and Escape do the same.
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsWindow() != nullptr);
    h.sh->settingsWindow()->onCloseRequested();
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.sh->settingsWindow() == nullptr);
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsWindow() != nullptr);
    h.chordIn(*h.sh->settingsWindow(), 0, K::Escape);
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.sh->settingsWindow() == nullptr);

    // Closing the shell with Settings open takes its window along.
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsWindow() != nullptr);
    h.sh.reset();
    pump();
}

TEST("shell: releases window and context callbacks on destruction") {
    Harness   h;
    bool      foreignShortcutCalled = false;
    const int foreignShortcut =
        h.win->addShortcut(K::F12, 0, [&] { foreignShortcutCalled = true; });
    h.sh.reset();

    CHECK_FALSE(h.ctx.openConversation);
    CHECK_FALSE(h.ctx.openThread);
    CHECK_FALSE(h.ctx.closeThread);
    CHECK_FALSE(h.ctx.openProfile);
    CHECK_FALSE(h.ctx.openUrl);
    CHECK_FALSE(h.ctx.openMessage);
    CHECK_FALSE(h.ctx.profileHover);
    CHECK_FALSE(h.ctx.messageUser);
    CHECK_FALSE(h.ctx.forwardMessage);
    CHECK_FALSE(h.ctx.attachFiles);
    CHECK_FALSE(h.ctx.quickReactions);
    CHECK_FALSE(h.ctx.openCanvas);
    CHECK_FALSE(h.ctx.openAiSettings);
    CHECK(h.ctx.window == nullptr);
    CHECK_FALSE(h.ctx.backend.onError);
    CHECK_FALSE(h.win->keyFilter);
    CHECK_FALSE(h.win->inputFilter);
    CHECK_FALSE(h.win->onEvent);
    CHECK(bool(h.win->onCloseRequested)); // owned by the caller, not Shell

    // Exercise the former Shell-owned shortcut, input filter and native hit test
    // while the Window itself is still alive.
    h.chord(kCtrl, K::Comma);
    hooks().injectPointerMove(h.win->native(), {8, 8});
    hooks().injectButton(h.win->native(), plat::Button::Left, true);
    hooks().injectButton(h.win->native(), plat::Button::Left, false);
    pump();
    h.chord(0, K::F12);
    CHECK(foreignShortcutCalled);
    h.win->removeShortcut(foreignShortcut);
}

TEST("shell: teardown during shortcut dispatch leaves the window reusable") {
    Harness   h;
    const int teardown = h.win->addShortcut(K::F12, 0, [&] { h.sh.reset(); });
    h.chord(0, K::F12);
    CHECK_FALSE(h.sh);
    CHECK_FALSE(h.win->onEvent);
    h.win->removeShortcut(teardown);

    h.sh = std::make_unique<shell::Shell>(h.ctx, *h.win, h.settings, std::string());
    h.chord(kCtrl, K::Comma);
    CHECK(h.sh->settingsDialog() != nullptr);
}

TEST("shortcuts: Ctrl+, opens Settings, Ctrl+W closes it, then the window") {
    Harness h;
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsDialog() != nullptr);
    h.chord(kCtrl, K::Comma); // already open: nothing new
    h.chord(kCtrl, K::W);
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.closeRequests == 0);
    h.chord(kCtrl, K::W);
    CHECK(h.closeRequests == 1); // nothing open: the window's close (hide to tray)
}

TEST("shortcuts: Cmd/Ctrl+1..9 switch by workspace order; dialogs block them") {
    Harness           h;
    const std::string first = "slack:T0LUMEN", second = "slack:T0OTHER";
    const auto        setOrder = [&](bool reversed) {
        h.sh->setWorkspaces(
            reversed ? std::vector<shell::Shell::Workspace>{
                           {second, "T0OTHER", "Other Studio", "", false},
                           {first, "T0LUMEN", "Lumen Studio", "", false}}
                     : std::vector<shell::Shell::Workspace>{
                           {first, "T0LUMEN", "Lumen Studio", "", false},
                           {second, "T0OTHER", "Other Studio", "", false}},
            first
        );
        pump();
    };
    std::vector<std::string> switched;
    h.sh->onSwitchWorkspace = [&](const std::string &k) { switched.push_back(k); };

    setOrder(false);
    // The active one, and a digit past the rail: nothing.
    h.chord(kCtrl, K::Num1);
    CHECK(switched.empty());
    h.chord(kCtrl, K::Num2);
    REQUIRE(switched.size() == 1);
    CHECK_STR(switched[0], second);
    h.chord(kCtrl, K::Num3);
    CHECK(switched.size() == 1);

    // The digits follow the workspace order, not the active key.
    setOrder(true);
    switched.clear();
    h.chord(kCtrl, K::Num1);
    REQUIRE(switched.size() == 1);
    CHECK_STR(switched[0], second);
    h.chord(kCtrl, K::Num2); // first is active now
    CHECK(switched.size() == 1);

    // Not over the quick switcher, nor under Settings.
    switched.clear();
    h.sh->showQuickSwitcher();
    pump();
    REQUIRE(h.sh->quickSwitcher());
    h.chord(kCtrl, K::Num1);
    CHECK(switched.empty());
    h.sh->quickSwitcher()->close();
    pump();
    h.sh->openSettings();
    pump();
    REQUIRE(h.sh->settingsDialog());
    h.chord(kCtrl, K::Num1);
    CHECK(switched.empty());
    h.chord(kCtrl, K::W); // close Settings
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    h.chord(kCtrl, K::Num1);
    REQUIRE(switched.size() == 1);
    CHECK_STR(switched[0], second);
}

TEST("shortcuts: Ctrl+F uses the same message-first popup as Ctrl+K") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    h.edit().insertText("draft");
    h.chord(kCtrl, K::F);
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search != nullptr);
    CHECK(h.win->topPopup() == search);
    CHECK(search->field().focused());
    CHECK(search->scope() == design);
    CHECK_STR(h.edit().text(), "draft"); // never modify the composer draft

    h.chord(kCtrl, K::K); // no nested search popup
    CHECK(h.sh->quickSwitcher() == search);
    search->field().setText("proposal b");
    for (int i = 0; i < 1000 && search->messageResults().empty(); ++i)
        pump(5);
    REQUIRE(!search->messageResults().empty());
    CHECK(search->messageResults()[0].hit.conv == design);
    search->choose(0);
    pump();
    CHECK(h.sh->current() == design);
    CHECK(h.sh->quickSwitcher() == nullptr);
    // The legacy channel-header search button is an alias as well.
    h.sh->header().search()->onClick();
    pump();
    CHECK(h.sh->quickSwitcher() != nullptr);
}

TEST("search: section headings do not consume keyboard selection") {
    Harness h;
    h.sh->showQuickSwitcher();
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search != nullptr);
    REQUIRE(!search->results().empty());
    const ConvRef first = search->results().front();
    h.chord(0, K::Enter);
    pump();
    CHECK(h.sh->current() == first);
    CHECK(h.sh->quickSwitcher() == nullptr);
}

TEST("search: a result's labels") {
    Harness             h;
    const model::Store &st = h.store;
    CHECK_STR(shell::searchConvLabel(st, h.conv("C0DESIGN")), "#design");
    CHECK_STR(shell::searchConvLabel(st, h.conv("D0MIRA")), st.displayName(h.conv("D0MIRA")));
    CHECK_STR(shell::searchConvLabel(st, model::kNoConv), "Unknown channel");
    const std::string mira(st.user(st.findUser("U0MIRA")).label());
    CHECK_STR(
        shell::searchPreview(st, "ping <@U0MIRA>\nand <@U9NOBODY> *now*"),
        "ping @" + mira + " and @U9NOBODY now"
    );
    CHECK(utf8::countCodePoints(shell::searchPreview(st, std::string(300, 'x'))) == 180);
}

TEST("search: a person's DM can finish after the picker closes, but not after Shell dies") {
    for (bool destroyShell : {false, true}) {
        Harness h;
        h.backend.deferDm = true;
        User person;
        person.id   = "U_NEW_PERSON";
        person.name = "new-person";
        h.store.addUser(std::move(person));
        h.sh->showQuickSwitcher();
        auto *search = h.sh->quickSwitcher();
        REQUIRE(search);
        search->field().setText("new-person");
        REQUIRE(search->results().empty()); // The pick is a person, not an existing DM.
        search->choose(0);
        pump();
        REQUIRE(h.backend.pendingDm);
        CHECK(h.sh->quickSwitcher() == nullptr);
        if (destroyShell)
            h.sh.reset();
        auto done = std::move(h.backend.pendingDm);
        done(h.conv("D0MIRA"));
        pump();
        if (!destroyShell)
            CHECK(h.sh->current() == h.conv("D0MIRA"));
    }
}

TEST("shell: a delayed DM result cannot navigate another workspace") {
    Store otherStore;
    Conversation other;
    other.id   = "C_OTHER";
    other.name = "other";
    const ConvRef destination = otherStore.addConversation(std::move(other));
    Harness h;
    h.backend.deferDm = true;
    h.ctx.messageUser(h.store.findUser("U0MIRA"));
    REQUIRE(h.backend.pendingDm);
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    REQUIRE(h.sh->current() == kNoConv);
    auto done = std::move(h.backend.pendingDm);
    done(destination); // A valid index in both stores is not a cross-workspace identity.
    CHECK(h.sh->current() == kNoConv);
    h.ctx.store.setTarget(h.store);
}

TEST("shell: a delayed join for a message cannot navigate another workspace") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    const ConvRef random = h.conv("C0RANDOM");
    const Ts      msgTs  = h.store.conversation(random).latest;
    h.store.updateConversation(random, [](Conversation &c) { c.member = false; });
    h.backend.deferJoin = true;
    h.ctx.openMessage(random, msgTs, 0);
    REQUIRE(bool(h.backend.pendingJoin));
    auto first = std::move(h.backend.pendingJoin);
    h.backend.pendingJoin = {};
    h.ctx.openMessage(random, msgTs + 1, 0);
    REQUIRE(bool(h.backend.pendingJoin));
    auto second = std::move(h.backend.pendingJoin);
    Store otherStore;
    for (ConvRef i = 0; i < h.store.conversationCount(); ++i) {
        Conversation c;
        c.id           = "X" + std::to_string(i);
        c.name         = c.id;
        c.member       = true;
        c.hasMoreBefore = false;
        otherStore.addConversation(std::move(c));
    }
    h.ctx.store.setTarget(otherStore);
    first(random, "");
    pump();
    CHECK(h.sh->current() == design);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    second(kNoConv, "channel_not_found");
    pump();
    CHECK(h.sh->current() == design);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.store.setTarget(h.store);
}

TEST("shell: a delayed join from find a channel cannot navigate another workspace") {
    Harness h;
    const ConvRef random = h.conv("C0RANDOM");
    h.store.updateConversation(random, [](Conversation &c) { c.member = false; });
    h.backend.deferJoin = true;
    h.sh->openJoining(random);
    REQUIRE(bool(h.backend.pendingJoin));
    auto first = std::move(h.backend.pendingJoin);
    h.backend.pendingJoin = {};
    h.sh->openJoining(random);
    REQUIRE(bool(h.backend.pendingJoin));
    auto second = std::move(h.backend.pendingJoin);
    Store otherStore;
    for (ConvRef i = 0; i < h.store.conversationCount(); ++i) {
        Conversation c;
        c.id           = "X" + std::to_string(i);
        c.name         = c.id;
        c.member       = true;
        c.hasMoreBefore = false;
        otherStore.addConversation(std::move(c));
    }
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    first(random, "");
    pump();
    CHECK(h.sh->current() == kNoConv);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    second(kNoConv, "channel_not_found");
    pump();
    CHECK(h.sh->current() == kNoConv);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.store.setTarget(h.store);
}

TEST("shell: an older join success cannot win over the latest choice that fails") {
    Harness h;
    const ConvRef a = h.conv("C0RANDOM");
    const ConvRef b = h.conv("C0ENG");
    REQUIRE(a != kNoConv && b != kNoConv);
    h.store.updateConversation(a, [](Conversation &c) { c.member = false; });
    h.store.updateConversation(b, [](Conversation &c) { c.member = false; });
    h.backend.deferJoin = true;
    h.sh->openJoining(a);
    REQUIRE(bool(h.backend.pendingJoin));
    auto first = std::move(h.backend.pendingJoin);
    h.backend.pendingJoin = {};
    h.sh->openJoining(b);
    REQUIRE(bool(h.backend.pendingJoin));
    auto second = std::move(h.backend.pendingJoin);
    h.backend.pendingJoin = {};
    first(a, "");
    pump();
    CHECK(h.sh->current() != a);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    second(kNoConv, "channel_not_found");
    pump();
    CHECK(h.sh->current() != a);
    CHECK(h.sh->errorBanner()->visible());
    CHECK_STR(h.sh->errorBanner()->text(), "channel_not_found");
}

TEST("shell: an older join failure does not show over the latest choice") {
    Harness h;
    const ConvRef a = h.conv("C0RANDOM");
    const ConvRef b = h.conv("C0ENG");
    REQUIRE(a != kNoConv && b != kNoConv);
    h.store.updateConversation(a, [](Conversation &c) { c.member = false; });
    h.store.updateConversation(b, [](Conversation &c) { c.member = false; });
    h.backend.deferJoin = true;
    h.sh->openJoining(a);
    REQUIRE(bool(h.backend.pendingJoin));
    auto first = std::move(h.backend.pendingJoin);
    h.backend.pendingJoin = {};
    h.sh->openJoining(b);
    REQUIRE(bool(h.backend.pendingJoin));
    auto second = std::move(h.backend.pendingJoin);
    h.backend.pendingJoin = {};
    first(kNoConv, "channel_not_found");
    pump();
    CHECK_FALSE(h.sh->errorBanner()->visible());
    CHECK(h.sh->current() != a);
    second(b, "");
    pump();
    CHECK(h.sh->current() == b);
    CHECK_FALSE(h.sh->errorBanner()->visible());
}

TEST("shell: a join started after switching workspaces still opens the new one") {
    Harness h;
    h.backend.deferJoin = true;
    Store otherStore;
    Conversation c;
    c.id            = "C_NEW";
    c.name          = "new";
    c.member        = false;
    c.hasMoreBefore = false;
    const ConvRef dest = otherStore.addConversation(std::move(c));
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    h.sh->openJoining(dest);
    REQUIRE(bool(h.backend.pendingJoin));
    auto done = std::move(h.backend.pendingJoin);
    done(dest, "");
    pump();
    CHECK(h.sh->current() == dest);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.store.setTarget(h.store);
}

TEST("shell: a delayed find-people DM cannot navigate another workspace") {
    Harness h;
    const ConvRef miraDm = h.conv("D0MIRA");
    h.backend.deferDm = true;
    h.sh->openBrowseDialog(1);
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    typeInto(*h.win, "mira");
    press(*h.win, K::Down);
    press(*h.win, K::Enter);
    pump();
    REQUIRE(bool(h.backend.pendingDm));
    auto done = std::move(h.backend.pendingDm);
    Store otherStore;
    for (ConvRef i = 0; i < h.store.conversationCount(); ++i) {
        Conversation c;
        c.id            = "X" + std::to_string(i);
        c.name          = c.id;
        c.member        = true;
        c.hasMoreBefore = false;
        otherStore.addConversation(std::move(c));
    }
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    done(miraDm);
    pump();
    CHECK(h.sh->current() == kNoConv);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.store.setTarget(h.store);
}

TEST("shell: a delayed message lookup cannot navigate another workspace") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    h.store.updateConversation(design, [](Conversation &c) { c.hasMoreBefore = false; });
    h.backend.deferLoadMessage = true;
    const Ts target = h.store.conversation(design).latest + 5000000;
    h.sh->jumpToMessage(design, target, 0);
    REQUIRE(bool(h.backend.pendingLoadMessage));
    auto done = std::move(h.backend.pendingLoadMessage);
    Store otherStore;
    for (ConvRef i = 0; i < h.store.conversationCount(); ++i) {
        Conversation c;
        c.id            = "X" + std::to_string(i);
        c.name          = c.id;
        c.member        = true;
        c.hasMoreBefore = false;
        otherStore.addConversation(std::move(c));
    }
    const ConvRef before = h.sh->current();
    h.ctx.store.setTarget(otherStore);
    Message m;
    m.ts   = target;
    m.user = h.store.me;
    m.text = "late lookup";
    done(true, std::move(m));
    pump();
    CHECK(h.sh->current() == before);
    CHECK_FALSE(h.sh->threadOpen());
    CHECK(otherStore.findMessage(design, target) == nullptr);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.store.setTarget(h.store);
}

TEST("shell: a failed message lookup after a workspace switch stays silent") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    h.store.updateConversation(design, [](Conversation &c) { c.hasMoreBefore = false; });
    h.backend.deferLoadMessage = true;
    h.sh->jumpToMessage(design, h.store.conversation(design).latest + 5000000, 0);
    REQUIRE(bool(h.backend.pendingLoadMessage));
    auto done = std::move(h.backend.pendingLoadMessage);
    Store otherStore;
    for (ConvRef i = 0; i < h.store.conversationCount(); ++i) {
        Conversation c;
        c.id            = "X" + std::to_string(i);
        c.name          = c.id;
        c.member        = true;
        c.hasMoreBefore = false;
        otherStore.addConversation(std::move(c));
    }
    const ConvRef before = h.sh->current();
    h.ctx.store.setTarget(otherStore);
    done(false, {});
    pump();
    CHECK(h.sh->current() == before);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.store.setTarget(h.store);
}

TEST("shell: a failed channel creation after a workspace switch stays silent") {
    Harness h;
    h.sh->openCreateChannel();
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    h.backend.deferCreate = true;
    typeInto(*h.win, "new-room");
    press(*h.win, K::Enter);
    pump();
    ui::View *dlg    = h.win->topPopup();
    ui::View *create = findButton(dlg, "Create");
    REQUIRE(create != nullptr);
    static_cast<ui::Clickable *>(create)->activate();
    pump();
    REQUIRE(bool(h.backend.pendingCreate));
    auto done = std::move(h.backend.pendingCreate);
    Store otherStore;
    Conversation c;
    c.id   = "X0";
    c.name = c.id;
    otherStore.addConversation(std::move(c));
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    done(kNoConv, "name_taken");
    pump();
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.store.setTarget(h.store);
}

TEST("shell: unrelated navigation does not cancel Find or Create dialog actions") {
    Harness h;
    // Find a channel: the row is picked after an unrelated navigation cancel.
    const ConvRef random = h.conv("C0RANDOM");
    h.store.updateConversation(random, [](Conversation &c) { c.member = false; });
    h.sh->openBrowseDialog(0);
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    typeInto(*h.win, "rand");
    h.sh->showTab(0);
    press(*h.win, K::Down);
    press(*h.win, K::Enter);
    pump(30);
    CHECK(h.win->topPopup() == nullptr);
    CHECK(h.store.conversation(random).member);
    CHECK(h.sh->current() == random);

    // Find people: the DM opens despite the same unrelated navigation.
    h.sh->openBrowseDialog(1);
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    typeInto(*h.win, "jonas");
    h.sh->showTab(0);
    press(*h.win, K::Down);
    press(*h.win, K::Enter);
    pump(30);
    CHECK(h.sh->current() == h.conv("D0JONAS"));

    // Create a channel.
    h.sh->openCreateChannel();
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    h.sh->showTab(0);
    typeInto(*h.win, "new-room");
    press(*h.win, K::Enter);
    pump();
    ui::View *create = findButton(h.win->topPopup(), "Create");
    REQUIRE(create != nullptr);
    static_cast<ui::Clickable *>(create)->activate();
    pump(30);
    bool made = false;
    for (ConvRef c = 0; c < h.store.conversationCount(); ++c)
        made = made || h.store.conversation(c).name == "new-room";
    CHECK(made);
}

TEST("shell: choosing a find-channel row after a workspace switch does not join the new workspace") {
    Harness h;
    const ConvRef random = h.conv("C0RANDOM");
    h.store.updateConversation(random, [](Conversation &c) { c.member = false; });
    h.sh->openBrowseDialog(0);
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    typeInto(*h.win, "rand");
    Store otherStore;
    Conversation c;
    c.id            = "C0RANDOM";
    c.name          = "random";
    c.member        = false;
    c.hasMoreBefore = false;
    otherStore.addConversation(std::move(c));
    SearchBackend otherBackend{otherStore, app().platform()};
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    h.ctx.backend.setTarget(otherBackend);
    REQUIRE(h.win->topPopup() != nullptr);
    press(*h.win, K::Down);
    press(*h.win, K::Enter);
    pump();
    CHECK(otherBackend.joinCalls == 0);
    CHECK(h.sh->current() == kNoConv);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.backend.setTarget(h.backend);
    h.ctx.store.setTarget(h.store);
}

TEST("shell: choosing a find-people row after a workspace switch does not open a DM in the new workspace") {
    Harness h;
    h.sh->openBrowseDialog(1);
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    typeInto(*h.win, "mira");
    Store otherStore;
    User  mira;
    mira.id          = "U0MIRA";
    mira.name        = "mira";
    mira.displayName = "Mira Okafor";
    otherStore.addUser(std::move(mira));
    SearchBackend otherBackend{otherStore, app().platform()};
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    h.ctx.backend.setTarget(otherBackend);
    REQUIRE(h.win->topPopup() != nullptr);
    press(*h.win, K::Down);
    press(*h.win, K::Enter);
    pump();
    CHECK(otherBackend.dmCalls == 0);
    CHECK(h.sh->current() == kNoConv);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.backend.setTarget(h.backend);
    h.ctx.store.setTarget(h.store);
}

TEST("shell: a group DM chosen after a workspace switch does not reach the new workspace") {
    Harness h;
    h.sh->openBrowseDialog(1);
    pump();
    ui::View *finder = h.win->topPopup();
    REQUIRE(finder != nullptr);
    ui::View *group = findButton(finder, "New group DM");
    REQUIRE(group != nullptr);
    static_cast<ui::Clickable *>(group)->activate();
    pump();
    ui::View *dlg = h.win->topPopup();
    REQUIRE(dlg != nullptr);
    const auto pick = [&](const char *query) {
        typeInto(*h.win, query);
        press(*h.win, K::Down);
        press(*h.win, K::Enter);
        for (size_t i = 0; i < std::string_view(query).size(); ++i)
            press(*h.win, K::Backspace);
    };
    pick("mira");
    pick("jonas");
    Store otherStore;
    User  mira;
    mira.id          = "U0MIRA";
    mira.name        = "mira";
    mira.displayName = "Mira Okafor";
    otherStore.addUser(std::move(mira));
    User jonas;
    jonas.id          = "U0JONAS";
    jonas.name        = "jonas";
    jonas.displayName = "Jonas Weber";
    otherStore.addUser(std::move(jonas));
    SearchBackend otherBackend{otherStore, app().platform()};
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    h.ctx.backend.setTarget(otherBackend);
    ui::View *message = findButton(dlg, "Message");
    REQUIRE(message != nullptr);
    static_cast<ui::Clickable *>(message)->activate();
    pump();
    CHECK(otherBackend.dmGroupCalls == 0);
    CHECK(otherBackend.dmCalls == 0);
    CHECK(h.sh->current() == kNoConv);
    CHECK(&h.ctx.store() == &otherStore);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.backend.setTarget(h.backend);
    h.ctx.store.setTarget(h.store);
}

TEST("shell: creating a channel after a workspace switch does not reach the new workspace") {
    Harness h;
    h.sh->openCreateChannel();
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    typeInto(*h.win, "new-room");
    press(*h.win, K::Enter);
    ui::View *dlg    = h.win->topPopup();
    ui::View *create = findButton(dlg, "Create");
    REQUIRE(create != nullptr);
    Store otherStore;
    Conversation c;
    c.id   = "X0";
    c.name = c.id;
    otherStore.addConversation(std::move(c));
    SearchBackend otherBackend{otherStore, app().platform()};
    h.sh->leaveWorkspace();
    h.ctx.store.setTarget(otherStore);
    h.ctx.backend.setTarget(otherBackend);
    static_cast<ui::Clickable *>(create)->activate();
    pump();
    CHECK(otherBackend.createCalls == 0);
    CHECK(h.sh->current() == kNoConv);
    CHECK(&h.ctx.store() == &otherStore);
    for (ConvRef i = 0; i < otherStore.conversationCount(); ++i)
        CHECK(otherStore.conversation(i).name != "new-room");
    CHECK_FALSE(h.sh->errorBanner()->visible());
    h.ctx.backend.setTarget(h.backend);
    h.ctx.store.setTarget(h.store);
}

TEST("search: choosing a conversation that is no longer a member does not open it") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    REQUIRE(h.sh->current() == design);
    h.sh->showQuickSwitcher();
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search != nullptr);
    const ConvRef target = h.conv("C0ENG");
    int           index  = -1;
    for (size_t i = 0; i < search->results().size(); ++i)
        if (search->results()[i] == target)
            index = int(i);
    REQUIRE(index >= 0);
    h.store.updateConversation(target, [](Conversation &c) { c.member = false; });
    search->choose(index);
    pump();
    CHECK(h.sh->current() == design);
    CHECK(h.sh->quickSwitcher() == nullptr);
}

TEST("search: fake backend paginates and scopes results") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    const Ts start = h.store.conversation(design).latest + 1000000;
    std::vector<Message> messages;
    for (int i = 0; i < 45; ++i) {
        Message m;
        m.ts = start + Ts(i) * 1000000;
        m.user = h.store.me;
        m.text = "search-pagination-token " + std::to_string(i);
        messages.push_back(std::move(m));
    }
    h.store.addPage(design, std::move(messages));
    Backend::SearchPage first, second, third;
    bool done = false;
    h.backend.searchPage("search-pagination-token", "*",
                         [&](Backend::SearchPage r) { first = std::move(r); done = true; }, design);
    for (int i = 0; i < 1000 && !done; ++i) pump(5);
    REQUIRE(done);
    CHECK(first.hits.size() == 20);
    CHECK_STR(first.nextCursor, "20");
    done = false;
    h.backend.searchPage("search-pagination-token", first.nextCursor,
                         [&](Backend::SearchPage r) { second = std::move(r); done = true; }, design);
    for (int i = 0; i < 1000 && !done; ++i) pump(5);
    REQUIRE(done);
    CHECK(second.hits.size() == 20);
    CHECK_STR(second.nextCursor, "40");
    CHECK(second.hits[0].ts < first.hits.back().ts);
    done = false;
    h.backend.searchPage("search-pagination-token", second.nextCursor,
                         [&](Backend::SearchPage r) { third = std::move(r); done = true; }, design);
    for (int i = 0; i < 1000 && !done; ++i) pump(5);
    REQUIRE(done);
    CHECK(third.hits.size() == 5);
    CHECK(third.nextCursor.empty());
}

TEST("search: clearing the scope chip searches the whole workspace") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    const ConvRef mira   = h.conv("D0MIRA");
    h.backend.deferSearch = true;
    h.chord(kCtrl, K::F);
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search);
    REQUIRE(search->scope() == design);
    auto *chip = static_cast<ui::Button *>(search->child(0));
    REQUIRE(chip);
    CHECK_STR(chip->label(), "In #design  x");
    search->field().setText("workspace-query");
    for (int i = 0; i < 1000 && h.backend.pending.size() < 1; ++i)
        pump(5);
    REQUIRE(h.backend.pending.size() == 1);
    CHECK(h.backend.pending[0].onlyIn == design);

    chip->onClick();
    pump();
    CHECK(search->scope() == model::kNoConv);
    CHECK_FALSE(chip->visible());
    for (int i = 0; i < 1000 && h.backend.pending.size() < 2; ++i)
        pump(5);
    REQUIRE(h.backend.pending.size() == 2);
    CHECK(h.backend.pending[1].onlyIn == model::kNoConv);
    CHECK_STR(h.backend.pending[1].query, "workspace-query");
    Backend::SearchPage page;
    Backend::SearchHit  hit;
    hit.conv = mira;
    hit.ts   = 1700000003000000;
    hit.text = "workspace result";
    page.hits.push_back(std::move(hit));
    h.backend.respond(1, std::move(page));
    REQUIRE(search->messageResults().size() == 1);
    CHECK(search->messageResults()[0].hit.conv == mira);
}

TEST("search: stale responses cannot replace the active query") {
    Harness h;
    h.backend.deferSearch = true;
    h.sh->showQuickSwitcher();
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search != nullptr);

    search->field().setText("old-query");
    for (int i = 0; i < 1000 && h.backend.pending.size() < 1; ++i) pump(5);
    REQUIRE(h.backend.pending.size() == 1);
    search->field().setText("new-query");
    for (int i = 0; i < 1000 && h.backend.pending.size() < 2; ++i) pump(5);
    REQUIRE(h.backend.pending.size() == 2);
    CHECK_STR(h.backend.pending[0].query, "old-query");
    CHECK_STR(h.backend.pending[1].query, "new-query");
    CHECK_STR(h.backend.pending[0].cursor, "*");
    CHECK_STR(h.backend.pending[1].cursor, "*");

    const auto result = [&](const char *text, Ts ts) {
        Backend::SearchPage page;
        Backend::SearchHit hit;
        hit.conv = h.conv("C0DESIGN");
        hit.ts = ts;
        hit.text = text;
        page.hits.push_back(std::move(hit));
        return page;
    };
    h.backend.respond(1, result("new result", 1700000002000000));
    REQUIRE(search->messageResults().size() == 1);
    CHECK_STR(search->messageResults()[0].hit.text, "new result");

    // The older query completes last. Its generation is stale and must be ignored.
    h.backend.respond(0, result("stale result", 1700000001000000));
    REQUIRE(search->messageResults().size() == 1);
    CHECK_STR(search->messageResults()[0].hit.text, "new result");
}

TEST("search: scope follows the open chat and starts fresh in another chat") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    const ConvRef mira   = h.conv("D0MIRA");
    h.backend.deferSearch = true;
    h.chord(kCtrl, K::F);
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search);
    CHECK(search->scope() == design);
    search->field().setText("scope-query");
    for (int i = 0; i < 1000 && h.backend.pending.empty(); ++i)
        pump(5);
    REQUIRE(h.backend.pending.size() == 1);
    CHECK(h.backend.pending[0].onlyIn == design);
    CHECK_STR(h.backend.pending[0].query, "scope-query");
    Backend::SearchPage page;
    Backend::SearchHit  hit;
    hit.conv = design;
    hit.ts   = 1700000001000000;
    hit.text = "design result";
    page.hits.push_back(std::move(hit));
    h.backend.respond(0, std::move(page));
    REQUIRE(search->messageResults().size() == 1);

    search->close();
    pump();
    REQUIRE(h.sh->quickSwitcher() == nullptr);
    h.sh->open(mira);
    pump();
    h.chord(kCtrl, K::F);
    search = h.sh->quickSwitcher();
    REQUIRE(search);
    CHECK(search->scope() == mira);
    CHECK(search->messageResults().empty());
    search->field().setText("scope-query");
    for (int i = 0; i < 1000 && h.backend.pending.size() < 2; ++i)
        pump(5);
    REQUIRE(h.backend.pending.size() == 2);
    CHECK(h.backend.pending[1].onlyIn == mira);
    CHECK_STR(h.backend.pending[1].query, "scope-query");
    Backend::SearchPage other;
    Backend::SearchHit  miraHit;
    miraHit.conv = mira;
    miraHit.ts   = 1700000002000000;
    miraHit.text = "mira result";
    other.hits.push_back(std::move(miraHit));
    h.backend.respond(1, std::move(other));
    REQUIRE(search->messageResults().size() == 1);
    CHECK(search->messageResults()[0].hit.conv == mira);
}

TEST("search: editing the query drops the old results and cannot activate them") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    h.sh->showQuickSwitcher();
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search);
    search->field().setText("proposal b");
    for (int i = 0; i < 1000 && search->messageResults().empty(); ++i)
        pump(5);
    REQUIRE(!search->messageResults().empty());
    search->field().setText("zzzz-no-such-result");
    CHECK(search->messageResults().empty());
    search->choose(0);
    pump();
    CHECK(h.sh->quickSwitcher() == search);
    CHECK(h.sh->current() == design);
}

TEST("search: backend failures stay distinct from empty results and remain retryable") {
    Harness h;
    h.backend.deferSearch = true;
    h.sh->showQuickSwitcher();
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search != nullptr);
    search->field().setText("failing-query");
    for (int i = 0; i < 1000 && h.backend.pending.empty(); ++i) pump(5);
    REQUIRE(h.backend.pending.size() == 1);

    Backend::SearchPage failure;
    failure.error = "ratelimited";
    h.backend.respond(0, std::move(failure));
    CHECK_STR(search->emptyText(), "Search failed. Try again.");
    CHECK(search->hasMore()); // the failed cursor remains available for retry
}

TEST("search: a new query clears every workspace's pagination and failure state") {
    Harness h;
    h.backend.deferSearch = true;
    Store         otherStore;
    SearchBackend otherBackend(otherStore, app().platform());
    otherBackend.deferSearch = true;

    std::vector<shell::QuickSwitchTab> tabs = {
        {"here", "Here", {}, &h.store, {}}, {"other", "Other", {}, &otherStore, {}}
    };
    tabs[0].backend = &h.backend;
    tabs[1].backend = &otherBackend;
    auto popup      = std::make_unique<shell::QuickSwitcher>(
        h.ctx, h.sh->avatars(), std::vector<ConvRef>{}, std::move(tabs)
    );
    auto *search = popup.get();
    h.win->showPopup(std::move(popup));

    search->field().setText("first-query");
    for (int i = 0; i < 1000 && (h.backend.pending.empty() || otherBackend.pending.empty()); ++i)
        pump(5);
    REQUIRE(h.backend.pending.size() == 1);
    REQUIRE(otherBackend.pending.size() == 1);

    Backend::SearchPage failure;
    failure.error = "ratelimited";
    otherBackend.respond(0, std::move(failure));
    Backend::SearchPage first;
    Backend::SearchHit  hit;
    hit.conv = h.conv("C0DESIGN");
    hit.ts   = 1700000001000000;
    hit.text = "first result";
    first.hits.push_back(std::move(hit));
    first.nextCursor = "next-page";
    h.backend.respond(0, std::move(first));
    REQUIRE(search->messageResults().size() == 1);
    CHECK(search->hasMore()); // one workspace has another page; the other needs a retry

    search->field().setText("second-query");
    CHECK(search->messageResults().empty());
    CHECK_FALSE(search->hasMore());
    for (int i = 0; i < 1000 && (h.backend.pending.size() < 2 || otherBackend.pending.size() < 2);
         ++i)
        pump(5);
    REQUIRE(h.backend.pending.size() == 2);
    REQUIRE(otherBackend.pending.size() == 2);
    h.backend.respond(1, {});
    otherBackend.respond(1, {});
    CHECK_STR(search->emptyText(), "No results found.");
    CHECK_FALSE(search->hasMore());
    search->close();
    pump();
}

TEST("search: load more and retry preserve the requested cursor") {
    Harness h;
    h.backend.deferSearch = true;
    h.sh->showQuickSwitcher();
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search);
    search->field().setText("cursor-query");
    for (int i = 0; i < 1000 && h.backend.pending.empty(); ++i)
        pump(5);
    REQUIRE(h.backend.pending.size() == 1);
    CHECK_STR(h.backend.pending[0].cursor, "*");

    Backend::SearchPage first;
    first.nextCursor = "page-two";
    h.backend.respond(0, std::move(first));
    // The rendered footer action remains available when results cannot scroll.
    const auto clickFooter = [&] {
        pump();
        ui::View *footer = search->child(search->childCount() - 1);
        REQUIRE(footer->visible());
        const ui::RectF rect = footer->windowRect();
        hooks().injectPointerMove(h.win->native(), {rect.x + rect.w / 2, rect.y + rect.h / 2});
        hooks().injectButton(h.win->native(), plat::Button::Left, true);
        hooks().injectButton(h.win->native(), plat::Button::Left, false);
        pump();
    };
    clickFooter();
    REQUIRE(h.backend.pending.size() == 2);
    CHECK_STR(h.backend.pending[1].cursor, "page-two");

    Backend::SearchPage failure;
    failure.error = "ratelimited";
    h.backend.respond(1, std::move(failure));
    clickFooter();
    REQUIRE(h.backend.pending.size() == 3);
    CHECK_STR(h.backend.pending[2].cursor, "page-two");
    h.backend.respond(2, {});
    CHECK_FALSE(search->hasMore());
    CHECK_STR(search->emptyText(), "No results found.");
}

TEST("search: choosing a thread reply opens the correct thread") {
    Harness h;
    const ConvRef design = h.conv("C0DESIGN");
    const Ts rootTs = h.store.conversation(design).latest + 1000000;
    Message root;
    root.ts = rootTs;
    root.user = h.store.me;
    root.text = "thread root";
    h.store.setThreadRoot(design, std::move(root));
    Message reply;
    reply.ts = rootTs + 1000000;
    reply.threadTs = rootTs;
    reply.user = h.store.me;
    reply.text = "unique-search-thread-reply";
    h.store.addMessage(design, std::move(reply));

    h.sh->showQuickSwitcher();
    auto *search = h.sh->quickSwitcher();
    REQUIRE(search != nullptr);
    search->field().setText("unique-search-thread-reply");
    for (int i = 0; i < 1000 && search->messageResults().empty(); ++i) pump(5);
    REQUIRE(search->messageResults().size() == 1);
    CHECK(search->messageResults()[0].hit.thread == rootTs);
    h.chord(0, K::Enter); // the Messages heading is not a selectable result
    pump();
    CHECK(h.sh->current() == design);
    CHECK(h.sh->threadOpen());
}

TEST("search: Slack highlighted Unicode preview removes markers and preserves bytes") {
    model::Store st;
    const std::string marked = std::string("你好 ") + "\xEE\x80\x80" + "世界" +
                               "\xEE\x80\x81" + " hello";
    CHECK_STR(shell::searchPreview(st, marked), "你好 世界 hello");
    const text::AttributedText rich = shell::searchHighlightedPreview(st, marked);
    CHECK_STR(rich.text, "你好 世界 hello");
    CHECK(rich.spans.size() >= 3);
    CHECK(rich.spans[1].style.weight == text::Weight::Semibold);
}

TEST("search: previews and notifications resolve mentions the same way") {
    model::Store st;
    model::User  u;
    u.id = "U0ANNA001", u.name = "anna";
    st.addUser(std::move(u));
    model::Conversation c;
    c.id = "C0GEN0001", c.name = "general", c.kind = model::ConvKind::Channel;
    st.addConversation(std::move(c));
    st.setChannelName("C0OTHER01", "elsewhere");
    st.setUsergroups({{"S0DEV0001", "devs", "Developers", {}}});
    const std::string text = "<@U0ANNA001> in <#C0GEN0001> and <#C0OTHER01>, <!subteam^S0DEV0001> "
                             ":smile: <@U9NOBODY9> <#C9NOWHERE>";
    const std::string want = "@anna in #general and #elsewhere, @devs \xF0\x9F\x98\x84 ";
    const std::string got  = screens::plainText(st, text);
    CHECK(got.rfind(want, 0) == 0);
    // Unknown ones keep the parser's text.
    CHECK(got.find("U9NOBODY9") != std::string::npos);
    CHECK(got.find("C9NOWHERE") != std::string::npos);
    // The search preview is the same text, newlines as spaces.
    CHECK_STR(shell::searchPreview(st, "<#C0GEN0001>\n:smile:"), "#general \xF0\x9F\x98\x84");
}

TEST("search: firstLink finds a URL or a message permalink") {
    CHECK_STR(screens::firstLink("no links here"), "");
    CHECK_STR(
        screens::firstLink("see <https://example.com/a|this> and https://b.example"),
        "https://example.com/a"
    );
    // A permalink to another message is a link too.
    const std::string pl =
        screens::firstLink("look: https://acme.slack.com/archives/C0GEN0001/p1700000000000100");
    CHECK(pl.rfind("https://acme.slack.com/archives/C0GEN0001/p1700000000000100", 0) == 0);
    CHECK_STR(screens::fileUrl("https://x.example/f"), "https://x.example/f");
    CHECK(screens::fileUrl("/tmp/a b.txt").rfind("file://", 0) == 0);
}

TEST("shortcuts: Alt+Left/Right and Back/Forward walk the conversations opened") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG"), gen = h.conv("C0GENERAL");
    h.sh->open(eng);
    h.sh->open(gen);
#ifdef __APPLE__
    // Option+arrows move by word, as in any Mac text field: from outside the
    // composer,
    // which every open focuses again.
    const auto alt = [&](K k) {
        h.win->setFocus(nullptr);
        h.chord(kAlt, k);
    };
#else
    REQUIRE(h.edit().focused()); // from the composer: TextEdit leaves Alt+arrows alone
    const auto alt = [&](K k) { h.chord(kAlt, k); };
#endif
    alt(K::Left);
    CHECK(h.sh->current() == eng);
    alt(K::Left);
    CHECK(h.sh->current() == design);
    alt(K::Left); // nothing further back
    CHECK(h.sh->current() == design);
    alt(K::Right);
    CHECK(h.sh->current() == eng);
    h.key(K::Forward);
    CHECK(h.sh->current() == gen);
    h.key(K::Back);
    CHECK(h.sh->current() == eng);
    // A direct open discards the forward stack (editor undo/redo).
    const ConvRef dm = h.conv("D0MIRA");
    h.sh->open(dm);
    alt(K::Right);
    CHECK(h.sh->current() == dm);
    alt(K::Left);
    CHECK(h.sh->current() == eng);
    // Threads are not entries: opening one in the same conversation adds none.
    const Ts root = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    h.sh->openThread(design, root);
    h.sh->closeThread();
    alt(K::Left);
    CHECK(h.sh->current() == eng);
}

TEST("shortcuts: modal dialogs and previews block history navigation") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG"), gen = h.conv("C0GENERAL");
    h.sh->open(eng);
    h.sh->open(gen);
    REQUIRE(h.sh->navigateHistory(true));
    CHECK(h.sh->current() == eng);
    const auto alt = [&](K k) {
#ifdef __APPLE__
        h.win->setFocus(nullptr);
#endif
        h.chord(kAlt, k);
    };
    const auto side = [&](plat::Button b) {
        hooks().injectPointerMove(h.win->native(), {600, 400});
        hooks().injectButton(h.win->native(), b, true);
        hooks().injectButton(h.win->native(), b, false);
        pump();
    };
    // A fill dialog (the delete confirmation's shape) blocks keyboard and
    // mouse history navigation and stays up.
    auto dlgOwned = ui::Dialog::confirm(
        "Delete message?",
        "This can't be undone.",
        "Delete",
        ui::Button::Kind::Primary,
        ui::themed(ui::C::FormText)
    );
    ui::Dialog *dlg = dlgOwned.get();
    h.win->showPopup(std::move(dlgOwned));
    pump();
    REQUIRE(h.win->topPopup() == dlg);
    alt(K::Left);
    CHECK(h.sh->current() == eng);
    alt(K::Right);
    CHECK(h.sh->current() == eng);
    h.key(K::Back);
    CHECK(h.sh->current() == eng);
    h.key(K::Forward);
    CHECK(h.sh->current() == eng);
    side(plat::Button::Back);
    CHECK(h.sh->current() == eng);
    side(plat::Button::Forward);
    CHECK(h.sh->current() == eng);
    CHECK(h.win->topPopup() == dlg);
    dlg->reject();
    pump();
    CHECK(h.win->topPopup() == nullptr);

    // A non-modal overlay does not block history navigation.
    auto pop = std::make_unique<ui::Popup>();
    pop->setModal(false);
    pop->setAnchor({10, 10, 10, 10});
    ui::Popup *overlay = h.win->showPopup(std::move(pop));
    pump();
    alt(K::Left);
    CHECK(h.sh->current() == design);
    CHECK(h.win->topPopup() == overlay);
    overlay->close();
    pump();

#ifdef MSGA_HAVE_MESSAGES
    // The image viewer is a Place::Over modal preview, not a Fill dialog.
    h.sh->open(eng);
    auto *messages = static_cast<screens::MessageList *>(h.sh->messagesView());
    REQUIRE(messages != nullptr);
    messages->openImage(std::string(MSGA_TEST_ASSETS) + "/images/atlas-dashboard.png", 120, 80);
    pump();
    ui::Popup *viewer = h.win->topPopup();
    REQUIRE(viewer != nullptr);
    CHECK(viewer->place() == ui::Popup::Place::Over);
    CHECK(viewer->modal());
    alt(K::Left);
    CHECK(h.sh->current() == eng);
    side(plat::Button::Back);
    CHECK(h.sh->current() == eng);
    h.key(K::Back);
    CHECK(h.sh->current() == eng);
    CHECK(h.win->topPopup() == viewer);
    viewer->close();
    pump();
#endif
}

#ifdef MSGA_HAVE_MESSAGES
TEST("permalinks: Ctrl+J from the composer supersedes a link awaiting channel refresh") {
    Harness      h;
    Conversation channel;
    channel.id             = "CJUMP";
    channel.name           = "jump";
    channel.hasMoreBefore  = false;
    channel.refreshingHead = true;
    const Ts first         = 1797900000000000;
    channel.lastRead       = first + 20;
    for (int i = 0; i < 100; ++i) {
        Message m;
        m.ts   = first + i;
        m.user = h.store.me;
        m.text = "Row";
        channel.messages.push_back(std::move(m));
    }
    const ConvRef c = h.store.addConversation(std::move(channel));
    h.sh->jumpToMessage(c, first + 90, 0);
    auto &list = *static_cast<screens::MessageList *>(h.sh->messagesView());
    REQUIRE(until([&] { return list.flashing(first + 90); }));
    h.edit().focus();
    REQUIRE(h.win->focusView() == &h.edit());
    h.chord(kCtrl, K::J);
    h.store.updateConversation(c, [](Conversation &x) { x.refreshingHead = false; });
    pump(10);
    CHECK_FALSE(list.flashing(first + 90));
    REQUIRE(until([&] {
        for (int i = list.list().firstVisible(); i >= 0 && i <= list.list().lastVisible(); ++i)
            if (list.items()[size_t(i)].ts == first + 21)
                return true;
        return false;
    }));
}
#endif

TEST("shortcuts: Alt+Up/Down walk the sidebar, with Shift its unread rows") {
    Harness h;
    pump();
    const std::vector<ConvRef> order = h.sh->sidebar().order();
    REQUIRE(order.size() >= 3);
    // From the composer: it doesn't keep Alt+Up/Down for itself.
    h.sh->open(order[1]);
    REQUIRE(h.edit().focused());
    h.chord(kAlt, K::Down);
    CHECK(h.sh->current() == order[2]);
    h.chord(kAlt, K::Up);
    h.chord(kAlt, K::Up);
    CHECK(h.sh->current() == order[0]);
    h.chord(kAlt, K::Up); // the top: it stays
    CHECK(h.sh->current() == order[0]);
    h.sh->open(order.back());
    h.chord(kAlt, K::Down); // the bottom: it stays
    CHECK(h.sh->current() == order.back());

    // With Shift: the next row painted unread, round the end; the read ones skipped.
    const auto unreadRow = [&](ConvRef c) {
        const shell::Sidebar::RowState r = h.sh->sidebar().rowState(c);
        return r.bold || r.badge > 0;
    };
    h.sh->open(order[0]);
    pump();
    std::vector<ConvRef> unread;
    for (ConvRef c : h.sh->sidebar().order())
        if (c != order[0] && unreadRow(c))
            unread.push_back(c);
    REQUIRE(unread.size() >= 2);
    h.chord(kAlt | kShift, K::Down);
    CHECK(h.sh->current() == unread[0]);
    h.sh->open(order[0]);
    pump();
    h.chord(kAlt | kShift, K::Up); // round the top to the last unread
    CHECK(h.sh->current() == unread.back());

    // A menu or dialog keeps its arrows.
    h.sh->open(order[1]);
    h.sh->menus().showChat(order[1], {100, 100});
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    h.chord(kAlt, K::Down);
    CHECK(h.sh->current() == order[1]);
}

TEST("shortcuts: Tab goes from pane to pane, Up/Down through the sidebar's rows") {
    Harness h;
    pump();
    const std::vector<ConvRef> order = h.sh->sidebar().order();
    REQUIRE(order.size() >= 3);
    h.sh->open(order[1]);
    pump();
    REQUIRE(h.edit().focused());
    const auto in = [&](const ui::View *v) { return v->isAncestorOf(h.win->focusView()); };
    h.chord(0, K::Tab); // no thread open: round to the sidebar
    CHECK(h.win->focusView() == h.sh->sidebar().rowView(order[1]));
    h.chord(0, K::Down);
    if (h.win->focusView() != h.sh->sidebar().rowView(order[2]))
        h.chord(0, K::Down); // past its section's header
    CHECK(h.win->focusView() == h.sh->sidebar().rowView(order[2]));
    CHECK(h.sh->current() == order[1]); // moved over, not opened
    h.chord(0, K::Enter);
    CHECK(h.sh->current() == order[2]);
    h.sh->sidebar().focusSelected();
    h.chord(0, K::Tab);
    CHECK(in(h.sh->messagesView()));
    h.chord(0, K::Tab);
    CHECK(h.edit().focused());
    h.chord(kShift, K::Tab);
    CHECK(in(h.sh->messagesView()));
    h.chord(kShift, K::Tab);
    CHECK(in(&h.sh->sidebar()));
    // Esc hides the ring, from a pane or in the composer itself.
    CHECK(h.win->focusVisible());
    h.chord(0, K::Escape);
    CHECK(h.edit().focused());
    CHECK_FALSE(h.win->focusVisible());
    h.chord(kShift, K::Tab);
    h.chord(0, K::Tab);
    CHECK(h.edit().focused() && h.win->focusVisible());
    h.chord(0, K::Escape);
    CHECK(h.edit().focused() && !h.win->focusVisible());
}

// The panes Tab stopped at, one letter each: s(idebar), m(essages), c(omposer),
// t(hread), r(eply: the thread's composer), - (elsewhere).
static std::string tabStops(Harness &h, int n, uint8_t mods = 0) {
    std::string out;
    for (int i = 0; i < n; ++i) {
        h.chord(mods, K::Tab);
        const ui::View *f  = h.win->focusView();
        const auto      in = [&](const ui::View *v) { return f && v->isAncestorOf(f); };
        out += !f                                                 ? '-'
               : in(&h.sh->sidebar())                             ? 's'
               : in(h.sh->messagesView())                         ? 'm'
               : in(&h.composer())                                ? 'c'
               : h.sh->threadOpen() && in(h.sh->threadComposer()) ? 'r'
               : h.sh->threadPanel() && in(h.sh->threadPanel())   ? 't'
                                                                  : '-';
    }
    return out;
}

TEST("shortcuts: Tab passes a composer that takes no typing") {
    Harness       h;
    const ConvRef conv = h.sh->current();
    h.sh->openThread(conv, h.store.conversation(conv).messages.front().ts);
    h.sh->setWorkspaceNeedsSignIn(true); // "Reconnect to send messages"
    pump();
    CHECK_STR(tabStops(h, 4), "smts");
    CHECK_STR(tabStops(h, 3, kShift), "tms");
    h.sh->setWorkspaceNeedsSignIn(false);
    CHECK_STR(tabStops(h, 5), "mctrs");
}

TEST(
    "shortcuts: Tab reaches \"Send a message\" where featured workflows stand in for the composer"
) {
    Harness       h;
    const ConvRef rel = h.conv("C0RELEASES");
    h.store.updateConversation(rel, [](Conversation &c) {
        c.featuredWorkflows = {{"Ft0SHIP", "Ship a release", {}}};
    });
    h.sh->open(rel);
    pump();
    REQUIRE(h.composer().workflowBarShown());
    CHECK_STR(tabStops(h, 4), "smcs");
    h.chord(kShift, K::Tab);
    h.key(K::Enter);
    CHECK_FALSE(h.composer().workflowBarShown());
    CHECK(h.edit().focused());
}

TEST("shortcuts: Tab goes round a thread that covers the messages") {
    if (!app().platform().hasWindows())
        return; // it resizes the window: a single surface keeps the size the OS gives
    Harness       h;
    const ConvRef conv = h.sh->current();
    h.win->native().setSize({640, 600});
    h.sh->openThread(conv, h.store.conversation(conv).messages.front().ts);
    pump();
    h.sh->threadComposer()->edit().focus();
    CHECK_STR(tabStops(h, 4), "strs");
}

TEST("shortcuts: Tab stays in the quick switcher, and Esc never goes behind it") {
    Harness h;
    h.chord(kCtrl, K::F);
    REQUIRE(h.sh->quickSwitcher() != nullptr);
    REQUIRE(h.sh->quickSwitcher()->field().focused());
    h.key(K::Tab);
    CHECK(h.sh->quickSwitcher() != nullptr);
    CHECK(h.sh->quickSwitcher()->isAncestorOf(h.win->focusView()));
    h.sh->sidebar().focusSelected();
    h.key(K::Escape);
    CHECK(h.sh->quickSwitcher() == nullptr);
    CHECK_FALSE(h.edit().focused());
}

TEST("shortcuts: Tab goes from pane to pane while \"Undo\" is offered") {
    Harness h;
    h.edit().insertText("hello");
    h.key(K::Enter);
    REQUIRE(h.win->topPopup());
    CHECK_STR(tabStops(h, 3), "smc");
}

TEST("shortcuts: Tab to the sidebar shows the open conversation's row, or its folded section") {
    Harness                    h;
    shell::Sidebar            &sb    = h.sh->sidebar();
    const std::vector<ConvRef> order = sb.order();
    app().setUserTextScale(1.6f); // more rows than fit
    h.sh->open(order.back());
    h.win->native().setSize({1200, 600});
    pump();
    const ui::View *row    = sb.rowView(order.back());
    auto           *scroll = static_cast<ui::ScrollView *>(row->parent()->parent());
    scroll->scrollTo(0);
    pump();
    const auto onScreen = [&](const ui::View *v) {
        const ui::RectF r = v->windowRect(), s = scroll->windowRect();
        return r.y >= s.y && r.y + r.h <= s.y + s.h;
    };
    REQUIRE(!onScreen(row));
    h.key(K::Tab);
    CHECK(h.win->focusView() == row);
    CHECK(onScreen(row));
    // Its section folded: the header, where Enter opens it again.
    while (h.win->focusView()->role() == ui::Role::ListItem)
        h.key(K::Up);
    const ui::View *header = h.win->focusView();
    h.key(K::Enter);
    REQUIRE(!row->visible());
    h.edit().focus();
    h.key(K::Tab);
    CHECK(h.win->focusView() == header);
    h.key(K::Enter);
    CHECK(row->visible());
}

TEST("shortcuts: a click in the composer takes all of its focus ring away") {
    Harness h;
    h.key(K::Tab);
    h.chord(kShift, K::Tab);
    REQUIRE(h.edit().focused() && h.win->focusVisible());
    const ui::View *box = &h.edit();
    while (box->parent() != &h.composer())
        box = box->parent();
    const auto ring = [&] {
        const ui::RectF r  = box->windowRect();
        uint32_t        px = 0;
        CHECK(hooks().readPixel(h.win->native(), int(r.x + r.w / 2), int(r.y) + 1, &px));
        return px == ui::color(ui::C::FocusRing);
    };
    CHECK(ring());
    const ui::RectF e = h.edit().windowRect();
    hooks().injectPointerMove(h.win->native(), {e.x + 5, e.y + 5});
    hooks().injectButton(h.win->native(), plat::Button::Left, true);
    hooks().injectButton(h.win->native(), plat::Button::Left, false);
    pump();
    REQUIRE(h.edit().focused() && !h.win->focusVisible());
    CHECK(!ring());
}

TEST("shortcuts: Ctrl+Shift+T opens the Threads page where there is one") {
    Harness h;
    pump();
    const bool has = h.backend.capabilities().threadsView;
    // Not under a dialog: it covers the window the page would open in.
    h.chord(kCtrl, K::K);
    REQUIRE(h.sh->quickSwitcher() != nullptr);
    h.chord(kCtrl | kShift, K::T);
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Threads));
    h.chord(0, K::Escape);
    pump();
    REQUIRE(h.sh->quickSwitcher() == nullptr);
    h.chord(kCtrl | kShift, K::T);
    CHECK(h.sh->pageOpen(shell::Shell::Page::Threads) == has);
    if (!has)
        return;
    // From the page, Alt+Down starts at the top of the sidebar.
    const std::vector<ConvRef> order = h.sh->sidebar().order();
    REQUIRE(!order.empty());
    h.chord(kAlt, K::Down);
    CHECK(h.sh->current() == order[0]);
}

#ifdef MSGA_HAVE_MESSAGES
namespace {
// Enough messages in the open conversation for its list to scroll.
void fillHistory(Harness &h, const char *text) {
    const ConvRef        conv  = h.sh->current();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = text;
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
}
} // namespace

TEST("shortcuts: PageUp/PageDown in the composer scroll the first conversation") {
    Harness              h;
    const ConvRef        conv  = h.sh->current();
    auto                &list  = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = "Startup scrolling fixture";
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
    REQUIRE(h.edit().focused());
    REQUIRE(list.canScroll());
    REQUIRE(list.atEnd());
    h.key(K::PageUp);
    CHECK(!list.atEnd());
    CHECK(h.edit().focused());
    for (int i = 0; i < 20 && !list.atEnd(); ++i)
        h.key(K::PageDown);
    CHECK(list.atEnd());
    h.key(K::H);
    CHECK(h.edit().focused());
    CHECK_STR(h.edit().text(), "h");
}

TEST("shortcuts: Home/End in an empty composer move the messages, which take the focus") {
    Harness              h;
    const ConvRef        conv  = h.sh->current();
    auto                &list  = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = "Home and End fixture";
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
    REQUIRE(h.edit().focused());
    REQUIRE(list.atEnd());
    h.key(K::Home);
    CHECK(!list.atEnd());
    CHECK(list.scrollOffset() < list.height());
    CHECK(list.focused());
    CHECK(h.win->focusVisible()); // a key moved it there
    CHECK(!h.edit().focused());
    h.key(K::End); // the list's own now
    CHECK(list.atEnd());
    CHECK(list.focused());
    // Typing goes on in the composer, where Home and End are the caret's again.
    h.key(K::H);
    CHECK(h.edit().focused());
    CHECK_STR(h.edit().text(), "h");
    h.key(K::Home);
    CHECK(h.edit().focused());
    CHECK(h.edit().caret() == 0);
    CHECK(list.atEnd());
}

TEST("shortcuts: Home with a file attached or a message being edited leaves the composer focused") {
    Harness h;
    fillHistory(h, "Attached fixture");
    auto &c    = h.composer();
    auto &list = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    REQUIRE(list.atEnd());
    // Enter has to send the file: it stays the composer's.
    REQUIRE(c.addAttachments({MSGA_TEST_ASSETS "/images/blog-hero.png"}) == 1);
    h.key(K::Home);
    CHECK(!list.atEnd());
    CHECK(h.edit().focused());
    c.removeAttachment(0);
    h.key(K::End);
    CHECK(list.focused());
    // So has Escape to end the edit.
    h.edit().focus();
    c.beginEdit(h.store.conversation(h.sh->current()).messages.back().ts);
    h.edit().setText("");
    REQUIRE(c.editing() != 0);
    h.key(K::Home);
    CHECK(h.edit().focused());
    h.key(K::Escape);
    CHECK(c.editing() == 0);
}

TEST("shortcuts: a paste after Home goes to the composer, like typing") {
    Harness h;
    fillHistory(h, "Paste fixture");
    auto &list = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    h.key(K::Home);
    REQUIRE(list.focused());
    app().platform().setClipboardText("pasted");
    h.chord(kCtrl, K::V);
    CHECK(h.edit().focused());
    for (int i = 0; i < 100 && h.edit().text().empty(); ++i)
        pump(10);
    CHECK_STR(h.edit().text(), "pasted");
}

TEST("shortcuts: Home in an empty composer moves the pane the wheel was used over, like PageUp") {
    Harness h;
    fillHistory(h, "Wheel fixture");
    const ConvRef conv = h.sh->current();
    auto         &list = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    h.sh->openThread(conv, h.store.conversation(conv).messages.front().ts);
    pump();
    auto &reply = h.sh->threadComposer()->edit();
    reply.focus();
    list.scrollToBottom();
    pump();
    const ui::RectF r   = list.windowRect();
    const float     end = list.scrollOffset();
    hooks().injectPointerMove(h.win->native(), {r.x + r.w / 2, r.y + 20});
    hooks().injectScroll(h.win->native(), 0, -1);
    for (int i = 0; i < 100 && list.scrollOffset() > end - 4; ++i)
        app().pump(8);
    list.stopScrolling();
    REQUIRE(reply.focused());
    h.key(K::PageUp);
    list.stopScrolling();
    const float paged = list.scrollOffset();
    REQUIRE(paged < end);
    h.key(K::Home);
    CHECK(list.scrollOffset() < std::min(paged, 1.f));
    // Typing there would go to the channel: the reply keeps the focus.
    CHECK(reply.focused());
}
#endif

TEST("shortcuts: Activity scrolls on opening and after wheel focus without a click") {
    Harness              h;
    const ConvRef        conv    = h.sh->current();
    const Ts             start   = h.store.conversation(conv).messages.back().ts;
    const std::string    mention = "<@" + h.store.user(h.store.me).id + "> Activity fixture";
    std::vector<Message> activity;
    for (int i = 1; i <= 60; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me == 0 ? 1 : 0;
        m.text = mention;
        activity.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(activity));
    h.sh->showPage(shell::Shell::Page::Activity);
    auto &page = *h.sh->activityPage();
    for (int i = 0; i < 200 && !page.scroll().canScroll(); ++i)
        app().pump(5);
    auto &scroll = page.scroll();
    REQUIRE(scroll.canScroll());
    REQUIRE(scroll.focused());
    h.key(K::PageDown);
    CHECK(scroll.scrollOffset() > 0);
    h.key(K::Home);
    CHECK(scroll.scrollOffset() == 0);

    h.sh->sidebar().focus();
    const ui::RectF rect = scroll.windowRect();
    hooks().injectPointerMove(h.win->native(), {rect.x + rect.w / 2, rect.y + 40});
    hooks().injectScroll(h.win->native(), 0, 1);
    pump();
    REQUIRE(scroll.focused());
    h.key(K::End);
    CHECK(scroll.atEnd());
    h.key(K::Up);
    CHECK(!scroll.atEnd());
}

#ifdef MSGA_HAVE_MESSAGES
TEST("composer: after the wheel scrolls the timeline, Down still moves the @ pick") {
    Harness              h;
    const ConvRef        conv  = h.sh->current();
    auto                &list  = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = "Wheel and mention fixture";
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
    REQUIRE(list.canScroll());
    h.edit().focus();
    h.edit().insertText("@");
    pump();
    shell::PickList *pick = h.composer().pickList();
    REQUIRE(pick != nullptr);
    REQUIRE(pick->count() > 2);
    const int       before = pick->selected();
    const float     offset = list.scrollOffset();
    const ui::RectF r      = list.windowRect();
    hooks().injectPointerMove(h.win->native(), {r.x + r.w / 2, r.y + 20});
    hooks().injectScroll(h.win->native(), 0, -1);
    for (int i = 0; i < 100 && list.scrollOffset() > offset - 4; ++i)
        app().pump(8);
    list.stopScrolling();
    REQUIRE(list.scrollOffset() <= offset - 4);
    REQUIRE(h.composer().pickList() == pick);
    h.key(K::Down);
    CHECK(pick->selected() == before + 1);
    CHECK(h.edit().focused());
}
#endif

TEST("typing: a click on the message list, then typing, goes on in the composer") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    pump();
    const auto clickTimeline = [&] {
        const ui::RectF timeline = h.sh->messagesView()->windowRect();
        hooks().injectPointerMove(h.win->native(), {timeline.x + 8, timeline.y + 10});
        hooks().injectButton(h.win->native(), plat::Button::Left, true);
        hooks().injectButton(h.win->native(), plat::Button::Left, false);
        pump();
    };
    // The list takes the focus on a click (its keys scroll it)…
    clickTimeline();
    REQUIRE(!h.sh->threadOpen());
    REQUIRE(!edit.focused());
    // …but a key that types hands it back to the composer, the key with it.
    for (plat::Key k : {plat::Key::H, plat::Key::I}) {
        hooks().injectKey(h.win->native(), k, true);
        hooks().injectKey(h.win->native(), k, false);
    }
    pump();
    CHECK(edit.focused());
    CHECK_STR(edit.text(), "hi");
    // Navigation keys stay with the list.
    clickTimeline();
    hooks().injectKey(h.win->native(), plat::Key::PageUp, true);
    hooks().injectKey(h.win->native(), plat::Key::PageUp, false);
    pump();
    CHECK(!edit.focused());
}

TEST("typing: opening a thread leaves its editor unfocused until the first printable key") {
    Harness       h;
    const ConvRef conv = h.sh->current();
    const Ts      root = h.store.conversation(conv).messages.front().ts;
    h.edit().insertText("channel draft");
    h.sh->openThread(conv, root);
    pump();
    auto &reply = h.sh->threadComposer()->edit();
    CHECK(!reply.focused());
    CHECK(!h.edit().focused());
    h.key(K::PageDown);
    CHECK(!reply.focused());
    h.key(K::H);
    CHECK(reply.focused());
    CHECK_STR(reply.text(), "h");
    CHECK_STR(h.edit().text(), "channel draft");
    // Opened again while a reply is being typed: the reply keeps the focus.
    h.sh->openThread(conv, root);
    pump();
    CHECK(reply.focused());

    h.sh->closeThread();
    CHECK(h.edit().focused());
    h.sh->openThread(conv, root);
    CHECK(!reply.focused());
    h.key(K::Escape);
    CHECK(!h.sh->threadOpen());
}

TEST("shortcuts: Ctrl+. closes the thread panel wherever the focus is") {
    Harness       h;
    const ConvRef conv = h.sh->current();
    const Ts      root = h.store.conversation(conv).messages.front().ts;
    // From the channel's composer (where Escape leaves the thread be).
    h.sh->openThread(conv, root);
    pump();
    h.edit().focus();
    REQUIRE(h.sh->threadOpen());
    h.chord(kCtrl, K::Period);
    CHECK(!h.sh->threadOpen());
    CHECK(h.edit().focused());
    // From the thread's own composer, mid-reply.
    h.sh->openThread(conv, root);
    pump();
    h.key(K::H);
    REQUIRE(h.sh->threadComposer()->edit().focused());
    h.chord(kCtrl, K::Period);
    CHECK(!h.sh->threadOpen());
    // Nothing open: nothing happens.
    h.chord(kCtrl, K::Period);
    CHECK(!h.sh->threadOpen());
}

TEST("navigation: the mouse's side buttons walk the history") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG");
    h.sh->open(eng);
    const auto click = [&](plat::Button b) {
        hooks().injectPointerMove(h.win->native(), {600, 400});
        hooks().injectButton(h.win->native(), b, true);
        hooks().injectButton(h.win->native(), b, false);
        pump();
    };
    click(plat::Button::Back);
    CHECK(h.sh->current() == design);
    click(plat::Button::Forward);
    CHECK(h.sh->current() == eng);
    CHECK(!h.sh->swipeBadge().running()); // the badge is the swipes' only
}

TEST("navigation: a horizontal trackpad swipe goes back or forward once") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG"), gen = h.conv("C0GENERAL");
    h.sh->open(eng);
    h.sh->open(gen);
    using P          = plat::ScrollPhase;
    const auto swipe = [&](double dx, double dy) {
        hooks().injectPointerMove(h.win->native(), {600, 400});
        hooks().injectPhasedScroll(h.win->native(), 0, 0, P::Begin);
        for (int i = 0; i < 10; ++i) // 300 px in all: one step, not two
            hooks().injectPhasedScroll(h.win->native(), dx / 10, dy / 10, P::Update);
        hooks().injectPhasedScroll(h.win->native(), 0, 0, P::End);
        pump();
    };
    // Fingers to the right drag the content right (plat's dx < 0): back.
    swipe(-300, 0);
    CHECK(h.sh->current() == eng);
    CHECK(h.sh->swipeBadge().running());
    swipe(-300, 0);
    CHECK(h.sh->current() == design);
    swipe(300, 0);
    CHECK(h.sh->current() == eng);
    // The badge hides itself in its last tick, and plays again on the next
    // swipe (it used to crash the frame loop, then never tick again).
    const auto runOut = [&] {
        const int64_t until = base::monotonicMs() + shell::SwipeIndicator::kDurationMs + 300;
        while (h.sh->swipeBadge().running() && base::monotonicMs() < until)
            app().pump(5);
    };
    runOut();
    CHECK(!h.sh->swipeBadge().running());
    CHECK(!h.sh->swipeBadge().visible());
    swipe(-300, 0);
    CHECK(h.sh->current() == design);
    CHECK(h.sh->swipeBadge().visible());
    runOut();
    CHECK(!h.sh->swipeBadge().running());
    swipe(300, 0);
    CHECK(h.sh->current() == eng);
    // A scroll through the messages is not a swipe, nor a short drift.
    swipe(-100, 300);
    CHECK(h.sh->current() == eng);
    swipe(-60, 0);
    CHECK(h.sh->current() == eng);
    // Three-finger swipes (X11/Wayland gestures): finger motion, +x = back.
    hooks().injectGesture(h.win->native(), plat::Gesture::Swipe, 3, 200, 0);
    pump();
    CHECK(h.sh->current() == design);
    hooks().injectGesture(h.win->native(), plat::Gesture::Swipe, 3, -200, 10);
    pump();
    CHECK(h.sh->current() == eng);
}

TEST("navigation: the swipe recognizer, stream by stream") {
    using A           = shell::SwipeNav::Action;
    using T           = plat::EventType;
    using P           = plat::ScrollPhase;
    const auto scroll = [](double dx, double dy, P ph, bool precise = true, uint32_t mods = 0) {
        plat::Event e{.type = T::Scroll};
        e.dx      = dx;
        e.dy      = dy;
        e.phase   = ph;
        e.precise = precise;
        e.mods    = mods;
        return e;
    };
    {
        // Phase-less pixel deltas (Windows, X11): fires once, swallows the
        // rest, and an idle gap starts the next swipe.
        shell::SwipeNav n;
        CHECK(n.feed(scroll(-60, 0, P::None), 0) == A::Pass);
        CHECK(n.feed(scroll(-60, 0, P::None), 10) == A::Back);
        CHECK(n.feed(scroll(-60, 0, P::None), 20) == A::Swallow);
        CHECK(n.feed(scroll(150, 0, P::None), 400) == A::Forward);
    }
    {
        // Tilt-wheel notches.
        shell::SwipeNav n;
        CHECK(n.feed(scroll(1, 0, P::None, false), 0) == A::Pass);
        CHECK(n.feed(scroll(2, 0, P::None, false), 10) == A::Forward);
    }
    {
        // Momentum after the lift is not the swipe; after a jump the end
        // still reaches the list.
        shell::SwipeNav n;
        n.feed(scroll(0, 0, P::Begin), 0);
        CHECK(n.feed(scroll(-50, 0, P::Update), 1) == A::Pass);
        CHECK(n.feed(scroll(0, 0, P::End), 2) == A::Pass);
        CHECK(n.feed(scroll(-200, 0, P::Momentum), 3) == A::Pass);
        n.feed(scroll(0, 0, P::Begin), 10);
        CHECK(n.feed(scroll(-200, 0, P::Update), 11) == A::Back);
        CHECK(n.feed(scroll(-20, 0, P::Update), 12) == A::Swallow);
        CHECK(n.feed(scroll(0, 0, P::End), 13) == A::Pass);
    }
    {
        // A modifier held when the stream starts: not ours.
        shell::SwipeNav n;
        CHECK(n.feed(scroll(-200, 0, P::None, true, plat::ModCtrl), 0) == A::Pass);
    }
    {
        // Gestures with fewer than 3 fingers pass.
        shell::SwipeNav n;
        plat::Event     b{.type = T::GestureBegin};
        b.fingers = 2;
        n.feed(b, 0);
        plat::Event u{.type = T::GestureUpdate};
        u.dx = 300;
        CHECK(n.feed(u, 1) == A::Pass);
    }
    {
        // macOS's one-shot swipe: dx = +1 is back.
        shell::SwipeNav n;
        plat::Event     e{.type = T::SwipeGesture};
        e.dx = 1;
        CHECK(n.feed(e, 0) == A::Back);
        e.dx = -1;
        CHECK(n.feed(e, 0) == A::Forward);
        e.dx = 0;
        e.dy = 1;
        CHECK(n.feed(e, 0) == A::Pass);
    }
}

TEST("shortcuts: unread navigation follows Sidebar order and leaves plain Alt arrows untouched") {
    Harness h;
    const ConvRef eng = h.conv("C0ENG"), rel = h.conv("C0RELEASES");
    auto &sb = h.sh->sidebar();
    REQUIRE(sb.rowState(eng).bold && sb.rowState(rel).bold);
    const ConvRef first = sb.adjacentUnread(h.sh->current(), true);
    REQUIRE(first != kNoConv);
    h.chord(kAlt | kShift, K::Down);
    CHECK(h.sh->current() == first);
    CHECK(sb.selected() == first);
    CHECK(sb.adjacentUnread(first, true) != first);
    h.chord(kAlt | kShift, K::Up);
    CHECK(sb.selected() == h.sh->current());

    // The unread cursor is not changed by shortcut enumeration itself.
    const Ts cursor = h.store.conversation(rel).lastRead;
    (void)sb.adjacentUnread(rel, false);
    CHECK(h.store.conversation(rel).lastRead == cursor);
    h.chord(kCtrl, K::J);
    CHECK(h.sh->current() != kNoConv);
}

TEST("shortcuts: bindings that must not exist are gone") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    // Alt+Up/Down switched conversations.
    h.chord(kAlt, K::Down);
    h.chord(kAlt, K::Up);
    CHECK(h.sh->current() == design);
    // Up/Down on a focused sidebar row changed the conversation (the list
    // only scrolls).
    ui::View  *row  = nullptr;
    const auto find = [&](auto &self, ui::View *v) -> void {
        if (!row && v->visible() && v->role() == ui::Role::ListItem)
            row = v;
        for (size_t i = 0; i < v->childCount() && !row; ++i)
            self(self, v->child(i));
    };
    find(find, &h.sh->sidebar());
    REQUIRE(row != nullptr);
    row->focus();
    h.key(K::Down);
    h.key(K::Up);
    CHECK(h.sh->current() == design);
}

// ── Composer scope ──────────────────────────────────────────────────────────

TEST("shortcuts: the composer's formatting keys") {
    Harness    h;
    auto      &c     = h.composer();
    auto      &e     = h.edit();
    const auto fresh = [&](const char *text) {
        e.clear();
        e.insertText(text);
        e.selectAll();
    };
    fresh("word");
    h.chord(kCtrl, K::B);
    CHECK_STR(c.mrkdwn(), "*word*");
    fresh("word");
    h.chord(kCtrl, K::I);
    CHECK_STR(c.mrkdwn(), "_word_");
    fresh("word");
    h.chord(kCtrl | kShift, K::X);
    CHECK_STR(c.mrkdwn(), "~word~");
    fresh("word");
    h.chord(kCtrl | kShift, K::C);
    CHECK_STR(c.mrkdwn(), "`word`");
    fresh("word");
    h.chord(kCtrl, K::U); // underline markers are typed
    CHECK_STR(e.text(), "__word__");
    e.clear();
    h.chord(kCtrl, K::U);
    CHECK_STR(e.text(), "____");
    CHECK(e.caret() == 2);
    fresh(" x ");
    h.chord(kCtrl | kAlt | kShift, K::C);
    CHECK_STR(e.text(), "```\nx\n```");
    e.clear();
    h.chord(kCtrl | kAlt | kShift, K::C);
    CHECK_STR(e.text(), "```\n\n```");
    CHECK(e.caret() == 4);
    fresh("a\nb");
    h.chord(kCtrl | kShift, K::Num7);
    CHECK_STR(e.text(), "1. a\n2. b");
    fresh("a\nb");
    h.chord(kCtrl | kShift, K::Num8);
    CHECK_STR(e.text(), "- a\n- b");
    fresh("a");
    h.chord(kCtrl | kShift, K::Num9);
    CHECK_STR(e.text(), "> a");

    // Link: the "Add a link" popup.
    fresh("site");
    h.chord(kCtrl | kShift, K::U);
    CHECK(h.win->topPopup() != nullptr);
    h.win->closeAllPopups();
    pump();
    // Emoji picker.
    h.edit().focus();
    h.chord(kCtrl | kShift, K::Backslash);
    CHECK(h.win->topPopup() != nullptr);
    h.win->closeAllPopups();
    pump();
    // Attach file: the OS file dialog.
    h.edit().focus();
    REQUIRE(hooks().fileDialogRespond({}));
    h.chord(kCtrl, K::O);
    pump();
    plat::FileDialogDesc d;
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK(d.mode == plat::FileDialogDesc::Mode::OpenMultiple);
}

TEST("shortcuts: stubbed composer keys fall through as with the feature off") {
    Harness h;
    auto   &e = h.edit();
    e.insertText("ab");
    h.chord(kCtrl, K::Z); // no undo-send chip: the editor's undo
    CHECK(e.empty());
    h.chord(kCtrl | kShift, K::Space); // no speech-to-text: nothing
    CHECK(e.empty());
    CHECK(h.win->topPopup() == nullptr);
}

TEST("shortcuts: Enter sends, Shift+Enter breaks the line; the Ctrl+Enter option swaps them") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &e      = h.edit();
    const size_t  before = h.store.conversation(design).messages.size();
    e.insertText("one");
    h.chord(kShift, K::Enter);
    CHECK_STR(e.text(), "one\n");
    h.key(K::KpEnter);
    CHECK(e.empty());
    CHECK(h.store.conversation(design).messages.size() == before + 1);
    e.insertText("two");
    h.chord(kCtrl, K::Enter); // sends in both modes
    CHECK(e.empty());
    CHECK(h.store.conversation(design).messages.size() == before + 2);

    shell::shortcuts::setCtrlEnterSends(true);
    e.insertText("three");
    h.key(K::Enter);
    CHECK_STR(e.text(), "three\n");
    h.chord(kShift, K::Enter);
    CHECK_STR(e.text(), "three\n\n");
    h.chord(kCtrl, K::Enter);
    CHECK(e.empty());
    CHECK(h.store.conversation(design).messages.size() == before + 3);
}

TEST("shortcuts: Up in an empty composer edits my last message, Escape leaves the edit") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &c      = h.composer();
    h.edit().insertText("mine");
    h.key(K::Enter);
    // Until the send has landed (the fake answers after a delay): Up edits
    // that message, not an older one of mine.
    const Message *last     = nullptr;
    const int64_t  deadline = base::monotonicMs() + 3000;
    while (base::monotonicMs() < deadline) {
        pump(2);
        last = nullptr;
        for (const Message &m : h.store.conversation(design).messages)
            if (m.user == h.store.me && !m.pending)
                last = &m;
        if (last && last->text == "mine")
            break;
    }
    REQUIRE(last != nullptr);
    REQUIRE(last->text == "mine");
    const Ts ts = last->ts;
    h.edit().insertText("x");
    h.key(K::Up); // not empty: just the caret
    CHECK(c.editing() == 0);
    h.edit().clear();
    h.key(K::Up);
    CHECK(c.editing() == ts);
    h.key(K::Escape);
    CHECK(c.editing() == 0);
}

// ── Documented keys ─────────────────────────────────────────────────────────

TEST("shortcuts: Shift+Del never removes a Slack conversation") {
    Harness h;
    const ConvRef dm = h.conv("D0JONAS");
    REQUIRE(dm != kNoConv);
    h.sh->open(dm);
    pump();
    h.chord(kShift, K::Delete);
    CHECK(h.store.conversation(dm).member);
    h.edit().insertText("keep");
    h.edit().selectAll();
    h.chord(kShift, K::Delete);
    CHECK(h.store.conversation(dm).member);
}

// ── The shortcuts panel ─────────────────────────────────────────────────────

TEST("shortcuts: the panel shows while no conversation is open") {
    Store             store;
    fake::FakeBackend backend{store, app().platform()};
#ifdef MSGA_HAVE_MESSAGES
    screens::ImageCache images{app().platform()};
    screens::Context    ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
#else
    alignas(16) char noCache[16]{};
    screens::Context ctx{
        app(), store, backend, *reinterpret_cast<screens::ImageCache *>(noCache), {}, {}, {}, {}, {}
    };
#endif
    shell::Settings  settings;
    plat::WindowDesc d;
    d.size = {1200, 800};
    ui::Window   win(d);
    shell::Shell sh(ctx, win, settings, std::string());
    pump();
    // Find it by its title.
    bool       found = false;
    const auto walk  = [&](auto &self, ui::View *v) -> void {
        if (!v->visible())
            return;
        if (v->role() == ui::Role::Text &&
            static_cast<ui::Label *>(v)->text() == "Keyboard shortcuts")
            found = true;
        for (size_t i = 0; i < v->childCount(); ++i)
            self(self, v->child(i));
    };
    walk(walk, &win.root());
    CHECK(found);
}

// ── Text size ───────────────────────────────────────────────────────────────

namespace {
// Every shown text's size, by its text (rows scrolled off have none).
void textSizes(ui::View *v, std::map<std::string, std::set<std::pair<float, float>>> &out) {
    if (!v->visible())
        return;
    const ui::RectF r = v->windowRect();
    if (v->role() == ui::Role::Text && !v->accessibleName().empty() && r.w > 0)
        out[v->accessibleName()].insert({r.w, r.h});
    for (size_t i = 0; i < v->childCount(); ++i)
        textSizes(v->child(i), out);
}
} // namespace

TEST("text size: a change while running lays out like a start at that size") {
    std::map<std::string, std::set<std::pair<float, float>>> live, fresh, before;
    float                                                    rowLive = 0, rowFresh = 0;
    // The sidebar row holding the "design" channel's label.
    const auto                                               rowOf = [](Harness &h) -> ui::View                                               *{
        std::vector<ui::View *> stack{&h.sh->sidebar()};
        while (!stack.empty()) {
            ui::View *v = stack.back();
            stack.pop_back();
            if (v->role() == ui::Role::Text && v->accessibleName() == "design")
                return v->parent();
            for (size_t i = 0; i < v->childCount(); ++i)
                stack.push_back(v->child(i));
        }
        return nullptr;
    };
    {
        Harness h;
        textSizes(&h.win->root(), before);
        // View → Font size → Large (Shell's kAppMenuFontSize + 2).
        h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 12});
        pump(40); // the rebuilds wait for the style walk to end
        textSizes(&h.win->root(), live);
        if (ui::View *r = rowOf(h))
            rowLive = r->frame().h;
    }
    {
        Harness h(2); // started at Large
        pump(40);
        textSizes(&h.win->root(), fresh);
        if (ui::View *r = rowOf(h))
            rowFresh = r->frame().h;
    }
    app().setUserTextScale(1.f);
    pump();
    CHECK(rowFresh > 30);       // 30 at Medium
    CHECK(rowLive == rowFresh); // the sidebar's rows
    int compared = 0, grew = 0;
    for (const auto &[text, sizes] : live) {
        const auto f = fresh.find(text);
        if (f == fresh.end())
            continue;
        ++compared;
        bool same = false;
        for (const auto &s : sizes)
            same = same || f->second.count(s);
        if (!CHECK(same))
            std::fprintf(stderr, "  stale after a live change: \"%s\"\n", text.c_str());
        const auto b = before.find(text);
        grew += b != before.end() && *b->second.begin() != *sizes.begin();
    }
    CHECK(compared > 30); // the header, the sidebar and the messages
    CHECK(grew > 30);
}

TEST("text size: View → Font size in the menu bar applies at once") {
    Harness h;
    // Shell's kAppMenuFontSize + Settings::fontSize: 12 is Large.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 12});
    pump();
    CHECK(h.settings.fontSize == 2);
    CHECK(app().userTextScale() > 1.1f);
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 10});
    pump();
    CHECK(h.settings.fontSize == 0);
    CHECK(app().userTextScale() < 1.f);
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 11});
    pump();
    CHECK(h.settings.fontSize == 1);
    CHECK(app().userTextScale() == 1.f);
}

// ── Help menu ───────────────────────────────────────────────────────────────

namespace {
// How many shown texts read `text` in `v`'s tree.
int countText(ui::View *v, const std::string &text) {
    if (!v->visible())
        return 0;
    int n = v->role() == ui::Role::Text && static_cast<ui::Label *>(v)->text() == text;
    for (size_t i = 0; i < v->childCount(); ++i)
        n += countText(v->child(i), text);
    return n;
}
} // namespace

TEST("help menu: Keyboard shortcuts opens the table over the conversation") {
    Harness     h;
    // The first row the panel lists, by its action's name.
    std::string first;
    for (size_t i = 0; i < shell::shortcuts::tableSize() && first.empty(); ++i)
        if (shell::shortcuts::table()[i].inHelp)
            first = shell::shortcuts::table()[i].label;
    CHECK(!h.win->topPopup());
    // Shell's kAppMenuShortcuts; a second choice keeps the one dialog.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 20});
    pump();
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 20});
    pump();
    ui::Popup *p = h.win->topPopup();
    CHECK(p);
    if (p)
        CHECK(countText(p, first) == 1);
    CHECK(h.sh->current() == h.conv("C0DESIGN")); // the conversation stays open
    if (p)
        p->close();
    pump();
    // Closed, it opens again.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 20});
    pump();
    CHECK(h.win->topPopup());
}

TEST("help menu: the website opens msga.app") {
    Harness h;
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 22}); // kAppMenuWebsite
    std::string url;
    CHECK(hooks().lastOpenedUrl(&url));
    CHECK_STR(url, "https://msga.app");
}

TEST("app menu: About opens Settings on its About page") {
    Harness h;
    h.sh->handleAppEvent({.type = plat::EventType::AboutRequested});
    pump();
    settings::SettingsDialog *d = h.sh->settingsDialog();
    REQUIRE(d != nullptr);
    CHECK(d->page() == settings::SettingsDialog::Page::About);
    // Already open on another page: it turns to About.
    d->showPage(settings::SettingsDialog::Page::Appearance);
    h.sh->handleAppEvent({.type = plat::EventType::AboutRequested});
    pump();
    CHECK(h.sh->settingsDialog() == d);
    CHECK(d->page() == settings::SettingsDialog::Page::About);
}

TEST("app menu: Add workspace's submenu signs in to the chosen service") {
    Harness          h;
    std::vector<int> chosen;
    h.sh->addChoices   = [] { return std::vector<ui::MenuItem>{{1, "Slack"}, {2, "Claude Code"}}; };
    h.sh->onAddService = [&](int id) { chosen.push_back(id); };
    // Shell's kAppMenuAddService + the service's id.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 102});
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 101});
    pump();
    CHECK(chosen == std::vector<int>({2, 1}));
    CHECK(!h.win->topPopup()); // no menu at the rail's + on the way
}

TEST("keyboard: Activity Retry is reachable and retries the failed load") {
    Harness h;
    int     calls = 0;
    h.backend.onLoadActivity = [&](model::Backend::ActivityFilter, bool, std::string,
                                    model::Backend::ActivityDone done) {
        ++calls;
        if (calls == 1) {
            app().platform().post([done = std::move(done)]() mutable {
                model::Backend::ActivityFeed failed;
                failed.error = "ratelimited";
                done(false, std::move(failed));
            });
        } else {
            app().platform().post([&h, done = std::move(done)]() mutable {
                model::Backend::ActivityFeed feed;
                model::Backend::ActivityItem item;
                item.conv = h.store.findConversation("C0GENERAL");
                item.ts   = model::parseTs("1793818271.076489");
                feed.items.push_back(std::move(item));
                done(true, std::move(feed));
            });
        }
    };
    h.sh->showPage(shell::Shell::Page::Activity);
    shell::ActivityPage &page = *h.sh->activityPage();
    REQUIRE(until([&] { return page.canRetry(); }));
    ui::View *retry = findButton(&page, "Retry");
    REQUIRE(retry != nullptr);
    CHECK(retry->visible());
    REQUIRE(tabTo(*h.win, retry));
    h.key(K::Enter);
    REQUIRE(until([&] { return calls == 2 && !page.canRetry(); }));
    CHECK(page.itemCount() == 1);
}

TEST("keyboard: Threads controls are reachable and activate") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    REQUIRE(until([&] { return !page.refreshing() && page.cardCount() > 0; }));
    const ConvRef conv = page.card(0).conv();
    const Ts      root = page.card(0).root();
    const auto   *replies = h.store.replies(conv, root);
    REQUIRE(replies && !replies->empty());
    REQUIRE(h.backend.canMarkThreadUnread(conv, root));
    h.backend.markThreadUnread(conv, root, replies->back().ts);
    page.open();
    REQUIRE(until([&] { return !page.refreshing() && page.cardCount() > 0; }));

    ui::View *unread = findNamed(&page, "Unread only");
    REQUIRE(unread != nullptr);
    REQUIRE(tabTo(*h.win, unread));
    h.key(K::Space);
    pump();
    CHECK(page.unreadOnly());

    REQUIRE(page.markAllButton()->enabled());
    REQUIRE(tabTo(*h.win, page.markAllButton()));
    h.key(K::Enter);
    REQUIRE(until([&] { return h.store.unreadThreads() == 0; }));
    REQUIRE(until([&] { return !page.refreshing(); }));

    // "Show more threads" appears when the backend reports another page.
    int         requests = 0;
    std::string seen;
    page.setUnreadOnly(false);
    h.backend.onLoadThreadsView = [&](std::string cursor, model::Backend::ThreadsViewDone done) {
        ++requests;
        seen = cursor;
        app().platform().post([cursor, done = std::move(done)]() mutable {
            model::Backend::ThreadsView view;
            if (cursor.empty()) {
                view.hasMore    = true;
                view.nextCursor = "next-threads";
            }
            done(true, std::move(view));
        });
    };
    page.open();
    REQUIRE(until([&] { return requests == 1 && !page.refreshing(); }));
    ui::View *more = findButton(&page, "Show more threads");
    REQUIRE(more != nullptr);
    REQUIRE(more->visible());
    REQUIRE(tabTo(*h.win, more));
    h.key(K::Enter);
    REQUIRE(until([&] { return requests == 2 && seen == "next-threads"; }));
    CHECK_FALSE(more->visible());
}

TEST("keyboard: a Threads card Reply in thread is reachable and opens its composer") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    REQUIRE(until([&] { return !page.refreshing() && page.cardCount() > 0; }));
    shell::ThreadsPage::Card &card = page.card(0);
    ui::View *reply = card.replyButton();
    REQUIRE(reply != nullptr);
    CHECK(reply->visible());
    CHECK(reply->focusable());
    REQUIRE(tabTo(*h.win, reply));
    h.key(K::Enter);
    pump();
    REQUIRE(card.composer() != nullptr);
    CHECK(card.composer()->visible());
    CHECK_FALSE(card.replyButton()->visible());
    CHECK(card.composer()->edit().focused());
}

TEST("keyboard: Activity row read toggle, filter and paging are reachable") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Activity);
    shell::ActivityPage &page = *h.sh->activityPage();
    REQUIRE(until([&] { return page.itemCount() > 0; }));
    size_t unread = page.itemCount();
    for (size_t i = 0; i < page.itemCount(); ++i)
        if (page.item(i).unread) {
            unread = i;
            break;
        }
    REQUIRE(unread != page.itemCount());
    shell::ActivityPage::Row &row = page.row(unread);
    REQUIRE(row.unread());
    REQUIRE(tabTo(*h.win, &row));
    ui::View *read = row.readButton();
    REQUIRE(read != nullptr);
    CHECK(read->visible()); // shown when the row has keyboard focus
    REQUIRE(tabTo(*h.win, read));
    h.key(K::Enter);
    pump();
    CHECK_FALSE(row.unread());

    ui::View *unreadOnly = findNamed(&page, "Unread only");
    REQUIRE(unreadOnly != nullptr);
    REQUIRE(tabTo(*h.win, unreadOnly));
    h.key(K::Space);
    pump();
    CHECK(page.unreadOnly());
    REQUIRE(until([&] { return !page.refreshing(); }));

    int         requests = 0;
    std::string seen;
    h.backend.onLoadActivity = [&](model::Backend::ActivityFilter, bool, std::string cursor,
                                    model::Backend::ActivityDone done) {
        ++requests;
        seen = cursor;
        app().platform().post([cursor, done = std::move(done)]() mutable {
            model::Backend::ActivityFeed feed;
            if (cursor.empty())
                feed.nextCursor = "next-activity";
            done(true, std::move(feed));
        });
    };
    page.open();
    REQUIRE(until([&] { return requests == 1 && !page.refreshing(); }));
    ui::View *more = findButton(&page, "Show more");
    REQUIRE(more != nullptr);
    REQUIRE(more->visible());
    REQUIRE(tabTo(*h.win, more));
    h.key(K::Enter);
    REQUIRE(until([&] { return requests == 2 && seen == "next-activity"; }));
    CHECK_FALSE(more->visible());
}

TEST("keyboard: Files Go to message is reachable and activates") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    h.sh->open(design);
    pump();
    h.sh->showTab(shell::ConvTabs::kFiles);
    shell::FilesPage &fp = h.sh->filesPage();
    REQUIRE(until([&] { return fp.rowCount() > 0 && !fp.loading(); }));
    model::Ts  jumped = 0;
    const auto openMessage = h.ctx.openMessage;
    h.ctx.openMessage = [&](ConvRef c, model::Ts ts, model::Ts thread) {
        jumped = ts;
        if (openMessage)
            openMessage(c, ts, thread);
    };
    ui::View *goTo = findNamed(&fp, "Go to message");
    REQUIRE(goTo != nullptr);
    REQUIRE(tabTo(*h.win, goTo));
    CHECK(goTo->visible());
    h.key(K::Enter);
    REQUIRE(until([&] { return jumped != 0; }));
    pump();
    CHECK(h.sh->tabs().active() == shell::ConvTabs::kMessages);
    CHECK_FALSE(fp.visible());
    if (openMessage)
        h.ctx.openMessage = openMessage;
}
