// tools/android/native/image.cpp: port/compat/linux/android_disc.h for Image.java
#include <jni.h>
#include <nod.h>

#include <vector>

#include "compat/linux/android_disc.h"

#define IMAGE(name) JNICALL Java_io_github_crabsmack_ffcc_Image_##name

extern "C" JNIEXPORT jlong IMAGE(nativeOpen)(JNIEnv*, jclass, jint fd, jboolean in_order) {
    return reinterpret_cast<jlong>(ffcc::droid::open_image(fd, in_order));
}
extern "C" JNIEXPORT jlong IMAGE(nativeSize)(JNIEnv*, jclass, jlong h) { return jlong(nod_disc_size(reinterpret_cast<NodHandle*>(h))); }
extern "C" JNIEXPORT void IMAGE(nativeClose)(JNIEnv*, jclass, jlong h) { nod_free(reinterpret_cast<NodHandle*>(h)); }
extern "C" JNIEXPORT jint IMAGE(nativeRead)(JNIEnv* env, jclass, jlong h, jlong at, jbyteArray to, jint off, jint n) {
    std::vector<jbyte> b(static_cast<size_t>(n));
    const jint got = jint(ffcc::droid::image_read(reinterpret_cast<NodHandle*>(h), uint64_t(at), b.data(), b.size()));
    if (got > 0) env->SetByteArrayRegion(to, off, got, b.data());
    return got;
}
