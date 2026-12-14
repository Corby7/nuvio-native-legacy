// SKIP MARKERS: where the opening, the recap and the credits are in the episode
// playing, for the Skip button and the Up next card.
//
// THREE SOURCES, best first:
//   1. THE FILE'S OWN CHAPTERS, when they are named ("Opening", "Ending"...).
//      They describe this exact cut, which no database can promise.
//   2. AniSkip, for anime (mal: and kitsu: ids; kitsu is mapped to MAL first).
//      Several submissions can exist for one episode, each timed on a cut of a
//      given length — Frieren's first episode has an opening at 0:03 on a 26-min
//      cut and one at 0:58 on a 24.5-min cut. The one closest to the file's own
//      length is used, and none that is more than 10% off.
//   3. IntroDB (api.introdb.app), by IMDb id, season and episode.
// Online markers are CHECKED AGAINST THE FILE once its duration is known: one
// that ends past the end of the file belongs to another cut and is dropped.
//
// Per kind, the best source that has one wins: a file with a named Opening but
// no Ending still takes its credits from online.
#ifndef NV_INTRO_H
#define NV_INTRO_H
#include "mkv.h"

typedef struct { double start,end; int kind; } IntroChunk;
enum { INTRO_OPENING=1, INTRO_SUMMARY=2, INTRO_CREDITS=3 };

// The title playing: an IMDb id ("tt0386676"), "mal:52991" or "kitsu:46474"
// (an episode suffix after a further ':' is ignored), with its season and
// episode. Anything else clears the online markers.
void intro_request(const char *id,int season,int episode);
// Clears everything: online markers, the file's chapters and the duration.
void intro_off(void);
// The file playing: its chapters (from the MKV header, or mpv on the Mac) and
// its duration, 0 when unknown. Replaces the previous file's.
void intro_file_chapters(const MkvChapter *chapters,int n,double duration);
// The file's duration as the player knows it, seconds. Cheap; call as often as
// it changes.
void intro_set_duration(double seconds);

int  intro_active(double posSeg,double *end,int *kind);
// Where the credits begin, in seconds; -1 when this episode has no credits chunk.
double intro_credits_start(void);
// A copy of this episode's chunks, for drawing them; returns how many (0 until loaded).
int  intro_chunks(IntroChunk *out,int max);

// THE PURE HALVES, also used by the regression test.
// IntroDB's answer.
int  intro_parse(const char *json,IntroChunk *output,int max);
// An online marker with the episode length it was timed on (0 = not said).
typedef struct { IntroChunk c; double basis; } IntroCandidate;
// AniSkip's answer: every result, op/mixed-op as openings, ed/mixed-ed as
// credits, recap as a summary.
int  intro_aniskip_parse(const char *json,IntroCandidate *out,int max);
// Named chapters to chunks. A chapter without an end lasts until the next one,
// or the file's end. Credits run on through a Preview right after them; a
// Preview with no Ending before it counts as the credits.
int  intro_from_chapters(const MkvChapter *chapters,int n,double duration,
                         IntroChunk *out,int max);
// Of `n` candidates, the chunk to use for `kind` against a file of `duration`
// seconds (0 unknown). 1 with *out filled, 0 when none fits.
int  intro_pick(const IntroCandidate *cand,int n,int kind,double duration,IntroChunk *out);
#endif
