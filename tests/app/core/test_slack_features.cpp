// SlackBackend's Slack-only features against the local fake Slack
// (tests/support/fake_slack.py): huddle rooms, slash commands (msga's built-ins,
// commands.list, chat.command), DND snooze, bot buttons (blocks.actions),
// the account's Slack theme, message reminders going off, the Threads
// entry's unread state, the Activity page's feed, the dead-conversation
// cache, the rate-limit and send-failure banners, mentioned channels and
// user groups. Nothing here talks to the real Slack.
#include "app/cache/workspace_cache.h"
#include "app/slack/slack_backend.h"
#include "app/slack/slack_json.h"
#include "support/fake_slack_server.h"
#include "base/json.h"
#include "base/str.h"
#include "support/test.h"
#include "base/time.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#ifndef _WIN32

namespace {

using fakeslack::app;
using fakeslack::count;
using fakeslack::ctl;
using fakeslack::Log;
using fakeslack::pumpFor;
using fakeslack::script;
using fakeslack::pumpUntil;
using fakeslack::set;
using model::ConvRef;
using model::kNoConv;
using model::Ts;

const char *kWorkspace = R"({
 "auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
               "url": "https://lumen.slack.com/"},
 "users.list": {"ok": true, "members": [
     {"id": "UME", "name": "me", "profile": {"real_name": "Me Myself"}},
     {"id": "UMIRA", "name": "mira", "profile": {"real_name": "Mira Okafor"}}],
   "response_metadata": {"next_cursor": ""}},
 "users.conversations": {"ok": true, "channels": [
     {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
     {"id": "D1", "is_im": true, "user": "UMIRA"}],
   "response_metadata": {"next_cursor": ""}},
 "stars.list": {"ok": true, "items": []},
 "emoji.list": {"ok": true, "emoji": {}},
 "usergroups.list": {"ok": true, "usergroups": [
     {"id": "S1", "handle": "design", "name": "Design team", "users": ["UME", "UMIRA"]},
     {"id": "S2", "handle": "ops", "name": "Ops", "users": ["UMIRA"]}]},
 "users.getPresence": {"ok": true, "presence": "active", "online": true},
 "client.counts": {"ok": true, "channels": [], "ims": [], "mpims": []},
 "saved.list": {"ok": true, "saved_items": []},
 "subscriptions.thread.getView": {"ok": true, "threads": [], "total_unread_replies": 0},
 "commands.list": {"ok": true, "commands": [
     {"name": "/deploy", "desc": "Ship it", "usage": "[env]", "type": "app", "app_name": "Shipper"},
     {"name": "/shrug", "desc": "Server shrug", "type": "core"}]},
 "conversations.history": {"ok": true, "messages": [], "has_more": false}
})";

struct Env {
    model::Store                         store;
    net::Client                          client{app()};
    std::unique_ptr<slack::SlackBackend> be;
    std::vector<std::string>             errors;
    std::vector<std::pair<ConvRef, Ts>>  due;

    explicit Env(
        const std::string &extra = {}, bool session = true, bool reset = true,
        const char *speed = "100"
    ) {
        base::test::setEnv("MSGA_SLACK_TEST_SPEEDUP", speed);
        if (reset) {
            ctl("POST", "/_ctl/reset");
            set(kWorkspace);
            if (!extra.empty())
                set(extra);
        }
        slack::Credentials cr;
        cr.token          = session ? "xoxc-test" : "xoxp-test";
        cr.cookie         = session ? "xoxd-test" : "";
        cr.teamId         = "T1";
        be                = std::make_unique<slack::SlackBackend>(store, app(), client, cr);
        be->onError       = [this](const std::string &m) { errors.push_back(m); };
        be->onReminderDue = [this](ConvRef c, Ts ts) {
            due.emplace_back(c, ts);
            return true;
        };
    }
    ~Env() {
        be.reset();
        base::test::unsetEnv("MSGA_SLACK_TEST_SPEEDUP");
    }
    bool connect() {
        bool called = false, ok = false;
        be->connect([&](bool o, const std::string &) {
            called = true;
            ok     = o;
        });
        return pumpUntil([&] { return called && !be->connecting(); }) && ok;
    }
    bool history(ConvRef c) {
        bool called = false;
        be->loadHistory(c, 0, [&](bool, const std::string &) { called = true; });
        return pumpUntil([&] { return called; });
    }
    ConvRef conv(const char *id) const { return store.findConversation(id); }
};

bool haveServer() {
    if (!fakeslack::server().empty())
        return true;
    std::fprintf(stderr, "  skip: no fake Slack (python3 missing)\n");
    return false;
}

} // namespace

TEST("slack features: huddle rooms — mappers, the first history page, roster reloads") {
    model::Store   st;
    json::Document d;
    // A live room: its link and participants; nobody yet = its host.
    REQUIRE(d.parse(
        std::string_view(R"({"call_family": "huddle", "huddle_link": "https://h/1",
        "participants": [], "created_by": "UHOST", "date_start": 100, "date_end": 0})"),
        nullptr
    ));
    slack::mapjson::HuddleRoom h;
    REQUIRE(slack::mapjson::toHuddleRoom(d.root(), st, h));
    CHECK(h.active);
    CHECK_STR(h.link, "https://h/1");
    REQUIRE(h.participants.size() == 1);
    CHECK_STR(st.user(h.participants[0]).id, "UHOST");
    // date_end as a string still ends it; a call that is no huddle is nothing.
    REQUIRE(
        d.parse(std::string_view(R"({"call_family": "huddle", "date_end": "1758445200"})"), nullptr)
    );
    REQUIRE(slack::mapjson::toHuddleRoom(d.root(), st, h));
    CHECK(!h.active);
    REQUIRE(d.parse(std::string_view(R"({"call_family": "call"})"), nullptr));
    CHECK(!slack::mapjson::toHuddleRoom(d.root(), st, h));
    // A huddle_thread message: no Slackbot author, the frozen block gone,
    // the summary kept (participant_history once ended).
    REQUIRE(d.parse(
        std::string_view(R"({"type": "message", "subtype": "huddle_thread", "user": "USLACKBOT",
        "ts": "1758445000.000100", "text": "", "blocks": [{"type": "rich_text", "elements": []}],
        "room": {"call_family": "huddle", "date_start": 1758445000, "date_end": "1758448900",
                 "has_ended": true, "participants": [],
                 "participant_history": ["UME", "UMIRA"]}})"),
        nullptr
    ));
    const model::Message m = slack::mapjson::toMessage(d.root(), st);
    REQUIRE(m.isHuddle());
    CHECK(m.user == model::kNoUser);
    CHECK(m.extra->blocks.empty());
    CHECK(m.extra->huddle.ended);
    CHECK(m.extra->huddle.attendees.size() == 2);
    CHECK(m.extra->huddle.endSec - m.extra->huddle.startSec == 3900);
    CHECK_STR(m.text, "A huddle happened");

    if (!haveServer())
        return;
    // App keys without a socket: the roster reloads every minute there.
    Env e(
        R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "subtype": "huddle_thread", "ts": "1800000000.000100", "text": "",
         "room": {"call_family": "huddle", "huddle_link": "https://app.slack.com/huddle/T1/C1",
                  "participants": ["UMIRA"], "date_start": 1800000000, "date_end": 0}}]}})",
        /*session=*/false
    );
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c));
    const model::Conversation &x = e.store.conversation(c);
    CHECK(x.huddleActive);
    CHECK_STR(x.huddleLink, "https://app.slack.com/huddle/T1/C1");
    REQUIRE(x.huddleParticipants.size() == 1);
    CHECK_STR(e.store.user(x.huddleParticipants[0]).id, "UMIRA");
    // The roster carries no room: a reload keeps the live huddle.
    REQUIRE(pumpUntil([&] { return count("users.conversations") >= 2; }, 5000));
    pumpFor(50);
    CHECK(e.store.conversation(c).huddleActive);
}

TEST("slack features: slash commands — the list, built-ins, chat.command, DND") {
    if (!haveServer())
        return;
    Env e(R"({"chat.command?command=/broken": {"ok": false, "error": "no_such_thing"}})");
    REQUIRE(e.connect());
    REQUIRE(e.be->capabilities().slashCommands);
    const ConvRef general = e.conv("C1");
    // commands.list first, then the built-ins it doesn't have.
    REQUIRE(pumpUntil([&] { return e.be->commands(general).front().name == "deploy"; }));
    std::vector<std::string> names;
    for (const auto &c : e.be->commands(general)) {
        names.push_back(c.name);
        CHECK(c.local); // all run here, never posted as text
    }
    REQUIRE(names.size() >= 10);
    CHECK_STR(names[0], "deploy");
    CHECK_STR(names[1], "shrug");
    CHECK(std::count(names.begin(), names.end(), "shrug") == 1);
    CHECK(std::count(names.begin(), names.end(), "dnd") == 1);
    CHECK_STR(e.be->commands(general)[0].source, "App \xC2\xB7 Shipper");
    CHECK(e.be->commands(general)[0].app);

    // /shrug posts the shrug after the text.
    CHECK(e.be->runLocalCommand(general, 0, "shrug", "well").error.empty());
    REQUIRE(pumpUntil([&] { return count("chat.postMessage") == 1; }));
    CHECK_STR(
        std::string(Log().get("chat.postMessage")["form"]["text"].str()),
        "well \xC2\xAF\\_(\xE3\x83\x84)_/\xC2\xAF"
    );
    // A workspace command: chat.command with its text; a failure reaches the banner.
    e.be->runLocalCommand(general, 0, "deploy", "prod");
    REQUIRE(pumpUntil([&] { return count("chat.command") == 1; }));
    const Log   log;
    json::Value f = log.get("chat.command")["form"];
    CHECK_STR(std::string(f["command"].str()), "/deploy");
    CHECK_STR(std::string(f["text"].str()), "prod");
    CHECK_STR(std::string(f["channel"].str()), "C1");
    e.be->runLocalCommand(general, 0, "broken", "");
    REQUIRE(pumpUntil([&] { return !e.errors.empty(); }));
    CHECK_STR(e.errors.back(), "Command /broken failed: no_such_thing");
    // /dnd: minutes in the accepted forms, "off" ends it; my User follows.
    e.be->runLocalCommand(general, 0, "dnd", "1h 30m");
    REQUIRE(pumpUntil([&] { return count("dnd.setSnooze") == 1; }));
    CHECK_STR(std::string(Log().get("dnd.setSnooze")["form"]["num_minutes"].str()), "90");
    REQUIRE(pumpUntil([&] { return e.store.user(e.store.me).dnd; }));
    e.be->runLocalCommand(general, 0, "dnd", "off");
    REQUIRE(pumpUntil([&] { return count("dnd.endSnooze") == 1; }));
    REQUIRE(pumpUntil([&] { return !e.store.user(e.store.me).dnd; }));
    e.be->runLocalCommand(general, 0, "dnd", "45");
    REQUIRE(pumpUntil([&] { return count("dnd.setSnooze") == 2; }));
    CHECK_STR(std::string(Log().get("dnd.setSnooze", 1)["form"]["num_minutes"].str()), "45");
    // A bare /dnd and nonsense answer the usage at once.
    CHECK(e.be->runLocalCommand(general, 0, "dnd", "").error.rfind("Usage: /dnd", 0) == 0);
    CHECK(!e.be->runLocalCommand(general, 0, "dnd", "soon").error.empty());
    // /status with an emoji; /msg to someone: the DM opens, the rest goes there.
    e.be->runLocalCommand(general, 0, "status", ":tada: shipping");
    REQUIRE(pumpUntil([&] { return count("users.profile.set") == 1; }));
    const std::string profile(Log().get("users.profile.set")["form"]["profile"].str());
    CHECK(profile.find("\":tada:\"") != std::string::npos);
    CHECK(profile.find("\"shipping\"") != std::string::npos);
    CHECK_STR(
        e.be->runLocalCommand(general, 0, "msg", "@nobody hi").error, "No such user: @nobody"
    );
    e.be->runLocalCommand(general, 0, "msg", "@mira hello there");
    REQUIRE(pumpUntil([&] { return count("chat.postMessage") == 2; }));
    CHECK_STR(std::string(Log().get("chat.postMessage", 1)["form"]["channel"].str()), "D1");
    CHECK_STR(std::string(Log().get("chat.postMessage", 1)["form"]["text"].str()), "hello there");
    // /mute toggles the conversation (a local mute).
    e.be->runLocalCommand(general, 0, "mute", "");
    CHECK(e.store.conversation(general).muted);
    // In a thread: /shrug replies there, chat.command carries thread_ts
    // (the channel's ones above carry none).
    CHECK(Log().get("chat.command")["form"]["thread_ts"].str().empty());
    CHECK(Log().get("chat.postMessage")["form"]["thread_ts"].str().empty());
    const model::Ts root = 1800000000000100;
    e.be->runLocalCommand(general, root, "shrug", "");
    REQUIRE(pumpUntil([&] { return count("chat.postMessage") == 3; }));
    CHECK_STR(
        std::string(Log().get("chat.postMessage", 2)["form"]["thread_ts"].str()),
        "1800000000.000100"
    );
    e.be->runLocalCommand(general, root, "deploy", "staging");
    REQUIRE(pumpUntil([&] { return count("chat.command") == 3; }));
    const Log later; // f views into its document: it must outlive f's uses
    f = later.get("chat.command", 2)["form"];
    CHECK_STR(std::string(f["thread_ts"].str()), "1800000000.000100");
    CHECK_STR(std::string(f["channel"].str()), "C1");
}

TEST("slack features: bot buttons press through blocks.actions; legacy ones can't") {
    if (!haveServer())
        return;
    Env e(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1800000000.000100", "bot_id": "B42", "user": "UBOT",
         "text": "Approve?", "blocks": [
            {"type": "section", "block_id": "q", "text": {"type": "mrkdwn", "text": "Approve?"},
             "accessory": {"type": "button", "action_id": "more", "url": "https://x/more",
                           "text": {"type": "plain_text", "text": "More"}}},
            {"type": "actions", "block_id": "act1", "elements": [
                {"type": "button", "action_id": "yes", "value": "v1", "style": "primary",
                 "text": {"type": "plain_text", "text": "Yes"}},
                {"type": "static_select", "action_id": "pick"}]}],
         "attachments": [{"fallback": "old", "actions": [
            {"type": "button", "name": "legacy", "text": "Legacy"}]}]}]}})");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c));
    const Ts              ts = model::parseTs("1800000000.000100");
    const model::Message *m  = e.store.findMessage(c, ts);
    REQUIRE(m && m->extra);
    REQUIRE(m->extra->buttons.size() == 3);
    CHECK_STR(m->extra->buttons[0].url, "https://x/more");
    CHECK_STR(m->extra->buttons[1].id, "yes");
    CHECK(m->extra->buttons[1].style == model::Button::Style::Primary);
    CHECK(m->extra->buttons[2].id.empty()); // legacy
    // The legacy one is drawn in its attachment, which shows it, not the
    // fallback.
    CHECK(m->extra->buttons[1].attachment == 0);
    CHECK(m->extra->buttons[2].attachment == 1);
    REQUIRE(m->attachments().size() == 1);
    CHECK(m->attachments()[0].text.empty());
    CHECK_STR(m->extra->botId, "B42");

    bool        called = false, ok = false;
    std::string err;
    e.be->pressButton(c, ts, "yes", [&](bool o, const std::string &x) {
        called = true;
        ok     = o;
        err    = x;
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK(ok);
    const Log   log;
    json::Value f = log.get("blocks.actions")["form"];
    CHECK_STR(std::string(f["service_id"].str()), "B42");
    const std::string actions(f["actions"].str()), container(f["container"].str());
    CHECK(actions.find("\"action_id\":\"yes\"") != std::string::npos);
    CHECK(actions.find("\"block_id\":\"act1\"") != std::string::npos);
    CHECK(actions.find("\"value\":\"v1\"") != std::string::npos);
    CHECK(actions.find("\"style\":\"primary\"") != std::string::npos);
    CHECK(container.find("\"channel_id\":\"C1\"") != std::string::npos);
    CHECK(container.find("\"message_ts\":\"1800000000.000100\"") != std::string::npos);
    // A legacy button: Slack doesn't let us.
    called = false;
    e.be->pressButton(c, ts, "", [&](bool o, const std::string &x) {
        called = true;
        ok     = o;
        err    = x;
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK(!ok);
    CHECK_STR(err, model::Backend::kUnpressableButton);
    CHECK(count("blocks.actions") == 1);
}

TEST("slack features: a Calls API call (Zoom) is a call card with a Join until it ends") {
    if (!haveServer())
        return;
    // Zoom's post as Slack sends it: the call block (no button element in
    // it), then a section with the passcode.
    Env e(
        R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "subtype": "bot_message", "ts": "1800000000.000200",
         "bot_id": "BZOOM", "text": "arun has started a meeting", "blocks": [
            {"type": "call", "call_id": "R1", "block_id": "c1", "api_decoration_available": false,
             "call": {"v1": {"id": "R1", "app_id": "A1", "name": "Zoom meeting started by Arun",
                             "app_icon_urls": {"image_32": "https://i/32", "image_72": "https://i/72"},
                             "date_start": 1800000000, "display_id": "878-4151-9687",
                             "active_participants": [{"slack_id": "UMIRA"}, {"external_id": "x"}],
                             "all_participants": [{"slack_id": "UMIRA"}],
                             "join_url": "https://zoom.us/j/1",
                             "desktop_app_join_url": "zoommtg://zoom.us/join?confno=1",
                             "date_end": 0, "has_ended": false},
                      "media_backend_type": "platform_call"}},
            {"type": "section", "text": {"type": "mrkdwn", "text": "Meeting passcode: abc"}}]},
        {"type": "message", "subtype": "bot_message", "ts": "1800000000.000300",
         "bot_id": "BMEET", "text": "A call", "blocks": [
            {"type": "call", "call": {"v1": {"join_url": "https://meet.example/1"}}}]},
        {"type": "message", "subtype": "bot_message", "ts": "1800000000.000100",
         "bot_id": "BZOOM", "text": "arun ended a meeting", "blocks": [
            {"type": "call", "call_id": "R0", "call": {"v1": {"id": "R0",
             "join_url": "https://zoom.us/j/0", "date_start": 1799997900,
             "date_end": 1800000100, "has_ended": true, "active_participants": [],
             "all_participants": [{"slack_id": "UJAMES"}, {"slack_id": "UMIRA"}]}}}]}]}})"
    );
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c));
    const model::Message *live = e.store.findMessage(c, model::parseTs("1800000000.000200"));
    REQUIRE(live && live->extra);
    REQUIRE(live->extra->buttons.size() == 1);
    const model::Button &join = live->extra->buttons[0];
    CHECK_STR(join.label, "Join");
    CHECK_STR(join.url, "https://zoom.us/j/1");
    CHECK(join.attachment == -1); // drawn in the card
    const model::Call &call = live->extra->call;
    CHECK_STR(call.id, "R1");
    CHECK_STR(call.name, "Zoom meeting started by Arun");
    CHECK_STR(call.displayId, "878-4151-9687");
    CHECK_STR(call.icon, "https://i/72");
    CHECK(call.startSec == 1800000000);
    CHECK_FALSE(call.ended);
    REQUIRE(call.people.size() == 1); // the outside participant has no Slack id
    CHECK_STR(e.store.user(call.people[0]).id, "UMIRA");
    // The passcode stays the message's text (drawn above the card).
    CHECK_STR(live->text, "Meeting passcode: abc");
    const model::Message *ended = e.store.findMessage(c, model::parseTs("1800000000.000100"));
    REQUIRE(ended && ended->extra);
    CHECK(ended->extra->buttons.empty());
    CHECK(ended->extra->call.ended);
    CHECK(ended->extra->call.endSec == 1800000100);
    // Ended: active_participants is empty, all_participants keeps who was in it.
    REQUIRE(ended->extra->call.people.size() == 2);
    CHECK_STR(e.store.user(ended->extra->call.people[0]).id, "UJAMES");
    CHECK_STR(e.store.user(ended->extra->call.people[1]).id, "UMIRA");
    CHECK(ended->extra->call.peopleKnown);
    // Another provider's call that says only where to join: each part is
    // left out on its own, and the Join still has its card (an id).
    const model::Message *bare = e.store.findMessage(c, model::parseTs("1800000000.000300"));
    REQUIRE(bare && bare->extra);
    const model::Call &b = bare->extra->call;
    CHECK_FALSE(b.id.empty());
    CHECK(b.name.empty() && b.displayId.empty() && b.icon.empty());
    CHECK(b.startSec == 0 && !b.ended && b.people.empty());
    CHECK_FALSE(b.peopleKnown);
    REQUIRE(bare->extra->buttons.size() == 1);
    CHECK_STR(bare->extra->buttons[0].url, "https://meet.example/1");
    CHECK(bare->extra->buttons[0].attachment == -1);
}

TEST("slack features: the account's Slack theme from users.prefs.get") {
    if (!haveServer())
        return;
    Env e(
        R"({"users.prefs.get": {"ok": true, "prefs": {
        "ia_theme": "{\"primary\":{\"palette\":\"aubergine\"}}",
        "sidebar_theme_custom_values": "{\"column_bg\":\"#111111\",\"menu_bg\":\"#222222\",\"active_item\":\"#333333\",\"active_item_text\":\"#444444\",\"hover_item\":\"#555555\",\"text_color\":\"#666666\",\"active_presence\":\"#777777\",\"badge\":\"#888888\"}"}}})"
    );
    REQUIRE(e.connect());
    CHECK(e.be->capabilities().sidebarTheme);
    bool                         called = false;
    model::Backend::SidebarTheme t;
    std::string                  err;
    e.be->loadSidebarTheme([&](model::Backend::SidebarTheme x, std::string er) {
        called = true;
        t      = std::move(x);
        err    = std::move(er);
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK(err.empty());
    CHECK_STR(t.iaTheme, "{\"primary\":{\"palette\":\"aubergine\"}}");
    CHECK_STR(t.legacyValues, "#111111,#222222,#333333,#444444,#555555,#666666,#777777,#888888");
    // OAuth tokens can't read it.
    Env o({}, false);
    CHECK(!o.be->capabilities().sidebarTheme);
}

TEST("slack features: a slow DND poll is single-flight and resets afterwards") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    pumpFor(50);
    const model::UserRef me = e.store.me;
    REQUIRE(me != model::kNoUser);
    const int before = Log().count("dnd.teamInfo");
    script("dnd.teamInfo", R"([
        {"__delay":0.3,"ok":true,"users":{"UME":{"dnd_enabled":true}}},
        {"ok":true,"users":{"UME":{"dnd_enabled":false}}}])");
    e.be->pollDndForTest();
    REQUIRE(pumpUntil([&] { return Log().count("dnd.teamInfo") > before; }, 1000));
    CHECK(e.be->dndInFlightForTest());
    pumpFor(50);
    e.be->pollDndForTest();
    pumpFor(50);
    CHECK(Log().count("dnd.teamInfo") == before + 1);
    REQUIRE(pumpUntil([&] { return e.store.user(me).dnd; }, 2000));
    CHECK(!e.be->dndInFlightForTest());
    // The in-flight slot is free again after the answer.
    e.be->pollDndForTest();
    REQUIRE(pumpUntil([&] { return Log().count("dnd.teamInfo") > before + 1; }, 2000));
    REQUIRE(pumpUntil([&] { return !e.store.user(me).dnd; }, 2000));
}

TEST("slack features: an old dnd.teamInfo answer does not overwrite a local /dnd change") {
    if (!haveServer())
        return;
    Env e(
        R"({"dnd.teamInfo": {"ok": true, "users": {"UME": {"dnd_enabled": false}}},
            "dnd.setSnooze": {"ok": true}})",
        true, true, "10"
    );
    REQUIRE(e.connect());
    pumpFor(50);
    const model::UserRef me = e.store.me;
    REQUIRE(me != model::kNoUser);
    const int before = Log().count("dnd.teamInfo");
    script("dnd.teamInfo", R"([
        {"__delay":0.25,"ok":true,"users":{"UME":{"dnd_enabled":false}}}])");
    e.be->pollDndForTest();
    REQUIRE(pumpUntil([&] { return Log().count("dnd.teamInfo") > before; }, 1000));
    bool        done = false, ok = false;
    std::string err;
    e.be->setDndSnooze(30, [&](bool o, const std::string &er) {
        done = true;
        ok   = o;
        err  = er;
    });
    REQUIRE(pumpUntil([&] { return done; }, 1000));
    CHECK(ok);
    CHECK(e.store.user(me).dnd);
    pumpFor(400);
    CHECK(e.store.user(me).dnd);
}

TEST("slack features: a due reminder goes off once, with its preview; a week late is quiet") {
    if (!haveServer())
        return;
    const int64_t now = base::nowSecs();
    Env           e(
        str::concat(
            {R"({"saved.list": {"ok": true, "saved_items": [
        {"item_type": "message", "item_id": "C1", "ts": "1800000000.000100", "date_due": )",
             str::number(now - 1),
             R"(, "date_created": 1},
        {"item_type": "message", "item_id": "C1", "ts": "1800000000.000200", "date_due": )",
             str::number(now - 8 * 86400),
             R"(, "date_created": 1}]},
      "conversations.replies?ts=1800000000.000100": {"ok": true, "messages": [
        {"type": "message", "ts": "1800000000.000100", "user": "UMIRA", "text": "the report"}]}})"}
        )
    );
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(pumpUntil([&] { return !e.due.empty(); }, 5000));
    CHECK(e.due.size() == 1);
    CHECK(e.due[0].first == c && e.due[0].second == model::parseTs("1800000000.000100"));
    const model::Store::SavedItem *it = e.store.findSaved(c, e.due[0].second);
    REQUIRE(it);
    CHECK(it->fired);
    CHECK(it->previewed);
    CHECK_STR(it->text, "the report");
    // The week-late one is marked fired too, silently; nothing goes off again.
    const model::Store::SavedItem *late = e.store.findSaved(c, model::parseTs("1800000000.000200"));
    REQUIRE(late);
    CHECK(late->fired);
    pumpFor(100);
    CHECK(e.due.size() == 1);
}

TEST("slack features: the Threads entry — unread from the feed, read by markThreadRead") {
    if (!haveServer())
        return;
    Env e(R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 1, "threads": [
        {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME", "text": "root",
                      "last_read": "1800000000.000100"},
         "unread_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "reply",
                             "thread_ts": "1800000000.000100"}]}]}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.unreadThreads() == 1; }, 5000));
    // Reading the thread up to that reply clears it.
    e.be->markThreadRead(
        e.conv("C1"), model::parseTs("1800000000.000100"), model::parseTs("1800000001.000100")
    );
    CHECK(e.store.unreadThreads() == 0);
    // The server's "all clear" clears whatever is left.
    set(
        R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 0, "threads": []}})"
    );
    e.store.setUnreadThreads(0);
    pumpFor(300);
    CHECK(e.store.unreadThreads() == 0);
}

TEST("slack features: a lower feed read cursor relights an unread thread") {
    if (!haveServer())
        return;
    Env e;
    const Ts root = model::parseTs("1800000000.000100");
    const Ts high = model::parseTs("1800000002.000100");
    ctl("POST",
        "/_ctl/script",
        R"({"method": "subscriptions.thread.getView", "responses": [
          {"ok": true, "total_unread_replies": 0, "threads": [
            {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME",
                          "text": "root", "last_read": "1800000002.000100"},
             "latest_replies": []}]},
          {"ok": true, "total_unread_replies": 1, "threads": [
            {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME",
                          "text": "root", "last_read": "1800000000.000200"},
             "unread_replies": [{"ts": "1800000002.000100", "user": "UMIRA",
                                 "text": "late reply <@UME>",
                                 "thread_ts": "1800000000.000100"}]}]}]})");
    bool sawHigh = false, lateArrived = false;
    const auto obs = e.store.observe(model::Store::kAnyConv, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::ThreadRead && ch.thread == root && ch.ts == high)
            sawHigh = true;
        if (ch.kind == model::ChangeKind::Arrived && ch.ts == high)
            lateArrived = true;
    });
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(pumpUntil([&] { return sawHigh; }, 3000));
    CHECK(e.store.unreadThreads() == 0);
    const uint32_t unread0   = e.store.conversation(c).unread;
    const uint32_t mentions0 = e.store.conversation(c).mentions;
    // The other client's Mark unread: the feed returns a lower last_read and
    // the reply again as unread. The late reply past the rolled-back floor is
    // delivered as news, not treated as already read.
    REQUIRE(pumpUntil([&] { return e.store.unreadThreads() == 1; }, 4000));
    CHECK(e.store.unreadThreads(c) == 1);
    CHECK(lateArrived);
    CHECK(e.store.conversation(c).unread == unread0 + 1);
    CHECK(e.store.conversation(c).mentions == mentions0 + 1);
    e.store.unobserve(obs);
}

TEST("slack features: an old thread feed cannot clear a pending Mark unread") {
    if (!haveServer())
        return;
    Env e;
    ctl("POST",
        "/_ctl/script",
        R"({"method": "subscriptions.thread.getView", "responses": [
          {"ok": true, "total_unread_replies": 0, "__delay": 1.0,
           "threads": [{"root_msg": {"channel": "C1", "ts": "1800000000.000100",
                                     "user": "UME", "text": "root",
                                     "last_read": "1800000002.000100"},
                        "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                                            "text": "reply",
                                            "thread_ts": "1800000000.000100"},
                                           {"ts": "1800000002.000100", "user": "UMIRA",
                                            "text": "later",
                                            "thread_ts": "1800000000.000100"}]}]}]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") >= 1; }, 5000));
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    model::Message root;
    root.ts   = model::parseTs("1800000000.000100");
    root.user = e.store.me;
    root.text = "root";
    model::Message reply;
    reply.ts       = model::parseTs("1800000001.000100");
    reply.threadTs = root.ts;
    reply.user     = e.store.findUser("UMIRA");
    reply.text     = "reply";
    std::vector<model::Message> page;
    page.push_back(std::move(root));
    page.push_back(std::move(reply));
    e.store.addPage(c, std::move(page));
    REQUIRE(e.be->canMarkThreadUnread(c, root.ts));
    e.be->markThreadUnread(c, root.ts, reply.ts);
    CHECK(e.store.unreadThreads() == 1);
    pumpFor(1400); // the old feed answer lands after the mark
    CHECK(e.store.unreadThreads() == 1);
    // The server's cursor acknowledgement keeps the thread unread; a later
    // feed that says it was read elsewhere then clears it normally.
    ctl("POST",
        "/_ctl/script",
        R"({"method": "subscriptions.thread.getView", "responses": [
          {"ok": true, "total_unread_replies": 1, "threads": [
            {"root_msg": {"channel": "C1", "ts": "1800000000.000100",
                          "user": "UME", "text": "root",
                          "last_read": "1800000001.000099"},
             "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                                 "text": "reply",
                                 "thread_ts": "1800000000.000100"},
                                {"ts": "1800000002.000100", "user": "UMIRA",
                                 "text": "later",
                                 "thread_ts": "1800000000.000100"}]}]},
          {"ok": true, "total_unread_replies": 0, "__delay": 0.5, "threads": [
            {"root_msg": {"channel": "C1", "ts": "1800000000.000100",
                          "user": "UME", "text": "root",
                          "last_read": "1800000002.000100"},
             "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                                 "text": "reply",
                                 "thread_ts": "1800000000.000100"},
                                {"ts": "1800000002.000100", "user": "UMIRA",
                                 "text": "later",
                                 "thread_ts": "1800000000.000100"}]}]}]})");
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") >= 3; }, 5000));
    pumpFor(900);
    CHECK(e.store.unreadThreads() == 0); // acknowledged, then read elsewhere
}

TEST("slack features: a Mark unread guards only its own thread in a feed batch") {
    if (!haveServer())
        return;
    Env e;
    ctl("POST",
        "/_ctl/script",
        R"({"method": "subscriptions.thread.getView", "responses": [
          {"ok": true, "total_unread_replies": 0, "__delay": 1.0, "threads": [
            {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME",
                          "text": "root A", "last_read": "1800000002.000100"},
             "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                                 "text": "A reply", "thread_ts": "1800000000.000100"},
                                {"ts": "1800000002.000100", "user": "UMIRA",
                                 "text": "A later", "thread_ts": "1800000000.000100"}]},
            {"root_msg": {"channel": "C1", "ts": "1800000010.000100", "user": "UME",
                          "text": "root B", "last_read": "1800000012.000100"},
             "latest_replies": [{"ts": "1800000011.000100", "user": "UMIRA",
                                 "text": "B reply", "thread_ts": "1800000010.000100"},
                                {"ts": "1800000012.000100", "user": "UMIRA",
                                 "text": "B later", "thread_ts": "1800000010.000100"}]}]}]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") >= 1; }, 5000));
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    model::Message rootA;
    rootA.ts   = model::parseTs("1800000000.000100");
    rootA.user = e.store.me;
    rootA.text = "root A";
    model::Message replyA;
    replyA.ts       = model::parseTs("1800000001.000100");
    replyA.threadTs = rootA.ts;
    replyA.user     = e.store.findUser("UMIRA");
    replyA.text     = "A reply";
    std::vector<model::Message> page;
    page.push_back(std::move(rootA));
    page.push_back(std::move(replyA));
    e.store.addPage(c, std::move(page));
    const Ts rootATs = model::parseTs("1800000000.000100");
    const Ts replyATs = model::parseTs("1800000001.000100");
    REQUIRE(e.be->canMarkThreadUnread(c, rootATs));
    e.be->markThreadUnread(c, rootATs, replyATs);
    CHECK(e.store.unreadThreads() == 1);
    pumpFor(1400); // the feed requested before A's mark returns
    // A stays unread; B applies its server read cursor and is not held.
    CHECK(e.store.unreadThreads() == 1);
}

TEST("slack features: a pending Mark unread waits for write confirmation before a later cursor clears it") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    model::Message root;
    root.ts   = model::parseTs("1800000000.000100");
    root.user = e.store.me;
    root.text = "root";
    model::Message reply;
    reply.ts       = model::parseTs("1800000001.000100");
    reply.threadTs = root.ts;
    reply.user     = e.store.findUser("UMIRA");
    reply.text     = "reply";
    std::vector<model::Message> page;
    page.push_back(std::move(root));
    page.push_back(std::move(reply));
    e.store.addPage(c, std::move(page));
    const Ts rootTs  = model::parseTs("1800000000.000100");
    const Ts replyTs = model::parseTs("1800000001.000100");
    REQUIRE(e.be->canMarkThreadUnread(c, rootTs));
    // Delay the write acknowledgement, and have the feed report a cursor
    // beyond the mark target before that acknowledgement.
    ctl("POST",
        "/_ctl/script",
        R"({"method": "subscriptions.thread.mark",
            "responses": [{"ok": true, "__delay": 0.6}]})");
    set(R"({"subscriptions.thread.getView": {
        "ok": true, "total_unread_replies": 0,
        "threads": [{"root_msg": {"channel": "C1", "ts": "1800000000.000100",
                                  "user": "UME", "text": "root",
                                  "last_read": "1800000002.000100"},
                     "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                                         "text": "reply",
                                         "thread_ts": "1800000000.000100"},
                                        {"ts": "1800000002.000100", "user": "UMIRA",
                                         "text": "later",
                                         "thread_ts": "1800000000.000100"}]}]}})");
    e.be->markThreadUnread(c, rootTs, replyTs);
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.mark") >= 1; }, 3000));
    pumpFor(250); // the feed can answer while the write acknowledgement waits
    CHECK(e.store.unreadThreads() == 1);
    // Once the write lands, a later feed cursor is authoritative.
    REQUIRE(pumpUntil([&] { return e.store.unreadThreads() == 0; }, 4000));
}

TEST("slack features: the Threads feed caches thread-only messages for message actions") {
    if (!haveServer())
        return;
    Env e(R"({
      "subscriptions.thread.getView": {"ok": true, "total_unread_replies": 1, "threads": [
        {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME", "text": "root",
                      "reply_count": 1, "latest_reply": "1800000001.000100",
                      "thread_ts": "1800000000.000100", "reply_users": ["UMIRA"],
                      "last_read": "1800000000.000100"},
         "unread_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "reply",
                             "thread_ts": "1800000000.000100"}]}]},
      "reactions.add": {"ok": true},
      "pins.add": {"ok": true}
    })");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.unreadThreads() == 1; }, 5000));

    const ConvRef c = e.conv("C1");
    REQUIRE(c != kNoConv);
    const size_t historySize  = e.store.conversation(c).messages.size();
    const Ts     channelLatest = e.store.conversation(c).latest;
    const int    unreadThreads = e.store.unreadThreads();
    const Ts     root          = model::parseTs("1800000000.000100");
    const Ts     reply         = model::parseTs("1800000001.000100");

    bool called = false, ok = false;
    model::Backend::ThreadsView page;
    e.be->loadThreadsView({}, [&](bool success, model::Backend::ThreadsView result) {
        called = true;
        ok = success;
        page = std::move(result);
    });
    REQUIRE(pumpUntil([&] { return called; }, 5000));
    REQUIRE(ok);
    REQUIRE(page.threads.size() == 1);

    // A feed snapshot belongs to its thread cache, never the channel timeline.
    CHECK(e.store.indexOf(c, root) == SIZE_MAX);
    CHECK(e.store.findMessage(c, root) != nullptr);
    CHECK(e.store.indexOf(c, reply, root) != SIZE_MAX);
    CHECK(e.store.findMessage(c, reply) != nullptr);
    CHECK(e.store.replies(c, root) && e.store.replies(c, root)->size() == 1);
    CHECK(e.store.conversation(c).messages.size() == historySize);
    CHECK(e.store.conversation(c).latest == channelLatest);
    CHECK(e.store.unreadThreads() == unreadThreads);

    // These paths previously returned early because the feed messages were
    // not in Store. They now use the same canonical message state as a thread.
    e.be->react(c, reply, "thumbsup", true);
    e.be->setPinned(c, reply, true);
    REQUIRE(pumpUntil(
        [&] { return count("reactions.add") == 1 && count("pins.add") == 1; }, 5000
    ));
    const model::Message *cached = e.store.findMessage(c, reply);
    REQUIRE(cached != nullptr);
    CHECK(cached->pinned);
    REQUIRE(!cached->reactions.empty());
    CHECK(e.store.reactedByMe(cached->reactions.front()));
}

TEST("permalinks: a Threads snapshot keeps old broadcasts behind the channel boundary") {
    if (!haveServer())
        return;
    Env e(R"({
        "conversations.history?channel=C1":{"ok":true,"has_more":true,"messages":[
            {"ts":"1700000200.000000","user":"UME","text":"Head"}]},
        "subscriptions.thread.getView":{"ok":true,"threads":[{
            "root_msg":{"channel":"C1","ts":"1700000002.000000","user":"UME",
                        "text":"Parent","last_read":"1700000101.000000"},
            "latest_replies":[
                {"ts":"1700000100.000000","user":"UMIRA","text":"Partial reference",
                 "thread_ts":"1700000002.000000"},
                {"ts":"1700000101.000000","user":"UMIRA","text":"Explicit reference",
                 "thread_ts":"1700000002.000000","subtype":"thread_broadcast"}]}]}
    })");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c));
    const Ts root = model::parseTs("1700000002.000000");
    model::Message known;
    known.ts               = model::parseTs("1700000100.000000");
    known.threadTs         = root;
    known.extras().subtype = "thread_broadcast";
    std::vector<model::Message> replies;
    replies.push_back(std::move(known));
    e.store.addPage(c, std::move(replies), model::Store::PageSource::ThreadReplies);
    bool loaded = false;
    e.be->loadThreadsView({}, [&](bool ok, model::Backend::ThreadsView page) {
        loaded = ok && page.threads.size() == 1;
    });
    REQUIRE(pumpUntil([&] { return loaded; }));
    const auto timeline = e.store.threadTimeline(c, root);
    REQUIRE(timeline.size() == 2);
    CHECK(timeline.front()->isBroadcast() && timeline.back()->isBroadcast());
    CHECK(e.store.conversation(c).messages.front().ts == model::parseTs("1700000200.000000"));
}

TEST("slack features: Mark all as read reads every thread the Threads entry counts") {
    if (!haveServer())
        return;
    Env e(R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 1, "threads": [
        {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME", "text": "root",
                      "last_read": "1800000000.000100"},
         "unread_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "reply",
                             "thread_ts": "1800000000.000100"}]}]}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.unreadThreads() == 1; }, 5000));
    bool done = false, ok = false;
    e.be->markAllThreadsRead([&](bool o) {
        done = true;
        ok   = o;
    });
    CHECK(done && ok);
    CHECK(e.store.unreadThreads() == 0);
    // Up to its newest reply, on Slack too.
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.mark") == 1; }, 3000));
    CHECK_STR(Log().get("subscriptions.thread.mark")["form"]["ts"].str(), "1800000001.000100");
    // The feed, not yet told, doesn't bring it back.
    pumpFor(300);
    CHECK(e.store.unreadThreads() == 0);
}

TEST("slack features: on Grid the thread feed refused without team_id goes again with it") {
    if (!haveServer())
        return;
    // Issue #118: a Grid session token may resolve in the org.
    Env e(R"({"auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
                            "enterprise_id": "E1", "url": "https://lumen.slack.com/"},
              "subscriptions.thread.getView": {"ok": false, "error": "enterprise_is_restricted"},
              "subscriptions.thread.getView?team_id=T1": {"ok": true, "total_unread_replies": 0,
                "threads": [{"root_msg": {"channel": "C1", "ts": "1800000000.000100",
                                          "user": "UME", "text": "root"},
                             "latest_replies": []}]}})");
    REQUIRE(e.connect());
    // The poll's refusal and the page's may cross: neither gives up on it.
    for (int i = 0; i < 2; ++i) {
        bool                        called = false, ok = false;
        model::Backend::ThreadsView page;
        e.be->loadThreadsView({}, [&](bool o, model::Backend::ThreadsView p) {
            called = true;
            ok     = o;
            page   = std::move(p);
        });
        REQUIRE(pumpUntil([&] { return called; }, 5000));
        CHECK(ok);
        CHECK(page.threads.size() == 1);
        pumpFor(300); // a poll tick in between
    }
    // The read cursor goes with team_id too.
    e.be->markThreadRead(
        e.conv("C1"), model::parseTs("1800000000.000100"), model::parseTs("1800000000.000100")
    );
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.mark") == 1; }, 3000));
    CHECK_STR(Log().get("subscriptions.thread.mark")["form"]["team_id"].str(), "T1");
}

TEST("slack features: a thread feed refused in both forms reports Slack's code") {
    if (!haveServer())
        return;
    Env e(R"({"subscriptions.thread.getView": {"ok": false, "error": "not_allowed_token_type"},
              "subscriptions.thread.getTimestamps": {"ok": false, "error": "unknown_method"}})");
    REQUIRE(e.connect());
    for (int i = 0; i < 2; ++i) { // the second answers from the latch
        bool                        called = false, ok = true;
        model::Backend::ThreadsView page;
        e.be->loadThreadsView({}, [&](bool o, model::Backend::ThreadsView p) {
            called = true;
            ok     = o;
            page   = std::move(p);
        });
        REQUIRE(pumpUntil([&] { return called; }, 5000));
        CHECK(!ok);
        CHECK_STR(page.error, "unknown_method");
    }
    // Off Grid neither goes with team_id.
    const Log log;
    for (const char *m : {"subscriptions.thread.getView", "subscriptions.thread.getTimestamps"})
        for (int i = 0; i < log.count(m); ++i)
            CHECK(!log.get(m, i)["form"].has("team_id"));
}

// Issue #118: where getView is refused, the web client's getTimestamps
// lists the threads and conversations.replies fills each card.
TEST("slack features: the Threads page falls back to getTimestamps where getView is refused") {
    if (!haveServer())
        return;
    Env e(R"({"subscriptions.thread.getView": {"ok": false, "error": "unknown_method"},
      "subscriptions.thread.getTimestamps": {"ok": true, "subscriptions": [
        {"latest": "1800000002.000100", "last_read": "1800000001.000100", "channel_id": "C1",
         "date_created": 1800000000, "timestamp": "1800000000.000100", "priority": false},
        {"latest": "1800000101.000100", "last_read": "1800000101.000100", "channel_id": "C1",
         "date_created": 1800000100, "timestamp": "1800000100.000100", "priority": false},
        {"latest": "1800000201.000100", "last_read": "1800000200.000100", "channel_id": "CGONE",
         "date_created": 1800000200, "timestamp": "1800000200.000100", "priority": false}],
        "response_metadata": {"next_cursor": "bmV4dA=="}},
      "conversations.replies?ts=1800000000.000100": {"ok": true, "messages": [
        {"ts": "1800000000.000100", "user": "UME", "text": "root one", "reply_count": 2,
         "latest_reply": "1800000002.000100", "thread_ts": "1800000000.000100"},
        {"ts": "1800000002.000100", "user": "UMIRA", "text": "unread reply",
         "thread_ts": "1800000000.000100"}]},
      "conversations.replies?ts=1800000100.000100": [
        {"ok": true, "messages": [{"ts": "1800000101.000100", "user": "UMIRA",
                                   "text": "last reply", "thread_ts": "1800000100.000100"}]},
        {"ok": true, "messages": [{"ts": "1800000100.000100", "user": "UME", "text": "root two",
                                   "reply_count": 1, "thread_ts": "1800000100.000100"}]}]})");
    REQUIRE(e.connect());
    bool                        called = false, ok = false;
    model::Backend::ThreadsView page;
    e.be->loadThreadsView({}, [&](bool o, model::Backend::ThreadsView p) {
        called = true;
        ok     = o;
        page   = std::move(p);
    });
    REQUIRE(pumpUntil([&] { return called; }, 5000));
    REQUIRE(ok);
    // In the feed's order; the thread of a conversation we don't have is left out.
    REQUIRE(page.threads.size() == 2);
    CHECK_STR(page.threads[0].root.text, "root one");
    CHECK(page.threads[0].lastRead == model::parseTs("1800000001.000100"));
    REQUIRE(page.threads[0].latestReplies.size() == 1);
    CHECK_STR(page.threads[0].latestReplies[0].text, "unread reply");
    // A root the answer left out is asked for alone.
    CHECK_STR(page.threads[1].root.text, "root two");
    REQUIRE(page.threads[1].latestReplies.size() == 1);
    CHECK_STR(page.threads[1].latestReplies[0].text, "last reply");
    CHECK(page.hasMore);
    CHECK_STR(page.nextCursor, "bmV4dA==");
    // Both feed implementations cache roots and replies outside channel history.
    const ConvRef cachedConv = e.conv("C1");
    const Ts rootOne = model::parseTs("1800000000.000100");
    const Ts replyOne = model::parseTs("1800000002.000100");
    const Ts rootTwo = model::parseTs("1800000100.000100");
    const Ts replyTwo = model::parseTs("1800000101.000100");
    CHECK(e.store.indexOf(cachedConv, rootOne) == SIZE_MAX);
    CHECK(e.store.findMessage(cachedConv, rootOne) != nullptr);
    CHECK(e.store.indexOf(cachedConv, replyOne, rootOne) != SIZE_MAX);
    CHECK(e.store.findMessage(cachedConv, rootTwo) != nullptr);
    CHECK(e.store.indexOf(cachedConv, replyTwo, rootTwo) != SIZE_MAX);
    CHECK(e.store.conversation(cachedConv).messages.empty());
    // Unread: the replies past my read cursor; read: the newest one.
    const Log log;
    for (int i = 0; i < log.count("conversations.replies"); ++i) {
        const json::Value f = log.get("conversations.replies", i)["form"];
        if (f["ts"].str() == "1800000000.000100") {
            CHECK_STR(f["oldest"].str(), "1800000001.000100");
            CHECK_STR(f["inclusive"].str(), "0");
        } else if (f["ts"].str() == "1800000100.000100" && f.has("oldest")) {
            CHECK_STR(f["oldest"].str(), "1800000101.000100");
            CHECK_STR(f["inclusive"].str(), "1");
        }
    }
    CHECK_STR(
        log.get("subscriptions.thread.getTimestamps")["form"]["mode"].str(), "all_subscriptions"
    );
    // From now on the page goes straight to getTimestamps, the cursor with it.
    const int views = count("subscriptions.thread.getView");
    called          = false;
    e.be->loadThreadsView(page.nextCursor, [&](bool o, model::Backend::ThreadsView) {
        called = true;
        ok     = o;
    });
    REQUIRE(pumpUntil([&] { return called; }, 5000));
    CHECK(ok);
    CHECK(count("subscriptions.thread.getView") == views);
    bool      sawCursor = false;
    const Log after;
    for (int i = 0; i < after.count("subscriptions.thread.getTimestamps"); ++i)
        sawCursor |= after.get("subscriptions.thread.getTimestamps", i)["form"]["cursor"].str() ==
                     "bmV4dA==";
    CHECK(sawCursor);
}

TEST("slack features: a followed thread's reply notifies through the getTimestamps feed") {
    if (!haveServer())
        return;
    // The first round primes; the second moves the thread's latest, and only
    // then are its replies asked for.
    Env e(R"({"subscriptions.thread.getView": {"ok": false, "error": "unknown_method"},
      "subscriptions.thread.getTimestamps": [
        {"ok": true, "subscriptions": [
          {"latest": "1800000001.000100", "last_read": "1800000001.000100", "channel_id": "C1",
           "timestamp": "1800000000.000100"}]},
        {"ok": true, "subscriptions": [
          {"latest": "1800000002.000100", "last_read": "1800000001.000100", "channel_id": "C1",
           "timestamp": "1800000000.000100"}]}],
      "conversations.replies?ts=1800000000.000100": {"ok": true, "messages": [
        {"ts": "1800000000.000100", "user": "UME", "text": "root", "thread_ts": "1800000000.000100"},
        {"ts": "1800000002.000100", "user": "UMIRA", "text": "new one",
         "thread_ts": "1800000000.000100"}]}})");
    std::vector<std::string> arrived;
    const auto obs = e.store.observe(model::Store::kAnyConv, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::Arrived && e.store.arrived())
            arrived.push_back(e.store.arrived()->text);
    });
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return !arrived.empty(); }, 5000));
    CHECK_STR(arrived[0], "new one");
    pumpFor(500); // more rounds of the same feed bring nothing more
    CHECK(arrived.size() == 1);
    CHECK(e.be->threadFollowed(e.conv("C1"), model::parseTs("1800000000.000100")));
    CHECK(e.store.unreadThreads() == 1);
    CHECK_STR(Log().get("conversations.replies")["form"]["oldest"].str(), "1800000001.000100");
    e.store.unobserve(obs);
}

TEST("slack features: server-read thread replies are not re-announced after a feed poll") {
    if (!haveServer())
        return;
    Env e(R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 0,
      "threads": [{"root_msg": {"channel": "C1", "ts": "1800000000.000100",
          "user": "UME", "text": "root", "last_read": "1800000001.000100"},
        "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                            "text": "earlier reply"}]}]}})");
    std::vector<std::string> arrived;
    const auto obs = e.store.observe(model::Store::kAnyConv, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::Arrived && e.store.arrived())
            arrived.push_back(e.store.arrived()->text);
    });
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") > 0; }, 5000));

    // A second client reads a new reply while our local feed baseline is
    // still at the first reply. Updating the unread badge is not sufficient:
    // the notification baseline must also honor the server's read cursor.
    set(R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 0,
      "threads": [{"root_msg": {"channel": "C1", "ts": "1800000000.000100",
          "user": "UME", "text": "root", "last_read": "1800000002.000100"},
        "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                            "text": "earlier reply"},
                           {"ts": "1800000002.000100", "user": "UMIRA",
                            "text": "read on another client"}]}]}})");
    const int firstPoll = count("subscriptions.thread.getView");
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") > firstPoll; }, 5000));
    pumpFor(200);
    CHECK(arrived.empty());
    CHECK(e.store.unreadThreads() == 0);

    // A genuinely new reply after that cursor must still reach listeners.
    set(R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 1,
      "threads": [{"root_msg": {"channel": "C1", "ts": "1800000000.000100",
          "user": "UME", "text": "root", "last_read": "1800000002.000100"},
        "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                            "text": "earlier reply"},
                           {"ts": "1800000002.000100", "user": "UMIRA",
                            "text": "read on another client"},
                           {"ts": "1800000003.000100", "user": "UMIRA",
                            "text": "new unread reply"}]}]}})");
    REQUIRE(pumpUntil([&] { return !arrived.empty(); }, 5000));
    REQUIRE(arrived.size() == 1);
    CHECK_STR(arrived[0], "new unread reply");
    CHECK(e.store.unreadThreads() == 1);
    e.store.unobserve(obs);
}

TEST("slack features: a feed read advances the thread floor for a late reply") {
    if (!haveServer())
        return;
    Env e(R"({
      "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1800000000.000100", "user": "UME", "text": "root",
         "thread_ts": "1800000000.000100", "reply_count": 2,
         "latest_reply": "1800000002.000100"}]},
      "conversations.replies?ts=1800000000.000100": {"ok": true, "messages": [
        {"ts": "1800000000.000100", "user": "UME", "text": "root",
         "thread_ts": "1800000000.000100", "reply_count": 2,
         "latest_reply": "1800000002.000100"},
        {"ts": "1800000001.000100", "user": "UMIRA", "text": "one",
         "thread_ts": "1800000000.000100"},
        {"ts": "1800000002.000100", "user": "UMIRA", "text": "read elsewhere <@UME>",
         "thread_ts": "1800000000.000100"}]}
    })");
    ctl("POST",
        "/_ctl/script",
        R"({"method": "subscriptions.thread.getView", "responses": [
          {"ok": true, "total_unread_replies": 1, "threads": [
            {"root_msg": {"channel": "C1", "ts": "1800000000.000100",
                          "user": "UME", "text": "root",
                          "last_read": "1800000000.000100"},
             "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                                 "text": "one",
                                 "thread_ts": "1800000000.000100"}]}]},
          {"ok": true, "total_unread_replies": 0, "threads": [
            {"root_msg": {"channel": "C1", "ts": "1800000000.000100",
                          "user": "UME", "text": "root",
                          "last_read": "1800000002.000100"},
             "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA",
                                 "text": "one",
                                 "thread_ts": "1800000000.000100"},
                                {"ts": "1800000002.000100", "user": "UMIRA",
                                 "text": "read elsewhere <@UME>",
                                 "thread_ts": "1800000000.000100"}]}]}]})");
    REQUIRE(e.connect());
    const ConvRef c    = e.conv("C1");
    REQUIRE(c != kNoConv);
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") >= 2; }, 5000));
    pumpFor(250);
    REQUIRE(e.store.unreadThreads() == 0);
    const Ts root       = model::parseTs("1800000000.000100");
    const Ts one        = model::parseTs("1800000001.000100");
    const Ts remoteRead = model::parseTs("1800000002.000100");
    const Ts newer      = model::parseTs("1800000003.000100");
    const auto mira     = e.store.findUser("UMIRA");
    model::Message rootMsg;
    rootMsg.ts       = root;
    rootMsg.threadTs = root;
    rootMsg.user     = e.store.findUser("UME");
    rootMsg.text     = "root";
    std::vector<model::Message> page;
    page.push_back(std::move(rootMsg));
    e.store.addPage(c, std::move(page));
    model::Message oneMsg;
    oneMsg.ts       = one;
    oneMsg.threadTs = root;
    oneMsg.user     = mira;
    oneMsg.text     = "one";
    e.store.addMessage(c, std::move(oneMsg));
    REQUIRE(e.store.replies(c, root) != nullptr);
    const int repliesBefore = count("conversations.replies");
    e.be->setActiveConversation(c, root);
    // The open thread's live catch-up sees the remotely read reply at
    // 1800000002.000100. It must not add channel unread/mentions.
    REQUIRE(pumpUntil([&] {
        return count("conversations.replies") > repliesBefore &&
               e.store.findMessage(c, remoteRead) != nullptr;
    }, 5000));
    pumpFor(100);
    CHECK(e.store.conversation(c).unread == 0);
    CHECK(e.store.conversation(c).mentions == 0);
    CHECK(e.store.unreadThreads() == 0);
    CHECK(e.store.findMessage(c, root)->replyCount == 2);
    // A reply past the feed's floor is new news and counts.
    set(R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 1,
      "threads": [{"root_msg": {"channel": "C1", "ts": "1800000000.000100",
          "user": "UME", "text": "root", "last_read": "1800000002.000100"},
        "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "one",
                            "thread_ts": "1800000000.000100"},
                           {"ts": "1800000002.000100", "user": "UMIRA",
                            "text": "read elsewhere <@UME>",
                            "thread_ts": "1800000000.000100"},
                           {"ts": "1800000003.000100", "user": "UMIRA",
                            "text": "truly new <@UME>",
                            "thread_ts": "1800000000.000100"}]}]}})");
    REQUIRE(pumpUntil([&] { return e.store.conversation(c).unread == 1; }, 5000));
    CHECK(e.store.conversation(c).mentions == 1);
    CHECK(e.store.unreadThreads() == 1);
    CHECK(e.store.findMessage(c, newer) != nullptr);
}

TEST("slack features: a followed thread's reply notifies even when the thread isn't loaded") {
    if (!haveServer())
        return;
    // The first feed page primes; the second brings a new reply.
    Env e(
        R"({"subscriptions.thread.getView": [
        {"ok": true, "total_unread_replies": 0, "threads": [
          {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME", "text": "root"},
           "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "old"}]}]},
        {"ok": true, "total_unread_replies": 1, "threads": [
          {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME", "text": "root",
                        "last_read": "1800000001.000100"},
           "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "old"},
                              {"ts": "1800000002.000100", "user": "UMIRA", "text": "new one"}]}]}]})"
    );
    std::vector<std::string> arrived;
    const auto obs = e.store.observe(model::Store::kAnyConv, [&](const model::Change &ch) {
        if (ch.kind == model::ChangeKind::Arrived && e.store.arrived())
            arrived.push_back(e.store.arrived()->text);
    });
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return !arrived.empty(); }, 5000));
    CHECK_STR(arrived[0], "new one");
    CHECK(arrived.size() == 1);
    CHECK(e.be->threadFollowed(e.conv("C1"), model::parseTs("1800000000.000100")));
    e.store.unobserve(obs);
}

TEST("slack features: a thread unfollowed on another client is unfollowed here") {
    if (!haveServer())
        return;
    // My thread, followed; then the feed says subscribed: false.
    Env e(
        R"({"subscriptions.thread.getView": [
        {"ok": true, "total_unread_replies": 0, "threads": [
          {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME", "text": "root"},
           "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "old"}]}]},
        {"ok": true, "total_unread_replies": 1, "threads": [
          {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UME", "text": "root",
                        "subscribed": false, "last_read": "1800000001.000100"},
           "latest_replies": [{"ts": "1800000002.000100", "user": "UMIRA", "text": "new one"}]}]}],
        "conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
          {"type": "message", "ts": "1800000000.000100", "user": "UME", "text": "root",
           "thread_ts": "1800000000.000100", "reply_count": 2}]}})"
    );
    REQUIRE(e.connect());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000100");
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") >= 3; }, 5000));
    CHECK(!e.be->threadFollowed(c, root));
    CHECK(e.store.unreadThreads() == 0);
    // Its root loaded (mine): still not followed, though I started it.
    REQUIRE(e.history(c));
    REQUIRE(e.store.findMessage(c, root));
    CHECK(!e.be->threadFollowed(c, root));
}

TEST("slack features: my follow change holds against a feed poll sent before Slack took it") {
    if (!haveServer())
        return;
    // The feed keeps showing the thread as followed, with an unread reply;
    // the remove is slow.
    Env e(R"({"subscriptions.thread.getView": {"ok": true, "total_unread_replies": 1, "threads": [
          {"root_msg": {"channel": "C1", "ts": "1800000000.000100", "user": "UMIRA", "text": "root",
                        "last_read": "1800000000.000100"},
           "latest_replies": [{"ts": "1800000001.000100", "user": "UMIRA", "text": "reply"}]}]},
          "subscriptions.thread.remove": {"ok": true, "__delay": 1.0}})");
    REQUIRE(e.connect());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1800000000.000100");
    REQUIRE(pumpUntil([&] { return e.store.unreadThreads() == 1; }, 5000));
    CHECK(e.be->threadFollowed(c, root)); // the feed is the subscription list
    e.be->setThreadFollowed(c, root, false);
    CHECK(!e.be->threadFollowed(c, root));
    CHECK(e.store.unreadThreads() == 0); // the Threads entry lets go at once
    // Feed polls while the remove is out don't bring it back.
    const int polls = count("subscriptions.thread.getView");
    REQUIRE(pumpUntil([&] { return count("subscriptions.thread.getView") >= polls + 2; }, 5000));
    CHECK(count("subscriptions.thread.remove") == 1);
    CHECK(!e.be->threadFollowed(c, root));
    CHECK(e.store.unreadThreads() == 0);
    // Once Slack took it, the feed rules again (here it still lists it).
    REQUIRE(pumpUntil([&] { return e.be->threadFollowed(c, root); }, 5000));
}

TEST("slack features: banners — rate limits (throttled) and failed sends in words") {
    if (!haveServer())
        return;
    Env e(R"({"chat.postMessage?channel=C1": {"ok": false, "error": "is_archived"},
              "emoji.list": [{"ok": false, "error": "ratelimited", "__status": 429,
                              "__headers": {"Retry-After": "1"}},
                             {"ok": true, "emoji": {}}]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] {
        for (const std::string &m : e.errors)
            if (m.find("rate-limiting") != std::string::npos)
                return true;
        return false;
    }));
    CHECK(e.errors.back().find("(emoji.list)") != std::string::npos);
    CHECK(e.errors.back().find("1 second") != std::string::npos);
    e.errors.clear();
    e.be->send(e.conv("C1"), "hello", 0, nullptr);
    REQUIRE(pumpUntil([&] { return !e.errors.empty(); }));
    CHECK_STR(e.errors.back(), "Couldn't send message: This conversation is archived.");
    REQUIRE(e.store.conversation(e.conv("C1")).messages.size() == 1);
    CHECK(e.store.conversation(e.conv("C1")).messages.back().delivery ==
          model::DeliveryState::Failed); // the user's text remains recoverable
}

TEST("slack features: a throttled users.list page waits unseen; earlier pages show at once") {
    if (!haveServer())
        return;
    Env        e(R"({"users.list": {"ok": true, "members": [
                 {"id": "UME", "name": "me", "profile": {"real_name": "Me Myself"}},
                 {"id": "UMIRA", "name": "mira", "profile": {"real_name": "Mira Okafor"}}],
               "response_metadata": {"next_cursor": "p2"}},
              "users.list?cursor=p2": [
                 {"ok": false, "error": "ratelimited", "__status": 429,
                  "__headers": {"Retry-After": "30"}},
                 {"ok": true, "members": [
                    {"id": "UJONAS", "name": "jonas", "profile": {"display_name": "Jonas"}}],
                  "response_metadata": {"next_cursor": ""}}]})");
    const auto named = [&](const char *id) {
        const model::UserRef r = e.store.findUser(id);
        return r != model::kNoUser && !e.store.user(r).placeholder;
    };
    // Page one is in while page two waits out its Retry-After (connect
    // settles only once the whole list is).
    bool settled = false;
    e.be->connect([&](bool, const std::string &) { settled = true; });
    REQUIRE(pumpUntil([&] { return named("UMIRA"); }, 3000));
    CHECK_FALSE(named("UJONAS"));
    REQUIRE(pumpUntil([&] { return settled && !e.be->connecting(); }, 5000));
    CHECK(named("UJONAS"));
    CHECK_STR(e.store.user(e.store.findUser("UJONAS")).displayName, "Jonas");
    for (const std::string &m : e.errors)
        CHECK(m.find("rate-limiting") == std::string::npos);
}

TEST("slack features: mentioned channels and user groups resolve; dead ids persist") {
    if (!haveServer())
        return;
    cache::WorkspaceCache::remove(app(), "slack:T1");
    {
        Env e(
            R"({"conversations.info?channel=C77": {"ok": true, "channel": {"id": "C77", "name": "secret"}},
                  "conversations.info?channel=C88": {"ok": false, "error": "channel_not_found"}})"
        );
        e.be->openCache(cache::WorkspaceCache::dirFor(app(), "slack:T1"));
        REQUIRE(e.connect());
        e.be->resolveChannel("C77");
        e.be->resolveChannel("C77"); // one lookup in flight
        e.be->resolveChannel("C88");
        REQUIRE(pumpUntil([&] {
            return e.store.channelName("C77") && e.store.channelName("C88");
        }));
        CHECK_STR(*e.store.channelName("C77"), "secret");
        CHECK(e.store.channelName("C88")->empty());
        CHECK(count("conversations.info") == 2);
        // Every group with its handle; mine among them.
        REQUIRE(pumpUntil([&] { return e.store.findUsergroup("S2") != nullptr; }));
        CHECK_STR(e.store.findUsergroup("S1")->handle, "design");
        CHECK(e.store.myGroups.size() == 1 && e.store.myGroups[0] == "S1");
        e.be->markDead("CDEAD");
        CHECK(e.be->isDead("CDEAD"));
    }
    // A restart: the dead id and the groups come back from the cache.
    Env again({}, true, false);
    again.be->openCache(cache::WorkspaceCache::dirFor(app(), "slack:T1"));
    CHECK(again.be->isDead("CDEAD"));
    REQUIRE(again.store.findUsergroup("S2"));
    CHECK_STR(again.store.findUsergroup("S2")->name, "Ops");
    again.be.reset();
    cache::WorkspaceCache::remove(app(), "slack:T1");
}

TEST("slack features: custom sidebar sections — the list, moves, create, a refused edit") {
    if (!haveServer())
        return;
    // Listed out of order: the chain (next_channel_section_id) decides.
    Env e(
        R"({"users.channelSections.list": {"ok": true, "channel_sections": [
        {"channel_section_id": "L2", "type": "standard", "name": "Later", "emoji": "",
         "next_channel_section_id": "LCH", "channel_ids_page": {"channel_ids": [], "count": 0}},
        {"channel_section_id": "LCH", "type": "channels", "name": "Channels",
         "next_channel_section_id": null, "channel_ids_page": {"channel_ids": [], "count": 0}},
        {"channel_section_id": "L1", "type": "standard", "name": "Projects", "emoji": "rocket",
         "next_channel_section_id": "L2",
         "channel_ids_page": {"channel_ids": ["C1", "D1"], "count": 2}},
        {"channel_section_id": "LST", "type": "stars", "name": "",
         "next_channel_section_id": "L1", "channel_ids_page": {"channel_ids": [], "count": 0}}]}})"
    );
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.sections().size() == 2; }));
    CHECK(e.store.sectionsComplete()); // the whole list: a section not in it is gone
    CHECK(e.be->capabilities().customSections);
    CHECK_STR(e.store.sections()[0].name, "Projects");
    CHECK_STR(e.store.sections()[0].emoji, "rocket");
    CHECK_STR(e.store.sections()[1].id, "L2");
    REQUIRE(e.store.sections()[0].convs.size() == 2);
    CHECK_STR(e.store.sections()[0].convs[1], "D1");

    // Renamed or moved, a section goes through users.channelSections.set:
    // name and emoji always (Slack clears what is left out), its place only
    // when it moves.
    const int listed = count("users.channelSections.list");
    e.be->updateSection("L1", "Work", "fire");
    CHECK_STR(e.store.sections()[0].name, "Work"); // at once
    e.be->moveSection("L2", -1);
    REQUIRE(pumpUntil([] { return count("users.channelSections.set") == 2; }));
    {
        // Both are in flight at once: the log order is the arrival order.
        const Log   sets;
        json::Value r = sets.get("users.channelSections.set", 0)["form"];
        json::Value m = sets.get("users.channelSections.set", 1)["form"];
        // The backend issues these independent requests asynchronously; the
        // fake server may receive the move before the rename.
        if (r["channel_section_id"].str() != "L1") std::swap(r, m);
        CHECK_STR(std::string(r["channel_section_id"].str()), "L1");
        CHECK_STR(std::string(r["name"].str()), "Work");
        CHECK_STR(std::string(r["emoji"].str()), "fire");
        CHECK_FALSE(r.has("next_channel_section_id")); // invalid_arguments on a rename
        CHECK_STR(std::string(m["channel_section_id"].str()), "L2");
        CHECK_STR(std::string(m["name"].str()), "Later");
        CHECK(m.has("emoji") && m["emoji"].str().empty());
        CHECK_STR(std::string(m["next_channel_section_id"].str()), "L1");
        CHECK(sets.count("users.channelSections.update") == 0);
    }
    // Then Slack's list sets the chain right.
    REQUIRE(pumpUntil([&] { return count("users.channelSections.list") > listed; }));
    pumpFor(100);

    // Out of its section, the channel goes back to Slack's Channels section.
    e.be->moveToSection(e.conv("C1"), {});
    CHECK(e.store.sectionOf("C1") == nullptr); // at once
    REQUIRE(pumpUntil([] { return count("users.channelSections.channels.bulkUpdate") == 1; }));
    const Log   moved;
    json::Value f = moved.get("users.channelSections.channels.bulkUpdate")["form"];
    CHECK_STR(
        std::string(f["insert"].str()), R"([{"channel_section_id":"LCH","channel_ids":["C1"]}])"
    );
    CHECK_STR(
        std::string(f["remove"].str()), R"([{"channel_section_id":"L1","channel_ids":["C1"]}])"
    );

    // A new section shows once Slack names it, with its first conversation.
    ctl("POST",
        "/_ctl/script",
        R"({"method": "users.channelSections.create",
            "responses": [{"ok": true, "channel_section_id": "L9"}]})");
    e.be->createSection("Ops", "", e.conv("C1"));
    REQUIRE(pumpUntil([&] { return e.store.sectionOf("C1") != nullptr; }));
    CHECK_STR(e.store.sections()[0].id, "L9");
    {
        // Slack returns invalid_arguments if the emoji field is omitted,
        // even when a section is created without an icon.
        // Value borrows its Document: keep the log alive while checking
        // fields, including the empty string which Slack requires.
        const Log         log;
        const json::Value form = log.get("users.channelSections.create")["form"];
        CHECK_STR(std::string(form["name"].str()), "Ops");
        CHECK(form.has("emoji"));
        CHECK_STR(std::string(form["emoji"].str()), "");
    }

    // Refused: the banner says so, and Slack's list puts it back.
    ctl("POST",
        "/_ctl/script",
        R"({"method": "users.channelSections.delete",
            "responses": [{"ok": false, "error": "section_not_found"}]})");
    const int lists = count("users.channelSections.list");
    e.be->deleteSection("L2");
    CHECK(e.store.findSection("L2") == nullptr);
    REQUIRE(pumpUntil([&] { return count("users.channelSections.list") > lists; }));
    REQUIRE(pumpUntil([&] { return e.store.findSection("L2") != nullptr; }));
    REQUIRE(!e.errors.empty());
    CHECK(e.errors.back().find("section_not_found") != std::string::npos);
}

TEST("slack features: sidebar sections follow the top-level cursor, and redacted ones stay known") {
    if (!haveServer())
        return;
    Env e(R"({
      "users.channelSections.list": [
        {"ok": true, "cursor": "P2", "channel_sections": [
          {"channel_section_id": "L1", "type": "standard", "name": "One", "emoji": "",
           "next_channel_section_id": "L2",
           "channel_ids_page": {"channel_ids": ["C1"], "count": 1, "cursor": ""}},
          {"channel_section_id": "L_R", "type": "standard", "name": "Hidden", "emoji": "",
           "next_channel_section_id": null, "is_redacted": true,
           "channel_ids_page": {"channel_ids": [], "count": 0, "cursor": ""}}]},
        {"ok": true, "cursor": "", "channel_sections": [
          {"channel_section_id": "L2", "type": "standard", "name": "Two", "emoji": "",
           "next_channel_section_id": null,
           "channel_ids_page": {"channel_ids": [], "count": 0, "cursor": "C1"}}]}
      ]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.sectionsComplete() && e.store.sections().size() == 2; }));
    CHECK_STR(e.store.sections()[0].name, "One");
    CHECK_STR(e.store.sections()[1].name, "Two");
    CHECK(e.store.sectionRedacted("L_R"));
    CHECK(e.store.findSection("L_R") == nullptr);
    const Log log;
    REQUIRE(log.count("users.channelSections.list") >= 2);
    CHECK_STR(log.get("users.channelSections.list", 1)["form"]["cursor"].str(), "P2");
}

TEST("slack features: a successful section delete requests the confirming snapshot at once") {
    if (!haveServer())
        return;
    Env e;
    ctl("POST",
        "/_ctl/script",
        R"({"method": "users.channelSections.list", "responses": [
          {"ok": true, "cursor": "", "channel_sections": [
            {"channel_section_id": "L_DEL", "type": "standard", "name": "Delete me",
             "emoji": "", "next_channel_section_id": null,
             "channel_ids_page": {"channel_ids": [], "count": 0}}]},
          {"ok": true, "cursor": "", "channel_sections": []}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method": "users.channelSections.delete", "responses": [{"ok": true}]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.findSection("L_DEL") != nullptr; }, 3000));
    REQUIRE(count("users.channelSections.list") == 1);
    e.be->deleteSection("L_DEL");
    CHECK(e.store.findSection("L_DEL") == nullptr);
    // The successful write asks for the full list right away, not on the next
    // periodic tick: the empty answer is the confirmation that prunes.
    REQUIRE(pumpUntil([&] { return count("users.channelSections.list") >= 2; }, 2000));
    REQUIRE(pumpUntil([&] { return e.store.sections().empty(); }, 1000));
    CHECK(e.store.sectionsComplete());
}

TEST("slack features: an answer without channel_sections is not a complete list") {
    if (!haveServer())
        return;
    Env e;
    e.store.setSections({{"L1", "Keep", "", {}}});
    ctl("POST",
        "/_ctl/script",
        R"({"method": "users.channelSections.list",
            "responses": [{"ok": true, "cursor": ""}]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return count("users.channelSections.list") >= 1; }));
    pumpFor(100);
    CHECK_FALSE(e.store.sectionsComplete());
    REQUIRE(e.store.findSection("L1") != nullptr);
    CHECK_STR(e.store.findSection("L1")->name, "Keep");
}

// A list that started before an edit must never replace the list requested
// after it, even when the old answer arrives last.
TEST("slack features: a stale section list cannot undo a newer one") {
    if (!haveServer())
        return;
    Env e;
    e.store.setSections({{"L1", "Old", "", {}}});
    ctl("POST",
        "/_ctl/script",
        R"({"method": "users.channelSections.list", "responses": [
          {"ok": true, "cursor": "", "__delay": 1.0, "channel_sections": [
            {"channel_section_id": "L1", "type": "standard", "name": "Old", "emoji": "",
             "next_channel_section_id": null,
             "channel_ids_page": {"channel_ids": [], "count": 0}}]},
          {"ok": true, "cursor": "", "channel_sections": [
            {"channel_section_id": "L1", "type": "standard", "name": "New", "emoji": "",
             "next_channel_section_id": "L2",
             "channel_ids_page": {"channel_ids": [], "count": 0}},
            {"channel_section_id": "L2", "type": "standard", "name": "Kept", "emoji": "",
             "next_channel_section_id": null,
             "channel_ids_page": {"channel_ids": [], "count": 0}}]}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method": "users.channelSections.set",
            "responses": [{"ok": true}]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return count("users.channelSections.list") >= 1; }));
    e.be->updateSection("L1", "New", "");
    REQUIRE(pumpUntil([&] { return count("users.channelSections.set") == 1; }));
    // B is requested immediately, before A's delayed answer: its L2 exists.
    REQUIRE(pumpUntil([&] { return e.store.findSection("L2") != nullptr; }, 500));
    const uint64_t rev = e.store.sectionsRevision();
    CHECK(count("users.channelSections.list") == 2);
    pumpFor(1200); // the old answer has returned by now
    REQUIRE(e.store.findSection("L1") != nullptr);
    CHECK_STR(e.store.findSection("L1")->name, "New");
    CHECK(e.store.findSection("L2") != nullptr);
    CHECK(e.store.sectionsRevision() == rev);
    CHECK(count("users.channelSections.list") == 2); // no third refresh from the stale answer
}

TEST("slack features: leaving a custom section restores Slack Connect grouping") {
    if (!haveServer())
        return;
    Env e(R"({
        "users.conversations": {"ok": true, "channels": [
            {"id": "C1", "name": "partner", "is_member": true, "is_ext_shared": true},
            {"id": "D1", "is_im": true, "user": "UMIRA", "is_ext_shared": true}],
            "response_metadata": {"next_cursor": ""}},
        "users.channelSections.list": {"ok": true, "channel_sections": [
            {"channel_section_id": "L1", "type": "standard", "name": "Projects",
             "channel_ids_page": {"channel_ids": ["C1", "D1"], "count": 2}},
            {"channel_section_id": "LEXT", "type": "slack_connect", "name": "Externals",
             "channel_ids_page": {"channel_ids": [], "count": 0}},
            {"channel_section_id": "LCH", "type": "channels", "name": "Channels",
             "channel_ids_page": {"channel_ids": [], "count": 0}}]}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.sections().size() == 1; }));
    REQUIRE(e.store.sectionOf("C1") != nullptr);
    e.be->moveToSection(e.conv("C1"), {});
    e.be->moveToSection(e.conv("D1"), {});
    REQUIRE(pumpUntil([] {
        return count("users.channelSections.channels.bulkUpdate") == 2;
    }));
    const Log log;
    for (int i = 0; i < 2; ++i) {
        const json::Value form = log.get("users.channelSections.channels.bulkUpdate", i)["form"];
        const std::string insert(form["insert"].str());
        CHECK(insert.find(R"("channel_section_id":"LEXT")") != std::string::npos);
    }
}

TEST("slack features: external sharing is not ordinary Grid sharing") {
    if (!haveServer())
        return;
    Env e(R"({"users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_member": true, "is_shared": true,
         "is_ext_shared": true},
        {"id": "C2", "name": "internal-grid", "is_member": true, "is_shared": true,
         "is_org_shared": true, "is_ext_shared": false},
        {"id": "D1", "is_im": true, "user": "UMIRA", "is_ext_shared": true}],
        "response_metadata": {"next_cursor": ""}}})");
    REQUIRE(e.connect());
    REQUIRE(e.conv("C1") != kNoConv && e.conv("C2") != kNoConv && e.conv("D1") != kNoConv);
    CHECK(e.store.conversation(e.conv("C1")).extShared.value_or(false));
    CHECK_FALSE(e.store.conversation(e.conv("C2")).extShared.value_or(true));
    CHECK(e.store.conversation(e.conv("D1")).extShared.value_or(false));

    // A partial roster without the flag must not erase previously known
    // sharing state. An explicit false must, however, move the row back.
    set(R"({"users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_member": true},
        {"id": "D1", "is_im": true, "user": "UMIRA"}],
        "response_metadata": {"next_cursor": ""}}})");
    const int calls = count("users.conversations");
    e.be->reloadConversationsForTest();
    REQUIRE(pumpUntil([&] { return count("users.conversations") > calls; }));
    pumpFor(100);
    CHECK(e.store.conversation(e.conv("C1")).extShared.value_or(false));
    CHECK(e.store.conversation(e.conv("D1")).extShared.value_or(false));

    set(R"({"users.conversations": {"ok": true, "channels": [
        {"id": "C1", "name": "general", "is_member": true, "is_ext_shared": false},
        {"id": "D1", "is_im": true, "user": "UMIRA", "is_ext_shared": false}],
        "response_metadata": {"next_cursor": ""}}})");
    const int calls2 = count("users.conversations");
    e.be->reloadConversationsForTest();
    REQUIRE(pumpUntil([&] {
        return count("users.conversations") > calls2 &&
               !e.store.conversation(e.conv("C1")).extShared.value_or(true);
    }));
    CHECK_FALSE(e.store.conversation(e.conv("D1")).extShared.value_or(true));
}

TEST("slack features: an OAuth token has no custom sections") {
    if (!haveServer())
        return;
    Env e({}, false);
    REQUIRE(e.connect());
    CHECK_FALSE(e.be->capabilities().customSections);
    pumpFor(50);
    CHECK(count("users.channelSections.list") == 0);
}

// ── The Activity page ───────────────────────────────────────────────────────

namespace {

// One activity.feed page: a mention in a thread, a reaction to my message,
// a followed thread with 2 new replies, a DM, an unknown conversation's
// mention (left out) and a reminder (a type the page doesn't show).
const char *kActivityFeed = R"({"activity.feed": {"ok": true, "items": [
  {"is_unread": true, "feed_ts": "1800000009.000000", "key": "at_user.1",
   "item": {"type": "at_user", "message": {"ts": "1800000009.000100", "channel": "C1",
            "thread_ts": "1800000001.000100", "author_user_id": "UMIRA"}}},
  {"is_unread": false, "feed_ts": "1800000008.000000", "key": "message_reaction.1",
   "item": {"type": "message_reaction", "message": {"ts": "1800000002.000100", "channel": "C1"},
            "reaction": {"user": "UMIRA", "name": "tada"}}},
  {"is_unread": true, "feed_ts": "1800000007.000000", "key": "thread_v2.1",
   "item": {"type": "thread_v2", "bundle_info": {"payload": {"thread_entry": {
            "channel_id": "C1", "thread_ts": "1800000001.000100",
            "latest_ts": "1800000007.000100", "unread_msg_count": 2}}}}},
  {"is_unread": true, "feed_ts": "1800000006.000000", "key": "dm.1",
   "item": {"type": "dm", "bundle_info": {"unread_count": 3, "payload": {"dm_entry": {
            "latest_message": {"ts": "1800000006.000100", "channel": "D1"}}}}}},
  {"is_unread": true, "feed_ts": "1800000005.000000", "key": "at_user.2",
   "item": {"type": "at_user", "message": {"ts": "1800000005.000100", "channel": "C404"}}},
  {"is_unread": true, "feed_ts": "1800000004.000000", "key": "saved_reminder.1",
   "item": {"type": "saved_reminder", "saved_reminder_payload": {"item_type": "reminder"}}}],
  "response_metadata": {"next_cursor": "p2"}},
 "messages.list": {"ok": true, "messages_data": {
   "C1": {"messages": [
     {"ts": "1800000009.000100", "user": "UMIRA", "text": "<@UME> look",
      "thread_ts": "1800000001.000100"},
     {"ts": "1800000002.000100", "user": "UME", "text": "shipped",
      "thread_ts": "1800000001.000100"},
     {"ts": "1800000007.000100", "user": "UMIRA", "text": "newest reply",
      "thread_ts": "1800000001.000100"}]},
   "D1": {"messages": [{"ts": "1800000006.000100", "user": "UMIRA", "text": "hi there"}]}}}})";

struct Feed {
    bool                         called = false, ok = false;
    model::Backend::ActivityFeed page;
};

Feed loadFeed(Env &e, model::Backend::ActivityFilter f, bool unreadOnly, std::string cursor = {}) {
    Feed out;
    e.be->loadActivity(
        f, unreadOnly, std::move(cursor), [&](bool o, model::Backend::ActivityFeed p) {
            out.called = true;
            out.ok     = o;
            out.page   = std::move(p);
        }
    );
    pumpUntil([&] { return out.called; }, 5000);
    return out;
}

} // namespace

TEST("slack features: the Activity feed — items, their messages from messages.list, the tabs") {
    if (!haveServer())
        return;
    using Kind = model::Backend::ActivityItem::Kind;
    using F    = model::Backend::ActivityFilter;
    Env e(kActivityFeed);
    REQUIRE(e.connect());
    REQUIRE(e.be->capabilities().activityView);
    Feed f = loadFeed(e, F::All, false);
    REQUIRE(f.called);
    REQUIRE(f.ok);
    CHECK_STR(f.page.nextCursor, "p2");
    // The unknown conversation's and the reminder are left out.
    REQUIRE(f.page.items.size() == 4);
    const auto &mention = f.page.items[0];
    CHECK(mention.kind == Kind::Mention);
    CHECK(mention.unread);
    CHECK(mention.conv == e.conv("C1"));
    CHECK(mention.ts == model::parseTs("1800000009.000100"));
    CHECK(mention.thread == model::parseTs("1800000001.000100"));
    CHECK_STR(mention.key, "at_user.1");
    CHECK_STR(mention.type, "at_user");
    CHECK_STR(mention.feedTs, "1800000009.000000");
    CHECK_STR(mention.message.text, "<@UME> look");
    const auto &reaction = f.page.items[1];
    CHECK(reaction.kind == Kind::Reaction);
    CHECK(!reaction.unread);
    CHECK(reaction.thread == model::parseTs("1800000001.000100"));
    CHECK_STR(reaction.reaction, "tada");
    CHECK(reaction.actor == e.store.findUser("UMIRA"));
    CHECK_STR(reaction.message.text, "shipped");
    const auto &thread = f.page.items[2];
    CHECK(thread.kind == Kind::Thread);
    CHECK(thread.thread == model::parseTs("1800000001.000100"));
    CHECK(thread.ts == model::parseTs("1800000007.000100"));
    CHECK(thread.count == 2);
    CHECK_STR(thread.message.text, "newest reply");
    const auto &dm = f.page.items[3];
    CHECK(dm.kind == Kind::Dm);
    CHECK(dm.conv == e.conv("D1"));
    CHECK(dm.count == 3);
    CHECK_STR(dm.message.text, "hi there");
    // One messages.list for both conversations; the feed asked as the web
    // client does.
    const Log log;
    REQUIRE(log.count("messages.list") == 1);
    const std::string ids(log.get("messages.list")["form"]["message_ids"].str());
    CHECK(ids.find("\"C1\"") != std::string::npos);
    CHECK(ids.find("\"D1\"") != std::string::npos);
    CHECK(ids.find("\"1800000006.000100\"") != std::string::npos);
    const json::Value form = log.get("activity.feed")["form"];
    CHECK_STR(form["mode"].str(), "chrono_v1");
    CHECK_STR(form["unread_only"].str(), "false");
    CHECK(std::string(form["types"].str()).find("thread_v2") != std::string::npos);
    CHECK(!form.has("cursor"));

    // A tab asks for its types, the toggle for the unread ones, a next page
    // for its cursor.
    loadFeed(e, F::Mentions, true, "p2");
    const Log         tab;
    const json::Value next = tab.get("activity.feed", 1)["form"];
    CHECK_STR(next["unread_only"].str(), "true");
    CHECK_STR(next["cursor"].str(), "p2");
    CHECK(std::string(next["types"].str()).find("at_user") != std::string::npos);
    CHECK(std::string(next["types"].str()).find("thread_v2") == std::string::npos);
    loadFeed(e, F::Dms, false);
    CHECK_STR(Log().get("activity.feed", 2)["form"]["types"].str(), "dm");
    loadFeed(e, F::Threads, false);
    CHECK_STR(Log().get("activity.feed", 3)["form"]["types"].str(), "thread_v2");

    // The feed omits thread_ts on the reaction. A cached reply still knows its root.
    model::Message cached;
    cached.ts       = reaction.ts;
    cached.threadTs = mention.thread;
    cached.text     = "cached reply";
    e.store.addMessage(reaction.conv, std::move(cached));
    Feed again = loadFeed(e, F::All, false);
    REQUIRE(again.ok && again.page.items.size() == 4);
    CHECK(again.page.items[1].thread == mention.thread);
    CHECK_STR(again.page.items[1].message.text, "cached reply");
}

TEST("slack features: Activity reactions to a reply also sent to its channel open the thread") {
    if (!haveServer())
        return;
    Env e(kActivityFeed);
    REQUIRE(e.connect());
    model::Message broadcast;
    broadcast.ts               = model::parseTs("1800000002.000100");
    broadcast.text             = "channel copy of a reply";
    broadcast.extras().subtype = "thread_broadcast";
    e.store.addMessage(e.conv("C1"), std::move(broadcast));

    Feed f = loadFeed(e, model::Backend::ActivityFilter::All, false);
    REQUIRE(f.ok && f.page.items.size() == 4);
    const auto &reaction = f.page.items[1];
    CHECK(reaction.thread == model::parseTs("1800000001.000100"));
    CHECK_STR(reaction.message.text, "shipped");
}

TEST("slack features: an Activity item is marked read and unread with its key") {
    if (!haveServer())
        return;
    Env e(kActivityFeed);
    REQUIRE(e.connect());
    Feed f = loadFeed(e, model::Backend::ActivityFilter::All, false);
    REQUIRE(f.ok);
    REQUIRE(!f.page.items.empty());
    e.be->setActivityRead(f.page.items[0], true);
    e.be->setActivityRead(f.page.items[0], false);
    REQUIRE(pumpUntil(
        [&] {
            const Log pending;
            return pending.count("activity.markRead") == 1 &&
                   pending.count("activity.markUnread") == 1;
        },
        3000
    ));
    const Log      log;
    json::Document entries;
    REQUIRE(entries.parse(std::string(log.get("activity.markRead")["form"]["entries"].str())));
    CHECK(entries.root().size() == 1);
    CHECK_STR(entries.root()[0]["type"].str(), "at_user");
    CHECK_STR(entries.root()[0]["key"].str(), "at_user.1");
    CHECK_STR(entries.root()[0]["feed_ts"].str(), "1800000009.000000");
    CHECK(log.count("activity.markRead") == 1);
}

TEST("slack features: the Activity entry is bright from client.counts' activity_v2") {
    if (!haveServer())
        return;
    // A reminder is no item of the page: it doesn't count.
    Env e(R"({"client.counts": {"ok": true, "channels": [], "ims": [], "mpims": [],
              "activity_v2": {"at_user": 2, "dm": 1, "thread_v2": 0, "saved_reminder": 4}}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.unreadActivity() == 3; }, 5000));
    set(R"({"client.counts": {"ok": true, "channels": [], "ims": [], "mpims": [],
            "activity_v2": {"at_user": 0, "dm": 0}}})");
    REQUIRE(pumpUntil([&] { return e.store.unreadActivity() == 0; }, 5000));
}

TEST("slack features: a refused Activity feed reports Slack's code and isn't asked again") {
    if (!haveServer())
        return;
    Env e(R"({"activity.feed": {"ok": false, "error": "not_allowed_token_type"}})");
    REQUIRE(e.connect());
    for (int i = 0; i < 2; ++i) { // the second answers from the latch
        Feed f = loadFeed(e, model::Backend::ActivityFilter::All, false);
        REQUIRE(f.called);
        CHECK(!f.ok);
        CHECK_STR(f.page.error, "not_allowed_token_type");
    }
    CHECK(count("activity.feed") == 1);
}

TEST("slack features: an Activity refusal before Grid detection recovers after connect") {
    if (!haveServer())
        return;
    // The Activity page is opened before auth.test has said the workspace is
    // Grid: the refusal is latched while _grid is still false.
    Env e(R"({
      "auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
                    "enterprise_id": "E1", "url": "https://lumen.slack.com/"},
      "activity.feed": {"ok": false, "error": "enterprise_is_restricted"},
      "activity.feed?team_id=T1": {"ok": true, "items": [
        {"is_unread": true, "feed_ts": "1800000009.000000", "key": "at_user.1",
         "item": {"type": "at_user", "message": {"ts": "1800000009.000100", "channel": "C1",
                  "author_user_id": "UMIRA"}}}]},
      "messages.list": {"ok": true, "messages_data": {"C1": {"messages": [
        {"ts": "1800000009.000100", "user": "UMIRA", "text": "look"}]}}}})");
    Feed first = loadFeed(e, model::Backend::ActivityFilter::All, false);
    REQUIRE(first.called);
    CHECK(!first.ok);
    CHECK_STR(first.page.error, "enterprise_is_restricted");
    {
        const Log log;
        REQUIRE(log.count("activity.feed") == 1);
        CHECK(!log.get("activity.feed")["form"].has("team_id"));
    }
    REQUIRE(e.connect());
    // The refusal happened before Grid was known: the next retry must reach
    // Slack with the workspace's team_id, not answer from the stale latch.
    Feed retry = loadFeed(e, model::Backend::ActivityFilter::All, false);
    REQUIRE(retry.called);
    CHECK(retry.ok);
    REQUIRE(retry.page.items.size() == 1);
    CHECK_STR(retry.page.items[0].message.text, "look");
    const Log log;
    REQUIRE(log.count("activity.feed") == 2);
    CHECK(!log.get("activity.feed")["form"].has("team_id"));
    CHECK_STR(log.get("activity.feed", 1)["form"]["team_id"].str(), "T1");
}

TEST("slack features: a pre-connect Activity refusal outside Grid stays latched") {
    if (!haveServer())
        return;
    // auth.test has no enterprise_id: connect must not clear the latch.
    Env e(R"({"activity.feed": {"ok": false, "error": "enterprise_is_restricted"}})");
    Feed first = loadFeed(e, model::Backend::ActivityFilter::All, false);
    REQUIRE(first.called);
    CHECK(!first.ok);
    REQUIRE(e.connect());
    Feed retry = loadFeed(e, model::Backend::ActivityFilter::All, false);
    REQUIRE(retry.called);
    CHECK(!retry.ok);
    CHECK_STR(retry.page.error, "enterprise_is_restricted");
    CHECK(count("activity.feed") == 1);
}

TEST("slack features: on Grid the Activity feed refused without team_id goes again with it") {
    if (!haveServer())
        return;
    // Connect first, as usual: the refusal falls back to the team_id form.
    Env e(R"({
      "auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
                    "enterprise_id": "E1", "url": "https://lumen.slack.com/"},
      "activity.feed": {"ok": false, "error": "enterprise_is_restricted"},
      "activity.feed?team_id=T1": {"ok": true, "items": []}})");
    REQUIRE(e.connect());
    Feed f = loadFeed(e, model::Backend::ActivityFilter::All, false);
    REQUIRE(f.called);
    CHECK(f.ok);
    {
        const Log log;
        REQUIRE(log.count("activity.feed") == 2);
        CHECK(!log.get("activity.feed")["form"].has("team_id"));
        CHECK_STR(log.get("activity.feed", 1)["form"]["team_id"].str(), "T1");
    }
    // The read-state calls carry it too once the fallback is in effect.
    model::Backend::ActivityItem item;
    item.key     = "at_user.1";
    item.type    = "at_user";
    item.feedTs  = "1800000009.000000";
    e.be->setActivityRead(item, true);
    e.be->setActivityRead(item, false);
    REQUIRE(pumpUntil(
        [&] {
            const Log pending;
            return pending.count("activity.markRead") == 1 &&
                   pending.count("activity.markUnread") == 1;
        },
        3000
    ));
    const Log marks;
    CHECK_STR(marks.get("activity.markRead")["form"]["team_id"].str(), "T1");
    CHECK_STR(marks.get("activity.markUnread")["form"]["team_id"].str(), "T1");
}

TEST("slack features: an OAuth token has no Activity page") {
    if (!haveServer())
        return;
    Env e({}, false);
    REQUIRE(e.connect());
    CHECK_FALSE(e.be->capabilities().activityView);
    Feed f = loadFeed(e, model::Backend::ActivityFilter::All, false);
    CHECK(f.called);
    CHECK(!f.ok);
    CHECK(count("activity.feed") == 0);
}

#endif // !_WIN32
