// port/gba/audio.h: GBA sound: what each embedded core's APU produces, captured for
// comparisons and mixed into the port's output in play. mGBA-free: core.cpp hands the samples over.
//
// Where the samples come from (core.cpp). Each core has an mAVStream, as Dolphin's integration does
// (HW/GBACore.cpp, read to learn): mGBA calls postAudioBuffer once its audio buffer holds the
// buffer size (512 sample frames, Dolphin's AUDIO_BUFFER_SIZE) and audioRateChanged when SOUNDBIAS
// changes the rate (32,768 Hz at reset and in the BIOS, 65,536 Hz once the client's SoundInit sets
// the resolution); both read the buffer out in 256-frame reads,
// each read tagged with the core's frame counter at that moment. So the port's blocks are the
// oracle's blocks: same sizes, same GBA-frame tags, while the cores run the same.
//
// Capture (FFCC_TRACE_GBA_AUDIO=dir): the format of the oracle's capture (tools/dolphin/patches/
// frametrace.diff, 2609b-t3), byte for byte:
//   dir/gbaP.pcm  every read's samples, s16 stereo L/R, little-endian (P = SI channel + 1)
//   dir/gbaP.idx  one 16-byte record per read: u32 GBA frame, u32 sample frames, u64 sample frames
//                 before it; a rate change is a record with frame 0xFFFFFFFF and count = the new rate
// and, port-only (P4's native client will be compared against it; the oracle has no such capture):
//   dir/gbaP.m4a  one 12-byte record per GBA frame end while the m4a engine is up (SOUND_INFO_PTR at
//                 0x03007FF0 points at a SoundInfo whose ident is 'Smsh'): u32 GBA frame, u32 the
//                 CRC-32 (zlib) of its pcmBuffer (SoundInfo + 0x350, 3,168 bytes: the DirectSound
//                 mixer's own output, both FIFOs' halves), u32 the SoundInfo's address
//   dir/gbaP.m4s the m4a engine's state per GBA frame end, either backend, while the
//                 client's SoundInfo (USA gSoundInfo 0x03003300) is the engine's: per record u32 GBA
//                 frame, u32 SOUND_INFO_PTR as the program holds it, then kM4aRegions' bytes in order
//                 (read at their GBA addresses, natively through the symbol map; pointers inside stay
//                 the program's own values: tools/port/m4a_tests.py translates native ones), then
//                 the PCM block the frame's mixer wrote (kM4aBlock below)
//   dir/gbaP.m4m  (A6 on the minigame) the same for any other program's engine (SOUND_INFO_PTR
//                 not the client's gSoundInfo: the minigame's, whichever of its 18 images, either
//                 backend), its regions found from its own pointers (so each image's addresses):
//                 per record u32 the record's length, u32 GBA frame, u32 SOUND_INFO_PTR, u32 hardware
//                 frames since the load (core.h load_frames, set_load_frames), u32 players P, u32
//                 tracks T, then SoundInfo up to its pcmBuffer (0x350), its CgbChannels (via
//                 SoundInfo+0x1C, 0x100), the P MusicPlayerInfos from musicPlayerHead (+0x24) along
//                 musicPlayerNext (+0x3C; 0x40 each), each player's tracks (+0x2C, trackCount +0x08,
//                 0x50 each: T in all), the first player's memAccArea (+0x18, 0x10), then the block
//                 as in .m4s
// Both captures run at the frame end: mGBA's frame-ended callback, the native runtime's line 160
// (before the VBlank DMAs and IRQ, where mGBA calls it).
// tools/dolphin/gba_audio.py reads both sides and digests them per window of GBA frames (the trace
// schema's [side.gba_audio], tools/dolphin/trace_schema.toml).
//
// Play (FFCC_GBA_VOLUME, FFCC_GBA_MUTE; tools/port/play.py --gba-volume / --gba-mute / --no-gba-sound;
// docs/PLAY.md): each GBA's samples go into a FIFO, resampled (linear) to the AI's 32,028.47 Hz and
// added to the GameCube's output on its way to the device (port/audio/ai.cpp), never to the
// FFCC_AUDIO_DUMP (the GameCube's own audio, G1's metric, stays exactly what it was). Default volume
// 50 (percent of each core's own level; the client's songs peak at 3-9 k of 32 k, the BIOS chime
// at 19 k); 0 = GBA sound off (no FIFO, no mixing). FFCC_GBA_MUTE=1,3 mutes players 1 and 3.
// The FIFO primes 2 fields' worth before it plays (the cores run to each field's tick, the AI's
// blocks every 5 ms) and drops its oldest past 8 fields; both on virtual time, so the mixed stream
// is a function of the inputs: FFCC_AUDIO_MIX_DUMP=path.wav writes exactly what goes to the device
// (s16 stereo, 32,028 Hz in the header), for the tests.
//
// Controls (tools/port/gba_sound.py): FFCC_GBA_CORE_VOLUME=n sets every core's master volume (0..256;
// mGBA's GBA_AUDIO_VOLUME_MAX = 256) after the core's own setting: 0 -> silent.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ffcc::gba::audio {

// From core.cpp (the game thread, inside a core's run): one read of the core's audio buffer.
void post(int chan, uint32_t gba_frame, const int16_t* lr, size_t frames);
// A rate change (the core's sample rate in Hz), after the buffer was read out at the old rate.
void rate(int chan, uint32_t hz);
// The rate the channel's stream is at (the last rate(); 32,768 Hz before any), whichever backend set it.
uint32_t stream_rate(int chan);
// The .m4m records' frames since the load: port/gba/backend.cpp registers core.h load_frames (a
// program without the backend, the P3 link tests', records 0).
void set_load_frames(uint32_t (*fn)(int chan));
// The m4a capture: wanted() (the capture is on) is asked at each frame end before reading memory.
bool m4a_wanted();
void m4a(int chan, uint32_t gba_frame, uint32_t pcm_crc, uint32_t sound_info);
// Both m4a records of a frame end (.m4a and .m4s), read through core.h (either backend).
// native: the channel runs natively; client_si: where the client's gSoundInfo is as its pointers hold it
// (0x03003300 emulated; native.h gba_to_native natively).
void m4a_frame(int chan, uint32_t gba_frame, bool native, uint32_t client_si);
// The client's m4a state (USA, symbols.txt): {GBA address, bytes}. gSoundInfo up to its pcmBuffer
// (header + 12 DirectSound channels), gCgbChans, gMPlayInfo_BGM, gMPlayInfo_SE1, sMPlayTrackBgm,
// sMPlayTrackSe, gMPlayMemAccArea.
struct M4aRegion { uint32_t addr, size; const char* name; };
constexpr M4aRegion kM4aRegions[] = {
    {0x03003300, 0x350, "gSoundInfo"},     {0x03004340, 0x100, "gCgbChans"},
    {0x03004440, 0x40, "gMPlayInfo_BGM"},  {0x03004480, 0x40, "gMPlayInfo_SE1"},
    {0x03002850, 0xA0, "sMPlayTrackBgm"},  {0x030028F0, 0xA0, "sMPlayTrackSe"},
    {0x030044C0, 0x10, "gMPlayMemAccArea"},
};
// ... then u32 the offset of the PCM block this frame's mixer wrote, and that block's bytes in each
// half (kM4aBlock each: the largest pcmSamplesPerVBlank, zero-padded)
constexpr uint32_t kM4aBlock = 704;
// .m4m: at most this many music players followed (the minigame has 3, or 4 in mgr03-05)
constexpr uint32_t kM4mMaxPlayers = 8;
// FFCC_GBA_CORE_VOLUME (-1: not set).
int core_volume();

// From port/audio/ai.cpp: start queueing for the mix (the device is open or the mix dump is on);
// before this, posts are only captured and counted.
void enable_mix();
// Add the GBAs into `frames` stereo frames (L, R) at the AI's rate, in place, saturating.
void mix(int16_t* lr, size_t frames);
// The status record's gba_audio_* keys and the capture files closed (port_audio_finish).
void finish();

}  // namespace ffcc::gba::audio
