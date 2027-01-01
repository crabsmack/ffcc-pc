// port/compat/linux/android_entry.cpp: the one name libffcc.so gives its loader (tools/android/native/loader.cpp). The Android
// build compiles port/main.cpp's main as ffcc_main: a shared library has no main of its own.
#if defined(__ANDROID__)
#include <cstdlib>

#include "../../online/launcher_ui.h"
#include "android_app.h"
#include "android_java.h"

int ffcc_main(int argc, char** argv);
extern "C" __attribute__((visibility("default"))) int ffcc_android_main(int argc, char** argv) {
    if (const int r = launcher_entry(argc, argv); r >= 0) return r;   // main would end the process, its window still up
    if (std::getenv("FFCC_ANDROID_APP")) ffcc::droid::defaults();   // set by the app (tools/android/native/app_main.cpp)
    return ffcc::droid::java_run(ffcc_main, argc, argv);
}
#endif
