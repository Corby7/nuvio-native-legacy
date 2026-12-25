// Bootstrap: window, GL context, loop and telemetry. All the UI lives in the modules.
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include "gl_compat.h"
#include "appid.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <pthread.h>
#include "gfx.h"
#include "text.h"
#include "mark.h"
#include "net.h"
#include "tex_cache.h"
#include "home.h"
#include "text.h"
#include "detail.h"
#include "data.h"
#include "cloud.h"
#include "session.h"
#include "profiles.h"
#include "sync.h"
#include "traktauth.h"
#include "simklauth.h"
#include "app.h"
#include "splash.h"
#include "video.h"
#include "plane.h"
#include "addons.h"
#include "settings.h"
#include "discover.h"
#include "trakt.h"
#include "player.h"
#include "ime.h"
#ifndef __APPLE__
#include <dlfcn.h>
#include <SDL2/SDL_syswm.h>
#endif
#include "layout.h"
#include "pointer.h"
#include "tvlogos.h"
#include "ctxmenu.h"

// Screenshots on demand. The TV's framebuffer cannot be read even as root
// ("Operation not permitted") and LG's capture service answers with an error, so
// the only way to see what the app draws is for the app to photograph itself.
// Without this, every visual tweak depends on somebody pointing a phone at the TV.
//
// Protocol: someone creates /tmp/nuvio-shot-req; on the next frame the app writes
// /tmp/nuvio-shot.png and deletes the request.
// Keys injected from a file, so the UI can be checked without somebody on the
// sofa with the remote: write "down", "ok", "back"... into /tmp/nuvio-key and the
// app handles it as though it came from the D-pad. One key per line; the file is
// consumed.
// WHERE THE DEV CHANNEL'S FILES LIVE. /tmp on the Mac; on the TV, the app's data
// folder. Since webOS 11 the app runs with a /tmp of its own that the Developer
// Mode ssh user cannot even list, so a request written to the TV's /tmp over ssh
// never reached the app and a capture never came back out. The data folder is
// owned by the app's uid with group `jailer`, mode 775, and the ssh user is in
// `jailer` — the one directory both sides can write.
//
// Several paths are live in one expression (a rename takes two), hence the ring
// of buffers.
static const char *devPath(const char *name) {
  static char ring[4][600];
  static int next;
  char *out = ring[next++ & 3];
  const char *dir = "/tmp", *env = getenv("NUVIO_DEV_DIR");
#ifndef __APPLE__
  if (data_dir()[0]) dir = data_dir();
#endif
  // A folder of its own: a test build next to an installed app on the same Mac
  // would otherwise share /tmp, and keys meant for one would drive the other.
  if (env && *env) dir = env;
  snprintf(out, sizeof ring[0], "%s/%s", dir, name);
  return out;
}

static SDL_Keycode codeOfKey(const char *name) {
  if (!strcmp(name, "up"))    return SDLK_UP;
  if (!strcmp(name, "down"))  return SDLK_DOWN;
  if (!strcmp(name, "left"))  return SDLK_LEFT;
  if (!strcmp(name, "right")) return SDLK_RIGHT;
  if (!strcmp(name, "ok"))    return SDLK_RETURN;
  if (!strcmp(name, "back"))  return SDLK_AC_BACK;
  // THE SEARCH FIELD NEEDS TYPING, and until it existed nothing here did: the
  // six above are a remote's whole keypad. Without these the only way to put a
  // term on the search screen from a script was to drive the arrows across the
  // drawn keyboard and press OK 5 times a word — and on the layout that uses the
  // TV's keyboard instead, not even that.
  if (!strcmp(name, "space"))     return SDLK_SPACE;
  if (!strcmp(name, "backspace")) return SDLK_BACKSPACE;
  if (name[0] && !name[1] && name[0] > 0x20 && name[0] < 0x7F) return (SDL_Keycode)name[0];
  return 0;
}

// The file is CONSUMED by truncating, never by deleting: /tmp has the sticky bit
// and the files are created by root, so the app (uid 5410) cannot remove them.
// Until that was noticed, every request was reprocessed on every frame — a single
// "down" key became hundreds and the focus ran to the end of the page.
static void consume(const char *path) {
  FILE *f = fopen(path, "w");
  if (f) fclose(f);
}

// Is the request NEW? A guard against the file that cannot be consumed.
//
// `consume` empties it by opening with "w" instead of deleting, precisely because
// of /tmp's sticky bit. But that also fails when the file belongs to ANOTHER
// user: a request created over ssh as root ends up 644, and the app (uid 5152)
// can neither delete nor truncate it. The request then holds forever.
//
// MEASURED on the owner's TV, and I caused it: a /tmp/nuvio-shot-req left behind
// as root made the app capture the whole screen (a 1920x1080 glReadPixels plus
// 8 MB written) ON EVERY FRAME for hours — `aux` went from 0.0 to 100.7 ms and
// the app dropped from 60 to 9 fps. What came back was "the interface is sluggish".
//
// Comparing the modification time solves it without depending on writing: a
// request that has not changed since it was last served is not a new request.
// The time is only consulted when the consumption FAILS, and not always: it has
// one-second resolution, and two bursts of keys in the same second would be
// treated as one. On the normal path (a file the app owns) the consumption works
// and none of this comes into play.
static int requestNew(const char *path, time_t *blocked) {
  struct stat st;
  if (stat(path, &st) != 0 || st.st_size <= 0) return 0;
  // A request that has already been served and cannot be emptied: ignore it until
  // it changes. Without this it holds forever and the work is redone per frame.
  if (*blocked && st.st_mtime == *blocked) return 0;
  *blocked = 0;
  return 1;
}

// Empties it and checks. Returns 0 when it did NOT manage — a different owner,
// the sticky bit — and in that case marks the request to be ignored until its
// time changes.
static int consumeOrBlocks(const char *path, time_t *blocked) {
  struct stat st;
  consume(path);
  if (stat(path, &st) == 0 && st.st_size > 0) {
    *blocked = st.st_mtime;
    printf("[main] %s cannot be consumed (different owner); ignoring\n",
           path);
    fflush(stdout);
    return 0;
  }
  return 1;
}
// stat() and not fopen+fseek: this probe runs for THREE files on EVERY frame, and
// each fopen pays a FILE allocation and two extra syscalls just to find the size.
// stat answers the same question with one syscall.
static long sizeOf(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return -1;
  return (long)st.st_size;
}

// A deferred KEYUP for a held key.
static Uint32 releaseIn = 0;
static SDL_Keycode releaseKey = 0;

// A script driving the app cannot wait out the startup animation, nor see it:
// its first key ends it on the spot and still arrives.
static void deliverInjected(const SDL_Event *e) {
  splash_finish();
  app_event(e);
}

static void keysInjected(void (*deliver)(const SDL_Event *)) {
  if (releaseIn && SDL_GetTicks() >= releaseIn) {
    SDL_Event up; SDL_zero(up);
    up.type = SDL_KEYUP; up.key.keysym.sym = releaseKey;
    deliver(&up);
    releaseIn = 0;
  }
  static time_t blockedKey;
  if (!requestNew(devPath("nuvio-key"), &blockedKey)) return;
  FILE *f = fopen(devPath("nuvio-key"), "r");
  if (!f) return;
  char line[32];
  while (fgets(line, sizeof line, f)) {
    char *end = line + strlen(line);
    while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
    // "ok:hold" simulates the long press: its KEYUP is scheduled for after the
    // threshold, instead of coming along with it. Without this there is no way to
    // exercise anything here that depends on holding the button.
    int hold = 0;
    char *dp = strchr(line, ':');
    if (dp && !strcmp(dp + 1, "hold")) { *dp = 0; hold = 1; }

    // "regions" is not a key: it rides this channel so the dev tools need no
    // fourth request file, and the per-frame stat() probe stays at three.
    if (!strcmp(line, "regions")) { app_regions(); continue; }

    // "text:<utf8>" is not a key either: it is what a SYSTEM KEYBOARD sends, and
    // no sequence of keycodes can stand in for it. An accented letter or a
    // non-Latin one reaches the app only as SDL_TEXTINPUT (SDL_KEYDOWN carries a
    // keycode, not a character), so without this channel the one path the search
    // screen now depends on could not be exercised from a script at all.
    if (!strncmp(line, "text:", 5)) {
      SDL_Event t; SDL_zero(t);
      t.type = SDL_TEXTINPUT;
      snprintf(t.text.text, sizeof t.text.text, "%s", line + 5);
      deliver(&t);
      continue;
    }

    SDL_Keycode k = codeOfKey(line);
    if (!k) continue;
    SDL_Event e; SDL_zero(e);
    e.type = SDL_KEYDOWN; e.key.keysym.sym = k;
    deliver(&e);

    // The KEYUP pair exists because part of the interface only decides when the
    // key GOES UP — the short press against the long press of OK, for example.
    // Sending only the KEYDOWN left those actions mute.
    // A REAL KEYBOARD SENDS BOTH, and the injection has to as well or the two
    // halves of the app disagree about what happened: SDL delivers SDL_KEYDOWN
    // and then SDL_TEXTINPUT for one printable press, and the search field reads
    // the second while everything else reads the first. Sending only the keycode
    // would drive the focus and type nothing.
    if (SDL_IsTextInputActive() && k > 0x20 && k < 0x7F) {
      SDL_Event t; SDL_zero(t);
      t.type = SDL_TEXTINPUT;
      t.text.text[0] = (char)k; t.text.text[1] = 0;
      deliver(&t);
    }

    if (hold) { releaseIn = SDL_GetTicks() + NV_HOLD_MS + 120; releaseKey = k; }
    else { e.type = SDL_KEYUP; deliver(&e); }
  }
  fclose(f);
  consumeOrBlocks(devPath("nuvio-key"), &blockedKey);
}

// --- GOTO: reach a screen without driving the arrows -------------------------
//
// Write an IMDb id into /tmp/nuvio-goto and the app opens that title's detail.
// Same protocol as the key and capture files, and it exists for the same reason
// they do: without it, reaching one screen is a blind sequence of injected arrows
// followed by a screenshot to find out where it landed, and the app restores a
// different focus on every launch so the sequence is not repeatable.
//
// IT RETRIES RATHER THAN CONSUMING ON FAILURE. On a cold start the catalogue is
// still arriving and the id resolves to nothing; consuming the request there
// would silently do nothing at all, which is the failure mode this whole channel
// exists to avoid. It holds for ~8s, then gives up and says so.
static void gotoIfRequested(void) {
  static time_t blocked;
  static Uint32 since;
  char id[32];
  FILE *f;
  if (!requestNew(devPath("nuvio-goto"), &blocked)) { since = 0; return; }
  f = fopen(devPath("nuvio-goto"), "r");
  if (!f) return;
  if (!fgets(id, sizeof id, f)) { id[0] = 0; }
  fclose(f);
  { char *e = id + strlen(id);
    while (e > id && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0; }
  if (!id[0]) { consumeOrBlocks(devPath("nuvio-goto"), &blocked); return; }
  if (!since) since = SDL_GetTicks();
  if (app_goto_detail(id)) {
    consumeOrBlocks(devPath("nuvio-goto"), &blocked);
    since = 0;
    return;
  }
  if (SDL_GetTicks() - since > 8000) {
    printf("[goto] %s is not in the catalogue\n", id);
    fflush(stdout);
    consumeOrBlocks(devPath("nuvio-goto"), &blocked);
    since = 0;
  }
}

// WHERE THE INTERFACE IS, printed only when it CHANGES. A screenshot costs a
// megapixel to answer a question a line of text answers; this is what makes
// "which screen am I on" a grep.
static void whereIfChanged(void) {
  static char last[64];
  char now[64];
  app_where(now, sizeof now);
  if (!strcmp(now, last)) return;
  snprintf(last, sizeof last, "%s", now);
  printf("[nav] %s\n", now);
  fflush(stdout);
}

// The size of the buffer the capture reads from. Set at startup, alongside the
// viewport.
static int capX = 0, capY = 0;
static int capW = (int)NV_SCREEN_W, capH = (int)NV_SCREEN_H;

// The same protocol as the other tools: write a URL into /tmp/nuvio-video and the
// app plays it. It is the only way to test playback without somebody on the sofa
// — and the video cannot be checked by screenshot, because it lives in another plane.
static void videoIfRequested(void) {
  static time_t blocked;
  char url[NV_URL_MAX];
  FILE *f;
  if (!requestNew(devPath("nuvio-video"), &blocked)) return;
  f = fopen(devPath("nuvio-video"), "r");
  if (!f) return;
  if (fgets(url, sizeof url, f)) {
    char *end = url + strlen(url);
    while (end > url && (end[-1] == '\n' || end[-1] == '\r')) *--end = 0;
    printf("[video] request: %s\n", url);
    fflush(stdout);
    if (url[0] == '-') video_stop();
    else { video_play(url); video_window(0, 0, 1920, 1080); }
  }
  fclose(f);
  consumeOrBlocks(devPath("nuvio-video"), &blocked);
}

// The same protocol as /tmp/nuvio-video, for the CROP: write eight numbers
//
//   sx sy sw sh dx dy dw dh
//
// and the app sends that source/destination pair to the plane. It exists because
// the crop is the one part of video that CANNOT be checked from the pipeline's
// log: the uMS does not know a crop happened — the compositor does — and the
// plane cannot be photographed. Without this, the only way to test the aspect
// modes is to ask someone to look at the TV and describe what they see.
static void rectIfRequested(void) {
  static time_t blocked;
  char line[256];
  FILE *f;
  if (!requestNew(devPath("nuvio-rect"), &blocked)) return;
  f = fopen(devPath("nuvio-rect"), "r");
  if (!f) return;
  if (fgets(line, sizeof line, f)) {
    int sx, sy, sw, sh, dx, dy, dw, dh;
    if (sscanf(line, "%d %d %d %d %d %d %d %d",
               &sx, &sy, &sw, &sh, &dx, &dy, &dw, &dh) == 8) {
      printf("[video] rect request: source %d,%d %dx%d -> destination %d,%d %dx%d\n",
             sx, sy, sw, sh, dx, dy, dw, dh);
      fflush(stdout);
      video_window_source(sx, sy, sw, sh, dx, dy, dw, dh);
    } else {
      printf("[video] rect request: expected 8 numbers\n");
      fflush(stdout);
    }
  }
  fclose(f);
  consumeOrBlocks(devPath("nuvio-rect"), &blocked);
}

// THE LETTERBOX. The layout is authored at 1920x1080 and the shader maps it
// onto whatever the viewport is (uScreen stays 1920x1080, gfx.c), so any surface
// size already works — but only a 16:9 one works WITHOUT DISTORTION. The TV is
// 16:9 and this returns the whole drawable there. A Mac window is not: 16:10
// built in, and anything at all once it can be dragged.
//
// Bars instead of a stretch because this window's job is to stand in for the
// TV. A 3% vertical stretch is invisible until you are holding a screenshot
// next to the reference and every measurement is off by 3%.
static void surfaceBox(SDL_Window *win, int *bx, int *by, int *bw, int *bh) {
  int dw = 0, dh = 0;
  SDL_GL_GetDrawableSize(win, &dw, &dh);
  if (dw < 1) dw = 1;
  if (dh < 1) dh = 1;
  int w = dw, h = (int)(dw * (NV_SCREEN_H / NV_SCREEN_W) + 0.5f);
  if (h > dh) { h = dh; w = (int)(dh * (NV_SCREEN_W / NV_SCREEN_H) + 0.5f); }
  *bw = w; *bh = h;
  *bx = (dw - w) / 2;
  *by = (dh - h) / 2;
}

// Applied at startup and on every SDL_WINDOWEVENT_SIZE_CHANGED. Without the
// second call the app keeps drawing into the box it was born with: go
// fullscreen and the frame stays in a corner at its old size.
static void applySurface(SDL_Window *win) {
  int bx, by, bw, bh;
  surfaceBox(win, &bx, &by, &bw, &bh);
  glViewport(bx, by, bw, bh);
  gfx_size_target(bx, by, bw, bh);
  capX = bx; capY = by; capW = bw; capH = bh;
  int ww = 0, wh = 0, dw = 0, dh = 0;
  SDL_GetWindowSize(win, &ww, &wh);
  SDL_GL_GetDrawableSize(win, &dw, &dh);
  pointer_set_box(bx, by, bw, bh, ww > 0 ? (float)dw / ww : 1.0f);
}

// THE FRAME RATE COUNTER (Settings > Display). It measures what the eye gets:
// the time between one frame and the next, vsync wait included, so a frame the
// GPU finished late shows as 33 ms rather than as the work it did. The text is
// rebuilt twice a second and not every frame: each new string is a new glyph
// texture, and a counter that cost frames would be measuring itself.
static void fpsOverlay(void) {
  static Uint64 last, windowStart;
  static int frames;
  static double worstMs;
  static TxtLine line;
  static int has;
  Uint64 t = SDL_GetPerformanceCounter();
  double freq = (double)SDL_GetPerformanceFrequency();
  if (!settings_fps_counter()) { last = 0; has = 0; return; }
  if (last) {
    double ms = (double)(t - last) * 1000.0 / freq;
    if (ms > worstMs) worstMs = ms;
    frames++;
  } else {
    windowStart = t;
  }
  last = t;
  if (!has || (double)(t - windowStart) * 1000.0 / freq >= 500.0) {
    double span = (double)(t - windowStart) / freq;
    char buf[64];
    if (frames > 0 && span > 0.0)
      snprintf(buf, sizeof buf, "%.0f fps \xc2\xb7 worst %.0f ms \xc2\xb7 %dp",
               frames / span, worstMs, capH);
    else
      snprintf(buf, sizeof buf, "-- fps \xc2\xb7 %dp", capH);
    line = txt_line(TXT_CAPTION, buf, 236, 238, 242, 255);
    has = 1; frames = 0; worstMs = 0; windowStart = t;
  }
  { float padX = 14.0f, padY = 8.0f;
    GfxRect plate = { NV_SCREEN_W - 24.0f - line.w - padX * 2.0f, 24.0f,
                      line.w + padX * 2.0f, line.h + padY * 2.0f };
    gfx_color(plate, 0.5f, 0.0f, 0.0f, 0.0f, 0.62f);
    txt_draw(line, plate.x + padX, plate.y + padY); }
}

static void captureIfRequested(void) {
  static time_t blocked;
  if (!requestNew(devPath("nuvio-shot-req"), &blocked)) return;
  consumeOrBlocks(devPath("nuvio-shot-req"), &blocked);

  // Reads the WHOLE drawable, not a fixed 1920x1080: on a retina screen the
  // buffer is larger than the window, and reading the window's size captures only
  // a quarter of the image.
  int w = capW, h = capH;
  size_t n = (size_t)w * h * 4;
  unsigned char *px = malloc(n);
  if (!px) return;
  // From the box's corner, not the buffer's: on a window that is not 16:9 the
  // bars would otherwise be baked into every screenshot.
  glReadPixels(capX, capY, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);

  // A BMP written by hand, in ONE fwrite. SDL_SaveBMP converts pixel by pixel
  // when the masks do not match the native format, and on this CPU that takes
  // seconds: the file was incomplete by the time I went to read it. Here the only
  // conversion is the R<->B swap, done in the buffer itself.
  for (size_t i = 0; i < n; i += 4) { unsigned char t2 = px[i]; px[i] = px[i+2]; px[i+2] = t2; }

  unsigned int size = 54 + (unsigned int)n;
  unsigned char header[54] = {0};
  header[0] = 'B'; header[1] = 'M';
  header[2] = size & 255; header[3] = (size >> 8) & 255; header[4] = (size >> 16) & 255; header[5] = (size >> 24) & 255;
  header[10] = 54; header[14] = 40;
  header[18] = w & 255; header[19] = (w >> 8) & 255;
  // a POSITIVE height = rows bottom-to-top, which is exactly the order
  // glReadPixels returns. So there is no flip to do.
  header[22] = h & 255; header[23] = (h >> 8) & 255;
  header[26] = 1; header[28] = 32;
  header[34] = n & 255; header[35] = (n >> 8) & 255; header[36] = (n >> 16) & 255; header[37] = (n >> 24) & 255;

  // write to a temporary and only then rename: a reader never picks up a half file
  FILE *f = fopen(devPath(".nuvio-shot.tmp"), "wb");
  if (f) {
    fwrite(header, 1, 54, f);
    fwrite(px, 1, n, f);
    fclose(f);
    rename(devPath(".nuvio-shot.tmp"), devPath("nuvio-shot.bmp"));
    printf("capture: %s (%u bytes)\n", devPath("nuvio-shot.bmp"), size);
  }
  free(px);
}

// HOW OLD THE PROCESS ALREADY IS when main starts: the dynamic loader, the
// libraries' constructors and whatever SAM did between fork and exec. /proc
// counts in clock ticks since boot, so this is good to ~10 ms. -1 off Linux.
static long processAgeMs(void) {
#ifdef __APPLE__
  return -1;
#else
  FILE *f;
  char buf[1024], *p;
  unsigned long long start = 0;
  double up = 0;
  long hz = sysconf(_SC_CLK_TCK);
  int field;
  if (!(f = fopen("/proc/self/stat", "r"))) return -1;
  if (!fgets(buf, sizeof buf, f)) { fclose(f); return -1; }
  fclose(f);
  // Field 22 is the start time; counting starts after the ")" that closes the
  // command name, which may itself contain spaces.
  if (!(p = strrchr(buf, ')'))) return -1;
  for (field = 2; *p && field < 22; p++) if (*p == ' ') field++;
  start = strtoull(p, NULL, 10);
  if (!(f = fopen("/proc/uptime", "r"))) return -1;
  if (fscanf(f, "%lf", &up) != 1) up = 0;
  fclose(f);
  if (hz <= 0 || up <= 0) return -1;
  return (long)(up * 1000.0 - (double)start * 1000.0 / (double)hz);
#endif
}

#ifndef __APPLE__
// IS THE PANEL 4K? SDL's desktop mode says 1920x1080 on the C3's 3840x2160
// panel (measured), so it cannot answer. The TV's system properties can:
// getSystemInfo {"keys":["UHD"]} -> "UHD": "true". Through luna-send-pub, the
// route video.c uses, because LS2 from this process is shut (see video.c).
//
// On a thread, and CACHED in ui-panel.txt: luna-send-pub waits for its reply,
// and the window has to be sized before any reply could arrive. So this launch
// sizes from the previous launch's answer, and the answer only ever matters
// once the user has picked something above 1080p — by which time it is cached.
static void *panelProbe(void *arg) {
  char out[512]; size_t n = 0; FILE *p;
  (void)arg;
  out[0] = 0;
  p = popen("/usr/bin/luna-send-pub -w 3000 -n 1 "
            "luna://com.webos.service.tv.systemproperty/getSystemInfo "
            "'{\"keys\":[\"UHD\"]}' 2>&1", "r");
  if (p) { n = fread(out, 1, sizeof out - 1, p); out[n] = 0; pclose(p); }
  if (!strstr(out, "\"returnValue\":true") && !strstr(out, "\"returnValue\": true")) {
    printf("[ui-res] UHD probe failed: %s\n", out); fflush(stdout);
    return NULL;
  }
  int h = (strstr(out, "\"UHD\":\"true\"") || strstr(out, "\"UHD\": \"true\"")) ? 2160 : 1080;
  char buf[16];
  snprintf(buf, sizeof buf, "%d\n", h);
  data_write("ui-panel.txt", buf);
  settings_ui_panel_height(h);
  printf("[ui-res] panel %d (asked the TV)\n", h); fflush(stdout);
  return NULL;
}
static void panelProbeStart(void) {
  pthread_t t;
  if (pthread_create(&t, NULL, panelProbe, NULL) == 0) pthread_detach(t);
}
#endif

int main(int argc, char **argv) {
  // THE MILESTONE CLOCK STARTS HERE. It used to start after the window and the
  // GL context existed, and with the shaders cached the first frame came 90 ms
  // after that zero — which said nothing about the part before it.
  mark_start();
  { char line[64];
    snprintf(line, sizeof line, "main (process already %ld ms old)", processAgeMs());
    mark(line); }
  // Without the app's identity, webOS's SDL registers the surface as "(null)" and
  // the compositor does NOT show the window — the app runs at 60fps drawing for
  // nobody. Measured: "Invalid appId specified OR Unsupported Application Type".
#ifndef __APPLE__
  setenv("APPID", NV_APP_ID, 0);
  setenv("LS2_APPID", NV_APP_ID, 0);
  setenv("SDL_VIDEODRIVER", "wayland", 0);
#endif
  // Launched by SAM, stdout and stderr go to /dev/null — all the telemetry (FPS,
  // textures, keys) was being discarded silently. A log file is the only way to
  // read anything out of a native app in normal operation.
#ifndef __APPLE__
  freopen("/tmp/nuvio.log", "w", stdout);
  freopen("/tmp/nuvio.log", "a", stderr);
#endif
  setvbuf(stdout, NULL, _IOLBF, 0);
  // WHICH BUILD IS RUNNING. The file's md5 proves what is on DISK; this line
  // proves what was LAUNCHED, which is a different question — and the one that
  // already cost 2h30 reading the log of an old process while believing the
  // deploy had landed. Guarded by #ifdef because mac.sh defines none of this.
#ifdef NV_BUILD
  printf("[main] build %s\n", NV_BUILD);
#endif
  if (!getenv("XDG_RUNTIME_DIR")) setenv("XDG_RUNTIME_DIR", "/tmp/xdg", 1);

  // SAM launches the app passing the launch JSON as argv[1], so we only treat
  // argv[1] as a path when it is NOT JSON.
  char dirBuf[512];
  const char *dirArt = NULL;
  if (argc > 1 && argv[1][0] != '{') dirArt = argv[1];
  if (!dirArt) {
    char *base = SDL_GetBasePath();
    if (base) { snprintf(dirBuf, sizeof dirBuf, "%sart", base); SDL_free(base); dirArt = dirBuf; }
    else dirArt = "/tmp/art";
  }

  // The webOS compositor swallows BACK and opens the app bar — unless the surface
  // declares that the app wants the key. What makes that declaration is LG's SDL
  // Wayland backend, through this hint, and it is only read when the window is
  // CREATED: setting it afterwards is no use.
  //
  // With the hint on, Back arrives as a webOS-specific scancode (482), and not as
  // SDLK_AC_BACK nor as the 461 of web apps. That is why logging every SDL event
  // showed nothing: the key was never delivered, and the code it uses was not the
  // one I was looking for either.
  SDL_SetHint("SDL_WEBOS_ACCESS_POLICY_KEYS_BACK", "true");
  // THE POINTER'S IDLE TIMEOUT, in ms. The compositor draws the Magic Remote's
  // cursor and decides when it goes away. The C3 hides it on its own; a tester
  // on an older TV reported it staying on screen for good. LG's SDL backend
  // reads this at window creation, like the hint above; a firmware that already
  // hides the cursor is not expected to change. 5000 is what other native webOS
  // apps (Moonlight) use.
  SDL_SetHint("SDL_WEBOS_CURSOR_SLEEP_TIME", "5000");

  if (SDL_Init(SDL_INIT_VIDEO) != 0) { printf("SDL_Init: %s\n", SDL_GetError()); return 1; }
  mark("SDL_Init");
  // The data folder is chosen BEFORE the window: the UI resolution the window is
  // sized at lives there (ui-resolution.txt). It is also before gfx_start, which
  // keeps its compiled shader programs there (see gfx.c). data_start depends on
  // nothing drawn.
  data_start(dirArt);
  // THE FLAG IS ASKED FOR AND THE C3 REFUSES IT. Kept deliberately, with the
  // measurement, so nobody spends the afternoon discovering this twice.
  //
  // MEASURED on the C3 (webOS 23) with a test binary run on the device:
  //     IMG_Init -> 0x3  JPG:yes PNG:yes WEBP:NO
  //     IMG_GetError: 'WEBP images are not supported'
  //     IMG_isWEBP on a real WebP: 0
  // The TV's libSDL2_image EXPORTS IMG_LoadWEBP_RW and IMG_isWEBP, and
  // /usr/lib/libwebp.so.7 is installed — but the library has no reference to
  // libwebp at all and those symbols are stubs. Asking for the format is free
  // and would start working on a firmware that ships a real decoder; believing
  // the exported symbol is what costs time.
  //
  // The consequence is not academic: art/badges holds 42 .webp files and they
  // account for most of the "[tex] decode failed (Unsupported image format)"
  // lines, against ZERO network errors. WebP that arrives from the network
  // cannot be drawn either. Fixing it means not handing this TV a WebP.
  IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_WEBP);

#ifdef __APPLE__
  // The compatibility profile: it is the only one on macOS that still accepts
  // GLSL 1.20 and the fixed functions GLES2 has as core.
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
  Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_ALLOW_HIGHDPI |
                 SDL_WINDOW_RESIZABLE;
#else
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  // An alpha channel in the framebuffer. Without it the surface has no way to be
  // transparent, and the device's video plane — which sits BEHIND the window and
  // only shows through the alpha — could never be revealed.
  SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
  Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN;
#endif
  // THE UI RESOLUTION (Settings > Display), read from ui-resolution.txt, which
  // the settings row writes. It can only apply here, before the window exists.
  //
  // History, because the answer changed with the firmware:
  //   - webOS 4.10: SDL_CreateWindow at 3840x2160 and appinfo "resolution":
  //     "3840x2160" both came back as drawable=1920x1080. The compositor pinned
  //     native apps at 1080p and ignored both, silently.
  //   - webOS 11.2 (the C3, 2026-11-06): a 3840x2160 window got
  //     drawable=3840x2160. The surface is whatever size the window asks for.
  // So the window asks for the chosen size and the log line further down
  // ("window=... drawable=...") says what the compositor actually gave. A
  // firmware that still pins 1080p hands back 1080p and nothing else changes:
  // surfaceBox and the text/texture scales all follow the real drawable.
  //
  // The ceiling is the panel's own height, so a 1080p TV never gets a 4K window
  // to downscale. SDL cannot say it (its desktop mode is 1920x1080 on the C3's
  // 4K panel — measured), so panelProbe asks the TV and caches the answer.
  int winW = (int)NV_SCREEN_W, winH = (int)NV_SCREEN_H;
#ifndef __APPLE__
  {
    int panelH = 0, want = 1080;
    char *f = data_read("ui-panel.txt");
    if (f) { panelH = atoi(f); free(f); }
    f = data_read("ui-resolution.txt");
    if (f) { want = atoi(f); free(f); }
    if (want != 1440 && want != 2160) want = 1080;
    if (want > panelH) want = 1080;
    winH = want;
    winW = want * 16 / 9;
    if (panelH > 0) settings_ui_panel_height(panelH);
    printf("[ui-res] panel %d (cached), asking for %dx%d\n", panelH, winW, winH);
    panelProbeStart();
  }
#endif
#ifdef __APPLE__
  // 1920x1080 is bigger than the screen it has to fit inside. SDL takes those
  // numbers as POINTS, and a 14" MacBook Pro reports 1512x982 of them — the
  // window was 27% too wide before the desk even came into it, so macOS clamped
  // it and the edges of the layout went off-screen.
  //
  // 90% of the usable bounds (which already exclude the menu bar and the Dock),
  // in 16:9, keeps the whole frame on screen with room to grab the title bar.
  // F makes it fullscreen when the point is to look at it rather than work.
  {
    SDL_Rect usable;
    if (SDL_GetDisplayUsableBounds(0, &usable) == 0 &&
        usable.w > 0 && usable.h > 0) {
      float room = 0.9f;
      winW = (int)(usable.w * room);
      winH = (int)(winW * (NV_SCREEN_H / NV_SCREEN_W));
      if (winH > usable.h * room) {
        winH = (int)(usable.h * room);
        winW = (int)(winH * (NV_SCREEN_W / NV_SCREEN_H));
      }
    }
  }
#endif
  SDL_Window *win = SDL_CreateWindow("Nuvio", SDL_WINDOWPOS_CENTERED,
                                     SDL_WINDOWPOS_CENTERED,
                                     winW, winH, flags);
  if (!win) { printf("window: %s\n", SDL_GetError()); return 1; }
  mark("window created");
  // THE CURSOR STAYS. It used to be hidden on the grounds that a TV app has no
  // pointer, but the Magic Remote is one, and hiding it here hid it on the TV too
  // (see pointer.h). On the Mac the mouse stands in for it.
  // TEXT INPUT OFF, everywhere but the one screen that asks for it. SDL starts
  // it by default on some backends, and left on, a backend that reports D-pad
  // presses as text as well as keys would have every screen reacting twice to
  // one press. ime.h owns that switch from here on.
  ime_start(win);
#ifndef __APPLE__
  // Declares the surface NON-opaque. By default the compositor treats the window
  // as opaque and discards the whole alpha channel — the hole from gfx_hole would
  // exist in the framebuffer and still nothing would appear behind it.
  //
  // Two traps measured on this device, both silent:
  // 1. the SDL here writes an SDL_SysWMinfo LARGER than the header declares, so
  //    the struct goes into a generous buffer and not into a variable of the
  //    "right" size;
  // 2. `version` has to come from SDL_GetVersion(); filled in by hand, SDL refuses
  //    silently and the only clue is a black screen.
  {
    static char infoBuf[512];
    SDL_SysWMinfo *info = (SDL_SysWMinfo *)infoBuf;
    SDL_GetVersion(&info->version);
    if (SDL_GetWindowWMInfo(win, info)) {
      // The SDK's SDL_config.h ships with SDL_VIDEO_DRIVER_WAYLAND off, so the
      // info.wl field does not even exist in the header — but the device's SDL IS
      // wayland. Reading by offset avoids depending on a header that describes a
      // different build: version takes 3 bytes (aligned to 4), subsystem comes at
      // 4, and the union starts at 8. For wayland it is {display, surface, ...}.
      int sub = *(int *)(infoBuf + 4);
      void **fields = (void **)(infoBuf + 8);
      void *sup = fields[1];
      void *wl = dlopen("libwayland-client.so.0", RTLD_NOW);
      void (*marshal)(void *, unsigned, ...) =
          wl ? (void (*)(void *, unsigned, ...))dlsym(wl, "wl_proxy_marshal") : NULL;
      printf("syswm sub=%d display=%p surface=%p\n", sub, fields[0], sup);
      // wl_surface's opcode 4 is set_opaque_region; NULL = "nothing is opaque".
      // Deliberately without a commit: the commit comes from the next SwapWindow.
      if (marshal && sup) { marshal(sup, 4, NULL); printf("non-opaque surface\n"); }
      else printf("no wayland: video will not appear\n");
      // Export the surface as a video object NOW, not on the first play: the
      // windowId arrives as an event, and com.webos.media's load cannot go out
      // without it. Discovering that inside the play path would mean either
      // blocking the drawing thread on the compositor or sending a load that
      // fails silently. Here we are still single-threaded, and a roundtrip costs
      // nothing.
      plane_start(fields[0], sup);
    }
  }
#endif
  SDL_GLContext ctx = SDL_GL_CreateContext(win);
  mark("GL context");
#ifdef __APPLE__
  // No vsync on the Mac. Homebrew's SDL2 has become a layer over SDL3
  // (sdl2-compat), and in it SwapWindow blocks waiting for a vsync signal that
  // never arrives when the window is not in the foreground — the app freezes on
  // the first frame. On the device SDL2 is the real one and vsync stays on, which
  // is what keeps 60fps steady there.
  SDL_GL_SetSwapInterval(0);
#else
  // MEASURING ONLY: NUVIO_VSYNC=0 uncaps the frame rate, so a cost below the
  // 16.7 ms frame shows up in the FPS line instead of hiding under the cap.
  SDL_GL_SetSwapInterval(getenv("NUVIO_VSYNC") && !atoi(getenv("NUVIO_VSYNC")) ? 0 : 1);
#endif
  // The REAL buffer size matters more than the requested one: this TV is 4K, and
  // if the compositor hands over a 3840x2160 surface, every full-screen layer
  // costs four times what the 1080p arithmetic says.
  int dw = 0, dh = 0, jw = 0, jh = 0;
  SDL_GL_GetDrawableSize(win, &dw, &dh);
  SDL_GetWindowSize(win, &jw, &jh);
  printf("GPU: %s | %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
  printf("window=%dx%d drawable=%dx%d\n", jw, jh, dw, dh);
#ifndef __APPLE__
  settings_ui_running_height(dh);
  plane_surface_size(dw, dh);
#endif
  // Asking for SDL_GL_ALPHA_SIZE does not guarantee getting it: EGL picks the
  // closest config and may hand over 0 bits of alpha silently. With 0 here, the
  // hole in the surface is impossible and the video plane will NEVER appear,
  // however right the ACB side may be.
  { int a = -1, r = -1, g = -1, b = -1;
    SDL_GL_GetAttribute(SDL_GL_ALPHA_SIZE, &a);
    SDL_GL_GetAttribute(SDL_GL_RED_SIZE, &r);
    SDL_GL_GetAttribute(SDL_GL_GREEN_SIZE, &g);
    SDL_GL_GetAttribute(SDL_GL_BLUE_SIZE, &b);
    printf("framebuffer R%d G%d B%d A%d%s\n", r, g, b, a,
           a > 0 ? "" : "  <<< NO ALPHA: video has no way to show through"); }

  // On a retina screen the drawable is larger than the window; without adjusting
  // the viewport, the drawing occupies a quarter of the screen.
  applySurface(win);

  // BEFORE tex_start and app_start, which are what create the network threads.
  net_prepare();
  { char ca[600];
    snprintf(ca, sizeof ca, "%s/tls/cacert.pem", dirArt);
    net_ca_file(ca); }
  mark("gfx_start");
  if (!gfx_start()) return 1;
  mark("gfx_start done");
  // fonts/ sits next to art/: drop the last component of the art path
  char dirRec[512];
  snprintf(dirRec, sizeof dirRec, "%s", dirArt);
  char *bar = strrchr(dirRec, '/');
  if (bar) *bar = 0;
  int sbx, sby, sbw, sbh;
  surfaceBox(win, &sbx, &sby, &sbw, &sbh);
  txt_start(dirRec, (float)sbw / NV_SCREEN_W);
  // The SAME scale goes to the texture cache: it is what decides each piece of
  // art's decode ceiling from the width the card draws it at. Without this every
  // card decoded with the single ceiling of 640 and the cache hit its budget at
  // ~40 textures.
  tex_scale((float)sbw / NV_SCREEN_W);
  mark("fonts+tex ready");
  // 192 slots, not 96. A slot ceiling only makes sense alongside the size of each
  // texture: with the single ceiling of 640 each one cost 2.4 MB and 96 slots
  // already blew the 96 MB budget (measured: `textures=40 pending=32 92.3MB` with
  // the home scrolling — the cache was evicting things still on screen). With the
  // per-use ceiling the same art costs ~500 KB on the TV, and 192 slots fit with
  // room to spare.
  //
  // That also doubles the ceiling of items IN FLIGHT, which is nMax/3 in freeSlot:
  // the row coming on screen asks for everything at once instead of a bit at a time.
  tex_start(192);
  // The account comes BEFORE the UI: app_start decides between opening on the home
  // and opening on login, and to decide it needs to know whether there is a stored
  // session.
  cloud_configure(dirArt);
  net_check_host(cloud_url());
  net_check_host(cloud_base_login());
  session_start();
  profiles_load_active();
  // Links made ON THIS TV. It comes before trakt_load (which reads the package's
  // file) so the user's link beats the file of whoever built it — and in a
  // distributable package that file does not even exist.
  traktauth_load();
  simklauth_load();
  if (!app_start(dirArt)) return 1;
  // Progress is the USER's data: it leaves the package folder, which is the same
  // for everyone using the device, and moves to the installation folder.
  if (data_dir()[0]) cat_dir_writing(data_dir());
  // The addon configuration lives next to the art. Absent, the app carries on with
  // the sample list — it is never left with nothing to show.
  addons_load(dirArt);
  // Settings are the USER's too, not the package's.
  settings_dir(data_dir()[0] ? data_dir() : dirArt);
  { // The images that came from a URL sit next to the package's art. Once
    // downloaded they hold forever: a film's art does not change.
    char c[600];
    snprintf(c, sizeof c, "%s/cache", dirArt);
    tex_cache_dir(c); }
  // Os icones da interface saem de art/icones (SVG do app web rasterizados).
  gfx_icons_dir(dirArt);
  // The logo the system splash is showing, picked up where it is (see splash.h).
  splash_start(dirArt);
  // Live TV's better channel logos: art/tv-logos.txt, read on first use.
  tvlogos_dir(dirArt);
  // The network catalogue. The package's is already loaded and stays on screen
  // until the answer arrives — opening empty while searching would be worse than
  // showing yesterday's for two seconds.
  trakt_load(dirArt);
  disc_tmdb(dirArt);
  // After addons_load, so the account's list is the one that stands.
  sync_restore();
  disc_start();
  // Half resolution: the snapshot only appears darkened and at the edges.
  int hasSnap = gfx_snap_start((int)NV_SCREEN_W / 2, (int)NV_SCREEN_H / 2);
  int snapValid = 0;
  // A deliberately tiny target: stretched, it is what becomes the background blur.
  // 480x270: with the two-pass gaussian, what matters is not the target being tiny
  // (that is what produced blocks when stretching) but the blur being real.
  // Stretched 4x, no texel edge shows.
  gfx_blur_start(480, 270);
  // The side menu's glass: the strip is grabbed at the menu's WIDEST, so the
  // texture never has to be reallocated while the bar opens.
  gfx_backdrop_start(NV_MENU_W_IS_OPEN, NV_SCREEN_H);
  ctx_glass_start();

  Uint32 lastReport = SDL_GetTicks();
  double txtMsFrame = 0, worstTxtMs = 0;
  int    txtNFrame = 0, worstTxtN = 0;
  int frames = 0, janks = 0; double worst = 0;

  // PER-PHASE TELEMETRY. The worst frame cost 22ms against a 20ms target and there
  // was no way to know WHERE. The clocks are CPU ones (SDL_GetPerformanceCounter)
  // and there is NO glFinish anywhere: glFinish hides the jank, because it spreads
  // the GPU cost evenly across every frame instead of letting the delay show up
  // where it is born. Here, `draw` is the cost of SUBMITTING the drawing (CPU) and
  // `swap` absorbs the vsync wait PLUS whatever the GPU still owed — a
  // GPU-heavy frame shows up as a large swap, a CPU-heavy frame shows up in the
  // phase that caused it.
  double perFreq = (double)SDL_GetPerformanceFrequency();
  Uint64 lastFrame = SDL_GetPerformanceCounter();
  // What the Mac frame limiter slept at the END of the previous frame. It has to
  // come back out of the next frame's dt: dt is wall clock, so the sleep is in it,
  // and without subtracting it `worst` would be the target frametime on every
  // frame and the phase breakdown would describe a frame taken at random. Stays 0
  // off the Mac, so the arithmetic below is unchanged on the device.
  double lastSleepMs = 0;
#ifdef __APPLE__
  // The limiter's rolling deadline. Zero means "not started"; it is seeded from
  // the first frame rather than from here, so the window setup above does not
  // count as time the loop already owes.
  Uint64 frameTicks = (Uint64)(perFreq / 60.0);
  Uint64 nextFrame = 0;
#endif
  double fEv=0, fPump=0, fUpd=0, fDraw=0, fSwap=0, fAux=0, fColor=0;
  double pEv=0, pPump=0, pUpd=0, pDraw=0, pSwap=0, pAux=0, pColor=0;
  // Inside `draw`: how much is GL traversal and how much is cache lookup.
  double fFill=0, pFill=0; int fNFull=0, pNFull=0;
  double fGfxMs=0, fTexMs=0, fOutMs=0; int fNRect=0, fNProgress=0, fNBind=0, fNSearch=0, fNOut=0;
  double pGfxMs=0, pTexMs=0, pOutMs=0; int pNRect=0, pNProgress=0, pNBind=0, pNSearch=0, pNOut=0;
#define NV_T0() (SDL_GetPerformanceCounter())
#define NV_DT(a) ((SDL_GetPerformanceCounter() - (a)) * 1000.0 / perFreq)

  while (!app_wants_exit()) {
    SDL_Event e;
    Uint64 tEv = NV_T0();
    // While the detail screen exists it keeps the whole keyboard: the home is
    // still drawn underneath, but must not react to the D-pad.
    while (SDL_PollEvent(&e)) {
      // The startup animation before anything: a press there skips it and goes
      // nowhere else, the Magic Remote's clicks included.
      if (splash_event(&e)) continue;
      // The Magic Remote first: its motion, clicks, wheel and its show/hide keys
      // (which would otherwise reach the screens as KEYDOWNs with sym 0).
      if (pointer_event(&e)) continue;
      if (e.type == SDL_WINDOWEVENT) {
        // The only one that matters: the surface changed shape, so the
        // letterbox has to be measured again. Everything else (focus, expose,
        // moves) is still noise to a TV app.
        if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) applySurface(win);
        continue;
      }
#ifdef __APPLE__
      // F toggles fullscreen, Mac only — the TV is already fullscreen and has
      // no keyboard.
      //
      // GUARDED BY SDL_IsTextInputActive, and it has to be. This used to say
      // "safe as a bare letter because the app never reads typed text: there is
      // no SDL_TEXTINPUT handler anywhere in it". That stopped being true when
      // the search screen started taking text (see ime.h): typing "Fargo" into
      // the field would otherwise throw the window in and out of fullscreen on
      // the first letter and never deliver it.
      //
      // DESKTOP fullscreen, not the real thing: it keeps the display mode and
      // just fills the screen, so switching costs nothing and the bars do the
      // aspect work they already do in the window.
      if (e.type == SDL_KEYDOWN &&
          (e.key.keysym.sym == SDLK_F11 ||
           (e.key.keysym.sym == SDLK_f && !SDL_IsTextInputActive()))) {
        Uint32 now = SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        SDL_SetWindowFullscreen(win, now ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
        continue;
      }
#endif
      // webOS's BACK arrives with its own scancode (482), not as AC_BACK, and with
      // KEYDOWN and KEYUP almost together — only the KEYDOWN counts. This had
      // already been solved once and broke again when I cleaned out the old
      // patches: the handling went with them.
      if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == NV_SCANCODE_BACK) {
        SDL_Event back; SDL_zero(back);
        back.type = SDL_KEYDOWN;
        back.key.keysym.sym = SDLK_AC_BACK;
        app_event(&back);
        continue;
      }
      app_event(&e);
    }
    keysInjected(deliverInjected);
    fEv = NV_DT(tEv);

    Uint32 now = SDL_GetTicks();
    // dt COMES FROM THE HIGH-RESOLUTION CLOCK, not from SDL_GetTicks.
    //
    // SDL_GetTicks counts in WHOLE MILLISECONDS. On the Mac the app runs without
    // vsync at ~1300 fps, so almost every frame lasts less than 1 ms and the
    // subtraction gave ZERO — and the floor `if (dt <= 0) dt = 1/60` handed over a
    // SYNTHETIC 16.7 ms for a frame of 0.8 ms of real clock. Every animation ran
    // ~20x faster than the clock: measured, a 330 ms fade finished in 92 ms.
    //
    // On the TV vsync hid the defect (a real dt, always >= 20 ms), but the
    // practical effect was worse than a Mac bug: ANY animation calibration done in
    // the preview chased a number the TV would never reproduce, and the worst-frame
    // measurement on the Mac came out distorted too.
    //
    // The clamp stays, but only as a CEILING: coming back from suspend hands over
    // a dt of several seconds and an animation would jump. There is no floor any
    // more — a short frame has to be a short dt.
    Uint64 cFrame = SDL_GetPerformanceCounter();
    double dtms = (double)(cFrame - lastFrame) * 1000.0 / perFreq;
    lastFrame = cFrame;
    if (dtms > 100.0) dtms = 100.0;
    if (dtms < 0.0) dtms = 0.0;
    float dt = (float)(dtms / 1000.0);
    // WORK time, not wall time: dtms minus whatever the limiter slept. On the
    // device the two are the same number.
    double workMs = dtms - lastSleepMs;
    if (workMs < 0.0) workMs = 0.0;
    if (frames > 20) {
      if (workMs > worst) { worst = workMs; worstTxtMs = txtMsFrame; worstTxtN = txtNFrame;
                         pEv=fEv; pPump=fPump; pUpd=fUpd; pDraw=fDraw; pSwap=fSwap; pAux=fAux; pColor=fColor;
                         pGfxMs=fGfxMs; pTexMs=fTexMs; pNRect=fNRect; pNProgress=fNProgress;
                         pNBind=fNBind; pNSearch=fNSearch; pOutMs=fOutMs; pNOut=fNOut; pFill=fFill; pNFull=fNFull; }
      // A missed frame is half a frame late: 33 ms at 60, 50 at the 30 cap.
      if (workMs > (settings_fps_cap30() ? 50.0 : 33.0)) janks++;
    }
    // zeroes the counters of the frame that starts now; what was measured above
    // belongs to the previous frame, which is what has just cost dtms
    txtMsFrame = txt_ms; txtNFrame = txt_rasterized;
    txt_ms = 0.0; txt_rasterized = 0;

    // THREE per frame. The limit of 1 came from when ALL art was decoded with the
    // single ceiling of 640: each glTexImage2D cost ~2 MB and two in the same frame
    // went over 20 ms, showing up as a jolt on entering a row.
    //
    // That argument fell along with the single ceiling: each piece of art is now
    // decoded at the width it is drawn at (tex_get_width), and on the TV a poster
    // comes out at ~500 KB instead of 2.4 MB. Three small uploads add up to less
    // than the ONE large upload of before, and the row coming on screen stops
    // appearing in pieces.
    Uint64 t0 = NV_T0();
    tex_pump(3);
    fPump = NV_DT(t0);
    t0 = NV_T0();
    app_update(dt, now);
    fUpd = NV_DT(t0);

    // THE CLIP IS TURNED OFF BEFORE THE CLEAR. glClear respects the scissor test:
    // if any screen ends the frame with a clip active, the next clear wipes ONLY
    // that rectangle and the rest of the screen keeps the previous frame.
    // Today every caller balances crop/no-crop, but that is an invariant nobody
    // checks — and the symptom would be precisely a band with stale content, hard
    // to trace to its cause. One call per frame.
    t0 = NV_T0();
    gfx_new_frame(now);
    pointer_frame_begin();
    tex_new_frame();
    gfx_no_crop();
    glClearColor(NV_COLOR_BACKGROUND_R, NV_COLOR_BACKGROUND_G, NV_COLOR_BACKGROUND_B, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    fColor = NV_DT(t0);
    t0 = NV_T0();
    txt_new_frame();
    app_draw(now);
    splash_draw(now, app_ready_to_show());
    fpsOverlay();
    fDraw = NV_DT(t0);
    fGfxMs = gfx_ms_rect; fTexMs = tex_ms_search;
    fNRect = gfx_n_rect; fNProgress = gfx_n_progress; fNBind = gfx_n_bind; fNSearch = tex_n_search;
    fOutMs = gfx_ms_others; fNOut = gfx_n_others;
    fFill = gfx_fill; fNFull = gfx_n_full;
    t0 = NV_T0();
    plane_pump();
    videoIfRequested();
    gotoIfRequested();
    whereIfChanged();
    rectIfRequested();
    captureIfRequested();
    fAux = NV_DT(t0);
    // THE 30 FPS CAP (Settings > Display > Frame rate). On the device, a swap
    // interval of 2: the display's own vsync paces it, every other refresh, so the
    // frames are evenly spaced — a sleep-based cap on top of interval 1 would land
    // on 16 and 50 ms by turns. Applied when the setting changes, not every frame.
    // NUVIO_VSYNC=0 (measuring) wins over both.
#ifndef __APPLE__
    { static int interval = 1;
      int want = settings_fps_cap30() ? 2 : 1;
      const char *v = getenv("NUVIO_VSYNC");
      if (v && !atoi(v)) want = 0;
      if (want != interval) {
        int rc = SDL_GL_SetSwapInterval(want);
        printf("[fps] swap interval %d -> %d (%s)\n", interval, want, rc ? SDL_GetError() : "ok");
        interval = want;
      } }
#else
    frameTicks = (Uint64)(perFreq / (settings_fps_cap30() ? 30.0 : 60.0));
#endif
    t0 = NV_T0();
    SDL_GL_SwapWindow(win);
    fSwap = NV_DT(t0);
    // FIRST PIXEL. It is the number that answers "how long until the TV shows
    // anything", which no per-frame metric gave.
    //
    // A flag of its OWN and not `if (!frames)`: `frames` resets on every 3 s
    // report, so that would stamp "first frame" three times a minute.
    { static int alreadyStamped;
      if (!alreadyStamped) { alreadyStamped = 1; mark("first frame on screen"); } }
    frames++;

    if (now - lastReport >= 3000) {
      int items, pending; long bytes;
      tex_stats(&items, &pending, &bytes);
      printf("FPS=%.1f worst=%.1fms janks=%d | worst frame: text %.1fms in %d lines"
             " | textures=%d pending=%d %.1fMB | evictions=%d\n",
             frames * 1000.0 / (double)(now - lastReport), worst, janks,
             worstTxtMs, worstTxtN, items, pending, bytes / 1048576.0, txt_evictions);
      gfx_fill_report();
      fflush(stdout);
      // The SAME line goes to a file. On the device the standard output of an app
      // launched by applicationManager does not reach anywhere readable, and
      // running the binary by hand does not work (without the app's identity the
      // compositor refuses the surface and it dies silently). Without this there
      // is no way to MEASURE a frame on the device — only to look and guess.
      // Through devPath: on the TV the app's /tmp is private and the ssh user
      // cannot read it, so the file lives in the dev channel folder there.
      { FILE *fp = fopen(devPath("nuvio-fps.txt"), "w");
        if (fp) {
          fprintf(fp, "drawable=%dx%d FPS=%.1f worst=%.1fms janks=%d"
                  " text=%.1fms/%d textures=%d %.1fMB"
                  " | worst: ev=%.1f pump=%.1f upd=%.1f clr=%.1f draw=%.1f aux=%.1f swap=%.1f"
                  " | des: gfx=%.1f/%d(p%d,b%d) tex=%.2f/%d out=%.1f/%d fill=%.2fx(full=%d)"
                  " | evictions=%d\n",
                  dw, dh,
                  frames * 1000.0 / (double)(now - lastReport), worst, janks,
                  worstTxtMs, worstTxtN, items, bytes / 1048576.0,
                  pEv, pPump, pUpd, pColor, pDraw, pAux, pSwap,
                  pGfxMs, pNRect, pNProgress, pNBind, pTexMs, pNSearch, pOutMs, pNOut, pFill, pNFull,
                  txt_evictions);
          fclose(fp);
        } }
      frames = 0; lastReport = now; worst = 0; janks = 0; worstTxtMs = 0; worstTxtN = 0;
      txt_evictions = 0;
      pEv=pPump=pUpd=pDraw=pSwap=pAux=pColor=0;
      pGfxMs=pTexMs=pOutMs=0; pNRect=pNProgress=pNBind=pNSearch=pNOut=0; pFill=0; pNFull=0;
    }

#ifdef __APPLE__
    // FRAME LIMITER, Mac only. With SetSwapInterval(0) above there is nothing
    // pacing this loop and it free-ran at 1383 fps — 23x the device — which is
    // pure heat for a preview that can only ever show 60. The swap interval
    // cannot simply go back to 1: under sdl2-compat that is the hang described
    // where it is set.
    //
    // A ROLLING DEADLINE, not "sleep out the rest of this frame". SDL_Delay only
    // promises to sleep AT LEAST what it is asked for, and the truncation to
    // whole milliseconds loses the rest: measured, sleeping per-frame from the
    // frame's own start settled at 58.0 fps, never 60. Advancing a deadline by a
    // fixed 1/60 lets a long sleep shorten the next one, so the AVERAGE is the
    // target even though no single sleep is exact.
    //
    // The catch-up is capped at one frame: after a stall the deadline resets to
    // now instead of firing off the frames it "owes" back to back.
    //
    // AFTER the telemetry, never inside it. Folding this into `swap` would make
    // swap a constant ~16 ms on the Mac and destroy the one signal it carries —
    // that a GPU-heavy frame shows up as a large swap.
    {
      if (!nextFrame) nextFrame = cFrame;
      nextFrame += frameTicks;
      Uint64 nowTicks = SDL_GetPerformanceCounter();
      lastSleepMs = 0;
      // Signed: these are counters, and `nextFrame - nowTicks` on a frame that
      // overran wraps instead of going negative.
      if ((Sint64)(nextFrame - nowTicks) <= 0) {
        nextFrame = nowTicks;
      } else {
        double restMs = (double)(nextFrame - nowTicks) * 1000.0 / perFreq;
        // Under a millisecond is not worth asking for: SDL_Delay rounds up to the
        // scheduler's granularity and would overshoot the budget it is protecting.
        // The deadline absorbs the skipped fraction on the next frame.
        if (restMs > 1.0) {
          Uint64 tSleep = SDL_GetPerformanceCounter();
          SDL_Delay((Uint32)restMs);
          // What it ACTUALLY slept, not what was asked for — the subtraction from
          // the next dt has to use the real number or it lands short.
          lastSleepMs = (double)(SDL_GetPerformanceCounter() - tSleep) * 1000.0 / perFreq;
        }
      }
    }
#endif
  }

  gfx_backdrop_shutdown();
  gfx_glass_shutdown();
  gfx_blur_shutdown();
  gfx_snap_shutdown();
  app_shutdown();
  tex_shutdown();
  txt_shutdown();
  gfx_shutdown();
  SDL_GL_DeleteContext(ctx);
  SDL_DestroyWindow(win);
  IMG_Quit();
  SDL_Quit();
  printf("fim\n");
  return 0;
}
