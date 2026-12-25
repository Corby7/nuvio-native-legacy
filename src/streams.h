// Choosing the playback source.
//
// Two things live here: the RULE for which stream to play when nobody chooses,
// and the SHEET that lists the sources when the user wants to choose by hand.
//
// The rule comes from the owner, and the order matters: MP4 in 4K with Dolby
// Vision first; failing that, the first in the list. "Automatic" must never
// stall for want of the preferred one — an app that opens the source list every
// time the best format is missing hands the user work that belongs to the
// machine.
//
// The addons' real list. An empty response stays empty, with no sample
// sources.
#ifndef NV_STREAMS_H
#define NV_STREAMS_H
#include <SDL2/SDL.h>
#include <stdint.h>

// The list grows as the addons answer; the UI virtualises the rows.

typedef struct {
  char label[192];     // Short name of the source
  char provider[96];   // the ADDON that answered: "AIOStreams", "Torrentio"
  // THE SERVICE THE ADDON GOT IT FROM, when the addon says so.
  //
  // An aggregator is not a source. AIOStreams answers for a dozen upstreams and
  // puts the real one in the stream's name — "Cached  Comet  ****" — so a row
  // that printed `provider` said "AIOStreams" twelve times and told the user
  // nothing they could not read off the tab above the list.
  //
  // Empty when the addon is the source, and the row falls back to `provider`.
  char service[48];
  // 1024 and not 512. MEASURED: AIOStreams playback links are 525 to 547
  // characters long (two signed segments), and at 512 they were ALL truncated
  // silently. The server then answered with a 120s notice MP4 that PLAYS
  // PERFECTLY WELL — the app looked like it worked and showed the error card.
  // There is no error to detect on that path, only the field size.
  char url[4096];
  int  height;          // 2160, 1080, 720...
  int  dolbyVision;
  int  dolbyAtmos;
  int  mp4;             // 1 = progressive MP4; 0 = HLS or something else
  long sizeMB;       // 0 when unknown
  char description[2048];
  char file[512];

  // THE ROW'S TOKENS, decided ONCE by the parser and never re-derived while
  // drawing. The old sheet read the same blob of text at 60fps to work out what
  // it was looking at, and having no single place where a source is classified
  // is how the row came to state "2160p", "4K" and "Dolby Vision" three times in
  // three sizes. Empty (or 0) means THE ADDON DID NOT SAY — draw nothing, never
  // a fallback value.
  char res[8];       // "4K", "1080p", "720p", "SD"
  char range[8];     // "DV", "HDR10+", "HDR10", "HLG", "HDR"; empty for SDR
  char source[8];    // "REMUX", "BLURAY", "WEB-DL", "WEBRIP", "HDTV", "HDRIP", "DVD", "CAM"
  char audio[16];    // "ATMOS 7.1", "DTS-HD 5.1", "EAC3 5.1"
  char codec[8];     // "HEVC", "AV1", "H.264"
  // THE CUT, when the release names one: "SUPERFAN", "EXTENDED", "DIRECTOR'S
  // CUT", "UNCUT"... Empty is the standard version, which is what almost every
  // file is. Read off the same blob as the chips (stream_parse.c, editionOf),
  // so a file that does not SAY it is the Superfan cut is never taken for one.
  char edition[20];
  int  seeders;      // torrent swarm size
  int  cached;       // 1 = ready to stream now, which the sheet calls "Instant"
  // 1 = a torrent that has to be fetched. IT IS THE ONLY ROW WHERE THE SEED
  // COUNT MEANS ANYTHING: on a cached debrid file the number is a leftover from
  // whatever the aggregator scraped, and putting it on every row taught the eye
  // to skip the one place it decides whether the thing will play at all.
  int  p2p;
  float mbps;        // the video bitrate; see stream_sheet_runtime
  float mbpsSaid;    // the bitrate the ADDON stated; 0 when it was worked out
  // -1 UNRATED (neither a resolution nor a source is known), 0 POOR, 1 FAIR,
  // 2 GOOD, 3 BEST. See stream_rank.
  int  tier;
  // THE FILE'S OWN LENGTH, in seconds, read off its header while the sheet is up
  // (streams.c, the duration probe). 0 until then, and for good on a torrent, an
  // MP4 or a server that will not answer a range request. `probe` is that read's
  // state: 0 not tried, 1 in flight, 2 done (with or without an answer).
  int  durS;
  int  probe;
  // Where the row stood in ADDON ORDER: the addon's place among the addons, then
  // its place in that addon's answer. The sheet sorts by quality; this breaks
  // ties in the automatic pick the way addon order always did.
  int  order;

  // behaviorHints.bingeGroup: the label an addon puts on every stream it
  // considers THE SAME SOURCE from one episode to the next. What sourcepref.c
  // matches a remembered choice by first. Empty is common.
  char bingeGroup[128];
  // A torrent with NO url, only its hash (Torrentio/Comet with no debrid key in
  // the addon URL). Kept only while debrid_active(); `url` is filled at
  // verification, by debrid_resolve.
  char infoHash[48];
  int  fileIdx;      // -1 when the addon did not say
  // behaviorHints.proxyHeaders.request: headers the SERVER wants on the request
  // for `url`, as "Name: Value" lines separated by '\n'. Empty for nearly every
  // source. The pipeline cannot send them, so a stream that has them plays
  // through proxy.c (see proxy.h).
  char headers[1024];
  // behaviorHints.videoHash / videoSize: the OpenSubtitles hash of the file and
  // its size in bytes, as Torrentio and AIOStreams send them. Passed to the
  // subtitle addons with the filename, which is what lets OpenSubtitles answer
  // with subtitles timed for THIS file (addons_subtitles_file). Empty / 0 when the
  // addon did not say.
  char videoHash[24];
  long long videoSize;
} Stream;

// THE SEGMENTED BAR'S VALUE, and the bitrate it is worked out from.
//
// Called by the parser with no runtime, and again by the sheet once one is known
// (stream_sheet_runtime). It fills `mbps` when it is still 0 and the runtime lets
// it be derived, then sets `tier`. Safe to call repeatedly: a bitrate the addon
// stated itself is never overwritten.
void stream_rank(Stream *s, int runtimeSeconds);
// The picture height a release name states — "2160p", "4K", "FHD", "HD",
// "1920x1080" and the rest — or 0 when it says none. Exposed for the tests.
int stream_height_of(const char *text);

// Network-free parser: the caller frees *output. Returns -1 if the allocation fails.
int stream_parse(const char *json, const char *provider, Stream **output);
void stream_set_current(int index_);
int stream_current(void);
// THE RUNTIME THE SOURCES BELONG TO, in seconds; 0 when it is not known.
//
// It is what turns a file size into a BITRATE, and the bitrate is the one number
// that separates two 54 GB remuxes. Most addons never state it: Torrentio sends
// a size and a seed count and nothing else, so a sheet that only printed the
// bitrate when the addon spelled it out left it blank on the majority of rows.
//
// The player passes video_duration(); the title screen passes TMDB's runtime,
// which it only has for films. Unknown stays unknown — a row with no runtime and
// no stated bitrate simply does not show one.
void stream_sheet_runtime(int seconds);
int stream_sheet_reload(void);

// Replaces the current title's list. Call when the addons answer.
void stream_set_list(const Stream *list, int n);
// Inserts one addon's rows, each at its place by quality (the list is kept best
// first), keeping every index held into the list — the current source, the
// remembered one, the sheet's cursor and a pick not yet consumed — on the row
// it pointed at. `addon` is the addon's index among the addons: it only breaks
// ties in the automatic pick, the way addon order always did. The
// addons answer one at a time and the list grows as they do, so the sheet fills
// in while the slow one is still out, instead of showing nothing until it gives
// up. Returns how many rows went in (torrents with no debrid key are dropped).
// UI thread only, and never while a verification is reading the list.
int  stream_insert(int addon, const Stream *list, int n);
int  stream_n(void);
const Stream *stream_item(int i);

// Index of the stream automatic mode picks, or -1 if the list is empty.
int  stream_automatic(void);

// How many ms ago the list arrived. Debrid services' playback links are SIGNED
// AND THEY EXPIRE: using a link from minutes ago makes the server redirect to a
// notice video ("This playback link couldn't be verified", 120s, 720p) that
// PLAYS PERFECTLY WELL — that is, failure that looks like success. Refreshing
// before playing is what avoids it.
Uint32 stream_age_ms(void);

// Walks the sources in the rule's order and returns the first whose link
// resolves to REAL content, testing up to `attempts` of them (plus the preferred
// one, which goes first). -1 if none will do. A torrent row is resolved through
// the debrid here, and `season`/`episode` (0,0 for a film) pick its file.
// BLOCKS — call from a thread of your own.
int  stream_first_good(int attempts, int season, int episode);
// The same check for ONE row: the one the person picked in the sheet. Returns
// `index` when it resolves, -1 when not. BLOCKS.
int  stream_verify_one(int index, int season, int episode);
// THE SAME WALK, BEFORE PLAY IS PRESSED, without resolving torrents: it stops at
// the first torrent in the walk's order, since resolving one makes the debrid
// fetch it. A row that passes is the row stream_first_good would pick too. *gen
// receives the list generation it read; the answer holds only while
// stream_list_gen() still returns it. -1 when nothing ahead of a torrent passed.
int  stream_first_good_direct(int attempts, int season, int episode, unsigned *gen);
// Changes whenever the list is replaced or grows.
unsigned stream_list_gen(void);

// THE SOURCE TO TRY FIRST: the one remembered for this title (sourcepref.c).
// An index in the CURRENT list, or -1 for none. A new list resets it — an index
// into the previous list would point at some other source of the next episode.
void stream_prefer(int index);

// A SOURCE THAT WOULD NOT PLAY: left out of every automatic walk until
// stream_failed_clear. The link check cannot catch these — the address answers,
// and it is the TV's pipeline that cannot open or keep playing what it leads to.
// The sheet still lists the row, and a pick by hand still plays it.
//
// `played`: it had been playing. Then it is the LINK that is left out, and a fresh
// one to the same file may be tried — an expired link is the usual way to stop
// mid-film. One that never opened is left out as a FILE, whatever its address.
void stream_mark_failed(int index, int played);
void stream_failed_clear(void);

// --- the version (the cut) ---------------------------------------------------
//
// THE CUT IS A PREFERENCE, NEVER A GUESS. A title with sources in more than one
// version (The Office's Superfan episodes, which releases call "Extended Cut",
// beside the broadcast ones; a film's Extended beside its theatrical) gets a
// version pill on the hero (detail.c), and the one chosen is remembered per
// title (sourcepref.c). Every other title, nearly all of them, sees none of it.

// How many DIFFERENT versions the list holds, the standard one counted when any
// row has none. Under 2 there is nothing to choose.
int  stream_versions(void);
// Version `k` of the list, standard first as "STANDARD", into `out`, with how
// many rows carry it in *count. Returns how many versions there are, so k = -1
// just counts them.
int  stream_version_at(int k, char *out, int size, int *count);
// The version the automatic rule should favour: a word as Stream.edition holds
// it, "STANDARD" for the rows with none, or NULL / "" for no preference.
void stream_want_edition(const char *word);
// The row Play would try first right now: the remembered one, else the score's.
// -1 on an empty list.
int  stream_will_play(void);

// --- source sheet (the list that rises over the player/detail screen) ---
void stream_sheet_open(void);
void stream_sheet_close(void);   // as Back would
// A version tab chosen in the sheet (Sources tabs: Versions), once: "STANDARD",
// a cut's word, or "" for All.
int stream_sheet_chose_version(char *out, int size);
int  stream_sheet_is_open(void);
// How far in the sheet is, 0..1, on its own opening curve — what the screen
// behind it fades its chrome out by.
float stream_sheet_shown(void);
void stream_sheet_event(const SDL_Event *e);
void stream_sheet_update(float dt, Uint32 now);
void stream_sheet_draw(Uint32 now);
// Returns 1 once when the user has chosen, with the index in *chosen.
int  stream_sheet_chose(int *chosen);

#endif
