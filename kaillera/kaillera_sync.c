 //******************************************************//
 //************ KAILLERA NETPLAY - ANTI-DESYNC **********//
 //******************************************************//
 /* See kaillera_sync.h for what this module does and why. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <boolean.h>
#include <libretro.h>
#include <compat/strl.h>
#include <encodings/crc32.h>
#include <encodings/utf.h>
#include <features/features_cpu.h>
#include <file/file_path.h>
#include <streams/file_stream.h>
#include <string/stdstring.h>
#ifdef HAVE_THREADS
#include <rthreads/rthreads.h>
#endif

#include "kaillera.h"
#include "kaillera_sync.h"
#include "core.h"
#include "runloop.h"
#include "paths.h"
#include "verbosity.h"

#ifdef _WIN32
/* gfx/common/win32_common.h - declared here to keep that header's weight
   out of this file; only needed to tell RetroArch's window apart from the
   Kaillera dialogs, which live in this same process (typing in the chat box
   must not trigger a rollback). */
HWND win32_get_window(void);
#endif

/* Bump when the "[SYNC]" line format or the meaning of a field changes -
   fingerprints from a different protocol version are never compared. */
#define KSYNC_PROTOCOL        "1"
#define KSYNC_PREFIX          "[SYNC] "
#define KSYNC_FIELD_LEN       40
#define KSYNC_MAX_REMOTES     (MAX_INPUTS * 2)
#define KSYNC_MAX_BIOS        4
#define KSYNC_CHUNK           (1024 * 1024)
/* ~10s: re-send once if somebody's fingerprint is still missing (they may
   have missed ours too). ~20s: give up and warn about who never answered. */
#define KSYNC_RESEND_FRAMES   (10 * 60)
#define KSYNC_MISSING_FRAMES  (20 * 60)
/* 4. Desync detector: one digest of the core's system RAM per window of
   KSYNC_DIGEST_FRAMES frames (~5s), built incrementally - 1/300 of the RAM
   (~7KB of the PS1's 2MB) per frame, so there is never a spike. Machines run
   in lockstep, so each hashes the same slice on the same frame and their
   digests only differ once the emulation itself has diverged. */
#define KSYNC_DIGEST_FRAMES   300
#define KSYNC_DIGEST_HISTORY  8     /* windows kept for a lagging peer (~40s) */
#define KSYNC_LOG_NAME        "kaillera_sync.log"
/* 5./6. Restore points: every KSYNC_SNAPSHOT_FRAMES frames (~10s) every
   machine serializes the core at the same frame (~4MB for PCSX, a few ms).
   The ring keeps one more than it offers, so a peer that noticed the desync
   a little later (and took one extra point) still has every point offered. */
#define KSYNC_SNAPSHOT_FRAMES 600
#define KSYNC_SNAPSHOTS       6
#define KSYNC_SNAPSHOT_OFFER  5
/* 6. On a desync the game freezes where it is, counts down KSYNC_COUNTDOWN_SECS
   ("Voltando a partida em N segundos atrás...", "Voltando em 3...") and only then loads the restore
   point - the host starts that by itself, no key, at most KSYNC_AUTO_ROLLBACKS
   times per match; after that it's the BACKSPACE prompt again. */
#define KSYNC_COUNTDOWN_SECS  3
#define KSYNC_COUNTDOWN_USEC  (KSYNC_COUNTDOWN_SECS * 1000000)
#define KSYNC_AUTO_ROLLBACKS  3
#define KSYNC_PROMPT_EVERY    (20 * 60)  /* frames between prompt repeats */
#define KSYNC_PROMPT_REPEATS  3
/* After this long the rollback offer lapses - a key hit by accident minutes
   later must not jump minutes back. */
#define KSYNC_PROMPT_EXPIRE   (60 * 60)
/* A RESTORE/RESUME we sent that never came back through the stream (lost,
   or replaced by another command in the same frame) - try again after this. */
#define KSYNC_COMMAND_RETRY   (3 * 60)
/* Rollback key - rarely a controller binding (ENTER is Start on keyboards). */
#define KSYNC_ROLLBACK_KEY    "BACKSPACE"
#define KSYNC_ROLLBACK_VK     VK_BACK
#define KSYNC_STATE_MISMATCH_LOGS 3      /* detailed log lines per game */

/* 2. Canonical settings. Only emulation-relevant options are listed - purely
   visual/audio ones (resolution, dithering, interpolation, ...) may differ
   freely between players. Values are the package defaults, except for the
   memory cards: "none" in both slots, so nobody's local .srm /
   pcsx-card2.mcd (option files, formations, Master League...) can make one
   machine boot differently from the other. Keys belong to PCSX ReARMed only,
   so other cores are unaffected. */
static const struct
{
   const char *key;
   const char *value;
} ksync_forced_options[] = {
   { "pcsx_rearmed_memcard1",             "none"     },
   { "pcsx_rearmed_memcard2",             "none"     },
   { "pcsx_rearmed_bios",                 "auto"     },
   { "pcsx_rearmed_show_bios_bootlogo",   "disabled" },
   { "pcsx_rearmed_region",               "auto"     },
   { "pcsx_rearmed_drc",                  "enabled"  },
   { "pcsx_rearmed_psxclock",             "57"       },
   { "pcsx_rearmed_nostalls",             "disabled" },
   { "pcsx_rearmed_icache_emulation",     "enabled"  },
   { "pcsx_rearmed_exception_emulation",  "disabled" },
   { "pcsx_rearmed_nosmccheck",           "disabled" },
   { "pcsx_rearmed_gteregsunneeded",      "disabled" },
   { "pcsx_rearmed_nogteflags",           "disabled" },
   { "pcsx_rearmed_gpu_slow_llists",      "auto"     },
   /* Not just a speed setting: threaded and non-threaded GPU emulate
      different timings, so the game runs differently from boot (and a
      spectator's state diverges ~5s after "Ir ao vivo!"). "auto" = the
      package default = threaded on any 2+ core CPU. */
   { "pcsx_rearmed_gpu_thread_rendering", "auto"     },
   { "pcsx_rearmed_cd_turbo",             "disabled" },
   { "pcsx_rearmed_noxadecoding",         "enabled"  },
   { "pcsx_rearmed_nocdaudio",            "enabled"  },
   { "pcsx_rearmed_spu_reverb",           "enabled"  },
   { "pcsx_rearmed_frameskip_type",       "disabled" },
   /* Placeholders - the real value depends on the game's player count and
      the room's "MultiTap" checkbox, see ksync_forced_value(). */
   { "pcsx_rearmed_multitap",             "disabled" },
   { "pcsx_rearmed_multitap1",            "disabled" },
   { "pcsx_rearmed_multitap2",            "disabled" },
   { "pcsx_rearmed_analog_axis_modifier", "square"   },
   { "pcsx_rearmed_input_sensitivity",    "1.00"     },
};

/* Everything else kailleraSyncForcedDevice()/input_driver.c/runloop.c force
   during a Kaillera game - part of the settings hash so a fork build that
   forces something different is reported as a mismatch. */
static const char ksync_forced_extra[] =
      "device=joypad;portmap=identity;sram=off;autostate=off;diskindex=off;";

typedef struct
{
   char nick[32];
   char proto[8];
   char core[KSYNC_FIELD_LEN];
   char content[KSYNC_FIELD_LEN];
   char bios[KSYNC_FIELD_LEN];
   char opts[KSYNC_FIELD_LEN];
   char memcard[KSYNC_FIELD_LEN]; /* "off", or "on:<crc32 of card 1>" */
} ksync_fingerprint_t;

/* A RAM digest (window = digest window) or a restore point's state hash
   (window = restore point id), tagged with the rollback epoch it belongs
   to - both numberings restart after every rollback. */
typedef struct
{
   unsigned window;
   unsigned epoch;
   unsigned peers_matched; /* ours only: peers whose digest matched it */
   char     hash[17];
   bool     valid;
} ksync_digest_t;

/* One restore point - main thread only. */
typedef struct
{
   void    *data;
   size_t   size;
   unsigned id;             /* detector frame / KSYNC_SNAPSHOT_FRAMES */
   unsigned epoch;
   unsigned peers_same;     /* peers whose state hash equals ours */
   unsigned peers_diff;
   char     hash[17];
   bool     valid;
   bool     verified_blob;  /* every peer's copy is byte-identical */
   bool     ram_before;     /* RAM window just before it matched everywhere */
   bool     ram_after;      /* ...and the one starting at it */
} ksync_snapshot_t;

/* Another player in the game, keyed by nick. */
typedef struct
{
   ksync_fingerprint_t fp;
   ksync_digest_t      digests[KSYNC_DIGEST_HISTORY]; /* by window % HISTORY */
   ksync_digest_t      states[KSYNC_SNAPSHOTS];       /* by id % SNAPSHOTS */
   unsigned            digests_matched;
   unsigned            digests_mismatched;
   bool                used;            /* slot taken by this nick */
   bool                has_fp;          /* its fingerprint line arrived */
   bool                compared;        /* ...and was already reported */
   bool                desync_reported;
} ksync_peer_t;

typedef struct
{
   unsigned gen;
   bool pcsx;     /* the core's sidecar-.cue rule applies, see ksync_pcsx_sidecar_cue() */
   char path[PATH_MAX_LENGTH];
} ksync_crc_job_t;

/* Shared with the DLL's chat thread and the CRC thread - KSYNC_LOCK(). */
static ksync_fingerprint_t ksync_local;
static ksync_peer_t        ksync_peers[KSYNC_MAX_REMOTES];
static char                ksync_own_nick[32];
static char                ksync_nonce[8];
static char                ksync_local_msg[192];
static volatile unsigned   ksync_gen;
static int                 ksync_num_players;
static bool                ksync_playback;
static bool                ksync_no_memcard = true; /* room's "Sem M. Card" */
static void ksync_live_reset(void); /* placar ao vivo - section 4 */
static void ksync_rclock_reset(void); /* the Reconectar points' clock - section 4 */
/* PSX Multitap ports for this game: 0 = none, 1 = port 1 (3-4 players),
   2 = ports 1 and 2 (5-8 players) - see kailleraSyncGameBegin(). */
static int                 ksync_multitap_ports;
/* Memory Card online (wg-camp, via the DLL): ksync_memcard_mode is the room's
   choice (KSYNC_MEMCARD_ONLINE = online); ksync_mc_online is set once the
   DLL actually put both cards in ksync_mc_dir - slot 1 = 1P's card, slot 2 =
   2P's, the same files on every machine. The core then runs with both slots
   on "shared" and that folder as its save directory, so the player's own
   cards/saves are never read or written. See kailleraSyncPrepareMemcards().
   ksync_mc_empty_slots: the slots the DLL left without a card (bit 0 = slot
   1, bit 1 = slot 2 - the player of that slot picked "Sem M. Card"), which
   then run on "none": no card inserted, not a blank one. */
static int                 ksync_memcard_mode;
static bool                ksync_mc_online;
static unsigned            ksync_mc_empty_slots;
static char                ksync_mc_dir[PATH_MAX_LENGTH];
static bool                ksync_send_enabled;
static bool                ksync_content_ready;
static bool                ksync_sent;
static bool                ksync_resent;
static bool                ksync_missing_warned;
static unsigned            ksync_frames_since_sent;
static bool                ksync_digest_enabled;

/* Main thread only - the running RAM digest and our finished ones. */
static uint64_t            ksync_ram_acc;
static unsigned            ksync_ram_window;
static unsigned            ksync_frame_base; /* frame 0 of the detector's numbering */
static bool                ksync_renumber_pending; /* restart numbering next frame */
/* Placar ao vivo: a match may be joined with its clock already running only
   right after a retry-connect go-live / rollback resume (the renumbering) -
   never otherwise (the team select screen looks like a running match). */
static bool                ksync_live_joinable;
static unsigned            ksync_last_frame;       /* last frame run, detector numbering */
static ksync_digest_t      ksync_local_digests[KSYNC_DIGEST_HISTORY];

/* Rollback epoch - bumped (identically everywhere) by every resume. Guarded
   by KSYNC_LOCK() like the peers' digests it's compared against. */
static unsigned            ksync_epoch;

/* 5./6. Restore points and rollback - main thread only. */
enum { KSYNC_R_NONE = 0, KSYNC_R_PROMPT, KSYNC_R_FROZEN };
static ksync_snapshot_t    ksync_snapshots[KSYNC_SNAPSHOTS]; /* by id % SNAPSHOTS */
static unsigned            ksync_snapshot_last_id;   /* newest taken this epoch */
static bool                ksync_capture_stopped;    /* desync seen: keep the ring */
static int                 ksync_r_state;
static bool                ksync_r_auto;             /* PROMPT is an automatic rollback: no key */
static unsigned            ksync_r_id;               /* point loaded at the end of the countdown */
static bool                ksync_r_render;           /* show it: run one neutral frame */
static unsigned            ksync_resumes;            /* rollbacks completed this match */
static retro_time_t        ksync_r_deadline;         /* countdown end */
static int                 ksync_r_last_second;
static bool                ksync_r_resume_sent;
static bool                ksync_r_request_pending;  /* our RESTORE is in flight */
static unsigned            ksync_r_command_frames;   /* ...or our RESUME, for this long */
static unsigned            ksync_prompt_frames;
static unsigned            ksync_prompt_total;       /* frames since the prompt started */
static int                 ksync_prompt_shown;
/* Reconectar's saved points: per restore point, the DLL's input count when
   it was serialized and the picture on screen then - see
   ksync_resume_point_save(). Main thread only. */
typedef struct
{
   void    *image;
   size_t   image_size;
   unsigned id;
   unsigned epoch;
   int      mark;
   rc_point_clock_t clock;  /* the match's clock then - ksync_resume_clock() */
   bool     valid;
} ksync_resume_info_t;
static ksync_resume_info_t ksync_resume_info[KSYNC_SNAPSHOTS]; /* by id % SNAPSHOTS */
static bool                ksync_resume_saved_any;
static unsigned            ksync_resume_saved_id, ksync_resume_saved_epoch;
static int                 ksync_resume_saved_marks[3]; /* the DLL wrote these (slot order), 0 = none */
static void                ksync_resume_point_save(void);
/* Older points for the Reconectar's list (Walter, 2026-12-08 - a freeze left
   the only saved point, the newest one confirmed, frozen too). A restore
   point leaving the ring (ksync_take_snapshot()) that every PC confirmed is
   kept when its input count is KSYNC_RESUME_KEEP_GAP past the last one kept
   (~30 s); the game's end saves the newest point and two older ones about
   KSYNC_RESUME_SPACING apart (ksync_resume_point_save()). Its buffers move
   here - no copy. Main thread only. */
#define KSYNC_RESUME_KEEP      4
#define KSYNC_RESUME_KEEP_GAP  (30 * 60) /* the DLL's marks: input frames */
#define KSYNC_RESUME_SPACING   (60 * 60)
typedef struct
{
   void    *data;
   size_t   size;
   void    *image;
   size_t   image_size;
   int      mark;
   rc_point_clock_t clock;
   bool     valid;
} ksync_resume_keep_t;
static ksync_resume_keep_t ksync_resume_keep[KSYNC_RESUME_KEEP];
static void                ksync_resume_clock(rc_point_clock_t *c); /* section 4 */
/* A player left the game (Walter, 2026-12-08): this PC may play on alone, so
   the Reconectar's points are saved right then (kailleraSyncAfterFrame(), the
   next frame) and no new restore point is taken after it. One taken after the
   drop is never confirmed anyway (the player who left sends no more RAM) and
   only pushed the confirmed ones out of the ring - ~1 min alone and the game's
   end saved no point at all (and its input marks wrap after ~10 min). Set on
   the DLL's thread; ksync_player_left_saved is the main thread's. */
static volatile bool       ksync_player_left;
static char                ksync_player_left_nick[32];
static bool                ksync_player_left_saved;
/* Per-game summary (logs\kaillera_sync.log). */
static unsigned            ksync_snaps_taken, ksync_snaps_blob_ok,
                           ksync_snaps_ram_ok, ksync_snaps_diff,
                           ksync_state_mismatch_logs, ksync_rollbacks;
static retro_time_t        ksync_snaps_usec;

/* Main thread only - the core logs these from retro_init()/retro_load_game(). */
static char                ksync_bios_found_name[KSYNC_MAX_BIOS][64];
static uint32_t            ksync_bios_found_crc[KSYNC_MAX_BIOS];
static int                 ksync_bios_found_count;
static char                ksync_bios_loaded_name[64];

#ifdef HAVE_THREADS
static slock_t *ksync_lock;
#define KSYNC_LOCK()   do { if (ksync_lock) slock_lock(ksync_lock);   } while (0)
#define KSYNC_UNLOCK() do { if (ksync_lock) slock_unlock(ksync_lock); } while (0)
#else
#define KSYNC_LOCK()
#define KSYNC_UNLOCK()
#endif

static bool ksync_core_is_pcsx(void)
{
   struct retro_system_info *info = &runloop_state_get_ptr()->system.info;
   return info->library_name && strstr(info->library_name, "PCSX");
}

bool kailleraSyncActive(void)
{
   return kailleraInitialisedInternal != 0;
}

bool kailleraSyncBlockSram(void)
{
   return kailleraSyncActive() && (ksync_no_memcard || ksync_mc_online);
}

bool kailleraSyncBlockSramSave(void)
{
   /* A replay, Watch Live or retry-connect replaying a match with memory
      cards must not write that match's saves over the viewer's own card. */
   return kailleraSyncActive() && (ksync_no_memcard || ksync_mc_online || ksync_playback);
}

const char *kailleraSyncSaveDirectory(void)
{
   return kailleraSyncActive() && ksync_mc_online ? ksync_mc_dir : NULL;
}

/* Appends one timestamped line to logs\kaillera_sync.log next to
   retroarch.exe (handshake results, desyncs, per-game summary) - so a
   player's report can be checked afterwards even with RetroArch's own
   logging off, as it is in the package. Main thread only. */
static void ksync_log(const char *fmt, ...)
{
   static char path[PATH_MAX_LENGTH];
   char line[512];
   char stamp[32];
   time_t now        = time(NULL);
   struct tm *tm_now = localtime(&now);
   va_list vp;
   RFILE *f;
   int n;

   if (!path[0])
   {
      char dir[PATH_MAX_LENGTH];
      char logs[PATH_MAX_LENGTH];
      fill_pathname_application_dir(dir, sizeof(dir));
      fill_pathname_join(logs, dir, "logs", sizeof(logs));
      fill_pathname_join(path, path_is_directory(logs) ? logs : dir,
            KSYNC_LOG_NAME, sizeof(path));
   }

   if (!tm_now || !strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", tm_now))
      strlcpy(stamp, "?", sizeof(stamp));

   n = snprintf(line, sizeof(line), "%s  ", stamp);
   va_start(vp, fmt);
   if (n > 0 && (size_t)n < sizeof(line))
      vsnprintf(line + n, sizeof(line) - n, fmt, vp);
   va_end(vp);
   strlcat(line, "\r\n", sizeof(line));

   /* Append: open the existing file, or create it the first time. */
   if (!(f = filestream_open(path,
               RETRO_VFS_FILE_ACCESS_WRITE | RETRO_VFS_FILE_ACCESS_UPDATE_EXISTING,
               RETRO_VFS_FILE_ACCESS_HINT_NONE)))
      f = filestream_open(path, RETRO_VFS_FILE_ACCESS_WRITE,
            RETRO_VFS_FILE_ACCESS_HINT_NONE);
   if (!f)
      return;
   filestream_seek(f, 0, RETRO_VFS_SEEK_POSITION_END);
   filestream_write(f, line, strlen(line));
   filestream_close(f);
}

/* ------------------------------------------------------------------------ */
/* 2. Canonical settings                                                    */
/* ------------------------------------------------------------------------ */

/* ksync_forced_options[i]'s value for this game. The multitap keys follow
   ksync_multitap_ports: a multitap in port 1 for 3-4 players, one in each
   port for 5-8 (which player gets which pad: kailleraSyncSlotForPort()). The legacy
   multitap1/multitap2 keys ("auto"/"disabled"/"enabled", older cores) are
   kept consistent with the current single key. */
static const char *ksync_forced_value(size_t i)
{
   const char *key = ksync_forced_options[i].key;

   if (string_is_equal(key, "pcsx_rearmed_multitap"))
      return ksync_multitap_ports == 2 ? "ports 1 and 2"
           : ksync_multitap_ports == 1 ? "port 1" : "disabled";
   if (string_is_equal(key, "pcsx_rearmed_multitap1"))
      return ksync_multitap_ports >= 1 ? "enabled" : "disabled";
   if (string_is_equal(key, "pcsx_rearmed_multitap2"))
      return ksync_multitap_ports >= 2 ? "enabled" : "disabled";
   /* Online cards: both slots read/write pcsx-card1.mcd / pcsx-card2.mcd in
      the save directory, which points at the match's own folder - but a slot
      the DLL left empty has no card at all. */
   if (ksync_mc_online && string_is_equal(key, "pcsx_rearmed_memcard1"))
      return (ksync_mc_empty_slots & 1) ? "none" : "shared";
   if (ksync_mc_online && string_is_equal(key, "pcsx_rearmed_memcard2"))
      return (ksync_mc_empty_slots & 2) ? "none" : "shared";

   return ksync_forced_options[i].value;
}

const char *kailleraSyncForcedCoreOption(const char *key)
{
   size_t i;

   if (!key || !kailleraSyncActive())
      return NULL;

   /* The room turned "Sem M. Card" off: everyone keeps their own cards (and
      the fingerprint's m= field checks card 1 matches). */
   if (!ksync_no_memcard && !ksync_mc_online && strncmp(key, "pcsx_rearmed_memcard", 20) == 0)
      return NULL;

   for (i = 0; i < sizeof(ksync_forced_options) / sizeof(ksync_forced_options[0]); i++)
      if (string_is_equal(key, ksync_forced_options[i].key))
         return ksync_forced_value(i);

   return NULL;
}

unsigned kailleraSyncForcedDevice(unsigned port, unsigned device)
{
   (void)port;

   /* Standard pad on every port for everyone: a DualShock (analog) on one
      machine and a digital pad on the other make the game see different
      controllers. The package's analog-to-dpad setting keeps the left stick
      usable on the standard pad. */
   if (kailleraSyncActive() && ksync_core_is_pcsx())
      return RETRO_DEVICE_JOYPAD;

   return device;
}

static uint32_t ksync_options_hash(void)
{
   size_t i;
   uint32_t crc = 0;
   char line[128];

   for (i = 0; i < sizeof(ksync_forced_options) / sizeof(ksync_forced_options[0]); i++)
   {
      int n = snprintf(line, sizeof(line), "%s=%s;",
            ksync_forced_options[i].key, ksync_forced_value(i));
      if (n > 0)
         crc = encoding_crc32(crc, (const uint8_t*)line, (size_t)n);
   }

   crc = encoding_crc32(crc, (const uint8_t*)ksync_forced_extra,
         sizeof(ksync_forced_extra) - 1);
   /* A build that feeds the multitap's pads in another order (before
      kailleraSyncSlotForPort()) gets a mismatch instead of a silent desync. */
   if (ksync_multitap_ports)
   {
      static const char order[] = "multitap_order=1A,2,1B,1C,1D;";
      crc = encoding_crc32(crc, (const uint8_t*)order, sizeof(order) - 1);
   }
   return crc;
}

/* Kaillera slot (player - 1) whose input core port `port` reads. Without a
   multitap it's the same number. With one in port 1, PCSX ReARMed's ports
   0-3 are the pads 1A-1D and port 4 is the pad in port 2 - and Winning Eleven
   numbers its controllers 1A, 2, 1B, 1C, 1D (1P to 5P). So player 2 goes to
   the port-2 pad and players 3-5 to 1B-1D: every Kaillera player is the
   game's player of the same number. Before this, player 4 landed on 1D, the
   game's 5P, while its 2P (the port-2 pad) had nobody (Walter's 4-player
   test, 2026-10-09). With multitaps in both ports, players 6-8 stay on
   2B-2D. */
unsigned kailleraSyncSlotForPort(unsigned port)
{
   static const unsigned slot_of_port[8] = { 0, 2, 3, 4, 1, 5, 6, 7 };

   if (!ksync_multitap_ports || port >= 8)
      return port;
   return slot_of_port[port];
}

/* ------------------------------------------------------------------------ */
/* BIOS actually loaded by the core (PCSX ReARMed log lines)                */
/* ------------------------------------------------------------------------ */

static void ksync_copy_basename(const char *path, size_t len, char *out, size_t out_len)
{
   size_t i, start = 0, n;

   for (i = 0; i < len && path[i]; i++)
      if (path[i] == '/' || path[i] == '\\')
         start = i + 1;

   n = i - start;
   if (n >= out_len)
      n = out_len - 1;
   memcpy(out, path + start, n);
   out[n] = '\0';

   /* Drop the trailing newline/whitespace the core's messages end with. */
   while (n > 0 && isspace((unsigned char)out[n - 1]))
      out[--n] = '\0';
}

void kailleraSyncCoreLog(const char *fmt, va_list vp)
{
   static const char found_tag[]  = "BIOS file, crc32 ";
   static const char loaded_tag[] = "Loaded BIOS \"";
   char msg[512];
   const char *p;

   if (!fmt || !kailleraSyncActive())
      return;

   vsnprintf(msg, sizeof(msg), fmt, vp);

   /* "found <region> BIOS file, crc32 <crc>: <path>" - one per region found. */
   if ((p = strstr(msg, found_tag)))
   {
      unsigned crc   = 0;
      const char *at = strstr(p, ": ");

      if (     at
            && ksync_bios_found_count < KSYNC_MAX_BIOS
            && sscanf(p + sizeof(found_tag) - 1, "%x", &crc) == 1)
      {
         ksync_copy_basename(at + 2, strlen(at + 2),
               ksync_bios_found_name[ksync_bios_found_count],
               sizeof(ksync_bios_found_name[0]));
         ksync_bios_found_crc[ksync_bios_found_count] = crc;
         ksync_bios_found_count++;
      }
   }
   /* 'Loaded BIOS "<dir>/<file>".' - the one the game really boots with. */
   else if ((p = strstr(msg, loaded_tag)))
   {
      const char *start = p + sizeof(loaded_tag) - 1;
      const char *end   = strchr(start, '"');

      if (end)
         ksync_copy_basename(start, (size_t)(end - start),
               ksync_bios_loaded_name, sizeof(ksync_bios_loaded_name));
   }
}

static void ksync_describe_bios(char *out, size_t len)
{
   int i;

   if (!ksync_core_is_pcsx())
   {
      strlcpy(out, "-", len); /* not applicable - never compared */
      return;
   }

   /* No 'Loaded BIOS' line: the core fell back to its HLE BIOS. */
   if (!ksync_bios_loaded_name[0])
   {
      strlcpy(out, "HLE", len);
      return;
   }

   for (i = 0; i < ksync_bios_found_count; i++)
   {
      if (string_is_equal_noncase(ksync_bios_found_name[i], ksync_bios_loaded_name))
      {
         snprintf(out, len, "%08X", (unsigned)ksync_bios_found_crc[i]);
         return;
      }
   }

   strlcpy(out, "?", len);
}

/* ------------------------------------------------------------------------ */
/* Content CRC32 (background thread - a 700MB image takes a few seconds)    */
/* ------------------------------------------------------------------------ */

static bool ksync_hash_file(const char *path, unsigned gen,
      uint32_t *crc, uint64_t *size)
{
   int64_t n;
   uint8_t *buf;
   RFILE *f = filestream_open(path, RETRO_VFS_FILE_ACCESS_READ,
         RETRO_VFS_FILE_ACCESS_HINT_NONE);

   if (!f)
      return false;

   if (!(buf = (uint8_t*)malloc(KSYNC_CHUNK)))
   {
      filestream_close(f);
      return false;
   }

   while ((n = filestream_read(f, buf, KSYNC_CHUNK)) > 0)
   {
      *crc   = encoding_crc32(*crc, buf, (size_t)n);
      *size += (uint64_t)n;
      if (gen != ksync_gen) /* a newer game started - this result is moot */
         break;
   }

   free(buf);
   filestream_close(f);
   return gen == ksync_gen;
}

static bool ksync_line_starts_with_file(const char *s)
{
   return toupper((unsigned char)s[0]) == 'F'
       && toupper((unsigned char)s[1]) == 'I'
       && toupper((unsigned char)s[2]) == 'L'
       && toupper((unsigned char)s[3]) == 'E'
       && (s[4] == ' ' || s[4] == '\t');
}

/* PCSX ReARMed opens a disc image through cdriso.c's ISOopen(), which first
   tries the image's name with its last 4 characters swapped for .toc, .ccd,
   .mds and .cue. A .cue found that way takes over: parsecue() swaps the open
   file for the .bin the .cue names, and the image itself is never read - a
   .cue/.bin pair left next to the .chd of the same game, say. Two players
   "with the same .chd" then emulate different discs (the core reads a .chd's
   audio tracks a few sectors off), and the game drifts apart: the WE PW26
   desync of 2026-10-14. True, with that .cue in `cue`, when it takes over;
   a .toc/.ccd/.mds comes first and keeps the image. */
static bool ksync_pcsx_sidecar_cue(const char *image, char *cue, size_t len)
{
   static const char *const before[] = { ".toc", ".ccd", ".mds" };
   size_t n = strlen(image);
   const char *tail;
   size_t i;

   if (n < 4 || n >= len)
      return false;
   tail = image + n - 4;
   /* A .cue is read as itself, and so is a ".cd<X>" file. */
   if (     string_is_equal_noncase(tail, ".cue")
         || string_is_equal_noncase(tail, ".m3u")
         || (tail[0] == '.' && tolower((unsigned char)tail[1]) == 'c'
            && tolower((unsigned char)tail[2]) == 'd'))
      return false;

   strlcpy(cue, image, len);
   for (i = 0; i < sizeof(before) / sizeof(before[0]); i++)
   {
      strlcpy(cue + n - 4, before[i], len - (n - 4));
      if (path_is_valid(cue))
         return false;
   }
   strlcpy(cue + n - 4, ".cue", len - (n - 4));
   return path_is_valid(cue);
}

/* .cue/.m3u only describe the real data - hash the files they point at (in
   order), so two different .bin behind identically named .cue still differ.
   pcsx: `path` is an image PCSX ReARMed opens itself (the content, or an
   .m3u entry), so its sidecar .cue counts instead - see above. The first
   such .cue goes to `sidecar` (PATH_MAX_LENGTH chars, may be NULL). */
static bool ksync_hash_content(const char *path, unsigned gen,
      uint32_t *crc, uint64_t *size, int depth, bool pcsx, char *sidecar)
{
   const char *ext = path_get_extension(path);
   bool is_cue     = string_is_equal_noncase(ext, "cue");
   bool is_m3u     = string_is_equal_noncase(ext, "m3u");
   void *raw       = NULL;
   int64_t raw_len = 0;
   char *line, *next;
   bool any        = false;
   bool ok         = true;

   if (pcsx && !is_cue && !is_m3u)
   {
      char cue[PATH_MAX_LENGTH];
      uint32_t cue_crc  = *crc;
      uint64_t cue_size = *size;

      if (     ksync_pcsx_sidecar_cue(path, cue, sizeof(cue))
            && ksync_hash_content(cue, gen, &cue_crc, &cue_size, depth, false, NULL))
      {
         *crc  = cue_crc;
         *size = cue_size;
         if (sidecar && !sidecar[0])
            strlcpy(sidecar, cue, PATH_MAX_LENGTH);
         return true;
      }
      /* A .cue naming files that aren't there doesn't take over. */
   }

   if ((!is_cue && !is_m3u) || depth >= 2)
      return ksync_hash_file(path, gen, crc, size);

   if (!filestream_read_file(path, &raw, &raw_len) || !raw)
      return false;

   for (line = (char*)raw; line && *line && ok; line = next)
   {
      char name[PATH_MAX_LENGTH];
      char full[PATH_MAX_LENGTH];
      char *end;

      if ((next = strchr(line, '\n')))
         *next++ = '\0';
      if ((end = strchr(line, '\r')))
         *end = '\0';
      while (*line == ' ' || *line == '\t')
         line++;

      name[0] = '\0';

      if (is_cue)
      {
         if (!ksync_line_starts_with_file(line))
            continue;
         line += 4;
         while (*line == ' ' || *line == '\t')
            line++;
         if (*line == '"')
         {
            char *q = strchr(++line, '"');
            if (!q)
               continue;
            *q = '\0';
         }
         else if ((end = strpbrk(line, " \t")))
            *end = '\0';
         strlcpy(name, line, sizeof(name));
      }
      else if (*line && *line != '#')
         strlcpy(name, line, sizeof(name));

      if (!name[0])
         continue;

      fill_pathname_resolve_relative(full, path, name, sizeof(full));
      /* .m3u entries are images the core opens; a .cue's FILEs aren't. */
      ok  = ksync_hash_content(full, gen, crc, size, depth + 1,
            pcsx && is_m3u, sidecar);
      any = true;
   }

   free(raw);

   if (!any) /* malformed playlist - fall back to the file itself */
      return ksync_hash_file(path, gen, crc, size);

   return ok;
}

/* The player is about to play something other than the file they picked - a
   different "arquivo do jogo (ISO)" in the fingerprint is the likely result. */
static void ksync_report_sidecar(const char *content, const char *cue)
{
   char msg[256];

   ksync_log("Atencao: %s esta na pasta do jogo - o PCSX ReARMed joga o que esse "
         ".cue indica, e nao o %s. A verificacao de sincronia usa o que ele joga.",
         path_basename(cue), path_basename(content));
   snprintf(msg, sizeof(msg), "Atencao: o RetroArch vai jogar o %s (esta na "
         "mesma pasta), e nao o %s.", path_basename(cue), path_basename(content));
   runloop_msg_queue_push(msg, 1, 600, false, NULL,
         MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_WARNING);
}

static void ksync_crc_thread(void *userdata)
{
   ksync_crc_job_t *job = (ksync_crc_job_t*)userdata;
   uint32_t crc         = 0;
   uint64_t size        = 0;
   char sidecar[PATH_MAX_LENGTH];
   bool ok;

#ifdef _WIN32
   /* Don't compete with the emulator for CPU during the first seconds. */
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif

   sidecar[0] = '\0';
   ok = ksync_hash_content(job->path, job->gen, &crc, &size, 0, job->pcsx, sidecar);
   if (ok && sidecar[0] && job->gen == ksync_gen)
      ksync_report_sidecar(job->path, sidecar);

   KSYNC_LOCK();
   if (job->gen == ksync_gen)
   {
      if (ok)
         snprintf(ksync_local.content, sizeof(ksync_local.content),
               "%08X:%X", (unsigned)crc, (unsigned)size);
      else
         strlcpy(ksync_local.content, "?", sizeof(ksync_local.content));
      ksync_content_ready = true;
   }
   KSYNC_UNLOCK();

   free(job);
}

/* "CRC32:SIZE" of this game's content, when kailleraSyncPrepareMemcards()
   already hashed it - kailleraSyncContentLoaded() reuses it instead of
   hashing the whole ISO a second time. Empty otherwise. */
static char ksync_content_precomputed[KSYNC_FIELD_LEN];

static bool ksync_core_path_is_pcsx(const char *core_path)
{
   char name[PATH_MAX_LENGTH];
   char *c;
   if (string_is_empty(core_path))
      return false;
   strlcpy(name, path_basename(core_path), sizeof(name));
   for (c = name; *c; c++)
      *c = (char)tolower((unsigned char)*c);
   return strstr(name, "pcsx") != NULL;
}

/* ------------------------------------------------------------------------ */
/* Content id for the Kaillera room's ISO check (before Start)              */
/* ------------------------------------------------------------------------ */

/* The last few games asked about, by file. Entering another room of the same
   game doesn't read the whole ISO again while the file stays the same (same
   size and last write - one downloaded again is hashed anew). A .cue/.m3u, or
   an image a sidecar .cue takes over, is hashed on every request: the files
   it points at can change on their own. */
#define KSYNC_ID_SLOTS 4

typedef struct
{
   char path[PATH_MAX_LENGTH];
   bool pcsx;
   int state;          /* 0 free, 1 hashing, 2 done, -1 unreadable */
   unsigned token;     /* which request the running thread answers */
   bool stamped;       /* size/mtime below count (a single image) */
   uint64_t size;
   uint64_t mtime;
   char id[KSYNC_FIELD_LEN];
} ksync_id_slot_t;

typedef struct
{
   char path[PATH_MAX_LENGTH];
   bool pcsx;
   int slot;
   unsigned token;
   unsigned gen;
} ksync_id_job_t;

static ksync_id_slot_t ksync_ids[KSYNC_ID_SLOTS];
static unsigned ksync_ids_next;
static unsigned ksync_ids_token;

static bool ksync_file_stamp(const char *path, uint64_t *size, uint64_t *mtime)
{
#ifdef _WIN32
   WIN32_FILE_ATTRIBUTE_DATA fa;
   wchar_t *wpath = utf8_to_utf16_string_alloc(path);
   bool ok        = wpath && GetFileAttributesExW(wpath, GetFileExInfoStandard, &fa);
   free(wpath);
   if (!ok)
      return false;
   *size  = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
   *mtime = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32)
          | fa.ftLastWriteTime.dwLowDateTime;
   return true;
#else
   return false;
#endif
}

static void ksync_id_thread(void *userdata)
{
   ksync_id_job_t *job = (ksync_id_job_t*)userdata;
   char sidecar[PATH_MAX_LENGTH];
   uint32_t crc   = 0;
   uint64_t size  = 0;
   uint64_t fsize = 0;
   uint64_t mtime = 0;
   const char *ext;
   bool stamped;
   bool ok;

#ifdef _WIN32
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif

   /* Taken before reading: a file that changes meanwhile has another stamp
      at the next request, and is hashed again then. */
   ext     = path_get_extension(job->path);
   stamped = !string_is_equal_noncase(ext, "cue")
          && !string_is_equal_noncase(ext, "m3u")
          && ksync_file_stamp(job->path, &fsize, &mtime);

   sidecar[0] = '\0';
   ok = ksync_hash_content(job->path, job->gen, &crc, &size, 0, job->pcsx, sidecar);

   KSYNC_LOCK();
   {
      ksync_id_slot_t *s = &ksync_ids[job->slot];
      if (s->state == 1 && s->token == job->token)
      {
         if (job->gen != ksync_gen)
            s->state = 0;  /* a game started meanwhile - the check is moot */
         else if (ok)
         {
            snprintf(s->id, sizeof(s->id), "%08X:%X", (unsigned)crc, (unsigned)size);
            s->state   = 2;
            s->stamped = stamped && !sidecar[0];
            s->size    = fsize;
            s->mtime   = mtime;
         }
         else
         {
            s->state   = -1;
            s->stamped = false;
         }
      }
   }
   KSYNC_UNLOCK();

   free(job);
}

int kailleraSyncContentId(const char *content_path, const char *core_path,
      bool start, char *out, size_t len)
{
   ksync_id_slot_t *s = NULL;
   ksync_id_job_t *job;
   bool pcsx = ksync_core_path_is_pcsx(core_path);
   int i, result;

   if (out && len)
      out[0] = '\0';
   if (string_is_empty(content_path) || !path_is_valid(content_path))
      return -1;

   KSYNC_LOCK();
   for (i = 0; i < KSYNC_ID_SLOTS; i++)
      if (     ksync_ids[i].state != 0 && ksync_ids[i].pcsx == pcsx
            && string_is_equal(ksync_ids[i].path, content_path))
         s = &ksync_ids[i];

   if (s && s->state == 1)
   {
      KSYNC_UNLOCK();
      return 0;
   }

   if (s && start)
   {
      /* Asked again (another room): only a result of this very file counts -
         an unreadable one, or a .cue's, is tried again. */
      uint64_t fsize = 0, mtime = 0;
      if (!(     s->state == 2 && s->stamped
               && ksync_file_stamp(content_path, &fsize, &mtime)
               && fsize == s->size && mtime == s->mtime))
      {
         s->state = 0;
         s        = NULL;
      }
   }

   if (s)
   {
      result = s->state == 2 ? 1 : -1;
      if (result == 1 && out && len)
         strlcpy(out, s->id, len);
      KSYNC_UNLOCK();
      return result;
   }

   if (!start || !(job = (ksync_id_job_t*)calloc(1, sizeof(*job))))
   {
      KSYNC_UNLOCK();
      return -1;
   }

   /* A free slot, else the oldest one that isn't hashing. */
   for (i = 0; i < KSYNC_ID_SLOTS && !s; i++)
      if (ksync_ids[i].state == 0)
         s = &ksync_ids[i];
   for (i = 0; i < KSYNC_ID_SLOTS && !s; i++)
   {
      ksync_id_slot_t *c = &ksync_ids[(ksync_ids_next + i) % KSYNC_ID_SLOTS];
      if (c->state != 1)
         s = c;
   }
   if (!s)
   {
      KSYNC_UNLOCK();
      free(job);
      return 0; /* all of them busy - asked again in a second */
   }
   ksync_ids_next = (unsigned)(s - ksync_ids + 1) % KSYNC_ID_SLOTS;

   memset(s, 0, sizeof(*s));
   strlcpy(s->path, content_path, sizeof(s->path));
   s->pcsx  = pcsx;
   s->state = 1;
   s->token = ++ksync_ids_token;

   strlcpy(job->path, content_path, sizeof(job->path));
   job->pcsx  = pcsx;
   job->slot  = (int)(s - ksync_ids);
   job->token = s->token;
   job->gen   = ksync_gen;
   KSYNC_UNLOCK();

#ifdef HAVE_THREADS
   {
      sthread_t *thread = sthread_create(ksync_id_thread, job);
      if (thread)
      {
         sthread_detach(thread);
         return 0;
      }
   }
#endif
   ksync_id_thread(job);
   return kailleraSyncContentId(content_path, core_path, false, out, len);
}

void (*kailleraSyncMemcardsReadyHook)(const char *dir, unsigned empty_slots);

void kailleraSyncPrepareMemcards(const char *content_path, const char *core_path)
{
   char content_id[KSYNC_FIELD_LEN];
   char path[PATH_MAX_LENGTH];
   char dir[PATH_MAX_LENGTH];
   char sidecar[PATH_MAX_LENGTH];
   uint32_t crc  = 0;
   uint64_t size = 0;
   bool ok;
   int result;

   ksync_mc_online              = false;
   ksync_mc_empty_slots         = 0;
   ksync_mc_dir[0]              = '\0';
   ksync_content_precomputed[0] = '\0';
   sidecar[0]                   = '\0';

   /* PS1 cards only - another core in an "online" room just plays without. */
   if (ksync_memcard_mode != KSYNC_MEMCARD_ONLINE || !ksync_core_path_is_pcsx(core_path))
      return;

   /* What the core will play - the fingerprint's content field. */
   ok = ksync_hash_content(content_path, ksync_gen, &crc, &size, 0, true, sidecar);
   if (ok)
      snprintf(ksync_content_precomputed, sizeof(ksync_content_precomputed),
            "%08X:%X", (unsigned)crc, (unsigned)size);
   /* The cards stay those of the file the player picked, sidecar .cue or not. */
   if (ok && sidecar[0])
   {
      ksync_report_sidecar(content_path, sidecar);
      crc  = 0;
      size = 0;
      ok   = ksync_hash_content(content_path, ksync_gen, &crc, &size, 0, false, NULL);
   }

   if (!ok)
   {
      if (!path_is_valid(content_path))
      {
         /* The ISO itself is missing: the match can't even load (the game
            callback already said which file) - not a memory card problem. */
         ksync_log("ISO nao encontrada (%s): a partida nao abre.", content_path);
         ksync_no_memcard = true;
         return;
      }
      ksync_log("Memory Card online: nao consegui ler o jogo (%s).", content_path);
      result = -1;
   }
   else
   {
      snprintf(content_id, sizeof(content_id), "%08X:%X", (unsigned)crc, (unsigned)size);

      /* One folder, emptied first - a stale card from an earlier match must
         never be what the core opens if the DLL fails to write a new one. */
      fill_pathname_application_dir(dir, sizeof(dir));
      fill_pathname_join(ksync_mc_dir, dir, "kaillera-memcards", sizeof(ksync_mc_dir));
      path_mkdir(ksync_mc_dir);
      fill_pathname_join(path, ksync_mc_dir, "pcsx-card1.mcd", sizeof(path));
      filestream_delete(path);
      fill_pathname_join(path, ksync_mc_dir, "pcsx-card2.mcd", sizeof(path));
      filestream_delete(path);

      result = kailleraMemcardPrepareExternal(content_id,
            path_basename(content_path), ksync_mc_dir);
   }

   if (result == 1)
   {
      ksync_mc_online      = true;
      ksync_mc_empty_slots = (unsigned)kailleraMemcardEmptySlotsExternal() & 3;
      ksync_log("Memory Card online: cartoes do jogo %s prontos em %s (slot 1: %s, slot 2: %s).",
            content_id, ksync_mc_dir,
            (ksync_mc_empty_slots & 1) ? "vazio" : "cartao",
            (ksync_mc_empty_slots & 2) ? "vazio" : "cartao");
      if (ksync_playback && kailleraSyncMemcardsReadyHook)
         kailleraSyncMemcardsReadyHook(ksync_mc_dir, ksync_mc_empty_slots);
      return;
   }

   /* Couldn't get the cards: play this match with no memory card at all (the
      safe setup). Should the others have gotten theirs, the fingerprint
      check reports the memory card difference to everyone. */
   ksync_mc_dir[0]  = '\0';
   ksync_no_memcard = true;
   ksync_log("Memory Card online indisponivel (codigo %d) - partida sem memory card.", result);
   runloop_msg_queue_push("Memory Card online indisponivel - esta partida vai sem memory card.",
         2, 600, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_WARNING);
}

/* ------------------------------------------------------------------------ */
/* 3. Fingerprint handshake                                                 */
/* ------------------------------------------------------------------------ */

void kailleraSyncInit(void)
{
#ifdef HAVE_THREADS
   if (!ksync_lock)
      ksync_lock = slock_new();
#endif
}

/* Drops every restore point and any rollback in progress. Main thread. */
static void ksync_rollback_reset(void)
{
   int i;

   for (i = 0; i < KSYNC_SNAPSHOTS; i++)
   {
      free(ksync_snapshots[i].data);
      free(ksync_resume_info[i].image);
   }
   for (i = 0; i < KSYNC_RESUME_KEEP; i++)
   {
      free(ksync_resume_keep[i].data);
      free(ksync_resume_keep[i].image);
   }
   memset(ksync_snapshots, 0, sizeof(ksync_snapshots));
   memset(ksync_resume_info, 0, sizeof(ksync_resume_info));
   memset(ksync_resume_keep, 0, sizeof(ksync_resume_keep));
   ksync_resume_saved_any    = false;
   ksync_resume_saved_id     = 0;
   ksync_resume_saved_epoch  = 0;
   memset(ksync_resume_saved_marks, 0, sizeof(ksync_resume_saved_marks));
   ksync_snapshot_last_id    = 0;
   ksync_capture_stopped     = false;
   ksync_player_left_saved   = false;
   ksync_r_state             = KSYNC_R_NONE;
   ksync_r_auto              = false;
   ksync_resumes             = 0;
   ksync_r_render            = false;
   ksync_r_request_pending   = false;
   ksync_r_resume_sent       = false;
   ksync_prompt_shown        = 0;
   ksync_snaps_taken         = 0;
   ksync_snaps_blob_ok       = 0;
   ksync_snaps_ram_ok        = 0;
   ksync_snaps_diff          = 0;
   ksync_state_mismatch_logs = 0;
   ksync_rollbacks           = 0;
   ksync_snaps_usec          = 0;
}

void kailleraSyncGameBegin(int num_players, bool playback, bool no_memcard,
      bool multitap, int memcard_mode)
{
   unsigned seed;

   KSYNC_LOCK();
   ksync_gen++;
   memset(&ksync_local, 0, sizeof(ksync_local));
   memset(ksync_peers,  0, sizeof(ksync_peers));
   memset(ksync_local_digests, 0, sizeof(ksync_local_digests));
   ksync_own_nick[0]       = '\0';
   ksync_local_msg[0]      = '\0';
   ksync_player_left       = false;
   ksync_player_left_nick[0] = '\0';
   ksync_num_players       = num_players;
   ksync_playback          = playback;
   ksync_no_memcard        = no_memcard;
   ksync_memcard_mode      = memcard_mode;
   ksync_mc_online         = false;
   ksync_mc_empty_slots    = 0;
   ksync_mc_dir[0]         = '\0';
   ksync_content_precomputed[0] = '\0';
   /* Every player derives this from the same inputs (the server's player
      count, the host's announced checkbox), and it is part of the settings
      hash - a player whose build decides differently gets a mismatch. */
   ksync_multitap_ports    = !multitap || num_players <= 2 ? 0
                           : num_players <= 4             ? 1 : 2;
   ksync_send_enabled      = false;
   ksync_digest_enabled    = false;
   ksync_content_ready     = false;
   ksync_sent              = false;
   ksync_resent            = false;
   ksync_missing_warned    = false;
   ksync_frames_since_sent = 0;
   ksync_live_reset();
   ksync_rclock_reset();
   ksync_ram_window        = (unsigned)-1;
   ksync_frame_base        = 0;
   ksync_renumber_pending  = false;
   ksync_live_joinable     = false;
   ksync_last_frame        = 0;
   ksync_epoch             = 0;

   /* Tells our own "[SYNC]" line apart when the server echoes it back.
      Per-machine entropy only - an unseeded rand() would give every player
      the same nonce and each would discard the others' lines as "ours". */
   seed = (unsigned)cpu_features_get_time_usec() ^ (ksync_gen << 20);
#ifdef _WIN32
   seed ^= (unsigned)GetCurrentProcessId() << 8;
#endif
   snprintf(ksync_nonce, sizeof(ksync_nonce), "%06x", seed & 0xFFFFFF);

   ksync_bios_found_count    = 0;
   ksync_bios_loaded_name[0] = '\0';
   KSYNC_UNLOCK();
   /* Restore points are main-thread only (this runs on the DLL's thread) -
      kailleraSyncContentLoaded() resets them. */
}

void kailleraSyncGameEnd(void)
{
   char summary[KSYNC_MAX_REMOTES + 2][200];
   int  summary_count = 0;
   int  i;

   /* Reconectar's saved point - before the points are dropped below. */
   ksync_resume_point_save();

   /* A Reconectar that ended before going live: its held messages (a Drop,
      say) go on screen now. */
   kailleraOsdReleaseAll();

   KSYNC_LOCK();
   if (ksync_digest_enabled && ksync_snaps_taken)
      snprintf(summary[summary_count++], sizeof(summary[0]),
            "Pontos de volta: %u tirados (media %.1f ms), %u identicos em todos "
            "os PCs, %u so confirmados pela RAM, %u diferentes; %u volta(s) "
            "feita(s).", ksync_snaps_taken,
            (double)ksync_snaps_usec / 1000.0 / ksync_snaps_taken,
            ksync_snaps_blob_ok, ksync_snaps_ram_ok, ksync_snaps_diff,
            ksync_rollbacks);
   if (ksync_resume_saved_marks[0] > 0)
   {
      char more[64] = "";
      for (i = 1; i < 3; i++)
         if (ksync_resume_saved_marks[i] > 0)
            snprintf(more + strlen(more), sizeof(more) - strlen(more), ", %d:%02d",
                  ksync_resume_saved_marks[i] / 3600, ksync_resume_saved_marks[i] / 60 % 60);
      snprintf(summary[summary_count++], sizeof(summary[0]),
            "Pontos salvos para o Reconectar: %d:%02d%s do replay (records\\reconectar).",
            ksync_resume_saved_marks[0] / 3600, ksync_resume_saved_marks[0] / 60 % 60, more);
   }
   if (ksync_digest_enabled)
   {
      for (i = 0; i < KSYNC_MAX_REMOTES; i++)
      {
         const ksync_peer_t *peer = &ksync_peers[i];
         if (!peer->used)
            continue;
         snprintf(summary[summary_count++], sizeof(summary[0]),
               "Fim da partida - %s: %u verificacoes de RAM iguais, "
               "%u diferentes%s.", peer->fp.nick,
               peer->digests_matched, peer->digests_mismatched,
               peer->desync_reported ? " (DESYNC)" : "");
      }
   }
   ksync_gen++; /* orphans a CRC job that may still be running */
   ksync_send_enabled   = false;
   ksync_digest_enabled = false;
   ksync_content_ready  = false;
   memset(ksync_peers, 0, sizeof(ksync_peers));
   KSYNC_UNLOCK();

   ksync_rollback_reset();

   for (i = 0; i < summary_count; i++)
      ksync_log("%s", summary[i]);
}

void kailleraSyncContentLoaded(void)
{
   struct retro_system_info *info = &runloop_state_get_ptr()->system.info;
   const char *content            = path_get(RARCH_PATH_CONTENT);
   ksync_crc_job_t *job           = NULL;
   char core[KSYNC_FIELD_LEN];
   char memcard[KSYNC_FIELD_LEN];
   char *c;

   ksync_rollback_reset();

   /* Memory card setup for the fingerprint - taken now, right after the
      player's .srm was loaded and before a single frame could write to it. */
   if (ksync_mc_online)
   {
      /* Both online cards, as the core is about to use them. */
      char path[PATH_MAX_LENGTH];
      uint32_t crc[2] = { 0, 0 };
      int slot;
      for (slot = 0; slot < 2; slot++)
      {
         void *data  = NULL;
         int64_t len = 0;
         fill_pathname_join(path, ksync_mc_dir,
               slot ? "pcsx-card2.mcd" : "pcsx-card1.mcd", sizeof(path));
         if (filestream_read_file(path, &data, &len) && data)
            crc[slot] = encoding_crc32(0, (const uint8_t*)data, (size_t)len);
         free(data);
      }
      snprintf(memcard, sizeof(memcard), "mc:%08X:%08X",
            (unsigned)crc[0], (unsigned)crc[1]);
   }
   else if (ksync_no_memcard)
      strlcpy(memcard, "off", sizeof(memcard));
   else
   {
      struct retro_core_t *rc = &runloop_state_get_ptr()->current_core;
      const void *sram = rc->retro_get_memory_data
         ? rc->retro_get_memory_data(RETRO_MEMORY_SAVE_RAM) : NULL;
      size_t sram_len  = rc->retro_get_memory_size
         ? rc->retro_get_memory_size(RETRO_MEMORY_SAVE_RAM) : 0;
      if (sram && sram_len)
         snprintf(memcard, sizeof(memcard), "on:%08X",
               (unsigned)encoding_crc32(0, (const uint8_t*)sram, sram_len));
      else
         strlcpy(memcard, "on:?", sizeof(memcard));
   }

   snprintf(core, sizeof(core), "%s %s",
         info->library_name    ? info->library_name    : "?",
         info->library_version ? info->library_version : "?");
   for (c = core; *c; c++)
      if (*c == ' ' || *c == '=')
         *c = '_';

   KSYNC_LOCK();
   strlcpy(ksync_local.proto, KSYNC_PROTOCOL, sizeof(ksync_local.proto));
   strlcpy(ksync_local.core,  core,           sizeof(ksync_local.core));
   snprintf(ksync_local.opts, sizeof(ksync_local.opts), "%08X",
         (unsigned)ksync_options_hash());
   strlcpy(ksync_local.memcard, memcard, sizeof(ksync_local.memcard));

   /* Nothing to compare in a solo game or in plain playback/Watch Live
      (recorded input, no live peer) - retry-connect is a live room though. */
   ksync_send_enabled = ksync_num_players > 1
      && (!ksync_playback || kailleraRetryConnectActive());

   /* RAM digests need every machine to number frames identically from the
      game's start. Retry-connect (and playback) jump in mid-match with a
      loaded state and per-machine frame counters, so they sit this out -
      retry-connect joins in at go-live (kailleraSyncRetryConnectGoLive()). */
   ksync_digest_enabled = ksync_send_enabled && !ksync_playback;

   if (ksync_send_enabled)
   {
      if (string_is_empty(content))
      {
         strlcpy(ksync_local.content, "?", sizeof(ksync_local.content));
         ksync_content_ready = true;
      }
      else if (ksync_content_precomputed[0])
      {
         /* Same "CRC32:SIZE" ksync_crc_thread() would compute. */
         strlcpy(ksync_local.content, ksync_content_precomputed, sizeof(ksync_local.content));
         ksync_content_ready = true;
      }
      else if ((job = (ksync_crc_job_t*)malloc(sizeof(*job))))
      {
         job->gen = ksync_gen;
         job->pcsx = ksync_core_is_pcsx();
         strlcpy(job->path, content, sizeof(job->path));
      }
   }
   KSYNC_UNLOCK();

   if (ksync_send_enabled)
      ksync_log("=== Partida: %s | %s | %d jogadores | %s | multitap: %s%s",
            string_is_empty(content) ? "?" : path_basename(content), core,
            ksync_num_players,
            ksync_mc_online ? "memory card online"
            : ksync_no_memcard ? "sem memory card" : "com memory card",
            ksync_multitap_ports == 2 ? "portas 1 e 2"
            : ksync_multitap_ports == 1 ? "porta 1" : "nao",
            ksync_digest_enabled ? ""
            : " (retry-connect: detector de RAM liga no go-live)");

   if (ksync_multitap_ports && ksync_core_is_pcsx())
      runloop_msg_queue_push(ksync_multitap_ports == 2
            ? "MultiTap ativado: jogador 1 = controle 1-A, 2 = controle 2-A, 3 a 5 = 1-B a 1-D, 6 a 8 = 2-B a 2-D."
            : "MultiTap ativado: jogador 1 = controle 1-A, 2 = controle 2, 3 a 5 = 1-B a 1-D.",
            1, 300, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT,
            MESSAGE_QUEUE_CATEGORY_INFO);

   if (!job)
      return;

#ifdef HAVE_THREADS
   {
      sthread_t *thread = sthread_create(ksync_crc_thread, job);
      if (thread)
         sthread_detach(thread);
      else
         ksync_crc_thread(job);
   }
#else
   ksync_crc_thread(job);
#endif
}

static bool ksync_same_fingerprint(const ksync_fingerprint_t *a,
      const ksync_fingerprint_t *b)
{
   return string_is_equal(a->proto,   b->proto)
       && string_is_equal(a->core,    b->core)
       && string_is_equal(a->content, b->content)
       && string_is_equal(a->bios,    b->bios)
       && string_is_equal(a->opts,    b->opts)
       && string_is_equal(a->memcard, b->memcard);
}

/* Slot for `nick`, allocating one on first sight. Caller holds the lock. */
static ksync_peer_t *ksync_peer_for(const char *nick)
{
   int i, free_slot = -1;

   for (i = 0; i < KSYNC_MAX_REMOTES; i++)
   {
      if (ksync_peers[i].used && string_is_equal(ksync_peers[i].fp.nick, nick))
         return &ksync_peers[i];
      if (!ksync_peers[i].used && free_slot < 0)
         free_slot = i;
   }

   if (free_slot < 0)
      return NULL;

   memset(&ksync_peers[free_slot], 0, sizeof(ksync_peers[free_slot]));
   ksync_peers[free_slot].used = true;
   strlcpy(ksync_peers[free_slot].fp.nick, nick, sizeof(ksync_peers[free_slot].fp.nick));
   return &ksync_peers[free_slot];
}

/* "<window or restore point id>:<16 hex>" - a peer's RAM digest ("d=") or
   restore point state hash ("s="), into its slot of `ring`. Caller holds
   the lock. */
static void ksync_store_hash(ksync_digest_t *ring, unsigned ring_len,
      const char *value, unsigned epoch)
{
   char *end;
   unsigned long window = strtoul(value, &end, 10);
   ksync_digest_t *d;

   if (end == value || *end != ':' || strlen(end + 1) != 16)
      return;

   d         = &ring[window % ring_len];
   d->window = (unsigned)window;
   d->epoch  = epoch;
   d->valid  = true;
   strlcpy(d->hash, end + 1, sizeof(d->hash));
}

bool kailleraSyncHandleChat(const char *nick, const char *text)
{
   ksync_fingerprint_t fp;
   ksync_peer_t *peer;
   char buf[256];
   char nonce[8]   = "";
   char digest[40] = "";
   char state[40]  = "";
   unsigned epoch  = 0; /* lines from before rollbacks existed carry no e= */
   char *tok, *next;

   if (!text || strncmp(text, KSYNC_PREFIX, sizeof(KSYNC_PREFIX) - 1) != 0)
      return false;

   memset(&fp, 0, sizeof(fp));
   strlcpy(fp.nick, nick ? nick : "?", sizeof(fp.nick));
   strlcpy(buf, text + sizeof(KSYNC_PREFIX) - 1, sizeof(buf));

   for (tok = buf; tok && *tok; tok = next)
   {
      if ((next = strchr(tok, ' ')))
         *next++ = '\0';
      if (tok[0] == '\0' || tok[1] != '=')
         continue;

      switch (tok[0])
      {
         case 'v': strlcpy(fp.proto,   tok + 2, sizeof(fp.proto));   break;
         case 'n': strlcpy(nonce,      tok + 2, sizeof(nonce));      break;
         case 'c': strlcpy(fp.core,    tok + 2, sizeof(fp.core));    break;
         case 'i': strlcpy(fp.content, tok + 2, sizeof(fp.content)); break;
         case 'b': strlcpy(fp.bios,    tok + 2, sizeof(fp.bios));    break;
         case 'o': strlcpy(fp.opts,    tok + 2, sizeof(fp.opts));    break;
         case 'm': strlcpy(fp.memcard, tok + 2, sizeof(fp.memcard)); break;
         case 'd': strlcpy(digest,     tok + 2, sizeof(digest));     break;
         case 's': strlcpy(state,      tok + 2, sizeof(state));      break;
         case 'e': epoch = (unsigned)strtoul(tok + 2, NULL, 10);     break;
         default:  break;
      }
   }

   KSYNC_LOCK();
   if (string_is_equal(nonce, ksync_nonce))
      /* Our own line echoed back by the server - just learn our nick. */
      strlcpy(ksync_own_nick, fp.nick, sizeof(ksync_own_nick));
   else if ((peer = ksync_peer_for(fp.nick)))
   {
      if (digest[0])
         ksync_store_hash(peer->digests, KSYNC_DIGEST_HISTORY, digest, epoch);
      else if (state[0])
         ksync_store_hash(peer->states, KSYNC_SNAPSHOTS, state, epoch);
      else
      {
         /* A re-send of the same fingerprint was already reported once. */
         peer->compared = peer->has_fp && peer->compared
            && ksync_same_fingerprint(&peer->fp, &fp);
         peer->fp       = fp;
         peer->has_fp   = true;
      }
   }
   KSYNC_UNLOCK();

   return true; /* never shown as normal chat */
}

/* "?" (couldn't tell), "-" (not applicable) or empty on either side means
   there is nothing to compare for that field. */
static bool ksync_field_differs(const char *a, const char *b)
{
   if (     string_is_empty(a) || string_is_empty(b)
         || string_is_equal(a, "?") || string_is_equal(b, "?")
         || string_is_equal(a, "-") || string_is_equal(b, "-"))
      return false;
   return !string_is_equal(a, b);
}

/* "off" vs "on:..." always differs; two "on:" only when both cards could
   be hashed ("on:?" = the core keeps card 1 in a file of its own). */
static bool ksync_memcard_differs(const char *a, const char *b)
{
   if (string_is_empty(a) || string_is_empty(b)) /* peer predates m= */
      return false;
   if (     !strncmp(a, "on:", 3) && !strncmp(b, "on:", 3)
         && (string_is_equal(a + 3, "?") || string_is_equal(b + 3, "?")))
      return false;
   return !string_is_equal(a, b);
}

static void ksync_append(char *out, size_t len, const char *what)
{
   if (out[0])
      strlcat(out, ", ", len);
   strlcat(out, what, len);
}

/* Fills `msg` with the on-screen text for one remote fingerprint. */
static bool ksync_compare(const ksync_fingerprint_t *r, char *msg, size_t len,
      bool *is_warning)
{
   char diff[160] = "";

   if (!string_is_equal(r->proto, ksync_local.proto))
   {
      snprintf(msg, len, "Sincronia: %s usa outra versao da verificacao "
            "(RetroArch diferente) - confiram as versoes.", r->nick);
      *is_warning = true;
      return true;
   }

   if (ksync_field_differs(ksync_local.content, r->content))
      ksync_append(diff, sizeof(diff), "arquivo do jogo (ISO)");
   if (ksync_field_differs(ksync_local.core, r->core))
      ksync_append(diff, sizeof(diff), "versao do core");
   if (ksync_field_differs(ksync_local.bios, r->bios))
      ksync_append(diff, sizeof(diff), "BIOS");
   if (ksync_field_differs(ksync_local.opts, r->opts))
      ksync_append(diff, sizeof(diff), "configuracoes do RetroArch");
   if (ksync_memcard_differs(ksync_local.memcard, r->memcard))
      ksync_append(diff, sizeof(diff), "memory card");

   if (diff[0])
   {
      snprintf(msg, len, "ATENCAO: risco de DESYNC com %s - diferente: %s.",
            r->nick, diff);
      *is_warning = true;
   }
   else
   {
      snprintf(msg, len, "Sincronia verificada com %s: mesmo jogo, core, "
            "BIOS e configuracoes.", r->nick);
      *is_warning = false;
   }
   return true;
}

/* A restore point only counts as a safe place to go back to when every peer
   verifiably had the same state there: its serialized bytes hashed equal
   everywhere, or - if this core's savestates turn out not to be byte-stable
   across machines - the RAM windows right before and right after it
   matched everywhere. */
static bool ksync_snapshot_usable(const ksync_snapshot_t *s)
{
   return s->valid && s->epoch == ksync_epoch
      && (s->verified_blob || (s->ram_before && s->ram_after));
}

/* RAM window `window` (current epoch) just matched on every peer - credit
   the restore point(s) on either side of it. Caller holds the lock. */
static void ksync_window_verified(unsigned window)
{
   const unsigned per = KSYNC_SNAPSHOT_FRAMES / KSYNC_DIGEST_FRAMES;
   int i;

   for (i = 0; i < KSYNC_SNAPSHOTS; i++)
   {
      ksync_snapshot_t *s = &ksync_snapshots[i];
      bool was_usable;

      if (!s->valid || s->epoch != ksync_epoch)
         continue;
      was_usable = ksync_snapshot_usable(s);
      if (s->id > 0 && window == s->id * per - 1)
         s->ram_before = true;
      if (window == s->id * per)
         s->ram_after = true;
      if (!was_usable && ksync_snapshot_usable(s) && !s->verified_blob)
         ksync_snaps_ram_ok++;
   }
}

/* Compares a peer's pending RAM digests with ours. Caller holds the lock.
   Fills `osd`/`log` (and returns true) only for the first mismatch. */
static bool ksync_compare_digests(ksync_peer_t *peer, char *osd, size_t osd_len,
      char *log, size_t log_len)
{
   bool report = false;
   int k;

   for (k = 0; k < KSYNC_DIGEST_HISTORY; k++)
   {
      ksync_digest_t *theirs = &peer->digests[k];
      ksync_digest_t *ours;

      if (!theirs->valid)
         continue;

      /* From before the last rollback: numbering restarted since, so it
         says nothing about the current timeline. From a newer epoch than
         ours can't happen (resumes run on the same frame everywhere) -
         just keep it until we catch up. */
      if (theirs->epoch != ksync_epoch)
      {
         if (theirs->epoch < ksync_epoch)
            theirs->valid = false;
         continue;
      }

      ours = &ksync_local_digests[theirs->window % KSYNC_DIGEST_HISTORY];

      if (!ours->valid || ours->window < theirs->window)
      {
         /* We haven't finished that window yet (they run ahead of us, or
            our slot still holds an older one) - unless we're so far past it
            that ours was already overwritten. */
         if (     ksync_ram_window != (unsigned)-1
               && ksync_ram_window >= theirs->window + KSYNC_DIGEST_HISTORY)
            theirs->valid = false;
         continue;
      }

      theirs->valid = false; /* consumed either way */
      if (ours->window != theirs->window)
         continue;           /* ours was overwritten by a newer window */

      if (string_is_equal(ours->hash, theirs->hash))
      {
         peer->digests_matched++;
         if (++ours->peers_matched == (unsigned)(ksync_num_players - 1))
            ksync_window_verified(ours->window);
         continue;
      }

      peer->digests_mismatched++;
      if (!peer->desync_reported)
      {
         unsigned first = theirs->window * KSYNC_DIGEST_FRAMES;
         unsigned secs  = first / 60;

         peer->desync_reported = true;
         report                = true;
         snprintf(osd, osd_len, "DESYNC DETECTADO com %s (por volta de "
               "%u:%02u de partida) - o jogo pode ter divergido, confirmem e reiniciem a partida.",
               peer->fp.nick, secs / 60, secs % 60);
         snprintf(log, log_len, "DESYNC entre %s e %s: janela %u (frames "
               "%u-%u, ~%u:%02u) RAM local %s x remota %s - %u janelas iguais "
               "antes disso.",
               ksync_own_nick[0] ? ksync_own_nick : "(eu)", peer->fp.nick,
               theirs->window, first, first + KSYNC_DIGEST_FRAMES - 1,
               secs / 60, secs % 60, ours->hash, theirs->hash,
               peer->digests_matched);
      }
   }

   return report;
}

/* 5./6. - defined further down, next to the rest of the rollback code. */
static int  ksync_compare_states(ksync_peer_t *peer, char (*log)[320], int max_logs);
static bool ksync_on_desync(void);
static void ksync_show_prompt(void);
static void ksync_rollback_tick(void);

void kailleraSyncFrameTick(void)
{
   char send_msg[sizeof(ksync_local_msg)];
   char osd[KSYNC_MAX_REMOTES * 2 + 1][256];
   char log[KSYNC_MAX_REMOTES * 2 + 1][320];
   bool osd_warning[KSYNC_MAX_REMOTES * 2 + 1];
   char state_log[KSYNC_STATE_MISMATCH_LOGS][320];
   int  state_log_count = 0;
   int  desync_idx      = -1;
   int  osd_count = 0;
   int  i;

   /* Unlocked peek - cheap early out for every frame of a game where the
      handshake doesn't apply (solo, playback) or is already settled. */
   if (!ksync_send_enabled)
      return;

   send_msg[0] = '\0';

   KSYNC_LOCK();
   if (ksync_send_enabled && ksync_content_ready)
   {
      int seen = 0;

      if (!ksync_sent)
      {
         ksync_describe_bios(ksync_local.bios, sizeof(ksync_local.bios));
         snprintf(ksync_local_msg, sizeof(ksync_local_msg),
               KSYNC_PREFIX "v=%s n=%s c=%s i=%s b=%s o=%s m=%s",
               ksync_local.proto, ksync_nonce, ksync_local.core,
               ksync_local.content, ksync_local.bios, ksync_local.opts,
               ksync_local.memcard);
         strlcpy(send_msg, ksync_local_msg, sizeof(send_msg));
         ksync_sent = true;
         RARCH_LOG("[Kaillera sync]: %s\n", ksync_local_msg);
      }
      else
         ksync_frames_since_sent++;

      for (i = 0; i < KSYNC_MAX_REMOTES; i++)
      {
         ksync_peer_t *peer = &ksync_peers[i];
         if (!peer->has_fp)
            continue;
         seen++;
         if (!peer->compared && osd_count < KSYNC_MAX_REMOTES)
         {
            peer->compared = true;
            if (ksync_compare(&peer->fp, osd[osd_count],
                     sizeof(osd[0]), &osd_warning[osd_count]))
            {
               strlcpy(log[osd_count], osd[osd_count], sizeof(log[0]));
               osd_count++;
            }
         }
      }

      if (seen < ksync_num_players - 1)
      {
         if (!ksync_resent && ksync_frames_since_sent >= KSYNC_RESEND_FRAMES)
         {
            strlcpy(send_msg, ksync_local_msg, sizeof(send_msg));
            ksync_resent = true;
         }
         else if (!ksync_missing_warned
               && ksync_frames_since_sent >= KSYNC_MISSING_FRAMES)
         {
            snprintf(osd[osd_count], sizeof(osd[0]),
                  "ATENCAO: %d jogador(es) nao enviaram a verificacao de "
                  "sincronia (RetroArch desatualizado?).",
                  ksync_num_players - 1 - seen);
            strlcpy(log[osd_count], osd[osd_count], sizeof(log[0]));
            osd_warning[osd_count++] = true;
            ksync_missing_warned     = true;
         }
      }
   }

   if (ksync_digest_enabled)
   {
      for (i = 0; i < KSYNC_MAX_REMOTES; i++)
      {
         if (!ksync_peers[i].used)
            continue;
         if (     osd_count < KSYNC_MAX_REMOTES * 2 + 1
               && ksync_compare_digests(&ksync_peers[i],
                     osd[osd_count], sizeof(osd[0]),
                     log[osd_count], sizeof(log[0])))
         {
            if (desync_idx < 0)
               desync_idx = osd_count;
            osd_warning[osd_count++] = true;
         }
         state_log_count += ksync_compare_states(&ksync_peers[i],
               state_log + state_log_count,
               KSYNC_STATE_MISMATCH_LOGS - state_log_count);
      }
   }
   KSYNC_UNLOCK();

   for (i = 0; i < state_log_count; i++)
      ksync_log("%s", state_log[i]);

   /* Outside the lock: the DLL may call straight back into our chat hook. */
   if (send_msg[0])
      kailleraChatSendExternal(send_msg);

   for (i = 0; i < osd_count; i++)
   {
      if (osd_warning[i])
         RARCH_WARN("[Kaillera sync]: %s\n", log[i]);
      else
         RARCH_LOG("[Kaillera sync]: %s\n", log[i]);
      ksync_log("%s", log[i]);

      /* The first desync: offer a rollback instead, when there is a safe
         point to go back to (or say nothing new, mid-rollback). */
      if (i == desync_idx && ksync_on_desync())
      {
         if (ksync_r_state == KSYNC_R_PROMPT && !ksync_r_auto && !ksync_prompt_shown)
            ksync_show_prompt();
         continue;
      }

      runloop_msg_queue_push(osd[i], osd_warning[i] ? 2 : 1,
            osd_warning[i] ? 15 * 60 : 5 * 60, osd_warning[i], NULL,
            MESSAGE_QUEUE_ICON_DEFAULT,
            osd_warning[i] ? MESSAGE_QUEUE_CATEGORY_WARNING
                           : MESSAGE_QUEUE_CATEGORY_SUCCESS);
   }

   ksync_rollback_tick();
}

/* ------------------------------------------------------------------------ */
/* 4. Desync detector - periodic digest of the core's system RAM            */
/* ------------------------------------------------------------------------ */

/* FNV-1a over 64-bit words: each step is a bijection of the running value,
   so any single changed word always changes the digest. ~1us for a 7KB
   slice. */
static uint64_t ksync_hash_ram(uint64_t h, const uint8_t *p, size_t len)
{
   static const uint64_t prime = 0x100000001B3ULL;

   while (len >= 8)
   {
      uint64_t w;
      memcpy(&w, p, 8);
      h    = (h ^ w) * prime;
      p   += 8;
      len -= 8;
   }
   while (len--)
      h = (h ^ *p++) * prime;
   return h;
}

/* ------------------------------------------------------------------------ */
/* 5. Restore points                                                        */
/* ------------------------------------------------------------------------ */

/* The ring's point in `s` is about to be replaced: if every PC confirmed it
   and it's KSYNC_RESUME_KEEP_GAP past the newest one kept, it joins
   ksync_resume_keep (taking the oldest one's place when full). Main thread. */
static void ksync_resume_keep_offer(ksync_snapshot_t *s, ksync_resume_info_t *r)
{
   ksync_resume_keep_t *k = NULL;
   int  newest = 0;
   int  i;
   bool usable;

   KSYNC_LOCK();
   usable = ksync_snapshot_usable(s);
   KSYNC_UNLOCK();
   if (     !usable || !s->data || !r->valid || r->id != s->id
         || r->epoch != s->epoch || r->mark <= 0)
      return;
   for (i = 0; i < KSYNC_RESUME_KEEP; i++)
      if (ksync_resume_keep[i].valid && ksync_resume_keep[i].mark > newest)
         newest = ksync_resume_keep[i].mark;
   if (newest && r->mark < newest + KSYNC_RESUME_KEEP_GAP)
      return;
   for (i = 0; i < KSYNC_RESUME_KEEP; i++)
   {
      ksync_resume_keep_t *c = &ksync_resume_keep[i];
      if (!c->valid)
      {
         k = c;
         break;
      }
      if (!k || c->mark < k->mark)
         k = c;
   }
   free(k->data);
   free(k->image);
   k->data       = s->data;
   k->size       = s->size;
   k->image      = r->image;
   k->image_size = r->image_size;
   k->mark       = r->mark;
   k->clock      = r->clock;
   k->valid      = true;
   s->data       = NULL;
   s->size       = 0;
   r->image      = NULL;
   r->image_size = 0;
   r->valid      = false;
}

/* Serializes the core into restore point `id` (current epoch) and tells the
   others its hash. Runs on the same frame on every machine - right after
   retro_run(), before any networked command - so while the game is in sync
   every machine's copy should be identical. Main thread. */
static void ksync_take_snapshot(unsigned id)
{
   const unsigned per  = KSYNC_SNAPSHOT_FRAMES / KSYNC_DIGEST_FRAMES;
   ksync_snapshot_t *s = &ksync_snapshots[id % KSYNC_SNAPSHOTS];
   size_t size         = core_serialize_size();
   retro_time_t t0     = cpu_features_get_time_usec();
   retro_ctx_serialize_info_t info;
   const ksync_digest_t *before;
   uint64_t h;
   char msg[96];

   if (!size)
      return;

   /* The point in this slot leaves the ring now - maybe kept for the
      Reconectar's list (its buffers move there; a new one is made below). */
   ksync_resume_keep_offer(s, &ksync_resume_info[id % KSYNC_SNAPSHOTS]);

   if (!s->data || s->size != size)
   {
      free(s->data);
      s->data = malloc(size);
      s->size = s->data ? size : 0;
   }
   s->valid = false;
   if (!s->data)
      return;

   info.data       = s->data;
   info.data_const = NULL;
   info.size       = size;
   if (!core_serialize(&info))
      return;

   h = ksync_hash_ram(0xCBF29CE484222325ULL, (const uint8_t*)s->data, size);

   KSYNC_LOCK();
   s->id            = id;
   s->epoch         = ksync_epoch;
   s->peers_same    = 0;
   s->peers_diff    = 0;
   s->verified_blob = false;
   s->ram_after     = false;
   /* The RAM window right before this point may already be settled. */
   before           = &ksync_local_digests[(id * per - 1) % KSYNC_DIGEST_HISTORY];
   s->ram_before    = id > 0 && before->valid && before->epoch == ksync_epoch
      && before->window == id * per - 1
      && before->peers_matched == (unsigned)(ksync_num_players - 1);
   snprintf(s->hash, sizeof(s->hash), "%08X%08X",
         (unsigned)(h >> 32), (unsigned)h);
   s->valid = true;
   snprintf(msg, sizeof(msg), KSYNC_PREFIX "v=%s n=%s e=%u s=%u:%s",
         KSYNC_PROTOCOL, ksync_nonce, ksync_epoch, id, s->hash);
   KSYNC_UNLOCK();

   ksync_snapshot_last_id = id;
   ksync_snaps_taken++;
   ksync_snaps_usec += cpu_features_get_time_usec() - t0;

   /* For Reconectar: where this point is in the game's input (the DLL's count
      - this frame's input was the last one it got) and what's on screen. */
   {
      ksync_resume_info_t *r = &ksync_resume_info[id % KSYNC_SNAPSHOTS];
      free(r->image);
      r->image = kailleraFrameImageCopy(&r->image_size);
      r->id    = id;
      r->epoch = ksync_epoch;
      r->mark  = kailleraResumeMarkExternal();
      ksync_resume_clock(&r->clock);
      r->valid = r->mark > 0;
   }

   kailleraChatSendExternal(msg);
}

/* The game ended (the player left): the newest restore point every PC
   confirmed goes to the DLL as this match's saved point for a Reconectar.
   Only then - writing it during the match (every new point, ~10 s) made the
   game stutter; each PC saves its own, and in a Reconectar a host whose PC
   didn't (it lost power...) gets another player's. Only points taken by
   ksync_take_snapshot() have a mark - not a rollback's base point, which the
   input stream has moved past. Main thread. */
typedef struct
{
   const void             *data;
   size_t                  size;
   const void             *image;
   size_t                  image_size;
   int                     mark;
   const rc_point_clock_t *clock;
} ksync_resume_cand_t;

/* The candidate closest to `target` (input frames) at or before `max` - the
   newer one on a tie; -1 if none. */
static int ksync_resume_pick(const ksync_resume_cand_t *c, int n, int target, int max)
{
   int best = -1, i;
   for (i = 0; i < n; i++)
   {
      int d, bd;
      if (c[i].mark > max)
         continue;
      if (best < 0)
      {
         best = i;
         continue;
      }
      d  = c[i].mark > target ? c[i].mark - target : target - c[i].mark;
      bd = c[best].mark > target ? c[best].mark - target : target - c[best].mark;
      if (d < bd || (d == bd && c[i].mark > c[best].mark))
         best = i;
   }
   return best;
}

static void ksync_resume_point_save(void)
{
   ksync_resume_cand_t  cands[KSYNC_SNAPSHOTS + KSYNC_RESUME_KEEP];
   ksync_snapshot_t    *best = NULL;
   ksync_resume_info_t *r;
   bool usable[KSYNC_SNAPSHOTS];
   int  slot[3];
   int  n = 0, i, k;

   if (!ksync_digest_enabled)
      return;
   KSYNC_LOCK();
   for (i = 0; i < KSYNC_SNAPSHOTS; i++)
   {
      ksync_snapshot_t *s = &ksync_snapshots[i];
      usable[i] = ksync_snapshot_usable(s);
      if (usable[i] && (!best || s->id > best->id))
         best = s;
   }
   KSYNC_UNLOCK();
   if (!best || !best->data)
      return;
   if (     ksync_resume_saved_any && best->epoch == ksync_resume_saved_epoch
         && best->id <= ksync_resume_saved_id)
      return;
   ksync_resume_saved_any   = true;
   ksync_resume_saved_id    = best->id;
   ksync_resume_saved_epoch = best->epoch;

   r = &ksync_resume_info[best->id % KSYNC_SNAPSHOTS];
   if (!r->valid || r->id != best->id || r->epoch != best->epoch)
      return;

   /* Every confirmed point at hand: the ring's and the ones kept. */
   for (i = 0; i < KSYNC_SNAPSHOTS; i++)
   {
      ksync_snapshot_t    *s  = &ksync_snapshots[i];
      ksync_resume_info_t *ri = &ksync_resume_info[s->id % KSYNC_SNAPSHOTS];
      if (!usable[i] || !s->data || !ri->valid || ri->id != s->id || ri->epoch != s->epoch)
         continue;
      cands[n].data       = s->data;
      cands[n].size       = s->size;
      cands[n].image      = ri->image;
      cands[n].image_size = ri->image_size;
      cands[n].mark       = ri->mark;
      cands[n].clock      = &ri->clock;
      n++;
   }
   for (i = 0; i < KSYNC_RESUME_KEEP; i++)
   {
      ksync_resume_keep_t *kp = &ksync_resume_keep[i];
      if (!kp->valid || !kp->data)
         continue;
      cands[n].data       = kp->data;
      cands[n].size       = kp->size;
      cands[n].image      = kp->image;
      cands[n].image_size = kp->image_size;
      cands[n].mark       = kp->mark;
      cands[n].clock      = &kp->clock;
      n++;
   }

   /* The newest (slot 0), then about a minute before it, then about a
      minute before that one - at least KSYNC_RESUME_KEEP_GAP apart. */
   slot[0] = slot[1] = slot[2] = -1;
   for (i = 0; i < n; i++)
      if (cands[i].data == best->data)
         slot[0] = i;
   for (k = 1; k < 3 && slot[0] >= 0 && slot[k - 1] >= 0; k++)
      slot[k] = ksync_resume_pick(cands, n,
            cands[slot[k - 1]].mark - KSYNC_RESUME_SPACING,
            cands[slot[k - 1]].mark - KSYNC_RESUME_KEEP_GAP);

   for (k = 0; k < 3; k++)
   {
      const ksync_resume_cand_t *c;
      if (slot[k] < 0)
         break;
      c = &cands[slot[k]];
      if (kailleraResumePointSave2External(c->mark, c->data, c->size,
               c->image, c->image_size, c->clock, k))
         ksync_resume_saved_marks[k] = c->mark;
   }
}

/* Compares a peer's restore point hashes with ours. Caller holds the lock.
   Writes up to `max_logs` detailed mismatch lines; returns how many. */
static int ksync_compare_states(ksync_peer_t *peer, char (*log)[320], int max_logs)
{
   int k, n = 0;

   for (k = 0; k < KSYNC_SNAPSHOTS; k++)
   {
      ksync_digest_t *theirs = &peer->states[k];
      ksync_snapshot_t *ours;

      if (!theirs->valid)
         continue;
      if (theirs->epoch != ksync_epoch)
      {
         if (theirs->epoch < ksync_epoch)
            theirs->valid = false;
         continue;
      }

      ours = &ksync_snapshots[theirs->window % KSYNC_SNAPSHOTS];
      if (!ours->valid || ours->epoch != ksync_epoch || ours->id < theirs->window)
      {
         /* Not taken here yet (they're ahead of us) - unless we've stopped
            taking them, in which case it never will be. */
         if (ksync_capture_stopped
               || ksync_snapshot_last_id >= theirs->window + KSYNC_SNAPSHOTS)
            theirs->valid = false;
         continue;
      }

      theirs->valid = false; /* consumed either way */
      if (ours->id != theirs->window)
         continue;           /* ours was already replaced by a newer point */

      if (string_is_equal(ours->hash, theirs->hash))
      {
         if (     ++ours->peers_same == (unsigned)(ksync_num_players - 1)
               && !ours->peers_diff)
         {
            ours->verified_blob = true;
            ksync_snaps_blob_ok++;
         }
         continue;
      }

      if (ours->peers_diff++ == 0)
         ksync_snaps_diff++;
      if (n < max_logs && ksync_state_mismatch_logs < KSYNC_STATE_MISMATCH_LOGS)
      {
         unsigned secs = ours->id * KSYNC_SNAPSHOT_FRAMES / 60;
         ksync_state_mismatch_logs++;
         snprintf(log[n++], 320, "Ponto de volta %u (~%u:%02u%s): state "
               "diferente do de %s (%s x %s).", ours->id, secs / 60, secs % 60,
               ksync_epoch ? " apos a ultima volta" : " de partida",
               peer->fp.nick, ours->hash, theirs->hash);
      }
   }

   return n;
}

/* ------------------------------------------------------------------------ */
/* 4. (cont.) Placar ao vivo - the match, read from the game's RAM           */
/* ------------------------------------------------------------------------ */

/* Where each Winning Eleven engine keeps the match in the PS1's RAM - found
   by replaying .krec matches against the screen; kaillera-client's
   tools/score_probe/README.md has the maps and live_sim.py the same logic
   as below in Python (keep them alike). The game is told by its executable
   name, which the kernel keeps at WE_SERIAL; patches (CAN 2025, Euro vs
   Copa America, BR Turbo...) keep the engine's. Side 0 = the game's LOCAL
   team. */
#define WE_RAM_SIZE     0x200000 /* PS1 main RAM: pcsx_rearmed only */
#define WE_SCRATCH      0x1F800000u /* the PS1 scratchpad (1 KB), in the core's memory map */
#define WE_SCRATCH_SIZE 0x400
#define WE_SERIAL       0x9E19   /* "SLPM_870.56" */
#define WE_TEAMS        128
/* A map field in the scratchpad (WE3's state, phase, shootout...): its
   offset there with this flag - the others are RAM offsets. */
#define WE_SCR          0x40000000u

/* 16 bytes of the engine's own code at a fixed RAM address: patches that
   rename the executable (World Cup 26 "WC26_5MX2") keep the engine's code. */
typedef struct
{
   size_t  addr;
   uint8_t bytes[16];
} ksync_we_sig;

typedef struct
{
   const char *serial;
   const char *label;
   ksync_we_sig sig[2];   /* the engine, when the executable name is another */
   bool     scratch;      /* team_id, period, clock and score are in the scratchpad (WE3) */
   size_t   team_id;      /* team slot, LOCAL then VISITA */
   size_t   period;       /* 0 = 1st half, 1 = 2nd */
   size_t   clock;        /* u16: frames left in the half (the half's length at kickoff) */
   size_t   in_play;      /* 1 while the ball rolls, 0 at half time/the end (0 = engine without it) */
   size_t   score;        /* goals, LOCAL then VISITA */
   size_t   goals[2];     /* 32 x {scorer, assist (FF none), minute[, 0]}, minute FF = end;
                             scorer FF = own goal (the player isn't kept) */
   unsigned goal_size;    /* bytes per goal: 4 (WE3: 3) */
   size_t   roster[2];    /* player names, roster_len x name_len bytes */
   size_t   roster_team;  /* WE3: one roster per team at roster[0] + team x this, not per side */
   unsigned roster_len;
   unsigned name_len;
   size_t   pads;         /* controller select's table, 12 bytes (ksync_live_pad_sides(); 0 = none: 1P LOCAL, 2P VISITA) */
   /* Team select screen only (the match overwrites them): a pointer per team
      to its name and either a pointer per team to its 3-letter code or the
      codes themselves, team 0 last, 4 bytes each ending at sel_codes (0 =
      no codes: J.League 2001, whose names are there from the formation
      screen through the 1st half instead). */
   size_t   sel_names;
   size_t   sel_codes;
   bool     code_ptrs;
   bool     mixed_case;   /* team names in mixed case ("Portugal") */
   /* WE3: the clock is set at the formation screen and only runs from the
      kickoff on; at the end the score goes back to 0 with the period, and in
      the menu after the final whistle (team still on screen) the teams can
      already change. */
   bool     kick_on_run;  /* kickoff = the clock starting to run, after the jump */
   bool     end_resets;   /* the final = the sample before the period goes back to 0; teams kept from the kickoff */
   size_t   extra;        /* u16: the time added after the clock reaches 0, counting down (0 = none) */
   /* WE2002: the match's phase (0/1 halves, 2/3 extra time, 4 penalties),
      the penalty shootout's score (LOCAL, VISITA) and the kicker (FF once
      the shootout is over) - 0 = engine without them (not seen yet). */
   size_t   phase;
   size_t   pens;
   size_t   kicker;
   /* WE2002: the last player to touch the ball - a field slot, 1-11 one
      side and 12-22 the other (swapped each half), the roster index being
      (slot - 1) % 11 - and the set piece being taken (2 = a penalty kick,
      until the kick's goal or the play after it): an own goal's player and
      the penalty goals (0 = engine without them). */
   size_t   touch;
   size_t   setpiece;
   /* WE2002: the match's state - 1 ball in play, 7 goal, 11 celebration,
      0 kickoff setup, 10 the referee ended the period (half time, the end
      of the match or of extra time, a golden goal, the shootout's end) -
      0 = engine without it. WE3 the same (8 = the shootout). */
   size_t   state;
   /* The set piece's value while a penalty kick is taken (WE2002 2) and the
      state it needs then (WE3: 2, a free kick or penalty) - 0xFF = any. */
   unsigned pen_value;
   unsigned pen_state;
   /* WE3: 1 inside a match - from the formation until the players leave it
      (through half time, extra time, the shootout and the result screens);
      going to 0 = they left it (0 = engine without it). */
   size_t   in_match;
   /* WE3: the attract-mode DEMO (CPU x CPU at the title screen) runs a real
      match - this byte is demo_value then; never sent (0 = no such byte). */
   size_t   demo;
   unsigned demo_value;
   /* The match's settings - bit 0 extra time, bit 1 golden goal, bit 2
      penalties (the settings screen's, copied when the match loads; the
      golden goal turns extra time on with it) - so a tied period's end is
      known at once (0 = engine without them: wait to see what follows). */
   size_t   settings;
   /* WE2002, WE4 and WE3: the RESULT screen's numbers, LOCAL/VISITA byte pairs from here
      on - shots, offsides, fouls, red cards (a second yellow isn't one),
      yellow cards, corners (then free kicks and penalty kicks, not sent);
      each player's cards, a byte per roster index (cards[side] + index:
      1 yellow, 2 the second yellow - sent off -, 4 a direct red); and the
      injured players: 4-byte records {player id (2 bytes - see
      player_ids; a national team's = {roster index, team id}), 0, 0}, FF =
      the end of the list - 0 = engine without them. */
   size_t   stats;
   size_t   cards[2];
   size_t   injuries;
   /* WE3: each team's shirt numbers, numbers + team x numbers_team +
      roster index - a player whose name can't be read (Japanese, in
      Shift-JIS) goes as "#" and the number (0 = engine without them). */
   size_t   numbers;
   size_t   numbers_team;
   /* J.League 2001: the game's own team names by team id, for when the
      formation screen (the names' only place in the RAM) wasn't opened -
      a name read from the RAM wins (a patch may rename teams). */
   const char *const *fixed_names;
   unsigned fixed_count;
   /* The pause menu: 1 while it is open (whoever opened it - Start with the
      ball in play; Start skipping a replay or the half time don't open it),
      the pad that opened it (0 = pad 1, the menu's "PAUSE JOYPAD 1" - only
      that pad moves it), its cursor (the item, from 0) and the item of EXIT
      MATCH. The menu closing with the cursor still on EXIT MATCH is its
      "Yes" - Start or X close it with the cursor already back on the first
      item (two frames before): the player who opened it left the match
      (ksync_live_pause_watch(), ksync_live_left()). 0 = engine without them.
      pause_waits: Start and X keep the cursor where it was (WE3) - the menu
      closing on EXIT MATCH is its "Yes" only if the match is left within
      KSYNC_LIVE_QUIT_FRAMES. */
   size_t   pause;
   size_t   pauser;
   size_t   pause_cursor;
   unsigned pause_exit;
   bool     pause_waits;
   /* WE2002: each roster index's player id, u16 {index in the game's player
      data, the data's team} - LOCAL's 22 here, VISITA's 22 right after. An
      injury record's first two bytes are this id: a national team's
      players are its own team's (the id is {roster index, team id}), but a
      Master League team takes its players from other teams' data (the
      Master Liga 12's WARLEY, team 94: Koller = {8, 57}) - 0 = engine
      without it (the record's 2nd byte is taken as the team). */
   size_t   player_ids;
   /* The match's card at WE Camp opens before the kickoff ("Aguardando o
      início da partida"): on the match settings screen - the teams picked,
      the time, weather, level and kits being chosen - and on the "Repeat" of
      the menu after the RESULT (a rematch: the pre-match menu comes back,
      without the settings screen). menu = the last in-game menu shown
      (WE2002: 4 the front-end menus, 1 the pre-match menu - its formation
      too -, 3 the pause menu or the RESULT screen, 2 the "Repeat / Exit"
      menu): from menu_repeat straight to menu_prematch is the Repeat (Exit
      goes to the front-end). setup_screen holds setup_value while the
      settings screen is up (with menu at menu_front; a byte, or a 4-byte
      word when the value is over 0xFF). repeat_on_arm: no such menu (WE3) -
      its "continue" restarts the match at once, so the clock set for a
      kickoff with no card open is the Repeat. 0 = engine without them: the
      card opens at the kickoff. */
   size_t   menu;
   unsigned menu_front;
   unsigned menu_prematch;
   unsigned menu_repeat;
   size_t   setup_screen;
   uint32_t setup_value;
   bool     repeat_on_arm;
} ksync_we_map;
#define KSYNC_LIVE_PLAYER_IDS 22   /* map->player_ids: ids per side */
#define WE_SET_EXTRA  1
#define WE_SET_GOLDEN 2
#define WE_SET_PENS   4
#define WE_STATE_OVER 10

/* J.League Jikkyou Winning Eleven 2001's short team names (its formation
   screen's table at 0x80159F50), by team id. */
static const char *const ksync_jwe2001_names[] = {
   "CONSADO", "ANTLERS", "URAWA R", "JEF UTD", "K.REYSO", "FCTOKYO", "VERDY", "F-MARIN",
   "S-PULSE", "JUBILO", "GRAMPUS", "GAMBA O", "CEREZO", "VISSEL", "SANFREC", "AVISPA",
   "VEGALTA", "MONTEDI", "HOLLY H", "OM.ARDIJA", "K.FRONT", "YOKOHAM", "S.BELLM", "VENTFORET K",
   "ALBIREX NI.", "PURPLE", "SAGAN T", "OITA T.", "J1 EAST", "J1 WEST", "J2 EAST", "J2 WEST",
   "JAP.DREAMS", "WORLD DR.", "MANCHES", "ARSENAL", "MIL", "JUVENTU", "ROM", "BARCELO",
   "REAL M."
};

static const ksync_we_map ksync_we_maps[] = {
   { "SLPM_870.56", "WE2002",
     { { 0x1701C, { 0x07, 0x00, 0x40, 0x12, 0x21, 0x20, 0xC0, 0x02, 0x21, 0x98, 0x40, 0x02, 0x21, 0x90, 0x00, 0x00 } },
       { 0x1D038, { 0xB0, 0x70, 0x00, 0x0C, 0x20, 0x08, 0x06, 0x24, 0x0C, 0x00, 0x40, 0x14, 0x01, 0x00, 0x03, 0x24 } } },
     false, 0x75564, 0x75566, 0x7591C, 0, 0x75702,
     { 0x755C4, 0x75644 }, 4, { 0x64570, 0x646E0 }, 0, 23, 16, 0x758D9,
     0xBF0E8, 0x800DC, false, false, false, false, 0, 0x7570E, 0x7570C, 0x7571C, 0x7B841, 0x7B499, 0x75782,
     /* The settings: the settings screen's T.EXTRA / G.OURO / PN (0x8010D460
        / 64 / 68, words, until the match loads), copied here as the other
        engines' bits (checked on every combination in the menu). The team
        ids 6 bytes after go to FF at the match's end, but the settings stay:
        a rematch (no settings screen) keeps them. */
     2, 0xFF, 0, 0, 0, 0x72B30,
     0x756F2, { 0x75568, 0x7557F }, 0x73968, 0, 0, NULL, 0,
     /* The pause menu, its pad, cursor and EXIT MATCH (checked in the
        harness: the real matches of the PW26 and a 1P x 2P on the Master
        Liga 12 - both pads, EXIT MATCH with "Yes", Start and X closing it). */
     0x61CD0, 0x75501, 0x75500, 6, false,
     /* The players' ids (checked on the PW26, the Euro 2004 and two Master
        Liga 12 matches with an injury each). */
     0x649F8,
     /* The last in-game menu and the settings screen (checked in the harness
        on 40 real sessions - PW26, Copa Africana, Euro 2004, BR Turbo, World
        Cup 26, Master Liga 12: 45 settings screens, 17 Repeats, 5 Exits, no
        false one; the DEMO never shows the settings screen). */
     0x754F5, 4, 1, 2, 0x10A625, 1, false },
   { "SLPM_862.91", "WE4",
     { { 0x17034, { 0x60, 0x00, 0x09, 0x24, 0x20, 0x00, 0x08, 0x24, 0x1E, 0x00, 0x07, 0x24, 0x21, 0x28, 0x27, 0x01 } },
       { 0x1D03C, { 0x01, 0x00, 0x84, 0x34, 0x00, 0x20, 0x05, 0x24, 0x00, 0x20, 0x06, 0x24, 0x07, 0x80, 0x01, 0x3C } } },
     false, 0x750FB, 0x750FD, 0x754A8, 0x754B9, 0x75293,
     { 0x75157, 0x751D7 }, 4, { 0x7490C, 0x749E8 }, 0, 22, 10, 0x75469,
     0xA67C0, 0xA6AC0, true, true, false, false, 0,
     /* Phase (as WE2002's), shootout score, last touch (slot 1-22: 1-11
        LOCAL in phases 0/2 and the shootout, VISITA in 1/3), the restart
        (3 = a penalty, with the state at 2), the state and the settings. */
     0x7529F, 0x7529D, 0, 0x7B3DD, 0x75313, 0x75312,
     3, 2, 0, 0, 0, 0x72FD2,
     /* The RESULT numbers and each player's cards, as WE2002's (the injury
        list not found yet). */
     0x75283, { 0x750FF, 0x75115 }, 0, 0, 0, NULL, 0,
     /* The pause menu (as WE2002's; checked in the harness, 1P x 2P). */
     0x5291C, 0x75099, 0x75098, 6, false, 0,
     /* The last in-game menu (as WE2002's: 4 front-end, 1 pre-match, 3
        pause/RESULT, 2 "もう1試合続ける / モード選択画面に戻る") and the
        settings screen: no flag byte - its overlay's handler table, whose
        first word points into it, is only in the RAM while that screen is up
        (checked on the 3 real WE4 sessions - every settings screen, nothing
        else - and the Repeat / Exit driven in the harness). */
     0x7508D, 4, 1, 2, 0x0B26B8, 0x800B2968u, false },
   /* WE3 Final Version - its patches too ("Camera torre TV mode"); the
      scratchpad offsets are from WE_SCRATCH. */
   { "SLPM_861.62", "WE3",
     { { 0x1714C, { 0x80, 0x1F, 0x02, 0x3C, 0x98, 0x02, 0x42, 0x90, 0x80, 0x1F, 0x01, 0x3C, 0x9A, 0x02, 0x20, 0xA0 } },
       { 0x1D19C, { 0x1C, 0x00, 0xB3, 0xAF, 0x4C, 0x00, 0xB3, 0x93, 0x11, 0x80, 0x07, 0x3C, 0x78, 0xC1, 0xE7, 0x24 } } },
     true, 0x2DD, 0x2DF, 0x2C4, 0, 0x2D1,
     { 0x107FE5, 0x108045 }, 3, { 0xC8504, 0 }, 0xB0, 22, 8, 0,
     0x1D1B48, 0x189B58, false, true, true, true, 0x2C8,
     /* The period byte is the phase itself (0/1 halves, 2/3 extra time, 4
        the shootout); shootout score, last touch (slot 1-22: 1-11 LOCAL in
        periods 0/2, VISITA in 1/3), the restart (3 = a penalty, with the
        state at 2) and the state - all in the scratchpad. */
     WE_SCR | 0x2DF, WE_SCR | 0x2DB, 0, WE_SCR | 0x2AC, WE_SCR | 0x29B, WE_SCR | 0x29A,
     3, 2, WE_SCR | 0x198, 0x10A2C2, 1, 0x10A307,
     /* The RESULT numbers and each player's cards, as WE2002's - in the RAM,
        right before the goal records (the injury list not found yet). */
     0x1085B0, { 0x107F8D, 0x107FA3 }, 0,
     /* The shirt numbers, 22 per team. */
     0x1346DC, 22, NULL, 0,
     /* The pause menu (as WE2002's - in the RAM, not the scratchpad; checked
        in the harness, 1P x 2P). Start and X close it with the cursor where
        it was: its EXIT MATCH counts when the match is left (in_match). */
     0xE6B78, 0xFF6E0, 0xE7D8A, 6, true, 0,
     /* The settings screen (checked on 5 real WE3 sessions, the "trocar
        time" path too); no last-menu byte: the RESULT menu's "試合を続ける"
        restarts the match at once (driven in the harness) - repeat_on_arm. */
     0, 0, 0, 0, 0x0D4CD3, 1, true },
   /* J.League Jikkyou Winning Eleven 2001 - WE2002's engine a year earlier:
      the same structures and values, moved, with 26 players per team -
      extra time (a third of the half) and the shootout too. The team names
      are short and in English ("ANTLERS"), with no 3-letter codes, and only
      in the RAM when the formation screen was opened (then through the 1st
      half) - the game's own list otherwise. The settings are WE3/WE4's
      bits (checked by changing the menu's and seeing the match copy
      them), in a settings block set at the match's load, the team ids 4
      bytes after them - as WE2000's. Its injury records' 3rd byte went to
      1 on a player hurt earlier when another one got hurt (meaning
      unknown - ignored, as WE2002's). Not seen yet: a golden goal, the
      shootout's state byte (WE2002's 0x7571C - not used: the referee's
      state ends it). */
   { "SLPM_868.35", "JWE2001",
     { { 0x1701C, { 0x80, 0x2E, 0x03, 0x3C, 0x80, 0x80, 0x63, 0x34, 0x18, 0x00, 0x02, 0x3C, 0xFF, 0x80, 0x42, 0x34 } },
       { 0x1D038, { 0x21, 0x10, 0x45, 0x00, 0x80, 0x10, 0x02, 0x00, 0x21, 0x10, 0x45, 0x00, 0x80, 0x10, 0x02, 0x00 } } },
     false, 0x70F9C, 0x70F9E, 0x713A4, 0, 0x7114C,
     { 0x71008, 0x71088 }, 4, { 0x60D40, 0x60EE0 }, 0, 26, 16, 0x71325,
     0x159F50, 0, false, false, false, false, 0,
     0x71158, 0x71156, 0, 0x772C9, 0x76F21, 0x711CE,
     2, 0xFF, 0, 0, 0, 0x6F288,
     0x7113C, { 0x70FA0, 0x70FBA }, 0x701E6, 0, 0,
     ksync_jwe2001_names, sizeof(ksync_jwe2001_names) / sizeof(ksync_jwe2001_names[0]),
     /* The pause menu (as WE2002's; checked in the harness, 1P x 2P). After
        EXIT MATCH nothing of the match changes (the clock even keeps going):
        its "Yes" is the only sign it was left. */
     0x5E451, 0x70F39, 0x70F38, 6, false, 0,
     /* The last in-game menu and the settings screen, as WE2002's (moved;
        checked on 3 real sessions - 2 Repeats - and driven in the harness). */
     0x70F2D, 4, 1, 2, 0x0EBDED, 1, false },
   /* Winning Eleven 2000 U-23 (the Brazilian patch "Desafio U-23" too) -
      WE2002's engine two years earlier: the same structures and values,
      moved, with 22 players per team, and the team select screen's names
      and 3-letter codes as WE2002's. The settings are WE3/WE4's bits
      (extra time, golden goal, penalties - checked by changing the menu's
      and seeing the match copy them), next to the team ids of a settings
      block set at the match's load. Not seen yet: a golden goal, the
      shootout's state byte (not used: the referee's state ends it). */
   { "SLPM_866.00", "WE2000",
     { { 0x1701C, { 0x03, 0x00, 0x60, 0x16, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0x40, 0x12, 0x21, 0x20, 0xC0, 0x02 } },
       { 0x1D038, { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xA2, 0x93, 0x08, 0x00, 0xBD, 0x27, 0x08, 0x00, 0xE0, 0x03 } } },
     false, 0x750AC, 0x750AE, 0x75460, 0, 0x75244,
     { 0x75108, 0x75188 }, 4, { 0x64518, 0x64678 }, 0, 22, 16, 0x7541D,
     0xBD590, 0x7FAA0, false, false, false, false, 0,
     0x75250, 0x7524E, 0, 0x7B385, 0x7AFDD, 0x752C6,
     2, 0xFF, 0, 0, 0, 0x72A90,
     0x75234, { 0x750B0, 0x750C6 }, 0x73866, 0, 0, NULL, 0,
     /* The pause menu (as WE2002's; checked in the harness, 1P x 2P). */
     0x61BB0, 0x75049, 0x75048, 6, false, 0,
     /* The last in-game menu and the settings screen, as WE2002's (moved;
        checked on 4 real sessions - 1 Repeat - and driven in the harness). */
     0x7503D, 4, 1, 2, 0x110235, 1, false },
};

#define KSYNC_LIVE_SAMPLE_FRAMES    30   /* read twice a second            */
#define KSYNC_LIVE_HEARTBEAT_FRAMES 900  /* and send at least every 15 s   */
#define KSYNC_LIVE_MIN_KICKOFF      1800 /* a half of 30 s or more         */
#define KSYNC_LIVE_OVER_FRAMES      600  /* WE3: 10 s with no time left = the end */
#define KSYNC_LIVE_JSON_LEN         8192
#define KSYNC_LIVE_PK_MAX           30   /* shootout kicks kept per side (5 + the sudden death's) */
#define KSYNC_LIVE_EVENTS           24   /* cards / injuries kept per side */
#define KSYNC_LIVE_INJURY_RECORDS   10   /* WE2002's injury list: the records it clears at a match's load */
#define KSYNC_CARD_YELLOW           1
#define KSYNC_CARD_SECOND           2    /* the second yellow: sent off */
#define KSYNC_CARD_RED              4
/* Not a card: WE2002 sets it in the injured player's card byte for a red
   cross (the player leaves the field) - a yellow cross leaves the byte as
   it was. Seen on Euro vs Copa America 2004 (2026-12-03): Arellano's red
   cross put 0x10 in LOCAL's byte at the very frame his injury record
   appeared; the yellow crosses of C.Ronaldo and Maniche (replay
   7160-1794355922, harness 355/355 windows) changed nothing there. */
#define KSYNC_CARD_HURT_OUT         0x10

/* A card or an injury, for WE Camp: [name, minute, kind]. */
typedef struct
{
   char     name[20];
   unsigned minute;
   const char *kind;  /* cards: "y", "y2", "r"; injuries: "y" (yellow cross), "r" (red cross) */
   unsigned char side, idx; /* the player (an injury's cross can turn red later) */
} ksync_live_event;

static struct
{
   const ksync_we_map *map; /* the engine, once recognized (the game doesn't change mid-session) */
   bool     active;      /* a match is being played (kickoff seen, or joined mid-match) */
   bool     have_prev;
   unsigned kickoff;     /* frame of the 1st half's kickoff - the same on every PC; 0 = joined mid-match */
   unsigned half;        /* the half's length in frames (the clock at kickoff) */
   unsigned armed;       /* kick_on_run: the clock set for a kickoff (0 = none) */
   unsigned team[2];     /* end_resets: the teams at the kickoff */
   unsigned over_since;  /* extra: frame the 2nd half's time ran out (0 = it hasn't) */
   bool     extra;       /* in extra time (WE2002 plays it as periods 0 and 1 again) */
   unsigned prev_period;
   unsigned prev_clock;
   unsigned prev_in_play;
   uint32_t sent_sig;    /* what the last state sent had (without the clock) */
   unsigned sent_frame;
   char     last_json[KSYNC_LIVE_JSON_LEN]; /* end_resets: the last sample's state */
   /* The teams' names and codes, read from the team select screen (the
      last time it was up this game) - the match itself only has the slot. */
   bool     have_names;
   char     names[WE_TEAMS][17];
   char     codes[WE_TEAMS][4];
   /* map->touch: watched every frame (ksync_live_goal_watch()) - the goal
      record doesn't say who scored an own goal nor that it was a penalty. */
   bool     watching;
   unsigned last_touch;     /* the last player to touch the ball (slot 1-22) */
   unsigned pen_frame;      /* last frame a penalty kick was being taken (0 = none) */
   unsigned goal_count[2];  /* goals already seen, per side */
   uint8_t  goal_og[2][32]; /* own goal: the scorer's roster index + 1 (0 = unknown) */
   bool     goal_pen[2][32];
   uint32_t so_state;       /* WE2002 shootout: pens + state byte, and since when */
   unsigned so_since;
   /* The shootout kick by kick (ksync_live_pk_watch()): per side, each kick
      in order (1 goal, 0 miss) - sent while pk_ok: the list is the whole
      shootout (seen from its start) and matches its score. */
   uint8_t  pk[2][KSYNC_LIVE_PK_MAX];
   unsigned pk_count[2];
   unsigned pk_pens[2];     /* the shootout's score when the last kick ended */
   unsigned pk_kicker;      /* the kicker word (ksync_pk_map) the last frame */
   unsigned pk_prev_over;   /* the sub-state the last frame */
   unsigned pk_last_side;   /* the side of the last kick over */
   bool     pk_started;     /* this match's shootout seen */
   bool     pk_armed;       /* a kick set up, its end not seen yet */
   bool     pk_ok;
   unsigned et_goals;       /* WE2002 extra time: goals seen (both teams) ... */
   unsigned gg_clock;       /* ... and the clock + 1 when the last one came in, while it hasn't
                               moved since (a golden goal ends the match there) - 0 = none */
   bool     decided;        /* the last sample: a decided shootout, a golden goal or a period the
                               referee ended that may be the match's end (map->state) */
   unsigned prev_phase;
   unsigned prev_score[2];
   unsigned over_frame;     /* map->state: the frame a tied 2nd half / extra time ended (0 = not) */
   unsigned whistle;        /* map->state: the kickoff whistle's frame (the ball in play) - 0 = not yet */
   unsigned prev_in_match;  /* map->in_match, the last sample */
   unsigned run_phase;      /* the phase + 1 the clock was last seen running in (0 = none) */
   unsigned drop_frame;     /* WE4: the ball stopped without the referee's whistle, since (0 = not) */
   bool     so_seen;        /* this match reached the shootout (its score is sent from then on) */
   /* The penalty mode (the 2nd item of the match menu - WE2002's "PENALTI"):
      a match that starts in the shootout (map->phase 4 at its kickoff, the
      clock set when the kickers' screen opens, never running). Its result is
      the shootout's, as a match's; "mode":"pk" goes to WE Camp. */
   bool     pk_mode;
   unsigned prev_state;     /* map->state, the last sample (the penalty mode's Repeat) */
   /* map->cards / map->injuries: the cards and injuries of this match, each
      with the minute it was first seen (the RAM only has each player's
      current card and the injured players) - ksync_live_events(). */
   uint8_t  card_bits[2][32];  /* per roster index: the cards already listed (KSYNC_CARD_*) */
   ksync_live_event cards[2][KSYNC_LIVE_EVENTS];
   unsigned card_count[2];
   ksync_live_event injuries[2][KSYNC_LIVE_EVENTS];
   unsigned injury_count[2];
   unsigned injury_red[2];     /* of them, red crosses (the signature sees one turn red) */
   unsigned injury_seen;       /* records of the game's injury list already listed */
   /* map->pause (ksync_live_pause_watch()): the pad + 1 that last opened the
      pause menu in this match (0 = none), the menu open and its item the
      last frame it was, and the menu closed by its EXIT MATCH's "Yes". */
   unsigned pause_pad;
   bool     pause_open;
   unsigned pause_item;
   bool     quit;
   unsigned exit_frame;  /* map->pause_waits: the menu closed on EXIT MATCH then (0 = not) */
   /* The match's card at WE Camp: its start frame - the settings screen, the
      Repeat (map->menu) or the kickoff - sent as "setup" with every state of
      it (WE Camp's key for the card); 0 = none open. */
   unsigned card;
   unsigned card_wait;      /* waiting for the kickoff: 1 "Aguardando o início da partida",
                               2 "... o reinício" (left early - KSYNC_LIVE_RESTART_FRAMES); 0 = played */
   bool     card_sent;      /* a state of this card went to WE Camp */
   unsigned wait_since;     /* frame the card started waiting */
   unsigned wait_sent;      /* frame the last waiting state went ... */
   uint32_t wait_sig;       /* ... and what it had */
   unsigned wait_team[2];   /* the teams while waiting (the last picked) */
   unsigned prev_menu;      /* map->menu, the last sample */
   bool repeat_wait;        /* a Repeat with no pad on a side yet: its card opens once there is one
                               (the pre-match menu's controller screen), before the kickoff */
   unsigned checkpoint;     /* the card a savestate is wanted for (the broadcaster's start - the
                               host's PC sends it: kailleraSyncCheckpointWanted()); 0 = none */
} ksync_live;
/* A player left the Kaillera game (the DLL's drop callback): no card opens
   any more - "desde que os 2 jogadores ainda estejam na sala". */
static volatile bool ksync_live_dropped;

static void ksync_live_reset(void)
{
   memset(&ksync_live, 0, sizeof(ksync_live));
   ksync_live_dropped = false;
}

/* A goal right after a penalty kick is a penalty goal: WE2002's set piece is
   still "penalty" until the goal's frame; WE3's ends at the kick, the goal
   ~30 frames later. */
#define KSYNC_LIVE_PEN_FRAMES 90
/* WE2002's shootout: its state at a miss's value this long, score decided = over (20 s). */
#define KSYNC_LIVE_SHOOTOUT_IDLE 1200
/* An engine without the settings in RAM (none now - WE2002 had none until
   2026-11-17): a tied 2nd half / extra time the referee ended - extra time
   or the shootout starts within ~13 s; none this long (25 s) = the match
   ends a draw. Players closing the game sooner left a draw "abandoned". */
#define KSYNC_LIVE_DRAW_FRAMES 1500
/* After the kickoff whistle, 5 s (real time) before the match goes to WE
   Camp - leaving it before that (Start, wrong kits) doesn't count. */
#define KSYNC_LIVE_GRACE_FRAMES 300
/* WE4: the ball stopped this long without the referee ending the period -
   they left the match from the pause menu. */
#define KSYNC_LIVE_LEFT_FRAMES 60
/* map->pause_waits (WE3): the match left this long after the pause menu
   closed on EXIT MATCH was left from it (the game fades out first). */
#define KSYNC_LIVE_QUIT_FRAMES 900
/* A match left less than 2 minutes (real time) after the kickoff whistle with
   the score still 0x0 isn't an interrupted match (Walter, 2026-11-22: wrong
   kits...): its card goes back to "Aguardando o reinício da partida" - no
   "quit", no triple XP - and the next kickoff continues it. */
#define KSYNC_LIVE_RESTART_FRAMES (2 * 60 * 60)
/* A card waiting this long (15 min) for a kickoff is dropped - sent with
   "cancel" (WE Camp discards it); the next settings screen opens another. */
#define KSYNC_LIVE_WAIT_FRAMES (15 * 60 * 60)

/* Every frame of a match (map->touch only): who touched the ball last and
   whether a penalty kick is being taken, so a goal that just showed up in
   the records gets its own-goal scorer and its penalty mark - the sample
   twice a second would be too late for either. */
static unsigned ksync_live_b(const uint8_t *ram, const uint8_t *sc, size_t addr);

static void ksync_live_goal_watch(const uint8_t *ram, const uint8_t *sc, unsigned frame)
{
   const ksync_we_map *map = ksync_live.map;
   unsigned side, i, n, touch;

   if (!ksync_live.active || !map || !map->touch || (map->scratch && !sc))
      return;
   touch = ksync_live_b(ram, sc, map->touch);
   if (touch >= 1 && touch <= 22)
      ksync_live.last_touch = touch;
   if (map->setpiece && ksync_live_b(ram, sc, map->setpiece) == map->pen_value
         && (map->pen_state == 0xFF || ksync_live_b(ram, sc, map->state) == map->pen_state))
      ksync_live.pen_frame = frame;
   for (side = 0; side < 2; side++)
   {
      const uint8_t *goals = ram + map->goals[side];
      for (n = 0; n < 32 && goals[map->goal_size * n + 2] != 0xFF; n++)
         ;
      /* Joined mid-match: the goals already there stay as they are. */
      for (i = ksync_live.watching ? ksync_live.goal_count[side] : n; i < n; i++)
      {
         bool own = goals[map->goal_size * i] == 0xFF;
         ksync_live.goal_og[side][i]  = own && ksync_live.last_touch
               ? (uint8_t)((ksync_live.last_touch - 1) % 11 + 1) : 0;
         ksync_live.goal_pen[side][i] = !own && ksync_live.pen_frame
               && frame - ksync_live.pen_frame <= KSYNC_LIVE_PEN_FRAMES;
      }
      for (i = n; i < ksync_live.goal_count[side] && i < 32; i++)
      {
         ksync_live.goal_og[side][i]  = 0;
         ksync_live.goal_pen[side][i] = false;
      }
      ksync_live.goal_count[side] = n;
   }
   ksync_live.watching = true;
}

/* Every frame of a match (map->pause only): the pause menu open, the pad
   that opened it and its item - EXIT MATCH can be picked in less than a
   sample's 30 frames. The menu closing with its item still on EXIT MATCH
   is its "Yes" (Start and X put the item back on the first one before it
   closes): the match was left - ksync_live_sample() ends it at once. */
static void ksync_live_pause_watch(const uint8_t *ram, unsigned frame)
{
   const ksync_we_map *map = ksync_live.map;
   unsigned pad;

   if (!ksync_live.active || !map || !map->pause)
      return;
   if (ram[map->pause] == 1)
   {
      pad = ram[map->pauser];
      if (pad < 4)
         ksync_live.pause_pad = pad + 1;
      ksync_live.pause_item = ram[map->pause_cursor];
      ksync_live.pause_open = true;
   }
   else if (ksync_live.pause_open)
   {
      ksync_live.pause_open = false;
      if (ksync_live.pause_item == map->pause_exit && ksync_live.pause_pad)
      {
         if (map->pause_waits)
            ksync_live.exit_frame = frame;
         else
            ksync_live.quit = true;
      }
   }
}

/* The shootout kick by kick - WE2002's (not seen in the other engines yet):
   - kicker: a word that changes for every kick - the player about to kick,
     as his team's data x map->roster_len + his roster index (Coreia, team
     2: 56 = 2 x 23 + 10, then 55, 54...; Japão, 18: 424, 423...) - his side
     from the match's ids (map->player_ids, {roster index, team});
   - over: the match's sub-state (the byte after map->state): `kicking`
     while a kick is taken, `over_value` for a moment once it is over - a
     goal already in map->pens - and again in the result screen, the
     shootout decided (map->state then the referee's end).
   Seen on replays 37272 (Coreia x Japão 5x4: 12 kicks, 3 misses - one with
   nothing else in the RAM saying so) and 10564 (Canadá x Brasil 5x3). The
   game's own marks on screen (a table at 0x80054548, 10 bytes per mark)
   start over at each round of the sudden death - not used. */
typedef struct
{
   const char *serial;     /* the engine (ksync_we_map's) */
   size_t      kicker;
   size_t      over;
   unsigned    kicking;
   unsigned    over_value;
} ksync_pk_map;

static const ksync_pk_map ksync_pk_maps[] = {
   { "SLPM_870.56", 0x75520, 0x75783, 3, 4 },
};

static const ksync_pk_map *ksync_live_pk_map(const ksync_we_map *map)
{
   size_t i;

   for (i = 0; map && i < sizeof(ksync_pk_maps) / sizeof(ksync_pk_maps[0]); i++)
      if (strcmp(map->serial, ksync_pk_maps[i].serial) == 0)
         return &ksync_pk_maps[i];
   return NULL;
}

/* A kick of `side` over: a goal if its score went up since the last kick's
   end, a miss otherwise. The list stops going to WE Camp (pk_ok) if it
   doesn't match the score or the turns. */
static void ksync_live_pk_kick(const unsigned *pens, unsigned side)
{
   unsigned s, i, goals;

   ksync_live.pk_armed     = false;
   ksync_live.pk_last_side = side;
   if (ksync_live.pk_count[side] >= KSYNC_LIVE_PK_MAX)
   {
      ksync_live.pk_ok = false;
      return;
   }
   ksync_live.pk[side][ksync_live.pk_count[side]++] = pens[side] > ksync_live.pk_pens[side];
   ksync_live.pk_pens[0] = pens[0];
   ksync_live.pk_pens[1] = pens[1];
   for (s = 0; s < 2; s++)
   {
      for (goals = 0, i = 0; i < ksync_live.pk_count[s]; i++)
         goals += ksync_live.pk[s][i];
      if (goals != pens[s])
         ksync_live.pk_ok = false;
   }
   if (ksync_live.pk_count[0] > ksync_live.pk_count[1] + 1
         || ksync_live.pk_count[1] > ksync_live.pk_count[0] + 1)
      ksync_live.pk_ok = false;
}

static unsigned ksync_live_u16(const uint8_t *ram, size_t addr);

/* The side of the kick going on: the kicker's id in the match's ids - or,
   the same team on both sides (or no ids), the other side than the last
   kick's; the first one, the side whose score went up or LOCAL (both
   replays seen started with LOCAL - a wrong guess breaks the score check,
   and the list stops going). */
static unsigned ksync_live_pk_side(const uint8_t *ram, const ksync_we_map *map, unsigned kicker,
      const unsigned *pens)
{
   unsigned s, i, id, found = 0; /* bit 0 LOCAL, bit 1 VISITA */

   if (map->player_ids && map->roster_len)
   {
      id = (kicker % map->roster_len) | (kicker / map->roster_len) << 8;
      for (s = 0; s < 2; s++)
         for (i = 0; i < KSYNC_LIVE_PLAYER_IDS && i < map->roster_len; i++)
            if (ksync_live_u16(ram, map->player_ids + 2 * (s * KSYNC_LIVE_PLAYER_IDS + i)) == id)
               found |= 1u << s;
   }
   if (found == 1 || found == 2)
      return found == 2;
   if (ksync_live.pk_count[0] || ksync_live.pk_count[1])
      return !ksync_live.pk_last_side;
   return pens[1] > ksync_live.pk_pens[1] && pens[0] == ksync_live.pk_pens[0] ? 1 : 0;
}

/* Every frame of a shootout (ksync_live_pk_map()): each kick's end - the
   last one's lasts a frame or two before the result screen, too short for
   the sample twice a second. */
static void ksync_live_pk_watch(const uint8_t *ram)
{
   const ksync_we_map *map = ksync_live.map;
   const ksync_pk_map *pm;
   unsigned pens[2], kicker, over;
   bool ended;

   /* (the map first: WE3's phase is in the scratchpad, not in `ram`) */
   if (!ksync_live.active || !map || !(pm = ksync_live_pk_map(map)) || !map->phase || !map->pens
         || !map->state || ram[map->phase] != 4)
      return;
   pens[0] = ram[map->pens];
   pens[1] = ram[map->pens + 1];
   kicker  = ksync_live_u16(ram, pm->kicker);
   over    = ram[pm->over];
   if (!ksync_live.pk_started)
   {
      /* The list only from its start (0 x 0, no kick over yet): not a
         match joined mid-shootout. */
      ksync_live.pk_started   = true;
      ksync_live.pk_ok        = pens[0] == 0 && pens[1] == 0 && over != pm->over_value;
      ksync_live.pk_kicker    = kicker;
      ksync_live.pk_prev_over = over;
      return;
   }
   /* A kick set up: another kicker - or, the first one, its kick starting
      (the word may be the one left from before the shootout). */
   if (kicker != ksync_live.pk_kicker
         || (over == pm->kicking && ksync_live.pk_prev_over != pm->kicking
            && !ksync_live.pk_count[0] && !ksync_live.pk_count[1]))
      ksync_live.pk_armed = true;
   ended = over == pm->over_value && ksync_live.pk_prev_over != pm->over_value;
   ksync_live.pk_kicker    = kicker;
   ksync_live.pk_prev_over = over;
   if (ended && ksync_live.pk_armed && ram[map->state] != WE_STATE_OVER)
      ksync_live_pk_kick(pens, ksync_live_pk_side(ram, map, kicker, pens));
}

/* The final: a goal of the kick going on whose end wasn't seen yet (the
   result came at once) still counts - a miss can't be told from a kick
   that never happened, so it stays out. */
static void ksync_live_pk_settle(const uint8_t *ram)
{
   const ksync_we_map *map = ksync_live.map;
   const ksync_pk_map *pm  = ksync_live_pk_map(map);
   unsigned pens[2], side;

   if (!pm || !ksync_live.pk_started || !ksync_live.pk_armed || !ksync_live.pk_ok)
      return;
   pens[0] = ram[map->pens];
   pens[1] = ram[map->pens + 1];
   side    = ksync_live_pk_side(ram, map, ksync_live_u16(ram, pm->kicker), pens);
   if (pens[side] == ksync_live.pk_pens[side] + 1 && pens[!side] == ksync_live.pk_pens[!side])
      ksync_live_pk_kick(pens, side);
}

/* "pk" for WE Camp: [[LOCAL's kicks], [VISITA's]], 1 goal / 0 miss. */
static int ksync_live_pk_json(char *out, size_t cap)
{
   char buf[2 * (2 * KSYNC_LIVE_PK_MAX + 2) + 16];
   size_t n;
   unsigned s, i;

   memcpy(buf, "\"pk\":[", 6);
   n = 6;
   for (s = 0; s < 2; s++)
   {
      buf[n++] = '[';
      for (i = 0; i < ksync_live.pk_count[s]; i++)
      {
         if (i)
            buf[n++] = ',';
         buf[n++] = ksync_live.pk[s][i] ? '1' : '0';
      }
      buf[n++] = ']';
      buf[n++] = s ? ']' : ',';
   }
   buf[n++] = ',';
   buf[n]   = '\0';
   return snprintf(out, cap, "%s", buf);
}

/* The match being played ended without its end - the game left it or its
   RAM stopped being a match. From the pause menu's EXIT MATCH
   (ksync_live.quit, or - map->pause_waits - the menu closed on it a moment
   before), the player who opened it left the match: the last state goes to
   WE Camp again with "quit", his pad (1-4) - the score at that moment stands
   and he loses the triple XP. Not in the first seconds after the whistle
   (KSYNC_LIVE_GRACE_FRAMES): no state was sent yet then. */
static void ksync_live_left(unsigned frame)
{
   char json[KSYNC_LIVE_JSON_LEN];
   /* Left less than KSYNC_LIVE_RESTART_FRAMES after the whistle (or before
      it), 0x0: the card waits for the next kickoff ("Aguardando o reinício" -
      ksync_live_wait_watch() sends it) - or, nothing of it at WE Camp yet
      (the first seconds, KSYNC_LIVE_GRACE_FRAMES), it never existed. */
   bool early = ksync_live.active && ksync_live.card
         && (!ksync_live.whistle || frame - ksync_live.whistle < KSYNC_LIVE_RESTART_FRAMES)
         && ksync_live.prev_score[0] == 0 && ksync_live.prev_score[1] == 0;
   bool quit = !early && ksync_live.active && ksync_live.pause_pad && ksync_live.last_json[0] == '{'
         && (ksync_live.quit || (ksync_live.exit_frame
            && frame - ksync_live.exit_frame <= KSYNC_LIVE_QUIT_FRAMES));
   int n     = quit ? snprintf(json, sizeof(json), "{\"quit\":%u,%s", ksync_live.pause_pad,
         ksync_live.last_json + 1) : 0;

   if (early && ksync_live.card_sent)
   {
      ksync_live.card_wait    = 2;
      ksync_live.wait_since   = frame;
      ksync_live.wait_sig     = 0; /* goes at the next sample */
      ksync_live.wait_team[0] = ksync_live.team[0];
      ksync_live.wait_team[1] = ksync_live.team[1];
   }
   else if (ksync_live.active)
   {
      ksync_live.card      = 0; /* interrupted (or, early, never sent): the next match is another card */
      ksync_live.card_wait = 0;
   }
   ksync_live.active     = false;
   ksync_live.pause_pad  = 0;
   ksync_live.pause_open = false;
   ksync_live.quit       = false;
   ksync_live.exit_frame = 0;
   if (n > 0 && (size_t)n < sizeof(json))
      kailleraLiveMatchExternal(json);
}

/* The engine running - from the executable name the kernel keeps or, for
   patches that renamed it, from two pieces of the engine's code - kept for
   the session once found. NULL for any other game (or WE3 without the
   scratchpad). */
static const ksync_we_map *ksync_live_map(const uint8_t *ram, const uint8_t *scratch)
{
   size_t i;

   for (i = 0; !ksync_live.map && i < sizeof(ksync_we_maps) / sizeof(ksync_we_maps[0]); i++)
   {
      const ksync_we_map *m = &ksync_we_maps[i];
      if (memcmp(ram + WE_SERIAL, m->serial, 11) == 0
            || (memcmp(ram + m->sig[0].addr, m->sig[0].bytes, 16) == 0
               && memcmp(ram + m->sig[1].addr, m->sig[1].bytes, 16) == 0))
         ksync_live.map = m;
   }
   return ksync_live.map && ksync_live.map->scratch && !scratch ? NULL : ksync_live.map;
}

/* The PS1 scratchpad from the core's memory map (pcsx_rearmed publishes it)
   - NULL if it isn't there. */
static const uint8_t *ksync_live_scratchpad(void)
{
   const rarch_memory_map_t *mmaps = &runloop_state_get_ptr()->system.mmaps;
   unsigned i;

   for (i = 0; i < mmaps->num_descriptors; i++)
   {
      const struct retro_memory_descriptor *d = &mmaps->descriptors[i].core;
      if (d->start == WE_SCRATCH && d->ptr && d->len >= WE_SCRATCH_SIZE)
         return (const uint8_t*)d->ptr + d->offset;
   }
   return NULL;
}

/* A team of the match: from the kickoff where the end resets them
   (end_resets), from the RAM (st = the RAM or the scratchpad) otherwise. */
static unsigned ksync_live_team(const uint8_t *st, const ksync_we_map *map, unsigned side)
{
   return map->end_resets ? ksync_live.team[side] : st[map->team_id + side];
}

static unsigned ksync_live_u16(const uint8_t *ram, size_t addr)
{
   return ram[addr] | (ram[addr + 1] << 8);
}

/* A byte of a map field: the RAM's or, for a WE_SCR field, the scratchpad's
   (sc - for the maps with such fields, st is the scratchpad). */
static unsigned ksync_live_b(const uint8_t *ram, const uint8_t *sc, size_t addr)
{
   if (addr & WE_SCR)
      return sc ? sc[addr & (WE_SCRATCH_SIZE - 1)] : 0;
   return ram[addr];
}

static uint32_t ksync_live_u32(const uint8_t *ram, size_t addr)
{
   return ram[addr] | (ram[addr + 1] << 8) | (ram[addr + 2] << 16) | ((uint32_t)ram[addr + 3] << 24);
}

/* A NUL-terminated (or cap-long) name of printable ASCII from the RAM (""
   otherwise), without the characters JSON would need escaped. */
static void ksync_live_name(const uint8_t *ram, size_t addr, size_t cap,
      char *out, size_t out_cap)
{
   size_t i, n = 0;

   out[0] = '\0';
   for (i = 0; i < cap && addr + i < WE_RAM_SIZE && ram[addr + i]; i++)
   {
      unsigned char c = ram[addr + i];
      if (c < 32 || c > 126)
      {
         out[0] = '\0';
         return;
      }
      if (c != '"' && c != '\\' && n + 1 < out_cap)
         out[n++] = (char)c;
   }
   out[n] = '\0';
}

/* A player of a side for WE Camp: the roster name or, when it can't be read
   (WE3's Japanese, in Shift-JIS), "#" and the shirt number - WE Camp shows
   "Número N" (nothing when the engine's numbers aren't known). */
static void ksync_live_player(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      unsigned side, unsigned idx, char *out, size_t cap)
{
   unsigned team = ksync_live_team(st, map, side);
   size_t roster = map->roster_team ? map->roster[0] + map->roster_team * team : map->roster[side];

   ksync_live_name(ram, roster + map->name_len * idx, map->name_len, out, cap);
   if (!out[0] && map->numbers && map->numbers_team && idx < map->roster_len && team < WE_TEAMS)
   {
      unsigned number = ram[map->numbers + map->numbers_team * team + idx];
      if (number >= 1 && number <= 99)
         snprintf(out, cap, "#%u", number);
   }
}

/* A team name as the select screen keeps it: 1 to cap-1 printable
   characters, no lowercase where the engine has none (anything else is
   some other screen's data). */
static bool ksync_live_plain(const char *s, size_t cap, bool mixed_case)
{
   size_t i, len = strlen(s);

   if (len < 1 || len >= cap)
      return false;
   for (i = 0; i < len && !mixed_case; i++)
      if (islower((unsigned char)s[i]))
         return false;
   return true;
}

/* A string the RAM points to at addr (0 when the pointer isn't in RAM). */
static size_t ksync_live_ptr(const uint8_t *ram, size_t addr)
{
   uint32_t ptr = ksync_live_u32(ram, addr);
   return ptr >= 0x80000000u && ptr < 0x80000000u + WE_RAM_SIZE ? ptr & 0x1FFFFF : 0;
}

/* While the team select screen is up (J.League 2001: the formation screen,
   before the kickoff): every team's name and code, kept for the match
   (which overwrites them). Taken only when the whole table reads as one -
   from team 0 on, past both teams picked now. */
static void ksync_live_capture_names(const uint8_t *ram, const uint8_t *st,
      const ksync_we_map *map)
{
   static char names[WE_TEAMS][17], codes[WE_TEAMS][4];
   unsigned id, count = 0, need = st[map->team_id];

   if (st[map->team_id + 1] > need)
      need = st[map->team_id + 1];
   for (id = 0; id < WE_TEAMS; id++)
   {
      size_t name = ksync_live_ptr(ram, map->sel_names + 4 * id);
      size_t code = !map->sel_codes ? 0
                  : map->code_ptrs ? ksync_live_ptr(ram, map->sel_codes + 4 * id)
                  : map->sel_codes - 4 * id;
      if (!name || (map->sel_codes && (!code || (!map->code_ptrs && ram[code + 3] != 0))))
         break;
      ksync_live_name(ram, name, 24, names[id], sizeof(names[id]));
      codes[id][0] = '\0';
      if (map->sel_codes)
         ksync_live_name(ram, code, 4, codes[id], sizeof(codes[id]));
      if (!ksync_live_plain(names[id], sizeof(names[id]), map->mixed_case)
            || (map->sel_codes && strlen(codes[id]) != 3))
         break;
      count++;
   }
   if (count < 8 || count <= need)
      return;
   memcpy(ksync_live.names, names, sizeof(names));
   memcpy(ksync_live.codes, codes, sizeof(codes));
   for (id = count; id < WE_TEAMS; id++)
      ksync_live.names[id][0] = ksync_live.codes[id][0] = '\0';
   ksync_live.have_names = true;
}

/* Each pad's side - pads 1-4 = Kaillera players 1-4 (kailleraSyncSlotForPort()):
   0 LOCAL, 1 VISITA, FF none. map->pads is written at the controller select's
   confirm, by line (LOCAL's first), 4 bytes each: the pad on the line (0-3 =
   1A, 2, 1B, 1C; FF none), the line's side and its partner's line. Its first
   4 bytes only look like the sides in a 1x1: Walter's 2x2 of 2026-12-10
   (1A+1B LOCAL x 2+1C VISITA) wrote 00 02 01 03 / 00 00 01 01 / 01 00 03 02,
   and 1A alone against the computer on VISITA 00 FF FF FF / 01 FF FF FF.
   The same in WE2002, WE4, WE2000 U-23 and J.League 2001 (krec_harness with
   a multitap, 2026-12-11). No table (WE3): 1P LOCAL, 2P VISITA. False: not
   that table (menus' leftovers). */
static bool ksync_pad_table_sides(const uint8_t *ram, size_t pads, uint8_t sides[4])
{
   unsigned line;

   sides[0] = sides[1] = sides[2] = sides[3] = 0xFF;
   for (line = 0; line < 4; line++)
   {
      unsigned pad  = ram[pads + line];
      unsigned side = ram[pads + 4 + line];
      if (pad == 0xFF)
         continue;
      if (pad >= 8 || side > 1)
         return false;
      if (pad < 4)
         sides[pad] = (uint8_t)side;
   }
   return true;
}

static bool ksync_live_pad_sides(const uint8_t *ram, const ksync_we_map *map, uint8_t sides[4])
{
   if (map->pads)
      return ksync_pad_table_sides(ram, map->pads, sides);
   sides[0] = 0;
   sides[1] = 1;
   sides[2] = sides[3] = 0xFF;
   return true;
}

/* Does the RAM hold a match of this engine? (Its menus, with leftovers
   there, fail one of these.) st = where team_id/period/clock/score are. */
static bool ksync_live_valid(const uint8_t *ram, const uint8_t *st,
      const ksync_we_map *map, unsigned *period, unsigned *clock)
{
   unsigned side, i, gs = map->goal_size;
   uint8_t sides[4];

   *period = st[map->period];
   *clock  = ksync_live_u16(st, map->clock);
   if (*period > 4)
      return false;
   if (!ksync_live_pad_sides(ram, map, sides))
      return false;
   for (side = 0; side < 2; side++)
   {
      const uint8_t *goals = ram + map->goals[side];
      if (st[map->team_id + side] >= WE_TEAMS || st[map->score + side] > 30)
         return false;
      for (i = 0; i < 32 && goals[gs * i + 2] != 0xFF; i++)
         if ((goals[gs * i] != 0xFF && goals[gs * i] >= map->roster_len) || goals[gs * i + 2] > 200)
            return false;
   }
   return true;
}

/* What changed since the last send: everything but the clock. */
static uint32_t ksync_live_sig(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      unsigned clock)
{
   uint32_t h = 2166136261u;
   size_t i;
#define KSYNC_LIVE_MIX(m, a, n) for (i = 0; i < (n); i++) h = (h ^ (m)[(a) + i]) * 16777619u
   KSYNC_LIVE_MIX(st, map->period, 1);
   /* The half's clock starting to run (the card leaves "Intervalo" then) and
      the referee ending the period (it goes into "Intervalo"). */
   h = (h ^ (unsigned)(ksync_live.half && clock >= ksync_live.half)) * 16777619u;
   if (map->state)
      h = (h ^ (unsigned)(ksync_live_b(ram, st, map->state) == WE_STATE_OVER)) * 16777619u;
   /* An own goal's scorer / a penalty mark (ksync_live_goal_watch()). */
   KSYNC_LIVE_MIX(ksync_live.goal_og[0], 0, 32);
   KSYNC_LIVE_MIX(ksync_live.goal_og[1], 0, 32);
   if (map->pads)
   {
      uint8_t sides[4];
      ksync_live_pad_sides(ram, map, sides);
      KSYNC_LIVE_MIX(sides, 0, 4);
   }
   h = (h ^ ksync_live_team(st, map, 0)) * 16777619u;
   h = (h ^ ksync_live_team(st, map, 1)) * 16777619u;
   KSYNC_LIVE_MIX(st, map->score, 2);
   if (map->phase)
      h = (h ^ ksync_live_b(ram, st, map->phase)) * 16777619u;
   if (map->pens)
   {
      h = (h ^ ksync_live_b(ram, st, map->pens)) * 16777619u;
      h = (h ^ ksync_live_b(ram, st, map->pens + 1)) * 16777619u;
   }
   /* A shootout kick (a miss doesn't change the score). */
   h = (h ^ (ksync_live.pk_count[0] | ksync_live.pk_count[1] << 8
         | (unsigned)ksync_live.pk_ok << 16)) * 16777619u;
   KSYNC_LIVE_MIX(ram, map->goals[0], 32 * map->goal_size);
   KSYNC_LIVE_MIX(ram, map->goals[1], 32 * map->goal_size);
   /* A card / an injury (ksync_live_events()) - not the stats, sent along. */
   h = (h ^ (ksync_live.card_count[0] | ksync_live.card_count[1] << 8
         | ksync_live.injury_count[0] << 16 | ksync_live.injury_count[1] << 24)) * 16777619u;
   h = (h ^ (ksync_live.injury_red[0] | ksync_live.injury_red[1] << 8)) * 16777619u;
#undef KSYNC_LIVE_MIX
   return h;
}

/* The match minute, as the game writes it in its goal records: 0-44 the 1st
   half, 45-89 the 2nd, 90-104 and 105-119 extra time (a half's stoppage
   time stays at its last minute). Extra time's halves are a third of the
   match's (ksync_live.half once its kickoff was seen). */
static unsigned ksync_live_minute(unsigned phase, unsigned clock)
{
   unsigned half = ksync_live.half ? ksync_live.half : 18000;
   unsigned span = phase >= 2 ? 15 : 45;
   unsigned base = phase >= 4 ? 120 : phase >= 2 ? 90 + 15 * (phase - 2) : 45 * phase;
   unsigned run;

   if (phase >= 4)
      return base;
   if (phase >= 2 && !ksync_live.extra)
      half = half / 3 ? half / 3 : 1;
   run = clock < half ? half - clock : 0;
   return base + (run ? (unsigned)(((uint64_t)span * run - 1) / half) : 0);
}

/* The Reconectar points' clock without the WE Camp login (Walter,
   2026-12-08: the list said "momento do jogo desconhecido" for two test
   accounts): the Placar ao vivo reads the game only for a logged-in player,
   so this reads just the period, clock and score (the same maps), twice a
   second. A period's length is the clock where it jumps up (its kickoff); a
   Reconectar that opens mid-half hasn't seen it - then the highest value
   seen, rounded up to a 5-minute match's half (9000 frames: the 10-minute
   match's 18000 is the usual). */
#define KSYNC_RCLOCK_HALF_STEP 9000
static struct
{
   const ksync_we_map *map;
   bool     have;        /* the last sample read a match */
   unsigned phase;       /* 0/1 the halves, 2/3 extra time, 4 the shootout */
   unsigned clock;
   unsigned state;       /* map->state (0xFF without it) */
   unsigned score[2], pens[2];
   unsigned half;        /* a half's length, from its kickoff (0 = not seen) */
   unsigned half_et;     /* an extra time half's (0 = not seen) */
   unsigned top;         /* the highest clock seen in a half */
} ksync_rclock;

static void ksync_rclock_reset(void)
{
   memset(&ksync_rclock, 0, sizeof(ksync_rclock));
}

static void ksync_rclock_sample(const uint8_t *ram, size_t size)
{
   const ksync_we_map *map = ksync_rclock.map;
   const uint8_t *st;
   unsigned period, clock, phase;
   size_t i;

   if (size != WE_RAM_SIZE)
      return;
   for (i = 0; !map && i < sizeof(ksync_we_maps) / sizeof(ksync_we_maps[0]); i++)
   {
      const ksync_we_map *m = &ksync_we_maps[i];
      if (memcmp(ram + WE_SERIAL, m->serial, 11) == 0
            || (memcmp(ram + m->sig[0].addr, m->sig[0].bytes, 16) == 0
               && memcmp(ram + m->sig[1].addr, m->sig[1].bytes, 16) == 0))
         map = ksync_rclock.map = m;
   }
   if (!map)
      return;
   st = map->scratch ? ksync_live_scratchpad() : ram;
   if (!st || !ksync_live_valid(ram, st, map, &period, &clock))
   {
      ksync_rclock.have = false;
      return;
   }
   phase = map->phase ? ksync_live_b(ram, st, map->phase) : period;
   if (phase > 4)
      phase = period;
   /* A kickoff: the clock jumps up to the period's length. */
   if (ksync_rclock.have && clock >= ksync_rclock.clock + KSYNC_LIVE_MIN_KICKOFF)
   {
      if (phase <= 1)
         ksync_rclock.half = clock;
      else if (phase <= 3)
         ksync_rclock.half_et = clock;
   }
   if (phase <= 1 && clock > ksync_rclock.top)
      ksync_rclock.top = clock;
   ksync_rclock.have     = true;
   ksync_rclock.phase    = phase;
   ksync_rclock.clock    = clock;
   ksync_rclock.state    = map->state ? ksync_live_b(ram, st, map->state) : 0xFF;
   ksync_rclock.score[0] = st[map->score];
   ksync_rclock.score[1] = st[map->score + 1];
   ksync_rclock.pens[0]  = map->pens ? ksync_live_b(ram, st, map->pens) : 0;
   ksync_rclock.pens[1]  = map->pens ? ksync_live_b(ram, st, map->pens + 1) : 0;
}

/* WE2002's scoreboard shows the teams as they're on the pitch: LOCAL first in
   the 1st half, VISITA in the 2nd (seen on the Euro 2004's "1er 44:23 3-1"
   and "2do 0:00 1-3", 2026-12-08) - the list says the score the same way. */
static unsigned char ksync_resume_swapped(const ksync_we_map *map, unsigned phase)
{
   return map && strcmp(map->serial, "SLPM_870.56") == 0 && (phase == 1 || phase == 3)
      ? RC_CLOCK_SWAPPED : 0;
}

/* The match's clock and score now (the last sample, twice a second) for a
   Reconectar point - the same period/clock/half as the state sent to WE Camp
   (ksync_live_json()), so the list can say "32' do 2º tempo"; not logged
   into WE Camp, ksync_rclock's. Nothing for another game. */
static void ksync_resume_clock(rc_point_clock_t *c)
{
   const ksync_we_map *map = ksync_live.map;

   memset(c, 0, sizeof(*c));
   if (!map || !ksync_live.active || !ksync_live.have_prev)
   {
      unsigned half;
      if (ksync_rclock.have)
      {
         half = ksync_rclock.half ? ksync_rclock.half
            : (ksync_rclock.top + KSYNC_RCLOCK_HALF_STEP - 1) / KSYNC_RCLOCK_HALF_STEP * KSYNC_RCLOCK_HALF_STEP;
         if (!half)
            half = 2 * KSYNC_RCLOCK_HALF_STEP;
         if (ksync_rclock.phase >= 2)
            half = ksync_rclock.half_et ? ksync_rclock.half_et : half / 3;
         if (half < ksync_rclock.clock)
            half = ksync_rclock.clock;
         c->kind     = RC_CLOCK_MATCH;
         c->period   = (unsigned char)ksync_rclock.phase;
         c->flags    = (ksync_rclock.state == WE_STATE_OVER ? RC_CLOCK_OVER : 0)
            | ksync_resume_swapped(ksync_rclock.map, ksync_rclock.phase);
         c->score[0] = (unsigned char)ksync_rclock.score[0];
         c->score[1] = (unsigned char)ksync_rclock.score[1];
         c->pens[0]  = (unsigned char)ksync_rclock.pens[0];
         c->pens[1]  = (unsigned char)ksync_rclock.pens[1];
         c->clock    = (unsigned short)(ksync_rclock.clock > 0xFFFF ? 0xFFFF : ksync_rclock.clock);
         c->half     = (unsigned short)(half > 0xFFFF ? 0xFFFF : half);
      }
      else if (map || ksync_rclock.map)
         c->kind = RC_CLOCK_MENU;
      return; /* else RC_CLOCK_NONE */
   }
   c->kind     = RC_CLOCK_MATCH;
   c->period   = (unsigned char)(map->phase ? ksync_live.prev_phase
         : ksync_live.extra ? ksync_live.prev_period + 2 : ksync_live.prev_period);
   c->flags    = (map->state && ksync_live.prev_state == WE_STATE_OVER ? RC_CLOCK_OVER : 0)
      | ksync_resume_swapped(map, c->period);
   c->score[0] = (unsigned char)ksync_live.prev_score[0];
   c->score[1] = (unsigned char)ksync_live.prev_score[1];
   c->pens[0]  = (unsigned char)ksync_live.pk_pens[0];
   c->pens[1]  = (unsigned char)ksync_live.pk_pens[1];
   c->clock    = (unsigned short)(ksync_live.prev_clock > 0xFFFF ? 0xFFFF : ksync_live.prev_clock);
   c->half     = (unsigned short)(ksync_live.half > 0xFFFF ? 0xFFFF : ksync_live.half);
}

static void ksync_live_add(ksync_live_event *list, unsigned *count, const uint8_t *ram, const uint8_t *st,
      const ksync_we_map *map, unsigned side, unsigned idx, unsigned minute, const char *kind)
{
   ksync_live_event *e;

   if (*count >= KSYNC_LIVE_EVENTS)
      return;
   e = &list[(*count)++];
   ksync_live_player(ram, st, map, side, idx, e->name, sizeof(e->name));
   e->minute = minute;
   e->kind   = kind;
   e->side   = (unsigned char)side;
   e->idx    = (unsigned char)idx;
}

/* The player of an injury record: its first two bytes are the player's id,
   looked up in the match's ids (map->player_ids) - with no ids, or none
   matching, {roster index, team id}. false = none of the match's players. */
static bool ksync_live_injured(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      const uint8_t *rec, unsigned *side, unsigned *idx)
{
   unsigned s, i, team0 = ksync_live_team(st, map, 0);
   unsigned id          = rec[0] | (rec[1] << 8);

   for (s = 0; s < 2 && map->player_ids; s++)
      for (i = 0; i < KSYNC_LIVE_PLAYER_IDS && i < map->roster_len; i++)
         if (ksync_live_u16(ram, map->player_ids + 2 * (s * KSYNC_LIVE_PLAYER_IDS + i)) == id)
         {
            *side = s; /* the same team on both sides: LOCAL */
            *idx  = i;
            return true;
         }
   if (rec[0] >= map->roster_len || (rec[1] != team0 && rec[1] != ksync_live_team(st, map, 1)))
      return false;
   *side = rec[1] == team0 ? 0 : 1;
   *idx  = rec[0];
   return true;
}

/* Every sample of a match: the cards and injuries that showed up since the
   last one, at this minute - the RAM only keeps each player's card (and
   which players are hurt), not when. quiet: only take them as seen. */
static void ksync_live_events(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      unsigned phase, unsigned clock, bool quiet)
{
   static const char *const card_kinds[3] = { "y", "y2", "r" };
   unsigned side, i, k, minute = ksync_live_minute(phase, clock);

   for (side = 0; side < 2 && map->cards[0]; side++)
      for (i = 0; i < map->roster_len && i < 32; i++)
      {
         /* (a red-cross injury's bit isn't a card - a player hurt and then
            booked kept no card at all when it counted as garbage below) */
         unsigned v    = ram[map->cards[side] + i] & (map->injuries ? ~(unsigned)KSYNC_CARD_HURT_OUT : ~0u);
         /* A second yellow means a first one before it. */
         unsigned want = ((v & 3) ? KSYNC_CARD_YELLOW : 0) | (v & KSYNC_CARD_SECOND) | (v & KSYNC_CARD_RED);
         unsigned add  = want & ~ksync_live.card_bits[side][i];
         if (!add || v > 7) /* other bits: not the cards (outside a match) */
            continue;
         ksync_live.card_bits[side][i] |= add;
         for (k = 0; k < 3 && !quiet; k++)
            if (add & (1u << k))
               ksync_live_add(ksync_live.cards[side], &ksync_live.card_count[side], ram, st, map,
                     side, i, minute, card_kinds[k]);
      }
   /* The injured players: the list only grows during the match (each
      record stays until the end; the game clears it at the match's load
      and after its end). Its record is {player id (2 bytes), 0, 0} for
      both crosses; a red cross (the player leaves the field) is the
      KSYNC_CARD_HURT_OUT bit in the player's card byte - read again every
      sample, so a cross that turns red later goes red too. */
   if (map->injuries)
   {
      for (i = ksync_live.injury_seen; i < KSYNC_LIVE_INJURY_RECORDS; i++)
      {
         const uint8_t *rec = ram + map->injuries + 4 * i;
         unsigned idx;
         if (rec[0] == 0xFF)
            break; /* the end of the list */
         if (quiet || !ksync_live_injured(ram, st, map, rec, &side, &idx))
            continue;
         ksync_live_add(ksync_live.injuries[side], &ksync_live.injury_count[side], ram, st, map,
               side, idx, minute, "y");
      }
      ksync_live.injury_seen = i;
      for (side = 0; side < 2 && map->cards[0]; side++)
         for (k = 0; k < ksync_live.injury_count[side]; k++)
         {
            ksync_live_event *e = &ksync_live.injuries[side][k];
            if (     e->kind[0] == 'y' && e->idx < map->roster_len
                  && (ram[map->cards[e->side] + e->idx] & KSYNC_CARD_HURT_OUT)
                  && ram[map->cards[e->side] + e->idx] <= (KSYNC_CARD_HURT_OUT | 7)) /* not garbage */
            {
               e->kind = "r";
               ksync_live.injury_red[side]++;
            }
         }
   }
}

/* The cards and injuries of one side, for ksync_live_json(). */
static int ksync_live_events_json(char *out, size_t cap, const char *field,
      const ksync_live_event *list, unsigned count)
{
   unsigned i;
   int n = snprintf(out, cap, ",\"%s\":[", field);

   for (i = 0; i < count && n > 0 && (size_t)n < cap; i++)
      n += snprintf(out + n, cap - n, "%s[\"%s\",%u,\"%s\"]", i ? "," : "",
            list[i].name, list[i].minute, list[i].kind);
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "]");
   return n;
}

/* The state for WE Camp (wg-camp's app/live.py parse_state()). v2: the
   teams' names come from the team select screen (what the players saw);
   engine = the game's executable name. */
static bool ksync_live_json(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      unsigned frame, unsigned period, unsigned clock, bool final, char *out, size_t cap)
{
   uint8_t pads[4];
   unsigned side, i, gs = map->goal_size;
   unsigned phase = map->phase ? ksync_live_b(ram, st, map->phase) : 0;
   bool shootout  = map->phase && phase == 4;
   /* Period sent: 0/1 halves, 2/3 extra time, 4 penalties - the phase itself
      (WE2002's, WE3's period); the others, extra time as seen (ksync_live.extra). */
   unsigned sent = final ? (shootout ? 4 : period)
                 : map->phase ? phase : ksync_live.extra ? period + 2 : period;
   int n;

   ksync_live_pad_sides(ram, map, pads);
   n = snprintf(out, cap, "{\"v\":2,\"engine\":\"%s\",\"content\":\"%s\",\"kickoff\":%u,"
         "\"frame\":%u,\"period\":%u,\"clock\":%u,\"half\":%u,\"final\":%d,"
         "\"pads\":[%u,%u,%u,%u],",
         map->serial, ksync_local.content, ksync_live.kickoff, frame, sent, clock,
         ksync_live.half, final ? 1 : 0, pads[0], pads[1], pads[2], pads[3]);
   /* The penalty shootout's score (LOCAL, VISITA), once it starts (WE3
      keeps the last one until the next shootout - only this match's). */
   if (map->pens && n > 0 && (size_t)n < cap && (shootout || ksync_live.so_seen))
      n += snprintf(out + n, cap - n, "\"pens\":[%u,%u],", ksync_live_b(ram, st, map->pens),
            ksync_live_b(ram, st, map->pens + 1));
   /* ... and kick by kick (ksync_live_pk_watch()), when the list is right. */
   if (map->pens && ksync_live.pk_started && ksync_live.pk_ok && n > 0 && (size_t)n < cap)
      n += ksync_live_pk_json(out + n, cap - n);
   /* The referee ended the period (map->state) - "Intervalo" only from then. */
   if (map->state && n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "\"over\":%d,",
            ksync_live_b(ram, st, map->state) == WE_STATE_OVER ? 1 : 0);
   /* The card (WE Camp's key for it, from its waiting states on) and the
      kickoff whistle's frame - the 2 minutes of KSYNC_LIVE_RESTART_FRAMES
      count from it (WE Camp applies them too when a player leaves). */
   if (ksync_live.card && n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "\"setup\":%u,", ksync_live.card);
   if (ksync_live.whistle && n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "\"whistle\":%u,", ksync_live.whistle);
   /* The match's settings in the game (extra time 1, golden goal 2,
      penalties 4 - copied at the match's load) and the penalty mode: WE Camp
      checks a knockout tie's decider was played as the championship asks. */
   if (map->settings && n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "\"settings\":%u,", ram[map->settings] & 7u);
   if (ksync_live.pk_mode && n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "\"mode\":\"pk\",");
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "\"teams\":[");

   for (side = 0; side < 2 && n > 0 && (size_t)n < cap; side++)
   {
      const uint8_t *goals = ram + map->goals[side];
      unsigned team        = ksync_live_team(st, map, side);
      bool known           = ksync_live.have_names && team < WE_TEAMS;
      const char *name     = known ? ksync_live.names[team] : "";

      /* No name read from the RAM: the game's own (map->fixed_names). */
      if (!*name && map->fixed_names && team < map->fixed_count)
         name = map->fixed_names[team];
      n += snprintf(out + n, cap - n, "%s{\"id\":%u,\"name\":\"%s\",\"code\":\"%s\","
            "\"goals\":%u,\"scorers\":[", side ? "," : "", team,
            name, known ? ksync_live.codes[team] : "", st[map->score + side]);
      for (i = 0; i < 32 && goals[gs * i + 2] != 0xFF && n > 0 && (size_t)n < cap; i++)
      {
         char scorer[20], assist[20];
         const char *kind = "";
         assist[0] = '\0';
         /* Own goal: in the list of the team it counted for, without the
            player - who touched the ball last, from the other side's roster
            (ksync_live_goal_watch()), when it was seen, goes in the assist's
            place (an older WE Camp shows it as the assist). */
         if (goals[gs * i] == 0xFF)
         {
            strlcpy(scorer, "Gol contra", sizeof(scorer));
            if (ksync_live.goal_og[side][i])
            {
               ksync_live_player(ram, st, map, !side, ksync_live.goal_og[side][i] - 1, assist, sizeof(assist));
               kind = "og";
            }
         }
         else
         {
            ksync_live_player(ram, st, map, side, goals[gs * i], scorer, sizeof(scorer));
            if (ksync_live.goal_pen[side][i])
               kind = "pen";
            if (goals[gs * i + 1] < map->roster_len)
               ksync_live_player(ram, st, map, side, goals[gs * i + 1], assist, sizeof(assist));
         }
         /* v2's 4th item: "og" (own goal, its player in the assist's place) or "pen". */
         n += snprintf(out + n, cap - n, "%s[\"%s\",%u,\"%s\"%s%s%s]", i ? "," : "",
               scorer, goals[gs * i + 2], assist, *kind ? ",\"" : "", kind, *kind ? "\"" : "");
      }
      if (n > 0 && (size_t)n < cap)
         n += snprintf(out + n, cap - n, "]");
      /* WE2002: the RESULT screen's numbers (WE Camp shows them at the
         end), the cards and the injuries. */
      if (map->stats && n > 0 && (size_t)n < cap)
      {
         const uint8_t *s = ram + map->stats + side;
         n += snprintf(out + n, cap - n, ",\"stats\":{\"shots\":%u,\"offsides\":%u,\"fouls\":%u,"
               "\"yellow\":%u,\"red\":%u,\"corners\":%u}", s[0], s[2], s[4], s[8], s[6], s[10]);
      }
      if (map->cards[0] && n > 0 && (size_t)n < cap)
         n += ksync_live_events_json(out + n, cap - n, "cards",
               ksync_live.cards[side], ksync_live.card_count[side]);
      if (map->injuries && n > 0 && (size_t)n < cap)
         n += ksync_live_events_json(out + n, cap - n, "injuries",
               ksync_live.injuries[side], ksync_live.injury_count[side]);
      if (n > 0 && (size_t)n < cap)
         n += snprintf(out + n, cap - n, "}");
   }
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "]}");
   return n > 0 && (size_t)n < cap;
}

/* Twice a second during a Kaillera match (frame = the lockstep frame, the
   same on every PC): kickoff, goals, period changes and the end go to the
   DLL (kailleraLiveMatch(), which sends them to WE Camp), plus a state
   every 15 s for the card's clock. */
/* A pad on each side (the players picked the sides and teams) - the game's
   DEMO (CPU x CPU, left alone at the title screen) has none, nor does a
   match against the computer. Engines without the table: always. */
static bool ksync_live_sides(const uint8_t *ram, const ksync_we_map *map)
{
   bool local = false, visita = false;
   uint8_t sides[4];
   unsigned i;

   if (!map->pads)
      return true;
   if (!ksync_live_pad_sides(ram, map, sides))
      return false;
   for (i = 0; i < 4; i++)
   {
      local  |= sides[i] == 0;
      visita |= sides[i] == 1;
   }
   return local && visita;
}

/* WE3 has no controller table: its Exhibition menu decides who plays and 1P
   is always the left team (found with the krec_harness, 2026-12-09). Both
   cursors stay in the scratchpad: the MODE SELECT one (0 = EXHIBITION
   MODE) and the Exhibition one - 0 1P vs CPU, 1 1P vs 2P, 2 1-2P vs CPU
   (both on the left), 3 1P-CPU vs CPU, 4 CPU vs CPU (the title's DEMO sets
   it too). Read only inside a match (map->in_match 1, or 4 for a moment as
   the match loads - it's 2 while the game boots, when the cursor is still
   0) and not in the DEMO. */
#define WE3_MODE_SELECT  (WE_SCR | 0x2E1)
#define WE3_EXHIBITION   (WE_SCR | 0x2E2)

static bool ksync_we3_sides(const uint8_t *ram, const uint8_t *sc, const ksync_we_map *map,
      uint8_t sides[4])
{
   static const uint8_t by_mode[4][2] = { { 0, 0xFF }, { 0, 1 }, { 0, 0 }, { 0, 0xFF } };
   unsigned mode, in_match;

   if (!map->scratch || !sc || !map->in_match)
      return false;
   in_match = ksync_live_b(ram, sc, map->in_match);
   if ((in_match != 1 && in_match != 4)
         || (map->demo && ram[map->demo] == map->demo_value)
         || ksync_live_b(ram, sc, WE3_MODE_SELECT) != 0
         || (mode = ksync_live_b(ram, sc, WE3_EXHIBITION)) > 3)
      return false;
   sides[0] = by_mode[mode][0];
   sides[1] = by_mode[mode][1];
   sides[2] = sides[3] = 0xFF;
   return true;
}

/* Games the Placar ao vivo doesn't read (no ksync_we_maps entry), for the
   overlay only: the controller select's table (ksync_pad_table_sides()'s
   format), the team ids (a sanity check: < WE_TEAMS in a match) and the
   phase (0/1 halves, 2/3 extra time, 4 the shootout). */
typedef struct
{
   const char *serial;
   size_t      pads;
   size_t      team_id;
   size_t      phase;
} ksync_side_map;

static const ksync_side_map ksync_side_maps[] = {
   /* J.League Jikkyou Winning Eleven 2000 2nd - JWE2001's engine a year
      earlier: its table, phase and clock 0x348 lower, the team ids (period
      right after them) 0x330 (krec_harness, a 1x1 to the 2nd half,
      2026-12-15). */
   { "SLPM_866.68", 0x70FDD, 0x70C6C, 0x70E10 },
};

/* The side map of the game in the RAM (by its executable's name), NULL if
   none. */
static const ksync_side_map *ksync_side_map_of(const uint8_t *ram)
{
   size_t i;
   for (i = 0; i < sizeof(ksync_side_maps) / sizeof(ksync_side_maps[0]); i++)
      if (memcmp(ram + WE_SERIAL, ksync_side_maps[i].serial, 11) == 0)
         return &ksync_side_maps[i];
   return NULL;
}

/* The teams change ends at half time (and again in extra time): in the 2nd
   half (phase 1) and extra time's 2nd half (3) LOCAL plays on the right and
   the game's scoreboard shows VISITA first - seen in WE2002 (ProfOneTwo x
   luiz, 2026-12-14), WE4, WE3, WE2000 U-23, J.League 2001 and J.League 2000
   2nd (krec_harness, 2026-12-15). The overlay follows the pitch: each
   player's side flips, however many a side (1x1, 2x1, 3x1, 2x2). */
static void ksync_sides_by_phase(uint8_t sides[4], unsigned phase)
{
   unsigned i;
   if (phase != 1 && phase != 3)
      return;
   for (i = 0; i < 4; i++)
      if (sides[i] <= 1)
         sides[i] ^= 1;
}

/* A pad on each side (not the menus, nor the DEMO - ksync_live_sides()). */
static bool ksync_sides_both(const uint8_t sides[4])
{
   bool local = false, visita = false;
   unsigned i;
   for (i = 0; i < 4; i++)
   {
      local  |= sides[i] == 0;
      visita |= sides[i] == 1;
   }
   return local && visita;
}

/* See kaillera_sync.h. The engine's table read straight from the RAM: the
   broadcaster plays a Watch Live replay, where the rest of this file sleeps
   (no RAM digests, no Placar ao vivo). The table is read by line, as the
   Placar ao vivo does (ksync_live_pad_sides()): its first bytes are the pad
   on each line, which only look like the sides in a 1x1 (pads 1 and 2
   swapped at the controller select: 01 00 instead of 00 01, krec_harness
   2026-12-09) - a 2x2 put 1B on the right (2026-12-11). */
bool kailleraSyncPadSides(uint8_t sides[4])
{
   struct retro_core_t *core = &runloop_state_get_ptr()->current_core;
   const ksync_we_map *map;
   const ksync_side_map *lite;
   const uint8_t *ram, *sc, *st;
   unsigned period, clock, phase;
   size_t size;

   if (!core->retro_get_memory_data || !core->retro_get_memory_size)
      return false;
   ram  = (const uint8_t*)core->retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   size = core->retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
   if (!ram || size < 0x200000)
      return false;
   sc = ksync_live_scratchpad();
   if (!(map = ksync_live_map(ram, sc)))
   {
      if (!(lite = ksync_side_map_of(ram))
            || !ksync_pad_table_sides(ram, lite->pads, sides) || !ksync_sides_both(sides))
         return false;
      /* in a match (menus' leftovers: as picked) */
      if (ram[lite->team_id] < WE_TEAMS && ram[lite->team_id + 1] < WE_TEAMS
            && (phase = ram[lite->phase]) <= 4)
         ksync_sides_by_phase(sides, phase);
      return true;
   }
   if (!map->pads)
   {
      if (!ksync_we3_sides(ram, sc, map, sides))
         return false;
   }
   else if (!ksync_live_pad_sides(ram, map, sides) || !ksync_sides_both(sides))
      return false;

   /* Phase as the Reconectar's clock reads it (ksync_resume_clock()); no
      match in the RAM (menus): as picked. */
   st = map->scratch ? sc : ram;
   if (st && ksync_live_valid(ram, st, map, &period, &clock))
   {
      phase = map->phase ? ksync_live_b(ram, st, map->phase) : period;
      if (phase > 4)
         phase = period;
      ksync_sides_by_phase(sides, phase);
   }
   return true;
}

/* A card opens: waiting for its kickoff, the host's savestate wanted for it
   (the broadcaster starts from there - kailleraSyncCheckpointWanted()). */
static void ksync_live_card_open(unsigned frame, unsigned wait)
{
   ksync_live.card       = frame;
   ksync_live.card_wait  = wait;
   ksync_live.card_sent  = false;
   ksync_live.wait_since = frame;
   ksync_live.wait_sig   = 0;
   ksync_live.checkpoint = frame;
}

static void ksync_live_start(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      unsigned kickoff, unsigned half)
{
   ksync_live.repeat_wait = false; /* (a match against the CPU too) */
   /* Only a match the players set up: the DEMO isn't sent. */
   if (!ksync_live_sides(ram, map))
   {
      ksync_live.active = false;
      ksync_live.armed  = 0;
      return;
   }
   /* WE3 has no such table, but marks its DEMO. */
   if (map->demo && ram[map->demo] == map->demo_value)
   {
      ksync_live.active = false;
      ksync_live.armed  = 0;
      return;
   }
   ksync_live.active       = true;
   ksync_live.so_seen      = false;
   ksync_live.pk_mode      = map->phase && map->state && ksync_live_b(ram, st, map->phase) == 4;
   ksync_live.pk_started   = false;
   ksync_live.pk_armed     = false;
   ksync_live.pk_ok        = false;
   ksync_live.pk_count[0]  = ksync_live.pk_count[1] = 0;
   ksync_live.pk_pens[0]   = ksync_live.pk_pens[1]  = 0;
   ksync_live.run_phase    = 0;
   ksync_live.drop_frame   = 0;
   ksync_live.kickoff      = kickoff;
   ksync_live.half         = half;
   ksync_live.armed        = 0;
   ksync_live.over_since   = 0;
   ksync_live.extra        = false;
   ksync_live.team[0]      = st[map->team_id];
   ksync_live.team[1]      = st[map->team_id + 1];
   ksync_live.last_json[0] = '\0';
   /* This match's score from here (a new kickoff isn't a score going down). */
   ksync_live.prev_score[0] = st[map->score];
   ksync_live.prev_score[1] = st[map->score + 1];
   ksync_live.et_goals      = st[map->score] + st[map->score + 1];
   ksync_live.gg_clock      = 0;
   ksync_live.decided       = false;
   ksync_live.so_since      = 0;
   ksync_live.whistle       = 0;
   memset(ksync_live.card_bits, 0, sizeof(ksync_live.card_bits));
   ksync_live.card_count[0]   = ksync_live.card_count[1]   = 0;
   ksync_live.injury_count[0] = ksync_live.injury_count[1] = 0;
   ksync_live.injury_red[0]   = ksync_live.injury_red[1]   = 0;
   ksync_live.injury_seen     = 0;
   ksync_live.pause_pad       = 0;
   ksync_live.pause_open      = false;
   ksync_live.quit            = false;
   ksync_live.exit_frame      = 0;
   /* The card: the one waiting for this kickoff (settings screen, Repeat, a
      restart) or a new one from here - not for a match joined midway. */
   if (kickoff && !ksync_live.card)
      ksync_live_card_open(kickoff, 0);
   ksync_live.card_wait       = 0;
   /* A kickoff: the cards and injuries the game still has then (a restarted
      match) are from before it - only a match joined midway lists them. */
   if (kickoff && (map->cards[0] || map->injuries))
      ksync_live_events(ram, st, map, 0, 0, true);
}

/* A waiting card's state: the teams picked, no score yet - "waiting" 1
   before its first kickoff, 2 after a restart. extra: more fields first
   ("\"cancel\":1,"). */
static bool ksync_live_wait_json(const uint8_t *ram, const ksync_we_map *map, unsigned frame,
      const char *extra, char *out, size_t cap)
{
   uint8_t pads[4];
   unsigned side;
   int n;

   ksync_live_pad_sides(ram, map, pads);
   n = snprintf(out, cap, "{\"v\":2,\"engine\":\"%s\",\"content\":\"%s\",%s\"setup\":%u,\"waiting\":%u,"
         "\"kickoff\":0,\"frame\":%u,\"period\":0,\"clock\":0,\"half\":%u,\"final\":0,"
         "\"pads\":[%u,%u,%u,%u],\"teams\":[",
         map->serial, ksync_local.content, extra, ksync_live.card, ksync_live.card_wait, frame,
         ksync_live.half ? ksync_live.half : 18000, pads[0], pads[1], pads[2], pads[3]);

   for (side = 0; side < 2 && n > 0 && (size_t)n < cap; side++)
   {
      unsigned team    = ksync_live.wait_team[side];
      bool known       = ksync_live.have_names && team < WE_TEAMS;
      const char *name = known ? ksync_live.names[team] : "";
      if (!*name && map->fixed_names && team < map->fixed_count)
         name = map->fixed_names[team];
      n += snprintf(out + n, cap - n, "%s{\"id\":%u,\"name\":\"%s\",\"code\":\"%s\",\"goals\":0,\"scorers\":[]}",
            side ? "," : "", team, name, known ? ksync_live.codes[team] : "");
   }
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - n, "]}");
   return n > 0 && (size_t)n < cap;
}

/* The match settings screen is up (map->setup_screen). */
static bool ksync_live_setup_screen(const uint8_t *ram, const ksync_we_map *map, unsigned menu)
{
   if (!map->setup_screen || (map->menu && menu != map->menu_front))
      return false;
   return map->setup_value > 0xFF ? ksync_live_u32(ram, map->setup_screen) == map->setup_value
                                  : ram[map->setup_screen] == map->setup_value;
}

/* map->repeat_on_arm (WE3): the clock set for a kickoff with no card open -
   the RESULT menu's "continue" (it restarts the match at once) - opens the
   rematch's card, as the Repeat does elsewhere. */
static void ksync_live_arm_card(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      unsigned frame)
{
   if (!map->repeat_on_arm || ksync_live.card || ksync_live_dropped || !ksync_live_sides(ram, map)
         || st[map->team_id] >= WE_TEAMS || st[map->team_id + 1] >= WE_TEAMS)
      return;
   ksync_live_card_open(frame, 1);
   ksync_live.wait_team[0] = st[map->team_id];
   ksync_live.wait_team[1] = st[map->team_id + 1];
}

/* Every sample out of a match: the card before its kickoff. It opens on the
   settings screen or the Repeat (map->menu) with the teams picked and a pad
   on each side (after a Repeat, as soon as there is one: a match against
   the CPU before it) - a match left early waits too (ksync_live_left()) - and goes
   to WE Camp as "waiting" on a change of teams/pads and every 15 s, wherever
   the players go meanwhile (back to the team select to change kits or teams:
   the same card), until the kickoff (ksync_live_start()), a player leaving
   the Kaillera game or KSYNC_LIVE_WAIT_FRAMES. */
static void ksync_live_wait_watch(const uint8_t *ram, const uint8_t *st, const ksync_we_map *map,
      unsigned frame)
{
   char json[KSYNC_LIVE_JSON_LEN];
   unsigned menu = map->menu ? ram[map->menu] : 0;
   bool picked   = st[map->team_id] < WE_TEAMS && st[map->team_id + 1] < WE_TEAMS && ksync_live_sides(ram, map);
   bool setup    = ksync_live_setup_screen(ram, map, menu);
   bool repeat   = map->menu && ksync_live.prev_menu == map->menu_repeat && menu == map->menu_prematch;
   uint32_t sig;

   if (map->menu)
   {
      if (repeat)
         ksync_live.repeat_wait = true;
      else if (menu != map->menu_prematch)
         ksync_live.repeat_wait = false;
      ksync_live.prev_menu = menu;
   }
   if (ksync_live_dropped)
   {
      ksync_live.card_wait = 0; /* (the PC of who left says so: the DLL's "left") */
      if (!ksync_live.active)
         ksync_live.card = 0;
      return;
   }
   /* The settings screen or a Repeat with a match still going: it ended
      without its end being seen - left. */
   if ((setup || repeat) && ksync_live.active)
      ksync_live_left(frame);
   if (ksync_live.active)
      return;
   if ((setup || repeat || ksync_live.repeat_wait) && picked && !ksync_live.card)
   {
      ksync_live.repeat_wait = false;
      ksync_live_card_open(frame, 1);
      ksync_live.wait_team[0] = st[map->team_id];
      ksync_live.wait_team[1] = st[map->team_id + 1];
   }
   if (!ksync_live.card_wait)
      return;
   /* The teams while waiting: from the settings screen and the pre-match
      menu on (the team select's cursor goes through all of them). */
   if (picked && (setup || (map->menu && menu == map->menu_prematch)))
   {
      ksync_live.wait_team[0] = st[map->team_id];
      ksync_live.wait_team[1] = st[map->team_id + 1];
   }
   if (frame - ksync_live.wait_since >= KSYNC_LIVE_WAIT_FRAMES)
   {
      if (ksync_live.card_sent && ksync_live_wait_json(ram, map, frame, "\"cancel\":1,", json, sizeof(json)))
         kailleraLiveMatchExternal(json);
      ksync_live.card      = 0;
      ksync_live.card_wait = 0;
      return;
   }
   sig = ksync_live.wait_team[0] | ksync_live.wait_team[1] << 8 | ksync_live.card_wait << 16;
   if (map->pads)
   {
      uint8_t sides[4];
      ksync_live_pad_sides(ram, map, sides);
      sig ^= ksync_live_u32(sides, 0) * 16777619u;
   }
   if (ksync_live.card_sent && sig == ksync_live.wait_sig
         && frame - ksync_live.wait_sent < KSYNC_LIVE_HEARTBEAT_FRAMES)
      return;
   if (ksync_live_wait_json(ram, map, frame, "", json, sizeof(json)))
   {
      ksync_live.wait_sig  = sig;
      ksync_live.wait_sent = frame;
      ksync_live.card_sent = true;
      kailleraLiveMatchExternal(json);
   }
}

static void ksync_live_sample(const uint8_t *ram, size_t size, const uint8_t *scratch,
      unsigned frame)
{
   char json[KSYNC_LIVE_JSON_LEN];
   const ksync_we_map *map = size == WE_RAM_SIZE ? ksync_live_map(ram, scratch) : NULL;
   const uint8_t *st       = map && map->scratch ? scratch : ram;
   unsigned period, clock, in_play, in_match, phase, state, set;
   bool final = false, final_before = false, time_up, golden;
   uint32_t sig;

   if (map && !ksync_live.active)
      ksync_live_capture_names(ram, st, map);
   /* The card before its kickoff - the RAM isn't a match's then. */
   if (map)
      ksync_live_wait_watch(ram, st, map, frame);
   if (!map || !ksync_live_valid(ram, st, map, &period, &clock))
   {
      ksync_live_left(frame);
      ksync_live.have_prev = false;
      return;
   }
   /* EXIT MATCH's "Yes" (ksync_live_pause_watch()): the match ends here -
      J.League 2001 doesn't change anything else of it when it is left. */
   if (ksync_live.active && ksync_live.quit)
      ksync_live_left(frame);
   in_play  = map->in_play ? ram[map->in_play] : 1;
   in_match = map->in_match ? ksync_live_b(ram, st, map->in_match) : 1;
   phase    = map->phase ? ksync_live_b(ram, st, map->phase) : 0;
   state    = map->state ? ksync_live_b(ram, st, map->state) : 0xFF;
   if (ksync_live.have_prev)
   {
      /* Kickoff of the 1st half: the clock jumps up to the half's length
         (from 0, or - WE4, after a match left from the pause menu - from
         where it went on counting down in the menus). WE3 sets it at the
         formation screen - its kickoff is when it starts running. */
      if (period == 0 && clock >= KSYNC_LIVE_MIN_KICKOFF
            && clock >= ksync_live.prev_clock + KSYNC_LIVE_MIN_KICKOFF)
      {
         /* Extra time: right after the 2nd half (period 1, clock 0) of the
            match being played, WE2002 starts it as a new 1st half (period 0,
            a shorter clock) with the score kept - the same match, sent as
            periods 2 and 3. Its phase is 2 by then: a sample may land on the
            period already back to 0 with the clock still at 0. */
         if (ksync_live.active && ((ksync_live.prev_period == 1 && ksync_live.prev_clock == 0)
               || (map->phase && (phase == 2 || phase == 3))))
         {
            ksync_live.extra = true;
            ksync_live.half  = clock;
         }
         else if (map->kick_on_run)
         {
            ksync_live.active = false;
            ksync_live.armed  = clock;
            ksync_live_arm_card(ram, st, map, frame);
         }
         else
            ksync_live_start(ram, st, map, frame, clock);
      }
      /* The penalty mode's Repeat (pk_mode): the shootout starts over - its
         state back from the referee's end, the score at 0, the clock (set
         when the first one began) not moving: a new match, another card.
         (Checked in the harness on WE2002, the Repeat of the menu after it.) */
      else if (!ksync_live.active && map->phase && map->state && phase == 4 && ksync_live.prev_phase == 4
            && ksync_live.prev_state == WE_STATE_OVER && state != WE_STATE_OVER
            && ksync_live_b(ram, st, map->pens) == 0 && ksync_live_b(ram, st, map->pens + 1) == 0)
         ksync_live_start(ram, st, map, frame, clock >= KSYNC_LIVE_MIN_KICKOFF ? clock : 18000);
      /* WE3: a match's formation (map->in_match going to 1) sets the clock -
         which may not jump much: after a match left from the pause menu it
         went on counting down in the menus. */
      else if (map->kick_on_run && map->in_match && in_match && !ksync_live.prev_in_match
            && period == 0 && clock >= KSYNC_LIVE_MIN_KICKOFF)
      {
         ksync_live.active = false;
         ksync_live.armed  = clock;
         ksync_live_arm_card(ram, st, map, frame);
      }
      else if (ksync_live.armed && period == 0 && clock < ksync_live.prev_clock)
         ksync_live_start(ram, st, map, frame, ksync_live.armed);
      /* Joined mid-match (retry-connect): the clock is already running. Only
         right after the go-live - the team select screen has a counter
         going down too (a phantom match before "Start match"). */
      else if (!ksync_live.active && ksync_live_joinable && clock > 0 && clock < ksync_live.prev_clock
            && in_play && in_match)
      {
         ksync_live_joinable = false;
         ksync_live_start(ram, st, map, 0, 18000);
         ksync_live.whistle = frame; /* the ball already rolls */
      }
      else if (ksync_live.active && map->in_play)
      {
         /* WE4: the ball stops at half time and at the end (the referee's
            state, below) - without it, they left from the pause menu, in
            any period (the state stays "in play"). The whistle may come a
            moment after the ball stops: KSYNC_LIVE_LEFT_FRAMES to see it. */
         if (map->state)
         {
            if (ksync_live.prev_in_play && !in_play && state != WE_STATE_OVER)
               ksync_live.drop_frame = frame;
         }
         /* (Without the state: the ball stopping after the 2nd half with
            the clock at 0 - the end; with the clock running - left.) */
         else if (ksync_live.prev_in_play && !in_play && period == 1)
         {
            if (clock == 0)
               final = true;
            else
               ksync_live_left(frame);
         }
      }
      /* WE2002, WE3: after the 2nd half the period goes back to 0, clock at
         0. WE3 resets the score with it - the end is the sample before (its
         "continue": the period may come from extra time or the shootout). */
      else if (ksync_live.active && period == 0 && clock == 0 && (ksync_live.prev_period == 1
            || (map->end_resets && ksync_live.prev_period >= 1)))
      {
         /* WE2002: the period also goes back to 0 when a tied match goes to
            extra time (phase 2, already set) or to the penalty shootout
            (phase 4) - the end comes after them. */
         if (map->phase && !map->end_resets && (phase == 2 || phase == 4))
         {
            /* extra time / shootout: not the end yet */
         }
         else if (!map->end_resets)
            final = true;
         else if (ksync_live.prev_clock == 0 && ksync_live.last_json[0])
            final_before = true;
         else
            ksync_live.active = false;
      }
      if (ksync_live.drop_frame && (in_play || state == WE_STATE_OVER))
         ksync_live.drop_frame = 0;
      else if (ksync_live.drop_frame && frame - ksync_live.drop_frame >= KSYNC_LIVE_LEFT_FRAMES)
      {
         ksync_live.drop_frame = 0;
         ksync_live_left(frame); /* left the match */
      }
      /* WE3's extra time: periods 2 and 3, a third of the half - the card's
         "half" (its clock starting to run) follows it (and the cards'
         minute: ksync_live_minute()). */
      if (ksync_live.active && period >= 2 && period <= 3
            && clock >= ksync_live.prev_clock + KSYNC_LIVE_MIN_KICKOFF)
      {
         ksync_live.half  = clock;
         ksync_live.extra = true;
      }
   }
   /* The referee ended the period (map->state). The 2nd half or extra time
      with a winner, a golden goal (extra time's clock still running) or the
      decided shootout - the end; tied, extra time or the shootout follow
      (the phase goes up) or it's a draw: the settings say which, at the
      whistle (extra time after the 2nd half, the shootout after either -
      neither on = a draw, sent at once, so players closing the game right
      after the whistle don't leave it "abandoned"); an engine without them
      sees nothing follow for KSYNC_LIVE_DRAW_FRAMES.
      Every engine also shows the state between the halves with the next
      period already set (its clock at 0, or set for a few frames - WE2002
      for 1-2 frames, a sample landing there was a false end at half time):
      a period's end has its clock run to 0 in that period, a golden goal
      the clock run (below the half's) with the setting on - without
      settings in RAM: in either half of extra time. */
   if (ksync_live.active && clock > 0)
      ksync_live.run_phase = phase + 1;
   set     = map->settings ? ram[map->settings] : 0;
   time_up = (phase == 1 || phase == 3) && clock == 0 && ksync_live.run_phase == phase + 1;
   golden  = (phase == 2 || phase == 3) && clock > 0 && clock < ksync_live.half
         && (!map->settings || (set & WE_SET_GOLDEN));
   if (ksync_live.active && map->state && map->phase && !final && !final_before
         && state == WE_STATE_OVER)
   {
      if (phase == 4)
      {
         if (ksync_live_b(ram, st, map->pens) != ksync_live_b(ram, st, map->pens + 1))
            final = true;
      }
      else
      {
         if (time_up || golden)
         {
            if (st[map->score] != st[map->score + 1])
               final = true;
            else if (map->settings)
            {
               if (!((phase == 1 && (set & WE_SET_EXTRA)) || (set & WE_SET_PENS)))
                  final = true; /* a draw: neither extra time nor the shootout */
            }
            else if (!ksync_live.over_frame)
               ksync_live.over_frame = frame;
            else if (frame - ksync_live.over_frame >= KSYNC_LIVE_DRAW_FRAMES)
               final = true;
         }
      }
   }
   else
      ksync_live.over_frame = 0;
   /* Extra time: a goal after which the clock never runs again is a golden
      goal (the game shows the result and goes back to the menus). */
   if (ksync_live.active && map->phase && (phase == 2 || phase == 3))
   {
      unsigned goals = st[map->score] + st[map->score + 1];
      if (goals > ksync_live.et_goals)
         ksync_live.gg_clock = clock + 1;
      else if (ksync_live.gg_clock && clock + 1 != ksync_live.gg_clock)
         ksync_live.gg_clock = 0; /* the match went on */
      ksync_live.et_goals = goals;
   }
   else if (ksync_live.active)
   {
      ksync_live.et_goals = st[map->score] + st[map->score + 1];
      ksync_live.gg_clock = 0;
   }
   if (ksync_live.active && map->phase && phase == 4)
      ksync_live.so_seen = true;
   /* The game left the match - back to the menus (other teams), "restart"
      (WE2002's phase goes back to 0 with the same teams, then the score) or
      any score going down: a decided shootout (its state byte doesn't
      always go to FF) or a golden goal ends like that - the end is the
      sample before, with the match's teams and score; otherwise the match
      was left, and a reset score is never sent. WE3 keeps the kickoff's
      teams and resets the score at its end (end_resets) - it says when the
      players left the match (map->in_match). */
   if (ksync_live.active && !final && !final_before && ksync_live.have_prev
         && ((!map->end_resets
               && (st[map->team_id] != ksync_live.team[0] || st[map->team_id + 1] != ksync_live.team[1]
                  || st[map->score] < ksync_live.prev_score[0] || st[map->score + 1] < ksync_live.prev_score[1]
                  || (ksync_live.decided && map->phase && phase < ksync_live.prev_phase)))
            || (map->in_match && ksync_live.prev_in_match && !in_match)))
   {
      if (ksync_live.decided && ksync_live.last_json[0])
         final_before = true;
      else
         ksync_live_left(frame); /* left - from the pause menu's EXIT MATCH? */
   }
   ksync_live.decided = map->phase
         && ((phase == 4 && ksync_live_b(ram, st, map->pens) != ksync_live_b(ram, st, map->pens + 1))
            || ((phase == 2 || phase == 3) && ksync_live.gg_clock > 1 /* clock running */
               && (!map->settings || (set & WE_SET_GOLDEN))
               && st[map->score] != st[map->score + 1])
            || (map->state && state == WE_STATE_OVER && (phase == 4 || time_up || golden)));
   ksync_live.prev_phase    = phase;
   ksync_live.prev_score[0] = st[map->score];
   ksync_live.prev_score[1] = st[map->score + 1];
   /* WE2002 penalty shootout: over when its state byte (map->kicker: 9 while
      the kicks go on, 11/13 for ~6 s after a miss) goes to FF or, the score
      decided, stays at a miss's value for KSYNC_LIVE_SHOOTOUT_IDLE frames
      (the last kick missed - the game shows the result). */
   if (ksync_live.active && !final_before && map->kicker && map->phase && phase == 4)
   {
      unsigned pens0 = ksync_live_b(ram, st, map->pens), pens1 = ksync_live_b(ram, st, map->pens + 1);
      unsigned kick  = ksync_live_b(ram, st, map->kicker);
      uint32_t so    = (uint32_t)pens0 | pens1 << 8 | (uint32_t)kick << 16;
      if (so != ksync_live.so_state || !ksync_live.so_since)
      {
         ksync_live.so_state = so;
         ksync_live.so_since = frame;
      }
      if (pens0 != pens1 && (kick == 0xFF
            || (kick != 0 && kick != 9 && frame - ksync_live.so_since >= KSYNC_LIVE_SHOOTOUT_IDLE)))
         final = true;
   }
   /* WE3 without its state byte: the 2nd half's clock and added time at 0
      for 10 s - the end (the game may still add a little after the first
      0; the period only goes back to 0 when the players leave the menu
      after the result). */
   if (ksync_live.active && map->extra && !map->state && !final && !final_before)
   {
      if (period == 1 && clock == 0 && ksync_live_u16(st, map->extra) == 0)
      {
         if (!ksync_live.over_since)
            ksync_live.over_since = frame;
         else if (frame - ksync_live.over_since >= KSYNC_LIVE_OVER_FRAMES)
            final = true;
      }
      else
         ksync_live.over_since = 0;
   }
   ksync_live.have_prev     = true;
   ksync_live.prev_period   = period;
   ksync_live.prev_clock    = clock;
   ksync_live.prev_in_play  = in_play;
   ksync_live.prev_in_match = in_match;
   ksync_live.prev_state    = state;
   if (!ksync_live.active)
      return;
   if (map->cards[0] || map->injuries)
      ksync_live_events(ram, st, map, phase, clock, false);
   /* The first seconds after the kickoff whistle: nothing goes yet - the
      players may still leave the match (wrong kits...) and start it again
      without it counting (no card, no interrupted match). From the whistle
      itself (the state going to "ball in play" - WE2002 ~14 s after the
      clock is set, the teams walking in; WE3 ~5 s); without the state: from
      the clock set. */
   if (map->state && !ksync_live.whistle && state == 1)
      ksync_live.whistle = frame;
   /* The penalty mode has no ball in play: its shootout is under way from
      the kickers' screen (the clock set) on. */
   if (ksync_live.pk_mode && !ksync_live.whistle)
      ksync_live.whistle = ksync_live.kickoff ? ksync_live.kickoff : frame;
   if (!final && !final_before && (map->state
         ? (!ksync_live.whistle || frame - ksync_live.whistle < KSYNC_LIVE_GRACE_FRAMES)
         : (ksync_live.kickoff && frame - ksync_live.kickoff < KSYNC_LIVE_GRACE_FRAMES)))
      return;

   if (final_before)
   {
      char *f = strstr(ksync_live.last_json, "\"final\":0");
      ksync_live.active    = false;
      ksync_live.card      = 0; /* the next match is another card */
      ksync_live.card_wait = 0;
      if (f)
      {
         f[8] = '1';
         kailleraLiveMatchExternal(ksync_live.last_json);
      }
      return;
   }
   /* The sample before the end: WE3's, and WE2002's extra time and shootout
      (a golden goal / the shootout left from the result screen - other teams). */
   if ((map->end_resets || map->phase)
         && !ksync_live_json(ram, st, map, frame, period, clock, false,
            ksync_live.last_json, sizeof(ksync_live.last_json)))
      ksync_live.last_json[0] = '\0';
   sig = ksync_live_sig(ram, st, map, clock);
   if (!final && sig == ksync_live.sent_sig
         && frame - ksync_live.sent_frame < KSYNC_LIVE_HEARTBEAT_FRAMES)
      return;
   ksync_live.sent_sig   = sig;
   ksync_live.sent_frame = frame;
   if (final)
   {
      ksync_live_pk_settle(ram);
      /* The score stays; WE2002's period went back to 0. */
      ksync_live.active = false;
      period            = 1;
      clock             = 0;
   }
   if (ksync_live_json(ram, st, map, frame, period, clock, final, json, sizeof(json)))
   {
      kailleraLiveMatchExternal(json);
      ksync_live.card_sent = true;
   }
   if (final)
   {
      ksync_live.card      = 0; /* the next match is another card */
      ksync_live.card_wait = 0;
   }
}

/* The card a savestate is wanted for - the broadcaster starts the match's
   YouTube live from it instead of fast-forwarding the whole session (0 =
   none; asked once). kaillera.c takes it at the top of the next frame, where
   "Ir direto para o Ao Vivo!" takes its states, and hands it to the DLL,
   which uploads it only from the PC sending the Stream ao vivo. */
unsigned kailleraSyncCheckpointWanted(void)
{
   unsigned card         = ksync_live.checkpoint;
   ksync_live.checkpoint = 0;
   return card;
}

/* See kaillera_sync.h. A renumbering still pending is latched after this
   frame (kailleraSyncAfterFrame()), making it frame 1. */
unsigned kailleraSyncLiveFrameOf(unsigned core_frame)
{
   bool pending;
   KSYNC_LOCK();
   pending = ksync_renumber_pending;
   KSYNC_UNLOCK();
   return pending ? 1 : core_frame - ksync_frame_base;
}

/* A player left the Kaillera game (the DLL's drop callback). */
void kailleraSyncPlayerDropped(const char *nick)
{
   ksync_live_dropped = true;
   KSYNC_LOCK();
   if (!ksync_player_left)
      strlcpy(ksync_player_left_nick, nick ? nick : "", sizeof(ksync_player_left_nick));
   ksync_player_left = true;
   KSYNC_UNLOCK();
}

/* See ksync_player_left. Main thread. */
static void ksync_player_left_save(void)
{
   char nick[sizeof(ksync_player_left_nick)];
   char marks[64] = "";
   int  i;

   ksync_player_left_saved = true;
   if (!ksync_digest_enabled)
      return; /* a Reconectar's replay, not live yet: no point of its own */
   KSYNC_LOCK();
   strlcpy(nick, ksync_player_left_nick[0] ? ksync_player_left_nick : "Um jogador", sizeof(nick));
   KSYNC_UNLOCK();
   ksync_resume_point_save();
   for (i = 0; i < 3; i++)
      if (ksync_resume_saved_marks[i] > 0)
         snprintf(marks + strlen(marks), sizeof(marks) - strlen(marks), "%s%d:%02d",
               marks[0] ? ", " : "", ksync_resume_saved_marks[i] / 3600,
               ksync_resume_saved_marks[i] / 60 % 60);
   if (marks[0])
      ksync_log("%s saiu da partida: pontos do Reconectar salvos agora (%s do replay); "
            "nenhum ponto novo ate o fim do jogo.", nick, marks);
   else
      ksync_log("%s saiu da partida: nenhum ponto confirmado por todos para o Reconectar; "
            "nenhum ponto novo ate o fim do jogo.", nick);
}

/* ------------------------------------------------------------------------ */
/* 4. (cont.) Per-frame RAM digest + restore point capture                   */
/* ------------------------------------------------------------------------ */

void kailleraSyncAfterFrame(unsigned frame)
{
   struct retro_core_t *core = &runloop_state_get_ptr()->current_core;
   char msg[96];
   const uint8_t *ram;
   size_t size, slice, start;
   unsigned window, idx;

   /* Numbering restarts - retry-connect go-live or a rollback's resume. The
      first frame run after either is frame 1 on every machine, whether it
      was processed while paused or at the top of an already-running frame. */
   if (ksync_renumber_pending)
   {
      bool go_live = false;

      ksync_renumber_pending = false;
      ksync_frame_base       = frame - 1;
      ksync_ram_window       = (unsigned)-1;
      ksync_live_joinable    = true;
      KSYNC_LOCK();
      memset(ksync_local_digests, 0, sizeof(ksync_local_digests));
      if (!ksync_digest_enabled)
      {
         ksync_digest_enabled = true;
         go_live              = true;
      }
      KSYNC_UNLOCK();
      if (go_live)
         ksync_log("Retry-connect: ao vivo a partir do frame %u - detector de "
               "RAM ativado.", frame);
   }

   /* A player left: the Reconectar's points now (see ksync_player_left). */
   if (ksync_player_left && !ksync_player_left_saved)
      ksync_player_left_save();

   if (!ksync_digest_enabled || !core->retro_get_memory_data
         || !core->retro_get_memory_size)
      return;

   ram  = (const uint8_t*)core->retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   size = core->retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
   if (!ram || !size)
      return;

   frame           -= ksync_frame_base;
   ksync_last_frame = frame;
   /* Placar ao vivo: only with the player logged into the WE Camp account
      (the DLL says so) - otherwise the game's RAM isn't read for it. */
   /* only during a match the DLL allows (ksync_live.active) */
   ksync_live_goal_watch(ram, ksync_live.active && ksync_live.map && ksync_live.map->scratch
         ? ksync_live_scratchpad() : NULL, frame);
   ksync_live_pause_watch(ram, frame);
   ksync_live_pk_watch(ram);
   if (frame % KSYNC_LIVE_SAMPLE_FRAMES == 0)
   {
      /* The Reconectar points' clock - logged in or not. */
      ksync_rclock_sample(ram, size);
      if (kailleraLiveEnabledExternal())
         ksync_live_sample(ram, size, ksync_live_scratchpad(), frame);
      else if (ksync_live.active || ksync_live.have_prev)
         ksync_live_reset();
   }
   window           = frame / KSYNC_DIGEST_FRAMES;
   idx              = frame % KSYNC_DIGEST_FRAMES;

   if (window != ksync_ram_window)
   {
      ksync_ram_window = window;
      ksync_ram_acc    = 0xCBF29CE484222325ULL; /* FNV offset basis */
   }

   /* Slice `idx` of the RAM - the same one on every machine this frame. */
   slice = (size + KSYNC_DIGEST_FRAMES - 1) / KSYNC_DIGEST_FRAMES;
   start = (size_t)idx * slice;
   if (start < size)
      ksync_ram_acc = ksync_hash_ram(ksync_ram_acc, ram + start,
            (size - start < slice) ? size - start : slice);

   /* A restore point every KSYNC_SNAPSHOT_FRAMES - but not once a desync
      was seen: the ring has to keep the points from before it. Nor once a
      player left (ksync_player_left). */
   if (     frame >= KSYNC_SNAPSHOT_FRAMES
         && frame % KSYNC_SNAPSHOT_FRAMES == 0
         && !ksync_capture_stopped
         && !ksync_player_left_saved
         && ksync_r_state == KSYNC_R_NONE)
      ksync_take_snapshot(frame / KSYNC_SNAPSHOT_FRAMES);

   if (idx != KSYNC_DIGEST_FRAMES - 1)
      return;

   /* Window complete: keep ours for comparison and tell the others. */
   KSYNC_LOCK();
   {
      ksync_digest_t *d = &ksync_local_digests[window % KSYNC_DIGEST_HISTORY];
      d->window        = window;
      d->epoch         = ksync_epoch;
      d->peers_matched = 0;
      d->valid         = true;
      snprintf(d->hash, sizeof(d->hash), "%08X%08X",
            (unsigned)(ksync_ram_acc >> 32), (unsigned)ksync_ram_acc);
      snprintf(msg, sizeof(msg), KSYNC_PREFIX "v=%s n=%s e=%u d=%u:%s",
            KSYNC_PROTOCOL, ksync_nonce, ksync_epoch, window, d->hash);
   }
   KSYNC_UNLOCK();

   kailleraChatSendExternal(msg);
}

void kailleraSyncRetryConnectGoLive(void)
{
   /* Only for a live room with someone to compare against, and only if the
      detector isn't already running (a normal game never gets here). The
      actual start is latched by the next kailleraSyncAfterFrame(). */
   KSYNC_LOCK();
   if (ksync_send_enabled && !ksync_digest_enabled)
      ksync_renumber_pending = true;
   KSYNC_UNLOCK();
}

/* ------------------------------------------------------------------------ */
/* 6. Rollback                                                              */
/* ------------------------------------------------------------------------ */

static unsigned ksync_r_back; /* seconds from the desync back to ksync_r_id */

static void ksync_osd(const char *msg, bool warning, unsigned frames)
{
   runloop_msg_queue_push(msg, warning ? 2 : 1, frames, true, NULL,
         MESSAGE_QUEUE_ICON_DEFAULT,
         warning ? MESSAGE_QUEUE_CATEGORY_WARNING : MESSAGE_QUEUE_CATEGORY_INFO);
}

/* Newest usable restore point with an id below `below` ((unsigned)-1 for
   the newest of all), among the newest KSYNC_SNAPSHOT_OFFER taken this
   epoch - the ring's oldest slot is a spare, see KSYNC_SNAPSHOTS. */
static ksync_snapshot_t *ksync_pick_snapshot(unsigned below)
{
   ksync_snapshot_t *best = NULL;
   int i;

   for (i = 0; i < KSYNC_SNAPSHOTS; i++)
   {
      ksync_snapshot_t *s = &ksync_snapshots[i];
      if (!ksync_snapshot_usable(s) || s->id >= below)
         continue;
      if (s->id + KSYNC_SNAPSHOT_OFFER <= ksync_snapshot_last_id)
         continue;
      if (!best || s->id > best->id)
         best = s;
   }

   return best;
}

/* The rollback key just went down, with RetroArch's own window in front -
   the Kaillera dialogs share this process, and typing there must not count. */
static bool ksync_rollback_key_pressed(void)
{
   static bool was_down = false;
   bool down, edge;

#if defined(_WIN32)
   down = (GetAsyncKeyState(KSYNC_ROLLBACK_VK) & 0x8000)
      && GetForegroundWindow() == win32_get_window();
#else
   down = false;
#endif

   edge     = down && !was_down;
   was_down = down;
   return edge;
}

/* Only the host (player 1 - the room's creator, who also resumes everyone
   at the end of the countdown) decides whether and how far to go back. */
static bool ksync_is_host(void)
{
   return kPlayerNumber == 1;
}

static void ksync_show_prompt(void)
{
   if (ksync_is_host())
      ksync_osd("Desync de novo - as voltas automaticas desta partida ja foram "
            "usadas. Para voltar a momentos antes aperte " KSYNC_ROLLBACK_KEY "!",
            true, 15 * 60);
   else
      ksync_osd("Desync de novo - as voltas automaticas desta partida ja foram "
            "usadas. O host pode voltar a partida para momentos antes.", true,
            15 * 60);
   ksync_prompt_shown++;
   ksync_prompt_frames = 0;
}

/* Ask everyone - through the input stream - to freeze and go back to point
   `id` (the host only: automatically or with the rollback key). Takes effect
   (here too) once the command comes back around. */
static void ksync_request_restore(unsigned id)
{
   kailleraCommands        = COMMAND_DESYNC_RESTORE | ((id & 0xFFF) << 4);
   ksync_r_request_pending = true;
   ksync_r_command_frames  = 0;
}

/* The detector just reported a desync with some peer (main thread, lock not
   held). Returns true when the rollback takes the place of the plain
   detector message - or nothing should be shown, mid-rollback. */
static bool ksync_on_desync(void)
{
   ksync_snapshot_t *s;

   if (ksync_r_state != KSYNC_R_NONE)
      return true;

   ksync_capture_stopped = true;
   s = ksync_pick_snapshot((unsigned)-1);
   if (!s)
   {
      ksync_log("Nenhum ponto de volta confirmado em todos os PCs - sem "
            "opcao de voltar.");
      return false;
   }

   ksync_r_state      = KSYNC_R_PROMPT;
   ksync_prompt_total = 0;

   if (ksync_resumes < KSYNC_AUTO_ROLLBACKS)
   {
      /* Automatic: the host sends the RESTORE right away; everyone freezes
         when it comes back through the stream (a few frames from now). */
      ksync_r_auto = true;
      if (ksync_is_host() && !ksync_r_request_pending)
         ksync_request_restore(s->id);
      /* No message yet: the freeze (a few frames from now) says it all,
         see ksync_restore_to(). */
      ksync_log("Desync: volta automatica %u de %d para o ponto %u.",
            ksync_resumes + 1, KSYNC_AUTO_ROLLBACKS, s->id);
      return true;
   }

   ksync_r_auto = false;
   ksync_log("As %d voltas automaticas ja foram usadas - aguardando "
         KSYNC_ROLLBACK_KEY ".", KSYNC_AUTO_ROLLBACKS);
   return true;
}

/* COMMAND_DESYNC_RESTORE, after the same frame on every machine: freeze the
   game where it is and count down - the point itself is loaded at the end,
   by ksync_resume(). A second RESTORE while frozen (the host's key) only
   picks an older point and restarts the count. */
static void ksync_restore_to(unsigned id)
{
   ksync_snapshot_t *s = &ksync_snapshots[id % KSYNC_SNAPSHOTS];
   char msg[160];

   ksync_r_request_pending = false;

   if (!ksync_digest_enabled)
   {
      /* A replay or Watch Live never takes restore points of its own. */
      ksync_log("Volta para o ponto %u ignorada (replay/espectador nao tem "
            "pontos de volta).", id);
      return;
   }

   if (!s->valid || s->id != id || s->epoch != ksync_epoch || !s->data)
   {
      snprintf(msg, sizeof(msg), "Falha ao voltar: este PC nao tem o ponto "
            "%u - reiniciem a partida.", id);
      ksync_osd(msg, true, 10 * 60);
      ksync_log("%s", msg);
      return;
   }

   if (ksync_r_state != KSYNC_R_FROZEN)
      ksync_r_back = ksync_last_frame > id * KSYNC_SNAPSHOT_FRAMES
         ? (ksync_last_frame - id * KSYNC_SNAPSHOT_FRAMES) / 60 : 0;
   else
      ksync_r_back += (ksync_r_id - id) * (KSYNC_SNAPSHOT_FRAMES / 60);

   ksync_r_state         = KSYNC_R_FROZEN;
   ksync_r_auto          = false;
   ksync_r_id            = id;
   ksync_r_render        = false;
   ksync_r_deadline      = cpu_features_get_time_usec() + KSYNC_COUNTDOWN_USEC;
   ksync_r_last_second   = -1;
   ksync_r_resume_sent   = false;
   ksync_capture_stopped = true;
   ksync_rollbacks++;
   ksync_log("Jogo congelado: voltando %u s, para o ponto %u, em %d s.",
         ksync_r_back, id, KSYNC_COUNTDOWN_SECS);

   /* Stays up through the whole countdown ("Voltando em 3..." below it). */
   snprintf(msg, sizeof(msg), "Desync detectado! Voltando a partida em %u "
         "segundos atras...", ksync_r_back);
   ksync_osd(msg, true, (KSYNC_COUNTDOWN_SECS + 1) * 60);
}

/* COMMAND_DESYNC_RESUME, after the same frame on every machine: load the
   point picked by the RESTORE(s) and carry on from it. */
static void ksync_resume(void)
{
   ksync_snapshot_t base;
   ksync_snapshot_t *s;
   retro_ctx_serialize_info_t info;
   int keep, i;

   if (ksync_r_state != KSYNC_R_FROZEN)
      return; /* a duplicate - already resumed */

   s               = &ksync_snapshots[ksync_r_id % KSYNC_SNAPSHOTS];
   info.data_const = s->data;
   info.data       = NULL;
   info.size       = s->size;
   if (     !s->valid || s->id != ksync_r_id || s->epoch != ksync_epoch
         || !s->data || !core_unserialize(&info))
   {
      char msg[160];
      snprintf(msg, sizeof(msg), "Falha ao voltar: este PC nao conseguiu "
            "carregar o ponto %u - reiniciem a partida.", ksync_r_id);
      ksync_osd(msg, true, 10 * 60);
      ksync_log("%s", msg);
      ksync_r_state = KSYNC_R_NONE; /* the ring stays stopped: no new offer */
      return;
   }

   /* The point we resume from becomes point 0 of the new epoch, so a quick
      second desync can come straight back here. */
   keep                        = ksync_r_id % KSYNC_SNAPSHOTS;
   base                        = ksync_snapshots[keep];
   ksync_snapshots[keep].data  = NULL;
   for (i = 0; i < KSYNC_SNAPSHOTS; i++)
   {
      free(ksync_snapshots[i].data);
      memset(&ksync_snapshots[i], 0, sizeof(ksync_snapshots[i]));
   }

   KSYNC_LOCK();
   ksync_epoch++;
   base.id            = 0;
   base.epoch         = ksync_epoch;
   base.peers_same    = 0;
   base.peers_diff    = 0;
   ksync_snapshots[0] = base; /* verified flags carry over - it was picked */
   for (i = 0; i < KSYNC_MAX_REMOTES; i++)
      ksync_peers[i].desync_reported = false;
   KSYNC_UNLOCK();

   ksync_snapshot_last_id = 0;
   ksync_capture_stopped  = false;
   ksync_r_state          = KSYNC_R_NONE;
   ksync_prompt_shown     = 0;
   ksync_renumber_pending = true; /* digests restart from the next frame */
   ksync_resumes++;

   ksync_osd("Partida retornada a momentos antes do desync.", false, 3 * 60);
   ksync_log("Partida retomada a partir do ponto de volta (%u s antes do "
         "desync).", ksync_r_back);
}

void kailleraSyncOnCommand(int command)
{
   unsigned c = (unsigned)command & 0xFFFF;

   switch (c & 0xF)
   {
      case COMMAND_DESYNC_RESTORE:
         ksync_restore_to((c >> 4) & 0xFFF);
         break;
      case COMMAND_DESYNC_RESUME:
         ksync_resume();
         break;
      default:
         break;
   }
}

int kailleraSyncFrameMode(void)
{
   if (ksync_r_state != KSYNC_R_FROZEN)
      return KSYNC_FRAME_RUN;
   if (ksync_r_render)
   {
      ksync_r_render = false;
      return KSYNC_FRAME_RENDER;
   }
   return KSYNC_FRAME_FROZEN;
}

/* Prompt repeats, the rollback key and the countdown - every Kaillera frame (frozen
   ones included), main thread, lock not held. */
static void ksync_rollback_tick(void)
{
   bool key = ksync_rollback_key_pressed(); /* every tick, to track the edge */

   if (key && !ksync_is_host())
   {
      if (ksync_r_state != KSYNC_R_NONE)
         ksync_osd("So o host (jogador 1) pode voltar a partida.", false, 2 * 60);
      key = false;
   }

   /* Our RESTORE never came back around - let the key send another. */
   if (     ksync_r_request_pending
         && ++ksync_r_command_frames >= KSYNC_COMMAND_RETRY)
      ksync_r_request_pending = false;

   if (ksync_r_state == KSYNC_R_PROMPT && ksync_r_auto)
   {
      /* Waiting for the automatic RESTORE to come back around. The host
         sends it again if it got lost (no key involved either way). */
      if (++ksync_prompt_total >= KSYNC_PROMPT_EXPIRE)
      {
         ksync_r_state = KSYNC_R_NONE; /* the ring stays stopped: no new offer */
         ksync_r_auto  = false;
         ksync_osd("A volta automatica nao aconteceu - confirmem e reiniciem a "
               "partida.", true, 5 * 60);
         ksync_log("A volta automatica nao chegou em %d s - desistindo.",
               KSYNC_PROMPT_EXPIRE / 60);
         return;
      }
      if (ksync_is_host() && !ksync_r_request_pending)
      {
         ksync_snapshot_t *s = ksync_pick_snapshot((unsigned)-1);
         if (s)
            ksync_request_restore(s->id);
      }
      return;
   }

   if (ksync_r_state == KSYNC_R_PROMPT)
   {
      if (++ksync_prompt_total >= KSYNC_PROMPT_EXPIRE && !ksync_r_request_pending)
      {
         ksync_r_state = KSYNC_R_NONE; /* the ring stays stopped: no new offer */
         ksync_osd("A opcao de voltar a partida expirou.", false, 3 * 60);
         ksync_log("Ninguem apertou " KSYNC_ROLLBACK_KEY " - opcao de voltar expirou.");
         return;
      }

      if (     ksync_prompt_shown < KSYNC_PROMPT_REPEATS
            && ++ksync_prompt_frames >= KSYNC_PROMPT_EVERY)
         ksync_show_prompt();

      if (key && !ksync_r_request_pending)
      {
         ksync_snapshot_t *s = ksync_pick_snapshot((unsigned)-1);
         if (s)
            ksync_request_restore(s->id);
         else
            ksync_osd("Nao ha ponto seguro para voltar.", true, 3 * 60);
      }
   }
   else if (ksync_r_state == KSYNC_R_FROZEN)
   {
      retro_time_t now = cpu_features_get_time_usec();

      if (key && !ksync_r_request_pending)
      {
         ksync_snapshot_t *s = ksync_pick_snapshot(ksync_r_id);
         if (s)
            ksync_request_restore(s->id);
         else
            ksync_osd("Nao ha ponto mais antigo para voltar.", false, 2 * 60);
      }

      if (now >= ksync_r_deadline)
      {
         /* Player 1's machine resumes everyone (automatically - nobody has
            to press anything); a RESTORE still in flight restarts the
            countdown instead. */
         if (ksync_is_host() && !ksync_r_request_pending)
         {
            if (!ksync_r_resume_sent || ++ksync_r_command_frames >= KSYNC_COMMAND_RETRY)
            {
               kailleraCommands       = COMMAND_DESYNC_RESUME;
               ksync_r_resume_sent    = true;
               ksync_r_command_frames = 0;
            }
         }
      }
      else
      {
         int secs = (int)((ksync_r_deadline - now + 999999) / 1000000);
         if (secs != ksync_r_last_second)
         {
            /* "Voltando em 3...", "Voltando em 2...", "Voltando em 1..." -
               one short message per second. */
            char msg[64];
            ksync_r_last_second = secs;
            snprintf(msg, sizeof(msg), "Voltando em %d...", secs);
            ksync_osd(msg, true, 60);
         }
      }
   }
}
