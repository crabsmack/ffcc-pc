// os_misc.cpp: OSReport/OSVReport/OSFatal to the port's log, OSResetSystem (the soft reset hook), the reset switch, the
// console profile (boot info, SRAM, VI DTV) and the error-handler table. OSPanic is not here: the
// game defines its own (src/system.cpp:60), and a second definition would be a duplicate.
#include "internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

port_sdk_profile s_profile = {
    0x10000006u,  // Dolphin 2609b Boot_BS2Emu.cpp:260 writes Core::ConsoleType::LatestDevkit at 0x8000002C
    0x01800000u,  // 24 MB (Dolphin writes GetRamSizeReal() at 0x800000F0, Boot_BS2Emu.cpp:486)
    0u,           // VI DTV: Dolphin's component_plugged = SYSCONF IPL.PGS, 0 in a fresh user dir
    1u,           // SRAM flags 0x2C (Dolphin Sram.cpp:19): stereo
    0u,           // ... progressive scan off
    0u,           // English
    0u,           // reset button up
};

// The reset switch (OSGetResetButtonState): the taps the replay gives (virtual ticks since boot;
// each holds the switch down for 0.5 s, Dolphin's ProcessorInterface::ResetButton_Tap) and the
// SDK's debounce state (OSResetSW.c's statics: DOL .bss, so a soft reset clears them).
struct ResetSwitch {
    std::vector<int64_t> taps;
    bool down = false;
    BOOL last = FALSE;
    int64_t hold_up = 0, hold_down = 0;
    bool rebooted = false;
} s_reset_sw;

port_log_sink s_sink = nullptr;
void (*s_reset_hook)(int, uint32_t, int) = nullptr;
void (*s_exit_hook)(int, const char*) = nullptr;
std::string s_report;  // an OSReport line in progress (the game prints without newlines)

void default_sink(const char* line, size_t len) {
    std::fwrite(line, 1, len, stderr);
    std::fputc('\n', stderr);
}

void report_text(const char* text, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (text[i] == '\n') {
            port_sdk::log_line(s_report.data(), s_report.size());
            s_report.clear();
        } else {
            s_report.push_back(text[i]);
        }
    }
}

void vreport(const char* fmt, va_list ap) {
    char buf[1024];
    va_list ap2;
    va_copy(ap2, ap);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    if (size_t(n) < sizeof buf) {
        report_text(buf, size_t(n));
    } else {
        std::string big(size_t(n) + 1, '\0');
        std::vsnprintf(big.data(), big.size(), fmt, ap2);
        report_text(big.data(), size_t(n));
    }
    va_end(ap2);
}

} // namespace

namespace port_sdk {

void log_line(const char* text, size_t len) { (s_sink ? s_sink : default_sink)(text, len); }

void reset_switch_reboot() {
    s_reset_sw.down = false;
    s_reset_sw.last = FALSE;
    s_reset_sw.hold_up = s_reset_sw.hold_down = 0;
    s_reset_sw.rebooted = true;
}

void logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    log_line(buf, size_t(n) < sizeof buf ? size_t(n) : sizeof buf - 1);
}

void die(int code, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) log_line(buf, size_t(n) < sizeof buf ? size_t(n) : sizeof buf - 1);
    std::fflush(nullptr);
    if (s_exit_hook) s_exit_hook(code, n > 0 ? buf : "");
    std::_Exit(code);
}

} // namespace port_sdk

using namespace port_sdk;

extern "C" {

OSErrorHandler __OSErrorTable[17] = {};

port_sdk_profile* port_sdk_profile_get(void) { return &s_profile; }
void port_sdk_set_log_sink(port_log_sink sink) { s_sink = sink; }
void port_sdk_set_reset_hook(void (*hook)(int, uint32_t, int)) { s_reset_hook = hook; }
void port_sdk_set_exit_hook(void (*hook)(int, const char*)) { s_exit_hook = hook; }

void OSReport(const char* msg, ...) {
    va_list ap;
    va_start(ap, msg);
    vreport(msg, ap);
    va_end(ap);
}

void OSVReport(const char* msg, va_list list) { vreport(msg, list); }

// the SDK's (src/os/OS.c:600): the library version line, as the oracle's log shows it (AX, AI)
void OSRegisterVersion(const char* id) { OSReport("%s\n", id); }

void OSFatal(GXColor fg, GXColor bg, const char* msg) {
    (void)fg;
    (void)bg;
    if (!s_report.empty()) report_text("\n", 1);
    die(PORT_EXIT_FATAL, "OSFatal: %s", msg ? msg : "");
}

// The reset hook (port/main.cpp's soft reset) does not return; with none set (the SDK tests) the
// process exits clean, as before P2's soft reset.
void OSResetSystem(int reset, u32 resetCode, BOOL forceMenu) {
    if (!s_report.empty()) report_text("\n", 1);
    logf("OSResetSystem(reset=%d, code=0x%08x, forceMenu=%d)%s", reset, resetCode, forceMenu,
         s_reset_hook ? "" : ": exiting");
    if (s_reset_hook) s_reset_hook(reset, resetCode, forceMenu);
    std::fflush(nullptr);
    std::exit(PORT_EXIT_RESET);
}

// __OSReboot sets 0x800030E2, so after a restart OSGetResetCode is 0x80000000 (OSReset.c:284).
u32 OSGetResetCode() { return s_reset_sw.rebooted ? 0x80000000u : 0u; }

// The SDK's OSGetResetButtonState (FFCC-Decomp src/os/OSResetSW.c: the 100 us debounce, the
// 40 ms hold after release) over the virtual reset switch: PI_INTRCAUSE bit 16 is clear while a
// tap holds it down (port_sdk_add_reset_tap), or while the profile forces it.
BOOL OSGetResetButtonState(void) {
    BOOL enabled = OSDisableInterrupts();
    const int64_t now = g_now;
    BOOL state;
    bool down = s_profile.reset_button != 0;
    for (const auto& t : s_reset_sw.taps)
        if (now >= t && now < t + int64_t(OS_TIMER_CLOCK) / 2) down = true;
    auto& sw = s_reset_sw;
    if (down) {
        if (!sw.down) {
            sw.down = true;
            state = sw.hold_up ? TRUE : FALSE;
            sw.hold_down = now;
        } else {
            state = (sw.hold_up || int64_t(OSMicrosecondsToTicks(100)) < now - sw.hold_down) ? TRUE : FALSE;
        }
    } else if (sw.down) {
        sw.down = false;
        state = sw.last;
        sw.hold_up = state ? now : 0;
    } else if (sw.hold_up && now - sw.hold_up < int64_t(OSMillisecondsToTicks(40))) {
        state = TRUE;
    } else {
        state = FALSE;
        sw.hold_up = 0;
    }
    sw.last = state;
    OSRestoreInterrupts(enabled);
    return state;
}
BOOL OSGetResetSwitchState(void) { return OSGetResetButtonState(); }

void port_sdk_add_reset_tap(int64_t ticks_since_boot) { s_reset_sw.taps.push_back(ticks_since_boot); }

u32 OSGetConsoleType(void) { return s_profile.console_type; }
u32 OSGetConsoleSimulatedMemSize(void) { return s_profile.simulated_mem; }

u32 OSGetSoundMode(void) { return s_profile.sound_mode; }
void OSSetSoundMode(u32 mode) { s_profile.sound_mode = mode ? OS_SOUND_MODE_STEREO : OS_SOUND_MODE_MONO; }
u32 OSGetProgressiveMode(void) { return s_profile.progressive_mode; }
void OSSetProgressiveMode(u32 on) { s_profile.progressive_mode = on ? 1u : 0u; }
u8 OSGetLanguage(void) { return u8(s_profile.language); }
void OSSetLanguage(u8 language) { s_profile.language = language; }

OSErrorHandler OSSetErrorHandler(OSError error, OSErrorHandler handler) {
    if (error >= 17) return nullptr;
    BOOL e = OSDisableInterrupts();
    OSErrorHandler old = __OSErrorTable[error];
    __OSErrorTable[error] = handler;
    OSRestoreInterrupts(e);
    return old;
}

} // extern "C"
