// ADDON IDS THAT DO NOT FIT IN A CatItem.
//
// A title's id lives in CatItem.imdb, 24 bytes, and that field is everywhere:
// progress, resume, the catalogue cache on disk, the stream target. IMDb ids
// ("tt1234567") and the short prefixed ones ("kitsu:1234") fit. Some addons do
// not use a lookup id at all but pack the whole release into it — MEASURED
// 2026-12-14, an adult addon's `jstrm:` ids run to ~500 characters (base64 JSON
// of the torrent hash, name and page). Copied into 24 bytes they were cut short
// in silence, and the addon then had nothing to answer for.
//
// Widening the field would multiply a CAT_MAX array and break every file that
// stores ids. Instead an id that does not fit is stored as a HANDLE, "~" plus 16
// hex digits of its hash, and the full id is kept here. Whoever builds a URL for
// the addon (stream, meta, subtitles) expands it back. The table is saved to the
// data folder so a handle that went into the catalogue cache or Continue watching
// still resolves after a restart.
#ifndef NV_EXTID_H
#define NV_EXTID_H
#include <stddef.h>

// Stores `full` into `dst` (a CatItem-sized field): as is when it fits,
// otherwise as a handle, remembering the full id. Safe from any thread.
void extid_store(const char *full, char *dst, size_t size);

// The id an addon should be asked for. A handle is expanded, keeping any episode
// suffix after it ("~0123abcd...:1:2" -> "<full>:1:2"); anything else is copied.
// 0 when it is a handle nobody remembers (dst then holds the handle as is).
int extid_expand(const char *id, char *dst, size_t size);

// 1 when `id` is one of our handles (with or without an episode suffix).
int extid_is_handle(const char *id);

// A HANDLE EVEN WHEN THE ID FITS. For a series whose id carries a colon of its
// own ("kitsu:48105", "tvdb:407623"): twenty-odd places in the app build an
// episode as "<id>:<season>:<episode>" and take the work back by cutting at the
// first colon, which turned "kitsu:48105:1:3" into "kitsu". A handle has no
// colon, so all of them work unchanged.
void extid_handle(const char *full, char *dst, size_t size);

// An episode's OWN id, from the addon's `videos` list, for a title behind a
// handle. Kitsu numbers an episode "kitsu:48105:3" — no season — so the
// "<id>:<season>:<episode>" the app builds is not what the addon answers for.
// Once noted, extid_expand("<handle>:1:3") gives "kitsu:48105:3". Nothing is
// stored when the video id already has the built shape.
void extid_note_video(const char *handle, int season, int episode, const char *videoId);

#endif
