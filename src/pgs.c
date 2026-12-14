#include "pgs.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define N_PALETTES 32     // ids are 0..7 on a disc; room for what an authoring tool may do
#define N_OBJECTS  64
// An object bigger than a full 1080p screen is garbage: UHD discs keep their PGS
// at 1920x1080 too.
#define MAX_OBJECT_PIXELS (1920L * 1080L)
// What one epoch may hold decoded at once, so a hostile file cannot run the TV
// out of memory one object at a time.
#define MAX_EPOCH_PIXELS  (MAX_OBJECT_PIXELS * 4)
#define MAX_RLE           (4L << 20)

typedef struct { int w, h; uint8_t *index; } Object;
typedef struct { int id, x, y, forced, cropped, cx, cy, cw, ch; } Placement;

struct Pgs {
  uint8_t palette[N_PALETTES][256][4];   // Y, Cr, Cb, alpha, as they came
  Object obj[N_OBJECTS];
  // An object arriving over several ODS segments.
  uint8_t *frag; long fragLen, fragCap, fragWant;
  int fragId, fragW, fragH;
  int screenW, screenH, paletteId, nPlaced, sawPcs;
  Placement placed[PGS_MAX_OBJECTS];
};

Pgs *pgs_new(void) { return calloc(1, sizeof(Pgs)); }

static void clearEpoch(Pgs *d) {
  int i;
  for (i = 0; i < N_OBJECTS; i++) { free(d->obj[i].index); d->obj[i].index = NULL; }
  memset(d->palette, 0, sizeof d->palette);
  d->fragLen = d->fragWant = 0;
}

void pgs_free(Pgs *d) {
  if (!d) return;
  clearEpoch(d);
  free(d->frag);
  free(d);
}

static int be16(const uint8_t *p) { return p[0] << 8 | p[1]; }

// The run-length code: a non-zero byte is one pixel of that colour. A zero is
// followed by a flag byte: 0 ends the line; otherwise bit 6 says the length is
// 14 bits instead of 6, and bit 7 says a colour byte follows (else colour 0).
static uint8_t *unrle(const uint8_t *s, long n, int w, int h) {
  uint8_t *o = calloc((size_t)w * h, 1);
  long i = 0;
  int x = 0, y = 0;
  if (!o) return NULL;
  while (i < n && y < h) {
    int run, colour = 0, c = s[i++];
    if (c) { run = 1; colour = c; }
    else {
      if (i >= n) break;
      c = s[i++];
      if (!c) { x = 0; y++; continue; }
      run = c & 0x3f;
      if (c & 0x40) { if (i >= n) break; run = run << 8 | s[i++]; }
      if (c & 0x80) { if (i >= n) break; colour = s[i++]; }
    }
    if (run > w - x) run = w - x;
    if (colour && run > 0) memset(o + (size_t)y * w + x, colour, (size_t)run);
    x += run;
  }
  return o;
}

static void ods(Pgs *d, const uint8_t *p, long n) {
  int seq;
  if (n < 4) return;
  seq = p[3];
  if (seq & 0x80) {                       // first in sequence: carries the size
    long total;
    if (n < 11) return;
    total = (long)p[4] << 16 | (long)p[5] << 8 | p[6];
    d->fragId = be16(p);
    d->fragW = be16(p + 7); d->fragH = be16(p + 9);
    d->fragLen = 0;
    // The length counts the width and height (4 bytes) as well as the RLE.
    if (total < 4 || total - 4 > MAX_RLE || d->fragW <= 0 || d->fragH <= 0 ||
        (long)d->fragW * d->fragH > MAX_OBJECT_PIXELS || d->fragId >= N_OBJECTS) {
      d->fragWant = 0;
      return;
    }
    d->fragWant = total - 4;
    if (d->fragWant > d->fragCap) {
      uint8_t *g = realloc(d->frag, (size_t)d->fragWant);
      if (!g) { d->fragWant = 0; return; }
      d->frag = g; d->fragCap = d->fragWant;
    }
    p += 11; n -= 11;
  } else {
    if (!d->fragWant || be16(p) != d->fragId) return;
    p += 4; n -= 4;
  }
  if (!d->fragWant) return;
  if (n > d->fragWant - d->fragLen) n = d->fragWant - d->fragLen;
  memcpy(d->frag + d->fragLen, p, (size_t)n);
  d->fragLen += n;
  if (seq & 0x40) {                       // last in sequence: decode it
    Object *o = &d->obj[d->fragId];
    long pixels = (long)d->fragW * d->fragH;
    int i;
    free(o->index);
    o->index = NULL;
    for (i = 0; i < N_OBJECTS; i++)
      if (d->obj[i].index) pixels += (long)d->obj[i].w * d->obj[i].h;
    if (pixels <= MAX_EPOCH_PIXELS && d->fragLen == d->fragWant)
      o->index = unrle(d->frag, d->fragLen, d->fragW, d->fragH);
    o->w = d->fragW; o->h = d->fragH;
    d->fragWant = 0;
  }
}

static void pds(Pgs *d, const uint8_t *p, long n) {
  long i;
  if (n < 2 || p[0] >= N_PALETTES) return;
  for (i = 2; i + 5 <= n; i += 5) memcpy(d->palette[p[0]][p[i]], p + i + 1, 4);
}

static void pcs(Pgs *d, const uint8_t *p, long n) {
  int state, nObj, i, paletteOnly;
  long o = 11;
  if (n < 11) return;
  d->screenW = be16(p); d->screenH = be16(p + 2);
  state = p[7] & 0xc0;                    // 0x80 epoch start, 0x40 acquisition point
  paletteOnly = p[8] & 0x80;
  nObj = p[10];
  if (state == 0x80) clearEpoch(d);
  d->paletteId = p[9];
  d->sawPcs = 1;
  if (paletteOnly) return;                // the same objects, recoloured
  d->nPlaced = 0;
  for (i = 0; i < nObj && i < PGS_MAX_OBJECTS; i++) {
    Placement *r = &d->placed[d->nPlaced];
    if (o + 8 > n) return;
    r->id = be16(p + o);
    r->cropped = (p[o + 3] & 0x80) != 0;
    r->forced = (p[o + 3] & 0x40) != 0;
    r->x = be16(p + o + 4); r->y = be16(p + o + 6);
    o += 8;
    if (r->cropped) {
      if (o + 8 > n) return;
      r->cx = be16(p + o); r->cy = be16(p + o + 2);
      r->cw = be16(p + o + 4); r->ch = be16(p + o + 6);
      o += 8;
    }
    d->nPlaced++;
  }
}

static uint8_t clamp8(float v) { return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5f); }

// Limited-range YCrCb to RGBA: BT.709 for HD compositions, BT.601 below 720 lines.
static void toRgba(const uint8_t (*src)[4], int hd, uint8_t (*dst)[4]) {
  int i;
  for (i = 0; i < 256; i++) {
    float y = 1.164383f * (src[i][0] - 16), cr = src[i][1] - 128.0f, cb = src[i][2] - 128.0f;
    if (hd) {
      dst[i][0] = clamp8(y + 1.792741f * cr);
      dst[i][1] = clamp8(y - 0.213249f * cb - 0.532909f * cr);
      dst[i][2] = clamp8(y + 2.112402f * cb);
    } else {
      dst[i][0] = clamp8(y + 1.596027f * cr);
      dst[i][1] = clamp8(y - 0.391762f * cb - 0.812968f * cr);
      dst[i][2] = clamp8(y + 2.017232f * cb);
    }
    dst[i][3] = src[i][3];
    if (!dst[i][3]) dst[i][0] = dst[i][1] = dst[i][2] = 0;
  }
}

static int compose(Pgs *d, PgsFrame *f) {
  uint8_t colour[256][4];
  int i;
  f->screenW = d->screenW; f->screenH = d->screenH; f->n = 0;
  toRgba((const uint8_t (*)[4])d->palette[d->paletteId < N_PALETTES ? d->paletteId : 0],
         d->screenH >= 720, colour);
  for (i = 0; i < d->nPlaced; i++) {
    const Placement *r = &d->placed[i];
    const Object *o = r->id < N_OBJECTS ? &d->obj[r->id] : NULL;
    PgsObject *s = &f->obj[f->n];
    int cx = 0, cy = 0, cw, ch, x, y;
    if (!o || !o->index) continue;
    cw = o->w; ch = o->h;
    if (r->cropped) {
      cx = r->cx; cy = r->cy; cw = r->cw; ch = r->ch;
      if (cx < 0 || cy < 0 || cx >= o->w || cy >= o->h) continue;
      if (cw > o->w - cx) cw = o->w - cx;
      if (ch > o->h - cy) ch = o->h - cy;
    }
    if (cw <= 0 || ch <= 0) continue;
    s->rgba = malloc((size_t)cw * ch * 4);
    if (!s->rgba) continue;
    for (y = 0; y < ch; y++)
      for (x = 0; x < cw; x++)
        memcpy(s->rgba + 4 * ((size_t)y * cw + x), colour[o->index[(size_t)(cy + y) * o->w + cx + x]], 4);
    s->x = r->x; s->y = r->y; s->w = cw; s->h = ch; s->forced = r->forced;
    f->n++;
  }
  // Objects were placed and none of them could be drawn: that is a set missing
  // its objects, not an instruction to clear the screen.
  return d->nPlaced == 0 || f->n > 0;
}

int pgs_decode(Pgs *d, const unsigned char *buf, int n, PgsFrame *f) {
  long i = 0;
  memset(f, 0, sizeof *f);
  if (!d || !buf || n <= 0) return 0;
  d->sawPcs = 0;
  while (i + 3 <= n) {
    int type = buf[i];
    long len = be16(buf + i + 1);
    const uint8_t *p = buf + i + 3;
    if (len > n - i - 3) break;           // truncated
    if (type == 0x16) pcs(d, p, len);
    else if (type == 0x14) pds(d, p, len);
    else if (type == 0x15) ods(d, p, len);
    else if (type == 0x80) {
      if (!d->sawPcs) return 0;
      d->sawPcs = 0;
      if (compose(d, f)) return 1;
      pgs_frame_free(f);
      return 0;
    }
    i += 3 + len;
  }
  // A set with no END left its epoch half-built: do not let later sets use it.
  if (d->sawPcs) { clearEpoch(d); d->sawPcs = 0; }
  return 0;
}

void pgs_frame_free(PgsFrame *f) {
  int i;
  if (!f) return;
  for (i = 0; i < PGS_MAX_OBJECTS; i++) { free(f->obj[i].rgba); f->obj[i].rgba = NULL; }
  f->n = 0;
}
