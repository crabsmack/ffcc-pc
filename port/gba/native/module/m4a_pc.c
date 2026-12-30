/* port/gba/native/module/m4a_pc.c: the m4a sound engine's ARM half (the decomp's lib/m4a/m4a_1.s,
 * CC0) in C, and the BIOS's jump list (SWI 0x2A) for the native build.
 *
 * m4a_1.s: m4aSoundVSync, MPlayMain (the sequencer tick), TrackStop, ChnVolSetAsm, ply_note,
 * ply_endtie, clear_modM, ply_lfos, ply_mod, umul3232H32, translated instruction by instruction:
 * the same loads, stores, register widths (a byte load is unsigned unless ldrsb, comparisons as the
 * branch condition reads them) and call order, so the sequencer's state is the emulated client's at
 * every step. Each function says where it differs in form (none in effect).
 *
 * The BIOS's half lives in the host (port/gba/native/mp2k.cpp): SoundDriverMain, MidiKey2Freq,
 * MusicPlayerContinue/FadeOut and the jump list's routines. The jump list holds functions of this
 * module (an indirect call in wasm checks the callee's type: the note), so each BIOS routine is a
 * trampoline here of the type its callers use (MPlayFunc callers pass (MusicPlayerInfo *, track *);
 * ClearChain / Clear64byte (void *)) into the host's gba_pc_bios_ply. Entries 17, 19, 29-33 are the
 * client's own functions on the GBA too once MPlayExtender has run (it overwrites them), so they hold
 * the module's ply_lfos, ply_mod, ply_endtie, SampleFreqSet, TrackStop, FadeOutBody, TrkVolPitSet. */
#ifdef TARGET_PC
#include "gba/m4a_internal.h"
#include "gba_pc.h"

extern const u8 gClockTable[];

#define TRACK_SIZE 0x50

/* ---- the BIOS's jump list ---------------------------------------------------------------------- */
#define BIOS_PLY(name, fn)                                                            \
    static void name(struct MusicPlayerInfo *mplayInfo, struct MusicPlayerTrack *track) \
    {                                                                                 \
        gba_pc_bios_ply(fn, mplayInfo, track);                                        \
    }
BIOS_PLY(BiosFine, GBA_PC_FN_FINE)
BIOS_PLY(BiosGoto, GBA_PC_FN_GOTO)
BIOS_PLY(BiosPatt, GBA_PC_FN_PATT)
BIOS_PLY(BiosPend, GBA_PC_FN_PEND)
BIOS_PLY(BiosRept, GBA_PC_FN_REPT)
BIOS_PLY(BiosPrio, GBA_PC_FN_PRIO)
BIOS_PLY(BiosTempo, GBA_PC_FN_TEMPO)
BIOS_PLY(BiosKeysh, GBA_PC_FN_KEYSH)
BIOS_PLY(BiosVoice, GBA_PC_FN_VOICE)
BIOS_PLY(BiosVol, GBA_PC_FN_VOL)
BIOS_PLY(BiosPan, GBA_PC_FN_PAN)
BIOS_PLY(BiosBend, GBA_PC_FN_BEND)
BIOS_PLY(BiosBendr, GBA_PC_FN_BENDR)
BIOS_PLY(BiosLfodl, GBA_PC_FN_LFODL)
BIOS_PLY(BiosModt, GBA_PC_FN_MODT)
BIOS_PLY(BiosTune, GBA_PC_FN_TUNE)
BIOS_PLY(BiosPort, GBA_PC_FN_PORT)

static void BiosClearChain(void *x) { gba_pc_bios_ply(GBA_PC_FN_CLEARCHAIN, x, 0); }
static void BiosClear64(void *x) { gba_pc_bios_ply(GBA_PC_FN_CLEAR64, x, 0); }

void gba_pc_SoundGetJumpList(void *table)
{
    /* the shape measured on the user's BIOS (tests/sound_test.cpp jump_list_shape): FINE's routine
     * at 0, 5-8, 21, 22, 24-26, 28 */
    MPlayFunc *t = (MPlayFunc *)table;
    static const MPlayFunc kList[36] = {
        (MPlayFunc)BiosFine, (MPlayFunc)BiosGoto, (MPlayFunc)BiosPatt, (MPlayFunc)BiosPend,
        (MPlayFunc)BiosRept, (MPlayFunc)BiosFine, (MPlayFunc)BiosFine, (MPlayFunc)BiosFine,
        (MPlayFunc)BiosFine, (MPlayFunc)BiosPrio, (MPlayFunc)BiosTempo, (MPlayFunc)BiosKeysh,
        (MPlayFunc)BiosVoice, (MPlayFunc)BiosVol, (MPlayFunc)BiosPan, (MPlayFunc)BiosBend,
        (MPlayFunc)BiosBendr, (MPlayFunc)ply_lfos, (MPlayFunc)BiosLfodl, (MPlayFunc)ply_mod,
        (MPlayFunc)BiosModt, (MPlayFunc)BiosFine, (MPlayFunc)BiosFine, (MPlayFunc)BiosTune,
        (MPlayFunc)BiosFine, (MPlayFunc)BiosFine, (MPlayFunc)BiosFine, (MPlayFunc)BiosPort,
        (MPlayFunc)BiosFine, (MPlayFunc)ply_endtie, (MPlayFunc)SampleFreqSet, (MPlayFunc)TrackStop,
        (MPlayFunc)FadeOutBody, (MPlayFunc)TrkVolPitSet, (MPlayFunc)BiosClearChain, (MPlayFunc)BiosClear64,
    };
    int i;

    for (i = 0; i < 36; i++)
        t[i] = kList[i];
}

/* ---- m4a_1.s ----------------------------------------------------------------------------------- */
u32 umul3232H32(u32 multiplier, u32 multiplicand)
{
    return (u32)(((unsigned long long)multiplier * multiplicand) >> 32);
}

void m4aSoundVSync(void)
{
    struct SoundInfo *soundInfo = SOUND_INFO_PTR;
    s32 counter;

    if ((u32)(soundInfo->ident - ID_NUMBER) > 1)
        return;
    counter = (s32)soundInfo->pcmDmaCounter - 1;   /* ldrb; subs; strb; bgt */
    soundInfo->pcmDmaCounter = (u8)counter;
    if (counter > 0)
        return;
    soundInfo->pcmDmaCounter = soundInfo->pcmDmaPeriod;
    if (REG_DMA1CNT & (DMA_REPEAT << 16))
        REG_DMA1CNT = ((DMA_ENABLE | DMA_START_NOW | DMA_32BIT | DMA_SRC_INC | DMA_DEST_FIXED) << 16) | 4;
    if (REG_DMA2CNT & (DMA_REPEAT << 16))
        REG_DMA2CNT = ((DMA_ENABLE | DMA_START_NOW | DMA_32BIT | DMA_SRC_INC | DMA_DEST_FIXED) << 16) | 4;
    REG_DMA1CNT_H = DMA_32BIT;
    REG_DMA2CNT_H = DMA_32BIT;
    REG_DMA1CNT_H = DMA_ENABLE | DMA_START_SPECIAL | DMA_32BIT | DMA_REPEAT;
    REG_DMA2CNT_H = DMA_ENABLE | DMA_START_SPECIAL | DMA_32BIT | DMA_REPEAT;
}

/* clear_modM: r1 = the track (its r0 unused) */
static void clear_modM(struct MusicPlayerTrack *track)
{
    track->modM = 0;
    track->lfoSpeedC = 0;
    track->flags |= track->modT == 0 ? MPT_FLG_PITCHG : MPT_FLG_VOLCHG;
}

/* ChnVolSetAsm: r4 = the channel, r5 = the track (a register convention in the asm) */
static void ChnVolSet(struct SoundChannel *chan, struct MusicPlayerTrack *track)
{
    s32 velocity = chan->velocity;
    s32 rhythmPan = (s8)chan->rhythmPan;
    s32 v;

    v = (s32)((u32)track->volMR * (u32)((0x80 + rhythmPan) * velocity)) >> 14;
    if ((u32)v > 0xFF)
        v = 0xFF;
    chan->rightVolume = (u8)v;
    v = (s32)((u32)track->volML * (u32)((0x7F - rhythmPan) * velocity)) >> 14;
    if ((u32)v > 0xFF)
        v = 0xFF;
    chan->leftVolume = (u8)v;
}

void TrackStop(struct MusicPlayerInfo *mplayInfo, struct MusicPlayerTrack *track)
{
    struct SoundChannel *chan;

    (void)mplayInfo;
    if (!(track->flags & MPT_FLG_EXIST))
        return;
    chan = track->chan;
    while (chan) {
        if (chan->statusFlags) {
            u32 type = chan->type & TONEDATA_TYPE_CGB;
            if (type)
                SOUND_INFO_PTR->CgbOscOff((u8)type);
            chan->statusFlags = 0;
        }
        chan->track = 0;
        chan = (struct SoundChannel *)chan->nextChannelPointer;
    }
    track->chan = 0;
}

/* the key as MPlayMain and ply_note add it: the channel's key + the track's keyM (ldrsb), 0 if
 * negative, passed unmasked (MidiKey2Freq clamps above 178; the CGB function takes a u8) */
static u32 NoteKey(u32 key, struct MusicPlayerTrack *track)
{
    s32 k = (s32)key + (s8)track->keyM;
    return k < 0 ? 0 : (u32)k;
}

void MPlayMain(struct MusicPlayerInfo *mplayInfo)
{
    struct SoundInfo *soundInfo;
    struct MusicPlayerTrack *track;
    struct SoundChannel *chan;
    u32 tempo, bit, trackBits;
    s32 i;

    if (mplayInfo->ident != ID_NUMBER)
        return;
    mplayInfo->ident++;
    if (mplayInfo->MPlayMainNext)
        mplayInfo->MPlayMainNext(mplayInfo->musicPlayerNext);
    if ((s32)mplayInfo->status < 0)
        goto done;
    soundInfo = SOUND_INFO_PTR;
    FadeOutBody(mplayInfo);
    if ((s32)mplayInfo->status < 0)
        goto done;

    tempo = (u32)mplayInfo->tempoC + mplayInfo->tempoI;
    for (;;) {
        mplayInfo->tempoC = (u16)tempo;
        if (tempo < 150)
            break;
        /* one sequencer tick: every track */
        i = mplayInfo->trackCount;
        track = mplayInfo->tracks;
        bit = 1;
        trackBits = 0;
        for (;;) {
            if (track->flags & MPT_FLG_EXIST) {
                trackBits |= bit;
                for (chan = track->chan; chan; chan = (struct SoundChannel *)chan->nextChannelPointer) {
                    u8 st = chan->statusFlags;
                    if (st & 0xC7) {
                        if (chan->gateTime) {
                            if (--chan->gateTime == 0)
                                chan->statusFlags = st | SOUND_CHANNEL_SF_STOP;
                        }
                    } else {
                        ClearChain(chan);
                    }
                }
                if (track->flags & MPT_FLG_START) {
                    Clear64byte(track);
                    track->flags = MPT_FLG_EXIST;
                    track->bendRange = 2;
                    track->volX = 64;
                    track->lfoSpeed = 22;
                    track->tone.type = 1;
                }
                while (track->wait == 0) {
                    u8 *p = track->cmdPtr;
                    u32 cmd = *p;
                    if (cmd < 0x80) {
                        cmd = track->runningStatus;
                    } else {
                        track->cmdPtr = p + 1;
                        if (cmd >= 0xBD)
                            track->runningStatus = (u8)cmd;
                    }
                    if (cmd >= 0xCF) {
                        soundInfo->plynote(cmd - 0xCF, mplayInfo, track);
                    } else if (cmd > 0xB0) {
                        mplayInfo->cmd = (u8)(cmd - 0xB1);
                        ((void (*)(struct MusicPlayerInfo *, struct MusicPlayerTrack *))
                             soundInfo->MPlayJumpTable[cmd - 0xB1])(mplayInfo, track);
                        if (track->flags == 0)
                            goto track_done;
                    } else {
                        track->wait = gClockTable[cmd - 0x80];
                    }
                }
                track->wait--;
                if (track->lfoSpeed && track->mod) {
                    if (track->lfoDelayC) {
                        track->lfoDelayC--;
                    } else {
                        /* the sum is stored as a byte but used whole (adds r1, r0, 0: up to 0x1FE) */
                        u32 c = (u32)track->lfoSpeedC + track->lfoSpeed;
                        s32 tri, mod;
                        track->lfoSpeedC = (u8)c;
                        if (((c - 0x40) & 0x80) == 0)   /* subs; lsls 24; bpl */
                            tri = 0x80 - (s32)c;
                        else
                            tri = (s8)c;
                        mod = (s32)(track->mod * tri) >> 6;
                        if ((u8)(track->modM ^ mod) != 0) {
                            track->modM = (s8)mod;
                            track->flags |= track->modT == 0 ? MPT_FLG_PITCHG : MPT_FLG_VOLCHG;
                        }
                    }
                }
            }
        track_done:
            if (--i <= 0)
                break;
            track = (struct MusicPlayerTrack *)((u8 *)track + TRACK_SIZE);
            bit <<= 1;
        }
        mplayInfo->clock++;
        if (trackBits == 0) {
            mplayInfo->status = MUSICPLAYER_STATUS_PAUSE;
            goto done;
        }
        mplayInfo->status = trackBits;
        tempo = (u32)mplayInfo->tempoC - 150;
    }

    /* volume and pitch of the tracks that changed, into their channels */
    i = mplayInfo->trackCount;
    track = mplayInfo->tracks;
    for (;;) {
        u8 f = track->flags;
        if ((f & MPT_FLG_EXIST) && (f & 0xF)) {
            TrkVolPitSet(mplayInfo, track);
            for (chan = track->chan; chan; chan = (struct SoundChannel *)chan->nextChannelPointer) {
                u32 cgb;
                if (!(chan->statusFlags & 0xC7)) {
                    ClearChain(chan);
                    continue;
                }
                cgb = chan->type & TONEDATA_TYPE_CGB;
                if (track->flags & MPT_FLG_VOLCHG) {
                    ChnVolSet(chan, track);
                    if (cgb)
                        ((struct CgbChannel *)chan)->modify |= CGB_CHANNEL_MO_VOL;
                }
                if (track->flags & MPT_FLG_PITCHG) {
                    u32 key = NoteKey(chan->key, track);
                    if (cgb) {
                        ((struct CgbChannel *)chan)->frequency = soundInfo->MidiKeyToCgbFreq((u8)cgb, (u8)key, track->pitM);
                        ((struct CgbChannel *)chan)->modify |= CGB_CHANNEL_MO_PIT;
                    } else {
                        chan->frequency = gba_pc_MidiKey2Freq(chan->wav, key, track->pitM);
                    }
                }
            }
            track->flags &= 0xF0;
        }
        if (--i <= 0)
            break;
        track = (struct MusicPlayerTrack *)((u8 *)track + TRACK_SIZE);
    }
done:
    mplayInfo->ident = ID_NUMBER;
}

void ply_note(u32 note_cmd, struct MusicPlayerInfo *mplayInfo, struct MusicPlayerTrack *track)
{
    struct SoundInfo *soundInfo = SOUND_INFO_PTR;
    struct ToneData *tone;
    struct SoundChannel *chan;
    u8 *p;
    u32 key, priority, cgb, rhythmPan = 0;

    track->gateTime = gClockTable[note_cmd];
    p = track->cmdPtr;
    if (*p < 0x80) {
        track->key = *p++;
        if (*p < 0x80) {
            track->velocity = *p++;
            if (*p < 0x80)
                track->gateTime += *p++;
        }
        track->cmdPtr = p;
    }

    if (track->tone.type & (TONEDATA_TYPE_RHY | TONEDATA_TYPE_SPL)) {
        u32 k = track->key;
        if (track->tone.type & TONEDATA_TYPE_SPL)
            k = ((u8 *)*(u32 *)&track->tone.attack)[k];   /* the key split table: the tone's 3rd word */
        tone = (struct ToneData *)((u8 *)track->tone.wav + k * 12);
        if (tone->type & (TONEDATA_TYPE_RHY | TONEDATA_TYPE_SPL))
            return;
        key = track->key;
        if (track->tone.type & TONEDATA_TYPE_RHY) {
            if (tone->pan_sweep & 0x80)
                rhythmPan = (u32)(((s32)tone->pan_sweep - 0xC0) << 1);
            key = tone->key;
        }
    } else {
        tone = &track->tone;
        key = track->key;
    }

    priority = (u32)track->priority + mplayInfo->priority;
    if (priority > 0xFF)
        priority = 0xFF;
    cgb = tone->type & TONEDATA_TYPE_CGB;

    if (cgb) {
        struct CgbChannel *c = soundInfo->cgbChans;
        if (!c)
            return;
        c += cgb - 1;
        chan = (struct SoundChannel *)c;
        if ((chan->statusFlags & 0xC7) && !(chan->statusFlags & SOUND_CHANNEL_SF_STOP)) {
            if (chan->priority > priority)
                return;
            if (chan->priority == priority && (u32)chan->track < (u32)track)
                return;
        }
    } else {
        /* a free channel; else a stopping one, then the lowest priority, then the latest track */
        u32 best_pri = priority;
        u32 best_track = (u32)track;
        int found_stopping = 0;
        struct SoundChannel *best = 0;
        s32 n = soundInfo->maxChans;

        chan = &soundInfo->chans[0];
        for (;;) {
            u8 st = chan->statusFlags;
            if (!(st & 0xC7))
                goto use;
            if (st & SOUND_CHANNEL_SF_STOP) {
                if (!found_stopping) {
                    found_stopping = 1;
                    best_pri = chan->priority;
                    best_track = (u32)chan->track;
                    best = chan;
                    goto next;
                }
            } else if (found_stopping) {
                goto next;
            }
            if (chan->priority < best_pri) {
                best_pri = chan->priority;
                best_track = (u32)chan->track;
                best = chan;
            } else if (chan->priority == best_pri) {
                if ((u32)chan->track > best_track) {
                    best_track = (u32)chan->track;
                    best = chan;
                } else if ((u32)chan->track == best_track) {
                    best = chan;
                }
            }
        next:
            chan++;
            if (--n <= 0)
                break;
        }
        chan = best;
        if (!chan)
            return;
    }
use:
    ClearChain(chan);
    chan->prevChannelPointer = 0;
    chan->nextChannelPointer = track->chan;
    if (track->chan)
        track->chan->prevChannelPointer = chan;
    track->chan = chan;
    chan->track = track;
    track->lfoDelayC = track->lfoDelay;
    if (track->lfoDelay)
        clear_modM(track);
    TrkVolPitSet(mplayInfo, track);
    *(u32 *)&chan->gateTime = *(u32 *)&track->gateTime;   /* gateTime, key, velocity, runningStatus */
    chan->priority = (u8)priority;
    chan->key = (u8)key;
    chan->rhythmPan = (u8)rhythmPan;
    chan->type = tone->type;
    chan->wav = tone->wav;
    *(u32 *)&chan->attack = *(u32 *)&tone->attack;          /* attack, decay, sustain, release */
    *(u16 *)&chan->pseudoEchoVolume = *(u16 *)&track->pseudoEchoVolume;
    ChnVolSet(chan, track);
    key = NoteKey(chan->key, track);
    if (cgb) {
        struct CgbChannel *c = (struct CgbChannel *)chan;
        u32 sweep = tone->pan_sweep;
        c->length = tone->length;
        if ((sweep & 0x80) || !(sweep & 0x70))
            sweep = 8;
        c->sweep = (u8)sweep;
        chan->frequency = soundInfo->MidiKeyToCgbFreq((u8)cgb, (u8)key, track->pitM);
    } else {
        chan->frequency = gba_pc_MidiKey2Freq(tone->wav, key, track->pitM);
    }
    chan->statusFlags = SOUND_CHANNEL_SF_START;
    track->flags &= 0xF0;
}

void ply_endtie(struct MusicPlayerInfo *mplayInfo, struct MusicPlayerTrack *track)
{
    u8 *p = track->cmdPtr;
    u32 key = *p;
    struct SoundChannel *chan;

    (void)mplayInfo;
    if (key < 0x80) {
        track->key = (u8)key;
        track->cmdPtr = p + 1;
    } else {
        key = track->key;
    }
    for (chan = track->chan; chan; chan = (struct SoundChannel *)chan->nextChannelPointer) {
        u8 st = chan->statusFlags;
        if ((st & 0x83) && !(st & SOUND_CHANNEL_SF_STOP) && chan->midiKey == key) {
            chan->statusFlags = st | SOUND_CHANNEL_SF_STOP;
            return;
        }
    }
}

/* ld_r3_tp_adr_i_unchecked */
static u32 NextByte(struct MusicPlayerTrack *track)
{
    u8 *p = track->cmdPtr;
    track->cmdPtr = p + 1;
    return *p;
}

void ply_lfos(struct MusicPlayerInfo *mplayInfo, struct MusicPlayerTrack *track)
{
    u32 v = NextByte(track);
    (void)mplayInfo;
    track->lfoSpeed = (u8)v;
    if (v == 0)
        clear_modM(track);
}

void ply_mod(struct MusicPlayerInfo *mplayInfo, struct MusicPlayerTrack *track)
{
    u32 v = NextByte(track);
    (void)mplayInfo;
    track->mod = (u8)v;
    if (v == 0)
        clear_modM(track);
}
#endif
