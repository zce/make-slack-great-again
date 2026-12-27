#include "screens/shell/sidebar.h"
#include "ui/form_factor.h"

#include "screens/common/tag_badge.h"
#include "screens/messages/image_cache.h"

#include "base/crypto.h"
#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "gfx/icons_generated.h"
#include "screens/shell/context_menus.h"
#include "screens/shell/header.h"
#include "screens/shell/nav_chrome.h"
#include "screens/shell/shell_text.h"
#include "screens/shell/sidebar_footer.h"
#include "screens/shell/sidebar_model.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>
#include "prim/fn.h"
#include "prim/sort.h"

using namespace ui;
using gfx::Icon;
using i18n::tr;
using model::ConvKind;
using model::ConvRef;
using model::kNoConv;
using model::tsSecs;

namespace shell {

namespace {
// The list's metrics: one row height for everything (scaled with
// the text size), an 8 px inset above the first row, pills inset 8 px from the
// list's edges; icons at kPadH, labels and conversation content at 32.
constexpr float kRowHBase = kMobile ? 44 : 32, kTopPad = 8, kPill = 8, kPadH = 14, kContentX = 34;
constexpr float kNavRowGap = 2;constexpr int   kAvatarPx = 40; // 20 logical, sharp at 2x

// The text's scale (ui::font's: the OS's and the app's own).
float rowH() {
    const auto *a = app();
    // Display DPR is applied by the painter, not to logical layout metrics.
    // OS and in-app text preferences do change the glyph's logical size:
    // allow the row to grow with those preferences instead of clipping text.
    const double textScale =
        a ? (a->settings().textScale > 0 ? a->settings().textScale : 1.0) * a->userTextScale() : 1.0;
    return std::round(kRowHBase * std::max(1.0, textScale));
}

void followTextRowHeight(View *row) {
    row->style().height(rowH());
}

// A row's label and icon: the selected pill's ink, bright, or dim.
C ink(bool selected, bool bright) {
    return selected ? C::SidebarSelectedText : bright ? C::SidebarText : C::SidebarTextMuted;
}

// A row on the list's pill: inset kPill from the edges, the content at
// kContentX; selected, the selected pill.
void pillRow(Clickable *r) {
    r->setLook({C::None, C::SidebarHover, C::SidebarHover, C::SidebarSelected, 6, C::SidebarText});
    r->setRole(Role::ListItem);
    r->style().row().height(rowH()).margins(kPill, 0, kPill, 0).items(Align::Center);
    r->style().padding(kContentX - kPill, 0, 6, 0);
    followTextRowHeight(r);
}

// The 20 px rounded avatar rows show, its placeholder the away grey.
Avatar *smallAvatar(View *parent) {
    auto *a = parent->add<Avatar>();
    a->style().size(20, 20);
    a->setRadius(5);
    a->setPlaceholder(C::PresenceAway);
    return a;
}

// Rows that change colour on hover (repainted bright).
class HoverRow : public Clickable {
public:
    void styleChanged() override {
        Clickable::styleChanged();
        followTextRowHeight(this);
        invalidateLayout();
    }
    bool onEvent(Event &e) override {
        if (e.type == EventType::PointerEnter || e.type == EventType::PointerLeave) {
            refreshLook();
            return false;
        }
        return Clickable::onEvent(e);
    }
    virtual void refreshLook() { update(); }
};

// Overview destinations are navigation actions, not collapsible list
// sections or conversation rows. Give them their own type scale and vertical
// spacing, while aligning icons and labels to the section headers below.
class NavRow final : public HoverRow {
public:
    NavRow(Icon i, const char *text) : icon(i) {
        setLook({C::None, C::SidebarHover, C::SidebarHover, C::SidebarSelected, 6});
        setRole(Role::Button);
        style().row().height(rowH()).margins(kPill, kNavRowGap, kPill, kNavRowGap).items(Align::Center);
        style().padding(kContentX - kPill, 0, 8, 0);
        followTextRowHeight(this);
        label = add<Label>(text, Font::Control, C::SidebarTextMuted);
        label->setMaxLines(1);
    }
    void refreshLook() override {
        label->setFont(checked() || unread ? Font::ControlBold : Font::Control);
        label->setColor(ink(checked(), hovered() || unread));
        update();
    }
    void paint(gfx::Painter &p) override {
        HoverRow::paint(p);
        const float s = 13, y = snapPx((height() - s) / 2);
        gfx::drawIcon(
            p, icon, {kPadH - kPill + 0.5f, y, s, s},
            color(ink(checked(), hovered() || unread))
        );
    }
#ifdef MSGA_MULTIBACKEND
    // Threads: unread mentions in followed threads, a red count at the end
    // (made on first use; defined after CountBadge). Mattermost's alone.
    void              setMentions(int n);
    class CountBadge *badge = nullptr;
#endif
    Icon   icon;
    Label *label  = nullptr;
    // Threads: followed threads with unread replies (Store::unreadThreads),
    // or mentions in them; Activity: unread items in the feed
    // (Store::unreadActivity).
    bool   unread = false;
};

// The "+" and the "⋮" (More actions) on a section header: shown while the
// header is hovered. `at` is where the press was (the menus open at the
// cursor); a right click on it does the same as a left one.
class HeaderButton final : public Clickable {
public:
    HeaderButton(Icon i, const char *tip) : icon(i) {
        style().size(14, 14).noShrink();
        setLook({C::None, C::None, C::None, C::None, 0, C::SidebarText});
        setTooltip(tip);
    }
    void paint(gfx::Painter &p) override {
        gfx::drawIcon(p, icon, bounds(), color(hovered() ? C::SidebarText : C::SidebarTextMuted));
    }
    bool onEvent(Event &e) override {
        if (e.type == EventType::PointerEnter || e.type == EventType::PointerLeave)
            update();
        if (e.type == EventType::PointerDown)
            at = e.windowPos;
        if (e.type == EventType::ContextMenu && onRightClick) {
            at = e.windowPos;
            onRightClick();
            return true;
        }
        return Clickable::onEvent(e);
    }
    Icon             icon;
    PointF           at;
    prim::Fn<void()> onRightClick;
};

// A count centred in the view by its ink, not by a Label: centring the line
// box and the advance width puts the digits' ink up to two device pixels off
// (uneven ascent/descent and side bearings, macOS's system font most), and
// hinting rounds the digits' height away from the font's cap height. So the
// rasterised ink box is centred, on whole device pixels, ties going right
// and down.
class CentredCount : public View {
public:
    explicit CentredCount(Font f) : _font(f) {}

    // "" paints nothing.
    void setText(std::string text) {
        if (text == _text)
            return;
        _text = std::move(text);
        _layout.reset();
        invalidateLayout();
        update();
    }

    SizeF measureContent(float, float) override {
        const text::Layout *l = textLayout();
        return l ? SizeF{std::ceil(l->width()), 0} : SizeF{0, 0};
    }

    void paint(gfx::Painter &p) override {
        View::paint(p);
        const text::Layout *l = textLayout();
        if (!l)
            return;
        const float       s = p.scale();
        const gfx::PointF o = p.toPhysical({0, 0});
        const float x = std::floor(o.x + (width() - _ink.w) * s / 2 - (_ink.x + _lean) * s + 0.5f);
        const float y = std::floor(o.y + (height() - _ink.h) * s / 2 - _ink.y * s + 0.5f);
        l->paint(p, {(x - o.x) / s, (y - o.y) / s});
    }

private:
    const text::Layout *textLayout() {
        if (_text.empty())
            return nullptr;
        const float      scale = windowScale();
        const gfx::Color fg    = color(C::BadgeText);
        if (!_layout || _scale != scale || _fg != fg) {
            text::AttributedText t;
            t.append(_text, font(_font, C::BadgeText));
            _layout = text::Layout::build(std::move(t), {}, scale);
            _ink    = _layout->inkBounds();
            _lean   = _layout->inkLean();
            _scale  = scale;
            _fg     = fg;
        }
        return _layout.get();
    }

    Font                          _font;
    std::string                   _text;
    std::unique_ptr<text::Layout> _layout;
    RectF                         _ink;
    float                         _lean  = 0;
    float                         _scale = 0;
    gfx::Color                    _fg    = 0;
};

// A red pill with a count (a circle for one digit), or the 8 px blue dot.
class CountBadge final : public CentredCount {
public:
    CountBadge() : CentredCount(Font::CountBadge) {
        style().noShrink();
        setVisible(false);
    }
    void set(int count, bool dot) {
        const bool show = count > 0 || dot;
        setVisible(show);
        if (!show)
            return;
        // The same badge again: no restyle (each one invalidates the layout
        // up to the scroll view).
        const int shape = count > 99 ? 100 : count > 0 ? count : 0;
        if (shape == _shown)
            return;
        _shown = shape;
        setText(
            count <= 0   ? std::string()
            : count > 99 ? std::string("99+")
                         : str::number(int64_t(count))
        );
        if (count > 0) {
            style().size(kAuto, 20).padding(5, 0).minW = 20;
            setBackground(C::Badge, 10);
        } else {
            style().size(8, 8).padding(0).minW = 0;
            setBackground(C::BadgeActivity, 4);
        }
    }

    int shown() const { return _shown; } // tests

private:
    int _shown = -1; // what set() last drew: 0 the dot, 1..99, 100 "99+"
};

#ifdef MSGA_MULTIBACKEND
void NavRow::setMentions(int n) {
    if (n > 0 && !badge) {
        add<View>()->style().flex(1); // the badge at the far end
        badge = add<CountBadge>();
    }
    if (badge)
        badge->set(n, false);
}
#endif

// Slack's group DM tile: the number of other people in it.
class GroupTile final : public CentredCount {
public:
    explicit GroupTile(size_t others) : CentredCount(Font::TileBold) {
        style().size(20, 20).noShrink();
        setBackground(C::PresenceAway, 5);
        setText(str::number(int64_t(std::max<size_t>(1, others))));
    }
};

// The list's content. Rows a rebuild just made have no frames until the
// layout pass, so revealing one waits for this view's layout: after it, the
// rows sit where they will be drawn (scrolling from paint instead would move
// content that is already being drawn).
class ListItems : public View {
public:
    prim::Fn<void()> onLaidOut;

    void layout() override {
        View::layout();
        if (onLaidOut)
            onLaidOut();
    }
    // Up/Down on a row go to the one above or below.
    bool onEvent(Event &e) override {
        const bool up = e.key == plat::Key::Up;
        if (e.type != EventType::KeyDown || (!up && e.key != plat::Key::Down) ||
            (e.mods & kModMask))
            return false;
        View *from = window()->focusView();
        do // past a header's buttons
            window()->focusNext(up);
        while (window()->focusView()->parent() != this && isAncestorOf(window()->focusView()));
        if (!isAncestorOf(window()->focusView())) // the first or last row
            window()->setFocus(from, true);
        return true;
    }
};

} // namespace

// ── Rows ────────────────────────────────────────────────────────────────────

class SectionHeader final : public HoverRow {
public:
    SectionHeader(Sidebar &sb, Sidebar::Kind k, Icon i, std::string text)
        : sidebar(sb), images(sb._ctx.images), kind(k), icon(i), title(text) {
        // Full width.
        setLook({C::None, C::SidebarHover, C::SidebarHover, C::None, 0, C::SidebarText});
        setRole(k == Sidebar::Vip ? Role::Text : Role::Button); // VIP unreads takes no click
        // VIP's "VIP" pill is a real row child, not painted in the icon's
        // padding like every other kind's icon -- it needs more room than
        // that padding gives, so it starts where the icon would instead.
        style()
            .row()
            .height(rowH())
            .padding(k == Sidebar::Vip ? kPadH : kContentX, 0, kPadH, 0)
            .items(Align::Center);
        if (k == Sidebar::Vip) {
            vipBadge = screens::addTagBadge(this, screens::TagKind::Vip, true);
            vipBadge->style().margins(0, 0, 6, 0);
        }
        followTextRowHeight(this);
        label = add<Label>(std::move(text), Font::Section, C::SidebarTextMuted);
        label->setMaxLines(1);
        label->style().shrink = 1;
        add<View>()->style().flex(1);
        // Channels: "+" finds/creates a channel; DMs: "+" opens a direct message.
        if (k == Sidebar::Channels || k == Sidebar::Direct) {
            plus = add<HeaderButton>(Icon::Plus,
                k == 1 ? tr("Add channels") : tr("Open a direct message"));
            plus->setVisible(false);
            plus->onClick = [this, k] {
                if (k == Sidebar::Channels)
                    sidebar.addChannelsMenu(plus->at);
                else if (sidebar.onBrowsePeople)
                    sidebar.onBrowsePeople();
            };
        }
        // More actions: the section menu (sort, the user's sections); not
        // on the Team, which lists no conversations.
        if (k != Sidebar::Vip) {
            more = add<HeaderButton>(Icon::EllipsisVertical, tr("More actions"));
            more->style().margins(plus ? 6 : 0, 0, 0, 0);
            more->setVisible(false);
            more->onClick      = [this] { sidebar.sectionMenu(this, more->at); };
            more->onRightClick = more->onClick;
        }
    }
    void setUnread(bool on) {
        unread = on;
        label->setFont(on ? Font::SectionBold : Font::Section);
        label->setColor(labelInk());
        update();
    }
    // The label's and icon's colour: the selected pill's ink under a drop.
    C labelInk() const {
        return dropTarget ? C::SidebarSelectedText : unread ? C::SidebarText : C::SidebarTextMuted;
    }
    // A toggle rebuilds the rows, which forgets the hover until the
    // pointer moves again.
    bool lit() const { return hovered() && !stale; }
    void activate() override {
        stale = true;
        refreshLook();
        HoverRow::activate();
    }
    bool onEvent(Event &e) override {
        if ((e.type == EventType::PointerMove && stale) || e.type == EventType::PointerLeave) {
            stale = false;
            refreshLook();
        }
        // More actions, at the pointer.
        if (e.type == EventType::ContextMenu && more) {
            sidebar.sectionMenu(this, e.windowPos);
            return true;
        }
        return HoverRow::onEvent(e);
    }
    // A custom section's emoji, drawn where the icon goes (empty = the icon).
    void setEmoji(model::Store::EmojiGlyph g) {
        emoji = std::move(g.unicode);
        emojiImage = std::move(g.image);
        emojiLayout.reset();
        emojiHeld.reset();
    }
    ~SectionHeader() override { images.forget(this); }
    void refreshLook() override {
        const C bg = dropTarget ? C::SidebarSelected : lit() ? C::SidebarHover : C::None;
        setLook({bg, bg, C::SidebarHover, C::None, 0, C::SidebarText});
        label->setColor(labelInk());
        if (plus)
            plus->setVisible(lit());
        if (more)
            more->setVisible(lit());
        update();
    }
    void paint(gfx::Painter &p) override {
        HoverRow::paint(p);
        // VIP's icon is the "VIP" pill child view instead -- always visible;
        // hiding it on hover would collapse its space and the label would
        // slide under the chevron drawn below.
        if (kind == Sidebar::Vip)
            return;
        // The section's icon; hovered, the chevron previewing the click.
        const Icon  i = !lit() ? icon : collapsed ? Icon::ChevronRight : Icon::ChevronDown;
        const float y = snapPx((height() - 14) / 2);
        if (!lit()) {
            if (!emoji.empty()) {
                const float scale = windowScale();
                if (!emojiLayout || emojiScale != scale) {
                    text::AttributedText t;
                    t.append(emoji, font(Font::Body, C::SidebarText));
                    emojiLayout = text::Layout::build(std::move(t), {}, scale);
                    emojiScale  = scale;
                }
                emojiLayout->paint(
                    p,
                    {kPadH + (14 - emojiLayout->width()) / 2,
                     (height() - emojiLayout->height()) / 2}
                );
                return;
            }
            if (!emojiImage.empty()) {
                const int sz = int(std::lround(14 * windowScale()));
                if (auto bmp = images.get({emojiImage, sz, sz}, this, &emojiHeld)) {
                    p.drawBitmap(bmp->view(), {kPadH, y, 14, 14});
                    return;
                }
                // Still loading: fall through to the default icon for now.
            }
        }
        gfx::drawIcon(p, i, {kPadH, y, 14, 14}, color(labelInk()));
    }
    Sidebar                      &sidebar;
    screens::ImageCache          &images; // outlives the Sidebar: forget() in the destructor
    // 0 starred, 1 channels, 2 direct messages, 3 Slack agents & apps,
    // 5 a custom section (sectionId), 6 external connections
    int                           kind;
    Icon                          icon;
    std::string                   title;
    std::string                   sectionId; // Custom: Store::Section::id
    std::string                   emoji;     // Custom: its unicode glyph ("" = none/image/icon)
    std::string                   emojiImage;
    std::unique_ptr<text::Layout> emojiLayout;
    float                         emojiScale = 0;
    screens::ImageCache::Handle   emojiHeld;
    Label                        *label      = nullptr;
    HeaderButton                 *plus       = nullptr;
    HeaderButton                 *more       = nullptr;
    ui::View                     *vipBadge   = nullptr; // Vip: the "VIP" pill
    std::vector<ConvRow *>        rows;
    std::vector<View *>           extras; // "N more channels", "Add channels"
    bool                          collapsed = false, unread = false, stale = false;
    bool                          dropTarget = false; // a dragged row would land here
};

namespace {

// "N more channels" and "Add channels": full-width hover, dim → bright.
class ActionRow final : public HoverRow {
public:
    ActionRow(std::string text, bool withPlus) : _plus(withPlus) {
        setLook({C::None, C::SidebarHover, C::SidebarHover, C::None, 0, C::SidebarText});
        setRole(Role::Button);
        style().row().height(rowH()).items(Align::Center);
        followTextRowHeight(this);
        style().padding(withPlus ? kContentX + 14 + 6 : kContentX, 0, kPadH, 0);
        label = add<Label>(std::move(text), Font::Body, C::SidebarTextMuted);
        label->setMaxLines(1);
    }
    void refreshLook() override {
        label->setColor(hovered() ? C::SidebarText : C::SidebarTextMuted);
        update();
    }
    void paint(gfx::Painter &p) override {
        HoverRow::paint(p);
        if (_plus)
            gfx::drawIcon(
                p,
                Icon::Plus,
                {kContentX, snapPx((height() - 14) / 2), 14, 14},
                color(hovered() ? C::SidebarText : C::SidebarTextMuted)
            );
    }
    Label *label = nullptr;

private:
    bool _plus;
};

// A status as the official client shows it over the emoji: "🤖 AI Workshop"
// (the shortcode when there is no text; no glyph for a custom emoji), then,
// when it ends: "Until 23:30" today, "Until Nov 28, 10:00" later.
std::string statusTip(const model::Store &store, const model::User &u, int64_t now) {
    if (u.statusEmoji.empty() && u.statusText.empty())
        return {};
    std::string tip = u.statusText.empty() ? str::concat({":", u.statusEmoji, ":"}) : u.statusText;
    if (!u.statusEmoji.empty()) {
        const std::string glyph = store.emojiFor(u.statusEmoji).unicode;
        if (!glyph.empty())
            tip = str::concat({glyph, " ", tip});
    }
    if (u.statusExpiry <= now) // never ends (0), or ended and not swept yet
        return tip;
    const base::CivilTime e = base::localTime(u.statusExpiry), n = base::localTime(now);
    const bool            today = e.year == n.year && e.month == n.month && e.day == n.day;
    return str::concat(
        {tip,
         "\n",
         i18n::arg(
             tr("Until %1"),
             today ? base::formatTime(u.statusExpiry) : base::formatDateTime(u.statusExpiry)
         )}
    );
}

// The status emoji after a DM's name (a glyph or a custom emoji's image): its
// own hover target, so resting on it shows the status (statusTip), read when
// shown, so a status text changed since the row was built is current.
class StatusEmoji final : public View {
public:
    explicit StatusEmoji(prim::Fn<std::string()> tip) : _tip(std::move(tip)) {
        style().row().items(Align::Center).margins(4, 0, 0, 0).noShrink();
    }
    std::string tooltip() const override { return _tip(); }

private:
    prim::Fn<std::string()> _tip;
};

// The sidebar's huddle pill: the first participant's avatar, then an
// accent pill (headphones, the participant count) — a click joins instead
// of opening the conversation. kHuddlePad / kHuddleIcon / kHuddleGap.
class HuddlePill final : public Clickable {
public:
    HuddlePill() {
        setLook({C::None, C::None, C::None, C::None, 0, C::SidebarText});
        style().row().items(Align::Center).spacing(6).margins(6, 0, 0, 0).noShrink();
        avatar = smallAvatar(this);
        avatar->setHitTransparent(true);
        pill = add<View>();
        pill->style().row().height(18).padding(6, 0, 6, 0).items(Align::Center).noShrink();
        pill->setBackground(C::Accent, 9);
        pill->setHitTransparent(true);
        pill->add<IconView>(Icon::Headphones, 13, C::AccentText)->setHitTransparent(true);
        count = pill->add<Label>("", Font::CountBadge, C::AccentText);
        count->style().margins(4, 0, 0, 0);
        count->setHitTransparent(true);
    }
    Avatar *avatar = nullptr;
    View   *pill   = nullptr;
    Label  *count  = nullptr;
};

} // namespace

// What a conversation row and a teammate row share: selection on press
// (not on release), the row's context menu, a hover repaint (the presence
// dot's ring takes the hover colour), and the full name over a truncated one
// (a tooltip).
class SidebarRow : public Clickable {
public:
    void styleChanged() override {
        Clickable::styleChanged();
        followTextRowHeight(this);
        invalidateLayout();
    }
    bool onEvent(Event &e) override {
        if (e.type == EventType::ContextMenu && showMenu(e.windowPos))
            return true;
        if (e.type == EventType::PointerDown && e.button == plat::Button::Left) {
            activate();
            return true;
        }
        if (e.type == EventType::PointerEnter || e.type == EventType::PointerLeave)
            refresh();
        return Clickable::onEvent(e);
    }
    std::string tooltip() const override {
        auto *l = const_cast<Label *>(label);
        return l->measure(kInf, kInf).w > label->width() + 0.5f ? label->text() : std::string();
    }

protected:
    virtual void refresh()                 = 0;
    virtual bool showMenu(PointF windowAt) = 0; // false: no menu here
    Label       *label                     = nullptr;
};

class ConvRow final : public SidebarRow {
public:
    ConvRow(Sidebar &sb, ConvRef c) : sidebar(sb), conv(c) {
        pillRow(this);
        const auto &store = sb._ctx.store();
        const auto &cv    = store.conversation(c);
        if (cv.kind == ConvKind::Dm) {
            avatar = smallAvatar(this);
            avatar->style().margins(0, 0, 8, 0);
            avatar->setBitmap(sb._avatars.get(store.user(cv.dmUser).avatar, kAvatarPx));
            avatar->setInitial(store.user(cv.dmUser).label()); // while it downloads
        } else if (cv.kind == ConvKind::Group) {
            size_t others = 0;
            for (model::UserRef u : cv.members)
                others += u != store.me;
            add<GroupTile>(others)->style().margins(0, 0, 8, 0);
        } else {
            glyph = add<IconView>(convIcon(cv), 14, C::SidebarTextMuted);
            glyph->style().margins(0, 0, 6, 0);
        }
        label = add<Label>(store.displayName(c), Font::Body, C::SidebarTextMuted);
        label->setMaxLines(1);
        label->style().shrink = 1;
        if (cv.kind == ConvKind::Dm) {
            const auto &u = store.user(cv.dmUser);
            // The "EXT" pill after a Slack Connect peer's name.
            if (u.stranger)
                screens::addTagBadge(this, screens::TagKind::Ext, true)
                    ->style()
                    .margins(6, 0, 0, 0);
            if (!u.statusEmoji.empty()) {
                const model::Store::EmojiGlyph g = store.emojiFor(u.statusEmoji);
                if (g.resolved()) {
                    auto *s = add<StatusEmoji>([this] {
                        const auto &st = sidebar._ctx.store();
                        return statusTip(
                            st,
                            st.user(st.conversation(conv).dmUser),
                            sidebar._ctx.backend().nowSecs()
                        );
                    });
                    if (!g.unicode.empty()) {
                        s->add<Label>(g.unicode, Font::Body)->setHitTransparent(true);
                    } else {
                        auto *i = s->add<Image>();
                        i->style().size(15, 15);
                        i->setFit(Image::Fit::Contain);
                        i->setBitmap(sb._avatars.get(g.image, 30));
                        i->setHitTransparent(true);
                    }
                }
            }
            if (cv.dmUser == store.me && store.me != model::kNoUser) {
                you = add<Label>(tr("you"), Font::YouLabel, C::SidebarTextMuted);
                you->style().margins(4, 0, 0, 0).noShrink();
            }
        }
        spacer = add<View>();
        spacer->style().flex(1);
        // The "Draft" label (before the spacer), the badge and the huddle pill
        // (in that order, last) are made the first time they show: most rows
        // never need any.
        onClick = [this] {
            if (sidebar._ctx.openConversation)
                sidebar._ctx.openConversation(conv);
        };
    }

    bool showMenu(PointF at) override {
        if (sidebar._menus)
            sidebar._menus->showChat(conv, at);
        return sidebar._menus != nullptr;
    }

    // A press that travels drags the row onto another section (the row it
    // pressed stays open, as a click opens it on the press).
    bool onEvent(Event &e) override {
        switch (e.type) {
        case EventType::PointerDown:
            pressAt  = e.windowPos;
            pressing = e.button == plat::Button::Left;
            break;
        case EventType::PointerMove:
            if (pressing &&
                (sidebar._dragRow == this ||
                 std::abs(e.windowPos.x - pressAt.x) + std::abs(e.windowPos.y - pressAt.y) >=
                     kDragStart)) {
                sidebar.dragRow(this, e.windowPos);
                return true;
            }
            break;
        case EventType::PointerUp:
        case EventType::PointerCancel:
            pressing = false;
            if (sidebar._dragRow == this) {
                sidebar.dropRow(e.type == EventType::PointerUp);
                return true;
            }
            break;
        default:
            break;
        }
        return SidebarRow::onEvent(e);
    }
    static constexpr float kDragStart = 10; // px of travel before a press becomes a drag
    PointF                 pressAt;
    bool                   pressing = false;

    // The spacer's place among the row's children: the "Draft" label goes
    // before it, the bell-off after it.
    int spacerAt() const {
        int at = 0;
        while (child(size_t(at)) != spacer)
            ++at;
        return at;
    }
    Label *makeDraft() {
        if (!draft) {
            draft = new Label(tr("Draft"), Font::Small, C::SidebarTextMuted);
            draft->style().margins(6, 0, 0, 0).noShrink();
            adopt(std::unique_ptr<View>(draft), spacerAt());
        }
        return draft;
    }
    // The bell-off a muted conversation shows at the row's right end, the
    // spot of the count badge (a DM's or mention's red count, a session's
    // waiting answers, an "All new messages" channel's blue dot), which a
    // muted one never gets: made the first time it is muted.
    IconView *makeMuted() {
        if (!muted) {
            muted = new IconView(gfx::Icon::BellOff, 12, C::SidebarTextMuted);
            muted->style().margins(6, 0, 0, 0).noShrink();
            adopt(std::unique_ptr<View>(muted), spacerAt() + 1);
        }
        return muted;
    }
    CountBadge *makeBadge() {
        if (!badge) { // before the huddle pill, when there is one
            badge = new CountBadge();
            adopt(std::unique_ptr<View>(badge), huddle ? int(childCount()) - 1 : -1);
        }
        return badge;
    }
    HuddlePill *makeHuddle() {
        if (!huddle) {
            huddle          = add<HuddlePill>();
            huddle->onClick = [this] {
                if (sidebar._ctx.openUrl)
                    sidebar._ctx.openUrl(huddleJoinUrl(sidebar._ctx.store, conv));
            };
        }
        return huddle;
    }

    // The DM's presence dot (a users change that moved nothing else).
    void refreshPresence() {
        if (!avatar)
            return;
        const auto &store   = sidebar._ctx.store();
        const auto &cv      = store.conversation(conv);
        const bool  sel     = sidebar._selected == conv;
        const bool  phantom = cv.dmUser == store.me && store.me != model::kNoUser &&
                              sidebar._ctx.backend().selfPresence().phantomAway();
        avatar->setPresence(
            Avatar::presenceOf(
                &store.user(cv.dmUser), sidebar._ctx.backend().capabilities().presence, phantom
            ),
            sel         ? C::SidebarSelected
            : hovered() ? C::SidebarHover
                        : C::Sidebar,
            sel
        );
    }

    // Everything that depends on Store state.
    void refresh() override {
        const auto &store = sidebar._ctx.store();
        const auto &cv    = store.conversation(conv);
        const auto  caps  = sidebar._ctx.backend().capabilities();
        const bool  sel   = sidebar._selected == conv;
        const bool  quiet = sidebar.muted(cv);
        const bool  stale =
            cv.latest && tsSecs(cv.latest) < sidebar._ctx.backend().nowSecs() - kMaxNotifyAgeSecs;
        unread = sidebar.paintsUnread(cv);
        count  = sidebar.redCount(cv);
        dot = !stale && !quiet && sidebar.level(cv) == model::NotifyLevel::All && !cv.isDirect() &&
              cv.mentions == 0 && cv.unread > 0;
        const C text = ink(sel, unread);
        label->setText(store.displayName(conv));
        label->setFont(unread ? Font::BodySemibold : Font::Body);
        label->setColor(text);
        if (glyph)
            glyph->setTint(text);
        if (you)
            you->setColor(sel ? text : C::SidebarTextMuted);
        // Not on the open chat's row: its draft is in the composer, live,
        // while the Store keeps the one stashed when it was last left.
        const bool drafted = !sel && store.draft(conv, 0) != nullptr;
        if (drafted || draft)
            makeDraft()->setVisible(drafted);
        refreshPresence();
        if (count > 0 || dot || badge)
            makeBadge()->set(count, count == 0 && dot);
        // Muted (by the conversation's own level or the service's mute): a
        // bell-off, so the list says why it stays quiet.
        if (quiet || muted) {
            makeMuted()->setVisible(quiet);
            muted->setTint(sel ? C::SidebarSelectedText : C::SidebarTextMuted);
        }
        // A live huddle: who is in it and how many (no count before anyone joined).
        const bool live = caps.huddles && cv.huddleActive;
        if (live || huddle)
            makeHuddle()->setVisible(live);
        huddleCount = live ? std::max<int>(1, int(cv.huddleParticipants.size())) : 0;
        if (live) {
            const auto &ps = cv.huddleParticipants;
            huddle->avatar->setVisible(!ps.empty());
            if (!ps.empty()) {
                const auto &u = store.user(ps.front());
                huddle->avatar->setBitmap(sidebar._avatars.get(u.avatar, kAvatarPx));
                huddle->avatar->setInitial(u.label());
            }
            huddle->count->setText(ps.empty() ? std::string() : str::number(int64_t(ps.size())));
            huddle->count->setVisible(!ps.empty());
        }
        setChecked(sel);
    }

    Sidebar       &sidebar;
    ConvRef        conv;
    Avatar        *avatar  = nullptr;
    IconView      *glyph   = nullptr;
    Label         *you     = nullptr;
    Label         *draft   = nullptr; // "Draft" (makeDraft)
    IconView      *muted   = nullptr; // the bell-off (makeMuted)
    View          *spacer  = nullptr; // between the name and the badge
    CountBadge    *badge   = nullptr;
    HuddlePill    *huddle  = nullptr;
    SectionHeader *section = nullptr;
    size_t         base    = 0; // its place in the section as listed (before the sort)
    bool           unread = false, dot = false;
    int            count = 0, huddleCount = 0;
};

// ── Sidebar ─────────────────────────────────────────────────────────────────

Sidebar::Sidebar(screens::Context &ctx, Avatars &avatars) : _ctx(ctx), _avatars(avatars) {
    _scroll = add<ScrollView>();
    // A click focuses the list, and then its keys scroll it (they never change the selection). Tab
    // already stops on each row here, so the list itself is click-focus only.
    _scroll->setClickFocus(true);
    _scroll->setThinThumb(C::SidebarScrollbar);
    _scroll->style().flex(1);
    auto *items      = static_cast<ListItems *>(_scroll->setContent(std::make_unique<ListItems>()));
    items->onLaidOut = [this] {
        if (std::exchange(_revealSelectedOnLayout, false))
            if (ConvRow *r = rowFor(_selected))
                _scroll->ensureVisible(r, 8);
    };
    _items = items;
    // Keep the last row off the viewport edge when scrolled to the bottom.
    _items->style().padding(0, kTopPad, 0, 12).spacing(0);
    _footer = add<SidebarFooter>(*this, ctx, avatars);

    _observer = ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        switch (ch.kind) {
        case model::ChangeKind::Roster:
            rebuild();
            break;
        case model::ChangeKind::Users: // names, status emoji, presence
            usersSoon();
            break;
        case model::ChangeKind::Append:
        case model::ChangeKind::Prepend:
        case model::ChangeKind::Insert:
            // History that makes a hidden conversation relevant lists it
            // (the rows are re-derived whenever conversations change).
            if (ch.thread == 0 && ch.conv < _ctx.store().conversationCount() && !rowFor(ch.conv) &&
                _ctx.store().conversation(ch.conv).member && relevant(ch.conv))
                rebuildSoon();
            else if (ch.thread == 0 && rowFor(ch.conv)) {
                // A group DM's new message may lift it into VIP unreads (isVip
                // reads it); else most recent first may move it.
                if (misplaced(ch.conv))
                    rebuildSoon(false);
                else
                    resortSoon();
            }
            [[fallthrough]];
        case model::ChangeKind::Update:
        case model::ChangeKind::Remove:
            // A saved item added or gone shows or hides "Saved messages".
            refreshNav();
            break;
        case model::ChangeKind::Meta: {
            // A star toggle moves the row between sections, leaving/closing
            // removes it, reopening a DM adds it, and the unreads-only filter
            // may list or drop it: rebuild; else restyle.
            if (ch.conv == model::kNoConv && _threadsRow) { // the Threads entry's unread state
                auto               *r  = static_cast<NavRow *>(_threadsRow);
                const model::Store &st = _ctx.store();
                // A mention in a thread lights it even where the server
                // counts no unread thread (the rail's red dot points here).
                r->unread              = st.unreadThreads() > 0 || st.unreadThreadMentions() > 0;
#ifdef MSGA_MULTIBACKEND
                r->setMentions(st.unreadThreadMentions());
#endif
                r->refreshLook();
            }
            if (ch.conv == model::kNoConv && _activityRow) { // the Activity entry's
                auto *r   = static_cast<NavRow *>(_activityRow);
                r->unread = _ctx.store().unreadActivity() > 0;
                r->refreshLook();
            }
            // The scheduled list came or went: show or hide its entry. The
            // sections changed: the rows move.
            if (ch.conv == model::kNoConv) {
                refreshNav();
                if (_ctx.store().sectionsRevision() != _sectionsRev)
                    rebuildSoon(false);
            }
            if (ch.conv >= _ctx.store().conversationCount())
                break;
            const auto &cv    = _ctx.store().conversation(ch.conv);
            ConvRow    *r     = rowFor(ch.conv);
            // Under unreads-only a row comes or goes when its bold state
            // flips (the selected row and Drafts stay regardless; Starred and
            // the user's sections unless their scope is on). A starred one in
            // one of the user's sections is listed there: that scope decides.
            const bool  inOwn = r && r->section->kind == Sidebar::Custom;
            const bool  filterFlip = sidebarFilterFlip({
                .unreadsOnly                        = _filters.unreadsOnly,
                .isSelectedConv                     = ch.conv == _selected,
                .starred                            = cv.starred,
                .isInCustomSection                  = inOwn,
                .isInDrafts                         = r && r->section->kind == Sidebar::Drafts,
                .unreadsOnlyAppliesToStarred        = _filters.unreadsOnlyAppliesToStarred,
                .unreadsOnlyAppliesToCustomSections = _filters.unreadsOnlyAppliesToCustomSections,
                .rowExists                          = r != nullptr,
                .rowWasUnread                       = r && r->unread,
                .wouldPaintUnread                   = paintsUnread(cv),
                .isMember                           = cv.member,
            });
            // Same classify() rebuild() uses, so a row only looks "moved" when it would be.
            const bool reclassified = r && misplaced(ch.conv);
            if (!r != !cv.member || reclassified || filterFlip)
                rebuildSoon(false); // once per burst; the list stays where it was scrolled
            else {
                refresh(ch.conv);
                sectionsSoon(); // the section headers: once per burst
                resortSoon();   // unreads on top, a new name or activity may move it
            }
            break;
        }
        default:
            break;
        }
    });
    rebuild();
}

Sidebar::~Sidebar() {
    _ctx.store.unobserve(_observer);
    for (plat::TimerId t : {_rebuildTimer, _usersTimer, _sectionsTimer})
        if (t)
            _ctx.app.platform().cancelTimer(t);
}

void Sidebar::paint(gfx::Painter &p) {
    paintNavGradient(*this, p, C::Sidebar);
}

void Sidebar::revealSelectedAfterLayout() {
    _revealSelectedOnLayout = true;
    _items->invalidateLayout(); // the pass that runs it comes for sure
}

void Sidebar::setFilters(const Filters &f) {
    if (f == _filters)
        return;
    _filters = f;
    rebuild();
}

bool Sidebar::muted(const model::Conversation &c) const {
    return sidebarMuted(level(c));
}

// The effective level: Default follows the global level.
model::NotifyLevel Sidebar::level(const model::Conversation &c) const {
    return sidebarLevel(c, _filters.defaultLevel);
}

// The one rule for bold rows and the unreads-only filter. A mute silences
// ordinary unread, not the important badge Slack keeps for a mention or a
// DM: a muted channel is bold only for its mentions, a muted DM for any
// unread message.
bool Sidebar::paintsUnread(const model::Conversation &c) const {
    return sidebarPaintsUnread(c, _filters.defaultLevel, _filters.highlightMentionsOnly);
}

int Sidebar::redCount(const model::Conversation &c) const {
    return sidebarRedCount(c, _filters.defaultLevel, _ctx.backend().nowSecs());
}

bool Sidebar::isApp(const model::Conversation &c) const {
    return c.kind == ConvKind::Dm && c.dmUser != model::kNoUser && _ctx.store().user(c.dmUser).bot;
}

// A Slack Connect conversation, shared with another org.
bool Sidebar::isExternal(const model::Conversation &c) const {
    return sidebarIsExternal(c, _ctx.store());
}

// An unread DM or group DM from a VIP -- temporary like Slack's own "VIP
// unreads": back to its normal section the moment it's read. A DM's unread
// messages are its peer's; a group DM's newest one must be loaded and a
// VIP's, as being in the group is not having sent the unread message.
bool Sidebar::isVip(const model::Conversation &c) const {
    return sidebarIsVip(c, _ctx.store(), _filters.defaultLevel);
}

// VIP unreads first: Slack lifts them above every section, starred and app
// DMs included (a VIP may be an app). Then a conversation with an unsent
// draft goes to Drafts, out of Starred and the user's sections too (see
// rebuild), so the draft is never out of sight.
Sidebar::Kind Sidebar::classify(model::ConvRef ref) const {
    switch (sidebarClassify(
        ref,
        _ctx.store(),
        _filters.defaultLevel,
        _ctx.backend().capabilities().vips,
        _filters.externalSection
    )) {
    case SidebarKind::Starred:
        return Starred;
    case SidebarKind::Channels:
        return Channels;
    case SidebarKind::Direct:
        return Direct;
    case SidebarKind::Apps:
        return Apps;
    case SidebarKind::External:
        return External;
    case SidebarKind::Vip:
        return Vip;
    case SidebarKind::Drafts:
        return Drafts;
    }
    return Channels; // unreachable
}

void Sidebar::setVisited(std::unordered_map<std::string, int64_t> stamps) {
    _visited = std::move(stamps);
    rebuild();
}

void Sidebar::clearVisited() {
    _visited.clear();
    // The rebuild re-seeds from what the Store knows (unreads): a fresh
    // first-launch view without a restart.
    rebuild();
    if (onVisitedChanged)
        onVisitedChanged();
}

// A listed row in a section classify() would no longer put it in. One in
// a section of the user's stays there unless a draft lifts it to Drafts
// (as rebuild does).
bool Sidebar::misplaced(ConvRef ref) const {
    const ConvRow *r = rowFor(ref);
    if (!r)
        return false;
    const Kind want = classify(ref);
    return r->section->kind == Custom ? want == Drafts : r->section->kind != want;
}

// Relevant: unread, open, visited or active within the window, or a
// channel nothing is known about yet.
bool Sidebar::relevant(ConvRef ref) const {
    return sidebarRelevant(
        ref,
        _ctx.store(),
        _selected,
        _ctx.backend().nowSecs(),
        _filters.relevantDays,
        _visited
    );
}

void Sidebar::styleChanged() {
    View::styleChanged();
    // Not now: styleChanged runs inside the window's walk over the tree.
    if (_builtRowH > 0 && rowH() != _builtRowH)
        rebuildSoon(false);
}

void Sidebar::rebuild() {
    _builtRowH        = rowH();
    // Keyboard focus on a row survives: it moves to the same conversation's new row.
    Window *win       = window();
    ConvRef focusConv = kNoConv;
    if (View *f = win ? win->focusView() : nullptr)
        for (ConvRow *r : _rows)
            if (r == f) {
                focusConv = r->conv;
                break;
            }
    const bool focusRing = win && win->focusVisible();
    _staleWhileHidden    = false;
    _dragRow             = nullptr; // a drag under way ends with its row
    _items->clearChildren();
    _rows.clear();
    _rowOf.assign(_ctx.store().conversationCount(), nullptr);
    _sections.clear();
    _nav.clear();
    _navTitles.clear();
    _navDivider       = nullptr;
    _savedRow         = nullptr;
    _threadsRow       = nullptr;
    _scheduledRow     = nullptr;
    _activityRow      = nullptr;
    const auto &store = _ctx.store();
    const auto  caps  = _ctx.backend().capabilities();

    auto nav = [&](Icon icon, const char *text, prim::Fn<void()> *hook) {
        auto *r    = _items->add<NavRow>(icon, text);
        r->onClick = [hook] {
            if (*hook)
                (*hook)();
        };
        r->refreshLook();
        _nav.push_back(r);
        _navTitles.push_back(text);
        return r;
    };
    if (caps.activityView) {
        auto *r      = nav(Icon::Bell, tr("Activity"), &onActivity);
        r->unread    = store.unreadActivity() > 0;
        _activityRow = r;
    }
    if (caps.threadsView) {
        auto *r   = nav(Icon::Split, tr("Threads"), &onThreads);
        r->unread = store.unreadThreads() > 0 || store.unreadThreadMentions() > 0;
#ifdef MSGA_MULTIBACKEND
        r->setMentions(store.unreadThreadMentions());
#endif
        _threadsRow = r;
    }
    if (caps.messageReminders)
        _savedRow = nav(Icon::Bookmark, tr("Saved messages"), &onSavedMessages);
    if (caps.scheduledSend)
        _scheduledRow = nav(Icon::Clock, tr("Scheduled messages"), &onScheduled);
    // The open page's entry, if this workspace has one.
    if (!navRow(_navSelected))
        _navSelected = Nav::None;
    showNavSelection();
    if (!_nav.empty()) {
        _navDivider = _items->add<Separator>(false, C::SidebarHover);
        _navDivider->style().margins(20, 12, 20, 10);
    }

    // Bucketed by sidebarClassify(); sorted per section by sortOf().
    std::vector<ConvRef> lists[4], external, vipUnread, drafts;
    const auto           listed = [&](ConvRef c) {
        return !_filters.unreadsOnly || c == _selected || paintsUnread(store.conversation(c));
    };
    // The seed: a conversation with unread messages is stamped, so it stays
    // listed for the whole window once read.
    const int64_t now    = _ctx.backend().nowSecs();
    const int64_t cutoff = now - int64_t(std::max(1, _filters.relevantDays)) * 86400;
    bool          seeded = false;
    for (ConvRef c = 0; c < store.conversationCount(); ++c) {
        const auto &cv = store.conversation(c);
        if (!cv.member || cv.unread <= 0 || cv.id.empty())
            continue;
        int64_t &at = _visited[cv.id];
        if (at < cutoff) {
            at     = now;
            seeded = true;
        }
    }
    if (seeded && onVisitedChanged)
        onVisitedChanged();
    // The user's own sections, under Starred: each lists its conversations
    // in its own order, like Starred regardless of the filters (unless
    // unreads-only is set to hide their read ones too), and takes them out
    // of the other sections (Starred too).
    const bool                        own  = caps.customSections;
    const auto                       &secs = store.sections();
    std::vector<std::vector<ConvRef>> custom(own ? secs.size() : 0);
    std::vector<char>                 inCustom(store.conversationCount(), 0);
    for (size_t s = 0; s < custom.size(); ++s)
        for (const std::string &id : secs[s].convs) {
            const ConvRef c = store.findConversation(id);
            if (c == kNoConv || inCustom[c] || classify(c) == Drafts) // a draft lifts it out
                continue;
            inCustom[c] = 1;
            if (store.conversation(c).member && !deadDm(store, store.conversation(c)) &&
                (!_filters.unreadsOnly || !_filters.unreadsOnlyAppliesToCustomSections ||
                 listed(c)))
                custom[s].push_back(c);
        }
    const SidebarListFilters listFilters{
        _filters.relevantDays,
        _filters.showAgentsApps,
        _filters.unreadsOnly,
        _filters.externalSection,
        _filters.unreadsOnlyAppliesToStarred,
        _filters.highlightMentionsOnly,
        _filters.defaultLevel
    };
    SidebarLists built = buildSidebarLists(
        store,
        listFilters,
        _selected,
        caps.vips,
        now,
        _visited,
        _showAllChannels,
        inCustom
    );
    lists[Starred]  = std::move(built.starred);
    lists[Channels] = std::move(built.channels);
    lists[Direct]   = std::move(built.direct);
    lists[Apps]     = std::move(built.apps);
    external        = std::move(built.external);
    vipUnread       = std::move(built.vipUnread);
    drafts          = std::move(built.drafts);
    _hiddenChannels = int(built.hiddenChannels.size());
    struct Def {
        Icon        icon;
        const char *title;
    };
    // lists[]/defs[] are both indexed by Kind -- reordering the enum would
    // silently send every row to the wrong section.
    static_assert(Starred == 0 && Channels == 1 && Direct == 2 && Apps == 3);
    const Def defs[] = {
        {Icon::Star, tr("Starred")},
        {Icon::Hash, tr("Channels")},
        {Icon::MessagesSquare, tr("Direct messages")},
        {Icon::Bot, tr("Agents & apps")},
    };
    // A header and its rows (a click on the header collapses them).
    const auto section = [&](Kind                        kind,
                             Icon                        icon,
                             std::string                 title,
                             const std::vector<ConvRef> &rows,
                             const std::string          &id = {}) {
        auto *h      = _items->add<SectionHeader>(*this, kind, icon, std::move(title));
        h->sectionId = id;
        restoreCollapse(h);
        _sections.push_back(h);
        // VIP unreads never collapses: a lift for unreads, not a section to
        // fold away (its header shows the pill, no chevron to say so).
        if (kind != Vip)
            h->onClick = [this, h] { toggleCollapse(h); };
        for (size_t i : sortedOrder(sortOf(h), rows)) {
            const ConvRef c   = rows[i];
            auto         *row = _items->add<ConvRow>(*this, c);
            row->section      = h;
            row->base         = i;
            h->rows.push_back(row);
            _rows.push_back(row);
            if (c < _rowOf.size())
                _rowOf[c] = row;
        }
        return h;
    };
    // VIP unreads stay pinned above everything, then unsent drafts.
    if (!vipUnread.empty()) {
        auto *h = section(Vip, Icon::Star, tr("VIP unreads"), vipUnread);
        applyCollapse(h);
    }
    if (!drafts.empty()) {
        auto *h = section(Drafts, Icon::Edit3, tr("Drafts"), drafts);
        applyCollapse(h);
    }

    // The user's section order applies to the ordinary and custom sections.
    struct Entry {
        Kind                        kind;
        Icon                        icon;
        std::string                 title;
        const std::vector<ConvRef> *rows;
        std::string                 id;
        size_t                      customIndex = size_t(-1);
    };
    std::vector<Entry> entries;
    const auto addEntry = [&](Kind kind, Icon icon, const char *title,
                              const std::vector<ConvRef> &rows, std::string id = {},
                              size_t customIndex = size_t(-1)) {
        entries.push_back({kind, icon, title, &rows, std::move(id), customIndex});
    };
    const auto addCustom = [&] {
        for (size_t i = 0; i < custom.size(); ++i)
            addEntry(Custom, Icon::List, secs[i].name.c_str(), custom[i], secs[i].id, i);
    };
    const auto addStarred = [&] {
        if (!lists[Starred].empty())
            addEntry(Starred, defs[Starred].icon, defs[Starred].title, lists[Starred]);
    };
    const auto addChannels = [&] {
        addEntry(Channels, defs[Channels].icon, defs[Channels].title, lists[Channels]);
    };
    const auto addDirect = [&] {
        addEntry(Direct, defs[Direct].icon, defs[Direct].title, lists[Direct]);
    };
    const auto addExternal = [&] {
        if (!external.empty())
            addEntry(External, Icon::Building, tr("External connections"), external);
    };
    const auto addApps = [&] {
        if (!lists[Apps].empty())
            addEntry(Apps, defs[Apps].icon, defs[Apps].title, lists[Apps]);
    };
    // A manual order always wins; the DMs-first setting only changes the
    // default order when the workspace has no order of its own.
    if (_filters.directAndExternalFirst && _sectionOrder.empty()) {
        addDirect();
        addExternal();
        addStarred();
        addCustom();
        addChannels();
        addApps();
    } else {
        addStarred();
        addCustom();
        addChannels();
        addDirect();
        addExternal();
        addApps();
    }
    if (!_sectionOrder.empty()) {
        std::unordered_map<std::string, size_t> ranks;
        for (size_t i = 0; i < _sectionOrder.size(); ++i)
            ranks.emplace(_sectionOrder[i], i);
        const auto rank = [&](const Entry &e) {
            const auto it = ranks.find(sectionKey(e.kind, e.id));
            return it == ranks.end() ? _sectionOrder.size() : it->second;
        };
        std::stable_sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b) {
            return rank(a) < rank(b);
        });
    }
    for (const Entry &e : entries) {
        auto *h = section(e.kind, e.icon, e.title, *e.rows, e.id);
        if (e.kind == Custom && e.customIndex != size_t(-1)) {
            const auto &sec = secs[e.customIndex];
            if (!sec.emoji.empty())
                h->setEmoji(store.emojiFor(sec.emoji));
        }
        if (e.kind == Channels && _hiddenChannels > 0) {
            auto *more = _items->add<ActionRow>(
                i18n::arg(
                    tr("%1 more %2"),
                    str::number(int64_t(_hiddenChannels)),
                    _hiddenChannels == 1 ? tr("channel") : tr("channels")
                ),
                false
            );
            more->onClick = [this] { showAllChannels(); };
            h->extras.push_back(more);
        }
        if (e.kind == Channels) {
            auto *add = _items->add<ActionRow>(tr("Add channels"), true);
            add->onClick = [this, add] { addChannelsMenu(add); };
            h->extras.push_back(add);
        }
        applyCollapse(h);
    }
    refreshAll();
    _footer->refresh();
    noteShape(userShape());
    _sectionsRev = store.sectionsRevision();
    ++_rebuilds;
    invalidateLayout();
    if (win)
        if (ConvRow *r = rowFor(focusConv); r && r->visible() && !win->focusView())
            win->setFocus(r, focusRing);
    forgetDeletedSections();
}

// Once the open workspace's Store has its whole list of custom sections,
// a custom key not in it (and not redacted) is gone: its collapsed state,
// sort, collapsed-unreads scope and manual order entry go with it. Before
// that nothing is pruned: the list may simply not have come yet.
void Sidebar::forgetDeletedSections() {
    const model::Store &store = _ctx.store();
    if (&store != _collapsedOf || !store.sectionsComplete() ||
        store.sectionsConfirmedRevision() == 0)
        return;
    if (_prunedOf == &store &&
        _prunedConfirmedRev == store.sectionsConfirmedRevision())
        return; // this confirmed list was already pruned
    _prunedOf           = &store;
    _prunedConfirmedRev = store.sectionsConfirmedRevision();
    const auto gone = [&store](const std::string &key) {
        return !key.empty() && key[0] != '#' && !store.findSection(key) &&
               !store.sectionRedacted(key);
    };
    std::erase_if(_openedUp, gone);
    const bool collapsed = std::erase_if(_collapsedCustom, [&](const auto &e) {
                               return gone(e.first);
                           }) > 0;
    const bool unreads = std::erase_if(_collapsedUnreads, gone) > 0;
    const bool sorts   = std::erase_if(_sorts, [&](const auto &e) { return gone(e.first); }) > 0;
    const bool order = std::erase_if(_sectionOrder, gone) > 0;
    if (collapsed && onCollapsedChanged)
        onCollapsedChanged();
    if (unreads && onCollapsedUnreadsChanged)
        onCollapsedUnreadsChanged();
    if (sorts && onSortsChanged)
        onSortsChanged();
    if (order && onSectionOrderChanged)
        onSectionOrderChanged();
}

// Everything rebuild() reads from the users: which DMs are dead or apps (they
// leave the list or change section), and what a row is built with but
// refresh() doesn't restyle (avatar, EXT pill, status emoji, "you"), the
// team. Equal → a users change only needs the rows restyled.
uint64_t Sidebar::userShape() const {
    const auto &store = _ctx.store();
    uint64_t    h     = crypto::kFnvOffset;
    const auto  mix   = [&h](std::string_view v) {
        h = crypto::fnv1a(v, h);
        h = crypto::fnv1a(std::string_view("\x1f", 1), h);
    };
    std::string bits;
    for (ConvRef c = 0; c < store.conversationCount(); ++c) {
        const auto &cv = store.conversation(c);
        if (cv.kind == ConvKind::Dm)
            bits += char('0' + (deadDm(store, cv) ? 1 : 0) + (isApp(cv) ? 2 : 0));
    }
    mix(bits);
    mix(str::number(int64_t(store.me)));
    for (const ConvRow *r : _rows) {
        const auto &cv = store.conversation(r->conv);
        if (cv.kind == ConvKind::Group) {
            // A member turning VIP/stranger can move the row (isVip/
            // isExternal read every member): one bit each is enough to
            // notice, no need for the 1:1 DM's full per-user mix below.
            mix(isExternal(cv) ? "1" : "0");
            mix(isVip(cv) ? "1" : "0");
            continue;
        }
        if (cv.kind != ConvKind::Dm)
            continue;
        const model::User &u = store.user(cv.dmUser);
        mix(u.avatar);
        mix(u.label());
        mix(u.stranger ? "1" : "0");
        mix(u.vip ? "1" : "0");
        mix(u.statusEmoji);
        if (!u.statusEmoji.empty()) {
            const model::Store::EmojiGlyph g = store.emojiFor(u.statusEmoji);
            mix(g.unicode);
            mix(g.image);
        }
    }
    return h;
}

// A burst of users changes (a presence round, a users.list page) → one pass:
// restyle the rows in place, rebuild only when the list's shape changed.
void Sidebar::usersSoon() {
    if (_usersTimer)
        return;
    std::weak_ptr<int> alive = _alive;
    _usersTimer              = _ctx.app.platform().addTimer(0, false, [this, alive] {
        if (alive.expired())
            return;
        _usersTimer = 0;
        if (_rebuildTimer)
            return; // the pending rebuild reads the users anyway
        // No profile (nor custom emoji) changed since the shape was taken:
        // a presence round, which only moves the dots.
        const auto &st = _ctx.store();
        if (_shapeStore == &st && _shapeMe == st.me &&
            _shapeProfileRev == st.profileRevision() && _shapeTextRev == st.textRevision()) {
            for (ConvRow *r : _rows)
                r->refreshPresence();
            _footer->refresh();
            return;
        }
        const uint64_t shape = userShape();
        if (shape != _userShape) {
            if (!_windowShown) // a peer's status in the tray: rebuilt on show
                _staleWhileHidden = true;
            else
                rebuild();
            return;
        }
        noteShape(shape);
            refreshAll();
        _footer->refresh();
    });
}

void Sidebar::noteShape(uint64_t shape) {
    const auto &st   = _ctx.store();
    _userShape       = shape;
    _shapeStore      = &st;
    _shapeMe         = st.me;
    _shapeProfileRev = st.profileRevision();
    _shapeTextRev    = st.textRevision();
}

void Sidebar::sectionsSoon() {
    if (_sectionsTimer)
        return;
    std::weak_ptr<int> alive = _alive;
    _sectionsTimer           = _ctx.app.platform().addTimer(0, false, [this, alive] {
        if (alive.expired())
            return;
        _sectionsTimer = 0;
        refreshSections();
            if (std::exchange(_resort, false) && !sortsHold())
            rebuildSoon(false);
    });
}

void Sidebar::resortSoon() {
    if (_sorts.empty())
        return;
    _resort = true;
    sectionsSoon();
}

bool Sidebar::sortsHold() const {
    for (const SectionHeader *h : _sections) {
        const SectionSort sort = sortOf(h);
        if (sort.plain() || h->rows.size() < 2)
            continue;
        std::vector<ConvRef> listed(h->rows.size());
        for (const ConvRow *r : h->rows)
            listed[r->base] = r->conv;
        const std::vector<size_t> order = sortedOrder(sort, listed);
        for (size_t i = 0; i < order.size(); ++i)
            if (order[i] != h->rows[i]->base)
                return false;
    }
    return true;
}

std::vector<size_t> Sidebar::sortedOrder(SectionSort sort, const std::vector<ConvRef> &rows) const {
    std::vector<size_t> order(rows.size());
    std::iota(order.begin(), order.end(), size_t(0));
    if (sort.plain())
        return order;
    const auto &store = _ctx.store();
    struct Key {
        bool        mention = false;
        bool        unread  = false;
        model::Ts   recent  = 0;
        std::string name; // case-folded
    };
    std::vector<Key> keys(rows.size());
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto &cv  = store.conversation(rows[i]);
        keys[i].mention = sort.mentionsFirst && redCount(cv) > 0;
        keys[i].unread  = sort.unreadsFirst && paintsUnread(cv);
        if (sort.by == SectionSort::By::Recent)
            keys[i].recent = cv.activity();
        else if (sort.by == SectionSort::By::Alpha)
            keys[i].name = utf8::foldCase(store.displayName(rows[i]));
    }
    prim::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const Key &x = keys[a], &y = keys[b];
        if (x.mention != y.mention)
            return x.mention;
        if (x.unread != y.unread)
            return x.unread;
        switch (sort.by) {
        case SectionSort::By::Alpha:
            return x.name < y.name;
        case SectionSort::By::Recent:
            return x.recent > y.recent;
        case SectionSort::By::Default:
            break;
        }
        return false;
    });
    return order;
}

// ── Sorting and the section menu ────────────────────────────────────────────

std::string SectionSort::encode() const {
    std::string out = by == By::Alpha ? "alpha" : by == By::Recent ? "recent" : "";
    if (unreadsFirst)
        out += out.empty() ? "unreads" : ",unreads";
    if (mentionsFirst)
        out += out.empty() ? "mentions" : ",mentions";
    return out;
}

SectionSort SectionSort::decode(std::string_view s) {
    SectionSort sort;
    for (std::string_view part : str::split(s, ','))
        if (part == "alpha")
            sort.by = By::Alpha;
        else if (part == "recent")
            sort.by = By::Recent;
        else if (part == "unreads")
            sort.unreadsFirst = true;
        else if (part == "mentions")
            sort.mentionsFirst = true;
    return sort;
}

std::string Sidebar::sectionKey(int kind, const std::string &id) {
    switch (kind) {
    case Starred:
        return "#starred";
    case Channels:
        return "#channels";
    case Direct:
        return "#direct";
    case Apps:
        return "#apps";
    case Custom:
        return id;
    case External:
        return "#externals"; // retain the fork's persisted section-order key
    case Vip:
        return "#vip";
    case Team:
        return "#team";
    case Drafts:
        return "#drafts";
    case KindCount:
        break;
    }
    return {};
}

SectionSort Sidebar::sortOf(const SectionHeader *h) const {
    const auto it = _sorts.find(sectionKey(h->kind, h->sectionId));
    return it == _sorts.end() ? SectionSort{} : it->second;
}

void Sidebar::setSorts(Sorts sorts) {
    std::erase_if(sorts, [](const auto &e) { return e.first.empty() || e.second.plain(); });
    if (sorts == _sorts)
        return;
    _sorts = std::move(sorts);
    rebuild();
}

void Sidebar::setSort(const std::string &key, SectionSort sort) {
    Sorts next = _sorts;
    if (sort.plain())
        next.erase(key);
    else
        next[key] = sort;
    if (next == _sorts)
        return;
    _sorts = std::move(next);
    rebuildSoon(false); // not from inside the menu's own pick
    if (onSortsChanged)
        onSortsChanged();
}

void Sidebar::setCollapsedUnreads(CollapsedUnreads enabled) {
    if (_collapsedUnreads == enabled)
        return;
    _collapsedUnreads = std::move(enabled);
    for (SectionHeader *h : _sections)
        if (h->collapsed)
            applyCollapse(h);
}

bool Sidebar::showUnreadWhenCollapsed(const std::string &key) const {
    return _collapsedUnreads.contains(key);
}

void Sidebar::toggleCollapsedUnreads(const std::string &key) {
    if (key.empty())
        return;
    if (!_collapsedUnreads.erase(key))
        _collapsedUnreads.insert(key);
    for (SectionHeader *h : _sections)
        if (sectionKey(h->kind, h->sectionId) == key && h->collapsed)
            applyCollapse(h);
    if (onCollapsedUnreadsChanged)
        onCollapsedUnreadsChanged();
}

// A switch: the workspace's own, applied to the headers there are (no
// rebuild); what was opened up for the last one's chats closes again. VIP
// unreads never collapses (an edited settings file may still say so).
void Sidebar::setCollapsed(Collapsed collapsed) {
    std::erase_if(collapsed, [](const auto &e) {
        return e.first.empty() || !e.second || e.first == "#vip";
    });
    for (bool &on : _collapsed)
        on = false;
    _collapsedCustom.clear();
    _openedUp.clear();
    // "N more channels" was opened for the last workspace, not this one.
    if (std::exchange(_showAllChannels, false))
        rebuildSoon(false);
    for (const auto &[key, on] : collapsed) {
        if (!on)
            continue;
        if (key[0] == '#') {
            for (int k = Starred; k < KindCount; ++k)
                if (k != Vip && sectionKey(k, {}) == key) {
                    _collapsed[k] = true;
                    break;
                }
        } else {
            _collapsedCustom[key] = true;
        }
    }
    _collapsedOf = &_ctx.store();
    for (SectionHeader *h : _sections) {
        const bool was = h->collapsed;
        restoreCollapse(h);
        if (h->collapsed != was)
            applyCollapse(h);
    }
    forgetDeletedSections();
}

void Sidebar::forgetStore() {
    _collapsedOf = _prunedOf = nullptr; // no other Store at its address stands in for it
}

Sidebar::Collapsed Sidebar::collapsed() const {
    Collapsed out;
    for (int k = Starred; k < KindCount; ++k) {
        if (k == Vip || !_collapsed[k])
            continue;
        const std::string key = sectionKey(k, {});
        if (!key.empty())
            out[key] = true;
    }
    for (const auto &[id, on] : _collapsedCustom)
        if (on)
            out[id] = true;
    return out;
}

void Sidebar::sectionMenu(SectionHeader *h, PointF at) {
    if (!_menus)
        return;
    const std::string key = sectionKey(h->kind, h->sectionId);
    std::vector<SectionHeader *> reorderable;
    for (SectionHeader *section : _sections)
        if (section->kind != Vip && section->kind != Drafts)
            reorderable.push_back(section);
    const auto it = std::find(reorderable.begin(), reorderable.end(), h);
    const size_t position = size_t(it - reorderable.begin());
    _menus->showSection(
        h->kind == Custom ? h->sectionId : std::string(), sortOf(h), at,
        [this, key](SectionSort sort) { setSort(key, sort); },
        {it != reorderable.end() && position > 0,
         it != reorderable.end() && position + 1 < reorderable.size()},
        [this, key](int step) { moveSection(key, step); },
        showUnreadWhenCollapsed(key),
        [this, key] { toggleCollapsedUnreads(key); },
        !_sectionOrder.empty(),
        [this] { resetSectionOrder(); }
    );
}

void Sidebar::setSectionOrder(std::vector<std::string> order) {
    // Drafts is pinned under VIP unreads: never part of the user's own order.
    std::erase_if(order, [](const std::string &k) { return k.empty() || k == "#drafts"; });
    if (_sectionOrder == order)
        return;
    _sectionOrder = std::move(order);
    rebuild();
}

bool Sidebar::resetSectionOrder() {
    if (_sectionOrder.empty())
        return false;
    _sectionOrder.clear();
    rebuildSoon(false); // the menu's clicked header may still be on the stack
    if (onSectionOrderChanged)
        onSectionOrderChanged();
    return true;
}

bool Sidebar::moveSection(const std::string &key, int step) {
    if (key.empty() || key == "#vip" || key == "#drafts" || (step != -1 && step != 1))
        return false;
    std::vector<SectionHeader *> reorderable;
    for (SectionHeader *h : _sections)
        if (h->kind != Vip && h->kind != Drafts)
            reorderable.push_back(h);
    std::vector<std::string> order;
    for (const SectionHeader *h : reorderable)
        order.push_back(sectionKey(h->kind, h->sectionId));
    const auto it = std::find(order.begin(), order.end(), key);
    if (it == order.end())
        return false;
    const size_t i = size_t(it - order.begin());
    if ((step < 0 && i == 0) || (step > 0 && i + 1 == order.size()))
        return false;
    const SectionHeader *moving = reorderable[i];
    const SectionHeader *neighbor = reorderable[size_t(int(i) + step)];
    std::swap(order[i], order[size_t(int(i) + step)]);
    _sectionOrder = std::move(order);
    // Keep the existing Slack sync when moving one custom section directly
    // past another. Built-in and cross-kind moves are local until the
    // undocumented API's system-section write contract is verified.
    if (moving->kind == Custom && neighbor->kind == Custom) {
        const auto &server = _ctx.store().sections();
        const auto find = [&](const std::string &id) {
            return std::find_if(server.begin(), server.end(), [&](const auto &s) {
                return s.id == id;
            });
        };
        const auto a = find(moving->sectionId), b = find(neighbor->sectionId);
        if (a != server.end() && b != server.end() && b - a == step)
            _ctx.backend().moveSection(moving->sectionId, step);
    }
    rebuildSoon(false); // the menu's clicked header may still be on the stack
    if (onSectionOrderChanged)
        onSectionOrderChanged();
    return true;
}

// A header's state from its stored collapse flag and the opened-up set.
void Sidebar::restoreCollapse(SectionHeader *h) {
    const std::string key = sectionKey(h->kind, h->sectionId);
    bool              on  = false;
    if (h->kind == Custom) {
        const auto it = _collapsedCustom.find(h->sectionId);
        on            = it != _collapsedCustom.end() && it->second;
    } else {
        on = _collapsed[h->kind];
    }
    h->collapsed = h->kind != Vip && !key.empty() && on && !_openedUp.count(key);
}

// The user's choice: kept, and told to the shell to store.
void Sidebar::toggleCollapse(SectionHeader *h) {
    h->collapsed = !h->collapsed;
    applyCollapse(h);
    // Folding Channels folds "N more channels" back too: every member
    // channel kept as a row costs views and text for the whole session.
    if (h->collapsed && h->kind == Channels && std::exchange(_showAllChannels, false))
        rebuildSoon(false);
    const std::string key = sectionKey(h->kind, h->sectionId);
    if (key.empty())
        return;
    _openedUp.erase(key);
    bool changed = false;
    if (h->kind == Custom) {
        const bool was = _collapsedCustom.count(h->sectionId) != 0;
        if (h->collapsed && !was) {
            _collapsedCustom[h->sectionId] = true;
            changed                        = true;
        } else if (!h->collapsed && was) {
            _collapsedCustom.erase(h->sectionId);
            changed = true;
        }
    } else {
        changed           = _collapsed[h->kind] != h->collapsed;
        _collapsed[h->kind] = h->collapsed;
    }
    if (changed && onCollapsedChanged)
        onCollapsedChanged();
}

// Not the user's choice: the section stays collapsed in the stored state (and
// in the settings), open until the workspace is set again.
void Sidebar::openUp(SectionHeader *h) {
    if (!h->collapsed)
        return;
    h->collapsed = false;
    applyCollapse(h);
    if (const std::string key = sectionKey(h->kind, h->sectionId); !key.empty())
        _openedUp.insert(key);
}

// A collapsed section may show its unread rows, but never its action rows.
void Sidebar::applyCollapse(SectionHeader *h) {
    const bool reveal = h->collapsed &&
                        showUnreadWhenCollapsed(sectionKey(h->kind, h->sectionId));
    for (ConvRow *r : h->rows)
        // Keep the selected row in place after opening it marks it read.
        // Leaving it removes this exception on the next refreshSections().
        r->setVisible(!h->collapsed || (reveal && (r->unread || r->conv == _selected)));
    for (View *v : h->extras)
        v->setVisible(!h->collapsed);
    h->update();
}

// ── Dragging a row onto a section ───────────────────────────────────────────

// The section under the pointer: its header, its rows, the rows' extras.
SectionHeader *Sidebar::sectionAt(PointF windowPos) const {
    for (SectionHeader *h : _sections) {
        if (h->kind == Vip)
            continue; // the pinned unread bucket is not a drop target
        RectF span = h->windowRect();
        for (View *v : h->rows)
            if (v->visible())
                span.h = std::max(span.h, v->windowRect().bottom() - span.y);
        for (View *v : h->extras)
            if (v->visible())
                span.h = std::max(span.h, v->windowRect().bottom() - span.y);
        if (windowPos.y >= span.y && windowPos.y < span.y + span.h)
            return h;
    }
    return nullptr;
}

// Where the dragged row would land (null: nowhere new): a custom section,
// Starred, or out of its custom section / Starred via the other built-ins.
static bool accepts(const SectionHeader *to, const SectionHeader *from, bool external) {
    if (!to || to == from || to->kind == Sidebar::Vip || to->kind == Sidebar::Team)
        return false;
    // Drafts is where a draft puts a conversation, not a place to move one:
    // dropped there it would only lose its star or section, and taken out
    // it would stay listed there until the draft goes.
    if (to->kind == Sidebar::Drafts || from->kind == Sidebar::Drafts)
        return false;
    if (to->kind == Sidebar::Custom || to->kind == Sidebar::Starred)
        return true;
    // External connections are derived from Slack metadata, not user-defined sections.
    if (to->kind == Sidebar::External)
        return external && (from->kind == Sidebar::Custom || from->kind == Sidebar::Starred);
    if (external)
        return false;
    return from->kind == Sidebar::Custom || from->kind == Sidebar::Starred;
}

void Sidebar::dragRow(ConvRow *row, PointF windowPos) {
    if (!_ctx.backend().capabilities().customSections)
        return;
    _dragRow           = row;
    SectionHeader *to  = sectionAt(windowPos);
    const bool external = isExternal(_ctx.store().conversation(row->conv));
    SectionHeader *hit = accepts(to, row->section, external) ? to : nullptr;
    for (SectionHeader *h : _sections)
        if (h->dropTarget != (h == hit)) {
            h->dropTarget = h == hit;
            h->refreshLook();
        }
    // Near the list's edges it scrolls along.
    const RectF v = _scroll->windowRect();
    if (windowPos.y < v.y + rowH())
        _scroll->scrollBy(-rowH() / 2);
    else if (windowPos.y > v.bottom() - rowH())
        _scroll->scrollBy(rowH() / 2);
}

void Sidebar::dropRow(bool drop) {
    ConvRow       *row = std::exchange(_dragRow, nullptr);
    SectionHeader *to  = nullptr;
    for (SectionHeader *h : _sections)
        if (h->dropTarget) {
            to            = h;
            h->dropTarget = false;
            h->refreshLook();
        }
    if (drop && row && to)
        moveInto(row->conv, to); // rebuilds once the Store says so
}

void Sidebar::moveInto(ConvRef conv, SectionHeader *to) {
    model::Backend &be = _ctx.backend;
    if (to->kind == Custom)
        be.moveToSection(conv, to->sectionId);
    else if (to->kind == Starred)
        be.setStarred(conv, true); // takes it out of its section too
    else {
        be.moveToSection(conv, {});
        if (_ctx.store().conversation(conv).starred)
            be.setStarred(conv, false);
    }
}

bool Sidebar::dropOnSection(ConvRef conv, std::string_view title) {
    const ConvRow *r = rowFor(conv);
    for (SectionHeader *h : _sections)
        if (r && h->title == title &&
            accepts(h, r->section, isExternal(_ctx.store().conversation(conv)))) {
            moveInto(conv, h);
            return true;
        }
    return false;
}

void Sidebar::showAllChannels() {
    _showAllChannels = true;
    rebuildSoon(); // not from inside the row's own click
}

void Sidebar::setWindowShown(bool shown) {
    _windowShown = shown;
    if (shown && std::exchange(_staleWhileHidden, false)) {
        rebuild();
        if (std::exchange(_revealOnRebuild, false))
            revealSelectedAfterLayout();
    }
}

void Sidebar::rebuildSoon(bool reveal) {
    _revealOnRebuild = _revealOnRebuild || reveal;
    if (!_windowShown) { // nobody sees it: once, on show
        _staleWhileHidden = true;
        return;
    }
    if (_rebuildTimer)
        return;
    std::weak_ptr<int> alive = _alive;
    _rebuildTimer            = _ctx.app.platform().addTimer(0, false, [this, alive] {
        if (alive.expired())
            return;
        _rebuildTimer = 0;
        rebuild();
        if (std::exchange(_revealOnRebuild, false))
            revealSelectedAfterLayout();
    });
}

void Sidebar::addChannelsMenu(View *row) {
    const RectF r = row->windowRect();
    addChannelsMenu({r.x + kContentX, r.y + r.h / 2});
}

void Sidebar::addChannelsMenu(PointF at) {
    Window *w = window();
    if (!w)
        return;
    std::vector<MenuItem> items(2);
    items[0].id      = 1;
    items[0].label   = tr("Find a channel");
    items[0].enabled = bool(onFindChannel);
    items[1].id      = 2;
    items[1].label   = tr("Create a channel");
    items[1].enabled = bool(onCreateChannel);
    Menu::popupAt(*w, at, std::move(items), [this](int id) {
        auto &hook = id == 1 ? onFindChannel : onCreateChannel;
        if (hook)
            hook();
    });
}

void Sidebar::refreshAll() {
    for (ConvRow *r : _rows)
        r->refresh();
    refreshSections();
}

int Sidebar::conversationPresence(ConvRef conv) const {
    const ConvRow *r = rowFor(conv);
    return r && r->avatar ? int(r->avatar->presence()) : 0;
}

void Sidebar::refresh(ConvRef conv) {
    if (ConvRow *r = rowFor(conv))
        r->refresh();
}

void Sidebar::refreshSections() {
    // A section header is bright and bold while anything in it is.
    for (SectionHeader *h : _sections) {
        bool any = false;
        for (ConvRow *r : h->rows)
            any |= r->unread;
        h->setUnread(any);
        // A new unread appears without expanding the section; clearing the
        // last unread hides the row again. Counts refresh without a rebuild.
        if (h->collapsed && showUnreadWhenCollapsed(sectionKey(h->kind, h->sectionId)))
            applyCollapse(h);
    }
    refreshNav();
}

void Sidebar::refreshNav() {
    // "Saved messages" shows while the saved list is not empty.
    if (_savedRow)
        _savedRow->setVisible(_ctx.store().hasSaved());
    // "Scheduled messages" only while something waits to be posted.
    if (_scheduledRow)
        _scheduledRow->setVisible(_ctx.store().hasScheduled());
    if (_navDivider)
        _navDivider->setVisible(
            std::any_of(_nav.begin(), _nav.end(), [](const View *r) { return r->visible(); })
        );
}

bool Sidebar::scheduledShown() const {
    return _scheduledRow && _scheduledRow->visible();
}

const ui::View *Sidebar::rowView(ConvRef conv) const {
    return rowFor(conv);
}

void Sidebar::focusSelected() {
    ConvRow *r = rowFor(_selected);
    View    *v = !r ? nullptr : r->visible() ? static_cast<View *>(r) : r->section;
    window()->setFocus(v ? v : _scroll, true);
    if (!v)
        window()->focusNext(false); // the first row
    else if (v->height() > 0)
        _scroll->ensureVisible(v, 8);
    else
        revealSelectedAfterLayout(); // rebuilt just now: no frame yet
}

ConvRow *Sidebar::rowFor(ConvRef conv) const {
    return conv < _rowOf.size() ? _rowOf[conv] : nullptr;
}

#ifdef MSGA_MULTIBACKEND
int Sidebar::navMentions(Nav n) const {
    const auto *r = static_cast<const NavRow *>(navRow(n));
    return r && r->badge && r->badge->visible() ? std::max(0, r->badge->shown()) : 0;
}
#endif

View *Sidebar::navRow(Nav n) const {
    switch (n) {
    case Nav::Activity:
        return _activityRow;
    case Nav::Threads:
        return _threadsRow;
    case Nav::Saved:
        return _savedRow;
    case Nav::Scheduled:
        return _scheduledRow;
    case Nav::None:
        break;
    }
    return nullptr;
}

void Sidebar::selectNav(Nav n) {
    _navSelected = navRow(n) ? n : Nav::None;
    if (_navSelected != Nav::None) {
        select(kNoConv);
    }
    showNavSelection();
}

void Sidebar::showNavSelection() {
    for (Nav k : {Nav::Activity, Nav::Threads, Nav::Saved, Nav::Scheduled})
        if (auto *r = static_cast<NavRow *>(navRow(k))) {
            r->setChecked(_navSelected == k);
            r->refreshLook();
        }
}

void Sidebar::select(ConvRef conv) {
    const ConvRef old = _selected;
    _selected         = conv;
    if (conv != kNoConv && _navSelected != Nav::None)
        selectNav(Nav::None);                            // the overview page is left
    if (conv < _ctx.store().conversationCount()) { // a visit keeps it relevant for the whole window
        if (const std::string &id = _ctx.store().conversation(conv).id; !id.empty()) {
            _visited[id] = _ctx.backend().nowSecs();
            if (onVisitedChanged)
                onVisitedChanged();
        }
    }
    refresh(old);
    // A conversation opened from elsewhere must have a row: selecting it
    // lists it (relevance, unreads-only, apps) and
    // expands its section. Rebuilt after the click that got here.
    ConvRow *r = rowFor(conv);
    if (r && !r->visible())
        openUp(r->section);
    if ((conv != kNoConv && !r) || (_filters.unreadsOnly && old != kNoConv && old != conv))
        rebuildSoon(); // the one left may drop out of unreads-only
    if (r) {
        r->refresh();
        if (r->height() > 0)
            _scroll->ensureVisible(r, 8); // laid out: reveal at once
        else
            revealSelectedAfterLayout(); // rebuilt just now: no frame yet
    }
    refreshSections();
}

std::vector<ConvRef> Sidebar::order() const {
    std::vector<ConvRef> out;
    for (ConvRow *r : _rows)
        if (r->visible())
            out.push_back(r->conv);
    return out;
}

ConvRef Sidebar::adjacentUnread(ConvRef from, bool next) const {
    // _rows already follows the user's section ordering and each section's
    // active sort. Do not use order(): a collapsed section may hide its
    // unread rows, but keyboard navigation must still reach them.
    if (_rows.empty())
        return kNoConv;
    const auto it = std::find_if(_rows.begin(), _rows.end(), [from](const ConvRow *r) {
        return r->conv == from;
    });
    const size_t n = _rows.size();
    const size_t start = it == _rows.end() ? (next ? n - 1 : 0) : size_t(it - _rows.begin());
    for (size_t step = 1; step <= n; ++step) {
        const size_t index = next ? (start + step) % n : (start + n - step % n) % n;
        const ConvRow *r = _rows[index];
        if (r->conv != from && r->unread)
            return r->conv;
    }
    return kNoConv;
}

std::vector<std::string> Sidebar::sectionTitles() const {
    std::vector<std::string> out;
    for (size_t i = 0; i < _nav.size(); ++i)
        if (_nav[i]->visible())
            out.push_back(_navTitles[i]);
    for (const SectionHeader *h : _sections)
        out.push_back(h->title);
    return out;
}

std::string Sidebar::rowSection(ConvRef conv) const {
    const ConvRow *r = rowFor(conv);
    return r && r->section->kind == Custom ? r->section->sectionId : std::string();
}

bool Sidebar::toggleSection(std::string_view title) {
    for (SectionHeader *h : _sections)
        if (h->title == title) {
            h->activate();
            return true;
        }
    return false;
}

Sidebar::RowState Sidebar::rowState(ConvRef conv) const {
    RowState       s;
    const ConvRow *r = rowFor(conv);
    if (!r)
        return s;
    s.exists   = true;
    s.visible  = r->visible();
    s.bold     = r->unread;
    s.dot      = r->count == 0 && r->dot;
    s.badge    = r->count;
    s.selected = r->checked();
    s.huddle   = r->huddleCount;
    s.section  = r->section->title;
    s.draft    = r->draft && r->draft->visible();
    s.muted    = r->muted && r->muted->visible();
    return s;
}

bool Sidebar::threadsUnread() const {
    return _threadsRow && static_cast<NavRow *>(_threadsRow)->unread;
}

bool Sidebar::activityUnread() const {
    return _activityRow && static_cast<NavRow *>(_activityRow)->unread;
}

bool Sidebar::joinHuddle(ConvRef conv) {
    ConvRow *r = rowFor(conv);
    if (!r || !r->huddle || !r->huddle->visible())
        return false;
    r->huddle->onClick();
    return true;
}

int Sidebar::attentionCount() const {
    return workspaceAttention(_ctx.store(), _filters.defaultLevel, _ctx.backend().nowSecs())
        .important;
}

} // namespace shell
