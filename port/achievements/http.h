/* http.h (from the X-Men 2 port's) - HTTPS requests for the RetroAchievements client (achievements.cpp, launcher.cpp): the
 * system's own HTTPS, WinHTTP on Windows, Java's on Android and libcurl loaded at run time on Linux, so the program
 * needs nothing new to start and a system without libcurl plays without achievements. */
#ifndef DK_HTTP_H
#define DK_HTTP_H

#include <functional>
#include <string>

struct HttpResult {
    int status = 0;        /* the HTTP status; 0: no answer (error says why) */
    std::string body;
    std::string error;
    std::string location;   /* a redirect's target, when it wasn't followed (http_download) */
};

/* false (and why) when this system has no HTTPS for us (Linux: no libcurl) */
bool http_available(std::string *why);

/* POST (post_data non-empty) or GET, with the given User-Agent; blocks (a 30 s timeout) */
HttpResult http_request(const std::string &url, const std::string &post_data, const std::string &content_type,
                        const std::string &user_agent);

/* A download: GET url, each piece of the body handed to data as it comes; false from it stops. No bound on the whole,
 * 30 s without a byte ends it. Every address, a redirect's too, is asked of allow first; stop is asked while nothing
 * comes (Linux; on Windows it waits out the 30 s). status 200 and no error: the server closed it in order (the caller
 * knows the size it wanted). */
HttpResult http_download(const std::string &url, const std::string &user_agent, const std::function<bool(const std::string &)> &allow,
                         const std::function<bool(const char *, size_t)> &data, const std::function<bool(void)> &stop);

/* http_request on a thread of its own; done runs on that thread */
void http_request_async(const std::string &url, const std::string &post_data, const std::string &content_type,
                        const std::string &user_agent, std::function<void(HttpResult)> done);

/* requests still running (achievements.cpp waits for them, briefly, at exit) */
int http_in_flight(void);

#endif
