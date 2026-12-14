#include "catalog.h"
#include "discover.h"
#include "data.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <strings.h>   // strcasecmp
#include <unistd.h>    // fsync
#include <fcntl.h>

// Allocated as it arrives, not sized by a guessed number.
static CatItem *items;
// Goes up whenever items can have MOVED — a row inserted, grown, dropped or the
// whole set replaced. Appending at the end moves nothing and does not count.
static int revision;
int cat_revision(void) { return revision; }
static CatRow filters[CAT_FILTER_MAX];
static int nFilters;
static int nAllocated;
// 1 while the catalogue on screen came from the on-disk cache and not from this
// session's network. See the note in catalog.h.
static int cameOfCache;

void cat_backdrop_shrink(char *url, unsigned size, unsigned width) {
  char *o;
  char new[1024];
  if (!url || !*url) return;
  o = strstr(url, "/t/p/original/");
  if (!o) return;
  if (size > sizeof new) size = sizeof new;
  snprintf(new, sizeof new, "%.*s/t/p/w%u/%s", (int)(o - url), url, width, o + 14);
  snprintf(url, size, "%s", new);
}

static void keepSeasons(CatItem *v, int count);
// Defined below, next to cat_set_all — the two callers that put items in are
// there and it reads `items`, which is declared above this line.
static void applyProgress(int from, int to);

static int ensureSpace(int want) {
  CatItem *new;
  int target;
  if (want <= nAllocated) return 1;
  if (want > CAT_MAX) want = CAT_MAX;
  target = nAllocated ? nAllocated * 2 : 64;
  while (target < want) target *= 2;
  new = realloc(items, sizeof(CatItem) * (size_t)target);
  if (!new) return 0;
  memset(new + nAllocated, 0, sizeof(CatItem) * (size_t)(target - nAllocated));
  items = new;
  nAllocated = target;
  return 1;
}
static char dirWriting[512];

// Episodes of every title in a single array, with a range per title. A
// [title][episode] matrix would spend memory on the worst case across 40 titles,
// most of which are films with no episodes at all.
#define CAT_EP_MAX 600
static CatEp eps[CAT_EP_MAX];
static int nEps;
// THE EPISODE RANGES ARE KEPT BY TITLE, NOT BY SLOT. They used to be two arrays
// indexed like items[], and every catalogue change — discovery publishing a row,
// a search result or a credit appended, the rebuild after the player closes —
// zeroed all of them, because the indices no longer meant the same titles. The
// title page then sat with no episode list (the picker and the rows gone) until
// its retry asked again, seconds later or, with the tries spent, never. Keyed by
// the id, a range survives every swap; eps[] is only emptied when it is full.
#define CAT_EP_TITLES 48
typedef struct { char imdb[24]; int start, count; unsigned used; } EpRange;
static EpRange epRanges[CAT_EP_TITLES];
static unsigned epClock;
static const char *itemId(int indexItem);
static EpRange *rangeById(const char *id) {
  if (!id || !id[0]) return NULL;
  for (int k = 0; k < CAT_EP_TITLES; k++)
    if (epRanges[k].count > 0 && !strcmp(epRanges[k].imdb, id)) return &epRanges[k];
  return NULL;
}
static EpRange *rangeOf(int indexItem) { return rangeById(itemId(indexItem)); }
// The title's slot, or the least recently written one to reuse.
static EpRange *rangeClaim(const char *id) {
  EpRange *r = rangeById(id), *old = &epRanges[0];
  if (r) return r;
  for (int k = 0; k < CAT_EP_TITLES; k++) {
    if (epRanges[k].count == 0) return &epRanges[k];
    if (epRanges[k].used < old->used) old = &epRanges[k];
  }
  return old;
}
static void rangesClear(void) { memset(epRanges, 0, sizeof epRanges); nEps = 0; }

// Playback progress is a position, not proof that the title was marked as
// watched. Trakt's history is kept separate, by stable identity, so that a
// change of catalogue does not turn an index into an identity and so that high
// progress does not mask a known real history.
typedef struct {
  char imdb[32];
  char kind[8];
  int known;
  int watched;
} CatHistory;

static CatHistory history[CAT_MAX];
static int nHistory;

static void id_base(const char *origin, char *destination, size_t size) {
  size_t n = 0;
  if (!destination || size == 0) return;
  if (origin) {
    while (origin[n] && origin[n] != ':' && n + 1 < size) n++;
    memcpy(destination, origin, n);
  }
  destination[n] = 0;
}

static const char *kind_base(const char *kind) {
  if (kind && (!strcmp(kind, "series") || !strcmp(kind, "show"))) return "series";
  return "movie";
}

static int history_pos(const char *imdb, const char *kind, int create) {
  char id[32];
  int i;
  id_base(imdb, id, sizeof id);
  if (!id[0]) return -1;
  for (i = 0; i < nHistory; i++)
    if (!strcmp(history[i].imdb, id) &&
        !strcmp(history[i].kind, kind_base(kind))) return i;
  if (!create || nHistory >= CAT_MAX) return -1;
  snprintf(history[nHistory].imdb, sizeof history[nHistory].imdb, "%s", id);
  snprintf(history[nHistory].kind, sizeof history[nHistory].kind, "%s", kind_base(kind));
  return nHistory++;
}

// The modal's internal reading: -1 = history not queried yet, 0 = confirmed
// unwatched, 1 = confirmed watched.
int cat_history_state_item(int index_) {
  const CatItem *it = cat_item(index_);
  int p;
  if (!it || !it->imdb[0]) return -1;
  p = history_pos(it->imdb, it->kind, 0);
  return p >= 0 && history[p].known ? history[p].watched : -1;
}

// The same reading by identity, for callers that hold a CatItem and not its index
// (the home's watched badge). It MUST be the modal's reading: the badge once took
// progress >= 90 instead, so a title with a stray 100% resume point synced in from
// elsewhere wore the tick while the modal, reading the real history, offered only
// "Mark as watched" — a mark that could not be taken off.
int cat_history_state_id(const char *imdb, const char *kind) {
  int p = history_pos(imdb, kind, 0);
  return p >= 0 && history[p].known ? history[p].watched : -1;
}

// Updates the history snapshot only after a 2xx from Trakt. The key is the IMDb
// id with no episode suffix, never the array index.
void cat_history_set_id(const char *imdb, const char *kind, int watched) {
  int p = history_pos(imdb, kind, 1);
  if (p < 0) return;
  history[p].known = 1;
  history[p].watched = watched ? 1 : 0;
}

// Compatibility for older callers that only know the IMDb id. The series is
// inferred from the catalogue itself where possible; the episode suffix is the
// fallback for items that have not entered the array yet.
const char *cat_kind_by_imdb(const char *imdb) {
  int i = cat_index_by_imdb(imdb);
  if (i >= 0 && cat_item(i)) return cat_item(i)->kind;
  return (imdb && strchr(imdb, ':')) ? "series" : "movie";
}

static int n = 0;
static const char *itemId(int indexItem) {
  int m = n;
  if (m < 1 || !items) return NULL;
  indexItem = ((indexItem % m) + m) % m;
  return items[indexItem].imdb;
}

// MAY THIS PROGRESS LINE GO ONTO THIS CARD? A card whose id names its episode
// ("tt…:29:4" — every series card in Continue watching) takes only THAT episode's
// line; a bare id ("tt…", a catalogue row) takes any line of its work.
//
// Every path that puts progress onto items asks this, and must. The sync did not:
// it re-applied the account's rows every five minutes onto the FIRST item of each
// work — the Continue watching card — so a next-up "S29 E4" turned back into the
// finished "S29 E3" at 100%, its episode name wiped, and stayed so (the line on
// disk was unchanged, so nothing asked the row to rebuild).
static int lineFitsCard(const char *itemImdb, int season, int episode) {
  const char *dp = strchr(itemImdb, ':');
  int s2, e2;
  if (!dp || season <= 0 || episode <= 0) return 1;
  if (sscanf(dp, ":%d:%d", &s2, &e2) != 2) return 1;
  return s2 == season && e2 == episode;
}

// Copies the field up to the next '|' (or end of line), without overflowing the
// destination.
static const char *field(const char *p, char *destination, size_t size) {
  size_t k = 0;
  while (*p && *p != '|' && *p != '\n') {
    if (k + 1 < size) destination[k++] = *p;
    p++;
  }
  destination[k] = 0;
  return (*p == '|') ? p + 1 : p;
}

int cat_load(const char *dirArt) {
  char path[600];
  snprintf(path, sizeof path, "%s/catalog.txt", dirArt);
  FILE *f = fopen(path, "r");
  if (!f) { printf("catalog: %s missing, carrying on without it\n", path); return 0; }

  char line[2048];
  n = 0;
  while (n < CAT_MAX && ensureSpace(n + 1) && fgets(line, sizeof line, f)) {
    if (line[0] == '\n' || line[0] == '#') continue;
    CatItem *it = &items[n];
    char rel[512];
    const char *p = line;
    p = field(p, rel, sizeof rel);
    // the paths in the file are relative to the art folder
    if (rel[0]) snprintf(it->backdrop, sizeof it->backdrop, "%s/%s", dirArt, rel);
    else it->backdrop[0] = 0;
    p = field(p, rel, sizeof rel);
    if (rel[0]) snprintf(it->poster, sizeof it->poster, "%s/%s", dirArt, rel);
    else it->poster[0] = 0;
    p = field(p, rel, sizeof rel);
    if (rel[0]) snprintf(it->logo, sizeof it->logo, "%s/%s", dirArt, rel);
    else it->logo[0] = 0;
    p = field(p, it->title, sizeof it->title);
    p = field(p, it->genre, sizeof it->genre);
    // The package's catalogue stores the genre ALREADY COMPOSED and in English
    // ("Movie  ·  Science Fiction  ·  Action"). It translates each piece between
    // the separators; the first one ("Movie"/"TV Show") passes through the table
    // unchanged. Done here, on reading, because `genre` is read by several
    // screens and translating while drawing would leave each of them to work it
    // out on its own.
    { char output[sizeof it->genre]; size_t o = 0;
      const char *q = it->genre;
      const char *SEP = "  \xc2\xb7  ";
      while (*q && o + 1 < sizeof output) {
        const char *sp = strstr(q, SEP);
        char part[64]; size_t n = sp ? (size_t)(sp - q) : strlen(q);
        const char *pt;
        if (n >= sizeof part) n = sizeof part - 1;
        memcpy(part, q, n); part[n] = 0;
        pt = disc_genre_label(part);
        o += (size_t)snprintf(output + o, sizeof output - o, "%s%s",
                              o ? SEP : "", pt);
        if (!sp) break;
        q = sp + strlen(SEP);
      }
      if (o) snprintf(it->genre, sizeof it->genre, "%s", output); }
    p = field(p, it->meta, sizeof it->meta);
    p = field(p, it->age_rating, sizeof it->age_rating);
    field(p, it->synopsis, sizeof it->synopsis);
    it->imdb[0] = 0;
    snprintf(it->kind, sizeof it->kind, "movie");
    n++;
  }
  fclose(f);

  // ids.txt is a SEPARATE file, one "tt1234567<TAB>movie|series" line per title,
  // in the same order. It stayed out of catalog.txt so as not to disturb the
  // column order of a file that already has a parser and data. Without it the app
  // runs the same, it just cannot ask the addons for sources.
  snprintf(path, sizeof path, "%s/ids.txt", dirArt);
  f = fopen(path, "r");
  if (f) {
    int i = 0;
    while (i < n && fgets(line, sizeof line, f)) {
      char *tab = strchr(line, '\t');
      char *end;
      if (tab) {
        *tab = 0;
        snprintf(items[i].kind, sizeof items[i].kind, "%s", tab + 1);
        end = items[i].kind + strlen(items[i].kind);
        while (end > items[i].kind && (end[-1] == '\n' || end[-1] == '\r')) *--end = 0;
      }
      snprintf(items[i].imdb, sizeof items[i].imdb, "%s", line);
      { char *e = items[i].imdb + strlen(items[i].imdb);
        while (e > items[i].imdb && (e[-1] == '\n' || e[-1] == '\r')) *--e = 0; }
      i++;
    }
    fclose(f);
    printf("catalog: %d ids\n", i);
  }

  // The cast comes in a separate file, one line per title, in the same order:
  // "name~role~photo;name~role~photo|directing". Separate because it is a very
  // different size from the rest and would change the catalogue's line with every
  // extra actor.
  snprintf(path, sizeof path, "%s/cast.txt", dirArt);
  FILE *fe = fopen(path, "r");
  if (fe) {
    for (int i = 0; i < n && fgets(line, sizeof line, fe); i++) {
      char *bar = strchr(line, '|');
      if (bar) {
        *bar = 0;
        char *d = bar + 1, *end = d + strlen(d);
        while (end > d && (end[-1] == '\n' || end[-1] == '\r')) *--end = 0;
        snprintf(items[i].directing, sizeof items[i].directing, "%s", d);
      }
      char *p2 = line;
      while (*p2 && items[i].nCast < 6) {
        char *pv = strchr(p2, ';');
        if (pv) *pv = 0;
        char *t1 = strchr(p2, '~');
        if (t1) {
          *t1 = 0;
          char *t2 = strchr(t1 + 1, '~');
          if (t2) *t2 = 0;
          int k = items[i].nCast;
          snprintf(items[i].cast[k].name, 64, "%s", p2);
          snprintf(items[i].cast[k].role, 64, "%s", t1 + 1);
          if (t2 && t2[1] && t2[1] != '\n')
            snprintf(items[i].cast[k].photo, 512, "%s/%s", dirArt, t2 + 1);
          items[i].nCast++;
        }
        if (!pv) break;
        p2 = pv + 1;
      }
    }
    fclose(fe);
  }

  // extra.txt: "score|providerLogo|providerName|progress|season|episode|remainingMin",
  // in the same order. Progress went in as the FOURTH column so as not to
  // invalidate older files: missing, the field stays 0 and the bar disappears,
  // which is the right behaviour for anyone who never started the title.
  snprintf(path, sizeof path, "%s/extra.txt", dirArt);
  FILE *fx = fopen(path, "r");
  if (fx) {
    for (int i = 0; i < n && fgets(line, sizeof line, fx); i++) {
      char c1[32] = "", c2[512] = "", c3[64] = "", c4[16] = "";
      char c5[16] = "", c6[16] = "", c7[16] = "";
      const char *q = line;
      q = field(q, c1, sizeof c1);
      q = field(q, c2, sizeof c2);
      q = field(q, c3, sizeof c3);
      q = field(q, c4, sizeof c4);
      q = field(q, c5, sizeof c5);
      q = field(q, c6, sizeof c6);
      field(q, c7, sizeof c7);
      items[i].score = atoi(c1);
      items[i].progress = atoi(c4);
      items[i].season = atoi(c5);
      items[i].episode  = atoi(c6);
      items[i].remainingMin = atoi(c7);
      if (c2[0]) snprintf(items[i].providerLogo, sizeof items[i].providerLogo, "%s/%s", dirArt, c2);
      snprintf(items[i].providerName, sizeof items[i].providerName, "%s", c3);
    }
    fclose(fx);
  }

  // progress.txt: "tt1234567<TAB>positionSec<TAB>durationSec<TAB>season<TAB>
  // episode<TAB>lastWatchedMs" per line, which is what THIS app recorded. The
  // scan tolerates a short line: everything from the fourth field on was added
  // later, and a file written by an older build still loads. It comes after extra.txt on purpose — what was
  // watched here is more recent than the snapshot brought from the web app.
  snprintf(path, sizeof path, "%s/progress.txt", dirArt);
  { FILE *fp = fopen(path, "r");
    int applied = 0;
    if (fp) {
      while (fgets(line, sizeof line, fp)) {
        char id[24]; double pos, duration; int i;
        int season = 0, episode = 0;
        long long ms = 0;
        if (sscanf(line, "%23s %lf %lf %d %d %lld", id, &pos, &duration, &season, &episode, &ms) < 3 || duration <= 1.0) continue;
        for (i = 0; i < n; i++) {
          // The catalogue's id may carry an episode ("tt123:4:9"); compare only
          // the title's prefix, which is what identifies the work.
          if (!strncmp(items[i].imdb, id, strlen(id)) &&
              (items[i].imdb[strlen(id)] == 0 || items[i].imdb[strlen(id)] == ':')) {
            if (!lineFitsCard(items[i].imdb, season, episode)) continue;
            items[i].progress = cat_pct(pos, duration);
            items[i].remainingMin = (int)((duration - pos) / 60.0 + 0.5);
            items[i].resumedMs = ms;
            if(season>0 && episode>0) {
              if(items[i].season!=season || items[i].episode!=episode) {
                items[i].nameEpisode[0]=0; items[i].thumbEp[0]=0;
              }
              items[i].season=season; items[i].episode=episode;
            }
            applied++;
            break;
          }
        }
      }
      fclose(fp);
      if (applied) printf("catalog: %d progress entries from this app\n", applied);
    }
    snprintf(dirWriting, sizeof dirWriting, "%s", dirArt);
  }

  // episodes.txt: "index|season|episode|name|duration|date|synopsis".
  // The index goes first because only some titles have episodes — one line per
  // title, as in the other files, would waste most of the lines.
  snprintf(path, sizeof path, "%s/episodes.txt", dirArt);
  { FILE *fe2 = fopen(path, "r");
    rangesClear();
    if (fe2) {
      while (nEps < CAT_EP_MAX && fgets(line, sizeof line, fe2)) {
        char c1[8], c2[8], c3[8];
        const char *q = line;
        int target;
        CatEp *ep = &eps[nEps];
        memset(ep, 0, sizeof *ep);
        q = field(q, c1, sizeof c1);
        target = atoi(c1);
        if (target < 0 || target >= n) continue;
        q = field(q, c2, sizeof c2);
        q = field(q, c3, sizeof c3);
        ep->season = atoi(c2);
        ep->episode  = atoi(c3);
        q = field(q, ep->name, sizeof ep->name);
        q = field(q, ep->duration, sizeof ep->duration);
        q = field(q, ep->date, sizeof ep->date);
        q = field(q, ep->synopsis, sizeof ep->synopsis);
        { char rel[512] = "";
          field(q, rel, sizeof rel);
          if (rel[0]) snprintf(ep->thumb, sizeof ep->thumb, "%s/%s", dirArt, rel); }
        { EpRange *r = items[target].imdb[0] ? rangeClaim(items[target].imdb) : NULL;
          if (r) {
            if (strcmp(r->imdb, items[target].imdb)) {
              snprintf(r->imdb, sizeof r->imdb, "%s", items[target].imdb);
              r->count = 0;
            }
            if (!r->count) r->start = nEps;
            r->count++; r->used = ++epClock;
          } }
        nEps++;
      }
      fclose(fe2);
      printf("catalog: %d episodes\n", nEps);
    }
  }

  int comCast = 0;
  for (int i = 0; i < n; i++) if (items[i].nCast) comCast++;
  printf("catalog: %d titles, %d with cast (item0: %d actors, dir='%s')\n",
         n, comCast, n ? items[0].nCast : 0, n ? items[0].directing : "");
  return n;
}

// --- ON-DISK CACHE -----------------------------------------------------------
//
// See the note in catalog.h. The header carries the version AND sizeof(CatItem):
// it is the sizeof that really protects, because adding a field to the struct
// changes the layout without anyone remembering to bump the version by hand.
#define CACHE_MAGIC  0x4E56434Bu   /* "NVCK" */
#define CACHE_VERSION 2

typedef struct {
  unsigned magic, version, sizeItem, sizeRow;
  int nItems, nRows;
} CacheHeader;

// THE CACHE GOES TO THE USER'S FOLDER, NEVER TO THE PACKAGE'S.
//
// It was written next to the art, and on the TV that silently never happened:
// the installed folder is root:root and the app runs as uid 5514, so the fopen
// failed, cat_write_cache returned 0 WITHOUT a line in the log, and on the next
// start cat_read_cache found nothing. The visible effect was the packaged
// catalogue — 40 titles that are not the owner's — on screen at EVERY launch,
// which is the one thing this cache exists to prevent. Verified on the device:
// no catalog-net.bin, and "cached catalog on screen" absent from every boot.
//
// data_dir() is the folder data_start already PROVED writable (it writes a file
// there and reads it back), the same one holding the session and the progress.
// dirArt stays as the fallback for when no candidate accepted a write — there
// the package folder is as good a guess as any, and on the Mac it works.
static void pathCache(const char *dirArt, char *dst, size_t size) {
  const char *dir = data_dir();
  if (!dir || !dir[0]) dir = (dirArt && *dirArt) ? dirArt : ".";
  snprintf(dst, size, "%s/catalog-net.bin", dir);
}

// Called by discovery when the COMPLETE catalogue from the network replaces the
// cached one. From here on the screen is this session's.
void cat_cache_replaced(void) { cameOfCache = 0; }

int cat_write_cache(const char *dirArt) {
  char path[600], tmp[620];
  CacheHeader c;
  FILE *f;
  if (n < 1) return 0;
  pathCache(dirArt, path, sizeof path);
  // Writes to a temporary file and renames: whoever reads on the next start
  // never picks up a half-written file if the app is closed mid-write.
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  f = fopen(tmp, "wb");
  if (!f) return 0;
  c.magic = CACHE_MAGIC; c.version = CACHE_VERSION;
  c.sizeItem = (unsigned)sizeof(CatItem);
  c.sizeRow = (unsigned)sizeof(CatRow);
  c.nItems = n; c.nRows = nFilters;
  if (fwrite(&c, sizeof c, 1, f) != 1 ||
      fwrite(items, sizeof(CatItem), (size_t)n, f) != (size_t)n ||
      (nFilters > 0 &&
       fwrite(filters, sizeof(CatRow), (size_t)nFilters, f) != (size_t)nFilters)) {
    fclose(f); remove(tmp); return 0;
  }
  fclose(f);
  if (rename(tmp, path) != 0) { remove(tmp); return 0; }
  printf("[cat] cache written: %d titles, %d rows\n", n, nFilters);
  fflush(stdout);
  return 1;
}

int cat_read_cache(const char *dirArt) {
  char path[600];
  CacheHeader c;
  FILE *f;
  CatItem *new;
  CatRow readRows[CAT_FILTER_MAX];
  int nRead = 0;
  pathCache(dirArt, path, sizeof path);
  f = fopen(path, "rb");
  if (!f) return 0;
  if (fread(&c, sizeof c, 1, f) != 1) { fclose(f); return 0; }
  // REFUSE rather than read it crooked. A different struct = a file from another build.
  if (c.magic != CACHE_MAGIC || c.version != CACHE_VERSION ||
      c.sizeItem != sizeof(CatItem) || c.sizeRow != sizeof(CatRow) ||
      c.nItems < 1 || c.nItems > CAT_MAX ||
      c.nRows < 0 || c.nRows > CAT_FILTER_MAX) {
    fclose(f);
    printf("[cat] cache discarded (format from another build)\n");
    remove(path);
    return 0;
  }
  new = malloc(sizeof(CatItem) * (size_t)c.nItems);
  if (!new) { fclose(f); return 0; }
  if (fread(new, sizeof(CatItem), (size_t)c.nItems, f) != (size_t)c.nItems) {
    free(new); fclose(f); remove(path); return 0;
  }
  if (c.nRows > 0) {
    if (fread(readRows, sizeof(CatRow), (size_t)c.nRows, f)
        != (size_t)c.nRows) {
      free(new); fclose(f); remove(path); return 0;
    }
    nRead = c.nRows;
  }
  fclose(f);
  // Reuses the block-swap path, which is already the safe one for the drawing
  // thread — and it is what trims the row windows to the real size.
  cat_set_all(new, c.nItems, readRows, nRead);
  cameOfCache = 1;
  free(new);
  printf("[cat] cache read: %d titles, %d rows\n", c.nItems, nRead);
  fflush(stdout);
  return 1;
}

int cat_do_cache(void) { return cameOfCache; }

int cat_n(void) { return n; }

const CatItem *cat_item(int i) {
  if (!items || n <= 0) return NULL;
  return &items[((i % n) + n) % n];
}

// Compares only up to the first ':' — the catalogue stores "tt123:2:1" for a
// series with progress, and the searcher has only the title's id.
static int sameTitle(const char *a, const char *b) {
  while (*a && *b && *a != ':' && *b != ':') { if (*a != *b) return 0; a++; b++; }
  return (!*a || *a == ':') && (!*b || *b == ':');
}

void cat_dir_writing(const char *dir) {
  if (dir && *dir) snprintf(dirWriting, sizeof dirWriting, "%s", dir);
}

// ONE PROGRESS FILE PER PROFILE. There used to be one for the whole TV, so a
// profile switch left the previous person's lines in "Continue watching" — and
// the next push sent their unsynced playback up to the new profile's account.
// Profile 1 keeps the old name, so an existing install carries on with its file.
static int profileIdx = 1;

static void profileName(char *dst, size_t size, const char *stem, const char *ext, int profile) {
  if (profile <= 1) snprintf(dst, size, "%s.%s", stem, ext);
  else snprintf(dst, size, "%s-p%d.%s", stem, profile, ext);
}

static void profilePath(char *dst, size_t size, const char *stem, const char *ext) {
  char name[64];
  profileName(name, sizeof name, stem, ext, profileIdx);
  snprintf(dst, size, "%s/%s", dirWriting, name);
}

const char *cat_progress_file(int profile, char *dst, unsigned long size) {
  profileName(dst, size, "progress", "txt", profile);
  return dst;
}

static void cwRemovedReset(void);

void cat_set_profile(int profile) {
  if (profile <= 0) profile = 1;
  if (profile == profileIdx) return;
  profileIdx = profile;
  cwRemovedReset();
}

// See the note on the declaration in catalog.h.
int cat_pct(double posSeg, double durationSeg) {
  int pct;
  if (durationSeg <= 1.0 || posSeg <= 0.0) return 0;
  pct = (int)(100.0 * posSeg / durationSeg);
  return pct < 1 ? 1 : pct;
}

int cat_index_by_imdb(const char *imdb) {
  int i;
  if (!imdb || !imdb[0]) return -1;
  for (i = 0; i < cat_n(); i++) {
    const CatItem *c = cat_item(i);
    if (c && c->imdb[0] && sameTitle(c->imdb, imdb)) return i;
  }
  return -1;
}

// THE PROGRESS FILE REACHES THE FLASH BEFORE IT TAKES THE OLD ONE'S PLACE.
//
// Temporary-and-rename alone protects against a write cut in half, but not
// against the TV being switched off at the wall: fclose leaves the bytes in the
// page cache, and the rename can be on disk seconds before the data it points
// at. Power lost in between came back with an empty or truncated progress.txt
// — every title's position, not just the one being written. So: flush and
// fsync the temporary, rename, then fsync the folder so the rename itself is
// down. A few dozen lines, a handful of times a minute at most.
//
// EXCEPT INSIDE A BATCH (cat_progress_batch): the sync applies the account's
// rows one write each, dozens in a single frame, and an fsync apiece is a
// visible hitch on the drawing thread. Those writes skip it and the batch's end
// syncs the file once.
static int progressBatch, progressOwed;

static void progressSyncDir(void) {
  int d = open(dirWriting, O_RDONLY);
  if (d >= 0) { fsync(d); close(d); }
}

static int progressCommit(FILE *s, const char *tmp, const char *path) {
  int ok = fflush(s) == 0;
  if (ok && !progressBatch) ok = fsync(fileno(s)) == 0;
  if (fclose(s) != 0) ok = 0;
  if (!ok || rename(tmp, path) != 0) { remove(tmp); return 0; }
  if (progressBatch) progressOwed = 1;
  else progressSyncDir();
  return 1;
}

void cat_progress_batch(int on) {
  progressBatch = on;
  if (!on && progressOwed && dirWriting[0]) {
    char path[600];
    int f;
    profilePath(path, sizeof path, "progress", "txt");
    f = open(path, O_RDONLY);
    if (f >= 0) { fsync(f); close(f); }
    progressSyncDir();
  }
  if (!on) progressOwed = 0;
}

void cat_save_progress(int index_, double posSeg, double durationSeg) {
  cat_save_progress_ep(index_,posSeg,durationSeg,0,0);
}

void cat_save_progress_ep(int index_, double posSeg, double durationSeg, int season, int episode) {
  cat_save_progress_at(index_, posSeg, durationSeg, season, episode, 0, 1);
}

// See the note on the declaration in catalog.h.
int cat_save_progress_id(const char *imdb, double posSeg, double durationSeg,
                         int season, int episode, long long whenMs, int origin) {
  char path[600], tmp[600], line[256], work[24];
  FILE *e, *s;
  if (durationSeg <= 1.0 || !dirWriting[0] || !imdb) return 0;

  // THE LINE IS KEYED BY THE WORK, never by the composite id.
  //
  // `imdb` is "tt123" on an item that came from a catalogue and
  // "tt123:4:9" on one built for "Continue watching", and both name the same
  // series. The dedupe below used to compare the whole string, so the two
  // spellings never matched each other and the file accumulated a second line
  // per series — measured on the owner's TV, "tt0121955 … 12 14" and
  // "tt0121955:12:14 … 0 0" side by side, the second written by the sync and
  // newer, so it was the one "Continue watching" read and it carried no episode
  // at all. Writing the work's id and dropping every line that names that work
  // collapses both spellings onto one record and cleans up the duplicates a
  // previous build left behind.
  //
  // The season and episode keep their own columns, which is where they are
  // reliable; see cat_progress_read.
  snprintf(work, sizeof work, "%.*s", (int)strcspn(imdb, ":"), imdb);
  if (!work[0]) return 0;
  // A caller that does not know the episode but holds a composite id knows it
  // after all — it is in the id. This is what stops the sync, which learns
  // season and episode only when the account bothered to send them, from
  // writing 0/0 over an episode the id itself names.
  if (season <= 0 && episode <= 0) {
    const char *dp = strchr(imdb, ':');
    if (dp) sscanf(dp + 1, "%d:%d", &season, &episode);
  }

  // Rewrites the whole file, swapping this title's line. It is a file of a few
  // dozen lines: reading it all and writing it back costs nothing and avoids the
  // duplicate a plain append would accumulate.
  profilePath(path, sizeof path, "progress", "txt");
  profilePath(tmp, sizeof tmp, "progress", "tmp");
  s = fopen(tmp, "w");
  if (!s) return 0;
  e = fopen(path, "r");
  if (e) {
    while (fgets(line, sizeof line, e)) {
      char id[24];
      if (sscanf(line, "%23s", id) == 1 && sameTitle(id, work)) continue;
      fputs(line, s);
    }
    fclose(e);
  }
  // A SIXTH COLUMN: when this happened, in ms since the epoch.
  //
  // "Continue watching" merges this file with what Trakt reports, and merging
  // two histories needs an instant on both sides — without it the row falls
  // back to the order a source happened to answer in. Appending a column is
  // backwards compatible in both directions: every reader here scans with a
  // field count it tolerates being short, so a file written by an older build
  // still loads and simply reports "instant unknown".
  //
  // `whenMs` carries the instant the caller already knows — the account's
  // `updated_at` on a synced row. Only playback that happened HERE has no
  // instant to carry, and that is the one case the clock answers for.
  //
  // AND A SEVENTH: who the record belongs to. It is a parameter and not
  // something inferred from `whenMs` being absent, because the two are genuinely
  // independent — the account can hand over a row whose instant it never stored,
  // and guessing "no instant means it happened here" would file that row under
  // this device's own playback and let it outrank the account forever after.
  //
  // AND ONLY PLAYBACK HERE MAY FALL BACK TO THE CLOCK. A record replayed from
  // the account with no instant of its own is written as 0 — "not known" — and
  // not as "now". The readers have always tolerated 0 and order it after
  // everything that knows its own instant, which is the honest placement; the
  // clock would instead launder a guess into a fact, and the fact would then be
  // pushed back and outrank the true dating on every other device. It is also
  // recoverable: Trakt's half of "Continue watching" carries a real paused_at
  // for most of these works, and the merge takes the newer of the two, so an
  // unknown local instant simply lets the source that DOES know decide.
  fprintf(s, "%s\t%.0f\t%.0f\t%d\t%d\t%lld\t%d\n", work, posSeg, durationSeg,
          season, episode,
          whenMs > 0 ? whenMs
                     : (origin == 1 ? (long long)time(NULL) * 1000 : 0),
          origin);
  // Write to a temporary and rename: a power cut mid-write would leave the file
  // half-written and the app would come up with no progress at all.
  return progressCommit(s, tmp, path);
}

void cat_save_progress_at(int index_, double posSeg, double durationSeg,
                          int season, int episode, long long whenMs, int origin) {
  const CatItem *it;
  int i;
  i = cat_n(); if (i < 1) return;
  index_ = ((index_ % i) + i) % i;
  it = &items[index_];
  if (!it->imdb[0]) return;
  // The episode may only be in the composite id; the file write reads it from
  // there, and the item below needs it too.
  if (season <= 0 && episode <= 0) {
    const char *dp = strchr(it->imdb, ':');
    if (dp) sscanf(dp + 1, "%d:%d", &season, &episode);
  }
  char id[24];
  snprintf(id, sizeof id, "%s", it->imdb);
  if (!cat_save_progress_id(id, posSeg, durationSeg, season, episode,
                            whenMs, origin)) return;

  // WHICH ITEMS TAKE IT. Playback here (origin 1) updates the item that is
  // playing — the screen under the player is that card. Anything else (the
  // account's rows, replayed by the sync on every cycle) is not about any one
  // card: `index_` is merely the first item of the work, which is the Continue
  // watching card, and writing a finished episode onto a next-up card is what
  // turned "S29 E4" back into "S29 E3" at 100%. Those go, under lineFitsCard,
  // onto every item of the work — the same rule applyProgress keeps.
  for (i = 0; i < n; i++) {
    if (origin == 1 ? i != index_
                    : (!sameTitle(items[i].imdb, id) ||
                       !lineFitsCard(items[i].imdb, season, episode)))
      continue;
    items[i].progress = cat_pct(posSeg, durationSeg);
    items[i].remainingMin = (int)((durationSeg - posSeg) / 60.0 + 0.5);
    // The instant goes onto the item as well as into the file. The line just
    // written is what the next build will read, but the item in memory is what
    // the screen holds until then, and leaving it stale means the same record
    // reports two different instants depending on who asks.
    items[i].resumedMs = whenMs > 0 ? whenMs
                       : (origin == 1 ? (long long)time(NULL) * 1000 : 0);
    if (season > 0 && episode > 0) {
      if (items[i].season != season || items[i].episode != episode) {
        items[i].nameEpisode[0] = 0;
        items[i].thumbEp[0] = 0;
      }
      items[i].season = season;
      items[i].episode = episode;
      for (int e = 0; e < cat_n_episodes(i); e++) {
        const CatEp *ep = cat_episode(i, e);
        if (ep && ep->season == season && ep->episode == episode) {
          snprintf(items[i].nameEpisode, sizeof items[i].nameEpisode, "%s", ep->name);
          // The still travels with the name. This is the path that feeds the
          // "Resume now" band, which points at a CATALOGUE item and so never went
          // through trakt.c's decorate: without this it drew the series' backdrop
          // while the row below it, built from the same progress, drew the episode.
          snprintf(items[i].thumbEp, sizeof items[i].thumbEp, "%s", ep->thumb);
          break;
        }
      }
    }
  }
}

int cat_n_episodes(int indexItem) {
  const EpRange *r = cat_n() > 0 ? rangeOf(indexItem) : NULL;
  return r ? r->count : 0;
}

int cat_set_ep_score(int indexItem, int season, int episode, int tenths) {
  int m = cat_n();
  if (m < 1 || tenths <= 0) return 0;
  const EpRange *r = rangeOf(indexItem);
  for (int i = 0; r && i < r->count; i++) {
    CatEp *e = &eps[r->start + i];
    if (e->season == season && e->episode == episode) { e->imdb = tenths; return 1; }
  }
  return 0;
}

int cat_set_ep_runtime(int indexItem, int season, int episode, int minutes) {
  int m = cat_n();
  if (m < 1 || minutes <= 0) return 0;
  const EpRange *r = rangeOf(indexItem);
  for (int i = 0; r && i < r->count; i++) {
    CatEp *e = &eps[r->start + i];
    if (e->season == season && e->episode == episode) {
      // Only into an EMPTY field: one the addon already filled is left as it said.
      if (!e->duration[0]) snprintf(e->duration, sizeof e->duration, "%d min", minutes);
      return 1;
    }
  }
  return 0;
}

const CatEp *cat_episode(int indexItem, int i) {
  const EpRange *r = cat_n() > 0 ? rangeOf(indexItem) : NULL;
  if (!r || i < 0 || i >= r->count) return NULL;
  return &eps[r->start + i];
}

int cat_n_rows(void) { return nFilters; }
const CatRow *cat_row(int r) {
  return (r >= 0 && r < nFilters) ? &filters[r] : NULL;
}

// APPENDS ONE title to the end of the catalogue and returns its index.
//
// It exists for a title that came from OUTSIDE: a credit in an actor's
// filmography or a "More like this" item the owner's catalogue does not have.
// Without this the item was greyed out and would not open, which left the
// filmography decorative.
//
// It uses the SAME block swap as cat_set_all, for the same reason (a reader on
// the drawing thread inside the old block), with two differences:
//   - it appends at the END, so the rows' (start,n) windows still hold and do
//     not need to be torn down;
//   - `n` is NOT zeroed: raising the count after the new block is already
//     published is safe, and zeroing would make the home flicker on every title
//     opened.
void cat_set_in_list(int i, int inList) {
  if (!items || n <= 0 || i < 0 || i >= n) return;
  items[i].inList = inList ? 1 : 0;
}

// Updates an item's mirror only while the index still belongs to the currently
// published block. The modal may get the worker's answer after discovery has
// swapped the catalogue; ignoring it in that case is safe, whereas writing
// through an old index could alter another title.
void cat_update_item(int i, const CatItem *item) {
  if (!item || !items || n <= 0 || i < 0 || i >= n) return;
  items[i] = *item;
}

// Appends N AT ONCE. cat_append copies the whole catalogue on every call, and
// the search called it PER RESULT: with 300 titles in the collection that is
// ~2.3 MB per copy, times 40 results, on the DRAWING thread, on every keypress.
// It was the freeze that showed up as "search stutters when I type".
//
// A single block swap, following the same order as cat_set_all: it zeroes `n`
// before swapping the pointer (the drawing sees an empty catalogue for one frame
// instead of reading freed memory) and does not free the old block here — a
// reader may be inside it; it dies on the next swap.
int cat_append_batch(const CatItem *v, int count, int *outputIdx) {
  static CatItem *garbageLote;
  CatItem *new;
  int newN, k;
  if (!v || count < 1 || n < 1) return 0;
  if (n + count > CAT_MAX) count = CAT_MAX - n;
  if (count < 1) return 0;
  newN = n + count;
  new = malloc(sizeof(CatItem) * (size_t)newN);
  if (!new) return 0;
  memcpy(new, items, sizeof(CatItem) * (size_t)n);
  memcpy(&new[n], v, sizeof(CatItem) * (size_t)count);
  if (outputIdx) for (k = 0; k < count; k++) outputIdx[k] = n + k;
  free(garbageLote);
  garbageLote = items;
  items = new;
  nAllocated = newN;
  n = newN;
  return count;
}

int cat_append(const CatItem *item) {
  static CatItem *garbageAccum;
  CatItem *new;
  int newN;
  if (!item || n < 1) return -1;
  if (n >= CAT_MAX) return -1;
  newN = n + 1;
  new = malloc(sizeof(CatItem) * (size_t)newN);
  if (!new) return -1;
  memcpy(new, items, sizeof(CatItem) * (size_t)n);
  memcpy(&new[n], item, sizeof(CatItem));
  free(garbageAccum);
  garbageAccum = items;
  items = new;
  nAllocated = newN;
  n = newN;
  return newN - 1;
}

void cat_set(const CatItem *list, int count) {
  cat_set_all(list, count, NULL, 0);
}

// GROWS ONE ROW IN PLACE, with the new items landing at the END of its window.
//
// It is what replaced the "See all" card at the end of every home row: reaching
// the last poster now asks the catalogue for the next page and the row simply
// gets longer, instead of a card that took the viewer to a screen of its own.
//
// The insertion is in the MIDDLE of the item array and not at the end, and that
// is forced by the shape of the data: a row is a (start,n) WINDOW into the one
// array, so items appended behind the last row would not belong to any window.
// Everything after the insertion point therefore shifts by `count`, and the
// windows that start after it shift with their items — which is the same
// rewrite discovery already does when a row lands out of order (see the note in
// discover.c on rebuilding rather than appending).
//
// Indices held ACROSS frames by another screen go stale here, exactly as they do
// on a cat_set_all. That is survivable because of WHEN this runs: only the home
// pages, only on the drawing thread, and only while the focus is walking a row —
// so no detail screen, player or menu is standing on an index at that moment.
//
// It follows cat_append_batch's block swap (a fresh block, the old one kept as
// garbage for a generation rather than freed under a reader), and NOT
// cat_set_all's zeroing of `n`: this runs on the thread that draws, so there is
// nobody to see an intermediate state, and blanking the catalogue for a frame in
// the middle of a scroll would be a visible blink.
//
// Returns how many items it actually took, which is less than `count` at the
// CAT_MAX ceiling and 0 when it could not grow — either answer tells the caller
// the row is finished.
int cat_row_grow(int r, const CatItem *v, int count) {
  static CatItem *garbage;
  CatItem *new;
  int at, k, newN, older = n;
  if (r < 0 || r >= nFilters || !v || count < 1 || n < 1) return 0;
  at = filters[r].start + filters[r].n;
  if (at < 0 || at > n) return 0;
  if (n + count > CAT_MAX) count = CAT_MAX - n;
  if (count < 1) return 0;
  newN = n + count;
  new = malloc(sizeof(CatItem) * (size_t)newN);
  if (!new) return 0;
  memcpy(new, items, sizeof(CatItem) * (size_t)at);
  memcpy(new + at, v, sizeof(CatItem) * (size_t)count);
  memcpy(new + at + count, items + at, sizeof(CatItem) * (size_t)(older - at));
  free(garbage);
  garbage = items;
  items = new;
  revision++;   // indices moved: see cat_revision
  nAllocated = newN;
  n = newN;
  filters[r].n += count;
  // The windows that begin AFTER the insertion point follow their items. `>= at`
  // and not `> at`: a row starting exactly where the new items go is the NEXT
  // row, and leaving it where it was would hand it this row's new page.
  for (k = 0; k < nFilters; k++)
    if (k != r && filters[k].start >= at) filters[k].start += count;
  // The episode ranges are kept by title id, so the shift leaves them standing.
  applyProgress(at, at + count);
  return count;
}

// See the note on the declaration in catalog.h.
int cat_row_drop(int r, const char *imdb) {
  static CatItem *garbage;
  CatItem *new;
  int k, at = -1, gone = 0, newN, w;
  if (r < 0 || r >= nFilters || !imdb || !imdb[0] || n < 1) return 0;
  for (k = 0; k < filters[r].n; k++) {
    int i = filters[r].start + k;
    if (i < n && sameTitle(items[i].imdb, imdb)) { if (at < 0) at = i; gone++; }
  }
  if (!gone || gone >= n) return 0;
  newN = n - gone;
  new = malloc(sizeof(CatItem) * (size_t)newN);
  if (!new) return 0;
  for (k = 0, w = 0; k < n; k++) {
    int inRow = k >= filters[r].start && k < filters[r].start + filters[r].n;
    if (inRow && sameTitle(items[k].imdb, imdb)) continue;
    new[w++] = items[k];
  }
  // The same order as cat_row_grow, and for the same drawing thread: this runs
  // between two frames, so nobody is mid-row when the windows move.
  free(garbage);
  garbage = items;
  items = new;
  revision++;   // indices moved: see cat_revision
  nAllocated = newN;
  n = newN;
  filters[r].n -= gone;
  for (k = 0; k < nFilters; k++)
    if (k != r && filters[k].start > at) filters[k].start -= gone;
  // An emptied row goes, rather than standing as a title over nothing.
  if (filters[r].n < 1) {
    memmove(&filters[r], &filters[r + 1], sizeof filters[0] * (size_t)(nFilters - r - 1));
    nFilters--;
  }
  return gone;
}

static void applyProgress(int from, int to);

// See the note on the declaration in catalog.h. The same block swap and the same
// drawing-thread rule as cat_row_grow and cat_row_drop above.
int cat_row_replace(const CatRow *row, const CatItem *v, int count) {
  static CatItem *garbage;
  CatItem *new;
  int r = -1, k, at, old, newN, shift;
  if (!row || !row->key[0] || count < 0 || (count > 0 && !v) || n < 1) return 0;
  for (k = 0; k < nFilters; k++)
    if (!strcmp(filters[k].key, row->key)) { r = k; break; }
  if (r < 0 && count < 1) return 0;
  if (r < 0 && nFilters >= CAT_FILTER_MAX) return 0;
  at = r >= 0 ? filters[r].start : 0;
  old = r >= 0 ? filters[r].n : 0;
  if (at < 0 || at + old > n) return 0;
  newN = n - old + count;
  if (newN > CAT_MAX) return 0;
  // A catalogue of nothing but this row, emptied: cat_set_all refuses a count of
  // 0 too, and the drawing has no shape for it.
  if (newN < 1) return 0;
  new = malloc(sizeof(CatItem) * (size_t)newN);
  if (!new) return 0;
  memcpy(new, items, sizeof(CatItem) * (size_t)at);
  if (count > 0) memcpy(new + at, v, sizeof(CatItem) * (size_t)count);
  if (count > 0) keepSeasons(new + at, count);
  memcpy(new + at + count, items + at + old, sizeof(CatItem) * (size_t)(n - at - old));
  free(garbage);
  garbage = items;
  items = new;
  revision++;   // indices moved: see cat_revision
  nAllocated = newN;
  n = newN;
  shift = count - old;
  // Windows that began at or after the END of the old one follow their items. A
  // new row goes in at 0, so every existing window moves along with it.
  for (k = 0; k < nFilters; k++)
    if (k != r && filters[k].start >= at + (r >= 0 ? old : 0)) filters[k].start += shift;
  if (r < 0) {
    memmove(&filters[1], &filters[0], sizeof filters[0] * (size_t)nFilters);
    filters[0] = *row;
    filters[0].start = 0;
    filters[0].n = count;
    nFilters++;
  } else if (count < 1) {
    memmove(&filters[r], &filters[r + 1], sizeof filters[0] * (size_t)(nFilters - r - 1));
    nFilters--;
  } else {
    filters[r].n = count;
  }
  if (count > 0) applyProgress(at, at + count);
  return 1;
}

// Reapplies progress.txt over the items in [from, to).
//
// Every item that enters the catalogue is born ZEROED — the network's `metas`
// carry no idea of what this household has already watched — so whoever puts
// items in has to bring the progress back over them. It used to live inline in
// cat_set_all, which was the only way in; cat_row_grow is the second one, and a
// page arriving without this shows a row of titles with no resume bar while the
// twelve above it have theirs.
//
// The range exists so the second caller does not pay for the first: growing one
// row by twenty items re-reads the file for those twenty, not for the three
// hundred already standing.
static void applyProgress(int from, int to) {
  char path[600], line[256];
  FILE *fp;
  if (!dirWriting[0] || !items || from < 0 || to > n || from >= to) return;
  profilePath(path, sizeof path, "progress", "txt");
  fp = fopen(path, "r");
  if (!fp) return;
  while (fgets(line, sizeof line, fp)) {
    char id[24]; double pos, duration;
    int season = 0, episode = 0, i;
    long long ms = 0;
    if (sscanf(line, "%23s %lf %lf %d %d %lld", id, &pos, &duration, &season, &episode, &ms) < 3 || duration <= 1.0) continue;
    for (i = from; i < to; i++) {
      size_t L = strlen(id);
      if (!strncmp(items[i].imdb, id, L) &&
          (items[i].imdb[L] == 0 || items[i].imdb[L] == ':')) {
        // A CARD THAT NAMES ITS EPISODE ("tt…:1:2", a next-up card) takes only
        // that episode's line. The prefix match handed it the line of the one
        // just FINISHED: next up S1E2 came out as S1E1 at 100%, and OK on it
        // restarted S1E1 from the top, since a finished episode plays from 0.
        if (!lineFitsCard(items[i].imdb, season, episode)) continue;
        items[i].progress = cat_pct(pos, duration);
        items[i].remainingMin = (int)((duration - pos) / 60.0 + 0.5);
        items[i].resumedMs = ms;
        if(season>0 && episode>0) {
          if(items[i].season!=season || items[i].episode!=episode) {
            items[i].nameEpisode[0]=0; items[i].thumbEp[0]=0;
          }
          items[i].season=season; items[i].episode=episode;
        }
        break;
      }
    }
  }
  fclose(fp);
}


// THE SEASON LIST SURVIVES A SWAP. It is filled in on the title (cat_update_item)
// when the title page fetches its meta, and a swap brings every title in fresh
// from the network, without it — the page's picker went blank with the list.
// Copied from the title's copy in the catalogue going out, before it goes.
static void keepSeasons(CatItem *v, int count) {
  for (int i = 0; i < n && items; i++) {
    if (items[i].nSeasons <= 0 || !items[i].imdb[0]) continue;
    for (int k = 0; k < count; k++)
      if (v[k].nSeasons <= 0 && !strcmp(v[k].imdb, items[i].imdb)) {
        memcpy(v[k].seasons, items[i].seasons, sizeof v[k].seasons);
        v[k].nSeasons = items[i].nSeasons;
      }
  }
}

void cat_set_all(const CatItem *list, int count,
                      const CatRow *newFilters, int nNew) {
  if (!list || count < 1) return;
  // A BLOCK SWAP, with no realloc in place.
  //
  // cat_set_all runs on the discovery thread while the drawing reads items[] on
  // the main thread. With realloc the old block is FREED and the drawing starts
  // reading dead memory — that is how the app began dying in home_draw as soon
  // as the catalogue grew from 40 to 303. While it was a static array the
  // address never changed and the problem did not exist.
  //
  // The order of the three lines below is what makes this safe without a lock:
  // zeroing `n` first makes the drawing treat the catalogue as empty for one
  // frame (it draws nothing), and only then do the pointer and the count go up.
  // The old block is NOT freed here: a reader may be inside it at this very
  // moment. It dies on the next swap, when nothing can reach it any more.
  {
    int newN = count > CAT_MAX ? CAT_MAX : count;
    CatItem *new = malloc(sizeof(CatItem) * (size_t)newN);
    static CatItem *garbage;
    if (!new) return;
    memcpy(new, list, sizeof(CatItem) * (size_t)newN);
    keepSeasons(new, newN);
    // The rows fall TOGETHER with `n`. They are (start,n) windows into the item
    // array; leaving the old ones standing for one frame while the array swaps
    // makes the drawing read out of range.
    n = 0;
    nFilters = 0;
    free(garbage);
    garbage = items;
    items = new;
    revision++;   // indices moved: see cat_revision
    nAllocated = newN;
    n = newN;
    if (newFilters && nNew > 0) {
      int k, q = nNew > CAT_FILTER_MAX ? CAT_FILTER_MAX : nNew;
      int v = 0;
      for (k = 0; k < q; k++) {
        CatRow f = newFilters[k];
        // Trims the window to what really remains. A catalogue that answered
        // with fewer items than expected would leave the row pointing at its
        // neighbour.
        if (f.start < 0 || f.start >= n) continue;
        if (f.start + f.n > n) f.n = n - f.start;
        if (f.n < 1) continue;
        filters[v++] = f;
      }
      nFilters = v;
    }
  }
  // The episodes survive: their ranges are kept by title id (see EpRange).
  // Progress comes from a file and is keyed by imdb, so it survives the swap —
  // but it has to be reapplied, because the new items were born zeroed.
  applyProgress(0, n);
}

void cat_set_episodes(int indexItem, const CatEp *list, int count) {
  const char *id;
  EpRange *r;
  if (!list || count < 1 || cat_n() < 1) return;
  id = itemId(indexItem);
  if (!id || !id[0]) return;
  if (count > CAT_EP_MAX) count = CAT_EP_MAX;
  // Appends at the end of the shared array. Asking again for the same title
  // accumulates, but the CAT_EP_MAX ceiling holds it and compacting does not pay
  // for itself. Full, every range goes: otherwise another series starts showing
  // the episodes of the one that has just been loaded.
  if (nEps + count > CAT_EP_MAX) rangesClear();
  memcpy(&eps[nEps], list, sizeof(CatEp) * (size_t)count);
  r = rangeClaim(id);
  // The count falls first and rises last: the drawing thread reads these.
  r->count = 0;
  snprintf(r->imdb, sizeof r->imdb, "%s", id);
  r->start = nEps;
  r->used = ++epClock;
  r->count = count;
  nEps += count;
}

// An item's genres, as a list of pieces separated by " · ". The first field is
// always "Movie"/"TV Show" and does not count as a genre.
static int sharesGenre(const CatItem *a, const CatItem *b) {
  const char *p = a->genre;
  int first = 1;
  while (p && *p) {
    const char *sep = strstr(p, "\xc2\xb7");
    char term[64];
    size_t n;
    if (!sep) break;
    p = sep + 2;
    while (*p == ' ') p++;
    sep = strstr(p, "\xc2\xb7");
    n = sep ? (size_t)(sep - p) : strlen(p);
    while (n && (p[n - 1] == ' ')) n--;
    if (n && n < sizeof term) {
      memcpy(term, p, n);
      term[n] = 0;
      if (strstr(b->genre, term)) return 1;
    }
    first = 0;
    if (!sep) break;
  }
  (void)first;
  return 0;
}

int cat_similar(int index_, int *output, int max) {
  int m = cat_n(), i, k = 0;
  const CatItem *base;
  if (m < 1 || !output || max < 1) return 0;
  index_ = ((index_ % m) + m) % m;
  base = &items[index_];
  for (i = 0; i < m && k < max; i++) {
    if (i == index_) continue;
    if (base->kind[0] && items[i].kind[0] && strcmp(base->kind, items[i].kind)) continue;
    if (!sharesGenre(base, &items[i])) continue;
    output[k++] = i;
  }
  // With no genre in common the row would be empty; then it is worth more to
  // show the neighbours of the same type than to lose the section.
  for (i = 0; i < m && k < max; i++) {
    int j, already = 0;
    if (i == index_) continue;
    for (j = 0; j < k; j++) if (output[j] == i) { already = 1; break; }
    if (already) continue;
    if (base->kind[0] && items[i].kind[0] && strcmp(base->kind, items[i].kind)) continue;
    output[k++] = i;
  }
  // High score first.
  { int a, b, t;
    for (a = 0; a < k; a++)
      for (b = a + 1; b < k; b++)
        if (items[output[b]].score > items[output[a]].score) {
          t = output[a]; output[a] = output[b]; output[b] = t;
        } }
  return k;
}

// --- THE PROGRESS RECORDS, READ AS HISTORY ------------------------------------

static int progressNewestFirst(const void *a, const void *b) {
  const CatProgress *x = a, *y = b;
  if (x->lastWatchedMs > y->lastWatchedMs) return -1;
  if (x->lastWatchedMs < y->lastWatchedMs) return 1;
  return 0;
}

int cat_progress_read(CatProgress *out, int max) {
  char path[600], line[256];
  FILE *fp;
  int n = 0;
  if (!out || max <= 0 || !dirWriting[0]) return 0;
  profilePath(path, sizeof path, "progress", "txt");
  fp = fopen(path, "r");
  if (!fp) return 0;
  while (fgets(line, sizeof line, fp) && n < max) {
    char id[24];
    double pos = 0.0, duration = 0.0;
    int season = 0, episode = 0, origin = 0, fields;
    long long ms = 0;
    CatProgress *r;
    char *colon;
    fields = sscanf(line, "%23s %lf %lf %d %d %lld %d",
                    id, &pos, &duration, &season, &episode, &ms, &origin);
    // Three is the oldest shape this file ever had. Fewer than that is not a
    // record, and a duration of zero would make the percentage below a division
    // by zero rather than a number nobody can use.
    if (fields < 3 || duration <= 1.0) continue;
    r = &out[n];
    memset(r, 0, sizeof *r);
    // The id may carry an episode suffix ("tt123:4:9") because that is what the
    // catalogue item held when the line was written. The WORK is what identifies
    // a row in Continue watching — a series appears once — so the suffix is cut
    // here and the season and episode come from their own columns, which is
    // where they are reliable.
    snprintf(r->imdb, sizeof r->imdb, "%s", id);
    colon = strchr(r->imdb, ':');
    if (colon) *colon = 0;
    if (!r->imdb[0]) continue;
    r->posSeg = pos;
    r->durationSeg = duration;
    r->season = season;
    r->episode = episode;
    r->lastWatchedMs = ms;
    r->origin = origin;
    n++;
  }
  fclose(fp);
  // Most recent first. Lines from before the sixth column carry 0 and therefore
  // land at the end, which is the honest place for "instant unknown" — it is not
  // claimed to be old, it is merely not claimed to be recent.
  if (n > 1) qsort(out, (size_t)n, sizeof *out, progressNewestFirst);
  return n;
}

// See the note on the declaration in catalog.h.
// See the note on the declaration in catalog.h.
void cat_progress_mark_synced(const char *imdb, long long ms) {
  char path[600], tmp[600], line[256];
  FILE *e, *s;
  if (!imdb || !imdb[0] || ms <= 0 || !dirWriting[0]) return;
  profilePath(path, sizeof path, "progress", "txt");
  profilePath(tmp, sizeof tmp, "progress", "tmp");
  e = fopen(path, "r");
  if (!e) return;
  s = fopen(tmp, "w");
  if (!s) { fclose(e); return; }
  while (fgets(line, sizeof line, e)) {
    char id[24];
    double pos, duration;
    int season, episode, origin;
    long long when;
    // Only the very line that was pushed: same work, same instant, still
    // origin 1. Playback here since then carries a newer instant and stays 1.
    if (sscanf(line, "%23s %lf %lf %d %d %lld %d", id, &pos, &duration,
               &season, &episode, &when, &origin) == 7 &&
        origin == 1 && when == ms && sameTitle(id, imdb)) {
      fprintf(s, "%s\t%.0f\t%.0f\t%d\t%d\t%lld\t2\n", id, pos, duration,
              season, episode, when);
      continue;
    }
    fputs(line, s);
  }
  fclose(e);
  progressCommit(s, tmp, path);
}

void cat_progress_remove(const char *imdb) {
  char path[600], tmp[600], line[256];
  FILE *e, *s;
  int i, n;
  if (!imdb || !imdb[0] || !dirWriting[0]) return;
  profilePath(path, sizeof path, "progress", "txt");
  profilePath(tmp, sizeof tmp, "progress", "tmp");
  e = fopen(path, "r");
  if (e) {
    s = fopen(tmp, "w");
    if (!s) { fclose(e); return; }
    while (fgets(line, sizeof line, e)) {
      char id[24];
      if (sscanf(line, "%23s", id) == 1 && sameTitle(id, imdb)) continue;
      fputs(line, s);
    }
    fclose(e);
    progressCommit(s, tmp, path);
  }
  // The items on screen as well, so the card's bar and "min left" go with it.
  n = cat_n();
  for (i = 0; i < n; i++)
    if (sameTitle(items[i].imdb, imdb)) { items[i].progress = 0; items[i].remainingMin = 0; }
}

// THE REMOVED LIST, "cw-removed.txt": one line per work, "tt123<TAB>ms". Read by
// the discovery thread and written from the UI thread, hence the lock; it is a
// handful of lines, loaded once and kept in memory.
#include <pthread.h>
#define CW_REMOVED_MAX 128
static struct { char imdb[24]; long long ms; } cwRemoved[CW_REMOVED_MAX];
static int nCwRemoved, cwRemovedLoaded;
static pthread_mutex_t lockCwRemoved = PTHREAD_MUTEX_INITIALIZER;

static void cwRemovedLoad(void) {
  char path[600], line[128];
  FILE *fp;
  if (cwRemovedLoaded || !dirWriting[0]) return;
  cwRemovedLoaded = 1;
  profilePath(path, sizeof path, "cw-removed", "txt");
  fp = fopen(path, "r");
  if (!fp) return;
  while (fgets(line, sizeof line, fp) && nCwRemoved < CW_REMOVED_MAX) {
    long long ms = 0;
    if (sscanf(line, "%23s %lld", cwRemoved[nCwRemoved].imdb, &ms) == 2) {
      cwRemoved[nCwRemoved].ms = ms;
      nCwRemoved++;
    }
  }
  fclose(fp);
}

// The list belongs to the profile: a switch drops it, and the next reader
// loads the new profile's file.
static void cwRemovedReset(void) {
  pthread_mutex_lock(&lockCwRemoved);
  nCwRemoved = 0;
  cwRemovedLoaded = 0;
  pthread_mutex_unlock(&lockCwRemoved);
}

// Writes the list back. With lockCwRemoved held.
static void cwRemovedSave(void) {
  char path[600], tmp[600];
  FILE *fp;
  int i;
  if (!dirWriting[0]) return;
  profilePath(path, sizeof path, "cw-removed", "txt");
  profilePath(tmp, sizeof tmp, "cw-removed", "tmp");
  fp = fopen(tmp, "w");
  if (!fp) return;
  for (i = 0; i < nCwRemoved; i++)
    fprintf(fp, "%s\t%lld\n", cwRemoved[i].imdb, cwRemoved[i].ms);
  fclose(fp);
  rename(tmp, path);
}

void cat_cw_dismiss(const char *imdb) {
  long long now = (long long)time(NULL) * 1000;
  int i, found = -1;
  if (!imdb || !imdb[0]) return;
  pthread_mutex_lock(&lockCwRemoved);
  cwRemovedLoad();
  for (i = 0; i < nCwRemoved; i++)
    if (sameTitle(cwRemoved[i].imdb, imdb)) { found = i; break; }
  if (found < 0) {
    // Full: the oldest removal goes. Anything that old has long since either been
    // watched again or dropped out of every source by itself.
    if (nCwRemoved == CW_REMOVED_MAX) {
      memmove(&cwRemoved[0], &cwRemoved[1], sizeof cwRemoved[0] * (CW_REMOVED_MAX - 1));
      nCwRemoved--;
    }
    found = nCwRemoved++;
    snprintf(cwRemoved[found].imdb, sizeof cwRemoved[found].imdb, "%.*s",
             (int)strcspn(imdb, ":"), imdb);
  }
  cwRemoved[found].ms = now;
  cwRemovedSave();
  pthread_mutex_unlock(&lockCwRemoved);
}

void cat_cw_undismiss(const char *imdb) {
  int i;
  if (!imdb || !imdb[0]) return;
  pthread_mutex_lock(&lockCwRemoved);
  cwRemovedLoad();
  for (i = 0; i < nCwRemoved; i++)
    if (sameTitle(cwRemoved[i].imdb, imdb)) {
      memmove(&cwRemoved[i], &cwRemoved[i + 1], sizeof cwRemoved[0] * (size_t)(nCwRemoved - i - 1));
      nCwRemoved--;
      cwRemovedSave();
      break;
    }
  pthread_mutex_unlock(&lockCwRemoved);
}

int cat_cw_dismissed(const char *imdb, long long whenMs) {
  int i, v = 0;
  if (!imdb || !imdb[0]) return 0;
  pthread_mutex_lock(&lockCwRemoved);
  cwRemovedLoad();
  for (i = 0; i < nCwRemoved; i++)
    if (sameTitle(cwRemoved[i].imdb, imdb)) {
      // Watched again AFTER it was removed: it has earned its place back. An
      // unknown instant (0) cannot prove that, so it stays hidden.
      v = whenMs <= cwRemoved[i].ms;
      break;
    }
  pthread_mutex_unlock(&lockCwRemoved);
  return v;
}

// --- UNAIRED EPISODES -----------------------------------------------------------
// See catalog.h. "Today" is the local date: an episode that airs tonight here is
// out tomorrow morning, which is what the viewer means by it.
static int epNamed(const CatEp *ep) {
  return ep->name[0] && strcasecmp(ep->name, "TBA") && strcasecmp(ep->name, "TBD");
}
int cat_ep_unaired(const CatEp *ep) {
  char today[12];
  time_t now;
  struct tm lt;
  if (!ep) return 0;
  if (!ep->aired[0]) return epNamed(ep) ? 0 : 2;
  now = time(NULL);
  localtime_r(&now, &lt);
  snprintf(today, sizeof today, "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
  return strncmp(ep->aired, today, 10) > 0 ? 1 : 0;
}
void cat_ep_airs_label(const CatEp *ep, char *out, size_t size) {
  static const char *DAY[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
  static const char *MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
  int kind = cat_ep_unaired(ep), y, m, d;
  struct tm t;
  if (!out || size < 1) return;
  out[0] = 0;
  if (!kind) return;
  if (kind == 2 || sscanf(ep->aired, "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12) {
    snprintf(out, size, "Date not announced");
    return;
  }
  memset(&t, 0, sizeof t);
  t.tm_year = y - 1900; t.tm_mon = m - 1; t.tm_mday = d; t.tm_hour = 12; t.tm_isdst = -1;
  if (mktime(&t) == (time_t)-1) { snprintf(out, size, "Airs %d %s", d, MON[m - 1]); return; }
  snprintf(out, size, "Airs %s %d %s", DAY[t.tm_wday], d, MON[m - 1]);
}
