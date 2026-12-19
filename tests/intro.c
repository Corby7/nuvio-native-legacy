// The skip markers' rules (intro.c) with the network left out: which chapter
// names count, how an Ending and a Preview join, AniSkip's answer, and which
// online candidate fits the file playing.
#include "intro.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

char *net_download(const char *url, int seconds) { (void)url; (void)seconds; return NULL; }

static int near(double a, double b) { return fabs(a - b) < 0.01; }

static MkvChapter ch(double a, double b, const char *t) {
  MkvChapter c;
  memset(&c, 0, sizeof c);
  c.start = a; c.end = b;
  snprintf(c.title, sizeof c.title, "%s", t);
  return c;
}

static void chapters(void) {
  IntroChunk out[3];
  int n;
  // A fansub's layout: Prologue, OP, Part A, ED, Preview, ends unknown.
  { MkvChapter c[] = { ch(0, -1, "Prologue"), ch(95, -1, "OP"), ch(185, -1, "Part A"),
                       ch(1330, -1, "ED"), ch(1420, -1, "Preview") };
    n = intro_from_chapters(c, 5, 1440, out, 3);
    assert(n == 2);
    assert(out[0].kind == INTRO_OPENING && near(out[0].start, 95) && near(out[0].end, 185));
    // The credits run on through the preview to the end of the file.
    assert(out[1].kind == INTRO_CREDITS && near(out[1].start, 1330) && near(out[1].end, 1440)); }
  // A Blu-ray's: "Opening Credits", "Recap", "Ending Credits".
  { MkvChapter c[] = { ch(0, 60, "Recap"), ch(60, 150, "Opening Credits"),
                       ch(150, 2500, "Chapter 2"), ch(2500, 2600, "End Credits") };
    n = intro_from_chapters(c, 4, 2600, out, 3);
    assert(n == 3);
    assert(out[0].kind == INTRO_SUMMARY && near(out[0].end, 60));
    assert(out[1].kind == INTRO_OPENING && near(out[1].start, 60));
    assert(out[2].kind == INTRO_CREDITS && near(out[2].start, 2500)); }
  // Not markers: "Opera", "Option", "The Ending of Act 1" early on, a 12-minute
  // "Intro", and chapters with numbers only.
  { MkvChapter c[] = { ch(0, 720, "Intro"), ch(720, 900, "Opera"), ch(900, 1000, "Option B"),
                       ch(1000, 1100, "The Ending of Act 1"), ch(1100, 3000, "Chapter 05") };
    assert(intro_from_chapters(c, 5, 3000, out, 3) == 0); }
  // A Preview with no Ending is the credits; the last chapter of a file of
  // unknown length has no end and is skipped.
  { MkvChapter c[] = { ch(0, 1300, "Episode"), ch(1300, 1400, "Next Episode Preview") };
    n = intro_from_chapters(c, 2, 0, out, 3);
    assert(n == 1 && out[0].kind == INTRO_CREDITS && near(out[0].end, 1400)); }
  { MkvChapter c[] = { ch(0, -1, "Episode"), ch(1300, -1, "Ending") };
    assert(intro_from_chapters(c, 2, 0, out, 3) == 0); }
}

// AniSkip's real answer for Frieren, episode 1 (MAL 52991), 2026-12-13.
static const char *FRIEREN =
  "{\"found\":true,\"results\":[{\"interval\":{\"startTime\":3.221,\"endTime\":93.221},"
  "\"skipType\":\"op\",\"skipId\":\"c2ca\",\"episodeLength\":1559.949},"
  "{\"interval\":{\"startTime\":1417.135,\"endTime\":1507.135},\"skipType\":\"ed\","
  "\"skipId\":\"9296\",\"episodeLength\":1510.102},"
  "{\"interval\":{\"startTime\":58.713,\"endTime\":148.713},\"skipType\":\"mixed-op\","
  "\"skipId\":\"6d85\",\"episodeLength\":1470}],"
  "\"message\":\"Successfully found skip times\",\"statusCode\":200}";

static void aniskip(void) {
  IntroCandidate c[8];
  IntroChunk k;
  int n = intro_aniskip_parse(FRIEREN, c, 8);
  assert(n == 3);
  assert(c[0].c.kind == INTRO_OPENING && near(c[0].c.start, 3.221) && near(c[0].basis, 1559.949));
  assert(c[1].c.kind == INTRO_CREDITS && near(c[1].c.end, 1507.135));
  assert(c[2].c.kind == INTRO_OPENING && near(c[2].c.start, 58.713));
  // The 26-minute cut takes the opening at 0:03...
  assert(intro_pick(c, n, INTRO_OPENING, 1560, &k) && near(k.start, 3.221));
  // ...the 24.5-minute one the opening at 0:58.
  assert(intro_pick(c, n, INTRO_OPENING, 1471, &k) && near(k.start, 58.713));
  // A 20-minute file fits none: every candidate is more than 10% off.
  assert(!intro_pick(c, n, INTRO_OPENING, 1200, &k));
  // Credits that end past the file's end belong to another cut.
  assert(!intro_pick(c, n, INTRO_CREDITS, 1480, &k));
  assert(intro_pick(c, n, INTRO_CREDITS, 1510, &k) && near(k.start, 1417.135));
  // Before the length is known: the first.
  assert(intro_pick(c, n, INTRO_OPENING, 0, &k) && near(k.start, 3.221));
  // Not found, and garbage.
  assert(intro_aniskip_parse("{\"found\":false,\"results\":[]}", c, 8) == 0);
  assert(intro_aniskip_parse("<html>", c, 8) == 0);
}

// IntroDB names no length: its credits must end near the file's end, or the
// whole answer is another cut's. The Office 3x01, broadcast vs Extended.
static void lengthless(void) {
  IntroCandidate c[] = { { { 95, 126, INTRO_OPENING }, 0 }, { { 1289, 1336, INTRO_CREDITS }, 0 } };
  IntroChunk k;
  assert(intro_pick(c, 2, INTRO_CREDITS, 1340, &k) && near(k.start, 1289));
  assert(intro_pick(c, 2, INTRO_OPENING, 1340, &k) && near(k.start, 95));
  assert(intro_pick(c, 2, INTRO_CREDITS, 1500, &k));          // a post-credits scene
  assert(!intro_pick(c, 2, INTRO_CREDITS, 1810, &k));
  assert(!intro_pick(c, 2, INTRO_OPENING, 1810, &k));
  assert(intro_pick(c, 2, INTRO_CREDITS, 0, &k));             // length not known yet
}

// The file's chapter beats the database for its kind only.
static void merging(void) {
  MkvChapter c[] = { ch(0, 100, "Cold Open"), ch(100, 190, "Opening"), ch(190, 1500, "Episode") };
  IntroChunk m[3];
  double end;
  int kind, n;
  intro_off();
  intro_file_chapters(c, 3, 1500);
  n = intro_chunks(m, 3);
  assert(n == 1 && m[0].kind == INTRO_OPENING && near(m[0].start, 100));
  assert(intro_active(150, &end, &kind) && kind == INTRO_OPENING && near(end, 190));
  assert(!intro_active(50, &end, &kind));
  assert(intro_credits_start() < 0);
  intro_off();
  assert(intro_chunks(m, 3) == 0);
}

int main(void) {
  chapters();
  aniskip();
  lengthless();
  merging();
  puts("intro: ok");
  return 0;
}
