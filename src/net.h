// Simple HTTP(S) fetching, into memory.
//
// Uses the DEVICE's libcurl via dlopen. Writing TLS by hand was out of the
// question and the SDK ships no libcurl to link against — but the TV has one
// (the C3 on webOS 11: /usr/lib/libcurl.so.4, curl 8.7.1 with OpenSSL 3 and
// HTTP/2), and the addons only speak https. On the Mac it uses the system libcurl.
#ifndef NV_NET_H
#define NV_NET_H
#include <stddef.h>

// Downloads all of `url` into a fresh NUL-terminated buffer and returns it; the
// caller frees it. NULL on any failure. BLOCKS — call from a thread of your
// own, never from the draw loop.
char *net_download(const char *url, int seconds);

// net_download, answered from memory when the same URL was fetched less than
// `ttlSeconds` ago. A fresh copy every time; the caller frees it as usual.
//
// WHY: the same public JSON was asked for by several modules, seconds apart. One
// Cinemeta /meta went out from Continue watching's decorate, again from the
// detail page, again from Next Up; every rebuild of the home asked for every
// manifest and catalogue again with the addons unchanged. Two threads asking for
// the same URL at the same time share ONE request: the second waits for the
// first. Only successful answers are kept, and only up to a byte budget, oldest
// first out. Never for anything carrying a credential in a header — there is no
// header parameter, on purpose.
char *net_download_cached(const char *url, int seconds, int ttlSeconds);

// The same, but for BINARY content: returns the size in *n. The version above
// is NUL-terminated and suits JSON; an image has zeros in the middle and strlen
// would lie.
char *net_download_bin(const char *url, int seconds, long *n);

// 1 when THIS thread's last net_download* call failed because it ran out of
// time, as opposed to a refusal or a dead host. A server that answers slowly is
// worth asking again with more patience; one that refuses is not.
int net_timed_out(void);

// 1 when THIS thread's last net_download* call was answered 404 or 410: the file
// is not there, and asking again will not make it be. A missing episode still on
// metahub is the case that needed it — four retries over a minute left the card
// blank before it could fall back. net_clear_not_found resets it, for a caller
// that may fail before reaching the network.
int net_not_found(void);
void net_clear_not_found(void);

// With headers. `headers` is a NULL-terminated array of ready-made lines
// ("Authorization: Bearer x"). It exists because of Trakt, which requires the
// token and the application key in headers — there is no way to pass them in
// the URL.
char *net_download_headers(const char *url, int seconds, const char *const *headers);

// Downloads ONLY A CHUNK, via the Range header. Returns the size in *size.
//
// It exists to read an MKV header without pulling the whole file: the LG
// pipeline returns "language":"(null)" on EVERY subtitle track (measured on a
// file with 43 subtitles — the audio carries a language, the subtitles do not),
// and the only way to know the language is to read the container itself, which
// is what the browser does on its own in the web app.
//
// A server that ignores Range returns the whole file; so the caller has to be
// ready to receive MORE than it asked for, and to stop reading once it has
// found what it wanted.
//
// The offsets are long long: on the TV long is 32 bits, and the end of a film
// — where its Cues index lives — is past 2 GB.
char *net_download_chunk(const char *url, int seconds, long long start,
                         long long end, long *size);

// Follows the redirects and returns the FINAL address, without downloading the
// body. It tells you whether a debrid link leads to the file or to a notice
// video ("downloading.mp4", "slate.mp4") — which PLAYS PERFECTLY WELL and so
// raises no error at all. 1 if it resolved.
int net_url_final(const char *url, int seconds, char *dst, unsigned size);

// JSON POST. It exists for Trakt, which only accepts writes over POST.
char *net_post(const char *url, int seconds, const char *const *headers,
                  const char *body);

// The same, but returns the HTTP CODE in *status (0 when the request never left).
// It exists because of Supabase: there a 401 is not a failure, it is the
// instruction to refresh the token and retry. Without the code in hand,
// "session expired" and "server down" arrive identically — as NULL — and the
// app either drops the session for nothing or spins in a retry loop against an
// error that will not pass.
// The error body comes back too: PostgREST explains in the body which function
// or table does not exist, and that string is what separates "old server" from
// "wrong parameter".
char *net_post_st(const char *url, int seconds, const char *const *headers,
                     const char *body, int *status);
// The same, as a DELETE with no body. Trakt answers a removed playback with 204,
// so success is the status, never the (empty) body.
char *net_delete_st(const char *url, int seconds, const char *const *headers,
                    int *status);

// GET with headers AND the HTTP code. For the same reason as the POST above:
// reading a Supabase table has to tell "table does not exist" (404 with
// PGRST205 in the body) from "no network", because the first means falling
// through to the next table and the second means touching nothing.
//
// NOTE: unlike net_download_with, this does NOT turn 4xx into NULL. The error
// body is exactly what the caller wants to read.
char *net_download_st(const char *url, int seconds, const char *const *headers,
                     int *status);

// STREAMS a response instead of collecting it: every header line goes to
// `onHeader` and every chunk of body to `onBody`, both with libcurl's own
// signature, as they arrive. Returning less than asked from either aborts the
// transfer. It exists for proxy.c, which relays a whole film and cannot hold it
// in memory. Redirects are followed, so `onHeader` sees one block per response —
// each begins with its "HTTP/" status line.
//
// Returns libcurl's result (0 = the transfer completed, whatever the HTTP code;
// -1 = libcurl unavailable) and the final HTTP code in *status. BLOCKS for the
// length of the transfer.
int net_stream(const char *url, const char *const *headers, int headOnly,
               size_t (*onHeader)(char *, size_t, size_t, void *),
               size_t (*onBody)(char *, size_t, size_t, void *), void *u,
               long *status);

// Loads libcurl NOW, on the calling thread. It exists so startup can do this on
// the main thread, before any network thread is born: `curl_global_init` is not
// thread safe, and the internal lock is the second line of defence, not the
// first. Calling it more than once costs nothing.
void net_prepare(void);

// CERTIFICATES ARE CHECKED for the services that receive the person's own
// credentials, and only for those (the list and the reasons are in net.c).
// net_ca_file names the root certificates to check against, and net_check_host
// adds the host of `url` to the list — the account's server, which is only known
// at build time. Both once, at startup, before any request.
void net_ca_file(const char *path);
void net_check_host(const char *url);
// 1 when a request to `url` has its certificate checked.
int  net_checks_host(const char *url);

// SAY SO WHEN A REQUEST COMES BACK 401.
//
// WHY THE NETWORK LAYER ANNOUNCES IT. An expired Trakt token used to reach the
// log and nowhere else: the screen carried on saying "connected" and the owner
// only noticed when "Continue watching" stopped arriving. The 401 can come back
// from any call, so the one place that sees every response code is the one place
// that can notice. Who ACTS on it is traktauth_step, which renews from the
// stored refresh token.
//
// One listener, replacing whatever was there. Called ON THE NETWORK THREAD, so
// the callback must only set a flag.
void net_notify_401(void (*f)(const char *url));

// A URL SAFE FOR THE LOG: scheme and host only, path cut off.
//
// WHY THIS EXISTS, and it is not paranoia. A debrid key travels in the PATH of
// addon URLs ("https://host/manifest/<id>/<jwt>", "https://host/d/<key>/
// file.mkv"), and the app PRINTS those URLs in several places. The destination
// of that text is not a development file any more: on webOS it goes to
// /tmp/nuvio.log, which any process can read.
//
// Cutting only at the point of display would protect the room and not the file.
// Cutting at the ORIGIN protects both, and the host — which is what matters for
// working out which addon answered — stays in the log.
//
// Writes into `dst` and returns `dst`, so it can go straight into a printf.
// Text with no "://" is copied as it is (not a URL, no path to hide).
const char *net_url_public(const char *url, char *dst, unsigned size);

#endif
