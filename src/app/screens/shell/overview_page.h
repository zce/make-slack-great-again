// The frame the sidebar's overview pages share (Threads, Saved messages,
// Scheduled messages): the shared title is in the Shell titlebar, while the
// content contains a scroll view with the status line ("Loading…",
// "… will appear here") and the list of cards. The page follows the open
// workspace's Store while it exists (onChange); a burst of changes rebuilds
// it once (rebuildSoon).
//
// The cards' parts are shared too: the conversation line over a card
// (cardHeader), the white bordered body (cardBody) and the chat-style
// message row inside it (fillMessageRow).
#pragma once

#include "screens/common/context.h"
#include "screens/shell/avatars.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <memory>
#include <string>

#include <functional>

namespace shell {

// Text that reads as a link: the channel name on a card (bold, underlined
// while hovered), "Show N more replies" (link colour, underlined), the
// Saved messages page's "Remove".
class TextLink final : public ui::Clickable {
public:
    TextLink(std::string text, ui::Font f, ui::C c, bool underline);
    void        setText(std::string text);
    bool        onEvent(ui::Event &e) override;
    std::string accessibleName() const override { return _text; }

private:
    void        refreshLook();
    std::string _text;
    ui::Label  *_label = nullptr;
    ui::Font    _font;
    ui::C       _color;
    bool        _underline;
};

class OverviewPage : public ui::View {
public:
    OverviewPage(screens::Context &ctx, Avatars &avatars, std::string title);
    ~OverviewPage() override;

    // (Re)fills the page. Every time it is brought to front.
    virtual void open()  = 0;
    // Drops the cards (workspace switch).
    virtual void clear() = 0;

    const std::string &statusText() const { return _statusText; }
    bool refreshing() const { return _refreshing; }
    bool canRetry() const { return bool(_retryAction); }
    void retry() { if (_retryAction) _retryAction(); }
    std::function<void()> onRefreshStateChanged;
    ui::ScrollView    &scroll() const { return *_scroll; }

    void paint(gfx::Painter &p) override; // one grey surface; the cards are white

protected:
    // A Store change while the page exists.
    virtual void onChange(const model::Change &ch) = 0;
    // rebuild() on the next loop turn, if the page is still on screen then:
    // a server sync changes many items in one go.
    void         rebuildSoon();
    bool         rebuildQueued() const { return _rebuildQueued; }
    virtual void rebuild() {}
    void         setStatus(std::string text);
    void         setRetry(std::function<void()> action);
    void         setRefreshing(bool loading);
    // The message list's menu for a message of the page (without Edit, which
    // needs its composer); one the Store lacks is loaded first.
    void         messageMenu(model::ConvRef, model::Ts ts, model::Ts thread, ui::PointF windowPos);
    // Drops a pending messageMenu lookup. An already open menu keeps its
    // fixed snapshot valid across rebuilds.
    void         invalidateMenuRequest();
    // Page hidden or an item removed: close the open menu (if any) and drop
    // its snapshot as well as any pending lookup.
    void         closeMenu();
    void         visibilityChanged(bool on) override;

    screens::Context    &_ctx;
    Avatars             &_avatars;
    ui::ScrollView      *_scroll = nullptr;
    ui::Label           *_status = nullptr;
    ui::Button          *_retry = nullptr;
    ui::View            *_list   = nullptr; // the cards
    ui::View            *_menu   = nullptr; // messageMenu's MessageList, never shown
    std::shared_ptr<int> _alive  = std::make_shared<int>(0);

private:
    std::string              _statusText;
    std::function<void()>    _retryAction;
    bool                     _refreshing = false;
    bool                     _rebuildQueued = false;
    uint32_t                 _menuAsk       = 0; // the last messageMenu: an older load opens none
    model::Store::ObserverId _observer      = 0;
    ui::Menu                *_menuPopup     = nullptr;
};

// The conversation line over a card: its glyph and name, a click on the
// name calls onOpen. Added to `parent`; returns the line (for what follows
// the name).
ui::View *
cardHeader(ui::View *parent, const model::Store &st, model::ConvRef conv, prim::Fn<void()> onOpen);
// The card's white, bordered body, added to `card`.
ui::View *cardBody(ui::View *card);
// `row` (a plain view, or a clickable one the caller wires) as a chat row:
// the avatar (`picture`, else the initial of `who`), then a column with the
// name, and `time` beside it when not empty. Returns the column, for the body.
ui::View *fillMessageRow(
    ui::View          *row,
    Avatars           &avatars,
    const std::string &who,
    const std::string &picture,
    const std::string &time
);

} // namespace shell
