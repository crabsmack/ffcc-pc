// port/gba/native/mp2k.h: the GBA BIOS's half of the m4a sound engine (MusicPlayer2000), natively.
//  The decomp's m4a.c and m4a_1.s (the client's half) run the sequencer; the BIOS gives it
// SoundDriverMain (SWI 0x1C: the per-frame tick, which calls the client's sequencer and PSG driver
// and then mixes the DirectSound channels into the PCM DMA buffer), MidiKey2Freq (SWI 0x1F),
// MusicPlayerContinue / FadeOut (SWI 0x23 / 0x24), and SoundGetJumpList (SWI 0x2A): 36 routines the
// client calls directly (the track commands' handlers, ClearChain, Clear64byte).
//
// Written from GBATEK ("BIOS Sound Functions"), the decomp's CC0 m4a sources (struct layouts, what
// the client expects of each routine) and observation of a real BIOS on mGBA (the [gba_bios] pin,
// never its bytes): the jump list's shape and MidiKey2Freq's table were read off its outputs, and
// every routine here is checked against it on fuzzed inputs (tests/sound_test.cpp, tools/port/
// m4a_tests.py --unit). Not from pret's m4a assembly.
//
// Memory goes through the instance's bus (GBA addresses, the native host region included), so the
// same code runs on a program's instance and on the tests' bare one. Calls into the program (the
// function pointers the client stores: MPlayMainHead, CgbSound, CgbOscOff, the jump table) go
// through Env::call, which the runtime maps to the module's function table.
#pragma once

#include <cstdint>

struct gba_bus;

namespace ffcc::gba::mp2k {

struct Env {
    gba_bus* bus;
    // call the program's function `fn` (the pointer value as the program stores it) with argc
    // arguments; returns r0 (0 for a void function)
    uint32_t (*call)(void* ctx, uint32_t fn, int argc, uint32_t a0, uint32_t a1, uint32_t a2);
    void* ctx;
};

// The routines of the jump list, by what they do (entry -> routine: jump_entry; measured on a
// real BIOS: entries 0, 5-8, 21, 22, 24-26 and 28 are one routine, FINE's).
enum class Fn : uint8_t {
    Fine, Goto, Patt, Pend, Rept, Prio, Tempo, Keysh, Voice, Vol, Pan, Bend, Bendr, Lfos, Lfodl, Mod,
    Modt, Tune, Port, EndTie, SampleFreqSet, TrackStop, FadeOutBody, TrkVolPitSet, ClearChain, Clear64,
    Count
};
constexpr int kJumpList = 36;
Fn jump_entry(int i);

// A routine of the jump list (Lfos, Mod, EndTie and 30-33 excepted: the client's MPlayExtender
// replaces those entries with its own, so the module fills them with its functions). a0/a1: the
// MusicPlayerInfo and track (ClearChain, Clear64: the address).
void run(Env& e, Fn f, uint32_t a0, uint32_t a1);

void sound_main(Env& e);                                                  // SWI 0x1C
uint32_t midi_key_to_freq(Env& e, uint32_t wav, uint32_t key, uint32_t fine);   // SWI 0x1F
void music_player_continue(Env& e, uint32_t mplay);                       // SWI 0x23
void music_player_fade_out(Env& e, uint32_t mplay, uint32_t speed);      // SWI 0x24

// Planted faults for the checks (off by default): a track command's value off by one (VOL stores
// value + 1), which the per-frame sequencer state compare must catch (the control).
void plant_track_cmd(bool on);

}  // namespace ffcc::gba::mp2k
