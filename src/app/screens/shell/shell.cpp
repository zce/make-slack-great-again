#include "screens/shell/shell.h"

#include "app/i18n/languages.h"
#include "app/llm/service.h"
#include "app/media/sounds.h"
#include "app/mrkdwn/emoji.h"
#include "app/spell/spell.h"
#include "base/log.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "gfx/icons_generated.h"
#include "net/net.h"
#include "screens/common/avatar_initial.h"
#include "screens/common/file_dialogs.h"
#include "screens/common/mention_rank.h"
#include "screens/common/downloads.h"
#include "screens/common/message_text.h"
#include "screens/common/remote_images.h"
#include "screens/settings/settings_dialog.h"
#include "screens/shell/canvas_page.h"
#include "screens/shell/files_page.h"
#include "screens/shell/canvas_viewer.h"
#include "screens/shell/channel_dialogs.h"
#include "screens/shell/context_menus.h"
#include "screens/shell/header.h"
#include "screens/shell/huddle_banner.h"
#include "screens/shell/nav_chrome.h"
#include "screens/shell/profile_card.h"
#include "screens/shell/shell_dialogs.h"
#include "screens/shell/quick_switcher.h"
#include "screens/shell/overview_page.h"
#include "screens/shell/saved_page.h"
#include "screens/shell/scheduled_page.h"
#include "screens/shell/activity_page.h"
#include "screens/shell/threads_page.h"
#include "screens/shell/shortcuts.h"
#include "screens/shell/shell_text.h"
#include "screens/shell/sidebar_footer.h"
#include "screens/shell/slack_deep_link.h"
#include "screens/shell/standin.h"
#include "screens/shell/status_dialog.h"
#include "screens/shell/typing_indicator.h"
#include "screens/shell/workflow_form.h"
#ifdef MSGA_SELF_UPDATE
#include "screens/shell/update_bar.h"
#endif
#include "app/model/jobs.h"
#ifdef MSGA_SELF_UPDATE
#include "app/update/updater.h"
#endif
#include "base/process.h"

#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/emoji_picker.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#include "app/screens/messages/thread_panel.h"
#endif

#include <algorithm>
#include <climits>
#include <utility>
#include <tuple>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include "prim/sort.h"

using namespace ui;
using gfx::Icon;
using i18n::tr;
using model::ConvRef;
using model::kNoConv;
using model::Ts;

namespace shell {

namespace {

#ifdef __APPLE__
// The unified header (NSWindowToolbarStyleUnifiedCompact), where AppKit
// does not say how tall its title bar is.
constexpr float kMacTitleBarH = 38;
#else
constexpr float kTitleBarH = 46; // compact integrated title and toolbar (48 px maximum)
#endif
constexpr float kRailW = 64;
constexpr float kListW = 248, kListMinW = 180, kListMaxW = 400;
constexpr float kResizeEdge          = 6;


} // namespace

// An attached workspace (attachWorkspace): its Store's observer and the
// counts its rail tile shows.
struct Shell::Running {
    std::string              key;
    model::Store            *store    = nullptr;
    model::Backend          *backend  = nullptr;
    model::Store::ObserverId observer = 0;
    bool                     live     = false;
    bool                     dirty    = true; // att needs a recount
    Attention                att;
};

// ── Small views ─────────────────────────────────────────────────────────────

// The workspace bubble on the rail: the icon in
// a 40 px rounded square (the name's first letter until there is one), a
// white ring while active or hovered, the attention dot at the corner — red
// for mentions and DMs, blue for other unread.
class RailTile final : public Clickable {
public:
    static constexpr float kSize = 40, kRadius = 10;

    RailTile() {
        style().size(kSize, kSize);
        setLook({C::None, C::None, C::None, C::None, kRadius});
        setPaintOutset(4);
        setHoverRepaint(true);
        setCursor(plat::Cursor::Hand);
    }
    void setDot(int kind) { // 0 none, 1 activity, 2 mention
        if (kind != dot) {
            dot = kind;
            update();
        }
    }
    void setBitmap(std::shared_ptr<const gfx::Bitmap> b) {
        if (b != bitmap) {
            bitmap = std::move(b);
            scaled.reset();
            update();
        }
    }
    void setActive(bool on) {
        if (on != active) {
            active = on;
            update();
        }
    }
    // While lifted the rail paints this bubble above the others (paintBubble).
    void setLifted(bool on) {
        lifted = on;
        update();
    }
    // A press that turned into a drag ends without a click.
    void release() {
        setFlag(Pressed, false);
        setFlag(UserFlag1, false);
        update();
    }
    bool onEvent(Event &e) override {
        if (filter && filter(e))
            return true;
        if (e.type == EventType::ContextMenu && onMenu) {
            onMenu(e.windowPos);
            return true;
        }
        return Clickable::onEvent(e);
    }
    // The workspace bubble without its icon (not there yet, or none): the
    // name's first letter, white bold 17 px.
    void setName(std::string_view name) {
        std::string l = screens::avatarInitial(name.empty() ? std::string_view("?") : name);
        if (l != letter) {
            letter = std::move(l);
            layout.reset();
            update();
        }
    }
    void styleChanged() override {
        layout.reset();
        Clickable::styleChanged();
    }
    bool showsBitmap(const gfx::Bitmap *b) const override { return bitmap.get() == b; }
    void paint(gfx::Painter &p) override {
        if (lifted)
            return;
        // The focus ring goes around the bubble, clear of the active one's
        // own ring, and under the attention dot.
        paintFocusRing(*this, p, {-4, -4, kSize + 8, kSize + 8}, kRadius + 4, C::SidebarText);
        paintBubble(p, bounds(), hovered() && !pressed());
    }
    void paintOver(gfx::Painter &) override {} // the ring: see paint()
    // The bubble in `r` (local to whoever paints it: this tile, or the rail
    // while it is lifted).
    void paintBubble(gfx::Painter &p, RectF r, bool hover) {
        const float radius = kRadius * r.w / kSize; // the shape kept under the lift
        const bool  photo  = bitmap && !bitmap->empty();
        if (photo) {
            // Shrunk once per size (drawBitmap would area-average every frame).
            const int px = int(std::lround(r.w * windowScale()));
            if (!scaled || scaled->width() != px)
                scaled = std::make_shared<gfx::Bitmap>(gfx::resize(bitmap->view(), px, px));
            p.save();
            p.clipRoundRect(r, radius);
            p.drawBitmap(scaled->view(), r, gfx::Sampling::Smooth);
            p.restore();
        } else {
            p.fillRoundRect(r, radius, color(C::Accent));
            screens::paintInitial(p, *this, r, radius, 0, letter, layout, 17);
        }
        if (active || hover) {
            const float in = 0.75f;
            p.strokeRoundRect(
                {r.x + in, r.y + in, r.w - 2 * in, r.h - 2 * in},
                radius - in,
                active ? 2 : 1.5f,
                active ? 0xc8ffffffU : 0x64ffffffU
            );
        }
        if (dot) {
            const PointF c{r.x + r.w - 3, r.y + r.h - 3};
            p.fillCircle(c, 5 + 1.25f, color(C::Rail));
            p.fillCircle(c, 5 - 1.25f, color(dot == 2 ? C::Badge : C::BadgeActivity));
        }
    }

    std::string                        key;
    prim::Fn<bool(Event &)>            filter; // the rail's drag handling, first
    prim::Fn<void(PointF)>             onMenu; // window position
    std::shared_ptr<const gfx::Bitmap> bitmap;
    std::shared_ptr<gfx::Bitmap>       scaled;
    int                                dot    = 0;
    bool                               active = false, lifted = false;
    std::string                        letter;
    std::unique_ptr<text::Layout>      layout;
};

// The workspace switcher: the workspaces' bubbles kGap apart, the white
// bar left of the active one. A press that moves picks a bubble up (a
// little larger, with a shadow); the others glide out of its way, and the
// drop reports the new order.
class WorkspaceStack final : public View {
public:
    static constexpr float kGap        = 8;
    static constexpr float kStep       = RailTile::kSize + kGap;
    static constexpr float kDragStart  = 10;    // px of travel before a press becomes a drag
    static constexpr float kLiftScale  = 1.06f; // the picked-up bubble's scale
    static constexpr float kAnimFactor = 0.35f; // per 16 ms: ~95% of the way in ~130 ms

    prim::Fn<void(const std::string &key)>               onClick;
    prim::Fn<void(const std::string &key, PointF)>       onMenu;
    prim::Fn<void(const std::vector<std::string> &keys)> onReorder;

    WorkspaceStack() { style().width(kRailW).noShrink(); }

    size_t    count() const { return _entries.size(); }
    RailTile *tile(size_t i) const { return _entries[i].tile; }
    RailTile *find(const std::string &key) const {
        for (const Entry &e : _entries)
            if (e.tile->key == key)
                return e.tile;
        return nullptr;
    }
    std::vector<std::string> keys() const {
        std::vector<std::string> out;
        for (const Entry &e : _entries)
            out.push_back(e.tile->key);
        return out;
    }
    bool dragging() const { return _dragging; }

    // The workspaces in order: tiles are kept per key (with their place, so
    // one that moved glides to its new slot), new ones made, gone ones dropped.
    void setKeys(const std::vector<std::string> &order) {
        if (_dragging) // a rebuild mid-drag: the drag is abandoned
            cancelDrag();
        _press = -1;
        std::vector<Entry> next;
        for (const std::string &k : order) {
            auto it = std::find_if(_entries.begin(), _entries.end(), [&](const Entry &e) {
                return e.tile->key == k;
            });
            if (it != _entries.end()) {
                next.push_back(*it);
                _entries.erase(it);
                continue;
            }
            auto *t    = add<RailTile>();
            t->key     = k;
            t->filter  = [this, t](Event &e) { return tileEvent(*t, e); };
            t->onClick = [this, t] {
                if (onClick) {
                    const std::string key = t->key; // a handler may rebuild the rail
                    onClick(key);
                }
            };
            t->onMenu = [this, t](PointF at) {
                if (onMenu) {
                    const std::string key = t->key;
                    onMenu(key, at);
                }
            };
            next.push_back({t, slotY(next.size())});
        }
        for (const Entry &gone : _entries)
            remove(gone.tile);
        _entries = std::move(next);
        invalidateLayout();
        startTicking();
    }

    SizeF measureContent(float, float) override {
        const float n = float(_entries.size());
        return {kRailW, n > 0 ? n * kStep - kGap : 0};
    }
    void layout() override {
        const float x = (kRailW - RailTile::kSize) / 2;
        for (const Entry &e : _entries)
            e.tile->setFrame({x, e.y, RailTile::kSize, RailTile::kSize});
    }
    void paint(gfx::Painter &p) override {
        for (const Entry &e : _entries)
            if (e.tile->active && !e.tile->lifted) {
                const float barH = 28;
                p.fillRoundRect(
                    {0, e.y + (RailTile::kSize - barH) / 2, 3, barH}, 1.5f, 0xffffffffU
                );
            }
    }
    void paintOver(gfx::Painter &p) override {
        if (!_dragging)
            return;
        // The lifted bubble: a soft shadow and a little larger, above the rest.
        const float x    = (kRailW - RailTile::kSize) / 2;
        const float grow = (kLiftScale - 1) * RailTile::kSize / 2;
        const RectF r{
            x - grow, _dragY - grow, RailTile::kSize + 2 * grow, RailTile::kSize + 2 * grow
        };
        p.fillRoundRect(
            {r.x - 1, r.y + 3 - 1, r.w + 2, r.h + 2}, RailTile::kRadius + 2, 0x5a000000U
        );
        _entries[size_t(_drag)].tile->paintBubble(p, r, false);
    }
    bool tick(double nowMs) override {
        const double dt    = _lastTick > 0 ? std::min(nowMs - _lastTick, 100.0) : 16.0;
        _lastTick          = nowMs;
        const float f      = 1 - std::pow(1 - kAnimFactor, float(dt / 16.0));
        bool        moving = false;
        for (size_t i = 0; i < _entries.size(); ++i) {
            if (_dragging && int(i) == _drag)
                continue;
            float      &y = _entries[i].y;
            const float d = slotY(i) - y;
            if (std::abs(d) < 0.5f) {
                y = slotY(i);
            } else {
                y += d * f;
                moving = true;
            }
        }
        layout();
        update();
        if (!moving)
            _lastTick = 0;
        return moving;
    }

private:
    struct Entry {
        RailTile *tile;
        float     y; // the bubble's top, animated toward its slot
    };
    static float slotY(size_t i) { return float(i) * kStep; }
    int          indexOf(const RailTile &t) const {
        for (size_t i = 0; i < _entries.size(); ++i)
            if (_entries[i].tile == &t)
                return int(i);
        return -1;
    }

    // The tile's pointer events, before its own click handling.
    bool tileEvent(RailTile &t, Event &e) {
        switch (e.type) {
        case EventType::PointerDown:
            if (e.button == plat::Button::Left) {
                _press    = indexOf(t);
                _pressPos = e.windowPos;
            }
            return false;
        case EventType::PointerMove:
            if (_dragging) {
                moveDrag(e.windowPos);
                return true;
            }
            if (_press >= 0 && t.pressed() && _entries.size() > 1 &&
                std::abs(e.windowPos.x - _pressPos.x) + std::abs(e.windowPos.y - _pressPos.y) >=
                    kDragStart) {
                beginDrag(e.windowPos);
                return true;
            }
            return false;
        case EventType::PointerUp:
            _press = -1;
            if (_dragging) {
                endDrag();
                t.release();
                return true;
            }
            return false;
        case EventType::PointerCancel:
            _press = -1;
            if (_dragging)
                cancelDrag();
            return false;
        default:
            return false;
        }
    }
    void beginDrag(PointF windowPos) {
        _dragging   = true;
        _drag       = _press;
        _grab       = mapFromWindow(_pressPos).y - _entries[size_t(_drag)].y;
        _dragY      = _entries[size_t(_drag)].y;
        _startOrder = keys();
        RailTile *t = _entries[size_t(_drag)].tile;
        t->setLifted(true);
        t->setCursor(plat::Cursor::Grabbing);
        moveDrag(windowPos);
    }
    void moveDrag(PointF windowPos) {
        const size_t n = _entries.size();
        _dragY         = std::clamp(mapFromWindow(windowPos).y - _grab, slotY(0), slotY(n - 1));
        const int idx  = std::clamp(int(std::lround(_dragY / kStep)), 0, int(n) - 1);
        if (idx != _drag) {
            Entry e = _entries[size_t(_drag)];
            _entries.erase(_entries.begin() + _drag);
            _entries.insert(_entries.begin() + idx, e);
            _drag = idx;
            startTicking(); // the displaced bubbles glide to their new slots
        }
        _entries[size_t(_drag)].y = _dragY;
        layout();
        update();
    }
    void endDrag() {
        RailTile *t = _entries[size_t(_drag)].tile;
        _dragging   = false;
        _drag       = -1;
        t->setLifted(false);
        t->setCursor(plat::Cursor::Hand);
        startTicking(); // it settles from where it was dropped
        update();
        if (onReorder) {
            const std::vector<std::string> now = keys();
            if (now != _startOrder)
                onReorder(now);
        }
    }
    void cancelDrag() {
        RailTile *t = _entries[size_t(_drag)].tile;
        _dragging   = false;
        _drag       = -1;
        t->setLifted(false);
        t->release();
        t->setCursor(plat::Cursor::Hand);
        startTicking();
        update();
    }

    std::vector<Entry>       _entries;
    int                      _press = -1, _drag = -1;
    PointF                   _pressPos;
    bool                     _dragging = false;
    float                    _dragY = 0, _grab = 0;
    std::vector<std::string> _startOrder;
    double                   _lastTick = 0;
};

// The rail: the nav gradient behind the workspaces, "+" and the gear.
class Rail final : public View {
public:
    void paint(gfx::Painter &p) override { paintNavGradient(*this, p, C::Rail); }
};

// The list's resize handle: 4 px right of the list, in the list's gradient at
// rest and the link blue under the pointer; a drag resizes the list.
class ListHandle final : public View {
public:
    ListHandle(View &list, std::function<void(float)> onResize)
        : _list(list), _onResize(std::move(onResize)) {
        style().width(4).noShrink();
        setCursor(plat::Cursor::ResizeH);
        setHoverRepaint(true);
    }
    void paint(gfx::Painter &p) override {
        if (hovered())
            p.fillRect(bounds(), color(C::Link));
        else
            paintNavGradient(*this, p, C::Sidebar);
    }
    bool onEvent(Event &e) override {
        switch (e.type) {
        case EventType::PointerDown:
            _startX = e.windowPos.x;
            _startW = _list.width();
            return true;
        case EventType::PointerMove:
            if (window() && window()->capture() == this) {
                const float width =
                    std::clamp(_startW + e.windowPos.x - _startX, kListMinW, kListMaxW);
                _list.style().width(width);
                if (_onResize)
                    _onResize(width);
            }
            return true;
        default:
            return false;
        }
    }

private:
    View &_list;
    std::function<void(float)> _onResize;
    float _startX = 0, _startW = 0;
};

// The main Wayland window uses a transparent ARGB surface; the shadow lives
// outside this view in a 10 px inset. We only clip the *children* inside the
// rounded frame; its background gradient is clipped here as well.
class WindowFrame final : public View {
public:
    static constexpr float kInset = 10, kRadius = 10;

    WindowFrame() {
        style().column();
        setClipChildren(true);
    }
    bool rounded() const { return _rounded; }
    void setRounded(bool rounded) {
        if (_rounded == rounded)
            return;
        _rounded = rounded;
        const float inset = rounded ? kInset : 0;
        style().margins(inset, inset, inset, inset);
        // The radius is also used by Window::paintTree for the child clip.
        setBackground(C::Sidebar, rounded ? kRadius : 0);
        setPaintOutset(rounded ? uint8_t(kInset) : 0);
    }
    void paint(gfx::Painter &p) override {
        if (_rounded) {
            p.dropShadow(bounds(), kRadius, 6, {0, 1}, color(C::Shadow));
            p.save();
            p.clipRoundRect(bounds(), kRadius);
        }
        paintNavGradient(*this, p, C::Sidebar);
        if (_rounded)
            p.restore();
    }

private:
    bool _rounded = false;
};

// The content pane keeps its rounded surface and themed right/bottom inset in
// normal, maximized, and fullscreen windows. The outer window stays square.
class InsetPane final : public View {
public:
    explicit InsetPane(bool flushEdges = false) : _flushEdges(flushEdges) {}
    // When the navigation column disappears, keep the chat surface framed
    // on the left as well as on the right and bottom.
    void setLeftInset(bool on) {
        if (_leftInset == on)
            return;
        _leftInset = on;
        invalidateLayout();
        update();
    }
    void paint(gfx::Painter &p) override {
        const auto &pad = currentStyle().pad;
        const RectF surface{
            pad.l, 0, width() - pad.l - pad.r, height() - pad.b
        };
        paintNavGradient(*this, p, C::Sidebar);
        p.fillRoundRect(surface, kRadius, color(C::Surface));
    }
    // Cover rectangular child backgrounds only at the curved corners.
    void paintOver(gfx::Painter &p) override {
        const auto &pad = currentStyle().pad;
        if (pad.r <= 0 || pad.b <= 0)
            return;
        const float x = pad.l, w = width() - pad.l - pad.r, h = height() - pad.b;
        const RectF surface{x, 0, w, h};
        const RectF corners[] = {{x, 0, kRadius, kRadius},
                                 {x + w - kRadius, 0, kRadius, kRadius},
                                 {x, h - kRadius, kRadius, kRadius},
                                 {x + w - kRadius, h - kRadius, kRadius, kRadius}};
        for (const RectF &corner : corners) {
            p.save();
            p.clipRect(corner);
            paintNavGradient(*this, p, C::Sidebar);
            p.fillRoundRect(surface, kRadius, color(C::Surface));
            p.restore();
        }
    }
    void layout() override {
        // The inset is independent of window state, including fullscreen.
        // Window decorations turned off (Wayland opt-out) flushes it instead.
        // macOS goes without: the window's own rounded frame edges the panel.
#ifdef __APPLE__
        constexpr bool kNoMargin = true;
#else
        constexpr bool kNoMargin = false;
#endif
        const float want = kNoMargin || _flushEdges ? 0 : 6;
        const float left = _leftInset && !_flushEdges ? want : 0;
        if (currentStyle().pad.l != left || currentStyle().pad.r != want ||
            currentStyle().pad.b != want) {
            auto &pad = style().pad;
            pad.l = left;
            pad.r = pad.b = want;
        }
        View::layout();
    }

private:
    static constexpr float kRadius = 12;
    const bool             _flushEdges;
    bool                   _leftInset = false;
};

// The splitter handle between the messages and the thread panel: the panel's soft shadow cast
// onto the chat, drawn inside a kW-wide grab zone (a 1 px one is hard to hit); the link colour
// along its edge under the pointer says it can be dragged.
class Splitter final : public View {
public:
    static constexpr float kW = 7;
    explicit Splitter(prim::Fn<void(float dx, bool pressed)> onDrag) : _onDrag(std::move(onDrag)) {
        style().width(kW).noShrink();
        setCursor(plat::Cursor::ResizeH);
        setHoverRepaint(true);
    }
    void paint(gfx::Painter &p) override {
        p.fillRect(bounds(), color(C::Surface));
        p.fillRectGradient({0, 0, kW, height()}, {0, 0}, 0, {kW, 0}, 0x1c000000U);
        if (hovered())
            p.fillRect({kW - 2, 0, 2, height()}, color(C::Link));
    }
    // dx: how far the pointer is from where it was pressed, so a line held
    // at a limit follows the pointer again once it is back.
    bool onEvent(Event &e) override {
        switch (e.type) {
        case EventType::PointerDown:
            _from = e.windowPos.x;
            _onDrag(0, true);
            return true;
        case EventType::PointerMove:
            if (window() && window()->capture() == this)
                _onDrag(e.windowPos.x - _from, false);
            return true;
        default:
            return false;
        }
    }

private:
    prim::Fn<void(float, bool)> _onDrag;
    float                       _from = 0;
};

// The messages and the thread panel side by side. The panel keeps its saved
// width within range(): at least kPaneMinW each, and at most what leaves the
// messages kMessagesW or half the room, whichever is more. A narrow window
// thus splits 1:1 and still lets the splitter move the line; the saved width
// is untouched, so a wider window brings it back. Dragged kSnapW past its
// widest, the panel takes the whole room (full) until dragged back or closed.
// A window too narrow for both covers the messages with it too (narrow), with
// no splitter, until the window is wide enough again.
class ThreadBody final : public View {
public:
    static constexpr float kMessagesW = kMobile ? 280 : 360;
    static constexpr float kPaneMinW  = 200;
    static constexpr float kSnapW     = 80;

    View *area = nullptr, *splitter = nullptr, *thread = nullptr;
    int  *savedWidth = nullptr;

    // The thread panel's allowed widths in `avail` (the splitter excluded).
    static std::pair<float, float> range(float avail) {
        const float most  = std::max(std::floor(avail / 2), avail - kMessagesW);
        const float least = std::min(kPaneMinW, std::floor(avail / 2));
        return {std::max(0.f, least), std::max(0.f, most)};
    }
    float avail() const { return width() - (splitter && splitter->visible() ? Splitter::kW : 0); }
    bool  full() const { return _full; }
    void  setFull(bool on) {
        if (_full == on)
            return;
        _full = on;
        invalidateLayout();
    }
    // Judged on the whole width, so the splitter going doesn't flip it back.
    bool narrow() const {
        return thread && thread->visible() && width() < kMessagesW + kPaneMinW + Splitter::kW;
    }
    // The panel over the messages (full or narrow), as last laid out.
    bool                 covering() const { return _covering; }
    prim::Fn<void(bool)> onCoveringChanged;

    void layout() override {
        bool cover = false;
        if (area && thread && savedWidth) {
            float msgMin = kMessagesW;
            if (thread->visible()) {
                const bool tight = narrow();
                cover            = _full || tight;
                if (splitter)
                    splitter->setVisible(!tight);
                const float a       = avail();
                const auto [lo, hi] = range(a);
                const float threadW = cover ? a : std::clamp(float(*savedWidth), lo, hi);
                msgMin              = std::max(0.f, a - threadW);
                if (thread->currentStyle().w != threadW)
                    thread->style().width(threadW);
            }
            area->setVisible(!cover);
            if (area->currentStyle().minW != msgMin)
                area->style().minW = msgMin;
        }
        View::layout();
        if (cover != _covering) {
            _covering = cover;
            if (onCoveringChanged)
                onCoveringChanged(cover);
        }
    }

private:
    bool _full = false, _covering = false;
};

// The right-hand thread panel: the messages screens' ThreadPanel with our
// composer in its slot — or, without them, a stand-in with the same parts.
class ThreadArea final : public View {
public:
    ThreadArea(screens::Context &ctx, Avatars &avatars, DraftStash &drafts) : _ctx(ctx) {
        setBackground(C::Surface);
#ifdef MSGA_HAVE_MESSAGES
        (void)avatars;
        panel = add<screens::ThreadPanel>(ctx);
        panel->style().flex(1);
        typing = static_cast<TypingIndicator *>(
            panel->setTyping(std::make_unique<TypingIndicator>(ctx))
        );
        composer =
            static_cast<Composer *>(panel->setComposer(std::make_unique<Composer>(ctx, drafts)));
        composer->setThreadMode(true);
        // Reply from any message in this thread focuses its existing composer
        // rather than reopening a new thread or leaving keyboard focus behind.
        panel->list().onReply = [this](ConvRef c, Ts root) {
            if ((c != conv || root != this->root) && _ctx.openThread)
                _ctx.openThread(c, root);
            composer->edit().focus();
        };
        composer->pageTarget = &panel->list().list();
        // "Also send to channel": one reply's worth; an edit unticks it
        // until it is done.
        composer->broadcastWanted      = [this] { return panel->broadcastWanted(); };
        composer->onSent               = [this] { panel->setBroadcastWanted(false); };
        composer->onCompositionChanged = [this] {
            panel->setBroadcastBlocked(composer->editing());
        };
#else
        auto *head = add<View>();
        head->style().row().height(56).padding(20, 0, 12, 0).spacing(8).items(Align::Center);
        head->add<Label>(tr("Thread"), Font::Title);
        where = head->add<Label>("", Font::Small, C::TextMuted);
        where->setMaxLines(1);
        where->style().flex(1);
        auto *close    = head->add<IconButton>(Icon::X, tr("Close thread"));
        close->onClick = [this] {
            if (_ctx.closeThread)
                _ctx.closeThread();
        };
        add<Separator>();
        list = add<MessageStandIn>(ctx, avatars);
        list->style().flex(1);
        composer             = add<Composer>(ctx, drafts);
        composer->pageTarget = list;
#endif
    }
    void show(ConvRef conv, Ts root, Ts jumpTarget) {
        this->conv = conv;
        this->root = root;
#ifdef MSGA_HAVE_MESSAGES
        panel->show(conv, root, jumpTarget);
        typing->setTarget(conv, root);
#else
        where->setText(convTitle(_ctx.store(), conv));
        list->setTarget(conv, root);
#endif
        composer->setTarget(conv, root);
    }
    // The window's focus/hidden state: the thread list auto-reads only while
    // the user is actually reading it.
    void setReading(bool on) {
#ifdef MSGA_HAVE_MESSAGES
        panel->list().setReading(on);
#else
        (void)on;
#endif
    }
    void focusMessages(bool visible = false) {
#ifdef MSGA_HAVE_MESSAGES
        window()->setFocus(&panel->list().list(), visible);
#else
        window()->setFocus(list, visible);
#endif
    }
    // Over the messages: a back arrow in the header leads back to them.
    void setCovering(bool on) {
#ifdef MSGA_HAVE_MESSAGES
        panel->setBackShown(on);
#else
        (void)on;
#endif
    }
    // Showing nothing: the workspace it showed is going away.
    void clear() {
        conv = kNoConv;
        root = 0;
#ifdef MSGA_HAVE_MESSAGES
        panel->list().clear();
        typing->setTarget(kNoConv, 0);
#else
        list->setTarget(kNoConv, 0);
#endif
        composer->setTarget(kNoConv, 0);
    }
    screens::Context &_ctx;
#ifdef MSGA_HAVE_MESSAGES
    screens::ThreadPanel *panel  = nullptr;
    TypingIndicator      *typing = nullptr;
#endif
    Label          *where    = nullptr;
    MessageStandIn *list     = nullptr;
    Composer       *composer = nullptr;
    ConvRef         conv     = kNoConv;
    Ts              root     = 0;
};

// The shortcuts table's rows (shortcuts.h inHelp rows, in table order),
// added to `into`: each an action name and its keys as chips. The welcome
// screen and Help → Keyboard shortcuts both list them.
std::vector<View *> addShortcutRows(View *into) {
    std::vector<View *> rows;
    for (size_t i = 0; i < shortcuts::tableSize(); ++i) {
        const shortcuts::Def &d = shortcuts::table()[i];
        if (!d.inHelp)
            continue;
        auto *row = into->add<View>();
        row->style().row().height(36).spacing(8).items(Align::Center);
        row->add<Label>(tr(d.label), Font::Body)->style().flex(1);
        bool first = true;
        for (const std::string &k : shortcuts::keyChips(d.id)) {
            if (!first)
                row->add<Label>("+", Font::Small, C::Border);
            first      = false;
            auto *chip = row->add<View>();
            chip->setBackground(C::Hover, 5);
            chip->setBorder(C::Border);
            chip->style().padding(9, 3);
            chip->add<Label>(k, Font::Caption);
        }
        rows.push_back(row);
    }
    return rows;
}

// The welcome screen: "Keyboard shortcuts", generated from the table
// (addShortcutRows). Rows that do not fit drop from the bottom (the table
// lists them in descending usefulness) instead of being clipped.
class ShortcutsPanel final : public View {
public:
    ShortcutsPanel() {
        setBackground(C::Surface);
        style().dir = Dir::None;
        _content    = add<View>();
        _content->style().column();
        auto *title = _content->add<Label>(tr("Keyboard shortcuts"), Font::Title, C::TextMuted);
        title->style().margins(0, 0, 0, 16);
        auto *rule = _content->add<Separator>();
        rule->style().margins(0, 0, 0, 12);
        rebuild();
    }
    void rebuild() {
        while (_content->childCount() > 2)
            _content->remove(_content->child(2));
        _rows = addShortcutRows(_content);
        invalidateLayout();
    }
    void layout() override {
        constexpr float kMargin = 48;
        const float     w       = std::clamp(width() - 2 * kMargin, 300.f, 420.f);
        const float     room    = std::max(0.f, height() - 2 * kMargin);
        for (View *r : _rows)
            r->setVisible(true);
        float       h    = _content->measure(w, 1e6f).h;
        // A dropped row takes its height and the gap above it along: one
        // measure for all of them, and one of what is left.
        const float gap  = _content->currentStyle().gap;
        size_t      keep = _rows.size();
        while (keep > 0 && h > room)
            h -= _rows[--keep]->measure(w, 1e6f).h + gap;
        if (keep < _rows.size()) {
            for (size_t i = keep; i < _rows.size(); ++i)
                _rows[i]->setVisible(false);
            h = _content->measure(w, 1e6f).h;
        }
        const float y = std::max(kMargin, std::round((height() - h) / 2));
        _content->setFrame({std::round((width() - w) / 2), y, w, h});
        _content->layout();
    }

private:
    View               *_content = nullptr;
    std::vector<View *> _rows;
};

// The logged-out page: no workspace signed in — the
// logo, "MSGA", the tagline with its initials picked out, and "Log in to
// workspace" in a 300 px column centred on the content surface.
class SignedOutPage final : public View {
public:
    SignedOutPage() {
        setBackground(C::Surface);
        style().column().padding(32).items(Align::Center).justifyContent(Justify::Center);
        auto *col = add<View>();
        col->style().column().width(300).items(Align::Center);
        col->add<IconView>(Icon::Logo, 72, C::Text);
        auto *title = col->add<Label>("MSGA");
        title->style().margins(0, 16 + 4, 0, 0);
        _title   = title;
        _tagline = col->add<Label>("[make slack great again]");
        _tagline->style().margins(0, 8, 0, 0);
        login = col->add<Button>(
            tr("Log in to workspace"), Button::Kind::Primary, Button::Form::Normal
        );
        login->style().margins(0, 16 + 12, 0, 0);
        styleChanged();
    }
    // Theme and text-size changes restyle the rich labels (sentinel colours
    // follow the theme by themselves; the sizes follow the text scale).
    void styleChanged() override {
        View::styleChanged();
        setStyledText(_title, "MSGA", pxFont(24, text::Weight::Semibold, themed(C::Text)));
        const text::Style    dim = pxFont(11, text::Weight::Regular, themed(C::TextFaint));
        const text::Style    hi  = pxFont(11, text::Weight::Regular, themed(C::Text));
        text::AttributedText g;
        g.append("[", dim);
        for (const char *w : {"make ", "slack ", "great ", "again"}) {
            g.append(std::string_view(w, 1), hi);
            g.append(w + 1, dim);
        }
        g.append("]", dim);
        _tagline->setRichText(std::move(g));
    }
    Button *login = nullptr;

private:
    Label *_title = nullptr, *_tagline = nullptr;
};

// ── Shell ───────────────────────────────────────────────────────────────────

Shell::Shell(
    screens::Context &ctx,
    Window           &win,
    Settings         &settings,
    std::string       settingsPath,
    std::string       notifyPath
)
    : _ctx(ctx), _win(win), _settings(settings), _settingsPath(std::move(settingsPath)),
      _notifyPath(std::move(notifyPath)), _avatars(ctx.images) {
    loadNotified();
    // Decoded avatars fill the bitmaps the views already hold: repaint.
    _avatars.setRemote(ctx.remote);
    // Only the views showing a picture that landed (every view drawing an
    // Avatars bitmap answers View::showsBitmap).
    _avatars.onLoaded = [this](const std::vector<Avatars::Picture> &landed) {
        _win.damageShowing(landed);
    };
    shortcuts::setCtrlEnterSends(settings.ctrlEnterSends);
    setMarkdownFormatting(settings.markdownFormatting);
    _drafts.setStoreOf([this](const std::string &key) { return storeFor(key); });
    ctx.openConversation = [this](ConvRef c) { open(c); };
    ctx.openThread       = [this](ConvRef c, Ts root) { openThread(c, root); };
    ctx.closeThread      = [this] { closeThread(); };
    ctx.quickReactions   = [this] { return quickReactions(); };
    ctx.openProfile      = [this](model::UserRef u) { showProfile(u); };
    ctx.openUrl          = [this](const std::string &url) { _ctx.app.platform().openUrl(url); };
    ctx.openLink         = [this](const std::string &url) { return openLink(url); };
    // A channel we never joined is joined first.
    ctx.openMessage      = [this, alive = std::weak_ptr<int>(_alive)](ConvRef c, Ts ts, Ts thread) {
        if (alive.expired() || !_signedIn)
            return;
        const model::Conversation *cv =
            c < _ctx.store().conversationCount() ? &_ctx.store().conversation(c) : nullptr;
        if (!cv || cv->member || cv->isDirect()) {
            jumpToMessage(c, ts, thread);
            return;
        }
        cancelMessageJump();
        const uint64_t     request = _messageJump;
        const model::Store *store  = &_ctx.store();
        const std::string  key     = _activeKey;
        _ctx.backend().joinChannel(
            c, [this, alive, request, ts, thread, store, key](ConvRef joined, const std::string &err) {
                if (alive.expired() || request != _messageJump || store != &_ctx.store() ||
                    key != _activeKey || !_signedIn)
                    return;
                if (joined == kNoConv)
                    showError(err);
                else
                    jumpToMessage(joined, ts, thread);
            }
        );
    };
    ctx.window      = &win; // file dialogs' parent
    ctx.attachFiles = [this](std::vector<std::string> paths, bool thread) {
        if (Composer *c = thread ? threadComposer() : _composer)
            c->attachFiles(paths);
    };

    View *screen = nullptr;
    // Native Wayland SHM already uses premultiplied ARGB8888. Only this
    // top-level window enables transparent repaint; dialogs are unchanged.
    if (std::strcmp(ctx.app.platform().backendName(), "wayland") == 0) {
        win.setTransparentBackground(true);
        auto *frame = win.root().add<WindowFrame>();
        _windowFrame = frame;
        const bool rounded = !win.native().isMaximized() && !win.native().isFullscreen();
        frame->setRounded(rounded);
        win.setOverlayClip(rounded ? WindowFrame::kInset : 0,
                           rounded ? WindowFrame::kRadius : 0);
        screen = frame;
    } else {
        screen = win.root().add<View>();
        screen->style().column();
    }
    buildTitleBar(screen);
    // A single-surface system (a port without PORT_CAP_WINDOWS: PEOS) has
    // nothing to minimise, maximise or pin, and its own switcher closes the
    // app: no title strip, no frame margin. Every desktop backend has windows
    // and keeps the strip.
    bool hideDecorations = !ctx.app.platform().hasWindows();
#ifdef MSGA_FREEDESKTOP
    // On Wayland, QT_WAYLAND_DISABLE_WINDOWDECORATION=1 (set by tiling-WM
    // users for all their apps) drops the title strip and the frame margin.
    if (std::strcmp(ctx.app.platform().backendName(), "wayland") == 0) {
        const char *v   = std::getenv("QT_WAYLAND_DISABLE_WINDOWDECORATION");
        hideDecorations = hideDecorations || (v && std::strcmp(v, "1") == 0);
    }
#endif
    if (hideDecorations)
        _titleBar->setVisible(false);
#ifdef MSGA_SELF_UPDATE
    _updateBar            = screen->add<UpdateBar>();
    _updateBar->onRestart = [this] { applyUpdate(); };
#endif
    auto *body = screen->add<View>();
    body->style().row().flex(1);
    buildRail(body);
    _sidebar = body->add<Sidebar>(ctx, _avatars);
    _sidebar->style().width(kListW).noShrink();
    // The visit stamps come back from the settings and go there again 1.5 s
    // after the last change (coalesced).
    _sidebar->setVisited({_settings.visitedAt.begin(), _settings.visitedAt.end()});
    _sidebar->onVisitedChanged = [this] {
        _ctx.app.cancelTimer(_visitedTimer);
        _visitedTimer = _ctx.app.addTimer(1500, false, [this] {
            _visitedTimer = 0;
            storeVisited();
            saveSettingsSoon();
        });
    };
    loadSorts();
    loadCollapsed();
    _sidebar->onSortsChanged = [this] {
        storeSorts();
        saveSettingsSoon();
    };
    _sidebar->onCollapsedUnreadsChanged = [this] {
        std::erase_if(
            _settings.sidebarCollapsedUnreads,
            [this](const Settings::CollapsedUnreadPref &p) { return p.workspace == _activeKey; }
        );
        for (const std::string &section : _sidebar->collapsedUnreads())
            _settings.sidebarCollapsedUnreads.push_back({_activeKey, section});
        std::sort(
            _settings.sidebarCollapsedUnreads.begin(),
            _settings.sidebarCollapsedUnreads.end(),
            [](const Settings::CollapsedUnreadPref &a, const Settings::CollapsedUnreadPref &b) {
                return std::tie(a.workspace, a.section) < std::tie(b.workspace, b.section);
            }
        );
        saveSettingsSoon();
    };
    _sidebar->onSectionOrderChanged = [this] {
        std::erase_if(_settings.sidebarSectionOrders, [this](const Settings::SectionOrderPref &p) {
            return p.workspace == _activeKey;
        });
        if (!_sidebar->sectionOrder().empty())
            _settings.sidebarSectionOrders.push_back({_activeKey, _sidebar->sectionOrder()});
        std::sort(
            _settings.sidebarSectionOrders.begin(),
            _settings.sidebarSectionOrders.end(),
            [](const Settings::SectionOrderPref &a, const Settings::SectionOrderPref &b) {
                return a.workspace < b.workspace;
            }
        );
        saveSettingsSoon();
    };
    _sidebar->onCollapsedChanged = [this] {
        storeCollapsed();
        saveSettingsSoon();
    };
    _listHandle = body->add<ListHandle>(*_sidebar, [this](float width) {
#ifndef __APPLE__
        if (_titleSidebar)
            _titleSidebar->style().width(width + 4);
#endif
    });
    buildMain(body, hideDecorations);
    // With no workspace signed in (setSignedIn(false)) this takes the
    // sidebar's and the main pane's place.
    _signedOut = body->add<InsetPane>(hideDecorations);
    static_cast<InsetPane *>(_signedOut)->setLeftInset(true);
    _signedOut->style().flex(1);
    auto *page = _signedOut->add<SignedOutPage>();
    page->style().flex(1);
    page->login->onClick = [this, b = page->login] {
        const RectF r = b->windowRect(); // the button's bottom-left
        addWorkspace({r.x, r.y + r.h});
    };
    _signedOut->setVisible(false);

    // Context menus (context_menus.h). One workspace for now: nothing to
    // reorder, and signing out needs sign-in (Menus::hooks stay unset).
    _menus           = std::make_unique<Menus>(*this, ctx, win);
    _profiles        = std::make_unique<ProfileCards>(ctx, win, _avatars);
    ctx.profileHover = [this](model::UserRef u, RectF r, int mode) {
        _profiles->hover(u, r, mode);
    };
    _sidebar->setMenus(_menus.get());
    _sidebar->footer().onManageStatus = [this] {
        StatusDialog::show(_win, _ctx)->onError = [this](const std::string &message) {
            showError(message);
        };
    };
    _sidebar->footer().onManageProfile = [this] { ProfileDialog::show(_win, _ctx, _avatars); };
    _sidebar->footer().onOpenSettings  = [this] { openSettings(); };
    _sidebar->footer().onError         = [this](const std::string &message) { showError(message); };
    _sidebar->footer().setRailShown(_settings.showRail);
    _sidebar->footer().onRailToggled = [this](bool shown) {
        _settings.showRail = shown;
        updateRailVisible();
        saveSettingsSoon();
    };
    updateRailVisible();
    _sidebar->onFindChannel   = [this] { openBrowseDialog(0); };
    _sidebar->onBrowsePeople  = [this] { openBrowseDialog(1); };
    _sidebar->onCreateChannel = [this] { openCreateChannel(); };
    ctx.forwardMessage        = [this](ConvRef c, Ts ts, const std::string &file) {
        // With two or more workspaces signed in, a picker chooses
        // where it goes (starting on this one). A read-only cached workspace
        // can be read, but cannot receive a forward.
        const std::vector<LiveWorkspace> live = liveWorkspaces();
        std::vector<ForwardWorkspace>    targets;
        ForwardWorkspace                 source;
        for (const LiveWorkspace &w : live) {
            if (!w.store || !w.backend)
                continue;
            ForwardWorkspace fw{w.key, w.name, w.store, w.backend,
                [this, key = w.key, st = w.store] {
                    const Running *r = findRunning(key);
                    return r && r->store == st;
                }};
            if (w.key == _activeKey && w.store == &_ctx.store())
                source = fw;
            if (w.backend->capabilities().send)
                targets.push_back(std::move(fw));
        }
        if (live.empty()) // the demo, or tests without attached workspaces
            trackForward(showForwardDialog(
                _ctx,
                _win,
                c,
                ts,
                file,
                [this](const std::string &message) { showError(message); }
            ));
        else if (!targets.empty())
            trackForward(showForwardDialog(
                _ctx,
                _win,
                c,
                ts,
                file,
                [this](const std::string &message) { showError(message); },
                std::move(targets),
                std::move(source)
            ));
        else // every running workspace is a read-only cache
            showError(tr("You can't forward messages in a read-only workspace."));
    };
    ctx.openAiSettings = [this] { openAiSettings(); };
    // What the screens report through the backend they hold (main's proxy:
    // a failed move, a preview removal) reaches the banner too.
    if (!ctx.backend.onError) {
        ctx.backend.onError = [this](const std::string &message) { showError(message); };
        _ownsBackendError   = true;
    }
    // A canvas file in a message: the canvas viewer over the window.
    ctx.openCanvas = [this](ConvRef c, const model::File &f) {
        showCanvasViewer(_ctx, _win, c, f, [this](const std::string &message) {
            showError(message);
        });
    };
    ctx.messageUser = [this, alive = std::weak_ptr<int>(_alive)](model::UserRef u) {
        if (alive.expired())
            return;
        const model::Store *store = &_ctx.store();
        const std::string  key    = _activeKey;
        _ctx.backend().openDm(u, [this, alive, store, key](ConvRef c) {
            if (!alive.expired() && store == &_ctx.store() && key == _activeKey && _signedIn &&
                c != kNoConv)
                open(c);
        });
    };
    _menus->hooks.changeWorkspaceIcon = [this](const std::string &key) {
        const auto done = [this](const std::string &) { refreshWorkspaceIcon(); };
        for (const Workspace &w : _workspaces)
            if (w.key == key && !(key == _activeKey && _signedIn)) {
                showWorkspaceIconDialog(_ctx, _win, _avatars, w.id, w.icon, done);
                return;
            }
        showWorkspaceIconDialog(_ctx, _win, _avatars, done); // the open workspace's
    };
#ifdef MSGA_HAVE_MESSAGES
    // "Edit message": the composer under the list edits in place.
    static_cast<screens::MessageList *>(_messages)->onEdit = [this](ConvRef c, Ts ts) {
        if (c == _current)
            _composer->beginEdit(ts);
    };
    _thread->panel->list().onEdit = [this](ConvRef, Ts ts) { _thread->composer->beginEdit(ts); };
    // Recover into the existing scoped draft, preserving anything typed since.
    auto recover = [this](Composer *composer, ConvRef c, Ts ts) {
        if (!composer || composer->conv() != c)
            return;
        const model::Message *m = _ctx.store().findMessage(c, ts);
        if (!m || m->delivery == model::DeliveryState::Confirmed ||
            m->delivery == model::DeliveryState::Sending)
            return;
        const bool uncertain = m->delivery == model::DeliveryState::Uncertain;
        if (uncertain && _ctx.backend.onError)
            _ctx.backend.onError(
                "Delivery unconfirmed. Check the service before sending this text again."
            );
        const std::string text = m->text;
        std::vector<std::string> files;
        for (const model::File &f : m->files())
            if (str::startsWith(f.id, "pending:"))
                files.push_back(f.path);
        composer->giveBack(text, files);
        composer->stashNow();
        // Uncertain records stay until manually resolved; restoring their
        // content alone does not prove the original post failed.
        if (!uncertain)
            _ctx.store().removeMessage(c, ts);
        composer->edit().focus();
    };
    static_cast<screens::MessageList *>(_messages)->onRecover =
        [this, recover](ConvRef c, Ts ts) { recover(_composer, c, ts); };
    _thread->panel->list().onRecover =
        [this, recover](ConvRef c, Ts ts) { recover(_thread->composer, c, ts); };
#endif
    // Slack's built-in and app slash commands must still run locally; this
    // dispatch is independent of the removed Claude Code agent UI.
    _composer->onCommand = [this](const std::string &name, const std::string &args) {
        runCommand(_current, 0, name, args);
    };
#ifdef MSGA_HAVE_MESSAGES
    _thread->composer->onCommand = [this](const std::string &name, const std::string &args) {
        runCommand(_thread->composer->conv(), _thread->composer->thread(), name, args);
    };
#endif

    _observer = ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        onChange(ch);
    });

    // Keyboard: the window-scope shortcuts (shortcuts.h), and the
    // app-wide Shift+Del filter.
    using shortcuts::Id;
    const auto installShortcut = [this, &win](Id id, auto fn) {
        const std::vector<int> ids = shortcuts::install(win, id, std::move(fn));
        _shortcutIds.insert(_shortcutIds.end(), ids.begin(), ids.end());
    };
    installShortcut(Id::OpenSettings, [this] { openSettings(); });
    installShortcut(Id::NavBack, [this] { navigateHistory(true); });
    installShortcut(Id::NavForward, [this] { navigateHistory(false); });
    installShortcut(Id::CloseFrontmost, [this] { closeFrontmost(); });
    installShortcut(Id::CloseThread, [this] { closeThreadOnEscape(); });
    installShortcut(Id::CloseRightPanel, [this] {
        if (!topDialog() && !settingsOverWindow())
            closeThread();
    });
    installShortcut(Id::SearchMessages, [this] { showQuickSwitcher(true); });
    installShortcut(Id::QuickSwitch, [this] { showQuickSwitcher(); });
    installShortcut(Id::OpenThreads, [this] {
        if (!topDialog() && !settingsOverWindow() && pageAvailable(Page::Threads))
            showPage(Page::Threads);
    });
#ifdef MSGA_HAVE_MESSAGES
    installShortcut(Id::SaveMessage, [this] { pressTool(screens::MessageList::kSave); });
#endif
    // Cmd/Ctrl+1..9: jump to the Nth workspace on the rail, like Slack.
    for (size_t i = 0; i < 9; ++i)
        installShortcut(Id(size_t(Id::SwitchWorkspace1) + i), [this, i] {
            switchToWorkspaceIndex(i);
        });
    installShortcut(Id::JumpToUnread, [this] { jumpToUnread(); });
    _shortcutIds.push_back(win.addShortcut(plat::Key::Tab, 0, [this] { focusPane(false); }));
    _shortcutIds.push_back(
        win.addShortcut(plat::Key::Tab, plat::ModShift, [this] { focusPane(true); })
    );    win.keyFilter = [this](const Event &e) {
        noteActivity();
        if (moveInSidebar(e))
            return true;
        typeIntoComposer(e);
        return false;
    };
    // The mouse's side buttons and trackpad swipes walk the same history.
    win.inputFilter = [this](const plat::Event &e) {
        if (e.type == plat::EventType::PointerDown || e.type == plat::EventType::Scroll)
            noteActivity();
        return navInput(e);
    };

    win.native().setHitTest([this](plat::Point p) { return hitTest(p); });
#ifdef MSGA_HAVE_MESSAGES
    // The emoji picker's "Frequently used" and skin tone.
    screens::EmojiPicker::restoreState(
        _settings.emojiRecent, _settings.emojiSkinTone, _settings.emojiUsage
    );
    screens::EmojiPicker::setStateObserver([this](
                                               const std::vector<std::string>    &recent,
                                               int                                tone,
                                               const screens::EmojiPicker::Usage &usage
                                           ) {
        _settings.emojiRecent   = recent;
        _settings.emojiSkinTone = tone;
        _settings.emojiUsage    = usage;
        saveSettingsSoon();
    });
#endif
    // Who the @ list ranks up for having been picked before.
    screens::mention::restoreUsage(_settings.mentionUsage);
    screens::mention::setUsageObserver([this](const screens::mention::Usage &usage) {
        _settings.mentionUsage = usage;
        saveSettingsSoon();
    });
    if constexpr (kMobile)
        buildMobile();
    applySettings(); // creates the tray icon too
    // The saved size was measured on whatever monitor was attached last time.
    fitToScreen();
}

bool Shell::importTheme(std::string_view text) {
    // Settings → Import's field holds one theme; this is no bigger.
    constexpr size_t  kMaxThemeText = 16 * 1024;
    ui::CustomPalette t;
    if (text.size() > kMaxThemeText || !settings::parseSlackTheme(text, &t)) {
        LOG_WARN("shell", "--import-theme: not a theme (theme JSON or Slack's colour list)");
        return false;
    }
    _settings.custom                                                   = t;
    (_ctx.app.dark() ? _settings.paletteDark : _settings.paletteLight) = int(ui::Palette::Custom);
    _settings.applyPalettes();
    _ctx.app.restyle();
    if (_settingsDlg)
        _settingsDlg->syncThemeControls();
    saveSettingsSoon();
    return true;
}

// Coalesced: an emoji pick, a toggle or a dialog's changes are one write a
// moment later, made on a worker (Settings::saveInBackground).
void Shell::saveSettingsSoon() {
    if (_saveTimer)
        return;
    _saveTimer = _ctx.app.addTimer(kStateSaveDelayMs, false, [this] {
        _saveTimer = 0;
        _settings.saveInBackground(_ctx.app.platform(), _settingsPath);
    });
}

void Shell::saveSettingsAsync() {
    if (_saveTimer)
        _ctx.app.cancelTimer(std::exchange(_saveTimer, 0));
    _settings.saveInBackground(_ctx.app.platform(), _settingsPath);
}

void Shell::saveSettingsNow() {
    if (_saveTimer)
        _ctx.app.cancelTimer(std::exchange(_saveTimer, 0));
    if (!_settings.save(_settingsPath) && !_settingsPath.empty())
        LOG_WARN("shell", "could not save %s", _settingsPath.c_str());
}

// Routes Slack's /dnd, /status, /mute and app commands through the backend
// rather than accidentally posting them as ordinary chat messages.
void Shell::runCommand(ConvRef conv, Ts thread, const std::string &name, const std::string &args) {
    if (conv == kNoConv)
        return;
    model::Backend     *be   = &_ctx.backend();
    std::weak_ptr<int>  life = _alive;
    const auto          r    = be->runLocalCommand(
        conv, thread, name, args, [this, life, be](model::Form form, std::string) {
            // A failure already showed its own banner (from the backend, or
            // LocalResult::error below): only a form is left to show.
            if (!life.expired())
                showForm(be, std::move(form));
        }
    );
    if (!r.error.empty())
        showError(r.error);
    if (r.open != kNoConv)
        open(r.open);
}

// Shared by startWorkflow's and runCommand's callbacks: both can answer with
// a form, shown the same way.
void Shell::showForm(model::Backend *be, model::Form form) {
    if (form.id.empty())
        return;                  // it ran without asking anything
    if (be != &_ctx.backend()) { // another workspace is shown now
        be->closeForm(form);
        return;
    }
    showWorkflowForm(_ctx, _win, std::move(form), nullptr);
}

Shell::~Shell() {
    // Invalidate queued work before teardown can re-enter the event loop.
    _alive.reset();
    if (_translations)
        _translations->onDone = nullptr;
    _ctx.app.platform().setBadgePermissionPromptEnabled(false);
    for (int id : _shortcutIds)
        _win.removeShortcut(id);
    _shortcutIds.clear();
    _win.keyFilter   = nullptr;
    _win.inputFilter = nullptr;
    _win.onEvent     = nullptr;
    _win.native().setHitTest({});

    // Context hooks and the global emoji observer are owned by this Shell.
    _ctx.openConversation = nullptr;
    _ctx.openThread       = nullptr;
    _ctx.closeThread      = nullptr;
    _ctx.openProfile      = nullptr;
    _ctx.openUrl          = nullptr;
    _ctx.openMessage      = nullptr;
    _ctx.profileHover     = nullptr;
    _ctx.messageUser      = nullptr;
    _ctx.forwardMessage   = nullptr;
    _ctx.attachFiles      = nullptr;
    _ctx.quickReactions   = nullptr;
    _ctx.openCanvas       = nullptr;
    _ctx.openAiSettings   = nullptr;
#ifdef MSGA_HAVE_MESSAGES
    screens::EmojiPicker::setStateObserver(nullptr);
#endif
    if (_ownsBackendError)
        _ctx.backend.onError = nullptr;

    _ctx.app.cancelTimer(_errorTimer);
    _ctx.app.cancelTimer(_historyBudgetTimer);
    for (plat::TimerId id : _resolveTimers)
        _ctx.app.cancelTimer(id);
    _ctx.app.cancelTimer(_attentionTimer);
    _ctx.app.cancelTimer(_trayWaitTimer);
    _ctx.app.cancelTimer(_pendingNotificationTimer);
    _pendingNotificationTimer = 0;
    _pendingNotifications.clear();
    for (const auto &r : _running)
        r->store->unobserve(r->observer);
    _ctx.app.cancelTimer(_visitedTimer);
    if (_saveTimer) // a change still waiting is written now
        saveSettingsNow();
    if (_notifySaveTimer) // same -- otherwise it fires later against a dead Shell
        saveNotifiedNow();
#ifdef MSGA_SELF_UPDATE
    // The updater outlives us (main owns it): no event or check may reach
    // a dead shell.
    _ctx.app.cancelTimer(_updateTimer);
    if (_updater) {
        _updater->unlisten(_updateListener);
        _updater->onChecked = nullptr;
    }
#endif
    // The views die with us, not later with the window: the composers stash
    // their drafts into the store from their destructors, so nothing of ours
    // may answer a store change once the tree below is cleared.
    _ctx.store.unobserve(_observer);
    _ctx.app.cancelTimer(_textScaleTimer);
    if (_shortcutsDlg)
        _shortcutsDlg->onClosed = nullptr;
    // Settings' own window goes first, without telling us it closed.
    _ctx.app.cancelTimer(_settingsWinTimer);
    if (_settingsWin) {
        if (_settingsDlg)
            _settingsDlg->onClosed = nullptr;
        _settingsWin.reset();
        _settingsDlg = nullptr;
    }
    _win.closeAllPopups();
    _win.root().clearChildren();
    _ctx.window = nullptr;
}

// The title strip. It continues the rail's window-wide nav gradient, so the
// two meet without a seam. On macOS it is the unified header instead: the
// content surface over a subtle rule, as tall as AppKit's title bar, with
// the conversation header (or the workspace's name) in it and the native
// traffic lights over its left end; its context menu holds "Pin
// window on top" (no pin button beside the traffic lights).
class TitleStrip final : public View {
public:
    void paint(gfx::Painter &p) override {
#ifdef __APPLE__
        p.fillRect(bounds(), color(C::Surface));
        p.fillRect({0, height() - 1, width(), 1}, color(C::DividerSubtle));
#else
        // The title is a continuation of the sidebar, including custom themes.
        paintNavGradient(*this, p, C::Sidebar);
#endif
    }
    bool onEvent(Event &e) override {
        if (e.type != EventType::ContextMenu || !onContextMenu)
            return View::onEvent(e);
        onContextMenu(e.windowPos);
        return true;
    }
    void styleChanged() override {
        View::styleChanged();
        if (onStyleChanged)
            onStyleChanged();
    }
    prim::Fn<void(PointF)> onContextMenu;
    prim::Fn<void()>       onStyleChanged; // a theme or palette switch
};

// The conversation title is flexible while signed in. When it disappears
// (sign-out, first load, or a headerless page), center the search across
// the *whole window*, not just the space left of the close button.
class TitleContent final : public View {
public:
    View *heading = nullptr, *pageTitle = nullptr, *search = nullptr;

    void layout() override {
        const bool centered = heading && !heading->visible() &&
                              (!pageTitle || !pageTitle->visible());
        float padL = 0, padR = 0;
        if (centered && parent() && search) {
            const float before = frame().x;
            const float after = std::max(0.f, parent()->width() - frame().right());
            const float space = std::max(0.f, width() - search->currentStyle().w);
            padL = std::clamp(after - before, 0.f, space);
            padR = std::clamp(before - after, 0.f, space);
        }
        const Justify justify = centered ? Justify::Center : Justify::Start;
        if (currentStyle().pad.l != padL || currentStyle().pad.r != padR ||
            currentStyle().justify != justify) {
            auto &s = style();
            s.pad.l = padL;
            s.pad.r = padR;
            s.justify = justify;
        }
        View::layout();
    }
};

// Same 28 px target / 15 px vector size as the conversation Star.
// The very same icon turns during a refresh: no font glyphs, size changes or
// swapping spinner shapes. Hover only changes the ink, never the background.
class PageRefreshButton final : public GlyphButton {
public:
    PageRefreshButton()
        : GlyphButton(Icon::RotateCw, 28, 15, C::SidebarTextMuted, tr("Refresh")) {
        setHoverRepaint(true);
    }
    ~PageRefreshButton() override {
        if (_timer)
            ui::app()->cancelTimer(_timer);
    }
    void setLoading(bool loading) {
        if (loading == _loading)
            return;
        _loading = loading;
        setEnabled(!loading);
        if (loading) {
            _angle = 0;
            _timer = ui::app()->addTimer(33, true, [this] {
                _angle = std::fmod(_angle + 12.f, 360.f); // one turn in ~1 s
                update();
            });
        } else {
            if (_timer)
                ui::app()->cancelTimer(_timer);
            _timer = 0;
        }
        update();
    }
    void paint(gfx::Painter &p) override {
        Clickable::paint(p);
        constexpr float kIconPx = 15;
        const RectF r{
            snapPx((width() - kIconPx) / 2),
            snapPx((height() - kIconPx) / 2),
            kIconPx,
            kIconPx,
        };
        const gfx::Color ink = color(hovered() ? C::SidebarText : C::SidebarTextMuted);
        if (_loading)
            gfx::drawIconRotated(p, Icon::RotateCw, r, ink, _angle);
        else
            gfx::drawIcon(p, Icon::RotateCw, r, ink);
    }
private:
    bool _loading = false;
    plat::TimerId _timer = 0;
    float _angle = 0;
};

// Search stays gently highlighted; hovering adds only one more wash from the
// active palette instead of jumping to the opaque selected-channel colour.
class TitleSearchTrigger final : public Clickable {
public:
    TitleSearchTrigger() {
        setLook({C::SidebarHover, C::SidebarHover, C::SidebarHover, C::None, 9});
        setHoverRepaint(true);
    }

    void paint(gfx::Painter &p) override {
        Clickable::paint(p);
        if (hovered())
            p.fillRoundRect(bounds(), 9, color(C::SidebarHover));
    }
};

void Shell::buildTitleBar(View *parent) {
    auto *strip = parent->add<TitleStrip>();
    _titleBar   = strip;
#ifdef __APPLE__
    // As tall as the title bar AppKit lays the traffic lights out in (the
    // compact unified toolbar's: 38 pt before macOS 26, 40 on it), so
    // they sit centred in the header whatever the OS version makes of it.
    const double native = _win.native().titleBarHeight();
    _titleBarH          = native > 0 ? float(std::round(native)) : kMacTitleBarH;
    _titleBar->style().stack().height(_titleBarH).noShrink();
    // The fallback title while no conversation header shows: the
    // workspace, centred in the window, clear of the traffic lights.
    _titleLabel = _titleBar->add<Label>(tr("msga"), Font::UnifiedTitle);
    _titleLabel->setMaxLines(1);
    _titleLabel->setAlign(text::LayoutOptions::Align::Center);
    _titleLabel->setHitTransparent(true);
    _titleLabel->style().margins(112, 0, 112, 1);
    _pageTitle = _titleBar->add<Label>("", Font::UnifiedTitle);
    _pageTitle->setAlign(text::LayoutOptions::Align::Center);
    _pageTitle->setHitTransparent(true);
    _pageTitle->style().margins(112, 0, 112, 1);
    _pageTitle->setVisible(false);
#else
    _titleBarH = kTitleBarH;
    _titleBar->style().row().height(kTitleBarH).noShrink().items(Align::Center);
    _titleSidebar = _titleBar->add<View>();
    _titleSidebar->style().row().width(kListW + 4).height(kTitleBarH)
        .padding(12, 0, 5, 0).spacing(2).items(Align::Center).noShrink();

    auto *workspace = _titleSidebar->add<Clickable>();
    // Match the conversation-name hover height without consuming the title
    // bar's full height. Extra leading padding balances the logo visually.
    workspace->style().row().height(34).flex(1).padding(8, 0, 4, 0)
        .spacing(5).items(Align::Center);
    workspace->setRole(Role::Button);
    workspace->setLook({C::None, C::SidebarHover, C::SidebarHover, C::None, 6});
    _workspaceAvatar = workspace->add<Avatar>();
    _workspaceAvatar->style().size(22, 22).noShrink();
    _workspaceAvatar->setRadius(5);
    _workspaceAvatar->setPlaceholder(C::Accent);
    _workspaceAvatar->setHitTransparent(true);
    _workspaceAvatar->style().margins(0, 0, 4, 0);
    _workspaceSwitch = workspace;
    _titleLabel = workspace->add<Label>(tr("msga"), Font::HeaderTitle, C::SidebarText);
    _titleLabel->setMaxLines(1);
    _titleLabel->style().shrink = 1;
    workspace->add<IconView>(Icon::ChevronDown, 14, C::SidebarTextMuted);
    workspace->onClick = [this, workspace] {
        const RectF r = workspace->windowRect();
        showWorkspacePicker({r.x, r.y + r.h});
    };
    auto back = _titleSidebar->add<GlyphButton>(
        Icon::ChevronLeft, 28, 16, C::SidebarTextMuted, tr("Back"));
    back->setLook({C::None, C::SidebarHover, C::SidebarHover, C::None, 7});
    back->onClick = [this] { navigateHistory(true); };
    auto forward = _titleSidebar->add<GlyphButton>(
        Icon::ChevronRight, 28, 16, C::SidebarTextMuted, tr("Forward"));
    forward->setLook({C::None, C::SidebarHover, C::SidebarHover, C::None, 7});
    forward->onClick = [this] { navigateHistory(false); };

    // Keep the title and search in one flexible region; without a title,
    // the region balances both sides of the window to center the search.
    auto *content = _titleBar->add<TitleContent>();
    content->style().row().height(kTitleBarH).flex(1).items(Align::Center);
    _header = content->add<ConvHeader>(_ctx, _avatars);
    _pageHeading = content->add<View>();
    _pageHeading->style().row().flex(1).padding(16, 0, 8, 0).spacing(8)
        .items(Align::Center);
    _pageTitle = _pageHeading->add<Label>("", Font::HeaderTitle, C::SidebarText);
    _pageTitle->setMaxLines(1);
    _pageTitle->setHitTransparent(true);
    _pageTitle->style().shrink = 1;
    _pageAction = _pageHeading->add<PageRefreshButton>();
    _pageAction->onClick = [this] {
        for (Page p : {Page::Activity, Page::Threads, Page::Saved, Page::Scheduled})
            if (pageOpen(p) && !pageView(p)->refreshing()) {
                pageView(p)->open();
                return;
            }
    };
    _pageHeading->setVisible(false);
    auto *search = content->add<TitleSearchTrigger>();
    content->heading = _header;
    content->pageTitle = _pageHeading;
    content->search = search;
    search->style().row().width(252).height(32).padding(12, 0).spacing(9)
        .items(Align::Center).noShrink();
    search->setRole(Role::Button);
    search->setTooltip(shortcuts::tip(tr("Search"), shortcuts::Id::QuickSwitch));
    search->add<IconView>(Icon::Search, 18, C::SidebarTextMuted);
    search->add<Label>(tr("Search"), Font::Body, C::SidebarText);
    search->add<View>()->style().flex(1);
    search->add<Label>(shortcuts::nativeKeys(shortcuts::Id::QuickSwitch), Font::Control, C::SidebarTextMuted);
    search->onClick = [this] { showQuickSwitcher(); };
    _titleBar->add<View>()->style().width(16).noShrink();

    _titleActions = _titleBar->add<View>();
    // Only the existing profile/presence control is adopted here; its menu
    // already exposes Settings. No duplicate toolbar entry or Help shortcut.
    _titleActions->style().row().height(kTitleBarH).padding(0, 0, 16, 0)
        .spacing(8).items(Align::Center).noShrink();
    _connectionNotice = _titleActions->add<Label>("", Font::Small, C::SidebarTextMuted);
    _connectionNotice->setVisible(false);
#endif
    strip->onStyleChanged = [this] { styleChanged(); };
    _builtTextScale       = textScale();
    syncChrome();
#ifndef __APPLE__ // macOS keeps its traffic lights
    auto chrome = [&](Icon icon, const char *tip, bool danger) {
        auto *b = _titleBar->add<IconButton>(icon, tip);
        // A centred 34 px hover target, consistent with the title pill.
        // The close button alone gets the theme's danger hover.
        b->style().size(32, 34).margins(0, 0, 8, 0);
        b->setIconSize(12);
        b->setTextColor(C::TitleBarControl);
        b->setLook(
            {C::None,
             danger ? C::Danger : C::SidebarHover,
             danger ? C::Danger : C::SidebarHover,
             C::None,
             7}
        );
        b->setFocusable(false);
        return b;
    };
    // The pin: not on Wayland, where a client can't keep itself on top.
    if (_win.native().supportsAlwaysOnTop()) {
        _pinBtn          = chrome(Icon::PinOff, tr("Pin window on top"), false);
        _pinBtn->onClick = [this] { togglePin(); };
    }
    _closeBtn        = chrome(Icon::WcClose, tr("Close"), true);
    _closeBtn->onClick = [this] {
        if (_win.onCloseRequested)
            _win.onCloseRequested();
    };
#else
    strip->onContextMenu = [this](PointF at) {
        if (!_win.native().supportsAlwaysOnTop())
            return;
        MenuItem pin{1, tr("Pin window on top")};
        pin.checked = _win.native().isAlwaysOnTop();
        Menu::popupAt(_win, at, {pin}, [this](int) { togglePin(); });
    };
#endif
    // The window manager may change these by itself (a double-click on the
    // caption, its own "Always on top").
    _win.onEvent = [this](const plat::Event &e) {
        if (e.type == plat::EventType::StateChanged) {
            updateTitleButtons();
            syncFullScreenChrome();
            syncWindowFrame();
            syncWindowVisible(); // minimised or back
        } else if (e.type == plat::EventType::FocusIn || e.type == plat::EventType::FocusOut)
            updateReading();
        // Dragged onto another monitor: re-fit.
        if (e.type == plat::EventType::Moved) {
            const uint64_t on = _win.native().monitor();
            if (on && on != _fitMonitor)
                fitToScreen();
        }
    };
}

void Shell::syncWindowFrame() {
    if (!_windowFrame)
        return;
    auto *frame = static_cast<WindowFrame *>(_windowFrame);
    const bool rounded = !_win.native().isMaximized() && !_win.native().isFullscreen();
    if (frame->rounded() != rounded) {
        frame->setRounded(rounded);
        _win.setOverlayClip(rounded ? WindowFrame::kInset : 0,
                            rounded ? WindowFrame::kRadius : 0);
}
    }
// What is shown in the message list and the thread panel, built again: the
// rows bake the time format, link previews and their text sizes in.
void Shell::rebuildMessageViews() {
    if (_current == kNoConv)
        return;
#ifdef MSGA_HAVE_MESSAGES
    static_cast<screens::MessageList *>(_messages)->showConversation(_current);
#else
    static_cast<MessageStandIn *>(_messages)->setTarget(_current, 0);
#endif
    if (threadOpen()) {
        _thread->show(_thread->conv, _thread->root, 0);
        applyThreadAccess();
    }
}

// The text's scale as ui::font applies it (the OS's and the app's own).
float Shell::textScale() const {
    const double ts = _ctx.app.settings().textScale;
    return float((ts > 0 ? ts : 1.0) * _ctx.app.userTextScale());
}

// A style change (theme, text size) reached the window. A new text size
// rebuilds the message views, once the window's walk over the tree is done.
void Shell::styleChanged() {
    syncChrome();
    if (textScale() == _builtTextScale || _textScaleTimer)
        return;
    _textScaleTimer = _ctx.app.addTimer(0, false, [this] {
        _textScaleTimer = 0;
        if (textScale() == _builtTextScale)
            return;
        _builtTextScale = textScale();
        rebuildMessageViews();
    });
}

// The native chrome (macOS's title-bar rim and
// traffic lights) dark when the content surface is, whatever the system's
// own appearance — a dark theme on a light-mode Mac would otherwise get a
// bright rim along the top edge. Custom palettes included.
void Shell::syncChrome() {
    const auto dark = [](Color c) {
        const int r = int((c >> 16) & 0xff), g = int((c >> 8) & 0xff), b = int(c & 0xff);
        return std::max({r, g, b}) + std::min({r, g, b}) < 255; // HSL lightness * 2
    };
    _win.native().setDarkChrome(dark(color(C::Surface)));
    // Settings' own window by its panel's colour.
    if (_settingsWin)
        _settingsWin->native().setDarkChrome(dark(color(C::FormBg)));
}

void Shell::syncFullScreenChrome() {
#ifdef __APPLE__
    if (!_titleBar || !_header || !_mainPane)
        return;
    const bool full = _win.native().isFullscreen();
    View      *to   = full ? _mainPane : _titleBar;
    if (_header->parent() == to)
        return;
    std::unique_ptr<View> h = _header->parent()->remove(_header);
    // Over the pane it keeps the strip's height, the tabs right under it.
    h->style().height(_titleBarH).noShrink();
    to->adopt(std::move(h), full ? 0 : -1);
    _titleBar->setVisible(!full);
#endif
}

float Shell::titleBarHeight() const {
    return _titleBar && _titleBar->visible() ? _titleBarH : 0;
}

void Shell::togglePin() {
    plat::Window &w = _win.native();
    w.setAlwaysOnTop(!w.isAlwaysOnTop());
    updateTitleButtons();
}

// The pin turns red while pinned, and its tooltip describes the next action.
void Shell::updateTitleButtons() {
    if (_pinBtn) {
        const bool pinned = _win.native().isAlwaysOnTop();
        _pinBtn->setIcon(pinned ? Icon::Pin : Icon::PinOff);
        _pinBtn->setTextColor(pinned ? C::Danger : C::SidebarTextMuted);
        _pinBtn->setTooltip(pinned ? tr("Unpin window") : tr("Pin window on top"));
    }
}

// The workspace switcher: tiles at the top, the account avatar at the bottom
// (the settings gear remains when signed out); tooltips to the right.
void Shell::buildRail(View *parent) {
    _rail = parent->add<Rail>();
    _rail->style().width(kRailW).noShrink().padding(0, 16, 0, 14).items(Align::Center);
    _wsStack          = _rail->add<WorkspaceStack>();
    _wsStack->onClick = [this](const std::string &key) {
        if (key != _activeKey && onSwitchWorkspace)
            onSwitchWorkspace(key);
    };
    _wsStack->onMenu    = [this](const std::string &key, PointF at) { showWorkspaceMenu(key, at); };
    _wsStack->onReorder = [this](const std::vector<std::string> &keys) {
        // The list follows the rail; the tray menu lists them in that order.
        std::vector<Workspace> sorted;
        for (const std::string &k : keys)
            for (const Workspace &w : _workspaces)
                if (w.key == k)
                    sorted.push_back(w);
        _workspaces = std::move(sorted);
        rebuildTrayMenu();
        if (onReorderWorkspaces)
            onReorderWorkspaces(keys);
    };
    auto *add    = _rail->add<GhostButton>(Icon::Plus, tr("Add workspace"), true);
    _addBtn      = add; // its top margin: setWorkspaces
    add->onClick = [this, add] {
        const RectF r = add->windowRect(); // the menu opens at its top-right
        addWorkspace({r.x + r.w, r.y});
    };
    rebuildAppMenu(); // macOS: the same in the app menu
    _rail->add<View>()->style().flex(1);
    auto *prefs    = _rail->add<GhostButton>(Icon::Settings2, tr("Settings"));
    _prefsBtn      = prefs;
    prefs->onClick = [this] { openSettings(); };
}

// The right panel: the header and the tab strip span the pane; below
// them the messages (list, typing indicator, composer) and the thread panel
// sit on a 1 px splitter.
void Shell::buildMain(View *parent, bool flushEdges) {
    _mainPane = parent->add<InsetPane>(flushEdges);
    _mainPane->style().flex(1);
    _mainPane->style().minW = kMobile ? 0 : 360;

#ifdef __APPLE__
    // The header is the unified title bar's.
    _header = _titleBar->add<ConvHeader>(_ctx, _avatars);
#endif
    _header->onSearch     = [this] { showQuickSwitcher(); };
    _tabs                 = _mainPane->add<ConvTabs>();
#ifndef __APPLE__
    // A dedicated right-aligned action area within the existing tabs strip.
    // Reparent the original huddle button rather than duplicating its click
    // handler or capability/visibility state in the shell.
    _tabs->add<View>()->style().flex(1);
    auto *tabActions = _tabs->add<View>();
    tabActions->style().row().height(38).padding(0, 0, 16, 0)
        .spacing(6).items(Align::Center).noShrink();
    auto *huddle = _header->huddle();
    tabActions->adopt(_header->remove(huddle));
    huddle->style().margins(0, 0, 0, 0);
#endif
    _tabs->onSelect       = [this](int tab) { showTab(tab); };
    _tabs->onBookmarks    = [this] { showBookmarksMenu(); };
    _tabs->onWorkflows    = [this] { showWorkflowsMenu(); };
    // The huddle banner: under the tabs, over the messages.
    _huddleBanner         = _mainPane->add<HuddleBanner>();
    _huddleBanner->onJoin = [this] {
        if (_current != kNoConv && _ctx.openUrl)
            _ctx.openUrl(huddleJoinUrl(_ctx.store, _current));
    };
    // The error banner: under the tabs, across the pane, danger.icon on
    // surface.raised text, 6/12 padding, fonts.md, centred; hidden after 5 s
    // or by its close button (a spacer as wide on the left keeps it centred).
    _errorBar = _mainPane->add<View>();
    _errorBar->style().row().padding(12, 6).spacing(8).noShrink();
    _errorBar->setBackground(C::FormError);
    _errorBar->add<View>()->style().size(20, 1).noShrink();
    _errorBanner = _errorBar->add<Label>("", Font::Control, C::FormBg);
    _errorBanner->setAlign(text::LayoutOptions::Align::Center);
    _errorBanner->setMaxLines(1);
    _errorBanner->style().flex(1).alignSelf(Align::Center);
    {
        auto *close = _errorBar->add<GlyphButton>(Icon::X, 20, 14, C::FormBg, tr("Close"));
        close->style().alignSelf(Align::Center).noShrink();
        close->onClick = [this] { hideError(); };
    }
    _errorBar->setVisible(false);
    _errorBanner->setVisible(false);
    _reconnectBar = _mainPane->add<View>();
    _reconnectBar->style().row().padding(12, 6).spacing(8).items(Align::Center).noShrink();
    _reconnectBar->setBackground(C::FormError);
    _reconnectBar
        ->add<Label>(
            tr("Slack sign-in expired. Showing cached messages."), Font::Control, C::FormBg
        )
        ->style()
        .flex(1);
    _reconnectBar->add<Button>(tr("Reconnect"), Button::Kind::Secondary, Button::Form::Small)
        ->onClick = [this] { onReconnectWorkspace(); };
    _reconnectBar->setVisible(false);
    // The parallel-usage banner: right under it, the same danger bar with
    // light text, a "How to solve this?" link to the setup docs and a close
    // button (xl/xs/sm/xs margins, md spacing); hidden until raised.
    _parallelBanner = _mainPane->add<View>();
    _parallelBanner->style().row().padding(16, 4, 8, 4).spacing(12).noShrink();
    _parallelBanner->setBackground(C::FormError);
    {
        static constexpr const char *kSetupDocsUrl =
            "https://github.com/punarinta/make-slack-great-again/blob/master/docs/SETUP_SLACK.md";
        const std::string lead =
            tr("The same app keys are running on another device and keep "
               "interrupting your Slack connection.");
        const std::string how = tr("How to solve this?");
        text::Style       st  = font(Font::Control, C::FormBg);
        st.color              = themed(C::FormBg);
        text::AttributedText t;
        t.append(lead + " ", st);
        text::Style ls = st;
        ls.underline   = true;
        ls.linkId      = 1;
        t.append(how, ls);
        auto *label = _parallelBanner->add<Label>(lead + " " + how, Font::Control, C::FormBg);
        label->setRichText(std::move(t));
        label->style().flex(1).alignSelf(Align::Center);
        label->onLink = [this](uint32_t) {
            if (_ctx.openUrl)
                _ctx.openUrl(kSetupDocsUrl);
        };
        auto *close = _parallelBanner->add<GlyphButton>(Icon::X, 20, 14, C::FormBg);
        close->style().alignSelf(Align::Start);
        close->onClick = [this] { _parallelBanner->setVisible(false); };
    }
    _parallelBanner->setVisible(false);

    auto *body = _mainPane->add<ThreadBody>();
    body->style().row().flex(1);
    // The message area, with the search overlay over all of it.
    auto *areaHost = body->add<View>();
    areaHost->style().stack().flex(1);
    areaHost->style().minW = ThreadBody::kMessagesW;
    auto *area             = areaHost->add<View>();
    auto *stack            = area->add<View>();
    stack->style().stack().flex(1);
#ifdef MSGA_HAVE_MESSAGES
    _messages = stack->add<screens::MessageList>(_ctx);
    auto *messageList = static_cast<screens::MessageList *>(_messages);
    messageList->setTypingRow(false);
    messageList->onReply = [this](ConvRef c, Ts root) {
        openThread(c, root);
        if (Composer *reply = threadComposer())
            reply->edit().focus();
    };
#else
    _messages = stack->add<MessageStandIn>(_ctx, _avatars);
#endif
    // Until a conversation is open: the shortcuts panel in the list's place.
    _welcome = stack->add<ShortcutsPanel>();
    _messages->setVisible(false);
    _canvas = stack->add<CanvasPage>(_ctx);
    _canvas->setVisible(false);
    _canvas->onError        = [this](const std::string &message) { showError(message); };
    _canvas->onTitleChanged = [this](const std::string &title) {
        if (_current != kNoConv)
            _tabs->setCanvas(true, true, title);
    };
    _files = stack->add<FilesPage>(_ctx);
    _files->setVisible(false);
    buildActivityPage(stack);
    buildThreadsPage(stack);
    buildSavedPage(stack);
    buildScheduledPage(stack);
    _swipeBadge = stack->add<SwipeIndicator>(); // above the list, the panel and the canvas
    _typing     = area->add<TypingIndicator>(_ctx);
    _composer   = area->add<Composer>(_ctx, _drafts);
    _composer->setEnabled(false); // until a conversation is open
#ifdef MSGA_HAVE_MESSAGES
    _composer->pageTarget = &static_cast<screens::MessageList *>(_messages)->list();
#else
    _composer->pageTarget = static_cast<MessageStandIn *>(_messages);
#endif
    _composer->onStartWorkflow = [this](const std::string &trigger) { startWorkflow(trigger); };

    _splitter = body->add<Splitter>([this, body, from = 0.f](float dx, bool pressed) mutable {
        // The splitter: within the range ThreadBody lays the panel out in;
        // well past its widest, the panel takes the whole room.
        if (pressed) {
            from = _thread->width();
            return;
        }
        const auto [lo, hi] = ThreadBody::range(body->avail());
        const float want    = from - dx;
        const bool  full    = want >= hi + ThreadBody::kSnapW;
        if (full && !body->full()) {
            body->setFull(true); // onCoveringChanged sees to the search and focus
        } else if (!full) {
            body->setFull(false);
            _settings.threadWidth = int(std::clamp(want, lo, hi));
        }
        body->invalidateLayout();
    });
    _thread   = body->add<ThreadArea>(_ctx, _avatars, _drafts);
    for (Composer *c : {_composer, _thread->composer})
        setupComposer(*c);
    applyScheduleSend(); // the demo's backend is in place already
    _thread->style().width(float(_settings.threadWidth)).noShrink();
    body->area       = areaHost;
    body->splitter   = _splitter;
    body->thread     = _thread;
    body->savedWidth = &_settings.threadWidth;

    body->onCoveringChanged = [this](bool on) {
        _thread->setCovering(on);
        updateReading();
        if (!on)
            return;
        // When the message pane is covered, move focus to the thread composer.
        Composer *c = _thread->composer;
        if (!_win.focusView() && c->visible() && c->enabled())
            c->edit().focus();
    };
    _splitter->setVisible(false);
    _thread->setVisible(false);
    _header->setVisible(false);
    _tabs->setVisible(false);
    _huddleBanner->setVisible(false);
}

void Shell::setSignedIn(bool on) {
    _signedIn = on;
    refreshRail(); // signed out, the rail stays, no workspace selected
    updateRailVisible();
    _sidebar->setVisible(on);
    _listHandle->setVisible(on);
    static_cast<InsetPane *>(_mainPane)->setLeftInset(!on || _waiting);
    if (!on)
        _header->setVisible(false);
    _mainPane->setVisible(on);
    _signedOut->setVisible(!on);
    // A workspace opening with nothing loaded yet: the waiting state.
    setWaiting(on && !_workspaceNeedsSignIn && _ctx.store().conversationCount() == 0);
    if constexpr (kMobile)
        syncPanes();
    if (on)
        applyPendingNotifications();
}

void Shell::setWorkspaceNeedsSignIn(bool on) {
    if (on == _workspaceNeedsSignIn)
        return;
    _workspaceNeedsSignIn = on;
    _reconnectBar->setVisible(on);
    if (on)
        setWaiting(false);
    updateRailVisible();
    applyComposerAccess();
    applyThreadAccess();
}

void Shell::setConnectionNotice(ConnectionNotice state) {
    _connectionNoticeState = state;
    if (_connectionNotice) {
        _connectionNotice->setText(
            state == ConnectionNotice::Offline ? tr("Offline") :
            state == ConnectionNotice::Reconnecting ? tr("Reconnecting…") : ""
        );
        _connectionNotice->setVisible(state != ConnectionNotice::None);
    }
}

void Shell::updatePageRefresh() {
#ifndef __APPLE__
    if (!_pageAction)
        return;
    for (Page p : {Page::Activity, Page::Threads, Page::Saved, Page::Scheduled})
        if (pageOpen(p)) {
            static_cast<PageRefreshButton *>(_pageAction)->setLoading(pageView(p)->refreshing());
            return;
        }
    static_cast<PageRefreshButton *>(_pageAction)->setLoading(false);
#endif
}

void Shell::setLive(bool on) {
    _live = on;
    if (on) {
        setWaiting(false); // connected: whatever arrived is all there is
        applyPendingNotifications();
    }
}

void Shell::setWorkspaceConnectionLost(bool lost) {
#ifdef MSGA_HAVE_MESSAGES
    static_cast<screens::MessageList *>(_messages)->setWaiting(_waiting, lost);
#endif
}

// A workspace opening with no cache, until the conversations' first arrival:
// the conversation column (sidebar, its resize handle) hidden, header, tabs
// and composer hidden, and the message list in its loading state; then the
// column back, and the welcome panel unless a conversation was opened.
void Shell::setWaiting(bool on) {
    if (on == _waiting)
        return;
    _waiting = on;
    updateRailVisible();
    _sidebar->setVisible(_signedIn && !on);
    _listHandle->setVisible(_signedIn && !on);
    static_cast<InsetPane *>(_mainPane)->setLeftInset(!_signedIn || on);
    if constexpr (kMobile)
        syncPanes();
    if (on) {
        leavePages();
        _header->setVisible(false);
        _tabs->setVisible(false);
        _huddleBanner->setVisible(false);
        _composer->setVisible(false);
        _typing->setVisible(false);
        _canvas->setVisible(false);
        _files->setVisible(false);
        _welcome->setVisible(false);
        _messages->setVisible(true);
    } else if (_current == kNoConv) {
        _messages->setVisible(false);
        _welcome->setVisible(true);
    }
#ifdef MSGA_HAVE_MESSAGES
    static_cast<screens::MessageList *>(_messages)->setWaiting(on);
#endif
}

void Shell::addWorkspace(PointF anchor) {
    // The services to sign in to (the accounts
    // controller shows them).
    if (onAddWorkspace)
        onAddWorkspace(anchor);
}

void Shell::commandsChanged(const std::string &key) {
    if (key == _drafts.scope())
        for (Composer *c : {_composer, threadComposer()})
            if (c)
                c->commandsChanged();
}

// Only when the signed-out page that follows is
// out of sight (hidden to the tray; plat cannot tell "minimized" on every
// OS, so a minimized window is not nudged) — the app telling the user
// it stopped working, so not gated on the notification settings. A click
// raises the window (an id we don't track).
void Shell::showError(const std::string &message) {
    // The banner shows the latest message for 5 s.
    LOG_WARN("shell", "%s", message.c_str());
    _errorBanner->setText(message);
    _errorBanner->setVisible(true);
    _errorBar->setVisible(true);
    _ctx.app.cancelTimer(_errorTimer);
    _errorTimer = _ctx.app.addTimer(5000, false, [this] {
        _errorTimer = 0;
        hideError();
    });
}

void Shell::hideError() {
    _ctx.app.cancelTimer(_errorTimer);
    _errorTimer = 0;
    _errorBar->setVisible(false);
    _errorBanner->setVisible(false);
}

void Shell::showParallelUsage() {
    _parallelBanner->setVisible(true);
}

// Real input anywhere (a press, a key, a
// wheel) feeds the presence link, at most once per 20 s here (the link
// throttles its tickles further; the WhileUsing clock is 30 min).
void Shell::noteActivity() {
    constexpr int64_t kActivityNoteGapMs = 20'000;
    const int64_t     now                = base::monotonicMs();
    if (_lastActivityNote && now - _lastActivityNote < kActivityNoteGapMs)
        return;
    _lastActivityNote = now;
    // Every running workspace's link: presence is per workspace, the user is the same.
    eachBackend([](model::Backend &b) { b.noteUserActivity(); });
}

void Shell::eachBackend(prim::FnRef<void(model::Backend &)> fn) {
    if (_running.empty())
        fn(_ctx.backend());
    for (const auto &r : _running)
        fn(*r->backend);
}

// Hidden to the tray or minimised, backends poll
// only what notifies (the open chat slowly, no presence rounds); shown again,
// they catch up at once.
void Shell::syncWindowVisible() {
    const bool visible = !_hidden && !_win.native().isMinimized();
    if (visible == _windowVisible)
        return;
    _windowVisible = visible;
    _sidebar->setWindowShown(visible);
    eachBackend([visible](model::Backend &b) { b.setWindowVisible(visible); });
}

// The Settings dialog's sample notification with the workspace
// icon (illustrative only); the outcome goes back to the dialog.
void Shell::showSampleNotification(
    plat::Notification n, prim::Fn<void(const std::string &)> result
) {
#ifdef __APPLE__
    result(tr("Submitting notification to macOS\xE2\x80\xA6"));
#endif
    _sampleResult = std::move(result);
    notificationImage({workspaceIconPath()}, [this, n = std::move(n)](plat::Image img) mutable {
        n.image = std::move(img);
        sampleNotificationReady(n);
    });
}

void Shell::sampleNotificationReady(const plat::Notification &n) {
    _sampleNotification = post(n);
#ifdef __APPLE__
    if (_sampleResult)
        _sampleResult(
            _sampleNotification ? tr("Accepted by macOS. If no banner appears, check Focus and "
                                     "notification settings.")
                                : tr("The macOS notification service is unavailable.")
        );
#endif
}

void Shell::notifySessionExpired(const std::string &workspace, const std::string &key) {
    plat::App &pa = _ctx.app.platform();
    if (!_hidden) {
        showError(
            workspace.empty()
                ? std::string(tr("Your session has expired. Sign in again."))
                : i18n::arg(tr("Your %1 session has expired. Sign in again."), workspace)
        );
        return;
    }
    if (!pa.notificationsAvailable())
        return;
    plat::Notification n;
    n.title = tr("Session expired");
    n.body = workspace.empty()
                 ? std::string(tr("Your session has expired. Click to sign in again."))
                 : i18n::arg(tr("Your %1 session has expired. Click to sign in again."), workspace);
    n.timeoutMs = 10000;
    n.silent    = sounds::kSilentNotifications;
    Notified where;
    where.key            = key;
    where.sessionExpired = true;
    where.postedAt       = base::nowSecs();
    const uint64_t id    = nextNotifyId();
    where.pending        = true;
    _notified[id]        = std::move(where);
    notificationImage(
        {workspaceIconPath()}, [this, id, n = std::move(n)](plat::Image img) mutable {
            n.image = std::move(img);
            const auto it = _notified.find(id);
            if (it == _notified.end())
                return;
            if (_ctx.app.platform().notify(id, n)) {
                it->second.pending = false;
                saveNotifiedSoon();
            } else {
                _notified.erase(it);
            }
        }
    );
}

// Schedule-send is Slack's (chat.scheduleMessage): both composers' chevrons
// follow the open workspace. The shell is built before any workspace is
// behind the proxy, so this runs again on every switch.
void Shell::applyScheduleSend() {
    const bool on = _ctx.backend().capabilities().scheduledSend;
    _composer->setScheduleVisible(on);
    _thread->composer->setScheduleVisible(on);
}

void Shell::workspaceChanged() {
    applyScheduleSend();
    refreshWorkspaceIcon();
    rebuildTrayMenu();
    updateHeader();
    loadSorts();
    loadCollapsed();
    applyPendingNotifications();
}

// An expired workspace can be read from its cache, but not posted to; both
// composers show the reason and stay disabled until the workspace signs in
// again or another workspace is opened.
void Shell::applyComposerAccess() {
    if (_current == kNoConv || _current >= _ctx.store().conversationCount())
        return;
    const std::string reason =
        _workspaceNeedsSignIn ? tr("Reconnect to send messages") : std::string();
    if (reason == _composerLock && !reason.empty())
        return;
    _composerLock = reason;
    _composer->setLockReason(reason);
}

void Shell::applyThreadAccess() {
    if (!_thread || !_thread->composer)
        return;
    _thread->composer->setLockReason(
        _workspaceNeedsSignIn ? tr("Reconnect to send messages") : std::string()
    );
}

void Shell::open(ConvRef conv) {
    if (!_signedIn || conv == kNoConv || conv >= _ctx.store().conversationCount())
        return;
    // Opened again: one marked unread is read like any other now.
    _ctx.releaseUnread(conv, 0);
    leavePages();
    showMessageArea();
    if (conv != _current && threadOpen())
        closeThread(); // a leave path: the thread composer stashes its draft
    _current = conv;
    noteNav(here(conv));
    _welcome->setVisible(false);
    _header->setVisible(true);
    _tabs->setVisible(true);
    updateHuddleBanner();
    _composer->setTarget(conv, 0);
    _composer->setEnabled(conv != model::kNoConv); // disabled until one is open
    _composerLock.clear();
    applyComposerAccess();
    _typing->setTarget(conv, 0);
    _sidebar->select(conv);
    showCanvas(false);
    updateHeader();
    // The peer's presence now, not on the
    // poll's next round.
    if (const auto &c = _ctx.store().conversation(conv);
        c.kind == model::ConvKind::Dm && c.dmUser != model::kNoUser)
        _ctx.backend().requestPresence(c.dmUser);
    lookUpCanvas(conv);
    _ctx.store().setVisibleConversation(conv);
    lookUpBookmarks(conv);
    _ctx.backend().setActiveConversation(conv, 0);
#ifdef MSGA_HAVE_MESSAGES
    // The list loads history and marks read once the newest message shows.
    static_cast<screens::MessageList *>(_messages)->showConversation(conv);
#else
    static_cast<MessageStandIn *>(_messages)->setTarget(conv, 0);
    _ctx.backend().loadHistory(conv, 0, nullptr);
    const auto &c = _ctx.store().conversation(conv);
    if (c.latest && c.latest > c.lastRead)
        _ctx.backend().markRead(conv, c.latest);
#endif
    trimHistoryBudget();
    // On a phone the keyboard would cover half the messages: a tap on the
    // composer brings it.
    if constexpr (kMobile)
        showPane(false);
    else
        _composer->edit().focus();
}

void Shell::leaveWorkspace() {
    ++_messageJump; // in-flight jumps/joins belong to the workspace being left
    leavePages();
    _ctx.unreadHolds.clear(); // they name the old workspace's conversations
    if constexpr (kMobile)
        showPane(true);
    if (_activityPage)
        _activityPage->clear(); // its items point into the old workspace
    if (_threadsPage)
        _threadsPage->clear(); // its cards point into the old workspace
    if (_savedPage)
        _savedPage->clear();
    if (_scheduledPage)
        _scheduledPage->clear();
    if (threadOpen())
        closeThread(); // a leave path: the thread composer stashes its draft
    if (_thread)
        _thread->clear();
    _current = kNoConv;
    if (!_navSwitching)
        _pendingNav = {}; // a manual switch cancels a jump
    _composer->setTarget(kNoConv, 0);
    _composer->setEnabled(false);
    _composerLock.clear();
    _typing->setTarget(kNoConv, 0);
    _sidebar->select(kNoConv);
    showCanvas(false);
    _canvas->clear();
    _files->clear();
#ifdef MSGA_HAVE_MESSAGES
    static_cast<screens::MessageList *>(_messages)->clear();
#else
    static_cast<MessageStandIn *>(_messages)->setTarget(kNoConv, 0);
#endif
    _header->show(kNoConv);
    _header->setVisible(false);
    _tabs->setVisible(false);
    _huddleBanner->setVisible(false);
    _messages->setVisible(false);
    _welcome->setVisible(true);
    _ctx.store().setVisibleConversation(kNoConv);
    trimHistoryBudget();
}

void Shell::purgeHistory(const std::string &key) {
    _nav.purge(key);
    if (_pendingNav.key == key)
        _pendingNav = {};
}

void Shell::forgetSidebarPrefs(const std::string &key) {
    const auto sorts =
        std::erase_if(_settings.sidebarSorts, [&key](const Settings::SectionSortPref &p) {
            return p.workspace == key;
        });
    const auto collapsed =
        std::erase_if(_settings.sidebarCollapsed, [&key](const Settings::SectionCollapsedPref &p) {
            return p.workspace == key;
        });
    const auto order =
        std::erase_if(_settings.sidebarSectionOrders, [&key](const Settings::SectionOrderPref &p) {
            return p.workspace == key;
        });
    const auto unreads = std::erase_if(
        _settings.sidebarCollapsedUnreads,
        [&key](const Settings::CollapsedUnreadPref &p) { return p.workspace == key; }
    );
    if (sorts + collapsed + order + unreads > 0)
        saveSettingsSoon();
    if (_collapsedFor == key) { // nothing of it stored back, the next one loads
        _collapsedFor.reset();
        _sidebar->setCollapsed({});
    }
}

NavLocation Shell::here(ConvRef conv) const {
    return {
        _activeKey,
        conv < _ctx.store().conversationCount() ? _ctx.store().conversation(conv).id : std::string()
    };
}

// Follow the Sidebar's existing section and row sort, not the last-opened
// history. Opening a conversation uses the normal reading behavior; this
// shortcut never calls markRead itself.
void Shell::jumpToUnread() {
    if (!_signedIn || _current == kNoConv || topDialog() || _settingsDlg || _win.topPopup())
        return;
    if (View *f = _win.focusView(); f && f->role() == Role::TextInput &&
        !_composer->isAncestorOf(f) && !_thread->composer->isAncestorOf(f))
        return;
#ifdef MSGA_HAVE_MESSAGES
    cancelMessageJump();
    showMessageArea();
    static_cast<screens::MessageList *>(_messages)->jumpToUnread();
#endif
}

// Back/forward history: a jump being applied keeps the forward stack
// (editor undo/redo), every direct open discards it.
void Shell::noteNav(const NavLocation &loc) {
    if (_navApplying) {
        _nav.setCurrent(loc);
    } else {
        _nav.recordOpen(loc);
        _pendingNav = {}; // a direct open wins over a jump still waiting
    }
}

bool Shell::navigateHistory(bool back) {
    if constexpr (kMobile)
        if (back)
            return mobileBack();
    if (blockingOverlay())
        return false;
    // The open workspace's entries must still be listed (left since?), its
    // pages still offered; another workspace must still be running, its
    // entry is checked when its conversations are there.
    const auto valid = [this](const NavLocation &l) {
        if (l.key == _activeKey && _signedIn) {
            if (l.page)
                return pageAvailable(Page(l.page));
            const ConvRef c = _ctx.store().findConversation(l.conv);
            return c != kNoConv && _sidebar->rowState(c).exists;
        }
        return findRunning(l.key) != nullptr && onSwitchWorkspace;
    };
    const NavLocation target = back ? _nav.goBack(valid) : _nav.goForward(valid);
    if (!target.valid())
        return false;
    _pendingNav = target;
    if (target.key != _activeKey || !_signedIn) {
        // The workspace first; its last chat must not
        // count as a direct open, the jump's target replaces it.
        _navSwitching = _navApplying = true;
        onSwitchWorkspace(target.key);
        _navSwitching = _navApplying = false;
    }
    applyPendingNav();
    return true;
}

// The jump's conversation, once its workspace is the open one and its
// conversations are there; one that is gone leaves the last chat open.
void Shell::applyPendingNav() {
    if (!_pendingNav.valid() || _pendingNav.key != _activeKey || !_signedIn)
        return;
    if (_pendingNav.page) { // a page needs no conversations
        const Page p     = Page(_pendingNav.page);
        _pendingNav      = {};
        const bool outer = _navApplying;
        _navApplying     = true;
        showPage(p);
        _navApplying = outer;
        return;
    }
    const model::Store &st = _ctx.store();
    const ConvRef       c  = st.findConversation(_pendingNav.conv);
    if (c == kNoConv || !(_sidebar->rowState(c).exists || st.conversation(c).member)) {
        if (st.conversationCount() > 0)
            _pendingNav = {};
        return;
    }
    _pendingNav      = {};
    const bool outer = _navApplying;
    _navApplying     = true;
    open(c);
    _navApplying = outer;
}

// Side buttons anywhere in the window
// navigate; a swipe that navigates flashes the arrow badge over the chat.
bool Shell::navInput(const plat::Event &e) {
    using T = plat::EventType;
    // A press in a Threads card reads it (as opening the thread did); the
    // press goes on to whatever it is on.
    if (e.type == T::PointerDown && _threadsPage && pageOpen(Page::Threads) &&
        !blockingOverlay())
        _threadsPage->notePress({float(e.pos.x), float(e.pos.y)});
    if ((e.type == T::PointerDown || e.type == T::PointerUp) &&
        (e.button == plat::Button::Back || e.button == plat::Button::Forward)) {
        if (e.type == T::PointerDown && !blockingOverlay())
            navigateHistory(e.button == plat::Button::Back);
        return true; // consumed even under a blocking overlay
    }
    if (e.type == T::Scroll)
        for (View *v = _win.viewAt({float(e.pos.x), float(e.pos.y)}); v; v = v->parent())
            if (v->scrollsX())
                return false; // the swipe is the strip's
    using A = SwipeNav::Action;
    switch (const A act = _swipe.feed(e, base::monotonicMs())) {
    case A::Pass:
        return false;
    case A::Back:
    case A::Forward:
        if (navigateHistory(act == A::Back))
            _swipeBadge->flash(act == A::Back);
        [[fallthrough]];
    case A::Swallow:
        return true;
    }
    return false;
}

// The topmost dialog: a modal dialog (a Dialog covers the window) or the
// quick switcher; not the Settings panel, which is kept apart.
Popup *Shell::topDialog() const {
    return _win.topPopup([this](const Popup &p) {
        return &p == _switcher || (p.place() == Popup::Place::Fill && &p != _settingsDlg);
    });
}

bool Shell::blockingOverlay() const {
    return settingsOverWindow() || topDialog() ||
           _win.topPopup([](const Popup &p) { return p.modal(); });
}

void Shell::closeFrontmost() {
    // A dialog first (like macOS closing a sheet before its window), then the
    // Settings panel; with nothing open the window closes, which hides it to
    // the tray exactly like the title bar's close button.
    if (Popup *d = topDialog()) {
        d->close();
        return;
    }
    if (settingsOverWindow()) {
        _settingsDlg->close();
        return;
    }
    if (_win.onCloseRequested)
        _win.onCloseRequested();
}

// The messages back beside a full-width thread panel: for whatever needs them
// on screen (a conversation opened, the canvas tab, a jump). A
// window too narrow for both shows them only with the thread closed.
void Shell::showMessageArea() {
    if (!_thread)
        return;
    auto *body = static_cast<ThreadBody *>(_thread->parent());
    body->setFull(false);
    if (body->narrow())
        closeThread();
}

static bool shown(const View *v) {
    while (v && v->visible())
        v = v->parent();
    return !v;
}

#ifdef MSGA_HAVE_MESSAGES
// The toolbar button of the message chosen by a key, else of the one under the
// pointer, in any list on screen: the messages, the thread, the Threads page's
// cards.
void Shell::pressTool(int tool) {
    if (tool != screens::MessageList::kSave || _win.topPopup([](const Popup &p) {
            return p.modal();
        }) ||
        settingsOverWindow())
        return;
    std::vector<View *> lists;
    lists.push_back(_messages);
    if (auto *thread = static_cast<screens::ThreadPanel *>(threadPanel()))
        lists.push_back(&thread->list());
    for (size_t i = 0; _threadsPage && i < _threadsPage->cardCount(); ++i) {
        lists.push_back(_threadsPage->card(i).rootList());
        lists.push_back(_threadsPage->card(i).replyList());
    }
    for (const bool byKey : {true, false})
        for (View *v : lists)
            if (auto *list = static_cast<screens::MessageList *>(v);
                shown(list) && list->keyChosen() == byKey && list->pressTool(tool))
                return;
    // Nothing to press: never silently.
    if (!_signedIn || offerSaving())
        return;
    showError(
        i18n::arg(
            tr("Point at a sent message, or choose one with Tab and the arrow keys, then press "
               "%1."),
            shortcuts::nativeKeys(shortcuts::Id::SaveMessage)
        )
    );
}

// Ctrl+Shift+A where messages can't be saved, so no bookmark anywhere: why,
// and for a Slack workspace on app keys, what to change. False: they can be.
bool Shell::offerSaving() {
    const model::Backend &b = _ctx.backend();
    if (b.capabilities().messageReminders)
        return false;
    if (b.service() == model::Backend::Service::Slack)
        offerSettings(
            tr("Save for later"),
            tr("This workspace is connected with Slack app keys, which can't save messages. "
               "Convert it to a Slack session in Settings \xE2\x86\x92 General."),
            uint8_t(settings::SettingsDialog::Page::General)
        );
    else
        showError(tr("Messages can't be saved for later in this workspace."));
    return true;
}
#endif

// Esc that the focused view passed on: a modal popup first (as the window
// would), else the open thread, but only from inside it or with no focus. Esc
// in the channel's composer (a draft there) or elsewhere leaves the thread be
// and hides the focus ring.
void Shell::closeThreadOnEscape() {
    if (Popup *p = _win.topPopup(); p && p->modal()) {
        _win.closePopup(p);
        return;
    }
    View *f = _win.focusView();
    if (threadOpen() && (!f || _thread->isAncestorOf(f))) {
        closeThread();
    } else if (_win.focusVisible()) { // the ring goes, and typing with it to the composer
        _win.setFocus(nullptr);
        if (shown(_composer))
            _composer->edit().focus();
    }
}

namespace {

// A key that types a character (letters, digits, punctuation, space, the
// keypad's), with no modifier but Shift: never a shortcut or navigation.
bool typesText(const Event &e) {
    using K = plat::Key;
    if (e.mods & ui::kModMask & ~uint32_t(plat::ModShift))
        return false;
    const K k = e.key;
    return (k >= K::A && k <= K::Num9) || (k >= K::Space && k <= K::Slash) ||
           (k >= K::Kp0 && k <= K::KpAdd);
}

// Paste, plain or not, as TextEdit takes it.
bool pastes(const Event &e) {
    return e.key == plat::Key::V &&
           (e.mods & ui::kModMask & ~uint32_t(plat::ModShift)) == plat::primaryMod();
}

} // namespace

// The message list takes the focus on a click (its keys scroll it), and so
// does nothing with typing. A character typed there, or a paste, goes to the
// composer below it instead, which takes the focus and the key with it: after
// a click on a message (or on the list to bring the window back after dropping
// a file on it) typing just goes on.
void Shell::typeIntoComposer(const Event &e) {
    if (e.type != EventType::KeyDown || !(typesText(e) || pastes(e)) || topDialog() ||
        settingsOverWindow())
        return;
    View *f = _win.focusView();
    if (!f || f->role() == Role::TextInput)
        return;
    Composer *c = nullptr;
    if (_messages && _messages->isAncestorOf(f))
        c = _composer;
    else if (_thread && _thread->isAncestorOf(f) && !_thread->composer->isAncestorOf(f))
        c = _thread->composer;
    if (c && c->visible() && c->enabled())
        c->edit().focus();
}

bool Shell::moveInSidebar(const Event &e) {
    using shortcuts::Id;
    const bool prevPlain  = shortcuts::matches(Id::PrevConversation, e);
    const bool nextPlain  = !prevPlain && shortcuts::matches(Id::NextConversation, e);
    const bool prevUnread = !prevPlain && !nextPlain && shortcuts::matches(Id::PrevUnread, e);
    const bool nextUnread =
        !prevPlain && !nextPlain && !prevUnread && shortcuts::matches(Id::NextUnread, e);
    const bool prev   = prevPlain || prevUnread;
    const bool next   = nextPlain || nextUnread;
    const bool unread = prevUnread || nextUnread;
    // A menu, a picker, the @ list or a dialog keeps its arrows.
    if ((!prev && !next) || !_signedIn || _win.topPopup() || settingsOverWindow())
        return false;
    // A text field outside the composers keeps its own arrows.
    if (View *f = _win.focusView(); f && f->role() == Role::TextInput &&
        !_composer->isAncestorOf(f) && !_thread->composer->isAncestorOf(f))
        return false;
    if (unread) {
        // Includes unread rows hidden inside collapsed sections; wraps at
        // either end through the same Sidebar ordering.
        const ConvRef target = _sidebar->adjacentUnread(_current, next);
        if (target != kNoConv)
            open(target);
        return true;
    }
    const std::vector<ConvRef> order = _sidebar->order();
    if (order.empty())
        return true;
    const int n    = int(order.size());
    const int at   = int(std::find(order.begin(), order.end(), _current) - order.begin());
    const int dir  = prev ? -1 : 1;
    const int from = at < n ? at : prev ? n : -1; // a page open: _current is none
    for (int step = 1; step <= n; ++step) {
        const int i = from + dir * step;
        if (i < 0 || i >= n)
            break;
        open(order[size_t(i)]);
        break;
    }
    return true;
}

// Tab goes from pane to pane: the sidebar, the messages, their composer, the
// thread's messages and its composer, past what is hidden (the messages under
// a full-width thread) or takes no focus (a locked composer). Dialogs, menus,
// the search and pages keep the usual Tab.
void Shell::focusPane(bool back) {
    if (_win.topPopup([](const Popup &p) { return p.modal(); }) || settingsOverWindow() ||
        !_messages->visible() || !shown(_thread->parent())) {
        _win.focusNext(back);
        return;
    }
    View *const panes[] = {_sidebar, _messages, _composer, _thread, _thread->composer};
    View *const stops[] = {
        _sidebar,
        _composer->pageTarget,
        _composer->tabStop(),
        _thread->composer->pageTarget,
        _thread->composer->tabStop(),
    };
    const int n  = int(std::size(panes));
    int       at = back ? n : -1;
    for (int i = 0; i < n; ++i) // the last match: the thread's composer is inside the thread
        if (View *f = _win.focusView(); f && panes[i]->isAncestorOf(f))
            at = i;
    for (int i = 0; i < n; ++i) {
        at = (at + (back ? n - 1 : 1)) % n;
        if (!shown(stops[at]) || !stops[at]->enabled())
            continue;
        if (at == 0)
            _sidebar->focusSelected();
        else
            _win.setFocus(stops[at], true);
        return;
    }
}

void Shell::openThread(ConvRef conv, Ts root, Ts jumpTarget) {
    cancelMessageJump();
    if (conv != _current)
        open(conv);
    _ctx.releaseUnread(conv, root); // opened again (see open)
    _thread->show(conv, root, jumpTarget); // stashes the previous thread's draft
    applyThreadAccess();
#ifdef MSGA_HAVE_MESSAGES
    // Its reply bar in the list says "Close thread".
    static_cast<screens::MessageList *>(_messages)->setOpenThreadRoot(root);
#endif
    _thread->setVisible(true); // ThreadBody fits the saved width to the window
    if constexpr (kMobile)
        syncThreadChrome();
    _thread->setReading(reading()); // the reopened panel reads like any other visible one
    _splitter->setVisible(true);
    updateReading();
#ifndef MSGA_HAVE_MESSAGES
    _ctx.backend().loadThread(conv, root, nullptr);
#endif
    _ctx.backend().setActiveConversation(conv, root);
    // Navigation works in the thread immediately. The first printable key
    // hands focus to its composer through typeIntoComposer. A reply being
    // typed (the thread opened again) keeps it.
    if (View *f = _win.focusView(); !f || !_thread->composer->isAncestorOf(f))
        _thread->focusMessages(_win.focusVisible());
}

void Shell::closeThread() {
    if (!threadOpen())
        return;
    cancelMessageJump();
    _thread->composer->stashNow();
    static_cast<ThreadBody *>(_thread->parent())->setFull(false);
    _thread->setReading(false);
    _thread->setVisible(false);
    if constexpr (kMobile)
        syncThreadChrome();
    updateReading();
#ifdef MSGA_HAVE_MESSAGES
    // Stop observing the old thread and invalidate any late load completion.
    _thread->panel->list().clear();
    static_cast<screens::MessageList *>(_messages)->setOpenThreadRoot(0);
#endif
    _splitter->setVisible(false);
    _ctx.backend().setActiveConversation(_current, 0);
    updateReading();
    if constexpr (!kMobile)
        _composer->edit().focus();
}

void Shell::setupComposer(Composer &c) {
    c.setAvatars(&_avatars);
    c.gifKey    = [this] { return _settings.effectiveGiphyKey(); };
    c.setGifKey = [this](const std::string &k) {
        _settings.giphyKey = k;
        saveSettingsSoon();
    };
    // The paperclip's chooser starts where the last attach was picked.
    c.attachDir    = [this] { return _settings.lastAttachDir; };
    c.setAttachDir = [this](const std::string &dir) {
        if (dir == _settings.lastAttachDir)
            return;
        _settings.lastAttachDir = dir;
        saveSettingsSoon();
    };
    c.refreshTips();
}

// ── The Threads page ────────────────────────────────────────────────────────

void Shell::buildThreadsPage(View *stack) {
    _threadsPage =
        stack->add<ThreadsPage>(_ctx, _avatars, _drafts, [this](Composer &c) { setupComposer(c); });
    _threadsPage->setVisible(false);
    // The channel behind a card's thread or name at the thread's root.
    const auto toRoot = [this](ConvRef c, Ts root, bool quiet) {
#ifdef MSGA_HAVE_MESSAGES
        jumpToThreadRoot(c, root, quiet);
#else
        (void)c, (void)root, (void)quiet;
#endif
    };
    _threadsPage->onOpenThread = [this, toRoot](ConvRef c, Ts root, Ts message) {
        if (message)
            jumpToMessage(c, message, root);
        else
            openThread(c, root);
        // The thread is open: a root outside the loaded history simply stops.
        toRoot(c, root, true);
    };
    // The channel's name: the channel alone, at the thread (as Slack does).
    _threadsPage->onOpenChannel = [this, toRoot](ConvRef c, Ts root) {
        open(c);
        toRoot(c, root, false);
    };
    _sidebar->onThreads = [this] { showPage(Page::Threads); };
    _threadsPage->onRefreshStateChanged = [this] { updatePageRefresh(); };
}

// ── The Activity page ───────────────────────────────────────────────────────

void Shell::buildActivityPage(View *stack) {
    _activityPage = stack->add<ActivityPage>(_ctx, _avatars);
    _activityPage->setVisible(false);
    _activityPage->onOpenMessage = [this](ConvRef c, Ts ts, Ts thread) {
        jumpToMessage(c, ts, thread);
    };
    _sidebar->onActivity = [this] { showPage(Page::Activity); };
    _activityPage->onRefreshStateChanged = [this] { updatePageRefresh(); };
}

// ── The overview pages ──────────────────────────────────────────────────────

OverviewPage *Shell::pageView(Page p) const {
    switch (p) {
    case Page::Activity:
        return _activityPage;
    case Page::Threads:
        return _threadsPage;
    case Page::Saved:
        return _savedPage;
    case Page::Scheduled:
        return _scheduledPage;
    case Page::None:
        break;
    }
    return nullptr;
}

bool Shell::pageOpen(Page p) const {
    const OverviewPage *v = pageView(p);
    return v && v->visible();
}

bool Shell::pageAvailable(Page p) const {
    const auto caps = _ctx.backend().capabilities();
    switch (p) {
    case Page::Activity:
        return caps.activityView;
    case Page::Threads:
        return caps.threadsView;
    case Page::Saved:
        return caps.messageReminders;
    case Page::Scheduled:
        return caps.scheduledSend;
    case Page::None:
        break;
    }
    return false;
}

// Leaving the conversation for the overview: the conversation's chrome and
// the composer go, the open chat's draft is stashed.
void Shell::showPage(Page p) {
    OverviewPage *page = pageView(p);
    if (!page || !_signedIn || !pageAvailable(p))
        return;
    for (Page o : {Page::Activity, Page::Threads, Page::Saved, Page::Scheduled})
        if (o != p)
            leavePage(o);
    leaveConversationChrome(false);
    // Overview pages use the same title slot as channel/DM headers.
    if (_pageTitle) {
        switch (p) {
        case Page::Activity:  _pageTitle->setText(tr("Activity")); break;
        case Page::Threads:   _pageTitle->setText(tr("Threads")); break;
        case Page::Saved:     _pageTitle->setText(tr("Saved messages")); break;
        case Page::Scheduled: _pageTitle->setText(tr("Scheduled messages")); break;
        case Page::None:      break;
        }
#ifndef __APPLE__
        if (_pageHeading) _pageHeading->setVisible(true);
#else
        _pageTitle->setVisible(true);
#endif
    }
#ifdef __APPLE__
    if (_titleLabel) _titleLabel->setVisible(false);
#endif
    _sidebar->selectNav(p);
    if constexpr (kMobile)
        showPane(false);
    page->setVisible(true);
    page->open();
    updatePageRefresh();
    page->scroll().focus();
    noteNav({_activeKey, {}, uint8_t(p)}); // back/forward lands here too
}

void Shell::leaveConversationChrome(bool keepComposer) {
    cancelMessageJump();
    if (threadOpen())
        closeThread();
    _composer->setTarget(kNoConv, 0); // stashes the conversation's draft
    if (!keepComposer) {
        _composer->setVisible(false);
        _composer->setEnabled(false);
    }
    _current = kNoConv;
    _header->setVisible(false);
    _tabs->setVisible(false);
    _huddleBanner->setVisible(false);
    _messages->setVisible(false);
    _welcome->setVisible(false);
    _canvas->flushPendingSave();
    _canvas->setVisible(false);
    _files->setVisible(false);
    _typing->setTarget(kNoConv, 0);
    _typing->setVisible(false);
    _ctx.backend().setActiveConversation(kNoConv, 0);
    _ctx.store().setVisibleConversation(kNoConv);
    trimHistoryBudget();
}

void Shell::leavePage(Page p) {
    if (!pageOpen(p))
        return;
    pageView(p)->setVisible(false);
    updatePageRefresh();
    if (_pageHeading) _pageHeading->setVisible(false);
#ifdef __APPLE__
    if (_pageTitle) _pageTitle->setVisible(false);
    if (_titleLabel) _titleLabel->setVisible(true);
#endif
    if (_sidebar->selectedNav() == p)
        _sidebar->selectNav(Page::None);
    _composer->setVisible(true);
}

void Shell::leavePages() {
    for (Page p : {Page::Activity, Page::Threads, Page::Saved, Page::Scheduled})
        leavePage(p);
}

// ── The Saved messages page ─────────────────────────────────────────────────

void Shell::buildSavedPage(View *stack) {
    _savedPage = stack->add<SavedPage>(_ctx, _avatars);
    _savedPage->setVisible(false);
    // The conversation opened the usual way, then
    // the jump — inside its thread for a reply (history never lists those).
    _savedPage->onOpenMessage = [this](ConvRef c, Ts ts, Ts thread) {
        jumpToMessage(c, ts, thread);
    };
    _savedPage->onOpenChannel = [this](ConvRef c) { open(c); };
    _sidebar->onSavedMessages = [this] { showPage(Page::Saved); };
    _savedPage->onRefreshStateChanged = [this] { updatePageRefresh(); };
}

// ── The Scheduled messages page ─────────────────────────────────────────────

void Shell::buildScheduledPage(View *stack) {
    _scheduledPage = stack->add<ScheduledPage>(_ctx, _avatars);
    _scheduledPage->setVisible(false);
    _scheduledPage->onOpenChannel = [this](ConvRef c) { open(c); };
    _sidebar->onScheduled         = [this] { showPage(Page::Scheduled); };
    _scheduledPage->onRefreshStateChanged = [this] { updatePageRefresh(); };
}

#ifdef MSGA_MULTIBACKEND
bool Shell::openServiceLink(const std::string &url) {
    // A link into a workspace whose backend knows its own links (a
    // Mattermost server's, by its host and team): resolved there, then
    // opened in that workspace. Dropped once another link was opened or the
    // user went elsewhere meanwhile.
    const uint64_t    request = ++_serviceLink;
    const ConvRef     from    = _current;
    const std::string fromKey = _activeKey;
    for (const auto &r : _running) {
        if (r->key.starts_with("slack:") || !r->live || !r->backend)
            continue;
        const std::string  key   = r->key;
        std::weak_ptr<int> alive = _alive;
        const bool         mine  = r->backend->resolveLink(
            url,
            [this, alive, key, request, from, fromKey](
                model::Backend::LinkTarget t, const std::string &err
            ) {
                if (alive.expired() || request != _serviceLink || _current != from ||
                    _activeKey != fromKey)
                    return;
                Running *run = findRunning(key);
                if (!run || err == "cancelled") // the workspace went away
                    return;
                if (!err.empty() || t.conv == kNoConv) {
                    showError(tr("That message or channel isn't available here."));
                    return;
                }
                if (!showWorkspaceOf(run->store))
                    return;
                if (t.ts)
                    _ctx.openMessage(t.conv, t.ts, t.thread); // joins first if need be
                else
                    openJoining(t.conv);
            }
        );
        if (mine)
            return true;
    }
    return false;
}

#endif

bool Shell::openLink(const std::string &url) {
#ifdef MSGA_MULTIBACKEND
    if (openServiceLink(url))
        return true;
#endif
    return openSlackLink(url);
}

bool Shell::openSlackLink(const std::string &url) {
    using Kind            = SlackDeepLink::Kind;
    // msga:// spells Slack's links too (MSGA's own scheme).
    const std::string   slack  = shell::slackUrlOfAlias(url);
    const SlackDeepLink link   = parseSlackDeepLink(slack);
    const bool          native = isSlackUrl(slack);
    // Never send a registered URI back to the launcher, even after waiting.
    const auto unavailable = [this, owned = native || slack != url] {
        if (owned)
            showError(tr("This Slack link needs an available workspace or conversation."));
        return owned;
    };
    if (link.kind == Kind::None)
        return unavailable();
    // A newer destination wins even if it must wait for a workspace. A
    // previous lookup must never get to cancel the new link in the meantime.
    if (link.kind == Kind::Conversation || link.kind == Kind::User || link.kind == Kind::Workspace)
        cancelMessageJump();
    else
        _pendingSlackLink.clear();
    if (link.kind == Kind::Workspace && link.team.empty()) {
        if (_signedIn && _activeKey.starts_with("slack:"))
            return true;
        for (const auto &r : _running)
            if (r->key.starts_with("slack:") && showWorkspaceOf(r->store))
                return true;
        return true; // slack://open can launch msga at the sign-in screen
    }
    if (link.kind == Kind::App) {
        // App Home is rendered by Slack. Go directly to the web client to
        // avoid a browser redirect back into our own slack:// handler.
        std::string team = link.team;
        if (team.empty() && _signedIn && _activeKey.starts_with("slack:"))
            team = _ctx.store().workspaceId;
        if (team.empty() || !_ctx.openUrl)
            return unavailable();
        std::string web = str::concat({"https://app.slack.com/client/", team, "/", link.id});
        if (!link.tab.empty())
            web += "?tab=" + link.tab;
        _ctx.openUrl(web);
        return true;
    }

    const Running *target     = nullptr;
    ConvRef        conv       = kNoConv;
    bool           connecting = false;
    const bool     useCurrent = link.team.empty() && link.host.empty() &&
                                (native || link.channelName || link.kind != Kind::Conversation);
    for (const auto &r : _running) {
        if (!r->key.starts_with("slack:"))
            continue;
        model::Store &store = *r->store;
        if ((useCurrent && r->key != _activeKey) ||
            (!link.team.empty() && !store.workspaceId.empty() && link.team != store.workspaceId))
            continue;
        if (!r->live) {
            // auth.test supplies the authoritative host, which can differ
            // from the cached one. An expired, read-only session won't connect.
            if (r->backend->capabilities().send)
                connecting = true;
            continue;
        }
        if (!link.host.empty()) {
            net::Url workspace;
            if (!workspace.parse(store.workspaceUrl) || workspace.host != link.host)
                continue;
        }
        ConvRef found = kNoConv;
        if (link.kind == Kind::Conversation) {
            if (link.channelName) {
                for (ConvRef c = 0; c < store.conversationCount(); ++c)
                    if (!store.conversation(c).isDirect() &&
                        store.conversation(c).name == link.id) {
                        found = c;
                        break;
                    }
            } else {
                found = store.findConversation(link.id);
            }
            if (found == kNoConv)
                continue;
            const model::Conversation &c = store.conversation(found);
            if (!c.member && !c.isDirect())
                continue;
        }
        if (target)
            return unavailable(); // an unqualified link may match multiple workspaces
        target = r.get();
        conv   = found;
    }
    // Accounts starts background workspaces on a stagger. They are listed
    // before they have a Store; a host cannot be ruled out until they connect.
    if (!connecting && !useCurrent)
        for (const auto &w : _workspaces)
            if (w.key.starts_with("slack:") && (link.team.empty() || w.id == link.team) &&
                !findRunning(w.key)) {
                connecting = true;
                break;
            }
    if (connecting && (!target || (link.team.empty() && link.host.empty() && !useCurrent))) {
        _pendingSlackLink = url;
        return true;
    }
    if (!target || !showWorkspaceOf(target->store))
        return unavailable();

    switch (link.kind) {
    case Kind::Conversation:
        if (link.message)
            jumpToMessage(conv, link.message, link.thread);
        else
            open(conv);
        break;
    case Kind::User: {
        const uint64_t       request = _messageJump;
        const std::string    key     = _activeKey;
        const model::Store  *store   = &_ctx.store();
        std::weak_ptr<int>   alive   = _alive;
        const model::UserRef user    = _ctx.store().internUser(link.id);
        _ctx.backend().openDm(user, [this, alive, request, key, store](ConvRef dest) {
            if (alive.expired() || request != _messageJump || key != _activeKey ||
                store != &_ctx.store() || !_signedIn)
                return;
            if (dest == kNoConv)
                showError(tr("Couldn't open the chat."));
            else
                open(dest);
        });
        break;
    }
    case Kind::File:
    case Kind::ShareFile:
        openSlackFile(link.id, link.kind == Kind::ShareFile);
        break;
    default:
        break;
    }
    return true;
}

void Shell::openSlackFile(const std::string &id, bool share) {
    const std::string    key   = _activeKey;
    const model::Store   *store = &_ctx.store();
    std::weak_ptr<int>   alive = _alive;
    _ctx.backend().loadFile(
        id, [this, alive, key, store, share](model::File file, const std::string &error) {
            if (alive.expired() || key != _activeKey || store != &_ctx.store() || !_signedIn)
                return;
            if (!error.empty() || file.id.empty()) {
                showError(tr("Couldn't open the Slack file."));
                return;
            }
            if (share) {
                if (file.permalink.empty()) {
                    showError(tr("This Slack file has no shareable link."));
                    return;
                }
                trackForward(showSlackFileShareDialog(
                    _ctx,
                    _win,
                    file.name,
                    [this, alive, key, store, url = std::move(file.permalink)](
                        ConvRef conv, model::UserRef user
                    ) {
                        if (alive.expired() || key != _activeKey || store != &_ctx.store() ||
                            !_signedIn)
                            return;
                        auto send = [this, alive, key, store, url](ConvRef dest) {
                            if (alive.expired() || key != _activeKey ||
                                store != &_ctx.store() || !_signedIn)
                                return;
                            if (dest == kNoConv)
                                showError(tr("Couldn't open the chat."));
                            else
                                _ctx.backend().send(dest, url, 0, nullptr);
                        };
                        if (conv != kNoConv)
                            send(conv);
                        else if (user != model::kNoUser)
                            _ctx.backend().openDm(user, std::move(send));
                    }
                ));
                return;
            }
#ifdef MSGA_HAVE_MESSAGES
            if (file.hasPreview()) {
                screens::showFileViewer(_ctx, _win, nullptr, 0, file);
                return;
            }
#endif
            screens::openFileContent(_ctx, file, alive, true);
        }
    );
}

void Shell::trackForward(ui::Popup *p) {
    _forward = p;
    if (p)
        p->onClosed = [this, p] {
            if (_forward == p)
                _forward = nullptr;
        };
}

void Shell::cancelMessageJump() {
    _pendingSlackLink.clear();
    ++_messageJump;
#ifdef MSGA_HAVE_MESSAGES
    static_cast<screens::MessageList *>(_messages)->cancelJump();
    if (auto *panel = static_cast<screens::ThreadPanel *>(threadPanel()))
        panel->list().cancelJump();
#endif
}

#ifdef MSGA_HAVE_MESSAGES
void Shell::revealThreadMessage(ConvRef conv, Ts ts, Ts root) {
    openThread(conv, root);
    if (auto *panel = static_cast<screens::ThreadPanel *>(threadPanel()))
        panel->list().jumpTo(ts, [this] { showError(tr("Couldn't find the message.")); });
}

void Shell::pageBackTo(
    ConvRef              conv,
    Ts                   ts,
    std::string          title,
    std::string          question,
    prim::Fn<void(bool)> missing,
    bool                 quietMissing
) {
    // About 250 messages (Slack's pages are 50, Mattermost's 60).
    constexpr int  kLookBack = 5;
    const uint64_t request   = _messageJump;
    const std::string key    = _activeKey;
    std::weak_ptr<int> alive  = _alive;
    const auto live = [this, alive, key, conv, request] {
        return !alive.expired() && key == _activeKey && request == _messageJump && _current == conv;
    };
    static_cast<screens::MessageList *>(_messages)->jumpTo(
        ts,
        [this, conv, ts, live, quietMissing, title = std::move(title),
         question = std::move(question), missing = std::move(missing)]() mutable {
            if (!live())
                return;
            if (quietMissing)
                return;
            // The whole history is in, or `ts` falls inside what's loaded
            // (a reply, a gap): paging back can't reach it.
            const model::Conversation &c = _ctx.store().conversation(conv);
            if (!c.hasMoreBefore || c.messages.empty() || ts >= c.messages.front().ts) {
                missing(false);
                return;
            }
            auto d = Dialog::confirm(
                std::move(title),
                i18n::arg(question, str::number(int64_t(c.messages.size()))),
                tr("Keep looking"),
                Button::Kind::Primary,
                themed(C::FormText)
            );
            // Until it's found or the channel's start: leaving the
            // conversation or a newer jump stops it.
            d->onAccepted = [this, conv, ts, live, missing = std::move(missing)]() mutable {
                if (!live())
                    return;
                static_cast<screens::MessageList *>(_messages)->jumpTo(
                    ts,
                    [live, missing = std::move(missing)]() mutable {
                        if (live())
                            missing(true);
                    },
                    INT_MAX
                );
            };
            _win.showPopup(std::move(d));
        },
        kLookBack
    );
}

void Shell::jumpToThreadRoot(ConvRef conv, Ts root, bool quietMissing) {
    if (_current != conv)
        return;
    // Not there (deleted): the channel stays where it opened, unless the
    // user asked to keep looking.
    pageBackTo(
        conv,
        root,
        tr("Thread not found"),
        tr("The thread couldn't be found in the previous %1 messages. Keep looking back? It might "
           "take a while."),
        [this](bool asked) {
            if (asked)
                showError(tr("Couldn't find the thread's message in this channel."));
        },
        quietMissing
    );
}
#endif

void Shell::jumpToMessage(ConvRef conv, Ts ts, Ts thread) {
    if (conv == kNoConv || !ts)
        return;
    if (conv != _current)
        open(conv);
    if (conv != _current)
        return;
    // Back on mobile hides the conversation but keeps it selected.
    if constexpr (kMobile)
        showPane(false);
    // A jump from the Files tab (or the canvas) returns to Messages first:
    // the target row lives behind the message list, not the other page.
#ifdef MSGA_HAVE_MESSAGES
    showTab(ConvTabs::kMessages);
    // A reply held by the Threads feed may predate every loaded channel
    // page. A broadcast may also be outside the loaded channel history.
    if (!thread) {
        const auto *m = _ctx.store().findMessage(conv, ts);
        if (m && m->isReply() && _ctx.store().indexOf(conv, ts) == SIZE_MAX)
            thread = m->threadTs;
    }
    if (thread) {
        revealThreadMessage(conv, ts, thread);
        return;
    }
    auto               &messages = *static_cast<screens::MessageList *>(_messages);
    const uint64_t      request  = _messageJump;
    const model::Store *store    = &_ctx.store();
    const std::string   key      = _activeKey;
    const std::weak_ptr<int> alive = _alive;
    messages.jumpTo(ts, [this, alive, conv, ts, request, store, key] {
        if (alive.expired() || request != _messageJump || store != &_ctx.store() ||
            key != _activeKey || !_signedIn)
            return;
        if (const model::Message *m = _ctx.store().findMessage(conv, ts); m && m->isReply()) {
            revealThreadMessage(conv, ts, m->threadTs);
            return;
        }
        _ctx.backend().loadMessage(
            conv, ts,
            [this, alive, request, conv, ts, store, key](bool ok, model::Message message) {
                if (alive.expired() || request != _messageJump || store != &_ctx.store() ||
                    key != _activeKey || !_signedIn)
                    return;
                if (_ctx.store().indexOf(conv, ts) != SIZE_MAX) {
                    static_cast<screens::MessageList *>(_messages)->jumpTo(ts);
                    return;
                }
                if (!ok || message.ts != ts) {
                    showError(tr("Couldn't find the message."));
                    return;
                }
                if (message.isReply()) {
                    revealThreadMessage(conv, ts, message.threadTs);
                    return;
                }
                // An isolated old message belongs in the thread viewer.
                // Inserting it into the channel history would skip the intervening pages.
                _ctx.store().setThreadRoot(conv, std::move(message));
                revealThreadMessage(conv, ts, ts);
            }
        );
    });
#else
    (void)ts;
    if (thread)
        openThread(conv, thread);
#endif
}

void Shell::setPendingNotificationMaxAgeSecsForTest(int64_t secs) {
    _pendingNotificationMaxAgeSecs = std::max<int64_t>(secs, 0);
    schedulePendingNotificationTimer();
}

void Shell::dropPendingNotification(uint64_t id, bool restoreWindow) {
    const auto it = _pendingNotifications.find(id);
    if (it == _pendingNotifications.end())
        return;
    const bool        shouldRestore = restoreWindow && !it->second.restored;
    const std::string token         = it->second.token;
    _pendingNotifications.erase(it);
    if (shouldRestore)
        restore(token, _settings.notifyKeepInPlace);
    if (!_resolvingNotification)
        schedulePendingNotificationTimer();
}

void Shell::schedulePendingNotificationTimer() {
    if (_pendingNotificationTimer) {
        _ctx.app.cancelTimer(_pendingNotificationTimer);
        _pendingNotificationTimer = 0;
    }
    if (_pendingNotifications.empty())
        return;
    const int64_t now = base::nowSecs();
    int64_t       deadline = 0;
    for (const auto &[id, p] : _pendingNotifications) {
        const int64_t at = p.at + _pendingNotificationMaxAgeSecs;
        if (!deadline || at < deadline)
            deadline = at;
    }
    const int64_t waitMs = std::max<int64_t>(deadline - now, 0) * 1000;
    _pendingNotificationTimer = _ctx.app.addTimer(
        int(std::clamp<int64_t>(waitMs, 0, INT32_MAX)), false, [this] {
            _pendingNotificationTimer = 0;
            applyPendingNotifications();
        }
    );
}

void Shell::activateNotification(uint64_t id, const std::string &action, const std::string &token) {
    if (id && id == _sampleNotification && action == "join") {
        // The sample huddle's "Join": the open conversation's huddle link.
        _ctx.app.platform().openUrl(
            _current != kNoConv ? huddleJoinUrl(_ctx.store, _current)
                                : std::string("https://app.slack.com")
        );
        return;
    }
    const auto it = _notified.find(id);
    if (it == _notified.end()) {
        dropPendingNotification(id, false);
        restore(token, _settings.notifyKeepInPlace);
        return;
    }
    const Notified to = it->second;
    // A huddle's "Join": the browser, the window left where it is.
    if (action == "join" && !to.join.empty()) {
        dropPendingNotification(id, false);
        _notified.erase(it);
        saveNotifiedSoon();
        if (_ctx.openUrl)
            _ctx.openUrl(to.join);
        else
            _ctx.app.platform().openUrl(to.join);
        return;
    }
    auto [pending, inserted] = _pendingNotifications.try_emplace(id);
    pending->second.action = action;
    pending->second.token  = token;
    pending->second.at     = base::nowSecs();
    (void)inserted;
    applyPendingNotifications();
}

// Retry pending notification clicks: each keeps its route in _notified until
// the target workspace/conversation resolves, the route is read/detached, or
// the target is confirmed stale. Re-entrant Store/window events only set flags.
void Shell::applyPendingNotifications() {
    if (_resolvingNotification)
        return;
    if (_pendingNotifications.empty()) {
        schedulePendingNotificationTimer();
        return;
    }
    _resolvingNotification = true;
    std::vector<uint64_t> ids;
    ids.reserve(_pendingNotifications.size());
    for (const auto &[id, p] : _pendingNotifications)
        ids.push_back(id);
    for (const uint64_t id : ids)
        resolvePendingNotification(id);
    _resolvingNotification = false;
    schedulePendingNotificationTimer();
}

void Shell::resolvePendingNotification(uint64_t id) {
    auto pit = _pendingNotifications.find(id);
    if (pit == _pendingNotifications.end())
        return;
    auto nit = _notified.find(id);
    if (nit == _notified.end()) { // read/detached/pruned meanwhile
        dropPendingNotification(id);
        return;
    }
    const Notified to = nit->second;

    const auto restoreOnce = [&] {
        auto p = _pendingNotifications.find(id);
        if (p == _pendingNotifications.end() || p->second.restored)
            return;
        p->second.restored = true;
        restore(p->second.token, _settings.notifyKeepInPlace);
    };
    const auto finishRoute = [&] {
        _pendingNotifications.erase(id);
        if (_notified.erase(id))
            saveNotifiedSoon();
    };
    const auto promptSignIn = [&] {
        if (onReconnectWorkspace) {
            std::weak_ptr<int> alive = _alive;
            _ctx.app.platform().post([this, alive] {
                if (!alive.expired() && onReconnectWorkspace)
                    onReconnectWorkspace();
            });
        } else {
            showError(tr("Your session has expired. Sign in again."));
        }
    };
    const auto finishStale = [&] {
        restoreOnce();
        finishRoute();
        if (to.sessionExpired)
            promptSignIn();
    };

    if (pit->second.action == "join" && !to.join.empty()) {
        const std::string join = to.join;
        finishRoute();
        if (_ctx.openUrl)
            _ctx.openUrl(join);
        else
            _ctx.app.platform().openUrl(join);
        return;
    }
    if (base::nowSecs() - pit->second.at >= _pendingNotificationMaxAgeSecs) {
        // A pending click cannot wait forever (e.g. an empty dead workspace).
        restoreOnce();
        finishRoute();
        if (to.sessionExpired)
            promptSignIn();
        return;
    }

    // Another workspace's: switch to it first (posted, never re-entered from
    // inside the Shell/Accounts activation callbacks), then resolve against
    // its Store.
    if (!to.key.empty() && !(to.key == _activeKey && _signedIn)) {
        if (onSwitchWorkspace && !pit->second.switchTried) {
            if (pit->second.switchQueued)
                return;
            pit->second.switchQueued = true;
            std::weak_ptr<int> alive   = _alive;
            const uint64_t     pendingId = id;
            const std::string  targetKey = to.key;
            _ctx.app.platform().post([this, alive, pendingId, targetKey] {
                if (alive.expired())
                    return;
                auto p = _pendingNotifications.find(pendingId);
                if (p == _pendingNotifications.end())
                    return;
                if (_notified.find(pendingId) == _notified.end()) {
                    dropPendingNotification(pendingId);
                    return;
                }
                p->second.switchQueued = false;
                p->second.switchTried  = true;
                const bool wasResolving = _resolvingNotification;
                _resolvingNotification  = true;
                if (onSwitchWorkspace)
                    onSwitchWorkspace(targetKey);
                _resolvingNotification = wasResolving;
                applyPendingNotifications();
                if (auto q = _pendingNotifications.find(pendingId);
                    q != _pendingNotifications.end())
                    q->second.switchTried = false;
            });
            return;
        }
        const bool activeTarget = to.key == _activeKey && _signedIn;
        Running   *r            = findRunning(to.key);
        if (!activeTarget && !r) {
            bool listed = false;
            for (const Workspace &w : _workspaces)
                if (w.key == to.key) {
                    listed = true;
                    break;
                }
            // A workspace that cannot be opened (gone/unsupported) must not
            // hang the pending click; a not-yet-attached listed one waits.
            if (!onSwitchWorkspace || (!listed && !_workspaces.empty())) {
                finishStale();
                return;
            }
            restoreOnce();
            return;
        }
        if (!activeTarget) {
            restoreOnce();
            return;
        }
    }
    if (to.key.empty() ? !_signedIn : !(to.key == _activeKey && _signedIn)) {
        restoreOnce();
        return;
    }
    Running *r = to.key.empty() ? nullptr : findRunning(to.key);
    if (!to.key.empty() && !(r && r->store == &_ctx.store() && _signedIn)) {
        restoreOnce();
        return;
    }
    if (to.sessionExpired) {
        if (r && !r->backend->capabilities().send)
            setWorkspaceNeedsSignIn(true);
        restoreOnce();
        finishRoute();
        return;
    }
    model::Store &st   = to.key.empty() ? _ctx.store() : *r->store;
    const ConvRef conv = to.convId.empty() ? kNoConv : st.findConversation(to.convId);
    if (conv == kNoConv) {
        const bool live =
            to.key.empty() ? _live : (r ? (r->live || (to.key == _activeKey && _live)) : _live);
        // Live and with a loaded roster that lacks the conversation:
        // confirmed stale. An empty Store can be a cold start still waiting
        // for its roster, so keep that (and a non-live one) pending.
        if (live && st.conversationCount() > 0) {
            finishStale();
            return;
        }
        restoreOnce();
        return;
    }
    // Resolved: consume the route, focus the window and navigate.
    restoreOnce();
    finishRoute();
    if (to.ts)
        jumpToMessage(conv, to.ts, to.root);
    else {
        open(conv);
        if (to.root && conv == _current)
            openThread(conv, to.root);
    }
}

bool Shell::threadOpen() const {
    return _thread && _thread->visible();
}

ui::View *Shell::threadPanel() const {
#ifdef MSGA_HAVE_MESSAGES
    return _thread ? _thread->panel : nullptr;
#else
    return nullptr;
#endif
}

Composer *Shell::threadComposer() {
    return _thread ? _thread->composer : nullptr;
}

// The tabs: Messages, the canvas page (the conversation's canvas, or
// "Add canvas": a blank page the first save turns into one) or the files.
void Shell::showCanvas(bool on) {
    showTab(on ? ConvTabs::kCanvas : ConvTabs::kMessages);
}

void Shell::showTab(int tab) {
    cancelMessageJump();
    showMessageArea(); // the tabs live where the messages are
    const bool hasConversation = _current != kNoConv;
    if (!hasConversation || (tab != ConvTabs::kCanvas && tab != ConvTabs::kFiles))
        tab = ConvTabs::kMessages;
    if (tab != ConvTabs::kCanvas)
        _canvas->flushPendingSave(); // on every tab / conversation switch
    _canvas->setVisible(tab == ConvTabs::kCanvas);
    _files->setVisible(tab == ConvTabs::kFiles);
    const bool messages = tab == ConvTabs::kMessages;
    _messages->setVisible(messages && hasConversation);
    _composer->setVisible(messages && hasConversation);
    _typing->setVisible(messages && hasConversation && !_typing->text().empty());
    _tabs->setActive(tab);
    if (tab == ConvTabs::kCanvas)
        _canvas->open(_current);
    else if (tab == ConvTabs::kFiles)
        _files->open(_current);
    updateReading();
}

// While the open conversation (its header on
// screen) has a live huddle, where the service has huddles.
void Shell::updateHuddleBanner() {
    const bool on = _current != kNoConv && _header->visible() &&
                    _ctx.backend().capabilities().huddles &&
                    _ctx.store().conversation(_current).huddleActive;
    if (_huddleBanner->visible() != on)
        _huddleBanner->setVisible(on);
}

void Shell::updateHeader() {
    if (_current == kNoConv)
        return;
    updateHuddleBanner();
    const auto &c = _ctx.store().conversation(_current);
    _header->show(_current);
    // Canvases on every conversation but an app's DM (the tab is hidden for
    // bots, whose canvases are app-owned), where the service has them.
    const bool app = c.kind == model::ConvKind::Dm && _ctx.store().user(c.dmUser).bot;
    const model::Backend::Capabilities caps = _ctx.backend().capabilities();
    _tabs->setCanvas(
        caps.canvases && !app, !c.canvasId.empty() || !c.canvasTitle.empty(), c.canvasTitle
    );
    _tabs->setFiles(caps.sharedFiles && !app);
    const auto &marks = bookmarks();
    _tabs->setBookmarks(
        caps.bookmarks && std::any_of(marks.begin(), marks.end(), [](const model::Bookmark &b) {
            return b.workflow.empty();
        })
    );
    _tabs->setWorkflows(caps.workflows && !conversationWorkflows().empty());
    _composer->setFeaturedWorkflows(conversationWorkflows().featured);
}

// ── Bookmarks ───────────────────────────────────────────────────────────────

std::string Shell::bookmarkKey(ConvRef conv) const {
    const model::Store &st = _ctx.store();
    if (conv >= st.conversationCount())
        return {};
    return str::concat({st.workspaceId, "/", st.conversation(conv).id});
}

const std::vector<model::Bookmark> &Shell::bookmarks() const {
    static const std::vector<model::Bookmark> kNone;
    if (_current == kNoConv)
        return kNone;
    const auto it = _bookmarks.find(bookmarkKey(_current));
    return it == _bookmarks.end() ? kNone : it->second.items;
}

// Read as a conversation opens; again only once they are 5 minutes old, so
// going back and forth between conversations asks nothing.
void Shell::lookUpBookmarks(ConvRef conv) {
    model::Store   &st  = _ctx.store();
    model::Backend &be  = _ctx.backend();
    const auto     &c   = st.conversation(conv);
    const bool      app = c.kind == model::ConvKind::Dm && st.user(c.dmUser).bot;
    if (!be.capabilities().bookmarks || app)
        return;
    const std::string key = bookmarkKey(conv);
    const int64_t     now = base::nowSecs();
    if (const auto it = _bookmarks.find(key); it != _bookmarks.end() && now - it->second.at < 300)
        return;
    _bookmarks[key].at = now; // asked: not again while this one runs
    // Bind the answer to the Store and Backend that issued it: the backend
    // can outlive this shell (a test's restart), and another workspace may be
    // open by the time it answers. Its late answer is dropped and left
    // retryable when that Store is still alive, never applied to the current
    // workspace's backend or cache.
    std::weak_ptr<int> life = _alive;
    const std::string  ws   = st.workspaceId;
    be.loadBookmarks(
        conv,
        [this, life, key, ws, st = &st, be = &be, conv](
            bool ok, std::vector<model::Bookmark> items
        ) {
            if (life.expired())
                return;
            const bool current =
                st == &_ctx.store() && be == &_ctx.backend() && st->workspaceId == ws;
            if (!current) {
                if (storeAlive(st))
                    if (const auto it = _bookmarks.find(key); it != _bookmarks.end())
                        it->second.at = 0; // unknown: ask again when it is current
                return;
            }
            if (!ok) {
                _bookmarks[key].at = 0; // unknown: ask again on the next open
                return;
            }
            lookUpWorkflowTitles(ws, st, be, conv, items);
            _bookmarks[key].items = std::move(items);
            if (_current != kNoConv && bookmarkKey(_current) == key)
                updateHeader();
        }
    );
}

namespace {

// "https://www.figma.com/file/…" → "figma.com".
std::string linkHost(std::string_view link) {
    if (const size_t s = link.find("://"); s != std::string_view::npos)
        link.remove_prefix(s + 3);
    link = link.substr(0, link.find_first_of("/?#"));
    if (link.starts_with("www."))
        link.remove_prefix(4);
    return std::string(link);
}

} // namespace

std::vector<ui::MenuItem> Shell::bookmarkItems() const {
    std::vector<ui::MenuItem> items;
    const auto               &list = bookmarks();
    for (size_t i = 0; i < list.size(); ++i) {
        const model::Bookmark &b = list[i];
        if (!b.workflow.empty()) // the Workflows tab's
            continue;
        ui::MenuItem m;
        m.id                   = int(i) + 1;
        std::string      title = b.title.empty() ? b.link : b.title;
        std::string_view name  = b.emoji;
        if (name.size() > 2 && name.front() == ':' && name.back() == ':')
            name = name.substr(1, name.size() - 2);
        if (const std::string e = emoji::toUnicode(name); !e.empty())
            title = str::concat({e, " ", title});
        else
            m.icon = uint16_t(Icon::Link);
        m.label = std::move(title);
        m.hint  = linkHost(b.link);
        items.push_back(std::move(m));
    }
    return items;
}

void Shell::openBookmark(size_t i) {
    const auto &list = bookmarks();
    if (i < list.size() && _ctx.openUrl)
        _ctx.openUrl(list[i].link);
}

void Shell::showBookmarksMenu() {
    std::vector<ui::MenuItem> items = bookmarkItems();
    if (items.empty())
        return;
    const RectF r = _tabs->tab(ConvTabs::kBookmarks)->windowRect();
    Menu::popupAt(_win, {r.x, r.y + r.h + 2}, std::move(items), [this](int id) {
        if (id > 0)
            openBookmark(size_t(id - 1));
    });
}

// ── Workflows ───────────────────────────────────────────────────────────────

Shell::ConvWorkflows Shell::conversationWorkflows() const {
    ConvWorkflows out;
    if (_current == kNoConv || _current >= _ctx.store().conversationCount() ||
        !_ctx.backend().capabilities().workflows)
        return out;
    const std::string ws    = _ctx.store().workspaceId;
    auto              named = [&](model::WorkflowLink w) {
        if (const auto it = _workflowInfo.find(ws + "/" + w.trigger);
            it != _workflowInfo.end() && !it->second.title.empty()) {
            w.title       = it->second.title;
            w.description = it->second.description;
        }
        return w;
    };
    for (const model::WorkflowLink &w : _ctx.store().conversation(_current).featuredWorkflows)
        out.featured.push_back(named(w));
    for (const model::Bookmark &b : bookmarks()) {
        if (b.workflow.empty())
            continue;
        const auto seen = [&](const std::vector<model::WorkflowLink> &l) {
            return std::any_of(l.begin(), l.end(), [&](const model::WorkflowLink &w) {
                return w.trigger == b.workflow;
            });
        };
        if (!seen(out.featured) && !seen(out.bookmarked))
            out.bookmarked.push_back(named({b.workflow, b.title, {}}));
    }
    return out;
}

std::vector<ui::MenuItem> Shell::workflowItems() const {
    const ConvWorkflows       wf = conversationWorkflows();
    std::vector<ui::MenuItem> items;
    int                       id = 0;
    auto part = [&](const char *heading, const std::vector<model::WorkflowLink> &list) {
        if (list.empty())
            return;
        ui::MenuItem h;
        h.header = true;
        h.label  = tr(heading);
        items.push_back(std::move(h));
        for (const model::WorkflowLink &w : list) {
            ui::MenuItem m;
            m.id      = ++id;
            m.icon    = uint16_t(Icon::Play);
            m.label   = w.title.empty() ? std::string(tr("Workflow")) : w.title;
            m.hint    = w.description;
            m.enabled = !_workflowStarting;
            items.push_back(std::move(m));
        }
    };
    part(N_("Featured"), wf.featured);
    part(N_("Bookmarked"), wf.bookmarked);
    return items;
}

void Shell::showWorkflowsMenu() {
    std::vector<ui::MenuItem> items = workflowItems();
    if (items.empty())
        return;
    // The triggers in the items' order (ids count from 1).
    const ConvWorkflows      wf = conversationWorkflows();
    std::vector<std::string> triggers;
    for (const auto *l : {&wf.featured, &wf.bookmarked})
        for (const model::WorkflowLink &w : *l)
            triggers.push_back(w.trigger);
    const RectF r = _tabs->tab(ConvTabs::kWorkflows)->windowRect();
    Menu::popupAt(_win, {r.x, r.y + r.h + 2}, std::move(items), [this, triggers](int id) {
        if (id > 0 && size_t(id) <= triggers.size())
            startWorkflow(triggers[size_t(id - 1)]);
    });
}

// A bookmark keeps the title it had when it was made: the workflows' titles
// (and descriptions, the menu's hints) as they are now, once per workspace.
void Shell::lookUpWorkflowTitles(
    const std::string &ws, model::Store *st, model::Backend *be, model::ConvRef conv,
    const std::vector<model::Bookmark> &items
) {
    if (!st || !be || !be->capabilities().workflows)
        return;
    std::weak_ptr<int> life = _alive;
    const auto         drop = [this, life, ws, st, be](const std::string &key) {
        if (life.expired())
            return;
        if (st != &_ctx.store() || be != &_ctx.backend() || st->workspaceId != ws) {
            if (storeAlive(st)) {
                bool dropped = false;
                if (const auto it = _workflowInfo.find(key);
                    it != _workflowInfo.end() && it->second.title.empty()) {
                    _workflowInfo.erase(it); // unknown: ask again when it is current
                    dropped = true;
                }
                if (dropped) {
                    const std::string prefix = ws + "/";
                    for (auto &[k, b] : _bookmarks)
                        if (k.starts_with(prefix))
                            b.at = 0; // reopen reloads the bookmarks/titles
                }
            }
            return;
        }
    };
    for (const model::Bookmark &b : items) {
        if (b.workflow.empty())
            continue;
        const std::string key = ws + "/" + b.workflow;
        if (_workflowInfo.count(key))
            continue;
        _workflowInfo[key] = {b.workflow, {}, {}}; // asked: not again
        be->lookUpWorkflow(b.workflow, [this, life, key, ws, st, be, drop](model::WorkflowLink w) {
            if (life.expired() || st != &_ctx.store() || be != &_ctx.backend() ||
                st->workspaceId != ws) {
                drop(key);
                return;
            }
            if (w.title.empty()) {
                _workflowInfo.erase(key); // unknown: ask again another time
                return;
            }
            _workflowInfo[key] = std::move(w);
            updateHeader(); // the bar's names too
        });
    }
    // The featured ones' descriptions.
    if (conv != kNoConv && conv < st->conversationCount())
        for (const model::WorkflowLink &w : st->conversation(conv).featuredWorkflows) {
            const std::string key = ws + "/" + w.trigger;
            if (_workflowInfo.count(key))
                continue;
            _workflowInfo[key] = {w.trigger, {}, {}};
            be->lookUpWorkflow(
                w.trigger,
                [this, life, key, ws, st, be, drop](model::WorkflowLink x) {
                    if (life.expired() || st != &_ctx.store() || be != &_ctx.backend() ||
                        st->workspaceId != ws) {
                        drop(key);
                        return;
                    }
                    if (x.title.empty())
                        _workflowInfo.erase(key);
                    else
                        _workflowInfo[key] = std::move(x);
                }
            );
        }
}

void Shell::startWorkflow(const std::string &trigger) {
    if (_workflowStarting || _current == kNoConv || trigger.empty())
        return;
    _workflowStarting = true;
    _composer->setWorkflowBusy(true);
    model::Backend     *be   = &_ctx.backend();
    std::weak_ptr<int> life = _alive;
    be->startWorkflow(_current, trigger, [this, life, be](model::Form form, std::string error) {
        if (life.expired())
            return;
        _workflowStarting = false;
        _composer->setWorkflowBusy(false);
        if (!error.empty()) {
            showError(
                error == "no_connection"
                    ? std::string(
                          tr("The workflow couldn't start: Slack didn't answer. Try again.")
                      )
                    : i18n::arg(tr("The workflow couldn't start (%1)."), error)
            );
            return;
        }
        showForm(be, std::move(form));
    });
}

// The roster may not say whether a channel has a
// canvas (conversations.list carries no properties), so look it up, and its
// title for the tab, each time a conversation opens.
void Shell::lookUpCanvas(ConvRef conv) {
    const auto &c   = _ctx.store().conversation(conv);
    const bool  app = c.kind == model::ConvKind::Dm && _ctx.store().user(c.dmUser).bot;
    if (!_ctx.backend().capabilities().canvases || app)
        return;
    _ctx.backend().loadChannelCanvas(conv, [this, conv](std::string fileId) {
        if (fileId.empty() || conv != _current)
            return;
        _ctx.backend().loadCanvasMeta(fileId, nullptr); // the Store gets the title
    });
}

void Shell::onChange(const model::Change &ch) {
    using K = model::ChangeKind;
    if (ch.kind == K::Roster) { // the workspace arrived (or changed): its icon, the tray menu
        refreshWorkspaceIcon();
        rebuildTrayMenu();
        if (_waiting && _ctx.store().conversationCount() > 0)
            setWaiting(false); // the column shows the moment real data arrives
        applyPendingNav();     // a back/forward jump waiting for these conversations
        applyPendingNotifications();
    }
    bool attached = false;
    for (const auto &r : _running)
        attached = attached || r->store == &_ctx.store();
    if (ch.kind == K::Users && _current != kNoConv) {
        // A name resolved later, a presence or DND flip, my phantom state —
        // the open chat's header and "Message …" follow.
        _header->refresh();
        _composer->refreshPlaceholder();
        return;
    }
    // The active Store is not always attached to _running. In that case
    // this observer is its only path for keeping the process-wide history
    // budget in check; attached Stores are handled by onWorkspaceChange().
    if (!attached && ch.kind != K::Typing)
        maybeTrimHistoryBudget();
    // Read here or elsewhere: its notifications go (an attached
    // workspace's own observer does that).
    if ((ch.kind == K::Meta || ch.kind == K::ThreadRead) && !attached)
        withdrawRead(_ctx.store(), {}, ch);
    if (ch.kind == K::Meta || ch.kind == K::Roster) {
        if (ch.kind == K::Meta && !attached && _live)
            huddleChanged(_ctx.store(), {}, ch.conv);
        if (ch.conv == _current)
            updateHeader();
        if (ch.conv == _current || ch.kind == K::Roster)
            _composer->refreshPlaceholder(); // a rename follows while the chat is open
        // A poll or a roster reload brings a burst of Meta: count once after
        // it (each count walks every conversation of every workspace). A
        // Roster was counted already (refreshWorkspaceIcon → refreshRail).
        if (ch.kind == K::Meta)
            attentionSoon();
        return;
    }
    if (!ch.isArrival() || !_live || ch.conv == kNoConv)
        return;
    // The visible MessageList owns read-cursor advancement: only it knows
    // whether the newest row is actually on screen. Arrivals notify through
    // the attached workspace's observer (or this one for an unattached Store).
    model::Store &st = _ctx.store();
    if (!attached)
        messagesArrived(st, {}, ch);
}

// The tray menu: one item per workspace, Settings, Reset window
// size (a frameless window pushed off-screen has no other way back), Quit.
void Shell::rebuildTrayMenu() {
    if (!_tray)
        return;
    using K = plat::MenuItem::Kind;
    std::vector<plat::MenuItem> items;
    if (_haveWorkspaces) {
        // In the rail's order; the open one by the Store's (freshest) name.
        for (size_t i = 0; i < _workspaces.size(); ++i) {
            const Workspace   &w    = _workspaces[i];
            const bool         open = w.key == _activeKey && _signedIn;
            const std::string &name =
                open && !_ctx.store().workspaceName.empty() ? _ctx.store().workspaceName : w.name;
            items.push_back({K::Action, uint32_t(kTrayWorkspace + i), name.empty() ? w.id : name});
        }
    } else if (!_ctx.store().workspaceId.empty()) {
        const std::string &name = _ctx.store().workspaceName;
        items.push_back(
            {K::Action, kTrayWorkspace, name.empty() ? _ctx.store().workspaceId : name}
        );
    }
    items.push_back({K::Separator, 0, ""});
    items.push_back({K::Action, kTraySettings, tr("Settings")});
    items.push_back({K::Action, kTrayResetSize, tr("Reset window size")});
    items.push_back({K::Separator, 0, ""});
    items.push_back({K::Action, kTrayQuit, tr("Quit")});
    _tray->setMenu(std::move(items));
}

// The default size, centred on the window's monitor's work area.
namespace {

// The monitor the window overlaps most, else the one
// the platform names (no positions on Wayland), else the primary.
const plat::Monitor *monitorFor(const plat::Window &w, const std::vector<plat::Monitor> &ms) {
    const plat::Monitor *best = nullptr;
    if (const auto p = w.position()) {
        const plat::Size s     = w.size();
        double           bestA = 0;
        for (const plat::Monitor &m : ms) {
            const plat::Rect &b = m.bounds;
            const double iw = std::min(p->x + s.w, double(b.x + b.w)) - std::max(p->x, double(b.x));
            const double ih = std::min(p->y + s.h, double(b.y + b.h)) - std::max(p->y, double(b.y));
            if (iw > 0 && ih > 0 && iw * ih > bestA) {
                bestA = iw * ih;
                best  = &m;
            }
        }
    }
    for (const plat::Monitor &m : ms)
        if (!best && m.id == w.monitor())
            best = &m;
    for (const plat::Monitor &m : ms)
        if (!best && m.primary)
            best = &m;
    return best ? best : ms.empty() ? nullptr : &ms.front();
}

} // namespace

// Tray rescue: back to the default size (fitted), centred on the current
// monitor. Unlike fitToScreen a deliberate request: it may grow the window.
void Shell::resetWindowGeometry() {
    auto &w = _win.native();
    if (w.isFullscreen())
        w.setFullscreen(false);
    if (w.isMaximized())
        w.setMaximized(false);
    w.setSize({1200, 800});
    fitToScreen();
    const std::vector<plat::Monitor> ms = _ctx.app.platform().monitors();
    if (const plat::Monitor *m = monitorFor(w, ms)) {
        const plat::Rect &a  = m->workArea;
        const plat::Size  sz = w.size();
        w.setPosition({a.x + (a.w - sz.w) / 2.0, a.y + (a.h - sz.h) / 2.0});
    }
}

void Shell::fitToScreen() {
    plat::Window &w = _win.native();
    // Maximised and fullscreen geometry is the window system's business.
    if (w.isMaximized() || w.isFullscreen())
        return;
    const std::vector<plat::Monitor> ms = _ctx.app.platform().monitors();
    const plat::Monitor             *m  = monitorFor(w, ms);
    if (!m || m->workArea.w <= 0 || m->workArea.h <= 0)
        return;
    _fitMonitor         = m->id;
    const plat::Rect &a = m->workArea;
    // The minimum gives way first: a floor bigger than the screen makes the
    // window unshrinkable whatever we do to its size.
    w.setMinSize({std::min(kMinWindowSize.w, a.w), std::min(kMinWindowSize.h, a.h)});
    const plat::Size s = w.size();
    const plat::Size want{std::min(s.w, a.w), std::min(s.h, a.h)};
    if (want.w != s.w || want.h != s.h)
        w.setSize(want);
    // Only a window hanging off the work area moves (nothing on Wayland,
    // where the compositor keeps it on screen and the resize does the work).
    if (const auto p = w.position()) {
        const double x = std::clamp(p->x, double(a.x), double(std::max(a.x, a.x + a.w - want.w)));
        const double y = std::clamp(p->y, double(a.y), double(std::max(a.y, a.y + a.h - want.h)));
        if (x != p->x || y != p->y)
            w.setPosition({x, y});
    }
}

bool Shell::hideToTray() {
    // Closing the window keeps msga running in the tray
    // for badges and notifications — but only while a tray host actually
    // shows our icon (none with Settings → Use tray off), or there would be
    // no way back.
    return hideWindow();
}

void Shell::minimize() {
    // Settings → Minimize to tray: the window leaves the taskbar too. Only our
    // own title bar's button can do this — the OS minimizes (a compositor
    // shortcut, the taskbar) without telling us, as on Wayland.
    if (!(_settings.minimizeToTray && hideWindow()))
        _win.native().minimize();
}

void Shell::startHidden(bool maximized, int waitMs) {
    _hidden          = true;
    _hiddenMaximized = maximized;
    updateReading();
    syncWindowVisible();
    if (_tray && _tray->isVisible())
        return;
    // No icon yet: a tray host still starting (it registers us by itself
    // once there) gets a moment; without one the window shows, so msga is
    // never running out of reach.
    if (!_tray) {
        restore();
        return;
    }
    waitForTray(waitMs);
}

void Shell::waitForTray(int leftMs) {
    constexpr int kPollMs = 250;
    _trayWaitTimer        = _ctx.app.addTimer(kPollMs, false, [this, leftMs] {
        _trayWaitTimer = 0;
        if (!_hidden || (_tray && _tray->isVisible()))
            return; // shown meanwhile, or the icon is there
        if (leftMs > kPollMs)
            waitForTray(leftMs - kPollMs);
        else
            restore();
    });
}

bool Shell::hideWindow() {
    if (!_tray || !_tray->isVisible())
        return false;
    saveState(false); // no fsync on the UI thread for a hide
    _hiddenMaximized = _win.native().isMaximized();
    _win.native().hide();
    _hidden = true;
    updateReading();
    syncWindowVisible();
    return true;
}

bool Shell::reading() const {
    if constexpr (kMobile)
        if (mobileListShown())
            return false;
    return _win.isActive() && !_hidden;
}

// In the background the open chat
// accrues unreads and notifies; back in front it is marked read. The thread
// panel the same, and a closed one (it keeps its thread) reads nothing.
void Shell::updateReading() {
#ifdef MSGA_HAVE_MESSAGES
    const bool on = reading();
    bool       messagesOn = on && _messages->visible();
    if (_thread) {
        const auto *body = static_cast<const ThreadBody *>(_thread->parent());
        // A thread dragged over the messages hides their ancestor, not the
        // MessageList itself. Anticipate covering once its width is known;
        // zero before the first layout is not a narrow window.
        const bool covered = body->width() > 0 && (body->full() || body->narrow());
        messagesOn         = messagesOn && !covered;
    }
    static_cast<screens::MessageList *>(_messages)->setReading(messagesOn);
    // A closed panel stays hidden; it must not keep reading in the background.
    if (_thread)
        _thread->setReading(on && threadOpen());
#endif
}

// ── Updates and restarts ────────────────────────────────────────────────────

#ifdef MSGA_SELF_UPDATE
void Shell::setUpdater(update::Updater *u) {
    if (_updater)
        _updater->unlisten(_updateListener);
    _updater = u;
    rebuildMenuBar(); // Help → Check for updates comes and goes with it
    if (!u)
        return;
    _updateListener = u->listen([this](const update::Updater::Event &e) {
        using K = update::Updater::Event::Kind;
        if (e.kind == K::Ready)
            _updateBar->showUpdateReady();
        else if (e.kind == K::Failed)
            showError(e.message); // the error banner
    });
    u->onChecked    = [this](int64_t when) {
        _settings.lastUpdateCheck = when; // when the last check ran
        saveSettingsSoon();
    };
    // A silent check 5 s after the start (none with auto-checks off).
    _ctx.app.cancelTimer(_updateTimer);
    _updateTimer = _ctx.app.addTimer(5000, false, [this] {
        _updateTimer = 0;
        if (_updater)
            _updater->checkInBackground(_settings.autoUpdates);
    });
}

// The replaced binary starts again; on macOS
// the DMG opens instead.
void Shell::applyUpdate() {
#ifdef __APPLE__
    if (_updater && !_updater->downloadedPath().empty())
        _ctx.app.platform().openUrl(file::toFileUrl(_updater->downloadedPath()));
#else
    restart();
#endif
}
#endif

void Shell::restart() {
    base::relaunchOnExit(restartArgs);
    quit();
}

void Shell::quit() {
    saveState();
    if (onQuit)
        onQuit();
}

void Shell::restore(const std::string &token, bool inPlace) {
    auto &w = _win.native();
    if (_hidden) {
        _hidden = false;
        w.show();
        if (_hiddenMaximized)
            w.setMaximized(true);
        updateReading();
        fitToScreen(); // on show: monitors may have changed meanwhile
    }
    syncWindowVisible();
    // Un-minimising is the backend's job (Wayland remaps the window); `inPlace`
    // skips that re-map (notifyKeepInPlace). A token never re-maps.
    if (!token.empty())
        w.activateWithToken(token);
    else if (inPlace)
        w.activateInPlace();
    else
        w.activate();
}

void Shell::handleAppEvent(const plat::Event &e) {
    using T = plat::EventType;
    switch (e.type) {
    case T::MonitorsChanged: // added, removed, resized, rescaled, a panel appeared
        fitToScreen();
        break;
    case T::QuitRequested: // macOS Cmd+Q, the Dock's Quit: the tray's Quit
        quit();
        break;
    case T::SettingsRequested: // the macOS app menu's Settings…
        restore({});
        openSettings();
        break;
    case T::AboutRequested: // the macOS app menu's About msga
        restore({});
        openSettingsPage(uint8_t(settings::SettingsDialog::Page::About));
        break;
    case T::AppMenuItem:
        if (e.id == kAppMenuAddWorkspace) {
            restore({});
            // The rail's + when it shows, as if it were clicked; else the
            // window's top-left corner.
            const RectF r = _addBtn && _addBtn->visible() && !(_signedOut && _signedOut->visible())
                                ? _addBtn->windowRect()
                                : RectF{8, titleBarHeight(), 0, 0};
            addWorkspace({r.x + r.w, r.y});
        } else if (e.id >= kAppMenuFontSize && e.id < kAppMenuFontSize + 4) {
            setFontSize(int(e.id - kAppMenuFontSize));
        } else if (e.id >= kAppMenuAddService) {
            if (onAddService) {
                restore({});
                onAddService(int(e.id - kAppMenuAddService));
            }
        } else if (e.id == kAppMenuShortcuts) {
            showShortcutsDialog();
#ifdef MSGA_SELF_UPDATE
        } else if (e.id == kAppMenuCheckUpdates) {
            checkForUpdates();
#endif
        } else if (e.id == kAppMenuWebsite) {
            _ctx.app.platform().openUrl("https://msga.app");
        }
        break;
    case T::TrayActivated:
        // Like Telegram: restore the window when it is
        // tucked away in the tray or minimised; otherwise do nothing.
        if (_hidden || !_win.native().isActive())
            restore(e.activationToken);
        break;
    case T::TrayMenuItem:
        switch (e.id) {
        case kTraySettings:
            restore(e.activationToken);
            openSettings();
            break;
        case kTrayResetSize:
            restore(e.activationToken);
            resetWindowGeometry();
            break;
        case kTrayQuit:
            quit();
            break;
        default:
            // A workspace: restore, then switch to it.
            if (e.id >= kTrayWorkspace) {
                restore(e.activationToken);
                const size_t i = e.id - kTrayWorkspace;
                if (i < _workspaces.size() && _workspaces[i].key != _activeKey &&
                    onSwitchWorkspace) {
                    const std::string key = _workspaces[i].key;
                    onSwitchWorkspace(key);
                }
            }
            break;
        }
        break;
    case T::NotificationFailed:
        if (e.id && e.id == _sampleNotification && _sampleResult)
            _sampleResult(i18n::arg(tr("Notification status: %1"), e.text));
        break;
    case T::NotificationActivated:
        activateNotification(e.id, e.action, e.activationToken);
        break;
    case T::NotificationClosed:
        // OSes with a notification history (Plasma, Windows Action Centre)
        // may deliver NotificationActivated after Closed. Keep the route
        // until read/detach or the existing age/count pruning drops it.
        break;
    case T::InstanceActivated: {
        // A second launch: show this one, unless it asked to start hidden
        // too (autostart run twice) or only brings a theme (a script's).
        const auto &a     = e.strings;
        const auto  theme = std::find(a.begin(), a.end(), kImportThemeFlag);
        if (theme != a.end() && theme + 1 != a.end())
            importTheme(theme[1]);
        if (theme == a.end() && std::find(a.begin(), a.end(), kStartMinimizedFlag) == a.end())
            restore(e.activationToken);
        break;
    }
    default:
        break;
    }
}

// Unread badges and the tray icon: each workspace's own dot on
// its rail tile; the app icon badge (Dock, taskbar, launcher) and the tray
// dot sum every workspace except the muted ones (their tiles still show).
void Shell::updateAttention() {
    if (_attentionTimer) {
        _ctx.app.cancelTimer(_attentionTimer);
        _attentionTimer = 0;
    }
    const model::Store      &open      = _ctx.store();
    const model::NotifyLevel fallback  = defaultLevel();
    const bool               bold      = _settings.boldMentionsOnly;
    const bool               allUnread = _settings.railDotLevel == 0;
    std::vector<Attention>   unmuted;
    bool                     attached = false;
    for (const auto &r : _running) {
        if (r->store == &open) {
            attached = true;
            r->dirty = true; // the open one is recounted on every call, as before
        }
        if (r->dirty) {
            r->att   = workspaceAttention(*r->store, fallback, r->backend->nowSecs(), bold);
            r->dirty = false;
        }
        if (RailTile *t = _wsStack->find(r->key))
            t->setDot(railDot(r->att, allUnread));
        if (!r->store->workspaceMuted)
            unmuted.push_back(appShare(r->att, r->store->directElsewhere()));
    }
    if (!attached && _signedIn) { // the demo, tests: the open Store alone
        const Attention a = workspaceAttention(open, fallback, _ctx.backend().nowSecs(), bold);
        if (RailTile *t = _wsStack->find(_activeKey))
            t->setDot(railDot(a, allUnread));
        if (!open.workspaceMuted)
            unmuted.push_back(appShare(a, open.directElsewhere()));
    }
    const Attention sum   = sumAttention(unmuted);
    const int       n     = sum.important;
    const AppBadge  badge = appBadge(sum, _settings.badgeLevel == 0);
    if (badge != _lastBadge)
        _ctx.app.platform().setBadgeCount(badge.count, badge.dot, badge.dot ? tr("Unread") : "");
    // The tray picture has three states (dot() reads the same two facts
    // refreshTrayIcon draws), so a new count alone draws nothing new.
    const int tray = sum.dot();
    if (tray != _lastTray)
        refreshTrayIcon(n, sum.unread || n > 0);
    _lastBadge = badge;
    _lastTray  = tray;
}

void Shell::refreshTrayIcon(int mentions, bool unread) {
    if (!_tray)
        return;
    // The paper plane (gfx/icon_tray.svg, compiled as Icon::Tray), with a
    // dot in the corner: red while a DM or mention waits,
    // blue for plain unread activity. Muted conversations count for neither.
#ifdef __APPLE__
    const gfx::Color plane = 0xff000000U; // a template's alpha is all that counts
    const int        px[]  = {18, 36};
#else
    const gfx::Color plane = 0xffffffffU; // panels and taskbars are dark by default
    const int        px[]  = {16, 22, 32, 44};
#endif
    // Settings → Tray icon: the user's own picture instead of the plane.
    // Fitted into a square and, by default, a white silhouette like the
    // built-in plane.
    const std::string custom =
        _settings.customTrayIcon && !_settings.trayIconPath.empty()
            ? _settings.trayIconPath + (_settings.trayMonochrome ? "\x01m" : "")
            : std::string();
    _trayMentions = mentions;
    _trayUnread   = unread;
    if (custom != _trayImagePath) {
        _trayImagePath = custom;
        _trayImage.reset();
        _trayDecoding = !custom.empty();
        if (_trayDecoding) { // read and decoded on a worker, not here
            auto out = std::make_shared<std::shared_ptr<const gfx::Bitmap>>();
            model::runInBackground(
                _ctx.app.platform(),
                [out, path = _settings.trayIconPath, mono = _settings.trayMonochrome] {
                    std::string bytes;
                    gfx::Bitmap bmp;
                    if (file::readAll(path, &bytes) && decodeTrayPicture(bytes, &bmp))
                        *out = std::make_shared<gfx::Bitmap>(trayPicture(bmp, mono));
                },
                [this, alive = std::weak_ptr<int>(_alive), out, custom] {
                    if (alive.expired() || custom != _trayImagePath)
                        return; // the shell is gone, or another picture is wanted
                    _trayImage    = std::move(*out);
                    _trayDecoding = false;
                    refreshTrayIcon(_trayMentions, _trayUnread);
                }
            );
        }
    }
    if (_trayDecoding)
        return;
#ifdef __APPLE__
    // An NSImage template, so the menu bar tints it — the plane, or a
    // monochrome custom picture; a colour picture keeps its colours. In a
    // template the dot is a white mask too, with a clear halo cut around it.
    const bool templ = !_trayImage || _settings.trayMonochrome;
#else
    const bool templ = false;
#endif
    std::vector<plat::Image> sizes;
    for (int n : px) {
        gfx::Bitmap b(n, n);
        {
            gfx::Painter p(b.view(), 1.f);
            if (_trayImage)
                p.drawBitmap(_trayImage->view(), {0, 0, float(n), float(n)});
            else
                gfx::drawIcon(p, Icon::Tray, {0, 0, float(n), float(n)}, plane);
        }
        if (mentions > 0 || unread) {
            const float d = std::max(6.f, float(n) * 0.3f);
            const float c = float(n) - d / 2;
#ifdef __APPLE__
            if (templ) // a clear halo, so the dot stays apart from the plane's wing
                gfx::clearDisc(b, c, c, d / 2 + float(n) * 4 / 128);
#endif
            gfx::Painter p(b.view(), 1.f);
            p.fillCircle(
                {c, c},
                d / 2,
                templ          ? 0xffffffffU
                : mentions > 0 ? 0xffcd2553U
                               : 0xff1d9bd1U
            );
        }
        sizes.push_back(toPlatImage(b));
    }
    _tray->setTemplate(templ);
    _tray->setIcon(sizes);
}

void Shell::openSettings() {
    openSettingsAt(uint8_t(settings::SettingsDialog::Page::Appearance));
}

void Shell::openAiSettings() {
    // An open dialog turns to the page.
    if (_settingsDlg)
        _settingsDlg->showPage(settings::SettingsDialog::Page::Ai);
    else
        openSettingsAt(uint8_t(settings::SettingsDialog::Page::Ai));
}

void Shell::openSettingsAt(uint8_t page) {
    if (_settingsDlg) {
        if (_settingsWin) // in its own window: bring that forward
            _settingsWin->native().activate();
        return;
    }
    settings::SettingsDialog::Hooks hooks;
    // What the dialog changes is on disk at once (its pages say so).
    hooks.changed = [this] {
        saveSettingsAsync();
        applySettings();
    };
#ifdef MSGA_SELF_UPDATE
    hooks.updater = _updater;
#endif
    hooks.restart          = [this] { restart(); };
    hooks.testNotification = [this](
                                 plat::Notification n, prim::Fn<void(const std::string &)> result
                             ) { showSampleNotification(std::move(n), std::move(result)); };
    hooks.pickTrayIcon     = [this](prim::Fn<void()> after) {
        Popup *d = showTrayIconDialog(
            _ctx,
            _settingsWin ? *_settingsWin : _win,
            _settings.customTrayIcon ? _settings.trayIconPath : std::string(),
            _settings.trayMonochrome,
            [this, after](const std::string &path, bool mono) {
                _settings.trayMonochrome = mono;
                _settings.trayIconPath   = path;
                // A picture saved turns the custom icon on; "Use default" off.
                _settings.customTrayIcon = !path.empty();
                saveSettingsAsync();
                applySettings();
                after();
            }
        );
        d->onClosed = after;
    };
    hooks.clearState = [this] {
        // Re-seeded from what is known now.
        _sidebar->clearVisited();
        storeVisited();
        saveSettingsAsync();
    };
    hooks.importSlackSession   = onImportSlackSession;
    hooks.convertToSession     = onConvertToSession;
    hooks.oauthSlackWorkspaces = oauthSlackWorkspaces ? oauthSlackWorkspaces() : 0;
    // The theme's source: the open workspace if it can read the account's
    // Slack theme, else the first running one that can (by key: it may stop
    // while the dialog is open).
    std::string themeKey;
    for (const auto &r : _running)
        if (r->backend->capabilities().sidebarTheme &&
            (themeKey.empty() || (r->store == &_ctx.store() && _signedIn)))
            themeKey = r->key;
    if (!themeKey.empty() || (_running.empty() && _ctx.backend().capabilities().sidebarTheme))
        hooks.fetchSlackTheme = [this,
                                 themeKey](settings::SettingsDialog::Hooks::SlackThemeDone done) {
            const Running  *r = themeKey.empty() ? nullptr : findRunning(themeKey);
            model::Backend *b = r ? r->backend : themeKey.empty() ? &_ctx.backend() : nullptr;
            if (!b) {
                done({}, {}, "no_workspace");
                return;
            }
            b->loadSidebarTheme([done](model::Backend::SidebarTheme t, std::string err) {
                done(std::move(t.iaTheme), std::move(t.legacyValues), std::move(err));
            });
        };
    auto *dlg = new settings::SettingsDialog(
        _ctx, _settings, std::move(hooks), settings::SettingsDialog::Page(page)
    );
    _settingsDlg = dlg;
    if (settingsInWindow) {
        openSettingsWindow(dlg);
        return;
    }
    dlg->onClosed = [this, dlg] {
        if (_settingsDlg == dlg)
            _settingsDlg = nullptr;
#ifdef __APPLE__
        _header->setEnabled(true);
#endif
    };
#ifdef __APPLE__
    // Settings covers the body, but the unified header is in the title bar:
    // its actions are blocked while Settings is open.
    _header->setEnabled(false);
#endif
    _win.showPopup(std::unique_ptr<Popup>(dlg));
    dlg->sections().focus();
}

void Shell::openSettingsWindow(settings::SettingsDialog *dlg) {
    // A plain titled window the size of the panel, centred on the main one.
    const ui::SizeF  sz = settings::SettingsDialog::panelSize();
    const int        w0 = int(sz.w), h0 = int(sz.h);
    plat::WindowDesc desc;
    desc.title   = tr("Settings");
    desc.size    = {w0, h0};
    desc.minSize = {w0 * 4 / 5, h0 * 4 / 5};
    if (const auto at = _win.native().position()) {
        const plat::Size main = _win.native().size();
        desc.position         = plat::Point{
            at->x + std::max(0, (main.w - w0) / 2), at->y + std::max(0, (main.h - h0) / 2)
        };
    }
    _ctx.app.cancelTimer(_settingsWinTimer);
    _settingsWinTimer  = 0;
    _settingsWin       = std::make_unique<ui::Window>(desc);
    ui::Window &w      = *_settingsWin;
    // Its close button and Cmd+W close Settings; the window goes after.
    w.onCloseRequested = [this] {
        if (_settingsDlg)
            _settingsDlg->close();
    };
    w.addShortcut(plat::Key::W, ui::Window::kPrimary, [this] {
        if (_settingsDlg)
            _settingsDlg->close();
    });
    dlg->onClosed = [this, dlg] {
        if (_settingsDlg == dlg)
            _settingsDlg = nullptr;
        // Not from inside its own event: once this one is through.
        _ctx.app.cancelTimer(_settingsWinTimer);
        _settingsWinTimer = _ctx.app.addTimer(0, false, [this] {
            _settingsWinTimer = 0;
            if (!_settingsDlg)
                _settingsWin.reset();
        });
    };
    dlg->fillWindow();
    syncChrome();
    w.showPopup(std::unique_ptr<Popup>(dlg));
    w.native().activate();
    dlg->sections().focus();
}

std::string Shell::workspaceIconPath() const {
    // The chosen picture, else the server's.
    return workspaceIcon(_ctx.app.platform(), _ctx.store().workspaceId, _ctx.store().workspaceIcon);
}

void Shell::refreshWorkspaceIcon() {
    refreshRail();
}

void Shell::setWorkspaces(std::vector<Workspace> list, std::string activeKey) {
    _haveWorkspaces = true;
    _workspaces     = std::move(list);
    _activeKey      = std::move(activeKey);
    _drafts.setScope(_activeKey); // its drafts, not another workspace's
    refreshRail();
    rebuildTrayMenu();
    rebuildAppMenu();
}

std::vector<std::string> Shell::railOrder() const {
    return _wsStack->keys();
}

View *Shell::workspaceTile(const std::string &key) const {
    return _wsStack->find(key);
}

int Shell::workspaceDot(const std::string &key) const {
    const RailTile *t = _wsStack->find(key);
    return t ? t->dot : -1;
}

// The rail as Settings::showRail says, but always there while the sidebar
// (its footer's avatar menu brings the rail back) is not: signed out or
// waiting, the rail is the only way to another workspace or a new one.
void Shell::updateRailVisible() {
    if constexpr (kMobile) {
        syncPanes(); // beside the list
        return;
    }
#ifndef __APPLE__
    if (_sidebar) {
        SidebarFooter &footer = _sidebar->footer();
        if (footer.parent() != _titleActions) {
            _titleActions->adopt(footer.parent()->remove(&footer));
            footer.setInTitleBar();
        }
        footer.setVisible(_signedIn);
    }
    if (_workspaceSwitch)
        _workspaceSwitch->setVisible(true);
    _rail->setVisible(false);
#else
    const bool show = _settings.showRail || !_signedIn || _waiting || _workspaceNeedsSignIn;
    if (_sidebar) {
        SidebarFooter &footer = _sidebar->footer();
        View *destination = show ? _rail : static_cast<View *>(_sidebar);
        if (footer.parent() != destination) {
            // Move the existing control: its presence state, task observer,
            // timer and callbacks should not be duplicated.
            destination->adopt(footer.parent()->remove(&footer));
            footer.setInRail(show);
        }
        footer.setVisible(!show || _signedIn);
    }
    _prefsBtn->setVisible(show && !_signedIn);
    _rail->setVisible(show);
#endif
}

void Shell::refreshRail() {
    // Without the accounts controller (the demo, tests) the rail shows the
    // Store's workspace alone while signed in.
    std::vector<std::string> keys;
    if (_haveWorkspaces)
        for (const Workspace &w : _workspaces)
            keys.push_back(w.key);
    else if (_signedIn)
        keys.push_back(_activeKey);
    if (!_wsStack->dragging() && keys != _wsStack->keys())
        _wsStack->setKeys(keys);
    plat::App &pa = _ctx.app.platform();
    for (size_t i = 0; i < _wsStack->count(); ++i) {
        RailTile        *t      = _wsStack->tile(i);
        const bool       active = t->key == _activeKey && _signedIn;
        const Workspace *w      = nullptr;
        for (const Workspace &x : _workspaces)
            if (x.key == t->key)
                w = &x;
        // The chosen picture, else the server's.
        std::string name, icon;
        if (active || !w) {
            name = _ctx.store().workspaceName;
            icon = workspaceIconPath();
        } else {
            name = w->name;
            icon = workspaceIcon(pa, w->id, w->icon);
        }
        t->setBitmap(icon.empty() ? nullptr : _avatars.get(icon, 80));
        t->setName(name);
        t->setTooltip(name);
        t->setActive(active);
        if (!active && !findRunning(t->key))
            t->setDot(0); // not running: nothing is known (updateAttention sets the rest)
    }
    // kGap under the last bubble; with none the "+"
    // takes the first bubble's slot right under the top pad.
    _addBtn->style().margins(0, _wsStack->count() ? 16 : 0, 0, 0);
    _wsStack->update();
    updateAttention();
    // The title: the open workspace's name, "msga" without one.
    if (_titleLabel) {
        const std::string &name = _ctx.store().workspaceName;
        _titleLabel->setText(_signedIn && !name.empty() ? name : std::string(tr("msga")));
    }
    if (_workspaceAvatar) {
        const std::string icon = workspaceIconPath();
        _workspaceAvatar->setBitmap(icon.empty() ? nullptr : _avatars.get(icon, 64));
        const std::string &name = _ctx.store().workspaceName;
        _workspaceAvatar->setInitial(name.empty() ? std::string("MSGA") : name);
    }
}

// ── Running workspaces ──────────────────────────────────────────────────────

Shell::Running *Shell::findRunning(const std::string &key) {
    for (const auto &r : _running)
        if (r->key == key)
            return r.get();
    return nullptr;
}

std::vector<std::string> Shell::quickReactions() {
    std::vector<std::string> names = _settings.oneClickReactions([this](std::string_view n) {
        return _ctx.store().emojiFor(n).resolved();
    });
    if (_settings.quickReactions == 1)
        Settings::keepPlaces(_quickShown, names);
    _quickShown = names;
    return names;
}

bool Shell::showWorkspaceOf(const model::Store *st) {
    if (!st)
        return false;
    if (st == &_ctx.store() && _signedIn)
        return true;
    for (const auto &r : _running)
        if (r->store == st) {
            if (onSwitchWorkspace)
                onSwitchWorkspace(r->key);
            break;
        }
    return st == &_ctx.store() && _signedIn;
}

void Shell::attachWorkspace(const std::string &key, model::Store &store, model::Backend &backend) {
    // A first attach or a re-attach (session loss) keeps routes restored from
    // disk or shown for this workspace: only a real removal withdraws them.
    detachWorkspace(key, true);
    auto r      = std::make_unique<Running>();
    r->key      = key;
    r->store    = &store;
    r->backend  = &backend;
    // On the Store itself, not the screens' slot: it stays with this
    // workspace whichever one is open.
    store.setVisibleConversation(model::kNoConv);
    r->observer = store.observe(model::Store::kAnyConv, [this, key](const model::Change &ch) {
        onWorkspaceChange(key, ch);
    });
    _running.push_back(std::move(r));
    attentionSoon();
    trimHistoryBudget();
    if (!backend.capabilities().send) // expired: no live transition will follow
        applyPendingSlackLink();
    applyPendingNotifications();
}

void Shell::detachWorkspace(const std::string &key, bool keepNotifications) {
    // Routes may belong to a workspace not currently running (loaded from
    // disk, or left read-only): a real removal must still withdraw them.
    if (!keepNotifications) {
        std::vector<uint64_t> gone;
        for (const auto &[id, n] : _notified)
            if (n.key == key)
                gone.push_back(id);
        if (!gone.empty()) {
            plat::App &pa = _ctx.app.platform();
            for (const uint64_t id : gone) {
                dropPendingNotification(id);
                const auto n = _notified.find(id);
                if (n == _notified.end())
                    continue;
                if (!n->second.pending)
                    pa.withdrawNotification(id);
                _notified.erase(n);
            }
            saveNotifiedSoon();
        }
    } else {
        // App shutdown keeps shown notifications clickable after restart,
        // but a pending one was never posted and its picture callback must
        // not show it from a dead Shell.
        for (auto it = _notified.begin(); it != _notified.end();) {
            if (it->second.key == key && it->second.pending) {
                _pendingNotifications.erase(it->first);
                it = _notified.erase(it);
            } else
                ++it;
        }
        if (!_resolvingNotification)
            schedulePendingNotificationTimer();
    }
    const auto it = std::find_if(_running.begin(), _running.end(), [&](const auto &r) {
        return r->key == key;
    });
    if (it == _running.end())
        return;
    const std::string workspaceId = (*it)->store->workspaceId;
    (*it)->store->unobserve((*it)->observer);
    _running.erase(it);
    // Cached bookmarks and workflow titles belong to that workspace's Store
    // and must not leak into a later sign-in or another workspace.
    const std::string prefix = workspaceId + "/";
    std::erase_if(_bookmarks, [&](const auto &e) { return e.first.starts_with(prefix); });
    std::erase_if(_workflowInfo, [&](const auto &e) { return e.first.starts_with(prefix); });
    // A Store attached again for it is new: its collapsed sections load anew.
    if (_collapsedFor == key) {
        _collapsedFor.reset();
        _sidebar->forgetStore();
    }
    const std::string threadPrefix = str::concat({key, "\x1F"});
    std::erase_if(_threadReadFloors, [&](const auto &e) { return e.first.starts_with(threadPrefix); });
    std::erase_if(_alertedUnread, [&](const auto &e) { return e.first.starts_with(threadPrefix); });
    std::erase_if(_notifiedHuddles, [&](const std::string &k) { return k.starts_with(threadPrefix); });
    // Dialogs that reach every workspace let it go.
    if (_forward)
        _forward->close();
    if (_switcher)
        _switcher->close();
    if (RailTile *t = _wsStack->find(key); t && key != _activeKey)
        t->setDot(0);
    updateAttention();
}

model::Backend &Shell::backendFor(const model::Store &st) {
    for (const auto &r : _running)
        if (r->store == &st)
            return *r->backend;
    return _ctx.backend;
}

model::Store *Shell::storeFor(const std::string &key) const {
    for (const auto &r : _running)
        if (r->key == key)
            return r->store;
    return key == _activeKey ? &_ctx.store() : nullptr; // the open one: attached or not
}

bool Shell::storeAlive(const model::Store *st) const {
    if (st == &_ctx.store())
        return true;
    for (const auto &r : _running)
        if (r->store == st)
            return true;
    return false;
}

void Shell::setWorkspaceLive(const std::string &key, bool live) {
    if (Running *r = findRunning(key))
        r->live = live;
    if (live) {
        applyPendingSlackLink();
        applyPendingNotifications();
    }
}

void Shell::applyPendingSlackLink() {
    if (_pendingSlackLink.empty())
        return;
    const std::string url = std::exchange(_pendingSlackLink, {});
    if (!openSlackLink(url) && _ctx.openUrl)
        _ctx.openUrl(url);
}

std::vector<Shell::LiveWorkspace> Shell::liveWorkspaces() const {
    std::vector<LiveWorkspace> out;
    for (const Workspace &w : _workspaces)
        for (const auto &r : _running)
            if (r->key == w.key) {
                const bool  open = r->store == &_ctx.store() && _signedIn;
                std::string name =
                    open && !r->store->workspaceName.empty() ? r->store->workspaceName : w.name;
                out.push_back(
                    {w.key,
                     name.empty() ? w.id : name,
                     workspaceIcon(_ctx.app.platform(), w.id, w.icon),
                     r->store,
                     r->backend}
                );
            }
    return out;
}

void Shell::onWorkspaceChange(const std::string &key, const model::Change &ch) {
    using K    = model::ChangeKind;
    Running *r = findRunning(key);
    if (!r)
        return;
    if (ch.kind == K::Meta || ch.kind == K::ThreadRead)
        withdrawRead(*r->store, key, ch);
    if (ch.kind == K::Meta || ch.kind == K::Roster) {
        r->dirty = true;
        if (r->store != &_ctx.store())
            attentionSoon(); // the open one's view observer counts at once
        if (ch.kind == K::Meta && r->live)
            huddleChanged(*r->store, key, ch.conv);
        if (ch.kind == K::Meta && ch.conv != kNoConv)
            maybeTrimHistoryBudget();
        else if (ch.kind == K::Roster) {
            maybeTrimHistoryBudget(); // a roster may restore cached message pages
            applyPendingNotifications();
        }
        return;
    }
    if (ch.kind != K::Typing && ch.kind != K::Users)
        maybeTrimHistoryBudget(); // pages, edits, removals and live arrivals all affect retention
    if (ch.isArrival() && r->live && ch.conv != kNoConv)
        messagesArrived(*r->store, key, ch);
}

void Shell::maybeTrimHistoryBudget() {
    if (_trimmingHistory || _historyBudgetTimer || ++_historyBudgetPulse < 16)
        return;
    _historyBudgetPulse = 0;
    // Store observers run inside Store::emit(). Defer eviction until the
    // current dispatch and all list observers have finished processing it.
    _historyBudgetTimer = _ctx.app.addTimer(50, false, [this] {
        _historyBudgetTimer = 0;
        trimHistoryBudget();
    });
}

void Shell::trimHistoryBudget() {
    if (_trimmingHistory)
        return;
    if (_historyBudgetTimer) {
        _ctx.app.cancelTimer(_historyBudgetTimer);
        _historyBudgetTimer = 0;
    }
    _historyBudgetPulse = 0;
    _trimmingHistory = true;

    std::vector<model::Store *> stores;
    auto add = [&](model::Store *store) {
        if (store && std::find(stores.begin(), stores.end(), store) == stores.end())
            stores.push_back(store);
    };
    for (const auto &r : _running)
        add(r->store);
    add(&_ctx.store());

    size_t total = 0;
    for (const model::Store *store : stores)
        total += store->historyBytes();

    // Hysteresis avoids repeated small evictions around the selected limit.
    const MessageHistoryBudget budget = _settings.messageHistoryBudget();
    const bool overBudget = total > budget.limitBytes;
    // First preserve the warm tail in each cold conversation. If the
    // global budget still exceeds its target, a second LRU pass may release it.
    for (const bool includeWarm : {false, true}) {
        while (overBudget && total > budget.targetBytes) {
            model::Store *oldest = nullptr;
            uint64_t      age    = std::numeric_limits<uint64_t>::max();
            for (model::Store *store : stores) {
                const uint64_t candidate = store->oldestReclaimableHistory(includeWarm);
                if (candidate < age) {
                    age = candidate;
                    oldest = store;
                }
            }
            if (!oldest)
                break; // unread, pending and visible history is deliberately protected
            const size_t freed = oldest->trimOldestHistory(includeWarm);
            if (!freed)
                break;
            total = freed >= total ? 0 : total - freed;
        }
    }
    _trimmingHistory = false;
}

Shell::HistoryStats Shell::historyStats() const {
    HistoryStats stats;
    std::vector<const model::Store *> stores;
    auto add = [&](const model::Store *store) {
        if (store && std::find(stores.begin(), stores.end(), store) == stores.end())
            stores.push_back(store);
    };
    for (const auto &r : _running)
        add(r->store);
    add(&_ctx.store());

    stats.workspaces = stores.size();
    for (const model::Store *store : stores) {
        stats.bytes += store->historyBytes();
        stats.conversations += store->conversationCount();
        for (model::ConvRef c = 0; c < store->conversationCount(); ++c) {
            const model::Conversation &conv = store->conversation(c);
            stats.messages += conv.messages.size();
            for (const model::Thread &thread : conv.threads)
                stats.replies += thread.replies.size();
        }
    }
    return stats;
}

// A workspace's unread counts changed: recount once the burst (a poll's
// worth of conversations) is over.
void Shell::attentionSoon() {
    if (_attentionTimer)
        return;
    _attentionTimer = _ctx.app.addTimer(50, false, [this] {
        _attentionTimer = 0;
        updateAttention();
    });
}

void Shell::showWorkspacePicker(PointF at) {
    if (!_menus)
        return;
    std::vector<MenuItem> items;
    int next = 1;
    for (const Workspace &w : _workspaces) {
        MenuItem item;
        item.id = next++;
        item.label = w.name.empty() ? w.id : w.name;
        item.checked = w.key == _activeKey && _signedIn;
        items.push_back(std::move(item));
    }
    const int addId = next++, optionsId = next;
    if (!items.empty())
        addMenuSeparator(items);
    MenuItem add;
    add.id = addId;
    add.label = tr("Add workspace");
    add.icon = uint16_t(Icon::Plus);
    items.push_back(std::move(add));
    if (_signedIn && !_activeKey.empty()) {
        MenuItem options;
        options.id = optionsId;
        options.label = tr("Workspace options");
        items.push_back(std::move(options));
    }
    Menu::popupAt(_win, at, std::move(items), [this, addId, optionsId, at](int id) {
        if (id == addId)
            addWorkspace(at);
        else if (id == optionsId)
            showWorkspaceMenu(_activeKey, at);
        else if (id > 0 && size_t(id) <= _workspaces.size() &&
                 _workspaces[size_t(id - 1)].key != _activeKey && onSwitchWorkspace)
            onSwitchWorkspace(_workspaces[size_t(id - 1)].key);
    });
}

void Shell::showWorkspaceMenu(const std::string &key, PointF at) {
    Menus::Workspace w;
    w.key    = key;
    w.active = key == _activeKey && _signedIn;
    if (const Running *r = findRunning(key))
        w.store = r->store; // a live workspace: whether you administer it
    for (const Workspace &x : _workspaces)
        if (x.key == key) {
            w.name  = x.name;
            w.muted = x.muted;
        }
    _menus->showWorkspace(w, at);
}

void Shell::switchToWorkspaceIndex(size_t i) {
    // Not under a dialog or Settings: they cover the rail, so a click could
    // not switch either.
    if (topDialog() || settingsOverWindow())
        return;
    // Rail order, so a drag-reordered rail switches as it reads top to bottom.
    const std::vector<std::string> keys = railOrder();
    if (i >= keys.size())
        return;
    const std::string &key = keys[i];
    if (key != _activeKey && onSwitchWorkspace)
        onSwitchWorkspace(key);
}

void Shell::showProfile(model::UserRef u, RectF anchor) {
    _profiles->hover(u, anchor, ProfileCards::Click);
}

void Shell::renameConversation(ConvRef c) {
    showRenameDialog(_ctx, _win, c);
}

void Shell::openJoining(ConvRef c) {
    if (!_signedIn)
        return;
    cancelMessageJump();
    // Already a member: just open it (even if the sidebar hides it).
    if (c >= _ctx.store().conversationCount() || _ctx.store().conversation(c).member ||
        _ctx.store().conversation(c).isDirect()) {
        open(c);
        return;
    }
    const uint64_t      request = _messageJump;
    const model::Store *store   = &_ctx.store();
    const std::string   key     = _activeKey;
    std::weak_ptr<int>  alive   = _alive;
    _ctx.backend().joinChannel(
        c, [this, alive, request, store, key](ConvRef joined, const std::string &err) {
            if (alive.expired() || request != _messageJump || store != &_ctx.store() ||
                key != _activeKey || !_signedIn)
                return;
            if (joined == kNoConv)
                showError(err);
            else
                open(joined);
        }
    );
}

void Shell::openBrowseDialog(int tab) {
    std::weak_ptr<int>  alive = _alive;
    const model::Store *store = &_ctx.store();
    const std::string   key   = _activeKey;
    const auto live = [this, alive, store, key] {
        return !alive.expired() && store == &_ctx.store() && key == _activeKey && _signedIn;
    };
    showFindChannel(
        _ctx,
        _win,
        _avatars,
        tab,
        [this, live](ConvRef c) {
            if (live())
                openJoining(c);
        },
        [this, live, alive, store, key](model::UserRef u) {
            if (!live())
                return;
            // The DM, created by conversations.open if never messaged.
            _ctx.backend().openDm(u, [this, alive, store, key](ConvRef c) {
                if (!alive.expired() && store == &_ctx.store() && key == _activeKey &&
                    _signedIn && c != kNoConv)
                    open(c);
            });
        },
        [this, live, alive, store, key] {
            if (!live())
                return;
            _ctx.app.platform().post([this, alive, store, key] {
                if (!alive.expired() && store == &_ctx.store() && key == _activeKey && _signedIn)
                    openCreateChannel();
            });
        },
        // Several people: conversations.open makes (or finds) the mpdm. A
        // backend without group DMs gets no "New group DM" button.
        _ctx.backend().capabilities().groupDms
            ? prim::Fn<void(const std::vector<model::UserRef> &)>(
                  [this, live, alive, store, key](const std::vector<model::UserRef> &people) {
                      if (!live())
                          return;
                      _ctx.backend().openDmGroup(
                          people, [this, alive, store, key](ConvRef c) {
                              if (!alive.expired() && store == &_ctx.store() &&
                                  key == _activeKey && _signedIn && c != kNoConv)
                                  open(c);
                          }
                      );
                  }
              )
            : nullptr
    );
}

void Shell::openCreateChannel() {
    std::weak_ptr<int>  alive = _alive;
    const model::Store *store = &_ctx.store();
    const std::string   key   = _activeKey;
    showCreateChannel(
        _win, _ctx.store().workspaceName,
        [this, alive, store, key](const std::string &name, bool priv) {
            if (alive.expired() || store != &_ctx.store() || key != _activeKey || !_signedIn)
                return;
            // Created, and the list shows it; nothing opens.
            _ctx.backend().createChannel(
                name, priv,
                [this, alive, store, key](ConvRef, const std::string &err) {
                    if (!alive.expired() && store == &_ctx.store() && key == _activeKey &&
                        _signedIn && !err.empty())
                        showError(err);
                }
            );
        }
    );
}

void Shell::rebuildMenuBar() {
    using K = plat::MenuItem::Kind;
    std::vector<plat::MenuItem> sizes;
    const char *const           names[] = {N_("Small"), N_("Medium (default)"), N_("Large")};
    for (int i = 0; i < 3; ++i)
        sizes.push_back(
            {K::Checkbox,
             uint32_t(kAppMenuFontSize + i),
             tr(names[i]),
             true,
             _settings.fontSize == i}
        );
    // Custom only while it is the one in use (Settings sets its percentage).
    if (_settings.fontSize == 3)
        sizes.push_back(
            {K::Checkbox,
             uint32_t(kAppMenuFontSize + 3),
             str::concat({tr("Custom"), " (", str::number(int64_t(_settings.fontPercent)), "%)"}),
             true,
             true}
        );
    plat::MenuItem fontSize{K::Submenu, 0, tr("Font size")};
    fontSize.children = std::move(sizes);
    plat::MenuItem view{K::Submenu, 0, tr("View")};
    view.children = {std::move(fontSize)};
    _ctx.app.platform().setMenuBarMenus({std::move(view)});
    // Help: the shortcuts, an update check where this build updates itself,
    // and the website.
    plat::MenuItem help{K::Submenu, 0, tr("Help")};
    help.children.push_back({K::Action, kAppMenuShortcuts, tr("Keyboard shortcuts")});
#ifdef MSGA_SELF_UPDATE
    if (_updater)
        help.children.push_back(
            {K::Action,
             kAppMenuCheckUpdates,
             str::concat({tr("Check for updates"), "\xE2\x80\xA6"})}
        );
#endif
    help.children.push_back({K::Separator});
    help.children.push_back({K::Action, kAppMenuWebsite, tr("msga website")});
    _ctx.app.platform().setHelpMenu(std::move(help));
#ifdef __APPLE__
    // The standard items in the same language as ours.
    plat::App::MenuTitles t;
    t.about      = i18n::arg(tr("About %1"), "msga");
    t.settings   = str::concat({tr("Settings"), "\xE2\x80\xA6"});
    t.hide       = i18n::arg(tr("Hide %1"), "msga");
    t.hideOthers = tr("Hide others");
    t.showAll    = tr("Show all");
    t.quit       = i18n::arg(tr("Quit %1"), "msga");
    t.window     = tr("Window");
    t.minimize   = tr("Minimize");
    t.zoom       = tr("Zoom");
    t.fullScreen = tr("Toggle full screen");
    _ctx.app.platform().setMenuTitles(t);
#endif
}

// The app menu's Add workspace: a submenu of the services to sign in to;
// without the list (no accounts controller), the rail's menu at the +.
void Shell::rebuildAppMenu() {
    using K = plat::MenuItem::Kind;
    std::vector<ui::MenuItem> choices;
    if (addChoices)
        choices = addChoices();
    if (choices.empty()) {
        _ctx.app.platform().setAppMenuItems(
            {{K::Action, kAppMenuAddWorkspace, std::string(tr("Add workspace")) + "\xE2\x80\xA6"}}
        );
        return;
    }
    plat::MenuItem add{K::Submenu, 0, tr("Add workspace")};
    for (const ui::MenuItem &c : choices)
        add.children.push_back(
            {K::Action, uint32_t(kAppMenuAddService + c.id), c.label, c.enabled}
        );
    _ctx.app.platform().setAppMenuItems({std::move(add)});
}

void Shell::showShortcutsDialog() {
    if (_shortcutsDlg)
        return; // already up
    auto d = std::make_unique<Dialog>(tr("Keyboard shortcuts"), 460.f);
    addShortcutRows(d->content());
    _shortcutsDlg           = _win.showPopup(std::move(d));
    _shortcutsDlg->onClosed = [this, p = _shortcutsDlg] {
        if (_shortcutsDlg == p)
            _shortcutsDlg = nullptr;
    };
}

// What an action misses, and the settings page to add it on.
void Shell::offerSettings(const char *title, const char *text, uint8_t page) {
    auto d = ui::Dialog::confirm(
        title, text, tr("Open settings"), ui::Button::Kind::Primary, ui::themed(ui::C::FormText)
    );
    d->onAccepted = [this, page] { openSettingsPage(page); };
    _win.showPopup(std::move(d));
}

void Shell::openSettingsPage(uint8_t page) {
    if (_settingsDlg) {
        _settingsDlg->showPage(settings::SettingsDialog::Page(page));
        if (_settingsWin)
            _settingsWin->native().activate();
    } else {
        openSettingsAt(page);
    }
}

#ifdef MSGA_SELF_UPDATE
void Shell::checkForUpdates() {
    openSettingsPage(uint8_t(settings::SettingsDialog::Page::About));
    if (_updater && !_updater->busy())
        _updater->checkNow(); // the page shows it from Started on
}
#endif

void Shell::setFontSize(int size) {
    if (size == _settings.fontSize)
        return;
    _settings.fontSize = size;
    saveSettingsAsync();
    applySettings(); // the text size, the menu's tick
    if (_settingsDlg)
        _settingsDlg->fontSizeChanged();
}

void Shell::applySettings() {
    // The text size: every window restyles; what bakes sizes in rebuilds.
    _ctx.app.setUserTextScale(_settings.fontScale());
    rebuildMenuBar();
    // The send key: the composers read the table on every key; the tooltips
    // and the shortcuts panel show it.
    if (_settings.ctrlEnterSends != shortcuts::ctrlEnterSends()) {
        shortcuts::setCtrlEnterSends(_settings.ctrlEnterSends);
        _composer->refreshTips();
        if (_thread)
            _thread->composer->refreshTips();
        static_cast<ShortcutsPanel *>(_welcome)->rebuild();
    }
    // The formatting the composers are typed in: what is typed and every
    // draft keep their meaning — rewritten into the new formatting first.
    if (_settings.markdownFormatting != markdownFormatting()) {
        const bool md = _settings.markdownFormatting;
        for (Composer *c : {_composer, threadComposer()})
            if (c)
                c->redialect(md);
        std::vector<model::Store *> stores{&_ctx.store()};
        for (const auto &r : _running)
            if (r->store != &_ctx.store())
                stores.push_back(r->store);
        for (model::Store *st : stores) {
            const std::vector<model::Store::Draft> drafts = st->drafts();
            for (const model::Store::Draft &d : drafts) {
                std::string html = redialectDraft(*st, d.html, md);
                if (html != d.html)
                    st->setDraft(d.conv, d.thread, std::move(html), d.files);
            }
        }
        setMarkdownFormatting(md);
    }
    base::setUse24h(_settings.use24h);
    // Dates follow a language change at once (UI text at the next start,
    // its table downloaded now).
    if (_settings.language != _builtLanguage) {
        base::setDateLanguage(_settings.language);
        languageChanged();
    }
    _ctx.linkPreviews   = _settings.linkPreviews;
    _ctx.threadsInline  = _settings.threadsInline;
    _ctx.smileyToEmoji  = _settings.smileyToEmoji;
    _ctx.smileyMap      = _settings.smileyMap;
    // Settings → General → Presence: global, applied to every running
    // workspace (Accounts hands it to every new one).
    const auto presence = model::Backend::PresenceMode(_settings.presence);
    eachBackend([presence](model::Backend &b) { b.setPresenceMode(presence); });
    // Settings → Appearance → Names: the same, per workspace Store.
    const auto names = model::Backend::NamesMode(_settings.names);
    eachBackend([names](model::Backend &b) { b.setNamesMode(names); });
    // Settings → Check spelling: loads (or frees) the dictionaries; the
    // composers re-check when it is ready.
    spell::Checker::instance().configure(
        _ctx.app.platform(), _settings.spellCheck, _settings.spellLanguages
    );
    // Settings → AI assistance into the LLM layer: the providers, the default
    // and the language AI features answer in (the app's until one is picked).
    if (_ctx.ai) {
        std::vector<llm::Provider> providers;
        for (const AiProvider &p : _settings.ai)
            providers.push_back(llm::fromSettings(p.id, p.name, p.url, p.key, p.model));
        _ctx.ai->setProviders(std::move(providers), _settings.aiDefault);
        _ctx.ai->setLanguage(_settings.effectiveAiLanguage());
    }
#ifdef MSGA_HAVE_MESSAGES
    // The cache limit bounds the decoded-image cache too, which never grows
    // past its own default.
    constexpr size_t kImageBudget = size_t(48) << 20;
    _ctx.images.setBudget(std::min(kImageBudget, size_t(_settings.cacheLimitMb) << 20));
    _ctx.images.setAnimate(_settings.animateMedia);
    _ctx.images.setPlayLarge(_settings.playLargeGifs);
    _ctx.images.setAnimateEmoji(_settings.animateEmoji);
    static_cast<screens::MessageList *>(_messages)->setThreadsInline(_settings.threadsInline);
#endif
    // …and the downloaded pictures on disk (the cache cap).
    if (_ctx.remote)
        _ctx.remote->setLimitMb(_settings.cacheLimitMb);
    // Settings → Storage → Downloads folder: where save dialogs start.
    screens::setDownloadsFolder(_settings.downloadsDir);
    // Changing the profile applies a lower budget immediately; unrelated
    // settings changes do not trigger another full history walk.
    if (_appliedHistoryProfile != _settings.historyProfile) {
        const bool previouslyApplied = _appliedHistoryProfile >= 0;
        _appliedHistoryProfile = _settings.historyProfile;
        if (previouslyApplied)
            trimHistoryBudget();
    }
    // Rows bake the time format and link previews in: rebuild what is shown.
    if (_builtPreviews != _settings.linkPreviews || _built24h != _settings.use24h ||
        _builtAnimate != _settings.animateMedia || _builtEmoji != _settings.animateEmoji ||
        _builtLarge != _settings.playLargeGifs || _builtLanguage != _settings.language) {
        _builtPreviews = _settings.linkPreviews;
        _built24h      = _settings.use24h;
        _builtLanguage = _settings.language;
        _builtAnimate  = _settings.animateMedia;
        _builtEmoji    = _settings.animateEmoji;
        _builtLarge    = _settings.playLargeGifs; // a large GIF starts or stops
        rebuildMessageViews();
    }
    // Settings → Appearance (relevant days, Agents & apps, External
    // connections, DMs and external conversations first, unreads only and
    // its scopes) and Notifications (the default level, "Highlight
    // mentions-only channels").
    Sidebar::Filters f;
    f.relevantDays                       = _settings.relevantDays;
    f.showAgentsApps                     = _settings.showAgentsApps;
    f.externalSection                    = _settings.externalSection;
    f.unreadsOnly                        = _settings.unreadsOnly;
    f.unreadsOnlyAppliesToCustomSections = _settings.unreadsOnlyAppliesToCustomSections;
    f.unreadsOnlyAppliesToStarred        = _settings.unreadsOnlyAppliesToStarred;
    f.directAndExternalFirst             = _settings.directAndExternalFirst;
    f.highlightMentionsOnly              = _settings.boldMentionsOnly;
    f.defaultLevel                       = defaultLevel();
    _sidebar->setFilters(f);
    for (const auto &r : _running)
        r->dirty = true; // the default level and unread highlighting decide what counts
    // Settings → General → Use tray: the icon comes and goes at once. Without
    // it the window's close quits and minimizing leaves it on the taskbar.
    if (_settings.useTray && !_tray) {
        _tray = _ctx.app.platform().createTray();
        if (_tray) {
            _tray->setTooltip("MSGA");
            rebuildTrayMenu();
        }
    } else if (!_settings.useTray && _tray) {
        if (_hidden)
            restore(); // never left hidden with no icon to bring it back
        _tray.reset();
    }
    _lastTray = -1; // the tray picture may have changed
    // Badges are independent of desktop alerts: the Dock badge needs its own
    // permission prompt even when notifications are turned off.
    _ctx.app.platform().setBadgePermissionPromptEnabled(true);
    updateAttention();
}

void Shell::showQuickSwitcher(bool currentConversation) {
    // Not over another dialog (nor over itself): the switcher navigates the
    // window behind the backdrop.
    if (topDialog())
        return;
    // One tab per running workspace, in the rail's order, each listing its
    // member conversations by name (the visit stamps are app-wide).
    std::vector<QuickSwitchTab> tabs;
    for (const LiveWorkspace &w : liveWorkspaces()) {
        tabs.push_back({w.key, w.name, w.icon, w.store, {}});
        tabs.back().backend = w.backend;
        if (w.store != &_ctx.store()) // the open one's comes in below
            tabs.back().order = quickSwitchOrder(*w.store, _sidebar->visited());
    }
    auto p = std::make_unique<QuickSwitcher>(
        _ctx, _avatars, quickSwitchOrder(_ctx.store(), _sidebar->visited()), std::move(tabs),
        currentConversation && _signedIn && _current < _ctx.store().conversationCount()
            ? _current : model::kNoConv
    );
    auto *raw       = p.get();
    raw->onChooseIn = [this](const std::string &key, ConvRef conv) {
        // The same path as a notification's click: the workspace, then the chat.
        if (onSwitchWorkspace)
            onSwitchWorkspace(key);
        const Running *r = findRunning(key);
        if (r && r->store == &_ctx.store() && _signedIn)
            open(conv);
    };
    raw->onChooseMessageIn = [this](const std::string &key, ConvRef conv, Ts ts, Ts thread) {
        if (onSwitchWorkspace) onSwitchWorkspace(key);
        if (const Running *r = findRunning(key); r && r->store == &_ctx.store() && _signedIn)
            jumpToMessage(conv, ts, thread);
    };
    raw->onChoosePersonIn = [this](const std::string &key, model::UserRef user) {
        if (onSwitchWorkspace) onSwitchWorkspace(key);
        if (const Running *r = findRunning(key);
            r && r->store == &_ctx.store() && _signedIn && _ctx.messageUser)
            _ctx.messageUser(user);
    };
    const SizeF ws = _win.size();
    p->setAnchor({(ws.w - 620) / 2, 90, 620, 0}, Popup::Place::Below);
    p->onClosed = [this, raw] {
        if (_switcher == raw)
            _switcher = nullptr;
    };
    _switcher = raw;
    _win.showPopup(std::move(p));
    raw->field().focus();
}

plat::HitArea Shell::hitTest(plat::Point p) const {
    using H           = plat::HitArea;
    plat::Window &nat = _win.native();
    const SizeF   sz  = _win.size();
#ifdef __APPLE__
    // AppKit resizes from its own edge zone (on and just outside the frame,
    // wider at the corners) and takes those presses before the view sees
    // them; a band of ours would only be a dead strip next to it, where a
    // press starts nothing (AppKit has no public "begin interactive resize").
    const bool resizable = false;
#else
    const bool resizable = true;
#endif
    const float frameInset = _windowFrame &&
        static_cast<const WindowFrame *>(_windowFrame)->rounded() ? WindowFrame::kInset : 0;
    if (resizable && !nat.isMaximized() && !nat.isFullscreen()) {
        const float edge = std::max(kResizeEdge, frameInset);
        const bool l = p.x < edge, r = p.x >= sz.w - edge;
        const bool t = p.y < edge, b = p.y >= sz.h - edge;
        if (t && l)
            return H::ResizeTopLeft;
        if (t && r)
            return H::ResizeTopRight;
        if (b && l)
            return H::ResizeBottomLeft;
        if (b && r)
            return H::ResizeBottomRight;
        if (l)
            return H::ResizeLeft;
        if (r)
            return H::ResizeRight;
        if (b)
            return H::ResizeBottom;
        if (t && !(_closeBtn && _closeBtn->windowRect().contains({float(p.x), float(p.y)})))
            return H::ResizeTop;
    }
    if (p.y >= titleBarHeight() + frameInset)
        return H::Client;
    const PointF pt{float(p.x), float(p.y)};
#ifdef __APPLE__
    // The unified header: its controls (and whatever a popup puts over it)
    // take their presses; the title, the empty space and a dialog's backdrop
    // drag the window. The traffic lights never get
    // here: AppKit keeps their presses (PlatNSWindow).
    View *v = _win.viewAt(pt);
    if (!v || _win.topPopup([v](const Popup &d) {
            return static_cast<const View *>(&d) == v && d.place() == Popup::Place::Fill;
        }))
        return H::Caption;
    for (View *a = v; a; a = a->parent()) {
        if (a == _titleBar)
            return H::Caption;
        if (a->focusable() || a->role() == Role::Button)
            return H::Client;
    }
    return H::Client; // in a popup over the band (a menu, a card)
#endif
    if (_pinBtn && _pinBtn->windowRect().contains(pt))
        return H::Client;
    if (_closeBtn && _closeBtn->windowRect().contains(pt))
        return H::CloseButton;
    // Title-bar controls are client input, not window-drag targets.
    for (View *v = _win.viewAt(pt); v && v != _titleBar; v = v->parent())
        if (v->focusable() || v->role() == Role::Button)
            return H::Client;
    return H::Caption;
}

// The sidebar's stamps into the settings, without those older than twice the
// relevance window (pruned, so the store never grows).
void Shell::storeVisited() {
    const int64_t horizon =
        _ctx.backend().nowSecs() - int64_t(std::max(1, _settings.relevantDays)) * 86400 * 2;
    _settings.visitedAt.clear();
    for (const auto &[id, at] : _sidebar->visited())
        if (at >= horizon)
            _settings.visitedAt.emplace_back(id, at);
    prim::sort(_settings.visitedAt.begin(), _settings.visitedAt.end()); // a stable file
}

void Shell::loadSorts() {
    Sidebar::Sorts sorts;
    for (const Settings::SectionSortPref &p : _settings.sidebarSorts)
        if (p.workspace == _activeKey)
            sorts[p.section] = SectionSort::decode(p.sort);
#ifdef MSGA_MULTIBACKEND
    // The DMs' section of a workspace that shares them (the teams of one
    // Mattermost server) sorts as one: its choice is kept under the scope.
    // The workspace's own (from before it shared) stands in until then.
    if (const std::string &scope = _ctx.store().directScope; !scope.empty()) {
        const std::string direct = Sidebar::sectionKey(Sidebar::Direct, {});
        for (const Settings::SectionSortPref &p : _settings.sidebarSorts)
            if (p.workspace == scope && p.section == direct)
                sorts[direct] = SectionSort::decode(p.sort);
    }
#endif
    _sidebar->setSorts(std::move(sorts));
    Sidebar::CollapsedUnreads collapsed;
    for (const Settings::CollapsedUnreadPref &p : _settings.sidebarCollapsedUnreads)
        if (p.workspace == _activeKey)
            collapsed.insert(p.section);
    _sidebar->setCollapsedUnreads(std::move(collapsed));
    std::vector<std::string> order;
    for (const Settings::SectionOrderPref &p : _settings.sidebarSectionOrders)
        if (p.workspace == _activeKey) {
            order = p.sections;
            break;
        }
    _sidebar->setSectionOrder(std::move(order));
}

void Shell::storeSorts() {
    const auto save = [this](const std::string &key, auto keep) {
        std::erase_if(_settings.sidebarSorts, [&key](const Settings::SectionSortPref &p) {
            return p.workspace == key;
        });
        for (const auto &[section, sort] : _sidebar->sorts())
            if (keep(section))
                _settings.sidebarSorts.push_back({key, section, sort.encode()});
    };
#ifdef MSGA_MULTIBACKEND
    if (const std::string &scope = _ctx.store().directScope; !scope.empty()) {
        const std::string direct = Sidebar::sectionKey(Sidebar::Direct, {});
        save(_activeKey, [&](const std::string &s) { return s != direct; });
        save(scope, [&](const std::string &s) { return s == direct; });
    } else
#endif
        save(_activeKey, [](const std::string &) { return true; });
    std::sort( // a stable file
        _settings.sidebarSorts.begin(),
        _settings.sidebarSorts.end(),
        [](const Settings::SectionSortPref &a, const Settings::SectionSortPref &b) {
            return std::tie(a.workspace, a.section) < std::tie(b.workspace, b.section);
        }
    );
}

// workspaceChanged also runs for the open one (connected, its icon): the
// sidebar's state is already what the settings have for it then, and the
// sections opened up for its chats stay open.
void Shell::loadCollapsed() {
    if (_collapsedFor == _activeKey)
        return;
    Sidebar::Collapsed collapsed;
    for (const Settings::SectionCollapsedPref &p : _settings.sidebarCollapsed)
        if (p.workspace == _activeKey && !p.section.empty())
            collapsed[p.section] = true;
    _collapsedFor = _activeKey;
    _sidebar->setCollapsed(std::move(collapsed));
}

void Shell::storeCollapsed() {
    if (!_collapsedFor)
        return;
    const std::string &key = *_collapsedFor;
    std::erase_if(_settings.sidebarCollapsed, [&key](const Settings::SectionCollapsedPref &p) {
        return p.workspace == key;
    });
    for (const auto &[section, on] : _sidebar->collapsed())
        if (on && !section.empty())
            _settings.sidebarCollapsed.push_back({key, section});
    std::sort(
        _settings.sidebarCollapsed.begin(),
        _settings.sidebarCollapsed.end(),
        [](const Settings::SectionCollapsedPref &a, const Settings::SectionCollapsedPref &b) {
            return std::tie(a.workspace, a.section) < std::tie(b.workspace, b.section);
        }
    );
}

void Shell::saveState(bool now) {
    _composer->stashNow();
    storeVisited();
    if (_thread)
        _thread->composer->stashNow();
    plat::Window &nat   = _win.native();
    _settings.maximized = nat.isMaximized();
    if (!_settings.maximized && !nat.isFullscreen()) {
        const plat::Size s = nat.size();
        _settings.width    = s.w;
        _settings.height   = s.h;
        if (const auto pos = nat.position()) {
            _settings.hasPosition = true;
            _settings.x           = int(pos->x);
            _settings.y           = int(pos->y);
        }
    }
    if (now) {
        saveSettingsNow();
        saveNotifiedNow();
    } else {
        saveSettingsAsync();
        saveNotifiedSoon();
    }
}

} // namespace shell
