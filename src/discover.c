#include "discover.h"
#include "acclib.h"
#include "mark.h"
#include <SDL2/SDL.h>
#include "catalog.h"
#include "addons.h"
#include "net.h"
#include "js.h"
#include "trakt.h"
#include "settings.h"
#include "homerows.h"
#include "traktlists.h"
#include "watchedep.h"
#include "data.h"
#include "extid.h"
#include "profiles.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>

#define CINEMETA "https://v3-cinemeta.strem.io"
#define TMDB     "https://api.themoviedb.org/3"

// "2026-07-29" -> "29 July 2026". The web app's format, which uses
// `toLocaleDateString(undefined, {month:"long", day:"numeric", year:"numeric"})`
// (metaDetailsScreen.js:1387); the numeric format that used to be here was the
// port's invention. Input that does not match the ISO pattern comes out as it
// arrived, and not empty: better to show the raw date than to swallow the data.
void disc_date_long(const char *iso, char *dst, size_t size) {
  static const char *MONTH[12] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"
  };
  if (!iso || !dst || size == 0) { if (dst && size) dst[0] = 0; return; }
  if (strlen(iso) >= 10 && iso[4] == '-') {
    int month = (iso[5] - '0') * 10 + (iso[6] - '0');
    int day = (iso[8] - '0') * 10 + (iso[9] - '0');
    if (month >= 1 && month <= 12) {
      snprintf(dst, size, "%d %s %c%c%c%c",
               day, MONTH[month - 1], iso[0], iso[1], iso[2], iso[3]);
      return;
    }
    snprintf(dst, size, "%c%c%c%c", iso[0], iso[1], iso[2], iso[3]);
    return;
  }
  snprintf(dst, size, "%s", iso);
}


// The TMDB key, in art/tmdb.txt. The owner's SECRET (it came out of the web app's
// dist/nuvio.env.js) — do not commit it. Without it the cast has names only.
static char tmdbKey[64];
static char dirArtDisc[512];
// 1 once a COMPLETE catalogue has reached the screen this session.
//
// The partial publishes below exist to fill an EMPTY-ish home while the network
// works, and they were gated on cat_do_cache() alone. But cat_cache_replaced()
// clears that flag at the first complete publish, so the SECOND build — the
// rebuild disc_rebuild() asks for when the account's addons arrive from the
// sync — published in pieces over a home that was already fully populated.
// Measured on the TV: the home stood complete at 2335 ms, collapsed to the
// single "Continue watching" row at 3201 ms (the hero blank, its art a CDN URL
// still downloading) and only filled again at 5576 ms. That is the black flash
// between the packaged catalogue and the real screen.
//
// Once something complete is on screen, a rebuild only ever swaps in another
// complete result.
static int completeOnScreen;
// May a HALF-BUILT catalogue go on screen? Only while what is showing is the
// packaged fallback: replacing 40 strangers' titles with one real row is a
// gain, replacing the owner's own home with it is the regression above. Both
// the cache and a previous complete build count as the owner's.
static int partialAllowed(void) { return !cat_do_cache() && !completeOnScreen; }

// THE ACCOUNT'S KEY IS KEPT ON DISK. It arrives with the sync, a second or two
// after launch, and every title opened before that got nothing from TMDB — no
// cast photos, no streaming badge, no fact sheet — on EVERY launch. Kept, it is
// there from the first frame of the next one; sign-out erases it with the rest
// of the account (disc_tmdb_forget).
#define TMDB_KEY_FILE "tmdb-key"

void disc_tmdb_set(const char *key) {
  if (!key || !*key) return;
  if (strcmp(tmdbKey, key)) data_write(TMDB_KEY_FILE, key);
  snprintf(tmdbKey, sizeof tmdbKey, "%s", key);
  printf("[disc] tmdb: key from the account\n");
  fflush(stdout);
}

void disc_tmdb_forget(void) {
  data_erase(TMDB_KEY_FILE);
  tmdbKey[0] = 0;
  // Back to the packaged key, if there is one. Through a copy: disc_tmdb writes
  // dirArtDisc from its argument.
  { char dir[sizeof dirArtDisc];
    snprintf(dir, sizeof dir, "%s", dirArtDisc);
    disc_tmdb(dir); }
}

void disc_tmdb(const char *dirArt) {
  char path[600];
  FILE *f;
  snprintf(dirArtDisc, sizeof dirArtDisc, "%s", dirArt ? dirArt : ".");
  snprintf(path, sizeof path, "%s/tmdb.txt", dirArt ? dirArt : ".");
  f = fopen(path, "r");
  if (f) {
    if (fgets(tmdbKey, sizeof tmdbKey, f)) {
      char *end = tmdbKey + strlen(tmdbKey);
      while (end > tmdbKey && (end[-1] == '\n' || end[-1] == '\r')) *--end = 0;
    }
    fclose(f);
  }
  // The account's key, from the last sync, wins over the packaged one.
  { char *kept = data_read(TMDB_KEY_FILE);
    if (kept && kept[0] && strlen(kept) < sizeof tmdbKey) {
      snprintf(tmdbKey, sizeof tmdbKey, "%s", kept);
      printf("[disc] tmdb: key from the last sync\n");
    }
    free(kept); }
  printf("[disc] tmdb %s\n", tmdbKey[0] ? "ok" : "missing");
}

const char *disc_key_tmdb(void) { return tmdbKey; }

// A strstr that does NOT go past `end`. The BR region's object ends before the
// other regions in TMDB's response; looking for rent/buy in the whole body would
// pick another region's provider when BR did not have one.
// Canonical genre label. Cinemeta and the addons return genres in English, but
// not consistently: the same genre arrives as "Sci-Fi" from one source and
// "Science Fiction" from another, and the hyphenated forms ("Film-Noir",
// "Talk-Show") read as identifiers rather than labels. Both spellings landing
// in the same row is visible on every card and every detail screen.
//
// A table and not a lookup: the Stremio genre set is closed and small, and a
// network round trip per title to tidy two words would be absurd. A genre
const char *disc_genre_label(const char *g) {
  static const struct { const char *from, *to; } T[] = {
    { "Sci-Fi",     "Science Fiction" }, { "Film-Noir", "Film Noir" },
    { "Game-Show",  "Game Show" },       { "Talk-Show", "Talk Show" },
    { "Reality-TV", "Reality" },
  };
  size_t i;
  if (!g || !*g) return "";
  for (i = 0; i < sizeof T / sizeof *T; i++)
    if (!strcasecmp(g, T[i].from)) return T[i].to;
  return g;
}

static const char *ate(const char *start, const char *end, const char *needle) {
  size_t n = strlen(needle);
  for (; start && start + n <= end; start++)
    if (*start == needle[0] && memcmp(start, needle, n) == 0) return start;
  return NULL;
}

// The first provider of the `key` array within [start,end): the name and the logo
// in TMDB's w92 format. flatrate/rent/buy are arrays of providers; the first is
// the main one in practice (TMDB orders by local relevance).
static int providerBetween(const char *start, const char *end, const char *key,
                         char *name, size_t nName, char *logo, size_t nLogo) {
  const char *k = ate(start, end, key);
  const char *item = k ? strchr(k, '{') : NULL;
  if (!item || item >= end) return 0;
  const char *fi = js_end(item);
  if (fi > end) fi = end;
  char path[128] = "";
  if (!js_text(item, fi, "provider_name", name, nName)) return 0;
  if (js_text(item, fi, "logo_path", path, sizeof path) && path[0] == '/')
    snprintf(logo, nLogo, "https://image.tmdb.org/t/p/w92%s", path);
  return 1;
}

long disc_tmdb_id(const char *imdb, int series) {
  char url[400], id[24], *body, *dp;
  long found = 0;
  if (!imdb || imdb[0] != 't') return 0;
  snprintf(id, sizeof id, "%s", imdb);
  dp = strchr(id, ':');
  if (dp) *dp = 0;
  snprintf(url, sizeof url, "%s/meta/%s/%s.json", CINEMETA,
           series ? "series" : "movie", id);
  body = net_download_cached(url, 20, DISC_META_TTL_S);
  if (body) { found = (long)js_num(body, NULL, "moviedb_id", 0); free(body); }
  if (found > 0 || !tmdbKey[0]) return found;
  snprintf(url, sizeof url, "%s/find/%s?api_key=%s&external_source=imdb_id",
           TMDB, id, tmdbKey);
  body = net_download_cached(url, 20, DISC_META_TTL_S);
  if (!body) return 0;
  { const char *p = js_array(body, NULL, series ? "tv_results" : "movie_results");
    if (p) found = (long)js_num(p, js_end(p), "id", 0); }
  free(body);
  return found;
}

char *disc_tmdb_title(long tmdbId, int series) {
  char url[400];
  if (tmdbId <= 0 || !tmdbKey[0]) return NULL;
  snprintf(url, sizeof url,
           "%s/%s/%ld?api_key=%s&language=en-US&append_to_response=%s", TMDB,
           series ? "tv" : "movie", tmdbId, tmdbKey,
           series ? "credits,aggregate_credits,watch/providers"
                  : "credits,watch/providers,release_dates,videos");
  return net_download_cached(url, 20, DISC_META_TTL_S);
}

// Fills in the cast's photo and character and the streaming badge. Cinemeta
// gives only the NAME; the character and the portrait come from TMDB. It used to
// take three round trips in series — /find, /credits, /watch/providers — and now
// takes none of its own: the id comes off the Cinemeta meta and the rest off the
// one shared title request (disc_tmdb_title).
static void photosOfCast(CatItem *d, long idTmdb, int series) {
  char *body;
  if (idTmdb <= 0) return;
  d->tmdb = idTmdb;
  if (d->nCast < 1 && !tmdbKey[0]) return;
  body = disc_tmdb_title(idTmdb, series);
  if (!body) return;
  // `"credits"` and not the first "cast" of the body: on a series the appended
  // aggregate_credits carries a "cast" of its own, in a different order. The
  // quote before the key keeps "aggregate_credits" from matching.
  { const char *cr = strstr(body, "\"credits\"");
    const char *p = cr ? js_array(cr, NULL, "cast") : NULL;
    int k = 0;
    while (p && k < d->nCast) {
      const char *f = js_end(p);
      char pathPhoto[128] = "";
      js_text(p, f, "character", d->cast[k].role, sizeof d->cast[k].role);
      d->cast[k].tmdb = (long)js_num(p, f, "id", 0.0);
      if (js_text(p, f, "profile_path", pathPhoto, sizeof pathPhoto) &&
          pathPhoto[0] == '/')
        snprintf(d->cast[k].photo, sizeof d->cast[k].photo,
                 "https://image.tmdb.org/t/p/w185%s", pathPhoto);
      // TMDB returns the cast in the same order of importance as Cinemeta, so
      // matching by position is right in practice; matching by name would fail on
      // accents and on names spelled differently between the two databases.
      k++;
      p = js_next(f);
    } }

  // Where to watch. TMDB answers by region; BR is the owner's. The search starts
  // INSIDE watch/providers: the details before it carry "BR" as a plain value too
  // (production_countries, origin_country), and the first "BR" of the body is not
  // necessarily the region's object.
  { const char *wp = strstr(body, "\"watch/providers\"");
    const char *wpObj = wp ? strchr(wp, '{') : NULL;
    const char *wpEnd = wpObj ? js_end(wpObj) : NULL;
    const char *br = wpObj ? ate(wpObj, wpEnd, "\"BR\"") : NULL;
    if (br) {
      const char *brObj = strchr(br, '{');
      const char *brEnd = brObj ? js_end(brObj) : NULL;
      if (brObj && brEnd && brEnd > brObj && brEnd <= wpEnd) {
        // flatrate = included in the subscription; rent = rental; buy = purchase.
        // If the title is not on streaming here, the badge stays empty ON PURPOSE,
        // instead of advertising a rental as though it were catalogue.
        providerBetween(brObj, brEnd, "\"flatrate\"",
                      d->providerName, sizeof d->providerName,
                      d->providerLogo, sizeof d->providerLogo);
        providerBetween(brObj, brEnd, "\"rent\"",
                      d->rentName, sizeof d->rentName,
                      d->rentLogo, sizeof d->rentLogo);
        providerBetween(brObj, brEnd, "\"buy\"",
                      d->compName, sizeof d->compName,
                      d->compLogo, sizeof d->compLogo);
      }
    } }
  free(body);
}

// Defined further down, along with the rest of the Stremio meta parse; declared
// here because the search, just below, builds a CatItem from the same response.
static int ofMeta(const char *start, const char *end, const char *kind, CatItem *d);

// --- SEARCH BY TITLE ---------------------------------------------------------
//
// The search screen only filtered what was already in memory (a strstr over the
// home's rows), so looking for anything outside the first ~12 lines of each
// catalogue found nothing — and the owner saw that as "it isn't searching
// everything". It was true: there was no network query at all.
//
// The Stremio protocol exposes search on the same catalogue endpoint, with the
// filter in the path: <base>/catalog/<type>/<id>/search=<term>.json. Cinemeta,
// which is the official catalogue and does not depend on the owner's addons,
// answers on both types — and that is why it is the source used here: a search
// that only worked with the installed addons would fail differently on every machine.
//
// It runs on a THREAD OF ITS OWN because it blocks (two round trips), and the
// search screen cannot freeze between one keypress and the next.
static char     searchTerm[96];     // the term ALREADY QUERIED
static char     searchRequest[96];    // the term the threads should query
static int      targetsGeneration;    // see disc_search_targets_generation
static pthread_mutex_t searchLock = PTHREAD_MUTEX_INITIALIZER;

// Escapes the term to fit in a URL path. Without this a space or an accent breaks
// the request, and "the invite" — two words, the normal case — would never reach
// the server.
static void urlEscape(const char *s, char *dst, size_t size) {
  static const char *HEX = "0123456789ABCDEF";
  size_t o = 0;
  for (; *s && o + 4 < size; s++) {
    unsigned char c = (unsigned char)*s;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      dst[o++] = (char)c;
    } else {
      dst[o++] = '%'; dst[o++] = HEX[c >> 4]; dst[o++] = HEX[c & 15];
    }
  }
  dst[o] = 0;
}

static int readSearch(const char *kind, const char *term, CatItem *output,
                    int max) {
  char url[500], esc[300];
  char *body;
  const char *p;
  int n = 0;
  urlEscape(term, esc, sizeof esc);
  snprintf(url, sizeof url, "%s/catalog/%s/top/search=%s.json",
           CINEMETA, kind, esc);
  body = net_download(url, 20);
  if (!body) return 0;
  p = js_array(body, NULL, "metas");
  while (p && n < max) {
    const char *f = js_end(p);
    if (ofMeta(p, f, kind, &output[n])) n++;
    p = js_next(f);
  }
  free(body);
  return n;
}

// --- SEARCH TARGETS ----------------------------------------------------------
//
// A "target" is a catalogue that accepts search. There are Cinemeta's 2 (which
// always exist, independent of the owner's addons) plus whatever the manifests
// declare. On the owner's addons that is 8: Xperience (film/series), AIOStreams
// TMDB and TVDB (film/series each) and Akashi TV (film/series).
//
// Before, only Cinemeta was queried, and that is what the owner saw as "it isn't
// searching all the catalogues" — because it genuinely was not.
// 24 AND NOT 16. AIOMetadata's 6 search catalogues (films, series, two anime,
// two people) plus the adult addon's 5 in each of its two parts made exactly 16
// (2026-12-14): full, so "More on Cinemeta" (which needs 2 free) was never
// offered, and one more catalogue would have been dropped without a word. Each
// slot holds SEARCH_PER_TARGET CatItems (~9.5 KB each), touched only when used.
#define SEARCH_TARGETS  24
#define SEARCH_PER_TARGET 12          // one row per target, 12 fit on screen
// How many targets in flight at once. ALL of them, in practice: at 3, the fourth
// catalogue waited for the first answer before it was even asked, and an addon
// answers in 0.2-1.7 s — the slowest row arrived a whole round late.
#define SEARCH_THREADS    8

typedef struct {
  char base[ADDON_URL_MAX];   // was 300: an addon with its config in the URL lost it
  // The catalogue's type AS THE ADDON DECLARES IT, for the request URL:
  // "anime.series" is 12 characters, and 8 cut it to "anime.s" in the request
  // and in the heading. What the results become is itemKindOf(kind).
  char kind[24];
  char id[96];
  char title[96];
  char addon[64];
} TargetSearch;

// The type a search catalogue's results are stored with. AIOMetadata's anime
// searches are typed "anime.series" / "anime.movie"; their results are series and
// films like any other, and the detail page, the episode list and the source
// request all know those two. Any other type stays itself ("Porn").
static const char *itemKindOf(const char *kind) {
  if (!strcmp(kind, "anime.series")) return "series";
  if (!strcmp(kind, "anime.movie"))  return "movie";
  return kind;
}

// The Search heading a catalogue's results go under: both anime searches share
// one "Anime" row.
static const char *groupOf(const char *kind) {
  return strncmp(kind, "anime.", 6) ? kind : "anime";
}

static TargetSearch targets[SEARCH_TARGETS];
static int       nTargets;

// The result PER TARGET, with the generation it was obtained in. Storing it per
// target (and not in a single list) is what allows one row per catalogue, with the
// origin, and what lets the screen show the first one to answer without waiting
// for the slowest.
static struct {
  CatItem items[SEARCH_PER_TARGET];
  int     n;
  int     generation;
} resTarget[SEARCH_TARGETS];

static int  generation;            // goes up with every new term
// CINEMETA ON REQUEST. The owner's addons are the search; when a title is not in
// them, the screen offers to ask Cinemeta too, and these are the two catalogues
// that adds — for the current term only. `nBaseTargets` is where the manifests'
// own end and the extras begin.
static int  moreOn, nBaseTargets;
static int  nextTarget;        // the work queue: the next index to query
static int  threadsAlive;

// --- the genres a catalogue declares ----------------------------------------
// See the note in discover.h. The table is keyed by (base, kind, id); `base` is
// a POINTER, like Decl's, because the addon bases outlive every manifest sweep
// and copying 300 bytes per catalogue to say the same thing would be waste.
#define GENRE_CATS   48
#define GENRE_PER_CAT 32
#define GENRE_LABEL   40

static struct {
  const char *base;
  char kind[8];
  char id[96];
  char label[GENRE_PER_CAT][GENRE_LABEL];
  int  n;
} genreCat[GENRE_CATS];
static int nGenreCat;

static int genreSlot(const char *base, const char *kind, const char *id, int create) {
  int i;
  if (!base || !kind || !id) return -1;
  for (i = 0; i < nGenreCat; i++)
    if (genreCat[i].base == base && !strcmp(genreCat[i].kind, kind) &&
        !strcmp(genreCat[i].id, id)) return i;
  // The pointer compare above is the fast path and it is enough while the sweep
  // hands back the same `base` every time; fall back to the text so a second
  // sweep with a freshly built list still finds the entry instead of filling
  // the table with duplicates.
  for (i = 0; i < nGenreCat; i++)
    if (genreCat[i].base && base && !strcmp(genreCat[i].base, base) &&
        !strcmp(genreCat[i].kind, kind) && !strcmp(genreCat[i].id, id)) return i;
  if (!create || nGenreCat >= GENRE_CATS) return -1;
  i = nGenreCat++;
  memset(&genreCat[i], 0, sizeof genreCat[i]);
  genreCat[i].base = base;
  snprintf(genreCat[i].kind, sizeof genreCat[i].kind, "%s", kind);
  snprintf(genreCat[i].id,   sizeof genreCat[i].id,   "%s", id);
  return i;
}

void disc_catalog_genres(const char *base, const char *kind, const char *id,
                         const char *options, const char *end) {
  const char *p = options;
  int slot;
  if (!options || !end) return;
  slot = genreSlot(base, kind, id, 1);
  if (slot < 0) return;
  pthread_mutex_lock(&searchLock);
  genreCat[slot].n = 0;
  // A JSON array of BARE STRINGS, which js.h has no reader for: js_text wants a
  // key and js_end wants a brace or a bracket. Walking it here is six lines and
  // keeps a one-off shape out of the shared parser.
  while (p < end && genreCat[slot].n < GENRE_PER_CAT) {
    const char *q;
    int k = 0;
    while (p < end && *p != '"') { if (*p == ']') { p = end; break; } p++; }
    if (p >= end) break;
    q = ++p;
    while (q < end && *q != '"' && k + 1 < GENRE_LABEL) {
      if (*q == '\\' && q + 1 < end) q++;   // an escaped quote is not the end
      genreCat[slot].label[genreCat[slot].n][k++] = *q++;
    }
    genreCat[slot].label[genreCat[slot].n][k] = 0;
    if (k) genreCat[slot].n++;
    while (q < end && *q != '"') q++;        // skip whatever did not fit
    p = q + 1;
  }
  pthread_mutex_unlock(&searchLock);
}

int disc_genres_n(const char *base, const char *kind, const char *id) {
  int slot, n = 0;
  pthread_mutex_lock(&searchLock);
  slot = genreSlot(base, kind, id, 0);
  if (slot >= 0) n = genreCat[slot].n;
  pthread_mutex_unlock(&searchLock);
  return n;
}

const char *disc_genre_at(const char *base, const char *kind, const char *id, int i) {
  int slot = genreSlot(base, kind, id, 0);
  if (slot < 0 || i < 0 || i >= genreCat[slot].n) return "";
  return genreCat[slot].label[i];
}

void disc_targets_search_reset(void) {
  pthread_mutex_lock(&searchLock);
  // EMPTY, and filled only by the manifests — the web app's buildSearchTargets,
  // which searches the catalogues the owner's addons declare and nothing else.
  // Cinemeta used to go in here unconditionally and first, so an account whose
  // search came from AIOMetadata got a Cinemeta "Movies"/"Series" pair on top of
  // it that it never installed (and a second pair when it had). It is now only
  // the fallback: see disc_targets_search_fallback.
  nTargets = 0;
  moreOn = 0;
  memset(resTarget, 0, sizeof resTarget);
  pthread_mutex_unlock(&searchLock);
}

static void dropMoreLocked(void) {
  int k;
  if (!moreOn) return;
  for (k = nBaseTargets; k < nTargets; k++) resTarget[k].n = 0;
  nTargets = nBaseTargets;
  moreOn = 0;
}

int disc_search_more_available(void) {
  int k, ok;
  pthread_mutex_lock(&searchLock);
  ok = !moreOn && nTargets > 0;
  for (k = 0; k < nTargets && ok; k++)
    if (!strcmp(targets[k].base, CINEMETA)) ok = 0;   // Cinemeta is already searched
  pthread_mutex_unlock(&searchLock);
  return ok;
}

int disc_search_more_on(void) {
  int v;
  pthread_mutex_lock(&searchLock);
  v = moreOn;
  pthread_mutex_unlock(&searchLock);
  return v;
}

static void *threadSearch(void *arg);
static void spawnSearchThreads(void) {
  int k, missing;
  pthread_mutex_lock(&searchLock);
  missing = SEARCH_THREADS - threadsAlive;
  pthread_mutex_unlock(&searchLock);
  for (k = 0; k < missing; k++) {
    pthread_t t;
    pthread_mutex_lock(&searchLock); threadsAlive++; pthread_mutex_unlock(&searchLock);
    if (pthread_create(&t, NULL, threadSearch, NULL) != 0) {
      pthread_mutex_lock(&searchLock); threadsAlive--; pthread_mutex_unlock(&searchLock);
    } else {
      pthread_detach(t);
    }
  }
}

void disc_search_more(void) {
  int t, room;
  const char *tt[2] = { "movie", "series" }, *rot[2] = { "Movies", "Series" };
  pthread_mutex_lock(&searchLock);
  room = !moreOn && searchRequest[0] && nTargets + 2 <= SEARCH_TARGETS;
  if (room) {
    nBaseTargets = nTargets;
    for (t = 0; t < 2; t++) {
      TargetSearch *a = &targets[nTargets];
      snprintf(a->base,  sizeof a->base,  "%s", CINEMETA);
      snprintf(a->kind,  sizeof a->kind,  "%s", tt[t]);
      snprintf(a->id,    sizeof a->id,    "%s", "top");
      snprintf(a->title, sizeof a->title, "%s", rot[t]);
      snprintf(a->addon, sizeof a->addon, "%s", "Cinemeta");
      resTarget[nTargets].n = 0;
      nTargets++;
    }
    moreOn = 1;
    // Only the new two are asked: the queue restarts at them, and the answers
    // already in for the term stay, since the generation does not move.
    nextTarget = nBaseTargets;
    printf("[disc] search \"%s\": asking Cinemeta too\n", searchRequest); fflush(stdout);
  }
  pthread_mutex_unlock(&searchLock);
  if (room) spawnSearchThreads();
}

void disc_targets_search_fallback(void) {
  pthread_mutex_lock(&searchLock);
  // No installed addon declares search: Cinemeta keeps the screen working on a
  // clean installation, since it is the one source that depends on no addon.
  if (nTargets == 0) {
    int t; const char *tt[2] = { "movie", "series" };
    const char *rot[2] = { "Movies", "Series" };
    for (t = 0; t < 2; t++) {
      TargetSearch *a = &targets[nTargets++];
      snprintf(a->base,  sizeof a->base,  "%s", CINEMETA);
      snprintf(a->kind,  sizeof a->kind,  "%s", tt[t]);
      snprintf(a->id,    sizeof a->id,    "%s", "top");
      snprintf(a->title, sizeof a->title, "%s", rot[t]);
      snprintf(a->addon, sizeof a->addon, "%s", "Cinemeta");
    }
    printf("[disc] no addon declares search: falling back to Cinemeta\n");
  }
  pthread_mutex_unlock(&searchLock);
}

void disc_target_search(const char *base, const char *kind, const char *id,
                     const char *title, const char *addon) {
  pthread_mutex_lock(&searchLock);
  dropMoreLocked();
  if (nTargets < SEARCH_TARGETS) {
    TargetSearch *a = &targets[nTargets++];
    snprintf(a->base,   sizeof a->base,   "%s", base ? base : "");
    snprintf(a->kind,   sizeof a->kind,   "%s", kind ? kind : "");
    snprintf(a->id,     sizeof a->id,     "%s", id ? id : "");
    snprintf(a->title, sizeof a->title, "%s", title ? title : "");
    snprintf(a->addon,  sizeof a->addon,  "%s", addon ? addon : "");
  }
  pthread_mutex_unlock(&searchLock);
}

// Queries ONE target. Returns how many items it read.
static int queryTarget(const TargetSearch *a, const char *term,
                         CatItem *output, int max) {
  char url[ADDON_REQ_MAX], esc[300];
  char *body;
  const char *p;
  int n = 0;
  urlEscape(term, esc, sizeof esc);
  snprintf(url, sizeof url, "%s/catalog/%s/%s/search=%s.json",
           a->base, a->kind, a->id, esc);
  // 6 s per target, like the web app (SEARCH_CATALOG_TIMEOUT 6500). A slow addon
  // does not freeze the screen: its row only appears when it arrives, and the
  // others are already there.
  { Uint32 t0 = SDL_GetTicks();
    // CACHED for five minutes: backspacing to a term already asked, or searching
    // it again, answers from memory instead of the network.
    body = net_download_cached(url, 6, 300);
    printf("[disc] search %s/%s \"%s\": %u ms%s\n", a->addon, a->kind, term,
           SDL_GetTicks() - t0, body ? "" : " (failed)");
    fflush(stdout); }
  if (!body) return 0;
  p = js_array(body, NULL, "metas");
  while (p && n < max) {
    const char *f = js_end(p);
    if (ofMeta(p, f, itemKindOf(a->kind), &output[n])) n++;
    p = js_next(f);
  }
  free(body);
  return n;
}

// --- a second try with the title spelt right --------------------------------
// The addons match words: Cinemeta finds "whale ridr" but answers "whalerider"
// with nothing, and neither do the others. IMDb's suggestion box does find it,
// so a target that came back empty asks that box what the owner meant and
// searches again with the real title.
//
// A suggestion is taken only when its title, squashed to letters and digits,
// CONTAINS the squashed term. That is exactly the missing-space case, and it is
// what keeps the box's other guesses out: for "whalerider" it also offers
// "Pale Rider", and for "thedarkknight" its first answer is "Halloween Family
// Fun". A real typo is not fixed here, but the addons already forgive those.
static void squash(const char *s, char *dst, size_t size) {
  size_t k = 0;
  for (; *s && k + 1 < size; s++) {
    unsigned char c = (unsigned char)*s;
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) dst[k++] = (char)c;
  }
  dst[k] = 0;
}

// One lookup per term, shared by every search thread: the first to need it
// holds the lock through the download and the others then read the answer.
static pthread_mutex_t fixLock = PTHREAD_MUTEX_INITIALIZER;
static char fixTerm[96], fixTitle[96];

static int correctedTerm(const char *term, char *dst, size_t size) {
  char sq[96];
  int ok;
  squash(term, sq, sizeof sq);
  if (strlen(sq) < 4) return 0;
  pthread_mutex_lock(&fixLock);
  if (strcmp(fixTerm, term)) {
    char url[400], esc[300], *body;
    snprintf(fixTerm, sizeof fixTerm, "%s", term);
    fixTitle[0] = 0;
    urlEscape(term, esc, sizeof esc);
    // The letter folder is IMDb's shard for the box; any letter answers.
    snprintf(url, sizeof url, "https://v3.sg.media-imdb.com/suggestion/x/%s.json", esc);
    body = net_download_cached(url, 5, 300);
    if (body) {
      const char *p = js_array(body, NULL, "d");
      while (p && !fixTitle[0]) {
        const char *f = js_end(p);
        char title[96], st[96];
        if (js_text(p, f, "l", title, sizeof title)) {
          squash(title, st, sizeof st);
          if (strstr(st, sq)) snprintf(fixTitle, sizeof fixTitle, "%s", title);
        }
        p = js_next(f);
      }
      free(body);
    }
    printf("[disc] search fix \"%s\" -> \"%s\"\n", term, fixTitle); fflush(stdout);
  }
  // A suggestion that only differs in case or punctuation would ask the same
  // question twice.
  ok = fixTitle[0] && strcasecmp(fixTitle, term);
  // A suggestion that merely CONTINUES the term is autocomplete, not a spelling
  // fix: "breaking" -> "Breaking Bad" asked a films catalogue a second time for
  // a series, a whole extra round before the row could settle. The fix is for
  // "whale ridr", where the letters typed are wrong, not unfinished.
  if (ok) {
    char sf[96];
    squash(fixTitle, sf, sizeof sf);
    if (!strncmp(sf, sq, strlen(sq))) ok = 0;
  }
  if (ok) snprintf(dst, size, "%s", fixTitle);
  pthread_mutex_unlock(&fixLock);
  return ok;
}

// --- popularity ---------------------------------------------------------------
// The addons answer in THEIR order, and they do not say how well known a title is:
// for "dropout" the Theranos series came fifth, under a 1970 film and an anime that
// merely have the word in them. IMDb's suggestion box does know. Every entry carries
// `rank`, IMDb's own popularity position (The Dropout #155, the 2006 "Dropout"
// #19337), and that is the signal the search screen weighs its matches with.
// It is the SAME request as the spelling fix above, through the same cache, so a
// term that needs both costs one round trip; it goes out as one more job of the
// search's own pool, in parallel with the addons, and is usually back first.
#define POP_MAX 12
static pthread_mutex_t popLock = PTHREAD_MUTEX_INITIALIZER;
static char popWanted[96];            // under searchLock: the term still to look up
static char popTerm[96];              // under popLock: the term `pop` answers
// The box's answer is also what the search screen SUGGESTS: it is built for a
// half-typed word ("dro" already lists The Dropout), ordered by fame, and back
// before the addons. Only films and series are kept — it also lists people,
// podcasts and games.
typedef struct { char id[16]; int rank; char title[96]; char kind[8]; int year; } PopEntry;
static PopEntry pop[POP_MAX];
static int nPop;

// IMDb's types onto the two the addons use; 0 for what is neither.
static int imdbKind(const char *qid, char *kind, size_t size) {
  if (!strcmp(qid, "movie") || !strcmp(qid, "tvMovie")) { snprintf(kind, size, "movie"); return 1; }
  if (!strcmp(qid, "tvSeries") || !strcmp(qid, "tvMiniSeries")) { snprintf(kind, size, "series"); return 1; }
  return 0;
}

static void fetchPopularity(const char *term) {
  char url[400], esc[300], *body;
  int n = 0, ok = 0;
  static PopEntry got[POP_MAX];   // one fetch at a time: popWanted hands out one job
  urlEscape(term, esc, sizeof esc);
  snprintf(url, sizeof url, "https://v3.sg.media-imdb.com/suggestion/x/%s.json", esc);
  body = net_download_cached(url, 5, 300);
  if (body) {
    const char *p = js_array(body, NULL, "d");
    ok = 1;
    while (p && n < POP_MAX) {
      const char *f = js_end(p);
      char qid[24] = "";
      double rank = js_num(p, f, "rank", 0.0);
      js_text(p, f, "qid", qid, sizeof qid);
      if (js_text(p, f, "id", got[n].id, sizeof got[n].id) &&
          !strncmp(got[n].id, "tt", 2) && imdbKind(qid, got[n].kind, sizeof got[n].kind) &&
          js_text(p, f, "l", got[n].title, sizeof got[n].title) &&
          (settings_adult_content() || !disc_looks_adult(got[n].title, NULL, NULL, NULL))) {
        got[n].rank = rank > 0.0 ? (int)rank : 0;
        got[n].year = (int)js_num(p, f, "y", 0.0);
        n++;
      }
      p = js_next(f);
    }
    free(body);
  }
  pthread_mutex_lock(&popLock);
  // A failed request leaves no answer for the term, so the screen falls back to
  // suggesting from the addons' own results instead of showing an empty list.
  if (ok) {
    memcpy(pop, got, sizeof pop[0] * (size_t)n);
    nPop = n;
    snprintf(popTerm, sizeof popTerm, "%s", term);
  }
  pthread_mutex_unlock(&popLock);
}

int disc_imdb_suggest_n(const char *term) {
  int n = -1;
  pthread_mutex_lock(&popLock);
  if (term && !strcmp(term, popTerm)) n = nPop;
  pthread_mutex_unlock(&popLock);
  return n;
}

int disc_imdb_suggest(const char *term, int i, char *title, size_t titleSize,
                      char *id, size_t idSize, char *kind, size_t kindSize, int *year) {
  int ok = 0;
  pthread_mutex_lock(&popLock);
  if (term && !strcmp(term, popTerm) && i >= 0 && i < nPop) {
    snprintf(title, titleSize, "%s", pop[i].title);
    snprintf(id, idSize, "%s", pop[i].id);
    snprintf(kind, kindSize, "%s", pop[i].kind);
    *year = pop[i].year;
    ok = 1;
  }
  pthread_mutex_unlock(&popLock);
  return ok;
}

int disc_search_popularity(const char *term, const char *id) {
  int k, rank = 0;
  if (!term || !id || strncmp(id, "tt", 2)) return 0;
  pthread_mutex_lock(&popLock);
  if (!strcmp(term, popTerm))
    for (k = 0; k < nPop; k++)
      if (!strcmp(pop[k].id, id)) { rank = pop[k].rank; break; }
  pthread_mutex_unlock(&popLock);
  return rank;
}

static void *threadSearch(void *arg) {
  (void)arg;
  for (;;) {
    TargetSearch a;
    char term[96];
    int mine, g;
    CatItem found[SEARCH_PER_TARGET];
    int n;

    pthread_mutex_lock(&searchLock);
    if (popWanted[0]) {
      snprintf(term, sizeof term, "%s", popWanted);
      popWanted[0] = 0;
      pthread_mutex_unlock(&searchLock);
      fetchPopularity(term);
      continue;
    }
    if (nextTarget >= nTargets || !searchRequest[0]) {
      threadsAlive--;
      pthread_mutex_unlock(&searchLock);
      return NULL;
    }
    mine = nextTarget++;
    a = targets[mine];
    g = generation;
    snprintf(term, sizeof term, "%s", searchRequest);
    pthread_mutex_unlock(&searchLock);

    n = queryTarget(&a, term, found, SEARCH_PER_TARGET);
    if (n == 0) {
      char fixed[96];
      if (correctedTerm(term, fixed, sizeof fixed))
        n = queryTarget(&a, fixed, found, SEARCH_PER_TARGET);
    }

    pthread_mutex_lock(&searchLock);
    // An old generation = the owner typed something else while this was coming
    // back. The result was born stale; discarding is cheaper than showing and
    // swapping.
    if (g == generation) {
      memcpy(resTarget[mine].items, found, sizeof(CatItem) * (size_t)n);
      resTarget[mine].n = n;
      resTarget[mine].generation = g;
      snprintf(searchTerm, sizeof searchTerm, "%s", term);
    }
    pthread_mutex_unlock(&searchLock);
  }
}

void disc_fetch(const char *term) {
  int k;
  if (!term) return;
  pthread_mutex_lock(&searchLock);
  if (!strcmp(term, searchRequest)) { pthread_mutex_unlock(&searchLock); return; }
  snprintf(searchRequest, sizeof searchRequest, "%s", term);
  snprintf(popWanted, sizeof popWanted, "%s", term);
  dropMoreLocked();   // Cinemeta was asked for the last term only
  generation++;
  nextTarget = 0;
  // It zeroes the count, not the items: the screen may be drawing the current
  // frame, and reading half an item would be worse than one row fewer.
  for (k = 0; k < SEARCH_TARGETS; k++) resTarget[k].n = 0;
  pthread_mutex_unlock(&searchLock);
  // Threads on demand: the ones already alive pick up the new targets themselves,
  // because they read `nextTarget` under the lock on every round.
  spawnSearchThreads();
}

int disc_search_generation(void) {
  int g;
  pthread_mutex_lock(&searchLock);
  g = generation;
  pthread_mutex_unlock(&searchLock);
  return g;
}

int disc_search_n_targets(void) { return nTargets; }

int disc_search_targets_generation(void) {
  int g;
  pthread_mutex_lock(&searchLock);
  g = targetsGeneration;
  pthread_mutex_unlock(&searchLock);
  return g;
}

int disc_search_target_n(int target, const char *term) {
  int n = 0;
  pthread_mutex_lock(&searchLock);
  if (target >= 0 && target < nTargets && term && !strcmp(term, searchTerm) &&
      resTarget[target].generation == generation)
    n = resTarget[target].n;
  pthread_mutex_unlock(&searchLock);
  return n;
}

const char *disc_search_target_title(int target) {
  return (target >= 0 && target < nTargets) ? targets[target].title : "";
}
const char *disc_search_target_addon(int target) {
  return (target >= 0 && target < nTargets) ? targets[target].addon : "";
}
const char *disc_search_target_base(int target) {
  return (target >= 0 && target < nTargets) ? targets[target].base : "";
}
const char *disc_search_target_kind(int target) {
  return (target >= 0 && target < nTargets) ? groupOf(targets[target].kind) : "";
}
const char *disc_search_target_item_kind(int target) {
  return (target >= 0 && target < nTargets) ? itemKindOf(targets[target].kind) : "";
}
const char *disc_search_target_id(int target) {
  return (target >= 0 && target < nTargets) ? targets[target].id : "";
}

int disc_search_target_item(int target, int i, CatItem *dst) {
  int ok = 0;
  pthread_mutex_lock(&searchLock);
  if (dst && target >= 0 && target < nTargets && i >= 0 && i < resTarget[target].n) {
    memcpy(dst, &resTarget[target].items[i], sizeof *dst);
    ok = 1;
  }
  pthread_mutex_unlock(&searchLock);
  return ok;
}

int disc_search_target_brief(int target, int i, char *title, size_t titleSize,
                             char *id, size_t idSize, char *meta, size_t metaSize) {
  int ok = 0;
  pthread_mutex_lock(&searchLock);
  if (target >= 0 && target < nTargets && i >= 0 && i < resTarget[target].n) {
    const CatItem *it = &resTarget[target].items[i];
    if (title) snprintf(title, titleSize, "%s", it->title);
    if (id)    snprintf(id, idSize, "%s", it->imdb);
    if (meta)  snprintf(meta, metaSize, "%s", it->meta);
    ok = 1;
  }
  pthread_mutex_unlock(&searchLock);
  return ok;
}

// Compatibility for anyone still asking "how many in total".
int disc_search_n(const char *term) {
  int k, t = 0;
  for (k = 0; k < nTargets; k++) t += disc_search_target_n(k, term);
  return t;
}


static int searching;
static pthread_t thread, threadEp;
static int epItem = -1, epTemp, threadEpAlive;

int disc_searching(void) {
  int v;
  pthread_mutex_lock(&searchLock);
  v = (threadsAlive > 0);
  pthread_mutex_unlock(&searchLock);
  return v;
}

// "XXX" as a word of its own, in capitals: how adult releases and parodies are
// titled ("This Ain't Game of Thrones XXX"). Capitals only, so the film "xXx"
// and its sequel are not caught.
static int titleAdult(const char *t) {
  const char *p;
  for (p = t; (p = strstr(p, "XXX")) != NULL; p += 3) {
    int before = p == t || !isalnum((unsigned char)p[-1]);
    int after = !isalnum((unsigned char)p[3]);
    if (before && after) return 1;
  }
  return 0;
}

// An adult title, for Settings' "Adult content". Nothing marks these reliably
// across addons: Cinemeta puts "Adult" in `genres` (only on /meta, its search
// results carry no genres), an adult addon has types of its own ("Porn"), and
// the title itself is the one sign every source shares.
int disc_looks_adult(const char *title, const char *kind, const char *genres,
                     const char *genresEnd) {
  if (title && titleAdult(title)) return 1;
  if (kind && (!strcasecmp(kind, "porn") || !strcasecmp(kind, "adult") ||
               !strcasecmp(kind, "xxx"))) return 1;
  if (genres && *genres == '"') {
    const char *g = genres;
    while (g && *g == '"' && (!genresEnd || g < genresEnd)) {
      const char *e = strchr(g + 1, '"');
      size_t n;
      if (!e) break;
      n = (size_t)(e - g - 1);
      if ((n == 5 && !strncasecmp(g + 1, "Adult", 5)) ||
          (n == 4 && !strncasecmp(g + 1, "Porn", 4))) return 1;
      g = e + 1;
      while (*g == ' ') g++;
      if (*g != ',') break;
      g++;
      while (*g == ' ') g++;
    }
  }
  return 0;
}

// A catalogue item built from a Stremio meta. Returns 1 if it was usable (it needs
// a name and some art).
static int ofMeta(const char *start, const char *end, const char *kind, CatItem *d) {
  char v[900];
  memset(d, 0, sizeof *d);
  if (!js_text(start, end, "name", d->title, sizeof d->title)) return 0;
  // Every catalogue, search and on-demand title comes through here, so this one
  // check keeps adult titles out of all of them while the setting is off.
  if (!settings_adult_content()) {
    const char *g = js_array(start, end, "genres");
    if (disc_looks_adult(d->title, kind, g, end)) return 0;
  }
  // The poster is the only mandatory one: without it the card is a grey rectangle.
  if (!js_text(start, end, "poster", d->poster, sizeof d->poster)) return 0;
  js_text(start, end, "background", d->backdrop, sizeof d->backdrop);
  js_text(start, end, "logo", d->logo, sizeof d->logo);
  // Off TMDB's `original` and onto the hero's rung — the measurement that says why,
  // and the reason this is no longer written out here, are in catalog.h. Done by
  // rewriting the URL and not by asking for another field because Cinemeta only
  // returns this one.
  cat_backdrop_shrink(d->backdrop, sizeof d->backdrop, CAT_BACKDROP_HERO_W);
  if (!d->backdrop[0]) snprintf(d->backdrop, sizeof d->backdrop, "%s", d->poster);

  if (!js_text(start, end, "imdb_id", d->imdb, sizeof d->imdb)) {
    // An addon's own id can be far longer than the field (see extid.h): read it
    // whole and keep a handle, rather than cutting it to 23 characters.
    char full[1200];
    if (js_text(start, end, "id", full, sizeof full)) {
      // A SERIES whose id has a colon of its own ("kitsu:48105") is kept behind
      // a handle even though it fits: its episodes are "<id>:<s>:<e>" all over
      // the app, cut back at the first colon (extid.h, extid_handle).
      if (!strcmp(kind, "series") && strncmp(full, "tt", 2) && strchr(full, ':'))
        extid_handle(full, d->imdb, sizeof d->imdb);
      else
        extid_store(full, d->imdb, sizeof d->imdb);
    }
  }
  snprintf(d->kind, sizeof d->kind, "%s", kind);

  { // genre: "Movie · Action · Drama"
    const char *g = js_array(start, end, "genres");
    char g1[48] = "", g2[48] = "";
    if (g) {
      const char *f1 = js_end(g);
      (void)f1;
      // text elements: copy straight out of the array
      { const char *p = g; int k = 0;
        while (p && k < 2) {
          char tmp[48]; size_t n = 0;
          if (*p != '"') break;
          p++;
          while (*p && *p != '"' && n + 1 < sizeof tmp) tmp[n++] = *p++;
          tmp[n] = 0;
          // Normalise HERE, on the way in: CatItem's `genre` field is used by
          // several screens and all of them would show the raw spelling if the
          // normalisation lived in the drawing.
          if (k == 0) snprintf(g1, sizeof g1, "%s", disc_genre_label(tmp));
          else        snprintf(g2, sizeof g2, "%s", disc_genre_label(tmp));
          k++;
          p++;
          while (*p == ' ') p++;
          if (*p != ',') break;
          p++;
          while (*p == ' ') p++;
        } }
    }
    snprintf(d->genre, sizeof d->genre, "%s%s%s%s%s",
             strcmp(kind, "series") ? "Movie" : "TV Show",
             g1[0] ? "  \xc2\xb7  " : "", g1,
             g2[0] ? "  \xc2\xb7  " : "", g2);
  }
  v[0] = 0;
  js_text(start, end, "releaseInfo", v, sizeof v);
  { char duration[24] = "";
    js_text(start, end, "runtime", duration, sizeof duration);
    // "2024–" becomes "2024": the dash of an ongoing series clutters the line.
    // BOTH spellings, because the catalogue is not all one addon: Cinemeta writes
    // the EN DASH ("2024\xe2\x80\x93", and "44 min" with a space), the TMDB addon
    // writes a plain ASCII hyphen ("2024-", and "44min" without one). Cutting only
    // the en dash left the hyphen on screen on every TMDB-sourced row.
    { char *tr = strstr(v, "\xe2\x80\x93"); if (!tr) tr = strchr(v, '-'); if (tr) *tr = 0; }
    snprintf(d->meta, sizeof d->meta, "%.20s%s%.20s", v,
             (v[0] && duration[0]) ? "  \xc2\xb7  " : "", duration); }
  js_text(start, end, "description", d->synopsis, sizeof d->synopsis);
  // DO NOT INVENT AN AGE RATING. There used to be a hard-coded `"14"` here, and the
  // effect was that EVERY title coming from the network showed a "14" badge —
  // Cinemeta does not send an age rating, and the fallback value became a constant
  // disguised as data, drawn with the same confidence as a real field.
  //
  // Empty is the honest answer: drawMetaBadge is already guarded by
  // `age_rating[0]` in the caller (detail.c), so the badge simply does not appear
  // while there is no value. What really fills it is TMDB's fact sheet in extras.c
  // (release_dates -> certification), which arrives later.
  d->age_rating[0] = 0;
  { double score = js_num(start, end, "imdbRating", 0.0);
    d->score = (int)(score * 10.0 + 0.5) / 1; }
  if (d->score > 99) d->score /= 10;
  return 1;
}

// Reads a catalogue (movie|series) from an addon and appends to the array.
static int readCatalog(const char *base, const char *kind, const char *id,
                       CatItem *output, int max, int count) {
  char url[ADDON_REQ_MAX];
  char *body;
  const char *p;
  int n = 0;
  snprintf(url, sizeof url, "%s/catalog/%s/%s.json", base, kind, id);
  // 8 s and not 25: an addon that is down held one of the three threads for 25 s,
  // and its row delays ALL the following ones because the assembly walks in order.
  // It is the same lesson already recorded in the texture cache — there the timeout
  // dropped from 25 to 8 for the same reason, with two dead URLs blocking both
  // decode threads. A catalogue that does not answer in 8 s is not going to answer.
  body = net_download_cached(url, 8, DISC_ADDON_TTL_S);
  if (!body) return 0;
  p = js_array(body, NULL, "metas");
  while (p && n < max && n < count) {
    const char *f = js_end(p);
    if (ofMeta(p, f, kind, &output[n])) n++;
    p = js_next(f);
  }
  free(body);
  return n;
}

// --- home rows: catalogues declared by the addons ----------------------------
// This replaces the fixed PREF list of four catalogues. The web app has no fixed
// row: each row is a catalogue declared in an addon's manifest, and the
// order/visibility/name come from `homeCatalogPrefs`. See the long comment in
// catalog.h, which carries the sortAndFilterRowsInternal algorithm.

// A ceiling on the catalogues declared across ALL the addons.
//
// It was 64, and Xperience alone declares 64 — the loop's `nDecl < DECL_MAX`
// stopped there, and AIOStreams and Akashi TV never even had their manifests read.
// Neither their rows appeared on the home nor did their search catalogues exist:
// the app behaved as though the owner had installed a single addon. The symptom
// that arrived first was the search ("it doesn't search all the catalogues"), but
// the ceiling was cutting everything.
#define DECL_MAX 256
// How many items each row shows. The home draws at most MAX_CARDS (12) and
// fetching more is traffic nobody sees.
#define MAX_PER_ROW 12

static CatRow filtersBuilt[CAT_FILTER_MAX];
static int nRowsBuilt;

typedef struct {
  char key[192];      // homeCatalogKey:        <addonId>_<tipo>_<catalogoId>
  char disable[352];  // homeCatalogDisableKey: <base>_<tipo>_<catalogoId>_<nome>
  char title[96];
  char kind[8];
  char id[96];
  const char *base;
  // 1 when the catalogue accepts SEARCH. The manifest declares that in
  // `extra: [{name:"search"}]` (the new format) or `extraSupported: ["search"]`
  // (the old one) — the owner's addons use both.
  int searchable;
  char nameAddon[64];   // "Xperience", for the "from <addon>" line in the result
} Decl;

// EVERY CATALOGUE EVERY ADDON DECLARES, with the name its manifest gives it.
//
// It lived inside build() as a function-local static, which was fine while the
// only consumer was the row builder standing over it. It is at file scope now
// because disc_catalog_title reads it from another screen entirely — see the
// note there for why the home's ROWS were not a good enough answer.
//
// static: 256 entries pass 200 KB, and that does not fit comfortably on a
// thread's stack. build() runs once and on a single thread, so there is no
// reentrancy for this to break.
static Decl decls[DECL_MAX];
static int  nDecl;

// A copy for the Home rows editor, on the main thread. A build in flight may be
// rewriting the array; the worst that does is one stale name in a list the
// person is about to read, and the next opening has the fresh one.
int disc_decls_copy(DiscDecl *out, int max) {
  int i, n = nDecl < max ? nDecl : max;
  for (i = 0; i < n; i++) {
    snprintf(out[i].key, sizeof out[i].key, "%s", decls[i].key);
    snprintf(out[i].title, sizeof out[i].title, "%s", decls[i].title);
    snprintf(out[i].kind, sizeof out[i].kind, "%s", decls[i].kind);
    snprintf(out[i].id, sizeof out[i].id, "%s", decls[i].id);
    snprintf(out[i].nameAddon, sizeof out[i].nameAddon, "%s", decls[i].nameAddon);
  }
  return n;
}

// The manifest's name for one catalogue, or "" when no installed addon declares
// it. Matched on the ADDRESS and the ID; `kind` only breaks a tie.
//
// THE KIND IS NOT PART OF THE KEY, and that is deliberate. A collection source
// carries the type the COLLECTION wants ("anime", "all"), while a manifest
// declares the type the ADDON serves — AIOMetadata's MAL catalogues are declared
// "movie" and appear in collections as "anime". Keyed on the kind, every one of
// those missed and fell back to showing a raw id. Catalogue ids are unique
// within an addon, so the address and the id are already the whole key.
const char *disc_catalog_title(const char *base, const char *kind,
                               const char *catId) {
  int i, fallback = -1;
  if (!base || !*base || !catId || !*catId) return "";
  for (i = 0; i < nDecl; i++) {
    if (strcmp(decls[i].id, catId)) continue;
    if (!decls[i].base || strcmp(decls[i].base, base)) continue;
    if (kind && *kind && !strcmp(decls[i].kind, kind)) return decls[i].title;
    if (fallback < 0) fallback = i;
  }
  return fallback >= 0 ? decls[fallback].title : "";
}

// The owner's preferences, the local equivalent of `homeCatalogPrefs`. A text file
// because the web app's is another process's localStorage — the same reason that
// already held for progress: that file belongs to whoever keeps it open, and
// writing to it from outside would corrupt its state.
//
//   order    <key>
//   off      <key-or-disable-key>
//   title    <key><TAB><title>
// 64 was not enough: an account with AIOMetadata alone declares 151 catalogues,
// and the saved order covers ALL of them. Cut at 64, the owner's order applied
// only to the start of the list and the rest fell back to the manifest's order —
// which showed up as "the home ignores what I configured".
#define PREF_MAX 256
static char prefOrder[PREF_MAX][192];   static int nPrefOrder;
static char prefOff[PREF_MAX][352];     static int nPrefOff;
static struct { char key[192], title[96]; } prefTitle[PREF_MAX];
static int nPrefTitle;

// 1 when the preferences came from the ACCOUNT. The account wins over the local
// file, as on the web, where the dedicated blob wins over the copy that travels
// inside the profile blob.
static int prefsFromAccount;

void disc_prefs_begin(void) {
  nPrefOrder = nPrefOff = nPrefTitle = 0;
  prefsFromAccount = 0;
}

void disc_prefs_add(const char *key, int enabled, const char *customTitle) {
  if (!key || !*key) return;
  // THE ORDER IS THE ARRIVAL ORDER. The server already sends the items in the
  // sequence the person chose (the `order` field is their index), so sorting
  // again here would only create a second opinion about the same thing.
  if (nPrefOrder < PREF_MAX) snprintf(prefOrder[nPrefOrder++], 192, "%s", key);
  if (!enabled && nPrefOff < PREF_MAX) snprintf(prefOff[nPrefOff++], 352, "%s", key);
  if (customTitle && *customTitle && nPrefTitle < PREF_MAX) {
    snprintf(prefTitle[nPrefTitle].key, 192, "%s", key);
    snprintf(prefTitle[nPrefTitle].title, 96, "%s", customTitle);
    nPrefTitle++;
  }
}

// Reading the preferences, for whoever assembles the rows.
//
// The account's ordered list mixes CATALOGUES and COLLECTIONS, and this file can
// only resolve catalogues — collections exist only for home.c. So the order is
// exposed raw instead of applied here: the home is what can match both kinds,
// and it needs the whole sequence, gaps and all.
int disc_prefs_n(void) { return nPrefOrder; }

const char *disc_prefs_key(int i) {
  return (i >= 0 && i < nPrefOrder) ? prefOrder[i] : "";
}

int disc_prefs_hidden(const char *key) {
  int i;
  if (!key || !*key) return 0;
  for (i = 0; i < nPrefOff; i++) if (!strcmp(prefOff[i], key)) return 1;
  return 0;
}

const char *disc_prefs_title(const char *key) {
  int i;
  if (!key || !*key) return NULL;
  for (i = 0; i < nPrefTitle; i++)
    if (!strcmp(prefTitle[i].key, key)) return prefTitle[i].title;
  return NULL;
}

void disc_prefs_insert(int index, const char *key, int enabled) {
  if (!key || !*key || nPrefOrder >= PREF_MAX) return;
  if (index < 0) index = 0;
  if (index > nPrefOrder) index = nPrefOrder;
  memmove(prefOrder[index + 1], prefOrder[index], 192 * (size_t)(nPrefOrder - index));
  snprintf(prefOrder[index], 192, "%s", key);
  nPrefOrder++;
  if (!enabled && nPrefOff < PREF_MAX) snprintf(prefOff[nPrefOff++], 352, "%s", key);
}

// Where `key` sits in the owner's order; -1 when the order does not name it.
static int prefIndex(const char *key) {
  int i;
  for (i = 0; i < nPrefOrder; i++) if (!strcmp(prefOrder[i], key)) return i;
  return -1;
}

void disc_prefs_end(void) {
  prefsFromAccount = nPrefOrder > 0;
  printf("[disc] account row prefs: %d ordered, %d disabled, %d renamed\n",
         nPrefOrder, nPrefOff, nPrefTitle);
  fflush(stdout);
}

static void readPrefs(void) {
  char path[600], line[600];
  FILE *f;
  // THE ACCOUNT WINS OVER THE FILE. Clearing here would wipe what the sync just
  // delivered, and the home would fall back to the manifest's order with nothing
  // to show for it.
  if (prefsFromAccount) return;
  nPrefOrder = nPrefOff = nPrefTitle = 0;
  if (!dirArtDisc[0]) return;
  snprintf(path, sizeof path, "%s/rows.txt", dirArtDisc);
  f = fopen(path, "r");
  if (!f) return;
  while (fgets(line, sizeof line, f)) {
    char *end = line + strlen(line);
    char *arg;
    while (end > line && (end[-1] == '\n' || end[-1] == '\r')) *--end = 0;
    if (!line[0] || line[0] == '#') continue;
    arg = strchr(line, ' ');
    if (!arg) continue;
    *arg++ = 0;
    while (*arg == ' ') arg++;
    if (!strcmp(line, "order") && nPrefOrder < PREF_MAX) {
      snprintf(prefOrder[nPrefOrder++], 192, "%s", arg);
    } else if (!strcmp(line, "off") && nPrefOff < PREF_MAX) {
      snprintf(prefOff[nPrefOff++], 352, "%s", arg);
    } else if (!strcmp(line, "title") && nPrefTitle < PREF_MAX) {
      char *tab = strchr(arg, '\t');
      if (!tab) continue;
      *tab++ = 0;
      snprintf(prefTitle[nPrefTitle].key, 192, "%s", arg);
      snprintf(prefTitle[nPrefTitle].title, 96, "%s", tab);
      nPrefTitle++;
    }
  }
  fclose(f);
  printf("[disc] row prefs: %d ordered, %d disabled, %d renamed\n",
         nPrefOrder, nPrefOff, nPrefTitle);
}

// The check is against TWO keys, as in the web app: whoever turns it off from the
// settings screen writes the disable key (which carries the base URL and the
// name), and whoever turns it off from the ordering writes the short key.
static int off(const Decl *d) {
  int i;
  for (i = 0; i < nPrefOff; i++)
    if (!strcmp(prefOff[i], d->key) || !strcmp(prefOff[i], d->disable)) return 1;
  return 0;
}

// formatCatalogRowTitle (js/ui/screens/home/homeUtils.js:62): a capital first
// letter and, if the name does NOT already end with the type's label, " - <type>".
// That is why the home shows "For You - Movie" and not "for you".
static void formatTitle(const char *name, const char *kind, char *dst, size_t size) {
  const char *label = strcmp(kind, "series") ? "Movie" : "Series";
  size_t ln = strlen(name), lr = strlen(label);
  int alreadyHas = 0;
  if (!name[0]) { snprintf(dst, size, "%s", label); return; }
  if (ln >= lr && !strcasecmp(name + ln - lr, label)) alreadyHas = 1;
  if (alreadyHas) snprintf(dst, size, "%s", name);
  else       snprintf(dst, size, "%s - %s", name, label);
  if (dst[0] >= 'a' && dst[0] <= 'z') dst[0] = (char)(dst[0] - 32);
}

// The host of a URL, so it can be LOGGED without leaking a secret. An addon's
// path carries the debrid key and the owner's token; the host does not. A log
// nobody can show to anyone ends up being a log nobody reads.
static void hostOf(const char *url, char *dst, size_t size) {
  const char *a = strstr(url ? url : "", "://");
  const char *b;
  size_t n;
  a = a ? a + 3 : (url ? url : "");
  b = strchr(a, '/');
  n = b ? (size_t)(b - a) : strlen(a);
  if (n >= size) n = size - 1;
  memcpy(dst, a, n);
  dst[n] = 0;
}

// THE LAST GOOD MANIFEST, KEPT ON DISK. AIOMetadata builds its manifest (151
// catalogues for the owner) on the first request after its own cache expires:
// MEASURED 2026-11-04, 27.8 s cold and 0.25 s warm. The 20 s timeout here lost
// that race on every cold start, and the home came up without a single one of
// its rows — "NO RESPONSE" in the log, nothing on screen to say why.
//
// So each manifest that arrives is saved, one file per URL, and the timeout
// depends on whether there is one to fall back on: with a saved copy the server
// gets MANIFEST_WAIT_SAVED_S and then the copy stands in (the request still warms
// the server for next time); with none — the first run — it gets the long wait,
// since without it there are no rows at all.
#define MANIFEST_WAIT_SAVED_S  8
#define MANIFEST_WAIT_FIRST_S 45
static void manifestSavedName(const char *url, char *dst, size_t size) {
  unsigned h = 2166136261u;   // FNV-1a: the URL carries the addon's config, and
  const unsigned char *c;     // it is far too long for a file name
  for (c = (const unsigned char *)url; *c; c++) { h ^= *c; h *= 16777619u; }
  snprintf(dst, size, "manifest-%08x.json", h);
}

// Le <base>/manifest.json e acrescenta os catalogos declarados.
static int readManifest(const char *base, Decl *output, int max) {
  char url[ADDON_REQ_MAX], addonId[96] = "", name[96], kind[24], id[96];
  char host[128];
  char *body;
  const char *p, *end;
  int n = 0;
  snprintf(url, sizeof url, "%s/manifest.json", base);
  hostOf(url, host, sizeof host);
  { char saved[40];
    char *copy;
    manifestSavedName(url, saved, sizeof saved);
    copy = data_read(saved);
    body = net_download_cached(url, copy ? MANIFEST_WAIT_SAVED_S : MANIFEST_WAIT_FIRST_S,
                               DISC_ADDON_TTL_S);
    if (body && body[0] == '{' && strstr(body, "\"id\"")) {
      if (!copy || strcmp(copy, body)) data_write(saved, body);
    } else if (!body && copy) {
      printf("[disc] manifest %s: no answer in %d s, using the saved copy\n",
             host, MANIFEST_WAIT_SAVED_S);
      body = copy; copy = NULL;
    }
    free(copy); }
  // WHY THIS IS LOGGED. An addon that does not answer, or answers something with
  // no "catalogs", produced exactly the same visible result as an addon that
  // simply has no catalogues: the home fell back to the packaged catalogue and
  // nobody could tell which of the two had happened. "0 catalogues declared" is
  // the total; these lines say WHO contributed zero, and why.
  if (!body) {
    printf("[disc] manifest %s: NO RESPONSE (network, TLS or 404)\n", host);
    fflush(stdout);
    return 0;
  }
  end = body + strlen(body);
  js_text(body, end, "id", addonId, sizeof addonId);
  // The id is REMEMBERED on the addon. This is the only place in the app where a
  // base and an id meet, and it is how the owner's collection sources — which
  // reference catalogues by addonId — find the address to fetch from.
  addons_note_id(base, addonId);
  // And what it answers for, so a title is only asked of the addons that can
  // know it (addons.h, addons_note_manifest).
  addons_note_manifest(base, body);
  // An adult addon with Settings' "Adult content" off contributes nothing: no
  // rows, no search target, no genres.
  if (addons_adult_base(base) && !settings_adult_content()) {
    printf("[disc] manifest %s: adult addon, left out (Adult content is off)\n", host);
    fflush(stdout);
    free(body);
    return 0;
  }
  p = js_array(body, end, "catalogs");
  // No `n < max` in the condition: the row array may fill up, but the sweep carries
  // on to the end of the manifest because the SEARCH catalogues tend to be at the
  // end of it (Xperience puts its at 603/604 of 605). What stops recording is the
  // `if (n < max)` inside.
  while (p) {
    const char *f = js_end(p);
    kind[0] = id[0] = name[0] = 0;
    js_text(p, f, "type", kind, sizeof kind);
    js_text(p, f, "id",   id,   sizeof id);
    js_text(p, f, "name", name, sizeof name);
    // With no type or no id there is no way to build the catalogue's URL; and a
    // catalogue that does not answer is worse than one row fewer.
    if (kind[0] && id[0]) {
      Decl local, *d;
      // The array is full: use a scratch Decl only to decide/register the search.
      d = (n < max) ? &output[n] : &local;
      memset(d, 0, sizeof *d);
      d->base = base;
      // SEARCH: it looks for "search" inside THIS catalogue's `extra`/
      // `extraSupported` block (the range [p,f) is its own object, so it does not
      // leak into its neighbour).
      //
      // Films and series only. Akashi declares search on `event` and `channel` too,
      // and AIOStreams on `collections` — types this app has no screen for. Querying
      // them would be traffic that turns into nothing.
      { const char *ex = strstr(p, "\"extra\"");
        if (!ex || ex >= f) ex = strstr(p, "\"extraSupported\"");
        if (ex && ex < f) {
          const char *sc = strstr(ex, "\"search\"");
          if (sc && sc < f) d->searchable = 1;
        }
        // An ADULT addon's own type is searched too ("Porn"): its results open
        // like any other title now that the id and the type reach the addon
        // intact, and Search heads them with the type's name. Only an adult
        // addon's: opening it to every addon let AIOMetadata's "anime.movie"
        // search in, cut by `kind[8]` to "anime.m" — in the request and as the
        // results' heading — and its "other" AI search with it.
        // Films, series and ANIME (AIOMetadata's "anime.series"/"anime.movie",
        // whose results are stored as series and films: itemKindOf). An ADULT
        // addon's own type is searched too ("Porn"). Anything else stays out —
        // "other" (an AI search), "collection", channels, events — and so does a
        // type too long for `kind`, which would be cut in the request.
        if (strcmp(kind, "movie") && strcmp(kind, "series") &&
            strcmp(kind, "anime.series") && strcmp(kind, "anime.movie") &&
            (!addons_adult_base(base) || strlen(kind) + 1 >= sizeof kind))
          d->searchable = 0;
        // GENRES, from the same `extra` block and while it is still in hand.
        // The shape is `[{"name":"genre","options":["Action",...]}, ...]`, so
        // walk the entries and take the options of the one that says genre.
        // `isRequired` is ignored on purpose: a catalogue that INSISTS on a
        // genre still lists the ones it accepts, and the picker is what the
        // owner uses to satisfy it.
        if (ex && ex < f) {
          const char *entry = js_array(ex, f, "extra");
          for (; entry && entry < f; entry = js_next(js_end(entry))) {
            const char *stop = js_end(entry);
            char nameExtra[24] = "";
            if (!stop || stop > f) break;
            js_text(entry, stop, "name", nameExtra, sizeof nameExtra);
            if (strcmp(nameExtra, "genre")) continue;
            { const char *opt = js_array(entry, stop, "options");
              if (opt) disc_catalog_genres(base, kind, id, opt, stop); }
            break;
          }
        }
        // Register HERE, and not afterwards by sweeping the Decl array.
        //
        // Xperience declares 605 catalogues and puts its two SEARCH ones in the
        // LAST two positions (603 and 604). Any ceiling on the home's row array —
        // 64, 256, whatever number — cuts exactly the catalogues the search cares
        // about. The two subjects have no reason to share a limit: it is 16 search
        // targets against hundreds of rows.
        if (d->searchable) {
          char label[96], nameAddon[96] = "";
          js_text(body, end, "name", nameAddon, sizeof nameAddon);
          formatTitle(name, kind, label, sizeof label);
          disc_target_search(base, kind, id, label,
                          nameAddon[0] ? nameAddon
                                       : (addonId[0] ? addonId : "addon"));
        } }
      snprintf(d->kind, sizeof d->kind, "%s", kind);
      snprintf(d->id,   sizeof d->id,   "%s", id);
      snprintf(d->key, sizeof d->key, "%s_%s_%s",
               addonId[0] ? addonId : base, kind, id);
      snprintf(d->disable, sizeof d->disable, "%s_%s_%s_%s", base, kind, id, name);
      formatTitle(name, kind, d->title, sizeof d->title);
      // A readable addon name, for the "from <addon>" line under the results row's
      // title. The manifest has `name`; without it the id stands in.
      { char an[96] = "";
        js_text(body, end, "name", an, sizeof an);
        snprintf(d->nameAddon, sizeof d->nameAddon, "%s",
                 an[0] ? an : (addonId[0] ? addonId : "addon")); }
      if (n < max) n++;
    }
    p = js_next(f);
  }
  { size_t bytes = strlen(body);
    const char *has = js_array(body, end, "catalogs");
    if (!has)
      printf("[disc] manifest %s: %u bytes, NO \"catalogs\" array\n",
             host, (unsigned)bytes);
    else
      printf("[disc] manifest %s: %u bytes, %d catalogue(s) usable\n",
             host, (unsigned)bytes, n);
    fflush(stdout); }
  free(body);
  return n;
}

// --- READING THE CATALOGUES IN PARALLEL --------------------------------------
//
// It used to be up to 16 GETs IN SERIES, with a 25 s timeout each. Measured on the
// Mac: 8.7 s between the first row appearing (4.0 s) and the catalogue being
// complete (12.8 s), and on the TV it is worse. They are INDEPENDENT requests —
// nothing in readCatalog/ofMeta touches shared state (the genre table is const),
// and net_download already runs on three threads in the search.
//
// THE ROW ORDER HAS TO BE PRESERVED: it comes from art/rows.txt and is the owner's
// preference. So the threads each write into THEIR OWN bucket and whoever
// assembles walks in order, waiting for bucket k to be ready. The result is the
// same order as before, with the time of the LARGEST request instead of the SUM.
// SIX, not three. MEASURED on the C3 (2026-09-24): ~22 aiometa catalogues at
// 150-250 ms each ran three at a time from 1.3 s to 2.9 s after launch. Six is
// what a browser opens per host, and the connections come from net.c's pool.
#define CAT_THREADS 6

typedef struct {
  const Decl *d;
  CatItem items[MAX_PER_ROW];
  int  n;
  int  ready;
  // The assembly rebuilds the catalogue from every ready bucket on each pass,
  // so a row would otherwise be logged once per pass. This keeps one line per
  // row, which is what the log is read for.
  int  logged;
} TaskCat;

static TaskCat *tasks;
static int  nTasks, nextTask;
static pthread_mutex_t catLock = PTHREAD_MUTEX_INITIALIZER;
// Signalled for every bucket that becomes ready. It replaces the SDL_Delay(10)
// the assembly used to wait for row k with: that loop slept even when the row
// had already arrived and — worse — only ever looked at row k, so one slow row
// held back every row already finished behind it.
static pthread_cond_t  catCond = PTHREAD_COND_INITIALIZER;

static void *threadCatalog(void *u) {
  (void)u;
  for (;;) {
    int mine, got;
    const Decl *d;
    pthread_mutex_lock(&catLock);
    if (nextTask >= nTasks) { pthread_mutex_unlock(&catLock); return NULL; }
    mine = nextTask++;
    d = tasks[mine].d;
    pthread_mutex_unlock(&catLock);

    got = readCatalog(d->base, d->kind, d->id, tasks[mine].items,
                      MAX_PER_ROW, MAX_PER_ROW);

    pthread_mutex_lock(&catLock);
    tasks[mine].n = got;
    tasks[mine].ready = 1;
    pthread_cond_signal(&catCond);
    pthread_mutex_unlock(&catLock);
  }
}

// They were read one at a time, on the assembly thread, before any catalogue:
// with the owner's addons that is several GETs in series, and NOTHING else
// happened until the last one answered. They are independent requests against
// different hosts, and readManifest touches no shared state without a lock:
// disc_target_search already takes searchLock, and addons_note_id writes the
// entry matched by `base`, which is unique per addon.
//
// THE ADDON ORDER HAS TO BE PRESERVED: it is what defines the default row order
// before preferences are applied. So each thread fills its OWN bucket and the
#define MANIFEST_THREADS 4

typedef struct {
  const char *base;
  Decl *out;    // DECL_MAX entries; see the note on the size in manifestsStart
  int n;
} TaskManifest;

static TaskManifest *manTasks;
static int nManTasks, nextManTask, nManThreads;
static pthread_t manThreads[MANIFEST_THREADS];
static pthread_mutex_t manLock = PTHREAD_MUTEX_INITIALIZER;

static void *threadManifest(void *u) {
  (void)u;
  for (;;) {
    int mine;
    pthread_mutex_lock(&manLock);
    if (nextManTask >= nManTasks) { pthread_mutex_unlock(&manLock); return NULL; }
    mine = nextManTask++;
    pthread_mutex_unlock(&manLock);
    if (manTasks[mine].out)
      manTasks[mine].n = readManifest(manTasks[mine].base, manTasks[mine].out,
                                      DECL_MAX);
  }
}

// Fires the manifest reads off and RETURNS. The caller goes on with other work
// and calls manifestsJoin afterwards.
static void manifestsStart(void) {
  int i, q;
  nManTasks = 0; nextManTask = 0; nManThreads = 0;
  manTasks = calloc((size_t)(addons_n() > 0 ? addons_n() : 1), sizeof(TaskManifest));
  if (!manTasks) return;
  for (i = 0; i < addons_n(); i++) {
    if (!addons_has_catalog(i)) continue;
    // The bucket holds DECL_MAX and not a share of the total because ONE addon
    // can declare more catalogues than the whole array (Xperience declares
    // 605), and the cut has to happen at the join, in addon order, exactly as
    // it did when the reading was serial. That is ~200 KB per addon, alive only
    // while the manifests are being read.
    manTasks[nManTasks].base = addons_base(i);
    manTasks[nManTasks].out  = malloc(sizeof(Decl) * DECL_MAX);
    nManTasks++;
  }
  for (q = 0; q < MANIFEST_THREADS && q < nManTasks; q++)
    if (pthread_create(&manThreads[nManThreads], NULL, threadManifest, NULL) == 0)
      nManThreads++;
}

// Waits for the manifests and joins the buckets IN ADDON ORDER, applying the
// same ceiling the serial loop applied. Returns how many Decl it wrote.
static int manifestsJoin(Decl *output, int max) {
  int n = 0, k, q;
  if (!manTasks) return 0;
  // With NO thread at all (pthread_create failed on every one), read serially
  // on this thread: worse performance, same result.
  if (!nManThreads && nManTasks > 0) threadManifest(NULL);
  for (q = 0; q < nManThreads; q++) pthread_join(manThreads[q], NULL);
  for (k = 0; k < nManTasks; k++) {
    int got = manTasks[k].n;
    if (got > max - n) got = max - n;
    if (got > 0) {
      memcpy(output + n, manTasks[k].out, sizeof(Decl) * (size_t)got);
      n += got;
    }
    free(manTasks[k].out);
  }
  free(manTasks); manTasks = NULL;
  nManTasks = 0; nManThreads = 0; nextManTask = 0;
  return n;
}

// --- "CONTINUE WATCHING": THE TWO SOURCES, MERGED ----------------------------
//
// THE DEFECT. This row used to be built exclusively from Trakt:
//     nResume = trakt_resume(lote, 8);
// so with Trakt linked, the progress of the NUVIO ACCOUNT — which is what
// arrives from the person's phone, lands in progress.txt through sync.c, and is
// the only record this TV keeps of what was watched HERE — was simply never
// read. Both halves of the report are that one line:
//   "I watch on my phone and it does not show up in Continue watching on the TV"
//     -> the record existed on disk and nothing ever looked at it;
//   "films and series I never watched appear there"
//     -> those came from Trakt's /sync/playback, which keeps every resume point
//        any Trakt client ever recorded, and this path applied none of the
//        1%-to-90% limits the local side always did.
//
// WHY MERGING IS THE RIGHT ANSWER rather than picking a source: the two answer
// the same question about DIFFERENT universes. Trakt knows what was watched in
// any Trakt client; the Nuvio account knows what was watched on Nuvio devices.
// Picking one throws away half the history, in whichever direction. Dedupe by
// work and order by the most recent instant, and the row becomes what was
// actually being watched, wherever it was watched.
//
// WHEN THE TWO DISAGREE ABOUT ONE TITLE, THE MORE RECENT WINS — and both sides
// now know their instant: the Trakt item from `paused_at`, the local one from
// the last column of progress.txt. An entry from before that column existed
// reports 0 and orders after everything that knows its own instant, which is
// the honest placement: unknown is not the same as old.
#define CONT_MAX 8

// The window for TRAKT's half. /sync/playback keeps every resume point any Trakt
// client ever recorded, including entries sitting at 0% that something else
// opened once, and it reports a percentage with no position behind it — so the
// only floor available on that side is the percentage, and it stays.
//
// THE LOCAL HALF NO LONGER SHARES IT. A line in progress.txt exists because
// playback happened on a Nuvio device; there is no junk there to filter, and the
// 1% floor was making the local source pay for the Trakt source's dirt. Worse, a
// percentage floor asks a different thing of every runtime: 1% of a 110-minute
// film is 66 seconds and 1% of a 22-minute episode is 13, so a film someone sat
// down to and left after a minute was dropped while a mis-tapped episode was
// kept. The web app applies no such floor — shouldTreatAsInProgressForContinue-
// Watching falls through to hasWatchProgressStarted, which is `positionMs > 0`
// (js/domain/model/watchProgress.js) — so neither does this now. See
// startedLocal below; the 90% ceiling is the only cut both halves still share.
static int inProgress(int pct) { return pct >= 1 && pct < 90; }

// The local half's rule: a position was recorded and the title is not finished.
// cat_pct reports at least 1 for any position above zero, so this is the port of
// the web app's fall-through, not a second threshold.
static int startedLocal(int pct) { return pct >= 1 && pct < 90; }

// 1 when the two items are the SAME WORK. Only the part before the ':' counts:
// "tt123:4:9" and "tt123:1:2" are two episodes of one series, and the row shows
// the series once.
static int sameWork(const char *a, const char *b) {
  size_t la, lb;
  const char *ca, *cb;
  if (!a || !b || !*a || !*b) return 0;
  ca = strchr(a, ':'); cb = strchr(b, ':');
  la = ca ? (size_t)(ca - a) : strlen(a);
  lb = cb ? (size_t)(cb - b) : strlen(b);
  return la && la == lb && !strncmp(a, b, la);
}

// "Continue watching" from the LOCAL progress record, in the same shape
// trakt_resume returns: id (with the episode composed in for a series), kind,
// percentage, season/episode — and the art comes from Cinemeta through the same
// decorator. Most recent first, which is the order cat_progress_read gives.
static int resumeLocal(CatItem *output, int max) {
  static CatProgress regs[CAT_PROGRESS_MAX];
  int k, i, n = 0;
  k = cat_progress_read(regs, CAT_PROGRESS_MAX);
  for (i = 0; i < k && n < max; i++) {
    const CatProgress *r = &regs[i];
    CatItem *d;
    int pct, j, repeated = 0;
    if (r->durationSeg < 60.0) continue;
    pct = cat_pct(r->posSeg, r->durationSeg);
    if (!startedLocal(pct)) continue;
    // A series with several episodes recorded enters ONCE, at the most recent —
    // and the list is already ordered, so the first one seen is that one.
    for (j = 0; j < n; j++)
      if (sameWork(output[j].imdb, r->imdb)) { repeated = 1; break; }
    if (repeated) continue;
    d = &output[n];
    memset(d, 0, sizeof *d);
    d->progress = pct;
    d->remainingMin = (int)((r->durationSeg - r->posSeg) / 60.0 + 0.5);
    // The instant is already in the record: stamping it here saves a lookup
    // later and, more to the point, survives the compaction inside
    // trakt_decorate_batch. See resumedMs in catalog.h.
    d->resumedMs = r->lastWatchedMs;
    if (r->episode > 0) {
      d->season = r->season;
      d->episode = r->episode;
      snprintf(d->imdb, sizeof d->imdb, "%s:%d:%d", r->imdb,
               r->season ? r->season : 1, r->episode);
      snprintf(d->kind, sizeof d->kind, "series");
    } else {
      snprintf(d->imdb, sizeof d->imdb, "%s", r->imdb);
      snprintf(d->kind, sizeof d->kind, "movie");
    }
    n++;
  }
  n = trakt_decorate_batch(output, n);
  if (n) printf("[disc] continue watching, local: %d\n", n);
  return n;
}

// --- "NEXT UP": THE EPISODE THAT FOLLOWS THE ONE THAT FINISHED ---------------
//
// THE DEFECT. A record enters "Continue watching" only while it sits between 1%
// and 90%, so the moment an episode FINISHES the series leaves the row
// altogether. Watch South Park S12E14 to the end and the row does not move on to
// E15 — it drops South Park, and the way back into the series is to find it and
// open the episode list by hand. That is the second half of the report; the
// first half was the ordering, which is the instant column above.
//
// The web app calls this Next Up and builds it in two steps: the most recent
// FINISHED episode of a series becomes a SEED (selectNextUpProgressCandidates),
// and the seed is resolved against the series' episode list into the first
// following episode that has not been watched (resolveNextUpEpisode,
// homeScreen.js). This is that, with the same rules.
//
// IT CARRIES THE SEED'S INSTANT. The web sorts the in-progress items and the
// next-up ones together by `updatedAt`, the next-up entry inheriting it from the
// episode that finished (sortContinueWatchingItemsForDisplay), so a series
// finished ten minutes ago lands at the front of the row rather than behind
// everything already in progress. That is what "South Park first, with the next
// episode on it" means, and appending next-up after the in-progress half would
// not deliver it.
// AS MANY AS THE ROW HOLDS (CONT_MAX). It was 4, so with five series finished
// recently the oldest lost its next-up card although the row had room for it.
#define NEXTUP_MAX 8

// One seed and its answer. The download is per series and there are at most
// NEXTUP_MAX of them, so each gets a thread rather than a queue: the pool
// machinery below would be longer than the work it schedules.
typedef struct {
  char imdb[24];           // the WORK
  int  season, episode;    // the episode that FINISHED — the anchor
  long long ms;            // when it finished; the next-up card inherits it
  int  found, nextS, nextE;
  long long airs;          // the found episode's release, 0 once it is out
  int  failed;             // the episode list did not arrive: not an answer
} NextUp;


// Today in UTC as "YYYY-MM-DD". Cinemeta's `released` is ISO-8601 in UTC, so
// comparing the first ten characters as text answers "has it come out yet"
// without parsing either side into a time_t.
static void todayUtc(char *out, size_t size) {
  time_t now = time(NULL);
  struct tm g;
  gmtime_r(&now, &g);
  snprintf(out, size, "%04d-%02d-%02d", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday);
}

// The web's shouldShowNextUpEpisodeForContinueWatching, in the same order.
//
// A ROLLOVER IS THE CASE WORTH THE TROUBLE: an episode in a LATER SEASON with no
// release date at all is refused, because Cinemeta lists announced seasons with
// empty entries and suggesting "S13 E1" for a season that does not exist yet is
// the worst thing this row can do. Inside the season a missing date is fine —
// that is an ordinary gap in the metadata, not a phantom.
//
// An unaired episode is still offered when it is the next one in the SAME
// season (the person is caught up and waiting for the week's episode), and on a
// rollover only inside a seven-day window — CW_NEXT_UP_NEW_SEASON_UNAIRED_
// WINDOW_DAYS in homeConstants.js.
#define NEXTUP_NEW_SEASON_WINDOW_DAYS 7
// Cinemeta's `released` as a time_t, from its date alone; -1 when it does not read.
static time_t releaseTime(const char *released) {
  struct tm t;
  memset(&t, 0, sizeof t);
  if (sscanf(released, "%d-%d-%d", &t.tm_year, &t.tm_mon, &t.tm_mday) != 3) return (time_t)-1;
  t.tm_year -= 1900; t.tm_mon -= 1;
  return timegm(&t);
}

static int nextUpAllowed(const char *released, int anchorSeason, int season) {
  int rollover = anchorSeason > 0 && season > 0 && season != anchorSeason;
  char today[12];
  if (!released || !released[0]) return !rollover;
  todayUtc(today, sizeof today);
  if (strncmp(released, today, 10) <= 0) return 1;   // already out
  // showUnairedNextUp off: only what is already out.
  if (!settings_cw_show_unaired()) return 0;
  if (!rollover) return 1;
  // Out in the future AND a new season: only if it is nearly here. The
  // comparison is in days, and text will not do it — this is the one place that
  // needs the two dates as numbers.
  { time_t when = releaseTime(released), now = time(NULL);
    if (when == (time_t)-1) return 0;
    return (long)(when - now) <= (long)NEXTUP_NEW_SEASON_WINDOW_DAYS * 86400L; }
}

// A REWATCH IS NOT "CAUGHT UP". The watched map (watchedep) says THAT an episode
// was watched, never WHEN: a series watched through S4E14 years ago and now
// restarted from S1 has S1E3..S4E14 all marked, and skipping every watched
// episode after the anchor offered S4E15 to someone who had just finished S1E2.
//
// So a watched episode only counts as watched in the CURRENT viewing when Trakt's
// recent history (the same 100 plays, within NEXTUP_TRAKT_DAYS, that seed next up)
// has it. That still covers the case the skip exists for — E5 watched, then E4:
// E5 is in the recent history and the card says E6 — while an episode from an
// earlier run through the series is next again.
//
// WITHOUT A RECENT HISTORY (no Trakt, or it did not arrive) nothing tells the two
// apart, and the map is trusted as before.
static TraktEpSeen recentSeen[100];
static int nRecentSeen;

static int seenThisViewing(const char *imdb, int season, int episode) {
  int i;
  if (nRecentSeen <= 0) return 1;
  for (i = 0; i < nRecentSeen; i++)
    if (recentSeen[i].season == season && recentSeen[i].episode == episode &&
        sameWork(recentSeen[i].imdb, imdb)) return 1;
  return 0;
}

// The FIRST episode after the anchor that survives every rule — found as a
// minimum rather than by walking in order, because `videos` arrives in whatever
// order the addon felt like and publishEpisodes below sorts its own copy. Sorting
// a second copy here to walk it once would cost more than the comparison does.
static void resolveNext(const char *body, NextUp *t) {
  const char *v;
  int bestS = 0, bestE = 0;
  char bestReleased[28] = "";
  t->found = 0; t->airs = 0;
  for (v = js_array(body, NULL, "videos"); v; v = js_next(js_end(v))) {
    const char *f = js_end(v);
    int s = (int)js_num(v, f, "season", -1);
    int e = (int)js_num(v, f, "episode", -1);
    char released[28] = "";
    if (s <= 0 || e <= 0) continue;                     // specials are never "next"
    if (s < t->season || (s == t->season && e <= t->episode)) continue;
    if (bestS && (s > bestS || (s == bestS && e >= bestE))) continue;
    // Already seen it — on Trakt or on the account, both of which write here.
    // An episode watched out of order is exactly why this is asked per episode
    // and not assumed from the anchor. But only when it was seen IN THIS
    // VIEWING: see seenThisViewing.
    if (watchedep_state(t->imdb, s, e) == 1 && seenThisViewing(t->imdb, s, e)) continue;
    js_text(v, f, "released", released, sizeof released);
    if (!nextUpAllowed(released, t->season, s)) continue;
    bestS = s; bestE = e;
    snprintf(bestReleased, sizeof bestReleased, "%s", released);
  }
  if (bestS) {
    char today[12];
    t->found = 1; t->nextS = bestS; t->nextE = bestE;
    // Still to come: the Streaming style sort puts it last (see candStreaming).
    todayUtc(today, sizeof today);
    if (bestReleased[0] && strncmp(bestReleased, today, 10) > 0) {
      time_t when = releaseTime(bestReleased);
      t->airs = when == (time_t)-1 ? 0 : (long long)when;
    }
  }
}

// HOW STALE A "NOTHING NEW YET" MAY BE. The episode list is cached for three
// hours (DISC_META_TTL_S), which is right for everything else that reads it but
// not for the one question that changes on a schedule: a series caught up, or
// waiting on an unaired episode, would show the new episode up to three hours
// after it came out — on a TV left on all evening, the whole evening. That answer
// alone is asked again from a copy no older than this.
#define NEXTUP_WAITING_TTL_S 900

static void *threadNextUp(void *u) {
  NextUp *t = u;
  char url[600], *body;

  snprintf(url, sizeof url, "%s/meta/series/%s.json", CINEMETA, t->imdb);
  // 8 s, the same ceiling trakt.c's decorate uses, and for the same reason:
  // this sits on the path to the home's FIRST row.
  body = net_download_cached(url, 8, DISC_META_TTL_S);
  if (!body || !js_array(body, NULL, "videos")) { t->failed = 1; free(body); return NULL; }
  resolveNext(body, t);
  free(body);
  if (!t->found || t->airs) {
    // A failure here keeps the first answer: it was a real one, only older.
    body = net_download_cached(url, 8, NEXTUP_WAITING_TTL_S);
    if (body && js_array(body, NULL, "videos")) resolveNext(body, t);
    free(body);
  }
  return NULL;
}

// The seeds: the most recent FINISHED episode of each series, skipping any work
// already present in `busy` (the in-progress half). With nextUpFromFurthestEpisode
// on, the FURTHEST finished episode instead — selectNextUpProgressCandidates in the
// web's homeScreen.js: someone who rewatched S1E3 after finishing S2E5 is offered
// S2E6, not S1E4. A series being resumed does
// not also get a next-up card — the web excludes the same set
// (inProgressSeriesIds), and without it a person halfway through E15 would see
// both E15 and E16.
// TRAKT'S HISTORY IS A SOURCE OF SEEDS TOO. progress.txt only knows what a Nuvio
// device played; a series finished in another Trakt client left no line here and
// never got its next episode. The web reads the same history for the same purpose
// (fetchTraktProgressSnapshot's historyItems), with its continueWatchingDaysCap
// default — 60 days — so a show dropped long ago does not come back from it.
#define NEXTUP_TRAKT_DAYS 60

static int seedNewestFirst(const void *a, const void *b) {
  const NextUp *x = a, *y = b;
  return x->ms > y->ms ? -1 : x->ms < y->ms ? 1 : 0;
}

// One finished episode offered as a seed: it opens a series' seed, or moves the
// series' seed on — to a NEWER episode normally, to a FURTHER one with
// nextUpFromFurthestEpisode on (the newer one's instant is kept either way: it is
// when the series was last watched, which is what orders the row).
static int offerSeed(NextUp *out, int n, int cap, const CatItem *busy, int nBusy,
                     const char *imdb, int season, int episode, long long ms, int furthest) {
  int j;
  for (j = 0; j < nBusy; j++) if (sameWork(busy[j].imdb, imdb)) return n;
  for (j = 0; j < n; j++)
    if (sameWork(out[j].imdb, imdb)) {
      int further = season > out[j].season ||
                    (season == out[j].season && episode > out[j].episode);
      if (furthest ? further : ms > out[j].ms) {
        out[j].season = season; out[j].episode = episode;
      }
      if (ms > out[j].ms) out[j].ms = ms;
      return n;
    }
  if (n >= cap) return n;
  memset(&out[n], 0, sizeof out[n]);
  snprintf(out[n].imdb, sizeof out[n].imdb, "%.*s", (int)strcspn(imdb, ":"), imdb);
  out[n].season = season; out[n].episode = episode; out[n].ms = ms;
  return n + 1;
}

static int nextUpSeeds(const CatItem *busy, int nBusy, NextUp *out, int max) {
  static CatProgress regs[CAT_PROGRESS_MAX];
  static TraktEpSeen fromTrakt[100];
  static NextUp all[CAT_PROGRESS_MAX + 100];
  int k, i, n = 0, furthest = settings_cw_do_episode_more_alto();
  long long cutoff = ((long long)time(NULL) - NEXTUP_TRAKT_DAYS * 86400LL) * 1000;
  k = cat_progress_read(regs, CAT_PROGRESS_MAX);
  for (i = 0; i < k; i++) {
    const CatProgress *r = &regs[i];
    if (r->durationSeg < 60.0) continue;
    if (r->season <= 0 || r->episode <= 0) continue;        // a film has no "next"
    if (cat_pct(r->posSeg, r->durationSeg) < 90) continue;  // not finished
    n = offerSeed(all, n, (int)(sizeof all / sizeof all[0]), busy, nBusy,
                  r->imdb, r->season, r->episode, r->lastWatchedMs, furthest);
  }
  k = trakt_recent_episodes(fromTrakt, 100);
  for (i = 0; i < k; i++) {
    if (fromTrakt[i].ms < cutoff) continue;
    n = offerSeed(all, n, (int)(sizeof all / sizeof all[0]), busy, nBusy,
                  fromTrakt[i].imdb, fromTrakt[i].season, fromTrakt[i].episode,
                  fromTrakt[i].ms, furthest);
  }
  // The most recently watched series first, and as many as the row can use.
  if (n > 1) qsort(all, (size_t)n, sizeof all[0], seedNewestFirst);
  if (n > max) n = max;
  memcpy(out, all, sizeof all[0] * (size_t)n);
  return n;
}

// THE LAST GOOD ANSWER PER SERIES. A seed whose episode list did not arrive (8 s
// timeout, no network for a moment) — or whose card the decorator could not
// describe — used to drop out silently, and the series left the row until the
// next build. Now it keeps the card the previous build gave it, as long as that
// card answered the SAME anchor: a series finished further since is a different
// question, and an old answer to it would be wrong rather than late.
// Only touched under resumeLock (buildResume's callers hold it).
typedef struct { char work[24]; int anchorS, anchorE; CatItem item; long long airs; } NextKept;
static NextKept nextKept[NEXTUP_MAX];
static int nNextKept, nextKeptProfile;

static NextKept *keptFor(const char *work) {
  for (int i = 0; i < nNextKept; i++)
    if (sameWork(nextKept[i].work, work)) return &nextKept[i];
  return NULL;
}
static void keep(const NextUp *seed, const CatItem *item, long long airs) {
  NextKept *k = keptFor(seed->imdb);
  if (!k) {
    if (nNextKept == NEXTUP_MAX) {   // full: the oldest goes
      memmove(&nextKept[0], &nextKept[1], sizeof nextKept[0] * (NEXTUP_MAX - 1));
      nNextKept--;
    }
    k = &nextKept[nNextKept++];
  }
  snprintf(k->work, sizeof k->work, "%s", seed->imdb);
  k->anchorS = seed->season; k->anchorE = seed->episode;
  k->item = *item; k->airs = airs;
}

// Resolves every seed at once and writes the ones that answered into `output` as
// bare items, in the shape resumeLocal produces — art and the episode's name
// come from the same decorator. `airs[i]` is output[i]'s release when it has not
// aired yet, 0 otherwise.
static int buildNextUp(const CatItem *busy, int nBusy, CatItem *output, long long *airs,
                       int max) {
  NextUp seeds[NEXTUP_MAX];
  pthread_t threads[NEXTUP_MAX];
  int created[NEXTUP_MAX];
  int n, i, k = 0, reused = 0;

  if (max <= 0) return 0;
  if (nextKeptProfile != profiles_active()) { nNextKept = 0; nextKeptProfile = profiles_active(); }
  n = nextUpSeeds(busy, nBusy, seeds, NEXTUP_MAX);
  if (n <= 0) return 0;
  // Read once, before the threads, which only read it (seenThisViewing).
  { long long cutoff = ((long long)time(NULL) - NEXTUP_TRAKT_DAYS * 86400LL) * 1000;
    int got = trakt_recent_episodes(recentSeen, 100);
    nRecentSeen = 0;
    for (i = 0; i < got; i++)
      if (recentSeen[i].ms >= cutoff) recentSeen[nRecentSeen++] = recentSeen[i]; }
  for (i = 0; i < n; i++) {
    created[i] = pthread_create(&threads[i], NULL, threadNextUp, &seeds[i]) == 0;
    if (!created[i]) threadNextUp(&seeds[i]);   // no thread: here, same result
  }
  for (i = 0; i < n; i++) if (created[i]) pthread_join(threads[i], NULL);

  for (i = 0; i < n && k < max; i++) {
    CatItem *d;
    if (!seeds[i].found) continue;
    d = &output[k];
    memset(d, 0, sizeof *d);
    // PROGRESS 0, and that is the point: resume.c draws no bar under 2%, so the
    // card says "not started" instead of claiming a position in an episode
    // nobody has opened. See the note there before "restoring" anything.
    d->progress = 0;
    d->resumedMs = seeds[i].ms;
    d->season = seeds[i].nextS;
    d->episode = seeds[i].nextE;
    snprintf(d->imdb, sizeof d->imdb, "%s:%d:%d",
             seeds[i].imdb, seeds[i].nextS, seeds[i].nextE);
    snprintf(d->kind, sizeof d->kind, "series");
    k++;
  }
  k = trakt_decorate_batch(output, k);
  // The decorator drops what it cannot describe but keeps the order; the seed is
  // found again by its work. What survived is this build's answer, and kept.
  for (i = 0; i < k; i++) {
    int s2;
    airs[i] = 0;
    for (s2 = 0; s2 < n; s2++)
      if (seeds[s2].found && sameWork(seeds[s2].imdb, output[i].imdb)) {
        airs[i] = seeds[s2].airs;
        keep(&seeds[s2], &output[i], airs[i]);
        break; }
  }
  // NO ANSWER THIS TIME: the previous one, for the same anchor. A seed that DID
  // answer "nothing next" (caught up, nothing aired) is an answer and takes none.
  for (i = 0; i < n && k < max; i++) {
    const NextKept *kp;
    int j, there = 0;
    if (!seeds[i].failed && !seeds[i].found) continue;
    for (j = 0; j < k && !there; j++) there = sameWork(output[j].imdb, seeds[i].imdb);
    if (there) continue;
    kp = keptFor(seeds[i].imdb);
    // Still a true answer: the card is AFTER the episode last finished, and not
    // watched since. That holds for the previous build's card and for one taken
    // off the screen at launch (disc_start), whose anchor nobody recorded.
    if (!kp || kp->item.season <= 0 || kp->item.episode <= 0) continue;
    if (kp->item.season < seeds[i].season ||
        (kp->item.season == seeds[i].season && kp->item.episode <= seeds[i].episode)) continue;
    if (watchedep_state(seeds[i].imdb, kp->item.season, kp->item.episode) == 1) continue;
    output[k] = kp->item;
    output[k].resumedMs = seeds[i].ms;
    airs[k] = kp->airs;
    k++; reused++;
  }
  if (k) printf("[disc] next up: %d of %d series finished an episode%s\n", k, n,
                reused ? " (some from the last build: no answer this time)" : "");
  return k;
}

// One candidate for the row, with what is known about WHEN it happened. `ord`
// keeps the position its own source gave it, so items with no instant keep that
// relative order instead of being shuffled by an unstable sort.
// `airs` is a next-up episode's release while it is still to come, 0 otherwise.
typedef struct { CatItem *item; long long ms; int ord; long long airs; } Cand;

static int candNewestFirst(const void *a, const void *b) {
  const Cand *x = a, *y = b;
  if (x->ms > y->ms) return -1;
  if (x->ms < y->ms) return 1;
  return x->ord - y->ord;
}

// continueWatchingSortMode "streaming_style" (sortContinueWatchingItemsForDisplay in
// the web's homeScreen.js): everything already out, newest first, and after it the
// next-up episodes still to come, the soonest first. The web's other modes are
// both the plain newest-first order.
static int candStreaming(const void *a, const void *b) {
  const Cand *x = a, *y = b;
  if (!x->airs != !y->airs) return x->airs ? 1 : -1;
  if (x->airs && x->airs != y->airs) return x->airs < y->airs ? -1 : 1;
  if (x->airs) return x->ord - y->ord;
  return candNewestFirst(a, b);
}

// A TRAKT RESUME POINT OLDER THAN WHAT THE LOCAL RECORD KNOWS ABOUT THE SAME WORK.
//
// THE RACE. Finish an episode you had paused along the way, and Trakt's
// /sync/playback can still hold the resume point that /scrobble/pause left
// there, mid-episode, while the local record already says 100% — so
// resumeLocal rightly leaves it out. Two ways that happens: the
// player asks for the rebuild in the same breath it QUEUES the /scrobble/stop,
// so the rebuild's GET can reach Trakt before the stop that clears the entry;
// and a stop that failed leaves it there for good. Either way the stale entry
// entered the row, and being in `busy` it also barred the series from next up —
// so the finished episode sat there in place of the one that follows.
//
// A finished local line never enters `joined`, so the newest-wins dedupe below
// cannot see it to prefer it. It is asked here instead: when this device's line
// for the same work is at least as recent as Trakt's paused_at, the local side
// already says everything true about that work — in progress (resumeLocal has
// it), or finished (next up takes it from there) — and the Trakt entry is the
// past. A Trakt entry NEWER than the local line is another device's viewing and
// stays.
static int supersededLocally(const CatItem *t) {
  static CatProgress regs[CAT_PROGRESS_MAX];
  int k, i;
  if (t->resumedMs <= 0) return 0;
  k = cat_progress_read(regs, CAT_PROGRESS_MAX);
  for (i = 0; i < k; i++)
    // origin 0 carries a stamp an older build invented at sync time, not a
    // moment of watching: it cannot vouch for being newer than anything.
    if (sameWork(regs[i].imdb, t->imdb))
      return regs[i].origin != 0 && regs[i].lastWatchedMs >= t->resumedMs;
  return 0;
}

static int buildResume(CatItem *output, int max) {
  // static: two batches of 8 CatItem are over 50 KB, and this runs once, on one
  // thread — the same reason the Decl array below is static.
  static CatItem fromTrakt[CONT_MAX], fromAccount[CONT_MAX], fromNext[NEXTUP_MAX];
  static CatItem busy[CONT_MAX * 2];
  static Cand joined[CONT_MAX * 3];
  static long long nextAirs[NEXTUP_MAX];
  int nT, nL, nN, nBusy = 0, nJ = 0, i, j, n = 0, dropped = 0, stale = 0;

  nT = trakt_active() ? trakt_resume(fromTrakt, CONT_MAX) : 0;
  nL = resumeLocal(fromAccount, CONT_MAX);

  for (i = 0; i < nT && nJ < CONT_MAX * 3; i++) {
    if (!inProgress(fromTrakt[i].progress)) { dropped++; continue; }
    if (supersededLocally(&fromTrakt[i])) { stale++; continue; }
    joined[nJ].item = &fromTrakt[i];
    joined[nJ].ms = fromTrakt[i].resumedMs;
    joined[nJ].ord = nJ;
    joined[nJ].airs = 0;
    nJ++;
    busy[nBusy++] = fromTrakt[i];
  }
  for (i = 0; i < nL && nJ < CONT_MAX * 3; i++) {
    joined[nJ].item = &fromAccount[i];
    joined[nJ].ms = fromAccount[i].resumedMs;
    joined[nJ].ord = nJ;
    joined[nJ].airs = 0;
    nJ++;
    busy[nBusy++] = fromAccount[i];
  }

  // AFTER the in-progress half, because it needs to know what is in it: a series
  // being resumed gets no next-up card of its own.
  nN = buildNextUp(busy, nBusy, fromNext, nextAirs, NEXTUP_MAX);
  for (i = 0; i < nN && nJ < CONT_MAX * 3; i++) {
    joined[nJ].item = &fromNext[i];
    joined[nJ].ms = fromNext[i].resumedMs;
    joined[nJ].ord = nJ;
    joined[nJ].airs = nextAirs[i];
    nJ++;
  }

  // REMOVED FROM THE ROW by the owner (the hold menu), from every source at once:
  // a deleted resume point can still come back as next up, or from a remote copy
  // the delete did not reach. Anything watched after the removal stays.
  { int w = 0, hidden = 0;
    for (i = 0; i < nJ; i++) {
      if (cat_cw_dismissed(joined[i].item->imdb, joined[i].ms)) { hidden++; continue; }
      joined[w++] = joined[i];
    }
    nJ = w;
    if (hidden) printf("[disc] continue watching: %d removed by the owner\n", hidden); }

  if (nJ > 1) qsort(joined, (size_t)nJ, sizeof *joined,
                    settings_cw_order() == 1 ? candStreaming : candNewestFirst);

  // Deduplicate AFTER ordering, so the copy that survives is the most recent
  // one — which is also the one whose season and episode are right for a series
  // the person watched on two devices.
  for (i = 0; i < nJ && n < max; i++) {
    int repeated = 0;
    for (j = 0; j < n; j++)
      if (sameWork(output[j].imdb, joined[i].item->imdb)) { repeated = 1; break; }
    if (repeated) continue;
    output[n++] = *joined[i].item;
  }
  printf("[disc] continue watching: %d trakt + %d account + %d next up -> %d shown"
         " (%d trakt outside 1-90%%, %d older than playback here)\n",
         nT, nL, nN, n, dropped, stale);
  { int q;
    for (q = 0; q < n; q++)
      printf("[disc]  cw %d %-16s %3d%% S%dE%d  %lld\n", q, output[q].imdb,
             output[q].progress, output[q].season, output[q].episode,
             output[q].resumedMs); }
  return n;
}

// --- THE TRAKT ROWS, OFF THE CRITICAL PATH ------------------------------------
//
// MEASURED on the C3 (2026-09-24), with the home already on screen from the
// cache: "Continue watching" took eight Trakt GETs in series (0 -> 1.3 s), and
// only THEN did the catalogues start, although the manifests they need had
// landed at 0.5 s. After the catalogues came the watchlist and the collection,
// four more GETs in series (2.9 -> 3.8 s), and only then was anything published.
// None of these depends on the catalogues, nor the catalogues on them.
//
// So they run on two threads of their own from the top of build(): A brings the
// rows that go FIRST (continue watching) and is joined just
// before the catalogue rows are assembled after them; B brings the ones that go
// LAST (watchlist, collection) and is joined at the very end. Each writes only
// into its own buffers; build() copies them into the batch in the same order as
// before.
typedef struct {
  CatItem resume[8];
  int nResume;
  unsigned seq;   // resumeFresh's, for cwShown
} TraktFirst;
typedef struct {
  CatItem *items;
  int n, cap;
  // The opt-in home rows, as windows into `items`: the watchlist is the head of
  // it (fetched first), the recommendations its tail. 0 when the row is off.
  int nWatch, recStart, nRecs;
  // The lists the owner added (traktlists.h), in `listItems`: one window per
  // shown list, in the order homerows_lists_shown gave them.
  CatItem *listItems;
  int nList, nListItems;
  struct { int src; long id; int start, n; } list[TL_MAX];
} TraktLast;

static int buildResume(CatItem *output, int max);

// --- "CONTINUE WATCHING" AHEAD OF THE REST ------------------------------------
//
// THE DEFECT. With the cache on screen (every launch but the first), build()
// publishes nothing until the LAST catalogue and the Trakt lists have answered —
// partialAllowed, for the good reason that 16 rows must not become 1. But that
// held back "Continue watching" too, although it was ready after ~1.3 s: what was
// last watched showed up 10-20 s after opening, behind the slowest addon.
//
// Now every result of buildResume is kept here with a sequence number, and the
// drawing thread (disc_cw_collect, every frame) splices it into whatever home is
// on screen, when that home is not one build() is still publishing in pieces.
// The same buffer serves a refresh with no rebuild around it (disc_cw_refresh):
// the account's progress landing after the build has read progress.txt.
//
// resumeLock also serialises buildResume itself: its buffers are static and
// trakt_decorate_batch is not reentrant.
static pthread_mutex_t resumeLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t cwLock = PTHREAD_MUTEX_INITIALIZER;
static CatItem cwLatest[8];
static int nCwLatest;
static unsigned cwSeq, cwShownSeq;
// The profile the kept row belongs to: a refresh still running across a switch
// of profile must not splice the previous person's row into the new home.
static int cwProfile;

// buildResume, with the answer kept for disc_cw_collect. Returns the sequence it
// was stored under.
static unsigned resumeFresh(CatItem *output, int max, int *outN) {
  unsigned seq;
  int got, profile = profiles_active();
  if (max > 8) max = 8;
  pthread_mutex_lock(&resumeLock);
  got = buildResume(output, max);
  pthread_mutex_lock(&cwLock);
  memcpy(cwLatest, output, sizeof(CatItem) * (size_t)got);
  nCwLatest = got;
  cwProfile = profile;
  seq = ++cwSeq;
  pthread_mutex_unlock(&cwLock);
  pthread_mutex_unlock(&resumeLock);
  *outN = got;
  return seq;
}

// A publish of the whole home carried the row as of `seq` — and REPLACED whatever
// disc_cw_collect had spliced in, so it is assigned, not raised: a newer result is
// owed again and the next frame puts it back.
static void cwShown(unsigned seq) {
  pthread_mutex_lock(&cwLock);
  cwShownSeq = seq;
  pthread_mutex_unlock(&cwLock);
}

static volatile int cwRefreshAlive, cwRefreshAgain;
static void *threadCwRefresh(void *u) {
  static CatItem out[8];
  int n;
  (void)u;
  do {
    cwRefreshAgain = 0;
    resumeFresh(out, 8, &n);
    printf("[disc] continue watching refreshed: %d\n", n);
    fflush(stdout);
  } while (cwRefreshAgain);
  __atomic_store_n(&cwRefreshAlive, 0, __ATOMIC_RELEASE);
  return NULL;
}

void disc_cw_refresh(void) {
  pthread_t t;
  cwRefreshAgain = 1;
  if (__atomic_exchange_n(&cwRefreshAlive, 1, __ATOMIC_ACQ_REL)) return;
  if (pthread_create(&t, NULL, threadCwRefresh, NULL) != 0) cwRefreshAlive = 0;
  else pthread_detach(t);
}

int disc_cw_collect(void) {
  static CatItem v[8];
  CatRow row;
  int n, done;
  unsigned seq;
  // A home still being published in pieces gets the row from build() itself;
  // splicing into it here would race the next piece.
  if (partialAllowed()) return 0;
  pthread_mutex_lock(&cwLock);
  if (cwSeq == cwShownSeq) { pthread_mutex_unlock(&cwLock); return 0; }
  seq = cwSeq;
  if (cwProfile != profiles_active()) {
    cwShownSeq = seq;
    pthread_mutex_unlock(&cwLock);
    return 0;
  }
  n = nCwLatest;
  memcpy(v, cwLatest, sizeof(CatItem) * (size_t)n);
  cwShownSeq = seq;
  pthread_mutex_unlock(&cwLock);
  // The row as build() makes it.
  memset(&row, 0, sizeof row);
  snprintf(row.key, sizeof row.key, "continue_watching");
  snprintf(row.title, sizeof row.title, "Continue watching");
  snprintf(row.kind, sizeof row.kind, "movie");
  done = cat_row_replace(&row, v, n);
  printf("[disc] continue watching spliced into the home: %d%s\n", n,
         done ? "" : " (refused)");
  if (done) mark("continue watching on screen (over the cache)");
  return done;
}

// --- THE ROW, THE MOMENT THE PLAYER CLOSES --------------------------------------
//
// The rebuild the player asks for (disc_rebuild) is what settles the row, and it
// takes its time: Trakt, the account, a Cinemeta request per next-up series. Until
// it lands the card said what was true BEFORE — the episode just finished sat on
// it at 100%, a series watched just now stayed wherever it was in the row.
//
// Everything needed to say what is true NOW is already here: the position just
// saved, and, on a series, the episode list the title page loaded. So the row is
// recomposed locally and handed to disc_cw_collect like any other result; the
// rebuild then confirms it, or corrects it in the rare case it disagrees.
//
// The next episode is chosen as the resolver does (threadNextUp): the first one
// after, seasons included, not already watched — and only one that has aired. An
// unaired one depends on settings and dates the resolver weighs; that case, and
// a series whose episode list is not loaded, leave the row to the rebuild.

// The first aired, unwatched episode after S`s`E`e` in item `idx`'s list, or NULL.
static const CatEp *nextAired(int idx, const char *work, int s, int e) {
  const CatEp *best = NULL;
  int i, n = cat_n_episodes(idx);
  for (i = 0; i < n; i++) {
    const CatEp *ep = cat_episode(idx, i);
    if (!ep || ep->season <= 0 || ep->episode <= 0) continue;
    if (ep->season < s || (ep->season == s && ep->episode <= e)) continue;
    if (best && (ep->season > best->season ||
                 (ep->season == best->season && ep->episode >= best->episode))) continue;
    if (watchedep_state(work, ep->season, ep->episode) == 1) continue;
    if (cat_ep_unaired(ep)) continue;
    // nextUpAllowed's rollover rule: a LATER season with no date is a placeholder
    // Cinemeta lists for an announced season, never "next".
    if (!ep->aired[0] && ep->season != s) continue;
    best = ep;
  }
  // An unaired episode BEFORE the one found means the resolver might pick it.
  if (best) for (i = 0; i < n; i++) {
    const CatEp *ep = cat_episode(idx, i);
    if (!ep || ep->season <= 0 || ep->episode <= 0 || !cat_ep_unaired(ep)) continue;
    if (ep->season < s || (ep->season == s && ep->episode <= e)) continue;
    if (ep->season < best->season ||
        (ep->season == best->season && ep->episode < best->episode)) return NULL;
  }
  return best;
}

// The item holding this work's episode list: `idx` itself, or another copy of
// the same series (a catalogue row's, the title page's) — lists are kept per id.
static int withEpisodes(int idx, const char *work) {
  int i, n = cat_n();
  if (cat_n_episodes(idx) > 0) return idx;
  for (i = 0; i < n; i++) {
    const CatItem *c = cat_item(i);
    if (c && sameWork(c->imdb, work) && cat_n_episodes(i) > 0) return i;
  }
  return idx;
}

void disc_cw_played(int idx, int season, int episode, double pos, double dur, int front) {
  static CatItem v[8];
  const CatItem *src = cat_item(idx), *have = NULL;
  const CatRow *cw = NULL;
  CatItem card;
  char work[24];
  int r, nr = cat_n_rows(), k, n = 0, pct, drop = 0;
  if (!src || !src->imdb[0] || dur <= 1.0 || partialAllowed()) return;
  snprintf(work, sizeof work, "%.*s", (int)strcspn(src->imdb, ":"), src->imdb);
  for (r = 0; r < nr; r++) {
    const CatRow *c = cat_row(r);
    if (c && !strcmp(c->key, "continue_watching")) { cw = c; break; }
  }
  if (cw) for (k = 0; k < cw->n; k++) {
    const CatItem *c = cat_item(cw->start + k);
    if (c && sameWork(c->imdb, work)) { have = c; break; }
  }
  // The row's own card keeps its art (the episode still, the logo); a title
  // played from elsewhere brings the catalogue's.
  card = have ? *have : *src;
  pct = cat_pct(pos, dur);
  if (front || !have) card.resumedMs = (long long)time(NULL) * 1000;
  if (pct >= 90) {
    if (season > 0 && episode > 0) {
      const CatEp *next = nextAired(withEpisodes(idx, work), work, season, episode);
      if (!next) return;                    // the rebuild knows better
      snprintf(card.imdb, sizeof card.imdb, "%s:%d:%d", work, next->season, next->episode);
      card.season = next->season; card.episode = next->episode;
      card.progress = 0; card.remainingMin = 0;
      snprintf(card.nameEpisode, sizeof card.nameEpisode, "%s", next->name);
      snprintf(card.thumbEp, sizeof card.thumbEp, "%s", next->thumb);
    } else {
      drop = 1;                             // a finished film leaves the row
    }
  } else if (pct >= 1) {
    if (season > 0 && episode > 0) {
      snprintf(card.imdb, sizeof card.imdb, "%s:%d:%d", work, season, episode);
      if (card.season != season || card.episode != episode) {
        const CatEp *ep = NULL;
        int at = withEpisodes(idx, work);
        for (k = 0; k < cat_n_episodes(at); k++) {
          const CatEp *x = cat_episode(at, k);
          if (x && x->season == season && x->episode == episode) { ep = x; break; }
        }
        snprintf(card.nameEpisode, sizeof card.nameEpisode, "%s", ep ? ep->name : "");
        snprintf(card.thumbEp, sizeof card.thumbEp, "%s", ep ? ep->thumb : "");
      }
      card.season = season; card.episode = episode;
    }
    card.progress = pct;
    card.remainingMin = (int)((dur - pos) / 60.0 + 0.5);
  } else {
    return;
  }
  // The work in front (just now is the newest instant there is), the rest after
  // it in the order they had. Not `front`: the card changes where it stands.
  if (!drop && (front || !have)) v[n++] = card;
  if (cw) for (k = 0; k < cw->n && n < 8; k++) {
    const CatItem *c = cat_item(cw->start + k);
    if (!c) continue;
    if (!sameWork(c->imdb, work)) v[n++] = *c;
    else if (!drop && !front && have) v[n++] = card;
  }
  pthread_mutex_lock(&cwLock);
  memcpy(cwLatest, v, sizeof(CatItem) * (size_t)n);
  nCwLatest = n;
  cwProfile = profiles_active();
  ++cwSeq;
  pthread_mutex_unlock(&cwLock);
  printf("[disc] continue watching, at once: %s %s\n", card.imdb,
         drop ? "finished, out" : pct >= 90 ? "next up" : "in progress");
  fflush(stdout);
}

static void *traktFirst(void *u) {
  TraktFirst *t = (TraktFirst *)u;
  t->seq = resumeFresh(t->resume, 8, &t->nResume);
  mark("continue watching, both sources");
  return NULL;
}

static int byAddedDesc(const void *a, const void *b) {
  long long x = ((const CatItem *)a)->added, y = ((const CatItem *)b)->added;
  return x < y ? 1 : x > y ? -1 : 0;
}

// The added lists. Public lists need no Trakt account, so these run with or
// without one — which is why they are not behind traktLast's acclib branch.
static void traktLists(TraktLast *t) {
  long ids[TL_MAX];
  int srcs[TL_MAX];
  int n = homerows_lists_shown(srcs, ids, TL_MAX), i;
  if (n <= 0) return;
  t->listItems = malloc(sizeof(CatItem) * (size_t)n * TL_ITEMS);
  if (!t->listItems) return;
  for (i = 0; i < n; i++) {
    int got = tl_items(srcs[i], ids[i], t->listItems + t->nListItems, TL_ITEMS);
    if (got <= 0) continue;
    // Same words-only pass as the watchlist: the cards keep metahub's art and
    // gain the synopsis, the score and the runtime the hero shows.
    trakt_describe_batch(t->listItems + t->nListItems, got);
    t->list[t->nList].src = srcs[i];
    t->list[t->nList].id = ids[i];
    t->list[t->nList].start = t->nListItems;
    t->list[t->nList].n = got;
    t->nList++;
    t->nListItems += got;
  }
}

static void *traktLast(void *u) {
  TraktLast *t = (TraktLast *)u;
  int nWatch;
  if (!t->items) return NULL;
  // WITHOUT TRAKT the Library is the Nuvio account's own (acclib.h). Its rows
  // already carry the name, the art, the year, the genres and the synopsis, so
  // there is no Cinemeta round per card here, and no home row: the Watchlist
  // row is Trakt's.
  if (acclib_active()) {
    t->n = acclib_items(t->items, t->cap);
    traktLists(t);
    return NULL;
  }
  nWatch = trakt_list("watchlist", t->items, t->cap);
  t->n = nWatch;
  t->n += trakt_list("collection", t->items + t->n, t->cap - t->n);
  // Trakt serves the watchlist movies first and then the shows; as a row it reads
  // best newest-first, as on the web. The library sorts on its own, so reordering
  // in place costs it nothing.
  if (homerows_trakt_watchlist() && nWatch > 0) {
    qsort(t->items, (size_t)nWatch, sizeof(CatItem), byAddedDesc);
    t->nWatch = nWatch;
  }
  if (homerows_trakt_recs() && t->n < t->cap) {
    t->recStart = t->n;
    t->nRecs = trakt_recommendations(t->items + t->n,
                                     t->cap - t->n < 40 ? t->cap - t->n : 40);
    t->n += t->nRecs;
  }
  // The lists carry an id, a title and a year — no synopsis, no runtime, no
  // score — so the hero under the logo and the detail page had nothing to say
  // about these titles. One Cinemeta /meta per card fills that in, for the cards
  // the rows can show (the home stops a row at 200). This thread is joined last,
  // after every catalogue, so the requests run beside the rest of the build.
  if (t->nWatch > 0)
    trakt_describe_batch(t->items, t->nWatch < 200 ? t->nWatch : 200);
  if (t->nRecs > 0)
    trakt_describe_batch(t->items + t->recStart, t->nRecs);
  traktLists(t);
  return NULL;
}

// A Trakt row's name: the account's custom title when the web gave it one, the
// web's default otherwise.
static void traktRowFilter(CatRow *f, const char *key, const char *title,
                           int start, int n) {
  int t;
  memset(f, 0, sizeof *f);
  snprintf(f->key, sizeof f->key, "%s", key);
  snprintf(f->title, sizeof f->title, "%s", title);
  for (t = 0; t < nPrefTitle; t++)
    if (!strcmp(prefTitle[t].key, key)) {
      snprintf(f->title, sizeof f->title, "%s", prefTitle[t].title);
      break;
    }
  snprintf(f->kind, sizeof f->kind, "movie");
  f->start = start; f->n = n;
}

static void *build(void *u) {
  // The batch grows too: it used to be sized by CAT_MAX and so inherited the same
  // arbitrary ceiling.
  int cap = 128;
  CatItem *lote = malloc(sizeof(CatItem) * (size_t)cap);
  int n = 0;
  int nResume = 0;
  // Slots kept free for the opt-in Trakt rows: they land after every catalogue
  // has been read, and a catalogue loop that had filled the array would leave
  // them nowhere to go.
  long listIds[TL_MAX];
  int listSrcs[TL_MAX];
  int traktSlots = (homerows_trakt_watchlist() ? 1 : 0)
                 + (homerows_trakt_recs() ? 1 : 0)
                 + homerows_lists_shown(listSrcs, listIds, TL_MAX);
  (void)u;
  if (!lote) { searching = 0; return NULL; }

  // "Continue watching" comes FIRST, and from BOTH sources — Trakt and the Nuvio
  // account's own progress. See the header on buildResume. The home uses the
  // catalogue's first positions in that row, so the order here is what decides
  // what appears there, and the history has to beat the recommendations.
  mark("build: start");
  // THE MANIFESTS LEAVE FIRST AND THE TRAKT ROWS RUN BESIDE THEM, on threads of
  // their own (see traktFirst/traktLast): neither depends on the other, and
  // Trakt is expensive — /sync/playback and /sync/history are two GETs of up to
  // 25 s each.
  //
  // The search-target reset comes along because every searchable catalogue
  // registers itself INSIDE readManifest — clearing it afterwards would erase
  // what the threads had just written. readPrefs does NOT move: it reads the
  // owner's preference and the account can arrive between one moment and the
  // next, so it stays exactly where it was, next to the ordering that uses it.
  disc_targets_search_reset();
  manifestsStart();
  TraktFirst first;
  TraktLast last;
  pthread_t thFirst, thLast;
  int okFirst, okLast;
  memset(&first, 0, sizeof first);
  memset(&last, 0, sizeof last);
  last.cap = 800;
  last.items = malloc(sizeof(CatItem) * (size_t)last.cap);
  okFirst = pthread_create(&thFirst, NULL, traktFirst, &first) == 0;
  okLast  = pthread_create(&thLast,  NULL, traktLast,  &last)  == 0;
  // With no thread to spare, the same work in series, as it always was.
  if (!okFirst) traktFirst(&first);
  if (!okLast)  traktLast(&last);
#define ENSURES(count) do { \
    if (n + (count) > cap) { \
      int newCap = cap; \
      CatItem *larger; \
      while (newCap < n + (count)) newCap *= 2; \
      larger = realloc(lote, sizeof(CatItem) * (size_t)newCap); \
      if (larger) { lote = larger; cap = newCap; } \
    } } while (0)

  // The rows come from the CATALOGUES declared in the addons' manifests, and not
  // from a fixed list. The order, what is left out and the names follow the web
  // app's algorithm (sortAndFilterRowsInternal), with the preferences read from
  // art/rows.txt.
  {
    int k;
    CatRow filter[CAT_FILTER_MAX];
    int nFilter = 0;
    readPrefs();
    // The manifests have been in flight since the top of build(); this only
    // waits for whatever has not landed yet. Every addon with catalogues is
    // read, even with the array full: it is the cut at the JOIN that decides
    // what gets in, not the reading. With the ceiling applied at READ time the
    // next addon's manifest was not even downloaded, and AIOStreams and Akashi
    // TV were invisible to the whole app just because Xperience, read earlier,
    // declares 605 catalogues — including invisible to SEARCH, which registers
    // during the read and does not depend on this array.
    nDecl = manifestsJoin(decls, DECL_MAX);
    printf("[disc] %d catalogues declared by the addons\n", nDecl);
    disc_targets_search_fallback();

    // SEARCH TARGETS. They are independent of the order/filtering of the home's
    // ROWS: a catalogue may be disabled on the home and still be good to search
    // (Akashi only has search, no row worth having).
    printf("[disc] %d search targets\n", disc_search_n_targets());
    // A term asked for before the targets existed went to nobody, and disc_fetch
    // refuses a repeat of the same term. The generation tells the search screen
    // the list changed (disc_search_targets_generation) so it sends it again.
    pthread_mutex_lock(&searchLock);
    searchRequest[0] = 0;
    targetsGeneration++;
    pthread_mutex_unlock(&searchLock);
    mark("manifests read");

    // ensureOrderKeysWithPrefs: the saved order first, and the NEW keys appended at
    // the end. A catalogue the addon has started declaring today goes last, not in
    // the middle — which is what stops the home reorganising itself.
    {
      int order[DECL_MAX];
      int nOrder = 0, j;
      char watched[DECL_MAX];
      memset(watched, 0, sizeof watched);
      for (k = 0; k < nPrefOrder; k++)
        for (j = 0; j < nDecl; j++)
          if (!watched[j] && !strcmp(decls[j].key, prefOrder[k])) {
            order[nOrder++] = j; watched[j] = 1; break;
          }
      for (j = 0; j < nDecl; j++) if (!watched[j]) order[nOrder++] = j;

      int markedFirst = 0;
      // STAGE 1 — choose and ORDER the rows that will be read. The filters (off,
      // custom title) are local and cheap; doing this first leaves the threads with
      // only the expensive part, which is the network.
      nTasks = 0; nextTask = 0;
      tasks = calloc(CAT_FILTER_MAX, sizeof(TaskCat));
      for (k = 0; k < nOrder && nTasks < CAT_FILTER_MAX; k++) {
        Decl *d = &decls[order[k]];
        int t;
        if (off(d)) continue;
        // customTitles ganha do nome do manifesto.
        for (t = 0; t < nPrefTitle; t++)
          if (!strcmp(prefTitle[t].key, d->key)) {
            snprintf(d->title, sizeof d->title, "%s", prefTitle[t].title);
            break;
          }
        if (tasks) tasks[nTasks++].d = d;
      }

      // STAGE 2 — CAT_THREADS working the queue. If the calloc fails or there is
      // nothing to read, nTasks stays 0 and the assembly loop below does not run:
      // the home carries on with what has already been published, with no error
      // path of its own.
      { pthread_t threads[CAT_THREADS];
        int created = 0, q;
        for (q = 0; q < CAT_THREADS && nTasks > 0; q++)
          if (pthread_create(&threads[created], NULL, threadCatalog, NULL) == 0) created++;
        // With NO threads at all (pthread_create failed on all of them), read in
        // series on this very thread: worse performance, same result. Better than an
        // empty home.
        if (!created && nTasks > 0) threadCatalog(NULL);

        // The catalogues are on the network now. The rows that go FIRST are
        // placed before them — which is the one wait here, and thread A has been
        // running since the top of build().
        if (okFirst) pthread_join(thFirst, NULL);
        nResume = first.nResume;
        ENSURES(nResume);
        memcpy(lote, first.resume, sizeof(CatItem) * (size_t)nResume);
        n = nResume;
        // Row 0 is "Continue watching". It is SYNTHETIC: it is not in the web
        // app's order and cannot be switched off by key — in the app it exists
        // whenever there is progress.
        if (nResume > 0) {
          CatRow *f0 = &filter[nFilter++];
          memset(f0, 0, sizeof *f0);
          snprintf(f0->key,  sizeof f0->key,  "continue_watching");
          snprintf(f0->title, sizeof f0->title, "Continue watching");
          snprintf(f0->kind,   sizeof f0->kind,   "movie");
          f0->start = 0; f0->n = nResume;
        }
        // Published at once when the home is still empty: "Continue watching" is
        // the FIRST row, and it has no reason to wait for the catalogues.
        if (n > 0 && partialAllowed()) {
          memcpy(filtersBuilt, filter, sizeof(CatRow) * (size_t)nFilter);
          nRowsBuilt = nFilter;
          cat_set_all(lote, n, filtersBuilt, nRowsBuilt);
          cwShown(first.seq);
          mark("continue watching on screen");
        }

        // ETAPA 3 — PUBLISH AS IT ARRIVES, not in reading order.
        //
        // The assembly used to wait for bucket k in order to publish bucket k.
        // One slow row held back every row already finished behind it: with an
        // 8 s ceiling per catalogue, a bad addon hid the rest of the home for a
        // full 8 s.
        //
        // Now any bucket that becomes ready wakes the assembly, and it REBUILDS
        // the catalogue from EVERY ready bucket, walking preference order and
        // skipping the ones that have not landed. What that does on screen is
        // something the home already knows how to handle: row 5 shows up before
        // row 3, and when row 3 arrives it goes in ABOVE row 5. home.c re-finds
        // the focus and the scroll by the row's KEY on every publish, precisely
        // because "a new row can enter in the middle".
        //
        // Rebuilding rather than appending: the rows are windows (start,n) into
        // one array, so inserting in the middle means rewriting the array from
        // there on. It costs a memcpy of ~100 items on the discovery thread,
        // not on the drawing one.
        int nBase = n, nFilterBase = nFilter;
        int done = 0;
        Uint32 lastPublish = 0;
        while (done < nTasks) {
          int anyReady;
          pthread_mutex_lock(&catLock);
          for (;;) {
            anyReady = 0;
            for (k = 0; k < nTasks; k++) if (tasks[k].ready) anyReady++;
            if (anyReady > done) break;
            pthread_cond_wait(&catCond, &catLock);
          }
          pthread_mutex_unlock(&catLock);
          done = anyReady;

          // REBUILD from scratch, starting after what Trakt already put in the
          // array.
          n = nBase; nFilter = nFilterBase;
          for (k = 0; k < nTasks && nFilter < CAT_FILTER_MAX - traktSlots; k++) {
            const Decl *d = tasks[k].d;
            int got, isReady;
            pthread_mutex_lock(&catLock);
            isReady = tasks[k].ready;
            got = tasks[k].n;
            pthread_mutex_unlock(&catLock);
            if (!isReady) continue;
            if (!got) continue;   // an empty row does not become a dangling title
            ENSURES(MAX_PER_ROW + 2);
            if (got > cap - n) got = cap - n;
            if (got <= 0) continue;
            memcpy(lote + n, tasks[k].items, sizeof(CatItem) * (size_t)got);
            {
              CatRow *f = &filter[nFilter++];
              memset(f, 0, sizeof *f);
              snprintf(f->key,  sizeof f->key,  "%s", d->key);
              snprintf(f->title, sizeof f->title, "%s", d->title);
              snprintf(f->kind,   sizeof f->kind,   "%s", d->kind);
              snprintf(f->base,   sizeof f->base,   "%s", d->base ? d->base : "");
              snprintf(f->catId,  sizeof f->catId,  "%s", d->id);
              f->start = n; f->n = got;
            }
            n += got;
            // ARRIVAL, not final position. The index a row lands at changes on
            // every pass — a later row inserts above it — so printing one here
            // would be a different number each time for the same row. The
            // ordered list is printed once, after the loop.
            if (!tasks[k].logged) {
              tasks[k].logged = 1;
              printf("[disc] row ready: %s (%d)\n", d->title, got);
            }
          }
          nRowsBuilt = nFilter;
          memcpy(filtersBuilt, filter, sizeof(CatRow) * (size_t)nFilter);

          // ONE PUBLISH PER FRAME, at most.
          //
          // Two buckets finishing together gave two publishes back to back, and
          // cat_set_all keeps only ONE garbage block: the second would free a
          // block the drawing thread may still be walking. It also re-reads
          // progress.txt on every call. Nothing is lost by skipping one: the
          // next bucket publishes what this one left, and the final publish
          // comes after the loop.
          //
          // Only publishes in pieces when the screen is showing the PACKAGED
          // catalogue — see partialAllowed. Over anything of the owner's (the
          // cache, or a complete build from earlier this session) it would be a
          // visible regression: 16 rows become 1.
          { Uint32 now = SDL_GetTicks();
            if (partialAllowed() && (done == nTasks || now - lastPublish >= 16)) {
              lastPublish = now;
              cat_set_all(lote, n, filtersBuilt, nRowsBuilt);
              // A flag of its own: `nFilter == 1` never happens here because
              // "Continue watching" already took position 0.
              if (!markedFirst && nFilter > nFilterBase) {
                markedFirst = 1;
                mark("first network row on screen");
              }
            } }
        }
        for (q = 0; q < created; q++) pthread_join(threads[q], NULL);
        // THE FINAL ORDER, as one list. This is what gets compared between two
        // versions to prove the owner's preference order did not change; the
        // arrival lines above are in NETWORK order, which differs every launch.
        for (k = nFilterBase; k < nFilter; k++)
          printf("[disc] row %d: %s (%d)\n", k, filter[k].title, filter[k].n);
      }
      free(tasks); tasks = NULL; nTasks = 0;
      nRowsBuilt = nFilter;
      memcpy(filtersBuilt, filter, sizeof(CatRow) * (size_t)nFilter);
    }
  }

  // The watchlist and the collection go in AFTER the recommendations, not before.
  // The home uses the catalogue's FIRST positions in its rows; with Trakt's lists
  // in front (and they run to over 60 items each) the rows became the whole
  // watchlist and the recommendations never appeared. The library sweeps the whole
  // catalogue looking for the marks, so for it their position makes no difference.
  // The rows that go LAST, from thread B.
  if (okLast) pthread_join(thLast, NULL);
  if (last.n > 0 || last.nListItems > 0) {
    int base = n, l;
    // The list rows' cards go in right after the Trakt rows' — one block, so the
    // windows below can point into it.
    ENSURES(last.n + last.nListItems);
    if (last.n + last.nListItems > cap - n) {   // the realloc failed
      last.nList = last.nListItems = 0;
      if (last.n > cap - n) last.n = cap - n;
    }
    if (last.n > 0) memcpy(lote + n, last.items, sizeof(CatItem) * (size_t)last.n);
    if (last.nListItems > 0)
      memcpy(lote + n + last.n, last.listItems, sizeof(CatItem) * (size_t)last.nListItems);
    for (l = 0; l < last.nList; l++) last.list[l].start += n + last.n;
    n += last.n + last.nListItems;
    // The opt-in Trakt rows go where the owner's order puts them (see
    // homerows.h): before the first catalogue row the order places after them.
    // With no position in the order, right after "Continue watching". Their slots were kept free above, so nRowsBuilt + 2 fits.
    { CatRow rowsTrakt[2 + TL_MAX];
      int nt = 0, t, k;
      if (last.nWatch > 0 && last.nWatch <= last.n)
        traktRowFilter(&rowsTrakt[nt++], "trakt_watchlist", "Watchlist",
                       base, last.nWatch);
      if (last.nRecs > 0 && last.recStart + last.nRecs <= last.n)
        traktRowFilter(&rowsTrakt[nt++], "trakt_recommendations",
                       "Recommended for You", base + last.recStart, last.nRecs);
      for (t = 0; t < last.nList; t++) {
        char key[48], title[96];
        tl_key(last.list[t].src, last.list[t].id, key, sizeof key);
        homerows_list_title(key, title, sizeof title);
        traktRowFilter(&rowsTrakt[nt++], key, title[0] ? title : "List",
                       last.list[t].start, last.list[t].n);
      }
      for (t = 0; t < nt && nRowsBuilt < CAT_FILTER_MAX; t++) {
        int mine = prefIndex(rowsTrakt[t].key), at = 0;
        for (k = 0; k < nRowsBuilt; k++)
          if (!strcmp(filtersBuilt[k].key, "continue_watching")) at = k + 1;
        if (mine >= 0)
          for (k = at; k < nRowsBuilt; k++) {
            int theirs = prefIndex(filtersBuilt[k].key);
            if (theirs < 0 || theirs > mine) break;
            at = k + 1;
          }
        memmove(filtersBuilt + at + 1, filtersBuilt + at,
                sizeof(CatRow) * (size_t)(nRowsBuilt - at));
        filtersBuilt[at] = rowsTrakt[t];
        nRowsBuilt++;
        printf("[disc] row %d: %s (%d) — local\n", at, rowsTrakt[t].title, rowsTrakt[t].n);
      }
      for (; t < nt; t++)
        printf("[disc] no room for local row %s\n", rowsTrakt[t].title);
      fflush(stdout);
    }
  }
  free(last.items);
  free(last.listItems);
#undef ENSURES

  // A title in the account library is saved on EVERY card that shows it, not only
  // on the copy the library brought: the detail page's "+" reads the card it was
  // opened from.
  if (acclib_active()) {
    int k;
    for (k = 0; k < n; k++) if (!lote[k].inList && acclib_has(lote[k].imdb)) lote[k].inList = 1;
  }
  if (n) {
    cat_set_all(lote, n, filtersBuilt, nRowsBuilt);
    // A refresh newer than this build's row stays owed: disc_cw_collect puts it
    // over this publish on the next frame.
    cwShown(first.seq);
    cat_cache_replaced();
    completeOnScreen = 1;
    mark("network catalog published");
    printf("[disc] catalog built with %d titles\n", n);
    // It only writes the COMPLETE result, not the partial publications: a cache
    // with three rows would make the next opening start half-built and only
    // complete when the network answered — exactly what the cache exists to avoid.
    cat_write_cache(dirArtDisc);
  } else {
    printf("[disc] nothing came from the network; using the packaged catalog\n");
  }
  fflush(stdout);
  free(lote);
  searching = 0;
  return NULL;
}

void disc_start(void) {
  if (searching) return;
  // The row on screen (the cache at launch, the last build after) is the art to
  // fall back on if describing a card fails this time (trakt_decorate_batch).
  { int r, nr = cat_n_rows(), k;
    for (r = 0; r < nr; r++) {
      const CatRow *c = cat_row(r);
      if (!c || strcmp(c->key, "continue_watching")) continue;
      for (k = 0; k < c->n; k++) trakt_decorate_remember(cat_item(c->start + k));
      // ...and its next-up cards, the answer to fall back on if the episode list
      // does not arrive (buildNextUp). A launch has no previous build: without
      // these, an outage at launch emptied the row of every next-up card.
      if (!pthread_mutex_trylock(&resumeLock)) {
        if (nextKeptProfile != profiles_active()) { nNextKept = 0; nextKeptProfile = profiles_active(); }
        for (k = 0; k < c->n; k++) {
          const CatItem *it = cat_item(c->start + k);
          NextUp anchor;
          if (!it || it->progress != 0 || it->season <= 0 || it->episode <= 0 ||
              strcmp(it->kind, "series") || keptFor(it->imdb)) continue;
          memset(&anchor, 0, sizeof anchor);
          snprintf(anchor.imdb, sizeof anchor.imdb, "%.*s", (int)strcspn(it->imdb, ":"), it->imdb);
          keep(&anchor, it, 0);
        }
        pthread_mutex_unlock(&resumeLock);
      }
      break;
    } }
  searching = 1;
  if (pthread_create(&thread, NULL, build, NULL) != 0) searching = 0;
  else pthread_detach(thread);
}

// A REQUEST to rebuild, not the rebuild itself.
//
// The case this fixes: the addon list comes from the ACCOUNT and arrives with the
// sync, well after the home has already been assembled. The first build ran with
// zero addons, read zero manifests, found zero catalogues and fell back to the
// packaged catalogue — and nothing ever reconsidered it. The owner saw the
// packager's catalogue instead of their own, on every launch, because the list is
// not kept between sessions either.
//
// It stays a REQUEST because the first build may still be running when the sync
// answers: disc_start gives up silently while one is in flight, and the call
// would be lost in exactly the race this code exists to resolve.
static volatile int rebuildWanted;

void disc_rebuild(void) { rebuildWanted = 1; }
int  disc_idle(void) { return !rebuildWanted && !searching; }

void disc_step(void) {
  if (!rebuildWanted || searching) return;
  rebuildWanted = 0;
  printf("[disc] rebuilding the rows with the account's addons\n");
  fflush(stdout);
  disc_start();
}

// --- episodes on demand ------------------------------------------------------

// THE EPISODE CARDS' IMDb SCORES.
//
// They do NOT come from Cinemeta, and that is the trap: `videos[].rating` is present
// and reads "0" for a great many series — every Fallout, Game of Thrones and Stranger
// Things episode does — so a port that reads it looks like it works and quietly shows
// nothing. The web app tries this API FIRST and only falls back to the addon's field
// (fetchSeriesRatingsBySeason, metaDetailsScreen.js), which is why the same Fallout
// page shows 8.2 there and nothing here.
//
// <base>/api/shows/<tmdbId>/season-ratings returns a BARE ARRAY of seasons, each with
// an `episodes` array carrying `episode_number` and `imdb_rating` (`vote_average`
// repeats it). Checked against Fallout 106379: S1E1 "The End" = 8.2 over 23197 votes.
//
// It runs AFTER publishEpisodes, so the row is already on screen and the numbers
// arrive into it — cat_set_ep_score fills them in place rather than republishing the
// list, which would restart every thumbnail.
//
// THE RUNTIMES COME FROM HERE TOO. Each entry also carries `runtime` in minutes
// (Silo S1E1: 62), and Cinemeta's `videos` carry none — so this is the only source
// the episode list has for "62 min", and it costs nothing: the body is already here.
#ifndef NV_IMDB_RATINGS
#define NV_IMDB_RATINGS ""
#endif
static void episodeScores(long tmdb, int targetItem) {
  char url[512], *body;
  if (tmdb <= 0 || !NV_IMDB_RATINGS[0]) return;
  { const char *base = NV_IMDB_RATINGS;
    size_t n = strlen(base);
    // The property is written with and without a trailing slash across checkouts.
    snprintf(url, sizeof url, "%s%sapi/shows/%ld/season-ratings",
             base, (n && base[n - 1] == '/') ? "" : "/", tmdb); }
  body = net_download(url, 12);
  if (!body) return;
  { int filled = 0, seen = 0;
    const char *season = js_root_array(body);
    while (season) {
      const char *sEnd = js_end(season);
      int sn = (int)js_num(season, sEnd, "season_number", -1);
      const char *ep = js_array(season, sEnd, "episodes");
      while (ep) {
        const char *eEnd = js_end(ep);
        int en = (int)js_num(ep, eEnd, "episode_number", -1);
        int rt = (int)js_num(ep, eEnd, "runtime", 0);
        if (sn >= 0 && en > 0 && rt > 0) cat_set_ep_runtime(targetItem, sn, en, rt);
        // imdb_rating is the one the badge names; vote_average carries the same
        // number and is read only when the first is absent.
        double v = js_num(ep, eEnd, "imdb_rating", -1.0);
        if (v < 0.0) v = js_num(ep, eEnd, "vote_average", -1.0);
        if (sn >= 0 && en > 0 && v > 0.0 && v <= 10.0) {
          seen++;
          filled += cat_set_ep_score(targetItem, sn, en, (int)(v * 10.0 + 0.5));
        }
        ep = js_next(eEnd);
      }
      season = js_next(sEnd);
    }
    printf("[disc] episode scores: %d of %d matched an episode on screen\n",
           filled, seen); }
  free(body);
}

typedef struct { long tmdb; int targetItem; } EpScores;
static void *threadEpisodeScores(void *u) {
  const EpScores *e = u;
  episodeScores(e->tmdb, e->targetItem);
  return NULL;
}

// It publishes the critical part before any optional enrichment. That way the
// episodes row appears after the first response, without waiting for the two TMDB
// round trips used for the cast's photo and character.
static int publishEpisodes(const char *body, int targetItem, const char *title) {
#define VIDEOS_MAX 600
  CatEp *eps = malloc(sizeof(CatEp) * VIDEOS_MAX);
  int n = 0;
  if (!eps) return 0;
  const char *p = js_array(body, NULL, "videos");
  while (p && n < VIDEOS_MAX) {
    const char *f = js_end(p);
    int t = (int)js_num(p, f, "season", -1);
    if (t > 0) {
      CatEp *e = &eps[n];
      char d[24] = "";
      memset(e, 0, sizeof *e);
      e->season = t;
      e->episode = (int)js_num(p, f, "episode", 0);
      js_text(p, f, "name", e->name, sizeof e->name);
      js_text(p, f, "overview", e->synopsis, sizeof e->synopsis);
      js_text(p, f, "thumbnail", e->thumb, sizeof e->thumb);
      js_text(p, f, "released", d, sizeof d);
      disc_date_long(d, e->date, sizeof e->date);
      if (strlen(d) >= 10 && d[4] == '-' && d[7] == '-')
        snprintf(e->aired, sizeof e->aired, "%.10s", d);
      // THE EPISODE'S IMDb SCORE, in tenths. Cinemeta sends it as a STRING ("8.5"),
      // under "rating" on the videos entries and "imdbRating" on the meta itself —
      // both are read, because which one is present varies by addon.
      { char r[16] = "";
        js_text(p, f, "imdbRating", r, sizeof r);
        if (!r[0]) js_text(p, f, "rating", r, sizeof r);
        if (r[0]) {
          double v = atof(r);
          if (v > 0.0 && v <= 10.0) e->imdb = (int)(v * 10.0 + 0.5);
        } }
      n++;
    }
    p = js_next(f);
  }
  for (int i = 1; i < n; i++) {
    CatEp k = eps[i];
    int j;
    for (j = i - 1; j >= 0 &&
         (eps[j].season > k.season ||
          (eps[j].season == k.season && eps[j].episode > k.episode)); j--)
      eps[j + 1] = eps[j];
    eps[j + 1] = k;
  }
  if (n) cat_set_episodes(targetItem, eps, n);
  free(eps);
  mark("episodes on screen");
  printf("[disc] %s: %d episodes published before the extras\n", title, n);
  fflush(stdout);
  return n;
}

// Whether `targetItem` still holds the title the thread was started for. A catalogue
// swap while the fetch is in flight moves the titles under their indices, and
// writing through the old index hands this title's episodes and meta to another.
static int stillTarget(int targetItem, const char *imdb) {
  const CatItem *now = cat_item(targetItem);
  return now && !strcmp(now->imdb, imdb);
}

// What fetchEps hands on once the episodes and the basic meta are published: the
// cast photos and the episode scores, both optional, both slow.
typedef struct { CatItem edit; char imdb[32]; int targetItem, isMovie; } Enrich;
#define ENRICH_MAX 3
static int enrichAlive;

static void enrich(Enrich *en) {
  CatItem *edit = &en->edit;
  // The episode ratings and the TMDB title are two different hosts and neither
  // needs the other, so they run side by side. The ratings used to wait for the
  // whole TMDB chain because that chain was what found the id.
  { EpScores sc = { edit->tmdb, en->targetItem };
    pthread_t th;
    int threaded = 0;
    if (!en->isMovie && edit->tmdb > 0)
      threaded = pthread_create(&th, NULL, threadEpisodeScores, &sc) == 0;
    photosOfCast(edit, edit->tmdb, !en->isMovie);
    if (threaded) pthread_join(th, NULL);
    else if (!en->isMovie) episodeScores(edit->tmdb, en->targetItem); }
  if (stillTarget(en->targetItem, en->imdb)) cat_update_item(en->targetItem, edit);
  printf("[disc] %s: %d actors, dir='%s', %d seasons\n",
         edit->title, edit->nCast, edit->directing, edit->nSeasons);
  fflush(stdout);
}

static void *threadEnrich(void *u) {
  enrich(u);
  free(u);
  __atomic_sub_fetch(&enrichAlive, 1, __ATOMIC_ACQ_REL);
  return NULL;
}

static void *fetchEps(void *u) {
  int targetItem = epItem;
  const CatItem *orig = cat_item(targetItem);
  CatItem base;
  const CatItem *it;
  char url[2000], *body = NULL;
  char series[24];
  (void)u;
  if (!orig || !orig->imdb[0]) { threadEpAlive = 0; return NULL; }
  // A FILM COMES THROUGH HERE TOO. /meta/movie carries cast, directing, genres and
  // score — before, only the titles enriched in the catalogue had a cast, and the
  // film's page opened without the row. What is series-only (episodes, seasons) is
  // skipped below.
  int isMovie = strcmp(orig->kind, "series") != 0;
  base = *orig;
  it = &base;
  { const char *dp;
    snprintf(series, sizeof series, "%s", it->imdb);
    dp = strchr(series, ':');
    if (dp) *(char *)dp = 0;
    // Cinemeta only knows IMDb ids. Anything else — an addon's own catalogue
    // ("kitsu:", "porndb:", a long "jstrm:" behind its handle) — is asked of the
    // addon that declares meta for it, with the title's own type; Cinemeta would
    // answer it with an empty page.
    if (strncmp(series, "tt", 2)) {
      const char *mb = addons_meta_base(it->kind, it->imdb);
      char full[1200];
      if (!*mb) {
        printf("[disc] %s: no addon serves meta for it\n", it->title);
        threadEpAlive = 0; return NULL;
      }
      extid_expand(it->imdb, full, sizeof full);
      snprintf(url, sizeof url, "%s/meta/%s/%s.json", mb, it->kind, full);
    } else
      snprintf(url, sizeof url, "%s/meta/%s/%s.json", CINEMETA,
               isMovie ? "movie" : "series", series); }

  // ONE Cinemeta response carries ALL the seasons, and this used to download it
  // again on every season pill — hundreds of kilobytes per press on a long series.
  // The shared cache also answers when Continue watching or Next Up already
  // fetched this title's meta moments ago.
  mark("episodes: meta");
  body = net_download_cached(url, 25, DISC_META_TTL_S);
  if (!body) { threadEpAlive = 0; return NULL; }
  // A title behind a handle: each episode is asked for by the addon's OWN id
  // for it (Kitsu's "kitsu:48105:3" has no season), noted before the list
  // goes on screen so the first Play already has it.
  if (!isMovie && extid_is_handle(it->imdb)) {
    const char *v = js_array(body, NULL, "videos");
    int noted = 0;
    for (; v; v = js_next(js_end(v))) {
      const char *fv = js_end(v);
      char vid[300];
      int se = (int)js_num(v, fv, "season", -1), ep = (int)js_num(v, fv, "episode", -1);
      if (se >= 0 && ep > 0 && js_text(v, fv, "id", vid, sizeof vid)) {
        extid_note_video(it->imdb, se, ep, vid);
        noted++;
      }
    }
    printf("[disc] %s: %d episode id(s) from the addon\n", it->title, noted);
  }
  if (!isMovie && stillTarget(targetItem, it->imdb))
    publishEpisodes(body, targetItem, it->title);
  // The SAME response carries the cast, the directing and the season list. Fetching
  // again for each would be three round trips to the same place.
  {
    CatItem edit = *it;
    const char *c = js_array(body, NULL, "cast");
    int k = 0;
    while (c && k < 6) {
      size_t n2 = 0;
      const char *p2 = c;
      if (*p2 != '"') break;
      p2++;
      while (*p2 && *p2 != '"' && n2 + 1 < sizeof edit.cast[k].name)
        edit.cast[k].name[n2++] = *p2++;
      edit.cast[k].name[n2] = 0;
      edit.cast[k].role[0] = 0;   // Cinemeta does not give the character
      edit.cast[k].photo[0] = 0;
      k++;
      p2++;
      while (*p2 == ' ') p2++;
      c = (*p2 == ',') ? p2 + 1 : NULL;
      while (c && *c == ' ') c++;
    }
    edit.nCast = k;
    { const char *dr = js_array(body, NULL, "director");
      if (dr && *dr == '"') {
        size_t n2 = 0;
        dr++;
        while (*dr && *dr != '"' && n2 + 1 < sizeof edit.directing)
          edit.directing[n2++] = *dr++;
        edit.directing[n2] = 0;
      } }
    // GENRES, SCORE AND COUNTRY. They used to come only from the CATALOGUE, and
    // Cinemeta's catalogue carries none of the three: the meta line ended up with
    // the TYPE ("TV Show") in place of the genres, with no IMDb badge and no
    // country. /meta carries all three, and this function already has the response
    // in hand — not reading it was wasting a round trip already paid for.
    // THE SAME SHAPE AS ofMeta's: the TYPE first, then the genres through
    // disc_genre_label, joined by "  ·  ". Every reader (the hero's meta line,
    // detail's genre group, catalog.c's sharesGenre) skips the first field as the
    // type. Writing the bare list here made them all drop the first REAL genre, and
    // on the hero "Movie • Action" flipped to "Action • Drama" the moment this
    // prefetch landed, 400 ms into a rest.
    // ONLY WHEN THE CARD HAS NONE. A catalogue that already carried genres (the
    // TMDB addon, AIOMetadata) often lists them in another order than Cinemeta —
    // "Action, Drama" against "Drama, Action" — and the hero shows the first one,
    // so replacing them still flipped "Movie • Action" to "Movie • Drama" at the
    // same 400 ms. A genre field with no separator is the bare type: fill that.
    { const char *g = strstr(it->genre, "\xc2\xb7") ? NULL
                                                   : js_array(body, NULL, "genres");
      char list[160]; int any = 0;
      snprintf(list, sizeof list, "%s", isMovie ? "Movie" : "TV Show");
      while (g && *g == '"') {
        const char *p2 = g + 1;
        char raw[48]; size_t n3 = 0, used = strlen(list);
        while (*p2 && *p2 != '"' && n3 + 1 < sizeof raw) raw[n3++] = *p2++;
        raw[n3] = 0;
        if (raw[0])
          { snprintf(list + used, sizeof list - used, "  \xc2\xb7  %s", disc_genre_label(raw)); any = 1; }
        while (*p2 && *p2 != '"') p2++;
        if (*p2 == '"') p2++;
        while (*p2 == ' ') p2++;
        g = (*p2 == ',') ? p2 + 1 : NULL;
        while (g && *g == ' ') g++;
      }
      if (any) snprintf(edit.genre, sizeof edit.genre, "%s", list); }
    { double score = js_num(body, NULL, "imdbRating", 0.0);
      // The field arrives as "8.1" (a string or a number); we store it times 10 so
      // it fits in an int without losing the decimal place, as the rest of the
      // catalogue already does.
      if (score > 0.0) {
        int n10 = (int)(score * 10.0 + 0.5);
        if (n10 > 99) n10 /= 10;      // it already came multiplied
        edit.score = n10;
      } }
    js_text(body, NULL, "country", edit.country, sizeof edit.country);
    // The seasons present, without repeats and in order.
    { const char *v = js_array(body, NULL, "videos");
      edit.nSeasons = 0;
      while (v) {
        const char *fv = js_end(v);
        int t2 = (int)js_num(v, fv, "season", -1);
        if (t2 > 0) {
          int j, found = 0;
          for (j = 0; j < edit.nSeasons; j++)
            if (edit.seasons[j] == t2) { found = 1; break; }
          if (!found && edit.nSeasons < CAT_MAX_SEASONS)
            edit.seasons[edit.nSeasons++] = t2;
        }
        v = js_next(fv);
      }
      { int i2, j2, tmp;
        for (i2 = 0; i2 < edit.nSeasons; i2++)
          for (j2 = i2 + 1; j2 < edit.nSeasons; j2++)
            if (edit.seasons[j2] < edit.seasons[i2]) {
              tmp = edit.seasons[i2];
              edit.seasons[i2] = edit.seasons[j2];
              edit.seasons[j2] = tmp;
            } } }
    // THE TMDB ID IS IN THIS SAME BODY (`moviedb_id`), so it goes out with the first
    // publish: the cast page (person.c) and the fact sheet (extras.c) are keyed by
    // it and start their request now instead of after the enrichment below. Only a
    // title Cinemeta has no id for pays TMDB's /find.
    { long idTmdb = (long)js_num(body, NULL, "moviedb_id", 0);
      if (idTmdb <= 0) idTmdb = disc_tmdb_id(it->imdb, !isMovie);
      if (idTmdb > 0) edit.tmdb = idTmdb; }
    // It publishes text, genres and seasons before the image enrichment.
    if (stillTarget(targetItem, it->imdb)) cat_update_item(targetItem, &edit);
    mark("detail: basic meta on screen");
    // THE ENRICHMENT RUNS ON ITS OWN THREAD and this one ends here. The episode
    // thread is single, and the home's prefetchDetail starts it on every card the
    // focus rests on: holding it through the cast photos and the ratings (12 s
    // timeout) made the title the owner actually opened queue behind the one they
    // passed, and its episodes came in seconds late. Inline only when the cap is hit.
    { Enrich *en = malloc(sizeof *en);
      pthread_t th;
      if (en) {
        en->edit = edit; en->targetItem = targetItem; en->isMovie = isMovie;
        snprintf(en->imdb, sizeof en->imdb, "%s", it->imdb);
      }
      if (en && __atomic_add_fetch(&enrichAlive, 1, __ATOMIC_ACQ_REL) <= ENRICH_MAX &&
          pthread_create(&th, NULL, threadEnrich, en) == 0) {
        pthread_detach(th);
      } else {
        if (en) { __atomic_sub_fetch(&enrichAlive, 1, __ATOMIC_ACQ_REL); enrich(en); free(en); }
      }
    }
  }

  free(body);
  threadEpAlive = 0;
  return NULL;
}

// A request NOT YET SERVED, when one arrives with a thread in flight. This used to
// be `if (threadEpAlive) return;` — the request was dropped on the floor, and
// changing season while the previous one loaded left the list on the WRONG season
// forever, with no retry. Keeping the last one (rather than queueing them all) is
// right: the owner wants the season they STOPPED on, not the ones they passed through.
static int pendingItem = -1, pendingTemp;

// --- SEE ALL -----------------------------------------------------------------
//
// A list SEPARATE from the home's catalogue, on purpose: the home keeps 12 per row
// and it is the home that the library and the search sweep. Dumping 200 items of a
// catalogue in there would change what those two screens see because of a piece of
// navigation the owner may close a second later.
#define SEEALL_STEP 100        // the web app's default `skipStep` when the addon does not say

static CatItem  seeallItems[SEEALL_MAX];
static int      seeallN;
static char     seeallBase[600], seeallKind[8], seeallCat[96], seeallGenre[96], seeallTerm[256];
static int      seeallPage, seeallEnd, seeallThreadAlive, seeallError;
static unsigned seeallGeneration;
static pthread_mutex_t seeallLock = PTHREAD_MUTEX_INITIALIZER;

static void *threadSeeAll(void *u) {
  (void)u;
  for (;;) {
  char url[ADDON_REQ_MAX], base[ADDON_URL_MAX], type[8], id[96], genre[96], encoded[290], term[256], esc[800], *body;
  int raw=0, skip, cap;unsigned generation;
  pthread_mutex_lock(&seeallLock);
  skip=seeallPage;generation=seeallGeneration;
  snprintf(base,sizeof base,"%s",seeallBase);snprintf(type,sizeof type,"%s",seeallKind);
  snprintf(id,sizeof id,"%s",seeallCat);snprintf(genre,sizeof genre,"%s",seeallGenre);
  snprintf(term,sizeof term,"%s",seeallTerm);
  pthread_mutex_unlock(&seeallLock);
  int z=0;
  for(const unsigned char *c=(const unsigned char *)genre;*c&&z<(int)sizeof encoded-4;c++) {
    if((*c>='a'&&*c<='z')||(*c>='A'&&*c<='Z')||(*c>='0'&&*c<='9')||*c=='-'||*c=='_')encoded[z++]=*c;
    else {snprintf(encoded+z,4,"%%%02X",*c);z+=3;}
  }encoded[z]=0;
  // A search row's grid: the term rides every page. Most addons ignore `skip`
  // on a search and send the same page back, which the duplicate check below
  // reads as the end — so the grid is one page there and pages where it can.
  if(term[0]){urlEscape(term,esc,sizeof esc);
    if(skip)snprintf(url,sizeof url,"%s/catalog/%s/%s/search=%s&skip=%d.json",base,type,id,esc,skip);
    else snprintf(url,sizeof url,"%s/catalog/%s/%s/search=%s.json",base,type,id,esc);}
  else if(genre[0])snprintf(url,sizeof url,"%s/catalog/%s/%s/genre=%s&skip=%d.json",base,type,id,encoded,skip);
  else if(skip)snprintf(url,sizeof url,"%s/catalog/%s/%s/skip=%d.json",base,type,id,skip);
  else snprintf(url,sizeof url,"%s/catalog/%s/%s.json",base,type,id);
  body=net_download(url,10);
  cap=strstr(id,"top100")?100:strstr(id,"top250")?250:SEEALL_MAX;
  pthread_mutex_lock(&seeallLock);
  if(generation!=seeallGeneration){pthread_mutex_unlock(&seeallLock);free(body);continue;}
  pthread_mutex_unlock(&seeallLock);
  const char *first=body?js_array(body,NULL,"metas"):NULL;
  int valid=body&&strstr(body,"\"metas\"");
  int added=0;
  for(const char *p=first;p;p=js_next(js_end(p))) {
    const char *f=js_end(p);raw++;
    CatItem it;
    if (ofMeta(p, f, type, &it)) {
      pthread_mutex_lock(&seeallLock);
      int duplicate=0;
      for(int i=0;i<seeallN;i++)if(it.imdb[0]&&!strcmp(seeallItems[i].imdb,it.imdb)&&!strcmp(seeallItems[i].kind,it.kind)){duplicate=1;break;}
      if(generation==seeallGeneration&&seeallN<cap&&!duplicate){seeallItems[seeallN++]=it;added++;}
      pthread_mutex_unlock(&seeallLock);
    }
  }
  free(body);
  pthread_mutex_lock(&seeallLock);
  if(generation!=seeallGeneration){pthread_mutex_unlock(&seeallLock);continue;}
  seeallError=!valid;
  // The skip uses the quantity received, not a presumed 100. Many addons deliver
  // 20/50 per page. A repetition with no new ids also ends the pagination.
  if(valid){seeallPage+=raw;if(!raw||!added||seeallN>=cap)seeallEnd=1;}
  seeallThreadAlive=0;
  pthread_mutex_unlock(&seeallLock);
  return NULL;
  }
}

static void seeallFire(void) {
  pthread_t t;
  pthread_mutex_lock(&seeallLock);
  if (seeallThreadAlive || seeallEnd || !seeallBase[0]) {pthread_mutex_unlock(&seeallLock);return;}
  seeallThreadAlive = 1;
  seeallError=0;
  if (pthread_create(&t, NULL, threadSeeAll, NULL) != 0) seeallThreadAlive = 0;
  else pthread_detach(t);
  pthread_mutex_unlock(&seeallLock);
}

void disc_seeall_open(const char *base, const char *kind, const char *catId) {
  disc_seeall_filter(base,kind,catId,"");
}
static void seeallStart(const char *base, const char *kind, const char *catId,
                        const char *genre, const char *term) {
  if (!base || !kind || !catId) return;
  if (!genre) genre = "";
  if (!term) term = "";
  pthread_mutex_lock(&seeallLock);
  // The same catalogue that is already open: it keeps what has been read instead of
  // starting from scratch (the owner may have gone back and come in again).
  if (!strcmp(seeallBase, base) && !strcmp(seeallKind, kind) && !strcmp(seeallCat, catId)
      && !strcmp(seeallGenre,genre) && !strcmp(seeallTerm,term) && seeallN > 0) {
    pthread_mutex_unlock(&seeallLock);
    return;
  }
  snprintf(seeallBase, sizeof seeallBase, "%s", base);
  snprintf(seeallKind, sizeof seeallKind, "%s", kind);
  snprintf(seeallCat,  sizeof seeallCat,  "%s", catId);
  snprintf(seeallGenre,sizeof seeallGenre,"%s",genre);
  snprintf(seeallTerm,sizeof seeallTerm,"%s",term);
  seeallN = 0; seeallPage = 0; seeallEnd = 0;seeallError=0;seeallGeneration++;
  pthread_mutex_unlock(&seeallLock);
  seeallFire();
}

void disc_seeall_filter(const char *base, const char *kind, const char *catId,const char *genre) {
  seeallStart(base, kind, catId, genre, "");
}
void disc_seeall_search(const char *base, const char *kind, const char *catId, const char *term) {
  seeallStart(base, kind, catId, "", term);
}

void disc_seeall_more(void) { seeallFire(); }
int  disc_seeall_n(void) { pthread_mutex_lock(&seeallLock);int n=seeallN;pthread_mutex_unlock(&seeallLock);return n; }
int  disc_seeall_loading(void) { pthread_mutex_lock(&seeallLock);int n=seeallThreadAlive;pthread_mutex_unlock(&seeallLock);return n; }
int  disc_seeall_end(void) { pthread_mutex_lock(&seeallLock);int n=seeallEnd;pthread_mutex_unlock(&seeallLock);return n; }
int  disc_seeall_error(void) { pthread_mutex_lock(&seeallLock);int n=seeallError;pthread_mutex_unlock(&seeallLock);return n; }
void disc_seeall_close(void) { /* it keeps what it read; see disc_seeall_open */ }

int disc_seeall_item(int i, CatItem *dst) {
  int ok = 0;
  pthread_mutex_lock(&seeallLock);
  if (dst && i >= 0 && i < seeallN) { memcpy(dst, &seeallItems[i], sizeof *dst); ok = 1; }
  pthread_mutex_unlock(&seeallLock);
  return ok;
}

// --- GROWING A HOME ROW ------------------------------------------------------
//
// Every home row used to end in a "See all" card: the row showed twelve, the
// catalogue had hundreds, and the card was the only door to the thirteenth. The
// row now simply KEEPS GOING — reaching its end asks the catalogue for the page
// after what is already on screen, and the new items go into the row itself.
//
// It is NOT the "See all" list above, and the difference matters: that one keeps
// a catalogue of its own precisely so a piece of navigation does not change what
// the library and the search sweep. Here the point IS the home's own row, so the
// page goes into the shared catalogue, through cat_row_grow.
//
// ONE PAGE AT A TIME, for the whole home. The owner walks one row at a time, and
// a single request in flight means one thread, one staging buffer and no
// question of two pages landing in the wrong rows.
#define ROW_PAGE 60

static CatItem rowItems[ROW_PAGE];
static int  rowN, rowRaw, rowReady, rowAlive, rowValid;
static char rowKey[192], rowBase[600], rowKind[8], rowCat[96];
static int  rowSkip;
static pthread_mutex_t rowLock = PTHREAD_MUTEX_INITIALIZER;

// The rows that have nothing more to give, by catalogue key. Without this the
// home asks again on the very next frame — the focus is still sitting on the last
// poster, which is what triggers the request — and a catalogue at its end (or an
// addon that is down) would be asked for the same page forever.
//
// Twice CAT_FILTER_MAX so it cannot fill while the home has rows to page: at 24
// rows this never wraps.
static char rowEnded[CAT_FILTER_MAX * 2][192];
static int  nRowEnded;
static int rowIsEnded(const char *key) {
  for (int i = 0; i < nRowEnded; i++) if (!strcmp(rowEnded[i], key)) return 1;
  return 0;
}
static void rowEnd(const char *key) {
  if (rowIsEnded(key)) return;
  if (nRowEnded >= (int)(sizeof rowEnded / sizeof rowEnded[0])) return;
  snprintf(rowEnded[nRowEnded++], sizeof rowEnded[0], "%s", key);
}

static void *threadRow(void *u) {
  char url[ADDON_REQ_MAX], base[ADDON_URL_MAX], type[8], id[96];
  char *body;
  const char *p;
  int skip, raw = 0, got = 0, valid;
  (void)u;
  pthread_mutex_lock(&rowLock);
  skip = rowSkip;
  snprintf(base, sizeof base, "%s", rowBase);
  snprintf(type, sizeof type, "%s", rowKind);
  snprintf(id,   sizeof id,   "%s", rowCat);
  pthread_mutex_unlock(&rowLock);
  if (skip) snprintf(url, sizeof url, "%s/catalog/%s/%s/skip=%d.json", base, type, id, skip);
  else      snprintf(url, sizeof url, "%s/catalog/%s/%s.json", base, type, id);
  // The same 8 s as readCatalog, for the same reason: an addon that is not
  // answering is not going to.
  { Uint32 t0 = SDL_GetTicks();
    body = net_download(url, 8);
    printf("[disc] next page of %s (skip=%d): %u ms%s\n", id, skip,
           (unsigned)(SDL_GetTicks() - t0), body ? "" : " (failed)");
    fflush(stdout); }
  valid = body && strstr(body, "\"metas\"") ? 1 : 0;
  for (p = body ? js_array(body, NULL, "metas") : NULL; p; p = js_next(js_end(p))) {
    const char *f = js_end(p);
    raw++;
    if (got < ROW_PAGE && ofMeta(p, f, type, &rowItems[got])) got++;
  }
  free(body);
  pthread_mutex_lock(&rowLock);
  rowN = got; rowRaw = raw; rowValid = valid;
  rowReady = 1; rowAlive = 0;
  pthread_mutex_unlock(&rowLock);
  return NULL;
}

void disc_row_more(const char *key, const char *base, const char *kind,
                   const char *catId, int have) {
  pthread_t t;
  if (!key || !*key || !base || !*base || !kind || !catId || !*catId) return;
  if (have < 1 || rowIsEnded(key)) return;
  pthread_mutex_lock(&rowLock);
  // One page in flight for the whole home, and the one that has LANDED is not
  // overwritten before disc_row_collect has put it in its row.
  if (rowAlive || rowReady) { pthread_mutex_unlock(&rowLock); return; }
  snprintf(rowKey,  sizeof rowKey,  "%s", key);
  snprintf(rowBase, sizeof rowBase, "%s", base);
  snprintf(rowKind, sizeof rowKind, "%s", kind);
  snprintf(rowCat,  sizeof rowCat,  "%s", catId);
  // THE SKIP IS WHAT THE ROW ALREADY HOLDS, and the duplicate check below is what
  // makes that safe against either kind of addon. One that honours `skip` answers
  // with the items after those; one that ignores it answers with the first page
  // again, whose first `have` items are the ones on screen and get dropped —
  // leaving exactly the remainder of that page, which is what was wanted.
  rowSkip = have;
  rowN = rowRaw = 0; rowValid = 0;
  rowAlive = 1;
  if (pthread_create(&t, NULL, threadRow, NULL) != 0) rowAlive = 0;
  else pthread_detach(t);
  pthread_mutex_unlock(&rowLock);
}

int disc_row_loading(const char *key) {
  int busy;
  if (!key) return 0;
  pthread_mutex_lock(&rowLock);
  busy = (rowAlive || rowReady) && !strcmp(rowKey, key);
  pthread_mutex_unlock(&rowLock);
  return busy;
}

int disc_row_ended(const char *key) { return key && rowIsEnded(key); }

// ON THE DRAWING THREAD, and that is the point of the staging buffer.
//
// cat_row_grow rewrites the item array from the insertion point on and moves the
// rows after it. Done from the worker, the drawing thread would be walking those
// very windows at that moment; done here, between two frames, there is nobody
// mid-row. The network — the part worth a thread — has already happened.
int disc_row_collect(void) {
  CatItem page[ROW_PAGE];
  const CatRow *f = NULL;
  char key[192];
  int got, raw, valid, r, nr, grown = 0;
  pthread_mutex_lock(&rowLock);
  if (!rowReady) { pthread_mutex_unlock(&rowLock); return 0; }
  got = rowN; raw = rowRaw; valid = rowValid;
  snprintf(key, sizeof key, "%s", rowKey);
  if (got > 0) memcpy(page, rowItems, sizeof(CatItem) * (size_t)got);
  rowReady = 0;
  pthread_mutex_unlock(&rowLock);

  nr = cat_n_rows();
  for (r = 0; r < nr; r++) {
    const CatRow *c = cat_row(r);
    if (c && !strcmp(c->key, key)) { f = c; break; }
  }
  // The catalogue was republished under the request (a late row from discovery,
  // a change of profile). The page is dropped rather than guessed at: the index
  // it was asked for no longer names the same row.
  if (!f) return 0;

  // WHAT THE ROW ALREADY HAS DOES NOT GO IN TWICE. It is both the ordinary
  // overlap of an addon that ignores `skip` and the signal that the catalogue has
  // run out: a page with nothing new in it ends the row.
  { int keep = 0;
    for (int i = 0; i < got; i++) {
      int dup = 0;
      if (!page[i].imdb[0]) continue;
      for (int c = 0; c < f->n && f->start + c < cat_n() && !dup; c++) {
        const CatItem *there = cat_item(f->start + c);
        if (there && !strcmp(there->imdb, page[i].imdb)) dup = 1;
      }
      for (int c = 0; c < keep && !dup; c++)
        if (!strcmp(page[c].imdb, page[i].imdb)) dup = 1;
      if (!dup) page[keep++] = page[i];
    }
    got = keep; }

  if (got > 0) grown = cat_row_grow(r, page, got);
  // The end, in every shape it comes in: an answer that was not a catalogue, an
  // empty one, one that brought only what was already there, and the CAT_MAX
  // ceiling refusing the rest. A failed request counts as the end too — the focus
  // is still on the last poster and would otherwise ask again every frame, which
  // on a dead addon is a request loop. The next launch asks again.
  if (!valid || !raw || got < 1 || grown < got) rowEnd(key);
  if (grown) printf("[disc] row grew: %s (+%d)\n", key, grown);
  return grown;
}

void disc_episodes(int indexItem, int season) {
  if (threadEpAlive) { pendingItem = indexItem; pendingTemp = season; return; }
  // The list is now SINGLE and covers every season, so having any episode of this
  // title is already enough — changing tab asks for nothing.
  (void)season;
  if (cat_n_episodes(indexItem) > 0) return;
  epItem = indexItem; epTemp = season;
  threadEpAlive = 1;
  if (pthread_create(&threadEp, NULL, fetchEps, NULL) != 0) threadEpAlive = 0;
  else pthread_detach(threadEp);
}

int disc_episodes_loading(int indexItem) {
  return (threadEpAlive && epItem == indexItem) || pendingItem == indexItem;
}

// Called every frame by whoever draws, so the stored request can go out as soon as
// the previous thread frees up.
void disc_episodes_pending(void) {
  int i, t;
  if (threadEpAlive || pendingItem < 0) return;
  i = pendingItem; t = pendingTemp;
  pendingItem = -1;
  disc_episodes(i, t);
}

// Opening a credit from an actor's filmography, or a "More like this" item, needs
// the meta of a title the owner's catalogue does NOT have. Before, those items were
// greyed out and would not open, which left the filmography decorative.
//
// The meta comes from Cinemeta, the same source as the rest of the catalogue, and
// the item goes in at the END of the array (cat_append). The type is not known in
// advance — TMDB says "movie"/"tv" in the credit, but Trakt's related item does not
// — so it tries film and, failing that, series. Two calls in the worst case, one in
// the common one.
static char sobId[24];
static long sobTmdb;          // when > 0, the IMDb id still has to be resolved
static char sobKind[8];
static int  sobIndex = -1;   // the result, consumed by disc_title_ready
static int  sobThreadAlive;
static pthread_t sobThread;

static void *fetchTitle(void *arg) {
  char url[200], id[24], *body;
  int found = -1, step;
  (void)arg;
  snprintf(id, sizeof id, "%s", sobId);

  // An actor's credit arrives with the TMDB id, not the IMDb one — combined_credits
  // does not carry imdb_id. `external_ids` does the translation, and it is a single
  // call, made only when the owner opens the credit.
  if (sobTmdb > 0) {
    const char *key = disc_key_tmdb();
    id[0] = 0;
    if (key && key[0]) {
      snprintf(url, sizeof url, "%s/%s/%ld/external_ids?api_key=%s", TMDB,
               strcmp(sobKind, "tv") ? "movie" : "tv", sobTmdb, key);
      body = net_download(url, 15);
      if (body) { js_text(body, NULL, "imdb_id", id, sizeof id); free(body); }
    }
    if (!id[0] || id[0] != 't') {
      printf("[disc] on demand tmdb %ld -> no imdb\n", sobTmdb); fflush(stdout);
      sobIndex = -1; sobThreadAlive = 0; return NULL;
    }
    // Already have it? Then just open it.
    { int j = cat_index_by_imdb(id);
      if (j >= 0) { sobIndex = j; sobThreadAlive = 0; return NULL; } }
  }

  // The kind that is KNOWN goes first: a TMDB credit says movie/tv, a related
  // item inherits its title's. Only an unknown kind needs the second guess.
  { int seriesFirst = !strcmp(sobKind, "tv") || !strcmp(sobKind, "series");
  for (step = 0; step < 2 && found < 0; step++) {
    const char *kind = (step ^ seriesFirst) ? "series" : "movie";
    snprintf(url, sizeof url, "%s/meta/%s/%s.json", CINEMETA, kind, id);
    body = net_download_cached(url, 20, DISC_META_TTL_S);
    if (!body) continue;
    { const char *m = strstr(body, "\"meta\"");
      CatItem it;
      if (m && ofMeta(m, NULL, kind, &it)) {
        // The request's own id wins: Cinemeta sometimes returns the field empty,
        // and without it the title would go into the catalogue with no key and
        // could neither be reopened nor matched with progress.
        if (!it.imdb[0]) snprintf(it.imdb, sizeof it.imdb, "%s", id);
        found = cat_append(&it);
      } }
    free(body);
  } }
  printf("[disc] on demand %s -> index %d\n", id, found); fflush(stdout);
  sobIndex = found;
  sobThreadAlive = 0;
  return NULL;
}

void disc_request_title_tmdb(long tmdbId, const char *kind) {
  if (tmdbId <= 0 || sobThreadAlive) return;
  sobTmdb = tmdbId;
  snprintf(sobKind, sizeof sobKind, "%s", kind ? kind : "movie");
  sobId[0] = 0;
  sobIndex = -1;
  sobThreadAlive = 1;
  if (pthread_create(&sobThread, NULL, fetchTitle, NULL) != 0) sobThreadAlive = 0;
  else pthread_detach(sobThread);
}

void disc_request_title(const char *imdb) {
  disc_request_title_kind(imdb, NULL);
}

void disc_request_title_kind(const char *imdb, const char *kind) {
  char id[24];
  const char *dp;
  if (!imdb || imdb[0] != 't' || sobThreadAlive) return;
  // Cuts the episode suffix, if it comes: the meta belongs to the TITLE.
  dp = strchr(imdb, ':');
  if (dp) { size_t k = (size_t)(dp - imdb);
            if (k >= sizeof id) k = sizeof id - 1;
            memcpy(id, imdb, k); id[k] = 0; }
  else snprintf(id, sizeof id, "%s", imdb);
  if (cat_index_by_imdb(id) >= 0) return;   // ja temos
  snprintf(sobId, sizeof sobId, "%s", id);
  snprintf(sobKind, sizeof sobKind, "%s", kind ? kind : "");
  sobTmdb = 0;
  sobIndex = -1;
  sobThreadAlive = 1;
  if (pthread_create(&sobThread, NULL, fetchTitle, NULL) != 0) sobThreadAlive = 0;
  else pthread_detach(sobThread);
}

int disc_title_ready(void) { int v = sobIndex; sobIndex = -1; return v; }
int disc_title_searching(void) { return sobThreadAlive; }
