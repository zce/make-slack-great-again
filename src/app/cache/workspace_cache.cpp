#include "app/cache/workspace_cache.h"
#include "app/cache/workspace_format.h"

#include "app/identity.h"
#include "app/model/jobs.h"
#include "base/file.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/str.h"
#include "base/thread.h"
#include "net/net.h"
#include "plat/plat.h"

#include <atomic>
#include <initializer_list>
#include <memory>
#include "prim/fn.h"

namespace cache {

using model::ConvRef;
using model::kNoUser;
using model::Ts;
using model::UserRef;

namespace {

// clearAll() calls so far: a cache opened before the last one writes nothing
// (workers check it too).
std::atomic<uint32_t> g_clearGen{0};
int                   g_slowDelayMs = WorkspaceCache::kSlowDelayMs;
std::atomic<int>      g_failWritesForTest{0};

struct WriteHook {
    base::Mutex                      mutex;
    prim::Fn<void(std::string_view)> fn;
};

WriteHook &writeHook() {
    static WriteHook *h = new WriteHook;
    return *h;
}

struct CloseHook {
    base::Mutex       mutex;
    prim::Fn<void()> fn;
};

CloseHook &closeHook() {
    static CloseHook *h = new CloseHook;
    return *h;
}

// Held around every cache file write and every wipe: a wipe never races a
// write under way on a worker (it would bring the directory back), and two
// writes of one file never cross. Never destroyed: a worker may still hold
// it as the process exits.
base::Mutex &diskMutex() {
    static base::Mutex *m = new base::Mutex;
    return *m;
}

// ── Field lists ─────────────────────────────────────────────────────────────
//
// One list per record type, run in both directions by one IO: writing, it
// appends each field to a JSON array; reading, it takes them back in the
// same order (a missing trailing field reads as its default, so a record can
// only grow at the end). Change a list in the middle and bump kVersion. One
// IO with a mode, not one IO type per direction: every list exists once in
// the binary. The third mode only hashes the fields (has a record changed?).

class IO {
public:
    IO(json::Writer &w, const model::Store &s) : _w(&w), _s(const_cast<model::Store *>(&s)) {}
    // Reading: start() each record (one IO for a whole file: its stack is
    // allocated once).
    explicit IO(model::Store &s) : _s(&s) {}
    // Hashing into hash[0], or hash[1] between cursors(true) and
    // cursors(false).
    IO(const model::Store &s, bool) : _s(const_cast<model::Store *>(&s)), _hashing(true) {}

    void start(json::Value record) {
        _stack.clear();
        _stack.push_back({record.begin(), record.end()});
    }
    bool     reading() const { return !_w && !_hashing; }
    void     cursors(bool on) { _part = on; }
    uint64_t hash[2] = {crypto::kFnvOffset, crypto::kFnvOffset};
    void     str(std::string &v);
    void     num(int64_t &v);
    void     num(int32_t &v);
    void     num(uint32_t &v);
    void     byte(uint8_t &v);
    void     flags(std::initializer_list<bool *> f);
    void     user(UserRef &r);
    // A nested array: its element count when reading, `n` when writing.
    size_t   open(size_t n);
    void     close();
    // A part that may be absent (null): true if present.
    bool     optional(bool present);
    // Reading only: fields left at the current level and whether the next one
    // is an array (used to recognise older positional record layouts).
    size_t   remaining() const {
        const Level &l = _stack.back();
        size_t       n = 0;
        for (auto it = l.it; it != l.end; ++it)
            ++n;
        return n;
    }
    bool nextIsArray() const {
        const Level &l = _stack.back();
        return l.it != l.end && (*l.it).isArray();
    }

private:
    struct Level {
        json::Value::Iterator it, end;
    };
    json::Value next();
    int64_t     integer(int64_t v); // writes v, or reads the next one
    void        fold(int64_t v) {
        hash[_part] =
            crypto::fnv1a(std::string_view(reinterpret_cast<const char *>(&v), 8), hash[_part]);
    }
    json::Writer      *_w = nullptr;
    model::Store      *_s;
    bool               _hashing = false, _part = false;
    std::vector<Level> _stack;
};

json::Value IO::next() {
    Level &l = _stack.back();
    if (!(l.it != l.end))
        return {};
    const json::Value v = *l.it;
    ++l.it;
    return v;
}

int64_t IO::integer(int64_t v) {
    if (_w) {
        _w->value(v);
        return v;
    }
    if (_hashing) {
        fold(v);
        return v;
    }
    return next().integer();
}

void IO::str(std::string &v) {
    if (_w) {
        _w->value(v);
    } else if (_hashing) {
        fold(int64_t(v.size()));
        hash[_part] = crypto::fnv1a(v, hash[_part]);
    } else {
        v = std::string(next().str());
    }
}

void IO::num(int64_t &v) {
    v = integer(v);
}
void IO::num(int32_t &v) {
    v = int32_t(integer(v));
}
void IO::num(uint32_t &v) {
    v = uint32_t(integer(v));
}
void IO::byte(uint8_t &v) {
    v = uint8_t(integer(v));
}

void IO::flags(std::initializer_list<bool *> f) {
    int64_t bits = 0, bit = 1;
    for (bool *b : f) {
        bits |= *b ? bit : 0;
        bit <<= 1;
    }
    bits = integer(bits);
    bit  = 1;
    for (bool *b : f) {
        *b = (bits & bit) != 0;
        bit <<= 1;
    }
}

void IO::user(UserRef &r) {
    if (_w) {
        _w->value(_s->user(r).id);
        return;
    }
    if (_hashing) { // a ref names the same user for the Store's life
        fold(r);
        return;
    }
    const std::string_view id = next().str();
    r                         = id.empty() ? kNoUser : _s->internUser(id);
}

size_t IO::open(size_t n) {
    if (_w || _hashing) {
        if (_w)
            _w->beginArray();
        else
            fold(int64_t(n));
        return n;
    }
    const json::Value v = next();
    _stack.push_back({v.begin(), v.end()});
    return v.isArray() ? v.size() : 0;
}

void IO::close() {
    if (_w)
        _w->endArray();
    else if (!_hashing)
        _stack.pop_back();
}

bool IO::optional(bool present) {
    if (_w || _hashing) {
        if (_hashing)
            fold(present);
        else if (!present)
            _w->null();
        return present;
    }
    Level &l = _stack.back();
    if (l.it != l.end && (*l.it).isArray())
        return true;
    next(); // null: absent
    return false;
}

void fields(IO &io, model::User &u);
void fields(IO &io, model::Reaction &r);
void fields(IO &io, model::File &f);
void fields(IO &io, model::AttachmentField &f);
void fields(IO &io, model::Block &b);
void fields(IO &io, model::Button &b);
void fields(IO &io, model::Attachment &a);
void fields(IO &io, model::Message &m);
void fields(IO &io, model::Conversation &c);

// A list of records, each its own array.
template <class T>
void records(IO &io, std::vector<T> &v) {
    const size_t n = io.open(v.size());
    if (io.reading())
        v.resize(n);
    for (T &x : v) {
        io.open(0);
        fields(io, x);
        io.close();
    }
    io.close();
}

void users(IO &io, std::vector<UserRef> &v) {
    const size_t n = io.open(v.size());
    if (io.reading())
        v.assign(n, kNoUser);
    for (UserRef &u : v)
        io.user(u);
    io.close();
}

void fields(IO &io, model::User &u) {
    io.str(u.id);
    io.str(u.name);
    io.str(u.displayName);
    io.str(u.title);
    io.str(u.email);
    io.str(u.avatar);
    io.str(u.statusEmoji);
    io.str(u.statusText);
    io.num(u.tzOffset);
    // Presence too: the dots show until the first poll.
    io.flags({&u.hasTz, &u.active, &u.bot, &u.admin, &u.owner, &u.deleted, &u.stranger});
    io.str(u.realName);
    io.str(u.profileName);
    io.num(u.statusExpiry);
}

void fields(IO &io, model::Reaction &r) {
    io.str(r.name);
    io.num(r.count);
    users(io, r.users);
}

void fields(IO &io, model::File &f) {
    io.str(f.id);
    io.str(f.name);
    io.str(f.mime);
    io.str(f.prettyType);
    io.str(f.path);
    io.str(f.subtype);
    io.str(f.transcript);
    io.num(f.size);
    io.num(f.width);
    io.num(f.height);
    io.num(f.durationMs);
    io.str(f.original);
    io.str(f.permalink);
    io.str(f.thumb);
    io.str(f.title);
    io.str(f.transcriptVtt);
    io.str(f.external);
}

void fields(IO &io, model::AttachmentField &f) {
    io.str(f.title);
    io.str(f.value);
}

void fields(IO &io, model::Block &b) {
    io.byte(reinterpret_cast<uint8_t &>(b.kind));
    io.str(b.text);
    io.str(b.image);
    io.str(b.alt);
    io.num(b.width);
    io.num(b.height);
    const size_t n = io.open(b.rows.size());
    if (io.reading())
        b.rows.resize(n);
    for (std::vector<std::string> &row : b.rows) {
        const size_t k = io.open(row.size());
        if (io.reading())
            row.resize(k);
        for (std::string &cell : row)
            io.str(cell);
        io.close();
    }
    io.close();
}

void fields(IO &io, model::Button &b) {
    io.str(b.id);
    io.str(b.label);
    io.byte(reinterpret_cast<uint8_t &>(b.style));
    io.str(b.url);
    io.str(b.blockId);
    io.str(b.value);
    io.num(b.attachment);
}

void fields(IO &io, model::Attachment &a) {
    io.str(a.color);
    io.str(a.pretext);
    io.str(a.author);
    io.str(a.title);
    io.str(a.link);
    io.str(a.text);
    io.str(a.service);
    io.str(a.favicon);
    io.str(a.footer);
    io.str(a.image);
    io.num(a.imageWidth);
    io.num(a.imageHeight);
    records(io, a.fields);
    io.flags({&a.linkPreview, &a.msgUnfurl, &a.app});
    io.num(a.id);
    io.str(a.authorIcon);
    io.str(a.channel);
    io.num(a.ts);
    records(io, a.blocks);
    records(io, a.files);
}

void fields(IO &io, model::Message &m) {
    io.num(m.ts);
    io.num(m.threadTs);
    io.num(m.latestReply);
    io.user(m.user);
    io.user(m.pinnedBy);
    io.num(m.replyCount);
    io.str(m.text);
    io.flags({&m.edited, &m.pinned, &m.saved});
    users(io, m.replyUsers);
    records(io, m.reactions);
    if (io.optional(m.extra != nullptr)) {
        model::MessageExtras &x = m.extras();
        // Positional layouts read here, in order of field count:
        //   13/21: upstream (… call, broadcastRoot). 13 predates call cards.
        //   14/16/24/25: earlier fork (send fields before call; inviter last).
        //   26: canonical (upstream prefix, MSGA fields appended).
        // New fields are appended; the reader keeps old records readable.
        const size_t count = io.open(0);
        enum class Layout { Upstream, ForkOld, Canonical };
        Layout layout = Layout::Canonical;
        if (io.reading()) {
            if (count == 13 || count == 21)
                layout = Layout::Upstream;
            else if (count == 14 || count == 16 || count == 24 || count == 25)
                layout = Layout::ForkOld;
        }
        const auto callFields = [&io, &x] {
            io.str(x.call.id);
            io.str(x.call.name);
            io.str(x.call.displayId);
            io.str(x.call.icon);
            users(io, x.call.people);
            io.num(x.call.startSec);
            io.num(x.call.endSec);
            io.flags({&x.call.ended, &x.call.peopleKnown});
        };
        const auto legacyBroadcast = [&m, &x](Ts root) {
            if (root && !m.threadTs) {
                m.threadTs = root;
                if (x.subtype.empty())
                    x.subtype = "thread_broadcast";
            }
        };
        io.str(x.subtype);
        io.str(x.botName);
        io.str(x.botAvatar);
        records(io, x.files);
        records(io, x.attachments);
        records(io, x.blocks);
        io.str(x.botId);
        records(io, x.buttons);
        users(io, x.huddle.attendees);
        io.num(x.huddle.startSec);
        io.num(x.huddle.endSec);
        io.flags({&x.huddle.ended});
        if (layout == Layout::Upstream) {
            if (count == 21)
                callFields();
            Ts root = 0;
            io.num(root);
            if (io.reading())
                legacyBroadcast(root);
        } else if (layout == Layout::ForkOld) {
            io.str(x.sendBlocks);
            io.flags({&x.sendBroadcast});
            if (count >= 16) {
                io.str(x.threadParentText);
                io.user(x.threadParentUser);
            }
            if (count >= 24)
                callFields();
            if (count >= 25)
                io.user(x.inviter);
        } else {
            callFields();
            Ts root = m.isBroadcast() ? m.threadTs : 0;
            io.num(root);
            if (io.reading())
                legacyBroadcast(root);
            io.str(x.sendBlocks);
            io.flags({&x.sendBroadcast});
            io.str(x.threadParentText);
            io.user(x.threadParentUser);
            io.user(x.inviter);
        }
        io.close();
    }
    // Appended for backward-compatible reads of existing message cache records.
    io.byte(reinterpret_cast<uint8_t &>(m.delivery));
    io.str(m.sendId);
    io.str(m.sendError);
}

void fields(IO &io, model::Conversation &c) {
    io.str(c.id);
    io.str(c.name);
    io.str(c.topic);
    io.byte(reinterpret_cast<uint8_t &>(c.kind));
    io.user(c.dmUser);
    users(io, c.members);
    io.num(c.memberCount);
    io.cursors(true); // what every new message moves (WorkspaceCache::noteRecord)
    io.num(c.unread);
    io.num(c.mentions);
    io.num(c.lastRead);
    io.num(c.latest);
    io.cursors(false);
    // The upstream flag keeps extShared for upstream readers; MSGA adds the
    // trailing tri-state byte so "unknown internal/external" stays distinct.
    bool sharedFlag = c.extShared.value_or(false);
    io.flags({&c.starred, &c.muted, &c.member, &sharedFlag});
    io.byte(reinterpret_cast<uint8_t &>(c.notify));
    io.str(c.canvasTitle);
    io.str(c.localName);
    io.str(c.canvasId);
    const auto workflows = [&io, &c] {
        const size_t n = io.open(c.featuredWorkflows.size());
        if (io.reading())
            c.featuredWorkflows.resize(n);
        for (model::WorkflowLink &w : c.featuredWorkflows) {
            io.open(2);
            io.str(w.trigger);
            io.str(w.title);
            io.close();
        }
        io.close();
    };
    // Upstream and canonical records put the workflows array next; earlier
    // fork records put the shared byte first.
    if (io.reading() && !io.nextIsArray()) {
        // Earlier fork records put the tri-state shared byte before workflows;
        // older upstream records had neither and must keep the boolean flags
        // bit they already read.
        if (io.remaining() > 0) {
            uint8_t shared = 0;
            io.byte(shared);
            c.extShared = shared == 0 ? std::nullopt : std::optional<bool>(shared == 2);
        } else {
            c.extShared = sharedFlag;
        }
        workflows();
    } else {
        if (io.reading())
            c.extShared = sharedFlag;
        workflows();
        if (io.reading()) {
            if (io.remaining() > 0) {
                uint8_t shared = 0;
                io.byte(shared);
                c.extShared = shared == 0 ? std::nullopt : std::optional<bool>(shared == 2);
            }
        } else {
            uint8_t shared = !c.extShared ? 0 : *c.extShared ? 2 : 1;
            io.byte(shared);
        }
    }
}

// ── Files ───────────────────────────────────────────────────────────────────

// A file of ours, parsed, if its version is ours.
bool readDoc(const std::string &path, json::Document *doc, uint64_t *hash) {
    std::string text;
    if (!file::readAll(path, &text) || text.empty())
        return false;
    if (hash)
        *hash = crypto::fnv1a(text);
    if (!doc->parse(std::move(text)) || doc->root()["v"].integer() != kVersion) {
        LOG_INFO("cache", "ignoring %s (unreadable or another version)", path.c_str());
        return false;
    }
    return true;
}

// Opens {"v":kVersion,"<key>":[ — the caller closes with endArray/endObject.
void begin(json::Writer &w, const char *key) {
    w.beginObject().key("v").value(kVersion).key(key).beginArray();
}

std::string safeName(std::string_view s) {
    std::string out(s);
    for (char &ch : out)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '-' || ch == '_' || ch == '.'))
            ch = '_';
    return out == "." || out == ".." ? std::string("_") : out;
}

// One conversation's roster record hashed: [0] all but the read cursors
// and badges, [1] those.
struct RecordHash {
    uint64_t stable, cursors;
};
RecordHash hashRecord(const model::Store &s, ConvRef c) {
    IO io(s, true);
    fields(io, const_cast<model::Conversation &>(s.conversation(c)));
    return {io.hash[0], io.hash[1]};
}

// usergroups.json's records: [id, handle, name, [], mine]. Before, [id,
// handle, name, [user ids]] (meta.json's "x"."ug" held those): the members
// say whether I am in it (setUsergroups), a record can only grow at the end.
void readUsergroups(const json::Value &arr, std::vector<model::Store::Usergroup> *out) {
    for (const json::Value v : arr) {
        model::Store::Usergroup g{
            std::string(v[0].str()),
            std::string(v[1].str()),
            std::string(v[2].str()),
            {},
            v[4].boolean()
        };
        for (const json::Value u : v[3])
            g.users.emplace_back(u.str());
        if (!g.id.empty())
            out->push_back(std::move(g));
    }
}

} // namespace

// ── The write queue ─────────────────────────────────────────────────────────
//
// flush() queues each file's bytes here and has a worker drain the queue;
// close() drains what is left itself, so nothing of a closed cache is written
// later (a sign-out removes the directory right after). Shared with the
// workers: the cache may go while one runs.

struct WorkspaceCache::Disk {
    struct File {
        std::string name, data;
        uint64_t    hash = 0;
    };
    std::string              dir;
    uint32_t                 clearGen = 0;
    base::Mutex              mutex; // the members below (never held while writing)
    std::vector<File> queue; // oldest first; one entry per file
    // Failed files keep their bytes for the next flush()/close(true); a drain
    // itself never retries them in a loop.
    std::vector<File> failed;
    // The newest content asked for per file: a write, failed write or retry
    // for an older hash is stale and must not reach the disk or the retry list.
    std::unordered_map<std::string, uint64_t> latest;
    bool              draining = false; // a worker is asked to drain
    bool              closed   = false; // close(false): drop and write nothing more

    bool currentLocked(const File &f) const {
        const auto it = latest.find(f.name);
        return it == latest.end() || it->second == f.hash;
    }
    bool queuedLocked(const std::string &name) const {
        for (const File &q : queue)
            if (q.name == name)
                return true;
        return false;
    }
    bool popCurrentLocked(File *out) {
        while (!queue.empty()) {
            *out = std::move(queue.front());
            queue.erase(queue.begin());
            if (currentLocked(*out))
                return true;
        }
        return false;
    }

    bool writeFile(const File &f) {
        {
            WriteHook &h = writeHook();
            prim::Fn<void(std::string_view)> hook;
            {
                base::Lock lock(h.mutex);
                hook = h.fn;
            }
            if (hook)
                hook(f.name);
        }
        if (const int left = g_failWritesForTest.load(std::memory_order_relaxed); left > 0) {
            int expected = left;
            if (g_failWritesForTest.compare_exchange_strong(
                    expected, expected - 1, std::memory_order_relaxed
                ))
                return false;
        }
        return file::writeAtomic(file::join(dir, f.name), f.data, 0600, false);
    }

    void record(File &f, bool ok) {
        if (ok) {
            base::Lock lock(mutex);
            for (size_t i = 0; i < failed.size();) {
                if (failed[i].name == f.name && failed[i].hash == f.hash)
                    failed.erase(failed.begin() + long(i));
                else
                    ++i;
            }
            return;
        }
        LOG_WARN("cache", "can't write %s/%s", dir.c_str(), f.name.c_str());
        base::Lock lock(mutex);
        if (closed || !currentLocked(f) || queuedLocked(f.name))
            return;
        bool replaced = false;
        for (File &x : failed)
            if (x.name == f.name) {
                x        = std::move(f);
                replaced = true;
                break;
            }
        if (!replaced)
            failed.push_back(std::move(f));
    }

    // Writes the queue out, oldest first.
    void drain() {
        base::Lock io(diskMutex());
        for (;;) {
            File f;
            {
                base::Lock lock(mutex);
                if (closed || !popCurrentLocked(&f)) {
                    draining = false;
                    return;
                }
            }
            if (clearGen != g_clearGen.load())
                continue; // Clear cache ran since: nothing more
            const bool ok = writeFile(f);
            record(f, ok);
        }
    }

    // close(true): wait out any in-flight worker (diskMutex), write the queue,
    // retry the files that failed once, then stop every worker from writing.
    void drainFinal() {
        base::Lock io(diskMutex());
        const auto pass = [this] {
            for (;;) {
                File f;
                {
                    base::Lock lock(mutex);
                    if (!popCurrentLocked(&f))
                        return;
                }
                if (clearGen != g_clearGen.load())
                    continue;
                const bool ok = writeFile(f);
                record(f, ok);
            }
        };
        pass();
        {
            base::Lock lock(mutex);
            for (File &f : failed)
                if (currentLocked(f) && !queuedLocked(f.name))
                    queue.push_back(std::move(f));
            failed.clear();
        }
        pass(); // the one bounded retry of failed files
        {
            base::Lock lock(mutex);
            if (!failed.empty()) {
                LOG_WARN(
                    "cache", "%zu file(s) could not be written under %s at close",
                    failed.size(), dir.c_str()
                );
                failed.clear();
            }
            queue.clear();
            closed   = true; // waiting workers leave without writing
            draining = false;
        }
    }
};

// ── WorkspaceCache ──────────────────────────────────────────────────────────

WorkspaceCache::WorkspaceCache(plat::App &app, model::Store &store, std::string dir)
    : _app(app), _store(store), _dir(std::move(dir)), _clearGen(g_clearGen),
      _disk(std::make_shared<Disk>()) {
    _disk->dir      = _dir;
    _disk->clearGen = _clearGen;
}

void WorkspaceCache::setSlowDelayForTest(int ms) {
    g_slowDelayMs = ms > 0 ? ms : kSlowDelayMs;
}

void WorkspaceCache::setFailWritesForTest(int count) {
    g_failWritesForTest = count > 0 ? count : 0;
}

void WorkspaceCache::setWriteHookForTest(prim::Fn<void(std::string_view)> hook) {
    WriteHook &h = writeHook();
    base::Lock lock(h.mutex);
    h.fn = std::move(hook);
}

void WorkspaceCache::setCloseHookForTest(prim::Fn<void()> hook) {
    CloseHook &h = closeHook();
    base::Lock lock(h.mutex);
    h.fn = std::move(hook);
}

WorkspaceCache::~WorkspaceCache() {
    close(true);
}

std::string WorkspaceCache::root(plat::App &app) {
    const std::string base = identity::cacheDir(app);
    return base.empty() ? std::string() : file::join(base, "workspaces");
}

std::string WorkspaceCache::dirFor(plat::App &app, std::string_view key) {
    const std::string r = root(app);
    // "slack:T0123" → "slack_T0123" (':' can't be in a Windows path).
    return r.empty() || key.empty() ? std::string() : file::join(r, safeName(key));
}

int64_t WorkspaceCache::diskBytes(plat::App &app) {
    const std::string r = root(app);
    return r.empty() ? 0 : file::treeBytes(r);
}

void WorkspaceCache::clearAll(plat::App &app) {
    ++g_clearGen;
    base::Lock io(diskMutex());
    if (const std::string r = root(app); !r.empty())
        file::removeTree(r);
}

void WorkspaceCache::diskBytesAsync(plat::App &app, prim::Fn<void(int64_t)> done) {
    auto bytes = std::make_shared<int64_t>(0);
    model::runInBackground(
        app,
        [r = root(app), bytes] { *bytes = r.empty() ? 0 : file::treeBytes(r); },
        [bytes, done = std::move(done)] {
            if (done)
                done(*bytes);
        }
    );
}

void WorkspaceCache::clearAllAsync(plat::App &app, prim::Fn<void()> done) {
    ++g_clearGen; // at once: caches still open write nothing more
    model::runInBackground(
        app,
        [r = root(app)] {
            base::Lock io(diskMutex());
            if (!r.empty())
                file::removeTree(r);
        },
        std::move(done)
    );
}

void WorkspaceCache::remove(plat::App &app, std::string_view key) {
    base::Lock io(diskMutex());
    if (const std::string d = dirFor(app, key); !d.empty())
        file::removeTree(d);
}

bool WorkspaceCache::writable() const {
    return !_dir.empty() && _observer && _clearGen == g_clearGen;
}

bool WorkspaceCache::load(json::Document *meta) {
    if (_observer || _dir.empty())
        return false;
    // Observe from here on, whatever was found: the backend's first answers
    // write the cache of a cold start.
    const auto observe = [this] {
        _observer = _store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
            onChange(ch);
        });
    };
    json::Document roster, users, emoji, groups;
    uint64_t       hRoster = 0, hUsers = 0, hEmoji = 0, hMeta = 0, hGroups = 0;
    if (!readDoc(file::join(_dir, "roster.json"), &roster, &hRoster) ||
        roster.root()["c"].size() == 0) {
        observe();
        return false;
    }
    _written["roster.json"] = hRoster;
    // Users before conversations: their refs resolve to the real records.
    if (readDoc(file::join(_dir, "users.json"), &users, &hUsers)) {
        _written["users.json"] = hUsers;
        IO io(_store);
        for (const json::Value rec : users.root()["u"]) {
            model::User u;
            io.start(rec);
            fields(io, u);
            if (!u.id.empty())
                _store.addUser(std::move(u));
        }
    }
    std::vector<model::Conversation> convs;
    convs.reserve(roster.root()["c"].size());
    IO io(_store);
    for (const json::Value rec : roster.root()["c"]) {
        model::Conversation c;
        io.start(rec);
        fields(io, c);
        if (c.id.empty())
            continue;
        if (uint8_t(c.kind) > uint8_t(model::ConvKind::Group))
            c.kind = model::ConvKind::Channel;
        if (uint8_t(c.notify) > uint8_t(model::NotifyLevel::All))
            c.notify = model::NotifyLevel::Default;
        // Nothing newer than the read cursor: a badge kept from a merge
        // would never clear (opening the chat has nothing left to mark).
        if (c.latest && c.lastRead >= c.latest)
            c.unread = c.mentions = 0;
        convs.push_back(std::move(c));
    }
    _store.addConversations(std::move(convs)); // one Roster emit
    if (readDoc(file::join(_dir, "emoji.json"), &emoji, &hEmoji)) {
        _written["emoji.json"]                           = hEmoji;
        std::unordered_map<std::string, std::string> all = _store.customEmoji();
        for (const json::Value e : emoji.root()["e"])
            if (!e.key().empty())
                all[std::string(e.key())] = std::string(e.str());
        _store.replaceCustomEmoji(std::move(all)); // one change, not one per emoji
    }
    json::Document m;
    const bool     haveMeta = readDoc(file::join(_dir, "meta.json"), &m, &hMeta);
    if (haveMeta) {
        _written["meta.json"] = hMeta;
        const json::Value r   = m.root();
        if (const std::string_view me = r["me"].str(); !me.empty())
            _store.me = _store.internUser(me);
        _last = std::string(r["last"].str());
        _store.myGroups.clear();
        for (const json::Value g : r["groups"])
            _store.myGroups.emplace_back(g.str());
        for (const json::Value t : r["muted"])
            if (const ConvRef c = _store.findConversation(t[0].str()); c != model::kNoConv)
                _store.setThreadMuted(c, t[1].integer(), true);
        for (const json::Value t : r["hidden"])
            if (const ConvRef c = _store.findConversation(t[0].str()); c != model::kNoConv)
                _store.setThreadHidden(c, t[1].integer(), true, t[2].integer());
        for (const json::Value t : r["rem"])
            if (const ConvRef c = _store.findConversation(t[0].str()); c != model::kNoConv)
                _store.setReminderAt(c, t[1].integer(), t[2].integer());
        for (const json::Value d : r["drafts"])
            if (const ConvRef c = _store.findConversation(d[0].str()); c != model::kNoConv) {
                std::vector<std::string> files;
                for (const json::Value f : d[3])
                    files.emplace_back(f.str());
                _store.setDraft(c, d[1].integer(), std::string(d[2].str()), std::move(files));
            }
    }
    std::vector<model::Store::Usergroup> ug;
    if (readDoc(file::join(_dir, "usergroups.json"), &groups, &hGroups)) {
        _written["usergroups.json"] = hGroups;
        readUsergroups(groups.root()["g"], &ug);
    }
    if (!ug.empty())
        _store.setUsergroups(std::move(ug));
    if (meta && haveMeta)
        *meta = std::move(m);
    _store.usersChanged();                      // one repaint for the whole roster
    _usersNamedRev    = _store.namedRevision(); // what users.json holds
    _usersPresenceRev = _store.presenceRevision();
    _localRev         = _store.localRevision(); // what meta.json holds
    _groupsRev        = _store.usergroupRevision();
    // What roster.json holds: the first Meta of each conversation compares
    // with it, not with nothing.
    _convHash.resize(_store.conversationCount());
    _cursorHash.resize(_store.conversationCount());
    for (ConvRef c = 0; c < _store.conversationCount(); ++c) {
        const RecordHash h = hashRecord(_store, c);
        _convHash[c]       = h.stable;
        _cursorHash[c]     = h.cursors;
    }
    observe();
    LOG_INFO(
        "cache",
        "%s: %zu conversations, %zu users from the cache",
        _dir.c_str(),
        _store.conversationCount(),
        _store.userCount()
    );
    return true;
}

std::string WorkspaceCache::messagesFile(ConvRef c) const {
    return str::concat({"messages/", safeName(_store.conversation(c).id), ".json"});
}

Ts WorkspaceCache::loadMessages(ConvRef c) {
    if (_dir.empty() || c >= _store.conversationCount())
        return 0;
    if (_checked.size() <= c)
        _checked.resize(c + 1, 0);
    if (_checked[c])
        return 0;
    _checked[c] = 1;
    track(c);
    const std::string name = messagesFile(c);
    json::Document    doc;
    uint64_t          hash = 0;
    if (!readDoc(file::join(_dir, name), &doc, &hash))
        return 0;
    _written[name] = hash;
    std::vector<model::Message> page;
    IO                          io(_store);
    for (const json::Value rec : doc.root()["m"]) {
        model::Message m;
        io.start(rec);
        fields(io, m);
        if (m.ts <= 0)
            continue;
        if (m.delivery == model::DeliveryState::Sending) {
            // After a crash we cannot know whether Slack accepted the write.
            m.delivery = model::DeliveryState::Uncertain;
            m.sendError = "Application closed before delivery was confirmed";
        }
        m.pending = false;
        // Broadcast replies legitimately sit in the channel list with their
        // thread_ts; other replies there are malformed legacy records.
        if (m.isReply() && !m.isBroadcast())
            m.threadTs = 0;
        page.push_back(std::move(m));
    }
    const bool wasEmpty = _store.conversation(c).messages.empty();
    // Thread replies otherwise live only in memory. Keep local outgoing replies
    // in the same existing per-conversation message cache, not a new queue.
    for (const json::Value rec : doc.root()["r"]) {
        model::Message m;
        io.start(rec);
        fields(io, m);
        if (m.ts <= 0 || !m.isReply() || m.delivery == model::DeliveryState::Confirmed)
            continue;
        if (m.delivery == model::DeliveryState::Sending) {
            m.delivery = model::DeliveryState::Uncertain;
            m.sendError = "Application closed before delivery was confirmed";
        }
        m.pending = false;
        std::vector<model::Message> one;
        one.push_back(std::move(m));
        _store.addPage(c, std::move(one));
    }
    if (page.empty()) {
        if (wasEmpty && !doc.root()["more"].boolean(true))
            _store.updateConversation(c, [](model::Conversation &x) { x.hasMoreBefore = false; });
        return 0;
    }
    Ts newest = 0;
    for (const model::Message &m : page)
        newest = std::max(newest, m.ts);
    _store.addPage(c, std::move(page));
    // The cache held the whole history: no "load older" from the top of it.
    if (wasEmpty && !doc.root()["more"].boolean(true))
        _store.updateConversation(c, [](model::Conversation &x) { x.hasMoreBefore = false; });
    return newest;
}

void WorkspaceCache::track(ConvRef c) {
    if (c >= _store.conversationCount() || tracked(c))
        return;
    if (_tracked.size() <= c)
        _tracked.resize(c + 1, 0);
    _tracked[c] = 1;
    // An opened conversation that already knows it has no older history
    // (empty, loaded before opening) still needs its minimal messages file.
    const model::Conversation &cv = _store.conversation(c);
    if (cv.messages.empty() && !cv.hasMoreBefore) {
        if (_msgDirty.size() <= c)
            _msgDirty.resize(c + 1, 0);
        _msgDirty[c] = 1;
        schedule();
    }
}

void WorkspaceCache::setLastConversation(ConvRef c) {
    if (c >= _store.conversationCount() || _store.conversation(c).id == _last)
        return;
    _last = _store.conversation(c).id;
    mark(kMeta);
}

void WorkspaceCache::extrasChanged() {
    mark(kMeta);
}

void WorkspaceCache::emojiChanged() {
    mark(kEmoji);
}

// After a Meta of conversation c: its record changed (written within a
// second), or only its read cursors and badges did (every new message moves
// them: the slow cadence, else each message would cost the UI thread a
// pass over every conversation).
void WorkspaceCache::noteRecord(ConvRef c) {
    if (c >= _store.conversationCount() || (_dirty & kConvs))
        return;
    if (_convHash.size() <= c) {
        _convHash.resize(c + 1, 0);
        _cursorHash.resize(c + 1, 0);
    }
    const RecordHash h = hashRecord(_store, c);
    if (h.stable != _convHash[c])
        mark(kConvs);
    else if (h.cursors != _cursorHash[c] && !(_slow & kConvs))
        slow(kConvs);
}

void WorkspaceCache::onChange(const model::Change &ch) {
    using K = model::ChangeKind;
    // The app-local marks (muted threads and reminders) ride
    // Meta and Update emits; meta.json only when one of them moved.
    if (_store.localRevision() != _localRev && ch.kind != K::Typing) {
        _localRev = _store.localRevision();
        mark(kMeta);
    }
    switch (ch.kind) {
    case K::Roster:
        mark(kConvs);
        return;
    case K::Meta:
        // Most Meta emits (a huddle, paging) leave what roster.json holds
        // alone.
        if (ch.conv != model::kNoConv) {
            noteRecord(ch.conv);
            // An empty conversation with no older history must leave its
            // minimal messages file (more:false), or an offline start would
            // look like a not-yet-loaded chat.
            if (tracked(ch.conv) && ch.conv < _store.conversationCount()) {
                const model::Conversation &cv = _store.conversation(ch.conv);
                if (cv.messages.empty() && !cv.hasMoreBefore) {
                    if (_msgDirty.size() <= ch.conv)
                        _msgDirty.resize(ch.conv + 1, 0);
                    _msgDirty[ch.conv] = 1;
                    schedule();
                }
            }
        }
        return;
    case K::Users:
        // Only a profile change: presence/DND flips, placeholders, emoji and
        // channel names don't change what the next start needs at once. The
        // first users.json is written at once, later ones slowly.
        if (_store.namedRevision() != _usersNamedRev) {
            if (_written.count("users.json"))
                slow(kUsers);
            else
                mark(kUsers);
        }
        if (_store.usergroupRevision() != _groupsRev) {
            _groupsRev = _store.usergroupRevision();
            mark(kGroups | kMeta); // meta.json: my groups
        }
        return;
    case K::Typing:
        return;
    default:
        break;
    }
    // A message list changed.
    if (tracked(ch.conv)) { // also persist local outgoing thread replies
        if (_msgDirty.size() <= ch.conv)
            _msgDirty.resize(ch.conv + 1, 0);
        _msgDirty[ch.conv] = 1;
        schedule();
    }
}

void WorkspaceCache::mark(uint8_t what) {
    _dirty |= what;
    schedule();
}

void WorkspaceCache::slow(uint8_t what) {
    _slow |= what;
    if (_slowTimer || !writable())
        return;
    _slowTimer = _app.addTimer(g_slowDelayMs, false, [this] {
        _slowTimer       = 0;
        const uint8_t sl = _slow;
        _slow            = 0;
        mark(sl);
    });
}

// At most one write per kWriteDelayMs: a throttle, not a debounce, so a
// workspace that changes every second still gets written.
void WorkspaceCache::schedule() {
    if (_timer || !writable())
        return;
    _timer = _app.addTimer(kWriteDelayMs, false, [this] {
        _timer = 0;
        writePending();
    });
}

// Queues a file's new bytes for a worker, unless they are what it holds.
void WorkspaceCache::write(const char *name, std::string data) {
    const uint64_t h  = crypto::fnv1a(data);
    const auto     it = _written.find(name);
    if (it != _written.end() && it->second == h)
        return; // unchanged since we read or wrote it
    Disk &d = *_disk;
    {
        base::Lock lock(d.mutex);
        if (d.closed)
            return;
        _written[name] = h;
        d.latest[name] = h;
        for (size_t i = 0; i < d.failed.size();) {
            if (d.failed[i].name == name)
                d.failed.erase(d.failed.begin() + long(i));
            else
                ++i;
        }
        bool queued = false;
        for (Disk::File &f : d.queue)
            if (f.name == name) { // still waiting: the newer bytes instead
                f.data = std::move(data);
                f.hash = h;
                queued = true;
                break;
            }
        if (!queued)
            d.queue.push_back({name, std::move(data), h});
        if (d.draining)
            return;
        d.draining = true;
    }
    model::runInBackground(_app, [disk = _disk] { disk->drain(); }, nullptr);
}

void WorkspaceCache::flush() {
    if (_slowTimer) {
        _app.cancelTimer(_slowTimer);
        _slowTimer = 0;
    }
    _dirty |= _slow;
    _slow = 0;
    writePending();
}

void WorkspaceCache::writePending() {
    if (_timer) {
        _app.cancelTimer(_timer);
        _timer = 0;
    }
    const uint8_t dirty = _dirty;
    _dirty              = 0;
    std::vector<uint8_t> msgs;
    msgs.swap(_msgDirty);
    if (!writable())
        return;
    bool startDrain = false;
    {
        // Files that failed since the last flush are tried once more, with
        // the bytes they had; newer bytes for the same name replace them below.
        Disk      &d = *_disk;
        base::Lock lock(d.mutex);
        if (d.closed)
            return;
        for (Disk::File &f : d.failed) {
            if (!d.currentLocked(f) || d.queuedLocked(f.name))
                continue;
            d.queue.push_back(std::move(f));
        }
        d.failed.clear();
        if (!d.queue.empty() && !d.draining) {
            d.draining = true;
            startDrain = true;
        }
    }
    if (startDrain)
        model::runInBackground(_app, [disk = _disk] { disk->drain(); }, nullptr);
    const model::Store &s = _store;
    if (dirty & kConvs) {
        // A permalink identifies a workspace by hostname. Keep just its public identity
        // with the cached roster so a reader can verify links while the app is closed.
        net::Url url;
        if (s.workspaceId.starts_with("T") && url.parse(s.workspaceUrl) && url.scheme == "https" &&
            url.port == 443 && url.host.ends_with(".slack.com")) {
            json::Writer identity;
            identity.beginObject()
                .key("v")
                .value(kVersion)
                .key("id")
                .value(s.workspaceId)
                .key("name")
                .value(s.workspaceName)
                .key("host")
                .value(url.host)
                .endObject();
            write("workspace.json", identity.take());
        }
        // {"v":1,"c":[record,…]}, each record hashed as it goes: a later
        // Meta that leaves a record as it is writes nothing.
        json::Writer w;
        IO           io(w, s);
        begin(w, "c");
        _convHash.assign(s.conversationCount(), 0);
        _cursorHash.assign(s.conversationCount(), 0);
        for (ConvRef c = 0; c < s.conversationCount(); ++c) {
            io.open(0);
            fields(io, const_cast<model::Conversation &>(s.conversation(c)));
            io.close();
            const RecordHash h = hashRecord(s, c);
            _convHash[c]       = h.stable;
            _cursorHash[c]     = h.cursors;
        }
        w.endArray().endObject();
        write("roster.json", w.take());
        _slow &= uint8_t(~kConvs); // the cursors went with it
    }
    if (dirty & kGroups) {
        json::Writer w;
        begin(w, "g");
        for (const model::Store::Usergroup &g : s.usergroups())
            w.beginArray()
                .value(g.id)
                .value(g.handle)
                .value(g.name)
                .beginArray()
                .endArray()
                .value(g.mine)
                .endArray();
        w.endArray().endObject();
        write("usergroups.json", w.take());
    }
    if (dirty & kUsers) {
        _usersNamedRev    = s.namedRevision();
        _usersPresenceRev = s.presenceRevision();
        _slow &= uint8_t(~kUsers);
        json::Writer w;
        IO           io(w, s);
        begin(w, "u");
        for (size_t i = 0; i < s.userCount(); ++i) {
            model::User &u = const_cast<model::User &>(s.user(UserRef(i)));
            if (u.placeholder || u.id.empty())
                continue; // known by id only: the next start interns it again
            io.open(0);
            fields(io, u);
            io.close();
        }
        w.endArray().endObject();
        write("users.json", w.take());
    }
    if (dirty & kEmoji) {
        json::Writer w;
        w.beginObject().key("v").value(kVersion).key("e").beginObject();
        for (const auto &[name, value] : s.customEmoji())
            w.key(name).value(value);
        w.endObject().endObject();
        write("emoji.json", w.take());
    }
    if (dirty & kMeta) {
        json::Writer w;
        w.beginObject().key("v").value(kVersion);
        w.key("me").value(s.user(s.me).id).key("last").value(_last);
        w.key("groups").beginArray();
        for (const std::string &g : s.myGroups)
            w.value(g);
        w.endArray();
        // Muted threads, reminders, hidden threads (not those a reply
        // brought back).
        static constexpr const char *kMarks[] = {"muted", "rem", "hidden"};
        for (int k = 0; k < 3; ++k) {
            w.key(kMarks[k]).beginArray();
            for (const model::Store::Mark &m : k == 0   ? s.mutedThreads()
                                               : k == 1 ? s.reminders()
                                                        : s.hiddenThreadMarks()) {
                if (m.conv >= s.conversationCount() || (k == 2 && !s.threadHidden(m.conv, m.ts)))
                    continue;
                w.beginArray().value(s.conversation(m.conv).id).value(int64_t(m.ts));
                if (k)
                    w.value(m.value);
                w.endArray();
            }
            w.endArray();
        }
        w.key("drafts").beginArray();
        for (const model::Store::Draft &d : s.drafts()) {
            if (d.conv >= s.conversationCount())
                continue;
            w.beginArray().value(s.conversation(d.conv).id).value(int64_t(d.thread)).value(d.html);
            w.beginArray();
            for (const std::string &f : d.files)
                w.value(f);
            w.endArray().endArray();
        }
        w.endArray();
        w.key("x").beginObject();
        if (saveExtras)
            saveExtras(w);
        w.endObject().endObject();
        write("meta.json", w.take());
    }
    for (ConvRef c = 0; c < msgs.size(); ++c) {
        if (!msgs[c] || c >= s.conversationCount())
            continue;
        // Confirmed history plus local outgoing copies. A sending copy is
        // restored as Uncertain after restart, never silently resent.
        const model::Conversation          &cv = s.conversation(c);
        std::vector<const model::Message *> keep;
        bool                                older = cv.hasMoreBefore;
        for (size_t i = cv.messages.size(); i-- > 0;) {
            // Unconfirmed local copies are durable until explicit recovery.
            if (cv.messages[i].delivery == model::DeliveryState::Confirmed &&
                keep.size() >= size_t(kMaxMessages)) {
                older = true;
                continue;
            }
            keep.push_back(&cv.messages[i]);
        }
        json::Writer w;
        IO           io(w, s);
        w.beginObject().key("v").value(kVersion).key("more").value(older).key("m").beginArray();
        for (size_t i = keep.size(); i-- > 0;) {
            io.open(0);
            fields(io, const_cast<model::Message &>(*keep[i]));
            io.close();
        }
        w.endArray().key("r").beginArray();
        // Only local replies need caching: server replies are fetched normally.
        for (const model::Thread &t : cv.threads)
            for (const model::Message &m : t.replies)
                if (m.delivery != model::DeliveryState::Confirmed) {
                    io.open(0);
                    fields(io, const_cast<model::Message &>(m));
                    io.close();
                }
        w.endArray().endObject();
        write(messagesFile(c).c_str(), w.take());
    }
    if (!_slow && _slowTimer) {
        _app.cancelTimer(_slowTimer);
        _slowTimer = 0;
    }
}

void WorkspaceCache::close(bool keep) {
    if (!_observer)
        return;
    // The presence dots the next start shows until its first poll.
    if (_store.namedRevision() != _usersNamedRev || _store.presenceRevision() != _usersPresenceRev)
        _dirty |= kUsers;
    if (keep)
        flush();
    for (uint64_t *t : {&_timer, &_slowTimer})
        if (*t) {
            _app.cancelTimer(*t);
            *t = 0;
        }
    _store.unobserve(_observer);
    _observer = 0;
    _dirty = _slow = 0;
    _msgDirty.clear();
    if (!keep) {
        // Drop everything pending and stop any worker before returning; an
        // in-flight write is waited out under diskMutex, never left behind.
        {
            base::Lock lock(_disk->mutex);
            _disk->closed = true;
            _disk->queue.clear();
            _disk->failed.clear();
        }
        {
            CloseHook &h = closeHook();
            prim::Fn<void()> hook;
            {
                base::Lock lock(h.mutex);
                hook = h.fn;
            }
            if (hook)
                hook();
        }
        base::Lock io(diskMutex());
    } else {
        // What is still queued is written now, here, with one bounded retry
        // of failed files: nothing of this cache is written after close().
        _disk->drainFinal();
    }
}

} // namespace cache
