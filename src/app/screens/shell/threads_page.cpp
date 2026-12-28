#include "screens/shell/threads_page.h"

#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "gfx/icons_generated.h"
#include "text/text.h"
#include "app/screens/common/message_rules.h"
#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/message_list.h"
#include "app/screens/messages/rich.h"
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

// The card shows the newest few replies (the feed's shape); older ones are
// reached through "Show N more replies" in the thread panel.
constexpr size_t kMaxCardReplies = 3;

#ifndef MSGA_HAVE_MESSAGES
// One message inside a card (a build without the message list): avatar, name and time
// over the rich body, a one-line summary of attached files. A click outside
// a link opens the real thread.
class MessageRow final : public Clickable {
public:
    MessageRow(screens::Context &ctx, Avatars &avatars, const model::Message &m) {
        setLook({C::None, C::None, C::None, C::None, 0});
        setCursor(plat::Cursor::Hand); // the whole row opens the thread
        const model::Store &st  = ctx.store();
        View               *col = fillMessageRow(
            this,
            avatars,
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
                Font::Body,
                C::TextMuted
            );
        }
    }
};
#endif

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

// What a card's body adds beside its message rows' own gutter, to line its
// other children up with them (0 where the rows are this page's own).
#ifdef MSGA_HAVE_MESSAGES
constexpr float kGutter = 16;
#else
constexpr float kGutter = 0;
#endif

ThreadsPage::Card::Card(ThreadsPage &page, FollowedThread item)
    : _page(page), _item(std::move(item)) {
    if (_item.latestReplies.size() > kMaxCardReplies)
        _item.latestReplies.erase(
            _item.latestReplies.begin(),
            _item.latestReplies.end() - static_cast<ptrdiff_t>(kMaxCardReplies)
        );
    screens::Context &ctx = page._ctx;
    // Like the official client: the channel header (name over the
    // participants) sits on the page's grey, outside the white card; only
    // the messages and the reply box live in the bordered body.
    style().spacing(12);
    auto *head = add<View>();
    head->style().spacing(2);
    View *nameRow        = cardHeader(head, ctx.store(), _item.conv, [this] {
        if (_page.onOpenChannel)
            _page.onOpenChannel(_item.conv, _item.root.ts);
    });
    _channelLink         = nameRow->child(1); // the name (after its glyph)
    // Beside it, smaller: the thread itself, as "Show N more replies" opens
    // it (the channel at the root, the thread in the side panel).
    auto       *openLink = nameRow->add<TextLink>(tr("Open thread"), Font::Small, C::Link, false);
    // On the name's baseline: both at the row's foot, the smaller text
    // raised by what its descent is short of the name's.
    const float drop     = text::metrics(font(Font::BodyBold), 1).descent -
                           text::metrics(font(Font::Small), 1).descent;
    openLink->style().alignSelf(Align::End).margins(6, 0, 0, std::max(0.f, drop));
    openLink->onClick = [this] { openThread(); };
    _openLink         = openLink;
    auto *pill        = nameRow->add<Label>(tr("New"), Font::PlateName, C::AccentText);
    pill->setBackground(C::Badge, 8);
    pill->style().padding(8, 1).noShrink();
    pill->setVisible(unread());
    _newPill = pill;
    _participants = head->add<Label>(participants(), Font::Small, C::TextMuted);
    _participants->setMaxLines(1);

    _body = cardBody(this);
#ifdef MSGA_HAVE_MESSAGES
    // The root and its latest replies as the message list draws them —
    // previews, reactions, the hover toolbar — sized to fit; its Reply in
    // thread is this card's reply box.
    // The rows bring their own 16-px gutter: the body keeps 8 of its 24,
    // so the avatars sit where they did; the link, button and reply box
    // take the other 16 (kGutter).
    _body->style().padding(8, 16, 8, 16);
    auto                       *root = _body->add<screens::MessageList>(ctx);
    std::vector<model::Message> rootCopy;
    rootCopy.push_back(_item.root.clone());
    root->showFixed(_item.conv, std::move(rootCopy));
    root->onReply      = [this](model::ConvRef, Ts) { showComposer(); };
    root->onOpenThread = [this](Ts ts) { openThread(ts); };
    _rootList          = root;
#else
    _body->add<MessageRow>(ctx, page._avatars, _item.root)->onClick = [this] {
        openThread(_item.root.ts);
    };
#endif
    // "Show N more replies": the rest lives in the thread panel.
    _more = _body->add<TextLink>(std::string(), Font::Control, C::Link, true);
    _more->onClick = [this] { openThread(); };
    _more->style().margins(kGutter, 0, kGutter, 0);
    _more->setVisible(false);
#ifdef MSGA_HAVE_MESSAGES
    auto *replies    = _body->add<screens::MessageList>(ctx);
    replies->onReply      = [this](model::ConvRef, Ts) { showComposer(); };
    replies->onOpenThread = [this](Ts ts) { openThread(ts); };
    _replies              = replies;
#else
    _replies = _body->add<View>();
    _replies->style().spacing(4);
#endif
    rebuildReplies();
    recomputeLatest();
    refreshMore();
    refreshUnread();
    _replyBtn =
        _body->add<Button>(tr("Reply in thread…"), Button::Kind::Secondary, Button::Form::Small);
    _replyBtn->style().alignSelf(Align::Start).margins(kGutter, 4, 0, 0);
    _replyBtn->onClick = [this] { showComposer(); };
}

bool ThreadsPage::Card::unread() const {
    return _item.root.latestReply && _item.root.latestReply > _item.lastRead;
}

std::string ThreadsPage::Card::participants() const {
    return threadParticipants(_page._ctx.store, _item.root);
}

void ThreadsPage::Card::refreshUnread() {
    _newPill->setVisible(unread());
}

void ThreadsPage::Card::refreshParticipants() {
    if (_participants)
        _participants->setText(participants());
}

void ThreadsPage::Card::refreshMore() {
    const int hidden = std::max(0, int(_item.root.replyCount) - int(_item.latestReplies.size()));
    if (hidden <= 0) {
        _more->setVisible(false);
        return;
    }
    _more->setText(
        hidden == 1 ? std::string(tr("Show 1 more reply"))
                    : arg(tr("Show %1 more replies"), str::number(int64_t(hidden)))
    );
    _more->setVisible(true);
}

bool ThreadsPage::Card::syncRootFromStore() {
    const model::Message *root =
        _page._ctx.store().findMessage(_item.conv, _item.root.ts);
    if (!root)
        return false;
    _item.root.replyCount  = root->replyCount;
    _item.root.latestReply = root->latestReply;
    _item.root.replyUsers  = root->replyUsers;
    return true;
}

void ThreadsPage::Card::syncRepliesFromStore() {
    const auto timeline = _page._ctx.store().threadTimeline(_item.conv, _item.root.ts);
    if (timeline.empty())
        return;
    const size_t start =
        timeline.size() > kMaxCardReplies ? timeline.size() - kMaxCardReplies : 0;
    std::vector<model::Message> next;
    next.reserve(timeline.size() - start);
    for (size_t i = start; i < timeline.size(); ++i) {
        const model::Message *m = timeline[i];
        if (!m || m->ts == _item.root.ts)
            continue;
        next.push_back(m->clone());
    }
    _item.latestReplies = std::move(next);
}

void ThreadsPage::Card::recomputeLatest() {
    Ts latest = _item.root.latestReply;
    for (const model::Message &m : _item.latestReplies)
        latest = std::max(latest, m.ts);
    _latest = latest;
}

void ThreadsPage::Card::rebuildReplies() {
#ifdef MSGA_HAVE_MESSAGES
    auto                       *list = static_cast<screens::MessageList *>(_replies);
    std::vector<model::Message> copies;
    copies.reserve(_item.latestReplies.size());
    for (const model::Message &m : _item.latestReplies) {
        model::Message copy = m.clone();
        if (list->fixed())
            if (const model::Message *shown = list->message(m.ts)) {
                copy.reactions = shown->reactions;
                copy.saved     = shown->saved;
            }
        copies.push_back(std::move(copy));
    }
    _replies->setVisible(!copies.empty());
    list->showFixed(_item.conv, std::move(copies));
#else
    _replies->clearChildren();
    for (const model::Message &m : _item.latestReplies)
        _replies->add<MessageRow>(_page._ctx, _page._avatars, m)->onClick = [this, ts = m.ts] {
            openThread(ts);
        };
#endif
}

void ThreadsPage::Card::markRead(bool syncBackend) {
    const Ts upTo = _latest ? _latest : _item.root.ts;
    if (syncBackend)
        _page._ctx.backend().markThreadRead(_item.conv, _item.root.ts, upTo);
    _item.lastRead = std::max(_item.lastRead, upTo);
    refreshUnread();
    _page.refreshMarkAll();
}

void ThreadsPage::Card::restoreRead(Ts lastRead) {
    _item.lastRead = lastRead;
    refreshUnread();
    _page.refreshMarkAll();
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
    _composer->style().padding(kGutter, 8, kGutter, 0);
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
    const Ts            root   = _item.root.ts;
    const auto          findTs = [&](Ts ts) {
        return std::find_if(shown.begin(), shown.end(), [&](const model::Message &m) {
            return m.ts == ts;
        });
    };
    auto insertReply = [&](const model::Message &m) {
        if (!m.ts || m.ts == root || findTs(m.ts) != shown.end())
            return false;
        shown.insert(
            std::upper_bound(
                shown.begin(),
                shown.end(),
                m.ts,
                [](Ts ts, const model::Message &x) { return ts < x.ts; }
            ),
            m.clone()
        );
        return true;
    };
    auto trim = [&] {
        if (shown.size() <= kMaxCardReplies)
            return false;
        shown.erase(
            shown.begin(),
            shown.end() - static_cast<ptrdiff_t>(kMaxCardReplies)
        );
        return true;
    };
    bool changed     = false;
    bool rootChanged = false;
    if (ch.kind == K::ThreadRead) {
        if (ch.conv == _item.conv && ch.thread == root && ch.ts > _item.lastRead) {
            _item.lastRead = ch.ts;
            refreshUnread();
            _page.refreshMarkAll();
        }
        return;
    }
    if (ch.kind == K::Arrived) {
        if (ch.conv != _item.conv || ch.thread != root)
            return;
        const model::Message *arrived  = store.arrived();
        bool                  inserted = false;
        if (arrived)
            inserted = insertReply(*arrived);
        const bool inStore = syncRootFromStore();
        if (inserted && (!inStore || _item.root.latestReply < arrived->ts)) {
            ++_item.root.replyCount;
            _item.root.latestReply = std::max(_item.root.latestReply, arrived->ts);
            if (arrived->user != model::kNoUser && _item.root.replyUsers.size() < 5 &&
                std::find(
                    _item.root.replyUsers.begin(), _item.root.replyUsers.end(), arrived->user
                ) == _item.root.replyUsers.end())
                _item.root.replyUsers.push_back(arrived->user);
        }
        refreshParticipants();
        changed     = inserted;
        rootChanged = false;
    } else if (ch.kind == K::Append || ch.kind == K::Insert) {
        if (ch.conv != _item.conv)
            return;
        if (ch.thread == root) {
            const auto timeline = store.threadTimeline(_item.conv, root);
            if (!timeline.empty()) {
                syncRepliesFromStore();
                changed = true;
            } else if (ch.kind == K::Insert && ch.ts && ch.ts != root) {
                if (const model::Message *m = store.findMessage(_item.conv, ch.ts))
                    changed = insertReply(*m);
            }
            rootChanged = true;
        } else if (ch.thread == 0 && ch.ts == root) {
            rootChanged = true;
        } else {
            return;
        }
    } else if (ch.kind == K::Update) {
        if (ch.conv != _item.conv)
            return;
        if (ch.thread == root && ch.ts != root) {
            if (const auto it = findTs(ch.ts); it != shown.end()) {
                if (const model::Message *m = store.findMessage(_item.conv, ch.ts)) {
                    *it = m->clone();
                    changed = true;
                }
            }
        } else if ((ch.thread == 0 && ch.ts == root) || (ch.thread == root && ch.ts == root)) {
            rootChanged = true;
        } else {
            return;
        }
    } else if (ch.kind == K::Remove) {
        if (ch.conv != _item.conv)
            return;
        if (ch.thread == root && ch.ts != root) {
            bool erased = false;
            if (const auto it = findTs(ch.ts); it != shown.end()) {
                shown.erase(it);
                erased = true;
            }
            const auto timeline = store.threadTimeline(_item.conv, root);
            if (!timeline.empty()) {
                syncRepliesFromStore();
                changed = true;
            } else {
                changed = erased;
            }
            rootChanged = true;
        } else {
            return;
        }
    } else if (ch.kind == K::Meta) {
        if (ch.conv != _item.conv)
            return;
        rootChanged = true;
    } else {
        return;
    }
    if (rootChanged) {
        const bool inStore = syncRootFromStore();
        if (!inStore && ch.kind == K::Remove && ch.thread == root && ch.ts != root) {
            if (_item.root.replyCount)
                --_item.root.replyCount;
            _item.root.latestReply = shown.empty() ? 0 : shown.back().ts;
        }
        refreshParticipants();
    }
    if (trim())
        changed = true;
    if (changed)
        rebuildReplies();
    recomputeLatest();
    refreshMore();
    refreshUnread();
    _page.refreshMarkAll();
    if (_page._unreadOnly && !visible() && unread())
        setVisible(true);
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
    _unreadBox->onChange = [this](bool on) { setUnreadOnly(on); };
    bar->add<View>()->style().flex(1);
    _markAll =
        bar->add<Button>(tr("Mark all as read"), Button::Kind::Secondary, Button::Form::Small);
    _markAll->setEnabled(false);
    _markAll->onClick = [this] { markAllRead(); };
    content->adopt(std::move(bar), 0);

    _more = _scroll->content()->add<Button>(
        tr("Show more threads"), Button::Kind::Secondary, Button::Form::Small
    );
    _more->style().alignSelf(Align::Start);
    _more->setVisible(false);
    _more->onClick = [this] { showMore(); };
}

void ThreadsPage::notePress(ui::PointF windowPos) {
    if (!visible() || !window() ||
        window()->topPopup([](const ui::Popup &p) { return p.modal(); }))
        return;
    for (Card *c : _cards)
        if (c->visible() && c->windowRect().contains(windowPos)) {
            if (c->unread())
                c->markRead();
            return;
        }
}

void ThreadsPage::removeCard(size_t index) {
    if (index >= _cards.size())
        return;
    Card *c = _cards[index];
    _cards.erase(_cards.begin() + static_cast<ptrdiff_t>(index));
    if (c->parent())
        _list->remove(c);
    applyFilter();
    refreshMarkAll();
}

void ThreadsPage::onChange(const model::Change &ch) {
    using K = model::ChangeKind;
    // Hidden, nobody sees the cards, and showing the page again (open())
    // loads the list anew.
    if (!visible())
        return;
    if (ch.kind == K::Meta) {
        if (ch.conv != model::kNoConv)
            for (Card *c : _cards)
                if (c->conv() == ch.conv)
                    c->onChange(ch);
        refreshMarkAll();
        return;
    }
    if (ch.conv == model::kNoConv)
        return;
    // Removing the thread's root (in the channel or detached) drops its card.
    if (ch.kind == K::Remove && ch.ts) {
        for (size_t i = 0; i < _cards.size(); ++i) {
            Card *c = _cards[i];
            if (c->conv() != ch.conv)
                continue;
            if (ch.ts == c->root() && (ch.thread == 0 || ch.thread == c->root())) {
                removeCard(i);
                return;
            }
        }
    }
    for (Card *c : _cards) {
        if (c->conv() != ch.conv)
            continue;
        if (c->root() == ch.thread || (ch.thread == 0 && ch.ts && ch.ts == c->root())) {
            const bool wasVisible = c->visible();
            c->onChange(ch);
            if (_unreadOnly && !wasVisible && c->visible())
                setStatus({});
            break;
        }
    }
    refreshMarkAll();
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
    struct Snapshot {
        ConvRef conv;
        Ts      root;
        Ts      lastRead;
        Ts      markedRead;
    };
    std::vector<Snapshot> before;
    before.reserve(_cards.size());
    for (Card *c : _cards)
        before.push_back({c->conv(), c->root(), c->lastRead(), c->lastRead()});
    // Update the cards only; the batch request owns the backend and Store
    // cursors, so a refusal leaves nothing to roll back there.
    for (Card *c : _cards)
        if (c->unread())
            c->markRead(false);
    const auto findCard = [this](ConvRef conv, Ts root) -> Card * {
        for (Card *c : _cards)
            if (c->conv() == conv && c->root() == root)
                return c;
        return nullptr;
    };
    for (Snapshot &s : before)
        if (Card *c = findCard(s.conv, s.root))
            s.markedRead = c->lastRead();
    if (_unreadOnly) {
        for (Card *c : _cards)
            c->setVisible(false);
        setStatus(tr("You're all caught up."));
    }
    _markAll->setEnabled(false);
    const uint32_t      gen   = ++_markAllGen;
    const model::Store *store = &_ctx.store();
    const std::string   ws    = _ctx.store().workspaceId;
    std::weak_ptr<int>  alive = _alive;
    _ctx.backend().markAllThreadsRead(
        [this, alive, gen, store, ws, before = std::move(before)](bool ok) {
            if (alive.expired() || gen != _markAllGen || &_ctx.store() != store ||
                _ctx.store().workspaceId != ws)
                return;
            if (!ok) {
                for (const Snapshot &s : before) {
                    Card *c = nullptr;
                    for (Card *x : _cards)
                        if (x->conv() == s.conv && x->root() == s.root) {
                            c = x;
                            break;
                        }
                    if (!c)
                        continue; // removed meanwhile
                    if (c->lastRead() != s.markedRead)
                        continue; // read further meanwhile: keep the newer state
                    c->restoreRead(s.lastRead);
                }
                // Visibility follows the filter as it is now, not as it was
                // when the request started.
                applyFilter();
                setStatus(tr("Couldn't mark threads as read. Try again later."));
            }
            refreshMarkAll();
        }
    );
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
    ++_markAllGen;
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
                ++_markAllGen;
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
