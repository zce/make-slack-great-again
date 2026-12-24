#pragma once

#include "app/model/types.h"

#include <string>
#include <string_view>

namespace shell {

struct SlackDeepLink {
    enum class Kind { None, Workspace, Conversation, User, App, File, ShareFile };

    Kind        kind = Kind::None;
    std::string team, host, id, tab;
    model::Ts   message = 0, thread = 0;
    bool        channelName = false;
};

// MSGA's own scheme (msga://) spells Slack's links too; this is the URL in
// Slack's own terms (slack://…, https://<team>.slack.com/…), or the input
// when it is no such link. OAuth callbacks are not links.
std::string    slackUrlOfAlias(std::string_view url);
bool          isSlackUrl(std::string_view url);
// Only the workspace host from an HTTPS desktop sign-in handoff.
std::string   slackSigninWorkspace(std::string_view url);
SlackDeepLink parseSlackDeepLink(std::string_view url);

} // namespace shell
