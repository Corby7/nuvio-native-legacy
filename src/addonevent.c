#include "addonevent.h"
#include "addons.h"
#include "net.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- the URL ----------------------------------------------------------------

static int unreserved(unsigned char c) {
  return isalnum(c) || c == '.' || c == '-' || c == '*' || c == '_';
}

static int put(char *dst, size_t cap, size_t *o, const char *s) {
  size_t l = strlen(s);
  if (*o + l >= cap) return 0;
  memcpy(dst + *o, s, l + 1);
  *o += l;
  return 1;
}

static int putEncoded(char *dst, size_t cap, size_t *o, const char *s) {
  static const char HEX[] = "0123456789ABCDEF";
  const unsigned char *p = (const unsigned char *)(s ? s : "");
  for (; *p; p++) {
    if (*o + (unreserved(*p) ? 1 : 3) >= cap) return 0;
    if (unreserved(*p)) dst[(*o)++] = (char)*p;
    else if (*p == ' ') { dst[(*o)++] = '%'; dst[(*o)++] = '2'; dst[(*o)++] = '0'; }
    else { dst[(*o)++] = '%'; dst[(*o)++] = HEX[*p >> 4]; dst[(*o)++] = HEX[*p & 15]; }
  }
  dst[*o] = 0;
  return 1;
}

int aev_url(const char *base, const char *resource, const char *kind,
            const char *id, const AevPair *extras, int nExtras,
            char *dst, size_t n) {
  size_t o = 0;
  int i;
  if (!dst || !n) return 0;
  dst[0] = 0;
  if (!base || !*base || !resource || !*resource || !kind || !*kind ||
      !id || !*id || nExtras < 0 || (nExtras && !extras)) return 0;
  if (!put(dst, n, &o, base)) goto fail;
  // The base is stored without "/manifest.json" and without a trailing slash,
  // but a hand-typed one may still carry it.
  if (o && dst[o - 1] == '/') dst[--o] = 0;
  if (!put(dst, n, &o, "/") || !put(dst, n, &o, resource) ||
      !put(dst, n, &o, "/") || !putEncoded(dst, n, &o, kind) ||
      !put(dst, n, &o, "/") || !putEncoded(dst, n, &o, id) ||
      !put(dst, n, &o, "/")) goto fail;
  for (i = 0; i < nExtras; i++) {
    if (!extras[i].key || !extras[i].value) goto fail;
    if (i && !put(dst, n, &o, "&")) goto fail;
    if (!putEncoded(dst, n, &o, extras[i].key) || !put(dst, n, &o, "=") ||
        !putEncoded(dst, n, &o, extras[i].value)) goto fail;
  }
  if (!put(dst, n, &o, ".json")) goto fail;
  return 1;
fail:
  dst[0] = 0;
  return 0;
}

// ---- the queue: one worker, front to back -----------------------------------

#define AEV_QUEUE_MAX 128

typedef struct Event { char *url; struct Event *next; } Event;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static Event *head, *tail;
static int queued, workerUp;

static void *worker(void *u) {
  (void)u;
  for (;;) {
    Event *e;
    char *body;
    pthread_mutex_lock(&lock);
    while (!head) pthread_cond_wait(&wake, &lock);
    e = head;
    head = e->next;
    if (!head) tail = NULL;
    queued--;
    pthread_mutex_unlock(&lock);
    body = net_download(e->url, 10);
    if (!body) {
      char shown[160];
      printf("[addonevent] not confirmed: %s\n",
             net_url_public(e->url, shown, sizeof shown));
      fflush(stdout);
    }
    free(body);
    free(e->url);
    free(e);
  }
  return NULL;
}

static void enqueue(const char *url) {
  Event *e = calloc(1, sizeof *e);
  if (!e || !(e->url = strdup(url))) { free(e); return; }
  pthread_mutex_lock(&lock);
  // Full: the OLDEST goes. An addon that stopped answering must not grow the
  // queue for the rest of the session.
  while (queued >= AEV_QUEUE_MAX && head) {
    Event *old = head;
    head = old->next;
    if (!head) tail = NULL;
    queued--;
    free(old->url); free(old);
  }
  if (tail) tail->next = e; else head = e;
  tail = e;
  queued++;
  if (!workerUp) {
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) == 0) { pthread_detach(t); workerUp = 1; }
  }
  pthread_cond_signal(&wake);
  pthread_mutex_unlock(&lock);
}

// ---- routing ------------------------------------------------------------------

static void dispatch(const char *resource, const char *kind, const char *id,
                     const AevPair *extras, int nExtras) {
  char url[ADDON_REQ_MAX];
  int i, j, n;
  if (!kind || !*kind || !id || !*id) return;
  n = addons_n();
  for (i = 0; i < n; i++) {
    const char *base = addons_base(i);
    int dup = 0;
    if (!base || !*base || !addons_event_accepts(i, resource, kind, id)) continue;
    // The same addon installed twice hears the event once.
    for (j = 0; j < i && !dup; j++)
      dup = !strcmp(base, addons_base(j)) && addons_event_accepts(j, resource, kind, id);
    if (dup) continue;
    if (aev_url(base, resource, kind, id, extras, nExtras, url, sizeof url))
      enqueue(url);
  }
}

void aev_player(int action, const char *kind, const char *videoId,
                long long posMs, long long durMs) {
  const char *name = action == AEV_PLAYER_START ? "start" :
                     action == AEV_PLAYER_PAUSE ? "pause" :
                     action == AEV_PLAYER_STOP  ? "stop"  : NULL;
  char pos[32], dur[32];
  AevPair x[3];
  if (!name) return;
  snprintf(pos, sizeof pos, "%lld", posMs > 0 ? posMs : 0);
  snprintf(dur, sizeof dur, "%lld", durMs >= 120000 ? durMs : 0);
  x[0] = (AevPair){ "action", name };
  x[1] = (AevPair){ "currentTime", pos };
  x[2] = (AevPair){ "duration", dur };
  dispatch("player", kind, videoId, x, 3);
}

static const char *libraryName(int action) {
  return action == AEV_LIBRARY_ADD       ? "libraryAdd" :
         action == AEV_LIBRARY_REMOVE    ? "libraryRemove" :
         action == AEV_LIBRARY_WATCHED   ? "watched" :
         action == AEV_LIBRARY_UNWATCHED ? "unwatched" : NULL;
}

static void titleOf(const char *id, char *dst, size_t n) {
  size_t k = strcspn(id ? id : "", ":");
  if (k >= n) k = n - 1;
  memcpy(dst, id ? id : "", k);
  dst[k] = 0;
}

void aev_library(int action, const char *kind, const char *id) {
  const char *name = libraryName(action);
  char title[64];
  AevPair x;
  if (!name || !id) return;
  titleOf(id, title, sizeof title);
  x = (AevPair){ "action", name };
  dispatch("library", kind, title, &x, 1);
}

void aev_library_episode(int action, const char *id, int season, int episode) {
  const char *name = libraryName(action);
  char title[64], video[96];
  AevPair x[2];
  if (!name || !id || season < 0 || episode <= 0) return;
  titleOf(id, title, sizeof title);
  snprintf(video, sizeof video, "%s:%d:%d", title, season, episode);
  x[0] = (AevPair){ "action", name };
  x[1] = (AevPair){ "videoId", video };
  dispatch("library", "series", title, x, 2);
}
