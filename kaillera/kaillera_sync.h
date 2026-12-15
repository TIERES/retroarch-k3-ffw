 //******************************************************//
 //************ KAILLERA NETPLAY - ANTI-DESYNC **********//
 //******************************************************//
#ifndef KAILLERA_SYNC_H
#define KAILLERA_SYNC_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <boolean.h>

/* Kaillera only keeps the players' *inputs* in lockstep - it assumes every
   machine starts the game from a bit-identical state and emulates it with
   bit-identical settings. Nothing used to enforce that, so each player's own
   memory card, core options, BIOS and controller type silently leaked into
   the match and desynced it. This module closes those gaps:

   1. Neutral start: no SRAM load/save, no auto-loaded savestate, no restored
      disk index while a Kaillera game is loading/running.
   2. Canonical settings: determinism-relevant core options (PCSX ReARMed) and
      controller types are forced to the same values on every machine - the
      player's own .opt / remaps are only overridden in memory, never saved.
   3. Fingerprint handshake: once the content is loaded, every player posts a
      "[SYNC] ..." game-chat line (core version, content CRC32, BIOS actually
      loaded, forced-settings hash) and compares it with everyone else's,
      warning on screen when something differs.
   4. Desync detector: every ~5s each player posts a digest of the core's
      system RAM for the same frame window; the first mismatch is shown on
      screen and, like everything above, written to logs\kaillera_sync.log.

   All of it is gated on kailleraInitialisedInternal, i.e. only while a
   Kaillera game (live, retry-connect, playback or Watch Live) is loading or
   running - offline play keeps each player's settings untouched. */

/* Main thread, once, from LoadKaillera() - before any game can start. */
void kailleraSyncInit(void);

/* From the Kaillera game callback (DLL thread), before content loads.
   no_memcard = the room's "Sem M. Card" checkbox (kaillera-client): no memory
   card in either slot and no .srm load/save; false = everyone keeps their
   own cards, and the fingerprint compares card 1's contents instead.
   multitap = the room's "MultiTap" checkbox: with 3+ players PCSX ReARMed
   gets a PSX Multitap in port 1 (3-4 players) or ports 1 and 2 (5-8). */
void kailleraSyncGameBegin(int num_players, bool playback, bool no_memcard,
      bool multitap, int memcard_mode);

/* The room's memory card choice as reported by the DLL's optional
   kailleraGetMemcardMode() export. */
#define KSYNC_MEMCARD_NONE   0
#define KSYNC_MEMCARD_OWN    1
#define KSYNC_MEMCARD_ONLINE 2

/* Main thread, right before the Kaillera game's core + content load. For an
   online-memory-card room running PCSX ReARMed: hashes the content
   ("CRC32:SIZE", as the fingerprint does), asks the DLL to fetch both cards
   (slot 1 = 1P's, slot 2 = 2P's) into a folder of their own and, if that
   worked, makes the core use them (both slots "shared", save directory =
   that folder - see kailleraSyncSaveDirectory()). On failure the match is
   played with no memory card. No-op for every other room/core. */
void kailleraSyncPrepareMemcards(const char *content_path, const char *core_path);

/* The WE Camp broadcaster (feature/wecamp-broadcaster): called by
   kailleraSyncPrepareMemcards() once a Watch Live's cards (the versions its
   marker names) are in `dir` as pcsx-card1.mcd / pcsx-card2.mcd, right before
   the core loads them - it may write over them the cards the savestate it
   starts from was taken with. NULL = nothing (players, replays). */
extern void (*kailleraSyncMemcardsReadyHook)(const char *dir, unsigned empty_slots);

/* The Kaillera room's ISO check, before Start (kaillera.c's
   kailleraContentIdForGame(), asked by the DLL from its window's thread):
   "CRC32:SIZE" of a game's content - the same value the fingerprint sends at
   game start and the placar ao vivo uses. Never blocks: start = true hashes it
   on a thread of its own (unless the same unchanged file was hashed already);
   then 1 = `out` has it, 0 = still hashing (ask again), -1 = couldn't read it
   (or a game started meanwhile). */
int kailleraSyncContentId(const char *content_path, const char *core_path,
      bool start, char *out, size_t len);

/* RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY hook: the online cards' folder while
   such a game is loading/running, NULL otherwise. */
const char *kailleraSyncSaveDirectory(void);

/* Main thread, right after the Kaillera game's content finished loading. */
void kailleraSyncContentLoaded(void);

/* Main thread, once per Kaillera frame (core_run()). */
void kailleraSyncFrameTick(void);

/* Main thread, right after each Kaillera frame's retro_run(), with that
   frame's number (current_core_frame) - feeds the periodic RAM digest that
   detects an actual mid-match desync (4. below). */
void kailleraSyncAfterFrame(unsigned frame);

/* Placar ao vivo: the WE Camp card a savestate was asked for (its start
   frame - the match's settings screen, a Repeat or its kickoff), once; 0 =
   none. kaillera.c takes the savestate at the top of the next frame and the
   DLL uploads it from the PC sending the Stream ao vivo - the broadcaster
   starts the match's YouTube live from it. */
unsigned kailleraSyncCheckpointWanted(void);

/* The Placar ao vivo's number for core frame `core_frame` (current_core_frame),
   asked at the top of that frame, before it runs: the count restarts at 1 on
   a Reconectar's first live frame (kailleraSyncRetryConnectGoLive()). */
unsigned kailleraSyncLiveFrameOf(unsigned core_frame);

/* The WE Camp broadcaster's overlay (record_wecamp.c): the side each of
   players 1-4 picked at the game's controller select - 0 LOCAL (left), 1
   VISITA (right), 0xFF none - from the RAM table the Placar ao vivo reads
   (WE2002, WE4, WE2000 U-23, J.League 2001, and J.League 2000 2nd - this
   one only here, not in the Placar ao vivo; WE3 has none: its Exhibition
   mode instead, inside a match - 1P vs 2P, 1-2P vs CPU on the left...).
   In the 2nd half and extra time's 2nd half, when the teams have changed
   ends, the sides come flipped (LOCAL on the right), as the pitch and the
   game's scoreboard show them - in every one of these games.
   False while there is no choice to show: other games, or not a pad on each
   side yet (menus, the DEMO). Main thread (the video callback, after
   retro_run()). */
bool kailleraSyncPadSides(uint8_t sides[4]);

/* A player left the Kaillera game (drop callback, any thread): no new card,
   and the Reconectar's points are saved on the next frame, with no new ones
   after them (see ksync_player_left). */
void kailleraSyncPlayerDropped(const char *nick);

/* Retry-connect go-live (end of the countdown, host and peers alike): every
   side resumes from the same loaded state, so the RAM desync detector -
   off during the replay phase, whose frame counters differ per machine -
   starts here, numbering frames from this point. */
void kailleraSyncRetryConnectGoLive(void);

/* 5./6. Restore points + rollback. Every ~10s each machine serializes the
   core at the same frame and keeps the last few, trading a hash of each.
   When the detector finds a desync, the host (player 1) sends
   COMMAND_DESYNC_RESTORE through the input stream by itself - up to 3 times
   per match, then only with BACKSPACE (RetroArch window focused). After that
   same frame every machine freezes for a 3 s countdown ("Voltando em 3...",
   BACKSPACE on the host = further back); player 1 then
   sends COMMAND_DESYNC_RESUME and, after that same frame, every machine loads
   its own copy of the same verified point and continues from it. */
enum
{
   KSYNC_FRAME_RUN = 0, /* normal frame: run the core */
   KSYNC_FRAME_FROZEN,  /* rollback countdown: don't run the core */
   KSYNC_FRAME_RENDER   /* frozen, but run this one frame with neutral input
                           to show the point just restored */
};

/* core_run(), every Kaillera frame, instead of an unconditional retro_run(). */
int kailleraSyncFrameMode(void);

/* core_run()'s post-frame command switch: COMMAND_DESYNC_RESTORE/RESUME. */
void kailleraSyncOnCommand(int command);

/* Whenever a Kaillera game ends. */
void kailleraSyncGameEnd(void);

/* From the chat callback (DLL thread). Returns true when the line was a
   "[SYNC]" handshake line and must not be shown as normal chat. */
bool kailleraSyncHandleChat(const char *nick, const char *text);

/* True while a Kaillera game is loading or running. */
bool kailleraSyncActive(void);

/* ...and it's a "Sem M. Card" game: keep each player's .srm out of it (no
   load). */
bool kailleraSyncBlockSram(void);

/* No .srm save either: "Sem M. Card" games, and any playback (replay, Watch
   Live, retry-connect) - those load the viewer's card when the match was
   played with cards, but must never write the match's saves onto it. */
bool kailleraSyncBlockSramSave(void);

/* RETRO_ENVIRONMENT_GET_VARIABLE hook: forced value for `key`, or NULL. */
const char *kailleraSyncForcedCoreOption(const char *key);

/* command_event_init_controllers() hook: device to plug into `port`. */
unsigned kailleraSyncForcedDevice(unsigned port, unsigned device);

/* Kaillera slot (player - 1) whose input core port `port` reads - the same
   number, except with a PSX Multitap (see the definition). */
unsigned kailleraSyncSlotForPort(unsigned port);

/* libretro log callback hook - picks up which BIOS the core loaded. */
void kailleraSyncCoreLog(const char *fmt, va_list vp);

#endif
