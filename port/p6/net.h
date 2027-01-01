// port/p6/net.h: the netplay facade over recomp-net + rbengine (
// X-Men 2's runner/netplay/ is the base design). Nothing here
// runs unless FFCC_NET is set: the netplay build's default run is the offline one.
//
// The game owns its loop, so the session runs as the sim step's driver (port/p6/sim.h set_driver): at
// every VI field boundary (the tick; netplay tick T = field F0 + T, F0 the first boundary) the driver
// admits the tick through recomp-net, applies every seat's sealed row (port_sim_step) and runs the
// game to the next boundary. Seats are the GBA ports: seat s plays SI channel s, its row 14 bits (the
// GBA's KEYINPUT bits 0-9, the command request + 1 in bits 10-13, 0 = none; the design notes). Every
// peer simulates every GBA natively (the emulated client is refused, Y5).
//
//   FFCC_NET=1                 a session (else nothing)
//   FFCC_NET_MODE=rollback|delay   rollback (default): recomp-net's episode driver, INCREMENTAL replays
//                              through the same step, snapshots by port/p6/state.h keyed in rbengine's
//                              ring; delay: recomp-net's delay-sync session, lockstep, no snapshot
//   FFCC_NET_SEAT=S, FFCC_NET_SEATS=N (2..8; 4 tested), FFCC_NET_SESSION_ID=ID (a random one per harness run)
//   FFCC_NET_SPECTATOR=1       R10: no seat (FFCC_NET_SEAT ignored): recomp-net's observer of the N players, wire
//                              slot N on the host's hub (so N <= 7); rollback mode, the hub, no saves; its driver
//                              pins lockstep (every seat's real row), never predicts or opens an episode
//   FFCC_NET_TRANSPORT=lan|hub (default lan for 2 seats, hub above: seat 0 relays)
//   FFCC_NET_BIND=127.0.0.1:PORT, FFCC_NET_PEER=127.0.0.1:PORT (hub guests: the host's); any address but
//                              loopback is refused unless FFCC_NET_ALLOW_REMOTE=1 (real sessions: unattended
//                              tests are loopback only)
//   FFCC_NET_DELAY=D (2), FFCC_NET_PREDICTION=P (6)   the defaults
//   FFCC_NET_KEYS=replay|live|none   the local seat's row: replay (default when FFCC_GBA_KEY_REPLAY is
//                              set): the corpus movie's GBA key events of this seat's channel, as the
//                              key state of the field the wire tick lands on; live: the host pads
//                              (the path); none: neutral
//   FFCC_NET_TEST_PAD=PERIOD:HOLD:MASK   OR'd into the local row on ticks t % PERIOD < HOLD (validation)
//   FFCC_NET_LOG=PATH          the session's log: start line, the driver's lines, per confirmed tick
//                              "TL" (master digest + every partition) and "ROWS", the summary
//   FFCC_NET_TIMELINE_EVERY=N  TL lines every N confirmed ticks (default 1)
//   FFCC_NET_KEYS=ticks, FFCC_NET_KEY_TICKS=LOG: a recorded session played back: this seat's column of the
//                              log's "NET rows" lines, by the tick each ran at
//   FFCC_NET_RECORD_ROWS=1: every confirmed tick's rows logged as "NET rows t= f= row= rows=" when they
//                              changed (the front door's default)
//   FFCC_NET_STATS_MS=MS: a "NET stats" line every MS of wall time (default 5000; 0 off): delay, round
//                              trip, each seat's input lead and silence, episodes, datagrams in and out, the machine
//   FFCC_NET_RESEND_CAP_MS=MS  (recomp-net patch 0025): delay mode's re-sends back off to MS (default 32;
//                              0: upstream's fixed 4 / 8 ms, the control)
//   FFCC_NET_PLANT=T[:ADDR]   the planted desync: one MEM1 byte (GC address, default 0x80001900)
//                              flipped before tick T runs, on this peer only
//   FFCC_NET_PLANT_UNDER_RESTORE=1  R5's replant premise: the plant waits, from T on, for a tick at which
//                              this seat has run a forced misprediction (FFCC_NET_INJECT_TICKS) whose correction is
//                              still owed, so that correction's restore (to before the plant) comes after it; past
//                              the injector's window with none owed it plants anyway, "the premise not met"
//   FFCC_NET_QUIESCE_AT=T      rollback: from tick T on, recomp-net's coordinated stop (no new episode, the
//                              peers told; the driver logs "RB quiesced ... Opened here: ..." once drained)
//   FFCC_NET_SPECTATORS=N      the host: the card, and so tick 0, waits until N spectators reached it
//                              (recomp-net patch 0019 starts one that came after the seats' START)
//   FFCC_NET_JOIN_LATE_MS=MS   the plant: this seat opens its session MS later (a process slow to start)
//   FFCC_NET_JOIN_AFTER=PATH|TEXT  the plant's anchor: ... counted from TEXT in the file PATH (another
//                              seat's FFCC_NET_LOG: the host's START, its tick 30), not from this process's start
//   FFCC_NET_PUMP_WIRE=0       the control: the waits that pump without polling leave the episode wire
//                              queued (the session refuses what overflows: status net_rb_ctrl_dropped; each refusal
//                              dated in the log, "NET episode wire refused", and the queues' capacity, peak and
//                              traffic in status net_rb_ctrl_cap/_peak/_rx: recomp-net patch 0024)
//   FFCC_NET_INJECT_TICKS=A[-B]  rollback: recomp-net's misprediction injector (FFCC_RB_FORCE_MISPREDICT)
//                              held but on ticks A..B: a test's forced misprediction on the tick it is about
//   FFCC_NET_LINGER_MS=MS     at exit, the session pumped this long (default 1500) so a peer still
//                              waiting gets the last rows, then BYE
//   FFCC_NET_LINGER_RULE=tip   the control: at a common end (FFCC_ROWS) wait for the others' input tips
//                              to reach this seat's, as before; default: for every other seat's END marker
//                              (recomp-net patch 0017: it ran its last tick), its BYE or its silence, at most
//                              FFCC_NET_LINGER_MAX_MS (30,000), reading the peers' last commits meanwhile
//   FFCC_NET_LINGER_FOLD=0     the control: a linger on pump_wire (a spectator's, a seat leaving alone, the
//                              tip rule's) reads the peers' commits but leaves the confirmed watermark where its last
//                              tick left it, as before; default: each pump folds them in (recomp-net patch 0027).
//                              Its plant, FFCC_RB_COMMIT_HOLD_MS=MS: every peer commit read but tick 0's is held MS
//                              first (a slow relay; validation only). The log's "NET end fold" line has both numbers
//   FFCC_NET_END_STALL=MS[:F]  R5's plant: this seat stops MS once, after the first live tick with at most F
//                              (0) game frames left before FFCC_ROWS
//   FFCC_NET_END_IDLE_MS=MS    the end's wait for a seat heard (a datagram within 2 s) whose input tip and last commit
//                              haven't moved for MS (default 10,000; a harness's 60,000): that seat is left behind,
//                              named (status net_end_abandoned / _why), and this seat ends; 0: the control (wait for its
//                              END, BYE, silence or FFCC_NET_LINGER_MAX_MS, as before)
//   FFCC_NET_END_SERVE=0       the control: a delay-mode seat at its end no longer re-sends its last input
//                              confirms (recomp-net patch 0022's serve_end), so a seat that lost one waits there
//   FFCC_NET_PLANT_CONFIRM_HOLD=SEAT[:F]  R7's plant: that seat, once at most F (2) game frames are left,
//                              withholds its input confirms in play (only its end's serve sends them)
//   FFCC_NET_PLANT_END_SILENT=SEAT  R5's plant: that seat, at a common end, stays (heard) but never announces
//                              its end; the others must leave it behind (FFCC_NET_END_IDLE_MS)
//   FFCC_NET_DESYNC_RUN_CLOCK=0   the control: the desync rule's 20 s by the wall clock; default: only
//                              the time this seat ran ticks (a gap of 2 s or more between ticks is not counted)
//   FFCC_NET_KEEP_PLAYING=1    netcli sets it: a guest who leaves, is silent or whose game stops matching doesn't end the
//                              session. Two seats: the host plays on alone. Three or four, rollback over the hub: the host stops
//                              at the tick it stands at, every seat left brings its game to that tick and answers with its
//                              digest, and they open a new library session from there; the host's row carries the missing
//                              seats' buttons (follow_row). Unset, or the host gone, or with spectators, more than four
//                              seats, delay mode or a harness's coordinated stop: the session ends as before (exit 74 / 75)
//   FFCC_NET_WORD_MS=MS        ... how long a guest waits for the host's word about a seat that is gone (20,000)
//   FFCC_NET_REGROUP_MS=MS     ... how long one regrouping may take before the host ends the session (45,000)
//   RNET_SIM_LATENCY_MS / _JITTER_MS / _LOSS_PCT / _SEED   recomp-net's receive-side link simulator; its hold queue
//                              grows to RNET_SIM_QUEUE_MAX (65,536; patch 0022); status net_sim_held / _dropped /
//                              _overflow / _peak / _cap (an overflow: the link that ran was not the configured one)
//   FFCC_RB_<NAME> / RNET_RB_<NAME>   the episode driver's knobs (FORCE_MISPREDICT, SNAP_INTERVAL, ...)
//   FFCC_NET_CARD_APPLY=0      the control only: a guest keeps its own card instead of the host's (the
//                              boot digest, which covers the card, then refuses the match at tick 0)
//
// R8, the host-authoritative card: the host's mounted card image (FFCC_CARD's run copy) is sent to every
// guest before tick 0 by recomp-net's STATE transfer (op SRAM; admission waits for it) and replaces the
// guest's run copy before the game mounts it; every peer's card writes are held (Aurora patch 0031) and
// only the host commits them, one image per save the game makes, once that save's tick is confirmed;
// a guest never writes a card. The card's hash is a digest part ("card"), so the boot digest compares it.
// Every session installs the loopback guard (port/p6/loopguard.h) unless FFCC_NET_ALLOW_REMOTE=1.
#pragma once

namespace ffcc::net {

void init();      // after sim::init (the driver needs the sim step), before OSInit
bool active();    // FFCC_NET was set and the session is configured
bool seat_here(int seat);   // that player is in the session and hasn't dropped out
bool host_saves();       // a guest: the game is saved on the host's card, and their character goes home from it
bool quit_ends_game();   // this player leaving ends it for the others too: the host, or a guest the rest can't go on without
long long stall_ms();   // how long this seat has waited for the others in all (status net_stall_ms)
bool spectator();   // ... and this process follows it without a seat (R10's FFCC_NET_SPECTATOR)
// at exit: linger, BYE, status "net_*", the summary line; why = main.cpp's exit_reason ("rows": every seat
// ends at the same row, so the linger waits for the others to get there)
void finish(const char* why = nullptr);
// the tick finish() named a desync at (a fork of the confirmed chain the session ended on), 0
// none: main.cpp then ends the run as a desync (exit 75, exit_reason "desync")
unsigned desync_at_end();
// while this seat waits for the others before the first tick (or for the host's card), the
// session calls `hook` at most every 15 ms (what: "the other players" | "the host" | ...; waited_ms since
// the wait began), and once with what = nullptr when the game starts. main.cpp's pumps the window's
// events and presents a waiting screen, so a long wait never reads "Not responding".
using WaitHook = void (*)(const char* what, unsigned waited_ms);
void set_wait_hook(WaitHook hook);
// a spectator (FFCC_NET_SPECTATOR=1, netcli's --spectate) ends cleanly when the players leave: the
// session calls `hook("session_over")`, which must not return (main.cpp's leave with exit 0)
using EndHook = void (*)(const char* reason);
void set_end_hook(EndHook hook);
// Also logged since P8, through recomp-net patch 0010: "[netplay] received: A:P <what>" for the
// first datagram from each address and each refused one with its reason (another session, protocol,
// seat count, wire version, not the peer); status net_rx_datagrams / net_rx_refused / net_rx_sources.
// FFCC_NET_RX_DIAG=0 turns the lines off.
// The game's card ops (port/runtime's port_card_callback): a save's last write ("writeA000", READY)
// is recorded at the tick being run, committed by the host once that tick is confirmed
void card_op(const char* op, int result);

}  // namespace ffcc::net
