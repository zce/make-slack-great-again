// Shared by every screen: the one object a view needs to reach the data and
// the app. Passed by reference into screen constructors; owned by main().
//
// Contract between the shell (app/screens/shell: window, rail, sidebar,
// header, composer, main) and the messages screens (app/screens/messages:
// message list, message rows, thread panel, image cache). Additive changes are
// fine; changing a member needs the lead.
#pragma once

#include "model/backend.h"
#include "model/backend_slot.h"
#include "model/store.h"
#include "app/screens/common/user_search.h"
#include "model/store_slot.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <string>
#include <vector>

namespace llm {
class Service; // app/llm/service.h
}
namespace media {
class AudioPlayer; // app/media/audio_player.h
}

namespace screens {

// The model types every screen names (Context uses them unqualified).
using model::Backend;
using model::ConvRef;
using model::Store;
using model::Ts;
using model::UserRef;

class ImageCache;   // app/screens/messages/image_cache.h (decoded, scaled, LRU-bounded)
class RemoteImages; // app/screens/common/remote_images.h (downloads + their disk cache)

struct Context {
    ui::App           &app;
    // The open workspace's Store (store() reads it). Observe through the
    // slot itself: a workspace switch moves those observers along.
    model::StoreSlot   store;
    // The open workspace's backend (backend() calls it). Signing in, out or
    // switching workspaces points it at another one.
    model::BackendSlot backend;
    ImageCache        &images;

    // Navigation requests any screen may make; the shell implements them.
    prim::Fn<void(ConvRef)>                   openConversation;
    prim::Fn<void(ConvRef, Ts root)>          openThread; // shows the thread panel
    prim::Fn<void()>                          closeThread;
    prim::Fn<void(UserRef)>                   openProfile; // may be a no-op for now
    prim::Fn<void(const std::string &)>       openUrl;     // links in messages
    // A message link's chip: the conversation (or
    // the thread, for a reply) with the message scrolled to and flashed.
    prim::Fn<void(ConvRef, Ts ts, Ts thread)> openMessage;

    // The hover profile card: the pointer entered (1) or left (0) an
    // avatar, name or mention standing for the user, or clicked it (2);
    // the rect is its window rect.
    prim::Fn<void(UserRef, ui::RectF, int mode)>             profileHover;
    // A profile card's "Message": open or create the user's DM.
    prim::Fn<void(UserRef)>                                  messageUser;
    // The Forward dialog for a message, or for one of its files ("Forward
    // this file", from the file bar's Share).
    prim::Fn<void(ConvRef, Ts, const std::string &filePath)> forwardMessage;

    // The main window: parent of file dialogs, host of the in-app file
    // browser (screens/common/file_dialogs.h). Set by the shell.
    ui::Window                                                 *window = nullptr;
    // Files dropped on a message list become attachments of the composer
    // below it (thread = the thread panel's). Set by the shell.
    prim::Fn<void(std::vector<std::string> paths, bool thread)> attachFiles;
    // Settings → Link previews (the shell sets it and rebuilds the rows).
    bool                                                        linkPreviews  = true;
    // Settings → Smileys: a typed ":)" becomes an emoji as the word ends, the
    // pairs being smileyMap (mrkdwn/smileys.h; empty = the usual set).
    bool                                                        smileyToEmoji = true;
    std::string                                                 smileyMap;
    // Settings → Threads "Inline": a thread's replies open under its message
    // in the list instead of the side panel (the shell rebuilds the rows).
    bool                                                        threadsInline = false;
    // Settings → One-click reactions: the message toolbar's emoji, left to
    // right (none when unset or empty). Set by the shell.
    prim::Fn<std::vector<std::string>()>                        quickReactions;
    // A canvas file shared in a message (the canvas page in a popup over
    // the window). Set by the shell; unset = the file's page.
    prim::Fn<void(ConvRef, const model::File &)>                openCanvas;
    // http(s) pictures (avatars, files, emoji, previews): main's; null in
    // tests that only show local files.
    RemoteImages                                               *remote = nullptr;
    // The AI providers (Settings → AI assistance): main's; null where no AI
    // feature is wired (tests that don't need one).
    llm::Service                                               *ai     = nullptr;
    // The inline audio player (one clip at a time, app-wide): main's; null
    // where nothing plays (the cards still show, inert).
    media::AudioPlayer                                         *audio  = nullptr;
    // Settings opened on its AI assistance page (the Summarize notice's
    // "Open settings"). Set by the shell.
    prim::Fn<void()>                                            openAiSettings;

    // "Mark unread" (the message menu): a conversation (root 0) or a thread
    // marked unread stays unread while it is on screen — the lists and the
    // shell don't read it — until it is opened again (the shell drops the
    // hold then, and on a workspace switch).
    struct UnreadHold {
        ConvRef conv = model::kNoConv;
        Ts      root = 0;
    };
    std::vector<UnreadHold> unreadHolds;

    // The open Store's users folded for the people pickers, one copy for
    // all of them.
    PeopleIndex                         people;
    // Open a link inside msga when one of the workspaces can: a Mattermost
    // server's own message or channel link, a Slack deep link or permalink.
    // False leaves the URL to its system handler.
    prim::Fn<bool(const std::string &)> openLink;

    bool unreadHeld(ConvRef conv, Ts root) const {
        for (const UnreadHold &h : unreadHolds)
            if (h.conv == conv && h.root == root)
                return true;
        return false;
    }
    void holdUnread(ConvRef conv, Ts root) {
        if (!unreadHeld(conv, root))
            unreadHolds.push_back({conv, root});
    }
    void releaseUnread(ConvRef conv, Ts root) {
        std::erase_if(unreadHolds, [&](const UnreadHold &h) {
            return h.conv == conv && h.root == root;
        });
    }
};

} // namespace screens
