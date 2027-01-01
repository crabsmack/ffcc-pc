// tools/android/native/loader.cpp: the program that starts libffcc.so from a command line (tools/android/build.py; load.h).
//
//     ffcc [arguments of ffcc]      (libffcc.so beside it; LD_LIBRARY_PATH names their folder)
#include <jni.h>

#include "load.h"

// A program has no Java, and SDL's Android side asks Java for its storage folder, its assets and its events. This one answers
// every call with zero ("nothing there"), so a headless run goes on. In the app, the real one is there and none of this is.
static jlong JNICALL java_nothing() { return 0; }
static jint JNICALL java_no_frame(JNIEnv*, jint) { return JNI_ERR; }   // SDL's asset and storage calls give up here
static struct {
    const JNINativeInterface* env;   // a JNIEnv
    const JNIInvokeInterface* vm;    // a JavaVM
} g_java;
static jint JNICALL java_env(JavaVM*, void** env, ...) {
    *env = &g_java.env;
    return JNI_OK;
}
static JavaVM* java_none() {
    static void* env[sizeof(JNINativeInterface) / sizeof(void*)];
    static JNIInvokeInterface vm{};
    for (void*& f : env) f = reinterpret_cast<void*>(&java_nothing);
    reinterpret_cast<JNINativeInterface*>(env)->PushLocalFrame = &java_no_frame;
    vm.AttachCurrentThread = reinterpret_cast<decltype(vm.AttachCurrentThread)>(&java_env);
    vm.GetEnv = reinterpret_cast<decltype(vm.GetEnv)>(&java_env);
    vm.DetachCurrentThread = reinterpret_cast<decltype(vm.DetachCurrentThread)>(&java_nothing);
    g_java.env = reinterpret_cast<const JNINativeInterface*>(env);
    g_java.vm = &vm;
    return reinterpret_cast<JavaVM*>(&g_java.vm);
}

int main(int argc, char** argv) {
    char self[4096];
    const ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    self[n > 0 ? n : 0] = 0;
    std::string lib = self;
    lib = lib.substr(0, lib.rfind('/') + 1) + "libffcc.so";
    std::string why;
    void* h = load_at_base(lib.c_str(), why);
    if (!h) {
        std::fprintf(stderr, "[loader] %s\n", why.c_str());
        return 4;
    }
    auto* run = reinterpret_cast<int (*)(int, char**)>(dlsym(h, "ffcc_android_main"));
    if (!run) {
        std::fprintf(stderr, "[loader] %s\n", dlerror());
        return 4;
    }
    if (auto* load = reinterpret_cast<jint (*)(JavaVM*, void*)>(dlsym(h, "JNI_OnLoad"))) load(java_none(), nullptr);
    return run(argc, argv);
}
