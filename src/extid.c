#include "extid.h"
#include "data.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>

// How many long ids are remembered. A catalogue page is ~20 titles and the home
// reads a few rows of each addon, so this covers months of browsing; past it the
// oldest goes, and only a title that old loses its sources.
#define EXT_MAX 4096
#define EXT_FILE "extids.txt"
// Past this the file is written again from what is in memory, which drops the
// entries the ring already forgot.
#define EXT_FILE_MAX (2L * 1024L * 1024L)

// `h` is a handle, or a handle with an episode suffix for a noted video id.
#define KEY_MAX 48
typedef struct { char h[KEY_MAX]; char *full; } Entry;

static Entry table[EXT_MAX];
static int nTable, nextSlot, loaded;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// "~" + 16 hex digits of the 64-bit FNV-1a of the id: 17 characters, which leaves
// room in a 24-byte field for an episode suffix (":1:2").
static void handleOf(const char *full, char h[18]) {
  unsigned long long x = 1469598103934665603ULL;
  const unsigned char *c;
  for (c = (const unsigned char *)full; *c; c++) { x ^= *c; x *= 1099511628211ULL; }
  snprintf(h, 18, "~%016llx", x);
}

static int find(const char *h) {
  int i;
  for (i = 0; i < nTable; i++)
    if (!strcmp(table[i].h, h)) return i;
  return -1;
}

// Under the lock.
static void put(const char *h, const char *full) {
  int i = find(h);
  char *copy;
  if (!(copy = strdup(full))) return;
  // Already there: the later value wins (the file is append-only, so a changed
  // video id is a second line for the same key).
  if (i >= 0) { free(table[i].full); table[i].full = copy; return; }
  if (nTable < EXT_MAX) i = nTable++;
  else { i = nextSlot; nextSlot = (nextSlot + 1) % EXT_MAX; free(table[i].full); }
  snprintf(table[i].h, sizeof table[i].h, "%s", h);
  table[i].full = copy;
}

static void rewrite(void) {
  size_t total = 1;
  int i;
  char *out, *p;
  for (i = 0; i < nTable; i++) total += strlen(table[i].h) + strlen(table[i].full) + 2;
  if (!(out = malloc(total))) return;
  p = out;
  for (i = 0; i < nTable; i++)
    p += snprintf(p, total - (size_t)(p - out), "%s\t%s\n", table[i].h, table[i].full);
  *p = 0;
  data_write(EXT_FILE, out);
  free(out);
}

// Under the lock. Once per run.
static void load(void) {
  char path[600], *body, *line;
  struct stat sb;
  int big;
  if (loaded) return;
  loaded = 1;
  big = data_path(path, sizeof path, EXT_FILE) && stat(path, &sb) == 0 &&
        sb.st_size > EXT_FILE_MAX;
  if (!(body = data_read(EXT_FILE))) return;
  for (line = body; line && *line; ) {
    char *nl = strchr(line, '\n'), *tab;
    if (nl) *nl = 0;
    tab = strchr(line, '\t');
    if (tab && tab - line >= 17 && tab - line < KEY_MAX && line[0] == '~') {
      *tab = 0;
      put(line, tab + 1);
    }
    line = nl ? nl + 1 : NULL;
  }
  free(body);
  if (big) rewrite();
  printf("[extid] %d long addon id(s) remembered\n", nTable);
}

static void append(const char *h, const char *full) {
  char path[600];
  FILE *f;
  if (!data_path(path, sizeof path, EXT_FILE)) return;
  if (!(f = fopen(path, "a"))) return;
  fprintf(f, "%s\t%s\n", h, full);
  fclose(f);
}

int extid_is_handle(const char *id) {
  return id && id[0] == '~' && strlen(id) >= 17;
}

static void remember(const char *key, const char *full) {
  pthread_mutex_lock(&lock);
  load();
  { int i = find(key);
    if (i < 0) { put(key, full); append(key, full); }
    else if (strcmp(table[i].full, full)) {
      // A noted video id that changed: the newer answer wins, on disk too.
      char *copy = strdup(full);
      if (copy) { free(table[i].full); table[i].full = copy; append(key, full); }
    } }
  pthread_mutex_unlock(&lock);
}

void extid_handle(const char *full, char *dst, size_t size) {
  char h[18];
  if (!size) return;
  if (!full || !*full || strpbrk(full, "\t\n")) { snprintf(dst, size, "%s", full ? full : ""); return; }
  handleOf(full, h);
  remember(h, full);
  snprintf(dst, size, "%s", h);
}

void extid_note_video(const char *handle, int season, int episode, const char *videoId) {
  char key[KEY_MAX], full[1200], built[1300];
  if (!extid_is_handle(handle) || !videoId || !*videoId || season < 0 || episode < 1) return;
  if (strpbrk(videoId, "\t\n")) return;
  snprintf(key, sizeof key, "%.17s:%d:%d", handle, season, episode);
  if (!extid_expand(key, full, sizeof full)) return;   // the title itself is unknown
  snprintf(built, sizeof built, "%s", full);
  if (!strcmp(built, videoId)) return;                 // already the shape the app builds
  remember(key, videoId);
}

void extid_store(const char *full, char *dst, size_t size) {
  char h[18];
  if (!size) return;
  if (!full) { dst[0] = 0; return; }
  // A tab or newline would break the file's lines; no real id carries one.
  if (strlen(full) < size || strpbrk(full, "\t\n")) {
    snprintf(dst, size, "%s", full);
    return;
  }
  handleOf(full, h);
  pthread_mutex_lock(&lock);
  load();
  if (find(h) < 0) { put(h, full); append(h, full); }
  pthread_mutex_unlock(&lock);
  snprintf(dst, size, "%s", h);
}

int extid_expand(const char *id, char *dst, size_t size) {
  char h[18];
  int i, ok = 0;
  if (!size) return 0;
  if (!extid_is_handle(id)) { snprintf(dst, size, "%s", id ? id : ""); return 1; }
  memcpy(h, id, 17); h[17] = 0;
  pthread_mutex_lock(&lock);
  load();
  // An episode whose own id was noted goes out as that id.
  if (id[17] == ':' && strlen(id) < KEY_MAX && (i = find(id)) >= 0) {
    snprintf(dst, size, "%s", table[i].full);
    pthread_mutex_unlock(&lock);
    return 1;
  }
  i = find(h);
  if (i >= 0) {
    // The episode suffix, if any, follows the 17-character handle.
    snprintf(dst, size, "%s%s", table[i].full, id + 17);
    ok = 1;
  }
  pthread_mutex_unlock(&lock);
  if (!ok) snprintf(dst, size, "%s", id);
  return ok;
}
