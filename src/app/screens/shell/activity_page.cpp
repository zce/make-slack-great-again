#include "screens/shell/activity_page.h"

#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "gfx/icons_generated.h"
#include "app/screens/common/message_rules.h"
#include "screens/shell/header.h"
#include "screens/shell/quick_switcher.h"

using namespace ui;
using i18n::arg;
using i18n::tr;
using model::ConvRef;
using model::Ts;
using Kind = model::Backend::ActivityItem::Kind;

namespace shell {

namespace {

// The tabs, in the strip's order.
constexpr ActivityPage::Filter kTabs[] = {
    ActivityPage::Filter::All,
    ActivityPage::Filter::Dms,
    ActivityPage::Filter::Mentions,
    ActivityPage::Filter::Threads,
};

gfx::Icon kindIcon(Kind k) {
    switch (k) {
    case Kind::Mention:
        return gfx::Icon::AtSign;
    case Kind::Thread:
        return gfx::Icon::MessagesSquare;
    case Kind::Reaction:
        return gfx::Icon::Smile;
    case Kind::Dm:
        return gfx::Icon::MessageCircle;
    case Kind::Channel:
        return gfx::Icon::Hash;
    }
    return gfx::Icon::AtSign;
}

// A row action button that tells its row when focus enters or leaves, so
// the action is shown for keyboard focus as it is for the pointer.
class RowButton final : public Button {
public:
    RowButton(gfx::Icon icon, std::string tip) : Button(icon, std::move(tip)) {}
    prim::Fn<void()> onFocusChanged;
    bool             onEvent(Event &e) override {
        const bool taken = Button::onEvent(e);
        if (e.type == EventType::FocusIn || e.type == EventType::FocusOut) {
            auto cb = onFocusChanged;
            if (cb)
                cb();
        }
        return taken;
    }
};

// Where it happened, in words.
std::string contextText(const model::Store &st, const ActivityPage::Item &it) {
    const std::string where = searchConvLabel(st, it.conv);
    switch (it.kind) {
    case Kind::Mention:
        return arg(tr("Mention in %1"), where);
    case Kind::Thread:
        return arg(tr("Thread in %1"), where);
    case Kind::Reaction:
        return arg(
            tr("Reacted %1 to your message in %2"),
            searchPreview(st, ":" + it.reaction + ":"),
            where
        );
    case Kind::Dm:
        return st.conversation(it.conv).kind == model::ConvKind::Group
                   ? std::string(tr("Group message"))
                   : std::string(tr("Direct message"));
    case Kind::Channel:
        return arg(tr("New messages in %1"), where);
    }
    return where;
}

} // namespace

// ── Row ─────────────────────────────────────────────────────────────────────

ActivityPage::Row::Row(ActivityPage &page, size_t index) : _page(page), _index(index) {
    screens::Context   &ctx = page._ctx;
    const model::Store &st  = ctx.store;
    const Item         &it  = page._items[index];
    setLook({C::None, C::SurfaceHover, C::SurfaceHover, C::None, 0});
    setCursor(plat::Cursor::Hand);
    onClick = [this] { _page.activate(_index); };

    // A reaction is the reactor's; the rest, the message's author. A
    // message that couldn't be loaded: the conversation.
    const model::Message &m = it.message;
    std::string           who, picture;
    if (it.kind == Kind::Reaction && it.actor != model::kNoUser) {
        const model::User &u = st.user(it.actor);
        who                  = std::string(u.label());
        picture              = u.avatar;
    } else if (m.ts) {
        who     = std::string(screens::authorName(st, m));
        picture = screens::authorAvatar(st, m);
    } else {
        who = searchConvLabel(st, it.conv);
    }
    View *col = fillMessageRow(
        this,
        page._avatars,
        who,
        picture,
        base::dateTimeLabel(model::tsSecs(it.ts), ctx.backend().nowSecs())
    );
    style().padding(16, 12, 16, 12);
    const std::string text = m.ts ? searchPreview(st, m.text) : std::string();
    auto             *body = col->add<Label>(
        text.empty() ? std::string(tr("No preview available")) : text,
        Font::Body,
        m.ts ? C::Text : C::TextMuted
    );
    body->setMaxLines(2);
    auto *line = col->add<View>();
    line->style().row().spacing(6).items(Align::Center).margins(0, 4, 0, 0);
    line->add<IconView>(kindIcon(it.kind), 13, C::TextMuted);
    _context = line->add<Label>(contextText(st, it), Font::Small, C::TextMuted);
    _context->setMaxLines(1);
    _context->style().shrink = 1;

    // The unread mark (its count of new messages, else a dot), and in its
    // place while hovered the read toggle.
    auto *side = add<View>();
    side->style().row().items(Align::Center).noShrink();
    _badge               = side->add<Badge>(0, C::Accent, C::AccentText);
    auto *read           = side->add<RowButton>(gfx::Icon::Check, std::string(tr("Mark as read")));
    _readBtn             = read;
    read->onFocusChanged = [this] { refreshLook(); };
    _readBtn->onClick    = [this] { _page.toggleRead(_index); };
    refreshLook();
}

bool ActivityPage::Row::unread() const {
    return _index < _page._items.size() && _page._items[_index].unread;
}

std::string ActivityPage::Row::context() const {
    return _context->text();
}

bool ActivityPage::Row::onEvent(Event &e) {
    if (e.type == EventType::PointerEnter || e.type == EventType::PointerLeave ||
        e.type == EventType::FocusIn || e.type == EventType::FocusOut) {
        const bool r = Clickable::onEvent(e);
        refreshLook();
        return r;
    }
    if (e.type == EventType::ContextMenu) {
        if (_index >= _page._items.size())
            return true;
        const Item &it = _page._items[_index];
        _page.messageMenu(it.conv, it.ts ? it.ts : it.thread, it.thread, e.windowPos);
        return true;
    }
    return Clickable::onEvent(e);
}

void ActivityPage::Row::refreshLook() {
    if (_index >= _page._items.size()) {
        _badge->setVisible(false);
        _readBtn->setVisible(false);
        return;
    }
    const Item &it    = _page._items[_index];
    ui::View   *focus = window() ? window()->focusView() : nullptr;
    const bool  here  = hovered() || (focus && isAncestorOf(focus));
    _badge->setCount(it.unread && it.count > 1 ? it.count : 0);
    _badge->setDot(it.unread && it.count <= 1);
    _badge->setVisible(it.unread && !here);
    _readBtn->setIcon(it.unread ? gfx::Icon::Check : gfx::Icon::Mail);
    _readBtn->setTooltip(it.unread ? tr("Mark as read") : tr("Mark as unread"));
    _readBtn->setVisible(here);
    update();
}

// ── Page ────────────────────────────────────────────────────────────────────

ActivityPage::ActivityPage(screens::Context &ctx, Avatars &avatars)
    : OverviewPage(ctx, avatars, tr("Activity")) {
    // Tabs occupy the content strip directly beneath the global titlebar.
    auto tabs = std::make_unique<TabStrip>();
    _tabs     = tabs.get();
    adopt(std::move(tabs), 0);
    _tabs->setAccentLook();
    _tabs->addTab(tr("All"));
    _tabs->addTab(gfx::Icon::MessageCircle, tr("DMs"));
    _tabs->addTab(gfx::Icon::AtSign, tr("Mentions"));
    _tabs->addTab(gfx::Icon::MessagesSquare, tr("Threads"));
    _tabs->onSelect = [this](int i) {
        _filter = kTabs[i];
        reload(true);
    };

    // Filters belong on the right of the content tab strip, not in a
    // second toolbar row. The list starts directly below this strip.
    _tabs->add<View>()->style().flex(1);
    _unread = _tabs->add<ui::CheckBox>(tr("Unread only"));
    _unread->style().alignSelf(Align::Center).margins(0, 0, 20, 0);
    _unread->onChange = [this](bool on) { setUnreadOnly(on); };
    View *content = _scroll->content();
    content->style().padding(24, 20, 24, 24).spacing(16);

    // One bordered card holds the rows (hairlines between them).
    _card = _list->add<View>();
    _card->setBackground(C::Surface, 8);
    _card->setBorder(C::Border);
    _card->setClipChildren(true);
    _card->setVisible(false);
    _more = _list->add<Button>(tr("Show more"), Button::Kind::Secondary, Button::Form::Small);
    _more->style().alignSelf(Align::Start);
    _more->setVisible(false);
    _more->onClick = [this] { showMore(); };
}

void ActivityPage::setFilter(Filter f) {
    for (int i = 0; i < int(std::size(kTabs)); ++i)
        if (kTabs[i] == f && _tabs->active() != i) {
            _tabs->setActive(i);
            _filter = f;
            reload(true);
        }
}

void ActivityPage::setUnreadOnly(bool on) {
    if (on == _unreadOnly)
        return;
    _unreadOnly = on;
    _unread->setChecked(on);
    reload(true);
}

void ActivityPage::open() {
    reload();
}

void ActivityPage::clear() {
    closeMenu();
    ++_generation; // an answer in flight is dropped
    _loading = false;
    setRefreshing(false);
    setRetry({});
    _nextCursor.clear();
    _items.clear();
    rebuild();
    setStatus({});
}

void ActivityPage::reload(bool filterChanged) {
    if (filterChanged)
        closeMenu();
    else
        invalidateMenuRequest();
    if (_loading && !filterChanged)
        return; // Refresh is single-flight; a tab switch supersedes the old request.
    if (filterChanged) {
        ++_generation;
        _loading = false;
        _items.clear();
        _nextCursor.clear();
        rebuild();
    }
    loadPage({});
}

void ActivityPage::showMore() {
    if (!_nextCursor.empty())
        loadPage(_nextCursor);
}

void ActivityPage::loadPage(std::string cursor) {
    if (_loading)
        return;
    _loading = true;
    setRefreshing(true);
    setRetry({});
    _more->setEnabled(false);
    const bool first = cursor.empty();
    if (first && _items.empty())
        setStatus(tr("Loading activity…"));
    const uint32_t     gen   = ++_generation;
    std::weak_ptr<int> alive = _alive;
    _ctx.backend().loadActivity(
        _filter,
        _unreadOnly,
        std::move(cursor),
        [this, alive, gen, first](bool ok, model::Backend::ActivityFeed page) {
            if (alive.expired() || gen != _generation)
                return;
            _loading = false;
            setRefreshing(false);
            _more->setEnabled(true);
            if (!ok) {
                setRetry([this, first] {
                    loadPage(first ? std::string() : _nextCursor);
                });
                // Slack's code with it: the one clue a report can carry.
                setStatus(
                        page.error.empty()
                            ? std::string(tr("Couldn't load activity. Try again later."))
                            : str::concat(
                                  {tr("Couldn't load activity. Try again later."),
                                   " (",
                                   page.error,
                                   ")"}
                              )
                    );
                return;
            }
            setRetry({});
            if (first) {
                _items.clear();
                _nextCursor.clear();
                _card->clearChildren();
                _rows.clear();
            }
            const size_t from = _items.size();
            for (Item &it : page.items)
                if (it.conv < _ctx.store().conversationCount())
                    _items.push_back(std::move(it));
            _nextCursor = std::move(page.nextCursor);
            addRows(from); // "Show more" keeps the rows already shown
            setStatus(
                !_items.empty() ? std::string()
                : _unreadOnly   ? std::string(tr("You're all caught up."))
                                : std::string(
                                      tr("Mentions, replies, reactions and direct "
                                         "messages will appear here.")
                                  )
            );
        }
    );
}

void ActivityPage::rebuild() {
    invalidateMenuRequest();
    _card->clearChildren();
    _rows.clear();
    addRows(0);
}

void ActivityPage::addRows(size_t from) {
    _namedRev = _ctx.store().namedRevision();
    for (size_t i = from; i < _items.size(); ++i) {
        if (i)
            _card->add<Separator>(false, C::Border);
        _rows.push_back(_card->add<Row>(*this, i));
    }
    _card->setVisible(!_items.empty());
    _more->setVisible(!_nextCursor.empty());
}

// Names and avatars that arrive later (users resolved after the page
// came) redraw the rows; presence and placeholders don't show in them.
void ActivityPage::onChange(const model::Change &ch) {
    if (ch.kind == model::ChangeKind::Users && visible() && !_items.empty() &&
        _ctx.store().namedRevision() != _namedRev)
        rebuildSoon();
}

void ActivityPage::activate(size_t i) {
    if (i >= _items.size())
        return;
    Item &it = _items[i];
    if (it.unread) {
        _ctx.backend().setActivityRead(it, true);
        it.unread = false;
    }
    if (onOpenMessage)
        onOpenMessage(it.conv, it.ts ? it.ts : it.thread, it.thread);
}

void ActivityPage::toggleRead(size_t i) {
    if (i >= _items.size())
        return;
    Item &it  = _items[i];
    it.unread = !it.unread;
    _ctx.backend().setActivityRead(it, !it.unread);
    if (i < _rows.size())
        _rows[i]->refreshLook();
}

} // namespace shell
