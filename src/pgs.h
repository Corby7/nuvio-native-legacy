// PGS: the Blu-ray's subtitle pictures, as a Matroska S_HDMV/PGS track carries
// them.
//
// WHY THIS EXISTS. The LG pipeline lists the PGS tracks of a file badly: on a UHD
// remux carrying a dozen English PGS tracks it offered ONE, tagged "ms". So
// embsub.c reads the chosen track out of the file itself, the way it already does
// for VobSub, and this turns its frames into pictures.
//
// A frame (one Matroska block) is one DISPLAY SET: a run of segments, each a type
// byte, a 16-bit big-endian length and the data, with no "PG"/PTS header of the
// .sup file in front:
//   0x16 PCS  presentation composition: screen size, which objects go where
//   0x17 WDS  window definition (not needed to draw)
//   0x14 PDS  palette: up to 256 entries of Y, Cr, Cb, alpha
//   0x15 ODS  object: a run-length bitmap of palette indices, possibly split
//             over several segments
//   0x80 END
// PALETTES AND OBJECTS OUTLIVE THE DISPLAY SET that brought them: a set can
// re-show an object, or change only the palette (a fade), until the next "epoch
// start" clears them. So the decoder is STATEFUL and has to be fed the frames in
// file order. A set that refers to an object it never saw (a seek landed after
// the set that carried it) is dropped, never mistaken for "clear the screen".
//
// The decoding follows iqui27's nuvio-native-legacy (src/pgs.c, GPLv3), the fork
// this one came from.
//
// PURE: no network, no GL. The regression test drives it over a display set built
// by hand.
#ifndef NV_PGS_H
#define NV_PGS_H

// Objects one composition can place. The format allows two.
#define PGS_MAX_OBJECTS 2

typedef struct {
  int x, y, w, h;           // where, on the composition's screen
  int forced;               // the composition marks it forced
  unsigned char *rgba;      // w * h * 4, straight alpha; owned by the frame
} PgsObject;

typedef struct {
  int screenW, screenH;     // the composition's own screen, 1920x1080 on a Blu-ray
  int n;                    // 0 = an empty composition: clear the screen
  PgsObject obj[PGS_MAX_OBJECTS];
} PgsFrame;

typedef struct Pgs Pgs;

Pgs *pgs_new(void);
void pgs_free(Pgs *d);

// Feeds one display set. 1 = `f` is a composition to show (n may be 0, a clear),
// free it with pgs_frame_free. 0 = nothing usable: truncated, garbage, a palette
// for objects that never arrived.
int  pgs_decode(Pgs *d, const unsigned char *buf, int n, PgsFrame *f);
void pgs_frame_free(PgsFrame *f);

#endif
