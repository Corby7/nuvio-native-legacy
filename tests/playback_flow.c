// What the player does when nobody is helping it: a source that will not play,
// episodes running on by themselves, the sleep timer.
//
// The real router (app.c, included for its statics) and the real player, over a
// FAKE PIPELINE and a FAKE CLOCK: a scenario of an hour runs in milliseconds, and
// the pipeline fails exactly when told to. No network and no window.
// Signed in, as far as the router asks: signed out it shows nothing but the login.
#include "../src/session.h"
#define session_loggedin() 1
#include "../src/app.c"
#include <assert.h>

// --- the clock ---------------------------------------------------------------
static Uint32 clockMs = 100000;
Uint32 SDL_GetTicks(void) { return clockMs; }

// --- the pipeline ------------------------------------------------------------
static struct {
  char url[4200]; int active, ready, playing, errors, retrying, plays;
  double pos, dur, asked; Uint32 at;
  const char *deaf;      // a url containing this answers with an error and never loads
  const char *silent;    // a url containing this never says anything at all
} P;
static char lastErr[96];
static void fail(const char *why) { snprintf(lastErr, sizeof lastErr, "%s", why); P.errors++; }
int video_start(void) { return 1; }
int video_launch_youtube(const char *v) { (void)v; return 0; }
int video_play(const char *url) {
  snprintf(P.url, sizeof P.url, "%s", url);
  P.active = 1; P.ready = 0; P.playing = 0; P.pos = 0; P.asked = -1; P.at = clockMs; P.plays++;
  if (P.deaf && strstr(url, P.deaf)) fail("unsupported (code 100)");
  return 1;
}
static void pipeline(float dt) {
  if (P.active && !P.ready && clockMs - P.at > 500 && !(P.deaf && strstr(P.url, P.deaf)) &&
      !(P.silent && strstr(P.url, P.silent))) { P.ready = 1; P.playing = 1; }
  if (P.ready && P.playing) { P.pos += dt; if (P.pos >= P.dur) { P.pos = P.dur; P.playing = 0; } }
}
void video_stop(void) { P.active = P.ready = P.playing = 0; }
void video_pause(int p) { P.playing = !p; }
void video_fetch(double s) { P.asked = s; P.pos = s; }
double video_pos(void) { return P.pos; }
double video_duration(void) { return P.ready ? P.dur : 0; }
int video_playing(void) { return P.playing; }
int video_ready(void) { return P.ready; }
int video_active(void) { return P.active; }
int video_error_count(void) { return P.errors; }
void video_last_error(char *d, unsigned n) { snprintf(d, n, "%s", lastErr); }
int video_net_retrying(void) { return P.retrying; }
void video_reconnect(int o) { (void)o; }
void video_pump(void) {}
void video_window(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void video_window_source(int a, int b, int c, int d, int e, int f, int g, int h) {
  (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; }
double video_buffer_end(void) { return P.pos + 30; }
int video_stall_count(void) { return 0; }
int video_stalled(void) { return 0; }
int video_buffering(void) { return 0; }
void video_set_dv(int d) { (void)d; }
void video_set_mp4(int d) { (void)d; }
unsigned video_session(void) { return 1; }
int video_n_audio(void) { return 0; }
int video_n_subtitle(void) { return 0; }
const VideoTrack *video_audio(int i) { (void)i; return NULL; }
const VideoTrack *video_subtitle(int i) { (void)i; return NULL; }
int video_audio_current(void) { return 0; }
int video_subtitle_current(void) { return -1; }
const char *video_language_name(const char *c) { return c; }
int video_frame_rate_milli(void) { return 0; }
void video_choose_audio(int i) { (void)i; }
void video_choose_subtitle(int i) { (void)i; }
void video_subtitle_external(const char *u) { (void)u; }
void video_normalize_url_subtitle(const char *u, char *d, unsigned n) { snprintf(d, n, "%s", u); }
int video_mkv_head(MkvHead *h, char *u, unsigned n) { (void)h; (void)u; (void)n; return 0; }
int video_mkv_waiting(void) { return 0; }
void video_mkv_hurry(void) {}
const char *const VIDEO_SUB_COLORS[VIDEO_SUB_NCOLORS] = { "", "", "", "", "", "" };
const char *const VIDEO_SUB_COLORS_LABEL[VIDEO_SUB_NCOLORS] = { "", "", "", "", "", "" };
void video_subtitle_style(const VideoSubtitleStyle *e) { (void)e; }
void video_subtitle_lift(int s) { (void)s; }
void video_subtitle_occlude(float x, float y, float w, float h) { (void)x; (void)y; (void)w; (void)h; }
int video_eos_count(void) { return 0; }
int video_has_atmos(void) { return 0; }
int video_has_dolby_vision(void) { return 0; }
const char *video_hdr(void) { return "none"; }
int video_width(void) { return 1920; }
int video_height(void) { return 1080; }
const char *video_engine(void) { return "fake"; }
unsigned video_frame_texture(void) { return 0; }
void video_shutdown(void) {}

// --- the network: every link resolves, everything else is down -----------------
int net_url_final(const char *u, int s, char *d, unsigned n) { (void)s; snprintf(d, n, "%s", u); return 1; }
char *net_download(const char *u, int s) { (void)u; (void)s; return NULL; }
char *net_download_cached(const char *u, int s, int t) { (void)u; (void)s; (void)t; return NULL; }
char *net_download_bin(const char *u, int s, long *n) { (void)u; (void)s; if (n) *n = 0; return NULL; }
char *net_download_chunk(const char *u, int s, long long a, long long b, long *n) {
  (void)u; (void)s; (void)a; (void)b; if (n) *n = 0; return NULL; }
char *net_download_headers(const char *u, int s, const char *const *h) { (void)u; (void)s; (void)h; return NULL; }
char *net_download_st(const char *u, int s, const char *const *h, int *st) { (void)u; (void)s; (void)h; if (st) *st = 0; return NULL; }
char *net_post(const char *u, int s, const char *const *h, const char *b) { (void)u; (void)s; (void)h; (void)b; return NULL; }
char *net_post_st(const char *u, int s, const char *const *h, const char *b, int *st) { (void)u; (void)s; (void)h; (void)b; if (st) *st = 0; return NULL; }
char *net_delete_st(const char *u, int s, const char *const *h, int *st) { (void)u; (void)s; (void)h; if (st) *st = 0; return NULL; }
int net_stream(const char *u, const char *const *h, int o, size_t (*a)(char *, size_t, size_t, void *),
               size_t (*b)(char *, size_t, size_t, void *), void *p, long *st) {
  (void)u; (void)h; (void)o; (void)a; (void)b; (void)p; if (st) *st = 0; return -1; }
int net_timed_out(void) { return 0; }
int net_not_found(void) { return 0; }
void net_clear_not_found(void) {}
void net_prepare(void) {}
void net_notify_401(void (*f)(const char *)) { (void)f; }

// --- driving it ----------------------------------------------------------------
static int failures;
static void check(const char *what, int ok) {
  printf("%s  %s\n", ok ? "ok    " : "FAILED", what);
  failures += !ok;
}
static void sources(int n);
static int frozen;     // the picture stands still, as after an error that killed it
static int keepSources;   // the addons answer a new search with the same list
static void run(float seconds) {
  float t;
  for (t = 0; t < seconds && !(t > 1 && !player_is_open()); t += 0.05f) {
    if (keepSources && waitingSource == 1 && !stream_n()) sources(5);
    clockMs += 50;
    if (!frozen) pipeline(0.05f);
    app_update(0.05f, clockMs);
    // The link check is a real thread on a fake clock: let it answer.
    if (waitingSource == 2) { int k; for (k = 0; k < 400 && sourceChosen == -2; k++) SDL_Delay(1); }
  }
}
static void key(SDL_Keycode k) {
  SDL_Event e; memset(&e, 0, sizeof e);
  e.type = SDL_KEYDOWN; e.key.keysym.sym = k;
  app_event(&e);
}
void sources(int n) {
  Stream *s = calloc((size_t)n, sizeof *s);
  int i;
  for (i = 0; i < n; i++) {
    snprintf(s[i].url, sizeof s[i].url, "https://x.invalid/s%d.mkv", i);
    snprintf(s[i].file, sizeof s[i].file, "file%d.mkv", i);
    snprintf(s[i].provider, sizeof s[i].provider, "A");
    s[i].height = 1080; s[i].fileIdx = -1;
  }
  stream_set_list(s, n);
  free(s);
}
static void play(int item, int season, int episode) {
  if (player_is_open()) { player_shutdown(); }
  memset(&P, 0, offsetof(__typeof__(P), deaf));
  P.dur = 1200;
  run(0.2f);
  player_open(item, NULL);
  player_set_episode(season, episode);
  waitingSource = 1;
}
static int playingUrl(const char *w) { return strstr(P.url, w) != NULL; }

int main(void) {
  static CatItem c[2];
  static CatEp ep[12];
  int i, t, e;
  snprintf(c[0].title, sizeof c[0].title, "A film");   strcpy(c[0].imdb, "tt1"); strcpy(c[0].kind, "movie");
  snprintf(c[1].title, sizeof c[1].title, "A series"); strcpy(c[1].imdb, "tt2"); strcpy(c[1].kind, "series");
  strcpy(c[0].backdrop, "x"); strcpy(c[1].backdrop, "x");
  cat_set(c, 2);
  for (i = 0; i < 12; i++) { ep[i].season = 1; ep[i].episode = i + 1; snprintf(ep[i].name, 20, "Ep %d", i + 1); }
  cat_set_episodes(1, ep, 12);

  keepSources = 1;
  printf("-- a source that never opens\n");
  sources(5); P.deaf = "s0"; P.silent = NULL;
  play(0, 0, 0); run(1);
  check("starts on the best source", playingUrl("s0"));
  run(8);
  check("an error at the start moves on to the next", playingUrl("s1") && P.ready && player_is_open());
  sources(5); P.deaf = NULL; P.silent = "s0";
  play(0, 0, 0); run(40);
  check("silence is given its 45 s", playingUrl("s0"));
  run(10);
  check("then it moves on too", playingUrl("s1") && P.ready);

  printf("-- a source that stops half way\n");
  sources(5); P.silent = NULL;
  play(0, 0, 0); run(5); video_fetch(600); run(60);
  { double was = P.pos;
    int before = P.plays;
    fail("Network Error (code 206)"); frozen = 1;
    while (P.plays == before && player_is_open() && clockMs < 400000) run(0.05f);
    frozen = 0; run(3);
    check("the next source plays", playingUrl("s1") && P.ready);
    printf("        was at %.1f s, resumed at %.1f s\n", was, P.asked);
    check("from the same place", P.asked > was - 2 && P.asked < was + 2); }

  printf("-- an error playback carries on through\n");
  sources(5); play(0, 0, 0); run(20); fail("subtitle track (code 7)"); run(20);
  check("changes nothing", playingUrl("s0") && P.plays == 1);

  printf("-- everything fails\n");
  sources(8); P.deaf = "x.invalid"; play(0, 0, 0); run(60);
  check("stops after three replacements", P.plays == 4 && player_is_open());
  P.deaf = NULL;

  printf("-- a source picked by hand\n");
  sources(5); P.deaf = "s2"; play(0, 0, 0);
  waitingSource = 0; player_source_by_hand(); stream_set_current(2); playSource(stream_item(2)); run(20);
  check("is not replaced", playingUrl("s2") && P.plays == 1);
  P.deaf = NULL;

  printf("-- still watching?\n");
  sources(5); play(1, 1, 1);
  for (i = 0; i < 3; i++) {
    run(5); player_episode_current(&t, &e);
    printf("        episode %d\n", e);
    if (e != i + 1) check("plays on by itself", 0);
    video_fetch(1080); run(20);          // the card, then the 15 s countdown
  }
  player_episode_current(&t, &e);
  check("after three episodes the next one waits", e == 3 && player_is_open());
  run(115);
  check("the question outlasts the end", player_is_open() && P.pos >= 1199);
  key(SDLK_RETURN); clockMs += 50; app_update(0.05f, clockMs); player_episode_current(&t, &e);
  check("OK answers it with the next episode", player_is_open() && e == 4);
  run(5); video_fetch(1080); run(20);
  player_episode_current(&t, &e);
  check("and the count starts over", e == 5);
  sources(5); play(1, 1, 1);
  for (i = 0; i < 2; i++) { run(5); video_fetch(1080); run(20); }
  run(5); video_fetch(1080); run(300);
  check("unanswered, it closes", !player_is_open());

  printf("-- the sleep timer\n");
  sources(5); P.dur = 7200; play(0, 0, 0); P.dur = 7200; run(5);
  key(SDLK_UP);                              // the controls, on Play
  for (i = 0; i < 5; i++) key(SDLK_RIGHT);  // play, subtitles, audio, sources, aspect, SLEEP
  key(SDLK_RETURN);                          // 15 min
  run(14 * 60);
  check("plays until then", player_is_open() && P.playing);
  run(70);
  check("stops at fifteen minutes", !player_is_open());

  printf(failures ? "\n%d FAILED\n" : "\nplayback_flow: ok\n", failures);
  return failures != 0;
}
