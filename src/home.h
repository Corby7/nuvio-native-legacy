#ifndef NV_HOME_H
#define NV_HOME_H
#include <SDL2/SDL.h>
#include "gfx.h"
#include "catalog.h"

// Row kinds present in the modern home of Nuvio 1.0.1 legacy.
typedef enum {
  ROW_CONTINUE,   // 16:9 card with a progress bar
  ROW_NORMAL,      // 2:3 portrait poster
  ROW_HIGHLIGHT,    // editorial selection: larger landscape art
  ROW_TOP10,       // the ranking uses a portrait poster in legacy
  ROW_COLLECTION,     // awards / collections: mid-size landscape
  ROW_SERVICE,     // catalogue by service: compact landscape
  ROW_RETURN,     // a just-interrupted session: compact resume band
  ROW_CATALOGS    // shortcuts to existing catalogues, not titles
} KindRow;

// The item under the focus, with the rectangle it occupies on screen THIS
// frame. The transition to the detail starts from there: the card does not "open
// a new screen", it flies until it becomes the hero — and without the real
// source rect the animation would have to guess where it came from, which is
// exactly what makes a transition look cheap.
typedef struct {
  // The focused card's index IN THE CATALOGUE. It was missing, which is why the
  // detail always opened item 0: the destination screen had no way to know what
  // had been opened.
  int index_;
  GfxRect rect;
  const char *art;
  const char *title;
  const char *genre;
  const char *meta;
} HomeItem;

int  home_start(const char *dirArt);
int  home_item_focused(HomeItem *out);      // 0 if the focus has not been drawn yet
int  home_n_arts(void);                   // the backdrop collection, used by the detail screen
const char *home_art(int i);
const char *home_backdrop(int i);   // art for title i of the catalogue
void home_event(const SDL_Event *e);
void home_update(float dt, Uint32 now);
void home_draw(Uint32 now);
// Once per frame, AFTER everything has drawn: lets go of the collection tile's
// focus video when the home did not draw its focused tile this frame (another
// screen covers it, the focus left the row). See focusVideoStep in home.c.
void home_focus_video_end_frame(void);

// Where the hero's ART was drawn on the last frame. The detail screen uses this
// to be born with the backdrop in the same place — the detail's background IS
// the focused title's art, and it should not reappear, it should continue.
void home_hero_rect(float *x, float *y, float *w, float *h);
// Where the hero's LOGO rests, for the detail to fly the same image into its own
// layout. 0 when this title has none, and the detail then keeps its plain fade.
int home_hero_logo_rect(float *x, float *y, float *w, float *h);
int home_hero_handoff(int index, GfxRect *logo, float *texW);
// Where the FOCUSED collection card sits, and where the collection hero's wordmark
// rests. The grid grows its view out of the first and flies the second up into its
// header. 0 when there is no such thing on screen.
int home_collection_card_rect(float *x, float *y, float *w, float *h);
int home_collection_logo_rect(float *x, float *y, float *w, float *h);
// And the title as TYPE, for the folders that have no wordmark. Both screens set
// it in TXT_TITLE1, so the grid moves it rather than scaling it.
int home_collection_title_rect(float *x, float *y, float *w, float *h);
// And the GROUP label above it ("GENRES", "STREAMING"), which the grid's header
// now repeats word for word instead of translating.
int home_collection_group_rect(float *x, float *y, float *w, float *h);
void home_shutdown(void);
// Records the interrupted title for the contextual "Resume now" band. The band
// only exists while the progress makes sense (neither the start nor the end).
void home_record_return(int index_, double posSeg, double durationSeg);
// After a title played to the end from Continue watching: keep the focus on that
// title's card while the row reorders under it, until the next key.
void home_focus_title(const char *imdb);
int  home_wants_exit(void);
// Back to the first row, first card, scrolled to the top, with no animation —
// entering a freshly switched profile's home, which starts where a launch does.
void home_to_top(void);
int  home_requested_open(void);   // OK pressed: consumes the request
// OK on a Continue watching card with "Play on select" on: the catalogue index
// to play, or -1. Consumed once, like the open.
int  home_requested_play(void);
// OK on the footer's buttons under the last row. Consumed once each: app.c opens
// Settings on the Home rows list, or the list finder (listadd.h).
int  home_requested_edit_rows(void);
int  home_requested_add_lists(void);
int  home_requested_menu(void);    // LEFT in the first column: calls up the menu

#endif
