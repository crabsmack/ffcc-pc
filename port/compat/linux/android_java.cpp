// port/compat/linux/android_java.cpp: see android_java.h. JNIEnv's table of functions, for the game's thread, is replaced by one
// of small steps in the same order: each looks at the stack pointer, and a call from another stack than the thread's own goes on
// there. SDL's own callers stay as they are, and a new one can't be forgotten.
#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#include <pthread.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../../status.h"
#include "android_java.h"
#include "win/windows.h"

extern "C" {
struct FfccJava {   // the steps below read it by its offsets
    uintptr_t low, high;                // 0, 8: the thread's own stack
    const void* const* real;            // 16: Android's table
    uintptr_t stack;                    // 24: where a moved call runs; 0: it stays
};
__attribute__((used, visibility("hidden"))) FfccJava ffcc_java{};
extern const char ffcc_java_steps[];
__attribute__((used, visibility("hidden"))) void ffcc_java_before(JNIEnv* env, uintptr_t slot8, uintptr_t sp, uintptr_t* frame);
__attribute__((used, visibility("hidden"))) void ffcc_java_after(const uintptr_t* saved, uintptr_t* frame);   // the arguments, then [kWhich]
}

// 256: more than jni.h names, as Android's own code on this thread may be newer than it
#if defined(__aarch64__)
// x16: which step; x9-x15, x17: free at a call
__asm__(".text\n.p2align 4\n.hidden ffcc_java_steps\n.globl ffcc_java_steps\nffcc_java_steps:\n"
        ".rept 256\n  adr x16, .\n  b ffcc_java_step\n.endr\n"
        ".type ffcc_java_step,%function\nffcc_java_step:\n"
        "  adrp x9, ffcc_java\n  add x9, x9, :lo12:ffcc_java\n"
        "  adrp x10, ffcc_java_steps\n  add x10, x10, :lo12:ffcc_java_steps\n"
        "  sub x16, x16, x10\n"
        "  ldp x11, x12, [x9]\n  ldr x13, [x9, #16]\n  ldr x17, [x13, x16]\n"
        "  mov x14, sp\n  cmp x14, x11\n  b.lo 1f\n  cmp x14, x12\n  b.hs 1f\n  br x17\n"
        "1: stp x29, x30, [sp, #-32]!\n  stp x19, x20, [sp, #16]\n  mov x29, sp\n  mov x19, sp\n  mov x20, x17\n"
        "  ldr x12, [x9, #24]\n  cbz x12, 2f\n  mov sp, x12\n"
        // [sp]: 128 bytes for the arguments past the registers (SDL's longest call has 5), 128: x0-x8, the step, q0-q7; 336: the result
        "2: sub sp, sp, #352\n"
        "  stp x0, x1, [sp, #128]\n  stp x2, x3, [sp, #144]\n  stp x4, x5, [sp, #160]\n  stp x6, x7, [sp, #176]\n  stp x8, x16, [sp, #192]\n"
        "  stp q0, q1, [sp, #208]\n  stp q2, q3, [sp, #240]\n  stp q4, q5, [sp, #272]\n  stp q6, q7, [sp, #304]\n"
        "  mov x1, x16\n  mov x2, x14\n  mov x3, x29\n  bl ffcc_java_before\n"
        "  ldp x9, x10, [x19, #32]\n  stp x9, x10, [sp]\n  ldp x9, x10, [x19, #48]\n  stp x9, x10, [sp, #16]\n"
        "  ldp x9, x10, [x19, #64]\n  stp x9, x10, [sp, #32]\n  ldp x9, x10, [x19, #80]\n  stp x9, x10, [sp, #48]\n"
        "  ldp x9, x10, [x19, #96]\n  stp x9, x10, [sp, #64]\n  ldp x9, x10, [x19, #112]\n  stp x9, x10, [sp, #80]\n"
        "  ldp x9, x10, [x19, #128]\n  stp x9, x10, [sp, #96]\n  ldp x9, x10, [x19, #144]\n  stp x9, x10, [sp, #112]\n"
        "  ldp x0, x1, [sp, #128]\n  ldp x2, x3, [sp, #144]\n  ldp x4, x5, [sp, #160]\n  ldp x6, x7, [sp, #176]\n  ldr x8, [sp, #192]\n"
        "  ldp q0, q1, [sp, #208]\n  ldp q2, q3, [sp, #240]\n  ldp q4, q5, [sp, #272]\n  ldp q6, q7, [sp, #304]\n"
        "  blr x20\n"
        "  str x0, [sp, #336]\n  str d0, [sp, #344]\n  add x0, sp, #128\n  mov x1, x29\n  bl ffcc_java_after\n"
        "  ldr x0, [sp, #336]\n  ldr d0, [sp, #344]\n"
        "  mov sp, x19\n  ldp x19, x20, [sp, #16]\n  ldp x29, x30, [sp], #32\n  ret\n"
        ".size ffcc_java_step, .-ffcc_java_step\n");
constexpr size_t kStep = 8, kWhich = 9;
#else
// x86_64 (the emulator's own processor): r10: which step; r11: free at a call; al: a variadic call's count of vector registers
__asm__(".text\n.p2align 4\n.hidden ffcc_java_steps\n.globl ffcc_java_steps\nffcc_java_steps:\n"
        ".rept 256\n  leaq (%rip), %r10\n  jmp ffcc_java_step\n  .p2align 4\n.endr\n"
        ".type ffcc_java_step,@function\nffcc_java_step:\n"
        "  leaq ffcc_java_steps+7(%rip), %r11\n  subq %r11, %r10\n  shrq $1, %r10\n"
        "  leaq ffcc_java(%rip), %r11\n"
        "  cmpq (%r11), %rsp\n  jb 1f\n  cmpq 8(%r11), %rsp\n  jae 1f\n"
        "  movq 16(%r11), %r11\n  jmpq *(%r11,%r10)\n"
        "1: pushq %rbp\n  movq %rsp, %rbp\n  pushq %rbx\n  pushq %r12\n"
        "  movq 16(%r11), %rbx\n  movq (%rbx,%r10), %rbx\n"
        "  cmpq $0, 24(%r11)\n  je 2f\n  movq 24(%r11), %rsp\n"
        // as above: 0: the arguments past the registers, 128: the registers, rax, the step, xmm0-7; 320: the result
        "2: andq $-16, %rsp\n  subq $336, %rsp\n"
        "  movq %rdi, 128(%rsp)\n  movq %rsi, 136(%rsp)\n  movq %rdx, 144(%rsp)\n  movq %rcx, 152(%rsp)\n  movq %r8, 160(%rsp)\n"
        "  movq %r9, 168(%rsp)\n  movq %rax, 176(%rsp)\n  movq %r10, 184(%rsp)\n"
        "  movaps %xmm0, 192(%rsp)\n  movaps %xmm1, 208(%rsp)\n  movaps %xmm2, 224(%rsp)\n  movaps %xmm3, 240(%rsp)\n"
        "  movaps %xmm4, 256(%rsp)\n  movaps %xmm5, 272(%rsp)\n  movaps %xmm6, 288(%rsp)\n  movaps %xmm7, 304(%rsp)\n"
        "  movq %r10, %rsi\n  leaq 8(%rbp), %rdx\n  movq %rbp, %rcx\n  callq ffcc_java_before\n"
        "  .set ffcc_at, 0\n  .rept 16\n  movq 16+ffcc_at(%rbp), %rax\n  movq %rax, ffcc_at(%rsp)\n  .set ffcc_at, ffcc_at+8\n  .endr\n"
        "  movq 128(%rsp), %rdi\n  movq 136(%rsp), %rsi\n  movq 144(%rsp), %rdx\n  movq 152(%rsp), %rcx\n  movq 160(%rsp), %r8\n"
        "  movq 168(%rsp), %r9\n  movq 176(%rsp), %rax\n"
        "  movaps 192(%rsp), %xmm0\n  movaps 208(%rsp), %xmm1\n  movaps 224(%rsp), %xmm2\n  movaps 240(%rsp), %xmm3\n"
        "  movaps 256(%rsp), %xmm4\n  movaps 272(%rsp), %xmm5\n  movaps 288(%rsp), %xmm6\n  movaps 304(%rsp), %xmm7\n"
        "  callq *%rbx\n"
        "  movq %rax, 320(%rsp)\n  movsd %xmm0, 328(%rsp)\n  leaq 128(%rsp), %rdi\n  movq %rbp, %rsi\n  callq ffcc_java_after\n"
        "  movq 320(%rsp), %rax\n  movsd 328(%rsp), %xmm0\n"
        "  leaq -16(%rbp), %rsp\n  popq %r12\n  popq %rbx\n  popq %rbp\n  retq\n"
        ".size ffcc_java_step, .-ffcc_java_step\n");
constexpr size_t kStep = 16, kWhich = 7;
#endif

namespace ffcc::droid {
namespace {
constexpr size_t kSlots = 256;
const void* s_steps[kSlots];
bool s_moved = false, s_all = false;
uintptr_t s_low = 0, s_high = 0;   // the thread's own stack, also when s_all has every call looked at

constexpr size_t at(size_t offset) { return offset / sizeof(void*); }
bool may_be_pending(size_t slot) {   // what JNI lets a caller do with an exception it still has to take
    using T = JNINativeInterface;
    for (const size_t o : {offsetof(T, ExceptionOccurred), offsetof(T, ExceptionDescribe), offsetof(T, ExceptionClear), offsetof(T, ExceptionCheck),
                           offsetof(T, DeleteLocalRef), offsetof(T, DeleteGlobalRef), offsetof(T, DeleteWeakGlobalRef), offsetof(T, PopLocalFrame),
                           offsetof(T, MonitorExit), offsetof(T, ReleaseStringChars), offsetof(T, ReleaseStringUTFChars),
                           offsetof(T, ReleaseStringCritical), offsetof(T, ReleasePrimitiveArrayCritical)})
        if (slot == at(o)) return true;
    return slot >= at(offsetof(T, ReleaseBooleanArrayElements)) && slot <= at(offsetof(T, ReleaseDoubleArrayElements));
}

void chain(const char* what, size_t slot, uintptr_t sp, uintptr_t* frame) {   // who called, for the link map
    std::fprintf(stderr, "[android] a Java call %s: function %zu, stack %p, from", what, slot, reinterpret_cast<void*>(sp));
    const uintptr_t low = sp - 64, high = sp + (1u << 20);
    for (int i = 0; i < 24 && reinterpret_cast<uintptr_t>(frame) >= low && reinterpret_cast<uintptr_t>(frame) < high; ++i) {
        std::fprintf(stderr, " %p", reinterpret_cast<void*>(frame[1]));
        if (frame[0] <= reinterpret_cast<uintptr_t>(frame)) break;
        frame = reinterpret_cast<uintptr_t*>(frame[0]);
    }
    std::fputc('\n', stderr);
}

struct Game {
    int (*fn)(int, char**);
    int argc;
    char** argv;
    int rc;
    void* back;
};
void WINAPI game_main(void* p) {
    auto* g = static_cast<Game*>(p);
    g->rc = g->fn(g->argc, g->argv);
    SwitchToFiber(g->back);
}
}  // namespace

int java_run(int (*game)(int, char**), int argc, char** argv) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    pthread_attr_t attr;
    void* low = nullptr;
    size_t size = 0;
    if (!env || pthread_getattr_np(pthread_self(), &attr)) return game(argc, argv);
    pthread_attr_getstack(&attr, &low, &size);
    pthread_attr_destroy(&attr);
    ffcc_java.low = reinterpret_cast<uintptr_t>(low);
    ffcc_java.high = ffcc_java.low + size;
    ffcc_java.real = reinterpret_cast<const void* const*>(env->functions);
    for (size_t i = 0; i < kSlots; ++i) s_steps[i] = ffcc_java_steps + i * kStep;
    std::memcpy(s_steps, ffcc_java.real, 4 * sizeof(void*));   // reserved, not functions
    env->functions = reinterpret_cast<const JNINativeInterface*>(s_steps);
    s_low = ffcc_java.low, s_high = ffcc_java.high;
    const char* off = std::getenv("FFCC_JAVA_STACK");
    if (off && !std::strcmp(off, "log")) s_all = true, ffcc_java.low = ffcc_java.high = 0;
    if (off && (s_all || !std::strcmp(off, "0"))) return game(argc, argv);
    s_moved = true;
    std::fprintf(stderr, "[android] Java calls run on the thread's own stack\n");   // emurun.py --app reads it
    ffcc_java.stack = (reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) - 0x10000) & ~uintptr_t(15);   // under this frame and the switch's
    Game g{game, argc, argv, 0, ConvertThreadToFiber(nullptr)};
    SwitchToFiber(CreateFiberEx(0, 8u << 20, 0, &game_main, &g));
    return g.rc;
}
}  // namespace ffcc::droid

// On the thread's own stack when the call moves there
void ffcc_java_before(JNIEnv* env, uintptr_t slot8, uintptr_t sp, uintptr_t* frame) {
    using namespace ffcc::droid;
    const size_t slot = slot8 / sizeof(void*);
    const auto* real = reinterpret_cast<const JNINativeInterface*>(ffcc_java.real);
    static int said = 0;
    ffcc::status::count("java_calls", s_moved ? "moved" : "foreign");
    if (s_all && sp >= s_low && sp < s_high) {
        static uintptr_t deepest = 0;
        if (s_high - sp > deepest) {
            deepest = s_high - sp;
            std::fprintf(stderr, "[android] deepest Java call so far: %zu KB of %zu\n", size_t(deepest >> 10), size_t((s_high - s_low) >> 10));
            chain("on the thread's own stack", slot, sp, frame);
        }
    } else if (!s_moved && ++said <= 200) chain("from a foreign stack", slot, sp, frame);
    if (may_be_pending(slot) || !real->ExceptionCheck(env)) return;
    ffcc::status::count("java_calls", "left_pending");
    chain("finds the last failed one's exception, which nobody took", slot, sp, frame);
    real->ExceptionClear(env);   // Android ends the app at the next call else
}

// A call that failed says so here: SDL looks at few of them
void ffcc_java_after(const uintptr_t* saved, uintptr_t* frame) {
    using namespace ffcc::droid;
    using T = JNINativeInterface;
    auto* env = reinterpret_cast<JNIEnv*>(saved[0]);
    const size_t slot = saved[kWhich] / sizeof(void*);
    const auto* real = reinterpret_cast<const T*>(ffcc_java.real);
    if (may_be_pending(slot) || !real->ExceptionCheck(env)) return;
    ffcc::status::count("java_calls", "failed");
    static int said = 0;
    if (++said > 20) return;
    chain("failed", slot, reinterpret_cast<uintptr_t>(frame), frame);
    if (!s_moved) return;   // nothing more works on this stack
    const jthrowable why = real->ExceptionOccurred(env);
    real->ExceptionClear(env);
    const auto print = [&](jobject s) {
        const char* c = s && !real->ExceptionCheck(env) ? real->GetStringUTFChars(env, static_cast<jstring>(s), nullptr) : nullptr;
        if (c) std::fprintf(stderr, "[android]   %s\n", c), real->ReleaseStringUTFChars(env, static_cast<jstring>(s), c);
        real->ExceptionClear(env);
    };
    const bool fixed = slot >= at(offsetof(T, CallStaticObjectMethod)) && slot <= at(offsetof(T, CallStaticVoidMethodA));
    if (real->PushLocalFrame(env, 16)) real->ExceptionClear(env);
    else {
        if (fixed || (slot >= at(offsetof(T, CallObjectMethod)) && slot <= at(offsetof(T, CallVoidMethodA)))) {   // (env, class or object, method, ...)
            const auto on = reinterpret_cast<jobject>(saved[1]);
            const jobject m = real->ToReflectedMethod(env, fixed ? static_cast<jclass>(on) : real->GetObjectClass(env, on), reinterpret_cast<jmethodID>(saved[2]), fixed);
            if (m) print(real->CallObjectMethod(env, m, real->GetMethodID(env, real->GetObjectClass(env, m), "toString", "()Ljava/lang/String;")));
        }
        const jclass log = real->FindClass(env, "android/util/Log");
        if (log) print(real->CallStaticObjectMethod(env, log, real->GetStaticMethodID(env, log, "getStackTraceString", "(Ljava/lang/Throwable;)Ljava/lang/String;"), why));
        real->PopLocalFrame(env, nullptr);
    }
    std::fflush(stderr);
    real->Throw(env, why);   // the caller may look
    real->DeleteLocalRef(env, why);
}
#endif
