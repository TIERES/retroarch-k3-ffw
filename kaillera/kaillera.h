 //******************************************************//
 //****************** KAILLERA NETPLAY ******************//
 //******************************************************//
#ifndef KAILLERA_H
#define KAILLERA_H


#define MAX_GAMES 100
#define MAX_INPUTS 8

//#define KAILLERA_DEFAULT_MINIMAL 2
//#define KAILLERA_DEFAULT 4
#define KAILLERA_NEED_ANALOG 8

#define INIT_FRAMES 120

/* input_state() gives the core neutral input for the game's first
   INIT_FRAMES frames (current_core_frame) - every machine starts at frame 0,
   so they all mask the same frames. A Reconectar goes live after a different
   number of replay frames on each PC (the host 3, the others ~100), and the
   host went on masking input the others already applied: whoever held a
   button at the release desynced the match (TUTORIAL x TIERES, 2026-12-03 -
   reproduced exactly with the harness). True from the go-live on, on every
   PC: no mask after it (kailleraGameCallback() clears it). */
extern bool kailleraInputMaskOff;

/* This frame's mask, worked out once per frame by kailleraInputMaskUpdate()
   (core_run(), after the input came in) for input_state(). The mask belongs
   to the match's first INIT_FRAMES frames: a Reconectar's replay counts them
   by its own position (the records played), not by the frames this game ran.
   The saved point loads on the 3rd frame, so the replay's next 117 frames
   played with no input at all - the timeline went its own way from there
   (TUTORIAL x TESTE, 2026-12-08: the host's state at the end matched that,
   byte for byte, in the harness). */
extern bool kailleraInputMaskNow;
void kailleraInputMaskUpdate(void);

#define COMMAND_SAVE_STATE 1
#define COMMAND_LOAD_STATE 2
#define COMMAND_RESET 3
#define COMMAND_SWAP 4
#define COMMAND_TAKE 5
#define COMMAND_SWAP_RESET 6
/* Anti-desync rollback (kaillera_sync.c) - like the ones above, sent inside
   the input stream so every machine executes them after the same frame.
   RESTORE carries the restore point's id in bits 4-15. */
#define COMMAND_DESYNC_RESTORE 7
#define COMMAND_DESYNC_RESUME  8

/* retry-connect - must match kaillera-client's kcore/k_instruction.h
   RC_ACTION_* exactly (two separate repos, no shared header). */
#define RC_ACTION_PAUSE     1
#define RC_ACTION_RESUME    2
#define RC_ACTION_GO_LIVE   3
#define RC_ACTION_REWIND_TO 4 /* reserved - not implemented yet */
#define RC_ACTION_STATE_READY 5
/* The host plays the replay, at frame_index (a few times a second) - the
   other PCs play along (kailleraRetryConnectFollowHost(), kaillera.c). The
   DLL keeps it: it never comes back from kailleraRetryConnectPoll(). */
#define RC_ACTION_HOST_AT   8


typedef struct {
   int playerNumber;
} player;


extern player players[MAX_INPUTS];
extern int kaillera_swap_cntr;

void input_state_kaillera(unsigned port, unsigned device, unsigned idx, unsigned id);
void LoadKaillera();
void kailleraBroadcasterStartIfRequested(void);
int kailleraSyncData(void* value, const int len);
void EndKailleraGame();
void GetClientVersion(char* version);
void AddGamesToList();
void kMessage_core_info();
void kailleraChatSendExternal(const char* messge);
/* Memory Card online - the DLL's optional kailleraMemcardPrepare(), or -2
   when the loaded DLL doesn't have it. See kaillera.c. */
int kailleraMemcardPrepareExternal(const char* contentId, const char* gameFile, const char* dir);
/* After a successful prepare: the slots left without a memory card (bit 0 =
   slot 1, bit 1 = slot 2) - 0 when the loaded DLL doesn't say. */
int kailleraMemcardEmptySlotsExternal(void);
/* Placar ao vivo: whether to read the match from the game's RAM (the DLL
   says so only with the player logged into the WE Camp account; 0 for DLLs
   without kailleraLiveEnabled()) and the state read (JSON) for WE Camp. See
   kaillera.c. */
int kailleraLiveEnabledExternal(void);
void kailleraLiveMatchExternal(const char* stateJson);
void cp1251_to_utf8(char* out, const char* in);
extern bool kailleraNetplay;
extern bool kailleraInitialised;
// True whenever the active Kaillera session is n02's Playback mode (static
// .krec file, "Replays Online", or Watch Live) rather than P2P/Server. Unlike
// those two, Playback has no live peer to stay in lockstep with, so hotkeys
// normally disabled while any Kaillera session is active (see kailleraInitialised
// checks) can safely be allowed. Only meaningful once a game has actually
// started (set from kailleraGameCallback() via the optional
// kailleraIsPlaybackMode() DLL export - absent on older/other Kaillera DLLs,
// which always leave this false).
extern bool kailleraPlaybackMode;

/* retry-connect - resume a dropped match from a recorded .krec as a
   synchronized group replay, navigated with RetroArch's own native Pause key
   (host only, repeatable) and committed to live play with Enter (host only,
   only valid while paused). See kaillera-client's kcore/kaillera_retryconnect.h
   for the DLL-side half of this - these are thin wrappers around 3 optional
   exports (kailleraRetryConnectCanControl/NotifyLocalControl/Poll), resolved
   via GetProcAddress like kailleraIsPlaybackModeF above and safely no-op on
   any DLL that doesn't have them.

   True only for the room's host while a retry-connect session is active -
   must be checked before letting local Pause/Enter do anything during a
   Kaillera session (a peer's local presses must not affect anyone). */
bool kailleraRetryConnectCanControl();

/* True for every client (host or peer) while a retry-connect session is
   active - unlike kailleraRetryConnectCanControl() above, does not imply
   "is host". Needed to tell a retry-connect peer apart from someone using
   n02's ordinary standalone Playback/Watch mode (kailleraPlaybackMode is
   true in both cases, but only the former has a host to defer to): peers
   must not be able to fast-forward on their own during a group replay (see
   the fast-forward hotkey block, runloop.c), while solo playback keeps
   fast-forwarding freely for whoever's watching. */
bool kailleraRetryConnectActive();

/* A Reconectar's start shows only the countdown: runloop_msg_queue_push()
   asks this first, and a message it holds (true) isn't shown now - see
   kaillera.c. icon/category: enum message_queue_icon/_category.
   kailleraOsdReleaseAll(): the game ended, show whatever is held. */
bool kailleraOsdHold(const char *msg, unsigned prio, unsigned duration,
      bool flush, int icon, int category);
void kailleraOsdReleaseAll(void);

/* Call when the local user (already confirmed to be the host via
   kailleraRetryConnectCanControl() above) presses native Pause/Resume, or
   Enter to go live - relays it to every other player via the DLL, tagged
   with the current frame (current_core_frame below). action is one of
   RC_ACTION_PAUSE/RESUME/GO_LIVE. */
void kailleraRetryConnectNotify(int action);

/* Re-evaluates kailleraPlaybackMode from kailleraIsPlaybackModeF() (the DLL
   export) right now, instead of waiting for the next kailleraGameCallback()
   (the only other place it's set - see kailleraPlaybackMode's own doc
   comment above). Needed because a retry-connect group replay can end (go
   live) mid-match, unlike every other case that variable covers, which only
   change at a match boundary; without this, fast-forward could stay allowed
   into live play. Call this anywhere kailleraPlaybackMode might have just
   gone stale - currently: every kailleraNetplay frame (runloop.c) and
   whenever kailleraRetryConnectPauseTick() below processes a GO_LIVE. */
void kailleraRetryConnectRefreshPlaybackMode();

/* Call once per frame while the frontend is natively paused (runloop.c's
   RUNLOOP_STATE_PAUSE branch) - this is the only channel retry-connect has
   to reach a paused client, since the normal per-frame sync
   (kailleraSyncData(), called from core_run()) does not run at all while
   paused. Detects the local Enter key (only acted on for the host, and only
   while genuinely paused - Enter has no effect otherwise) and drains/applies
   any PAUSE/RESUME/GO_LIVE a peer sent while we were paused. */
void kailleraRetryConnectPauseTick();

/* Call once per core_run() frame (kailleraNetplay only) - the complement to
   kailleraRetryConnectPauseTick() above for the common case where we're NOT
   currently paused. Drains and applies any PAUSE/RESUME/GO_LIVE/STATE_READY
   a peer sent, exactly as kailleraRetryConnectPauseTick() does while paused -
   needed because fast-forward during a group replay is host-only and purely
   local (see kailleraRetryConnectUploadState() below), so everyone else just
   keeps running core_run() normally at their own pace until the host's next
   signal arrives, and that signal has to be caught from here, not from the
   paused-only channel. */
void kailleraRetryConnectFrameTick();

/* True for a short window (both host and peer) right after the go-live
   countdown ends and control is actually handed back - see
   RETRYCONNECT_NEUTRAL_INPUT_MS in kaillera.c. While true, the local
   player's real controller state should still be sampled/polled normally
   (so hotkeys etc. keep working) but must NOT be sent as this frame's
   Kaillera input - runloop.c zeroes its own slot of netjoy/netjoy_ex right
   before kailleraSyncData() ships it, so both sides exchange one guaranteed
   second of clean neutral frames before real input starts flowing, instead
   of whatever each player happened to be physically holding at the
   arbitrary, unsynchronized instant control came back. Always false outside
   retry-connect (starts false, only ever armed by the go-live countdown
   above). */
bool kailleraRetryConnectSuppressLocalInput();

/* Host-only: call right after locally pausing (the pause hotkey block,
   runloop.c) - takes a core_serialize() snapshot of exactly this frame and
   hands it to kailleraRetryConnectUploadState() below. Every host Pause
   sends a fresh one (host may pause/resume/re-pause any number of times
   while searching for the right moment; the peer just loads whichever one
   arrived most recently, staying paused - see kaillera.c's
   ApplyRetryConnectStateReady()). No-op if not host (defense in depth -
   the caller is expected to have already gated this itself). */
void kailleraRetryConnectCaptureAndSendState();

/* Call right before a pause turns fast-forward off (Reconectar host, replay
   playback): the paused screen keeps a copy of the last frame instead of the
   video driver's own texture, which leaving fast-forward recreates - with
   Vulkan the pause right after fast-forward was black (kaillera.c). */
void kailleraPinCachedFrame(void);

/* Reconectar's saved points (kaillera_sync.c's restore points, kept by the
   DLL so a Reconectar can open the replay right there): the DLL's input
   count, to take right after serializing one (-1: no such DLL); the frame on
   screen as [pixels][trailer] (malloc'd, NULL if none); and the hand-off of
   a point every PC confirmed (`frame` = that count). */
int  kailleraResumeMarkExternal(void);
void *kailleraFrameImageCopy(size_t *size);
bool kailleraResumePointSaveExternal(int frame, const void *state, size_t state_size,
      const void *image, size_t image_size);

/* Three points per match (Walter, 2026-12-08): the newest one (slot 0) and
   two older ones about a minute apart (slots 1 and 2), each with the match's
   clock and score then - the Reconectar lists them to pick from. The same 12
   bytes as kaillera-client's ResumeClock. An older DLL only takes slot 0
   (kailleraResumePointSave(), no clock). */
#pragma pack(push, 1)
typedef struct
{
   unsigned char  kind;     /* RC_CLOCK_* */
   unsigned char  period;   /* 0/1 the halves, 2/3 extra time, 4 the penalty shootout */
   unsigned char  flags;    /* RC_CLOCK_OVER, RC_CLOCK_SWAPPED */
   unsigned char  reserved;
   unsigned char  score[2];
   unsigned char  pens[2];  /* the shootout's score (period 4) */
   unsigned short clock;    /* frames left in the period */
   unsigned short half;     /* the period's length in frames */
} rc_point_clock_t;
#pragma pack(pop)
#define RC_CLOCK_NONE  0 /* not a game the Placar ao vivo reads (or not logged in) */
#define RC_CLOCK_MATCH 1 /* a match being played */
#define RC_CLOCK_MENU  2 /* out of a match (menus, the result screen...) */
#define RC_CLOCK_OVER  1 /* the referee ended the period */
#define RC_CLOCK_SWAPPED 2 /* the game's scoreboard shows VISITA first then (WE2002's 2nd half) */
bool kailleraResumePointSave2External(int frame, const void *state, size_t state_size,
      const void *image, size_t image_size, const rc_point_clock_t *clock, int slot);

/* The Reconectar's pick was "por timeline": the replay opens paused (at the
   chosen point or its start) and the host steers - no going live by itself,
   no messages held. */
bool kailleraRetryConnectTimeline(void);

/* Host-only: uploads `data`/`size` (a core_serialize() blob, taken the
   instant fast-forward stops - see the pause hotkey block, runloop.c) to the
   community server and, on success, notifies every other player
   (RC_ACTION_STATE_READY) so they load that exact state instead of trying to
   reach the same frame by replaying frame-by-frame themselves. Fast-forward
   during a group replay is host-only and purely local for exactly this
   reason: different machines/cores aren't guaranteed to reach the same frame
   at the same real-world time, so nobody but the host ever fast-forwards -
   everyone else jumps via this state hand-off instead. No-op (and no error)
   if the DLL predates this export or the caller isn't host. */
void kailleraRetryConnectUploadState(const void* data, int size);

/* Downloads the state kailleraRetryConnectUploadState() above just uploaded,
   into the caller-owned outBuffer (capacity bufferCap - size it from
   core_serialize_size(), which must match across every client since they all
   run the same core/content). Returns the number of bytes written (pass
   straight to core_unserialize()), or -1 on any failure (network, no state
   uploaded yet, DLL too old, buffer too small). *outFrameIndex receives the
   .krec frame index the state was taken at, so the caller can also fast
   -forward (skip, not simulate) its own local replay position to match. */
int kailleraRetryConnectDownloadState(void* outBuffer, int bufferCap, int* outFrameIndex);

/* Checkpoint-based rewind for solo "Reproducao de Replay" (static local-file
   Playback - kailleraPlaybackMode true, but NOT a retry-connect group replay
   and NOT "Watch Live" streaming, neither of which have a fixed underlying
   file to rewind within). Call once per frontend tick (both while paused and
   while running - the Left-arrow rewind key needs to work either way,
   mirroring retry-connect's own Pause/FrameTick split). No-op (cheap) outside
   that specific mode. See kaillera.c for the actual checkpoint ring buffer. */
void kailleraPlaybackRewindTick();

/* Retry-connect's counterpart to kailleraPlaybackRewindTick() above - shows
   the same shared toolbar (Rebobinar/Pausar/Avancar segure/Avancar 10x-1x/
   Selecionar) during an active group replay instead of solo Playback/Watch
   Live, host-only-gated (only the host navigates - see
   kailleraRetryConnectCanControl()). Call from the exact same two call
   sites as kailleraPlaybackRewindTick() (both are no-ops outside their own
   mode, so calling both unconditionally every tick is fine - they're
   mutually exclusive). */
void kailleraRetryConnectToolbarTick();

/* "Ir direto para o Ao Vivo!" - host-only, call once per kailleraNetplay
   frame (runloop.c's core_run(), same call site as
   kailleraRetryConnectFrameTick() above). Checks (self-rate-limited on the
   kaillera-client side, so cheap to call every frame) whether a spectator
   asked for a fresh sync point and, if so, takes a core_serialize() - no
   need to pause, this host is playing live - and uploads it. No-op unless
   actually hosting with "Stream ao vivo!" enabled. */
void kailleraWatchServiceStateRequest();

/* WE Camp broadcaster - call right after kailleraWatchServiceStateRequest():
   the savestate a WE Camp card's start asked for (the settings screen, a
   Repeat or the kickoff), handed to the DLL - which uploads it only from the
   PC sending the Stream ao vivo. No-op otherwise (nearly every frame). */
void kailleraWatchServiceCheckpoint(void);

/* The card key of a Reconectar's go-live savestate (wg-camp's
   broadcaster.RECONNECT_CARD): the resumed match, played by the broadcaster
   from its first live frame. Its frame is the Placar ao vivo's count, 1 there
   (a card's start never is: a session starts at the game's boot). */
#define KAILLERA_RECONNECT_CARD 1

extern volatile int kailleraInitialisedInternal;
extern int kNumPlayers;
extern int kPlayerNumber;
extern int kReceivedCommand;
extern int stop_execute_shit;
extern char* fname;
extern char* cpath;
extern unsigned int current_core_frame;

extern int kailleraPacketSize;
extern int kailleraCommands;
extern int16_t joy[MAX_INPUTS][6];
//extern int16_t netjoy_min[MAX_INPUTS][1];
#ifdef KAILLERA_DEFAULT
extern int16_t netjoy[MAX_INPUTS][2];
#endif
extern int16_t netjoy_ex[MAX_INPUTS][6];
//extern int kaillera_buttons_write;
extern int kailleraSwitch;

extern unsigned track_0_port_cntr;
extern unsigned _trackal_device[100];
extern unsigned _trackal_idx[100];
extern unsigned _trackal_id[100];

#endif
