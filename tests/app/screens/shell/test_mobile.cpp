// The phone interface's shell (screens/shell/shell_mobile.cpp, MSGA_MOBILE
// builds only): one pane at a time, and the way back through them.
#include "app/fake/fake_backend.h"
#include "base/time.h"
#include "plat/testing.h"
#include "screens/settings/settings_dialog.h"
#include "screens/shell/composer.h"
#include "screens/shell/activity_page.h"
#include "screens/shell/header.h"
#include "screens/shell/overview_page.h"
#include "screens/shell/saved_page.h"
#include "screens/shell/scheduled_page.h"
#include "screens/shell/shell.h"
#include "screens/shell/threads_page.h"
#include "support/test.h"
#include "ui/scroll.h"

#include "app/screens/messages/image_cache.h"
#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/message_list.h"
#endif

#include <memory>

using namespace model;

namespace {

ui::App &app() {
    static std::unique_ptr<ui::App> a = [] {
        std::string err;
        return ui::App::create(&err);
    }();
    return *a;
}

void pump(int n = 10) {
    for (int i = 0; i < n; ++i)
        app().pump(2);
}

bool shown(const ui::View *v) {
    while (v && v->visible())
        v = v->parent();
    return !v;
}

struct PhoneBackend : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;
    bool scheduledSend = false;
    Capabilities capabilities() const override {
        Capabilities c  = fake::FakeBackend::capabilities();
        c.scheduledSend = scheduledSend;
        return c;
    }
};

struct Phone {
    Store                         store;
    PhoneBackend                  backend{store, app().platform()};
    screens::ImageCache           images{app().platform()};
    screens::Context              ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
    shell::Settings               settings;
    std::unique_ptr<ui::Window>   win;
    std::unique_ptr<shell::Shell> sh;

    Phone() {
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        const int64_t end = base::monotonicMs() + 10000;
        while (!done && base::monotonicMs() < end)
            app().pump(5);
        plat::WindowDesc d;
        d.size        = {390, 844};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh            = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        pump();
    }
    ConvRef design() const { return store.findConversation("C0DESIGN"); }
    bool    list() { return shown(&sh->sidebar()) && shown(sh->rail()); }
    bool    chat() { return shown(sh->messagesView()); }
    float   right(const ui::View &v) {
        const ui::RectF r = v.windowRect();
        return r.x + r.w;
    }
};

ui::View *findVisibleNamed(ui::View *v, std::string_view name) {
    if (!v->visible())
        return nullptr;
    if (v->accessibleName() == name)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findVisibleNamed(v->child(i), name))
            return f;
    return nullptr;
}

bool overlaps(const ui::RectF &a, const ui::RectF &b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

} // namespace

TEST("mobile: starts on the channel list, alone and as wide as the window") {
    Phone p;
    CHECK(p.list());
    CHECK(!p.chat());
    CHECK(p.right(p.sh->sidebar()) == p.win->size().w);
    CHECK(!p.sh->mobileBack()); // nothing further back
    CHECK(p.list());
}

TEST("mobile: a conversation takes the window, Back returns to the list") {
    Phone p;
    p.sh->open(p.design());
    pump();
    CHECK(p.chat());
    CHECK(!p.list());
    CHECK(shown(&p.sh->header()));
    CHECK(p.right(*p.sh->messagesView()) <= p.win->size().w);
    CHECK(p.win->focusView() != &p.sh->composer().edit()); // no keyboard unasked
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(p.list());
    CHECK(!p.chat());
    // The same row again (still the open conversation).
    p.sh->open(p.design());
    pump();
    CHECK(p.chat());
}

#ifdef MSGA_HAVE_MESSAGES
TEST("permalinks: returning to the list then linking to the same chat reveals its messages") {
    Phone p;
    p.sh->open(p.design());
    pump();
    const Ts ts = p.store.conversation(p.design()).messages.front().ts;
    REQUIRE(p.sh->mobileBack());
    pump();
    REQUIRE(p.list() && !p.chat());
    p.sh->jumpToMessage(p.design(), ts, 0);
    pump();
    CHECK(p.chat() && !p.list());
    CHECK(static_cast<screens::MessageList *>(p.sh->messagesView())->flashing(ts));
}
#endif

TEST("mobile: a thread covers the messages and their header; Back closes it first") {
    Phone p;
    p.sh->open(p.design());
    pump();
    Ts root = 0;
    for (const Message &m : p.store.conversation(p.design()).messages)
        if (m.replyCount > 0)
            root = m.ts;
    REQUIRE(root != 0);
    p.sh->openThread(p.design(), root);
    pump();
    CHECK(p.sh->threadOpen());
    CHECK(!p.chat());
    CHECK(!shown(&p.sh->header()));
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(!p.sh->threadOpen());
    CHECK(p.chat());
    CHECK(shown(&p.sh->header()));
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(p.list());
}

TEST("mobile: a page opens over the list and goes back to it") {
    Phone p;
    p.sh->showPage(shell::Shell::Page::Threads);
    pump();
    CHECK(p.sh->pageOpen(shell::Shell::Page::Threads));
    CHECK(!p.list());
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(p.list());
}

TEST("mobile: Settings covers the window; Back closes it and leaves the list") {
    Phone p;
    p.sh->openSettings();
    pump();
    CHECK(p.sh->settingsDialog() != nullptr);
    CHECK(p.sh->mobileBack());
    pump(30);
    CHECK(p.sh->settingsDialog() == nullptr);
    CHECK(p.list());
}

TEST("mobile: a sideways swipe on the theme cards moves them, not the page back") {
    using P = plat::ScrollPhase;
    Phone p;
    p.sh->openSettings();
    pump();
    // The section list comes first; a tap opens the page.
    app().platform().testHooks()->injectPointerMove(p.win->native(), {100, 75});
    for (bool down : {true, false})
        app().platform().testHooks()->injectButton(p.win->native(), plat::Button::Left, down);
    pump();
    ui::View *card = p.sh->settingsDialog()->find("Light Purple");
    REQUIRE(card != nullptr);
    auto *strip = static_cast<ui::HScroll *>(card->parent()->parent());
    REQUIRE(strip->canScroll());
    const ui::RectF r = card->windowRect();
    app().platform().testHooks()->injectPointerMove(p.win->native(), {r.x + 20, r.y + 20});
    app().platform().testHooks()->injectPhasedScroll(p.win->native(), 0, 0, P::Begin);
    for (int i = 0; i < 10; ++i)
        app().platform().testHooks()->injectPhasedScroll(p.win->native(), 20, 0, P::Update);
    pump();
    CHECK(strip->scrollOffset() > 100); // the last card
    for (int i = 0; i < 20; ++i)
        app().platform().testHooks()->injectPhasedScroll(p.win->native(), -20, 0, P::Update);
    pump();
    CHECK(strip->scrollOffset() == 0);
    CHECK(p.sh->settingsDialog() != nullptr); // no Back
}

TEST("mobile: every overview page has a usable Back header above its content and tabs") {
    Phone p;
    p.backend.scheduledSend = true;
    const ui::RectF window{0, 0, p.win->size().w, p.win->size().h};
    const struct {
        shell::Shell::Page page;
        shell::OverviewPage *(*view)(Phone &);
    } pages[] = {
        {shell::Shell::Page::Activity,
         [](Phone &x) -> shell::OverviewPage * { return x.sh->activityPage(); }},
        {shell::Shell::Page::Threads,
         [](Phone &x) -> shell::OverviewPage * { return x.sh->threadsPage(); }},
        {shell::Shell::Page::Saved,
         [](Phone &x) -> shell::OverviewPage * { return x.sh->savedPage(); }},
        {shell::Shell::Page::Scheduled,
         [](Phone &x) -> shell::OverviewPage * { return x.sh->scheduledPage(); }},
    };
    for (const auto &item : pages) {
        p.sh->showPage(item.page);
        pump();
        CHECK(p.sh->pageOpen(item.page));
        CHECK(!p.list());
        shell::OverviewPage *page = item.view(p);
        REQUIRE(page != nullptr);
        // Back sits in a dedicated header row at index 0; the page's own
        // scroll view (and Activity's tabs) follows, never inside them.
        REQUIRE(page->childCount() >= 2);
        CHECK(page->child(0) != &page->scroll());
        if (item.page == shell::Shell::Page::Activity) {
            shell::TabStrip &tabs = p.sh->activityPage()->tabs();
            REQUIRE(page->childCount() >= 3);
            CHECK(page->child(1) == &tabs);
            CHECK(page->child(2) == &page->scroll());
        } else {
            CHECK(page->child(1) == &page->scroll());
        }
        ui::View *back = findVisibleNamed(page, "Back");
        REQUIRE(back != nullptr);
        CHECK(back->role() == ui::Role::Button);
        const ui::RectF br = back->windowRect();
        CHECK(br.w >= 44 - 0.5f);
        CHECK(br.h >= 44 - 0.5f);
        CHECK(br.x >= window.x - 0.5f && br.y >= window.y - 0.5f);
        CHECK(br.x + br.w <= window.x + window.w + 0.5f);
        CHECK(br.y + br.h <= window.y + window.h + 0.5f);
        if (item.page == shell::Shell::Page::Activity) {
            shell::TabStrip &tabs = p.sh->activityPage()->tabs();
            const ui::RectF tr = tabs.windowRect();
            CHECK(tr.y >= page->child(0)->windowRect().y + page->child(0)->windowRect().h - 0.5f);
            CHECK(!overlaps(br, tr));
            for (size_t i = 0; i < tabs.tabCount(); ++i)
                if (tabs.tab(i)->visible())
                    CHECK(!overlaps(br, tabs.tab(i)->windowRect()));
        }
        // A real pointer click on its centre goes back to the list.
        const ui::PointF center{br.x + br.w / 2, br.y + br.h / 2};
        auto *hooks = app().platform().testHooks();
        REQUIRE(hooks != nullptr);
        hooks->injectPointerMove(p.win->native(), plat::Point{center.x, center.y});
        hooks->injectButton(p.win->native(), plat::Button::Left, true);
        hooks->injectButton(p.win->native(), plat::Button::Left, false);
        pump();
        CHECK(!p.sh->pageOpen(item.page));
        CHECK(!shown(page));
        CHECK(p.list());
    }
}
