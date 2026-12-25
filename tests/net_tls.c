// Whose certificate is checked (net.c), against a local server whose certificate
// nobody signed. The host names are made up and resolve through the port only.
#include "../src/net.c"
#include <assert.h>
const char *data_dir(void) { return ""; }
char *data_path(char *d, unsigned n, const char *f) { (void)d; (void)n; (void)f; return NULL; }

int main(int argc, char **argv) {
  char url[200], *r;
  int st;
  assert(argc == 3);
  assert(net_checks_host("https://api.trakt.tv/x") && net_checks_host("https://API.trakt.tv:443/x"));
  assert(net_checks_host("https://me:pw@api.trakt.tv/x"));
  assert(!net_checks_host("https://api.trakt.tv@evil.example/") && !net_checks_host("https://api.trakt.tv.evil.example/"));
  assert(!net_checks_host("https://evil.example/https://api.trakt.tv/") && !net_checks_host("http://api.trakt.tv/"));

  snprintf(url, sizeof url, "https://localhost:%s/", argv[1]);
  // An addon's host: taken as it comes.
  net_ca_file("/nonexistent");
  r = net_download(url, 5); assert(r && !strcmp(r, "hello")); free(r);
  // The account's: refused, on a GET and on a POST, and before anything is sent.
  net_check_host(url);
  assert(net_checks_host(url));
  assert(!net_download(url, 5));
  assert(!net_post_st(url, 5, NULL, "{\"secret\":1}", &st) && st == 0);
  // With its root in the file, the same server is let through.
  net_ca_file(argv[2]);
  r = net_download(url, 5); assert(r && !strcmp(r, "hello")); free(r);
  r = net_post_st(url, 5, NULL, "{}", &st); assert(r && st == 200); free(r);
  puts("net_tls: ok");
  return 0;
}
