// The text of a screen on the way BACK to it: all there on the first frame.
//
// The real router, home, Settings and text cache over a real GL context, driven
// by keys. A visit to Settings that walks its lists asks for more lines than the
// cache has room for, the home's are the oldest and go, and at two lines a frame
// (TXT_PER_FRAME) they came back one after another in front of the viewer.
#include "../src/session.h"
#define session_loggedin() 1
#include "../src/app.c"
#include "../src/text.h"
#include "../src/tex_cache.h"

static SDL_Window *win;
static int failures;
static void check(const char *what, int ok) {
  printf("%s  %s\n", ok ? "ok    " : "FAILED", what);
  failures += !ok;
}
// One frame as main.c makes it. Returns the lines the frame drew WITHOUT: missed
// in the cache and refused by the budget.
static int frame(void) {
  static Uint32 now = 5000;
  int r;
  now += 16;
  app_update(0.016f, now);
  gfx_new_frame(now);
  tex_new_frame();
  glClear(GL_COLOR_BUFFER_BIT);
  txt_new_frame();
  r = txt_rasterized;
  app_draw(now);
  return txt_misses - (txt_rasterized - r);
}
static int settle(void) {   // frames until nothing is missing
  int i, last = 0;
  for (i = 1; i <= 90; i++) if (frame()) last = i;
  return last;
}
static void key(SDL_Keycode k, int frames) {
  SDL_Event e; memset(&e, 0, sizeof e);
  e.type = SDL_KEYDOWN; e.key.keysym.sym = k; app_event(&e);
  e.type = SDL_KEYUP; app_event(&e);
  while (frames--) frame();
}
// Every section of Settings, a walk down its list and back out.
static void browseSettings(void) {
  int s, i;
  for (s = 0; s < 12; s++) {
    key(SDLK_RIGHT, 12);
    for (i = 0; i < 12; i++) key(SDLK_DOWN, 6);
    for (i = 0; i < 12; i++) key(SDLK_UP, 1);
    key(SDLK_LEFT, 12);
    key(SDLK_DOWN, 6);
  }
}

int main(void) {
  static CatItem c[80];
  static CatRow r[8];
  int i, first = 0, evicted, made = 0;
  double ms = 0;
  SDL_GLContext gl;
  if (SDL_Init(SDL_INIT_VIDEO)) { printf("SDL: %s\n", SDL_GetError()); return 1; }
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  win = SDL_CreateWindow("t", 0, 0, 320, 180, SDL_WINDOW_OPENGL);
  gl = win ? SDL_GL_CreateContext(win) : NULL;
  if (!gl || !gfx_start()) { printf("no GL: %s\n", SDL_GetError()); return 1; }
  txt_start("deploy/app", 1.0f);
  tex_start(64);
  app_start("deploy/app/art");
  gfx_icons_dir("deploy/app/art");
  gfx_backdrop_start(NV_MENU_W_IS_OPEN, NV_SCREEN_H);
  for (i = 0; i < 80; i++) {
    snprintf(c[i].title, sizeof c[i].title, "Title number %d", i);
    snprintf(c[i].genre, sizeof c[i].genre, "Drama %d", i);
    snprintf(c[i].meta, sizeof c[i].meta, "20%02d", i);
    snprintf(c[i].synopsis, sizeof c[i].synopsis, "What happens in film %d, told in a sentence or two.", i);
    snprintf(c[i].imdb, sizeof c[i].imdb, "tt%d", 1000 + i);
    strcpy(c[i].kind, "movie");
  }
  for (i = 0; i < 8; i++) {
    snprintf(r[i].key, sizeof r[i].key, "a_movie_%d", i);
    snprintf(r[i].title, sizeof r[i].title, "Row %d", i);
    strcpy(r[i].kind, "movie");
    r[i].start = i * 10; r[i].n = 10;
  }
  cat_set_all(c, 80, r, 8);
  settle(); settle();
  check("the home is settled", frame() == 0);
  printf("        after %d lines rasterised\n", txt_rasterized);

  evicted = txt_evictions;
  swapScreen(SCREEN_SETTINGS); menu_set_destination(MENU_SETTINGS);
  browseSettings();
  printf("        Settings pushed %d lines out of the cache\n", txt_evictions - evicted);
  check("the visit is long enough to fill the cache", txt_evictions > evicted);
  for (i = 0; i < 6 && screen == SCREEN_SETTINGS; i++) {
    SDL_Event e; memset(&e, 0, sizeof e);
    e.type = SDL_KEYDOWN; e.key.keysym.sym = SDLK_ESCAPE; app_event(&e);
    // The frame that leaves Settings is the home's first.
    made = txt_rasterized; ms = txt_ms;
    first = frame();
    made = txt_rasterized - made; ms = txt_ms - ms;
  }
  check("Back reaches the home", screen == SCREEN_HOME);
  i = settle();
  printf("        %d lines missing on its first frame, %d frames until all are there\n", first, first ? i + 1 : i);
  printf("        that frame rasterised %d lines in %.1f ms\n", made, ms);
  check("its text is all there on the first frame", first == 0);
  check("and stays", i == 0);
  printf(failures ? "\n%d FAILED\n" : "\nscreen_text: ok\n", failures);
  fflush(stdout);
  _exit(failures != 0);   // sync and discovery threads are still running
}
