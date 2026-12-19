// STREMIO EVENTS FOR ADDONS: the "player" and "library" resources.
// Ported from upstream (iqui27/nuvio-native-legacy, addonevent.c, 5943eaa59).
//
// An addon that declares `player` or `library` in its manifest's resources wants
// to hear what the person does with a title: playback started, paused or
// stopped, a title saved or removed, marked watched or unwatched. Scrobbling and
// progress addons are built on it — without it they sit installed and see
// nothing, because Trakt is not the only place a viewing can be reported to.
//
// THE PROTOCOL IS A GET PER EVENT, fire and forget:
//
//   <base>/player/<type>/<videoId>/action=start&currentTime=<ms>&duration=<ms>.json
//   <base>/library/<type>/<id>/action=libraryAdd.json
//
// with the type, the id and every extra percent-encoded (a space as %20). The
// answer is not read; a failure is logged and dropped. Nothing is kept on disk.
//
// WHO HEARS IT is the manifest's own rule, the same one streams follow
// (addons.c, capsAccept): the type has to be listed and the id has to start
// with one of the prefixes, each only when the manifest sets it. Unlike a
// stream, an addon whose manifest has not been read yet hears NOTHING — the
// events are for addons that asked for them.
//
// ORDER per addon is kept: one worker thread sends the queue front to back, so
// a "stop" never overtakes the "start" it closes. Each addon's queue is capped;
// past it the oldest event goes.
#ifndef NV_ADDONEVENT_H
#define NV_ADDONEVENT_H

#include <stddef.h>

enum { AEV_PLAYER_START = 1, AEV_PLAYER_PAUSE, AEV_PLAYER_STOP };
enum { AEV_LIBRARY_ADD = 1, AEV_LIBRARY_REMOVE, AEV_LIBRARY_WATCHED,
       AEV_LIBRARY_UNWATCHED };

typedef struct { const char *key, *value; } AevPair;

// <base>/<resource>/<type>/<id>/<k=v&k=v>.json. Pure, for the tests. 0 when
// something is missing or it does not fit in `dst`.
int aev_url(const char *base, const char *resource, const char *kind,
            const char *id, const AevPair *extras, int nExtras,
            char *dst, size_t n);

// The video id is the stream request's own ("tt1" for a film, "tt1:2:5" for an
// episode). Positions in milliseconds; a duration under two minutes is sent as 0
// (a broken duration is worse than none).
void aev_player(int action, const char *kind, const char *videoId,
                long long posMs, long long durMs);
// `id` is the TITLE's, without season or episode.
void aev_library(int action, const char *kind, const char *id);
// One episode marked or unmarked: the library event with its video id.
void aev_library_episode(int action, const char *id, int season, int episode);

#endif
