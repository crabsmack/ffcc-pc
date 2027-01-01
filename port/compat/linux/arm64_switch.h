// port/compat/linux/arm64_switch.h: the arm64 half of the three hand-written stack switches (the Android build,
// tools/android/build.py). The x86-64 ones are where they are used: win32_lite.cpp's ffcc_lite_switch, port/sdk/fiber.cpp's
// and port/gba/native/runtime.cpp's parks.
//
// AAPCS64 keeps x19-x28, the frame pointer x29, the return address x30 and the low halves of v8-v15 across a call; FPCR
// (rounding, flush to zero) goes along as MXCSR does on x86. x18 is Android's shadow call stack and is left alone.
#pragma once
#if defined(__aarch64__)

#define FFCC_ARM64_FRAME 176
#define FFCC_ARM64_SAVE                                                                         \
    "  sub sp, sp, #176\n"                                                                      \
    "  stp x19, x20, [sp, #0]\n  stp x21, x22, [sp, #16]\n  stp x23, x24, [sp, #32]\n"          \
    "  stp x25, x26, [sp, #48]\n  stp x27, x28, [sp, #64]\n  stp x29, x30, [sp, #80]\n"         \
    "  stp d8, d9, [sp, #96]\n  stp d10, d11, [sp, #112]\n  stp d12, d13, [sp, #128]\n"         \
    "  stp d14, d15, [sp, #144]\n  mrs x9, fpcr\n  str x9, [sp, #160]\n"
#define FFCC_ARM64_LOAD                                                                         \
    "  ldr x9, [sp, #160]\n  msr fpcr, x9\n"                                                    \
    "  ldp x19, x20, [sp, #0]\n  ldp x21, x22, [sp, #16]\n  ldp x23, x24, [sp, #32]\n"          \
    "  ldp x25, x26, [sp, #48]\n  ldp x27, x28, [sp, #64]\n  ldp x29, x30, [sp, #80]\n"         \
    "  ldp d8, d9, [sp, #96]\n  ldp d10, d11, [sp, #112]\n  ldp d12, d13, [sp, #128]\n"         \
    "  ldp d14, d15, [sp, #144]\n  add sp, sp, #176\n"

// void NAME(uint64_t* slot, void* to, void (*sw)(void*), void* side_top): the park. Everything the caller keeps goes on its
// own stack and the stack pointer into *slot; sw(to) runs on the side stack; resumed, the stack pointer is *slot's again.
#define FFCC_ARM64_PARK(NAME)                                                                   \
    __asm__(".text\n.globl " NAME "\n.type " NAME ", %function\n.p2align 4\n" NAME ":\n"        \
            FFCC_ARM64_SAVE                                                                     \
            "  mov x9, sp\n  str x9, [x0]\n  mov x19, x0\n  mov x0, x1\n  mov sp, x3\n"         \
            "  blr x2\n  ldr x9, [x19]\n  mov sp, x9\n"                                         \
            FFCC_ARM64_LOAD "  ret\n.size " NAME ", .-" NAME "\n")
#endif
