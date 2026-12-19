// Search, ported from NuvioWeb's screen (read off the live stylesheet,
// 2026-09-19).
//
// ------------------------------------------------------------------------
// WHAT CHANGED, AND WHY
//
// This screen used to state, at the top of this very file, that the web app's
// arrangement "CANNOT be ported: this app is pure SDL and there is no IME to
// call — with no on-screen keyboard there is no way to type". That was the
// reason a 6x7 grid of letters occupied the left third of the screen while the
// web app put the results there.
//
// It is no longer true, and the whole shape of the screen follows from that.
// SDL has a text-input API, and where the platform has a keyboard behind it —
// which on this TV means LG's own, the one the web build already gets — the app
// does not have to draw one. See ime.h. So:
//
//   1. The results are now where the web app puts them: full width, starting
//      under the field. Unlike the web app they are POOLED across addons and
//      split by type (Movies, Series), not one row per addon catalogue — see
//      rankCandidates. While typing, the best few show as text suggestions in a
//      dropdown under the field.
//   2. The field is a real text field. OK on it raises the TV's keyboard, with
//      the owner's layout, their typing history and the remote's microphone —
//      none of which a grid drawn here could ever offer.
//   3. The empty state is the web app's: "Recent searches" as chips, saved
//      across sessions, or "No Results" once something has been typed.
//   4. The round "See All" button is still drawn by this file, but a pooled
//      row has no single catalogue behind it, so no row carries one today.
//
// CONFIRMED ON THE C3: the keyboard comes up, the typing arrives, the search
// runs. The measurement and its evidence are at the top of ime.h.
//
// THE GRID IS STILL HERE ANYWAY, and deleting it would be the mistake — the
// reason has simply changed from "we do not know yet" to "not every device is
// this one". ime_usable() answers at RUNTIME and it can answer no in two ways:
// the backend says it has no screen keyboard, or it says it has one and then
// never shows it (ime.c times that out). In either case this screen falls back
// to the grid, in the band the web app leaves empty on the left, and the
// results move right — one branch, two numbers, and a search that still works.
// NUVIO_NO_IME=1 is how you look at that half without owning such a device.
//
// DESIGN NOTE kept from the grid's own history, because it still applies to the
// fallback: it is a GRID and not tvOS's single line. The horizontal strip is
// handsome and fits in little height, but it costs dearly on a D-pad: 38 keys in
// ONE dimension, so the average distance between two letters is ~13 presses and
// the worst case is over 37. The 6x7 grid puts the same key at 5+6 presses at
// most and ~5 on average.
#include "pointer.h"
#include "app.h"
#include "search.h"
#include "gfx.h"
#include "text.h"
#include "tex_cache.h"
#include "focus.h"
#include "anim.h"
#include "layout.h"
#include "settings.h"
#include "catalog.h"
#include "discover.h"
#include "seeall.h"
#include "detail.h"   // NV_DETWEB_TIP_*, the circle-button tooltip
#include "data.h"
#include "ime.h"
#include "hold.h"
#include "ctxmenu.h"
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>
#include <stdlib.h>

// --- The fallback keyboard (see the top) -------------------------------------
#define SEARCH_KEY_W     74.0f
#define SEARCH_KEY_GAP   12.0f
#define SEARCH_KB_COLS      6
#define SEARCH_KB_ROWS      7        // 6 rows of A-Z/0-9 + 1 of space/delete/clear
#define SEARCH_KB_STEP   (SEARCH_KEY_W + SEARCH_KEY_GAP)
#define SEARCH_KB_W       (SEARCH_KB_COLS * SEARCH_KEY_W + (SEARCH_KB_COLS - 1) * SEARCH_KEY_GAP)
// How much the focused key grows. Smaller than a poster's on purpose: the key is
// small and an immediate neighbour of the others, and at 14% it invades the 12px gap.
#define SEARCH_KEY_SCALE 0.10f

#define SEARCH_MAX_QUERY 48
#define SEARCH_MAX_ROWS FOCUS_MAX_ROWS
#define SEARCH_MAX_PER_FILTER  20
// Up to 16 search targets (discover.c) x 12 results each.
#define SEARCH_MAX_CANDS     192
#define SEARCH_SUGG_MAX        5
// The "Top results" row: the best of the pool whatever the type.
#define SEARCH_TOP_N           8
// How long the field has to rest before the term goes out to the addons. Every
// letter used to fire a round at every addon — "breaking" was seven rounds. 150
// and not more: the rows narrow locally on every letter anyway (rankCandidates),
// so the wait only delays titles the last answer did not already contain.
#define SEARCH_DEBOUNCE_MS   150
// The chips wrap, and six of them at 1776 usable will not need more than this.
// It is a ceiling for the focus grid, not a layout decision.
#define SEARCH_HIST_ROWS  3

#define SEARCH_HIST_FILE "search.txt"

// The four places the focus can be. FIELD and KEYS are mutually exclusive — one
// of the two exists depending on ime_usable() — and HIST and RES never both
// carry content, because the chips ARE the empty state.
enum { PANEL_FIELD, PANEL_KEYS, PANEL_HIST, PANEL_RES, PANEL_SUGG, PANEL_MORE };

static Focus  focusKb;
static Focus  focusRes;
static Focus  focusHist;
static int   panel;
// Which of the header's controls has the focus: 0 the field, 1 the Discover
// button, HEAD_CLEAR the cross inside the field. It is not a Focus because a row
// this short needs no column memory. The cross is numbered last so the 0 and 1
// every other line here tests keep their meaning; it sits BETWEEN them on
// screen, and the arrows below step through it in that order.
#define HEAD_CLEAR 2
static int   headCol;
static char  query[SEARCH_MAX_QUERY];
static int   nQuery = 0;
static char queryFiltered[SEARCH_MAX_QUERY];
// The normalized term last sent to the addons, the one waiting for the field to
// rest, and when the last key arrived. See refilter and search_update.
static char fetched[SEARCH_MAX_QUERY * 2];
static char pendingTerm[SEARCH_MAX_QUERY * 2];
static Uint32 typedAt;
// An ENTER that found no rows yet: when they arrive, the focus goes down to them.
static int focusOnArrival = 0;
// Whether a rebuild of the rows keeps the focus on the TITLE it is on (1) or on
// the first card (0). The rows are rebuilt as each addon answers, and a better
// match can arrive in front of what is focused: searching Game of Thrones landed
// on the first answer's top card, then the series came in ahead of it and the
// focus followed the old card to the second place, the series scrolled off to
// the left. Until the owner moves in the rows the focus stays on the best match;
// once they have (or a picked suggestion put it on its card) it stays on theirs.
static int resKeep = 0;

// Results grouped by CATALOGUE, as in the web app: one row per catalogue that
// had at least one matching title. The items are indices into the global
// catalogue.
//
// The strings are COPIED and not pointed at. They used to be `const char *`
// into discover.c's target table and into the CatRow array, and the CatRow one
// is a live hazard: cat_append_batch reallocates the catalogue, this very
// function calls it, and any pointer taken before that call is dangling after
// it. 22 KB of static buffer is the cheap side of that trade.
static struct {
  char title[96];       // the catalogue's name ("Top 100 Today - Film")
  char origin[64];      // the addon it came from; empty when not known
  char base[ADDON_URL_MAX]; // the catalogue itself, for the "See All" button …
  char kind[8];         // … which needs all three, or it cannot be drawn
  char catId[96];
  // The term an ADDON row was searched with; empty on a row filtered out of the
  // home. See All has to send it on: a search catalogue fetched without its
  // `search=` extra answers with nothing, which is why the grid opened empty.
  char term[SEARCH_MAX_QUERY * 2];
  int items[SEARCH_MAX_PER_FILTER];
  int n;
  int seeAll;           // 1 when the row ends with the "See All" button
} filter[SEARCH_MAX_ROWS];
static int nFilter = 0;
static int wantsExit = 0;
static int request = -1;             // the chosen catalogue index, -1 = none
static int requestDiscover = 0;      // the compass was pressed
static int requestMenu = 0;          // LEFT off the screen's left edge
static float animKey[SEARCH_KB_ROWS][SEARCH_KB_COLS];
// +1 column for the "See All" button at the end of the row.
static float animRes[SEARCH_MAX_ROWS][SEARCH_MAX_PER_FILTER + 1];
static float animField;
static float animDiscover;
static float animClear;
static float animChip[NV_SEARCH_HIST_MAX];
static float scrollY = 0.0f, scrollTarget = 0.0f;
static float scrollX[SEARCH_MAX_ROWS];
// The springs' velocities. The scrolls run on the HOME's second-order spring
// (anim_spring2, NV_SPRING2_SCROLL), not the first-order one this screen had:
// that one leaves at full speed and trails off, and next to the home's glide —
// which eases in — the same press read as a different animation.
static float velX[SEARCH_MAX_ROWS], velY;
// Whether the results' scrolls follow the focus. A card the Magic Remote's
// pointer focused leaves them where they are (goalX for the rows; the vertical
// scroll keeps its target): scrolling it into view would slide another under a
// pointer that had not moved. Any arrow, the wheel's included, hands them back,
// and the arrows at a row's edges page it (pageRes).
static int   follow = 1;
static float goalX[SEARCH_MAX_ROWS];
static HomeItem itemFocus;
static int   hasItemFocus = 0;

// The owner's recent terms, newest first — localStorage's `nuvio_search_history`
// on the web, a file here. Saved on ENTER only, like the web app: saving on
// every keystroke would fill the list with the prefixes of one word.
static char hist[NV_SEARCH_HIST_MAX][SEARCH_MAX_QUERY];
static int  nHist = 0;
// Where each chip landed this frame. Filled by layoutChips(), read by both the
// drawing and the focus, so the two cannot disagree about which pill is under
// the cursor.
static GfxRect chipRect[NV_SEARCH_HIST_MAX];
static int     chipRow[NV_SEARCH_HIST_MAX];
static int     chipColumn[NV_SEARCH_HIST_MAX];
static int     chipRows = 0;
static int     chipCols[SEARCH_HIST_ROWS];

static const int KB_COLUMNS[SEARCH_KB_ROWS] = { 6, 6, 6, 6, 6, 6, 3 };
// Lower case as on the device: the field shows what was typed, and a query in
// capitals reads as shouting. The comparison ignores case either way.
static const char *KEYS =
  "abcdefghijklmnopqrstuvwxyz0123456789";   // 36 = 6 rows x 6 columns

// --- Where the content starts ------------------------------------------------
// The ONE branch the fallback keyboard costs. With the TV's keyboard the screen
// is the web app's: everything at 64. Without it, the grid takes the band the
// web app leaves empty and the rows start to its right, one header gap away.
static float contentX(void) {
  if (ime_usable()) return NV_SEARCH_X;
  return NV_SEARCH_X + SEARCH_KB_W + NV_SEARCH_HEAD_GAP;
}

// The header is a flex row: the field takes what is left, then a 24 gap, then
// the 100x100 Discover button. `.search-voice-btn` is NOT drawn — see the note
// on drawDiscover for which of the web app's two buttons this port carries and
// why the other one cannot exist here.
static GfxRect rectDiscover(void) {
  GfxRect v = { NV_SEARCH_RIGHT - NV_SEARCH_BTN, NV_SEARCH_HEAD_Y,
                NV_SEARCH_BTN, NV_SEARCH_BTN };
  return v;
}

// The compass is here only while Settings -> Discover location says "Show in
// Search"; in the sidebar or off, the field takes its room.
static int hasDiscover(void) { return settings_discover_na_search(); }

static GfxRect rectField(void) {
  GfxRect f = { NV_SEARCH_X, NV_SEARCH_HEAD_Y,
                NV_SEARCH_RIGHT - NV_SEARCH_X
                - (hasDiscover() ? NV_SEARCH_BTN + NV_SEARCH_BTN_GAP : 0.0f),
                NV_SEARCH_HEAD_H };
  return f;
}

// The cross's focus disc, centred on the glyph at the field's right end.
static GfxRect rectClear(void) {
  GfxRect f = rectField();
  float cx = f.x + f.w - NV_SEARCH_CLEAR_X - NV_SEARCH_CLEAR * 0.5f;
  float cy = f.y + f.h * 0.5f;
  GfxRect r = { cx - NV_SEARCH_CLEAR_HIT * 0.5f, cy - NV_SEARCH_CLEAR_HIT * 0.5f,
                NV_SEARCH_CLEAR_HIT, NV_SEARCH_CLEAR_HIT };
  return r;
}

// WHERE A LINE OF TEXT GOES SO THAT IT READS CENTRED IN `h`.
//
// Not (h - l.h) * 0.5. A TxtLine is a box the height of the FONT — ascent plus
// descent — and its centre is not where the eye puts the middle of a word:
// Inter carries far more descent than a lowercase word ever uses, so centring
// the BOX pushes the ink down. MEASURED on the C3, in this very field: the
// magnifier's ink centred on 177.5 (the field's own centre is 178.0) while the
// x-height band of the query sat at 181.0 — three pixels of disagreement
// between an icon and the word beside it, which is what "doesn't look properly
// aligned" was.
//
// So the CAP BAND is centred instead, cap-top to baseline, which is the band
// the eye actually reads. txt_cap_inset and txt_baseline exist for exactly this
// and are measured off the face, so this stays right if the font is ever
// changed. A word of pure lowercase still sits a shade low against a capital —
// that is true of every typeface and the browser does it too — but the gap to
// the icon closes.
static float textCenterY(TxtStyle style, float top, float h) {
  return top + h * 0.5f - (txt_cap_inset(style) + txt_baseline(style)) * 0.5f;
}

// --- Normalisation -----------------------------------------------------------
// Folds an accented Latin letter (the second byte of a UTF-8 sequence starting
// with 0xC3) onto the matching ASCII letter. Without this, searching for
// "fundacao" does not find "Fundação" — and with the TV's keyboard that matters
// MORE than it did with the grid, not less: the grid had no cedilla to press, so
// the query was always plain; the LG keyboard has the whole layout, so now both
// sides of the comparison can arrive accented.
static char foldLatin(unsigned char second) {
  unsigned cp = (unsigned)second + 0x40u;
  if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) cp += 0x20;
  if (cp >= 0xE0 && cp <= 0xE6) return 'a';
  if (cp == 0xE7)               return 'c';
  if (cp >= 0xE8 && cp <= 0xEB) return 'e';
  if (cp >= 0xEC && cp <= 0xEF) return 'i';
  if (cp == 0xF0)               return 'd';
  if (cp == 0xF1)               return 'n';
  if ((cp >= 0xF2 && cp <= 0xF6) || cp == 0xF8) return 'o';
  if (cp >= 0xF9 && cp <= 0xFC) return 'u';
  if (cp == 0xFD || cp == 0xFF) return 'y';
  return ' ';
}

static void normalize(const char *s, char *destination, size_t size) {
  size_t k = 0;
  const unsigned char *p = (const unsigned char *)s;
  while (*p && k + 1 < size) {
    unsigned char c = *p++;
    char output;
    if (c < 0x80) {
      output = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
    } else if (c == 0xC3 && *p) {
      output = foldLatin(*p++);
    } else {
      while ((*p & 0xC0) == 0x80) p++;
      output = ' ';
    }
    destination[k++] = output;
  }
  destination[k] = 0;
}

// The normalized text with everything but letters and digits dropped, so a
// title the owner typed as one word ("whalerider") still finds "Whale Rider".
static void squash(const char *s, char *destination, size_t size) {
  size_t k = 0;
  for (; *s && k + 1 < size; s++)
    if ((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9')) destination[k++] = *s;
  destination[k] = 0;
}

// --- Recent searches ---------------------------------------------------------
// One term per line. A plain text file and not JSON because that is all the
// shape needs, and because a half-written line is then one lost term rather than
// a parse failure that loses the lot.
static void historyLoad(void) {
  char *buf = data_read(SEARCH_HIST_FILE);
  char *p = buf;
  nHist = 0;
  if (!buf) return;
  while (*p && nHist < NV_SEARCH_HIST_MAX) {
    char *end = strchr(p, '\n');
    size_t n = end ? (size_t)(end - p) : strlen(p);
    if (n > 0 && n < sizeof hist[0]) {
      memcpy(hist[nHist], p, n);
      hist[nHist][n] = 0;
      nHist++;
    }
    if (!end) break;
    p = end + 1;
  }
  free(buf);
}

static void historySave(void) {
  char buf[NV_SEARCH_HIST_MAX * SEARCH_MAX_QUERY + 8];
  int k = 0, i;
  buf[0] = 0;
  for (i = 0; i < nHist; i++)
    k += snprintf(buf + k, sizeof buf - (size_t)k, "%s\n", hist[i]);
  data_write(SEARCH_HIST_FILE, buf);
}

// Newest first, no repeats, at most NV_SEARCH_HIST_MAX — saveSearchHistory in
// searchScreen.js, including its "shorter than 2 characters is not a search"
// rule, which is the same threshold the filter itself uses.
static void historyAdd(const char *term) {
  char norm[SEARCH_MAX_QUERY * 2], other[SEARCH_MAX_QUERY * 2];
  int i, w;
  if (!term || (int)strlen(term) < 2) return;
  normalize(term, norm, sizeof norm);
  for (i = 0, w = 0; i < nHist; i++) {
    normalize(hist[i], other, sizeof other);
    if (strcmp(norm, other)) {
      if (w != i) snprintf(hist[w], sizeof hist[w], "%s", hist[i]);
      w++;
    }
  }
  nHist = w;
  if (nHist > NV_SEARCH_HIST_MAX - 1) nHist = NV_SEARCH_HIST_MAX - 1;
  for (i = nHist; i > 0; i--) snprintf(hist[i], sizeof hist[i], "%s", hist[i - 1]);
  snprintf(hist[0], sizeof hist[0], "%s", term);
  nHist++;
  historySave();
}

// HOLD OK ON A CHIP: its own menu, "Remove" and "Clear all". The web app has no
// way to forget a term short of clearing the browser's storage; on a TV a typo
// or a title searched for someone else would sit in the empty state for good.
// A tap still runs the search, as it always did.
static Hold chipHold;
static int  menuChip = -1;    // the chip the open menu is about
enum { CHIP_MENU_REMOVE = 1, CHIP_MENU_CLEAR };

static void historyRemove(int i) {
  int j;
  if (i < 0 || i >= nHist) return;
  for (j = i; j < nHist - 1; j++) {
    snprintf(hist[j], sizeof hist[j], "%s", hist[j + 1]);
    animChip[j] = animChip[j + 1];
  }
  nHist--;
  animChip[nHist] = 0.0f;
  historySave();
}

static void historyClear(void) {
  nHist = 0;
  memset(animChip, 0, sizeof animChip);
  historySave();
}

// BACK TO THE HEADER, from wherever the focus was. One function because it is
// two facts, not one: which panel, and that the landing place inside it is the
// FIELD and never the microphone. Leaving headCol alone would drop the focus on
// the voice button whenever the owner came back up from a poster, which is not
// where they were when they left.
static void toHeader(void) {
  panel = ime_usable() ? PANEL_FIELD : PANEL_KEYS;
  headCol = 0;
}

// --- Pooling and ranking -----------------------------------------------------
// Every addon's answer for the fetched term, one entry per TITLE: two addons
// returning the same film make one candidate with sources = 2. Only the fields
// the ranking needs are kept; the full CatItem is copied out of discover.c only
// for the cards that make it into a row.
typedef struct {
  int  target, index;     // where the CatItem lives (disc_search_target_item)
  char id[24];            // "tt0816692", "kitsu:1", or empty
  char title[160];        // as the addon wrote it, for the suggestion line
  char norm[160];         // normalized, for matching and for merging
  char kind[8];           // the TARGET's heading: "movie", "series", "anime", …
  // What the title IS ("series" for an anime series): the merge compares this,
  // so Frieren from the anime search folds into the Series row's Frieren.
  char itemKind[8];
  int  year;              // 0 when the addon sends none
  int  sources;           // how many addons returned it
  int  bestPos;           // its best place in any one addon's list
  int  seq;               // first-seen order, the last tie-break
  int  match;             // how well the title matches the term alone
  int  score;
} Cand;
static Cand cand[SEARCH_MAX_CANDS];
static int  nCand = 0;

// The dropdown under the field: IMDb's suggestions for the term (see
// buildSuggestions), or the best few of the pool when IMDb has none.
static struct { char title[160]; char meta[64]; char kind[8]; char id[16]; int year; } sugg[SEARCH_SUGG_MAX];
// IMDb's last answer, kept HERE so the dropdown can narrow it on every letter
// while the next answer is on its way, as the rows narrow the pool.
#define SEARCH_IMDB_MAX 12
static struct { char title[160]; char norm[160]; char id[16]; char kind[8]; int year; } imdb[SEARCH_IMDB_MAX];
static int  nImdb;
static char imdbTerm[SEARCH_MAX_QUERY * 2];
// The suggestion last picked, by type and normalized name, and where its card
// landed in the rows (-1 = not there yet). The focus goes to THAT card: picking
// The Bear the series must not land on a 1988 film of the same name.
static char pickedKind[8];
static char pickedNorm[160];
static char pickedId[16];        // IMDb id when the suggestion came from IMDb
static char pickedTitle[160];
static int  pickedYear;
static float animMore;
static int  pickRow = -1, pickCol = 0;
static int nSugg = 0;
static int suggIdx = 0;
static float animSugg[SEARCH_SUGG_MAX];
// The term last ENTERED — by OK on the field, a chip or a suggestion. The
// dropdown is an aid for typing, and it goes away once the typing is done.
static char submitted[SEARCH_MAX_QUERY];

// "2024  ·  2h 46min" -> 2024. The year is the first thing in every addon's
// releaseInfo that this port has seen; anything else reads as no year.
static int yearOf(const char *meta) {
  int y = 0, k;
  for (k = 0; k < 4; k++) {
    if (meta[k] < '0' || meta[k] > '9') return 0;
    y = y * 10 + (meta[k] - '0');
  }
  return (y >= 1870 && y <= 2100) ? y : 0;
}

static void kindTitle(const char *kind, char *dst, size_t size) {
  if (!strcmp(kind, "movie"))       snprintf(dst, size, "Movies");
  else if (!strcmp(kind, "series")) snprintf(dst, size, "Series");
  else if (!strcmp(kind, "tv"))     snprintf(dst, size, "TV Channels");
  else if (kind[0]) {
    snprintf(dst, size, "%s", kind);
    dst[0] = (char)toupper((unsigned char)dst[0]);
  } else snprintf(dst, size, "Results");
}

static const char *kindLabel(const char *kind) {
  if (!strcmp(kind, "movie"))  return "Movie";
  if (!strcmp(kind, "series")) return "Series";
  if (!strcmp(kind, "tv"))     return "Channel";
  if (!strcmp(kind, "anime"))  return "Anime";
  return "";
}

// HOW WELL A NAME MATCHES WHAT WAS TYPED, the bulk of the ranking. The whole
// name beats the start of the name beats the start of a word inside it beats
// anywhere inside it; among prefixes the shorter name wins, so "dune" puts Dune
// ahead of Dune: Part Two. The floor is for the addon's own fuzzy hits — it
// returned them, so they stay, but behind everything that actually matches.
// A leading article is not part of what people type: "dropout" means "The
// Dropout" as much as it means "Dropout", and scoring the article as a mismatch
// put every "The …" title a whole tier under its bare namesakes.
static const char *skipArticle(const char *s) {
  if (!strncmp(s, "the ", 4)) return s + 4;
  if (!strncmp(s, "an ", 3))  return s + 3;
  if (!strncmp(s, "a ", 2))   return s + 2;
  return s;
}

static int matchScore(const char *norm, const char *target, const char *targetSquashed) {
  size_t lt = strlen(target), ln = strlen(norm);
  int extra = (int)(ln > lt ? ln - lt : 0);
  const char *hit;
  const char *bareNorm = skipArticle(norm), *bareTarget = skipArticle(target);
  if (extra > 60) extra = 60;
  if (!strcmp(norm, target)) return 1000;
  // The same title but for the article, just under the exact spelling.
  if (!strcmp(bareNorm, bareTarget)) return 980;
  if (!strncmp(norm, target, lt)) return 800 - extra;
  if (bareTarget[0] && !strncmp(bareNorm, bareTarget, strlen(bareTarget))) {
    size_t lb = strlen(bareTarget), lbn = strlen(bareNorm);
    int extraBare = (int)(lbn > lb ? lbn - lb : 0);
    if (extraBare > 60) extraBare = 60;
    return 780 - extraBare;
  }
  hit = strstr(norm, target);
  if (hit) {
    unsigned char before = (unsigned char)hit[-1];
    int wordStart = !((before >= 'a' && before <= 'z') || (before >= '0' && before <= '9'));
    return (wordStart ? 600 : 400) - extra;
  }
  if (targetSquashed[0]) {
    char sq[160];
    squash(norm, sq, sizeof sq);
    if (strstr(sq, targetSquashed)) return 300 - extra;
  }
  return 100;
}

static int candCompare(const void *a, const void *b) {
  const Cand *x = a, *y = b;
  if (x->score != y->score) return y->score - x->score;
  return x->seq - y->seq;
}

// The same title from two addons: the same id, or — across id schemes, an
// IMDb id against a Kitsu one — the same name, type and year.
static int sameTitle(const Cand *c, const char *id, const char *norm,
                     const char *kind, int year) {
  if (strcmp(c->itemKind, kind)) return 0;
  if (id[0] && c->id[0] && !strcmp(c->id, id)) return 1;
  return !strcmp(c->norm, norm) && (!c->year || !year || c->year == year);
}

static void suggMetaLine(char *dst, size_t size, int year, const char *kind) {
  const char *label = kindLabel(kind);
  if (year && label[0]) snprintf(dst, size, "%d  /  %s", year, label);
  else if (year)        snprintf(dst, size, "%d", year);
  else                  snprintf(dst, size, "%s", label);
}

// THE DROPDOWN IS IMDb'S. Its suggestion box is made for a half-typed word —
// "dro" already lists The Dropout — orders by fame, and answers before the
// addons, whose search of a fragment returns loose matches. Its answer for the
// last term sent is copied in and NARROWED to what the field says now, so the
// list follows every letter. When IMDb has nothing (no answer, or a request
// that failed), the best of the pooled addon results stand in — only when
// `poolToo`: with the pool still empty, the list on screen stays.
static void buildSuggestions(const char *target, const char *targetSquashed, int poolToo) {
  int k, n = disc_imdb_suggest_n(fetched);
  if (n >= 0 && strcmp(imdbTerm, fetched)) {
    nImdb = 0;
    for (k = 0; k < n && nImdb < SEARCH_IMDB_MAX; k++) {
      if (!disc_imdb_suggest(fetched, k, imdb[nImdb].title, sizeof imdb[nImdb].title,
                             imdb[nImdb].id, sizeof imdb[nImdb].id,
                             imdb[nImdb].kind, sizeof imdb[nImdb].kind, &imdb[nImdb].year)) continue;
      normalize(imdb[nImdb].title, imdb[nImdb].norm, sizeof imdb[nImdb].norm);
      nImdb++;
    }
    snprintf(imdbTerm, sizeof imdbTerm, "%s", fetched);
  }
  { int fresh = !strcmp(imdbTerm, target), m = 0;
    char meta[64];
    for (k = 0; k < nImdb && m < SEARCH_SUGG_MAX; k++) {
      // IMDb's own answer is shown whole — it forgives typos the match would
      // not — and only an older answer is cut to what still matches.
      if (!fresh && matchScore(imdb[k].norm, target, targetSquashed) <= 100) continue;
      snprintf(sugg[m].title, sizeof sugg[m].title, "%s", imdb[k].title);
      snprintf(sugg[m].kind, sizeof sugg[m].kind, "%s", imdb[k].kind);
      snprintf(sugg[m].id, sizeof sugg[m].id, "%s", imdb[k].id);
      sugg[m].year = imdb[k].year;
      suggMetaLine(meta, sizeof meta, imdb[k].year, imdb[k].kind);
      snprintf(sugg[m].meta, sizeof sugg[m].meta, "%s", meta);
      m++;
    }
    if (m > 0 || !poolToo) {
      if (m > 0) nSugg = m;
    } else {
      for (k = 0; k < nCand && m < SEARCH_SUGG_MAX; k++) {
        snprintf(sugg[m].title, sizeof sugg[m].title, "%s", cand[k].title);
        snprintf(sugg[m].kind, sizeof sugg[m].kind, "%s", cand[k].kind);
        snprintf(sugg[m].id, sizeof sugg[m].id, "%s", cand[k].id);
        sugg[m].year = cand[k].year;
        suggMetaLine(meta, sizeof meta, cand[k].year, cand[k].kind);
        snprintf(sugg[m].meta, sizeof sugg[m].meta, "%s", meta);
        m++;
      }
      nSugg = m;
    } }
  if (suggIdx >= nSugg) suggIdx = nSugg > 0 ? nSugg - 1 : 0;
}

// Returns 0 when there is nothing to rank YET — the term has just gone out and
// no addon has answered — so the caller can hold what is on screen; the
// suggestions are left as they were in that case.
static int rankCandidates(const char *target, const char *targetSquashed) {
  int t, i, k, nTargets = disc_search_n_targets(), seq = 0;
  nCand = 0;
  for (t = 0; t < nTargets; t++) {
    int n = disc_search_target_n(t, fetched);
    const char *kind = disc_search_target_kind(t);
    const char *itemKind = disc_search_target_item_kind(t);
    for (i = 0; i < n; i++) {
      char title[160], id[24], meta[96], norm[160];
      int year;
      if (!disc_search_target_brief(t, i, title, sizeof title, id, sizeof id,
                                    meta, sizeof meta)) continue;
      normalize(title, norm, sizeof norm);
      year = yearOf(meta);
      for (k = 0; k < nCand; k++)
        if (sameTitle(&cand[k], id, norm, itemKind, year)) break;
      if (k < nCand) {
        cand[k].sources++;
        if (i < cand[k].bestPos) cand[k].bestPos = i;
        if (!cand[k].year) cand[k].year = year;
        continue;
      }
      if (nCand >= SEARCH_MAX_CANDS) continue;
      { Cand *c = &cand[nCand++];
        c->target = t; c->index = i;
        snprintf(c->id, sizeof c->id, "%s", id);
        snprintf(c->title, sizeof c->title, "%s", title);
        snprintf(c->norm, sizeof c->norm, "%s", norm);
        snprintf(c->kind, sizeof c->kind, "%s", kind);
        snprintf(c->itemKind, sizeof c->itemKind, "%s", itemKind);
        c->year = year;
        c->sources = 1;
        c->bestPos = i;
        c->seq = seq++; }
    }
  }
  if (nCand == 0 && disc_searching()) { buildSuggestions(target, targetSquashed, 0); return 0; }
  // The match comes first. POPULARITY is the second signal, and the one that
  // decides between equal matches: IMDb's own position for the title, from its
  // suggestion box (disc_search_popularity), on a log scale — #155 against
  // #19337 is a clear call, #19337 against #45603 hardly one — worth up to
  // ~300, so a well-known "The Dropout" (980 + ~230) beats an obscure exact
  // "Dropout" (1000 + ~100), and no fame lifts a title that only CONTAINS the
  // word (≤ 600) over one that IS the term. Agreement between addons is next: a
  // title two sources both returned is more likely the one meant. The addon's
  // own order breaks what is left.
  for (k = 0; k < nCand; k++) {
    int rank = disc_search_popularity(fetched, cand[k].id);
    int fame = 0;
    if (rank > 0) {
      fame = (int)(60.0 * (6.0 - log10((double)rank)));
      if (fame < 0) fame = 0;
      if (fame > 300) fame = 300;
    }
    cand[k].match = matchScore(cand[k].norm, target, targetSquashed);
    cand[k].score = cand[k].match + fame
                  + 40 * (cand[k].sources - 1) - 3 * cand[k].bestPos;
  }
  // NARROWING WHILE THE NETWORK CATCHES UP. The pool is the answer for the last
  // term SENT; when the field already says more ("the" sent, "the b" typed),
  // what in it no longer matches goes at once, so the rows and the suggestions
  // follow every letter instead of every round trip. Only real matches stay —
  // the addon's own fuzzy hits were for the old term. The network's answer for
  // the new term replaces all of this when it lands.
  if (strcmp(target, fetched)) {
    int w = 0;
    for (k = 0; k < nCand; k++)
      if (cand[k].match > 100)
        cand[w++] = cand[k];
    nCand = w;
  }
  qsort(cand, (size_t)nCand, sizeof cand[0], candCompare);

  buildSuggestions(target, targetSquashed, 1);
  return 1;
}

// The submit that found nothing yet: the rows have arrived, and the focus goes
// down to them as it would have had they been there at the ENTER — unless the
// owner has gone somewhere else in the meantime. After a picked suggestion it
// waits for THAT title's card — the first addon to answer may only have films —
// and lands on it, unless the search is over without it. Called on every
// rebuild and every frame, since "the search is over" changes no count that
// would rebuild.
static int moreShown(void);
static void arrivalFocus(void) {
  if (focusOnArrival && moreShown() && !ime_is_open() &&
      ((panel == PANEL_FIELD && headCol == 0) || panel == PANEL_KEYS)) {
    panel = PANEL_MORE;
    focusOnArrival = 0;
    return;
  }
  if (focusOnArrival && nFilter > 0 && !ime_is_open() &&
      ((panel == PANEL_FIELD && headCol == 0) || panel == PANEL_KEYS) &&
      !(pickedNorm[0] && pickRow < 0 && disc_searching())) {
    panel = PANEL_RES;
    focusRes.row = pickRow >= 0 ? pickRow : 0;
    focusRes.column = pickRow >= 0 ? pickCol : 0;
    resKeep = pickRow >= 0;
    focusOnArrival = 0;
  }
}

// The picked suggestion's card: by IMDb id when both have one, else by name, type
// and (when both know it) a year at most one apart — IMDb and the addons do not
// always agree on a release year.
static int isPicked(const Cand *c) {
  if (pickedId[0] && c->id[0]) return !strcmp(pickedId, c->id);
  if (strcmp(c->norm, pickedNorm) || strcmp(c->itemKind, pickedKind)) return 0;
  return !pickedYear || !c->year || abs(pickedYear - c->year) <= 1;
}

// --- Filter ------------------------------------------------------------------
// Rows by TYPE over the pooled results; see rankCandidates.
static void refilter(void) {
  char target[SEARCH_MAX_QUERY * 2], targetSquashed[SEARCH_MAX_QUERY * 2];
  int previous = -1, sameQuery = !strcmp(queryFiltered, query);
  if (!sameQuery) resKeep = 0;
  if (sameQuery && resKeep && panel == PANEL_RES && focusRes.row < nFilter &&
      focusRes.column < filter[focusRes.row].n)
    previous = filter[focusRes.row].items[focusRes.column];
  int heldRows = nFilter;
  static int rowsRevision = -1;
  snprintf(queryFiltered, sizeof queryFiltered, "%s", query);
  normalize(query, target, sizeof target);
  squash(target, targetSquashed, sizeof targetSquashed);
  nFilter = 0;
  // Fewer than 2 characters = the empty state, like the web app. Searching with
  // one letter returns the whole collection and does not help.
  if ((int)strlen(target) < 2) {
    nCand = nSugg = 0;
    pendingTerm[0] = 0;
    if (panel == PANEL_SUGG) toHeader();
    if (panel == PANEL_RES) toHeader();
    return;
  }

  // THE TERM THE RESULTS ARE READ FOR is the last one sent to the network, not
  // the one in the field. The fetch waits SEARCH_DEBOUNCE_MS after the last key
  // (search_update sends it), so while the owner is still typing the rows stay
  // on the previous answer instead of emptying on every letter.
  if (!strcmp(target, fetched)) pendingTerm[0] = 0;   // typed back to it
  else if (strcmp(target, pendingTerm)) {
    snprintf(pendingTerm, sizeof pendingTerm, "%s", target);
    typedAt = SDL_GetTicks();
  }

  // ONE LIST, NOT ONE ROW PER ADDON. Every catalogue that declares search is
  // still asked, but its answers are pooled: the same title from two addons is
  // one card, ranked by how well its name matches what was typed, and the pool
  // is cut by TYPE — a Movies row and a Series row — and not by source. The
  // per-addon rows answered "which addon found this?", a question nobody asks,
  // and pushed the best match to the third card of the fourth row.
  // THE GAP BETWEEN TWO ANSWERS. Sending a term clears the last answer, and the
  // rows used to blank until the first addon replied — a flash of skeleton on
  // every pause in the typing. With nothing new yet, what is on screen (already
  // narrowed to the typed text) stays, unless the catalogue moved under it.
  if (!rankCandidates(target, targetSquashed) && sameQuery && heldRows > 0 &&
      rowsRevision == cat_revision()) {
    nFilter = heldRows;
    return;
  }

  // TOP RESULTS, THEN ONE ROW PER TYPE, EACH TITLE ONCE. The best SEARCH_TOP_N
  // of the pool, whatever their type, go first; the Movies and Series rows below
  // carry the rest and leave out what Top results already shows. Top results
  // only exists when there are two types to mix AND more results than it holds:
  // over a single type it would be the first eight cards of the only row, and
  // when everything fits in it there is nothing under it and the label says
  // nothing the type rows would not.
  { int k, r, i, j;
    char kinds[SEARCH_MAX_ROWS][8];
    int nKinds = 0, firstRow;
    static unsigned char used[SEARCH_MAX_CANDS];
    pickRow = -1;
    memset(used, 0, sizeof used);
    for (i = 0; i < nCand && nKinds < SEARCH_MAX_ROWS; i++) {
      for (k = 0; k < nKinds; k++) if (!strcmp(kinds[k], cand[i].kind)) break;
      if (k == nKinds) snprintf(kinds[nKinds++], sizeof kinds[0], "%s", cand[i].kind);
    }
    firstRow = (nKinds >= 2 && nCand > SEARCH_TOP_N) ? -1 : 0;   // -1 = Top results
    for (r = firstRow; r < nKinds && nFilter < SEARCH_MAX_ROWS; r++) {
      // TWO PASSES, and the separation is the fix: first gather those not yet in
      // the catalogue, then append them ALL in a single block swap. One
      // cat_append per result copied the whole catalogue each time, on the
      // DRAWING thread, on every key pressed — that is why the search stuttered.
      // Static, not on the stack: SEARCH_MAX_PER_FILTER CatItems is a few
      // hundred KB.
      static CatItem new[SEARCH_MAX_PER_FILTER];
      int idxNew[SEARCH_MAX_PER_FILTER];
      int posNew[SEARCH_MAX_PER_FILTER];   // where each new one goes in filter[].items
      int cap = r < 0 ? SEARCH_TOP_N : SEARCH_MAX_PER_FILTER;
      int found = 0, nNew = 0;
      for (i = 0; i < nCand && found < cap; i++) {
        CatItem it;
        int idx;
        if (used[i]) continue;
        if (r >= 0 && strcmp(cand[i].kind, kinds[r])) continue;
        if (!disc_search_target_item(cand[i].target, cand[i].index, &it)) continue;
        used[i] = 1;
        if (pickRow < 0 && pickedNorm[0] && isPicked(&cand[i])) {
          pickRow = nFilter;
          pickCol = found;
        }
        // Already in the catalogue? Reuse the index instead of duplicating the card.
        idx = it.imdb[0] ? cat_index_by_imdb(it.imdb) : -1;
        if (idx >= 0) {
          for (j = 0; j < found; j++) if (filter[nFilter].items[j] == idx) break;
          if (j == found) filter[nFilter].items[found++] = idx;
        } else {
          new[nNew] = it;
          posNew[nNew] = found++;   // reserve the place; the index comes later
          nNew++;
        }
      }
      if (nNew > 0) {
        int entered = cat_append_batch(new, nNew, idxNew);
        for (i = 0; i < nNew; i++)
          filter[nFilter].items[posNew[i]] = (i < entered) ? idxNew[i] : -1;
        // Whatever did not fit (catalogue at its ceiling) becomes -1 and is
        // COMPACTED out. Just lowering the count would leave holes in the MIDDLE
        // of the row, and the hole's card would point at the wrong item.
        if (entered < nNew) {
          int w = 0;
          for (i = 0; i < found; i++)
            if (filter[nFilter].items[i] >= 0) filter[nFilter].items[w++] = filter[nFilter].items[i];
          found = w;
          if (pickRow == nFilter && pickCol >= found) pickCol = found > 0 ? found - 1 : 0;
        }
      }
      if (found <= 0) continue;
      if (r < 0) snprintf(filter[nFilter].title, sizeof filter[nFilter].title, "Top results");
      else kindTitle(kinds[r], filter[nFilter].title, sizeof filter[nFilter].title);
      // A pooled row has no single addon and no single catalogue behind it, so
      // no "from …" line and no See All: there is nothing that button could open
      // that is not already the row.
      filter[nFilter].origin[0] = 0;
      filter[nFilter].base[0] = filter[nFilter].catId[0] = filter[nFilter].term[0] = 0;
      snprintf(filter[nFilter].kind, sizeof filter[nFilter].kind, "%s", r < 0 ? "" : kinds[r]);
      filter[nFilter].n = found;
      filter[nFilter].seeAll = 0;
      nFilter++;
    } }

  int cols[SEARCH_MAX_ROWS];
  for (int i = 0; i < nFilter; i++) cols[i] = filter[i].n + filter[i].seeAll;
  focus_start(&focusRes, nFilter > 0 ? nFilter : 1, nFilter > 0 ? cols : (int[]){ 1 });
  if (previous >= 0) {
    int found = 0;
    for (int r = 0; r < nFilter && !found; r++)
      for (int c = 0; c < filter[r].n; c++)
        if (filter[r].items[c] == previous) {
          focusRes.row = r; focusRes.column = c;
          focusRes.columnRemembered[r] = c;
          found = 1; break;
        }
  }
  rowsRevision = cat_revision();
  // After focus_start, which would otherwise reset the card it picks.
  arrivalFocus();
  if (nFilter == 0 && panel == PANEL_RES) toHeader();
  memset(animRes, 0, sizeof animRes);
  if (!sameQuery) {
    memset(scrollX, 0, sizeof scrollX);
    memset(velX, 0, sizeof velX);
    scrollY = scrollTarget = velY = 0.0f;
  }
}

// --- Keys --------------------------------------------------------------------
static void applyKey(void) {
  if (focusKb.row < SEARCH_KB_ROWS - 1) {
    int k = focusKb.row * SEARCH_KB_COLS + focusKb.column;
    if (nQuery + 1 < SEARCH_MAX_QUERY) query[nQuery++] = KEYS[k];
  } else if (focusKb.column == 0) {
    // a space at the start does not go in: it does not change the filter and only
    // accumulates rubbish in the field
    if (nQuery > 0 && nQuery + 1 < SEARCH_MAX_QUERY) query[nQuery++] = ' ';
  } else if (focusKb.column == 1) {
    if (nQuery > 0) nQuery--;
  } else {
    nQuery = 0;
  }
  query[nQuery] = 0;
  refilter();
}

static GfxRect rectKey(int row, int column) {
  GfxRect r;
  r.y = NV_SEARCH_BODY_Y + row * (SEARCH_KEY_W + SEARCH_KEY_GAP);
  r.h = SEARCH_KEY_W;
  if (row < SEARCH_KB_ROWS - 1) {
    r.x = NV_SEARCH_X + column * SEARCH_KB_STEP;
    r.w = SEARCH_KEY_W;
  } else {
    r.w = (SEARCH_KB_W - 2 * SEARCH_KEY_GAP) / 3;
    r.x = NV_SEARCH_X + column * (r.w + SEARCH_KEY_GAP);
  }
  return r;
}

// --- The chips ---------------------------------------------------------------
// `display: flex; flex-wrap: wrap; gap: 24px` on a block as wide as the content.
// Laid out once per frame into chipRect, and the focus grid is rebuilt from the
// SAME pass — a chip the eye sees on the second line and the focus thinks is on
// the first is the defect this avoids.
static void layoutChips(void) {
  float x0 = contentX();
  float wide = NV_SEARCH_RIGHT - x0;
  float y = NV_SEARCH_BODY_Y + NV_LD_SRCH_NAME + NV_SEARCH_HIST_GAP;
  float x = x0;
  int i, row = 0, column = 0;
  chipRows = 0;
  for (i = 0; i < SEARCH_HIST_ROWS; i++) chipCols[i] = 0;
  for (i = 0; i < nHist; i++) {
    TxtLine l = txt_line(TXT_CALLOUT, hist[i], 255, 255, 255, 255);
    float w = NV_SEARCH_CHIP_PADX * 2 + NV_SEARCH_CHIP_BORDER * 2 +
              NV_SEARCH_CHIP_ICON + NV_SEARCH_CHIP_ICOGAP + (float)l.w;
    if (column > 0 && x + w > x0 + wide) {
      if (row + 1 >= SEARCH_HIST_ROWS) break;
      row++; column = 0;
      x = x0;
      y += NV_SEARCH_CHIP_H + NV_SEARCH_CHIP_GAP;
    }
    chipRect[i].x = x; chipRect[i].y = y;
    chipRect[i].w = w; chipRect[i].h = NV_SEARCH_CHIP_H;
    chipRow[i] = row; chipColumn[i] = column;
    chipCols[row] = ++column;
    x += w + NV_SEARCH_CHIP_GAP;
    chipRows = row + 1;
  }
}

static int chipAt(int row, int column) {
  int i;
  for (i = 0; i < nHist; i++)
    if (chipRow[i] == row && chipColumn[i] == column) return i;
  return -1;
}

// The chips are the empty state, so they only exist while there is nothing else
// in their place.
static int histShown(void) { return nHist > 0 && nFilter == 0 && nQuery < 2; }

// The dropdown is up while the owner is TYPING: a term of two or more that has
// not been entered yet, with the focus on the field, the fallback grid or the
// dropdown itself. Entering the term, or going down to the rows, puts it away.
static int suggShown(void) {
  return nSugg > 0 && nQuery >= 2 && strcmp(query, submitted) &&
         (panel == PANEL_FIELD || panel == PANEL_KEYS || panel == PANEL_SUGG);
}

// The term waiting for the field to rest goes out now.
static void fetchNow(void) {
  if (!pendingTerm[0]) return;
  disc_fetch(pendingTerm);
  snprintf(fetched, sizeof fetched, "%s", pendingTerm);
  pendingTerm[0] = 0;
}

// ENTER on the field: the term joins the history and the focus moves to the
// results, which is what runSearchFromInput does on the web with
// `autoFocusResults: true`. When the results are not in yet — the term was only
// just sent — the focus follows them down when they land (focusOnArrival).
static void submit(void) {
  ime_close();
  historyAdd(query);
  snprintf(submitted, sizeof submitted, "%s", query);
  refilter();
  if (pendingTerm[0]) { fetchNow(); refilter(); }
  if (panel == PANEL_SUGG) toHeader();
  // A picked suggestion waits for ITS card, or for the word that it is not
  // there: the rows on screen at this moment are the narrowed old answer.
  if (pickedNorm[0] && nQuery >= 2) focusOnArrival = 1;
  else if (nFilter > 0) panel = PANEL_RES;
  else if (nQuery >= 2) focusOnArrival = 1;
}

// --- Not in the catalogues ---------------------------------------------------
// The search for a picked suggestion ended without its card, or a search ended
// with nothing at all. The screen says so, above the rows, and offers to ask
// Cinemeta too — the one catalogue outside the owner's addons the app knows,
// and the one whose ids every stream addon understands.
static int searchPending(void);
static int pickActive(void) {
  char target[SEARCH_MAX_QUERY * 2];
  if (!pickedNorm[0]) return 0;
  normalize(query, target, sizeof target);
  return !strcmp(target, pickedNorm);   // typing on from the pick ends it
}
static int noticeShown(void) {
  if (nQuery < 2 || searchPending() || histShown()) return 0;
  if (pickActive()) return pickRow < 0;
  return nFilter == 0 && disc_search_more_available();
}
static int moreShown(void) { return noticeShown() && disc_search_more_available(); }
#define SEARCH_NOTICE_BTN_H 64.0f
#define SEARCH_NOTICE_GAP   20.0f
// Room the notice takes above the rows.
static float noticeH(void) {
  return noticeShown() ? NV_LEGACY_ROW_HEAD_H + SEARCH_NOTICE_GAP + SEARCH_NOTICE_BTN_H + 56.0f : 0.0f;
}
static void searchMore(void) {
  disc_search_more();
  toHeader();
  focusOnArrival = 1;
}

static void applyHistory(int i) {
  if (i < 0 || i >= nHist) return;
  pickedKind[0] = pickedNorm[0] = pickedId[0] = pickedTitle[0] = 0;
  snprintf(query, sizeof query, "%s", hist[i]);
  nQuery = (int)strlen(query);
  toHeader();
  submit();
}

// A SUGGESTION FILLS THE FIELD and runs the search; it does not open the title.
// Names are ambiguous — The Office is two series — and the rows show the poster
// and the year that tell them apart. Cut at a whole UTF-8 character if the name
// is longer than the field holds.
static void applySuggestion(int i) {
  int n;
  if (i < 0 || i >= nSugg) return;
  n = (int)strlen(sugg[i].title);
  if (n > SEARCH_MAX_QUERY - 1) {
    n = SEARCH_MAX_QUERY - 1;
    while (n > 0 && ((unsigned char)sugg[i].title[n] & 0xC0) == 0x80) n--;
  }
  memcpy(query, sugg[i].title, (size_t)n);
  snprintf(pickedKind, sizeof pickedKind, "%s", sugg[i].kind);
  snprintf(pickedId, sizeof pickedId, "%s", sugg[i].id);
  snprintf(pickedTitle, sizeof pickedTitle, "%s", sugg[i].title);
  pickedYear = sugg[i].year;
  normalize(sugg[i].title, pickedNorm, sizeof pickedNorm);
  query[n] = 0;
  nQuery = n;
  toHeader();
  submit();
}

// --- Life cycle --------------------------------------------------------------
// ARRIVING IS TYPING. The screen opens on the field with the keyboard already
// up, as the web app's does, instead of waiting for an OK on a field that is
// already focused. Where the platform has no keyboard (ime_usable) toHeader puts
// the focus on the on-screen grid instead and nothing is raised.
static void raiseField(void) {
  toHeader();
  if (panel == PANEL_FIELD) ime_open(rectField());
}

int search_start(void) {
  focus_start(&focusKb, SEARCH_KB_ROWS, KB_COLUMNS);
  toHeader();
  wantsExit = 0; request = -1; requestDiscover = 0; requestMenu = 0;
  nQuery = 0; query[0] = 0;
  queryFiltered[0] = 0;
  submitted[0] = 0;
  pendingTerm[0] = 0;
  focusOnArrival = 0;
  nSugg = 0; suggIdx = 0;
  memset(animSugg, 0, sizeof animSugg);
  scrollY = scrollTarget = 0.0f;
  hasItemFocus = 0;
  animField = 0.0f;
  animDiscover = 0.0f;
  animClear = 0.0f;
  headCol = 0;
  memset(animKey, 0, sizeof animKey);
  memset(animRes, 0, sizeof animRes);
  memset(animChip, 0, sizeof animChip);
  memset(scrollX, 0, sizeof scrollX);
  memset(velX, 0, sizeof velX);
  velY = 0.0f;
  historyLoad();
  { int one = 1; focus_start(&focusHist, 1, &one); }
  refilter();
  raiseField();
  return 1;
}

void search_resume(void) {
  wantsExit = 0; request = -1; requestDiscover = 0; requestMenu = 0;
  hasItemFocus = 0;
  // A keyboard left up by the last visit is not the viewer's: text input is
  // global to the window (ime.h), and it would eat the D-pad on the way in. A
  // fresh one comes up below, pointed at this visit's field.
  ime_close();
  historyLoad();
  // What was left on screen was a search already made, not one being typed: the
  // dropdown stays away until the field changes.
  snprintf(submitted, sizeof submitted, "%s", query);
  focusOnArrival = 0;
  // The results hold CATALOGUE INDICES, and a rebuild while the screen was away
  // moves them. Filtering the same query again keeps the focused title (refilter
  // looks for it) and points every card at the right one.
  refilter();
  raiseField();
}

void search_shutdown(void) {
  hasItemFocus = 0;
  // The keyboard must not outlive the screen. See ime.h: text input is global to
  // the window, and left on, the home's D-pad presses can arrive twice.
  ime_close();
}

int  search_wants_exit(void) { return wantsExit; }
int  search_requested_menu(void) { int v = requestMenu; requestMenu = 0; return v; }

int search_requested_discover(void) {
  int v = requestDiscover; requestDiscover = 0; return v;
}

int search_requested_open(int *indexCatalog) {
  if (request < 0) return 0;
  if (indexCatalog) *indexCatalog = request;
  request = -1;
  return 1;
}

int search_item_focused(HomeItem *out) {
  if (!hasItemFocus || !out) return 0;
  *out = itemFocus;
  return 1;
}

// Everything Back has to undo before it is allowed to close the screen. The
// order is the reverse of the moves that got here, which is the only order that
// does not lose the typed text without being asked to.
static void goBack(void) {
  if (ime_is_open())          { ime_close(); return; }
  if (panel == PANEL_RES)     { toHeader(); return; }
  if (panel == PANEL_HIST)    { toHeader(); return; }
  if (panel == PANEL_SUGG)    { toHeader(); return; }
  if (panel == PANEL_MORE)    { toHeader(); return; }
  wantsExit = 1;
}

// The cross. The focus goes back to the field because the cross is gone the
// moment the query is empty; a system keyboard that is up stays up, so the
// owner can type the next term straight away.
static void clearQuery(void) {
  nQuery = 0;
  query[0] = 0;
  headCol = 0;
  refilter();
}

// --- THE MAGIC REMOTE'S POINTER -------------------------------------------
// Each setter does what the keys that reach the same place do; the click that
// follows is the remote's OK. While the TV's own keyboard is up for the field,
// it owns the pointer and nothing here moves.
static void pointHead(int col, int unused) {
  (void)unused;
  if (ime_is_open() || !ime_usable()) return;
  panel = PANEL_FIELD; headCol = col;
}
// The cross's click clears directly instead of sending OK: with the keyboard up,
// an OK on the field means submit, and the click has to mean clear either way.
static void clickClear(int unused1, int unused2) {
  (void)unused1; (void)unused2;
  if (nQuery) clearQuery();
}
static void pointKey(int row, int col) {
  if (ime_is_open()) return;
  if (focusKb.row != row) focusKb.columnRemembered[focusKb.row] = focusKb.column;
  panel = PANEL_KEYS; focusKb.row = row; focusKb.column = col;
}
static void pointChip(int i, int unused) {
  (void)unused;
  if (ime_is_open() || i < 0 || i >= nHist) return;
  panel = PANEL_HIST; focusHist.row = chipRow[i]; focusHist.column = chipColumn[i];
}
// The dropdown answers the pointer even with the TV's keyboard up — it is the
// one way to pick a suggestion without lowering the keyboard first, since the
// keyboard owns the D-pad. The focus only moves once the keyboard is down; the
// hover is drawn either way (pointer_over).
static void pointMore(int unused1, int unused2) {
  (void)unused1; (void)unused2;
  if (ime_is_open()) return;
  panel = PANEL_MORE;
}
static void clickMore(int unused1, int unused2) { (void)unused1; (void)unused2; searchMore(); }

static void pointSugg(int i, int unused) {
  (void)unused;
  if (ime_is_open() || i < 0 || i >= nSugg) return;
  panel = PANEL_SUGG; suggIdx = i;
}
static void clickSugg(int i, int unused) { (void)unused; applySuggestion(i); }
static void pointRes(int r, int c) {
  if (ime_is_open() || r < 0 || r >= nFilter) return;
  if (focusRes.row != r) focusRes.columnRemembered[focusRes.row] = focusRes.column;
  panel = PANEL_RES; focusRes.row = r; focusRes.column = c;
  resKeep = 1;
  follow = 0;
}
// A page of a results row at a time: the row's goal moves by as many whole cards
// as fit, and the focus goes to the card nearest the arrow that was clicked.
static void pageRes(int r, int dir) {
  float util = NV_SCREEN_W - (contentX() + NV_SEARCH_TRACK_X);
  int nCols, per, c;
  float end, goal;
  if (ime_is_open() || r < 0 || r >= nFilter) return;
  nCols = filter[r].n + (filter[r].seeAll ? 1 : 0);
  per = (int)(util / NV_SEARCH_CARD_STEP);
  if (per < 1) per = 1;
  end = (nCols - 1) * NV_SEARCH_CARD_STEP + NV_SEARCH_CARD_W - util;
  if (end < 0) end = 0;
  goal = goalX[r] + dir * per * NV_SEARCH_CARD_STEP;
  if (goal > end) goal = end;
  if (goal < 0) goal = 0;
  goalX[r] = goal;
  c = dir > 0 ? (int)floorf((goal + util - NV_SEARCH_CARD_W) / NV_SEARCH_CARD_STEP + 0.01f)
              : (int)ceilf(goal / NV_SEARCH_CARD_STEP - 0.01f);
  if (c > nCols - 1) c = nCols - 1;
  if (c < 0) c = 0;
  pointRes(r, c);
}
static void pageResLeft(int r, int unused)  { (void)unused; pageRes(r, -1); }
static void pageResRight(int r, int unused) { (void)unused; pageRes(r, +1); }

void search_event(const SDL_Event *e) {
  if (e->type == SDL_QUIT) { wantsExit = 1; return; }
  // Any key or typing is the owner taking the focus back; a submit below sets
  // it again.
  if (e->type == SDL_KEYDOWN || e->type == SDL_TEXTINPUT) focusOnArrival = 0;

  // THE TV'S KEYBOARD TYPES HERE. SDL_TEXTINPUT arrives whenever text input is
  // on, whatever raised it, and it is the ONLY path by which an accented or
  // non-Latin character can reach the query — SDL_KEYDOWN carries a keycode,
  // not a character. It is taken before the key handling below so a backspace
  // from the system keyboard deletes a CHARACTER and not a byte.
  if (ime_is_open() && ime_edit(e, query, &nQuery, SEARCH_MAX_QUERY)) {
    refilter();
    return;
  }

  // OK on a chip only ARMS: a release before NV_HOLD_MS is the tap that runs
  // the search, a hold opens the chip's menu (search_update).
  { int tap = 0;
    if (hold_event(&chipHold, e, panel == PANEL_HIST && histShown() && !ime_is_open(), &tap)) {
      if (tap && panel == PANEL_HIST) applyHistory(chipAt(focusHist.row, focusHist.column));
      return;
    } }

  if (e->type != SDL_KEYDOWN) return;
  SDL_Keycode k = e->key.keysym.sym;
  if (k == SDLK_UP || k == SDLK_DOWN || k == SDLK_LEFT || k == SDLK_RIGHT) follow = 1;

  if (k == SDLK_AC_BACK || k == SDLK_ESCAPE) { goBack(); return; }

  // An arrow that REACHES the app with the keyboard asked for but not on screen
  // means the system keyboard is no longer holding the D-pad. Lower it here and
  // let the arrow do what it does on the field — down to the results, right to
  // the compass, left to the menu — instead of swallowing it until Back.
  if (ime_is_open() && !ime_shown() &&
      (k == SDLK_UP || k == SDLK_DOWN || k == SDLK_LEFT || k == SDLK_RIGHT)) {
    printf("[search] arrow with the keyboard down: leaving the field\n");
    ime_close();
  }

  if (panel == PANEL_FIELD) {
    switch (k) {
      case SDLK_RETURN: case SDLK_KP_ENTER:
        // OK on a field that is not yet taking text RAISES the keyboard; OK
        // again, with it up, is the submit. Two meanings for one key, and they
        // cannot be confused because only one of the two states is ever current.
        if (headCol == HEAD_CLEAR) clearQuery();
        else if (headCol == 1) {
          // The keyboard must come DOWN before another screen takes over, or it
          // stays up over a grid that has no field in it. See ime.h.
          ime_close();
          requestDiscover = 1;
        }
        else if (!ime_is_open()) ime_open(rectField());
        else                     { pickedKind[0] = pickedNorm[0] = pickedId[0] = pickedTitle[0] = 0; submit(); }
        break;
      case SDLK_BACKSPACE:
        // Reachable only with the keyboard DOWN — with it up, ime_edit above has
        // already taken it.
        if (headCol != 1 && nQuery > 0) {
          ime_edit(e, query, &nQuery, SEARCH_MAX_QUERY); refilter();
          if (!nQuery) headCol = 0;
        }
        break;
      case SDLK_CLEAR:
        // The keyboard's "clear all" arriving after it went down on its own.
        if (headCol != 1 && nQuery > 0) clearQuery();
        break;
      // On screen the order is field, cross, Discover — the cross only while
      // there is something to clear.
      case SDLK_RIGHT:
        if (!ime_is_open())
          headCol = (headCol == 0 && nQuery) ? HEAD_CLEAR : hasDiscover() ? 1 : headCol;
        break;
      case SDLK_LEFT:
        // From the field itself LEFT is the edge of the screen: the side menu.
        if (!ime_is_open()) {
          if (headCol == 0) requestMenu = 1;
          headCol = (headCol == 1 && nQuery) ? HEAD_CLEAR : 0;
        }
        break;
      case SDLK_DOWN:
        if (ime_is_open()) break;          // the keyboard owns the D-pad
        if (suggShown())      { panel = PANEL_SUGG; suggIdx = 0; }
        else if (moreShown()) panel = PANEL_MORE;
        else if (nFilter > 0) panel = PANEL_RES;
        else if (histShown()) { panel = PANEL_HIST; focusHist.row = focusHist.column = 0; }
        break;
      default: break;
    }
    return;
  }

  if (panel == PANEL_KEYS) {
    if (k == SDLK_BACKSPACE) {
      if (nQuery > 0) { query[--nQuery] = 0; refilter(); }
      return;
    }
    // A REAL KEYBOARD, on the Mac preview and on anything the owner plugs in.
    // It is not the fallback's reason for existing, but refusing it here would
    // make the preview unusable for the one screen that takes text.
    if (!(e->key.keysym.mod & (KMOD_CTRL | KMOD_ALT | KMOD_GUI)) &&
        ((k >= SDLK_a && k <= SDLK_z) || (k >= SDLK_0 && k <= SDLK_9) || k == SDLK_SPACE)) {
      if (nQuery + 1 < SEARCH_MAX_QUERY && (k != SDLK_SPACE || nQuery)) {
        query[nQuery++] = (char)k; query[nQuery] = 0; refilter();
      }
      return;
    }
    switch (k) {
      case SDLK_LEFT:
        if (focusKb.column == 0) requestMenu = 1;
        else focus_move_grid(&focusKb, -1, 0);
        break;
      case SDLK_RIGHT:
        // Going past the keyboard's LAST column enters whatever is to the right.
        // It is the only bridge out of the grid, and that is why it must not fail
        // silently: with nothing over there, the focus stays where it is.
        if (focusKb.column >= KB_COLUMNS[focusKb.row] - 1) {
          if (suggShown())      { panel = PANEL_SUGG; suggIdx = 0; }
          else if (moreShown()) panel = PANEL_MORE;
          else if (nFilter > 0) panel = PANEL_RES;
          else if (histShown()) { panel = PANEL_HIST; focusHist.row = focusHist.column = 0; }
        } else focus_move_grid(&focusKb, 1, 0);
        break;
      // A GRID, not rows: see focus_move_grid. This is where "it jumps to a
      // random letter" came from — the per-row column memory sent the cursor to
      // wherever it had last been in the destination row instead of keeping the
      // column it was standing in.
      case SDLK_UP:     focus_move_grid(&focusKb, 0, -1); break;
      case SDLK_DOWN:   focus_move_grid(&focusKb, 0,  1); break;
      case SDLK_RETURN: case SDLK_KP_ENTER: applyKey(); break;
      default: break;
    }
    return;
  }

  if (panel == PANEL_SUGG) {
    switch (k) {
      case SDLK_UP:
        if (suggIdx == 0) toHeader(); else suggIdx--;
        break;
      case SDLK_DOWN:
        // Off the bottom of the list is the rows, and the list goes away.
        if (suggIdx < nSugg - 1) suggIdx++;
        else if (moreShown()) panel = PANEL_MORE;
        else if (nFilter > 0) panel = PANEL_RES;
        break;
      case SDLK_LEFT:
        if (!ime_usable()) panel = PANEL_KEYS;
        break;
      case SDLK_RETURN: case SDLK_KP_ENTER: applySuggestion(suggIdx); break;
      case SDLK_BACKSPACE: goBack(); break;
      default: break;
    }
    return;
  }

  if (panel == PANEL_MORE) {
    switch (k) {
      case SDLK_UP: toHeader(); break;
      case SDLK_DOWN:
        if (nFilter > 0) { panel = PANEL_RES; focusRes.row = 0; }
        break;
      case SDLK_LEFT:
        if (!ime_usable()) panel = PANEL_KEYS;
        break;
      case SDLK_RETURN: case SDLK_KP_ENTER: searchMore(); break;
      case SDLK_BACKSPACE: goBack(); break;
      default: break;
    }
    return;
  }

  if (panel == PANEL_HIST) {
    switch (k) {
      case SDLK_LEFT:
        if (focusHist.column == 0) {
          if (ime_usable()) requestMenu = 1; else panel = PANEL_KEYS;
        }
        else focus_move_grid(&focusHist, -1, 0);
        break;
      case SDLK_RIGHT: focus_move_grid(&focusHist, 1, 0); break;
      case SDLK_UP:
        if (focusHist.row == 0) toHeader();
        else focus_move_grid(&focusHist, 0, -1);
        break;
      case SDLK_DOWN:  focus_move_grid(&focusHist, 0, 1); break;
      case SDLK_BACKSPACE: goBack(); break;
      default: break;
    }
    return;
  }

  if (k == SDLK_LEFT || k == SDLK_RIGHT || k == SDLK_UP || k == SDLK_DOWN) resKeep = 1;
  switch (k) {
    case SDLK_LEFT:
      // Going back from the results' first column returns the focus to whatever
      // is on the left — the grid, or nothing but the field above.
      if (focusRes.column == 0) toHeader();
      else focus_move(&focusRes, -1, 0);
      break;
    case SDLK_RIGHT:
      // `fastHorizontalNavigationEnabled`: the web app jumps three at a time
      // within the row when the preference is on. In a row of 12 cards, 4 presses
      // instead of 12 to reach the end.
      focus_move(&focusRes, 1, 0);
      if (settings_navigation_horizontal_fast()) {
        focus_move(&focusRes, 1, 0);
        focus_move(&focusRes, 1, 0);
      }
      break;
    case SDLK_UP:
      // Off the top of the first row is the field, exactly as the web app's
      // focus engine leaves the track upwards into the header.
      if (focusRes.row == 0) { if (moreShown()) panel = PANEL_MORE; else toHeader(); }
      else focus_move(&focusRes, 0, -1);
      break;
    case SDLK_DOWN: focus_move(&focusRes, 0,  1); break;
    case SDLK_BACKSPACE: goBack(); break;
    case SDLK_RETURN: case SDLK_KP_ENTER:
      if (focusRes.row < nFilter) {
        int c = focusRes.column;
        if (c < filter[focusRes.row].n) request = filter[focusRes.row].items[c];
        else if (filter[focusRes.row].seeAll)
          seeall_search(filter[focusRes.row].base, filter[focusRes.row].kind,
                        filter[focusRes.row].catId, filter[focusRes.row].title,
                        filter[focusRes.row].term);
      }
      break;
    default: break;
  }
}

void search_update(float dt, Uint32 now) {
  (void)now;
  ime_pump();
  // ime_pump may have just given up on a keyboard that never came (see ime.c).
  // The field then has nothing behind it, so the focus has to move somewhere it
  // can still type — otherwise the owner is left on a dead control.
  if (panel == PANEL_FIELD && !ime_usable()) panel = PANEL_KEYS;

  // THE NETWORK RESULT ARRIVES AFTER THE KEYPRESS. refilter() only runs when the
  // owner types, so without this Cinemeta's answer arrived, sat there and NEVER
  // appeared — the screen went on showing the local filter from the moment the
  // last letter was pressed. Here the current term's count is watched per frame,
  // and a change rebuilds the list exactly once.
  // The addons' search catalogues arrived (or changed) after the term went out:
  // it went to fewer of them than there are now, so it goes out again.
  { static int lastTargets = -1;
    int g = disc_search_targets_generation();
    if (g != lastTargets) {
      if (lastTargets >= 0 && fetched[0] && !pendingTerm[0]) {
        snprintf(pendingTerm, sizeof pendingTerm, "%s", fetched);
        fetched[0] = 0;
        typedAt = SDL_GetTicks() - SEARCH_DEBOUNCE_MS;
      }
      lastTargets = g;
    } }
  if (pendingTerm[0] && SDL_GetTicks() - typedAt >= SEARCH_DEBOUNCE_MS) {
    fetchNow();
    refilter();
  }
  { char target[SEARCH_MAX_QUERY * 2];
    static int lastRemote = -1;
    normalize(query, target, sizeof target);
    if ((int)strlen(target) >= 2 && fetched[0]) {
      // IMDb's answer counts as a change too: it is what the dropdown lists.
      int n = disc_search_n(fetched) + 1000 * (disc_imdb_suggest_n(fetched) + 1);
      if (n != lastRemote) { lastRemote = n; refilter(); }
    } else {
      lastRemote = -1;
    } }
  // THE HOME REBUILT UNDER THE SCREEN. The rows hold catalogue INDICES, and a
  // row that discovery inserted or replaced moves them: the cards came to show
  // whatever now sat at those slots — a film in the Series row of a search for
  // something else entirely. Rebuilding finds every title again by its id.
  { static int lastRevision = -1;
    int rv = cat_revision();
    if (rv != lastRevision) { lastRevision = rv; if (nQuery >= 2) refilter(); } }
  arrivalFocus();
  // The search ENDED with nothing new: no count changed, so nothing above
  // rebuilt, and rows held through the gap (refilter) would stay up for a term
  // that found nothing.
  { static int wasSearching = 0;
    int busy = disc_searching();
    if (wasSearching && !busy) refilter();
    wasSearching = busy; }
  // The list can empty under the focus (the term changed and nothing matched).
  if (panel == PANEL_SUGG && !suggShown()) toHeader();
  if (panel == PANEL_MORE && !moreShown()) { if (nFilter > 0) panel = PANEL_RES; else toHeader(); }
  { float want = panel == PANEL_MORE ? 1.0f : 0.0f;
    animMore = anim_spring(animMore, want, dt, want > animMore ? NV_SPRING_FOCUS : NV_SPRING_BLUR); }
  for (int i = 0; i < SEARCH_SUGG_MAX; i++) {
    float target = (i < nSugg && suggShown() &&
                    ((panel == PANEL_SUGG && suggIdx == i) ||
                     (pointer_active() && pointer_over(pointSugg, i, 0))))
                 ? 1.0f : 0.0f;
    animSugg[i] = anim_spring(animSugg[i], target, dt,
                              target > animSugg[i] ? NV_SPRING_FOCUS : NV_SPRING_BLUR);
  }

  // The cross can vanish under the focus — the keyboard's own delete emptied the
  // query — and the focus must not stay on something that is not drawn.
  if (headCol == HEAD_CLEAR && !nQuery) headCol = 0;
  if (headCol == 1 && !hasDiscover()) headCol = 0;

  { float wantField = (panel == PANEL_FIELD && headCol == 0) ? 1.0f : 0.0f;
    float wantVoice  = (panel == PANEL_FIELD && headCol == 1) ? 1.0f : 0.0f;
    // The pointer lights the cross even while the keyboard is up. The focus
    // cannot move then (pointHead refuses, the keyboard owns the field), but the
    // click still clears, so the owner has to see what they are about to hit.
    float wantClear  = ((panel == PANEL_FIELD && headCol == HEAD_CLEAR) ||
                        (nQuery && pointer_over(pointHead, HEAD_CLEAR, 0))) ? 1.0f : 0.0f;
    animClear = anim_spring(animClear, wantClear, dt,
                            wantClear > animClear ? NV_SPRING_FOCUS : NV_SPRING_BLUR);
    animField = anim_spring(animField, wantField, dt,
                            wantField > animField ? NV_SPRING_FOCUS : NV_SPRING_BLUR);
    animDiscover = anim_spring(animDiscover, wantVoice, dt,
                            wantVoice > animDiscover ? NV_SPRING_FOCUS : NV_SPRING_BLUR); }
  for (int f = 0; f < SEARCH_KB_ROWS; f++)
    for (int c = 0; c < KB_COLUMNS[f]; c++) {
      float target = (panel == PANEL_KEYS && focus_index(&focusKb, f, c)) ? 1.0f : 0.0f;
      animKey[f][c] = anim_spring(animKey[f][c], target, dt,
                                  target > animKey[f][c] ? NV_SPRING_FOCUS : NV_SPRING_BLUR);
    }
  hold_animate(&chipHold, dt, now);
  if (hold_fired(&chipHold, now)) {
    int i = chipAt(focusHist.row, focusHist.column);
    if (i >= 0 && i < nHist) {
      CtxOption o[2] = {
        { "Remove from recent searches", "ctx_x", NULL, CHIP_MENU_REMOVE },
        { "Clear all recent searches",   "ctx_minus", NULL, CHIP_MENU_CLEAR },
      };
      menuChip = i;
      ctx_set_anchor(chipRect[i], chipRect[i].h * 0.5f);
      ctx_open_custom(hist[i], "Recent search", o, nHist > 1 ? 2 : 1);
      // The release goes to the menu, which swallows it itself: left armed
      // here, the NEXT release anywhere on the screen would be eaten.
      chipHold.fired = 0;
    }
  }
  { int id = ctx_requested_custom();
    if (id == CHIP_MENU_REMOVE) historyRemove(menuChip);
    else if (id == CHIP_MENU_CLEAR) historyClear();
    if (id >= 0 || !ctx_is_open()) menuChip = -1;
    if (id >= 0 && panel == PANEL_HIST && !histShown()) toHeader(); }
  for (int i = 0; i < nHist; i++) {
    float target = (panel == PANEL_HIST && chipRow[i] == focusHist.row &&
                    chipColumn[i] == focusHist.column) ? 1.0f : 0.0f;
    animChip[i] = anim_spring(animChip[i], target, dt,
                              target > animChip[i] ? NV_SPRING_FOCUS : NV_SPRING_BLUR);
  }
  for (int r = 0; r < SEARCH_MAX_ROWS; r++)
    for (int c = 0; c < SEARCH_MAX_PER_FILTER + 1; c++) {
      float target = (panel == PANEL_RES && focus_index(&focusRes, r, c)) ? 1.0f : 0.0f;
      animRes[r][c] = anim_spring(animRes[r][c], target, dt,
                                target > animRes[r][c] ? NV_SPRING_FOCUS : NV_SPRING_BLUR);
    }

  // The focus grid for the chips is rebuilt from the LAST laid-out frame: the
  // wrap depends on the measured width of each term, which only the drawing
  // knows. One frame of lag on a list that changes when the owner presses ENTER
  // is not observable; measuring the text twice per frame would be.
  if (chipRows > 0) {
    int saveRow = focusHist.row, saveColumn = focusHist.column;
    focus_start(&focusHist, chipRows, chipCols);
    focusHist.row = saveRow < chipRows ? saveRow : chipRows - 1;
    focusHist.column = saveColumn < chipCols[focusHist.row]
                     ? saveColumn : chipCols[focusHist.row] - 1;
    if (focusHist.column < 0) focusHist.column = 0;
  }

  // Scrolls only as far as needed for the focused row to fit whole in the usable
  // area — scrolling in proportion to the index would hide the first row before
  // the user had got to it.
  float areaH = NV_SCREEN_H - NV_SEARCH_TOP - NV_SEARCH_BODY_Y;
  if (panel == PANEL_MORE) scrollTarget = 0.0f;
  if (panel == PANEL_RES && nFilter > 0) {
    // The first row keeps the notice above it in view.
    float top = focusRes.row == 0 ? 0.0f : noticeH() + focusRes.row * NV_SEARCH_ROW_STEP;
    float base = top + NV_SEARCH_ROW_RAIL + NV_SEARCH_CARD_H;
    // The focused row's TOP goes to the top, as on the home. Scrolling only as
    // far as the row needed to fit left the row above it half on screen, its
    // names sliced through by the header's edge.
    (void)base;
    if (follow) scrollTarget = top;

    // Horizontal scrolling of the focused row, the same rule as the home's.
    int r = focusRes.row;
    // The HOME's rule (home.c, the focused row's scroll): the card stops at the
    // home's right safe margin, with room for its focus growth, rather than flush
    // against the screen's edge.
    float x0 = contentX() + NV_SEARCH_TRACK_X;
    float util = NV_SCREEN_W - x0 - NV_HOME_SAFE_RIGHT;
    float left = focusRes.column * NV_SEARCH_CARD_STEP;
    float dir = left + NV_SEARCH_CARD_W;
    float slack = NV_SEARCH_CARD_W * (NV_SEARCH_CARD_FOCUS - 1.0f) * 0.5f;
    float targetX = scrollX[r];
    if (settings_row_first_slot()) targetX = left;
    else {
      if (dir + slack - targetX > util) targetX = dir + slack - util;
      if (left - targetX < 0.0f) targetX = left;
    }
    // WHILE THE POINTER IS UP the row holds its goal, the home's rule. The
    // wheel's notches arrive as arrows and set `follow` again, which is right
    // for the vertical scroll, but sideways it slid the newly focused row to
    // whatever column it remembered: rolling the wheel up and down threw the
    // rows left and right. Only the remote's own arrows end pointer mode.
    if (!follow || pointer_active()) targetX = goalX[r];
    if (targetX < 0.0f) targetX = 0.0f;
    goalX[r] = targetX;
    scrollX[r] = anim_spring2_reduced(&velX[r], scrollX[r], targetX, dt,
                                      NV_SPRING2_SCROLL, settings_animations_reduced());
  } else {
    scrollTarget = 0.0f;
  }
  // Only the focused row's scroll is driven above. The others keep their goal
  // at the scroll they rest on, so paging any of them starts from what is seen.
  for (int r = 0; r < SEARCH_MAX_ROWS; r++)
    if (!(panel == PANEL_RES && r == focusRes.row)) goalX[r] = scrollX[r];
  // THE POINTER RESTING ON THE RESULTS' EDGE scrolls them; the focus stays put.
  { float d = app_screen_in_front() && nFilter > 0 && !ime_is_open()
            ? pointer_edge_scroll(contentX(), NV_SCREEN_W, NV_SEARCH_BODY_Y - 30.0f,
                                  NV_SCREEN_H, dt) : 0.0f;
    if (d != 0.0f) {
      float max = (nFilter - 1) * NV_SEARCH_ROW_STEP + NV_SEARCH_ROW_RAIL
                + NV_SEARCH_CARD_H - areaH;
      if (max < 0.0f) max = 0.0f;
      scrollTarget = anim_clamp(scrollTarget + d, 0.0f, max);
      follow = 0;
    } }
  if (scrollTarget < 0.0f) scrollTarget = 0.0f;
  scrollY = anim_spring2_reduced(&velY, scrollY, scrollTarget, dt,
                                 NV_SPRING2_SCROLL, settings_animations_reduced());
}

// --- Drawing -----------------------------------------------------------------
// "Search", .library-page-title: 48/600 with a 1px letter-spacing. The spacing
// is not decoration — txt_tracking exists because SDL_ttf has none, and without
// it the title sits noticeably tighter than the same string in the web app.
static void drawTitle(void) {
  txt_tracking(TXT_TITLE3, "Search", 255, 255, 255,
               NV_SEARCH_X, NV_SEARCH_TOP, 1.0f, NV_SEARCH_TITLE_LS);
}

// A FILLED PILL WITH A 1px EDGE OF ANOTHER COLOUR, drawn as TWO SHAPES and not
// as a stroke.
//
// WHY, and it is worth the extra rect. A 1px border asked for with
// GFX_RING_INSET is a band one pixel wide, and one pixel is not enough room to
// antialias: the shader's ramp gets clamped to half the band (see the note on
// GFX_RING_INSET in gfx.c) and the result still lands differently on each pixel
// as the contour turns. MEASURED on the C3, on the unfocused voice button —
// 51 along the straight run, 49, 42, then 37 at the 45-degree diagonal, against
// an ideal of 51. A bright hairline that fades out four times around a circle
// is exactly what reads as "pixelated".
//
// Two filled shapes have no such band. The outer one is painted in the edge
// colour, the inner one inset by a pixel in the fill colour, and the "border"
// is simply what is left showing between them. Each shape gets edgeAA's full
// 1.25px ramp against its own neighbour, which is the case that shader is good
// at. It is also what the browser does with `border: 1px solid` — the border is
// a region, not a line.
//
// The cost is one extra rounded rect per control. These are the header's two
// and the See All circle; none of them is large, and the fill-rate note in
// gfx.c is about FULL-screen layers.
static void pillFilled(GfxRect r, float edge, float fill, float a) {
  gfx_color(r, NV_SEARCH_PILL, edge, edge, edge, a);
  { GfxRect in = { r.x + 1.0f, r.y + 1.0f, r.w - 2.0f, r.h - 2.0f };
    gfx_color(in, NV_SEARCH_PILL, fill, fill, fill, a); }
}

// The field. A PILL with the magnifier inside it, the text at 88 from the edge,
// and a cross on the right once there is something to clear.
static void drawField(Uint32 now) {
  GfxRect field = rectField();
  pointer_zone(field.x, field.y, field.w, field.h, pointHead, 0, 0);
  float f = animField;
  (void)0;
  float cx = field.x + NV_SEARCH_ICON_X + NV_SEARCH_ICON * 0.5f;
  float cy = field.y + field.h * 0.5f;
  float tx = field.x + NV_SEARCH_FIELD_PADX;
  float textW = field.w - 2 * NV_SEARCH_FIELD_PADX;

  // #222 body inside a 1px #333 edge. The edge does NOT animate: on focus the
  // 3px inset white band below is drawn over the same outer shape and covers it
  // completely, so there is nothing to cross-fade.
  pillFilled(field, 0.2f, 0.133f, 1.0f);   // --border-color over --card-bg
  // The resting border is 1px #333; focused it becomes white at 10% and an INSET
  // 3px white band takes over as the mark.
  //
  // INSET, and this is the correction the old screen needed. There used to be a
  // gfx_color over `field + 2px` here, and gfx_color FILLS: white at 22% washed
  // out the whole field. The arithmetic matches what was measured on screen:
  // 0.133 x 0.78 + 0.961 x 0.22 = 0.315, that is #505050 in place of the #222222
  // the line above had just painted. The field read as a DISABLED control, and
  // the placeholder almost vanished inside it. The live sheet has since moved to
  // `box-shadow: inset 0 0 0 3px` for the same reason.
  //
  // THREE pixels is wide enough for the ramp, so this one stays a stroke — it
  // measured 246 evenly right around the cap. It is only the 1px case that has
  // to be drawn as two shapes; see pillFilled.
  if (f > 0.01f)
    gfx_rect(field, 0, GFX_RING_INSET, 0, NV_SEARCH_RING / field.h, 0,
             NV_SEARCH_PILL, 1.0f, 1.0f, 1.0f, 0.96f * f);

  // --text-tertiary at rest, --text-secondary focused: the sheet transitions the
  // icon's colour with the field's, so it is part of the same cue and not a
  // separate ornament.
  { float luma = anim_blend(0.502f, 0.702f, f);
    GfxRect ic = { cx - NV_SEARCH_ICON * 0.5f, cy - NV_SEARCH_ICON * 0.5f,
                   NV_SEARCH_ICON, NV_SEARCH_ICON };
    gfx_icon(ic, "search_glass", luma, luma, luma, 1.0f); }

  if (nQuery) {
    // rgb(179), not white: `.search-input-field` takes its colour from
    // --addons-text-secondary, which resolves to --text-secondary. It looks like
    // an oversight in the sheet and is not — the field is a readout of a term,
    // not a heading, and the placeholder one step below it at rgb(128) needs the
    // room underneath.
    TxtLine l = txt_line_trim(TXT_CALLOUT, query, 179, 179, 179, 255,
                              textW - NV_SEARCH_CLEAR - 12.0f);
    txt_draw(l, tx, textCenterY(TXT_CALLOUT, field.y, field.h));
    // The caret hugs the last letter: the line's width already ends past the
    // glyph's own edge, so a pixel is all the air it needs.
    tx += (float)l.w + 1.0f;
    // .search-clear-btn, shown by `.search-input-field.has-value`. Unlike the
    // web (`tabindex="-1"`) it IS focusable: RIGHT from the field lands on it,
    // and the pointer can click it. It sits beside the field, not below it, so
    // it is no extra stop on the way down to the results. Focused it takes the
    // header's own cue: a white disc with the glyph gone dark.
    { GfxRect hit = rectClear();
      float c = animClear;
      float luma = anim_blend(anim_blend(0.502f, 0.702f, f), 0.055f, c);
      GfxRect x = { field.x + field.w - NV_SEARCH_CLEAR_X - NV_SEARCH_CLEAR,
                    cy - NV_SEARCH_CLEAR * 0.5f, NV_SEARCH_CLEAR, NV_SEARCH_CLEAR };
      if (c > 0.01f) gfx_color(hit, NV_SEARCH_PILL, 1.0f, 1.0f, 1.0f, c);
      gfx_icon(x, "search_clear", luma, luma, luma, 1.0f);
      // The label rides above it, the same way Discover's does.
      if (c > 0.01f) {
        TxtLine l = txt_line(TXT_DETWEB_TIP, "Clear", 255, 255, 255, 255);
        txt_draw_alpha(l, hit.x + (hit.w - (float)l.w) * 0.5f,
                       field.y - 16.0f - (float)l.h, 0.92f * c);
      }
      // Registered after the field's zone, so it wins where the two overlap.
      pointer_zone_act(hit.x, hit.y, hit.w, hit.h, pointHead, clickClear, HEAD_CLEAR, 0); }
  } else {
    // The web app's placeholder, verbatim, at --text-tertiary.
    TxtLine l = txt_line(TXT_CALLOUT, "Search movies & series", 128, 128, 128, 255);
    txt_draw(l, tx, textCenterY(TXT_CALLOUT, field.y, field.h));
  }

  // The caret. It blinks only while the field HAS the focus and the system
  // keyboard is up — a caret in a field nothing is typing into is a lie about
  // where the next key will go, and on the fallback layout the next key goes to
  // the grid.
  if (panel == PANEL_FIELD && headCol == 0 && ime_is_open() && (now / 500) % 2 == 0) {
    GfxRect cur = { tx, field.y + 26.0f, 3.0f, field.h - 52.0f };
    gfx_color(cur, 0.0f, 1.0f, 1.0f, 1.0f, 0.85f);
  }
}

// THE DISCOVER BUTTON. `.search-discover-btn`, the compass beside the field: it
// opens the Discover screen, where a catalogue is browsed by hand instead of
// searched by name. See discoverui.h.
//
// IT IS THE ONE OF THE WEB APP'S TWO HEADER BUTTONS THAT THIS PORT CAN CARRY.
// The other is the microphone, and it is gone on purpose. It drives
// window.SpeechRecognition, which LG really does implement — libcbe.so carries
// their own webos_speech_recognition_manager.cc — but every route to it is shut
// to us. MEASURED, from inside this app:
//
//     {"returnValue":false,"errorCode":-1,
//      "errorText":"Not permitted to send to com.webos.service.voiceconductor."}
//
// and the reason is in the hub's own configuration:
//
//     com.webos.service.voiceconductor.groups.json
//       "voiceconductor.operation": [ "oem" ]
//       "voiceconductor.query":     [ "oem" ]
//
// Those groups go to LG's own first-party clients and nowhere else — only
// com.webos.app.buddy, their assistant, holds them. Developer mode does not
// help: its certificate grants ["ares.webos.cli", "public"]. It is the same
// wall recorded in video.h and plane.h for com.webos.service.tv.display.
//
// NOR DOES IT WORK IN NUVIOWEB, which is the obvious objection. That code runs
// inside WebAppMgr, and WebAppMgr is granted twelve LS2 groups, none of them
// voice — it would hit the same refusal. What does work there, and works here
// too, is the SYSTEM microphone: the one on the Magic Remote and on the LG
// keyboard, performed by the IME (trustLevel "oem") and inserted into whatever
// text field has focus. With the keyboard up, this screen's field IS that
// field, and the words arrive as SDL_TEXTINPUT like any other typing. A drawn
// microphone button would have added nothing to that and implied a great deal.
static void drawDiscover(void) {
  GfxRect v = rectDiscover();
  if (!hasDiscover()) return;
  pointer_zone(v.x, v.y, v.w, v.h, pointHead, 1, 0);
  float f = animDiscover;
  float ink = anim_blend(1.0f, 0.055f, f);
  GfxRect ic = { v.x + (v.w - NV_SEARCH_BTN_ICON) * 0.5f,
                 v.y + (v.h - NV_SEARCH_BTN_ICON) * 0.5f,
                 NV_SEARCH_BTN_ICON, NV_SEARCH_BTN_ICON };
  // The same pair of states as the field: #222 with a 1px #333 edge at rest,
  // going to a filled white disc on focus. The edge travels WITH the fill so
  // there is never a stale hairline sitting on top of the white.
  pillFilled(v, anim_blend(0.2f, 1.0f, f), anim_blend(0.133f, 1.0f, f), 1.0f);
  gfx_icon_at(ic, "search_discover", NV_SEARCH_BTN_ICON, ink, ink, ink, 1.0f);
  // `.search-discover-btn::after` — the label rides ABOVE the button, 16 clear
  // of it, and only while it has the focus.
  if (f > 0.01f) {
    TxtLine l = txt_line(TXT_DETWEB_TIP, "Discover", 255, 255, 255, 255);
    txt_draw_alpha(l, v.x + (v.w - (float)l.w) * 0.5f,
                   v.y - 16.0f - (float)l.h, 0.92f * f);
  }
}

static void drawKeyboard(void) {
  char label[8];
  for (int f = 0; f < SEARCH_KB_ROWS; f++) {
    for (int c = 0; c < KB_COLUMNS[f]; c++) {
      float k = animKey[f][c];
      GfxRect base = rectKey(f, c);
      pointer_zone(base.x, base.y, base.w, base.h, pointKey, f, c);
      float scale = 1.0f + SEARCH_KEY_SCALE * k;
      GfxRect t = { base.x - base.w * (scale - 1.0f) * 0.5f,
                    base.y - base.h * (scale - 1.0f) * 0.5f,
                    base.w * scale, base.h * scale };
      // The focused key INVERTS (light background, dark glyph) instead of merely
      // lighting up: at sofa distance the inversion is the only contrast you can
      // see at a glance in a grid of 38 identical targets.
      gfx_color(t, NV_RADIUS_CARD, 1.0f, 1.0f, 1.0f, anim_blend(0.09f, 1.0f, k));
      const char *s;
      if (f < SEARCH_KB_ROWS - 1) {
        label[0] = KEYS[f * SEARCH_KB_COLS + c]; label[1] = 0;
        s = label;
      } else s = (c == 0) ? "space" : (c == 1 ? "delete" : "clear");
      int tom = (int)anim_blend(236.0f, 26.0f, k);
      TxtStyle st = (f < SEARCH_KB_ROWS - 1) ? TXT_TITLE3 : TXT_HEADLINE;
      TxtLine l = txt_line(st, s, tom, tom, tom, 255);
      txt_draw(l, t.x + (t.w - (float)l.w) * 0.5f, t.y + (t.h - (float)l.h) * 0.5f);
    }
  }
  float y = NV_SEARCH_BODY_Y + SEARCH_KB_ROWS * SEARCH_KB_STEP + 24;
  TxtLine hint = txt_line_trim(TXT_SRCH_META,
      nFilter ? "Right: results   /   Back: menu" : "OK: type   /   Back: menu",
      179, 183, 190, 255, SEARCH_KB_W);
  txt_draw(hint, NV_SEARCH_X, y);
}

// "RECENT SEARCHES" and the chips. The web app's idle state, and the reason the
// screen is worth opening with nothing typed at all.
static void drawHistory(void) {
  float x0 = contentX();
  int i;
  // 24/500, uppercase, tracked 1, --text-tertiary. Uppercasing is done here
  // rather than in the stored term: `text-transform` is a display rule on the
  // web too, and the chip below shows the term as it was typed.
  { char up[SEARCH_MAX_QUERY];
    const char *src = "Recent searches";
    int k = 0;
    while (src[k] && k + 1 < (int)sizeof up) { up[k] = (char)toupper((unsigned char)src[k]); k++; }
    up[k] = 0;
    txt_tracking(TXT_SRCH_NAME, up, 128, 128, 128,
                 x0, NV_SEARCH_BODY_Y, 1.0f, NV_SEARCH_HIST_LS); }

  for (i = 0; i < nHist; i++) {
    float f = animChip[i];
    GfxRect b = chipRect[i];
    pointer_zone(b.x, b.y, b.w, b.h, pointChip, i, 0);
    // scale 1.06 from the CENTRE (the sheet sets no transform-origin, so it is
    // the default), which is why both axes are inset by half the growth.
    float scale = anim_blend(1.0f, NV_SEARCH_CHIP_FOCUS, f);
    GfxRect r = { b.x - b.w * (scale - 1.0f) * 0.5f,
                  b.y - b.h * (scale - 1.0f) * 0.5f,
                  b.w * scale, b.h * scale };
    float radius = 0.5f;                       // border-radius 999
    // THE HOLD, on the focused chip (or the one whose menu is open): it presses
    // in, glows when the menu opens, and the sweep runs round a ring just
    // OUTSIDE it — the focused chip is white, so a white sweep on its own edge
    // would not show.
    int held = (menuChip == i) ||
               (menuChip < 0 && panel == PANEL_HIST &&
                chipRow[i] == focusHist.row && chipColumn[i] == focusHist.column);
    if (held) {
      r = hold_card(&chipHold, r);
      hold_glow(&chipHold, r, r.h * 0.5f);
    }
    float luma = anim_blend(1.0f, 0.063f, f);  // #fff ink -> #10151f on white
    float icx = r.x + NV_SEARCH_CHIP_PADX + NV_SEARCH_CHIP_BORDER;
    gfx_color(r, radius, anim_blend(0.133f, 1.0f, f), anim_blend(0.133f, 1.0f, f),
              anim_blend(0.133f, 1.0f, f), 1.0f);
    gfx_rect(r, 0, GFX_RING_INSET, 0, NV_SEARCH_CHIP_BORDER / r.h, 0, radius,
             anim_blend(0.2f, 1.0f, f), anim_blend(0.2f, 1.0f, f),
             anim_blend(0.2f, 1.0f, f), anim_blend(1.0f, 0.4f, f));
    { GfxRect ic = { icx, r.y + (r.h - NV_SEARCH_CHIP_ICON) * 0.5f,
                     NV_SEARCH_CHIP_ICON, NV_SEARCH_CHIP_ICON };
      gfx_icon_at(ic, "search_clock", NV_SEARCH_CHIP_ICON, luma, luma, luma, 1.0f); }
    { int tom = (int)(luma * 255.0f + 0.5f);
      TxtLine l = txt_line(TXT_CALLOUT, hist[i], tom, tom, tom, 255);
      txt_draw(l, icx + NV_SEARCH_CHIP_ICON + NV_SEARCH_CHIP_ICOGAP,
               r.y + (r.h - (float)l.h) * 0.5f); }
    if (held) {
      const float gap = 6.0f, band = 4.0f + NV_HOLD_RING_GROW * hold_grow(&chipHold);
      GfxRect o = { r.x - gap - band, r.y - gap - band,
                    r.w + 2.0f * (gap + band), r.h + 2.0f * (gap + band) };
      hold_sweep_inset(&chipHold, o, band / o.h, 0.5f, 1.0f);
      hold_track(&chipHold, r, r.h * 0.5f);
    }
  }
}

// "No Results". The web app's `.search-empty-state-results`: a 56/600 heading
// and a 24/400 line under it, the block centred horizontally and its own two
// lines left-aligned inside.
static void drawEmpty(void) {
  const char *t1 = "No Results";
  const char *t2 = "Try searching with different keywords";
  TxtLine l1 = txt_line(TXT_TITLE2, t1, 255, 255, 255, 255);
  TxtLine l2 = txt_line(TXT_SRCH_EMPTY, t2, 179, 179, 179, 255);
  float wide = (float)(l1.w > l2.w ? l1.w : l2.w);
  float x0 = contentX();
  float x = x0 + ((NV_SEARCH_RIGHT - x0) - wide) * 0.5f;
  float y = NV_SEARCH_BODY_Y + (NV_SEARCH_EMPTY_H - (float)(l1.h + l2.h)) * 0.5f;
  txt_draw(l1, x, y + NV_SEARCH_EMPTY_TOP);
  txt_draw(l2, x, y + NV_SEARCH_EMPTY_TOP + (float)l1.h + NV_SEARCH_EMPTY_GAP);
}

// 1 while the addons are still being asked about the CURRENT term. It is what
// separates "nothing yet" from "nothing at all": without it the screen said
// "No Results" for the whole second or two the network took, then replaced it
// with results — the owner was told the search had failed before it had run.
static int searchPending(void) {
  char target[SEARCH_MAX_QUERY * 2];
  normalize(query, target, sizeof target);
  return (int)strlen(target) >= 2 && (pendingTerm[0] || disc_searching());
}

// THE LOADING STATE: rows of skeleton cards in the exact geometry of the real
// ones — title bar where the catalogue name goes, origin bar under it, posters
// on the rail with name and year bars below — so the results land in place
// instead of the layout jumping when they arrive. Not focusable; there is
// nothing behind a skeleton to open. `y0` is where the first one starts, so the
// same rows can stand in for the whole screen or trail real rows that arrived
// while slower addons are still answering.
static void drawSkeletonRows(float y0, int rows) {
  float x0 = contentX();
  float trackX = x0 + NV_SEARCH_TRACK_X;
  float radius = NV_SEARCH_POSTER_R / NV_SEARCH_POSTER_H;
  int r, c;
  gfx_crop(x0 - 12.0f, NV_SEARCH_BODY_Y - 30.0f,
           (NV_SCREEN_W - x0) + 12.0f,
           (NV_SCREEN_H - NV_SEARCH_TOP) - NV_SEARCH_BODY_Y + 30.0f);
  for (r = 0; r < rows; r++) {
    float ry = y0 + r * NV_SEARCH_ROW_STEP;
    float cardY = ry + NV_SEARCH_ROW_RAIL;
    if (ry > NV_SCREEN_H) break;
    gfx_skeleton((GfxRect){ x0, ry + 4.0f, 280.0f, 26.0f }, 0.5f,
                 0.25f, 0.26f, 0.28f, 0.62f);
    for (c = 0; trackX + c * NV_SEARCH_CARD_STEP < NV_SCREEN_W; c++) {
      float px = trackX + c * NV_SEARCH_CARD_STEP;
      float ny = cardY + NV_SEARCH_POSTER_H + NV_SEARCH_NAME_GAP;
      gfx_skeleton((GfxRect){ px, cardY, NV_SEARCH_CARD_W, NV_SEARCH_POSTER_H }, radius,
                   NV_COLOR_SKELETON_R, NV_COLOR_SKELETON_G, NV_COLOR_SKELETON_B, 1.0f);
      gfx_skeleton((GfxRect){ px, ny + 4.0f, NV_SEARCH_CARD_W * 0.72f, 20.0f }, 0.5f,
                   0.22f, 0.23f, 0.25f, 0.55f);
      gfx_skeleton((GfxRect){ px, ny + 36.0f, NV_SEARCH_CARD_W * 0.30f, 16.0f }, 0.5f,
                   0.20f, 0.21f, 0.23f, 0.45f);
    }
  }
  gfx_no_crop();
}

// The round "See All" at the end of a full row. The same 100px circle as the
// header's buttons; focused it fills white and the arrow swaps to the filled
// glyph, which is a different FILE and not the same shape recoloured.
static void drawSeeAll(float x, float y, float f) {
  GfxRect c = { x, y, NV_SEARCH_SEEALL, NV_SEARCH_SEEALL };
  float ink = anim_blend(1.0f, 0.055f, f);
  GfxRect ic = { x + (NV_SEARCH_SEEALL - NV_SEARCH_SEEALL_ICO) * 0.5f,
                 y + (NV_SEARCH_SEEALL - NV_SEARCH_SEEALL_ICO) * 0.5f,
                 NV_SEARCH_SEEALL_ICO, NV_SEARCH_SEEALL_ICO };
  pillFilled(c, anim_blend(0.2f, 1.0f, f), anim_blend(0.133f, 1.0f, f), 1.0f);
  if (f > 0.01f) {
    GfxRect halo = { x - 3.0f, y - 3.0f, NV_SEARCH_SEEALL + 6.0f, NV_SEARCH_SEEALL + 6.0f };
    gfx_rect(halo, 0, GFX_RING, 0, 3.0f / halo.h, 0, 0.5f, 1.0f, 1.0f, 1.0f, 0.25f * f);
  }
  gfx_icon_at(ic, f > 0.5f ? "search_seeall_fill" : "search_seeall",
              NV_SEARCH_SEEALL_ICO, ink, ink, ink, 1.0f);
  // THE LABEL, focused only: the circle is an arrow and nothing else, so without
  // it the owner has to guess what it opens. Drawn the way the detail screen's
  // circle buttons draw theirs — bold white, 16px above the button, no pill and a
  // stacked black shadow so it reads over a poster — and it rides the focus
  // animation, rising 4px as it fades in.
  if (f > 0.01f) {
    const char *label = "See All";
    float al = f * NV_DETWEB_TIP_ALPHA;
    TxtLine l = txt_line(TXT_DETWEB_TIP, label, 255, 255, 255, 255);
    TxtLine sh = txt_line(TXT_DETWEB_TIP, label, 0, 0, 0, 255);
    float ty = y - NV_DETWEB_TIP_GAP - NV_DETWEB_TIP_H + NV_DETWEB_TIP_PADY
             + (NV_DETWEB_TIP_LH - l.h) * 0.5f + (1.0f - f) * NV_DETWEB_TIP_RISE;
    float tx = x + (NV_SEARCH_SEEALL - l.w) * 0.5f;
    txt_draw_alpha(sh, tx, ty + 2.0f, al * 0.80f);
    txt_draw_alpha(sh, tx - 1.0f, ty + 3.0f, al * 0.40f);
    txt_draw_alpha(sh, tx + 1.0f, ty + 3.0f, al * 0.40f);
    txt_draw_alpha(l, tx, ty, al);
  }
}

// A row's paging arrows, for the pointer only and on the row it is on. The row
// runs to the screen's edge here, so they sit OVER the cards at each end — the
// ones the edge cuts — and win the pointer there.
static void drawPaddles(int r, float trackX, float cardY) {
  float util = NV_SCREEN_W - trackX;
  int nCols = filter[r].n + (filter[r].seeAll ? 1 : 0);
  float end = (nCols - 1) * NV_SEARCH_CARD_STEP + NV_SEARCH_CARD_W - util;
  int more[2] = { goalX[r] > 1.0f, end - goalX[r] > 1.0f };
  float w = NV_SEARCH_PADDLE_W, h = NV_SEARCH_POSTER_H;
  float xs[2] = { trackX - 12.0f, NV_SCREEN_W - w };
  if (!pointer_active() || panel != PANEL_RES || r != focusRes.row) return;
  for (int i = 0; i < 2; i++) {
    PointerFocus act = i ? pageResRight : pageResLeft;
    float d = NV_HOME_PADDLE_D;
    GfxRect disc = { xs[i] + (w - d) * 0.5f, cardY + (h - d) * 0.5f, d, d };
    if (!more[i]) continue;
    if (pointer_over(act, r, 0)) {
      float g = NV_RING_FOCUS;
      gfx_rect((GfxRect){ disc.x - g, disc.y - g, d + 2 * g, d + 2 * g }, 0, GFX_DISK,
               0, 0, 0, 0, .96f, .97f, .98f, 1.0f);
    }
    gfx_rect(disc, 0, GFX_DISK, 0, 0, 0, 0, 0.08f, 0.08f, 0.09f, 0.82f);
    { float ic = d * 0.5f;
      gfx_icon((GfxRect){ disc.x + (d - ic) * 0.5f, disc.y + (d - ic) * 0.5f, ic, ic },
               i ? "chevron_right" : "chevron_left", 1, 1, 1, 0.95f); }
    pointer_zone_click(xs[i], cardY, w, h, act, r, 0);
  }
}

static void drawNotice(float y) {
  char line[256];
  float x0 = contentX();
  if (pickActive())
    snprintf(line, sizeof line, "\xe2\x80\x9c%s\xe2\x80\x9d isn't in your catalogues%s",
             pickedTitle, disc_search_more_on() ? " or on Cinemeta" : "");
  else
    snprintf(line, sizeof line, "No results in your catalogues");
  { TxtLine l = txt_line_trim(TXT_ROW_TITLE, line, 255, 255, 255, 255, NV_SEARCH_RIGHT - x0);
    txt_draw(l, x0, y); }
  if (moreShown()) {
    const char *label = "Search Cinemeta";
    float f = animMore;
    float ink = anim_blend(1.0f, 0.055f, f);
    TxtLine light = txt_line(TXT_CALLOUT, label, 255, 255, 255, 255);
    TxtLine dark = f > 0.01f ? txt_line(TXT_CALLOUT, label, 14, 14, 14, 255) : light;
    float icon = 28.0f, pad = 32.0f, gap = 16.0f;
    GfxRect b = { x0, y + NV_LEGACY_ROW_HEAD_H + SEARCH_NOTICE_GAP,
                  pad + icon + gap + (float)light.w + pad, SEARCH_NOTICE_BTN_H };
    float ty = textCenterY(TXT_CALLOUT, b.y, b.h);
    // The Discover button's two states: #222 with a #333 edge, white on focus.
    pillFilled(b, anim_blend(0.2f, 1.0f, f), anim_blend(0.133f, 1.0f, f), 1.0f);
    gfx_icon((GfxRect){ b.x + pad, b.y + (b.h - icon) * 0.5f, icon, icon },
             "search_glass", ink, ink, ink, 1.0f);
    if (f < 0.99f) txt_draw_alpha(light, b.x + pad + icon + gap, ty, 1.0f - f);
    if (f > 0.01f) txt_draw_alpha(dark, b.x + pad + icon + gap, ty, f);
    pointer_zone_act(b.x, b.y, b.w, b.h, pointMore, clickMore, 0, 0);
  }
}

static void drawResults(Uint32 now) {
  (void)now;
  float x0 = contentX();
  float trackX = x0 + NV_SEARCH_TRACK_X;
  hasItemFocus = 0;
  if (noticeShown()) drawNotice(NV_SEARCH_BODY_Y - scrollY);
  if (nFilter == 0) {
    if (histShown()) drawHistory();
    else if (searchPending()) drawSkeletonRows(NV_SEARCH_BODY_Y, 2);
    else if (nQuery >= 2 && !noticeShown()) drawEmpty();
    return;
  }

  // The track really does run to the screen's edge: `.search-content` has no
  // right padding and the row is clipped by the viewport, which is what makes a
  // row read as continuing past the edge instead of ending there.
  gfx_crop(x0 - 12.0f, NV_SEARCH_BODY_Y - 30.0f,
           (NV_SCREEN_W - x0) + 12.0f,
           (NV_SCREEN_H - NV_SEARCH_TOP) - NV_SEARCH_BODY_Y + 30.0f);
  pointer_clip(x0 - 12.0f, NV_SEARCH_BODY_Y - 30.0f,
               (NV_SCREEN_W - x0) + 12.0f,
               (NV_SCREEN_H - NV_SEARCH_TOP) - NV_SEARCH_BODY_Y + 30.0f);

  for (int r = 0; r < nFilter; r++) {
    float ry = NV_SEARCH_BODY_Y + noticeH() + r * NV_SEARCH_ROW_STEP - scrollY;
    if (ry > NV_SCREEN_H + 100.0f || ry + NV_SEARCH_ROW_STEP < -100.0f) continue;

    // The catalogue's name in 28/600 and the origin in 20/400 just below.
    TxtLine tt = txt_line_trim(TXT_ROW_TITLE, filter[r].title, 255, 255, 255, 255,
                               NV_SEARCH_RIGHT - x0);
    txt_draw(tt, x0, ry);
    if (filter[r].origin[0]) {
      char org[96];
      snprintf(org, sizeof org, "from %s", filter[r].origin);
      TxtLine ts = txt_line_trim(TXT_SRCH_META, org, 179, 179, 179, 255,
                                 NV_SEARCH_RIGHT - x0);
      txt_draw(ts, x0, ry + NV_SEARCH_ROW_SUB);
    }

    float cardY = ry + NV_SEARCH_ROW_RAIL;
    // Two passes: the focused item has to sit ON TOP of its neighbours, otherwise
    // the poster beside it clips the focus ring.
    for (int pass = 0; pass < 2; pass++) {
      for (int c = 0; c < filter[r].n; c++) {
        float f = animRes[r][c];
        if ((pass == 1) != (f > 0.01f)) continue;
        const CatItem *ci = cat_item(filter[r].items[c]);
        if (!ci) continue;

        float px = trackX + c * NV_SEARCH_CARD_STEP - scrollX[r];
        if (px > NV_SCREEN_W || px + NV_SEARCH_CARD_W < trackX - NV_SEARCH_CARD_W) continue;
        // `transform: scale(1.05)` with `transform-origin: top` on the WHOLE
        // card — poster, name and year — so the top edge stays on the rail and
        // the growth goes down. It did not scale in the sheet this screen was
        // first ported from; it does now.
        float scale = anim_blend(1.0f, NV_SEARCH_CARD_FOCUS, f);
        float cw = NV_SEARCH_CARD_W * scale;
        float cardX = px - (cw - NV_SEARCH_CARD_W) * 0.5f;
        GfxRect poster = { cardX, cardY, cw, NV_SEARCH_POSTER_H * scale };
        pointer_zone(poster.x, poster.y, poster.w, poster.h, pointRes, r, c);
        // The SDF's radius is a fraction of the HEIGHT, not of the smaller side:
        // `p = (uv-0.5)*vec2(asp,1.0)` makes one SDF unit h pixels on both axes.
        // Dividing by the width rounded this poster half again too much. See the
        // note on radiusInset in home.c.
        float radius = NV_SEARCH_POSTER_R / poster.h;
        if (f > 0.01f) {
          // A 2px border INSIDE the wrap plus `box-shadow 0 0 0 2px` outside it:
          // four pixels of --secondary-color in all, which is why both halves
          // are drawn and not just the outer one.
          GfxRect b = { poster.x - 2.0f, poster.y - 2.0f,
                        poster.w + 4.0f, poster.h + 4.0f };
          gfx_color(b, NV_SEARCH_POSTER_R / b.h, 0.961f, 0.961f, 0.961f, f);
        }

        const char *art = ci->poster[0] ? ci->poster
                         : (ci->backdrop[0] ? ci->backdrop : NULL);
        // The RESTING width, not the animated one: tex_cache re-decodes an exact
        // request whose width moves, and a poster that re-decodes through a
        // focus spring is a poster that is missing for the length of it.
        GLuint tex = art ? tex_get_width(art, NV_SEARCH_CARD_W) : 0;
        if (tex) {
          // Fresh art comes in over its skeleton rather than replacing it (tex_appear).
          float in = tex_appear(tex);
          if (in < 1.0f) gfx_skeleton(poster, radius, NV_COLOR_SKELETON_R, NV_COLOR_SKELETON_G, NV_COLOR_SKELETON_B, 1.0f);
          // Without the aspect ratio the 2:3 art stretches; and the poster is
          // exactly where that jumps out, because they all sit side by side.
          gfx_tex_aspect_current = tex_aspect(art);
          gfx_rect(poster, tex, GFX_CARD, f, 0.0f, 0.0f, radius, 0, 0, 0, in);
          gfx_tex_aspect_current = 0.0f;
        } else {
          // A VISIBLE skeleton, the same as the home's: #2C2C2C. See the note
          // there — a placeholder in the background's tone reads as a broken
          // card, not as loading.
          gfx_skeleton(poster, radius, NV_COLOR_SKELETON_R, NV_COLOR_SKELETON_G,
                       NV_COLOR_SKELETON_B, 1.0f);
        }
        if (f > 0.01f)
          gfx_rect(poster, 0, GFX_RING_INSET, 0, 2.0f / poster.h, 0, radius,
                   0.961f, 0.961f, 0.961f, f);

        // The name in 24/500 at 16 from the poster; the year in 20/400 rgb(179)
        // at 4 from the name.
        TxtLine tn = txt_line_trim(TXT_SRCH_NAME, ci->title, 255, 255, 255, 255, cw);
        float ny = poster.y + poster.h + NV_SEARCH_NAME_GAP * scale;
        txt_draw_alpha(tn, poster.x, ny, anim_blend(0.82f, 1.0f, f));
        if (ci->meta[0]) {
          TxtLine td = txt_line_trim(TXT_SRCH_META, ci->meta, 179, 179, 179, 255, cw);
          txt_draw_alpha(td, poster.x, ny + (float)tn.h + NV_SEARCH_DATE_GAP, 0.92f);
        }

        if (panel == PANEL_RES && focus_index(&focusRes, r, c)) {
          itemFocus.index_ = filter[r].items[c];
          itemFocus.rect   = poster;
          itemFocus.art    = ci->backdrop[0] ? ci->backdrop : ci->poster;
          itemFocus.title  = ci->title;
          itemFocus.genre  = ci->genre;
          itemFocus.meta   = ci->meta;
          hasItemFocus = 1;
          // THE DETAIL'S BACKDROP IS NOT ON THIS SCREEN: the cards are posters,
          // so without this the first request for the 1920 art is the detail's
          // own, and the page opened onto a flat ground with the picture popping
          // in a download later. The disk lane only, and once per focus change
          // (it serves the last thing pushed): the decode is all that is left.
          // ONCE THE FOCUS RESTS it goes one step further and DECODES it, at the
          // 1920 the detail asks for: then OK opens onto the picture itself. Only
          // for the one resting card — a 1920 texture is ~8 MB, and paying that
          // on every card a held arrow passes over would evict the posters.
          { static int warmed = -1;
            static Uint32 warmedAt = 0;
            Uint32 nowW = SDL_GetTicks();
            if (warmed != itemFocus.index_) {
              warmed = itemFocus.index_;
              warmedAt = nowW;
              if (ci->logo[0]) tex_prefetch(ci->logo);
              if (ci->backdrop[0]) tex_prefetch(ci->backdrop);
            } else if (nowW - warmedAt > 350 && ci->backdrop[0] && !ime_is_open()) {
              (void)tex_get_hero(ci->backdrop);
              if (ci->logo[0]) (void)tex_get(ci->logo);
            } }
        }
      }
      if (filter[r].seeAll) {
        int c = filter[r].n;
        float f = animRes[r][c];
        if ((pass == 1) == (f > 0.01f)) {
          float px = trackX + c * NV_SEARCH_CARD_STEP - scrollX[r]
                   + (NV_SEARCH_SEEALL_GAP - (NV_SEARCH_CARD_STEP - NV_SEARCH_CARD_W));
          drawSeeAll(px, cardY + NV_SEARCH_SEEALL_Y, f);
          pointer_zone(px, cardY + NV_SEARCH_SEEALL_Y, NV_SEARCH_SEEALL, NV_SEARCH_SEEALL,
                       pointRes, r, c);
        }
      }
    }
    drawPaddles(r, trackX, cardY);
  }
  gfx_no_crop();
  pointer_no_clip();
  // Only for a fetch in flight: a term still waiting on the debounce would
  // flash a skeleton row under the results on every letter.
  if (disc_searching())
    drawSkeletonRows(NV_SEARCH_BODY_Y + noticeH() + nFilter * NV_SEARCH_ROW_STEP - scrollY, 1);
}

// THE SUGGESTIONS, a dropdown under the field: the best of the pooled results
// as lines of text — the name, then its year and type on the right. It sits in
// the band between the field and the TV's keyboard, the one part of the results
// the keyboard does not cover, which is why the search had looked as if it did
// nothing until ENTER. Drawn last so it lies over the rows, and its pointer
// zones, registered last, win over the cards underneath.
#define SEARCH_SUGG_ROW_H 72.0f
#define SEARCH_SUGG_PAD   10.0f

// THE LIST'S TEXT, ASKED FOR BEFORE THE ROWS'. The rasteriser makes two new lines
// a frame (TXT_PER_FRAME in text.c), and the rows used to ask first: with a fresh
// pool every few letters the list sat blank for frames while card names took the
// budget, on the one part of the screen the owner is reading while typing. Only
// the inks actually drawn are asked for — the dark pair exists only on the
// focused line — so five suggestions are ten lines and not twenty.
static TxtLine suggName[SEARCH_SUGG_MAX], suggMeta[SEARCH_SUGG_MAX];
static TxtLine suggNameDark[SEARCH_SUGG_MAX], suggMetaDark[SEARCH_SUGG_MAX];
static float suggTextX(void) { return contentX() + SEARCH_SUGG_PAD + 28.0f + 28.0f + 20.0f; }
static float suggRowRight(void) {
  GfxRect field = rectField();
  return field.x + field.w - SEARCH_SUGG_PAD;
}
static void prepareSuggestions(void) {
  int i;
  static const TxtLine none;
  for (i = 0; i < SEARCH_SUGG_MAX; i++)
    suggName[i] = suggMeta[i] = suggNameDark[i] = suggMetaDark[i] = none;
  if (!suggShown()) return;
  for (i = 0; i < nSugg; i++) {
    float f = animSugg[i];
    int light = f < 0.99f, dark = f > 0.01f;
    float metaW, maxW;
    if (sugg[i].meta[0]) {
      if (light) suggMeta[i] = txt_line(TXT_SRCH_META, sugg[i].meta, 160, 160, 160, 255);
      if (dark)  suggMetaDark[i] = txt_line(TXT_SRCH_META, sugg[i].meta, 40, 40, 40, 255);
    }
    metaW = (float)(suggMeta[i].w > suggMetaDark[i].w ? suggMeta[i].w : suggMetaDark[i].w);
    maxW = suggRowRight() - 28.0f - metaW - 24.0f - suggTextX();
    if (light) suggName[i] = txt_line_trim(TXT_CALLOUT, sugg[i].title, 255, 255, 255, 255, maxW);
    if (dark)  suggNameDark[i] = txt_line_trim(TXT_CALLOUT, sugg[i].title, 14, 14, 14, 255, maxW);
  }
}

static void drawSuggestions(void) {
  GfxRect field = rectField();
  float x0 = contentX();
  GfxRect box;
  int i;
  if (!suggShown()) return;
  box.x = x0;
  box.y = field.y + field.h + 12.0f;
  box.w = field.x + field.w - x0;
  box.h = 2 * SEARCH_SUGG_PAD + nSugg * SEARCH_SUGG_ROW_H;
  // The field's own body and edge, so the list reads as belonging to it.
  gfx_color(box, 28.0f / box.h, 0.2f, 0.2f, 0.2f, 1.0f);
  { GfxRect in = { box.x + 1.0f, box.y + 1.0f, box.w - 2.0f, box.h - 2.0f };
    gfx_color(in, 27.0f / in.h, 0.11f, 0.11f, 0.115f, 1.0f); }
  for (i = 0; i < nSugg; i++) {
    GfxRect row = { box.x + SEARCH_SUGG_PAD, box.y + SEARCH_SUGG_PAD + i * SEARCH_SUGG_ROW_H,
                    box.w - 2 * SEARCH_SUGG_PAD, SEARCH_SUGG_ROW_H };
    float f = animSugg[i];
    float ink = anim_blend(0.502f, 0.055f, f);
    float tx = suggTextX();
    TxtLine meta = suggMeta[i], metaDark = suggMetaDark[i];
    TxtLine name = suggName[i], nameDark = suggNameDark[i];
    float metaW = (float)(meta.w > metaDark.w ? meta.w : metaDark.w);
    float metaX = row.x + row.w - 28.0f - metaW;
    float ny = textCenterY(TXT_CALLOUT, row.y, row.h);
    float my = textCenterY(TXT_SRCH_META, row.y, row.h);
    // Focused, the header's cue: a white pill with the ink gone dark.
    if (f > 0.01f) gfx_color(row, NV_SEARCH_PILL, 1.0f, 1.0f, 1.0f, 0.96f * f);
    gfx_icon((GfxRect){ row.x + 28.0f, row.y + (row.h - 28.0f) * 0.5f, 28.0f, 28.0f },
             "search_glass", ink, ink, ink, 1.0f);
    if (f < 0.99f) {
      txt_draw_alpha(name, tx, ny, 1.0f - f);
      if (sugg[i].meta[0]) txt_draw_alpha(meta, metaX, my, 1.0f - f);
    }
    if (f > 0.01f) {
      txt_draw_alpha(nameDark, tx, ny, f);
      if (sugg[i].meta[0]) txt_draw_alpha(metaDark, metaX, my, f);
    }
    pointer_zone_act(row.x, row.y, row.w, row.h, pointSugg, clickSugg, i, 0);
  }
}

void search_draw(Uint32 now) {
  // Background #0d0d0d, .search-screen-shell's --bg-color. The screen has
  // already been cleared with THIS VERY COLOUR by glClearColor/glClear in main.c
  // before app_draw. Painting over it was one full-screen layer thrown away per
  // frame — and the dominant cost on this GPU is fill rate (gfx.c records that
  // TWO full-screen layers dropped the Mali-G71 to ~40fps). Do not put it back
  // without first changing the clear colour.
  // Only when they are on screen: layoutChips measures every term, and the
  // rasteriser has a per-frame budget that the results have first call on.
  if (histShown()) layoutChips(); else chipRows = 0;
  drawTitle();
  drawField(now);
  drawDiscover();
  if (!ime_usable()) drawKeyboard();
  prepareSuggestions();
  drawResults(now);
  drawSuggestions();
}
