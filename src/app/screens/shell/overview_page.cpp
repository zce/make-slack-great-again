#include "screens/shell/overview_page.h"

#include "screens/shell/shell_text.h"
#include "base/i18n.h"
#include "prim/fn.h"
#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/message_list.h"
#endif

using namespace ui;
using i18n::tr;

namespace shell {

namespace {

// The card geometry: the message list's avatar, the chat rows'
// rhythm (spacing.sm around a row, spacing.xs under the name line).
constexpr float kAvatar = 36, kAvatarRadius = 4, kAvatarGap = 10;
constexpr float kRowPadV = 4, kHdrGap = 2;

} // namespace

// ── TextLink ────────────────────────────────────────────────────────────────

TextLink::TextLink(std::string text, Font f, C c, bool underline)
    : _text(std::move(text)), _font(f), _color(c), _underline(underline) {
    setLook({C::None, C::None, C::None, C::None, 0});
    setRole(Role::Button);
    setCursor(plat::Cursor::Hand);
    style().row().alignSelf(Align::Start);
    _label = add<Label>();
    _label->setMaxLines(1);
    refreshLook();
}

void TextLink::setText(std::string text) {
    if (text == _text)
        return;
    _text = std::move(text);
    refreshLook();
    invalidateLayout();
}

bool TextLink::onEvent(Event &e) {
    if (e.type == EventType::PointerEnter || e.type == EventType::PointerLeave)
        refreshLook();
    return Clickable::onEvent(e);
}

void TextLink::refreshLook() {
    text::Style st = font(_font);
    // The link button turns accent.hover when hovered.
    st.color       = themed(_underline && hovered() ? C::AccentHover : _color);
    st.underline   = _underline || hovered();
    setStyledText(_label, _text, st);
}

// ── The page ────────────────────────────────────────────────────────────────

OverviewPage::OverviewPage(screens::Context &ctx, Avatars &avatars, std::string title)
    : _ctx(ctx), _avatars(avatars) {
    style().column().flex(1);
    // The Shell's unified title bar owns page titles. Overview content
    // begins directly with tabs/filters (Activity) or the scrollable cards.
    (void)title;
    _scroll = add<ScrollView>();
    _scroll->setClickFocus(true); // a click or the wheel, and its keys scroll it
    _scroll->style().flex(1);
    View *content = _scroll->content();
    content->style().padding(24).spacing(24);
    _status = content->add<Label>("", Font::Body, C::TextMuted);
    _status->setAlign(text::LayoutOptions::Align::Center);
    _status->style().padding(24);
    _status->setVisible(false);
    _retry = content->add<Button>(i18n::tr("Retry"), Button::Kind::Secondary, Button::Form::Small);
    _retry->style().alignSelf(Align::Center);
    _retry->setVisible(false);
    _retry->onClick = [this] { retry(); };
    _list = content->add<View>();
    _list->style().spacing(24);
    _observer = ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        onChange(ch);
    });
}

OverviewPage::~OverviewPage() {
    _ctx.store.unobserve(_observer);
}

void OverviewPage::paint(gfx::Painter &p) {
    p.fillRect(bounds(), color(C::Surface));
    View::paint(p);
}

void OverviewPage::rebuildSoon() {
    if (_rebuildQueued)
        return;
    _rebuildQueued           = true;
    std::weak_ptr<int> alive = _alive;
    _ctx.app.platform().post([this, alive] {
        if (alive.expired())
            return;
        _rebuildQueued = false;
        if (visible())
            rebuild();
    });
}

void OverviewPage::setStatus(std::string text) {
    _statusText = std::move(text);
    _status->setText(_statusText);
    _status->setVisible(!_statusText.empty());
}

void OverviewPage::setRetry(std::function<void()> action) {
    _retryAction = std::move(action);
    _retry->setVisible(bool(_retryAction));
}

void OverviewPage::setRefreshing(bool loading) {
    if (_refreshing == loading)
        return;
    _refreshing = loading;
    if (onRefreshStateChanged)
        onRefreshStateChanged();
}

void OverviewPage::messageMenu(model::ConvRef conv, model::Ts ts, model::Ts thread, PointF at) {
#ifdef MSGA_HAVE_MESSAGES
    const uint32_t ask = ++_menuAsk;
    if (const model::Message *m = _ctx.store().findMessage(conv, ts)) {
        std::vector<model::Message> copy;
        copy.push_back(m->clone());
        if (_menuPopup) {
            ui::Menu *old = _menuPopup;
            _menuPopup     = nullptr;
            if (old->window())
                old->close();
        }
        if (!_menu) {
            _menu = add<screens::MessageList>(_ctx);
            _menu->setVisible(false);
        }
        auto *list = static_cast<screens::MessageList *>(_menu);
        list->showFixed(conv, std::move(copy), true);
        ui::Menu *menu = nullptr;
        if (list->openMenu(ts, at, {}, &menu) && menu) {
            _menuPopup = menu;
            std::weak_ptr<int> alive = _alive;
            menu->onClosed = [this, alive, menu] {
                if (!alive.expired() && _menuPopup == menu)
                    _menuPopup = nullptr;
            };
        }
        return;
    }
    auto loaded = [=, this, alive = std::weak_ptr(_alive), ws = _ctx.store().workspaceId](
                      bool ok, model::Message m
                  ) {
        if (alive.expired() || ask != _menuAsk || _ctx.store().workspaceId != ws ||
            window()->topPopup([](const Popup &p) { return p.modal(); }))
            return; // too late: something else is on screen, or was asked for
        const model::Ts root = m.isReply() ? m.threadTs : thread; // the page may not know it
        if (ok && m.ts && !m.isReply()) // on its own, as a jump to an old message keeps it
            _ctx.store().setThreadRoot(conv, std::move(m));
        if (ok && (root != thread || _ctx.store().findMessage(conv, ts)))
            messageMenu(conv, ts, root, at);
        else if (_ctx.backend.onError)
            _ctx.backend.onError(tr("Couldn't find the message."));
    };
    if (thread && thread != ts)
        _ctx.backend().loadThread(conv, thread, [loaded](bool ok, const std::string &) {
            loaded(ok, {});
        });
    else
        _ctx.backend().loadMessage(conv, ts, loaded);
#endif
}

void OverviewPage::invalidateMenuRequest() {
#ifdef MSGA_HAVE_MESSAGES
    ++_menuAsk;
#endif
}

void OverviewPage::closeMenu() {
#ifdef MSGA_HAVE_MESSAGES
    ++_menuAsk;
    if (_menuPopup) {
        ui::Menu *p = _menuPopup;
        _menuPopup   = nullptr;
        if (p->window())
            p->close();
    }
    if (_menu)
        static_cast<screens::MessageList *>(_menu)->clear();
#endif
}

// Hidden (another page, conversation or workspace): lets go of the message.
void OverviewPage::visibilityChanged(bool on) {
    if (!on)
        closeMenu();
}

// ── Card parts ──────────────────────────────────────────────────────────────

View *
cardHeader(View *parent, const model::Store &st, model::ConvRef conv, prim::Fn<void()> onOpen) {
    auto *row = parent->add<View>();
    row->style().row().spacing(4).items(Align::Center);
    row->add<IconView>(convIcon(st.conversation(conv)), 15, C::Text);
    row->add<TextLink>(st.displayName(conv), Font::BodyBold, C::Text, false)->onClick =
        std::move(onOpen);
    return row;
}

View *cardBody(View *card) {
    auto *body = card->add<View>();
    body->setBackground(C::Surface, 8);
    body->setBorder(C::Border);
    body->style().padding(24, 16, 24, 16).spacing(4);
    return body;
}

View *fillMessageRow(
    View              *row,
    Avatars           &avatars,
    const std::string &who,
    const std::string &picture,
    const std::string &time
) {
    row->style().row().spacing(kAvatarGap).padding(0, kRowPadV, 0, kRowPadV).items(Align::Start);
    auto *av = row->add<Avatar>();
    av->style().size(kAvatar, kAvatar).noShrink();
    av->setRadius(kAvatarRadius);
    av->setPlaceholder(C::PresenceAway);
    av->setInitial(who);
    if (!picture.empty())
        av->setBitmap(avatars.get(picture, int(kAvatar * 2)));
    auto *col = row->add<View>();
    col->style().flex(1).spacing(kHdrGap);
    col->style().shrink = 1;
    if (time.empty()) { // the name alone
        col->add<Label>(who, Font::BodySemibold)->setMaxLines(1);
        return col;
    }
    auto *hdr = col->add<View>();
    hdr->style().row().spacing(8).items(Align::Center);
    auto *n = hdr->add<Label>(who, Font::BodySemibold);
    n->setMaxLines(1);
    n->style().shrink = 1;
    hdr->add<Label>(time, Font::Small, C::TextMuted)->style().noShrink();
    return col;
}

} // namespace shell
