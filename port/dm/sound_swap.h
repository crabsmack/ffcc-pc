// The sound formats' byte-order swaps (W11's header words, W14's wave banks).
//
// RedSound's files are big-endian on disc. Their CPU-read multi-byte fields are swapped to host
// order once, at a defined point in the driver (game/src/RedSound/), by these functions; everything
// else in them is bytes: the music track blocks and the SE info/sequence records assemble their
// sizes and offsets from bytes (RedEntry.h's RedMusicTrackBlockGetSize, RedSeInfoSequenceGetOffset),
// and the sequence interpreters (RedMidiCtrl.cpp, RedExecute.cpp) read only u8/s8 operands and
// byte-wise delta times (DeltaTimeSumup). The ADPCM sample bodies (.wd past its header, .str
// frames) are byte streams DMA'd to ARAM as read, for the DSP (P2's host AX).
//
//   .bgm RedMusicHEAD (0x20)    red_bgm_swap_head     SetMusicData & co. (RedDriver.cpp), the copies
//   .sep RedSeSepHEAD (0x10)    red_sep_swap_head     SetSeSepData & co. (RedDriver.cpp), the copies
//   .seb RedSeBlockHEAD + int[] red_seb_swap          SetSeBlockData (RedDriver.cpp), the copy
//   .wd  RedWaveHeadWD + int[] + RedWaveDATA[]        red_wd_swap   CRedEntry::SetWaveData (RedEntry.cpp),
//        the file buffer's header chunk in place, before the first read of it on the wave thread
//
// Offsets are the game structs' (RedEntry.h, RedExecute.h), checked against offsetof() where the
// game calls these (static_asserts in RedEntry.cpp / RedDriver.cpp). Plain C so the standalone test
// (port/tests/w14_sound_test.cpp, tools/port/format_tests.py) runs the same code on the disc's files.
#ifndef FFCC_PORT_DM_SOUND_SWAP_H
#define FFCC_PORT_DM_SOUND_SWAP_H

#include "gc_ptr.h"

enum {
    RED_BGM_HEAD_SIZE = 0x20,     // RedMusicHEAD
    RED_SEP_HEAD_SIZE = 0x10,     // RedSeSepHEAD up to m_seInfoFlags (the RedSeINFO bytes follow)
    RED_SEB_HEAD_SIZE = 0x10,     // RedSeBlockHEAD up to m_entries
    RED_WD_HEAD_SIZE = 0x20,      // RedWaveHeadWD up to m_waveOffsets (REDSOUND_WAVE_HEADER_COPY_BASE_SIZE)
    RED_WD_TONE_SIZE = 0x60,      // RedWaveDATA (REDSOUND_WAVE_TONE_ENTRY_SIZE)
    RED_WD_TABLE_ALIGN = 0x20,    // REDSOUND_WAVE_TABLE_ALIGN

    // RedWaveHeadWD
    RED_WD_WAVE_NO = 0x02,        // s16
    RED_WD_WAVE_SIZE = 0x04,      // s32 m_waveSize .. m_loadSize: 5 words
    RED_WD_TABLE_COUNT = 0x08,
    RED_WD_TONE_COUNT = 0x0C,
    RED_WD_WORDS = 5,
    // RedWaveDATA (one tone)
    RED_TONE_WORDS = 6,           // m_flags, m_sampleStart, m_loopStart, m_loopEnd, m_reserved10, m_pitch
    RED_TONE_RESERVED10 = 0x10,   // s32: the sample's length in bytes (measured: tone i+1's m_sampleStart)
    RED_TONE_ADPCM = 0x22,        // AXPBADPCM (20 u16) + AXPBADPCMLOOP (3 u16)
    RED_TONE_ADPCM_HALVES = 23,
    RED_TONE_ADSR = 0x50,         // RedAdsrDATA: m_time[4] u16, then m_level[4] bytes
    RED_TONE_ADSR_HALVES = 4,
};


// .bgm: RedMusicHEAD's words (m_trackCount and m_reverbKind are bytes)
static inline void red_bgm_swap_head(void* head) {
    unsigned char* h = (unsigned char*)head;
    swap16(h + 0x04, 2);   // m_musicNo, m_waveNo
    swap16(h + 0x0A, 3);   // m_reverbDepth, m_flags, m_reserved0E
    swap32(h + 0x10, 4);   // m_size, m_playFlags, m_reserved18, m_reserved1C
}

// .sep: m_seNo, m_sizeAndFlags (the RedSeINFO that follows is bytes)
static inline void red_sep_swap_head(void* head) {
    swap32((unsigned char*)head + 0x08, 2);
}

// .seb: m_seCount, m_size and the m_seCount entry words; returns the entry count swapped, or -1
// when the entry table does not fit `avail` bytes (the header words are swapped either way)
static inline int red_seb_swap(void* block, unsigned long avail) {
    unsigned char* b = (unsigned char*)block;
    swap16(b + 0x0A, 1);   // m_seCount
    swap32(b + 0x0C, 1);   // m_size
    short n;
    __builtin_memcpy(&n, b + 0x0A, 2);
    if (n <= 0) {
        return 0;
    }
    if (RED_SEB_HEAD_SIZE + 4ul * (unsigned long)n > avail) {
        return -1;
    }
    swap32(b + RED_SEB_HEAD_SIZE, (unsigned long)n);
    return n;
}

// .wd: the bytes of header + offset table + tone table, from the header's own (big-endian) counts
static inline unsigned long red_wd_header_bytes_be(const void* head) {
    const unsigned char* h = (const unsigned char*)head;
    unsigned long tables = (unsigned long)(int)be32(h + RED_WD_TABLE_COUNT);
    unsigned long tones = (unsigned long)(int)be32(h + RED_WD_TONE_COUNT);
    return RED_WD_HEAD_SIZE + ((tables * 4 + RED_WD_TABLE_ALIGN - 1) & ~(unsigned long)(RED_WD_TABLE_ALIGN - 1)) +
           tones * RED_WD_TONE_SIZE;
}

// .wd: swaps the header (m_waveNo, m_waveSize .. m_loadSize), the m_tableCount offset words and
// the m_toneCount tones (their words, the ADPCM coefficients and history, the ADSR times) in place.
// Returns the tone count, -1 (no "WD" signature: nothing swapped) or -2 (the tables do not fit
// `avail` bytes, or a count is negative: only the header swapped).
static inline int red_wd_swap(void* head, unsigned long avail) {
    unsigned char* h = (unsigned char*)head;
    if (avail < RED_WD_HEAD_SIZE || h[0] != 'W' || h[1] != 'D') {
        return -1;
    }
    int tables = (int)be32(h + RED_WD_TABLE_COUNT), tones = (int)be32(h + RED_WD_TONE_COUNT);
    unsigned long need = red_wd_header_bytes_be(h);
    swap16(h + RED_WD_WAVE_NO, 1);
    swap32(h + RED_WD_WAVE_SIZE, RED_WD_WORDS);
    if (tables < 0 || tones < 0 || need > avail) {
        return -2;
    }
    swap32(h + RED_WD_HEAD_SIZE, (unsigned long)tables);
    unsigned char* t = h + RED_WD_HEAD_SIZE +
                       (((unsigned long)tables * 4 + RED_WD_TABLE_ALIGN - 1) & ~(unsigned long)(RED_WD_TABLE_ALIGN - 1));
    for (int i = 0; i < tones; i++, t += RED_WD_TONE_SIZE) {
        swap32(t, RED_TONE_WORDS);
        swap16(t + RED_TONE_ADPCM, RED_TONE_ADPCM_HALVES);
        swap16(t + RED_TONE_ADSR, RED_TONE_ADSR_HALVES);
    }
    return tones;
}

// .str: RedStreamHEAD's words in the driver's copy (StreamPlay's m_header): m_loopEnd, m_loopStart,
// m_pitch, then m_reserved18, m_channelCount, m_flags, m_reserved1E (m_reserved04 is not read)
enum {
    RED_STR_HEAD_SIZE = 0x20,      // RedStreamHEAD
    RED_STR_WORDS = 0x0C,          // 3 s32
    RED_STR_HALVES = 0x18,         // 4 s16
    RED_STR_ADPCM = 0x20,          // RedStreamADPCMHeader[2] (46 bytes each) in the file
    RED_STR_ADPCM_SIZE = 46,
};
static inline void red_str_swap_head(void* head) {
    unsigned char* h = (unsigned char*)head;
    swap32(h + RED_STR_WORDS, 3);
    swap16(h + RED_STR_HALVES, 4);
}

// .str: a channel's ADPCM header as StreamPlay copies it into its RedWaveDATA (after writing
// pred_scale, yn1 and yn2 into the file's header as host values): the coefficients and gain
// (halves 0-16) and the loop context (20-22) are the file's big-endian halves
static inline void red_str_swap_adpcm_copy(void* adpcm) {
    unsigned char* a = (unsigned char*)adpcm;
    swap16(a, 17);
    swap16(a + 2 * 20, 3);
}


#endif
