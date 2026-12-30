#include "ffcc/p_gba.h"
#include "ffcc/joybus.h"
#include "ffcc/gbaque.h"
#include "ffcc/memory.h"
#include "ffcc/system.h"
#include <dolphin/gba/GBA.h>

namespace {
#if defined(VERSION_GCCJGC)
const unsigned long kGbaStageSize = 0x52000;
#else
const unsigned long kGbaStageSize = 0x56000;
#endif
}
#if TARGET_PC
extern "C" void port_dm_format_swapped(const char* ext);
// port/sdk/gba.cpp: comparison mode's calc replay, a no-op otherwise
extern "C" void port_gba_calc_hook(void);
// the GBA files JoyBus loads (joybus.cpp, patch-only) are bytes to the CPU:
//   .bin (dvd/gba/ffcc_cli.bin, JoyBus::LoadBin): the GBA multiboot image, memcpy'd to
//        m_gbaBootImage; the CPU writes the game code bytes at 0xAC-0xAF and the header checksum
//        byte at 0xBD (a byte sum over 0xA0-0xBC), and stores OSGetTick() as a host word at 0xC8
//        (a seed the GBA reads; on the GameCube a big-endian word, here little-endian: only the
//        GBA sees it, and GBA is stubbed in P1); GBAJoyBoot sends the bytes. The other .bin files
//        (dvd/minigame/mgr/mgr%02d.bin, mgrsp%02d.bin: CMiniGamePcs::MiniGameGo) are GBA images
//        too, handled the same way (AdjustGbaImageRegistry's bytes, sent by GbaThreadInit).
//   .spt (dvd/gba/objdat.spt, JoyBus::CreateInit): memcpy'd to m_fileBaseA, read only as bytes
//        (Crc16 over the bytes, the packet sender's byte pointer).
static struct GbaFormatsBytesOnly {
    GbaFormatsBytesOnly() {
        port_dm_format_swapped(".bin");
        port_dm_format_swapped(".spt");
    }
} s_gbaFormatsBytesOnly;
#endif /* TARGET_PC */

/*
 * --INFO--
 * PAL Address: UNUSED
 * PAL Size: TODO
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
inline CGbaPcs::CGbaPcs()
{
}

CGbaPcs GbaPcs;

CProcessCallbackTable CGbaPcs::m_table = {
    "CGbaPcs",
    static_cast<CProcessCallback>(&CGbaPcs::create),
    static_cast<CProcessCallback>(&CGbaPcs::destroy),
    {
        {static_cast<CProcessCallback>(&CGbaPcs::calc), 0x23, 0},
        {static_cast<CProcessCallback>(&CGbaPcs::draw), 0x45, 1},
    },
};

/*
 * --INFO--
 * PAL Address: 0x800979cc
 * PAL Size: 40b
 * EN Address: 0x80097368
 * EN Size: 40b
 * JP Address: 0x80096EE0
 * JP Size: 40b
 */
void CGbaPcs::Init()
{
	m_stage = (CMemory::CStage*)0;
	GBAInit();
}

/*
 * --INFO--
 * PAL Address: 0x800979c8
 * PAL Size: 4b
 * EN Address: 0x80097364
 * EN Size: 4b
 * JP Address: 0x80096EDC
 * JP Size: 4b
 */
void CGbaPcs::Quit()
{
}

/*
 * --INFO--
 * PAL Address: 0x800979b4
 * PAL Size: 20b
 * EN Address: 0x80097350
 * EN Size: 20b
 * JP Address: 0x80096EC8
 * JP Size: 20b
 */
int CGbaPcs::GetTable(unsigned long tableIndex)
{
	return reinterpret_cast<int>(&m_table + tableIndex);
}

/*
 * --INFO--
 * PAL Address: 0x80097918
 * PAL Size: 156b
 * EN Address: 0x800972B4
 * EN Size: 156b
 * JP Address: 0x80096E2C
 * JP Size: 156b
 */
void CGbaPcs::create()
{
#if TARGET_PC
	// room for the second JoyBus's files and letters (0 unless it will be made)
	m_stage = Memory.CreateStage(kGbaStageSize + port_link_seats_stage_extra(), "CGbaPcs", 0);
#else
	m_stage = Memory.CreateStage(kGbaStageSize, "CGbaPcs", 0);
#endif /* TARGET_PC */
	Joybus.CreateInit();
	int result = Joybus.LoadBin();
	if ((result != 0) && (2 <= (unsigned int)System.m_execParam)) {
		System.Printf("JoyBus::LoadBin() error\n");
	}
	Joybus.ThreadInit();
#if TARGET_PC
	port_link_seats_create();   // players 5-8's link (max_players 8, a GBA port 5-8)
#endif /* TARGET_PC */
}

/*
 * --INFO--
 * PAL Address: 0x800978d4
 * PAL Size: 68b
 * EN Address: 0x80097270
 * EN Size: 68b
 * JP Address: 0x80096DE8
 * JP Size: 68b
 */
void CGbaPcs::destroy()
{
#if TARGET_PC
	port_link_seats_destroy();   // before the first's (it frees the shared boot image)
#endif /* TARGET_PC */
	Joybus.Destroy();
	Memory.DestroyStage(m_stage);
}

/*
 * --INFO--
 * PAL Address: 0x8009788c
 * PAL Size: 72b
 * EN Address: 0x80097228
 * EN Size: 72b
 * JP Address: 0x80096DA0
 * JP Size: 72b
 */
void CGbaPcs::calc()
{
#if TARGET_PC
	port_gba_calc_hook();   // where the oracle's calc ran in this frame (comparison mode only)
#endif /* TARGET_PC */
	if (Joybus.IsThreadRunning()) {
		GbaQue.ExecutQueue();
		GbaQue.LoadAll();
	}
#if TARGET_PC
	port_link_seats_calc();
#endif /* TARGET_PC */
}

/*
 * --INFO--
 * PAL Address: 0x80097888
 * PAL Size: 4b
 * EN Address: 0x80097224
 * EN Size: 4b
 * JP Address: 0x80096D9C
 * JP Size: 4b
 */
void CGbaPcs::draw()
{
}

/*
 * --INFO--
 * PAL Address: 0x8009782c
 * PAL Size: 92b
 * EN Address: 0x800971C8
 * EN Size: 92b
 * JP Address: 0x80096D40
 * JP Size: 92b
 */
void CGbaPcs::onMapChanging(int stageNo1, int stageNo2)
{
	if (Joybus.IsThreadRunning()) {
		GbaQue.SetStageNo(stageNo1, stageNo2);
	}
#if TARGET_PC
	port_link_seats_map_changing(stageNo1, stageNo2);
#endif /* TARGET_PC */
}

/*
 * --INFO--
 * PAL Address: 0x80097828
 * PAL Size: 4b
 * EN Address: 0x800971C4
 * EN Size: 4b
 * JP Address: 0x80096D3C
 * JP Size: 4b
 */
void CGbaPcs::onMapChanged(int, int, int)
{
}

/*
 * --INFO--
 * PAL Address: 0x80097800
 * PAL Size: 40b
 * EN Address: 0x8009719C
 * EN Size: 40b
 * JP Address: 0x80096D14
 * JP Size: 40b
 */
void CGbaPcs::onScriptChanging(char*)
{
	GbaQue.ClrScrInitEnd();
#if TARGET_PC
	port_link_seats_script_changing();
#endif /* TARGET_PC */
}

/*
 * --INFO--
 * PAL Address: 0x800977d8
 * PAL Size: 40b
 * EN Address: 0x80097174
 * EN Size: 40b
 * JP Address: 0x80096CEC
 * JP Size: 40b
 */
void CGbaPcs::SetFirstZone()
{
	GbaQue.ClrRadarTypeFlg();
#if TARGET_PC
	port_link_seats_first_zone();
#endif /* TARGET_PC */
}
