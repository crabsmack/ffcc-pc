// port/online/websocket.h: one WebSocket connection to a Nostr relay (gamelist.h), on threads of its own: opening, sending
// and closing never wait on the network. Windows: WinHTTP (the system's TLS and proxy settings). Linux: libcurl, loaded at
// run time as port/achievements/http.cpp does, for the TLS connection; Android: its own (compat/linux/android_net.h). The
// WebSocket protocol (RFC 6455) is here for both.
// Text messages only. A message over kMaxMessage, or more than kMaxWaiting of them unread, ends the connection.
#pragma once
#include <memory>
#include <string>

namespace ffcc::websocket {

constexpr size_t kMaxMessage = 64 * 1024;
constexpr size_t kMaxWaiting = 1000;

class Socket {
public:
    enum State { CONNECTING, OPEN, CLOSED };
    virtual ~Socket() = default;
    virtual State state(std::string* why = nullptr) = 0;   // why: CLOSED's reason
    virtual void send(const std::string& text) = 0;        // queued; dropped when CLOSED
    virtual size_t unsent() = 0;
    virtual bool take(std::string* text) = 0;              // the next message received
    virtual void close() = 0;                              // returns at once; the threads end by themselves
};

// wss://host[:port][/path]; ws:// (no TLS) on this PC only (127.0.0.1: the tests' relay)
bool good_url(const std::string& url);
std::shared_ptr<Socket> open(const std::string& url);

}  // namespace ffcc::websocket
