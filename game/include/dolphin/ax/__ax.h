#ifndef _DOLPHIN_AX_INTERNAL_H_
#define _DOLPHIN_AX_INTERNAL_H_

#include <dolphin/ax.h>

#ifdef __cplusplus
extern "C" {
#endif

// AXAlloc
AXVPB* __AXGetStackHead(u32 priority);
void __AXServiceCallbackStack(void);
void __AXInitVoiceStacks(void);
void __AXAllocInit(void);
void __AXAllocQuit(void);
void __AXPushFreeStack(AXVPB* p);
AXVPB* __AXPopFreeStack(void);
void __AXPushCallbackStack(AXVPB* p);
AXVPB* __AXPopCallbackStack(void);
void __AXRemoveFromStack(AXVPB* p);
void __AXPushStackHead(AXVPB* p, u32 priority);
AXVPB* __AXPopStackFromBottom(u32 priority);

// AXAux
void __AXAuxInit(void);
void __AXAuxQuit(void);
void __AXGetAuxAInput(u32* p);
void __AXGetAuxAOutput(u32* p);
void __AXGetAuxBInput(u32* p);
void __AXGetAuxBOutput(u32* p);
void __AXProcessAux(void);
void __AXGetAuxAInputDpl2(u32* p);
void __AXGetAuxAOutputDpl2R(u32* p);
void __AXGetAuxAOutputDpl2Ls(u32* p);
void __AXGetAuxAOutputDpl2Rs(u32* p);
void __AXGetAuxBForDPL2(u32* p);
void __AXGetAuxBOutputDPL2(u32* p);

// AXCL
extern u32 __AXClMode;

// AXComp
extern u16 __AXCompressorTable[3360];

u32 __AXGetCommandListCycles(void);
u32 __AXGetCommandListAddress(void);
void __AXWriteToCommandList(u16 data);
void __AXNextFrame(void* sbuffer, void* buffer);
void __AXClInit(void);
void __AXClQuit(void);

// AXOut
void __AXOutNewFrame(u32 lessDspCycles);
void __AXOutAiCallback(void);
void __AXOutInitDSP(void);
void __AXOutInit(void);
void __AXOutQuit(void);

// AXProf
AXPROFILE* __AXGetCurrentProfile(void);

// AXSPB
u32 __AXGetStudio(void);
void __AXDepopFade(s32* hostSum, s32* dspVolume, s16* dspDelta);
void __AXPrintStudio(void);
void __AXSPBInit(void);
void __AXSPBQuit(void);
void __AXDepopVoice(AXPB* p);

#if TARGET_PC
// The port replaces only the DSP microcode. The command list the SDK
// builds for the DSP (u16 pairs of 32-bit addresses, AXCL.c) becomes this record of host
// pointers, built by __AXNextFrame in the same order, with the same cycle accounting, and handed
// to the host DSP (port/audio/dsp.cpp) by __AXOutNewFrame in place of the mail.
typedef struct AXHostCommandList {
    AXSPB* studio;      // CMD 0x00 SETUP: the depop start values and deltas of the 9 buses
    u32 mode;           // __AXClMode: 0 stereo (CMD 0x07 SET_LR), 1 surround (0x11), 2 DPL2
    s32* sbuffer;       // CMD 0x07/0x11 source, CMD 0x0E surround destination (__AXOutSBuffer)
    AXPB* pbs;          // CMD 0x02 PB_ADDR + 0x03 PROCESS: the list starts at __AXPB[0]
    s32* auxAWrite;     // CMD 0x04 MIX_AUXA: NULL when no AUX A callback (no command)
    s32* auxARead;
    s32* auxBWrite;     // CMD 0x05 MIX_AUXB: NULL when no AUX B callback
    s32* auxBRead;
    u32 compressor;     // CMD 0x12 present (__AXCompressor)
    s16* out;           // CMD 0x0E OUTPUT: 160 stereo s16 frames, R then L (the AI order)
} AXHostCommandList;
const AXHostCommandList* __AXGetHostCommandList(void);
// port/audio/dsp.cpp: runs one 5 ms frame of the list, writing back the DSP's PB fields
void port_ax_dsp_frame(const AXHostCommandList* cl);
AXSPB* __AXGetStudioPtr(void);
s32* __AXGetAuxAInputPtr(void);
s32* __AXGetAuxAOutputPtr(void);
s32* __AXGetAuxBInputPtr(void);
s32* __AXGetAuxBOutputPtr(void);
#endif
// AXVPB
u32 __AXGetNumVoices(void);
void __AXServiceVPB(AXVPB *pvpb);
void __AXDumpVPB(AXVPB* pvpb);
void __AXSyncPBs(u32 lessDspCycles);
AXPB* __AXGetPBs(void);
void __AXSetPBDefault(AXVPB* p);
void __AXVPBInit(void);
void __AXVPBQuit(void);

#ifdef __cplusplus
}
#endif

#endif // _DOLPHIN_AX_INTERNAL_H_
