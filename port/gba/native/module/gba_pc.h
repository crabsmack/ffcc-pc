/* port/gba/native/module/gba_pc.h: what the decomp's GBA programs see of the port's native runtime
 * when compiled for the port (TARGET_PC). Compiled into the wasm32 module; every
 * function here without a body in module/ is imported from "env" and implemented by the host
 * runtime (port/gba/native/runtime.cpp), so the allow-list module/imports.txt names each.
 *
 * The BIOS calls the programs make by name (VBlankIntrWait, CpuSet, CpuFastSet, LZ77UnComp*, ...)
 * keep their decomp declarations and are imported as they are. */
#ifndef GBA_PC_H
#define GBA_PC_H

/* AgbMain's IWRAM clear runs up to the GBA's stack pointer (main.c); the native stack lives in the
 * runtime's host region, so the runtime answers with the value the GBA has there. */
unsigned int gba_pc_agbmain_sp(void);

/* a busy-wait on VCOUNT (m4a.c SampleFreqSet): returns once (VCOUNT == line) != equal, the main
 * loop blocked until the scanline changes as time passes */
void gba_pc_wait_vcount(int line, int equal);

/* the connection-race fix as a TARGET_PC option of link.c
 * (game/gba/patches/src/cli/main/link.c.patch): nonzero when the image the game sent carries the
 * port's fix (port/sdk/gba.cpp port_gba_race_fix: on in play and in comparison mode) */
int gba_pc_race_fix(void);

/* the client's main-loop connection check (main.c AgbMain: `value = Link_IsConnected()`): returns
 * `connected`, or in a comparison run the byte the emulated client's check read in the same main-loop
 * iteration (native.h set_conn_replay) */
unsigned int gba_pc_link_connected(unsigned int connected);

/* SWI 0x26 HardReset (joy_reset.s): the port's "back to no program"; never returns */
void gba_pc_HardReset(void);

/* the game pak interrupt's halt (crt0.s intr_main): never returns */
void gba_pc_halt_forever(void);

/* SWI 3 Stop (the minigame's main.cpp `swi 3`): the main loop blocks until a keypad, serial or game
 * pak interrupt enabled in IE is raised */
void gba_pc_Stop(void);

/* the main loop spinning until an interrupt changes what it polls (the minigame's Link_ApplyRemotePads
 * waiting for the GameCube's next pad packet): blocks until an interrupt enabled in IE is raised and
 * its handler has run (the zero-time main loop would spin forever) */
void gba_pc_wait_irq(void);

/* m4a's inline BIOS sound calls (m4a.c): SWI 0x1C, 0x23, 0x24 (host: port/gba/native/mp2k.cpp) */
void gba_pc_SoundDriverMain(void);
void gba_pc_MusicPlayerContinue(void *mplayInfo);
void gba_pc_MusicPlayerFadeOut(void *mplayInfo, unsigned short speed);
/* SWI 0x2A SoundGetJumpList: filled in the module (module/m4a_pc.c), as the table holds functions */
void gba_pc_SoundGetJumpList(void *table);
/* one routine of the BIOS's jump list (host: mp2k::run); fn = mp2k::Fn */
void gba_pc_bios_ply(unsigned int fn, void *a0, void *a1);
/* SWI 0x1F MidiKey2Freq as m4a_1.s calls it: the key a whole register (libagbsyscall's prototype
 * takes a u8, which would mask a key + keyM above 255; the BIOS clamps above 178) */
unsigned int gba_pc_MidiKey2Freq(void *wav, unsigned int key, unsigned int fine);
enum {   /* mp2k::Fn (port/gba/native/mp2k.h; the runtime checks the two agree) */
    GBA_PC_FN_FINE, GBA_PC_FN_GOTO, GBA_PC_FN_PATT, GBA_PC_FN_PEND, GBA_PC_FN_REPT, GBA_PC_FN_PRIO,
    GBA_PC_FN_TEMPO, GBA_PC_FN_KEYSH, GBA_PC_FN_VOICE, GBA_PC_FN_VOL, GBA_PC_FN_PAN, GBA_PC_FN_BEND,
    GBA_PC_FN_BENDR, GBA_PC_FN_LFOS, GBA_PC_FN_LFODL, GBA_PC_FN_MOD, GBA_PC_FN_MODT, GBA_PC_FN_TUNE,
    GBA_PC_FN_PORT, GBA_PC_FN_ENDTIE, GBA_PC_FN_SAMPLEFREQSET, GBA_PC_FN_TRACKSTOP, GBA_PC_FN_FADEOUTBODY,
    GBA_PC_FN_TRKVOLPITSET, GBA_PC_FN_CLEARCHAIN, GBA_PC_FN_CLEAR64
};

/* the native interrupt dispatcher (crt0.s intr_main in C): the runtime calls it for each IRQ */
void gba_pc_intr_main(void);

#endif
