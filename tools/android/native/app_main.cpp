// tools/android/native/app_main.cpp: libmain.so, the app's own small library (tools/android/build.py --app). SDL's activity
// loads it; it loads libffcc.so at its fixed address (load.h) and passes on what Java asks of it.
//
// The app's folder on shared storage (Android/data/<package>/files) stands for the program's: user/, the log, dev.env.
#include <android/log.h>
#include <jni.h>
#include <sys/stat.h>

#include <cstdlib>
#include <utility>
#include <vector>

#include "load.h"

#define SAY(...) __android_log_print(ANDROID_LOG_INFO, "ffcc", __VA_ARGS__)

static void* g_lib;
static std::string g_why, g_files, g_disc, g_name, g_about;
static std::vector<std::string> g_args;   // of the launcher or the game
static bool g_planned;                    // ... given: else a test's dev.env starts the game

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    JNIEnv* env = nullptr;
    vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_4);
    jclass game = env->FindClass("io/github/crabsmack/ffcc/GameActivity");
    auto path = jstring(env->GetStaticObjectField(game, env->GetStaticFieldID(game, "library", "Ljava/lang/String;")));
    const char* lib = env->GetStringUTFChars(path, nullptr);
    g_lib = load_at_base(lib, g_why);
    setenv("FFCC_PIPELINE_SEED", std::string(lib, std::strrchr(lib, '/')).c_str(), 1);   // the list of shaders lies beside it
    env->ReleaseStringUTFChars(path, lib);
    if (!g_lib) {   // GameActivity.loaded() says so on the screen
        __android_log_print(ANDROID_LOG_ERROR, "ffcc", "%s", g_why.c_str());
        return JNI_VERSION_1_4;
    }
    SAY("libffcc.so at 0x%llx", (unsigned long long)FFCC_BASE);
    auto* load = reinterpret_cast<jint (*)(JavaVM*, void*)>(dlsym(g_lib, "JNI_OnLoad"));   // SDL's: its Java functions
    return load ? load(vm, reserved) : JNI_VERSION_1_4;
}

// Why the game's library didn't load, for the screen; null: it did.
extern "C" JNIEXPORT jstring JNICALL Java_io_github_crabsmack_ffcc_GameActivity_nativeWhy(JNIEnv* env, jclass) {
    return g_lib ? nullptr : env->NewStringUTF(g_why.c_str());
}

// Java looks for a class's native functions only in libraries it loaded itself, so Aurora's one is passed on.
extern "C" JNIEXPORT void JNICALL Java_dev_encounter_aurora_AuroraSurface_nativeSetSurfaceReady(JNIEnv* env, jclass c, jboolean ready) {
    static auto* f = reinterpret_cast<void (*)(JNIEnv*, jclass, jboolean)>(
        g_lib ? dlsym(g_lib, "Java_dev_encounter_aurora_AuroraSurface_nativeSetSurfaceReady") : nullptr);
    if (f) f(env, c, ready);
}

extern "C" JNIEXPORT void JNICALL Java_io_github_crabsmack_ffcc_GameActivity_nativeFiles(JNIEnv* env, jclass, jstring dir, jstring disc, jstring name, jstring about, jobjectArray args) {
    const auto text = [&](jstring from) {
        const char* s = env->GetStringUTFChars(from, nullptr);
        const std::string t = s ? s : "";
        env->ReleaseStringUTFChars(from, s);
        return t;
    };
    g_disc = text(disc), g_name = text(name), g_about = text(about);
    g_planned = args != nullptr;
    for (jsize i = 0; args && i < env->GetArrayLength(args); ++i) g_args.push_back(text(jstring(env->GetObjectArrayElement(args, i))));
    g_files = text(dir);   // last: SDL_main looks at it
}

extern "C" JNIEXPORT void JNICALL Java_io_github_crabsmack_ffcc_TouchControls_nativeTouch(JNIEnv*, jclass, jboolean shown, jint buttons, jint x, jint y) {
    static auto* f = reinterpret_cast<void (*)(int, int, int, int)>(g_lib ? dlsym(g_lib, "ffcc_android_touch") : nullptr);
    if (f) f(shown, buttons, x, y);
}

extern "C" JNIEXPORT void JNICALL Java_io_github_crabsmack_ffcc_GameActivity_nativeAway(JNIEnv*, jclass, jboolean out) {
    static auto* f = reinterpret_cast<void (*)(int)>(g_lib ? dlsym(g_lib, "ffcc_android_away") : nullptr);
    if (f) f(out);
}

extern "C" JNIEXPORT void JNICALL Java_io_github_crabsmack_ffcc_TouchControls_nativeSaw(JNIEnv* env, jclass, jstring what) {
    static auto* f = reinterpret_cast<void (*)(const char*)>(g_lib ? dlsym(g_lib, "ffcc_android_saw") : nullptr);
    const char* s = f ? env->GetStringUTFChars(what, nullptr) : nullptr;
    if (!s) return;
    f(s);
    env->ReleaseStringUTFChars(what, s);
}

// dev.env (launcher.env for the launcher) in the app's folder (testing: adb push): KEY=VALUE lines
static void dev_env(const char* name) {
    FILE* f = std::fopen(name, "r");
    if (!f) return;
    char line[2048];
    while (std::fgets(line, sizeof line, f)) {
        line[std::strcspn(line, "\r\n")] = 0;
        char* eq = std::strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
    }
    std::fclose(f);
}

extern "C" JNIEXPORT int SDL_main(int, char**) {   // on SDL's own thread
    if (!g_lib || g_files.empty() || chdir(g_files.c_str())) {
        __android_log_print(ANDROID_LOG_ERROR, "ffcc", "not started: %s", g_lib ? "no files folder" : g_why.c_str());
        return 4;
    }
    const bool launcher = !g_args.empty() && g_args[0] == "--launcher";
    std::freopen(launcher ? "launcher.log" : "ffcc.log", "w", stdout);
    dup2(fileno(stdout), fileno(stderr));
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IOLBF, 0);
    std::printf("%s\n", g_about.c_str());
    if (!g_cut.empty()) std::printf("[android] %s\n", g_cut.c_str());
    setenv("FFCC_USER_DIR", (g_files + "/user").c_str(), 1);
    mkdir((g_files + "/user").c_str(), 0770);
    if (!g_disc.empty()) setenv("FFCC_DISC", g_disc.c_str(), 1);
    if (!g_name.empty()) setenv("FFCC_DISC_NAME", g_name.c_str(), 1);
    setenv("FFCC_FULLSCREEN", "1", 1);   // without it Android's bars lie over the picture
    setenv("TMPDIR", g_files.c_str(), 0);
    if (!g_planned) setenv("FFCC_ANDROID_APP", "1", 1);   // the options as a phone starts with them; a plan names its own
    if (!launcher) {
        setenv("FFCC_STATUS_JSON", (g_files + "/status.json").c_str(), 1);   // how it ended, for StartActivity
        unlink("status.json");
    }
    dev_env(launcher ? "launcher.env" : "dev.env");
    auto* run = reinterpret_cast<int (*)(int, char**)>(dlsym(g_lib, "ffcc_android_main"));
    g_args.insert(g_args.begin(), "ffcc");
    std::vector<char*> av;
    for (std::string& s : g_args) av.push_back(s.data());
    av.push_back(nullptr);
    const int rc = run ? run(int(av.size()) - 1, av.data()) : 4;
    SAY("ended with %d", rc);
    std::fflush(nullptr);
    if (launcher) return rc;   // LauncherActivity ends its process once its window is gone
    _exit(rc);   // the game's state is made once a process; Android would start the next session in this one
}
