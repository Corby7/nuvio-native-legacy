// The account's settings blob against changes made on this TV, across restarts.
// settings.c is included for its statics: a "restart" is settings_dir again.
#include "../src/settings.c"
#include <assert.h>
#include <sys/stat.h>

static char dir[400];
static int failures;
static void check(const char *what, int ok) { printf("%s  %s\n", ok ? "ok    " : "FAILED", what); failures += !ok; }
static void account(const char *labels, const char *style) {
  char b[400];
  snprintf(b, sizeof b, "{\"version\":1,\"features\":{\"layout_settings\":{"
    "\"poster_labels_enabled\":{\"type\":\"boolean\",\"value\":%s},"
    "\"continue_watching_card_style\":{\"type\":\"string\",\"value\":\"%s\"}}}}", labels, style);
  settings_apply_blob(b);
}
static void set(int op, int v) { value[op] = v; save(); }   // what LEFT/RIGHT on the row does
static void restart(void) { memset(value, 0, sizeof value); settings_dir(dir); }
#define LABELS value[SETTING_LABELS]      /* 0 on, 1 off */
#define STYLE  value[SETTING_CW_STYLE]    /* card, wide, poster */

int main(int argc, char **argv) {
  char p[600]; FILE *f;
  assert(argc == 2);
  snprintf(dir, sizeof dir, "%s", argv[1]);

  settings_dir(dir);
  account("false", "POSTER");
  check("a first start takes the account's values", LABELS == 1 && STYLE == 2);
  set(SETTING_LABELS, 0);
  restart(); account("false", "POSTER");
  check("a change made on the TV survives a restart", LABELS == 0 && STYLE == 2);
  restart(); account("false", "POSTER");
  check("and the one after", LABELS == 0);
  restart(); account("false", "WIDE");
  check("a change made elsewhere arrives, and only that one", LABELS == 0 && STYLE == 1);
  restart(); account("true", "WIDE"); restart(); account("false", "WIDE");
  check("the account changing its mind twice arrives too", LABELS == 1);
  set(SETTING_CW_STYLE, 0);
  account("false", "SOMETHING_NEW");
  check("a value this app does not know changes nothing", STYLE == 0);

  settings_account_forget(); account("false", "WIDE");
  check("signing in takes the account whole", STYLE == 1);

  set(SETTING_LABELS, 0);
  snprintf(p, sizeof p, "%s/settings.account", dir); assert(!remove(p));
  restart(); account("false", "WIDE");
  check("updating from an older version keeps the TV's own", LABELS == 0);
  restart(); account("true", "CARD");
  check("and hears the account from then on", STYLE == 0);

  settings_set_profile(2);
  account("false", "POSTER");
  check("another profile takes its own account values", LABELS == 1 && STYLE == 2);
  set(SETTING_LABELS, 0);
  settings_set_profile(1); settings_set_profile(2); account("false", "POSTER");
  check("and keeps its own changes", LABELS == 0);
  f = fopen(p, "r"); check("the profiles do not share the memory", f != NULL); if (f) fclose(f);

  printf(failures ? "%d FAILED\n" : "settings_account: ok\n", failures);
  return failures != 0;
}
