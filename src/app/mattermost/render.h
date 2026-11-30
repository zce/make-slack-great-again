// Mattermost posts are Markdown; the Store keeps Slack mrkdwn.
//
// Mattermost's Markdown has headings, tables and bare URLs, which mrkdwn
// cannot carry as such. This is the small renderer the Mattermost backend
// needs: escape what mrkdwn would read as a token, bold headings, fence
// tables so they stay aligned, link bare URLs, then run the composer's
// Markdown -> mrkdwn conversion (mrkdwn::convertOutgoing).
#pragma once

#include "app/model/types.h"

#include <string>
#include <string_view>
#include <vector>

namespace mattermost {

std::string renderMarkdown(std::string_view markdown);

// A text with a table ("| a | b |" over "|---|---|") as blocks: the text
// around it rendered, the table a Table block of rendered cells (row 0 the
// header). Empty when there is no table: `text` says it all.
std::vector<model::Block> markdownBlocks(std::string_view markdown);

} // namespace mattermost
