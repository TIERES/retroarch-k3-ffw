//******************************************************//
//****************** KAILLERA NETPLAY ******************//
//******************************************************//

//#include "n02.h" // uncomment to use n02 callbacks instead of original kaillera

#ifdef N02_LINUX
#include "runloop.h" 
#include <pthread.h>
static pthread_t threadk;
#else
#include "gfx/common/win32_common.h"
#endif
#include "playlist.h"
#include "../defaults.h"
#include "verbosity.h"
#include "paths.h"
#include "string/stdstring.h"
#include "kaillera.h"
#include "kaillera_sync.h"
#include "../tasks/tasks_internal.h"
#include "../libretro-common/include/queues/message_queue.h"
#include "command.h"
#include "version.h"
#include "core.h"
#include "runloop.h"
#include "input/input_driver.h"
#include "gfx/video_driver.h"
#include <commctrl.h> /* TOOLTIPS_CLASSA - playback toolbar's button tooltips */
#include <commdlg.h> /* GetOpenFileNameA - kailleraFindOrBrowseGame()'s manual-pick fallback */
#include "file/file_path.h" /* path_is_valid/fill_pathname_basedir - same fallback's folder search */
#include "core_info.h" /* core_info_get_list - same fallback's core lookup */
#include <encodings/utf.h> /* utf8_to_utf16_string_alloc - KailleraMessageBox() with accents */
#if defined(HAVE_GFX_WIDGETS)
#include "gfx/gfx_widgets.h" /* gfx_widget_set_generic_message - Reconectar's countdown */
#endif

 
bool kailleraInitialised;
bool kailleraNetplay;
bool kailleraPlaybackMode;
/* A Reconectar just went live (the countdown's end): the next
   kailleraWatchServiceCheckpoint() sends the WE Camp broadcaster that frame's
   savestate (KAILLERA_RECONNECT_CARD). Cleared at each game's start. */
static bool s_rc_golive_checkpoint;
int kNumPlayers;
int kPlayerNumber;
#ifdef KAILLERA_DEFAULT
int kailleraPacketSize = 0;
#endif
int kailleraSwitch = 0;
//int kaillera_buttons_write = 0;
int kReceivedCommand;
char* fname;
char* cpath;
player players[MAX_INPUTS];


int totalGames;
char kailleraRomNames[MAX_GAMES * 128];
char filePathK[MAX_GAMES][512];
char corePaths[MAX_GAMES][512];
char* kailleraGames;
/* Content-history entries whose file no longer exists (ISO deleted, moved or
   renamed): left out of the Kaillera list - no room can be created with them -
   but kept here so joining a room of that game says where the file was
   (kailleraFindOrBrowseGame()). */
static int missingGames;
static char missingNames[MAX_GAMES][128];
static char missingPaths[MAX_GAMES][512];

#if !defined(N02_WIN32) && !defined(N02_LINUX)
extern int (WINAPI* kailleraIsPlaybackModeF)();
extern int (WINAPI* kailleraGetNoMemoryCardF)();
extern int (WINAPI* kailleraGetMultiTapF)();
extern int (WINAPI* kailleraGetMemcardModeF)();
#endif

/* Counts the games started (kailleraGameCallback()). The retry-connect ticks
   compare it with the game they last saw, so their "the replay just started"
   checks begin from scratch in every game - an attempt that ended before
   going live left them as they were (see kailleraRetryConnectFrameTick()). */
static volatile long s_kaillera_game_serial = 0;

/* See kaillera.h. */
bool kailleraInputMaskOff = false;
bool kailleraInputMaskNow = false;

/* A Reconectar starts showing only the countdown (Walter, 2026-12-03): every
   message pushed meanwhile - the room's chat and the DLL's "WE Camp" notices,
   the sync check, the saved point's - is held here instead of going on
   screen. RetroArch shows 4 messages at a time and queues the rest, so the
   countdown's numbers waited behind them and showed late, the game already
   running. When the countdown ends (KOsdRelease(false)) only an error goes on
   screen - the rest is dropped (it's in the Kaillera window's chat and in
   kaillera_sync.log anyway): shown then, it covered the game coming back
   (Walter, 2026-12-08: "remova os avisos apos a contagem"). A Reconectar that turns
   out manual (no saved point: the host fast-forwards and presses Enter) or
   ends before going live shows everything held, late (KOsdRelease(true)).
   The chat arrives on the DLL's thread, hence the lock. */
#define KOSD_HOLD_MAX      24
#define KOSD_HOLD_LIMIT_MS 60000 /* safety net: never hold longer than this */
typedef struct {
   char *msg;
   unsigned prio;
   unsigned duration;
   bool flush;
   int icon;
   int category;
} kosd_held_t;
static SRWLOCK     s_kosd_lock    = SRWLOCK_INIT;
static bool        s_kosd_holding = false;
static bool        s_kosd_bypass  = false; /* main thread: our own countdown */
static DWORD       s_kosd_since   = 0;
static kosd_held_t s_kosd_held[KOSD_HOLD_MAX];
static int         s_kosd_count   = 0;

bool kailleraOsdHold(const char *msg, unsigned prio, unsigned duration,
      bool flush, int icon, int category) {
   bool held = false;
   if (!s_kosd_holding || s_kosd_bypass || msg == NULL)
      return false;
   AcquireSRWLockExclusive(&s_kosd_lock);
   if (s_kosd_holding) {
      held = true;
      if (s_kosd_count < KOSD_HOLD_MAX) {
         kosd_held_t *h = &s_kosd_held[s_kosd_count];
         if ((h->msg = strdup(msg)) != NULL) {
            h->prio     = prio;
            h->duration = duration;
            h->flush    = flush;
            h->icon     = icon;
            h->category = category;
            s_kosd_count++;
         }
      }
   }
   ReleaseSRWLockExclusive(&s_kosd_lock);
   return held;
}

static bool KOsdHolding(void) {
   return s_kosd_holding;
}

static void KOsdHoldBegin(void) {
   AcquireSRWLockExclusive(&s_kosd_lock);
   s_kosd_holding = true;
   s_kosd_since   = GetTickCount();
   ReleaseSRWLockExclusive(&s_kosd_lock);
}

/* all: everything held goes on screen; otherwise only an error. */
static void KOsdRelease(bool all) {
   kosd_held_t held[KOSD_HOLD_MAX];
   int n, i;
   AcquireSRWLockExclusive(&s_kosd_lock);
   s_kosd_holding = false;
   n = s_kosd_count;
   memcpy(held, s_kosd_held, n * sizeof(held[0]));
   s_kosd_count = 0;
   ReleaseSRWLockExclusive(&s_kosd_lock);
   for (i = 0; i < n; i++) {
      if (all || held[i].category == MESSAGE_QUEUE_CATEGORY_ERROR)
         runloop_msg_queue_push(held[i].msg, held[i].prio, held[i].duration,
               held[i].flush, NULL, (enum message_queue_icon)held[i].icon,
               (enum message_queue_category)held[i].category);
      free(held[i].msg);
   }
}

/* The game ended (kailleraSyncGameEnd()): nothing stays held. */
void kailleraOsdReleaseAll(void) {
   if (s_kosd_holding || s_kosd_count)
      KOsdRelease(true);
}


#if defined(N02_WIN32) || defined(N02_LINUX)
static int N02CCNV nGameLoad(char* game, int player, int numPlayers, int gameplayType)
#else
static int WINAPI kailleraGameCallback(char* game, int player, int numPlayers)
#endif
{
   settings_t* settings = config_get_ptr();

   kPlayerNumber = player;
   kNumPlayers = numPlayers;

   if (kNumPlayers > MAX_INPUTS)
      kNumPlayers = MAX_INPUTS;

   s_kaillera_game_serial++; /* only this callback writes it */
   kailleraInputMaskOff = false; /* a game starts masked, on every PC */
   kailleraInputMaskNow = true;  /* until its first frame works it out */

#if !defined(N02_WIN32) && !defined(N02_LINUX)
   /* A Reconectar: only the countdown on screen until it goes live - see
      kailleraOsdHold(). */
   kailleraOsdReleaseAll(); /* a previous game's, if any */
   /* (By the timeline the host steers - nothing to keep quiet.) */
   if (kailleraRetryConnectActive() && !kailleraRetryConnectTimeline())
      KOsdHoldBegin();
#endif

#if !defined(N02_WIN32) && !defined(N02_LINUX)
   /* kailleraIsPlaybackModeF is only ever non-NULL here (see LoadKaillera()
      below) - the Open Kaillera n02 path above has no such export. */
   kailleraPlaybackMode = (kailleraIsPlaybackModeF != NULL) && (kailleraIsPlaybackModeF() != 0);
#endif

   /* Before kailleraInitialisedInternal below lets the main thread start
      loading content - resets the anti-desync handshake/BIOS capture. */
   {
      bool no_memcard = true;
      bool multitap   = false;
      int memcard_mode = KSYNC_MEMCARD_NONE;
#if !defined(N02_WIN32) && !defined(N02_LINUX)
      if (kailleraGetNoMemoryCardF != NULL)
         no_memcard = kailleraGetNoMemoryCardF() != 0;
      if (kailleraGetMultiTapF != NULL)
         multitap = kailleraGetMultiTapF() != 0;
      if (kailleraGetMemcardModeF != NULL)
         memcard_mode = kailleraGetMemcardModeF();
#endif
      kailleraSyncGameBegin(kNumPlayers, kailleraPlaybackMode, no_memcard,
            multitap, memcard_mode);
   }

   settings->bools.preemptive_frames_enable = false;
   settings->bools.menu_pause_libretro = false;
   settings->bools.run_ahead_enabled = false;

   for (int n = 0; n < MAX_INPUTS; n++)
      players[n].playerNumber = n;

   /* With a multitap the core also reads the pads nobody plays (e.g. 1D in
      a 3-player game) - those slots must start neutral on every machine, not
      keep whatever the previous game (say, with 4 players) left in them. */
   memset(joy, 0, sizeof(joy));
   memset(netjoy_ex, 0, sizeof(netjoy_ex));

   fname = kailleraRomNames;

   bool listed = false;
   for (int i = 0; i < totalGames; i++) {
      if (strncmp(fname, game, strlen(fname)) == 0) {
         fname = filePathK[i];
         cpath = corePaths[i];
         listed = true;
         break;
      }
      fname += strlen(fname) + 1;
   }
   /* The file vanished after the room was joined (the list and the join check
      only see it when the Kaillera window opens): RetroArch can't load it -
      say which file, instead of only "could not read the content". */
   if (listed && !path_is_valid(fname)) {
      char msg[640];
      snprintf(msg, sizeof(msg), "ISO nao encontrada: %s - coloque o arquivo de volta ou abra o jogo pelo "
            "\"Carregar conteudo\" e entre na sala de novo.", fname);
      runloop_msg_queue_push(msg, 2, 900, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_ERROR);
   }

   kailleraInitialisedInternal = 1;
   kailleraSwitch = 0;
   kailleraWaitSaveLoad = 0;
   stop_execute_shit = 0;
#ifdef KAILLERA_DEFAULT
   kailleraPacketSize = 0;
#endif
   //kaillera_buttons_write = 0;
   current_core_frame = 0;
   track_0_port_cntr = 0;
   s_rc_golive_checkpoint = false;

#ifdef _WIN32
   SetForegroundWindow(main_window.hwnd);
#endif
   return 0;
}

#if defined(N02_WIN32) || defined(N02_LINUX)
static void N02CCNV nChatReceived(const char* nick, const char* text)
#else
static void WINAPI kailleraChatReceivedCallback(char* nick, char* text)
#endif
{
   char new_msg[320];
   new_msg[0] = '\0';

   /* Anti-desync fingerprint line - handled silently, never shown. */
   if (kailleraSyncHandleChat(nick, text))
      return;

   if (*text == '!') {
      text++;
      if (strncmp(text, "swap", 4) == 0) {
         while (*++text != ' '); 	text++;
         int n1 = atoi(text);
         while (*++text != ' '); 	text++;
         int n2 = atoi(text);
         if ((n1 > 0 && n1 <= kNumPlayers) && (n2 > 0 && n2 <= kNumPlayers)) {
            kailleraCommands = COMMAND_SWAP;
            kailleraCommands |= ((n1 & 0xF) << 12) | ((n2 & 0xF) << 8);
            int p1 = players[n1 - 1].playerNumber;
            int p2 = players[n2 - 1].playerNumber;

            snprintf(new_msg, sizeof(new_msg), "Controllers %i and %i have been swapped", p1 + 1, p2 + 1);
         }
      }
      else if (strncmp(text, "take", 4) == 0) {
         while (*++text != ' ');	text++;
         int n1 = atoi(text);
         while (*++text != ' ');	text++;
         int n2 = atoi(text);
         if ((n1 > 0 && n1 <= kNumPlayers) && (n2 > 0 && n2 <= kNumPlayers)) {
            kailleraCommands = COMMAND_TAKE;
            kailleraCommands |= ((n1 & 0xF) << 12) | ((n2 & 0xF) << 8);

            snprintf(new_msg, sizeof(new_msg), "Player %i took controller %i", n1, n2);
         }
      }
      else if (strcmp(text, "reset") == 0) {
         kailleraCommands = COMMAND_SWAP_RESET;

         snprintf(new_msg, sizeof(new_msg), "Swap has been reset!");
      }
      else if (strcmp(text, "version") == 0) {
         char ver[48];
         GetClientVersion(ver);
         kailleraChatSendExternal(ver);
      }
      else if (strcmp(text, "list") == 0) {
         bool player = false;
         char txt[32];
         for (int i = 0; i < kNumPlayers; i++) {
            if ((players[i].playerNumber + 1) == kPlayerNumber) {
               char n[16];
               if (!player) {
                  sprintf(txt, "is player %i", (i + 1));
                  player = true;
               }
               else {
                  sprintf(n, " %i", (i + 1));
                  strcat(txt, n);
               }
            }
         }
         if (!player) sprintf(txt, "is a lurker");
         kailleraChatSendExternal(txt);
      }
   } else
      snprintf(new_msg, sizeof(new_msg), "%s: %s", nick, text);

   if (strlen(new_msg) > 0) {
      /* The DLL's own notices (nick "WE Camp" - the game's WE Camp accounts,
         "joguem ate o fim") stay 15 s, long enough to read them all (Walter,
         2026-11-18); players' chat 5 s. */
      unsigned frames = (nick && strcmp(nick, "WE Camp") == 0) ? 15 * 60 : 5 * 60;
      runloop_msg_queue_push(new_msg, 0, frames, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
   }
}

#if defined(N02_WIN32) || defined(N02_LINUX)
static void N02CCNV nPlayerDropped(const char* nick, int playernb)
#else
static void WINAPI kailleraClientDroppedCallback(char* nick, int playernb)
#endif
{
   char new_msg[128];
   new_msg[0] = '\0';
   snprintf(new_msg, sizeof(new_msg), "Dropped: %s (Player %i)", nick, playernb);
   runloop_msg_queue_push(new_msg, 0, 5 * 60, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
   /* Placar ao vivo: no new card without both players in the game. The
      Reconectar's points: saved now (kaillera_sync.c). */
   kailleraSyncPlayerDropped(nick);
}



#if defined(N02_WIN32) || defined(N02_LINUX)

/* Open Kaillera n02 Implementation */
#ifdef N02_WIN32
static HMODULE n02dll;
static HANDLE nHandle;

typedef int (N02CCNV* n02ResetInterfaceT)(void*, int);
n02ResetInterfaceT n02ResetInterfaceF = 0;
#endif

n02ClientInterface client;
n02ClientInfoInterface clientInfo;



static void N02CCNV nGameEnd() //called from client
{
   if (kailleraInitialisedInternal) {
      kailleraSyncGameEnd();
      kailleraWaitSaveLoad = 0;
      kailleraNetplay = false;
      kailleraInitialisedInternal = 0;
      stop_execute_shit = 0;
      command_event(CMD_EVENT_CLOSE_CONTENT, NULL);
   }
}

static void CloseKaillera() {
   if (kailleraInitialised) {
      kailleraInitialised = false;
#ifndef N02_LINUX
      n02ResetInterfaceF = 0;
      CloseHandle(nHandle);
   }
   if (n02dll)
      FreeLibrary(n02dll);
   n02dll = NULL;
#else
   }
#endif
}

#ifndef N02_LINUX
static DWORD WINAPI nThread(LPVOID pParam) {
   client.activate(&client);
   CloseKaillera();
   ExitThread(0);
   return 0;
}
#else
static void* nThread(void*) {
   client.activate(&client);
   CloseKaillera();
   pthread_exit(0);
}
#endif

static void InitialiseN02() {
#ifndef N02_LINUX
   n02ResetInterfaceF(&client, INTERFACE_CLIENT);
   n02ResetInterfaceF(&clientInfo, INTERFACE_CLIENTINFO);
#else
   n02ResetInterface(&client, INTERFACE_CLIENT);
   n02ResetInterface(&clientInfo, INTERFACE_CLIENTINFO);
#endif
   strcpy(client.app.name, "RetroArch " PACKAGE_VERSION);
   client.games.clear();
   client.gameplay.callbackGameLoad = &nGameLoad;
   client.gameplay.callbackChatReceived = &nChatReceived;
   client.gameplay.callbackPlayerDropped = &nPlayerDropped;
   client.gameplay.callbackGameEnd = nGameEnd;

   AddGamesToList();
#ifndef N02_LINUX
   nHandle = CreateThread(NULL, 0, nThread, NULL, 0, 0);
#else
   pthread_create(&threadk, NULL, nThread, NULL);
#endif
   kailleraInitialised = true;
}

void LoadKaillera() {
   if (kailleraInitialised)
      return;
#ifdef N02_LINUX
   InitialiseN02();
#else
   n02dll = LoadLibrary("n02.dll");
   if (n02dll != NULL) {
#ifdef _WIN64
      n02ResetInterfaceF = (n02ResetInterfaceT)GetProcAddress(n02dll, "n02ResetInterface");
#else
      n02ResetInterfaceF = (n02ResetInterfaceT)GetProcAddress(n02dll, "_n02ResetInterface@8");
#endif
      if (n02ResetInterfaceF != 0) {
         InitialiseN02();
         return;
      }

      CloseKaillera();
   }

   runloop_msg_queue_push("Failed to load library n02.dll", 0, 5 * 60, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_ERROR);
#endif
}

#else

/* Original Kaillera Implementation */
#include "kailleraclient.h"
#include "retroarch.h"             /* retroarch_main_quit - broadcaster exits after its session */
#include "record/record_driver.h"  /* recording_init/deinit - broadcaster stream output */

static HINSTANCE kailleraDLL;
static HANDLE KailleraHandle;


int (WINAPI* kailleraGetVersionF)(char* version); 
int (WINAPI* kailleraSetInfosF)(kailleraInfos* infos);
int (WINAPI* kailleraSelectServerDialogF)(HWND parent);
int (WINAPI* kailleraModifyPlayValuesF)(void* values, int size);
int (WINAPI* kailleraChatSendF)(char* text);
int (WINAPI* kailleraInitF)();
int (WINAPI* kailleraWatchSessionF)(const char*, const char*);
int (WINAPI* kailleraShutdownF)();
int (WINAPI* kailleraEndGameF)();
/* Optional - not part of the standard Kaillera client API, so only real/newer
   n02 kailleraclient.dll builds export it. Left NULL (and kailleraPlaybackMode
   left false) for any DLL that doesn't. */
int (WINAPI* kailleraIsPlaybackModeF)();

/* The room's "Sem M. Card" checkbox (kaillera-client) - optional, NULL on
   older DLLs, which means "no memory card" like before the checkbox existed. */
int (WINAPI* kailleraGetNoMemoryCardF)();

/* The room's "MultiTap" checkbox (kaillera-client) - optional, NULL on older
   DLLs, which means "no multitap" like before the checkbox existed. */
int (WINAPI* kailleraGetMultiTapF)();

/* Memory Card online (kaillera-client + wg-camp) - optional, NULL on older
   DLLs (= the room's "Sem M. Card" choice is all there is).
   kailleraGetMemcardMode: KSYNC_MEMCARD_NONE / _OWN / _ONLINE.
   kailleraMemcardPrepare(contentId, gameFile, dir): writes the match's two
   cards as dir\pcsx-card1.mcd (1P) and dir\pcsx-card2.mcd (2P); 1 = ready,
   0 = not an online-card game, < 0 = failed.
   kailleraMemcardFinish(): called once the core is unloaded (its card files
   closed) - the DLL sends the final cards back to wg-camp.
   kailleraMemcardEmptySlots(): after a successful prepare, the slots that
   start with no memory card inserted (bit 0 = slot 1, bit 1 = slot 2) - each
   player picks their own slot's card, and "Sem M. Card" leaves it empty.
   NULL on older DLLs: a slot without a card file gets a blank card. */
int (WINAPI* kailleraGetMemcardModeF)();
int (WINAPI* kailleraMemcardPrepareF)(const char* contentId, const char* gameFile, const char* dir);
void (WINAPI* kailleraMemcardFinishF)();
int (WINAPI* kailleraMemcardEmptySlotsF)();

int kailleraMemcardPrepareExternal(const char* contentId, const char* gameFile, const char* dir)
{
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   if (kailleraMemcardPrepareF != NULL)
      return kailleraMemcardPrepareF(contentId, gameFile, dir);
#endif
   return -2;
}

int kailleraMemcardEmptySlotsExternal(void)
{
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   if (kailleraMemcardEmptySlotsF != NULL)
      return kailleraMemcardEmptySlotsF();
#endif
   return 0;
}

/* Placar ao vivo - optional, same GetProcAddress-if-present convention:
   kailleraLiveEnabled() says whether to read the match from the game's RAM
   at all (a match being played with the player logged into the WE Camp
   account) and kailleraLiveMatch(json) sends what was read (kaillera_sync.c,
   ksync_live_sample()) to WE Camp. Older DLLs: nothing is read or sent. */
void (WINAPI* kailleraLiveMatchF)(const char* stateJson);
int (WINAPI* kailleraLiveEnabledF)(void);

int kailleraLiveEnabledExternal(void)
{
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   return kailleraLiveEnabledF != NULL && kailleraLiveMatchF != NULL && kailleraLiveEnabledF();
#else
   return 0;
#endif
}

void kailleraLiveMatchExternal(const char* stateJson)
{
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   if (kailleraLiveMatchF != NULL)
      kailleraLiveMatchF(stateJson);
#endif
}

/* retry-connect - optional, same GetProcAddress-if-present convention as
   kailleraIsPlaybackModeF above. See kaillera.h. */
int (WINAPI* kailleraRetryConnectCanControlF)();
void (WINAPI* kailleraRetryConnectNotifyLocalControlF)(int action, int frame_index);
int (WINAPI* kailleraRetryConnectPollF)(int* outAction, int* outFrameIndex);
int (WINAPI* kailleraRetryConnectActiveF)();
void (WINAPI* kailleraRetryConnectUploadStateF)(const void* data, int size);
int (WINAPI* kailleraRetryConnectDownloadStateF)(void* outBuffer, int bufferCap, int* outFrameIndex);

/* Host-only local rewind support (toolbar "Rebobinar" button) - optional,
   same convention. See kaillera.h. */
int (WINAPI* kailleraRetryConnectGetFrameIndexF)();
int (WINAPI* kailleraRetryConnectGetTotalFramesF)();
void (WINAPI* kailleraRetryConnectSeekLocalF)(int frame_index);

/* Reconectar's saved points - optional, same convention. See
   kailleraResumePointSave() and kailleraRetryConnectTryResumePoint(). */
int (WINAPI* kailleraResumePointMarkF)();
int (WINAPI* kailleraResumePointSaveF)(int frame, const void* state, int stateSize, const void* image, int imageSize);
int (WINAPI* kailleraResumePointSave2F)(int frame, const void* state, int stateSize, const void* image, int imageSize,
      const void* clock, int clockSize, int slot);
int (WINAPI* kailleraRetryConnectTimelineF)();
int (WINAPI* kailleraRetryConnectHostAtF)(int* ageMs);
int (WINAPI* kailleraRetryConnectTakeResumePointF)(void* buf, int cap, int stateSize, int* outFrame);
/* ...and going live by itself once every PC loaded it - see
   RetryConnectAutoGoLiveTick(). */
void (WINAPI* kailleraRetryConnectStateLoadedF)(int frame_index);
int (WINAPI* kailleraRetryConnectAllLoadedF)(int frame_index);

/* Playback checkpoint rewind - optional, same convention. See kaillera.h's
   kailleraPlaybackRewindTick(). */
int (WINAPI* kailleraPlaybackGetFrameIndexF)();
void (WINAPI* kailleraPlaybackSeekToFrameF)(int frame);
int (WINAPI* kailleraPlaybackGetTotalFramesF)();
void (WINAPI* kailleraPlaybackStopF)();

/* "Ir direto para o Ao Vivo!" (Watch Live toolbar) - optional, same
   convention. Spectator-side (kailleraWatch*) and host-side
   (kailleraStream*) - see kaillera.h. */
int (WINAPI* kailleraWatchRequestStateF)();
int (WINAPI* kailleraWatchStateReadyF)();
int (WINAPI* kailleraWatchDownloadStateF)(void* outBuffer, int bufferCap, int* outFrameIndex, int* outByteOffset);
void (WINAPI* kailleraWatchJumpToLiveF)(int frameIndex, int byteOffset);
int (WINAPI* kailleraWatchGoLiveLockedF)();
int (WINAPI* kailleraStreamCheckStateRequestedF)();
void (WINAPI* kailleraStreamUploadStateF)(int frameIndex, const void* data, int size);
/* The broadcaster's start of a WE Camp card (kailleraWatchServiceCheckpoint()) -
   optional, same convention. */
void (WINAPI* kailleraStreamUploadCheckpointF)(int card, int frameIndex, const void* data, int size);
/* ...and the broadcaster's download of it (feature/wecamp-broadcaster). */
int (WINAPI* kailleraWatchDownloadCheckpointF)(int card, void* outBuffer, int bufferCap, int* outFrameIndex, int* outByteOffset);

/* The room's ISO check - optional, same convention: a DLL that has it gets
   kailleraContentIdForGame() (below) right after kailleraSetInfos(). */
void (WINAPI* kailleraSetContentIdCallbackF)(int (WINAPI* callback)(const char* game, int start, char* out, int cap));



void CloseKaillera() {
   if (kailleraInitialised) {
      kailleraShutdownF(); //in n02 this callback do nothing
      kailleraInitialised = false;
      kailleraPlaybackMode = false;
      CloseHandle(KailleraHandle);
   }

   /* Per-frame ticks in core_run() call through these pointers whenever
      kailleraNetplay is set - clear the session state and every optional
      export before the DLL is unloaded, or the next plain content load
      calls into freed memory. */
   kailleraSyncGameEnd();
   kailleraNetplay             = false;
   kailleraPlaybackMode        = false;
   kailleraInitialisedInternal = 0;
   kailleraWaitSaveLoad        = 0;
   stop_execute_shit           = 0;

   kailleraIsPlaybackModeF                 = NULL;
   kailleraGetNoMemoryCardF                = NULL;
   kailleraGetMultiTapF                    = NULL;
   kailleraGetMemcardModeF                 = NULL;
   kailleraMemcardPrepareF                 = NULL;
   kailleraMemcardFinishF                  = NULL;
   kailleraMemcardEmptySlotsF              = NULL;
   kailleraLiveMatchF                      = NULL;
   kailleraLiveEnabledF                    = NULL;
   kailleraRetryConnectCanControlF         = NULL;
   kailleraRetryConnectNotifyLocalControlF = NULL;
   kailleraRetryConnectPollF               = NULL;
   kailleraRetryConnectActiveF             = NULL;
   kailleraRetryConnectUploadStateF        = NULL;
   kailleraRetryConnectDownloadStateF      = NULL;
   kailleraRetryConnectGetFrameIndexF      = NULL;
   kailleraRetryConnectGetTotalFramesF     = NULL;
   kailleraRetryConnectSeekLocalF          = NULL;
   kailleraResumePointMarkF                = NULL;
   kailleraResumePointSaveF                = NULL;
   kailleraResumePointSave2F               = NULL;
   kailleraRetryConnectTimelineF           = NULL;
   kailleraRetryConnectHostAtF             = NULL;
   kailleraRetryConnectTakeResumePointF    = NULL;
   kailleraRetryConnectStateLoadedF        = NULL;
   kailleraRetryConnectAllLoadedF          = NULL;
   kailleraPlaybackGetFrameIndexF          = NULL;
   kailleraPlaybackSeekToFrameF            = NULL;
   kailleraPlaybackGetTotalFramesF         = NULL;
   kailleraPlaybackStopF                   = NULL;
   kailleraWatchRequestStateF              = NULL;
   kailleraWatchStateReadyF                = NULL;
   kailleraWatchDownloadStateF             = NULL;
   kailleraWatchJumpToLiveF                = NULL;
   kailleraWatchGoLiveLockedF              = NULL;
   kailleraStreamCheckStateRequestedF      = NULL;
   kailleraStreamUploadStateF              = NULL;
   kailleraStreamUploadCheckpointF         = NULL;
   kailleraWatchDownloadCheckpointF        = NULL;
   kailleraSetContentIdCallbackF           = NULL;

   if (kailleraDLL)
      FreeLibrary(kailleraDLL);
   kailleraDLL = NULL;
}

static DWORD WINAPI kailleraThread(LPVOID pParam) {
   kailleraSelectServerDialogF(NULL);
   CloseKaillera();
   ExitThread(0);
   return 0;
}

//static void WINAPI kailleraMoreInfosCallback(char* gamename) {}

// Appends a new entry to kailleraRomNames/filePathK/corePaths at runtime
// (AddGamesToList() itself only ever runs once, from the user's content
// history) - used by kailleraFindOrBrowseGame() below so nGameLoad() can
// resolve a manually-located ROM completely normally, the same as any
// pre-existing history entry, once the room's match actually starts.
// Recomputes the current end-of-blob write position by walking the
// existing double-null-terminated entries from the start rather than
// trusting kailleraGames' exact resting position (AddGamesToList() leaves
// it one byte past the natural next-entry slot - see its own trailing
// "*++kailleraGames = '\0';") - this runs at most once per failed room
// join, so the O(totalGames) walk costs nothing.
static bool AppendGameEntry(const char* displayName, const char* filePath, const char* corePath) {
   char* p;
   size_t remaining, needed;
   int i;

   if (totalGames >= MAX_GAMES)
      return false;

   p = kailleraRomNames;
   for (i = 0; i < totalGames; i++)
      p += strlen(p) + 1;

   remaining = sizeof(kailleraRomNames) - (size_t)(p - kailleraRomNames);
   needed = strlen(displayName) + 2; /* the entry's own NUL + the final double-NUL byte */
   if (needed > remaining)
      return false; /* blob genuinely full - not expected in practice */

   strlcpy(p, displayName, remaining);
   p += strlen(displayName) + 1;
   *p = '\0'; /* new end-of-list marker */
   kailleraGames = p;

   strlcpy(filePathK[totalGames], filePath, sizeof(filePathK[totalGames]));
   strlcpy(corePaths[totalGames], corePath, sizeof(corePaths[totalGames]));
   totalGames++;
   return true;
}

// Native "pick a file" dialog - the same one Ctrl+O itself normally opens
// (see gfx/common/win32_common.c's ID_M_LOAD_CONTENT handler), which is
// otherwise unconditionally disabled for the whole duration of a Kaillera
// session ("if (kailleraInitialised) break;", same file). Pre-filters by
// the wanted file's own extension so the picker starts useful. Returns
// false if the user cancelled.
static bool BrowseForGameFile(const char* wantedFilename, char* outPath, size_t outPathCap) {
   OPENFILENAMEA ofn;
   char fileBuf[1024];
   char filter[300];
   const char* ext = strrchr(wantedFilename, '.');
   int pos = 0;

   ZeroMemory(fileBuf, sizeof(fileBuf));
   ZeroMemory(&ofn, sizeof(ofn));

   if (ext != NULL) {
      pos += _snprintf(filter + pos, sizeof(filter) - pos, "Arquivo esperado (*%s)", ext); filter[pos++] = 0;
      pos += _snprintf(filter + pos, sizeof(filter) - pos, "*%s", ext); filter[pos++] = 0;
   }
   pos += _snprintf(filter + pos, sizeof(filter) - pos, "Todos os arquivos (*.*)"); filter[pos++] = 0;
   pos += _snprintf(filter + pos, sizeof(filter) - pos, "*.*"); filter[pos++] = 0;
   filter[pos++] = 0; /* final double-NUL terminator OPENFILENAME's lpstrFilter requires */

   ofn.lStructSize = sizeof(ofn);
   ofn.hwndOwner = win32_get_window();
   ofn.lpstrFilter = filter;
   ofn.lpstrFile = fileBuf;
   ofn.nMaxFile = sizeof(fileBuf);
   ofn.lpstrTitle = "Selecione o arquivo do jogo";
   ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;

   if (!GetOpenFileNameA(&ofn))
      return false;

   strlcpy(outPath, fileBuf, outPathCap);
   return true;
}

// The "<label>" part of a "<label>: <file>" game name, from a core name -
// the same rule AddGamesToList() applies: the text inside the first "(...)"
// if any ("Sony - PlayStation (PCSX ReARMed)" -> "PCSX ReARMed"), else the
// whole name.
static void KailleraCoreLabel(const char* coreName, char* out, size_t cap) {
   const char* open = strchr(coreName, '(');
   if (open != NULL) {
      const char* close = strchr(open + 1, ')');
      size_t n = close ? (size_t)(close - (open + 1)) : strlen(open + 1);
      if (n >= cap)
         n = cap - 1;
      memcpy(out, open + 1, n);
      out[n] = '\0';
   } else
      strlcpy(out, coreName, cap);
}

// Which core a room's game needs, from the label its name starts with:
// first a history entry played with that core, then any installed core
// whose display name gives the same label (its .info file). Never "the core
// that happens to be loaded" - the Kaillera window also opens from the main
// menu with no core at all, and that left the match with no core to start
// ("Falha em abrir o nucleo Libretro" + the player dropped).
static bool KailleraFindCoreForLabel(const char* label, char* out, size_t cap) {
   core_info_list_t* list = NULL;
   const char* p = kailleraRomNames;
   size_t label_len = strlen(label);
   size_t i;
   int g;

   for (g = 0; g < totalGames; g++) {
      const char* sep = strstr(p, ": ");
      if (sep != NULL && (size_t)(sep - p) == label_len && strncmp(p, label, label_len) == 0
            && path_is_valid(corePaths[g])) {
         strlcpy(out, corePaths[g], cap);
         return true;
      }
      p += strlen(p) + 1;
   }

   if (core_info_get_list(&list) && list != NULL) {
      for (i = 0; i < list->count; i++) {
         const core_info_t* info = &list->list[i];
         char info_label[128];
         if (info->path == NULL || info->display_name == NULL)
            continue;
         KailleraCoreLabel(info->display_name, info_label, sizeof(info_label));
         if (string_is_equal(info_label, label) && path_is_valid(info->path)) {
            strlcpy(out, info->path, cap);
            return true;
         }
      }
   }

   /* No core info at all (no .info files): the loaded core, if any, is the
      only guess left. */
   if (list == NULL || list->count == 0) {
      const char* current = path_get(RARCH_PATH_CORE);
      if (current != NULL && path_is_valid(current)) {
         strlcpy(out, current, cap);
         return true;
      }
   }
   return false;
}

// Called (via the new kInfos.findOrBrowseGameCallback) when the DLL's own
// plain-string match against kailleraRomNames failed for a room the user
// is trying to join - kaillera_ui.cpp's kailelra_sdlg_join_selected_game()
// would otherwise immediately show "The rom '...' is not in your list."
// First resolves the core from the name's "<label>: " prefix
// (KailleraFindCoreForLabel()) - without one there is nothing to start the
// game with, so it says so and gives up before asking for any file. Then
// looks for the file, in order:
//   1. Search every folder already referenced by a content-history entry
//      for a file with the exact wanted filename (same folder as some ROM
//      the user has played before - the common case for anyone with more
//      than one ROM per folder). Naturally a no-op when the history is
//      empty (the loop just doesn't run), falling straight through to (2).
//   2. Fall back to the native file-pick dialog above.
// Either way, on success the match is registered into kailleraRomNames/
// filePathK/corePaths under the EXACT wanted display name (AppendGameEntry()
// above), so nGameLoad() resolves it completely normally - exactly like
// any pre-existing history entry - once the match actually starts; nothing
// about that existing load pipeline needs to change.
// wantedGame: the exact "<core>: <filename>" string the room expects (same
// format AddGamesToList() produces, since that's what's being compared
// against). Returns 1 if a file was found/picked (join may proceed), 0 if
// the user cancelled the picker (caller should show its own "not in your
// list" error).
/* MessageBox with the text in UTF-8 (this file's encoding: accents and the
   file names from the content history), over the RetroArch window. */
static int KailleraMessageBox(const char* text, UINT flags) {
   wchar_t* wtext = utf8_to_utf16_string_alloc(text);
   int answer;
   if (wtext == NULL)
      return MessageBoxA(win32_get_window(), text, "Kaillera", flags);
   answer = MessageBoxW(win32_get_window(), wtext, L"Kaillera", flags);
   free(wtext);
   return answer;
}

/* Where the content history had this game before its file vanished, or NULL. */
static const char* KailleraMissingPath(const char* wantedGame) {
   int i;
   for (i = 0; i < missingGames; i++)
      if (strcmp(missingNames[i], wantedGame) == 0)
         return missingPaths[i];
   return NULL;
}

static int WINAPI kailleraFindOrBrowseGame(char* wantedGame) {
   const char* sep = strstr(wantedGame, ": ");
   const char* wantedFilename = sep ? sep + 2 : wantedGame;
   char label[128];
   char candidate[1024];
   char corePath[512];
   bool found = false;
   int i;

   label[0] = '\0';
   if (sep != NULL) {
      size_t n = (size_t)(sep - wantedGame);
      if (n >= sizeof(label))
         n = sizeof(label) - 1;
      memcpy(label, wantedGame, n);
      label[n] = '\0';
   }

   if (!KailleraFindCoreForLabel(label, corePath, sizeof(corePath))) {
      char msg[400];
      snprintf(msg, sizeof(msg),
            "Esta sala usa o nucleo \"%s\", que nao foi encontrado neste RetroArch.\n\n"
            "Instale esse nucleo (Menu principal > Atualizador online > Baixar nucleo) "
            "e tente entrar de novo.", label[0] ? label : wantedGame);
      KailleraMessageBox(msg, MB_OK | MB_ICONWARNING);
      return 0; /* caller shows its own "not in your list" line too */
   }

   for (i = 0; i < totalGames && !found; i++) {
      if (!path_is_valid(filePathK[i]))
         continue;
      fill_pathname_basedir(candidate, filePathK[i], sizeof(candidate));
      strlcat(candidate, wantedFilename, sizeof(candidate));
      if (path_is_valid(candidate))
         found = true;
   }

   if (!found) {
      /* Before the file picker: say what is missing (and, for a game the
         content history had, where its file was) - the room is only joined
         with the file in hand, never to be dropped at Start. */
      const char* was = KailleraMissingPath(wantedGame);
      char msg[1400];
      if (was != NULL)
         snprintf(msg, sizeof(msg),
               "A ISO do jogo desta sala nao foi encontrada no seu PC:\n\n%s\n\n"
               "Ela estava em:\n%s\n\n"
               "O arquivo foi apagado, movido ou renomeado. Coloque a ISO de volta nessa pasta, "
               "ou clique em OK para escolher onde ela esta agora.\n\n"
               "Use o mesmo arquivo dos outros jogadores da sala.", wantedFilename, was);
      else
         snprintf(msg, sizeof(msg),
               "O jogo desta sala nao esta na sua lista do RetroArch:\n\n%s\n\n"
               "Clique em OK para escolher o arquivo da ISO no seu PC.\n\n"
               "Use o mesmo arquivo dos outros jogadores da sala.", wantedFilename);
      if (KailleraMessageBox(msg, MB_OKCANCEL | MB_ICONWARNING) != IDOK)
         return 0; /* caller shows its own error */
      if (!BrowseForGameFile(wantedFilename, candidate, sizeof(candidate)))
         return 0; /* user cancelled - caller shows its own error */
   }

   AppendGameEntry(wantedGame, candidate, corePath);
   return 1;
}

// The room's ISO check, before Start (kailleraclient.dll's kaillera_ui.cpp,
// registered with kailleraSetContentIdCallback() below): "CRC32:SIZE" of a
// game in our list - the file nGameLoad() opens for that name, hashed the way
// kaillera_sync.c's fingerprint does at game start. The DLL asks from its
// window's thread as the player enters a room (start = 1) and then once a
// second (start = 0) - it never blocks: 1 = `out` has the id, 0 = still
// hashing, -1 = not in the list or unreadable.
static int WINAPI kailleraContentIdForGame(const char* game, int start, char* out, int cap) {
   const char* p = kailleraRomNames;
   int i;

   if (game == NULL || out == NULL || cap <= 0)
      return -1;
   out[0] = '\0';
   for (i = 0; i < totalGames; i++) {
      if (strncmp(p, game, strlen(p)) == 0) /* nGameLoad()'s own match */
         return kailleraSyncContentId(filePathK[i], corePaths[i], start != 0, out, (size_t)cap);
      p += strlen(p) + 1;
   }
   return -1;
}

static int InitialiseKaillera() {
   kailleraInfos kInfos;

   kInfos.appName = "RetroArch " PACKAGE_VERSION;
   kInfos.gameList = kailleraRomNames;
   kInfos.gameCallback = kailleraGameCallback;
   kInfos.chatReceivedCallback = kailleraChatReceivedCallback;
   kInfos.clientDroppedCallback = kailleraClientDroppedCallback;
   kInfos.moreInfosCallback = NULL; //kailleraMoreInfosCallback; //not used (support only supraclient)
   kInfos.findOrBrowseGameCallback = kailleraFindOrBrowseGame;
   kailleraInitF();
   kailleraSetInfosF(&kInfos);
   /* A DLL with the room's ISO check learns how to get a game's id. */
   if (kailleraSetContentIdCallbackF != NULL)
      kailleraSetContentIdCallbackF(kailleraContentIdForGame);
   KailleraHandle = CreateThread(NULL, 0, kailleraThread, NULL, 0, 0);

   kailleraInitialised = true;
   return 0;
}

void LoadKaillera() {
   if (kailleraInitialised) return;

   kailleraSyncInit();

   kailleraDLL = LoadLibrary("kailleraclient.dll");

   if (kailleraDLL != NULL)
   {

#ifdef _WIN64
      kailleraGetVersionF = (int (WINAPI*)(char* version)) GetProcAddress(kailleraDLL, "kailleraGetVersion");
      kailleraInitF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraInit");
      kailleraWatchSessionF = (int (WINAPI*)(const char*, const char*)) GetProcAddress(kailleraDLL, "kailleraWatchSession");
      kailleraShutdownF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraShutdown");
      kailleraSetInfosF = (int (WINAPI*)(kailleraInfos * infos)) GetProcAddress(kailleraDLL, "kailleraSetInfos");
      kailleraSelectServerDialogF = (int (WINAPI*)(HWND parent)) GetProcAddress(kailleraDLL, "kailleraSelectServerDialog");
      kailleraModifyPlayValuesF = (int (WINAPI*)(void* values, int size)) GetProcAddress(kailleraDLL, "kailleraModifyPlayValues");
      kailleraChatSendF = (int (WINAPI*)(char* text)) GetProcAddress(kailleraDLL, "kailleraChatSend");
      kailleraEndGameF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraEndGame");
      kailleraIsPlaybackModeF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraIsPlaybackMode");
      kailleraGetNoMemoryCardF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraGetNoMemoryCard");
      kailleraGetMultiTapF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraGetMultiTap");
      kailleraGetMemcardModeF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraGetMemcardMode");
      kailleraMemcardPrepareF = (int (WINAPI*)(const char*, const char*, const char*)) GetProcAddress(kailleraDLL, "kailleraMemcardPrepare");
      kailleraMemcardFinishF = (void (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraMemcardFinish");
      kailleraMemcardEmptySlotsF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraMemcardEmptySlots");
      kailleraLiveMatchF = (void (WINAPI*)(const char*)) GetProcAddress(kailleraDLL, "kailleraLiveMatch");
      kailleraLiveEnabledF = (int (WINAPI*)(void)) GetProcAddress(kailleraDLL, "kailleraLiveEnabled");
      kailleraRetryConnectCanControlF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraRetryConnectCanControl");
      kailleraRetryConnectNotifyLocalControlF = (void (WINAPI*)(int, int)) GetProcAddress(kailleraDLL, "kailleraRetryConnectNotifyLocalControl");
      kailleraRetryConnectPollF = (int (WINAPI*)(int*, int*)) GetProcAddress(kailleraDLL, "kailleraRetryConnectPoll");
      kailleraRetryConnectActiveF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraRetryConnectActive");
      kailleraRetryConnectUploadStateF = (void (WINAPI*)(const void*, int)) GetProcAddress(kailleraDLL, "kailleraRetryConnectUploadState");
      kailleraRetryConnectDownloadStateF = (int (WINAPI*)(void*, int, int*)) GetProcAddress(kailleraDLL, "kailleraRetryConnectDownloadState");
      kailleraRetryConnectGetFrameIndexF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraRetryConnectGetFrameIndex");
      kailleraRetryConnectGetTotalFramesF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraRetryConnectGetTotalFrames");
      kailleraRetryConnectSeekLocalF = (void (WINAPI*)(int)) GetProcAddress(kailleraDLL, "kailleraRetryConnectSeekLocal");
      kailleraResumePointMarkF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraResumePointMark");
      kailleraResumePointSaveF = (int (WINAPI*)(int, const void*, int, const void*, int)) GetProcAddress(kailleraDLL, "kailleraResumePointSave");
      kailleraResumePointSave2F = (int (WINAPI*)(int, const void*, int, const void*, int, const void*, int, int)) GetProcAddress(kailleraDLL, "kailleraResumePointSave2");
      kailleraRetryConnectTimelineF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraRetryConnectTimeline");
      kailleraRetryConnectHostAtF = (int (WINAPI*)(int*)) GetProcAddress(kailleraDLL, "kailleraRetryConnectHostAt");
      kailleraRetryConnectTakeResumePointF = (int (WINAPI*)(void*, int, int, int*)) GetProcAddress(kailleraDLL, "kailleraRetryConnectTakeResumePoint");
      kailleraRetryConnectStateLoadedF = (void (WINAPI*)(int)) GetProcAddress(kailleraDLL, "kailleraRetryConnectStateLoaded");
      kailleraRetryConnectAllLoadedF = (int (WINAPI*)(int)) GetProcAddress(kailleraDLL, "kailleraRetryConnectAllLoaded");
      kailleraPlaybackGetFrameIndexF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraPlaybackGetFrameIndex");
      kailleraPlaybackSeekToFrameF = (void (WINAPI*)(int)) GetProcAddress(kailleraDLL, "kailleraPlaybackSeekToFrame");
      kailleraPlaybackGetTotalFramesF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraPlaybackGetTotalFrames");
      kailleraPlaybackStopF = (void (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraPlaybackStop");
      kailleraWatchRequestStateF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraWatchRequestState");
      kailleraWatchStateReadyF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraWatchStateReady");
      kailleraWatchDownloadStateF = (int (WINAPI*)(void*, int, int*, int*)) GetProcAddress(kailleraDLL, "kailleraWatchDownloadState");
      kailleraWatchJumpToLiveF = (void (WINAPI*)(int, int)) GetProcAddress(kailleraDLL, "kailleraWatchJumpToLive");
      kailleraWatchGoLiveLockedF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraWatchGoLiveLocked");
      kailleraStreamCheckStateRequestedF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "kailleraStreamCheckStateRequested");
      kailleraStreamUploadStateF = (void (WINAPI*)(int, const void*, int)) GetProcAddress(kailleraDLL, "kailleraStreamUploadState");
      kailleraStreamUploadCheckpointF = (void (WINAPI*)(int, int, const void*, int)) GetProcAddress(kailleraDLL, "kailleraStreamUploadCheckpoint");
      kailleraWatchDownloadCheckpointF = (int (WINAPI*)(int, void*, int, int*, int*)) GetProcAddress(kailleraDLL, "kailleraWatchDownloadCheckpoint");
      kailleraSetContentIdCallbackF = (void (WINAPI*)(int (WINAPI*)(const char*, int, char*, int))) GetProcAddress(kailleraDLL, "kailleraSetContentIdCallback");
#else
      kailleraGetVersionF = (int (WINAPI*)(char* version)) GetProcAddress(kailleraDLL, "_kailleraGetVersion@4");
      kailleraInitF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraInit@0");
      kailleraWatchSessionF = (int (WINAPI*)(const char*, const char*)) GetProcAddress(kailleraDLL, "_kailleraWatchSession@8");
      kailleraShutdownF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraShutdown@0");
      kailleraSetInfosF = (int (WINAPI*)(kailleraInfos * infos)) GetProcAddress(kailleraDLL, "_kailleraSetInfos@4");
      kailleraSelectServerDialogF = (int (WINAPI*)(HWND parent)) GetProcAddress(kailleraDLL, "_kailleraSelectServerDialog@4");
      kailleraModifyPlayValuesF = (int (WINAPI*)(void* values, int size)) GetProcAddress(kailleraDLL, "_kailleraModifyPlayValues@8");
      kailleraChatSendF = (int (WINAPI*)(char* text)) GetProcAddress(kailleraDLL, "_kailleraChatSend@4");
      kailleraEndGameF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraEndGame@0");
      kailleraIsPlaybackModeF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraIsPlaybackMode@0");
      kailleraGetNoMemoryCardF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraGetNoMemoryCard@0");
      kailleraGetMultiTapF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraGetMultiTap@0");
      kailleraGetMemcardModeF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraGetMemcardMode@0");
      kailleraMemcardPrepareF = (int (WINAPI*)(const char*, const char*, const char*)) GetProcAddress(kailleraDLL, "_kailleraMemcardPrepare@12");
      kailleraMemcardFinishF = (void (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraMemcardFinish@0");
      kailleraMemcardEmptySlotsF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraMemcardEmptySlots@0");
      kailleraLiveMatchF = (void (WINAPI*)(const char*)) GetProcAddress(kailleraDLL, "_kailleraLiveMatch@4");
      kailleraLiveEnabledF = (int (WINAPI*)(void)) GetProcAddress(kailleraDLL, "_kailleraLiveEnabled@0");
      kailleraRetryConnectCanControlF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraRetryConnectCanControl@0");
      kailleraRetryConnectNotifyLocalControlF = (void (WINAPI*)(int, int)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectNotifyLocalControl@8");
      kailleraRetryConnectPollF = (int (WINAPI*)(int*, int*)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectPoll@8");
      kailleraRetryConnectActiveF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraRetryConnectActive@0");
      kailleraRetryConnectUploadStateF = (void (WINAPI*)(const void*, int)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectUploadState@8");
      kailleraRetryConnectDownloadStateF = (int (WINAPI*)(void*, int, int*)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectDownloadState@12");
      kailleraRetryConnectGetFrameIndexF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraRetryConnectGetFrameIndex@0");
      kailleraRetryConnectGetTotalFramesF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraRetryConnectGetTotalFrames@0");
      kailleraRetryConnectSeekLocalF = (void (WINAPI*)(int)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectSeekLocal@4");
      kailleraResumePointMarkF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraResumePointMark@0");
      kailleraResumePointSaveF = (int (WINAPI*)(int, const void*, int, const void*, int)) GetProcAddress(kailleraDLL, "_kailleraResumePointSave@20");
      kailleraResumePointSave2F = (int (WINAPI*)(int, const void*, int, const void*, int, const void*, int, int)) GetProcAddress(kailleraDLL, "_kailleraResumePointSave2@32");
      kailleraRetryConnectTimelineF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraRetryConnectTimeline@0");
      kailleraRetryConnectHostAtF = (int (WINAPI*)(int*)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectHostAt@4");
      kailleraRetryConnectTakeResumePointF = (int (WINAPI*)(void*, int, int, int*)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectTakeResumePoint@16");
      kailleraRetryConnectStateLoadedF = (void (WINAPI*)(int)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectStateLoaded@4");
      kailleraRetryConnectAllLoadedF = (int (WINAPI*)(int)) GetProcAddress(kailleraDLL, "_kailleraRetryConnectAllLoaded@4");
      kailleraPlaybackGetFrameIndexF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraPlaybackGetFrameIndex@0");
      kailleraPlaybackSeekToFrameF = (void (WINAPI*)(int)) GetProcAddress(kailleraDLL, "_kailleraPlaybackSeekToFrame@4");
      kailleraPlaybackGetTotalFramesF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraPlaybackGetTotalFrames@0");
      kailleraPlaybackStopF = (void (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraPlaybackStop@0");
      kailleraWatchRequestStateF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraWatchRequestState@0");
      kailleraWatchStateReadyF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraWatchStateReady@0");
      kailleraWatchDownloadStateF = (int (WINAPI*)(void*, int, int*, int*)) GetProcAddress(kailleraDLL, "_kailleraWatchDownloadState@16");
      kailleraWatchJumpToLiveF = (void (WINAPI*)(int, int)) GetProcAddress(kailleraDLL, "_kailleraWatchJumpToLive@8");
      kailleraWatchGoLiveLockedF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraWatchGoLiveLocked@0");
      kailleraStreamCheckStateRequestedF = (int (WINAPI*)()) GetProcAddress(kailleraDLL, "_kailleraStreamCheckStateRequested@0");
      kailleraStreamUploadStateF = (void (WINAPI*)(int, const void*, int)) GetProcAddress(kailleraDLL, "_kailleraStreamUploadState@12");
      kailleraStreamUploadCheckpointF = (void (WINAPI*)(int, int, const void*, int)) GetProcAddress(kailleraDLL, "_kailleraStreamUploadCheckpoint@16");
      kailleraWatchDownloadCheckpointF = (int (WINAPI*)(int, void*, int, int*, int*)) GetProcAddress(kailleraDLL, "_kailleraWatchDownloadCheckpoint@20");
      kailleraSetContentIdCallbackF = (void (WINAPI*)(int (WINAPI*)(const char*, int, char*, int))) GetProcAddress(kailleraDLL, "_kailleraSetContentIdCallback@4");
#endif

      if (kailleraGetVersionF != NULL &&
         kailleraInitF != NULL &&
         kailleraShutdownF != NULL &&
         kailleraSetInfosF != NULL &&
         kailleraSelectServerDialogF != NULL &&
         kailleraModifyPlayValuesF != NULL &&
         kailleraChatSendF != NULL &&
         kailleraEndGameF != NULL) {

         AddGamesToList();

         InitialiseKaillera();

         return;
      }

      CloseKaillera();
   }

   runloop_msg_queue_push("Failed to load library kailleraclient.dll", 0, 5 * 60, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_ERROR);
}

#endif

/* WE Camp broadcaster (WECAMP_BROADCASTER set): one Watch Live session per
   RetroArch process. Start it, stream the game through the "wecamp" record
   driver (record/drivers/record_wecamp.c -> ffmpeg.exe -> YouTube) while it
   runs, and quit when it ends, so the process that launched us knows the
   broadcast is over. */
static int s_bc_enabled = -1;  /* -1 = not checked yet */
static bool s_bc_started, s_bc_game_seen, s_bc_rec_tried, s_bc_ff, s_bc_stopping;
static ULONGLONG s_bc_start_ms;
/* WECAMP_BROADCAST_FROM_FRAME: fast-forward (not streamed) up to this frame,
   then start the stream - the match's kickoff minus a few seconds, so the
   live starts at the match and not at the menus before it. */
static unsigned s_bc_from_frame;
/* WECAMP_CONTROL_FILE: the agent writes "stop_frame=N" there when the match
   ends on the site (the room may go on with another match); the stream
   stops when the game reaches frame N. */
static char s_bc_control[MAX_PATH];
static unsigned s_bc_stop_frame;
static bool s_bc_has_stop;

/* WECAMP_BROADCAST_CHECKPOINT: the WE Camp card's start (its frame - the
   match's settings screen, a Repeat or the kickoff) whose savestate the host's
   PC uploaded: loaded at the session's first frame, the broadcast starts there
   at once instead of fast-forwarding the session (0 = none, or it couldn't be
   loaded: fast-forward to WECAMP_BROADCAST_FROM_FRAME). */
static unsigned s_bc_checkpoint;
static bool s_bc_checkpoint_tried;
static bool kailleraBroadcasterLoadCheckpoint(unsigned card);
static void kailleraBroadcasterCardsReady(const char *dir, unsigned empty_slots);

static void PlaybackSetFastForward(bool on);

static void kailleraBroadcasterReadControl(void) {
#ifdef _WIN32
   char buf[64] = {0};
   DWORD n = 0;
   const char *p;
   HANDLE h = CreateFileA(s_bc_control, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
         NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
   if (h == INVALID_HANDLE_VALUE)
      return;
   ReadFile(h, buf, sizeof(buf) - 1, &n, NULL);
   CloseHandle(h);
   if ((p = strstr(buf, "stop_frame=")) != NULL) {
      unsigned v = (unsigned)strtoul(p + 11, NULL, 10);
      if (!s_bc_has_stop || v != s_bc_stop_frame)
         RARCH_LOG("[WE Camp]: stop requested at frame %u (now %u)\n", v, (unsigned)current_core_frame);
      s_bc_stop_frame = v;
      s_bc_has_stop   = true;
   }
#endif
}

static bool kailleraBroadcasterEnabled(void) {
#ifdef _WIN32
   if (s_bc_enabled < 0) {
      char v[8];
      s_bc_enabled = GetEnvironmentVariableA("WECAMP_BROADCASTER", v, sizeof(v)) ? 1 : 0;
   }
   return s_bc_enabled == 1;
#else
   return false;
#endif
}

static void kailleraBroadcasterQuit(const char *why) {
   RARCH_LOG("[WE Camp]: %s - closing the broadcaster\n", why);
   retroarch_main_quit();
}

static void kailleraBroadcasterRecordStart(void) {
#ifdef _WIN32
   recording_state_t *rec = recording_state_get_ptr();
   char url[8];
   if (!GetEnvironmentVariableA("WECAMP_STREAM_URL", url, sizeof(url))) {
      RARCH_LOG("[WE Camp]: no WECAMP_STREAM_URL - watching without streaming\n");
      return;
   }
   if (rec->data)
      return;
   /* CMD_EVENT_RECORD_INIT is refused during Kaillera games (kailleraNetplay),
      so go through recording_init() directly. A non-empty path skips the
      dated file name; record_wecamp reads the real URL (with the stream key)
      from the environment, keeping the key out of the log. */
   rec->enable = true;
   strlcpy(rec->path, "wecamp", sizeof(rec->path));
   if (!recording_init()) {
      RARCH_ERR("[WE Camp]: could not start the stream output\n");
      rec->enable  = false;
      rec->path[0] = '\0';
   }
#endif
}

static void kailleraBroadcasterRecordStop(void) {
   recording_state_t *rec = recording_state_get_ptr();
   if (rec->data)
      recording_deinit(); /* waits for ffmpeg to flush and close the stream */
   rec->enable  = false;
   rec->path[0] = '\0';
}

/* Called at the top of every core_run(). */
void kailleraBroadcasterStartIfRequested(void) {
#ifdef _WIN32
   if (!kailleraBroadcasterEnabled())
      return;

   if (!s_bc_started) {
      char session_id[256] = {0};
      char room_name[256] = "WE Camp";
      s_bc_started  = true;
      s_bc_start_ms = GetTickCount64();
      if (!GetEnvironmentVariableA("WECAMP_WATCH_SESSION_ID", session_id, sizeof(session_id))) {
         RARCH_ERR("[WE Camp]: WECAMP_WATCH_SESSION_ID is not set\n");
         kailleraBroadcasterQuit("no session to watch");
         return;
      }
      if (!GetEnvironmentVariableA("WECAMP_WATCH_ROOM", room_name, sizeof(room_name)))
         strcpy(room_name, "WE Camp");
      {
         char v[32];
         if (GetEnvironmentVariableA("WECAMP_BROADCAST_FROM_FRAME", v, sizeof(v)))
            s_bc_from_frame = (unsigned)strtoul(v, NULL, 10);
         if (GetEnvironmentVariableA("WECAMP_BROADCAST_CHECKPOINT", v, sizeof(v)))
            s_bc_checkpoint = (unsigned)strtoul(v, NULL, 10);
      }
      /* The memory cards the card's savestate was taken with, before the
         core loads the Watch Live's ones. */
      if (s_bc_checkpoint)
         kailleraSyncMemcardsReadyHook = kailleraBroadcasterCardsReady;
      if (!GetEnvironmentVariableA("WECAMP_CONTROL_FILE", s_bc_control, sizeof(s_bc_control)))
         s_bc_control[0] = '\0';
      RARCH_LOG("[WE Camp]: broadcaster starting Watch Live session %s (%s), stream from frame %u (card savestate %u)\n",
            session_id, room_name, s_bc_from_frame, s_bc_checkpoint);
      /* The DLL's headless loop reads the same variables and starts Watch Live. */
      LoadKaillera();
      if (kailleraWatchSessionF == NULL)
         RARCH_ERR("WE Camp broadcaster: DLL does not provide direct Watch Live support\n");
      return;
   }

   if (kailleraNetplay) {
      s_bc_game_seen = true;
      /* The card's savestate: the match from its start, at 1x right away. */
      if (s_bc_checkpoint && !s_bc_checkpoint_tried) {
         s_bc_checkpoint_tried = true;
         if (kailleraBroadcasterLoadCheckpoint(s_bc_checkpoint))
            s_bc_from_frame = 0;
      }
      if (!s_bc_rec_tried) {
         if ((unsigned)current_core_frame < s_bc_from_frame) {
            /* Catching up to the kickoff: as fast as the CPU goes, nothing
               streamed (record_wecamp also drops fast-forward frames). */
            PlaybackSetFastForward(true);
            s_bc_ff = true;
         } else {
            if (s_bc_ff) {
               PlaybackSetFastForward(false);
               s_bc_ff = false;
            }
            s_bc_rec_tried = true; /* one attempt per process/game */
            kailleraBroadcasterRecordStart();
         }
      }
      if (s_bc_control[0] && (current_core_frame % 60) == 0)
         kailleraBroadcasterReadControl();
      if (s_bc_has_stop && !s_bc_stopping && (unsigned)current_core_frame >= s_bc_stop_frame) {
         /* The match is over on the site: end like the session ended
            (stream closed cleanly, then quit). */
         s_bc_stopping = true;
         RARCH_LOG("[WE Camp]: reached stop frame %u\n", s_bc_stop_frame);
         EndKailleraGame();
      }
   }
   else if (!s_bc_game_seen) {
      /* The session never started (wrong id, already over, server down):
         don't stay open forever. */
      char v[16];
      ULONGLONG limit_s = 120;
      if (GetEnvironmentVariableA("WECAMP_BROADCASTER_START_TIMEOUT", v, sizeof(v)) && atoi(v) > 0)
         limit_s = (ULONGLONG)atoi(v);
      if (GetTickCount64() - s_bc_start_ms > limit_s * 1000) {
         s_bc_game_seen = true; /* quit once */
         kailleraBroadcasterQuit("the Watch Live game did not start in time");
      }
   }
#endif
}

int kailleraSyncData(void* value, const int len) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return client.gameplay.syncData(value, len);
#else
   return kailleraModifyPlayValuesF(value, len);
#endif
}

/* retry-connect targets the classic kailleraclient.dll API only for now (see
   kaillera-client's kcore/kaillera_retryconnect.h) - no-ops on the n02/Open
   Kaillera path, which has its own (unused here) extension points. */
bool kailleraRetryConnectCanControl() {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return false;
#else
   return (kailleraRetryConnectCanControlF != NULL) && (kailleraRetryConnectCanControlF() != 0);
#endif
}

void kailleraRetryConnectNotify(int action) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   (void)action;
#else
   if (kailleraRetryConnectNotifyLocalControlF != NULL)
      kailleraRetryConnectNotifyLocalControlF(action, (int)current_core_frame);
#endif
}

void kailleraRetryConnectRefreshPlaybackMode() {
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   kailleraPlaybackMode = (kailleraIsPlaybackModeF != NULL) && (kailleraIsPlaybackModeF() != 0);
#endif
}

bool kailleraRetryConnectActive() {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return false;
#else
   return (kailleraRetryConnectActiveF != NULL) && (kailleraRetryConnectActiveF() != 0);
#endif
}

void kailleraRetryConnectUploadState(const void* data, int size) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   (void)data; (void)size;
#else
   if (kailleraRetryConnectUploadStateF != NULL)
      kailleraRetryConnectUploadStateF(data, size);
#endif
}

int kailleraRetryConnectDownloadState(void* outBuffer, int bufferCap, int* outFrameIndex) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   (void)outBuffer; (void)bufferCap; (void)outFrameIndex;
   return -1;
#else
   if (kailleraRetryConnectDownloadStateF == NULL)
      return -1;
   return kailleraRetryConnectDownloadStateF(outBuffer, bufferCap, outFrameIndex);
#endif
}

/* Host-only local rewind support (toolbar "Rebobinar" button) - see
   kaillera.h and the retry-connect checkpoint ring further below. */
static int kailleraRetryConnectGetFrameIndex(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return -1;
#else
   if (kailleraRetryConnectGetFrameIndexF == NULL)
      return -1;
   return kailleraRetryConnectGetFrameIndexF();
#endif
}

/* See kaillera.h. A Reconectar's replay: the records played so far, this
   frame's included - the match's own frame number for this input, so the
   original's masked frames stay masked (a replay from the start) and a saved
   point's never are. */
void kailleraInputMaskUpdate(void) {
   int at;
   if (kailleraInputMaskOff)
      kailleraInputMaskNow = false;
   else if (kailleraRetryConnectActive() && (at = kailleraRetryConnectGetFrameIndex()) >= 0)
      kailleraInputMaskNow = at <= INIT_FRAMES;
   else
      kailleraInputMaskNow = current_core_frame <= INIT_FRAMES;
}

static int kailleraRetryConnectGetTotalFrames(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return -1;
#else
   if (kailleraRetryConnectGetTotalFramesF == NULL)
      return -1;
   return kailleraRetryConnectGetTotalFramesF();
#endif
}

static void kailleraRetryConnectSeekLocal(int frame_index) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   (void)frame_index;
#else
   if (kailleraRetryConnectSeekLocalF != NULL)
      kailleraRetryConnectSeekLocalF(frame_index);
#endif
}

static int kailleraPlaybackGetFrameIndex(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return -1;
#else
   if (kailleraPlaybackGetFrameIndexF == NULL)
      return -1;
   return kailleraPlaybackGetFrameIndexF();
#endif
}

static void kailleraPlaybackSeekToFrame(int frame) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   (void)frame;
#else
   if (kailleraPlaybackSeekToFrameF != NULL)
      kailleraPlaybackSeekToFrameF(frame);
#endif
}

static int kailleraPlaybackGetTotalFrames(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return -1;
#else
   if (kailleraPlaybackGetTotalFramesF == NULL)
      return -1;
   return kailleraPlaybackGetTotalFramesF();
#endif
}

// Same action as the Player dialog's own "Stop" button.
static void kailleraPlaybackStop(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
#else
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   if (runloop_st->flags & RUNLOOP_FLAG_PAUSED)
      command_event(CMD_EVENT_UNPAUSE, NULL); /* unpause first - stopping while paused left things in a bad state */
   if (kailleraPlaybackStopF != NULL)
      kailleraPlaybackStopF();
#endif
}

/* "Ir direto para o Ao Vivo!" (Watch Live toolbar) - spectator-side wrappers.
   See kaillera.h's own doc comments and PB_BTN_GOLIVE below for how these
   three get used together. */
static int kailleraWatchRequestState(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return 0;
#else
   return (kailleraWatchRequestStateF != NULL) && (kailleraWatchRequestStateF() != 0);
#endif
}
static int kailleraWatchStateReady(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return 0;
#else
   return (kailleraWatchStateReadyF != NULL) && (kailleraWatchStateReadyF() != 0);
#endif
}
static int kailleraWatchDownloadState(void* outBuffer, int bufferCap, int* outFrameIndex, int* outByteOffset) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   (void)outBuffer; (void)bufferCap; (void)outFrameIndex; (void)outByteOffset;
   return -1;
#else
   if (kailleraWatchDownloadStateF == NULL)
      return -1;
   return kailleraWatchDownloadStateF(outBuffer, bufferCap, outFrameIndex, outByteOffset);
#endif
}
static void kailleraWatchJumpToLive(int frameIndex, int byteOffset) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   (void)frameIndex; (void)byteOffset;
#else
   if (kailleraWatchJumpToLiveF != NULL)
      kailleraWatchJumpToLiveF(frameIndex, byteOffset);
#endif
}
/* Right after an "Ir ao vivo!" jump the DLL refuses another state request
   until the spectator pauses or rewinds (kaillera-client's
   player_watch_golive_locked()) - an older DLL has no such lock. */
static bool kailleraWatchGoLiveLocked(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return false;
#else
   return (kailleraWatchGoLiveLockedF != NULL) && (kailleraWatchGoLiveLockedF() != 0);
#endif
}

#if !defined(N02_WIN32) && !defined(N02_LINUX)
/* "Ir direto para o Ao Vivo!" - frontend-side state that a core savestate
   doesn't cover but that still decides what the core sees: which recorded
   input slot feeds each player (players[], rewritten by the "!swap"/"!take"/
   "!reset" chat commands - see kailleraChatReceivedCallback() and core_run()'s
   kReceivedCommand handling) plus the swap command's own debounce counter. A
   spectator replaying from frame 0 rebuilds both by replaying those same
   commands, but one jumping straight to a host's state skips over them - so
   the host appends them to the uploaded state and the spectator restores
   them right after core_unserialize().

   Appended to the state blob rather than sent separately so kaillera-client
   needs no change for it: an older spectator just gets the blob truncated to
   its own core_serialize_size() buffer (n02_watch_download_state() copies
   min(size, capacity)) and never sees the trailer; an older host just sends
   none. */
#define WATCH_STATE_TRAILER_MAGIC 0x314D504B /* "KPM1" */
typedef struct {
   unsigned magic;
   int      num_players;
   int      swap_cntr;
   int      player_number[MAX_INPUTS];
} watch_state_trailer_t;

static void WatchStateTrailerFill(void *dst) {
   watch_state_trailer_t t;
   int i;
   memset(&t, 0, sizeof(t));
   t.magic       = WATCH_STATE_TRAILER_MAGIC;
   t.num_players = kNumPlayers;
   t.swap_cntr   = kaillera_swap_cntr;
   for (i = 0; i < MAX_INPUTS; i++)
      t.player_number[i] = players[i].playerNumber;
   memcpy(dst, &t, sizeof(t)); /* dst sits right after the state bytes - not necessarily aligned */
}

static void WatchStateTrailerApply(const void *src) {
   watch_state_trailer_t t;
   int i;
   memcpy(&t, src, sizeof(t));
   if (t.magic != WATCH_STATE_TRAILER_MAGIC || t.num_players != kNumPlayers)
      return;
   for (i = 0; i < MAX_INPUTS; i++) {
      if (t.player_number[i] < 0 || t.player_number[i] >= MAX_INPUTS)
         return; /* corrupt - keep our own mapping rather than index out of netjoy_ex */
   }
   for (i = 0; i < MAX_INPUTS; i++)
      players[i].playerNumber = t.player_number[i];
   kaillera_swap_cntr = t.swap_cntr;
}

#endif

/* "Ir direto para o Ao Vivo!" - host-side half, called from
   kailleraRetryConnectFrameTick()'s call site in runloop.c every
   kailleraNetplay frame (cheap - kaillera-client's side never blocks, both
   the request poll and the upload run on its own background thread).
   Captures a state the moment a spectator's request is seen - no pause
   needed, this host is playing live, not idle (unlike retry-connect's
   kailleraRetryConnectCaptureAndSendState(), which this otherwise mirrors
   closely). Must stay ahead of this frame's kailleraSyncData() in
   core_run(): kaillera-client pairs the state with the stream offset of the
   next input to be pushed, which is only this state's own next input if
   that one hasn't gone through yet. */
void kailleraWatchServiceStateRequest(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   /* no-op - see kailleraRetryConnectCanControl() above */
#else
   size_t state_size;
   void  *state_buf;

   if (kailleraStreamCheckStateRequestedF == NULL || kailleraStreamCheckStateRequestedF() == 0)
      return;

   state_size = core_serialize_size();
   state_buf  = state_size ? malloc(state_size + sizeof(watch_state_trailer_t)) : NULL;
   if (state_buf == NULL)
      return;

   {
      retro_ctx_serialize_info_t info;
      info.data       = state_buf;
      info.data_const = NULL;
      info.size       = state_size;
      if (core_serialize(&info) && kailleraStreamUploadStateF != NULL) {
         WatchStateTrailerFill((char*)state_buf + state_size);
         /* current_core_frame (kaillera.h) is already ticking for any
            kailleraNetplay session (runloop.c's core_run()), not just
            retry-connect - and the value only needs to be locally
            meaningful on the receiving end anyway (see
            n02_stream_upload_state()'s own doc comment). */
         kailleraStreamUploadStateF((int)current_core_frame, state_buf, (int)(state_size + sizeof(watch_state_trailer_t)));
      }
   }
   free(state_buf);
#endif
}

/* Placar ao vivo / WE Camp broadcaster: the start of a match's card (its
   settings screen, a Repeat or its kickoff - kailleraSyncCheckpointWanted())
   gets a savestate, taken here - the top of the frame after it, exactly where
   kailleraWatchServiceStateRequest() takes its own, so the DLL pairs it with
   the stream offset of the next input (n02_stream_upload_state()'s rule).
   The DLL uploads it only from the PC sending the Stream ao vivo; the
   broadcaster loads it and plays the match from there at normal speed
   instead of fast-forwarding the session from its first frame. */
/* After a card start's savestate + trailer: the match's memory cards as they
   are right then (the core writes every save to the card file at once) -
   KAILLERA_CARDS_MAGIC, which slots follow (bit 0 = slot 1, bit 1 = slot 2),
   then each of them, KAILLERA_CARD_SIZE bytes. The WE Camp broadcaster puts
   them in place before its core loads the cards: the state's memory card
   flag (the TIERES core) only comes back for the same card contents, and a
   save made earlier in the session (LOAD/SAVE STRATEGY...) isn't in the
   versions the Watch Live marker names. Only M. Card online games have them
   (kailleraSyncSaveDirectory()). */
#define KAILLERA_CARDS_MAGIC 0x44524354u /* "TCRD" */
#define KAILLERA_CARD_SIZE   (128 * 1024)

static size_t kailleraCheckpointCards(char *out) {
#ifdef _WIN32
   const char *dir = kailleraSyncSaveDirectory();
   uint32_t magic = KAILLERA_CARDS_MAGIC, slots = 0;
   size_t n = 8;
   int s;

   if (dir == NULL)
      return 0;
   for (s = 0; s < 2; s++) {
      char path[PATH_MAX_LENGTH];
      FILE *f;
      snprintf(path, sizeof(path), "%s\\pcsx-card%d.mcd", dir, s + 1);
      if ((f = fopen(path, "rb")) == NULL)
         continue; /* an empty slot */
      if (fread(out + n, 1, KAILLERA_CARD_SIZE, f) == KAILLERA_CARD_SIZE && fgetc(f) == EOF) {
         slots |= 1u << s;
         n     += KAILLERA_CARD_SIZE;
      }
      fclose(f);
   }
   if (!slots)
      return 0;
   memcpy(out, &magic, 4);
   memcpy(out + 4, &slots, 4);
   return n;
#else
   (void)out;
   return 0;
#endif
}

void kailleraWatchServiceCheckpoint(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   /* no-op - see kailleraRetryConnectCanControl() above */
#else
   size_t   state_size, size;
   char    *state_buf;
   unsigned card, frame = current_core_frame;

   if (s_rc_golive_checkpoint) {
      /* A Reconectar's first live frame (a card's start wanted now waits
         for the next frame, still taken with its own frame number). Its
         number in the Placar ao vivo's count - the one of the stop frame
         the site sends - restarts here (kailleraSyncLiveFrameOf()). */
      s_rc_golive_checkpoint = false;
      card  = KAILLERA_RECONNECT_CARD;
      frame = kailleraSyncLiveFrameOf(current_core_frame);
   }
   else
      card = kailleraSyncCheckpointWanted();

   if (!card || kailleraStreamUploadCheckpointF == NULL)
      return;

   state_size = core_serialize_size();
   state_buf  = state_size ? (char*)malloc(state_size + sizeof(watch_state_trailer_t)
         + 8 + 2 * KAILLERA_CARD_SIZE) : NULL;
   if (state_buf == NULL)
      return;

   {
      retro_ctx_serialize_info_t info;
      info.data       = state_buf;
      info.data_const = NULL;
      info.size       = state_size;
      if (core_serialize(&info)) {
         WatchStateTrailerFill(state_buf + state_size);
         size  = state_size + sizeof(watch_state_trailer_t);
         size += kailleraCheckpointCards(state_buf + size);
         kailleraStreamUploadCheckpointF((int)card, (int)frame, state_buf, (int)size);
      }
   }
   free(state_buf);
#endif
}

/* The WE Camp broadcaster's start (WECAMP_BROADCAST_CHECKPOINT): the
   savestate of the card's start the host's PC uploaded
   (kailleraWatchServiceCheckpoint() above) - downloaded once, when the
   Watch Live's memory cards are being prepared (its cards go in first) or
   at the session's first frame. */
static char *s_bc_ckpt_buf;
static int   s_bc_ckpt_n = -1, s_bc_ckpt_frame, s_bc_ckpt_offset;
static bool  s_bc_ckpt_fetched;

static bool kailleraBroadcasterFetchCheckpoint(void) {
#ifdef _WIN32
   size_t state_size = core_serialize_size();
   size_t cap;
   int tries;

   if (s_bc_ckpt_fetched)
      return s_bc_ckpt_n > 0;
   s_bc_ckpt_fetched = true;
   if (kailleraWatchDownloadCheckpointF == NULL) {
      RARCH_ERR("[WE Camp]: no card savestate support in the DLL - fast-forwarding\n");
      return false;
   }
   /* The core may not be loaded yet (the cards come before it): room for
      any PCSX-ReARMed state, as the server takes. */
   cap = (state_size ? state_size : 16 * 1024 * 1024) + sizeof(watch_state_trailer_t)
       + 8 + 2 * KAILLERA_CARD_SIZE;
   if ((s_bc_ckpt_buf = (char*)malloc(cap)) == NULL)
      return false;
   for (tries = 0; tries < 3 && s_bc_ckpt_n < 0; tries++) {
      if (tries)
         Sleep(2000);
      s_bc_ckpt_n = kailleraWatchDownloadCheckpointF((int)s_bc_checkpoint, s_bc_ckpt_buf, (int)cap,
            &s_bc_ckpt_frame, &s_bc_ckpt_offset);
   }
   if (s_bc_ckpt_n <= 0 || s_bc_ckpt_frame <= 0) {
      RARCH_ERR("[WE Camp]: card %u savestate not available - fast-forwarding\n", s_bc_checkpoint);
      s_bc_ckpt_n = -1;
      return false;
   }
   return true;
#else
   return false;
#endif
}

/* The cards block after the state + trailer (kailleraCheckpointCards()):
   where slot `s`'s card is in the buffer, or NULL. */
static const char *kailleraBroadcasterCheckpointCard(size_t state_size, int s) {
   size_t at = state_size + sizeof(watch_state_trailer_t);
   uint32_t magic, slots;
   int i;

   if (s_bc_ckpt_n < 0 || (size_t)s_bc_ckpt_n < at + 8)
      return NULL;
   memcpy(&magic, s_bc_ckpt_buf + at, 4);
   memcpy(&slots, s_bc_ckpt_buf + at + 4, 4);
   if (magic != KAILLERA_CARDS_MAGIC || !(slots & (1u << s)))
      return NULL;
   at += 8;
   for (i = 0; i < s; i++)
      if (slots & (1u << i))
         at += KAILLERA_CARD_SIZE;
   return at + KAILLERA_CARD_SIZE <= (size_t)s_bc_ckpt_n ? s_bc_ckpt_buf + at : NULL;
}

/* kailleraSyncMemcardsReadyHook: the Watch Live's cards (its marker's
   versions) are in `dir` - the savestate's go over them. The state's size
   isn't known yet (the core isn't loaded): found from the end of the
   buffer, the cards block being the last thing in it. */
static void kailleraBroadcasterCardsReady(const char *dir, unsigned empty_slots) {
#ifdef _WIN32
   size_t state_size = 0;
   int s, cards, written = 0;

   if (!kailleraBroadcasterFetchCheckpoint())
      return;
   /* The block of 2 cards, or of 1, at the end of the buffer. */
   for (cards = 2; cards >= 1 && !state_size; cards--) {
      size_t block = 8 + (size_t)cards * KAILLERA_CARD_SIZE;
      uint32_t magic, slots;
      if ((size_t)s_bc_ckpt_n < block + sizeof(watch_state_trailer_t))
         continue;
      memcpy(&magic, s_bc_ckpt_buf + s_bc_ckpt_n - block, 4);
      memcpy(&slots, s_bc_ckpt_buf + s_bc_ckpt_n - block + 4, 4);
      if (magic == KAILLERA_CARDS_MAGIC && ((slots & 1) ? 1 : 0) + ((slots & 2) ? 1 : 0) == cards)
         state_size = s_bc_ckpt_n - block - sizeof(watch_state_trailer_t);
   }
   for (s = 0; s < 2 && state_size; s++) {
      const char *data = kailleraBroadcasterCheckpointCard(state_size, s);
      char path[PATH_MAX_LENGTH];
      FILE *f;
      if (data == NULL || (empty_slots & (1u << s)))
         continue;
      snprintf(path, sizeof(path), "%s\\pcsx-card%d.mcd", dir, s + 1);
      if ((f = fopen(path, "wb")) != NULL) {
         if (fwrite(data, 1, KAILLERA_CARD_SIZE, f) == KAILLERA_CARD_SIZE)
            written++;
         fclose(f);
      }
   }
   RARCH_LOG("[WE Camp]: card %u savestate fetched (%d bytes): %d memory card(s) from it\n",
         s_bc_checkpoint, s_bc_ckpt_n, written);
#else
   (void)dir; (void)empty_slots;
#endif
}

/* Applied like "Ir ao vivo!"'s (WatchGoLiveApply()) - then the frame
   counter goes on in the host's numbering, the one of the stop frame the
   site sends (the next frame run is the host's frame_index, the first one
   the state hasn't applied). false = fast-forward instead. */
static bool kailleraBroadcasterLoadCheckpoint(unsigned card) {
#ifdef _WIN32
   size_t state_size = core_serialize_size();
   retro_ctx_serialize_info_t info;

   if (state_size == 0 || !kailleraBroadcasterFetchCheckpoint())
      return false;
   /* state_size alone = a host build older than watch_state_trailer_t */
   if ((size_t)s_bc_ckpt_n < state_size) {
      RARCH_ERR("[WE Camp]: card %u savestate too short (%d bytes) - fast-forwarding\n", card, s_bc_ckpt_n);
      return false;
   }
   info.data_const = s_bc_ckpt_buf;
   info.data       = NULL;
   info.size       = state_size;
   if (!core_unserialize(&info)) {
      RARCH_ERR("[WE Camp]: card %u savestate did not load - fast-forwarding\n", card);
      return false;
   }
   if ((size_t)s_bc_ckpt_n >= state_size + sizeof(watch_state_trailer_t))
      WatchStateTrailerApply(s_bc_ckpt_buf + state_size);
   kailleraWatchJumpToLive(s_bc_ckpt_frame, s_bc_ckpt_offset);
   current_core_frame = (unsigned)s_bc_ckpt_frame - 1; /* core_run() counts it up before the frame */
   RARCH_LOG("[WE Camp]: started from card %u's savestate (host frame %d, stream offset %d)\n",
         card, s_bc_ckpt_frame, s_bc_ckpt_offset);
   free(s_bc_ckpt_buf);
   s_bc_ckpt_buf = NULL;
   s_bc_ckpt_n   = -1;
   return true;
#else
   (void)card;
   return false;
#endif
}

/* Checkpoint-based rewind ("Rebobinar") for solo "Reproducao de Replay",
   Watch Live and the retry-connect host. Deliberately NOT RetroArch's own
   built-in rewind (state_manager_check_rewind(), the RARCH_REWIND hotkey) -
   that needs an unbroken per-frame delta history kept continuously from the
   moment rewind is armed, which doesn't fit well with content fed by a
   kaillera-style pseudo core_run() and would cost memory the whole time
   playback runs, for a feature only used occasionally. This is coarser but
   far cheaper: a full core_serialize() snapshot every ..._INTERVAL_FRAMES of
   actual replay content (the reader's own frame count, not wall-clock time,
   so spacing stays consistent whatever speed the user is fast-forwarding
   at), the last CHECKPOINT_COUNT of them kept in frame order. */
#define PLAYBACK_CHECKPOINT_INTERVAL_FRAMES 600 /* ~10s at 60fps */
#define RC_CHECKPOINT_INTERVAL_FRAMES 600       /* same spacing for retry-connect */
#define CHECKPOINT_COUNT 10

/* A press never loads anything by itself: it only goes one checkpoint
   further back and says how far ("Rebobinar: voltar 20 s"), and the state is
   loaded once, REWIND_APPLY_DELAY_MS after the last press. Each press used to
   load a multi-MB state on the spot (in retry-connect also uploading it to
   every peer), so hammering the button stacked load after load. And a
   checkpoint less than REWIND_MIN_BACK_FRAMES behind the current position is
   never a target: the first press after a rewind used to land on the
   checkpoint taken right where that rewind had settled - i.e. nowhere -
   until pressed again. */
#define REWIND_APPLY_DELAY_MS 800
#define REWIND_MIN_BACK_FRAMES (3 * 60)

typedef struct {
   void  *data;
   size_t size;
   int    frame_index;
} PlaybackCheckpoint;

typedef struct {
   PlaybackCheckpoint cp[CHECKPOINT_COUNT]; /* oldest first, frame_index ascending */
   int count;
   int last_frame; /* frame of the last capture (or the session's first frame); -1 = nothing seen yet */
} CheckpointRing;

/* Solo Playback/Watch Live vs the retry-connect host: mutually exclusive
   modes, but with independent lifetimes (kailleraRetryConnectActive() vs "is
   static Playback"), so each keeps its own ring. */
static CheckpointRing s_pb_ring = { { { NULL, 0, 0 } }, 0, -1 };
static CheckpointRing s_rc_ring = { { { NULL, 0, 0 } }, 0, -1 };

/* The pending Rebobinar selection - only one mode is ever active. */
static int   s_rw_steps = 0; /* checkpoints back from the current position; 0 = nothing pending */
static DWORD s_rw_apply_at = 0;
static bool  s_pb_virtual_rewind_request = false; /* one-shot flag set by the on-screen toolbar's Rewind button - see kailleraPlaybackRewindTick() */

static void CheckpointRingReset(CheckpointRing *r) {
   int i;
   for (i = 0; i < r->count; i++)
      free(r->cp[i].data);
   memset(r, 0, sizeof(*r));
   r->last_frame = -1;
   s_rw_steps    = 0;
   s_rw_apply_at = 0;
}

static void CheckpointRingMaybeCapture(CheckpointRing *r, int frame_index, int interval) {
   size_t state_size;
   void *state_buf;
   retro_ctx_serialize_info_t info;

   if (frame_index < 0)
      return;
   if (r->last_frame < 0) {
      r->last_frame = frame_index; /* first frame seen this session - anchor from here, nothing to capture yet */
      return;
   }
   if (frame_index - r->last_frame < interval)
      return;

   state_size = core_serialize_size();
   if (state_size == 0 || (state_buf = malloc(state_size)) == NULL)
      return;
   info.data       = state_buf;
   info.data_const = NULL;
   info.size       = state_size;
   if (!core_serialize(&info)) {
      free(state_buf);
      return;
   }

   /* Anything at or after this frame is a stretch we rewound past and are
      now playing over again - drop it, so the ring stays in frame order. */
   while (r->count > 0 && r->cp[r->count - 1].frame_index >= frame_index)
      free(r->cp[--r->count].data);
   if (r->count == CHECKPOINT_COUNT) {
      free(r->cp[0].data);
      memmove(&r->cp[0], &r->cp[1], sizeof(r->cp[0]) * (CHECKPOINT_COUNT - 1));
      r->count--;
   }
   r->cp[r->count].data        = state_buf;
   r->cp[r->count].size        = state_size;
   r->cp[r->count].frame_index = frame_index;
   r->count++;
   r->last_frame = frame_index;
}

/* The `steps`-th checkpoint (1 = newest) at least REWIND_MIN_BACK_FRAMES
   behind current_frame, or NULL if there aren't that many. */
static PlaybackCheckpoint *CheckpointRingTarget(CheckpointRing *r, int current_frame, int steps) {
   int i;
   for (i = r->count - 1; i >= 0; i--) {
      if (r->cp[i].data != NULL && r->cp[i].frame_index <= current_frame - REWIND_MIN_BACK_FRAMES && --steps == 0)
         return &r->cp[i];
   }
   return NULL;
}

/* One press of Rebobinar (Left, or the toolbar button) - see
   REWIND_APPLY_DELAY_MS for why this only selects. */
static void RewindPress(CheckpointRing *r, int current_frame) {
   PlaybackCheckpoint *cp = CheckpointRingTarget(r, current_frame, s_rw_steps + 1);
   char msg[96];

   if (cp != NULL)
      s_rw_steps++;
   else if (s_rw_steps == 0) {
      runloop_msg_queue_push("Nao posso voltar mais do que isso ;(", 0, 90, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
      return;
   } else
      cp = CheckpointRingTarget(r, current_frame, s_rw_steps); /* already as far back as it goes - stay there */

   s_rw_apply_at = GetTickCount() + REWIND_APPLY_DELAY_MS;
   if (s_rw_apply_at == 0)
      s_rw_apply_at = 1;
   snprintf(msg, sizeof(msg), "Rebobinar: voltar %d s%s", (current_frame - cp->frame_index + 30) / 60,
         CheckpointRingTarget(r, current_frame, s_rw_steps + 1) ? " (aperte de novo para voltar mais)" : " (o maximo)");
   runloop_msg_queue_push(msg, 0, 90, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
}

/* Loads the pending selection once the presses have stopped for
   REWIND_APPLY_DELAY_MS - runs paused too. `apply` does the actual load and
   returns false if it failed. */
static void RewindTick(CheckpointRing *r, int current_frame, bool (*apply)(PlaybackCheckpoint *cp)) {
   PlaybackCheckpoint *cp;
   char msg[64];

   if (s_rw_steps == 0 || (LONG)(GetTickCount() - s_rw_apply_at) < 0)
      return;
   cp = CheckpointRingTarget(r, current_frame, s_rw_steps);
   s_rw_steps    = 0;
   s_rw_apply_at = 0;
   if (cp == NULL || !apply(cp))
      return;
   r->last_frame = cp->frame_index; /* periodic capture spacing resumes from here */
   snprintf(msg, sizeof(msg), "Voltou %d s.", (current_frame - cp->frame_index + 30) / 60);
   runloop_msg_queue_push(msg, 0, 90, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
}

/* Solo Playback / Watch Live: load it and re-anchor the reader to its exact
   frame. Deliberately doesn't touch pause state either way - keeps playing
   right on if it was already running, and stays put if the user had paused
   first to scrub through checkpoints. */
static bool PlaybackApplyCheckpoint(PlaybackCheckpoint *cp) {
   retro_ctx_serialize_info_t info;
   info.data_const = cp->data;
   info.data       = NULL;
   info.size       = cp->size;
   if (!core_unserialize(&info))
      return false;
   kailleraPlaybackSeekToFrame(cp->frame_index);
   return true;
}

// Called by the on-screen playback toolbar's Rewind button (mouse click) -
// consumed exactly like a real Left keypress by kailleraPlaybackRewindTick()
// below, just via a flag instead of GetAsyncKeyState().
static void kailleraPlaybackRequestRewind(void) {
   s_pb_virtual_rewind_request = true;
}

static void PlaybackRewindReset(void) {
   CheckpointRingReset(&s_pb_ring);
}

static void RetryConnectCheckpointReset(void) {
   CheckpointRingReset(&s_rc_ring);
}

static void RetryConnectCheckpointMaybeCapture(int frame_index) {
   CheckpointRingMaybeCapture(&s_rc_ring, frame_index, RC_CHECKPOINT_INTERVAL_FRAMES);
}

/* Retry-connect host: load locally (core_unserialize() +
   kailleraRetryConnectSeekLocal()), then re-use the existing
   kailleraRetryConnectUploadState() hand-off to broadcast it - every peer
   converges via the SAME RC_ACTION_STATE_READY path a normal Pause already
   uses, no peer-side changes needed. */
static bool RetryConnectApplyCheckpoint(PlaybackCheckpoint *cp) {
   retro_ctx_serialize_info_t info;
   if (!kailleraRetryConnectCanControl())
      return false;
   info.data_const = cp->data;
   info.data       = NULL;
   info.size       = cp->size;
   if (!core_unserialize(&info))
      return false;
   kailleraRetryConnectSeekLocal(cp->frame_index);
   kailleraRetryConnectUploadState(cp->data, (int)cp->size);
   return true;
}

/* Host-only: the toolbar's Rebobinar in retry-connect - same select-then-
   apply flow as solo Playback's (applied by kailleraRetryConnectToolbarTick()). */
static void RetryConnectRequestRewind(void) {
   int current_frame;
   if (!kailleraRetryConnectCanControl())
      return;
   current_frame = kailleraRetryConnectGetFrameIndex();
   if (current_frame >= 0)
      RewindPress(&s_rc_ring, current_frame);
}

/* On-screen mouse-clickable control toolbar for solo "Reproducao de Replay" -
   a small always-on-top window (owned by the main RetroArch window, not a
   true child, so it survives the game window resizing/moving and follows
   its z-order) drawn entirely with GDI rather than built from standard
   BUTTON controls, so the "Avancar (segure)" button can implement genuine
   press-and-hold semantics (WM_LBUTTONDOWN starts fast-forward, WM_LBUTTONUP
   or losing mouse capture stops it) with the same code path as the other
   three simple-click buttons, instead of needing to subclass a stock button
   just to see raw mouse events.
   NOTE: sits behind the game view if RetroArch is running in exclusive
   (not windowed/borderless) fullscreen - D3D/GL exclusive fullscreen owns
   the whole display output, and no other top-level window (topmost or not)
   can paint over it. Works normally in windowed or borderless fullscreen. */
#if !defined(N02_WIN32) && !defined(N02_LINUX)

#define PB_TOOLBAR_CLASS "N02PlaybackToolbar"
#define PB_TOOLBAR_BTN_COUNT 6
#define PB_TOOLBAR_BTN_W 52
#define PB_TOOLBAR_BTN_H 42
#define PB_TOOLBAR_PAD 4
#define PB_TOOLBAR_PROGRESS_H 10
#define PB_TOOLBAR_W (PB_TOOLBAR_BTN_W * PB_TOOLBAR_BTN_COUNT + PB_TOOLBAR_PAD * (PB_TOOLBAR_BTN_COUNT + 1))
#define PB_TOOLBAR_H (PB_TOOLBAR_PROGRESS_H + PB_TOOLBAR_PAD + PB_TOOLBAR_BTN_H + PB_TOOLBAR_PAD * 2)
#define PB_TOOLBAR_ALPHA 210 /* out of 255 - "certa transparencia" over the game view */

enum { PB_BTN_REWIND = 0, PB_BTN_PAUSE, PB_BTN_HOLDFF, PB_BTN_TOGGLEFF, PB_BTN_STOP, PB_BTN_GOLIVE };

static HWND s_pb_toolbar = NULL;
static HWND s_pb_tooltip = NULL;
static int  s_pb_toolbar_hover = -1;
static bool s_pb_toolbar_holdff_down = false;

/* "Ir direto para o Ao Vivo!" (PB_BTN_GOLIVE) - Watch Live only (see
   kailleraPlaybackRewindTick()'s is_static_playback check, which now also
   covers Watch Live - true whenever kailleraPlaybackGetTotalFrames() <= 0,
   i.e. no fixed total, unlike static local-file Playback). Greyed out only
   while a request is in flight, and right after a jump until the spectator
   pauses or rewinds (kailleraWatchGoLiveLocked()) - the spectator may be
   behind the host even right after "Acompanhar ao vivo!" (the initial
   catch-up from frame 0 isn't instant), so there's no reliable "already at
   the live edge" state to disable it on. */
static bool s_watch_golive_pending = false; /* request sent, waiting on the host */
#define WATCH_GOLIVE_POLL_INTERVAL_MS 1000
#define WATCH_GOLIVE_TIMEOUT_MS 15000 /* host polls every ~3s (n02_stream.cpp) - well clear of that */

/* Click -> "Indo ao vivo em 5..." ... "1..." while waiting on the host ->
   "Voce agora esta AO VIVO!" the moment the state is loaded - the count
   stops there rather than holding a state that's already here (every
   second held is a second further behind live). Past zero it's "Aguardando
   o host..." until the state arrives. */
#define WATCH_GOLIVE_COUNTDOWN_S 5
static DWORD s_watch_golive_started = 0;
static int   s_watch_golive_shown = -1; /* last second announced; 0 = "Aguardando o host..." */

/* The wait itself - ready poll, then the multi-MB download - runs on a
   worker thread: on the main thread every one of those blocking HTTP calls
   froze the picture, countdown included. The main thread only reads
   `status` and, once it's no longer GOLIVE_JOB_RUNNING, owns everything
   else again. */
enum { GOLIVE_JOB_RUNNING = 0, GOLIVE_JOB_OK, GOLIVE_JOB_FAILED, GOLIVE_JOB_TIMEOUT, GOLIVE_JOB_CANCELLED };
typedef struct {
   volatile LONG status;
   volatile LONG cancel; /* the Watch Live session ended - drop the result */
   void  *buf;
   size_t cap;
   int    n;
   int    frame_index;
   int    byte_offset;
} watch_golive_job_t;
static watch_golive_job_t s_golive_job;

static DWORD WINAPI WatchGoLiveWorker(LPVOID arg) {
   watch_golive_job_t *job = (watch_golive_job_t*)arg;
   DWORD deadline = GetTickCount() + WATCH_GOLIVE_TIMEOUT_MS;
   LONG result = GOLIVE_JOB_TIMEOUT;

   while ((LONG)(GetTickCount() - deadline) < 0) {
      if (job->cancel) {
         result = GOLIVE_JOB_CANCELLED;
         break;
      }
      if (kailleraWatchStateReady()) {
         job->n = kailleraWatchDownloadState(job->buf, (int)job->cap, &job->frame_index, &job->byte_offset);
         result = (job->n > 0) ? GOLIVE_JOB_OK : GOLIVE_JOB_FAILED;
         break;
      }
      Sleep(WATCH_GOLIVE_POLL_INTERVAL_MS);
   }
   InterlockedExchange(&job->status, result);
   return 0;
}

/* PB_BTN_GOLIVE click: asks the host for a state and starts the countdown.
   False if the request couldn't be made (nothing left running). */
static bool WatchGoLiveStart(void) {
   size_t state_size = core_serialize_size();
   HANDLE worker;

   if (!state_size)
      return false;
   memset(&s_golive_job, 0, sizeof(s_golive_job)); /* status = GOLIVE_JOB_RUNNING */
   s_golive_job.cap = state_size + sizeof(watch_state_trailer_t);
   s_golive_job.buf = malloc(s_golive_job.cap);
   if (s_golive_job.buf == NULL)
      return false;
   if (!kailleraWatchRequestState()
         || (worker = CreateThread(NULL, 0, WatchGoLiveWorker, &s_golive_job, 0, NULL)) == NULL) {
      free(s_golive_job.buf);
      s_golive_job.buf = NULL;
      return false;
   }
   CloseHandle(worker);

   s_watch_golive_pending = true;
   s_watch_golive_started = GetTickCount();
   s_watch_golive_shown = -1;
   return true;
}

/* Mirrors the FASTMOTION hotkey block's own on/off transitions exactly
   (runloop.c, "Check fastmotion hotkeys") - shared by both FF toolbar
   buttons below instead of duplicating that logic per-button. */
static void PlaybackSetFastForward(bool on) {
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   input_driver_state_t *input_st = input_state_get_ptr();
   video_driver_state_t *video_st = video_state_get_ptr();
   settings_t *settings = config_get_ptr();
   bool currently_on = (runloop_st->flags & RUNLOOP_FLAG_FASTMOTION) ? true : false;

   if (on == currently_on)
      return;

   if (on) {
      input_st->flags |= INP_FLAG_NONBLOCKING;
      runloop_st->flags |= RUNLOOP_FLAG_FASTMOTION;
      command_event(CMD_EVENT_SET_FRAME_LIMIT, NULL);
   } else {
      input_st->flags &= ~INP_FLAG_NONBLOCKING;
      runloop_st->flags &= ~RUNLOOP_FLAG_FASTMOTION;
      runloop_st->fastforward_after_frames = 1;
   }
   driver_set_nonblock_state();
   if (!on && settings->bools.frame_time_counter_reset_after_fastforwarding)
      video_st->frame_time_count = 0;
}

static void PlaybackTogglePause(void) {
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   if (runloop_st->flags & RUNLOOP_FLAG_PAUSED)
      command_event(CMD_EVENT_UNPAUSE, NULL);
   else {
      kailleraPinCachedFrame(); /* before fast-forward goes off - see there */
      PlaybackSetFastForward(false); /* wouldn't make sense to still be fast-forwarding once paused */
      command_event(CMD_EVENT_PAUSE, NULL);
   }
}

/* Host-only: same effect as the native Pause hotkey's retry-connect branch
   (runloop.c) - factored out here so the toolbar's Pause button can share it
   without duplicating the stop-FF + pause + broadcast sequence. */
static void RetryConnectTogglePause(void) {
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   if (!kailleraRetryConnectCanControl())
      return;
   if (runloop_st->flags & RUNLOOP_FLAG_PAUSED)
      command_event(CMD_EVENT_UNPAUSE, NULL);
   else {
      kailleraPinCachedFrame(); /* before fast-forward goes off - see there */
      PlaybackSetFastForward(false); /* wouldn't make sense to still be fast-forwarding once paused */
      command_event(CMD_EVENT_PAUSE, NULL);
      kailleraRetryConnectCaptureAndSendState();
   }
}

/* Forward declarations - both defined further below, once s_rc_seq exists.
   Let the toolbar (defined here, well before that point in the file) start/
   check the go-live hand-off without moving that whole state machine up
   here. */
static void RetryConnectRequestGoLive(void);
static bool RetryConnectSelectReady(void);

static void PlaybackToolbarButtonRect(int index, RECT *out) {
   out->left = PB_TOOLBAR_PAD + index * (PB_TOOLBAR_BTN_W + PB_TOOLBAR_PAD);
   out->top = PB_TOOLBAR_PROGRESS_H + PB_TOOLBAR_PAD * 2;
   out->right = out->left + PB_TOOLBAR_BTN_W;
   out->bottom = out->top + PB_TOOLBAR_BTN_H;
}

static void PlaybackToolbarProgressRect(RECT *out) {
   out->left = PB_TOOLBAR_PAD;
   out->top = PB_TOOLBAR_PAD;
   out->right = PB_TOOLBAR_W - PB_TOOLBAR_PAD;
   out->bottom = out->top + PB_TOOLBAR_PROGRESS_H;
}

/* Tooltip text for each button - describes the action and matches the
   actual configured keys for this deployment's retroarch.cfg
   (input_pause_toggle=p, input_hold_fast_forward=l, input_toggle_fast_forward=space).
   Static/state-independent text (covers both Pause and Continuar in one
   line) rather than trying to keep a live tooltip in sync with the icon. */
static const char *PlaybackToolbarButtonTooltip(int index) {
   switch (index) {
   case PB_BTN_REWIND:   return "Rebobinar (Seta esquerda)";
   case PB_BTN_PAUSE:    return "Pausar / Continuar (P)";
   case PB_BTN_HOLDFF:   return "Avancar rapido - segure (L)";
   case PB_BTN_TOGGLEFF: return "Alternar velocidade do avanco rapido (Espaco)";
   case PB_BTN_STOP:     return "Parar a reproducao (Esc)";
   /* Shared with retry-connect's "Selecionar" (Enter, host-only, so re-uses
      the same physical toolbar window/slot) - text baked in once at toolbar
      creation (PlaybackToolbarCreateTooltip()), so it has to read sensibly
      in both contexts rather than being refreshed per-mode. */
   case PB_BTN_GOLIVE:   return "Ir ao vivo! / Selecionar (Enter)";
   default: return "";
   }
}

static void PlaybackDrawTriangleRight(HDC dc, int cx, int cy, int size, HBRUSH brush) {
   POINT pts[3];
   HGDIOBJ old_brush, old_pen;
   pts[0].x = cx - size / 2; pts[0].y = cy - size / 2;
   pts[1].x = cx - size / 2; pts[1].y = cy + size / 2;
   pts[2].x = cx + size / 2; pts[2].y = cy;
   old_brush = SelectObject(dc, brush);
   old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
   Polygon(dc, pts, 3);
   SelectObject(dc, old_pen);
   SelectObject(dc, old_brush);
}

static void PlaybackDrawTriangleLeft(HDC dc, int cx, int cy, int size, HBRUSH brush) {
   POINT pts[3];
   HGDIOBJ old_brush, old_pen;
   pts[0].x = cx + size / 2; pts[0].y = cy - size / 2;
   pts[1].x = cx + size / 2; pts[1].y = cy + size / 2;
   pts[2].x = cx - size / 2; pts[2].y = cy;
   old_brush = SelectObject(dc, brush);
   old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
   Polygon(dc, pts, 3);
   SelectObject(dc, old_pen);
   SelectObject(dc, old_brush);
}

static void PlaybackDrawBar(HDC dc, int cx, int cy, int w, int h, HBRUSH brush) {
   RECT r;
   r.left = cx - w / 2; r.right = cx + w / 2;
   r.top = cy - h / 2; r.bottom = cy + h / 2;
   FillRect(dc, &r, brush);
}

/* Watch Live only (see PB_BTN_GOLIVE's own comment above) - solo Playback
   has no live edge to jump to, so the button stays permanently disabled
   there. */
static bool IsWatchLive(void) {
   return kailleraPlaybackGetFrameIndex() >= 0 && kailleraPlaybackGetTotalFrames() <= 0;
}

static bool GoLiveEnabled(void) {
   return IsWatchLive() && !s_watch_golive_pending && !kailleraWatchGoLiveLocked();
}

/* "Ir ao vivo!" - the toolbar button and Enter (see
   kailleraPlaybackRewindTick()) do exactly the same thing. */
static void WatchGoLiveRequest(void) {
   if (!IsWatchLive() || s_watch_golive_pending)
      return;
   if (kailleraWatchGoLiveLocked())
      runloop_msg_queue_push("Voce ja esta ao vivo - aperte Pause ou Rebobinar para liberar o \"Ir ao vivo!\" de novo.", 0, 120, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
   else if (!WatchGoLiveStart())
      runloop_msg_queue_push("Nao foi possivel pedir o sync ao vivo agora - tente de novo em instantes.", 0, 90, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_ERROR);
}

static void PlaybackToolbarPaint(HWND hwnd) {
   PAINTSTRUCT ps;
   HDC dc;
   HBRUSH bg;
   RECT client;
   int i;
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   bool paused = (runloop_st->flags & RUNLOOP_FLAG_PAUSED) ? true : false;
   bool ff_on  = (runloop_st->flags & RUNLOOP_FLAG_FASTMOTION) ? true : false;
   bool golive_enabled = GoLiveEnabled();
   /* retry-connect re-uses this same toolbar window - see PB_BTN_GOLIVE's
      case below and RetryConnectRequestRewind()/TogglePause()/RequestGoLive()
      above. Only the host navigates (everyone else's view is authoritatively
      overwritten by the host's next broadcast anyway), so a peer sees every
      button greyed out here. */
   bool rc_mode = kailleraRetryConnectActive();
   bool rc_can_control = rc_mode && kailleraRetryConnectCanControl();
   bool rc_select_enabled = rc_can_control && paused && RetryConnectSelectReady();

   dc = BeginPaint(hwnd, &ps);
   bg = CreateSolidBrush(RGB(24, 24, 24));
   GetClientRect(hwnd, &client);
   FillRect(dc, &client, bg);
   DeleteObject(bg);

   for (i = 0; i < PB_TOOLBAR_BTN_COUNT; i++) {
      RECT r;
      HBRUSH btn_bg, icon_brush;
      bool is_down = (i == PB_BTN_HOLDFF && s_pb_toolbar_holdff_down);
      bool is_disabled;
      int cx, cy;

      if (rc_mode) {
         is_disabled = (i == PB_BTN_STOP) ? true /* no wired action during retry-connect */
                     : (i == PB_BTN_GOLIVE) ? !rc_select_enabled
                     : !rc_can_control;
      } else {
         is_disabled = (i == PB_BTN_GOLIVE && !golive_enabled);
      }

      PlaybackToolbarButtonRect(i, &r);
      btn_bg = CreateSolidBrush(is_down ? RGB(90, 90, 20) : (i == s_pb_toolbar_hover && !is_disabled ? RGB(70, 70, 70) : RGB(50, 50, 50)));
      FillRect(dc, &r, btn_bg);
      DeleteObject(btn_bg);
      FrameRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));

      cx = (r.left + r.right) / 2;
      cy = (r.top + r.bottom) / 2;
      icon_brush = CreateSolidBrush(is_disabled ? RGB(110, 110, 110) : RGB(240, 240, 240));

      switch (i) {
      case PB_BTN_REWIND:
         PlaybackDrawTriangleLeft(dc, cx - 7, cy, 14, icon_brush);
         PlaybackDrawTriangleLeft(dc, cx + 7, cy, 14, icon_brush);
         break;
      case PB_BTN_PAUSE:
         if (paused)
            PlaybackDrawTriangleRight(dc, cx, cy, 16, icon_brush);
         else {
            PlaybackDrawBar(dc, cx - 5, cy, 6, 18, icon_brush);
            PlaybackDrawBar(dc, cx + 5, cy, 6, 18, icon_brush);
         }
         break;
      case PB_BTN_HOLDFF:
         PlaybackDrawTriangleRight(dc, cx - 7, cy, 14, icon_brush);
         PlaybackDrawTriangleRight(dc, cx + 7, cy, 14, icon_brush);
         break;
      case PB_BTN_TOGGLEFF:
         {
            RECT textr = r;
            PlaybackDrawTriangleRight(dc, cx - 7, cy - 6, 12, icon_brush);
            PlaybackDrawTriangleRight(dc, cx + 7, cy - 6, 12, icon_brush);
            textr.top = cy + 3;
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(240, 240, 240));
            DrawTextA(dc, ff_on ? "1x" : "10x", -1, &textr, DT_CENTER | DT_TOP | DT_SINGLELINE);
         }
         break;
      case PB_BTN_STOP:
         PlaybackDrawBar(dc, cx, cy, 16, 16, icon_brush);
         break;
      case PB_BTN_GOLIVE:
         /* skip-to-end (bar + arrow) - "waiting on the host" state is
            already conveyed by the disabled greying above, kept simple
            rather than animating anything here. */
         PlaybackDrawTriangleRight(dc, cx - 6, cy, 14, icon_brush);
         PlaybackDrawBar(dc, cx + 7, cy, 4, 18, icon_brush);
         break;
      }
      DeleteObject(icon_brush);
   }

   /* Progress bar - current position within the recording, not wall-clock
      time (fast-forwarding covers ground faster without the bar looking
      "wrong"). Hidden (just the empty track) if the total is unknown. */
   {
      RECT pr;
      HBRUSH track, fill;
      int frame_index = rc_mode ? kailleraRetryConnectGetFrameIndex() : kailleraPlaybackGetFrameIndex();
      int total = rc_mode ? kailleraRetryConnectGetTotalFrames() : kailleraPlaybackGetTotalFrames();

      PlaybackToolbarProgressRect(&pr);
      track = CreateSolidBrush(RGB(60, 60, 60));
      FillRect(dc, &pr, track);
      DeleteObject(track);
      FrameRect(dc, &pr, (HBRUSH)GetStockObject(BLACK_BRUSH));

      if (frame_index >= 0 && total > 0) {
         RECT fr = pr;
         double frac = (double)frame_index / (double)total;
         if (frac < 0.0) frac = 0.0;
         if (frac > 1.0) frac = 1.0;
         fr.right = fr.left + (LONG)((fr.right - fr.left) * frac);
         if (fr.right > fr.left) {
            fill = CreateSolidBrush(RGB(90, 170, 90));
            FillRect(dc, &fr, fill);
            DeleteObject(fill);
         }
      }
   }
   EndPaint(hwnd, &ps);
}

static int PlaybackToolbarHitTest(int x, int y) {
   int i;
   for (i = 0; i < PB_TOOLBAR_BTN_COUNT; i++) {
      RECT r;
      PlaybackToolbarButtonRect(i, &r);
      if (x >= r.left && x < r.right && y >= r.top && y < r.bottom)
         return i;
   }
   return -1;
}

static LRESULT CALLBACK PlaybackToolbarWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
   switch (msg) {
   case WM_ERASEBKGND:
      return 1;
   case WM_PAINT:
      PlaybackToolbarPaint(hwnd);
      return 0;
   case WM_LBUTTONDOWN:
      {
         int idx = PlaybackToolbarHitTest((short)LOWORD(lp), (short)HIWORD(lp));
         bool rc_mode = kailleraRetryConnectActive();

         if (rc_mode) {
            /* Only the host navigates - a peer's click on any of these
               (already shown greyed out, PlaybackToolbarPaint()) does
               nothing, same as its keyboard equivalents being ignored. */
            bool rc_can_control = kailleraRetryConnectCanControl();
            if (idx == PB_BTN_REWIND) {
               if (rc_can_control) RetryConnectRequestRewind();
            } else if (idx == PB_BTN_PAUSE) {
               if (rc_can_control) RetryConnectTogglePause();
            } else if (idx == PB_BTN_HOLDFF) {
               if (rc_can_control) {
                  s_pb_toolbar_holdff_down = true;
                  SetCapture(hwnd);
                  PlaybackSetFastForward(true);
               }
            } else if (idx == PB_BTN_TOGGLEFF) {
               if (rc_can_control) {
                  runloop_state_t *runloop_st = runloop_state_get_ptr();
                  PlaybackSetFastForward(!(runloop_st->flags & RUNLOOP_FLAG_FASTMOTION));
               }
            } else if (idx == PB_BTN_GOLIVE) {
               if (rc_can_control) RetryConnectRequestGoLive();
            }
         } else if (idx == PB_BTN_REWIND)
            kailleraPlaybackRequestRewind();
         else if (idx == PB_BTN_PAUSE)
            PlaybackTogglePause();
         else if (idx == PB_BTN_HOLDFF) {
            s_pb_toolbar_holdff_down = true;
            SetCapture(hwnd);
            PlaybackSetFastForward(true);
         } else if (idx == PB_BTN_TOGGLEFF) {
            runloop_state_t *runloop_st = runloop_state_get_ptr();
            PlaybackSetFastForward(!(runloop_st->flags & RUNLOOP_FLAG_FASTMOTION));
         } else if (idx == PB_BTN_STOP) {
            kailleraPlaybackStop();
         } else if (idx == PB_BTN_GOLIVE) {
            WatchGoLiveRequest();
         }
         InvalidateRect(hwnd, NULL, FALSE);
      }
      return 0;
   case WM_LBUTTONUP:
      if (s_pb_toolbar_holdff_down) {
         s_pb_toolbar_holdff_down = false;
         ReleaseCapture();
         PlaybackSetFastForward(false);
         InvalidateRect(hwnd, NULL, FALSE);
      }
      return 0;
   case WM_MOUSEMOVE:
      {
         int idx = PlaybackToolbarHitTest((short)LOWORD(lp), (short)HIWORD(lp));
         if (idx != s_pb_toolbar_hover) {
            s_pb_toolbar_hover = idx;
            InvalidateRect(hwnd, NULL, FALSE);
         }
      }
      return 0;
   case WM_CAPTURECHANGED:
      /* Mouse released outside the button (drag-off) - stock button
         controls handle this the same way; DefWindowProc doesn't apply
         here since we own WM_LBUTTONUP ourselves, so mirror it explicitly. */
      if (s_pb_toolbar_holdff_down) {
         s_pb_toolbar_holdff_down = false;
         PlaybackSetFastForward(false);
         InvalidateRect(hwnd, NULL, FALSE);
      }
      return 0;
   case WM_MOUSEACTIVATE:
      /* Never let clicking the toolbar activate it - that would steal
         keyboard focus away from the game window, breaking every hotkey
         (P, L, Space, Left...) until the user clicks back on the game to
         refocus it. WS_EX_NOACTIVATE alone doesn't cover every activation
         path reliably, so this is the belt-and-suspenders half of the
         fix. */
      return MA_NOACTIVATE;
   case WM_DESTROY:
      s_pb_toolbar = NULL;
      return 0;
   }
   return DefWindowProc(hwnd, msg, wp, lp);
}

/* Where PlaybackToolbarPosition() last put the toolbar - false = put it there
   again (and on top) on the next call. */
static bool s_pb_toolbar_placed = false;
static int  s_pb_toolbar_x      = 0;
static int  s_pb_toolbar_y      = 0;

/* Called every frame: moves the toolbar only when the game window moved.
   Under Wine (Batocera) each SetWindowPos()/ShowWindow() of the toolbar is a
   request to the X server, and the game window it covers changes how its
   image reaches the screen - with the toolbar hidden and shown every frame,
   fast-forward stayed at about normal speed (TIERES, Reconectar,
   2026-11-30). */
static void PlaybackToolbarPosition(HWND toolbar) {
   HWND game_hwnd;
   RECT game_rect;
   if (toolbar == NULL)
      return;
   game_hwnd = win32_get_window();
   if (game_hwnd == NULL || !GetWindowRect(game_hwnd, &game_rect))
      return;
   {
      int x = game_rect.left + (game_rect.right - game_rect.left - PB_TOOLBAR_W) / 2;
      int y = game_rect.top + 20;
      if (s_pb_toolbar_placed && x == s_pb_toolbar_x && y == s_pb_toolbar_y)
         return;
      s_pb_toolbar_placed = true;
      s_pb_toolbar_x      = x;
      s_pb_toolbar_y      = y;
      SetWindowPos(toolbar, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
   }
}

/* The buttons show the live pause/fast-forward state (which the keyboard
   changes too) and the progress bar moves - repainted at most every
   PB_TOOLBAR_REFRESH_MS, at once when pause/fast-forward change. Every frame
   was hundreds of repaints a second in fast-forward. */
#define PB_TOOLBAR_REFRESH_MS 100
static void PlaybackToolbarRefresh(void) {
   static DWORD last_paint = 0;
   static int   last_state = -1;
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   int   state = ((runloop_st->flags & RUNLOOP_FLAG_PAUSED)     ? 1 : 0)
               | ((runloop_st->flags & RUNLOOP_FLAG_FASTMOTION) ? 2 : 0);
   DWORD now   = GetTickCount();
   if (s_pb_toolbar == NULL)
      return;
   if (state == last_state && now - last_paint < PB_TOOLBAR_REFRESH_MS)
      return;
   last_state = state;
   last_paint = now;
   InvalidateRect(s_pb_toolbar, NULL, FALSE);
}

static void PlaybackToolbarCreateTooltip(HWND toolbar) {
   INITCOMMONCONTROLSEX icx;
   int i;

   ZeroMemory(&icx, sizeof(icx));
   icx.dwSize = sizeof(icx);
   icx.dwICC = ICC_WIN95_CLASSES; /* needed for TOOLTIPS_CLASSA */
   InitCommonControlsEx(&icx);

   s_pb_tooltip = CreateWindowExA(WS_EX_TOPMOST | WS_EX_NOACTIVATE, TOOLTIPS_CLASSA, NULL,
      WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
      CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
      toolbar, NULL, GetModuleHandle(NULL), NULL);
   if (s_pb_tooltip == NULL)
      return;

   for (i = 0; i < PB_TOOLBAR_BTN_COUNT; i++) {
      TOOLINFOA ti;
      ZeroMemory(&ti, sizeof(ti));
      ti.cbSize   = sizeof(ti);
      ti.uFlags   = TTF_SUBCLASS; /* rect-based tool - several tools sharing one HWND (the toolbar), not TTF_IDISHWND */
      ti.hwnd     = toolbar;
      ti.hinst    = GetModuleHandle(NULL);
      ti.uId      = (UINT_PTR)i;
      ti.lpszText = (LPSTR)PlaybackToolbarButtonTooltip(i);
      PlaybackToolbarButtonRect(i, &ti.rect);
      SendMessageA(s_pb_tooltip, TTM_ADDTOOLA, 0, (LPARAM)&ti);
   }
}

static void PlaybackToolbarEnsureCreated(void) {
   WNDCLASSA wc;
   HWND game_hwnd;

   if (s_pb_toolbar != NULL)
      return;

   ZeroMemory(&wc, sizeof(wc));
   wc.lpfnWndProc = PlaybackToolbarWndProc;
   wc.hInstance = GetModuleHandle(NULL);
   wc.hCursor = LoadCursor(NULL, IDC_ARROW);
   wc.lpszClassName = PB_TOOLBAR_CLASS;
   RegisterClassA(&wc); /* fine to call again if a prior session already registered it */

   game_hwnd = win32_get_window();
   s_pb_toolbar = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, PB_TOOLBAR_CLASS, "Reproducao de Replay",
      WS_POPUP, 20, 20, PB_TOOLBAR_W, PB_TOOLBAR_H, game_hwnd, NULL, wc.hInstance, NULL);
   if (s_pb_toolbar) {
      SetLayeredWindowAttributes(s_pb_toolbar, 0, PB_TOOLBAR_ALPHA, LWA_ALPHA); /* "com certa transparencia" over the game view */
      PlaybackToolbarPosition(s_pb_toolbar);
      PlaybackToolbarCreateTooltip(s_pb_toolbar);
   }
}

/* Called every frame too: only an actual change reaches the window (see
   PlaybackToolbarPosition()). */
static void PlaybackToolbarSetVisible(bool visible) {
   char broadcaster[8] = {0};
   if (GetEnvironmentVariableA("WECAMP_BROADCASTER", broadcaster, sizeof(broadcaster)))
      visible = false;
   if (visible) {
      PlaybackToolbarEnsureCreated();
      if (s_pb_toolbar && !IsWindowVisible(s_pb_toolbar)) {
         s_pb_toolbar_placed = false; /* back in place and on top */
         PlaybackToolbarPosition(s_pb_toolbar);
         ShowWindow(s_pb_toolbar, SW_SHOWNOACTIVATE);
      }
   } else if (s_pb_toolbar && IsWindowVisible(s_pb_toolbar)) {
      ShowWindow(s_pb_toolbar, SW_HIDE);
   }
}

#endif /* !N02_WIN32 && !N02_LINUX */

#if !defined(N02_WIN32) && !defined(N02_LINUX)
static void WatchGoLiveFinish(void) {
   free(s_golive_job.buf);
   s_golive_job.buf = NULL;
   s_watch_golive_pending = false;
}

/* The Watch Live session ended mid-wait: the worker can't be stopped, so
   it's told to drop its result, and the job is only released once it's done
   with the buffer. */
static void WatchGoLiveAbandon(void) {
   if (!s_watch_golive_pending)
      return;
   InterlockedExchange(&s_golive_job.cancel, 1);
   if (s_golive_job.status != GOLIVE_JOB_RUNNING)
      WatchGoLiveFinish();
}

static void WatchGoLiveApply(void) {
   size_t state_size = s_golive_job.cap - sizeof(watch_state_trailer_t);
   size_t n          = (size_t)s_golive_job.n;
   retro_ctx_serialize_info_t info;

   /* state_size alone = a host build older than watch_state_trailer_t (see
      its own comment) */
   if (state_size != core_serialize_size() || (n != state_size && n != s_golive_job.cap)) {
      runloop_msg_queue_push("Falha ao baixar o sync ao vivo do host.", 0, 90, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_ERROR);
      return;
   }
   info.data_const = s_golive_job.buf;
   info.data       = NULL;
   info.size       = state_size;
   core_unserialize(&info);
   if (n == s_golive_job.cap)
      WatchStateTrailerApply((const char*)s_golive_job.buf + state_size);
   kailleraWatchJumpToLive(s_golive_job.frame_index, s_golive_job.byte_offset);
   PlaybackRewindReset(); /* old checkpoints point into the buffer we just discarded (player_watch_jump_to_live()) - stale */
   /* Now at the live edge - play on at 1x from here, whatever state the
      click caught us in: fast-forwarding would just overrun the host and
      stall, and staying paused would immediately fall behind again. */
   PlaybackSetFastForward(false);
   if (runloop_state_get_ptr()->flags & RUNLOOP_FLAG_PAUSED)
      command_event(CMD_EVENT_UNPAUSE, NULL);
   runloop_msg_queue_push("Voce agora esta AO VIVO!", 0, 180, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
}

/* Countdown + result of a PB_BTN_GOLIVE click - see WATCH_GOLIVE_COUNTDOWN_S.
   Runs from kailleraPlaybackRewindTick(), so it keeps going while paused. */
static void WatchGoLiveTick(DWORD now) {
   LONG status;
   int remaining;

   if (!s_watch_golive_pending)
      return;
   status = s_golive_job.status;
   if (s_golive_job.cancel) { /* left over from a session that already ended */
      if (status != GOLIVE_JOB_RUNNING)
         WatchGoLiveFinish();
      return;
   }

   if (status == GOLIVE_JOB_FAILED || status == GOLIVE_JOB_TIMEOUT) {
      runloop_msg_queue_push(status == GOLIVE_JOB_TIMEOUT
            ? "O host nao respondeu ao pedido de sync ao vivo."
            : "Falha ao baixar o sync ao vivo do host.",
            0, 90, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_ERROR);
      WatchGoLiveFinish();
      return;
   }

   if (status == GOLIVE_JOB_OK) {
      WatchGoLiveApply();
      WatchGoLiveFinish();
      return;
   }

   remaining = WATCH_GOLIVE_COUNTDOWN_S - (int)((now - s_watch_golive_started) / 1000);
   if (remaining > 0) {
      if (remaining != s_watch_golive_shown) {
         char msg[64];
         snprintf(msg, sizeof(msg), "Indo ao vivo em %d...", remaining);
         runloop_msg_queue_push(msg, 0, 75, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
         s_watch_golive_shown = remaining;
      }
   } else if (s_watch_golive_shown != 0) {
      runloop_msg_queue_push("Aguardando o host...", 0, 60 * 20, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
      s_watch_golive_shown = 0;
   }
}
#endif

void kailleraPlaybackRewindTick(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   /* no-op - see kailleraRetryConnectCanControl() above */
#else
   static bool was_static_playback = false;
   static bool old_left_pressed = false;
   static bool old_esc_pressed = false;
   bool esc_pressed;
   int frame_index = kailleraPlaybackGetFrameIndex();
   bool is_static_playback = (frame_index >= 0) && !kailleraRetryConnectActive();
   bool left_pressed;
   DWORD now;

   /* Reset the ring the moment a static-Playback session starts OR ends -
      cheapest way to guarantee a previous file's checkpoints never leak
      into the next one. */
   if (is_static_playback != was_static_playback)
      PlaybackRewindReset();
   was_static_playback = is_static_playback;

   /* WS_EX_TOPMOST floats the toolbar above EVERY window, not just
      RetroArch's - only actually show it while the game window is the
      foreground one, so alt-tabbing away doesn't leave it plastered over
      whatever else the user switches to.
      In retry-connect the toolbar is kailleraRetryConnectToolbarTick()'s
      (called right after this one): hiding it here only for that one to
      show it again hid and showed it every frame - under Wine two X server
      requests per frame, the game window covered and uncovered each time,
      and the host's fast-forward at about normal speed (TIERES, Batocera,
      2026-11-30). */
   if (!kailleraRetryConnectActive())
      PlaybackToolbarSetVisible(is_static_playback && GetForegroundWindow() == win32_get_window());

   if (!is_static_playback) {
      old_left_pressed = false;
      old_esc_pressed = false;
      s_pb_virtual_rewind_request = false;
      WatchGoLiveAbandon();
      return;
   }

   PlaybackToolbarPosition(s_pb_toolbar); /* tracks the game window moving/resizing */
   PlaybackToolbarRefresh(); /* Pause/FF button labels reflect live state, which can change from the keyboard too */

   /* Esc = Stop, mirroring the toolbar's Stop button - safe to bind
      directly (bypassing the input-remapping system, same as Left/Enter
      elsewhere in this file) because RetroArch's own native quit hotkey is
      already unconditionally disabled for the whole duration of any
      Kaillera session, Playback included (runloop.c's quit-hotkey check:
      "if (kailleraInitialised) trig_quit_key = false;"), so this can't
      race with or accidentally trigger "exit emulator". */
   esc_pressed = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) ? true : false;
   if (esc_pressed && !old_esc_pressed)
      kailleraPlaybackStop();
   old_esc_pressed = esc_pressed;

   /* Enter = "Ir ao vivo!" in Watch Live, as the button's tooltip (shared
      with retry-connect's Selecionar) always said. Only with RetroArch's own
      window in front: the Kaillera dialogs live in this same process, and
      Enter to send a chat line there must not jump the spectator. */
   {
      static bool old_enter_pressed = false;
      bool enter_pressed = (GetAsyncKeyState(VK_RETURN) & 0x8000)
         && GetForegroundWindow() == win32_get_window();
      if (enter_pressed && !old_enter_pressed)
         WatchGoLiveRequest(); /* no-op outside Watch Live */
      old_enter_pressed = enter_pressed;
   }

   now = GetTickCount();

   CheckpointRingMaybeCapture(&s_pb_ring, frame_index, PLAYBACK_CHECKPOINT_INTERVAL_FRAMES);

   /* Rebobinar: Left or the toolbar button - see RewindPress(). Left only
      counts with RetroArch's own window in front, same as Enter above: the
      Kaillera dialogs share this process, and moving the cursor in their chat
      box must not rewind. */
   left_pressed = (GetAsyncKeyState(VK_LEFT) & 0x8000) && GetForegroundWindow() == win32_get_window();
   {
      bool left_triggered = (left_pressed && !old_left_pressed) || s_pb_virtual_rewind_request;
      s_pb_virtual_rewind_request = false;
      old_left_pressed = left_pressed;
      if (left_triggered)
         RewindPress(&s_pb_ring, frame_index);
   }
   RewindTick(&s_pb_ring, frame_index, PlaybackApplyCheckpoint);

   /* "Ir direto para o Ao Vivo!" - countdown and result of a PB_BTN_GOLIVE
      click (see the toolbar's WM_LBUTTONDOWN handler above). Bounded by
      WATCH_GOLIVE_TIMEOUT_MS in case the host is running an older DLL/build
      that never services the request at all - the button just re-arms
      afterward so the user can try again. */
   WatchGoLiveTick(now);
#endif
}

/* retry-connect: while the host searches for the right moment, every single
   Pause it presses immediately hands off a fresh savestate (see
   kailleraRetryConnectCaptureAndSendState(), called from the pause hotkey
   block in runloop.c) - the peer just applies whichever one arrived most
   recently (raw core_unserialize(), staying paused - see
   ApplyRetryConnectStateReady()), as many times as the host
   pauses/resumes/re-pauses. Only once the host commits with Enter does
   anything about *releasing* control happen, via this small hand-off
   sequence:
     1. RC_SEQ_HOST_PRE_GO_LIVE - host waits a small timeout (still paused)
        before actually sending RC_ACTION_GO_LIVE, so the pause has fully
        settled first;
     2. host sends RC_ACTION_GO_LIVE and immediately starts
        RC_SEQ_COUNTDOWN itself - no state to capture here, the last Pause
        already sent the one that matters;
     3. the peer, on receiving RC_ACTION_GO_LIVE, starts RC_SEQ_COUNTDOWN
        too - it's already sitting correctly loaded from the last
        RC_ACTION_STATE_READY.
   An earlier version had the peer briefly UNPAUSE for ~1s after each
   RC_ACTION_STATE_READY (then reload the same state and re-pause) to work
   around a cosmetic pause-menu-cursor glitch after a raw unserialize - that
   was removed after it turned out to be the actual cause of full game
   desyncs later in the resumed match: it made the peer run real emulation
   through a savestate round-trip the host's own core never went through,
   and this core's serialize/unserialize isn't provably complete (RetroArch's
   own netplay refuses to trust a core reporting
   RETRO_SERIALIZATION_QUIRK_INCOMPLETE for exactly this reason - see
   network/netplay/netplay_frontend.c). A cosmetic glitch beats a desynced
   match; if the cursor issue needs solving again, it'll need a fix that
   doesn't run the core forward at all (e.g. an explicit menu-state refresh
   call instead of "play a second of real frames").
   GetTickCount()-based throughout (this file is Windows-only - see the
   N02_WIN32/N02_LINUX guards elsewhere); the subtraction-and-compare form is
   the standard idiom for comparing tick counts safely across a wraparound. */
enum {
   RC_SEQ_NONE = 0,
   RC_SEQ_HOST_PRE_GO_LIVE,
   RC_SEQ_COUNTDOWN,
};

#define RETRYCONNECT_PRE_GO_LIVE_MS 500
#define RETRYCONNECT_COUNTDOWN_MS   5000

/* How long after the countdown ends (both host and peer unpause and the
   real Kaillera netcode resumes normally) local controller input keeps
   getting sent as neutral (nothing pressed) instead of whatever the player
   is actually holding - see kailleraRetryConnectSuppressLocalInput() and its
   call site in runloop.c. The idea: whatever a player happened to be
   physically holding at the exact moment control comes back is arbitrary
   and unsynchronized between machines (each side samples it at a slightly
   different wall-clock instant); giving both sides one guaranteed second of
   clean, deterministic neutral frames before real input starts flowing
   means the first REAL input either side contributes lines up on both ends
   the same way any other frame of live play would, instead of racing
   against the transition itself. */
#define RETRYCONNECT_NEUTRAL_INPUT_MS 1000

static int   s_rc_seq = RC_SEQ_NONE;
static DWORD s_rc_seq_deadline = 0;
static DWORD s_rc_neutral_input_until = 0;
static int   s_rc_last_announced_second = -1;
/* Peer: when its first few seconds of the replay end and it pauses on its own
   (see kailleraRetryConnectFrameTick()) - 0 when none is pending. */
static DWORD s_peer_initial_pause_deadline = 0;

bool kailleraRetryConnectSuppressLocalInput() {
#if defined(N02_WIN32) || defined(N02_LINUX)
   return false;
#else
   return s_rc_neutral_input_until != 0 && (LONG)(GetTickCount() - s_rc_neutral_input_until) < 0;
#endif
}

/* One number of the go-live countdown. The notifications RetroArch stacks
   (4 at a time, the rest queued) showed it late behind other messages, the
   game already running (Walter, 2026-12-03) - so it's the single bar at the
   bottom (gfx_widget_set_generic_message()), its text replaced in place, on
   screen exactly when it's due. Each number stays until the next replaces
   it; the last one fades out right as the countdown ends, when the game
   runs again. */
static void RetryConnectCountdownShow(int seconds) {
   char msg[64];
   snprintf(msg, sizeof(msg), "A partida iniciara em %d...", seconds);
#if defined(HAVE_GFX_WIDGETS)
   if (dispwidget_get_ptr()->active) {
      gfx_widget_set_generic_message(msg, seconds > 1
            ? 1200 : 1000 - MSG_QUEUE_ANIMATION_DURATION);
      return;
   }
#endif
   s_kosd_bypass = true; /* ours: not held */
   runloop_msg_queue_push(msg, 0, 60, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
   s_kosd_bypass = false;
}

static void RetryConnectStartCountdown(void) {
   s_rc_seq = RC_SEQ_COUNTDOWN;
   s_rc_seq_deadline = GetTickCount() + RETRYCONNECT_COUNTDOWN_MS;
   if (s_rc_seq_deadline == 0)
      s_rc_seq_deadline = 1;
   s_rc_last_announced_second = -1;
}

/* Going live by itself (Walter, 2026-12-03): a Reconectar that opens at the
   match's saved point needs no Enter. Every PC loads that same state, so
   once all the others say they have it (kaillera-client's
   RC_ACTION_STATE_LOADED, sent from ApplyRetryConnectStateReady()) the host
   sends GO_LIVE and everyone counts down together - the controls come back on
   the same frame, as after an Enter. Unlike Enter (RC_SEQ_HOST_PRE_GO_LIVE)
   there's no new capture: nobody ran a frame since loading the same bytes.
   Enter still works meanwhile, for a PC with an older version that never
   answers. s_rc_auto_frame: the state's frame, -1 when not waiting. */
#define RETRYCONNECT_AUTO_HINT_MS 15000
static int   s_rc_auto_frame = -1;
static DWORD s_rc_auto_since = 0;
static bool  s_rc_auto_hint  = false;

/* A STATE_READY that arrived during a frame (kailleraRetryConnectFrameTick())
   waits for the pause to be loaded - see DispatchRetryConnectAction(). */
static bool s_rc_state_ready_pending = false;

/* Host with no saved point of its own: how long the start stays quiet
   (kailleraOsdHold()) waiting for another player's PC to send one, before
   it's taken as a manual Reconectar (fast-forward + Enter). */
#define RETRYCONNECT_QUIET_HOST_MS 6000

/* The quiet start is over without going live by itself - manual
   (fast-forward + Enter), an older version, or the attempt ended: what was
   held goes on screen. */
static void RetryConnectQuietEnd(void) {
   if (KOsdHolding())
      KOsdRelease(true);
}

/* From both ticks: when the quiet start turns out not to be one. */
static void RetryConnectQuietTick(void) {
   DWORD held_ms;
   if (!KOsdHolding())
      return;
   held_ms = GetTickCount() - s_kosd_since;
   if (held_ms >= KOSD_HOLD_LIMIT_MS) {
      RetryConnectQuietEnd();
      return;
   }
   /* Counting down: ends with KOsdRelease(false). */
   if (s_rc_seq == RC_SEQ_COUNTDOWN)
      return;
   /* The replay ended some other way (a NAK). */
   if (!kailleraRetryConnectActive()) {
      RetryConnectQuietEnd();
      return;
   }
   /* Host: no saved point loaded (its own is taken on the 3rd frame, another
      PC's arrives within a few seconds) - it fast-forwards and presses Enter. */
   if (     kailleraRetryConnectCanControl()
         && s_rc_auto_frame < 0 && s_rc_seq == RC_SEQ_NONE
         && !s_rc_state_ready_pending
         && held_ms >= RETRYCONNECT_QUIET_HOST_MS)
      RetryConnectQuietEnd();
}

/* Host, paused on the state of `frame` - true if it will go live by itself
   (an older DLL can't tell when the others have it). */
static bool RetryConnectAutoGoLiveArm(int frame) {
   /* "Reconectar por timeline" (2026-12-08): the host fast-forwards/pauses
      from the chosen point and presses Enter, as in the first version. */
   if (kailleraRetryConnectAllLoadedF == NULL || frame < 0 || kailleraRetryConnectTimeline())
      return false;
   s_rc_auto_frame = frame;
   s_rc_auto_since = GetTickCount();
   s_rc_auto_hint  = false;
   return true;
}

/* From kailleraRetryConnectPauseTick(), after it drained the messages. */
static void RetryConnectAutoGoLiveTick(void) {
   if (s_rc_auto_frame < 0)
      return;
   if (!kailleraRetryConnectCanControl() || s_rc_seq != RC_SEQ_NONE) {
      s_rc_auto_frame = -1; /* gone live, or Enter */
      return;
   }
   if (kailleraRetryConnectAllLoadedF(s_rc_auto_frame)) {
      s_rc_auto_frame = -1;
      kailleraRetryConnectNotify(RC_ACTION_GO_LIVE);
      RetryConnectStartCountdown();
      return;
   }
   if (!s_rc_auto_hint && (DWORD)(GetTickCount() - s_rc_auto_since) >= RETRYCONNECT_AUTO_HINT_MS) {
      s_rc_auto_hint = true;
      RetryConnectQuietEnd(); /* the host has to read it */
      runloop_msg_queue_push("Os outros PCs ainda nao confirmaram o ponto salvo - aperte Enter para continuar ao vivo.",
            1, 10 * 60, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_WARNING);
   }
}

/* What the host's screen shows when it hands a state off. The peer loads the
   state without running a frame (see ApplyRetryConnectStateReady()), so its
   screen kept the last frame it ran itself - the replay's boot, black
   (TIERES x JeffersonCoimbra test, 2026-11-30). The host's picture is
   appended after the state bytes, the same way as watch_state_trailer_t: an
   older peer gets the blob cut to its core_serialize_size() buffer
   (kaillera-client copies min(size, capacity)) and never sees it, and an
   older host sends none. Layout: [state][pixels, rows packed][trailer]. */
#define RC_STATE_IMAGE_MAGIC 0x31474952 /* "RIG1" */
#define RC_STATE_IMAGE_MAX   (8 * 1024 * 1024)
typedef struct {
   unsigned magic;
   unsigned width;
   unsigned height;
   unsigned pix_fmt; /* enum retro_pixel_format */
   unsigned bytes;   /* the pixels right before this trailer */
} rc_state_image_t;

/* Our own copy of the frame shown while paused (video_driver_cached_frame())
   - frame_cache_data points at it, so it's only freed once replaced. */
static void *s_pinned_frame = NULL;

static size_t RetryConnectImageRowBytes(unsigned width, unsigned pix_fmt) {
   return (size_t)width * (pix_fmt == RETRO_PIXEL_FORMAT_XRGB8888 ? 4 : 2);
}

/* Points the frame cache at a private copy of `height` rows of `row` bytes,
   `pitch` apart in src. */
static void PinFrame(const char *src, unsigned width, unsigned height,
      size_t pitch, size_t row) {
   video_driver_state_t *video_st = video_state_get_ptr();
   char    *img = (char*)malloc(row * height);
   unsigned y;
   if (img == NULL)
      return;
   for (y = 0; y < height; y++)
      memcpy(img + y * row, src + y * pitch, row);
   video_st->frame_cache_data   = img;
   video_st->frame_cache_width  = width;
   video_st->frame_cache_height = height;
   video_st->frame_cache_pitch  = row;
   free(s_pinned_frame);
   s_pinned_frame = img;
}

/* A pause right after fast-forward showed a black screen with Vulkan
   (Batocera - offline too, and the released 0.16 as well, 2026-11-30):
   pcsx_rearmed draws straight into the Vulkan driver's own texture
   (RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER), which leaving
   fast-forward recreates along with the swapchain, and the paused screen
   kept showing that texture's new, empty memory. Called before a pause turns
   fast-forward off, so the paused screen shows a copy instead. */
void kailleraPinCachedFrame(void) {
   video_driver_state_t *video_st = video_state_get_ptr();
   size_t row;
   if (  !video_st->frame_cache_data
       || video_st->frame_cache_data == RETRO_HW_FRAME_BUFFER_VALID
       || video_st->frame_cache_data == s_pinned_frame
       || !video_st->frame_cache_width
       || !video_st->frame_cache_height)
      return;
   row = RetryConnectImageRowBytes(video_st->frame_cache_width, video_st->pix_fmt);
   if (row > video_st->frame_cache_pitch)
      return;
   PinFrame((const char*)video_st->frame_cache_data, video_st->frame_cache_width,
         video_st->frame_cache_height, video_st->frame_cache_pitch, row);
}

/* Host: the bytes RetryConnectImageFill() appends - 0 if there's no
   software frame to copy. */
static size_t RetryConnectImageSize(void) {
   video_driver_state_t *video_st = video_state_get_ptr();
   size_t row;
   if (  !video_st->frame_cache_data
       || video_st->frame_cache_data == RETRO_HW_FRAME_BUFFER_VALID
       || !video_st->frame_cache_width
       || !video_st->frame_cache_height)
      return 0;
   row = RetryConnectImageRowBytes(video_st->frame_cache_width, video_st->pix_fmt);
   if (row > video_st->frame_cache_pitch || row * video_st->frame_cache_height > RC_STATE_IMAGE_MAX)
      return 0;
   return row * video_st->frame_cache_height + sizeof(rc_state_image_t);
}

static void RetryConnectImageFill(char *dst) {
   video_driver_state_t *video_st = video_state_get_ptr();
   const char *src = (const char*)video_st->frame_cache_data;
   size_t row      = RetryConnectImageRowBytes(video_st->frame_cache_width, video_st->pix_fmt);
   rc_state_image_t t;
   unsigned y;
   for (y = 0; y < video_st->frame_cache_height; y++)
      memcpy(dst + y * row, src + y * video_st->frame_cache_pitch, row);
   t.magic   = RC_STATE_IMAGE_MAGIC;
   t.width   = video_st->frame_cache_width;
   t.height  = video_st->frame_cache_height;
   t.pix_fmt = (unsigned)video_st->pix_fmt;
   t.bytes   = (unsigned)(row * video_st->frame_cache_height);
   memcpy(dst + t.bytes, &t, sizeof(t)); /* not necessarily aligned */
}

/* Peer: `extra` bytes after the state (image + trailer, if the host sent
   one) - becomes the frame the paused loop keeps showing
   (video_driver_cached_frame()) until the game runs again. */
static void RetryConnectImageShow(const char *extra, size_t extra_size) {
   video_driver_state_t *video_st = video_state_get_ptr();
   rc_state_image_t t;
   size_t row;
   if (extra_size < sizeof(t))
      return;
   memcpy(&t, extra + extra_size - sizeof(t), sizeof(t));
   row = RetryConnectImageRowBytes(t.width, t.pix_fmt);
   if (  t.magic != RC_STATE_IMAGE_MAGIC
       || t.pix_fmt != (unsigned)video_st->pix_fmt
       || !t.width || !t.height
       || (size_t)t.bytes != extra_size - sizeof(t)
       || row * t.height != (size_t)t.bytes)
      return;
   PinFrame(extra, t.width, t.height, row, row);
}

/* Reconectar's saved points ("ponto salvo" - kaillera-client's
   kaillera_retryconnect.cpp). kaillera_sync.c's restore points take the
   DLL's input count and the picture on screen when they're serialized; when
   the game ends, the newest one every PC confirmed goes to the DLL, which
   saves it. */
int kailleraResumeMarkExternal(void) {
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   return kailleraResumePointMarkF ? kailleraResumePointMarkF() : -1;
#else
   return -1;
#endif
}

/* The frame on screen, as [pixels][rc_state_image_t] (malloc'd), or NULL. */
void *kailleraFrameImageCopy(size_t *size) {
   size_t n = RetryConnectImageSize();
   char  *img;
   *size = 0;
   if (!n || (img = (char*)malloc(n)) == NULL)
      return NULL;
   RetryConnectImageFill(img);
   *size = n;
   return img;
}

bool kailleraResumePointSaveExternal(int frame, const void *state, size_t state_size,
      const void *image, size_t image_size) {
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   if (!kailleraResumePointSaveF || state_size > 0x7FFFFFFF || image_size > 0x7FFFFFFF)
      return false;
   return kailleraResumePointSaveF(frame, state, (int)state_size,
         image, (int)image_size) != 0;
#else
   return false;
#endif
}

bool kailleraResumePointSave2External(int frame, const void *state, size_t state_size,
      const void *image, size_t image_size, const rc_point_clock_t *clock, int slot) {
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   if (state_size > 0x7FFFFFFF || image_size > 0x7FFFFFFF)
      return false;
   if (!kailleraResumePointSave2F) /* an older DLL: the newest point only */
      return slot == 0 && kailleraResumePointSaveExternal(frame, state, state_size, image, image_size);
   return kailleraResumePointSave2F(frame, state, (int)state_size, image, (int)image_size,
         clock, clock ? (int)sizeof(*clock) : 0, slot) != 0;
#else
   return false;
#endif
}

bool kailleraRetryConnectTimeline(void) {
#if !defined(N02_WIN32) && !defined(N02_LINUX)
   return kailleraRetryConnectTimelineF && kailleraRetryConnectTimelineF() != 0;
#else
   return false;
#endif
}

#if !defined(N02_WIN32) && !defined(N02_LINUX)
/* Host: the match's saved point that matches the chosen replay, taken on the
   replay's first frames (kailleraRetryConnectFrameTick() pauses for it) and
   loaded from kailleraRetryConnectPauseTick() - paused, so no frame runs
   between loading it and handing it to everyone. */
static char *s_rc_resume_buf   = NULL;
static int   s_rc_resume_size  = 0;
static int   s_rc_resume_frame = 0;

static void RetryConnectDropResumePoint(void) {
   free(s_rc_resume_buf);
   s_rc_resume_buf  = NULL;
   s_rc_resume_size = 0;
}

/* true if there is one (s_rc_resume_*). */
static bool RetryConnectTakeResumePoint(void) {
   size_t state_size = core_serialize_size();
   size_t cap        = state_size + RC_STATE_IMAGE_MAX + sizeof(rc_state_image_t);
   int    frame      = 0;
   int    n;
   RetryConnectDropResumePoint();
   if (!state_size || !kailleraRetryConnectTakeResumePointF)
      return false;
   if ((s_rc_resume_buf = (char*)malloc(cap)) == NULL)
      return false;
   n = kailleraRetryConnectTakeResumePointF(s_rc_resume_buf, (int)cap, (int)state_size, &frame);
   if (n < (int)state_size) {
      RetryConnectDropResumePoint();
      return false;
   }
   s_rc_resume_size  = n;
   s_rc_resume_frame = frame;
   return true;
}

static void RetryConnectApplyResumePoint(void) {
   size_t state_size = core_serialize_size();
   retro_ctx_serialize_info_t info;
   char msg[256];

   if (!s_rc_resume_buf)
      return;
   if (!kailleraRetryConnectCanControl() || (size_t)s_rc_resume_size < state_size) {
      RetryConnectDropResumePoint();
      return;
   }
   info.data_const = s_rc_resume_buf;
   info.data       = NULL;
   info.size       = state_size;
   if (!core_unserialize(&info)) {
      RetryConnectQuietEnd();
      runloop_msg_queue_push("Reconectar: falha ao carregar o ponto salvo da partida - use o avanco rapido.",
            1, 8 * 60, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_WARNING);
      RetryConnectDropResumePoint();
      return;
   }
   kailleraRetryConnectSeekLocal(s_rc_resume_frame);
   RetryConnectImageShow(s_rc_resume_buf + state_size, (size_t)s_rc_resume_size - state_size);
   /* To everyone, exactly like a pause (the picture too). */
   kailleraRetryConnectUploadState(s_rc_resume_buf, s_rc_resume_size);
   {
      int at    = s_rc_resume_frame / 60;
      int total = kailleraRetryConnectGetTotalFrames();
      int left  = total > s_rc_resume_frame ? (total - s_rc_resume_frame) / 60 : 0;
      /* the frame the upload went out with (the DLL's replay position).
         Going live by itself, only the countdown shows (kailleraOsdHold()). */
      if (!RetryConnectAutoGoLiveArm(kailleraRetryConnectGetFrameIndex())) {
         if (kailleraRetryConnectTimeline())
            snprintf(msg, sizeof(msg), "Reconectar por timeline: replay aberto no ponto escolhido (%d:%02d, %d s antes do fim). "
                  "Acelere/pause ate o momento certo e aperte Enter para continuar ao vivo.", at / 60, at % 60, left);
         else
            snprintf(msg, sizeof(msg), "Replay aberto no ponto salvo da partida (%d:%02d, %d s antes do fim). "
                  "Confira e aperte Enter para continuar ao vivo.", at / 60, at % 60, left);
         RetryConnectQuietEnd();
         runloop_msg_queue_push(msg, 1, 12 * 60, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
      }
   }
   RetryConnectDropResumePoint();
}
#endif

/* With reload_locally, the host also loads the exact blob it just sent back
   into its own core - used for the final capture right before go-live (see
   TickRetryConnectSequence()). Otherwise the host would resume live play from
   its natively emulated state while every peer resumes from a *deserialized*
   one, and this core's serialize/unserialize isn't provably complete (see the
   big comment below): whatever unserialize rebuilds or resets instead of
   restoring would then differ between the two sides from the very first live
   frame. Loading the same blob on both sides makes that part identical. */
static void RetryConnectCaptureAndSendState(bool reload_locally) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   /* no-op - see kailleraRetryConnectCanControl() above */
#else
   size_t state_size = core_serialize_size();
   size_t image_size = state_size ? RetryConnectImageSize() : 0;
   void  *state_buf  = state_size ? malloc(state_size + image_size) : NULL;

   /* The host paused: the other PCs playing along (RetryConnectFollowHost())
      stop now, not when the state below is packed and up (~0.5-2 s later). */
   if (!reload_locally && kailleraRetryConnectHostAtF)
      kailleraRetryConnectNotify(RC_ACTION_PAUSE);

   if (state_buf != NULL) {
      retro_ctx_serialize_info_t info;
      info.data       = state_buf;
      info.data_const = NULL;
      info.size       = state_size;
      if (core_serialize(&info)) {
         /* the picture on screen now - see rc_state_image_t */
         if (image_size)
            RetryConnectImageFill((char*)state_buf + state_size);
         kailleraRetryConnectUploadState(state_buf, (int)(state_size + image_size));
         if (reload_locally) {
            retro_ctx_serialize_info_t load;
            load.data_const = state_buf;
            load.data       = NULL;
            load.size       = state_size;
            core_unserialize(&load);
         }
      } else
         kailleraRetryConnectNotify(RC_ACTION_PAUSE);
      free(state_buf);
   } else {
      kailleraRetryConnectNotify(RC_ACTION_PAUSE);
   }
#endif
}

void kailleraRetryConnectCaptureAndSendState() {
   RetryConnectCaptureAndSendState(false);
}

/* Downloads the state the host just uploaded and loads it, staying paused -
   called from DispatchRetryConnectAction() below on RC_ACTION_STATE_READY,
   every single time the host pauses (any number of times per session). Does
   NOT run the core forward at all (see the big comment above for why an
   earlier version's brief-unpause "settle" window was removed - it was
   causing real match desyncs). */
static void ApplyRetryConnectStateReady(void) {
   size_t state_size = core_serialize_size();
   void* state_buf;
   int n;
   int frame = -1;

   if (state_size == 0) {
      command_event(CMD_EVENT_PAUSE, NULL);
      return;
   }

   /* room for the host's picture after the state - see rc_state_image_t */
   state_buf = malloc(state_size + RC_STATE_IMAGE_MAX + sizeof(rc_state_image_t));
   if (state_buf == NULL) {
      command_event(CMD_EVENT_PAUSE, NULL);
      return;
   }

   n = kailleraRetryConnectDownloadState(state_buf,
         (int)(state_size + RC_STATE_IMAGE_MAX + sizeof(rc_state_image_t)), &frame);
   if (n > 0 && (size_t)n >= state_size) {
      retro_ctx_serialize_info_t info;
      bool loaded;
      info.data_const = state_buf;
      info.data       = NULL;
      info.size       = state_size;
      loaded = core_unserialize(&info);
      RetryConnectImageShow((const char*)state_buf + state_size, (size_t)n - state_size);
      free(state_buf);
      command_event(CMD_EVENT_PAUSE, NULL);
      if (!loaded)
         return;
      if (kailleraRetryConnectCanControl()) {
         /* The host only gets a state from a player's PC: that PC's saved
            point, since the host's own had none (kaillera-client's
            SupplyResumePoint()). Same as its own - see RetryConnectAutoGoLiveArm(). */
         if (!RetryConnectAutoGoLiveArm(frame)) {
            char msg[240];
            int at = frame / 60;
            if (kailleraRetryConnectTimeline())
               snprintf(msg, sizeof(msg), "Reconectar por timeline: replay aberto no ponto escolhido, que veio do PC de outro "
                     "jogador (%d:%02d). Acelere/pause ate o momento certo e aperte Enter para continuar ao vivo.",
                     at / 60, at % 60);
            else
               snprintf(msg, sizeof(msg), "Replay aberto no ponto salvo que veio do PC de outro jogador (%d:%02d). "
                     "Confira e aperte Enter para continuar ao vivo.", at / 60, at % 60);
            RetryConnectQuietEnd();
            runloop_msg_queue_push(msg, 1, 12 * 60, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
         }
      } else if (kailleraRetryConnectStateLoadedF != NULL)
         kailleraRetryConnectStateLoadedF(frame); /* tells the host */
      return;
   }

   RetryConnectQuietEnd();
   runloop_msg_queue_push("retry-connect: falha ao sincronizar o state save do host.", 0, 5 * 60, false, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_ERROR);
   free(state_buf);
   command_event(CMD_EVENT_PAUSE, NULL);
}

/* Ticks whichever stage is currently pending - call unconditionally from
   both kailleraRetryConnectFrameTick() (a peer could still be in its
   initial few seconds of unpaused free-play - see
   RETRYCONNECT_PEER_INITIAL_PLAY_MS below - when RC_ACTION_GO_LIVE arrives
   and starts RC_SEQ_COUNTDOWN, so this needs covering from the unpaused
   path too) and kailleraRetryConnectPauseTick() (the overwhelmingly common
   case, since every stage normally runs paused). A no-op the overwhelmingly
   common time nothing is pending. */
static void TickRetryConnectSequence(void) {
   switch (s_rc_seq) {
   case RC_SEQ_HOST_PRE_GO_LIVE:
      if ((LONG)(GetTickCount() - s_rc_seq_deadline) >= 0) {
         /* One more, authoritative capture right before declaring go-live -
            confirmed via the sync-checksum diagnostic that the host's own
            "paused" state can still drift by a frame or so between the last
            user-initiated Pause and this exact instant (a one-frame race in
            the pause hotkey handling, runloop.c - the frame Pause is
            pressed on can still run core_run() once more, with the OLD
            input, before actually freezing), so the snapshot taken back
            then is not reliably identical to what the host is actually
            sitting on right now. Re-sending here guarantees the peer loads
            EXACTLY the state the host is about to go live from, instead of
            whatever it happened to be a Pause or two ago - and the host
            reloads that same blob itself, so both sides go live from the
            same deserialized state (see RetryConnectCaptureAndSendState()). */
         RetryConnectCaptureAndSendState(true);
         kailleraRetryConnectNotify(RC_ACTION_GO_LIVE);
         RetryConnectStartCountdown();
      }
      break;
   case RC_SEQ_COUNTDOWN:
      {
         LONG remaining_ms = (LONG)(s_rc_seq_deadline - GetTickCount());
         if (remaining_ms <= 0) {
            s_rc_seq = RC_SEQ_NONE;
            s_rc_neutral_input_until = GetTickCount() + RETRYCONNECT_NEUTRAL_INPUT_MS;
            if (s_rc_neutral_input_until == 0)
               s_rc_neutral_input_until = 1;
            command_event(CMD_EVENT_UNPAUSE, NULL);
            kailleraRetryConnectRefreshPlaybackMode();
            /* No game-start input mask from here on, on every PC alike - it
               counted the replay frames, a different number on each (see
               kaillera.h). */
            kailleraInputMaskOff = true;
            /* Host and peers reach this with no frame run since loading the
               same state - start the RAM desync detector counting from here. */
            kailleraSyncRetryConnectGoLive();
            /* The WE Camp broadcaster plays the resumed match from this
               state: its stream has the replay's frames before it and no mark
               of where the saved point was loaded, so from frame 0 it showed
               the game's boot and menus (Walter, 2026-12-15). */
            s_rc_golive_checkpoint = true;
            /* The held messages: dropped, but an error - nothing over the
               game coming back (see kailleraOsdHold()). */
            if (KOsdHolding())
               KOsdRelease(false);
         } else {
            /* retry-connect: on-screen countdown, once per second - purely
               local (each side counts down its own instance of this same
               stage independently, both started within a network
               round-trip of each other), no need to broadcast it over game
               chat and risk two independent countdowns interleaving there. */
            int remaining_seconds = (remaining_ms + 999) / 1000;
            if (remaining_seconds != s_rc_last_announced_second) {
               s_rc_last_announced_second = remaining_seconds;
               RetryConnectCountdownShow(remaining_seconds);
            }
         }
      }
      break;
   default:
      break;
   }
}

/* Shared by kailleraRetryConnectFrameTick() (still running) and
   kailleraRetryConnectPauseTick() (already paused) below - a remote action
   can arrive while we're in either state, and both need to react the same
   way once it does. */
/* running: called from kailleraRetryConnectFrameTick(), before this frame
   runs; otherwise from the paused loop. */
static void DispatchRetryConnectAction(int action, bool running) {
   /* The host drives the pauses from here on, so the peer's own pause after
      its first seconds is moot. Left armed, it fired on the first live frame
      after the countdown: the host's saved point (STATE_READY) paused the peer
      ~1 s in, before those 5 s, and the peer stopped again right after going
      live while the host played on (TIERES x MTGAMESS, 2026-12-03). */
   s_peer_initial_pause_deadline = 0;
   switch (action) {
   case RC_ACTION_PAUSE:
      RetryConnectQuietEnd(); /* the host steering by hand */
      command_event(CMD_EVENT_PAUSE, NULL);
      break;
   case RC_ACTION_RESUME:
      RetryConnectQuietEnd();
      command_event(CMD_EVENT_UNPAUSE, NULL);
      break;
   case RC_ACTION_GO_LIVE:
      /* The host's final commit (Enter) - peer is already sitting correctly
         loaded from the last RC_ACTION_STATE_READY, nothing left to settle;
         go straight to the shared release countdown. */
      RetryConnectStartCountdown();
      break;
   case RC_ACTION_STATE_READY:
      if (running) {
         /* core_run() handles the messages before running the frame, so a
            state loaded here still got this frame run on top of it: that PC
            went on a frame ahead of the host's (the saved point reaches a
            player ~1 s into the replay, still playing). Pause first, load in
            kailleraRetryConnectPauseTick() - the DLL re-seeks the replay to
            the state's frame on that download anyway. */
         s_rc_state_ready_pending = true;
         command_event(CMD_EVENT_PAUSE, NULL);
      } else
         ApplyRetryConnectStateReady();
      break;
   default:
      break;
   }
}

/* Call once per core_run() frame (unlike kailleraRetryConnectPauseTick()
   below, this runs while NOT paused - the common case, since fast-forward is
   host-only and purely local: everyone else just keeps playing the replay
   at their own pace until the host's next signal arrives). Drains the same
   mailbox kailleraRetryConnectPauseTick() drains while paused, so a peer
   reacts to the host regardless of whether it happens to be paused already
   when the message shows up. */
#define RETRYCONNECT_PEER_INITIAL_PLAY_MS 5000

/* The host must not play the group replay to its very end: past the last
   recorded frame there's no match left to resume (kaillera-client just
   repeats the final input), a replay usually ends exactly where the original
   match died - which can mean the same core crash all over again - and the
   peers sit paused waiting on the host the whole time. So the host
   auto-pauses this many frames before the end (exactly like pressing Pause:
   stops fast-forward, syncs everyone to this frame), and again on every try
   to play on from inside that stretch - only Rebobinar or Selecionar (go
   live) get out of it. 1 s at 60fps: it was 30 s, and a goal scored in the
   match's last seconds was left out of the resumed match (Walter,
   2026-11-30). */
#define RETRYCONNECT_END_GUARD_FRAMES 60

static void RetryConnectEndGuardTick(void) {
   int total, frame_index;

   /* After go-live kaillera-client ends the replay phase, and with it the
      host's control - so this never touches the live match. */
   if (!kailleraRetryConnectCanControl() || s_rc_seq != RC_SEQ_NONE)
      return;
   if (runloop_state_get_ptr()->flags & RUNLOOP_FLAG_PAUSED)
      return;
   total       = kailleraRetryConnectGetTotalFrames();
   frame_index = kailleraRetryConnectGetFrameIndex();
   if (total <= 0 || frame_index < 0 || total - frame_index > RETRYCONNECT_END_GUARD_FRAMES)
      return;

   RetryConnectTogglePause(); /* not paused (checked above), so this pauses and sends the state */
   runloop_msg_queue_push("Voce chegou no fim da linha, rebobine ou reinicie a partida agora!", 1, 8 * 60, true, NULL, MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_WARNING);
}

/* The other PCs play the replay along with the host's (Walter, 2026-12-08:
   in "Reconectar por timeline" the other player's screen stayed on the
   host's last pause while the host played/fast-forwarded on - "nao
   reproduziu fielmente"). Same state (the host's last one), same input (the
   same replay), so the same picture as long as it keeps up: the host says
   where it is while it plays (RC_ACTION_HOST_AT - the DLL keeps it), and
   that PC fast-forwards while behind and waits once it's there. The host's
   pause still hands everyone its exact state (STATE_READY), as before. */
/* Few messages: while the replay plays they're nearly all a player sends,
   and a burst of lost packets the next ones don't fill (4 a second in v19,
   while the host also sent the stream and its states) made EmuLinker-K see a
   gap - "Jogador largou um pacote" - and ignore the game's data from then on
   (2026-12-08). The news says whether the host fast-forwards; between two,
   the other PC counts on the same speed. */
#define RETRYCONNECT_HOST_AT_MS    2000 /* the host's news, playing at normal speed... */
#define RETRYCONNECT_HOST_AT_FF_MS 500  /* ... fast-forwarding (and at once when it changes) */
#define RETRYCONNECT_HOST_AT_AFTER 1500 /* none in the replay's first moments (the saved point loads then) */
#define RETRYCONNECT_HOST_AT_FF    0x40000000 /* in the news' frame: fast-forwarding */
#define RETRYCONNECT_FOLLOW_BEHIND 20   /* frames behind before fast-forwarding */
#define RETRYCONNECT_FOLLOW_AHEAD  6    /* frames ahead of the host before waiting */
#define RETRYCONNECT_FOLLOW_STALE  6000 /* ms without news: the host stopped (it says PAUSE first) */
static bool  s_rc_following     = false; /* this PC runs to keep up with the host */
static DWORD s_rc_host_at_since = 0;     /* host: this replay's start (GetTickCount()) */
static DWORD s_rc_host_at_last  = 0;     /* host: the last news (0 = send at once) */
static bool  s_rc_host_at_ff    = false; /* host: it said fast-forwarding */
static int   s_rc_follow_at     = -1;    /* the other PCs: the host's last news (frame)... */
static DWORD s_rc_follow_tick   = 0;     /* ... when the host was there */
static int   s_rc_follow_fps    = 60;    /* ... and its speed since the news before */

/* Host: where it is, while its replay plays (from kailleraRetryConnectFrameTick() only). */
static void RetryConnectHostAtTick(void) {
   DWORD now = GetTickCount();
   bool  ff  = (runloop_state_get_ptr()->flags & RUNLOOP_FLAG_FASTMOTION) ? true : false;
   int at;
   if (     !kailleraRetryConnectNotifyLocalControlF || !kailleraRetryConnectHostAtF
         || !kailleraRetryConnectCanControl() || s_rc_seq != RC_SEQ_NONE)
      return;
   if (s_rc_host_at_since == 0)
      s_rc_host_at_since = now ? now : 1;
   if (now - s_rc_host_at_since < RETRYCONNECT_HOST_AT_AFTER)
      return;
   if (     s_rc_host_at_last != 0 && ff == s_rc_host_at_ff
         && now - s_rc_host_at_last < (ff ? RETRYCONNECT_HOST_AT_FF_MS : RETRYCONNECT_HOST_AT_MS))
      return;
   if ((at = kailleraRetryConnectGetFrameIndex()) < 0)
      return;
   s_rc_host_at_last = now ? now : 1;
   s_rc_host_at_ff   = ff;
   kailleraRetryConnectNotifyLocalControlF(RC_ACTION_HOST_AT, at | (ff ? RETRYCONNECT_HOST_AT_FF : 0));
}

/* A player's PC: plays, fast-forwards or waits to stay with the host. From
   both ticks, after the mailbox (a STATE_READY waiting comes first). */
static void RetryConnectFollowHost(bool paused) {
   int age = 0, target, own;

   if (     !kailleraRetryConnectHostAtF || !kailleraRetryConnectActive()
         || kailleraRetryConnectCanControl() || s_rc_seq != RC_SEQ_NONE || s_rc_state_ready_pending) {
      if (s_rc_following) {
         s_rc_following = false;
         PlaybackSetFastForward(false);
      }
      return;
   }
   target = kailleraRetryConnectHostAtF(&age);
   own    = kailleraRetryConnectGetFrameIndex();
   if (target < 0 || age > RETRYCONNECT_FOLLOW_STALE || own < 0) {
      /* The host paused (its state is on the way) or went quiet: wait here. */
      s_rc_follow_at = -1;
      if (s_rc_following) {
         s_rc_following = false;
         if (!paused) {
            kailleraPinCachedFrame(); /* before fast-forward goes off - see there */
            PlaybackSetFastForward(false);
            command_event(CMD_EVENT_PAUSE, NULL);
         } else
            PlaybackSetFastForward(false);
      }
      return;
   }
   {
      /* Where the host is by now: its speed since it said so - normal, or
         fast-forwarding as fast as between its last two news. */
      bool  ff   = (target & RETRYCONNECT_HOST_AT_FF) ? true : false;
      DWORD then = GetTickCount() - (DWORD)age;
      target &= ~RETRYCONNECT_HOST_AT_FF;
      if (target != s_rc_follow_at) {
         if (!ff)
            s_rc_follow_fps = 60;
         else if (s_rc_follow_at >= 0 && target > s_rc_follow_at && then - s_rc_follow_tick >= 200)
            s_rc_follow_fps = (int)((long long)(target - s_rc_follow_at) * 1000 / (long long)(then - s_rc_follow_tick));
         else
            s_rc_follow_fps = 300; /* just started: about 5x until the next news */
         if (s_rc_follow_fps < 30)
            s_rc_follow_fps = 30;
         if (s_rc_follow_fps > 1200)
            s_rc_follow_fps = 1200;
         s_rc_follow_at   = target;
         s_rc_follow_tick = then;
      }
      target += (int)((long long)age * s_rc_follow_fps / 1000);
   }
   if (!s_rc_following) {
      /* The host plays again: no more own pause (the replay's first seconds). */
      s_rc_following = true;
      s_peer_initial_pause_deadline = 0;
      RetryConnectQuietEnd();
   }
   if (own >= target + (paused ? 0 : RETRYCONNECT_FOLLOW_AHEAD)) {
      if (!paused) {
         kailleraPinCachedFrame();
         PlaybackSetFastForward(false);
         command_event(CMD_EVENT_PAUSE, NULL);
      }
      return;
   }
   if (paused)
      command_event(CMD_EVENT_UNPAUSE, NULL);
   PlaybackSetFastForward(target - own > RETRYCONNECT_FOLLOW_BEHIND);
}

void kailleraRetryConnectFrameTick() {
#if defined(N02_WIN32) || defined(N02_LINUX)
   /* no-op - see kailleraRetryConnectCanControl() above */
#else
   int action, frame_index;

   /* retry-connect: let the peer play the first few seconds of the group
      replay for real (visual continuity with the match, rather than an
      instant freeze), then auto-pause and just wait - the host is
      deliberately excluded here, it keeps running normally right away,
      free to fast-forward/scrub on its own from the very start. The
      "Aguardando ..." announce (kaillera-client's
      kaillera_retryconnect_host_select()) is timed to land around the same
      moment this fires. */
   {
      static bool was_active    = false;
      static bool resume_asked  = false;
      static long seen_game     = -1;
      bool now_active = kailleraRetryConnectActive();
      /* A new game starts from scratch. This only ran during a game, so an
         attempt that ended before going live left was_active set - and the
         peer of the next attempt never paused (TIERES x JeffersonCoimbra,
         2026-11-30) - and possibly a go-live sequence half run. */
      if (seen_game != s_kaillera_game_serial) {
         seen_game                     = s_kaillera_game_serial;
         was_active                    = false;
         resume_asked                  = false;
         s_peer_initial_pause_deadline = 0;
         s_rc_seq                      = RC_SEQ_NONE;
         s_rc_neutral_input_until      = 0;
         s_rc_state_ready_pending      = false;
         s_rc_auto_frame               = -1;
         s_rc_following                = false;
         s_rc_host_at_since            = 0;
         s_rc_host_at_last             = 0;
         s_rc_follow_at                = -1;
         RetryConnectDropResumePoint();
      }
      if (now_active && !was_active && !kailleraRetryConnectCanControl()) {
         s_peer_initial_pause_deadline = GetTickCount() + RETRYCONNECT_PEER_INITIAL_PLAY_MS;
         if (s_peer_initial_pause_deadline == 0)
            s_peer_initial_pause_deadline = 1;
      }
      was_active = now_active;
      /* Live (or never a replay): that pause belongs to the replay only. */
      if (!now_active)
         s_peer_initial_pause_deadline = 0;
      /* The host is playing the replay again (unpaused after its saved point
         loaded): it looks for the moment itself now, and goes live with Enter. */
      if (s_rc_auto_frame >= 0 && kailleraRetryConnectCanControl()) {
         s_rc_auto_frame = -1;
         RetryConnectQuietEnd();
      }
      /* Host: the match's saved point, if this PC has one for this replay -
         asked once the core has run a couple of frames, then pause; it's
         loaded and handed to everyone from kailleraRetryConnectPauseTick(). */
      if (     now_active && !resume_asked && current_core_frame >= 3
            && kailleraRetryConnectCanControl()) {
         resume_asked = true;
         if (RetryConnectTakeResumePoint())
            command_event(CMD_EVENT_PAUSE, NULL);
      }
   }
   if (s_peer_initial_pause_deadline != 0 &&
         (LONG)(GetTickCount() - s_peer_initial_pause_deadline) >= 0) {
      s_peer_initial_pause_deadline = 0;
      /* No saved point came: the host fast-forwards and presses Enter. */
      RetryConnectQuietEnd();
      command_event(CMD_EVENT_PAUSE, NULL);
   }

   RetryConnectQuietTick();

   /* Covers the rare case where RC_ACTION_GO_LIVE arrives while still in the
      initial unpaused free-play window above - see TickRetryConnectSequence()'s
      own doc comment. */
   TickRetryConnectSequence();

   RetryConnectEndGuardTick();

   if (kailleraRetryConnectPollF == NULL)
      return;

   /* A state waiting for the pause that didn't happen yet: pause again, and
      the rest of the messages wait in the DLL until it's loaded. */
   if (s_rc_state_ready_pending) {
      command_event(CMD_EVENT_PAUSE, NULL);
      return;
   }

   action = 0;
   frame_index = 0;
   while (!s_rc_state_ready_pending && kailleraRetryConnectPollF(&action, &frame_index))
      DispatchRetryConnectAction(action, true);

   /* Where the host is (host) / keeping up with it (the other PCs). */
   RetryConnectHostAtTick();
   RetryConnectFollowHost(false);
#endif
}

/* Host-only, only while genuinely paused and no hand-off already in
   progress - starts the multi-stage go-live sequence (see the big comment
   above ApplyRetryConnectStateReady()). Shared by the raw Enter-key poll
   below and the toolbar's "Selecionar" button, so both trigger the exact
   same sequence instead of two independent copies of this 3-line dance. */
static void RetryConnectRequestGoLive(void) {
   if (!kailleraRetryConnectCanControl() || s_rc_seq != RC_SEQ_NONE)
      return;
   s_rc_auto_frame = -1; /* Enter before everyone confirmed */
   s_rc_seq = RC_SEQ_HOST_PRE_GO_LIVE;
   s_rc_seq_deadline = GetTickCount() + RETRYCONNECT_PRE_GO_LIVE_MS;
   if (s_rc_seq_deadline == 0)
      s_rc_seq_deadline = 1;
}

/* See the forward declaration next to the toolbar code above. */
static bool RetryConnectSelectReady(void) {
   return s_rc_seq == RC_SEQ_NONE;
}

void kailleraRetryConnectPauseTick() {
#if defined(N02_WIN32) || defined(N02_LINUX)
   /* no-op - see kailleraRetryConnectCanControl() above */
#else
   static bool old_enter_pressed = false;
   bool enter_pressed;
   int action;
   int frame_index;

   if (kailleraRetryConnectPollF == NULL)
      return;

   /* The saved point taken on the replay's first frames (host) - see
      kailleraRetryConnectFrameTick(). */
   if (s_rc_resume_buf)
      RetryConnectApplyResumePoint();

   /* A state that arrived during a frame - see DispatchRetryConnectAction(). */
   if (s_rc_state_ready_pending) {
      s_rc_state_ready_pending = false;
      ApplyRetryConnectStateReady();
   }

   /* Enter (commit to this point) - host only, only while actually paused
      (this function only runs from RUNLOOP_STATE_PAUSE, so we know we are).
      No native RetroArch hotkey exists for this, so it's a direct key check
      here rather than going through the input-remapping/hotkey system. */
   enter_pressed = (GetAsyncKeyState(VK_RETURN) & 0x8000) ? true : false;
   if (enter_pressed && !old_enter_pressed)
      RetryConnectRequestGoLive();
   old_enter_pressed = enter_pressed;

   TickRetryConnectSequence();

   /* Remote RESUME/GO_LIVE/STATE_READY arriving while we're already paused -
      the normal per-frame drain (kailleraRetryConnectFrameTick(), called from
      core_run()) does not run at all while paused, so this is the only place
      a paused client ever sees these. */
   action = 0;
   frame_index = 0;
   while (kailleraRetryConnectPollF(&action, &frame_index))
      DispatchRetryConnectAction(action, false);

   /* Host on the saved point: everyone has it yet? (their answers came in
      with the drain above) */
   RetryConnectAutoGoLiveTick();
   RetryConnectQuietTick();
   /* A player's PC waiting for the host to play on. */
   RetryConnectFollowHost(true);
   /* The host paused: its news goes out at once when it plays again. */
   if (kailleraRetryConnectCanControl())
      s_rc_host_at_last = 0;
#endif
}

/* Shows/positions/repaints the shared toolbar (see PlaybackToolbarPaint()'s
   rc_mode branch) for retry-connect and captures the host's periodic
   rewind checkpoints - the retry-connect counterpart to
   kailleraPlaybackRewindTick(), called from the exact same two call sites
   (runloop.c, both while paused and during normal core_run() frames) since
   the toolbar needs to stay usable in either state, same as solo Playback's.
   Only ever calls PlaybackToolbarSetVisible() for its OWN transitions
   (entering or leaving retry-connect) - NOT unconditionally on every "not
   active" tick, since that would stomp the SAME call
   kailleraPlaybackRewindTick() just made a moment earlier for solo Playback/
   Watch Live (both "not retry-connect" too, but very much still meant to
   show the toolbar) - this actually happened once already (Watch Live's
   toolbar going invisible the moment this function shipped), hence the
   explicit transition-only guard rather than the more obvious-looking
   unconditional call. No-op outside retry-connect. */
void kailleraRetryConnectToolbarTick(void) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   /* no-op - see kailleraRetryConnectCanControl() above */
#else
   static bool was_active = false;
   static long seen_game  = -1;
   bool now_active = kailleraRetryConnectActive();
   bool can_control = now_active && kailleraRetryConnectCanControl();

   /* A new game: the previous one may have ended mid-attempt (this only runs
      during a game, so was_active stayed set) - its checkpoints and toolbar go
      now, and the transition below runs again for this game's own attempt. */
   if (seen_game != s_kaillera_game_serial) {
      seen_game = s_kaillera_game_serial;
      if (was_active) {
         RetryConnectCheckpointReset();
         if (!now_active)
            PlaybackToolbarSetVisible(false);
      }
      was_active = false;
   }

   if (now_active != was_active) {
      /* New session (or the previous one just ended) - old checkpoints
         point at a different replay file entirely, same reasoning as
         PlaybackRewindReset()'s own call site. */
      RetryConnectCheckpointReset();
      if (!now_active)
         PlaybackToolbarSetVisible(false); /* we were the one showing it - hide it on our way out */
   }
   was_active = now_active;

   if (!now_active)
      return;

   /* Not while a saved point's start shows only the countdown (it would
      also cover the countdown's bar, at the bottom too). */
   PlaybackToolbarSetVisible(!KOsdHolding() && s_rc_seq != RC_SEQ_COUNTDOWN
         && GetForegroundWindow() == win32_get_window());

   PlaybackToolbarPosition(s_pb_toolbar);
   PlaybackToolbarRefresh(); /* Pause/FF/progress reflect live state, which can change from the keyboard too */

   if (can_control) {
      runloop_state_t *runloop_st = runloop_state_get_ptr();
      bool paused = (runloop_st->flags & RUNLOOP_FLAG_PAUSED) ? true : false;
      if (!paused)
         RetryConnectCheckpointMaybeCapture(kailleraRetryConnectGetFrameIndex());
      /* Applies a pending Rebobinar selection - see RewindPress(). */
      RewindTick(&s_rc_ring, kailleraRetryConnectGetFrameIndex(), RetryConnectApplyCheckpoint);
   }
#endif
}

void kailleraChatSendExternal(const char* messge) {
   if (strlen(messge) > 0)
   {
#if defined(N02_WIN32) || defined(N02_LINUX)
      client.gameplay.sendChat(messge);
#else
      kailleraChatSendF(messge);
#endif
   }
}

void EndKailleraGame() {
   if (kailleraInitialisedInternal) {
      bool broadcaster_end = kailleraBroadcasterEnabled();
      /* Before the content closes: let ffmpeg finish the stream cleanly. */
      if (broadcaster_end)
         kailleraBroadcasterRecordStop();
      kailleraSyncGameEnd();
      kailleraWaitSaveLoad = 0;
      kailleraNetplay = false;
      kailleraPlaybackMode = false;
      kailleraInitialisedInternal = 0;
      stop_execute_shit = 0;
#if defined(N02_WIN32) || defined(N02_LINUX)
      client.gameplay.endGame();
#else
      kailleraEndGameF();
#endif
      command_event(CMD_EVENT_CLOSE_CONTENT, NULL);
#if !defined(N02_WIN32) && !defined(N02_LINUX)
      /* The replay toolbar is only hidden by the per-frame ticks, which stop
         with the game - a Reconectar attempt ended by a Drop (or the room
         closing) left it over the empty window. */
      PlaybackToolbarSetVisible(false);
      /* Core unloaded, card files closed: the DLL can send the online
         memory cards back (no-op for any other game). */
      if (kailleraMemcardFinishF != NULL)
         kailleraMemcardFinishF();
#endif
      if (broadcaster_end)
         kailleraBroadcasterQuit("Watch Live session ended");
   }
}

void GetClientVersion(char* version) {
#if defined(N02_WIN32) || defined(N02_LINUX)
   strcpy(version, clientInfo.name);
   strcat(version, " v");
   strcat(version, clientInfo.version);
   strcat(version, " ");
   strcat(version, clientInfo.buildDate);
#else
   kailleraGetVersionF(version);
#endif
}

#ifdef N02_LINUX
#define PATHSEPARATOR "/"
#else
#define PATHSEPARATOR "\\"
#endif

void AddGamesToList() {
   char path[1024];
   char temp[256];
   char gname[128];
   char cn[64];
   char* ch;
   const struct playlist_entry* entry = NULL;

   kailleraGames = kailleraRomNames;
   memset(kailleraRomNames, 0, sizeof(kailleraRomNames));
   memset(filePathK, 0, sizeof(filePathK));
   memset(corePaths, 0, sizeof(corePaths));
   totalGames = 0;
   missingGames = 0;

   for (int i = 0; i < playlist_size(g_defaults.content_history) && i < MAX_GAMES; i++) {
      playlist_get_index(g_defaults.content_history, i, &entry);
      if (entry->path != NULL && entry->core_name != NULL && entry->core_path != NULL) {
         bool exists = path_is_valid(entry->path);
         if (exists) {
            strlcpy(filePathK[totalGames], entry->path, sizeof(filePathK[totalGames]));
            strlcpy(corePaths[totalGames], entry->core_path, sizeof(corePaths[totalGames]));
         }
         strcpy(path, entry->path);
         strcpy(cn, entry->core_name);
         ch = strtok(path, PATHSEPARATOR);
         while (ch != NULL) {
            strcpy(temp, ch);
            ch = strtok(NULL, PATHSEPARATOR);
         }
         *gname = 0;
         if (strstr(cn, "(") != NULL) {
            ch = strtok(cn, "(");
            ch = strtok(NULL, ")");
            strcat(gname, ch);
         } else strcat(gname, cn);    
         strcat(gname, ": ");
         strcat(gname, temp);
         gname[127] = 0;
         if (!exists) {
            /* The ISO isn't there anymore: not in the list (creating a room
               with it would drop the player at Start), only remembered. */
            if (missingGames < MAX_GAMES) {
               strlcpy(missingNames[missingGames], gname, sizeof(missingNames[missingGames]));
               strlcpy(missingPaths[missingGames], entry->path, sizeof(missingPaths[missingGames]));
               missingGames++;
            }
            continue;
         }
#if defined(N02_WIN32) || defined(N02_LINUX)
         client.games.add(gname, MAX_INPUTS);
#endif
         strncpy(kailleraGames, gname, strlen(gname) + 1);
         kailleraGames += strlen(gname) + 1;
         totalGames++;
      }
   }
   *++kailleraGames = '\0';
}

/* TAB opens the chat - RetroArch's "Netplay Player Chat" hotkey, which this
   fork sends to the Kaillera room (netplay_input_chat()) - in every Kaillera
   game, P2P or Server (Walter, 2026-10-08), whatever key an older
   retroarch.cfg had there. Not if TAB already does something else (a
   player's button or another hotkey). Saved with the config like any bind
   changed in the menu. */
void input_keyboard_mapping_bits(unsigned mode, unsigned key); /* input/input_driver.c */
static void kailleraChatKeyTab(void)
{
   unsigned user, i;
   struct retro_keybind *chat = &input_config_binds[0][RARCH_NETPLAY_PLAYER_CHAT];
   enum retro_key old         = chat->key;
   bool old_in_use            = false;

   if (old == RETROK_TAB)
      return;
   for (user = 0; user < MAX_USERS; user++)
   {
      for (i = 0; i < RARCH_BIND_LIST_END; i++)
      {
         const struct retro_keybind *bind = &input_config_binds[user][i];
         if (bind == chat)
            continue;
         if (bind->key == RETROK_TAB)
            return;
         if (bind->key == old)
            old_in_use = true;
      }
   }
   chat->key = RETROK_TAB;
   /* Keys bound to something aren't passed on to the core as keyboard
      input (input_keyboard_mapping_bits(), as when reading the config). */
   if (old != RETROK_UNKNOWN && !old_in_use)
      input_keyboard_mapping_bits(0, old);
   input_keyboard_mapping_bits(1, RETROK_TAB);
   RARCH_LOG("[Kaillera] Chat: TAB.\n");
}

void kMessage_core_info()
{
#if defined(N02_WIN32) || defined(N02_LINUX)
   client.gameplay.synchronizeGame(0, 0);
#endif
   kailleraChatKeyTab();
   struct retro_system_info* system = &runloop_state_get_ptr()->system.info;
   if (system->library_name != NULL)
   {
      char str[80] = "[CORE] ";
      strcat(str, system->library_name);
      strcat(str, " ");
      strcat(str, system->library_version);
      kailleraChatSendExternal(str);
#ifdef KAILLERA_DEFAULT
      kailleraPacketSize = KAILLERA_NEED_ANALOG; //8 bytes should be always until we find stable way detect core input size before loading
#endif
   }

   kailleraSyncContentLoaded();
}

void cp1251_to_utf8(char* out, const char* in) {
   static const char table[128][5] = {
       "\2\xD0\x82","\2\xD0\x83","\3\xE2\x80\x9A","\2\xD1\x93",
       "\3\xE2\x80\x9E","\3\xE2\x80\xA6","\3\xE2\x80\xA0","\3\xE2\x80\xA1",
       "\3\xE2\x82\xAC","\3\xE2\x80\xB0","\2\xD0\x89","\3\xE2\x80\xB9",
       "\2\xD0\x8A","\2\xD0\x8C","\2\xD0\x8B","\2\xD0\x8F",
       "\2\xD1\x92","\3\xE2\x80\x98","\3\xE2\x80\x99","\3\xE2\x80\x9C",
       "\3\xE2\x80\x9D","\3\xE2\x80\xA2","\3\xE2\x80\x93","\3\xE2\x80\x94",
       "\0","\3\xE2\x84\xA2","\2\xD1\x99","\3\xE2\x80\xBA",
       "\2\xD1\x9A","\2\xD1\x9C","\2\xD1\x9B","\2\xD1\x9F",
       "\2\xC2\xA0","\2\xD0\x8E","\2\xD1\x9E","\2\xD0\x88",
       "\2\xC2\xA4","\2\xD2\x90","\2\xC2\xA6","\2\xC2\xA7",
       "\2\xD0\x81","\2\xC2\xA9","\2\xD0\x84","\2\xC2\xAB",
       "\2\xC2\xAC","\2\xC2\xAD","\2\xC2\xAE","\2\xD0\x87",
       "\2\xC2\xB0","\2\xC2\xB1","\2\xD0\x86","\2\xD1\x96",
       "\2\xD2\x91","\2\xC2\xB5","\2\xC2\xB6","\2\xC2\xB7",
       "\2\xD1\x91","\3\xE2\x84\x96","\2\xD1\x94","\2\xC2\xBB",
       "\2\xD1\x98","\2\xD0\x85","\2\xD1\x95","\2\xD1\x97",
       "\2\xD0\x90","\2\xD0\x91","\2\xD0\x92","\2\xD0\x93",
       "\2\xD0\x94","\2\xD0\x95","\2\xD0\x96","\2\xD0\x97",
       "\2\xD0\x98","\2\xD0\x99","\2\xD0\x9A","\2\xD0\x9B",
       "\2\xD0\x9C","\2\xD0\x9D","\2\xD0\x9E","\2\xD0\x9F",
       "\2\xD0\xA0","\2\xD0\xA1","\2\xD0\xA2","\2\xD0\xA3",
       "\2\xD0\xA4","\2\xD0\xA5","\2\xD0\xA6","\2\xD0\xA7",
       "\2\xD0\xA8","\2\xD0\xA9","\2\xD0\xAA","\2\xD0\xAB",
       "\2\xD0\xAC","\2\xD0\xAD","\2\xD0\xAE","\2\xD0\xAF",
       "\2\xD0\xB0","\2\xD0\xB1","\2\xD0\xB2","\2\xD0\xB3",
       "\2\xD0\xB4","\2\xD0\xB5","\2\xD0\xB6","\2\xD0\xB7",
       "\2\xD0\xB8","\2\xD0\xB9","\2\xD0\xBA","\2\xD0\xBB",
       "\2\xD0\xBC","\2\xD0\xBD","\2\xD0\xBE","\2\xD0\xBF",
       "\2\xD1\x80","\2\xD1\x81","\2\xD1\x82","\2\xD1\x83",
       "\2\xD1\x84","\2\xD1\x85","\2\xD1\x86","\2\xD1\x87",
       "\2\xD1\x88","\2\xD1\x89","\2\xD1\x8A","\2\xD1\x8B",
       "\2\xD1\x8C","\2\xD1\x8D","\2\xD1\x8E","\2\xD1\x8F"
   };
   while (*in)
   {
      if (*in & 0xC0) {
         const char* p = table[(int)(0x7f & *in++)];
         if (!*p)
            continue;
         *out++ = p[1];
         if (*p == 1)
            continue;
         *out++ = p[2];
         if (*p == 2)
            continue;
         *out++ = p[3];
      }
      else
         *out++ = *in++;
   }
   *out = 0;
}
