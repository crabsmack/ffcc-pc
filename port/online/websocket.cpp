// port/online/websocket.cpp (see websocket.h)
#include "websocket.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#else
#if defined(__ANDROID__)
#include "../compat/linux/android_net.h"
#else
#include <dlfcn.h>
#include <poll.h>
#endif
#include "relay_crypto.h"   // random_bytes: a frame's mask
#endif

namespace ffcc::websocket {
namespace {

// wall: each step of opening a connection, and a send. Past it only this relay is given up: a host tries it again after
// 10 s and more, a guest at Refresh, the other relays go on
constexpr int kTimeoutMs = 8000;

bool loopback_url(const std::string& u) {
    const std::string p = "ws://127.0.0.1";
    return u.compare(0, p.size(), p) == 0 && (u.size() == p.size() || u[p.size()] == ':' || u[p.size()] == '/');
}

// what both systems share: the queues, the state, the end
struct Base : Socket, std::enable_shared_from_this<Base> {
    std::mutex m;
    std::condition_variable wake;
    std::deque<std::string> in, out;
    size_t sending = 0;
    State st = CONNECTING;
    std::string reason;
    std::atomic<bool> stop{false};

    State state(std::string* why) override {
        std::lock_guard<std::mutex> g(m);
        if (why) *why = reason;
        return st;
    }
    void send(const std::string& t) override {
        {
            std::lock_guard<std::mutex> g(m);
            if (st == CLOSED || out.size() >= 200) return;
            out.push_back(t);
        }
        wake.notify_all();
    }
    size_t unsent() override {
        std::lock_guard<std::mutex> g(m);
        return st == CLOSED ? 0 : out.size() + sending;
    }
    bool take(std::string* t) override {
        std::lock_guard<std::mutex> g(m);
        if (in.empty()) return false;
        *t = std::move(in.front());
        in.pop_front();
        return true;
    }
    void ended(const std::string& why) {
        {
            std::lock_guard<std::mutex> g(m);
            if (st != CLOSED) st = CLOSED, reason = why;
            stop = true;
        }
        wake.notify_all();
    }
    bool opened() {
        std::lock_guard<std::mutex> g(m);
        if (stop) return false;
        st = OPEN;
        return true;
    }
    bool received(std::string&& t) {   // false: it sends more than anyone reads
        std::lock_guard<std::mutex> g(m);
        if (in.size() >= kMaxWaiting) return false;
        in.push_back(std::move(t));
        return true;
    }
    bool next_out(std::string* t) {
        std::lock_guard<std::mutex> g(m);
        if (out.empty()) return false;
        *t = std::move(out.front());
        out.pop_front();
        sending = 1;
        return true;
    }
    void sent() {
        std::lock_guard<std::mutex> g(m);
        sending = 0;
    }
};

#ifdef _WIN32

std::wstring wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }   // good_url: ASCII only
std::string failed(const char* what) { return std::string(what) + " failed (" + std::to_string(GetLastError()) + ")"; }

struct Win : Base {
    std::string url;
    std::mutex hm;   // the handles: closing one ends the call that waits on it
    HINTERNET ses = nullptr, con = nullptr, req = nullptr, ws = nullptr;

    void drop() {
        std::lock_guard<std::mutex> g(hm);
        for (HINTERNET* h : {&ws, &req, &con, &ses}) {
            if (*h) WinHttpCloseHandle(*h);
            *h = nullptr;
        }
    }
    HINTERNET keep(HINTERNET* slot, HINTERNET h) {
        std::lock_guard<std::mutex> g(hm);
        if (h && stop) WinHttpCloseHandle(h), h = nullptr;
        return *slot = h;
    }
    void close() override {
        ended("closed");
        std::thread([self = shared_from_this(), this] { drop(); }).detach();
    }

    std::string connect() {
        const bool tls = url.compare(0, 6, "wss://") == 0;
        const std::wstring u = wide((tls ? "https://" : "http://") + url.substr(tls ? 6 : 5));
        URL_COMPONENTS c = {};
        wchar_t host[256] = L"", path[512] = L"";
        c.dwStructSize = sizeof c;
        c.lpszHostName = host, c.dwHostNameLength = 256;
        c.lpszUrlPath = path, c.dwUrlPathLength = 512;
        if (!WinHttpCrackUrl(u.c_str(), 0, 0, &c)) return failed("the address");
        if (!keep(&ses, WinHttpOpen(L"ffcc-pc", tls ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)))
            return failed("WinHttpOpen");
        WinHttpSetTimeouts(ses, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);
        if (!keep(&con, WinHttpConnect(ses, host, c.nPort, 0))) return failed("WinHttpConnect");
        if (!keep(&req, WinHttpOpenRequest(con, L"GET", path[0] ? path : L"/", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           tls ? WINHTTP_FLAG_SECURE : 0)))
            return failed("WinHttpOpenRequest");
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER, off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never);
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
        if (!WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) return failed("the upgrade option");
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) return failed("connecting");
        if (!WinHttpReceiveResponse(req, nullptr)) return failed("the answer");
        DWORD status = 0, len = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &len,
                            WINHTTP_NO_HEADER_INDEX);
        if (status != 101) return "it answered " + std::to_string(status);
        if (!keep(&ws, WinHttpWebSocketCompleteUpgrade(req, 0))) return failed("the upgrade");
        DWORD forever = 0;   // a quiet relay is fine: WinHTTP's own pings find a dead one
        WinHttpSetOption(ws, WINHTTP_OPTION_RECEIVE_TIMEOUT, &forever, sizeof forever);
        return "";
    }

    void sender() {
        for (;;) {
            {
                std::unique_lock<std::mutex> g(m);
                wake.wait(g, [&] { return stop || !out.empty(); });
                if (stop) return;
            }
            std::string t;
            if (!next_out(&t)) continue;
            HINTERNET h;
            {
                std::lock_guard<std::mutex> g(hm);
                h = ws;
            }
            const DWORD e = h ? WinHttpWebSocketSend(h, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, t.data(), (DWORD)t.size()) : ERROR_INVALID_HANDLE;
            sent();
            if (e != NO_ERROR) {
                ended("sending failed (" + std::to_string(e) + ")");
                drop();
                return;
            }
        }
    }

    void run() {
        if (std::string why = connect(); !why.empty()) {
            ended(why);
            drop();
            return;
        }
        if (!opened()) {
            drop();
            return;
        }
        std::thread([self = shared_from_this(), this] { sender(); }).detach();
        HINTERNET h;
        {
            std::lock_guard<std::mutex> g(hm);
            h = ws;
        }
        std::string text, why;
        static thread_local char buf[16384];
        while (!stop && h && why.empty()) {
            DWORD got = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
            const DWORD e = WinHttpWebSocketReceive(h, buf, sizeof buf, &got, &type);
            if (e != NO_ERROR) why = "the connection ended (" + std::to_string(e) + ")";
            else if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) why = "the relay closed the connection";
            else if (type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE)
                why = "the relay sent something else than text";
            else {
                text.append(buf, got);
                if (text.size() > kMaxMessage) why = "the relay sent too long a message";
                else if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                    if (!received(std::move(text))) why = "the relay sends too much";
                    text.clear();
                }
            }
        }
        ended(why.empty() ? "closed" : why);
        drop();
    }
};
using Impl = Win;

#else

// The connection under the protocol: Android's own (android_net.h), libcurl's elsewhere
#if defined(__ANDROID__)
struct Wire {
    ffcc::droid::Line line;
    std::string open(bool tls, const std::string& rest) {
        std::string host = rest.substr(0, rest.find('/'));
        int port = tls ? 443 : 80;
        if (const size_t c = host.rfind(':'); c != std::string::npos) port = std::atoi(host.c_str() + c + 1), host.resize(c);
        return line.open(host, port, tls, kTimeoutMs);
    }
    template <class Over> bool write(const std::string& s, Over) { return line.send(s); }
    int read(std::string* onto, int ms) {   // 1 some, 0 none within ms, -1 the end
        const int n = line.receive(onto, ms);
        return n > 0 ? 1 : n;
    }
};
void wire_start() {}
#else
// the few libcurl entry points and constants used (curl.h's values, the same across libcurl 7 and 8)
enum { O_URL = 10002, O_USERAGENT = 10018, O_CONNECTTIMEOUT = 78, O_HTTP_VERSION = 84, O_NOSIGNAL = 99, O_CONNECT_ONLY = 141,
       I_ACTIVESOCKET = 0x500000 + 44, HTTP_1_1 = 2, GLOBAL_DEFAULT = 3, E_AGAIN = 81 };
struct Curl {
    int (*global_init)(long);
    void* (*init)();
    int (*setopt)(void*, int, ...);
    int (*perform)(void*);
    int (*getinfo)(void*, int, ...);
    int (*send)(void*, const void*, size_t, size_t*);
    int (*recv)(void*, void*, size_t, size_t*);
    void (*cleanup)(void*);
    const char* (*strerror)(int);
};
const Curl* curl() {
    static const Curl* const c = []() -> const Curl* {
        void* lib = nullptr;
        for (const char* n : {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so"})
            if ((lib = dlopen(n, RTLD_NOW | RTLD_LOCAL))) break;
        if (!lib) return nullptr;
        static Curl f;
        bool ok = true;
        auto sym = [&](auto& fn, const char* n) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, n));
            ok = ok && fn;
        };
        sym(f.global_init, "curl_global_init"), sym(f.init, "curl_easy_init"), sym(f.setopt, "curl_easy_setopt");
        sym(f.perform, "curl_easy_perform"), sym(f.getinfo, "curl_easy_getinfo"), sym(f.send, "curl_easy_send");
        sym(f.recv, "curl_easy_recv"), sym(f.cleanup, "curl_easy_cleanup"), sym(f.strerror, "curl_easy_strerror");
        if (!ok) return nullptr;
        f.global_init(GLOBAL_DEFAULT);
        return &f;
    }();
    return c;
}

struct Wire {
    void* h = nullptr;
    int fd = -1;

    std::string open(bool tls, const std::string& rest) {
        if (!curl()) return "no libcurl on this system";
        if (!(h = curl()->init())) return "libcurl didn't start";
        const std::string u = (tls ? "https://" : "http://") + rest;
        curl()->setopt(h, O_URL, u.c_str());
        curl()->setopt(h, O_NOSIGNAL, 1L);
        curl()->setopt(h, O_CONNECTTIMEOUT, long(kTimeoutMs / 1000));
        curl()->setopt(h, O_HTTP_VERSION, long(HTTP_1_1));   // the upgrade is HTTP/1.1's
        curl()->setopt(h, O_CONNECT_ONLY, 1L);
        if (const int e = curl()->perform(h)) return std::string("connecting: ") + curl()->strerror(e);
        if (curl()->getinfo(h, I_ACTIVESOCKET, &fd) || fd < 0) return "no connection";
        return "";
    }
    template <class Over> bool write(const std::string& s, Over over) {   // over: it has waited long enough
        size_t at = 0;
        while (at < s.size()) {
            size_t n = 0;
            const int e = curl()->send(h, s.data() + at, s.size() - at, &n);
            if (e && e != E_AGAIN) return false;
            at += n;
            if (!e) continue;
            if (over()) return false;
            pollfd p = {fd, POLLOUT, 0};
            poll(&p, 1, 100);
        }
        return true;
    }
    // what has arrived, waiting up to ms for something: 1 some, 0 none, -1 the end
    int read(std::string* onto, int ms) {
        char buf[16384];
        for (int turn = 0; turn < 2; ++turn) {
            size_t n = 0;
            const int e = curl()->recv(h, buf, sizeof buf, &n);
            if (!e && n) {
                onto->append(buf, n);
                return 1;
            }
            if (e != E_AGAIN) return -1;
            if (!turn) {
                pollfd p = {fd, POLLIN, 0};
                poll(&p, 1, ms);
            }
        }
        return 0;
    }
    ~Wire() {
        if (h) curl()->cleanup(h);
    }
};
void wire_start() { curl(); }   // its global start, on the caller's thread
#endif

struct Lin : Base {
    std::string url;
    std::unique_ptr<Wire> wire;   // the run's thread's alone
    std::string inbuf;            // received, not yet taken apart

    void close() override { ended("closed"); }

    static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

    bool write_all(const std::string& s) {
        return wire->write(s, [this, end = now() + kTimeoutMs / 1000.0] { return stop || now() > end; });
    }
    int read_some(int ms) { return wire->read(&inbuf, ms); }
    bool frame(int opcode, const std::string& body) {
        std::string f(1, char(0x80 | opcode));
        if (body.size() < 126) f += char(0x80 | body.size());
        else if (body.size() < 65536) f += char(0x80 | 126), f += char(body.size() >> 8), f += char(body.size());
        else return false;
        uint8_t mask[4];
        if (!ffcc::relaycrypto::random_bytes(mask, 4)) return false;
        f.append(reinterpret_cast<char*>(mask), 4);
        for (size_t i = 0; i < body.size(); ++i) f += char(body[i] ^ mask[i % 4]);
        return write_all(f);
    }

    std::string connect() {
        const bool tls = url.compare(0, 6, "wss://") == 0;
        const std::string rest = url.substr(tls ? 6 : 5);
        const size_t slash = rest.find('/');
        const std::string host = rest.substr(0, slash), path = slash == std::string::npos ? "/" : rest.substr(slash);
        wire = std::make_unique<Wire>();
        if (std::string why = wire->open(tls, rest); !why.empty()) return why;
        uint8_t k[18];
        if (!ffcc::relaycrypto::random_bytes(k, 16)) return "no random numbers";
        static const char d[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string key;
        k[16] = k[17] = 0;
        for (int i = 0; i < 18; i += 3) {
            const uint32_t v = uint32_t(k[i]) << 16 | uint32_t(k[i + 1]) << 8 | k[i + 2];
            for (int s = 18; s >= 0; s -= 6) key += d[v >> s & 63];
        }
        key.replace(22, 2, "==");
        if (!write_all("GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nUser-Agent: ffcc-pc\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key + "\r\n\r\n"))
            return "sending the request failed";
        const double end = now() + kTimeoutMs / 1000.0;
        size_t head;
        while ((head = inbuf.find("\r\n\r\n")) == std::string::npos) {
            if (inbuf.size() > 16384 || now() > end || stop || read_some(100) < 0) return "no answer";
        }
        // the accept header isn't checked: it only shows that the other side speaks WebSocket, and what follows is parsed
        // strictly either way
        if (inbuf.compare(0, 12, "HTTP/1.1 101")) return "it answered " + inbuf.substr(0, std::min<size_t>(inbuf.find('\r'), 40));
        inbuf.erase(0, head + 4);
        return "";
    }

    // one frame out of inbuf: 1 a message in *text (or a control frame handled), 0 not whole yet, -1 *why
    int take_frame(std::string* text, bool* whole, std::string* why) {
        *whole = false;
        const auto* b = reinterpret_cast<const uint8_t*>(inbuf.data());
        if (inbuf.size() < 2) return 0;
        const int op = b[0] & 15;
        const bool fin = b[0] & 0x80;
        uint64_t n = b[1] & 127;
        size_t at = 2;
        if (b[0] & 0x70 || b[1] & 0x80) return *why = "the relay sent a bad frame", -1;
        if (n >= 126) {
            const int k = n == 126 ? 2 : 8;
            if (inbuf.size() < size_t(2 + k)) return 0;
            n = 0;
            for (int i = 0; i < k; ++i) n = n << 8 | b[2 + i];
            at += k;
        }
        if (n > kMaxMessage || text->size() + n > kMaxMessage) return *why = "the relay sent too long a message", -1;
        if (inbuf.size() < at + n) return 0;
        const std::string body = inbuf.substr(at, n);
        inbuf.erase(0, at + n);
        if (op == 8) return *why = "the relay closed the connection", -1;
        if (op == 9) return frame(10, body.substr(0, 125)) ? 1 : (*why = "sending failed", -1);
        if (op == 10) return 1;
        if (op != 0 && op != 1) return *why = "the relay sent something else than text", -1;
        *text += body;
        *whole = fin;
        return 1;
    }

    void run() {
        std::string why = connect();
        if (why.empty() && opened()) {
            std::string text, t;
            double ping = now() + 30, heard = now();
            while (!stop && why.empty()) {
                while (why.empty() && next_out(&t)) {
                    if (!frame(1, t)) why = "sending failed";
                    sent();
                }
                if (now() > ping) {
                    ping = now() + 30;
                    if (!frame(9, "")) why = "sending failed";
                }
                const int r = read_some(50);
                if (r < 0) why = "the connection ended";
                if (r > 0) heard = now();
                if (now() - heard > 90) why = "the relay went silent";
                bool whole;
                while (why.empty() && take_frame(&text, &whole, &why) > 0)
                    if (whole) {
                        if (!received(std::move(text))) why = "the relay sends too much";
                        text.clear();
                    }
            }
        }
        ended(why.empty() ? "closed" : why);
        wire.reset();
    }
};
using Impl = Lin;

#endif

}  // namespace

bool good_url(const std::string& u) {
    if (u.size() > 200) return false;
    for (char c : u)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::strchr(":/.-_~", c)) || !c) return false;
    return loopback_url(u) || (u.compare(0, 6, "wss://") == 0 && u.size() > 9 && u[6] != '/');
}

std::shared_ptr<Socket> open(const std::string& url) {
    auto s = std::make_shared<Impl>();
    s->url = url;
#ifndef _WIN32
    wire_start();
#endif
    std::thread([s] { s->run(); }).detach();
    return s;
}

}  // namespace ffcc::websocket
