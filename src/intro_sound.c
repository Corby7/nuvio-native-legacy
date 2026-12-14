#include "intro_sound.h"
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>

// On every platform, webOS included (see intro_sound.h for what was measured).
#define NV_INTRO_SOUND 1

// HOW EARLY THE SOUND STARTS, in ms: that much of the file's head is skipped, so
// the hit still lands on the slam when the platform's audio path is slower than
// its picture. The head is a near-silent swell (the first ~110 ms are silence).
// dive.wav's head is skipped by the same amount, for the same reason.
// NUVIO_INTRO_SOUND_LEAD overrides it, for tuning by ear.
#ifdef __ANDROID__
#define NV_INTRO_SOUND_LEAD_MS 60
#else
#define NV_INTRO_SOUND_LEAD_MS 0
#endif
#define NV_INTRO_SOUND_FADE_MS 80    // ended early, it fades out over this
// LATER THAN THIS INTO THE ANIMATION, NO SOUND. Opening the audio device takes
// 200 ms and more (measured on the Mac: 212), so it happens on a thread and the
// first frame never waits for it. A sound that is ready a little late starts that
// far into the file, still in step; one ready after this, just before the hit at
// 360 ms, would land off the slam, and silence is better than that.
#define NV_INTRO_SOUND_LATEST_MS 300

// SDL_LoadWAV hands back each file at its own format, and the device plays one: so
// the two are generated together (48 kHz, stereo, 16-bit) and the callback mixes the
// second only if it matches the first. A dive.wav that does not is skipped.
#define NV_INTRO_SOUND_LONGEST_MS 12000   // the closer gives up waiting after this

static SDL_AudioDeviceID dev;
static Uint8 *wav, *dive;
static Uint32 wavLen, diveLen;
static SDL_AudioSpec spec;
static int leadBytes;
static char artDir[600];
// The loader thread and the main thread meet here: whoever comes second starts it.
static SDL_mutex *lock;
static int ready, wanted, dropped, started;
static Uint32 wantedAt;
// Read and written by the audio callback, and set from the main thread: SDL_atomic
// rather than plain ints, the callback runs on the audio thread.
static SDL_atomic_t pos;        // bytes played
// THE DIVE: 0 not asked for yet, 1 playing, 2 played (or there is none). The intro
// may run out of sound before the dive comes (a slow catalogue): the device then
// plays silence until it does, and only "intro done AND dive done" ends it.
static SDL_atomic_t diveState;
static SDL_atomic_t divePos;
static SDL_atomic_t fading;     // 1 once an early end asked for the fade
static SDL_atomic_t finished;   // 1 once the callback has run out of sound
static int fadeLeft, fadeTotal; // in frames; the callback's own

static void callback(void *user, Uint8 *out, int len) {
  const int ch = spec.channels, frames = len / 2 / ch;
  Sint16 *o = (Sint16 *)out;
  int p = SDL_AtomicGet(&pos), n, i;
  (void)user;
  SDL_memset(out, spec.silence, len);
  if (SDL_AtomicGet(&finished)) return;
  n = p < (int)wavLen ? ((int)wavLen - p < len ? (int)wavLen - p : len) : 0;
  if (n > 0) SDL_memcpy(out, wav + p, n);
  SDL_AtomicSet(&pos, p + n);
  // The dive's air, mixed over whatever of the intro is still ringing.
  if (SDL_AtomicGet(&diveState) == 1) {
    const int dp = SDL_AtomicGet(&divePos);
    const int m = dp < (int)diveLen ? ((int)diveLen - dp < len ? (int)diveLen - dp : len) : 0;
    const Sint16 *d = (const Sint16 *)(dive + dp);
    for (i = 0; i < m / 2; i++) {
      const int v = o[i] + d[i];
      o[i] = (Sint16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    SDL_AtomicSet(&divePos, dp + m);
    if (dp + m >= (int)diveLen) SDL_AtomicSet(&diveState, 2);
  }
  if (SDL_AtomicGet(&fading)) {
    if (!fadeTotal) fadeTotal = fadeLeft = spec.freq * NV_INTRO_SOUND_FADE_MS / 1000;
    for (i = 0; i < frames; i++) {
      const float g = fadeLeft > 0 ? (float)fadeLeft / fadeTotal : 0.0f;
      int c;
      for (c = 0; c < ch; c++) o[i * ch + c] = (Sint16)(o[i * ch + c] * g);
      if (fadeLeft > 0) fadeLeft--;
    }
    if (fadeLeft <= 0) { SDL_AtomicSet(&finished, 1); return; }
  }
  if (p + n >= (int)wavLen && SDL_AtomicGet(&diveState) == 2) SDL_AtomicSet(&finished, 1);
}

static void closeAll(void) {
  if (dev) SDL_CloseAudioDevice(dev);
  if (wav) SDL_FreeWAV(wav);
  if (dive) SDL_FreeWAV(dive);
  dev = 0; wav = dive = NULL;
}

// Closing the device must not happen on the audio thread, and the main loop has
// moved on by the time the sound ends: this thread waits for the end and closes it.
static int closer(void *unused) {
  int i;
  (void)unused;
  for (i = 0; i < NV_INTRO_SOUND_LONGEST_MS / 10 && !SDL_AtomicGet(&finished); i++) SDL_Delay(10);
  SDL_LockMutex(lock);
  closeAll();
  SDL_UnlockMutex(lock);
  return 0;
}

// Under the lock, once the sound is loaded AND the first frame has been drawn.
static void startLocked(void) {
  const char *env = getenv("NUVIO_INTRO_SOUND_LEAD");
  int lead = env ? atoi(env) : NV_INTRO_SOUND_LEAD_MS;
  int late = (int)(SDL_GetTicks() - wantedAt);
  int at = late + (lead < 0 ? 0 : lead > 100 ? 100 : lead);
  int frame = (SDL_AUDIO_BITSIZE(spec.format) / 8) * spec.channels;
  SDL_Thread *th;
  if (at > NV_INTRO_SOUND_LATEST_MS) {
    printf("[intro-sound] ready %d ms into the animation: too late, silent\n", late);
    closeAll();
    return;
  }
  started = 1;
  SDL_AtomicSet(&pos, spec.freq * at / 1000 * frame);
  leadBytes = spec.freq * (lead < 0 ? 0 : lead > 100 ? 100 : lead) / 1000 * frame;
  SDL_PauseAudioDevice(dev, 0);
  printf("[intro-sound] playing from %d ms (%d ms after the first frame)\n", at, late);
  fflush(stdout);
  th = SDL_CreateThread(closer, "intro-sound-close", NULL);
  if (th) SDL_DetachThread(th);
}

static int loader(void *unused) {
  char path[640];
  Uint32 t = SDL_GetTicks();
  SDL_AudioDeviceID d = 0;
  (void)unused;
  if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
    printf("[intro-sound] no audio: %s\n", SDL_GetError());
    return 0;
  }
  snprintf(path, sizeof path, "%s/sound/intro.wav", artDir);
  if (!SDL_LoadWAV(path, &spec, &wav, &wavLen)) {
    printf("[intro-sound] no sound at %s: %s\n", path, SDL_GetError());
    return 0;
  }
  // The dive's air (optional): without it, or in another format, the intro plays alone.
  snprintf(path, sizeof path, "%s/sound/dive.wav", artDir);
  {
    SDL_AudioSpec ds;
    if (!SDL_LoadWAV(path, &ds, &dive, &diveLen))
      printf("[intro-sound] no dive sound at %s: %s\n", path, SDL_GetError());
    else if (ds.format != spec.format || ds.freq != spec.freq || ds.channels != spec.channels) {
      printf("[intro-sound] dive.wav is not in intro.wav's format: skipped\n");
      SDL_FreeWAV(dive); dive = NULL;
    }
    if (!dive) SDL_AtomicSet(&diveState, 2);
  }
  if (spec.format != AUDIO_S16SYS) {
    printf("[intro-sound] intro.wav is not 16-bit PCM: silent\n");
    closeAll();
    return 0;
  }
  spec.callback = callback;
  spec.userdata = NULL;
  spec.samples = 1024;
  d = SDL_OpenAudioDevice(NULL, 0, &spec, NULL, 0);
  SDL_LockMutex(lock);
  dev = d;
  if (!dev) {
    printf("[intro-sound] no audio device: %s\n", SDL_GetError());
    closeAll();
  } else if (dropped) {
    closeAll();
  } else {
    ready = 1;
    printf("[intro-sound] ready in %u ms\n", (unsigned)(SDL_GetTicks() - t));
    if (wanted) startLocked();
  }
  SDL_UnlockMutex(lock);
  fflush(stdout);
  return 0;
}

void intro_sound_load(const char *dirArt) {
  SDL_Thread *th;
  if (!NV_INTRO_SOUND || lock) return;
  lock = SDL_CreateMutex();
  if (!lock) return;
  snprintf(artDir, sizeof artDir, "%s", dirArt ? dirArt : ".");
  th = SDL_CreateThread(loader, "intro-sound", NULL);
  if (th) SDL_DetachThread(th);
}

void intro_sound_play(void) {
  if (!lock) return;
  SDL_LockMutex(lock);
  if (!dropped && !wanted) {
    wanted = 1;
    wantedAt = SDL_GetTicks();
    if (ready) startLocked();
  }
  SDL_UnlockMutex(lock);
}

void intro_sound_dive(void) {
  if (!lock) return;
  SDL_LockMutex(lock);
  if (started && dev && dive && SDL_AtomicGet(&diveState) == 0) {
    SDL_LockAudioDevice(dev);
    SDL_AtomicSet(&divePos, leadBytes < (int)diveLen ? leadBytes : 0);
    SDL_AtomicSet(&diveState, 1);
    SDL_UnlockAudioDevice(dev);
    printf("[intro-sound] dive\n");
    fflush(stdout);
  }
  SDL_UnlockMutex(lock);
}

void intro_sound_stop(void) {
  if (!lock) return;
  SDL_LockMutex(lock);
  if (started) SDL_AtomicSet(&fading, 1);
  else { dropped = 1; if (ready) closeAll(); }
  SDL_UnlockMutex(lock);
}

void intro_sound_drop(void) {
  if (!lock) return;
  SDL_LockMutex(lock);
  dropped = 1;
  if (ready && !started) closeAll();
  SDL_UnlockMutex(lock);
}
