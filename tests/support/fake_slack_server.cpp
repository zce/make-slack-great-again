#include "support/fake_slack_server.h"

#include "support/test.h"

#ifndef _WIN32
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include "prim/fn.h"
extern char **environ;

namespace fakeslack {

namespace {

int64_t msNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()
    )
        .count();
}

pid_t       g_pid   = -1;
int         g_stdin = -1;
std::string g_base;

void stopServer() {
    if (g_stdin >= 0)
        close(g_stdin); // fake_slack.py exits at EOF on stdin
    if (g_pid > 0) {
        kill(g_pid, SIGTERM);
        waitpid(g_pid, nullptr, 0);
    }
}

} // namespace

plat::App &app() {
    static std::unique_ptr<plat::App> a = plat::App::create();
    return *a;
}

bool pumpUntil(const prim::Fn<bool()> &done, int timeoutMs) {
    const int64_t end = msNow() + timeoutMs;
    while (!done()) {
        if (msNow() > end)
            return false;
        app().pump(10);
    }
    return true;
}

void pumpFor(int ms) {
    const int64_t end = msNow() + ms;
    while (msNow() < end)
        app().pump(10);
}

const std::string &server() {
    if (!g_base.empty() || g_pid == 0)
        return g_base;
    g_pid = 0; // tried
    int toChild[2], fromChild[2];
    if (pipe(toChild) != 0 || pipe(fromChild) != 0)
        return g_base;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, toChild[0], 0);
    posix_spawn_file_actions_adddup2(&fa, fromChild[1], 1);
    posix_spawn_file_actions_addclose(&fa, toChild[1]);
    posix_spawn_file_actions_addclose(&fa, fromChild[0]);
    char      py[] = "python3", script[] = FAKE_SLACK_SCRIPT;
    char     *argv[] = {py, script, nullptr};
    const int rc     = posix_spawnp(&g_pid, "python3", &fa, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(toChild[0]);
    close(fromChild[1]);
    if (rc != 0) {
        g_pid = 0;
        close(toChild[1]);
        close(fromChild[0]);
        return g_base;
    }
    g_stdin = toChild[1];
    std::atexit(stopServer);
    std::string out;
    char        buf[128];
    while (out.find("READY\n") == std::string::npos) {
        const ssize_t n = read(fromChild[0], buf, sizeof buf);
        if (n <= 0)
            break;
        out.append(buf, size_t(n));
    }
    close(fromChild[0]);
    int port = 0;
    if (std::sscanf(out.c_str(), "PORT %d", &port) == 1 && port > 0) {
        g_base = "http://127.0.0.1:" + std::to_string(port);
        base::test::setEnv("MSGA_SLACK_API_BASE", g_base + "/api/");
    }
    return g_base;
}

net::Response ctl(const char *method, const std::string &path, std::string body) {
    net::Client   c(app());
    net::Request  req;
    net::Response out;
    bool          done = false;
    req.method         = method;
    req.url            = server() + path;
    req.body           = std::move(body);
    req.headers.push_back({"Content-Type", "application/json"});
    c.send(std::move(req), [&](net::Response r) {
        out  = std::move(r);
        done = true;
    });
    pumpUntil([&] { return done; });
    return out;
}

const TlsProxy &tlsProxy() {
    static const TlsProxy value = [] {
        TlsProxy            out;
        const net::Response r = ctl("POST", "/_ctl/tls");
        json::Document      doc;
        doc.parse(r.body, nullptr);
        if (!doc.root()["ok"].boolean()) {
            out.error = std::string(doc.root()["error"].str("unavailable"));
            return out;
        }
        out.proxy = "http://127.0.0.1:" + std::to_string(doc.root()["proxy"].integer());
        out.ca    = std::string(doc.root()["ca"].str());
        out.port  = int(doc.root()["tls_port"].integer());
        if (out.ca.empty() || out.port <= 0) {
            out       = TlsProxy();
            out.error = "bad /_ctl/tls answer";
        }
        return out;
    }();
    return value;
}

void set(const std::string &answers) {
    ctl("POST", "/_ctl/set", answers);
}

void script(const char *method, const std::string &responses) {
    ctl("POST",
        "/_ctl/script",
        std::string("{\"method\":\"") + method + "\",\"responses\":" + responses + "}");
}

void release(const std::string &name) {
    std::string body = "{\"name\":";
    json::escapeString(body, name);
    body += '}';
    ctl("POST", "/_ctl/release", std::move(body));
}

Log::Log() {
    _doc.parse(ctl("GET", "/_ctl/log").body, nullptr);
}

int Log::count(std::string_view method) const {
    int n = 0;
    for (json::Value request : entries())
        n += request["method"].str() == method;
    return n;
}

int Log::count(std::string_view method, std::string_view field, std::string_view value) const {
    int n = 0;
    for (json::Value request : entries())
        n += request["method"].str() == method && request["form"][field].str() == value;
    return n;
}

json::Value Log::get(std::string_view method, int index) const {
    for (json::Value request : entries())
        if (request["method"].str() == method && index-- == 0)
            return request;
    return {};
}

std::string Log::order() const {
    std::string methods;
    for (json::Value request : entries())
        methods.append(methods.empty() ? "" : ",").append(request["method"].str());
    return methods;
}

bool Log::frame(std::string_view method, std::string_view needle) const {
    for (json::Value request : entries())
        if (request["method"].str() == method &&
            request["form"]["text"].str().find(needle) != std::string_view::npos)
            return true;
    return false;
}

int count(std::string_view method) {
    return Log().count(method);
}

} // namespace fakeslack
#endif // !_WIN32
