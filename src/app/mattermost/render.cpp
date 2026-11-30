#include "app/mattermost/render.h"

#include "app/mrkdwn/markdown.h"
#include "base/str.h"

#include <algorithm>
#include <vector>

namespace mattermost {

namespace {

// "## Title ##" -> "Title"; "" when the line is no heading.
std::string_view headingText(std::string_view t) {
    size_t n = 0;
    while (n < t.size() && t[n] == '#')
        ++n;
    if (n == 0 || n > 6 || n >= t.size() || (t[n] != ' ' && t[n] != '\t'))
        return {};
    std::string_view rest = str::trim(t.substr(n));
    // A closing run of #s goes, with the spaces before it.
    size_t           end  = rest.size();
    while (end > 0 && rest[end - 1] == '#')
        --end;
    if (end < rest.size())
        rest = str::trim(rest.substr(0, end));
    return rest;
}

// One plain (not code) piece of an escaped line: Mattermost's own <url>
// autolinks restored, bare URLs as <url>.
std::string linkPlain(std::string_view part) {
    std::string out;
    out.reserve(part.size() + 16);
    size_t i = 0;
    while (i < part.size()) {
        const char c = part[i];
        // &lt;https://...&gt; — an autolink, escaped with the rest.
        if (c == '&' && part.substr(i, 4) == "&lt;") {
            const std::string_view rest = part.substr(i + 4);
            if (str::startsWith(rest, "http://") || str::startsWith(rest, "https://")) {
                size_t j  = 0;
                bool   ok = false;
                for (;;) {
                    const size_t from = j;
                    while (j < rest.size() && rest[j] != '&' && rest[j] != ' ' && rest[j] != '\t' &&
                           rest[j] != '\n')
                        ++j;
                    if (j == from)
                        break;
                    if (rest.substr(j, 4) == "&gt;") {
                        ok = true;
                        break;
                    }
                    if (rest.substr(j, 5) != "&amp;")
                        break;
                    j += 5;
                }
                if (ok) {
                    out += '<';
                    out.append(rest.substr(0, j));
                    out += '>';
                    i += 4 + j + 4;
                    continue;
                }
            }
        }
        // A bare URL — not a markdown link's target, not a <url> already.
        if ((c == 'h') && (part.substr(i, 7) == "http://" || part.substr(i, 8) == "https://") &&
            !(i >= 2 && part[i - 2] == ']' && part[i - 1] == '(') &&
            !(i >= 1 && part[i - 1] == '<')) {
            size_t j = i;
            while (j < part.size()) {
                const char d = part[j];
                if (d == ' ' || d == '\t' || d == '\n' || d == '\r' || d == '<' || d == '>' ||
                    d == '[' || d == ']' || d == '`')
                    break;
                ++j;
            }
            std::string_view url = part.substr(i, j - i);
            // Sentence punctuation after a URL isn't part of it, nor is a ")"
            // closing a parenthesis the URL sits in.
            while (!url.empty()) {
                const char back = url.back();
                if (std::string_view(".,;:!?'\"*_~").find(back) != std::string_view::npos ||
                    (back == ')' && std::count(url.begin(), url.end(), '(') <
                                        std::count(url.begin(), url.end(), ')')))
                    url.remove_suffix(1);
                else if (str::endsWith(url, "&gt;") || str::endsWith(url, "&lt;"))
                    url.remove_suffix(4);
                else
                    break;
            }
            if (url.size() > 8) { // not "https://" alone
                out += '<';
                out.append(url);
                out += '>';
                i += url.size();
                continue;
            }
        }
        out += c;
        ++i;
    }
    return out;
}

// Slack's server turns every bare URL into a <url> link before a client sees
// it; Mattermost's text comes raw. Wrap them the same way (in already-escaped
// text, one line outside code fences), and leave markdown [label](url) links
// to the converter.
void linkBareUrls(std::string &out, std::string_view line) {
    std::vector<std::string_view> spans;
    for (size_t i = 0;;) {
        const size_t j = line.find('`', i);
        spans.push_back(
            line.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i)
        );
        if (j == std::string_view::npos)
            break;
        i = j + 1;
    }
    for (size_t i = 0; i < spans.size(); ++i) {
        // Odd pieces sit between backticks — unless the last backtick is
        // unpaired, then that tail is plain text.
        const bool code = i % 2 == 1 && (i < spans.size() - 1 || spans.size() % 2 == 1);
        if (i > 0)
            out += '`';
        if (code)
            out.append(spans[i]);
        else
            out += linkPlain(spans[i]);
    }
}

// Mattermost's text is plain Markdown, never Slack tokens: escape what
// mrkdwn would read as a token or entity (the parser decodes these back).
// A lone '~' is "approximately" ("~4 MB on Linux"), which mrkdwn would pair
// into a strike; only a double '~~' is a Markdown strike.
void appendEscaped(std::string &out, std::string_view line) {
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '&' || c == '<' || c == '>')
            str::appendEscapedHtml(&out, line.substr(i, 1));
        else if (
            c == '~' && (i == 0 || line[i - 1] != '~') &&
            (i + 1 == line.size() || line[i + 1] != '~')
        )
            out += "&#126;";
        else
            out += c;
    }
}

// "| a | b |" -> {"a", "b"}. A pipe escaped (\|) or inside `code` stays in
// its cell.
std::vector<std::string> splitTableRow(std::string_view line) {
    std::string_view s = str::trim(line);
    if (str::startsWith(s, "|"))
        s.remove_prefix(1);
    if (str::endsWith(s, "|") && !str::endsWith(s, "\\|"))
        s.remove_suffix(1);
    std::vector<std::string> cells;
    std::string              cell;
    bool                     inCode = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\' && i + 1 < s.size() && s[i + 1] == '|') {
            cell += '|';
            ++i;
        } else if (c == '`') {
            inCode = !inCode;
            cell += c;
        } else if (c == '|' && !inCode) {
            cells.emplace_back(str::trim(cell));
            cell.clear();
        } else {
            cell += c;
        }
    }
    cells.emplace_back(str::trim(cell));
    return cells;
}

// "|---|:--:|": a table's header separator (each cell :?-+:?).
bool isTableSeparator(std::string_view line) {
    std::string_view s = str::trim(line);
    if (str::startsWith(s, "|"))
        s.remove_prefix(1);
    if (str::endsWith(s, "|"))
        s.remove_suffix(1);
    for (;;) {
        const size_t     bar  = s.find('|');
        std::string_view cell = str::trim(s.substr(0, bar));
        if (str::startsWith(cell, ":"))
            cell.remove_prefix(1);
        if (str::endsWith(cell, ":"))
            cell.remove_suffix(1);
        if (cell.empty() || cell.find_first_not_of('-') != std::string_view::npos)
            return false;
        if (bar == std::string_view::npos)
            return true;
        s.remove_prefix(bar + 1);
    }
}

} // namespace

std::string renderMarkdown(std::string_view markdown) {
    // One pass over whole lines: headings have no mrkdwn form, so bold them;
    // a table is only readable aligned, so fence it (monospace). Every line
    // is escaped; bare URLs are linked outside code fences.
    const auto  lines = str::split(markdown, '\n');
    std::string text, escaped;
    text.reserve(markdown.size() + 32);
    bool first   = true;
    bool inFence = false;
    auto put     = [&](std::string_view l, bool code) {
        if (!first)
            text += '\n';
        first = false;
        escaped.clear();
        appendEscaped(escaped, l);
        if (code)
            text += escaped;
        else
            linkBareUrls(text, escaped);
    };
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string_view line    = lines[i];
        const std::string_view trimmed = str::trim(line);
        if (str::startsWith(trimmed, "```")) {
            inFence = !inFence;
            put(line, true);
            continue;
        }
        if (inFence) {
            put(line, true);
            continue;
        }
        if (str::startsWith(trimmed, "|")) {
            size_t end = i;
            while (end + 1 < lines.size() && str::startsWith(str::trim(lines[end + 1]), "|"))
                ++end;
            if (end > i) {
                put("```", true);
                for (size_t k = i; k <= end; ++k)
                    put(lines[k], true);
                put("```", true);
                i = end;
                continue;
            }
        }
        if (const std::string_view h = headingText(trimmed); !h.empty()) {
            put(str::concat({"**", h, "**"}), false);
            continue;
        }
        put(line, false);
    }
    return mrkdwn::convertOutgoing(text);
}

std::vector<model::Block> markdownBlocks(std::string_view markdown) {
    const auto                lines = str::split(markdown, '\n');
    std::vector<model::Block> blocks;
    std::string               text; // lines waiting to become a text block
    bool                      sawTable  = false;
    const auto                flushText = [&] {
        const std::string_view chunk = str::trim(text);
        if (!chunk.empty()) {
            model::Block b;
            b.text = renderMarkdown(chunk);
            blocks.push_back(std::move(b));
        }
        text.clear();
    };
    bool inFence = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string_view trimmed = str::trim(lines[i]);
        if (str::startsWith(trimmed, "```"))
            inFence = !inFence;
        // A table: a "|" row followed by its "|---|" separator line.
        if (!inFence && str::startsWith(trimmed, "|") && i + 1 < lines.size() &&
            isTableSeparator(lines[i + 1])) {
            flushText();
            model::Block table;
            table.kind        = model::Block::Kind::Table;
            const auto addRow = [&](std::string_view line) {
                std::vector<std::string> row;
                for (const std::string &cell : splitTableRow(line))
                    row.push_back(renderMarkdown(cell));
                table.rows.push_back(std::move(row));
            };
            addRow(lines[i]); // the header: the table bolds row 0
            for (i += 2; i < lines.size() && str::startsWith(str::trim(lines[i]), "|"); ++i)
                addRow(lines[i]);
            --i;
            blocks.push_back(std::move(table));
            sawTable = true;
            continue;
        }
        if (!text.empty())
            text += '\n';
        text.append(lines[i]);
    }
    if (!sawTable)
        return {};
    flushText();
    return blocks;
}

} // namespace mattermost
