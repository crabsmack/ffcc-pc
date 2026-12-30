// port/audio/snd_replay.h: the sound driver's commands and queries at the oracle's AX ticks.
//
// The console's RedSound driver owns its state on its own thread (priority 4), woken by the AX callback every
// 5 ms (_RedAXCallback -> _MainThread: MainControl, StreamControl, _ExecuteCommand). The game (priority 16)
// talks to it only through CRedSound's methods: commands go into a ring the next AX tick executes, queries
// read the driver's tracks, streams and entry tables directly. The game's frame takes CPU time, so on the
// console each AX tick falls between two particular calls of the frame: the commands before it are applied
// by it, the queries after it see what it did. The port's game code takes no virtual time: every call of a
// frame came before every AX tick of its fields, so a query saw the driver as it stood at the frame's start
// and every command waited for the frame's end. tas_y3_cave row 6,242: the oracle's tick fell between
// PlaySe's two commands (the play at volume 0, then its fade-in), CSound::Frame then found the looping SE at
// volume 0 with no fade and stopped it; the port's query came before any tick.
//
// The replay (FFCC_SND_REPLAY=path, tools/corpus/snd_log.py's file, which run.py passes when it sits beside
// the reference): per oracle AX callback, its time on the port's clock (the VI fields before it, the port's
// field k starting at k x 675,675, plus its ticks into its field), the game frame it fell in, how many
// CRedSound calls that frame had made before it and the command ring's write index then; per frame, the
// CRedSound methods called, in order (a run of the polls ReportStandby or DMACheck counted once on both
// sides: how long a spin lasts is the machine's). An oracle callback is the port's within half an AX frame
// of it on the AI's grid (measured: the oracle's are 0.92 ms before the port's, tas_y3_cave). At each
// CRedSound call (port_snd_sync, game/src/RedSound/RedSound.cpp) the port first runs every AX tick the oracle
// ran before that call: virtual time moves to the next AI interrupt, which fires the AX callback and lets the
// driver's thread run; past the field's end the interrupt is delivered early instead (port_ai_deliver_next),
// never a VI field boundary mid-frame. Each tick's _ExecuteCommand applies only the commands the oracle's
// had (port_snd_exec_stop). Off without the file: nothing changes. Status: snd_replay_* (port_snd_finish).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// The CRedSound methods, numbered as the oracle's log numbers them (tools/dolphin/patches/sndlog.diff
// kSndHooks; tools/corpus/snd_log.py FUNCS).
enum PortSndFn {
    PORT_SND_GetProgramTime = 0, PORT_SND_ReportStandby, PORT_SND_DMAEntry, PORT_SND_DMACheck, PORT_SND_SetSoundMode,
    PORT_SND_GetSoundMode, PORT_SND_SetReverb, PORT_SND_SetReverbDepth, PORT_SND_SetMusicData, PORT_SND_ReentryMusicData,
    PORT_SND_MusicStop, PORT_SND_MusicPlay, PORT_SND_MusicCrossPlay, PORT_SND_MusicNextPlay, PORT_SND_MusicMasterVolume,
    PORT_SND_MusicFadeOut, PORT_SND_MusicVolume, PORT_SND_SetMusicPhraseStop, PORT_SND_SetSeBlockData,
    PORT_SND_SetSeSepData, PORT_SND_ClearSeSepData, PORT_SND_ClearSeSepDataMG, PORT_SND_ReentrySeSepData,
    PORT_SND_SePlayState, PORT_SND_SeStop, PORT_SND_SeStopMG, PORT_SND_SePlay, PORT_SND_SeMasterVolume,
    PORT_SND_SeFadeOut, PORT_SND_SeVolume, PORT_SND_SePan, PORT_SND_SePitch, PORT_SND_SePause, PORT_SND_GetSeVolume,
    PORT_SND_ReportSeLoop, PORT_SND_DisplaySePlayInfo, PORT_SND_StreamPlayState, PORT_SND_GetStreamPlayPoint,
    PORT_SND_StreamStop, PORT_SND_StreamPlay, PORT_SND_StreamVolume, PORT_SND_StreamPause, PORT_SND_SetWaveData,
    PORT_SND_ClearWaveData, PORT_SND_ClearWaveDataM, PORT_SND_ClearWaveBank, PORT_SND_ReentryWaveData,
    PORT_SND_DisplayWaveInfo, PORT_SND_TestProcess, PORT_SND_Start, PORT_SND_End, PORT_SND_Init,
    PORT_SND_FN_COUNT
};

// A CRedSound method's entry (fn: PortSndFn): the oracle's AX ticks before this call run first.
void port_snd_sync(int fn);
// _RedAXCallback (interrupt context), before its RedMasterTimeInc: `master` the driver's m_RedMasterTime.
void port_snd_ax(int master);
// _ExecuteCommand: the ring's read index `old_idx` and write index `now_idx` (0..ring-1); returns the index to
// stop at: the oracle's write index at this tick when it lies in [old_idx, now_idx], else now_idx.
int port_snd_exec_stop(int old_idx, int now_idx, int ring);
// main.cpp's finish(): the counters to the status.
void port_snd_finish(void);

#ifdef __cplusplus
}
#endif
