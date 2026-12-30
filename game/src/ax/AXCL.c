#include <dolphin.h>
#include <dolphin/ax.h>

#include "dolphin/ax/__ax.h"

#if !TARGET_PC
static u16 __AXCommandList[2][384];
#endif

static u32 __AXCommandListPosition;
#if !TARGET_PC
static u16* __AXClWrite;
#endif
static u32 __AXCommandListCycles;
static u32 __AXCompressor;
u32 __AXClMode;

u32 __AXGetCommandListCycles(void) {
    return __AXCommandListCycles;
}
#if TARGET_PC
// The command list as host pointers (__ax.h): two lists, the one built last frame is handed out
// while the next is built, as __AXGetCommandListAddress / __AXNextFrame alternate below.
static AXHostCommandList __AXHostCommandList[2];

const AXHostCommandList* __AXGetHostCommandList(void) {
    const AXHostCommandList* cl = &__AXHostCommandList[__AXCommandListPosition];
    __AXCommandListPosition += 1;
    __AXCommandListPosition &= 1;
    return cl;
}

// __AXNextFrame below, command for command: the same DSP cycle count (__AXSyncPBs budgets voices
// against it), the same AUX getters, the same omissions when no AUX callback is registered.
void __AXNextFrame(void* sbuffer, void* buffer) {
    AXHostCommandList* cl = &__AXHostCommandList[__AXCommandListPosition];
    s32* p;

    __AXCommandListCycles = 0x1A9;
    cl->studio = __AXGetStudioPtr();
    __AXCommandListCycles += 0x2E44;
    cl->mode = __AXClMode;
    cl->sbuffer = (s32*)sbuffer;
    switch (__AXClMode) {
    case 0:
        __AXCommandListCycles += 0x546;
        break;
    case 1:
        __AXCommandListCycles += 0x5E6;
        break;
    default:
        break;
    }
    cl->pbs = __AXGetPBs();
    cl->auxAWrite = cl->auxARead = cl->auxBWrite = cl->auxBRead = NULL;
    if (__AXClMode == 2) {
        // DPL2 (CMD 0x13 / 0x10) is P4's (surround out of G1): counted cycles only
        if (__AXGetAuxAInputPtr() != NULL) {
            __AXCommandListCycles += 0xDED;
        }
        __AXCommandListCycles += 0xDED;
    } else {
        p = __AXGetAuxAInputPtr();
        if (p != NULL) {
            cl->auxAWrite = p;
            cl->auxARead = __AXGetAuxAOutputPtr();
            __AXCommandListCycles += 0xDED;
        }
        p = __AXGetAuxBInputPtr();
        if (p != NULL) {
            __AXCommandListCycles += 0xDED;
            cl->auxBWrite = p;
            cl->auxBRead = __AXGetAuxBOutputPtr();
        }
    }
    cl->compressor = __AXCompressor;
    if (__AXCompressor) {
        __AXCommandListCycles += 0xBB8;
    }
    cl->out = (s16*)buffer;
    __AXCommandListCycles += 0x2710;
    __AXCommandListCycles += 2;
}
#else

u32 __AXGetCommandListAddress(void) {
    u32 address;

    address = (u32)&__AXCommandList[__AXCommandListPosition][0];
    __AXCommandListPosition += 1;
    __AXCommandListPosition &= 1;
    __AXClWrite = (void*)&__AXCommandList[__AXCommandListPosition][0];
    return address;
}

void __AXWriteToCommandList(u16 data) {
    *__AXClWrite = data;
    __AXClWrite++;
}

void __AXNextFrame(void* sbuffer, void* buffer) {
    u32 data;
    u16* pCommandList;

    __AXCommandListCycles = 0x1A9;
    pCommandList = __AXClWrite;
    data = __AXGetStudio();
    __AXWriteToCommandList(0);
    __AXWriteToCommandList((u16)(data >> 0x10));
    __AXWriteToCommandList((u16)(data));
    __AXCommandListCycles += 0x2E44;

    switch (__AXClMode) {
    case 0:
        __AXWriteToCommandList(7);
        __AXWriteToCommandList((u16)((u32)sbuffer >> 0x10));
        __AXWriteToCommandList((u32)sbuffer);
        __AXCommandListCycles += 0x546;
        break;
    case 1:
        __AXWriteToCommandList(0x11);
        __AXWriteToCommandList((u16)((u32)sbuffer >> 0x10));
        __AXWriteToCommandList((u32)sbuffer);
        __AXCommandListCycles += 0x5E6;
        break;
    case 2:
        break;
    default:
        ASSERTMSGLINE(193, 0, "Unknown AX mode!");
    }

    data = (u32)__AXGetPBs();
    __AXWriteToCommandList(2);
    __AXWriteToCommandList((u16)(data >> 0x10));
    __AXWriteToCommandList((u16)data);
    __AXWriteToCommandList(3);

    if (__AXClMode == 2) {
        __AXGetAuxAInput(&data);
        if (data != 0) {
            __AXWriteToCommandList(0x13);
            __AXWriteToCommandList(data >> 0x10);
            __AXWriteToCommandList((u16)data);
            __AXGetAuxAInputDpl2(&data);
            __AXWriteToCommandList(data >> 0x10);
            __AXWriteToCommandList((u16)data);
            __AXGetAuxAOutput(&data);
            __AXWriteToCommandList(data >> 0x10);
            __AXWriteToCommandList((u16)data);
            __AXGetAuxAOutputDpl2R(&data);
            __AXWriteToCommandList(data >> 0x10);
            __AXWriteToCommandList((u16)data);
            __AXGetAuxAOutputDpl2Ls(&data);
            __AXWriteToCommandList(data >> 0x10);
            __AXWriteToCommandList((u16)data);
            __AXGetAuxAOutputDpl2Rs(&data);
            __AXWriteToCommandList(data >> 0x10);
            __AXWriteToCommandList((u16)data);
            __AXCommandListCycles += 0xDED;
        }
        __AXWriteToCommandList(0x10);
        __AXGetAuxBForDPL2(&data);
        __AXWriteToCommandList(data >> 0x10);
        __AXWriteToCommandList((u16)data);
        __AXGetAuxBOutputDPL2(&data);
        __AXWriteToCommandList(data >> 0x10);
        __AXWriteToCommandList((u16)data);
        __AXCommandListCycles += 0xDED;
    } else {
        __AXGetAuxAInput(&data);

        if (data != 0) {
            __AXWriteToCommandList(4);
            __AXWriteToCommandList((u16)(data >> 0x10));
            __AXWriteToCommandList((u16)data);
            __AXGetAuxAOutput(&data);
            __AXWriteToCommandList((u16)(data >> 0x10));
            __AXWriteToCommandList((u16)data);
            __AXCommandListCycles += 0xDED;
        }

        __AXGetAuxBInput(&data);
        if (data != 0) {
            __AXWriteToCommandList(5);
            __AXCommandListCycles += 0xDED;
            __AXWriteToCommandList((u16)(data >> 0x10));
            __AXWriteToCommandList((u16)data);
            __AXGetAuxBOutput(&data);
            __AXWriteToCommandList((u16)(data >> 0x10));
            __AXWriteToCommandList((u16)data);
        }
    }

    if (__AXCompressor) {
        __AXWriteToCommandList(0x12);
        __AXWriteToCommandList(0x8000);
        __AXWriteToCommandList(0xA);
        __AXWriteToCommandList((u32)__AXCompressorTable >> 0x10);
        __AXWriteToCommandList((u32)__AXCompressorTable);
        __AXCommandListCycles += 0xBB8;
    }
    
    __AXWriteToCommandList(0xE);
    __AXWriteToCommandList((u16)((u32)sbuffer >> 0x10));
    __AXWriteToCommandList((u32)sbuffer);
    __AXWriteToCommandList((u16)((u32)buffer >> 0x10));
    __AXWriteToCommandList((u32)buffer);
    __AXCommandListCycles += 0x2710;
    __AXWriteToCommandList(0xF);
    __AXCommandListCycles += 2;
    DCFlushRange(pCommandList, 0x300);
}
#endif /* TARGET_PC */

void __AXClInit(void) {
#ifdef DEBUG
    OSReport("Initializing AXCL code module\n");
#endif
#if !TARGET_PC
    ASSERTLINE(338, ((u32)&__AXCommandList[0][0] & 0x1F) == 0);
    ASSERTLINE(339, ((u32)&__AXCommandList[1][0] & 0x1F) == 0);
#endif
    __AXClMode = 0;
    __AXCommandListPosition = 0;
#if !TARGET_PC
    __AXClWrite = (void*)&__AXCommandList;
#endif
    __AXCompressor = 1;
}

void __AXClQuit(void) {
#ifdef DEBUG
    OSReport("Shutting down AXCL code module\n");
#endif
}

void AXSetMode(u32 mode) {
    if (__AXClMode != mode) {
        __AXClMode = mode;
    }
}

u32 AXGetMode(void) {
    return __AXClMode;
}

void AXSetCompressor(u32 i) {
    __AXCompressor = i;
}
