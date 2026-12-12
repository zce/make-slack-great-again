#include "screens/shell/threads_page.h"

#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "gfx/icons_generated.h"
#include "app/screens/common/message_rules.h"
#include "app/screens/common/message_text.h"
#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/rich.h"
#include "app/screens/messages/emoji_picker.h"
#endif

#include <algorithm>
#include "prim/fn.h"

using namespace ui;
using i18n::arg;
using i18n::tr;
using model::ConvRef;
using model::Ts;
using FollowedThread = model::Backend::FollowedThread;

namespace shell {

namespace {

// One message inside a card: avatar, name and time
// over the rich body, a one-line summary of attached files. A click outside
// a link opens the real thread.
// The same compact message actions as the conversation toolbar. Actions
// overlay the row on hover, without taking space away from its text.
class MessageRow final : public Clickable {
public:
    enum Action { React = 1, Forward, Save, More };

    MessageRow(screens::Context &ctx, Avatars &avatars, ConvRef conv, const model::Message &m)
        : _ctx(ctx), _conv(conv), _ts(m.ts) {
        setLook({C::None, C::None, C::None, C::None, 0});
        setCursor(plat::Cursor::Hand);
        style().stack();
        auto *content = add<View>();
        const model::Store &st = ctx.store();
        View *col = fillMessageRow(
            content, avatars,
            std::string(screens::authorName(st, m)),
            screens::authorAvatar(st, m),
            base::dateTimeLabel(model::tsSecs(m.ts), ctx.backend().nowSecs())
        );
        auto *body = col->add<View>();
        body->style().spacing(2);
#ifdef MSGA_HAVE_MESSAGES
        screens::RichOptions o;
        o.edited = m.edited;
        screens::buildBody(ctx, body, m.text, o, this);
#else
        body->add<Label>(m.text, Font::Body);
#endif
        const auto &files = m.files();
        if (!files.empty()) {
            auto *line = col->add<View>();
            line->style().row().spacing(4).items(Align::Center);
            line->add<IconView>(gfx::Icon::Paperclip, 12, C::TextMuted);
            line->add<Label>(
                files.size() == 1 ? files.front().name
                                  : arg(tr("%1 files"), str::number(int64_t(files.size()))),
                Font::Body, C::TextMuted
            );
        }
        _bar = add<View>();
        _bar->style().row().padding(4, 2).spacing(2).items(Align::Center);
        _bar->setBackground(C::Surface, 6);
        _bar->setBorder(C::Border);
        auto addAction = [this](gfx::Icon icon, const char *label, int id) {
            auto *b = _bar->add<IconButton>(icon, tr(label));
            b->style().size(28, 28).noShrink();
            b->setIconSize(15);
            b->setFocusable(false);
            b->onClick = [this, id, b] {
                if (onAction) {
                    const RectF r = b->windowRect();
                    onAction(_ts, id, {r.x, r.y + r.h});
                    if (id == Save)
                        refreshSave();
                }
            };
            return b;
        };
        addAction(gfx::Icon::Smile, "Add reaction", React);
        auto *forward = addAction(gfx::Icon::Forward, "Forward message", Forward);
        forward->setVisible(bool(ctx.forwardMessage));
        _save = addAction(gfx::Icon::Bookmark, "Save for later", Save);
        _save->setVisible(ctx.backend().capabilities().messageReminders);
        refreshSave();
        addAction(gfx::Icon::MoreHorizontal, "More actions", More);
        _bar->setVisible(false);
    }

    std::function<void(Ts, int, PointF)> onAction;

    void layout() override {
        View::layout();
        if (_bar->visible()) {
            const SizeF size = _bar->measure(width(), height());
            _bar->setFrame({
                std::max(0.f, width() - size.w - 4), 0, size.w, size.h
            });
        }
    }
    bool onEvent(Event &e) override {
        if (e.type == EventType::ContextMenu) {
            if (onAction) {
                onAction(_ts, More, e.windowPos);
                return true;
            }
        } else if (e.type == EventType::PointerEnter || e.type == EventType::PointerLeave) {
            if (e.type == EventType::PointerEnter)
                refreshSave();
            _bar->setVisible(e.type == EventType::PointerEnter);
        }
        return Clickable::onEvent(e);
    }

private:
    void refreshSave() {
        if (!_save)
            return;
        const bool saved = bool(_ctx.store().findSaved(_conv, _ts));
        _save->setIcon(saved ? gfx::Icon::BookmarkFilled : gfx::Icon::Bookmark);
        _save->setTooltip(saved ? tr("Remove from saved") : tr("Save for later"));
    }

    screens::Context &_ctx;
    ConvRef           _conv = model::kNoConv;
    Ts                _ts = 0;
    View             *_bar = nullptr;
    IconButton       *_save = nullptr;
};

} // namespace

std::string threadParticipants(const model::Store &store, const model::Message &root) {
    std::vector<model::UserRef> ids{root.user};
    for (model::UserRef u : root.replyUsers)
        if (std::find(ids.begin(), ids.end(), u) == ids.end())
            ids.push_back(u);
    bool                     includesMe = false;
    std::vector<std::string> names;
    for (model::UserRef u : ids) {
        if (store.me != model::kNoUser && u == store.me) {
            includesMe = true;
            continue;
        }
        if (u == model::kNoUser)
            continue;
        if (const std::string_view name = store.user(u).label(); !name.empty())
            names.emplace_back(name);
    }
    // A bot's root has no author: its name.
    if (names.empty() && !includesMe && root.extra && !root.extra->botName.empty())
        names.push_back(root.extra->botName);
    const auto join = [&](size_t n) {
        std::string s;
        for (size_t i = 0; i < n; ++i)
            s += (i ? ", " : "") + names[i];
        return s;
    };
    constexpr size_t kMaxNames = 3;
    if (names.size() > kMaxNames)
        return arg(
            tr("%1 and %2 others"), join(kMaxNames), str::number(int64_t(names.size() - kMaxNames))
        );
    if (includesMe)
        return names.empty() ? std::string(tr("you")) : arg(tr("%1 and you"), join(names.size()));
    return join(names.size());
}

// ── Card ────────────────────────────────────────────────────────────────────

ThreadsPage::Card::Card(ThreadsPage &page, FollowedThread item)
    : _page(page), _item(std::move(item)) {
    screens::Context &ctx = page._ctx;
    // Like the official client: the channel header (name over the
    // participants) sits on the page's grey, outside the white card; only
    // the messages and the reply box live in the bordered body.
    style().spacing(12);
    auto *head = add<View>();
    head->style().spacing(2);
    View *nameRow = cardHeader(head, ctx.store(), _item.conv, [this] {
        if (_page.onOpenChannel)
            _page.onOpenChannel(_item.conv);
    });
    auto *pill    = nameRow->add<Label>(tr("New"), Font::PlateName, C::AccentText);
    pill->setBackground(C::Badge, 8);
    pill->style().padding(8, 1).noShrink();
    pill->setVisible(unread());
    _newPill = pill;
    head->add<Label>(participants(), Font::Small, C::TextMuted)->setMaxLines(1);

    _body = cardBody(this);
    auto *rootRow = _body->add<MessageRow>(ctx, page._avatars, _item.conv, _item.root);
    rootRow->onClick = [this] { openThread(_item.root.ts); };
    rootRow->onAction = [this](Ts ts, int action, PointF at) { messageAction(ts, action, at); };
    // "Show N more replies": the rest lives in the thread panel.
    const int hidden = int(_item.root.replyCount) - int(_item.latestReplies.size());
    if (hidden > 0) {
        auto *more = _body->add<TextLink>(
            hidden == 1 ? std::string(tr("Show 1 more reply"))
                        : arg(tr("Show %1 more replies"), str::number(int64_t(hidden))),
            Font::Control,
            C::Link,
            true
        );
        more->onClick = [this] { openThread(); };
    }
    _replies = _body->add<View>();
    _replies->style().spacing(4);
    rebuildReplies();
    _latest = _item.root.latestReply;
    for (const model::Message &m : _item.latestReplies)
        _latest = std::max(_latest, m.ts);
    _replyBtn =
        _body->add<Button>(tr("Reply in thread…"), Button::Kind::Secondary, Button::Form::Small);
    _replyBtn->setFocusable(false);
    _replyBtn->style().alignSelf(Align::Start).margins(0, 4, 0, 0);
    _replyBtn->onClick = [this] { showComposer(); };
}

bool ThreadsPage::Card::unread() const {
    return _item.root.latestReply && _item.root.latestReply > _item.lastRead;
}

std::string ThreadsPage::Card::participants() const {
    return threadParticipants(_page._ctx.store, _item.root);
}

void ThreadsPage::Card::rebuildReplies() {
    _replies->clearChildren();
    for (const model::Message &m : _item.latestReplies) {
        auto *row = _replies->add<MessageRow>(_page._ctx, _page._avatars, _item.conv, m);
        row->onClick = [this, ts = m.ts] { openThread(ts); };
        row->onAction = [this](Ts ts, int action, PointF at) { messageAction(ts, action, at); };
    }
}

const model::Message *ThreadsPage::Card::message(Ts ts) const {
    // The server feed is a snapshot; prefer live Store state for saved/pinned
    // actions when the message is also present in the conversation cache.
    if (const auto *live = _page._ctx.store().findMessage(_item.conv, ts))
        return live;
    if (ts == _item.root.ts)
        return &_item.root;
    for (const model::Message &m : _item.latestReplies)
        if (m.ts == ts)
            return &m;
    return nullptr;
}

std::vector<ui::MenuItem> ThreadsPage::Card::messageMenuItems(Ts ts) const {
    std::vector<ui::MenuItem> out;
    const model::Message *m = message(ts);
    if (!m || m->pending || screens::isSystem(*m))
        return out;
    auto item = [&](int id, const char *label, gfx::Icon icon, bool enabled = true) {
        ui::MenuItem x;
        x.id = id;
        x.label = tr(label);
        x.icon = uint16_t(icon);
        x.enabled = enabled;
        out.push_back(std::move(x));
    };
    // No "Reply in thread" for replies: Slack threads cannot nest. The card
    // already has a dedicated composer for replying to the existing root.
    item(kOpen, "Open thread", gfx::Icon::MessageSquareReply);
    item(kReact, "Add reaction", gfx::Icon::Smile);
    item(kForward, "Forward message", gfx::Icon::Forward, bool(_page._ctx.forwardMessage));
    ui::addMenuSeparator(out);
    item(kCopyLink, "Copy link", gfx::Icon::Link);
    item(kCopyText, "Copy message", gfx::Icon::Copy);
    ui::addMenuSeparator(out);
    if (_page._ctx.backend().capabilities().messageReminders)
        item(_page._ctx.store().findSaved(_item.conv, ts) ? kUnsave : kSave,
             _page._ctx.store().findSaved(_item.conv, ts) ? "Remove from saved" : "Save for later",
             gfx::Icon::Bookmark);
    item(m->pinned ? kUnpin : kPin,
         m->pinned ? "Unpin from channel" : "Pin to channel",
         m->pinned ? gfx::Icon::PinOff : gfx::Icon::Pin);
    item(_page._ctx.store().threadMuted(_item.conv, _item.root.ts) ? kUnmute : kMute,
         _page._ctx.store().threadMuted(_item.conv, _item.root.ts) ? "Unmute thread" : "Mute thread",
         _page._ctx.store().threadMuted(_item.conv, _item.root.ts) ? gfx::Icon::Bell : gfx::Icon::BellOff);
    return out;
}

void ThreadsPage::Card::messageAction(Ts ts, int action, ui::PointF at) {
    const model::Message *m = message(ts);
    if (!m || m->pending || screens::isSystem(*m))
        return;
    screens::Context &ctx = _page._ctx;
    const ConvRef conv = _item.conv;
    if (action == MessageRow::React || action == kReact) {
#ifdef MSGA_HAVE_MESSAGES
        if (window())
            screens::EmojiPicker::show(
                *window(), {at.x, at.y, 0, 0}, ctx,
                [&ctx, conv, ts](const std::string &name) { ctx.backend().react(conv, ts, name, true); }
            );
#endif
    } else if (action == MessageRow::Forward || action == kForward) {
        if (ctx.forwardMessage)
            ctx.forwardMessage(conv, ts, {});
    } else if (action == MessageRow::Save || action == kSave || action == kUnsave) {
        if (ctx.backend().capabilities().messageReminders)
            ctx.backend().setSaved(conv, ts, !ctx.store().findSaved(conv, ts));
    } else if (action == MessageRow::More) {
        if (!window())
            return;
        std::weak_ptr<int> alive = _alive;
        const std::string workspace = ctx.store().workspaceId;
        Menu::popupAt(
            *window(), at, messageMenuItems(ts),
            [this, alive, workspace, ts, at](int id) {
                if (!alive.expired() && _page._ctx.store().workspaceId == workspace)
                    messageAction(ts, id, at);
            }
        );
    } else if (action == kOpen) {
        openThread(ts);
    } else if (action == kCopyLink) {
        ctx.app.platform().setClipboardText(
            ctx.backend().messageLink(conv, ts, ts == _item.root.ts ? 0 : _item.root.ts)
        );
    } else if (action == kCopyText) {
        ctx.app.platform().setClipboardText(screens::plainText(ctx.store(), m->text, true));
    } else if (action == kPin || action == kUnpin) {
        ctx.backend().setPinned(conv, ts, action == kPin);
    } else if (action == kMute || action == kUnmute) {
        ctx.store().setThreadMuted(conv, _item.root.ts, action == kMute);
    }
}

void ThreadsPage::Card::markRead() {
    const Ts upTo = _latest ? _latest : _item.root.ts;
    _page._ctx.backend().markThreadRead(_item.conv, _item.root.ts, upTo);
    _item.lastRead = upTo;
    _newPill->setVisible(false);
}

void ThreadsPage::Card::openThread(Ts message) {
    markRead();
    if (_page.onOpenThread)
        _page.onOpenThread(_item.conv, _item.root.ts, message);
}

// A real thread composer, made on first use (one per card up front would be
// needlessly heavy); it replaces the button.
void ThreadsPage::Card::showComposer() {
    if (_composer) {
        _composer->edit().focus();
        return;
    }
    _composer = static_cast<Composer *>(
        _body->adopt(std::make_unique<Composer>(_page._ctx, _page._drafts))
    );
    _composer->setThreadMode(true);
    _composer->setScheduleVisible(false);
    // In line with the avatars: the card's padding is the gutter the chat
    // footer's margins otherwise give (flush horizontal margins).
    _composer->style().padding(0, 8, 0, 0);
    if (_page._setupComposer)
        _page._setupComposer(*_composer);
    _composer->setTarget(_item.conv, _item.root.ts);
    _composer->onSent = [this] { markRead(); };
    _replyBtn->setVisible(false);
    _composer->edit().focus();
}

void ThreadsPage::Card::onChange(const model::Change &ch) {
    using K                    = model::ChangeKind;
    const model::Store &store  = _page._ctx.store;
    auto               &shown  = _item.latestReplies;
    const auto          findTs = [&](Ts ts) {
        return std::find_if(shown.begin(), shown.end(), [&](const model::Message &m) {
            return m.ts == ts;
        });
    };
    bool changed = false;
    if (ch.kind == K::Append || ch.kind == K::Insert) {
        // Live replies: a realtime one, or our own pending send.
        const auto list = store.threadTimeline(_item.conv, _item.root.ts);
        if (list.empty())
            return;
        const size_t n = ch.kind == K::Append ? std::min<size_t>(ch.count, list.size()) : 0;
        std::vector<const model::Message *> added;
        for (size_t i = list.size() - n; i < list.size(); ++i)
            added.push_back(list[i]);
        if (ch.kind == K::Insert)
            if (const model::Message *m = store.findMessage(_item.conv, ch.ts))
                added.push_back(m);
        for (const model::Message *m : added) {
            if (findTs(m->ts) != shown.end())
                continue;
            shown.insert(
                std::upper_bound(
                    shown.begin(),
                    shown.end(),
                    m->ts,
                    [](Ts ts, const model::Message &x) { return ts < x.ts; }
                ),
                m->clone()
            );
            ++_item.root.replyCount;
            _latest = std::max(_latest, m->ts);
            changed = true;
        }
    } else if (ch.kind == K::Update) {
        const auto it = findTs(ch.ts);
        if (it == shown.end())
            return;
        if (const model::Message *m = store.findMessage(_item.conv, ch.ts)) {
            *it     = m->clone();
            changed = true;
        }
    } else if (ch.kind == K::Remove) {
        const auto it = findTs(ch.ts);
        if (it == shown.end())
            return;
        shown.erase(it);
        _item.root.replyCount = _item.root.replyCount ? _item.root.replyCount - 1 : 0;
        changed               = true;
    }
    if (changed)
        rebuildReplies();
}

// ── Page ────────────────────────────────────────────────────────────────────

ThreadsPage::ThreadsPage(
    screens::Context &ctx, Avatars &avatars, DraftStash &drafts, prim::Fn<void(Composer &)> setup
)
    : OverviewPage(ctx, avatars, tr("Threads")), _drafts(drafts), _setupComposer(std::move(setup)) {
    // A card's reply box keeps its caret when one of its buttons is pressed.
    _scroll->setClickFocus(false);

    // The bar over the cards, as on the Activity page: the filter, and at
    // the far end "Mark all as read".
    View *content = _scroll->content();
    content->style().padding(24, 16, 24, 24).spacing(16);
    auto bar = std::make_unique<View>();
    bar->style().row().items(Align::Center).spacing(12);
    _unreadBox = bar->add<CheckBox>(tr("Unread only"));
    _unreadBox->setFocusable(false);
    _unreadBox->onChange = [this](bool on) { setUnreadOnly(on); };
    bar->add<View>()->style().flex(1);
    _markAll =
        bar->add<Button>(tr("Mark all as read"), Button::Kind::Secondary, Button::Form::Small);
    _markAll->setFocusable(false);
    _markAll->setEnabled(false);
    _markAll->onClick = [this] { markAllRead(); };
    content->adopt(std::move(bar), 0);

    _more = _scroll->content()->add<Button>(
        tr("Show more threads"), Button::Kind::Secondary, Button::Form::Small
    );
    _more->setFocusable(false);
    _more->style().alignSelf(Align::Start);
    _more->setVisible(false);
    _more->onClick = [this] { showMore(); };
}

void ThreadsPage::onChange(const model::Change &ch) {
    // Hidden, nobody sees the cards, and showing the page again (open())
    // loads the list anew.
    if (!visible())
        return;
    // The Threads entry's count: what "Mark all as read" follows.
    if (ch.kind == model::ChangeKind::Meta)
        refreshMarkAll();
    if (!ch.thread || ch.conv == model::kNoConv)
        return;
    for (Card *c : _cards)
        if (c->conv() == ch.conv && c->root() == ch.thread) {
            c->onChange(ch);
            break;
        }
}

void ThreadsPage::setUnreadOnly(bool on) {
    if (on == _unreadOnly)
        return;
    _unreadOnly = on;
    _unreadBox->setChecked(on);
    _autoPages = 0;
    if (!_loading)
        applyFilter();
}

size_t ThreadsPage::shownCount() const {
    size_t n = 0;
    for (const Card *c : _cards)
        n += c->visible();
    return n;
}

void ThreadsPage::applyFilter() {
    for (Card *c : _cards)
        c->setVisible(!_unreadOnly || c->unread());
    if (shownCount()) {
        setStatus({});
        return;
    }
    // Nothing unread among the cards so far: the next pages may have some.
    constexpr int kMaxAutoPages = 3;
    if (_unreadOnly && !_nextCursor.empty() && _autoPages < kMaxAutoPages) {
        ++_autoPages;
        loadPage(_nextCursor);
        return;
    }
    setStatus(
        _unreadOnly && (_cards.size() || _nextCursor.empty())
            ? std::string(tr("You're all caught up."))
            : std::string(tr("Threads you're following will appear here."))
    );
}

void ThreadsPage::refreshMarkAll() {
    bool any = _ctx.store().unreadThreads() > 0;
    for (const Card *c : _cards)
        any = any || c->unread();
    _markAll->setEnabled(any && !(_loading && _cards.empty()));
}

void ThreadsPage::markAllRead() {
    // The cards first (each its own thread's cursor), then the rest the
    // service counts. All at once, without waiting for the answer.
    for (Card *c : _cards)
        if (c->unread())
            c->markRead();
    if (_unreadOnly) {
        for (Card *c : _cards)
            c->setVisible(false);
        setStatus(tr("You're all caught up."));
    }
    _markAll->setEnabled(false);
    std::weak_ptr<int> alive = _alive;
    _ctx.backend().markAllThreadsRead([this, alive](bool ok) {
        if (alive.expired())
            return;
        if (!ok)
            setStatus(tr("Couldn't mark threads as read. Try again later."));
        refreshMarkAll();
    });
}

void ThreadsPage::open() {
    loadPage({});
}

void ThreadsPage::showMore() {
    if (!_nextCursor.empty())
        loadPage(_nextCursor);
}

void ThreadsPage::clear() {
    ++_generation; // an answer in flight is dropped
    _loading = false;
    setRefreshing(false);
    setRetry({});
    _nextCursor.clear();
    _list->clearChildren();
    _cards.clear();
    _more->setVisible(false);
    setStatus({});
    refreshMarkAll();
}

void ThreadsPage::loadPage(std::string cursor) {
    if (_loading)
        return;
    _loading = true;
    setRefreshing(true);
    setRetry({});
    _more->setEnabled(false);
    const bool first = cursor.empty();
    if (first) {
        _autoPages = 0;
        if (_cards.empty())
            setStatus(tr("Loading threads…"));
        refreshMarkAll();
    }
    const uint32_t     gen   = ++_generation;
    std::weak_ptr<int> alive = _alive;
    _ctx.backend().loadThreadsView(
        std::move(cursor), [this, alive, gen, first](bool ok, model::Backend::ThreadsView page) {
            if (alive.expired() || gen != _generation)
                return;
            _loading = false;
            setRefreshing(false);
            _more->setEnabled(true);
            refreshMarkAll();
            if (!ok) {
                setRetry([this, first] {
                    loadPage(first ? std::string() : _nextCursor);
                });
                // Slack's code with it: the one clue a report can carry.
                setStatus(
                        page.error.empty()
                            ? std::string(tr("Couldn't load threads. Try again later."))
                            : str::concat(
                                  {tr("Couldn't load threads. Try again later."),
                                   " (",
                                   page.error,
                                   ")"}
                              )
                    );
                return;
            }
            setRetry({});
            if (first) {
                _list->clearChildren();
                _cards.clear();
            }
            for (FollowedThread &t : page.threads) {
                if (t.conv >= _ctx.store().conversationCount())
                    continue;
                _cards.push_back(_list->add<Card>(*this, std::move(t)));
            }
            _nextCursor = page.hasMore ? page.nextCursor : std::string();
            _more->setVisible(page.hasMore);
            refreshMarkAll();
            applyFilter();
        }
    );
}

} // namespace shell
