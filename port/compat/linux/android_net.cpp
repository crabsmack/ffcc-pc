// port/compat/linux/android_net.cpp: see android_net.h
#if defined(__ANDROID__)
#include "android_net.h"

#include <SDL3/SDL_system.h>
#include <jni.h>

namespace ffcc::droid {
namespace {

constexpr jsize kBuffer = 16384;

JNIEnv* env() { return static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv()); }   // it attaches the thread, until the thread ends

struct Frame {   // the calls' objects let go together; a thread of the port's never returns to Java, which would do it
    JNIEnv* e = env();
    Frame() { e->PushLocalFrame(16); }
    ~Frame() {
        e->ExceptionClear();
        e->PopLocalFrame(nullptr);
    }
};

struct Java {
    jclass net = nullptr;
    jmethodID open, http, receive, send, close;
    jfieldID why, status, body;
};
// The app's class loader finds it: FindClass on a thread of the port's own knows only Android's classes
const Java& java() {
    static const Java j = [] {
        Frame f;
        Java n;
        const auto app = static_cast<jobject>(SDL_GetAndroidActivity());
        const jobject loader = f.e->CallObjectMethod(f.e->GetObjectClass(app), f.e->GetMethodID(f.e->FindClass("java/lang/Class"), "getClassLoader", "()Ljava/lang/ClassLoader;"));
        const auto c = static_cast<jclass>(f.e->CallObjectMethod(loader, f.e->GetMethodID(f.e->FindClass("java/lang/ClassLoader"), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"),
                                                                 f.e->NewStringUTF("io.github.crabsmack.ffcc.Net")));
        if (f.e->ExceptionCheck() || !c) return n;
        n.open = f.e->GetStaticMethodID(c, "open", "(Ljava/lang/String;IZI)Lio/github/crabsmack/ffcc/Net;");
        n.http = f.e->GetStaticMethodID(c, "http", "(Ljava/lang/String;[BLjava/lang/String;Ljava/lang/String;I)Lio/github/crabsmack/ffcc/Net;");
        n.receive = f.e->GetMethodID(c, "receive", "([BI)I");
        n.send = f.e->GetMethodID(c, "send", "([B)Z");
        n.close = f.e->GetMethodID(c, "close", "()V");
        n.why = f.e->GetFieldID(c, "why", "Ljava/lang/String;");
        n.status = f.e->GetFieldID(c, "status", "I");
        n.body = f.e->GetFieldID(c, "body", "[B");
        if (!f.e->ExceptionCheck()) n.net = static_cast<jclass>(f.e->NewGlobalRef(c));
        return n;
    }();
    return j;
}

jbyteArray bytes(JNIEnv* e, const std::string& s) {
    const jbyteArray a = e->NewByteArray(static_cast<jsize>(s.size()));
    if (a) e->SetByteArrayRegion(a, 0, static_cast<jsize>(s.size()), reinterpret_cast<const jbyte*>(s.data()));
    return a;
}
std::string why(JNIEnv* e, jobject net) {
    const auto s = static_cast<jstring>(e->GetObjectField(net, java().why));
    const char* c = s ? e->GetStringUTFChars(s, nullptr) : nullptr;
    std::string out = c ? c : "";
    if (c) e->ReleaseStringUTFChars(s, c);
    return out;
}

}  // namespace

Answer http(const std::string& url, const std::string& post, const std::string& type, const std::string& agent, int ms) {
    Answer a;
    if (!java().net) return a.error = "Android's network code isn't there", a;
    Frame f;
    const jobject n = f.e->CallStaticObjectMethod(java().net, java().http, f.e->NewStringUTF(url.c_str()), bytes(f.e, post), f.e->NewStringUTF(type.c_str()),
                                                  f.e->NewStringUTF(agent.c_str()), static_cast<jint>(ms));
    if (f.e->ExceptionCheck() || !n) return a.error = "the request failed", a;
    a.error = why(f.e, n);
    a.status = f.e->GetIntField(n, java().status);
    const auto b = static_cast<jbyteArray>(f.e->GetObjectField(n, java().body));
    a.body.resize(static_cast<size_t>(f.e->GetArrayLength(b)));
    f.e->GetByteArrayRegion(b, 0, static_cast<jsize>(a.body.size()), reinterpret_cast<jbyte*>(a.body.data()));
    return a;
}

std::string Line::open(const std::string& host, int port, bool tls, int ms) {
    if (!java().net) return "Android's network code isn't there";
    Frame f;
    const jobject n = f.e->CallStaticObjectMethod(java().net, java().open, f.e->NewStringUTF(host.c_str()), static_cast<jint>(port), static_cast<jboolean>(tls), static_cast<jint>(ms));
    if (f.e->ExceptionCheck() || !n) return "connecting failed";
    if (std::string no = why(f.e, n); !no.empty()) return no;
    net_ = f.e->NewGlobalRef(n);
    buffer_ = f.e->NewGlobalRef(f.e->NewByteArray(kBuffer));
    return net_ && buffer_ ? "" : "no memory";
}

bool Line::send(const std::string& what) {
    Frame f;
    const jbyteArray b = net_ ? bytes(f.e, what) : nullptr;
    return b && f.e->CallBooleanMethod(static_cast<jobject>(net_), java().send, b) && !f.e->ExceptionCheck();
}

int Line::receive(std::string* onto, int ms) {
    if (!net_ || !buffer_) return -1;
    Frame f;
    const auto b = static_cast<jbyteArray>(buffer_);
    const jint n = f.e->CallIntMethod(static_cast<jobject>(net_), java().receive, b, static_cast<jint>(ms));
    if (f.e->ExceptionCheck()) return -1;
    if (n <= 0) return n;
    const size_t at = onto->size();
    onto->resize(at + static_cast<size_t>(n));
    f.e->GetByteArrayRegion(b, 0, n, reinterpret_cast<jbyte*>(onto->data() + at));
    return n;
}

Line::~Line() {
    if (!net_ && !buffer_) return;
    Frame f;
    if (net_) f.e->CallVoidMethod(static_cast<jobject>(net_), java().close), f.e->ExceptionClear(), f.e->DeleteGlobalRef(static_cast<jobject>(net_));
    if (buffer_) f.e->DeleteGlobalRef(static_cast<jobject>(buffer_));
}

}  // namespace ffcc::droid
#endif
