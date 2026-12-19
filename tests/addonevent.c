// The Stremio event URLs (addonevent.c) and who they go to. The addon list and
// the network are stubbed: dispatch is checked by the URLs it hands net_download.
#include "addonevent.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static const char *bases[] = { "https://a.example/cfg", "https://b.example", "https://a.example/cfg" };
static int accepts[] = { 1, 0, 1 };
int addons_n(void) { return 3; }
const char *addons_base(int i) { return bases[i]; }
int addons_event_accepts(int i, const char *r, const char *k, const char *id) {
  (void)r; (void)k; (void)id; return accepts[i];
}
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static char got[8][512]; static int nGot;
char *net_download(const char *url, int s) {
  (void)s;
  pthread_mutex_lock(&m);
  if (nGot < 8) snprintf(got[nGot++], 512, "%s", url);
  pthread_mutex_unlock(&m);
  return strdup("{}");
}
const char *net_url_public(const char *url, char *d, unsigned n) { snprintf(d, n, "%s", url); return d; }

int main(void) {
  char u[512];
  AevPair x[2] = { { "action", "start" }, { "currentTime", "1500" } };
  CHECK(aev_url("https://h/x/", "player", "series", "tt1:2:5", x, 2, u, sizeof u));
  CHECK(!strcmp(u, "https://h/x/player/series/tt1%3A2%3A5/action=start&currentTime=1500.json"));
  { AevPair sp = { "videoId", "a b" };
    CHECK(aev_url("https://h", "library", "movie", "tt9", &sp, 1, u, sizeof u));
    CHECK(!strcmp(u, "https://h/library/movie/tt9/videoId=a%20b.json")); }
  CHECK(!aev_url("https://h", "player", "", "tt1", NULL, 0, u, sizeof u) && !u[0]);
  CHECK(!aev_url("https://h", "player", "movie", "tt1", NULL, 0, u, 20) && !u[0]);

  aev_player(AEV_PLAYER_STOP, "movie", "tt7", 61000, 90000);    // 90 s: duration 0
  aev_library_episode(AEV_LIBRARY_WATCHED, "tt3:1:1", 2, 4);
  for (int i = 0; i < 100 && nGot < 2; i++) usleep(10000);
  CHECK(nGot == 2);   // b.example did not declare it; the duplicate a is sent once
  CHECK(!strcmp(got[0], "https://a.example/cfg/player/movie/tt7/action=stop&currentTime=61000&duration=0.json"));
  CHECK(!strcmp(got[1], "https://a.example/cfg/library/series/tt3/action=watched&videoId=tt3%3A2%3A4.json"));
  printf(fails ? "addonevent: %d FAILED\n" : "addonevent: ok\n", fails);
  return fails != 0;
}
