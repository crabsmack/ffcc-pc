// vi.cpp: the VI retrace (the frame is owned by VIWaitForRetrace at 59.94 Hz).
//
// A field boundary happens every g_field_ticks of virtual time (675,675 ticks = 1/59.94 s):
// host completions released at that field are delivered, then the SDK's retrace handler runs
// (FFCC-Decomp src/vi/vi.c __VIRetraceHandler): count + 1, pre-retrace callback, the next frame
// buffer latched, post-retrace callback, the retrace queue woken. VIWaitForRetrace sleeps on
// that queue as the SDK's does, so other threads run while the main thread waits, and when every
// thread is blocked virtual time jumps to the boundary. Aurora defines VIInit, VIConfigure,
// VIConfigurePan, VIFlush and VIGetTvFormat; this file defines none of those.
#include "internal.h"

namespace {

u32 retraceCount = 0;
VIRetraceCallback PreCB = nullptr;
VIRetraceCallback PostCB = nullptr;
OSThreadQueue retraceQueue{nullptr, nullptr};
BOOL s_black = TRUE;  // the SDK's VIInit leaves the display black until VISetBlack(FALSE)
void* s_next_fb = nullptr;
void* s_current_fb = nullptr;
port_vi_hook s_on_wait = nullptr;
port_vi_hook s_on_retrace = nullptr;
port_vi_read_hook s_on_read = nullptr;
port_rb_field_hook s_rb_field = nullptr;   // the probe (port/p6/rb.cpp); null unless FFCC_RB_* is set

} // namespace

namespace port_sdk {

void vi_field_boundary() {
    if (s_rb_field) s_rb_field(g_fields + 1);
    g_fields++;
    irq_deliver(g_fields);
    g_stats.retraces++;
    IrqScope irq;
    retraceCount += 1;
    if (s_on_retrace) s_on_retrace(retraceCount);
    if (PreCB) PreCB(retraceCount);
    s_current_fb = s_next_fb;
    if (PostCB) PostCB(retraceCount);
    OSWakeupThread(&retraceQueue);
}

// The soft reset: the SDK's VI state is DOL .bss (vi.c); the field count is the hardware's and goes on.
void vi_reset() {
    retraceCount = 0;
    PreCB = PostCB = nullptr;
    retraceQueue = OSThreadQueue{nullptr, nullptr};
    s_black = TRUE;
    s_next_fb = s_current_fb = nullptr;
}

} // namespace port_sdk

using namespace port_sdk;

extern "C" {

void port_vi_set_hooks(port_vi_hook on_wait, port_vi_hook on_retrace) {
    s_on_wait = on_wait;
    s_on_retrace = on_retrace;
}

void port_vi_set_read_hook(port_vi_read_hook on_read) { s_on_read = on_read; }
void port_rb_set_field_hook(port_rb_field_hook fn) { s_rb_field = fn; }

void port_vi_init(void) { retraceCount = 0; }
uint32_t port_vi_fields(void) { return g_fields; }
int port_vi_black(void) { return s_black; }
void* port_vi_current_frame_buffer(void) { return s_current_fb; }

void VIWaitForRetrace(void) {
    PORT_ENTER("VIWaitForRetrace");
    if (s_on_read) s_on_read();
    if (s_on_wait) s_on_wait(retraceCount);
    BOOL e = OSDisableInterrupts();
    u32 count = retraceCount;
    do {
        OSSleepThread(&retraceQueue);
    } while (count == retraceCount);
    OSRestoreInterrupts(e);
}

u32 VIGetRetraceCount(void) {
    if (s_on_read) s_on_read();
    return retraceCount;
}

VIRetraceCallback VISetPreRetraceCallback(VIRetraceCallback cb) {
    VIRetraceCallback old = PreCB;
    BOOL e = OSDisableInterrupts();
    PreCB = cb;
    OSRestoreInterrupts(e);
    return old;
}

VIRetraceCallback VISetPostRetraceCallback(VIRetraceCallback cb) {
    VIRetraceCallback old = PostCB;
    BOOL e = OSDisableInterrupts();
    PostCB = cb;
    OSRestoreInterrupts(e);
    return old;
}

void VISetBlack(BOOL black) { s_black = black ? TRUE : FALSE; }

// The SDK latches the frame buffer at the retrace after VIFlush; Aurora's VIFlush is empty, so
// the latch happens at the next retrace after VISetNextFrameBuffer.
void VISetNextFrameBuffer(void* fb) { s_next_fb = fb; }
void* VIGetNextFrameBuffer(void) { return s_next_fb; }
void* VIGetCurrentFrameBuffer(void) { return s_current_fb; }

u32 VIGetDTVStatus(void) { return port_sdk_profile_get()->dtv_status & 1; }

} // extern "C"
