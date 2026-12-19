// Long addon ids behind short handles (src/extid.c), with the data folder stubbed
// onto a temporary directory.
#include "extid.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *dir;
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

char *data_path(char *dst, unsigned size, const char *name) {
  snprintf(dst, size, "%s/%s", dir, name);
  return dst;
}
char *data_read(const char *name) {
  char path[600]; FILE *f; long n; char *b;
  data_path(path, sizeof path, name);
  if (!(f = fopen(path, "rb"))) return NULL;
  fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
  b = malloc((size_t)n + 1);
  if (fread(b, 1, (size_t)n, f) != (size_t)n) n = 0;
  b[n] = 0; fclose(f);
  return b;
}
int data_write(const char *name, const char *content) {
  char path[600]; FILE *f;
  data_path(path, sizeof path, name);
  if (!(f = fopen(path, "wb"))) return 0;
  fputs(content, f); fclose(f);
  return 1;
}

int main(int argc, char **argv) {
  char field[24], out[1200], longId[600];
  int i;
  dir = argc > 1 ? argv[1] : ".";

  // Short ids are stored as they are, and expand to themselves.
  extid_store("tt0944947", field, sizeof field);
  CHECK(!strcmp(field, "tt0944947"));
  extid_store("kitsu:1234", field, sizeof field);
  CHECK(!strcmp(field, "kitsu:1234"));
  CHECK(!extid_is_handle(field));
  CHECK(extid_expand("tt0944947:1:2", out, sizeof out) && !strcmp(out, "tt0944947:1:2"));

  // A long one becomes a 17-character handle and comes back whole.
  strcpy(longId, "jstrm:");
  for (i = 0; i < 480; i++) longId[6 + i] = (char)('A' + i % 26);
  longId[486] = 0;
  extid_store(longId, field, sizeof field);
  CHECK(extid_is_handle(field));
  CHECK(strlen(field) == 17);
  CHECK(extid_expand(field, out, sizeof out) && !strcmp(out, longId));

  // The episode suffix rides along after the handle.
  { char ep[32], want[700];
    snprintf(ep, sizeof ep, "%s:1:2", field);
    snprintf(want, sizeof want, "%s:1:2", longId);
    CHECK(extid_expand(ep, out, sizeof out) && !strcmp(out, want)); }

  // The same id always gets the same handle.
  { char again[24];
    extid_store(longId, again, sizeof again);
    CHECK(!strcmp(again, field)); }

  // A handle nobody stored is left as it is, and says so.
  CHECK(!extid_expand("~0000000000000000", out, sizeof out));
  CHECK(!strcmp(out, "~0000000000000000"));

  // The file holds one line per id: written once, not on every store.
  { char *body = data_read("extids.txt");
    int lines = 0; const char *p;
    CHECK(body != NULL);
    for (p = body; p && *p; p++) if (*p == '\n') lines++;
    CHECK(lines == 1);   // (checked before the series cases below add theirs)
    free(body); }

  // A series id with a colon of its own gets a handle even though it fits, and
  // its episodes go out as the addon's own video ids once noted.
  { char h[24], ep[40];
    extid_handle("kitsu:48105", h, sizeof h);
    CHECK(extid_is_handle(h) && !strchr(h, ':'));
    snprintf(ep, sizeof ep, "%s:1:3", h);
    // Not noted yet: the built shape.
    CHECK(extid_expand(ep, out, sizeof out) && !strcmp(out, "kitsu:48105:1:3"));
    extid_note_video(h, 1, 3, "kitsu:48105:3");
    CHECK(extid_expand(ep, out, sizeof out) && !strcmp(out, "kitsu:48105:3"));
    // The title itself still expands to the title.
    CHECK(extid_expand(h, out, sizeof out) && !strcmp(out, "kitsu:48105"));
    // A video id with the built shape is not stored.
    extid_note_video(h, 1, 4, "kitsu:48105:1:4");
    snprintf(ep, sizeof ep, "%s:1:4", h);
    CHECK(extid_expand(ep, out, sizeof out) && !strcmp(out, "kitsu:48105:1:4")); }

  printf(fails ? "extid: %d failure(s)\n" : "extid: ok\n", fails);
  return fails != 0;
}
