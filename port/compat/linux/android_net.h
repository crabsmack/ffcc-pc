// port/compat/linux/android_net.h: HTTPS and TLS on Android, whose system has no libcurl for apps: by Android's own code
// through Java (tools/android/.../Net.java), certificates and names checked there. Any thread may call; none of the game's.
#pragma once
#if defined(__ANDROID__)

#include <cstddef>
#include <string>

namespace ffcc::droid {

struct Answer {
    int status = 0;   // 0: none (error says why)
    std::string body, error;
};
Answer http(const std::string& url, const std::string& post, const std::string& type, const std::string& agent, int ms);

class Line {   // one connection
public:
    ~Line();
    std::string open(const std::string& host, int port, bool tls, int ms);   // "" when it is open, else why not
    bool send(const std::string& what);
    int receive(std::string* onto, int ms);   // bytes that came within ms; -1: the end
private:
    void* net_ = nullptr;
    void* buffer_ = nullptr;
};

}  // namespace ffcc::droid
#endif
