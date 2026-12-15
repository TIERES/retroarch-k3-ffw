/*  WE Camp broadcaster output (record driver "wecamp").
 *
 *  Sends the core's frames and audio to an external ffmpeg.exe through two
 *  named pipes (raw rgb565le video + s16le stereo audio). ffmpeg encodes
 *  H.264/AAC and pushes to YouTube (RTMP) or writes a file.
 *
 *  Why not RetroArch's own record_ffmpeg: this fork is built without FFmpeg
 *  (HAVE_FFMPEG = 0). An external ffmpeg also lets the encoder settings change
 *  without a rebuild.
 *
 *  Timing: during a Watch Live game the main thread blocks inside the DLL
 *  whenever the live input has not arrived yet, so frames come in bursts and
 *  gaps. The pipes are therefore fed by two threads paced by the wall clock:
 *  the video thread sends the most recent frame every 1/fps s (repeating it
 *  during a stall), and the audio thread sends exactly "elapsed time x sample
 *  rate" samples (silence on underrun, a +-0.5% resampling to keep the
 *  queue near its target). The stream keeps flowing at real time no matter
 *  what the emulation does, and the main thread never waits on ffmpeg.
 *  Video is delayed by the audio queue's target latency to keep A/V in sync.
 *
 *  If ffmpeg dies or stops reading for 30 s (e.g. the RTMP connection
 *  dropped) it is restarted with new pipes (backoff up to 30 s).
 *
 *  Only enabled when WECAMP_BROADCASTER is set; configuration comes from
 *  the environment:
 *    WECAMP_STREAM_URL       rtmp(s)://... or a file path (required)
 *    WECAMP_FFMPEG           ffmpeg.exe path            (default ffmpeg.exe)
 *    WECAMP_STREAM_SIZE      WxH                        (default 960x720)
 *    WECAMP_STREAM_FPS       output fps                 (default 30)
 *    WECAMP_STREAM_VBITRATE  x264 bitrate               (default 4000k)
 *    WECAMP_STREAM_ABITRATE  AAC bitrate                (default 128k)
 *    WECAMP_STREAM_PRESET    x264 preset                (default ultrafast)
 *    WECAMP_FFMPEG_LOG       ffmpeg's stderr log        (default wecamp-ffmpeg.log)
 *    WECAMP_STREAM_OVERLAY   the players' nicks over the game, centered at
 *                            the top (default: none). A folder (agent
 *                            2026-12-09): the pieces the agent made at their
 *                            final size - base2.png / base4.png (the WE Camp
 *                            bar for 1 or 2 players a side) and each player's
 *                            tag (number + nick) for every box, pN-R-S.png
 *                            (R: u the one-bar layout, a/b the top/bottom bar;
 *                            S: e left, d right). The boxes follow the sides
 *                            picked at the game's controller select (WE3:
 *                            its Exhibition mode, inside the match) -
 *                            kailleraSyncPadSides(), flipped while the
 *                            teams have changed ends (2nd half, extra
 *                            time's 2nd half); before that, and in
 *                            other games, P1/P3 left, P2/P4 right. A player
 *                            on no side is left out.
 *                            A PNG file instead: ffmpeg blends it as is.
 */

#if defined(_WIN32) && !defined(_XBOX) && !defined(__WINRT__)

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <compat/strl.h>
#include <formats/image.h>

#include "../record_driver.h"
#include "../../runloop.h"
#include "../../verbosity.h"
#include "../../kaillera/kaillera_sync.h"

#define WC_SLOTS          8     /* raw frames kept for the video thread */
#define WC_AUDIO_TARGET   0.080 /* s - steady audio queue (= video delay) */
#define WC_AUDIO_HIGH     0.400 /* s - above this, drop down to the target */
#define WC_AUDIO_RING_SEC 4
#define WC_RATE_ADJ       0.005 /* max resampling correction */
#define WC_IO_TIMEOUT_MS  30000 /* ffmpeg not reading for this long = dead */

typedef struct
{
   uint8_t *buf;
   unsigned w, h;
   size_t   pitch;  /* packed: w * bpp */
   double   ts;
   uint8_t  sides[4];  /* the overlay's sides at this frame (kailleraSyncPadSides) */
   bool     has_sides;
} wc_slot_t;

typedef struct
{
   /* config */
   char     ffmpeg[MAX_PATH];
   char     url[2048];
   char     log_path[MAX_PATH];
   char     overlay[MAX_PATH]; /* a PNG for ffmpeg; "" = none (or the kit below) */

   /* The overlay kit (WECAMP_STREAM_OVERLAY = a folder), composed here. Only
      the video thread touches comp. */
   bool     kit;
   struct texture_image base[2];       /* base2.png, base4.png */
   struct texture_image tag[4][3][2];  /* player, row (u, a, b), side (e, d) */
   unsigned kit_players;               /* tags for players 1..kit_players */
   uint32_t *comp;                     /* the composed overlay (ARGB) */
   unsigned comp_w, comp_h;
   uint32_t comp_key;                  /* the arrangement in comp (0 = none yet) */
   char     vbitrate[32], abitrate[32], preset[32];
   unsigned out_w, out_h, fps;
   unsigned rate;      /* core sample rate */
   unsigned bpp;       /* input bytes per pixel: 2 (RGB565) or 4 (XRGB8888) */
   size_t   slot_cap;

   /* frames: main thread writes slot[seq % N], video thread copies one out */
   CRITICAL_SECTION v_cs;
   wc_slot_t slot[WC_SLOTS];
   unsigned  seq;

   /* audio ring, stereo frames */
   CRITICAL_SECTION a_cs;
   int16_t *ring;
   size_t   ring_cap, ring_r, ring_fill;

   /* threads */
   HANDLE        stop_evt;
   HANDLE        supervisor;
   volatile LONG stopping;
   double        t0;   /* wall clock of output sample/frame 0, per ffmpeg run */

   /* stats */
   volatile LONG v_skipped, a_underruns, a_resyncs, restarts;
} wc_t;

static double wc_now(void)
{
   static LARGE_INTEGER fq;
   LARGE_INTEGER c;
   if (!fq.QuadPart)
      QueryPerformanceFrequency(&fq);
   QueryPerformanceCounter(&c);
   return (double)c.QuadPart / (double)fq.QuadPart;
}

static void wc_env(const char *name, char *out, size_t len, const char *def)
{
   DWORD n = GetEnvironmentVariableA(name, out, (DWORD)len);
   if (!n || n >= len)
      strlcpy(out, def, len);
}

/* e.g. "4000k" -> "8000k" (bufsize = 2 x bitrate); anything else is passed as is */
static void wc_double_rate(const char *in, char *out, size_t len)
{
   char *end = NULL;
   long  v   = strtol(in, &end, 10);
   if (v > 0 && end && (*end == 'k' || *end == 'K' || *end == 'M' || *end == 'm' || !*end))
      snprintf(out, len, "%ld%s", v * 2, end);
   else
      strlcpy(out, in, len);
}

/* --- overlapped pipe I/O that gives up when ffmpeg dies or we stop ------- */

static bool wc_wait_io(HANDLE pipe, OVERLAPPED *ov, HANDLE proc, HANDLE stop, DWORD timeout)
{
   HANDLE w[3];
   DWORD  r;
   w[0] = ov->hEvent;
   w[1] = proc;
   w[2] = stop;
   r    = WaitForMultipleObjects(3, w, FALSE, timeout);
   if (r == WAIT_OBJECT_0)
      return true;
   CancelIoEx(pipe, ov);
   {
      DWORD n;
      GetOverlappedResult(pipe, ov, &n, TRUE);
   }
   return false;
}

static bool wc_connect(HANDLE pipe, HANDLE ev, HANDLE proc, HANDLE stop)
{
   OVERLAPPED ov;
   DWORD n;
   memset(&ov, 0, sizeof(ov));
   ov.hEvent = ev;
   ResetEvent(ev);
   if (ConnectNamedPipe(pipe, &ov))
      return true;
   switch (GetLastError())
   {
      case ERROR_PIPE_CONNECTED:
         return true;
      case ERROR_IO_PENDING:
         if (!wc_wait_io(pipe, &ov, proc, stop, 20000))
            return false;
         return GetOverlappedResult(pipe, &ov, &n, FALSE) ? true : false;
      default:
         return false;
   }
}

static bool wc_write(HANDLE pipe, HANDLE ev, HANDLE proc, HANDLE stop,
      const void *data, size_t len)
{
   const uint8_t *p = (const uint8_t*)data;
   while (len)
   {
      OVERLAPPED ov;
      DWORD n     = 0;
      DWORD chunk = len > (1u << 20) ? (1u << 20) : (DWORD)len;
      memset(&ov, 0, sizeof(ov));
      ov.hEvent = ev;
      ResetEvent(ev);
      if (!WriteFile(pipe, p, chunk, NULL, &ov))
      {
         if (GetLastError() != ERROR_IO_PENDING)
            return false;
         if (!wc_wait_io(pipe, &ov, proc, stop, WC_IO_TIMEOUT_MS))
            return false;
      }
      if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || !n)
         return false;
      p   += n;
      len -= n;
   }
   return true;
}

/* --- video ---------------------------------------------------------------- */

/* Nearest-neighbour scale of one raw frame onto the fixed RGB565 canvas.
 * PS1 output is always shown as 4:3, whatever its pixel size. */
static void wc_scale(const wc_t *wc, const wc_slot_t *s, uint16_t *dst)
{
   unsigned x, y;
   if (!s->buf || !s->w || !s->h)
   {
      memset(dst, 0, (size_t)wc->out_w * wc->out_h * 2);
      return;
   }
   for (y = 0; y < wc->out_h; y++)
   {
      const uint8_t *row = s->buf + (size_t)(y * s->h / wc->out_h) * s->pitch;
      uint16_t        *o = dst + (size_t)y * wc->out_w;
      if (wc->bpp == 4)
         for (x = 0; x < wc->out_w; x++)
         {
            uint32_t c = ((const uint32_t*)row)[x * s->w / wc->out_w];
            o[x] = (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
         }
      else
         for (x = 0; x < wc->out_w; x++)
            o[x] = ((const uint16_t*)row)[x * s->w / wc->out_w];
   }
}

/* --- overlay kit: the players' nicks, following the sides picked ---------- */

static bool wc_png(struct texture_image *img, const char *dir, const char *name)
{
   char path[MAX_PATH];
   memset(img, 0, sizeof(*img));
   img->supports_rgba = false; /* 0xAARRGGBB */
   snprintf(path, sizeof(path), "%s\\%s", dir, name);
   if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
      return false;
   return image_texture_load(img, path) && img->pixels;
}

static void wc_kit_free(wc_t *wc)
{
   unsigned p, r, s;
   for (p = 0; p < 2; p++)
      if (wc->base[p].pixels)
         image_texture_free(&wc->base[p]);
   for (p = 0; p < 4; p++)
      for (r = 0; r < 3; r++)
         for (s = 0; s < 2; s++)
            if (wc->tag[p][r][s].pixels)
               image_texture_free(&wc->tag[p][r][s]);
   free(wc->comp);
   wc->comp = NULL;
   wc->kit  = false;
}

/* The two bars and every player's tag for every box (same size as the bars:
   each tag is already in its place). Players 1..n: as many as have all six. */
static bool wc_kit_load(wc_t *wc, const char *dir)
{
   static const char rows[3] = { 'u', 'a', 'b' }, sides[2] = { 'e', 'd' };
   unsigned p, r, s;
   char name[32];

   if (!wc_png(&wc->base[0], dir, "base2.png") || !wc_png(&wc->base[1], dir, "base4.png")
         || wc->base[0].width != wc->base[1].width || wc->base[0].height != wc->base[1].height)
      return false;
   wc->comp_w = wc->base[0].width;
   wc->comp_h = wc->base[0].height;
   for (p = 0; p < 4; p++)
   {
      bool all = true;
      for (r = 0; r < 3; r++)
         for (s = 0; s < 2; s++)
         {
            struct texture_image *t = &wc->tag[p][r][s];
            snprintf(name, sizeof(name), "p%u-%c-%c.png", p + 1, rows[r], sides[s]);
            if (!wc_png(t, dir, name) || t->width != wc->comp_w || t->height != wc->comp_h)
               all = false;
         }
      if (!all)
         break;
      wc->kit_players = p + 1;
   }
   if (!wc->kit_players)
      return false;
   return (wc->comp = (uint32_t*)malloc((size_t)wc->comp_w * wc->comp_h * 4)) != NULL;
}

/* src over dst, both 0xAARRGGBB, not premultiplied. */
static void wc_over(uint32_t *dst, const uint32_t *src, size_t n)
{
   size_t i;
   for (i = 0; i < n; i++)
   {
      uint32_t s = src[i], d = dst[i];
      unsigned sa = s >> 24, k, oa;
      if (!sa)
         continue;
      if (sa == 255)
      {
         dst[i] = s;
         continue;
      }
      k  = (d >> 24) * (255 - sa) / 255; /* what's left of dst */
      oa = sa + k;
      if (!oa)
         continue;
      dst[i] = (oa << 24)
         | ((((s >> 16) & 255) * sa + ((d >> 16) & 255) * k) / oa) << 16
         | ((((s >>  8) & 255) * sa + ((d >>  8) & 255) * k) / oa) << 8
         |  (((s        & 255) * sa + ( d        & 255) * k) / oa);
   }
}

/* Composes (when the arrangement changes) and blends the overlay onto the
   RGB565 frame, centered at the top. Left boxes: whoever plays on the left
   now (LOCAL; VISITA once the teams change ends), in number order; right
   boxes: the right side. No
   choice to read (menus, an engine without the table): P1/P3 left, P2/P4
   right. Up to 2 a side; one a side = the one-bar layout. */
static void wc_overlay(wc_t *wc, const wc_slot_t *s, uint16_t *dst)
{
   unsigned left[2], right[2], nl = 0, nr = 0, i, j, x0, w, h;
   uint32_t key;
   bool four;

   for (i = 0; i < wc->kit_players; i++)
   {
      unsigned side = s->has_sides ? s->sides[i] : (i & 1);
      if (side == 0 && nl < 2)
         left[nl++] = i;
      else if (side == 1 && nr < 2)
         right[nr++] = i;
   }
   if (!nl && !nr)
      return;
   four = nl > 1 || nr > 1;
   key  = 1u | (four ? 2u : 0u) | (s->has_sides ? 4u : 0u);
   for (j = 0; j < 2; j++)
   {
      key |= (j < nl ? left[j]  + 1 : 0) << (3 + 6 * j);
      key |= (j < nr ? right[j] + 1 : 0) << (6 + 6 * j);
   }

   if (key != wc->comp_key)
   {
      size_t n = (size_t)wc->comp_w * wc->comp_h;
      char shown[64];
      int  o = 0;
      memcpy(wc->comp, wc->base[four ? 1 : 0].pixels, n * 4);
      for (j = 0; j < nl; j++)
         wc_over(wc->comp, wc->tag[left[j]][four ? 1 + j : 0][0].pixels, n);
      for (j = 0; j < nr; j++)
         wc_over(wc->comp, wc->tag[right[j]][four ? 1 + j : 0][1].pixels, n);
      wc->comp_key = key;
      o += snprintf(shown + o, sizeof(shown) - o, "esquerda");
      for (j = 0; j < nl; j++)
         o += snprintf(shown + o, sizeof(shown) - o, " P%u", left[j] + 1);
      o += snprintf(shown + o, sizeof(shown) - o, ", direita");
      for (j = 0; j < nr; j++)
         o += snprintf(shown + o, sizeof(shown) - o, " P%u", right[j] + 1);
      RARCH_LOG("[WE Camp]: overlay: %s (%s)\n", shown,
            s->has_sides ? "lados escolhidos no jogo" : "ordem da sala");
   }

   w  = wc->comp_w < wc->out_w ? wc->comp_w : wc->out_w;
   h  = wc->comp_h < wc->out_h ? wc->comp_h : wc->out_h;
   x0 = (wc->out_w - w) / 2;
   for (j = 0; j < h; j++)
   {
      const uint32_t *src = wc->comp + (size_t)j * wc->comp_w;
      uint16_t       *row = dst + (size_t)j * wc->out_w + x0;
      for (i = 0; i < w; i++)
      {
         uint32_t c = src[i];
         unsigned a = c >> 24, p, r, g, b;
         if (!a)
            continue;
         if (a == 255)
         {
            row[i] = (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
            continue;
         }
         p = row[i];
         r = (p >> 11) & 31; r = (r << 3) | (r >> 2);
         g = (p >>  5) & 63; g = (g << 2) | (g >> 4);
         b =  p        & 31; b = (b << 3) | (b >> 2);
         r = (((c >> 16) & 255) * a + r * (255 - a)) / 255;
         g = (((c >>  8) & 255) * a + g * (255 - a)) / 255;
         b = (( c        & 255) * a + b * (255 - a)) / 255;
         row[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
      }
   }
}

/* Copies out the newest frame at least WC_AUDIO_TARGET old (or the oldest
 * kept one if all are newer). Returns false while no frame exists yet. */
static bool wc_pick_frame(wc_t *wc, wc_slot_t *out, double now)
{
   bool ok = false;
   EnterCriticalSection(&wc->v_cs);
   if (wc->seq)
   {
      unsigned n    = wc->seq < WC_SLOTS ? wc->seq : WC_SLOTS;
      unsigned pick = (wc->seq - n) % WC_SLOTS; /* oldest kept */
      unsigned i;
      for (i = 1; i <= n; i++)
      {
         unsigned idx = (wc->seq - i) % WC_SLOTS;
         if (wc->slot[idx].ts <= now - WC_AUDIO_TARGET)
         {
            pick = idx;
            break;
         }
      }
      out->w         = wc->slot[pick].w;
      out->h         = wc->slot[pick].h;
      out->pitch     = wc->slot[pick].pitch;
      out->has_sides = wc->slot[pick].has_sides;
      memcpy(out->sides, wc->slot[pick].sides, sizeof(out->sides));
      memcpy(out->buf, wc->slot[pick].buf, out->pitch * out->h);
      ok = true;
   }
   LeaveCriticalSection(&wc->v_cs);
   return ok;
}

/* --- audio ---------------------------------------------------------------- */

typedef struct
{
   wc_t  *wc;
   HANDLE pipe, proc;
   volatile LONG failed;
} wc_audio_job_t;

static DWORD WINAPI wc_audio_thread(LPVOID arg)
{
   wc_audio_job_t *job   = (wc_audio_job_t*)arg;
   wc_t           *wc    = job->wc;
   HANDLE          ev    = CreateEventA(NULL, TRUE, FALSE, NULL);
   const double    rate  = (double)wc->rate;
   size_t          cap   = wc->rate;              /* 1 s of output per write, max */
   int16_t        *out   = (int16_t*)malloc(cap * 4);
   uint64_t        n_out = 0;
   double          phase = 0.0;

   if (!ev || !out || !wc_connect(job->pipe, ev, job->proc, wc->stop_evt))
      goto fail;

   while (!wc->stopping)
   {
      double  now    = wc_now();
      int64_t target = (int64_t)((now - wc->t0) * rate);
      int64_t need   = target - (int64_t)n_out;
      size_t  i, used;
      double  fill, step;

      if (need < (int64_t)(rate * 0.010))
      {
         if (WaitForSingleObject(wc->stop_evt, 10) == WAIT_OBJECT_0)
            break;
         continue;
      }
      if (need > (int64_t)cap)
      {
         /* We fell >1 s behind (ffmpeg was slow): skip ahead. */
         n_out = (uint64_t)(target - (int64_t)(rate * 0.020));
         need  = target - (int64_t)n_out;
      }

      EnterCriticalSection(&wc->a_cs);
      if (wc->ring_fill > (size_t)(rate * WC_AUDIO_HIGH))
      {
         size_t drop   = wc->ring_fill - (size_t)(rate * WC_AUDIO_TARGET);
         wc->ring_r    = (wc->ring_r + drop) % wc->ring_cap;
         wc->ring_fill -= drop;
         phase         = 0.0;
         InterlockedIncrement(&wc->a_resyncs);
      }
      fill = (double)wc->ring_fill / rate;
      step = 1.0 + (fill - WC_AUDIO_TARGET) / WC_AUDIO_TARGET * WC_RATE_ADJ;
      if (step > 1.0 + WC_RATE_ADJ) step = 1.0 + WC_RATE_ADJ;
      if (step < 1.0 - WC_RATE_ADJ) step = 1.0 - WC_RATE_ADJ;

      /* Linear-interpolation resample from the ring into `out`. */
      for (i = 0; i < (size_t)need; i++)
      {
         size_t k = (size_t)phase;
         if (k + 1 < wc->ring_fill)
         {
            const int16_t *a = wc->ring + ((wc->ring_r + k) % wc->ring_cap) * 2;
            const int16_t *b = wc->ring + ((wc->ring_r + k + 1) % wc->ring_cap) * 2;
            double f = phase - (double)k;
            out[i * 2]     = (int16_t)(a[0] + (b[0] - a[0]) * f);
            out[i * 2 + 1] = (int16_t)(a[1] + (b[1] - a[1]) * f);
            phase += step;
         }
         else
         {
            /* Underrun (stall or late audio): silence for the rest. */
            memset(out + i * 2, 0, ((size_t)need - i) * 4);
            InterlockedIncrement(&wc->a_underruns);
            break;
         }
      }
      used = (size_t)phase;
      if (used > wc->ring_fill)
         used = wc->ring_fill;
      wc->ring_r     = (wc->ring_r + used) % wc->ring_cap;
      wc->ring_fill -= used;
      phase         -= (double)used;
      if (i < (size_t)need)
         phase = 0.0;
      LeaveCriticalSection(&wc->a_cs);

      if (!wc_write(job->pipe, ev, job->proc, wc->stop_evt, out, (size_t)need * 4))
         goto fail;
      n_out += (uint64_t)need;
   }
   free(out);
   CloseHandle(ev);
   return 0;

fail:
   if (!wc->stopping)
      InterlockedExchange(&job->failed, 1);
   free(out);
   if (ev)
      CloseHandle(ev);
   return 1;
}

/* --- ffmpeg process + supervisor ------------------------------------------ */

static HANDLE wc_spawn_ffmpeg(wc_t *wc, const char *vpipe, const char *apipe, int run)
{
   char cmd[8192], bufsize[32], ov_in[MAX_PATH + 16];
   const char *fmt = (!strncmp(wc->url, "rtmp://", 7) || !strncmp(wc->url, "rtmps://", 8))
      ? "-f flv -flvflags no_duration_filesize " : "";
   /* The overlay is a 3rd input (one PNG frame: the overlay filter keeps
      repeating it) blended over the game, centered at the top. */
   const char *map = *wc->overlay
      ? "-filter_complex \"[0:v][2:v]overlay=(W-w)/2:0[v]\" -map \"[v]\" -map 1:a "
      : "-map 0:v -map 1:a ";
   SECURITY_ATTRIBUTES sa;
   STARTUPINFOA si;
   PROCESS_INFORMATION pi;
   HANDLE log_h, nul_h;
   BOOL ok;

   wc_double_rate(wc->vbitrate, bufsize, sizeof(bufsize));
   ov_in[0] = '\0';
   if (*wc->overlay)
      snprintf(ov_in, sizeof(ov_in), "-i \"%s\" ", wc->overlay);
   snprintf(cmd, sizeof(cmd),
         "\"%s\" -hide_banner -nostdin -loglevel warning -stats -stats_period 10 "
         "-probesize 32 -analyzeduration 0 -thread_queue_size 64 "
         "-f rawvideo -pix_fmt rgb565le -s %ux%u -framerate %u -i \"%s\" "
         "-probesize 32 -analyzeduration 0 -thread_queue_size 1024 "
         "-f s16le -ar %u -ac 2 -i \"%s\" "
         "%s%s"
         "-c:v libx264 -preset %s -b:v %s -maxrate %s -bufsize %s "
         "-g %u -keyint_min %u -sc_threshold 0 -pix_fmt yuv420p "
         "-c:a aac -b:a %s -ar %u "
         "%s\"%s\"",
         wc->ffmpeg,
         wc->out_w, wc->out_h, wc->fps, vpipe,
         wc->rate, apipe,
         ov_in, map,
         wc->preset, wc->vbitrate, wc->vbitrate, bufsize,
         wc->fps * 2, wc->fps * 2,
         wc->abitrate, wc->rate,
         fmt, wc->url);

   memset(&sa, 0, sizeof(sa));
   sa.nLength        = sizeof(sa);
   sa.bInheritHandle = TRUE;
   log_h = CreateFileA(wc->log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
         &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
   nul_h = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
         &sa, OPEN_EXISTING, 0, NULL);
   if (log_h != INVALID_HANDLE_VALUE)
   {
      char line[256];
      SYSTEMTIME st;
      DWORD n;
      GetLocalTime(&st);
      snprintf(line, sizeof(line), "\r\n==== %04u-%02u-%02u %02u:%02u:%02u ffmpeg run %d (%ux%u@%u %s %s) ====\r\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            run, wc->out_w, wc->out_h, wc->fps, wc->vbitrate, wc->preset);
      WriteFile(log_h, line, (DWORD)strlen(line), &n, NULL);
   }

   memset(&si, 0, sizeof(si));
   si.cb         = sizeof(si);
   si.dwFlags    = STARTF_USESTDHANDLES;
   si.hStdInput  = nul_h;
   si.hStdOutput = log_h;
   si.hStdError  = log_h;
   memset(&pi, 0, sizeof(pi));
   /* Below normal: if the CPU is short, the emulation must win - a slow
    * encoder only costs skipped output frames, a slow emulation stalls it. */
   ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
         CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi);
   if (log_h != INVALID_HANDLE_VALUE)
      CloseHandle(log_h);
   if (nul_h != INVALID_HANDLE_VALUE)
      CloseHandle(nul_h);
   if (!ok)
   {
      RARCH_ERR("[WE Camp]: could not start ffmpeg (\"%s\"): error %lu\n",
            wc->ffmpeg, GetLastError());
      return NULL;
   }
   CloseHandle(pi.hThread);
   return pi.hProcess;
}

static HANDLE wc_make_pipe(const char *name, DWORD out_buf)
{
   return CreateNamedPipeA(name,
         PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
         PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
         1, out_buf, 0, 0, NULL);
}

/* One ffmpeg run: returns true if it ended because we are stopping. */
static bool wc_run_once(wc_t *wc, int run)
{
   char vname[128], aname[128];
   HANDLE vpipe = INVALID_HANDLE_VALUE, apipe = INVALID_HANDLE_VALUE;
   HANDLE proc = NULL, athread = NULL, ev = NULL;
   wc_audio_job_t job;
   size_t frame_bytes = (size_t)wc->out_w * wc->out_h * 2;
   uint16_t *canvas = (uint16_t*)malloc(frame_bytes);
   wc_slot_t cur;
   uint64_t k = 0;
   bool stopped = false;

   memset(&job, 0, sizeof(job));
   memset(&cur, 0, sizeof(cur));
   cur.buf = (uint8_t*)malloc(wc->slot_cap);
   snprintf(vname, sizeof(vname), "\\\\.\\pipe\\wecamp-v-%lu-%d", GetCurrentProcessId(), run);
   snprintf(aname, sizeof(aname), "\\\\.\\pipe\\wecamp-a-%lu-%d", GetCurrentProcessId(), run);

   if (!canvas || !cur.buf)
      goto done;
   memset(canvas, 0, frame_bytes);
   vpipe = wc_make_pipe(vname, 1u << 20);
   apipe = wc_make_pipe(aname, 64u << 10);
   ev    = CreateEventA(NULL, TRUE, FALSE, NULL);
   if (vpipe == INVALID_HANDLE_VALUE || apipe == INVALID_HANDLE_VALUE || !ev)
   {
      RARCH_ERR("[WE Camp]: could not create the ffmpeg pipes (error %lu)\n", GetLastError());
      goto done;
   }
   if (!(proc = wc_spawn_ffmpeg(wc, vname, aname, run)))
      goto done;

   /* ffmpeg opens the video input first and probes it before opening the
    * audio one, so video must already flow when the audio thread connects. */
   if (!wc_connect(vpipe, ev, proc, wc->stop_evt))
   {
      RARCH_ERR("[WE Camp]: ffmpeg did not open the video pipe - see %s\n", wc->log_path);
      goto done;
   }
   wc->t0      = wc_now();
   job.wc      = wc;
   job.pipe    = apipe;
   job.proc    = proc;
   athread     = CreateThread(NULL, 0, wc_audio_thread, &job, 0, NULL);
   if (!athread)
      goto done;
   RARCH_LOG("[WE Camp]: streaming (ffmpeg run %d)\n", run);

   while (!wc->stopping && !job.failed)
   {
      double due = wc->t0 + (double)k / wc->fps;
      double now = wc_now();
      if (due > now)
      {
         DWORD ms = (DWORD)((due - now) * 1000.0);
         if (ms && WaitForSingleObject(wc->stop_evt, ms) == WAIT_OBJECT_0)
            break;
         now = wc_now();
      }
      if (wc_pick_frame(wc, &cur, now))
      {
         wc_scale(wc, &cur, canvas);
         if (wc->kit)
            wc_overlay(wc, &cur, canvas);
      }
      if (!wc_write(vpipe, ev, proc, wc->stop_evt, canvas, frame_bytes))
         break;
      k++;
      now = wc_now();
      if (now - (wc->t0 + (double)k / wc->fps) > 1.0)
      {
         /* >1 s behind (ffmpeg could not keep up): drop to real time. */
         uint64_t nk = (uint64_t)((now - wc->t0) * wc->fps);
         InterlockedExchangeAdd(&wc->v_skipped, (LONG)(nk - k));
         k = nk;
      }
   }
   stopped = wc->stopping ? true : false;

done:
   /* Closing our ends gives ffmpeg EOF on both inputs: it flushes the
    * encoder, closes the RTMP connection/file and exits. */
   if (athread)
   {
      if (!stopped)
         SetEvent(wc->stop_evt); /* unblock the audio thread... */
      WaitForSingleObject(athread, INFINITE);
      if (!stopped && !wc->stopping)
         ResetEvent(wc->stop_evt); /* ...and re-arm it for the next run */
      CloseHandle(athread);
   }
   if (vpipe != INVALID_HANDLE_VALUE)
      CloseHandle(vpipe);
   if (apipe != INVALID_HANDLE_VALUE)
      CloseHandle(apipe);
   if (proc)
   {
      DWORD code = 0;
      if (WaitForSingleObject(proc, stopped ? 15000 : 3000) != WAIT_OBJECT_0)
      {
         RARCH_WARN("[WE Camp]: ffmpeg did not exit, terminating it\n");
         TerminateProcess(proc, 1);
         WaitForSingleObject(proc, 5000);
      }
      GetExitCodeProcess(proc, &code);
      RARCH_LOG("[WE Camp]: ffmpeg run %d ended (exit %lu)\n", run, code);
      CloseHandle(proc);
   }
   if (ev)
      CloseHandle(ev);
   free(canvas);
   free(cur.buf);
   return stopped;
}

static DWORD WINAPI wc_supervisor(LPVOID arg)
{
   wc_t *wc  = (wc_t*)arg;
   int   run = 0;
   while (!wc->stopping)
   {
      double started = wc_now();
      if (wc_run_once(wc, ++run))
         break;
      if (wc->stopping)
         break;
      InterlockedIncrement(&wc->restarts);
      {
         /* Quick retry after a long healthy run, backoff when it keeps failing. */
         DWORD wait = (wc_now() - started > 60.0) ? 1000 : (DWORD)(run < 5 ? run * 2000 : 30000);
         RARCH_WARN("[WE Camp]: ffmpeg stopped - restarting in %lu ms\n", wait);
         if (WaitForSingleObject(wc->stop_evt, wait) == WAIT_OBJECT_0)
            break;
      }
   }
   return 0;
}

/* --- record_driver_t ------------------------------------------------------ */

static void wc_free(void *data)
{
   wc_t *wc = (wc_t*)data;
   unsigned i;
   if (!wc)
      return;
   if (wc->supervisor)
   {
      InterlockedExchange(&wc->stopping, 1);
      SetEvent(wc->stop_evt);
      WaitForSingleObject(wc->supervisor, INFINITE);
      CloseHandle(wc->supervisor);
   }
   if (wc->stop_evt)
      CloseHandle(wc->stop_evt);
   for (i = 0; i < WC_SLOTS; i++)
      free(wc->slot[i].buf);
   free(wc->ring);
   wc_kit_free(wc);
   DeleteCriticalSection(&wc->v_cs);
   DeleteCriticalSection(&wc->a_cs);
   free(wc);
}

static void *wc_init(const struct record_params *params)
{
   char tmp[64], size[32];
   unsigned i;
   wc_t *wc;

   if (!GetEnvironmentVariableA("WECAMP_BROADCASTER", tmp, sizeof(tmp)))
      return NULL;
   if (!(wc = (wc_t*)calloc(1, sizeof(*wc))))
      return NULL;
   InitializeCriticalSection(&wc->v_cs);
   InitializeCriticalSection(&wc->a_cs);

   wc_env("WECAMP_STREAM_URL", wc->url, sizeof(wc->url), "");
   if (!*wc->url)
   {
      RARCH_ERR("[WE Camp]: WECAMP_STREAM_URL is not set - nothing to stream to\n");
      goto error;
   }
   wc_env("WECAMP_FFMPEG",          wc->ffmpeg,   sizeof(wc->ffmpeg),   "ffmpeg.exe");
   wc_env("WECAMP_FFMPEG_LOG",      wc->log_path, sizeof(wc->log_path), "wecamp-ffmpeg.log");
   wc_env("WECAMP_STREAM_VBITRATE", wc->vbitrate, sizeof(wc->vbitrate), "4000k");
   wc_env("WECAMP_STREAM_ABITRATE", wc->abitrate, sizeof(wc->abitrate), "128k");
   wc_env("WECAMP_STREAM_PRESET",   wc->preset,   sizeof(wc->preset),   "ultrafast");
   wc_env("WECAMP_STREAM_SIZE",     size,         sizeof(size),         "960x720");
   wc_env("WECAMP_STREAM_FPS",      tmp,          sizeof(tmp),          "30");
   if (sscanf(size, "%ux%u", &wc->out_w, &wc->out_h) != 2
         || wc->out_w < 64 || wc->out_h < 64 || wc->out_w > 1920 || wc->out_h > 1080)
      wc->out_w = 640, wc->out_h = 480;
   wc->out_w &= ~1u; /* yuv420p needs even sizes */
   wc->out_h &= ~1u;
   wc->fps = (unsigned)atoi(tmp);
   if (wc->fps < 10 || wc->fps > 60)
      wc->fps = 30;
   wc_env("WECAMP_STREAM_OVERLAY", wc->overlay, sizeof(wc->overlay), "");
   if (*wc->overlay)
   {
      DWORD attr = GetFileAttributesA(wc->overlay);
      if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
      {
         /* the agent's kit: composed here, following the sides picked */
         if ((wc->kit = wc_kit_load(wc, wc->overlay)))
            RARCH_LOG("[WE Camp]: overlay %s (%ux%u, %u jogadores)\n", wc->overlay,
                  wc->comp_w, wc->comp_h, wc->kit_players);
         else
         {
            RARCH_WARN("[WE Camp]: overlay \"%s\" incomplete - streaming without it\n", wc->overlay);
            wc_kit_free(wc);
         }
         wc->overlay[0] = '\0';
      }
      /* a missing file (or a quote, which would break ffmpeg's command line)
         would stop the stream: go on without it */
      else if (strchr(wc->overlay, '"') || attr == INVALID_FILE_ATTRIBUTES)
      {
         RARCH_WARN("[WE Camp]: overlay \"%s\" not found - streaming without it\n", wc->overlay);
         wc->overlay[0] = '\0';
      }
      else
         RARCH_LOG("[WE Camp]: overlay %s\n", wc->overlay);
   }

   wc->rate = (unsigned)(params->samplerate + 0.5);
   if (wc->rate < 8000 || wc->rate > 192000)
      wc->rate = 44100;
   wc->bpp      = (params->pix_fmt == FFEMU_PIX_ARGB8888) ? 4 : 2;
   wc->slot_cap = (size_t)(params->fb_width ? params->fb_width : 1024)
                * (params->fb_height ? params->fb_height : 512) * wc->bpp;
   for (i = 0; i < WC_SLOTS; i++)
      if (!(wc->slot[i].buf = (uint8_t*)malloc(wc->slot_cap)))
         goto error;
   wc->ring_cap = (size_t)wc->rate * WC_AUDIO_RING_SEC;
   if (!(wc->ring = (int16_t*)malloc(wc->ring_cap * 4)))
      goto error;

   if (!(wc->stop_evt = CreateEventA(NULL, TRUE, FALSE, NULL)))
      goto error;
   if (!(wc->supervisor = CreateThread(NULL, 0, wc_supervisor, wc, 0, NULL)))
      goto error;

   {
      /* Log the destination without the stream key. */
      char shown[64];
      const char *p = strstr(wc->url, "://");
      if (p && (p = strchr(p + 3, '/')))
         snprintf(shown, sizeof(shown), "%.*s/...", (int)(p - wc->url), wc->url);
      else
         strlcpy(shown, wc->url, sizeof(shown));
      RARCH_LOG("[WE Camp]: broadcaster output %ux%u@%u %s/%s %s, audio %u Hz, input %s -> %s\n",
            wc->out_w, wc->out_h, wc->fps, wc->vbitrate, wc->abitrate, wc->preset,
            wc->rate, wc->bpp == 4 ? "XRGB8888" : "RGB565", shown);
   }
   return wc;

error:
   wc_free(wc);
   return NULL;
}

static bool wc_push_video(void *data, const struct record_video_data *vd)
{
   wc_t *wc = (wc_t*)data;
   wc_slot_t *s;
   size_t row;
   unsigned y;

   /* Catch-up fast-forward is not shown; a dupe keeps the previous frame. */
   if (!wc || !vd->data || vd->is_dupe || vd->pitch <= 0
         || (runloop_get_flags() & RUNLOOP_FLAG_FASTMOTION))
      return true;
   row = (size_t)vd->width * wc->bpp;
   if (!vd->width || !vd->height || row * vd->height > wc->slot_cap || row > (size_t)vd->pitch)
      return true;

   EnterCriticalSection(&wc->v_cs);
   s = &wc->slot[wc->seq % WC_SLOTS];
   for (y = 0; y < vd->height; y++)
      memcpy(s->buf + y * row, (const uint8_t*)vd->data + (size_t)y * vd->pitch, row);
   s->w         = vd->width;
   s->h         = vd->height;
   s->pitch     = row;
   s->ts        = wc_now();
   /* the sides as the game has them at this frame (main thread: the RAM is the core's now) */
   s->has_sides = wc->kit && kailleraSyncPadSides(s->sides);
   wc->seq++;
   LeaveCriticalSection(&wc->v_cs);
   return true;
}

static bool wc_push_audio(void *data, const struct record_audio_data *ad)
{
   wc_t *wc = (wc_t*)data;
   const int16_t *in;
   size_t n, w;

   if (!wc || !ad->data || !ad->frames
         || (runloop_get_flags() & RUNLOOP_FLAG_FASTMOTION))
      return true;
   in = (const int16_t*)ad->data;
   n  = ad->frames;

   EnterCriticalSection(&wc->a_cs);
   if (n > wc->ring_cap)
   {
      in += (n - wc->ring_cap) * 2;
      n   = wc->ring_cap;
   }
   if (wc->ring_fill + n > wc->ring_cap)
   {
      /* Nobody is reading (ffmpeg restarting): drop the oldest. */
      size_t drop    = wc->ring_fill + n - wc->ring_cap;
      wc->ring_r     = (wc->ring_r + drop) % wc->ring_cap;
      wc->ring_fill -= drop;
   }
   w = (wc->ring_r + wc->ring_fill) % wc->ring_cap;
   while (n)
   {
      size_t chunk = wc->ring_cap - w;
      if (chunk > n)
         chunk = n;
      memcpy(wc->ring + w * 2, in, chunk * 4);
      wc->ring_fill += chunk;
      in            += chunk * 2;
      n             -= chunk;
      w              = 0;
   }
   LeaveCriticalSection(&wc->a_cs);
   return true;
}

static bool wc_finalize(void *data)
{
   wc_t *wc = (wc_t*)data;
   if (!wc || !wc->supervisor)
      return true;
   InterlockedExchange(&wc->stopping, 1);
   SetEvent(wc->stop_evt);
   WaitForSingleObject(wc->supervisor, INFINITE);
   CloseHandle(wc->supervisor);
   wc->supervisor = NULL;
   RARCH_LOG("[WE Camp]: stream finished - skipped video frames %ld, audio underruns %ld, "
         "audio resyncs %ld, ffmpeg restarts %ld\n",
         wc->v_skipped, wc->a_underruns, wc->a_resyncs, wc->restarts);
   return true;
}

const record_driver_t record_wecamp = {
   wc_init,
   wc_free,
   wc_push_video,
   wc_push_audio,
   wc_finalize,
   "wecamp",
};

#endif
