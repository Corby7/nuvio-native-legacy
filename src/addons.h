// The bridge to the addons (the Stremio protocol) — the real sources.
//
// An addon is a base URL; a title's sources come from
//   <base>/stream/<movie|series>/<id>.json
// and arrive as {"streams":[{name,title|description,url,behaviorHints},...]}.
// There is no authentication of its own: the key, where there is one, is already
// embedded in the addon's URL path (which is why addons.txt is the owner's
// sensitive content and must not go into any repository).
//
// The fetch BLOCKS and runs on a thread of its own. The result comes in through
// stream_set_list, and the screen only needs to look at addons_state().
#ifndef NV_ADDONS_H
#define NV_ADDONS_H

typedef enum { ADD_STOPPED = 0, ADD_SEARCHING, ADD_READY, ADD_EMPTY } AddState;

// Reads art/addons.txt (name<TAB>url per line). Without it the list stays empty.
int  addons_load(const char *dirArt);

// The list from the ACCOUNT, replacing the file. This is what makes the package
// distributable: as long as the list comes from art/addons.txt, the .ipk carries
// the debrid keys of whoever built it, embedded in the URLs.
//
// An EMPTY list is ignored on purpose. The server can answer empty because of
// the wrong profile, a mishandled 401 or an outage — and none of those is "the
// user removed all their addons". Replacing with empty would leave the person
// with no source at all and no idea why.
// HOW LONG AN ADDON'S ADDRESS MAY BE. Addons that keep their whole configuration
// in the URL run long: MEASURED 2026-12-14, the two parts of an adult addon at
// 1714 and 704 bytes (base64 JSON with a TorBox key, site lists and catalogue
// choices). At 600 both were cut short in silence — js_text truncates and still
// reports success — and the addon then answered with its default settings: no
// TorBox key, so no TorBox links. Every buffer that holds an addon's base, or a
// request built on one, is sized from these two.
#define ADDON_URL_MAX 2048
#define ADDON_REQ_MAX (ADDON_URL_MAX + 2048)   // base + type + a long id + extra

typedef struct { char name[64]; char url[ADDON_URL_MAX]; int active; } AddonRemote;
int  addons_set_list(const AddonRemote *list, int n);

// 1 if the last addons_set_list actually CHANGED the list. Reads and clears.
//
// WHY IT EXISTS: the account's addon list arrives from the sync, which lands
// well AFTER the home screen has already been assembled — the home was built
// from an empty list, found no catalogues, and fell back to the packaged one.
// Whoever applies the list has to be able to ask for the rows to be rebuilt,
// and only when something really changed: rebuilding on every sync would
// reshuffle the home under the person using it.
int  addons_took_change(void);

// The current list, so the sync can push back what this device has.
int  addons_export(AddonRemote *output, int max);

// Forgets the account's list. Called on SIGN-OUT: without it, the next person to
// use this TV browses with the previous person's addons — and since the debrid
// keys travel embedded in the URLs, they also consume the previous person's
// subscription — until the first sync finishes. Having no source for a few
// seconds is the correct behaviour for "nobody signed in".
void addons_forget(void);
int  addons_n(void);
const char *addons_base(int i);   // URL base, sem /manifest.json

// The id an addon declares in its own manifest, learned while the catalogues are
// read (`readManifest` in discover.c already parses it).
//
// It exists for the owner's COLLECTIONS: a collection's source names a catalogue
// by `addonId`, and the address to fetch it from is the INSTALLED addon's — the
// same rule the web app follows (`findAddonForSource` matches on id first, and
// only then falls back to the URL stored inside the collection). That stored URL
// is over 4 KB in these addons, which embed their whole configuration in it, so
// it is never worth carrying around.
void addons_note_id(const char *base, const char *id);

// The base URL of the addon with this id, or "" when it is not installed.
const char *addons_base_for_id(const char *id);

// WHAT AN ADDON ANSWERS FOR, from its manifest's `resources`, `types` and
// `idPrefixes` (the Stremio rules: a resource may be a bare name, which inherits
// the manifest's types/prefixes, or an object with its own). `body` is the
// manifest readManifest just downloaded.
//
// Until this was read every addon was asked about every title: AIOMetadata, which
// declares no stream resource, for streams on every opening; Torrentio about ids
// it cannot know. And an addon of its own ids (`porndb:`, `jstrm:`, type `Porn`)
// was asked about IMDb titles only, as type movie — never the way it answers.
// An addon whose manifest has not been read yet is still asked, as before.
void addons_note_manifest(const char *base, const char *body);

// The first addon that serves `/meta/<kind>/<id>` for this id, for titles that
// are not IMDb ones and so are unknown to Cinemeta. "" when none does.
const char *addons_meta_base(const char *kind, const char *id);

// 1 when the addon at this base declares itself adult (`behaviorHints.adult`).
// Known once its manifest has been read; readManifest skips its catalogues while
// Settings' "Adult content" is off, and the stream/meta/subtitle requests skip it.
int addons_adult_base(const char *base);
// 1 when addon `i` declared the Stremio event resource `resource` ("player" or
// "library") for this type and id (addonevent.h). An addon whose manifest has
// not been read declares nothing.
int  addons_event_accepts(int i, const char *resource, const char *kind,
                          const char *id);
int  addons_has_catalog(int i);  // 1 quando o addon fornece catalogo

// Fires the fetch for `imdb`'s sources ("tt1234567", or "tt1234567:1:2" for an
// episode). Returns immediately; the result arrives through stream_set_list.
void addons_fetch(const char *imdb, const char *kind);

// Fetches `id`'s sources into a side cache, WITHOUT touching the current list —
// the player asks for the next episode while this one is still playing, and the
// source sheet must go on showing this one's. addons_fetch for the same id hands
// the cached list over at once while it is under a minute old. Cheap to call on
// every frame: it does nothing while a prefetch runs or the cache is fresh.
void addons_prefetch(const char *id, const char *kind);

// --- external subtitles (OpenSubtitles) --------------------------------------
// A subtitle addon answers at /subtitles/<type>/<id>.json with
// {"subtitles":[{lang,url,subtitleFileName,...}]}. There are dozens per title,
// most in languages that are of no interest — which is why the list is FILTERED
// by language before it reaches the screen: 70 rows to scroll through would be
// worse than none.
// Room for an AGGREGATOR's whole answer. It was 12, and AIOStreams — which merges
// OpenSubtitles V3 Pro, SubDL and the rest into ONE list — filled all twelve with
// its first English entries: the other providers' subtitles were cut off unread,
// and the ranking in tracks.c had nothing to choose between. 64 was still full on
// The Dark Knight in English alone; 200 is ~180 KB, on the heap.
#define SUB_MAX 200

typedef struct {
  char label[64];   // "Portugues (BR)  ·  Silo.S01E05.WEB"
  char language[8];
  char url[600];
  // The file the subtitle was cut for ("Silo.S02E04.2160p.WEB.h265-ETHEL.srt"),
  // whole: the label keeps only its first characters, and the release group that
  // says whether it will stay in sync is at the END.
  char release[120];
  // What OpenSubtitles says about the match: "m":"h" when it was found by the
  // file's hash (made for this exact file), and the frame rate it was timed at in
  // thousandths, 0 when unknown. tracks.c ranks on both.
  int  hashMatch;
  int  fpsMilli;
  // The PROVIDER, for the sheet's detail line: "OpenSubtitles", "SubDL". Worked
  // out from the file's host, because an aggregator (AIOStreams) merges several
  // providers into one answer and names none of them; an unknown host is shown
  // as itself, and a subtitle with no URL host falls back to the addon's name.
  char source[48];
  // SubDL's own match score against the playing file's name ("[100%]" at the
  // start of its id), -1 when the provider gives none.
  int  matchPct;
  // OpenSubtitles: uploaded by a trusted member / machine-translated.
  int  trusted, aiTranslated;
} Subtitle;

void addons_fetch_subtitles(const char *imdb, const char *kind);
// THE FILE the subtitles are for: its OpenSubtitles hash, its size in bytes and
// its name, sent to the subtitle addons as the extra
// "videoHash=…&videoSize=…&filename=…" — byte for byte what the web app sends
// (subtitleRepository.js buildExtraParams). Without it the search answers for the
// TITLE, with subtitles cut for whatever release each uploader had, and those
// drift; with it OpenSubtitles can answer for this exact file. Call once the
// source is chosen: a different file restarts the search for the current title.
// A new title (addons_fetch_subtitles) forgets the previous file.
void addons_subtitles_file(const char *videoHash, long long videoSize, const char *filename);
int  addons_n_subtitles(void);
const Subtitle *addons_subtitle(int i);
// 1 while the search is still running. Needed to tell "found none" from "not back
// yet": addons_n_subtitles() answers 0 to both, and the player's auto-selection
// would otherwise give up before the list arrived.
int  addons_subtitles_busy(void);
// The language GROUP of a code ("pob", "pt-br", "eng"...): 0 Portuguese, 1
// English, -1 anything else — the same filter the search applies. Public because
// the auto-selection also has to group the languages of the file's OWN tracks,
// and a second copy of the tables would drift from this one.
int  addons_language_group(const char *code);

AddState addons_state(void);
// 1 while the title's search is out. A READ, unlike addons_state(), which also
// PUBLISHES what has landed into the stream list — something a draw must never
// do while a verification is reading that list.
int  addons_busy(void);
// How long the title's search has been out, in ms; 0 when none is. The router
// starts checking links on a partial list once this passes a grace period.
unsigned addons_search_ms(void);
void addons_shutdown(void);

#endif
