#include "gfx.h"
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include "data.h"
#include "mark.h"
#include "tex_cache.h"
#include <SDL2/SDL.h>
#include "layout.h"
#include <stdio.h>

// One program per mode, and each one's uniforms: the locations do NOT match
// across programs, so keeping a single set would return rubbish in the second
// shader that used the same variable.
typedef struct {
  GLuint progress;
  GLint rect, screen, tex, focus, par, radius, color, aspect, texAspect, cell, aa, dim;
  float dimLast;  // the last uDim uploaded to THIS program, like cellLast below
  // The last uCell uploaded to THIS program. Uniforms are per-program state, so
  // the cache has to be too — and it is what keeps the sprite sheet off the hot
  // path: exactly one card on the screen is ever animating, so every other
  // GFX_CARD draw in the frame finds the default already loaded and skips the
  // call. See the note above the uniform block in gfx_rect.
  float cellLast[4];
} Program;
static Program progs[GFX_NMODES];
static int progressCurrent = -1;
// The current texture's aspect ratio, for the "cover". It is global because the
// drawing is immediate: the caller sets it before each textured rect.
float gfx_tex_aspect_current = 0.0f;
// The sub-rectangle of the texture to sample, in 0..1 texture space. The whole
// texture by default; a single cell of a sprite sheet when the collection tile
// is animating (home.c). Global for the same reason the aspect above is: the
// drawing is immediate and the caller sets it before the rect.
GfxRect gfx_tex_cell_current = {0.0f, 0.0f, 1.0f, 1.0f};
float gfx_opacity_group = 1.0f;
float gfx_dim_group = 1.0f;
float gfx_content_dim = 1.0f;
// The hero band's cache, at the end of the file.
static void heroCacheBuilds(void);
static void heroCacheForgets(GLuint tex);
// The real size of the screen target (on retina, larger than 1920x1080). Kept
// here because every return from an FBO has to restore the viewport with it.
static int screenX = 0, screenY = 0;
static int screenW = (int)NV_SCREEN_W, screenH = (int)NV_SCREEN_H;
void gfx_size_target(int x, int y, int w, int h) {
  screenX = x; screenY = y; screenW = w; screenH = h;
}
// Every return to the default framebuffer goes through here. Writing the
// viewport by hand was fine while it was always the whole drawable; with the
// letterbox the origin moves too, and a single missed call puts the frame in
// the corner of the screen.
static void viewportTarget(void) {
  glViewport(screenX, screenY, screenW, screenH);
}

static GLuint snapFbo = 0, snapTex = 0;
static int snapW = 0, snapH = 0;
// Two targets: the gaussian blur is separable, so one pass writes into the second
// and the other comes back to the first.
// [4] is the blur's DESCENT level, at twice the pairs' size: see gfx_blur_generate.
static GLuint borderFbo[5] = {0,0,0,0,0}, borderTex[5] = {0,0,0,0,0};
static int borderW = 0, borderH = 0;

static const char *VS =
  "attribute vec2 aPos;\n"
  "uniform vec4 uRect;\n"
  "uniform vec2 uScreen;\n"
  "varying NV_UV_P vec2 vUv;\n"
  "void main(){\n"
  "  vUv = aPos;\n"
  "  vec2 p = uRect.xy + aPos * uRect.zw;\n"
  "  gl_Position = vec4(p.x/uScreen.x*2.0-1.0, 1.0-p.y/uScreen.y*2.0, 0.0, 1.0);\n"
  "}\n";

// GFX_DETAIL's vertex stage: the cell mapping, cover and the closing zoom, which
// the fragment stage used to do for every pixel of the screen (see GFX_DETAIL).
// The same arithmetic, on the quad's corners. Its shared uniforms are mediump to
// match the fragment stage, as in VS_COVER.
static const char *VS_DETAIL =
  "attribute vec2 aPos;\n"
  "uniform vec4 uRect;\n"
  "uniform vec2 uScreen;\n"
  "uniform mediump vec2  uPar;\n"
  "uniform mediump float uAspect;\n"
  "uniform mediump float uTexAsp;\n"
  "uniform NV_UV_P vec4  uCell;\n"
  "varying NV_UV_P vec2 vUv;\n"
  "varying NV_UV_P vec2 vUvz;\n"
  "void main(){\n"
  "  vUv = aPos;\n"
  "  vec2 uvz = uCell.xy + aPos * uCell.zw;\n"
  "  float rectAsp = uAspect * (uCell.w / uCell.z);\n"
  "  if (uTexAsp > 0.0) {\n"
  "    float ra = rectAsp / uTexAsp;\n"
  "    if (ra > 1.0) uvz.y = (uvz.y - 0.5) / ra + 0.5;\n"
  "    else          uvz.x = (uvz.x - 0.5) * ra + 0.5;\n"
  "  }\n"
  "  float z = max(uPar.x, 1.0);\n"
  "  vUvz = (uvz - 0.5) / z + 0.5;\n"
  "  vec2 p = uRect.xy + aPos * uRect.zw;\n"
  "  gl_Position = vec4(p.x/uScreen.x*2.0-1.0, 1.0-p.y/uScreen.y*2.0, 0.0, 1.0);\n"
  "}\n";

// THE VERTEX STAGE OF THE BIG TEXTURED MODES: GFX_HERO_FIT, GFX_CARD and
// GFX_CW_CARD. Part of what they computed per fragment was LINEAR in the quad's
// position: cover()'s scale and offset, and the hero band's two ramp coordinates,
// each the position minus a start over a length. A linear function worked out at
// the four corners and interpolated is exact, so it moves here and costs four
// vertices instead of millions of fragments. MEASURED on the Bravia at 3840x2160:
// the band's per-fragment arithmetic was 6.4 ms of a 17.3 ms frame, and its
// texture read and fill alone 0.2 ms. vRamp means nothing to the two card modes,
// which do not read it, and vScrim nothing to the hero.
//
// THE RAMPS THEMSELVES ARE A LOOKUP (lutTex, below). Once the coordinates are
// remapped here, the hero's two ramps and the resume card's scrim are fixed
// curves, and on this GPU a texture read costs next to nothing while each
// clamp-and-multiply stop does not: the hero's seven stops were still 4 ms at 4K
// after the remap, the scrim's six 1.7 ms on a fifth of the screen. The
// coordinates arrive already mapped onto the LUT's texel centres
// ((x * 255 + 0.5) / 256), which is also linear and so also free here.
//
// The uniforms it shares with the fragment stage are declared mediump to match
// that stage's default: GLSL ES refuses to link a uniform whose precision differs.
static const char *VS_COVER =
  "attribute vec2 aPos;\n"
  "uniform vec4 uRect;\n"
  "uniform vec2 uScreen;\n"
  "uniform mediump vec2  uPar;\n"
  "uniform mediump float uAspect;\n"
  "uniform mediump float uTexAsp;\n"
  "uniform NV_UV_P vec4 uCell;\n"
  "varying NV_UV_P vec2 vUv;\n"
  "varying NV_UV_P vec2 vCov;\n"
  "varying NV_UV_P vec2 vRamp;\n"
  "varying NV_UV_P vec2 vScr;\n"
  "varying mediump float vScrim;\n"
  "void main(){\n"
  "  vUv = aPos;\n"
  "  vec2 c = aPos;\n"
  "  if (uTexAsp > 0.0) {\n"
  "    float ra = uAspect / uTexAsp;\n"
  "    if (ra > 1.0) c.y = (c.y - 0.5) / ra + 0.5;\n"
  "    else          c.x = (c.x - 0.5) * ra + 0.5;\n"
  "  }\n"
  "  vCov = c;\n"
  // The vertical ramp LANDS at the band's base or at screen y 994 (0.9204 of
  // 1080, where GFX_HERO_FULL's lands), whichever is higher. At 95-100% the base
  // is the screen's, and landing there left the art lit behind the cards and the
  // second row. uCell is the band's screen rect (heroCell), so e is in the band's
  // own 0..1; s + 0.05 keeps the division away from zero.
  "  float s = clamp(uPar.y, 0.05, 0.98);\n"
  "  float e = clamp((0.9204 - uCell.y) / max(uCell.w, 0.001), s + 0.05, 1.0);\n"
  "  vec2 r = vec2(aPos.x / max(uPar.x, 0.02), (aPos.y - s) / (e - s));\n"
  "  vRamp = (r * 255.0 + 0.5) / 256.0;\n"
  "  vScrim = ((1.0 - aPos.y) * 255.0 + 0.5) / 256.0;\n"
  // GFX_HERO_FIT only: where this corner of the band is on the SCREEN, 0..1, from
  // the band's rect that gfx_hero_fit puts in uCell. Not from uRect: the cached
  // composite draws the band as a quad over a whole offscreen target.
  "  vScr = uCell.xy + aPos * uCell.zw;\n"
  "  vec2 p = uRect.xy + aPos * uRect.zw;\n"
  "  gl_Position = vec4(p.x/uScreen.x*2.0-1.0, 1.0-p.y/uScreen.y*2.0, 0.0, 1.0);\n"
  "}\n";

// The SDF corrects for the rect's aspect (uAspect), otherwise a landscape card's
// corner comes out oval.
// ONE PROGRAM PER MODE. This used to be a single shader with a `uniform int
// uModo` and eight branches. Even with the if being coherent across a whole
// draw, the GPU reserves registers for the shader's WORST branch, and fewer free
// registers means fewer fragments in flight at once — this TV's Mali-G71
// delivered ~40fps with only two full-screen layers. With one lean program per
// mode, each draw uses only what it needs.
static const char *FS_HEAD =
  "varying NV_UV_P vec2 vUv;\n"
  "uniform sampler2D uTex;\n"
  "uniform float uFocus;\n"
  "uniform vec2  uPar;\n"
  "uniform float uRadius;\n"
  "uniform vec4  uColor;\n"
  "uniform float uAspect;\n"
  "uniform float uAA;      // half-ramp of the edge, in the SDF's units\n"
  "uniform float uTexAsp;   // w/h of the TEXTURE; 0 = do not adjust\n"
  "uniform NV_UV_P vec4 uCell; // xy offset + zw scale into the texture; 0,0,1,1 = all\n"
  "uniform mediump float uDim; // gfx_dim_group: every mode's colour times this\n"
  // DITHER FOR THE LONG SCRIMS. A black ramp over a LIGHT picture spends its
  // 8-bit alpha steps on large luminance jumps, and across a 600px veil each step
  // is a band several pixels wide with a straight edge the eye locks onto. On
  // dark video the same steps land in near-black and vanish, which is why it only
  // shows on bright scenes. Adding under one step of per-pixel noise before the
  // output is quantised turns those edges into grain too fine to see.
  //
  // Interleaved gradient noise (Jimenez): a fixed per-pixel pattern, so the grain
  // does not crawl from frame to frame the way a time-seeded hash would. Taken in
  // NV_UV_P because the product with gl_FragCoord runs past 100, where mediump's
  // fract has nothing left. Zero stays zero, so the untouched part of the frame
  // picks up no speckle.
  "#define NV_DITHER_A (2.0 / 255.0)\n"
  "float nvDither(float a){\n"
  "  NV_UV_P vec2 fc = gl_FragCoord.xy;\n"
  "  NV_UV_P float n = fract(52.9829189 * fract(dot(fc, vec2(0.06711056, 0.00583715))));\n"
  "  return a > 0.0 ? clamp(a + (n - 0.5) * NV_DITHER_A, 0.0, 1.0) : 0.0;\n"
  "}\n";

// A rounded-rectangle SDF, corrected for the aspect ratio — without the
// correction a landscape card's corner comes out oval.
//
// vUv AND THIS FUNCTION ARE highp, AND ON A WIDE QUAD THAT IS THE DIFFERENCE
// BETWEEN A CLEAN CURVE AND A STAIRCASE.
//
// The shader's default is `precision mediump float`, which guarantees only ten
// bits of mantissa: a varying in [0,1] then carries about 1024 distinct values,
// and what that is worth in PIXELS depends entirely on how wide the quad is.
//
//   the search field   1792 wide -> ~1.75 px per representable step
//   a Discover picker   589 wide -> ~0.58 px
//   a poster            279 wide -> ~0.27 px
//
// edgeAA asks for 1.25 px of ramp in total. On the poster and the picker the
// varying resolves far finer than that and the edge ramps properly; on the
// search field the quantisation is WIDER THAN THE WHOLE RAMP, so the SDF jumps
// from one side of the edge to the other with nothing in between and the cap
// comes out visibly stepped. It was reported exactly that way: the same pill
// shape looked sharp as a dropdown and jagged as the search bar, and the only
// thing that differed between them was width.
//
// The note on edgeAA's mediump floor was circling this — "the edge starts to
// dither instead of ramping" — but tied it to uAA being small, when the real
// variable is the quad's aspect.
//
// It is the VARYING that has to change, not the arithmetic: reformulating to
// keep the intermediates small does not help, because the error is already
// baked into vUv before this function sees it. Both stages declare it the same
// way or the program does not link.
static const char *FS_SDF =
  "float sdf(NV_UV_P vec2 uv, float r, float asp){\n"
  "  NV_UV_P vec2 p = (uv - 0.5) * vec2(asp, 1.0);\n"
  "  NV_UV_P vec2 b = vec2(0.5*asp, 0.5) - r;\n"
  "  NV_UV_P vec2 q = abs(p) - b;\n"
  "  return min(max(q.x,q.y),0.0) + length(max(q,0.0)) - r;\n"
  "}\n";

// "cover": it crops the excess instead of deforming the art.
static const char *FS_COVER =
  "vec2 cover(vec2 uv){\n"
  "  if (uTexAsp <= 0.0) return uv;\n"
  "  float ra = uAspect / uTexAsp;\n"
  "  if (ra > 1.0) uv.y = (uv.y - 0.5) / ra + 0.5;\n"
  "  else          uv.x = (uv.x - 0.5) * ra + 0.5;\n"
  "  return uv;\n"
  "}\n";

// GFX_SEEK_BRAND's ramp closed into a loop, for the hold sweeps: out along the
// ramp for the first half of the lap and back down it for the second, so a
// finished ring has no seam where the lap starts and never leaves cyan-blue-violet.
// (It used to close violet -> magenta -> cyan, which put pink on every ring.)
// t is the position round the lap, 0..1 from the top-left corner.
// THE STOPS ARE LIFTED 40% TOWARDS WHITE. At the seek bar's own values the blue
// and the violet sat barely above the dimmed grey ring, and on a 4px band from
// across the room the sweep could hardly be seen; the white it replaced had all
// the contrast. Lighter tints keep the hues and get most of it back.
#define NV_BRAND_LOOP \
  "vec3 nvBrandLoop(float t){\n" \
  "  vec3 c0 = vec3(0.400, 0.851, 0.961), c1 = vec3(0.314, 0.471, 0.961);\n" \
  "  vec3 c2 = vec3(0.482, 0.310, 0.910);\n" \
  "  float x = 1.0 - abs(fract(t) * 2.0 - 1.0);\n" \
  "  vec3 c = x < 0.40 ? mix(c0, c1, x / 0.40) : mix(c1, c2, (x - 0.40) / 0.60);\n" \
  "  return mix(c, vec3(1.0), 0.4);\n" \
  "}\n"

static const char *FS_BODY[GFX_NMODES] = {
  // GFX_CARD — artwork with rounded corners. `object-fit: cover`, and nothing
  // else on top of it.
  //
  // THREE EFFECTS CAME OFF THIS SHADER, and they were the reason a legacy card
  // did not look like the same card in the web app:
  //
  //  1. A 3% over-scan, `(cover(vUv)-0.5)*(0.94-0.05*uFocus)+0.5`. It was the
  //     margin the parallax needed so a wobbling card never showed empty edge —
  //     but the parallax is gone (see the note in home.c) and every one of the
  //     ~25 call sites in this project passes uPar = 0. What was left was a
  //     6.4% crop of every card in the app, going to 12.4% on focus: the
  //     "legacy looks more zoomed in" the owner reported, and the reason the
  //     framing of a poster did not match the web's.
  //  2. `color *= 0.80` unfocused, back to 1.0 on focus. Every resting card in
  //     the app was 20% darker than the same image in the browser, where the
  //     modern poster carries no filter at all — checked through the whole
  //     sheet, focused and not.
  //  3. The focus decoration: a diagonal specular sweep and a white glow along
  //     the card edge. The web draws neither, and the glow in particular sat
  //     right inside the 2px focus border, which read as a smeared double edge.
  //
  // None of the three cost a focus cue anywhere: EVERY caller that passes a
  // non-zero focus already draws its own ring (home, library, search, seeall,
  // the two card rows in detail).
  // vCov is cover(vUv), worked out in VS_COVER.
  "varying NV_UV_P vec2 vCov;\n"
  "void main(){\n"
  "  float d = sdf(vUv, uRadius, uAspect);\n"
  "  float m = smoothstep(uAA,-uAA,d);\n"
  "  if (m <= 0.001) discard;\n"
  "  vec2 uv = clamp(vCov + uPar, 0.0, 1.0);\n"
  // AFTER the clamp, never before: the clamp is what stops the parallax reaching
  // past the edge, and mapping first would let a neighbouring cell of the sprite
  // sheet bleed in instead of the edge pixel repeating.
  "  uv = uCell.xy + uv * uCell.zw;\n"
  // AND THE TEXTURE'S OWN ALPHA IS KEPT, which it was not.
  //
  // This read `vec4(texture2D(...).rgb, m * uColor.a)`: it threw t.a away and
  // painted whatever RGB sat under a transparent pixel at FULL opacity. The decode
  // writes ZERO there — tex_cache.c's box filter divides the colour back out by the
  // alpha sum and deliberately "keeps the colour channels at zero" for a block that
  // is entirely transparent — so every transparent region of a cover arrived on
  // screen as OPAQUE BLACK, laid straight over the #1c1c1c->#111 surface that
  // drawArtSkeleton had just drawn underneath it.
  //
  // That is the whole of "the collection card is black in legacy and charcoal in the
  // web". Both draw the SAME coverImageUrl — the web's <img> simply composites it
  // over .content-poster's identical gradient instead of flattening it onto black.
  //
  // STRAIGHT alpha, not premultiplied: the box filter un-premultiplies (q[0] = r/a),
  // and the blend is GL_SRC_ALPHA / GL_ONE_MINUS_SRC_ALPHA. For opaque art t.a is 1,
  // so every poster, backdrop, still and logo in the app renders bit-identically to
  // before — only art that actually carries transparency changes, which is the point.
  "  vec4 t = texture2D(uTex, uv);\n"
  "  gl_FragColor = vec4(t.rgb, t.a * m * uColor.a);\n"
  "}\n",

  // GFX_SHADOW — a soft blot behind the focused item
  "void main(){\n"
  "  float d = sdf(vUv, uRadius, uAspect);\n"
  "  gl_FragColor = vec4(0.0,0.0,0.0, smoothstep(0.22,-0.03,d)*uFocus*uColor.a);\n"
  "}\n",

  // GFX_COLOR — a solid-colour rectangle/pill
  //
  // A NEGATIVE RADIUS is gfx_color's flag for a rect with no edge on screen (see
  // there): no SDF, no smoothstep, no discard. The branch is on a uniform, so a
  // whole draw takes one side of it.
  //
  // THE INSIDE SKIPS THE CORNER. sdf() is max(q) - r wherever both components of
  // q are negative (and only there: past a corner's start the length() term is
  // what rounds it), and once that is below -uAA the smoothstep is exactly 1 — so
  // a pixel that deep in takes the colour without the length() and the curve,
  // the same value either way. Only the ring along the edge pays for the SDF. On
  // the sources sheet's 52 rows and pills that was 2.4 ms a frame at 4K.
  "void main(){\n"
  "  if (uRadius < 0.0) { gl_FragColor = uColor; return; }\n"
  "  NV_UV_P vec2 p = (vUv - 0.5) * vec2(uAspect, 1.0);\n"
  "  NV_UV_P vec2 q = abs(p) - (vec2(0.5 * uAspect, 0.5) - uRadius);\n"
  "  if (max(q.x, q.y) < min(0.0, uRadius - uAA)) { gl_FragColor = uColor; return; }\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a*m);\n"
  "}\n",

  // GFX_HERO — the top band's art, dissolving into the background.
  //
  // The two ramps are the web app's, MEASURED on the pseudo-elements of
  // .home-modern-hero-media (getComputedStyle, not reading the stylesheet):
  //
  //   ::before  horizontal, covering the LEFT 639px of 1421 (= 45% of the UV):
  //             #0d0d0d -> 0.86 at 22% -> 0.56 at 46% -> 0.16 at 76% -> 0
  //   ::after   vertical, full height:
  //             0 up to 82% -> 0.25 at 89.2% -> 0.65 at 95.5% -> solid at the end
  //
  // They are PIECEWISE LINEAR ramps, so the arithmetic uses clamp and not
  // smoothstep: a single smoothstep does not pass through the intermediate points
  // (at 89.2% it gave 0.35 instead of 0.25) and it is precisely the middle of the
  // ramp that you see.
  //
  // What used to be here came from the Apple app: the vertical fade started at
  // 45% of the height, almost twice as early, and the horizontal one MULTIPLIED
  // the colour (c*0.35) instead of blending into the background — which left the
  // hard edge visible instead of dissolving it.
  "void main(){\n"
  "  vec3 c = texture2D(uTex, clamp(cover(vUv), 0.0, 1.0)).rgb;\n"
  "  vec3 bg = " NV_COLOR_BACKGROUND_GLSL ";\n"   // #0d0d0d
  "  float y = vUv.y;\n"
  "  float av = clamp((y-0.820)/0.072,0.0,1.0)*0.25\n"
  "           + clamp((y-0.892)/0.063,0.0,1.0)*0.40\n"
  "           + clamp((y-0.955)/0.045,0.0,1.0)*0.35;\n"
  "  float t = vUv.x/0.45;\n"
  "  float ah = 1.0 - clamp(t/0.22,0.0,1.0)*0.14\n"
  "                 - clamp((t-0.22)/0.24,0.0,1.0)*0.30\n"
  "                 - clamp((t-0.46)/0.30,0.0,1.0)*0.40\n"
  "                 - clamp((t-0.76)/0.24,0.0,1.0)*0.16;\n"
  "  ah *= step(vUv.x, 0.45);\n"
  "  c = mix(c, bg, clamp(ah + av - ah*av, 0.0, 1.0));\n"
  "  gl_FragColor = vec4(c, uColor.a);\n"
  "}\n",

  // GFX_VEIL — darkens the base AND the left, where the overlaid text sits
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  float gb = smoothstep(0.34, 1.0, vUv.y);\n"
  "  float ge = smoothstep(0.62, 0.0, vUv.x) * 0.78;\n"
  "  gl_FragColor = vec4(0.0,0.0,0.0, clamp(gb+ge-gb*ge,0.0,1.0)*uColor.a*m);\n"
  "}\n",

  // GFX_TEXT — the letter's shape comes from the texture's ALPHA, never the RGB
  "void main(){\n"
  "  vec4 g = texture2D(uTex, vUv);\n"
  "  gl_FragColor = vec4(g.rgb, g.a * uColor.a);\n"
  "}\n",

  // GFX_BACKGROUND — art blurred by mipmap (uFocus carries the bias), with the
  // gradient measured on the device: light at the top, almost black at the base,
  // plus a vignette
  "void main(){\n"
  "  // The texture already arrives blurred by the two-pass gaussian.\n"
  "  vec3 cb = texture2D(uTex, vec2(vUv.x, 1.0 - vUv.y)).rgb;\n"
  // The curve was checked against a capture of the Apple app on the same TV: its
  // base is much darker than mine was (L~39 against L~84 at 5/6 of the height)
  // and the side vignette is much deeper (L~55 at the edge against L~139 in the
  // centre, at the top). Without darkening the base, the white text of the lower
  // sections loses contrast; without the vignette the page has no centre.
  // The fall starts late: in the original the background stays light until near
  // the middle and only then darkens. Chasing the reference's ABSOLUTE brightness
  // would be a mistake — it depends on the title's art, which is different — so
  // what is copied here is the shape of the curve.
  // It starts falling earlier and from lower down: with the peak at 1.12 the
  // middle band was too bright and the grey text of unfocused cards vanished into
  // it. The background exists to give the page colour, not to compete with the text.
  "  float ky = mix(0.92, 0.05, smoothstep(0.16, 0.98, vUv.y));\n"
  "  float vg = 1.0 - 0.66 * smoothstep(0.46, 0.0, min(vUv.x, 1.0 - vUv.x));\n"
  "  gl_FragColor = vec4(cb * ky * vg, uColor.a);\n"
  "}\n",

  // GFX_VEIL_TOP — a top-to-bottom gradient, under the fixed header
  "void main(){\n"
  "  gl_FragColor = vec4(0.0,0.0,0.0, smoothstep(1.0,0.15,vUv.y)*uColor.a);\n"
  "}\n",

  // GFX_SNAP — a ready-made image: no SDF, no effect, just the quad.
  // uPar.y > 0.5 says the source is an FBO: since the render target has its origin
  // in the BOTTOM corner and the rest of the app works with y growing downwards,
  // the image comes out upside down if read directly.
  "void main(){\n"
  "  vec2 uv = (uPar.y > 0.5) ? vec2(vUv.x, 1.0 - vUv.y) : vUv;\n"
  "  gl_FragColor = vec4(texture2D(uTex, uv).rgb, uColor.a);\n"
  "}\n",

  // GFX_PLAY — a triangle pointing right. It exists as a primitive because
  // depending on the font's U+25B6 glyph is a lottery: if the embedded family does
  // not have the character, the symbol simply does not appear, and drawing a
  // rectangle in its place (which is what I had done) is worse than having nothing.
  "void main(){\n"
  "  float dy = abs(vUv.y - 0.5) * 2.0;\n"
  "  float m = smoothstep(0.02, -0.02, vUv.x - (1.0 - dy));\n"
  "  if (m <= 0.001) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a * m);\n"
  "}\n",

  // GFX_BLUR — one pass of a 9-sample gaussian blur. uPar gives the direction and
  // the step (horizontal on one pass, vertical on the other). Splitting into two
  // passes costs 18 reads instead of the 81 of a 9x9 kernel.
  "void main(){\n"
  "  vec3 c = texture2D(uTex, vUv).rgb * 0.1633;\n"
  "  c += (texture2D(uTex, vUv + uPar).rgb        + texture2D(uTex, vUv - uPar).rgb)        * 0.1531;\n"
  "  c += (texture2D(uTex, vUv + uPar*2.0).rgb    + texture2D(uTex, vUv - uPar*2.0).rgb)    * 0.1224;\n"
  "  c += (texture2D(uTex, vUv + uPar*3.0).rgb    + texture2D(uTex, vUv - uPar*3.0).rgb)    * 0.0836;\n"
  "  c += (texture2D(uTex, vUv + uPar*4.0).rgb    + texture2D(uTex, vUv - uPar*4.0).rgb)    * 0.0477;\n"
  "  gl_FragColor = vec4(c, 1.0);\n"
  "}\n",

  // GFX_DETAIL — the title screen's backdrop, with the vignette already in.
  //
  // MEASURED in the web app (getComputedStyle on .series-detail-vignette, not
  // reading the stylesheet): a linear-gradient(90deg) from #0d0d0d to
  // transparent, with NINE stops — 0%:1.00  7.8%:0.95  17.16%:0.84  28.08%:0.70
  // 40.56%:0.52  51.48%:0.34  60.84%:0.18  70.2%:0.07  78%:0. After 78% the art
  // shows clean. As in the home's hero, these are PIECEWISE LINEAR ramps: a single
  // smoothstep misses the middle, which is exactly where the white text rests.
  //
  // The art comes in "cover" with CENTRAL anchoring, which is what the web app
  // does in practice: the rule is `background-position:100% 0`, but the backdrop
  // is 16:9 in a 16:9 frame and there is nothing left over to shift.
  //
  // uPar.x IS THE CONTENT'S ZOOM, and only the CLOSING uses it. Opening, the rect
  // itself flies out of the home hero's rect and the cover crop does the work, so
  // the zoom is 1.0 and this costs nothing. Closing, the rect stays full-bleed — a
  // rectangle shrinking back across the home puts four travelling edges on screen,
  // and hiding those was tried three ways and rejected — so the movement has to
  // happen inside a frame that never appears. Dividing the offset from the centre
  // by z > 1 samples less of the texture and magnifies what is left, so the
  // picture pulls back with no edge anywhere to pull back from.
  //
  // cover() never returns outside [0,1] and z is never below 1, so the window
  // stays inside the texture and no edge is ever smeared. 0 means "no zoom":
  // every other caller of this mode passes uPar = 0 and is untouched.
  // uCell MAPS THE QUAD ONTO THE FLIGHT'S RECTANGLE, and it is what lets the
  // opening have no edges at all.
  //
  // The backdrop used to be DRAWN at the flying rect. With the hero set to Top
  // band that rect is 80% of the screen anchored top-right, so an L of bare screen
  // — 384px down the left, 216 along the bottom — sat outside it for the whole
  // flight, and its boundary was a hard line travelling over the home.
  //
  // Now the quad is the whole viewport and the FRAMING moves instead: the standard
  // `uCell.xy + uv*uCell.zw` inverts to (uv - origin)/size, so the art lands
  // exactly where the rect would have put it while the texcoords run outside [0,1]
  // in the L — where the clamp below repeats the edge row and column into it.
  // There is no rectangle on screen to have an edge. At rest the caller passes the
  // identity cell, so the settled screen samples [0,1] and is unchanged.
  //
  // cover() has to keep using the RECT's aspect, not the quad's, or the framing
  // would not match; uCell.zw carries the inverse size, so uAspect*uCell.w/uCell.z
  // recovers it. The vignette below stays on vUv, which is now viewport space:
  // on the opening that holds the scrim still under the copy instead of sweeping
  // it 384px leftward. The CLOSING path passes the identity cell and draws at its
  // own rect, so its falloff stays anchored there — which is what hides the
  // returning card's left edge against the page ground.
  // MIRRORED, NOT CLAMPED. Edge-clamp hides a seam a few pixels wide; across the
  // 384px the cell mapping puts outside [0,1] it repeats one column of texels into
  // a streak, and detail stopping dead along a line IS an edge — the same line, in
  // the same place, moving the same way, just made of stretched image instead of
  // page ground. A fold reflects the outer band back into the picture instead, so
  // texture and gradient carry across the boundary.
  //
  // Folded HERE and not by the sampler: the coordinate is back inside [0,1] before
  // the fetch, so GL_CLAMP_TO_EDGE on the texture cannot undo it and no wrap state
  // has to be set per draw. mir() is the identity on [0,1], so the settled screen
  // samples exactly what it always did.
  "vec2 mir(vec2 u){\n"
  "  u = mod(abs(u), 2.0);\n"
  "  return mix(u, 2.0 - u, step(1.0, u));\n"
  "}\n"
  //
  // THE FRAMING AND THE ZOOM ARE WORKED OUT IN VS_DETAIL, the vignette's nine
  // stops are lutTex's alpha (lutDetail in C). Both were per-fragment arithmetic
  // over the whole screen: 12 ms of a 16 ms frame at 3840x2160 on the Bravia. The
  // cell mapping, cover and zoom are all linear in the quad's position, so they
  // interpolate exactly; mir() is not, and stays here.
  "varying NV_UV_P vec2 vUvz;\n"
  "uniform sampler2D uLut;\n"
  "void main(){\n"
  "  vec3 c = texture2D(uTex, mir(vUvz)).rgb;\n"
  "  vec3 bg = " NV_COLOR_BACKGROUND_GLSL ";\n"   // #0d0d0d
  "  float a = texture2D(uLut, vec2((clamp(vUv.x, 0.0, 1.0) * 255.0 + 0.5) / 256.0, 0.25)).a;\n"
  // uFocus = the vignette's STRENGTH: 1 at the top, 0 with the page scrolled. In
  // the web app the vignette is a SIBLING LAYER of the backdrop and has its own
  // opacity — on scrolling, `.detail-scrolled` takes the art to 0.15 AND the
  // vignette to 0 (components.css:17348). Here the two are merged into one mode,
  // for fill rate (see gfx.h:21-25), so the vignette's opacity has to come in as a
  // uniform. Without this it stayed at FULL strength over art already at 15%, and
  // the left-hand 78% — which is exactly where the text rests — became solid black.
  "  c = mix(c, bg, clamp(a,0.0,1.0) * uFocus);\n"
  "  gl_FragColor = vec4(c, uColor.a);\n"
  "}\n",

  // GFX_HERO_FULL — a hero filling the whole screen.
  //
  // MEASURED on the pseudo-elements of .home-modern-hero-media with
  // `modernHeroFullScreenBackdropEnabled` on (1920x1062 at 0,0):
  //
  //   ::before  horizontal, covering the LEFT 1248px of 1920 (= 65%):
  //             #0d0d0d -> 0.90 at 22% -> 0.80 at 46% -> 0.42 at 76% -> 0
  //   ::after   vertical, full height:
  //             0 up to 64% -> 0.35 at 74.8% -> 0.75 at 85.6% -> solid at the end
  //
  // The percentage stops are the SAME as the banded hero's; what changes is the
  // coverage (65% of the width instead of 45%) and the depth. That makes sense:
  // with the art filling the whole screen, the text needs more dark ground under it.
  //
  // NONE OF THE RAMPS ARE THE WEB'S ANY MORE (option 6 of the "Hero → Continue
  // watching" canvas, without its tint, picked by the owner 2026-12-14). The web's
  // stops, and the bed that replaced its vertical one on 2026-11-06, were straight
  // pieces joined at knees: each knee read as a band across the picture, and the
  // last one left a line where the art stopped above the second row. Now three
  // EASED fields, the shape Google's JetStream TV sample builds from straight ones
  // (bottom, left, and a diagonal out of the bottom-left corner):
  //
  //   av  down the screen: smootherstep from y 324 to solid at y 994, raised to
  //       0.75 so it is already ~0.5 at the cards' top (y 620) and the row sits on
  //       a bed, not on half-lit art. No slope at either end, so no line.
  //   ah  from the left: 1 - smoothstep over the left 78%, ^0.9, peak 0.94 — ground
  //       for the copy that clears with no vertical edge.
  //   ap  a pool out of a point just off the bottom-left corner, in screen heights
  //       (x scaled by 16:9 so it is round), at 0.55: it deepens the corner where
  //       the copy and the focused card are and thins to nothing top-right, so the
  //       darkness has no straight horizon.
  //
  // Combined with a + b - a*b, then dithered (nvDither): the ramp is 670px long and
  // on a bright backdrop its 8-bit steps band on the OLED. The pow is guarded at
  // zero so the untouched art gets no dither speckle.
  // GFX_HERO_VEIL's focus 1 carries the same three for the trailer.
  "void main(){\n"
  "  vec3 c = texture2D(uTex, clamp(cover(vUv), 0.0, 1.0)).rgb;\n"
  "  vec3 bg = " NV_COLOR_BACKGROUND_GLSL ";\n"
  "  float v = clamp((vUv.y - 0.30) / 0.62, 0.0, 1.0);\n"
  "  v = v*v*v*(v*(v*6.0 - 15.0) + 10.0);\n"
  "  float av = v > 0.0 ? pow(v, 0.75) : 0.0;\n"
  "  float h = 1.0 - smoothstep(0.0, 0.78, vUv.x);\n"
  "  float ah = h > 0.0 ? pow(h, 0.9) * 0.94 : 0.0;\n"
  "  vec2 p = (vUv - vec2(-0.05, 1.08)) * vec2(1.7778, 1.0);\n"
  "  float ap = (1.0 - smoothstep(0.30, 1.75, length(p))) * 0.55;\n"
  "  float a = ah + av - ah*av;\n"
  "  a = a + ap - a*ap;\n"
  "  c = mix(c, bg, nvDither(clamp(a, 0.0, 1.0)));\n"
  "  gl_FragColor = vec4(c, uColor.a);\n"
  "}\n",

  // GFX_RING — an outline, solid or dashed, with no middle.
  //
  // It exists because the title page's "unwatched episode" badge is a RING, and
  // with GFX_COLOR it came out as a grey disc. Painting the middle in the
  // background colour does not solve it: there the veil is at 0.06 and the
  // background shows through, so the "plug" would be visible as a lighter smudge.
  //
  // The existing SDF gives the signed distance to the edge; a ring is simply
  // `abs(d) < thickness`. That is why this mode costs the same as GFX_COLOR and
  // serves a rounded rectangle as well as a circle (radius 0.5 on the smaller
  // side = circle).
  //
  // Parameters, reusing uPar so as not to create a new uniform:
  //   uPar.x = the stroke's thickness, on the same normalised scale as uRadius
  //   uPar.y = the number of dashes; 0 (or <0.5) = a continuous ring
  "void main(){\n"
  "  float d = sdf(vUv, uRadius, uAspect);\n"
  "  float esp = max(uPar.x, 0.0015);\n"
  // The outer and inner edges get the same feathering, otherwise the ring comes
  // out jagged on the inside and smooth on the outside.
  "  float m = smoothstep(esp, esp*0.55, abs(d));\n"
  "  if (m <= 0.002) discard;\n"
  "  if (uPar.y > 0.5) {\n"
  "    vec2 p = (vUv - 0.5) * vec2(uAspect, 1.0);\n"
  "    float t = fract((atan(p.y, p.x) / 6.2831853 + 0.5) * uPar.y);\n"
  // A 50% cycle: half stroke, half gap, with the ends softened so the dotting
  // does not shimmer when the circle is small.
  "    m *= smoothstep(0.56, 0.44, t);\n"
  "    if (m <= 0.002) discard;\n"
  "  }\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a * m);\n"
  "}\n",

  // The lens is the INTERSECTION of two large discs offset up and down; it is the
  // classic construction of the almond shape, and it comes out cheaper (two
  // distances) than trying two Bezier arcs. The outline is `abs(d) < esp`, as in
  // GFX_RING, and the iris is a filled disc in the centre.
  //
  // uPar.x > 0.5 adds the diagonal stroke (the "unwatched" state): a band around
  // the line y = x, with the edge faded on both sides so the stroke does not jag.
  "void main(){\n"
  "  vec2 p = (vUv - 0.5) * vec2(uAspect, 1.0);\n"
  // Centres at +-0.62 and radius 0.78: the resulting almond is about 1.0 wide by
  // 0.32 tall, which is the proportion of the web app's glyph.
  "  float d = max(length(p - vec2(0.0, 0.62)) - 0.78,\n"
  "                length(p + vec2(0.0, 0.62)) - 0.78);\n"
  // A stroke of 0.055 and not 0.038: next to a 5px "+" the thin outline made the
  // eye look like it came from another icon family. The iris grew too.
  "  float esp = 0.055;\n"
  "  float m = smoothstep(esp, esp*0.45, abs(d));\n"
  "  m = max(m, smoothstep(0.185, 0.160, length(p)));\n"
  // The stroke: it carves a groove in the eye and draws the bar inside it, so the
  // stroke reads over the lens as it does in the SVG (which uses two paths).
  // The stroke crosses the whole eye, with a groove behind it so it stands out
  // over the lens — which is what the SVG does with two paths.
  "  if (uPar.x > 0.5) {\n"
  "    float r = (p.x - p.y) * 0.7071;\n"
  "    m *= smoothstep(0.045, 0.075, abs(r));\n"
  "    float lim = step(max(abs(p.x), abs(p.y) * 1.6), 0.60);\n"
  "    m = max(m, smoothstep(0.045, 0.026, abs(r)) * lim);\n"
  "  }\n"
  "  if (m <= 0.002) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a * m);\n"
  "}\n",

  // GFX_SOURCES — three stacked bars, the bottom one shorter: it is the symbol
  // for "source list". It replaced the YouTube glyph on the third round button:
  // the app does not play YouTube trailers, and a button that promises what it
  // does not do is worse than a button with another function.
  "void main(){\n"
  "  vec2 p = (vUv - 0.5) * vec2(uAspect, 1.0);\n"
  // Three bars 0.12 tall, centred at -0.28, 0 and +0.28. The bottom one is half
  // the width, which is what makes the symbol read as a list and not as a grid.
  "  float m = 0.0;\n"
  "  for (int i = 0; i < 3; i++) {\n"
  "    float cy = (float(i) - 1.0) * 0.28;\n"
  "    float wide = (i == 2) ? 0.24 : 0.46;\n"
  "    vec2 q = abs(p - vec2(0.0, cy)) - vec2(wide, 0.06) + 0.06;\n"
  "    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 0.06;\n"
  "    m = max(m, smoothstep(0.012, -0.012, d));\n"
  "  }\n"
  "  if (m <= 0.002) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a * m);\n"
  "}\n",

  // GFX_BRAND — the shape comes from the ALPHA, the colour from uColor. See the note in gfx.h.
  "void main(){\n"
  "  float m = texture2D(uTex, vUv).a;\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a * m);\n"
  "}\n",

  // GFX_VEIL_BOTTOM — purely vertical, transparent at the top. See the note in gfx.h.
  //
  // The rounded mask is what lets this mode shade a CARD and not just a
  // full-bleed strip: the poster placeholder is a gradient inside a 22px
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  float t = clamp(vUv.y, 0.0, 1.0);\n"
  "  float g = t * t * (3.0 - 2.0 * t);\n"
  "  g = g * g;\n"
  "  gl_FragColor = vec4(0.0, 0.0, 0.0, g * uColor.a * m);\n"
  "}\n",
  // GFX_SOCIAL: broad off-centre light, quiet left side for copy.
  "void main(){\n"
  "  vec2 p = vUv;\n"
  "  float glow = 1.0-smoothstep(0.0,0.95,length((p-vec2(0.88,0.18))*vec2(1.0,1.25)));\n"
  "  float ribbon = 1.0-smoothstep(0.04,0.40,abs(p.y-0.12-p.x*0.44));\n"
  "  vec3 c = mix(vec3(0.105,0.065,0.095),vec3(0.40,0.14,0.18),glow);\n"
  "  c += vec3(0.065,0.028,0.020)*ribbon*glow;\n"
  "  c = mix(c,vec3(0.047,0.045,0.055),smoothstep(0.44,1.0,p.y));\n"
  "  gl_FragColor = vec4(c,uColor.a);\n"
  "}\n",

  // GFX_AVATAR: an exact radial mask. GFX_CARD uses the rounded-rectangle SDF and
  // parallax over-scan; on a small circle that left the edge irregular and shifted
  // the photograph inside the disc.
  "void main(){\n"
  "  vec2 p=(vUv-0.5)*vec2(uAspect,1.0);\n"
  "  float d=length(p);\n"
  "  float m=smoothstep(0.500,0.486,d);\n"
  "  if(m<=0.001) discard;\n"
  "  vec4 t=texture2D(uTex,clamp(cover(vUv),0.0,1.0));\n"
  // THE ART'S OWN ALPHA, which this mode used to throw away — it took the .rgb
  // and lit every texel opaque. On a photograph that is invisible: tex_cache
  // converts everything to ABGR8888, so a JPEG arrives with alpha 255 and this
  // multiply changes nothing. On a PNG WITH A TRANSPARENT GROUND it is the whole
  // picture: the transparent texels carry rgb (0,0,0) and were painted as a
  // BLACK DISC. Seen on the profile picker, where the web app puts the profile's
  // colour behind the avatar precisely so it shows through the cut-out, and the
  // native circle came out black instead of red.
  "  gl_FragColor=vec4(t.rgb,m*t.a*uColor.a);\n"
  "}\n",

  // GFX_PORTRAIT: it preserves the profile still's vertical framing and anchors it
  // to the right. Outside the photograph the shader stays transparent, letting the
  // base hero show through without the seam of a second panel.
  "void main(){\n"
  // The pipeline may deliver JPEG/RGB or PNG with real alpha. We do not try to
  // guess the background by luminance: dark hair and clothing are valid pixels too
  // and a heuristic chroma-key would erase them. With no matte, the fallback is
  // the whole photo with a safe edge dissolve; with alpha, the silhouette supplied
  // by the source stays intact.
  // An editorial zoom: the reference does not show the whole portrait; it shows the
  // head filling the hero and running off the right edge. The vertical crop
  // enlarges the face without stretching the texture.
  "  float cropY=0.05;\n"
  "  float cropH=0.78;\n"
  "  float dispW=clamp((uTexAsp/uAspect)/cropH,0.46,0.90);\n"
  "  float x0=1.0-dispW;\n"
  "  float localX=clamp((vUv.x-x0)/dispW,0.0,1.0);\n"
  "  vec2 uv=vec2(localX,cropY+vUv.y*cropH);\n"
  "  float inside=step(x0,vUv.x)*step(vUv.x,1.0);\n"
  "  vec4 pix=texture2D(uTex,clamp(uv,0.0,1.0));\n"
  "  vec3 c=pix.rgb;\n"
  // A wide dissolve on all four edges: the portrait blends into the banner instead
  // of giving away a grey rectangle. The centre stays whole so the face keeps its
  // detail and contrast.
  "  float left=smoothstep(0.0,0.28,localX);\n"
  "  float right=1.0-smoothstep(0.82,1.0,localX);\n"
  "  float top=smoothstep(0.0,0.12,vUv.y);\n"
  "  float bottom=1.0-smoothstep(0.68,0.99,vUv.y);\n"
  "  float mask=inside*left*right*top*bottom*pix.a;\n"
  "  if(mask<=0.001) discard;\n"
  "  gl_FragColor=vec4(c,uColor.a*mask);\n"
  "}\n",

  // GFX_DISK: a circular fill with antialiasing. Sitting behind the avatar it
  // produces a perfect rim without hiding pixels of the image or creating burrs.
  "void main(){\n"
  "  vec2 p=(vUv-0.5)*vec2(uAspect,1.0);\n"
  "  float m=smoothstep(0.500,0.486,length(p));\n"
  "  if(m<=0.001) discard;\n"
  "  gl_FragColor=vec4(uColor.rgb,uColor.a*m);\n"
  "}\n",

  // GFX_BACKDROP — the side menu's frosted glass. The strip arrives already
  // blurred (gfx_backdrop ran the separable gaussian over it); what is left here
  // is the tint and the rim. TWO LOOKS, picked by uPar.y (Settings > Glass style):
  //
  //   0, DARK: thick, neutral glass, the tvOS menu's. A little saturation so the
  //      art behind still tints it, then sunk 72% into a near-black that leans
  //      only faintly blue. Rim 16% white at the top, 6% from 120px down.
  //   1, TINTED: the web app's navy, thinner — 180% saturation and a 50% plate
  //      where the web has 160% and 62% — with a soft light over the top 140px
  //      and a rim from 24% down to 7% over 260px.
  //
  // The web's own chain had a 6% white band over the top 18px; it ended in a hard
  // line, which is what both looks replace with something that fades.
  //
  // THE RIM is the glass's edge catching light, 1px wide. On the rounded pane it
  // runs all the way round the SDF; the rail is square and only has an edge on
  // the right. uFocus carries the rect's height in layout px, which is what turns
  // "1px" into SDF units.
  //
  // THE DITHER. Sunk this far towards black, the whole blurred picture spans ten
  // or so 8-bit levels, and each level is a flat patch the width of a poster. The
  // Bravia's upscaler sharpened those into visible blocks. A 2x2 ordered pattern
  // of +-0.375 of a level lets the steps blend: fract(x/2 + 3y/4) at pixel
  // centres takes the four values 1/8, 3/8, 5/8, 7/8 over each 2x2 block.
  //
  // WRITTEN FOR THIS GPU'S ARITHMETIC, which is what the glass costs at 4K (3.1 ms
  // for a fifth of the screen on the Bravia, before this). Saturation, brightness
  // and the tint are each linear in the colour, so the chain is ONE matrix and an
  // offset, worked out from the numbers above:
  //   row i = brightness * (1 - tint) * (sat * e_i + (1 - sat) * luma)
  //   offset = tint * tint colour,   luma = (0.2126, 0.7152, 0.0722)
  // The clamp the saturation step had is gone with it; a blurred picture is never
  // saturated enough to reach it, and the output clamps anyway. The rim is a
  // straight 1.25px ramp instead of a smoothstep, which on one pixel is the same.
  //
  // uPar.x undoes a dim the picture was taken under (gfx_content_dim): behind
  // the open menu the content is drawn darkened, and the glass shows it as it is.
  //
  // The source is an FBO, hence the vertical flip, and uCell narrows the strip to
  // the width the panel currently has.
  "void main(){\n"
  "  vec2 uv = uCell.xy + vec2(vUv.x, 1.0 - vUv.y) * uCell.zw;\n"
  "  vec3 c = texture2D(uTex, uv).rgb * uPar.x;\n"
  "  float yp = vUv.y * uFocus;\n"
  "  float d = uRadius > 0.0 ? sdf(vUv, uRadius, uAspect) : -(1.0 - vUv.x) * uAspect;\n"
  "  float rim = clamp(1.0 + d * uFocus * 0.8, 0.0, 1.0);\n"
  "  if (uPar.y < 0.5) {\n"
  "    c = vec3(dot(c, vec3( 0.29455, -0.06408, -0.00647)),\n"
  "             dot(c, vec3(-0.01905,  0.24952, -0.00647)),\n"
  "             dot(c, vec3(-0.01905, -0.06408,  0.30713)))\n"
  "      + vec3(0.0252, 0.02592, 0.03024);\n"
  "    c = mix(c, vec3(1.0), rim * (0.16 - 0.10 * clamp(yp / 120.0, 0.0, 1.0)));\n"
  "  } else {\n"
  "    c = vec3(dot(c, vec3( 0.73346, -0.25747, -0.02599)),\n"
  "             dot(c, vec3(-0.07654,  0.55253, -0.02599)),\n"
  "             dot(c, vec3(-0.07654, -0.25747,  0.78401)))\n"
  "      + vec3(0.0157, 0.02355, 0.04705);\n"
  "    float t = 1.0 - clamp(yp / 140.0, 0.0, 1.0);\n"
  "    c += 0.035 * t * t;\n"
  "    c = mix(c, vec3(1.0), rim * (0.24 - 0.17 * clamp(yp / 260.0, 0.0, 1.0)));\n"
  "  }\n"
  "  c += (fract(dot(gl_FragCoord.xy, vec2(0.5, 0.75))) - 0.5) * (1.0 / 255.0);\n"
  // The rail passes radius 0, which skips the mask: an SDF edge would feather the
  // strip's own border. The hold menu's pane is rounded.
  "  float m = uRadius > 0.0 ? smoothstep(uAA,-uAA, d) : 1.0;\n"
  "  gl_FragColor = vec4(c, uColor.a * m);\n"
  "}\n",

  // GFX_PROFILE_BG — the profile picker's page. See the note in gfx.h: two CSS
  // gradients, both derived from the accent in uColor.rgb.
  //
  // The stops are the web app's, in the order the browser composites them: the
  // vertical one IS the page, and the horizontal accent is painted over it. That
  // order is what puts the strongest wash on the LEFT, where the first card sits.
  //
  // #0D0D0D and #1A1A1A are --bg-color and --bg-elevated. They are written in as
  // literals rather than passed in because getBackgroundThemeColors() reads them
  // from :root once and this app has one theme.
  //
  // Branchless on purpose: `mix` with a `step` costs the same everywhere, and a
  // divergent branch across a full-screen quad does not.
  "void main(){\n"
  "  vec3 a = uColor.rgb;\n"
  "  vec3 bg = " NV_COLOR_BACKGROUND_GLSL ";\n"
  "  vec3 el = vec3(0.10196);\n"
  "  vec3 hi = mix(el, a, 0.30);\n"
  "  vec3 md = mix(bg, a, 0.14);\n"
  "  float y = clamp(vUv.y, 0.0, 1.0);\n"
  "  vec3 c = mix(mix(hi, md, clamp(y / 0.42, 0.0, 1.0)),\n"
  "               mix(md, bg, clamp((y - 0.42) / 0.58, 0.0, 1.0)),\n"
  "               step(0.42, y));\n"
  "  float x = clamp(vUv.x, 0.0, 1.0);\n"
  "  float w = mix(mix(0.26, 0.08, clamp(x / 0.45, 0.0, 1.0)),\n"
  "                mix(0.08, 0.00, clamp((x - 0.45) / 0.27, 0.0, 1.0)),\n"
  "                step(0.45, x));\n"
  "  gl_FragColor = vec4(mix(c, a, w), uColor.a);\n"
  "}\n",

  // GFX_RING_CSS — a border at a given radius, ramped on BOTH edges. See gfx.h
  // for why GFX_RING could not do this.
  //
  // Its own `length(p)`, not the shared sdf(): that one measures from the rect's
  // rounded edge and its zero is pinned to the inscribed circle, which is exactly
  // the constraint being escaped here.
  "void main(){\n"
  "  vec2 p = (vUv - 0.5) * vec2(uAspect, 1.0);\n"
  "  float d = length(p);\n"
  "  float ro = uPar.x;\n"
  "  float ri = max(uPar.x - uPar.y, 0.0);\n"
  // Two ramps multiplied: the outer falls off going out, the inner going in. On a
  // stroke thinner than two ramps they overlap and the ring simply comes out
  // fainter, which is the right answer for a hairline.
  "  float m = smoothstep(ro + uAA, ro - uAA, d) * smoothstep(ri - uAA, ri + uAA, d);\n"
  "  if (m <= 0.002) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a * m);\n"
  "}\n",

  // GFX_CW_SCRIM — the Continue Watching card's copy scrim. See gfx.h for the
  // seven stops and for why they are not a smoothstep.
  //
  // `u` runs from 0 at the BASE to 1 at the top, which is the direction the CSS
  // `to top` gradient is written in, so the stops below can be read straight off
  // the stylesheet. Each clamp() is one segment's contribution, subtracted from
  // the 0.96 the base starts at; they sum to exactly 0.96, so the top of the card
  // is untouched and the whole ramp is one expression with no branches.
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  float u = clamp(1.0 - vUv.y, 0.0, 1.0);\n"
  "  float a = 0.96\n"
  "          - clamp( u        / 0.12, 0.0, 1.0) * 0.06\n"
  "          - clamp((u - 0.12)/ 0.16, 0.0, 1.0) * 0.16\n"
  "          - clamp((u - 0.28)/ 0.18, 0.0, 1.0) * 0.26\n"
  "          - clamp((u - 0.46)/ 0.18, 0.0, 1.0) * 0.26\n"
  "          - clamp((u - 0.64)/ 0.18, 0.0, 1.0) * 0.16\n"
  "          - clamp((u - 0.82)/ 0.18, 0.0, 1.0) * 0.06;\n"
  "  gl_FragColor = vec4(0.0314, 0.0314, 0.0392, a * uColor.a * m);\n"
  "}\n",

  // GFX_CW_BAR — the same card's progress bar, cut by the card's own corner.
  //
  // The quad IS the card, and everything above the band is discarded: that is
  // what buys the rounded ends, and it costs nothing, because a discarded
  // fragment never reaches the blender.
  //
  // The track/fill boundary is a `step` and not a smoothstep on purpose — CSS
  // puts a hard edge at the end of the span, and a ramp there reads as the bar
  // being out of focus.
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  if (vUv.y < 1.0 - uPar.x) discard;\n"
  "  float fill = step(vUv.x, uPar.y);\n"
  "  vec3  c = mix(vec3(1.0), vec3(0.9608), fill);\n"
  "  float a = mix(0.16, 1.0, fill);\n"
  // TINTED BY uColor.rgb, which is a multiply and not a replacement: (1,1,1) is
  // the Continue Watching card's own bar, unchanged, and every existing caller
  // passes exactly that. A dark ink instead gives the same bar inverted, for a
  // host that has itself gone light — see the skip button's countdown.
  "  gl_FragColor = vec4(c * uColor.rgb, a * uColor.a * m);\n"
  "}\n",

  // GFX_EP_SCRIM — the episode card's copy gradient. See gfx.h for why it is a
  // shader and not the stack of bands detail.c used to build.
  //
  // `v` runs from 0 at the TOP, the direction the CSS is written in, so the stops
  // are the measured ones unchanged: nothing until 52%, 0.77 by 72%, 0.95 at the
  // base. The two clamps are one segment each and sum to 0.95.
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  float v = clamp(vUv.y, 0.0, 1.0);\n"
  "  float a = clamp((v - 0.52) / 0.20, 0.0, 1.0) * 0.77\n"
  "          + clamp((v - 0.72) / 0.28, 0.0, 1.0) * 0.18;\n"
  "  if (a <= 0.002) discard;\n"
  "  gl_FragColor = vec4(0.0, 0.0, 0.0, a * uColor.a * m);\n"
  "}\n",

  // GFX_RING_INSET — a border strictly inside the quad's edge, at any radius.
  //
  // The band is between the edge (d = 0) and `thickness` inside it, so unlike
  // GFX_RING no part of the stroke lies outside the quad and there is nothing for
  // the quad to clip. Both edges are ramped: the outer against the shape itself,
  // the inner against the offset contour.
  "void main(){\n"
  "  float d = sdf(vUv, uRadius, uAspect);\n"
  "  float t = uPar.x;\n"
  "  float m = smoothstep(uAA,-uAA, d) * smoothstep(-t - uAA, -t + uAA, d);\n"
  "  if (m <= 0.002) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, uColor.a * m);\n"
  "}\n",

  // GFX_CORNER_SCRIM — a soft dark corner. See gfx.h for what it is for.
  //
  // `q` is the distance from the TOP-RIGHT corner with each axis divided by how
  // far the scrim is meant to reach on that axis, so one length() gives an ellipse
  // rather than a circle and the two extents can differ.
  //
  // The first THIRD of the dome is FLAT — the ramp starts at 0.35, not at 0. The
  // type sits in exactly that region, and a falloff that starts falling at the
  // corner itself is well down its depth by the time it reaches the label's far
  // end: MEASURED on the capture, the ground under "13m left" went from L50 at the
  // right of the line to L89 at its left, and the first word was visibly thinner on
  // the ground than the last. Widening the whole dome would fix that too, at the
  // price of shading more of the frame; moving the plateau out costs nothing.
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  vec2 q = vec2((1.0 - vUv.x) / max(uPar.x, 0.001),\n"
  "                vUv.y        / max(uPar.y, 0.001));\n"
  "  float a = uColor.a * (1.0 - smoothstep(0.35, 1.0, length(q)));\n"
  "  if (a <= 0.002) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, a * m);\n"
  "}\n",

  // GFX_HERO_FIT — the whole backdrop in a band at the top-right, dissolved into
  // the background on the two edges that are not a screen edge.
  //
  // THE TWO RAMPS ARE PARAMETERS, and that is the difference from GFX_HERO and
  // GFX_HERO_FULL. Those two draw a rectangle the layout fixes, so their stops are
  // written in as fractions of it; this band's size is a PREFERENCE, and a stop
  // fixed at a fraction of the band would slide across the copy as the size moved.
  // The caller works out where the ramps have to be on the SCREEN and hands them
  // over in the band's own 0..1 (heroFitPar in home.c):
  //
  //   uPar.x  the x the horizontal ramp clears at — the copy's right edge plus air
  //   uPar.y  the y the vertical one starts at    — the first row's title
  //
  // The horizontal SHAPE is what GFX_HERO_FULL used until 2026-12-14, stop for stop
  // (0.12/0.12/0.38/0.38 over 0.22/0.24/0.30/0.24), because it is making the same
  // thing: ground for the same copy, in the same typeface, at the same size. Only
  // its width moves. GFX_HERO_FULL has since gone to eased fields (see there), so
  // the band at 100% is no longer that hero exactly.
  //
  // The vertical one is written as fractions of what is LEFT below uPar.y, so the
  // ramp always lands exactly on the band's base whatever the start.
  //
  // Both are piecewise linear, for the reason GFX_HERO records: a smoothstep does
  // not pass through the intermediate points, and the middle of the ramp is
  // exactly what the eye reads.
  //
  // The two are combined with `a + b - a*b` and not by adding: at the bottom-left
  // CORNER both are near 1 and a sum overshoots, which shows up as a hard step
  // where the two ramps meet.
  //
  // vCov and vRamp come from VS_COVER: the art's coordinate in cover, and the
  // two ramps' own coordinates — x over the clearing point, y from its start
  // over what is left below it — so every stop here is a constant.
  // The stops themselves live in lutTex (lutHeroH and lutHeroV in C).
  //
  // A THIRD FIELD, the corner pool GFX_HERO_FULL has (see there), in SCREEN space
  // (vScr), so it sits on the copy and the focused card whatever the band's size.
  // Its distance is squared here and the falloff read from lutTex's free channel
  // (row 1, alpha: lutHeroPool), so it costs a dot and a texture read, no sqrt.
  // 3.61 is the largest squared distance the LUT spans (1.9 screen heights).
  "varying NV_UV_P vec2 vCov;\n"
  "varying NV_UV_P vec2 vRamp;\n"
  "varying NV_UV_P vec2 vScr;\n"
  "uniform sampler2D uLut;\n"
  "void main(){\n"
  "  vec3 c = texture2D(uTex, clamp(vCov, 0.0, 1.0)).rgb;\n"
  "  vec3 bg = " NV_COLOR_BACKGROUND_GLSL ";\n"   // #0d0d0d
  "  float ah = texture2D(uLut, vec2(vRamp.x, 0.25)).r;\n"
  "  float av = texture2D(uLut, vec2(vRamp.y, 0.25)).g;\n"
  "  NV_UV_P vec2 q = (vScr - vec2(-0.05, 1.08)) * vec2(1.7778, 1.0);\n"
  "  float ap = texture2D(uLut, vec2((dot(q, q) / 3.61 * 255.0 + 0.5) / 256.0, 0.75)).a;\n"
  "  float a = ah + av - ah*av;\n"
  "  a = a + ap - a*ap;\n"
  "  c = mix(c, bg, nvDither(clamp(a, 0.0, 1.0)));\n"
  "  gl_FragColor = vec4(c, uColor.a);\n"
  "}\n",

  // GFX_SKELETON — the loading block, with the light passing over it.
  //
  // THE NUMBERS LIVE HERE and not in layout.h, because nothing outside this
  // shader uses them: 0.075 of added light and a tilt of 0.36 (tan 20 degrees).
  // What layout.h keeps is the band's WIDTH and the clock, which the caller needs
  // to place the band at all (NV_SKEL_SHINE_W).
  //
  // `u` is the fragment's position along the band's axis. The tilt term converts
  // an offset in the quad's y into the quad's x AT A CONSTANT SCREEN ANGLE —
  // dy_px = (vUv.y-0.5)*h, dx_px = dy_px*tan, and dx in the quad's own x is
  // dx_px/w = (vUv.y-0.5)*tan/uAspect, since uAspect is w/h. Without that
  // division the same tilt lies almost flat across a 420x22 bar and steeply
  // across a 600x395 card.
  //
  // The falloff is a SQUARED smoothstep, for the reason GFX_VEIL_BOTTOM records:
  // a plain smoothstep still leaves a perceptible line where the ramp begins,
  // because the eye reads the second derivative. Squared, the band has no edge at
  // all — it is a light, and a light with a rim is a shape.
  //
  // The shine is ADDED to uColor.rgb rather than mixed towards white: every
  // skeleton in the app keeps its own grey and catches the same light. It is not
  // clamped, because no caller passes a grey anywhere near 1 — these are all
  // placeholders around a luma of 0.2.
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  float u = vUv.x + (vUv.y - 0.5) * 0.36 / max(uAspect, 0.001);\n"
  "  float t = abs(u - uPar.x) / max(uPar.y, 0.001);\n"
  "  float s = 1.0 - smoothstep(0.0, 1.0, t);\n"
  "  gl_FragColor = vec4(uColor.rgb + s * s * 0.075, uColor.a * m);\n"
  "}\n",

  // GFX_VEIL_PLAYER — the transport scrim, piecewise-linear through the web app's
  // five stops. See the note in gfx.h for why GFX_VEIL_BOTTOM could not be reused.
  //
  // uColor.a scales the whole ramp, so the caller still fades it with the controls.
  // The four segments are lutTex's second row, red (lutVeilPlayer in C): the
  // branches cost 4.7 ms for this band at 4K. The dither is unchanged.
  "uniform sampler2D uLut;\n"
  "void main(){\n"
  "  float t = clamp(vUv.y, 0.0, 1.0);\n"
  "  float g = texture2D(uLut, vec2((t * 255.0 + 0.5) / 256.0, 0.75)).r;\n"
  "  gl_FragColor = vec4(0.0, 0.0, 0.0, nvDither(g * uColor.a));\n"
  "}\n",

  // GFX_VEIL_POOL — an elliptical pool hung from the quad's TOP-RIGHT corner.
  //
  // The ellipse's radii ARE the quad's two sides, so `d` is already the normalised
  // distance the CSS measures its stops along: 0 at the corner, 1 where the
  // gradient reaches zero. Anything past 1 is outside the pool and discarded, which
  // is what keeps the rest of the top of the frame completely untouched.
  // The four segments are lutTex's second row, green (lutVeilPool in C).
  "uniform sampler2D uLut;\n"
  "void main(){\n"
  "  vec2 p = vec2(1.0 - vUv.x, vUv.y);\n"
  "  float d = length(p);\n"
  "  if (d >= 1.0) discard;\n"
  "  float g = texture2D(uLut, vec2((d * 255.0 + 0.5) / 256.0, 0.75)).g;\n"
  "  gl_FragColor = vec4(0.0, 0.0, 0.0, nvDither(g * uColor.a));\n"
  "}\n",

  // GFX_MENU_FEATHER — the right-hand menu's surface. See gfx.h for why the stops
  // ease rather than run straight, and why this is a mode and not a stack of bands.
  //
  // `t` is the distance across the feather, 0 at the panel's left edge and 1 where
  // the ink reaches full strength; everything to the right of that is solid. The
  // seven stops are the stylesheet's, at their own fractions of the feather.
  "void main(){\n"
  "  float f = max(uPar.x, 0.001);\n"
  "  float u = uPar.y >= 0.5 ? 1.0 - vUv.x : vUv.x;\n"
  "  float t = clamp(u / f, 0.0, 1.0);\n"
  "  float g;\n"
  "  if (t < 0.15)      g = mix(0.00, 0.03, t / 0.15);\n"
  "  else if (t < 0.30) g = mix(0.03, 0.13, (t - 0.15) / 0.15);\n"
  "  else if (t < 0.45) g = mix(0.13, 0.33, (t - 0.30) / 0.15);\n"
  "  else if (t < 0.60) g = mix(0.33, 0.58, (t - 0.45) / 0.15);\n"
  "  else if (t < 0.75) g = mix(0.58, 0.79, (t - 0.60) / 0.15);\n"
  "  else if (t < 0.88) g = mix(0.79, 0.93, (t - 0.75) / 0.13);\n"
  "  else               g = mix(0.93, 1.00, (t - 0.88) / 0.12);\n"
  "  gl_FragColor = vec4(uColor.rgb, nvDither(g * uColor.a));\n"
  "}\n",

  // GFX_MENU_SCRIM — the backdrop behind them, ramping the SAME WAY the feather
  // does. Two linear segments is all the CSS has, and at 0.26 over a whole screen
  // there is no steep part for a knee to show in.
  "void main(){\n"
  "  float t = clamp(vUv.x, 0.0, 1.0);\n"
  "  float g = t < 0.42 ? mix(0.00, 0.10, t / 0.42)\n"
  "                     : mix(0.10, 0.26, (t - 0.42) / 0.58);\n"
  "  gl_FragColor = vec4(0.0, 0.0, 0.0, nvDither(g * uColor.a));\n"
  "}\n",

  // GFX_ERAIL_SCRIM — the episode rail's ground, piecewise-linear through the web
  // app's four stops. The ink is rgba(8,10,13), carried in uColor so the caller
  // fades the whole sheet with it on open and close.
  "void main(){\n"
  "  float t = clamp(vUv.y, 0.0, 1.0);\n"
  "  float g;\n"
  "  if (t < 0.22)      g = mix(0.00, 0.72, t / 0.22);\n"
  "  else if (t < 0.48) g = mix(0.72, 0.94, (t - 0.22) / 0.26);\n"
  "  else               g = mix(0.94, 0.98, (t - 0.48) / 0.52);\n"
  "  gl_FragColor = vec4(uColor.rgb, nvDither(g * uColor.a));\n"
  "}\n",

  // GFX_SRC_VEIL — the sources sheet's ground. See gfx.h for why this exists
  // rather than GFX_MENU_FEATHER, which is the mistake it replaces.
  //
  // Two CSS layers composited HERE, in one fragment: the ramp along the quad, and
  // an elliptical deepening hung on the right edge, in the same black ink.
  //
  // SEVEN SEGMENTS, NOT THE DESIGN'S FOUR, and the reason is where the rows sit.
  // The board's stops describe a veil whose content lives in its LAST THIRD; this
  // column starts at 28% of it. That difference has been resolved twice wrongly
  // and the record is worth keeping, because both failures look obvious only
  // afterwards:
  //
  //   the board's stops as written  0.52 at the first chip — a lit backdrop came
  //                                 through the type and it was hard to read
  //   pulled steep, 0.88 by 28%     readable, and the edge was back: the climb
  //                                 finished inside 300px and the eye found the
  //                                 place where it stopped
  //
  // These sit between the two, reaching 0.70 at the first chip and still moving
  // afterwards — 0.86 at 42%, 0.94 at 60%, easing back to 0.96 at the screen's edge. The visible
  // ramp is some 640px rather than 300, and no segment is flat.
  //
  // THE TYPE NO LONGER DEPENDS ON IT. Every word in a row is drawn over its own
  // shadow now (NV_SRC_SHADOW), so legibility is the text's business and this is
  // free to be as gentle as the picture needs. Trying to buy both from one ramp
  // is what produced the two failures above. `a2 over a1` is the
  // ordinary straight-alpha composite, and the guard on `oa` is not paranoia —
  // both layers are zero along the quad's left edge and the divide is taken every
  // pixel of it.
  //
  // THE SEVEN SEGMENTS ARE lutTex's second row, blue (lutSrcVeil in C): as
  // branches they made this the dearest thing on the sheet, 8.8 ms of a 25 ms
  // frame at 4K on the Bravia.
  "uniform sampler2D uLut;\n"
  "void main(){\n"
  "  float t = clamp(vUv.x, 0.0, 1.0);\n"
  "  float a1 = texture2D(uLut, vec2((t * 255.0 + 0.5) / 256.0, 0.75)).b;\n"
  // The radii ARE the CSS's 90% and 120% of the box, so the ellipse is described
  // in the quad's own normalised space and needs no uniform of its own.
  "  float a2 = 0.0;\n"
  "  if (uPar.x >= 0.5) {\n"
  "    vec2 p = vec2((vUv.x - 1.0) / 0.90, (vUv.y - 0.5) / 1.20);\n"
  "    a2 = 0.30 * (1.0 - clamp(length(p) / 0.72, 0.0, 1.0));\n"
  "  }\n"
  "  float oa = a2 + a1 * (1.0 - a2);\n"
  // uPar.y > 0 CLEARS THE VEIL DOWNWARDS from that height (0 = top, as vUv.y
  // runs) to a fifth of its strength at the base. The subtitle sheet's controls
  // live in the top half of the screen; the sources sheet's list runs its full
  // height and passes 0, which leaves this out.
  "  if (uPar.y > 0.0) oa *= mix(1.0, 0.2, smoothstep(uPar.y, 1.0, vUv.y));\n"
  // Both layers are the same ink, so their composite colour IS uColor.rgb: the
  // `(lift*a2 + ink*a1*(1-a2)) / oa` this used to work out per pixel came back to
  // it every time, and only the alpha is left to compute.
  "  gl_FragColor = vec4(uColor.rgb, nvDither(oa * uColor.a));\n"
  "}\n",

  // GFX_ROW_FADE — a wash, solid to uPar.x and eased out to zero at the right.
  "void main(){\n"
  "  float a = 1.0 - smoothstep(uPar.x, 1.0, clamp(vUv.x, 0.0, 1.0));\n"
  "  if (a <= 0.002) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, a * uColor.a);\n"
  "}\n",

  // GFX_LOGO — the art inside an enlarged quad, its rectangle's edge ramped over
  // one device pixel. See the note in gfx.h.
  //
  // uv, uCell and the edge maths in NV_UV_P (highp): the Mali runs mediump as
  // fp16, and the player's breathing logo scales by 4% over two seconds. In fp16
  // uCell.zw (~1.006) has a step of 1/1024 and uv in [0.5, 1) one of 1/2048, so
  // the art's mapping did not grow, it JUMPED from one representable value to the
  // next — the breath went in visible steps at 60 fps. See FS_SDF's note.
  "void main(){\n"
  "  NV_UV_P vec2 uv = uCell.xy + vUv * uCell.zw;\n"
  "  vec4 g = texture2D(uTex, clamp(uv, 0.0, 1.0));\n"
  // The art's size in device pixels, and each fragment's distance inside its
  // edge in those pixels: +0.5 makes a pixel half-covered at the edge itself.
  "  NV_UV_P vec2 e = min(uv, 1.0 - uv) * (uPar / uCell.zw) + 0.5;\n"
  "  float c = clamp(e.x, 0.0, 1.0) * clamp(e.y, 0.0, 1.0);\n"
  // THE FILL: uRadius is how much of the art, from the left, is drawn (1 = all).
  // Its leading edge is a 10px ramp that starts wholly off the art at 0 and ends
  // wholly past it at 1, so neither end needs a special case.
  "  NV_UV_P float w = uPar.x / uCell.z;\n"
  "  float f = clamp((uRadius * (w + 10.0) - uv.x * w) / 10.0, 0.0, 1.0);\n"
  "  float a = g.a * c * f;\n"
  "  if (a <= 0.002) discard;\n"
  "  vec3 rgb = uFocus > 0.5 ? uColor.rgb : g.rgb;\n"
  "  gl_FragColor = vec4(rgb, a * uColor.a);\n"
  "}\n",

  // GFX_DROP — zero at the quad's edge, half at the plate's edge one band in,
  // full two bands in. See gfx.h for why GFX_SHADOW could not be reused.
  "void main(){\n"
  "  float d = sdf(vUv, uRadius, uAspect);\n"
  "  float a = smoothstep(0.0, -2.0 * uPar.x, d);\n"
  "  if (a <= 0.002) discard;\n"
  "  gl_FragColor = vec4(uColor.rgb, a * uColor.a);\n"
  "}\n",

  // GFX_SCRIM_HOLE — the quad is the whole screen; uPar is its size in layout
  // pixels, uCell the hole (x, y, w, h) in the same pixels and uRadius the hole's
  // corner in pixels. A rounded-box SDF in pixel space, so the ramp is one pixel
  // whatever the hole's aspect.
  "void main(){\n"
  "  vec2 p = vUv * uPar;\n"
  "  vec2 h = uCell.zw * 0.5;\n"
  "  float r = min(uRadius, min(h.x, h.y));\n"
  "  vec2 q = abs(p - (uCell.xy + h)) - h + r;\n"
  "  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n"
  // uFocus FEATHERS the edge outward by that many pixels: 0 is a crisp hole.
  "  float a = smoothstep(-0.5, max(0.5, uFocus), d) * uColor.a;\n"
  "  if (a <= 0.002) discard;\n"
  // The fill takes uColor's RGB: gfx_scrim_hole passes black, the splash's
  // portal passes the page ground.
  "  gl_FragColor = vec4(uColor.rgb, a);\n"
  "}\n",

  // GFX_RING_FILL — the ray from the centre through the fragment is taken to the
  // rectangle's edge, and `s` is how far along the perimeter that hit lies,
  // clockwise from top centre (y grows DOWN the screen). The rounding of the
  // corners is ignored for the length: at a few percent of the edge nobody sees it.
  //
  // THE TOP EDGE'S LEFT HALF is the last stretch of the lap: it starts where the
  // left side ends, at 3hx + 4hy, and runs to `per` at top centre. It used to
  // start at 4hx + 2hy, which is the same number only for a card exactly twice
  // as wide as it is tall. The landscape cards (~1.78) were a few percent off
  // and looked right; on a portrait poster (~0.67) the sweep jumped at top
  // centre and lit the top-left stretch out of order, so a held poster never
  // filled the way a held landscape card does.
  // ONE HEAD, ALL THE WAY ROUND, CLOCKWISE FROM THE TOP-LEFT CORNER: `o` is the
  // distance from that corner going clockwise. Top centre drew the eye to where it
  // started; a corner reads as where the frame begins. The front is a long soft
  // ramp, a fifth of the way round: at the eased top speed the head moves ~100px
  // a frame, and against a short ramp the edge was seen stepping — the lit part
  // brightens in rather than ending at a line.
  // uPar.y = 1 paints the sweep in the logo's colours (nvBrandLoop) instead of
  // uColor, counted from the start point: turning uFocus with the sweep whole
  // turns the colours round the frame (the lap after the menu opens).
  NV_BRAND_LOOP
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  vec2 p = (vUv - 0.5) * vec2(uAspect, 1.0);\n"
  "  float hx = 0.5 * uAspect, hy = 0.5;\n"
  "  float per = 4.0 * (hx + hy);\n"
  "  float s;\n"
  "  if (abs(p.x) * hy > abs(p.y) * hx) {\n"
  "    float y = p.y * hx / max(abs(p.x), 1e-4);\n"
  "    s = p.x > 0.0 ? hx + (y + hy) : 3.0 * hx + 2.0 * hy + (hy - y);\n"
  "  } else {\n"
  "    float x = p.x * hy / max(abs(p.y), 1e-4);\n"
  "    s = p.y > 0.0 ? hx + 2.0 * hy + (hx - x)\n"
  "        : (x >= 0.0 ? x : 3.0 * hx + 4.0 * hy + (x + hx));\n"
  "  }\n"
  // uFocus TURNS THE START POINT, as a fraction of the lap: every hold passes 0;
  // a busy card passes the clock, and a short arc then circles the ring.
  "  float o = mod(s - (per - hx) - uFocus * per, per);\n"
  "  float soft = 0.2 * per;\n"
  "  float a = clamp((uPar.x * (per + soft) - o) / soft, 0.0, 1.0);\n"
  // The TAIL is soft too, or the start point is a hard seam against the unlit
  // ring just behind it. The softness closes over the last 40% of the hold, so
  // the ring still ends whole.
  "  a *= clamp(o / (0.08 * per) + smoothstep(0.6, 1.0, uPar.x), 0.0, 1.0);\n"
  "  if (a * m <= 0.002) discard;\n"
  "  vec3 c = mix(uColor.rgb, nvBrandLoop(o / per), uPar.y);\n"
  "  gl_FragColor = vec4(c, uColor.a * a * m);\n"
  "}\n",

  // GFX_CARD_DEPTH — see gfx.h. Both shadows are measured in PIXELS, so a focused
  // card that grows keeps a 2px line and the same glow, as the CSS does.
  //
  // The line is what lies inside the card but outside the card moved down 2px,
  // so it thins out round the corners exactly as the inset shadow does. The glow
  // is 1 minus the blurred coverage of the moved-down "hole"; a box blur is
  // separable, and each edge's gaussian CDF (sigma = blur/2 = 14px) is close
  // enough to a smoothstep over +-2.2 sigma for a 10% white.
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  float H = uPar.x, W = uAspect * H;\n"
  "  vec2 px = vUv * vec2(W, H);\n"
  "  float inner = smoothstep(uAA,-uAA, sdf(vUv - vec2(0.0, 2.0 / H), uRadius, uAspect));\n"
  "  float line = uColor.r * (1.0 - inner);\n"
  "  float hx = smoothstep(-30.8, 30.8, px.x) - smoothstep(-30.8, 30.8, px.x - W);\n"
  "  float hy = smoothstep(-30.8, 30.8, px.y - uPar.y) - smoothstep(-30.8, 30.8, px.y - H - uPar.y);\n"
  "  float glow = uColor.g * (1.0 - hx * hy);\n"
  // uFocus = 1 over a GFX_CW_CARD: that card's scrim, which used to be drawn on
  // top of this glow, holds it back by the same amount (see gfx_card_depth_cw).
  "  float u = clamp(1.0 - vUv.y, 0.0, 1.0);\n"
  "  glow *= 1.0 - uFocus * (0.96 - clamp(u / 0.12, 0.0, 1.0) * 0.06\n"
  "        - clamp((u - 0.12) / 0.16, 0.0, 1.0) * 0.16 - clamp((u - 0.28) / 0.18, 0.0, 1.0) * 0.26\n"
  "        - clamp((u - 0.46) / 0.18, 0.0, 1.0) * 0.26 - clamp((u - 0.64) / 0.18, 0.0, 1.0) * 0.16\n"
  "        - clamp((u - 0.82) / 0.18, 0.0, 1.0) * 0.06);\n"
  "  float a = (line + glow * (1.0 - line)) * m * uColor.a;\n"
  "  if (a <= 0.002) discard;\n"
  "  gl_FragColor = vec4(1.0, 1.0, 1.0, a);\n"
  "}\n",

  // GFX_RING_INSET_FILL — GFX_RING_FILL's sweep, masked to GFX_RING_INSET's band
  // (thickness in uPar.y) so it can sit on top of the art. See gfx.h.
  // uFocus >= 1 paints it in the logo's colours, as uPar.y does there, and its
  // fraction turns them round the lap (1.25 = a quarter on).
  NV_BRAND_LOOP
  "void main(){\n"
  "  float d = sdf(vUv, uRadius, uAspect);\n"
  "  float m = smoothstep(uAA,-uAA, d) * smoothstep(-uPar.y - uAA, -uPar.y + uAA, d);\n"
  "  if (m <= 0.001) discard;\n"
  "  vec2 p = (vUv - 0.5) * vec2(uAspect, 1.0);\n"
  "  float hx = 0.5 * uAspect, hy = 0.5;\n"
  "  float per = 4.0 * (hx + hy);\n"
  "  float s;\n"
  "  if (abs(p.x) * hy > abs(p.y) * hx) {\n"
  "    float y = p.y * hx / max(abs(p.x), 1e-4);\n"
  "    s = p.x > 0.0 ? hx + (y + hy) : 3.0 * hx + 2.0 * hy + (hy - y);\n"
  "  } else {\n"
  "    float x = p.x * hy / max(abs(p.y), 1e-4);\n"
  "    s = p.y > 0.0 ? hx + 2.0 * hy + (hx - x)\n"
  "        : (x >= 0.0 ? x : 3.0 * hx + 4.0 * hy + (x + hx));\n"
  "  }\n"
  "  float o = mod(s - (per - hx), per);\n"
  "  float soft = 0.2 * per;\n"
  "  float a = clamp((uPar.x * (per + soft) - o) / soft, 0.0, 1.0);\n"
  // The TAIL is soft too, or the start point is a hard seam against the unlit
  // ring just behind it. The softness closes over the last 40% of the hold, so
  // the ring still ends whole.
  "  a *= clamp(o / (0.08 * per) + smoothstep(0.6, 1.0, uPar.x), 0.0, 1.0);\n"
  "  if (a * m <= 0.002) discard;\n"
  "  vec3 c = mix(uColor.rgb, nvBrandLoop(o / per - fract(uFocus)), step(0.5, uFocus));\n"
  "  gl_FragColor = vec4(c, uColor.a * a * m);\n"
  "}\n",

  // GFX_HERO_VEIL — the three hero ramps without the art (see gfx.h). The stops
  // are GFX_HERO's, GFX_HERO_FULL's and GFX_HERO_FIT's, copied, so the video and
  // the still meet the page at the same place; change one set and change it here.
  "void main(){\n"
  "  float y = vUv.y;\n"
  "  float avB = clamp((y-0.820)/0.072,0.0,1.0)*0.25\n"
  "            + clamp((y-0.892)/0.063,0.0,1.0)*0.40\n"
  "            + clamp((y-0.955)/0.045,0.0,1.0)*0.35;\n"
  // focus 1: GFX_HERO_FULL's three eased fields. The corner pool is folded into
  // ahF (a + b - a*b is associative), so the mix below needs no fourth term.
  "  float vF = clamp((y - 0.30) / 0.62, 0.0, 1.0);\n"
  "  vF = vF*vF*vF*(vF*(vF*6.0 - 15.0) + 10.0);\n"
  "  float avF = vF > 0.0 ? pow(vF, 0.75) : 0.0;\n"
  "  float hF = 1.0 - smoothstep(0.0, 0.78, vUv.x);\n"
  "  vec2 pF = (vUv - vec2(-0.05, 1.08)) * vec2(1.7778, 1.0);\n"
  "  float apF = (1.0 - smoothstep(0.30, 1.75, length(pF))) * 0.55;\n"
  // uCell is the trailer's rect on the screen (home.c sets it, as gfx_hero_fit does
  // for the still), so focus 2 and 3 land where GFX_HERO_FIT's vertex stage lands
  // and carry its corner pool: the video sits under the still's own fades.
  "  float s = clamp(uPar.y, 0.05, 0.98);\n"
  "  float e = clamp((0.9204 - uCell.y) / max(uCell.w, 0.001), s + 0.05, 1.0);\n"
  // focus 2 and 3: GFX_HERO_FIT's eased curves (lutHeroV, lutHeroH), worked out
  // here. Its corner pool is not: it needs the band's screen rect, which the
  // trailer's draw does not carry.
  "  float vT = clamp((y - s) / (e - s), 0.0, 1.0);\n"
  "  vT = vT*vT*vT*(vT*(vT*6.0 - 15.0) + 10.0);\n"
  "  float avT = vT > 0.0 ? pow(vT, 0.75) : 0.0;\n"
  "  float cx = max(uPar.x, 0.02);\n"
  "  float tB = vUv.x/0.45, tT = vUv.x/cx;\n"
  "  float ahB = 1.0 - clamp(tB/0.22,0.0,1.0)*0.14\n"
  "                  - clamp((tB-0.22)/0.24,0.0,1.0)*0.30\n"
  "                  - clamp((tB-0.46)/0.30,0.0,1.0)*0.40\n"
  "                  - clamp((tB-0.76)/0.24,0.0,1.0)*0.16;\n"
  "  float ahF = hF > 0.0 ? pow(hF, 0.9) * 0.94 : 0.0;\n"
  "  ahF = ahF + apF - ahF*apF;\n"
  "  float hT = 1.0 - smoothstep(0.0, 1.0, tT);\n"
  "  float ahT = hT > 0.0 ? pow(hT, 0.9) : 0.0;\n"
  "  ahB *= step(vUv.x, 0.45);\n"
  // focus 3: the top band's ramps with a SMOOTH horizontal one, for a trailer
  // narrower than the art. The four linear pieces end on their steepest stretch,
  // and over a white frame that end reads as a vertical line; 1 - smoothstep has
  // no slope at either end, so it leaves nothing to see where it clears.
  // ANGLED, not upright: the ramp's width grows with the height, from about half
  // at the top edge to a little past its full width at the base, so the top-left
  // corner keeps most of the picture and the ground deepens down towards the copy.
  // WIDE, with a long tail. At 0.5..1.15 of cx the ramp was ~220px at the top of a
  // 65% trailer and still read as a vertical band on the Bravia; 0.9..1.5 spreads
  // it to 400..660px, and raising the falloff to 1.5 thins the middle so the wider
  // ramp does not darken more of the picture than the narrow one did.
  "  float tS = vUv.x / (cx * mix(0.9, 1.5, clamp(vUv.y, 0.0, 1.0)));\n"
  "  float ahS = pow(1.0 - smoothstep(0.0, 1.0, tS), 1.5);\n"
  "  float full = step(0.5, uFocus), fit = step(1.5, uFocus), soft = step(2.5, uFocus);\n"
  "  float av = mix(mix(avB, avF, full), avT, fit);\n"
  "  float ah = mix(mix(mix(ahB, ahF, full), ahT, fit), ahS, soft);\n"
  "  float a = clamp(ah + av - ah*av, 0.0, 1.0);\n"
  "  vec2 qT = (uCell.xy + vUv * uCell.zw - vec2(-0.05, 1.08)) * vec2(1.7778, 1.0);\n"
  "  float apT = (1.0 - smoothstep(0.30, 1.75, length(qT))) * 0.55 * fit;\n"
  "  a = a + apT - a*apT;\n"
  "  gl_FragColor = vec4(" NV_COLOR_BACKGROUND_GLSL ", a * uColor.a);\n"
  "}\n",

  // GFX_CW_CARD — see gfx.h. GFX_CARD's sampling (no parallax: uPar carries the
  // bar), then GFX_CW_SCRIM's seven stops and GFX_CW_BAR's track and fill mixed
  // into the colour, so the one smoothstep at the end is the card's only edge.
  // vCov is cover(vUv), worked out in VS_COVER; the scrim's seven stops are in
  // lutTex (lutCwScrim in C), read at vScrim.
  "varying NV_UV_P vec2 vCov;\n"
  "varying mediump float vScrim;\n"
  "uniform sampler2D uLut;\n"
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  vec2 uv = uCell.xy + clamp(vCov, 0.0, 1.0) * uCell.zw;\n"
  "  vec4 t = texture2D(uTex, uv);\n"
  "  float s = texture2D(uLut, vec2(vScrim, 0.25)).b;\n"
  "  vec3 c = mix(t.rgb, vec3(0.0314, 0.0314, 0.0392), s);\n"
  "  if (uPar.x > 0.0 && vUv.y >= 1.0 - uPar.x) {\n"
  "    float fill = step(vUv.x, uPar.y);\n"
  "    c = mix(c, vec3(0.9608), fill);\n"
  "  }\n"
  "  gl_FragColor = vec4(c, t.a * m * uColor.a);\n"
  "}\n",

  // GFX_SEEK_BRAND — see gfx.h. Two linear legs: cyan to blue over the first 40%,
  // then into a violet — mostly blue, no magenta. From the owner's reference
  // bar, with the cyan shortened and the end deepened at their request. SEEK_BRAND_RGB in C holds the same stops for the
  // knob, and NV_BRAND_LOOP for the hold ring: change all three.
  "void main(){\n"
  "  float m = smoothstep(uAA,-uAA, sdf(vUv, uRadius, uAspect));\n"
  "  if (m <= 0.001) discard;\n"
  "  float t = clamp(vUv.x, 0.0, 1.0) * uPar.x;\n"
  "  vec3 c0 = vec3(0.400, 0.851, 0.961), c1 = vec3(0.314, 0.471, 0.961);\n"
  "  vec3 c2 = vec3(0.482, 0.310, 0.910);\n"
  "  vec3 c = t < 0.40 ? mix(c0, c1, t / 0.40) : mix(c1, c2, (t - 0.40) / 0.60);\n"
  "  gl_FragColor = vec4(c, uColor.a * m);\n"
  "}\n"

};

// Each body declares what it uses; assembling only what is needed keeps the
// shader lean.
static const struct { int sdf, cover; } NEEDS[GFX_NMODES] = {
  {1,0} /* GFX_CARD: cover in VS_COVER */, {1,0}, {1,0}, {0,1}, {1,0}, {0,0}, {0,0}, {0,0}, {0,0}, {0,0}, {0,0},
  {0,1}, {0,1},
  {1,0},   /* GFX_RING */
  {0,0},   /* GFX_EYE     — its own SDF, not the rectangle's */
  {0,0},   /* GFX_SOURCES — likewise */
  {0,0},   /* GFX_BRAND   — only the texture's alpha: no SDF, no cover */
  {1,0},   /* GFX_VEIL_BOTTOM — a vertical gradient, clipped by the radius */
  {0,0},   /* GFX_SOCIAL */
  {0,1},   /* GFX_AVATAR */
  {0,0},   /* GFX_PORTRAIT */
  {0,0},   /* GFX_DISK */
  {1,0},   /* GFX_BACKDROP — the SDF only for a rounded pane; the rail skips it */
  {0,0},   /* GFX_PROFILE_BG — a full-screen wash: no SDF, no texture */
  {0,0},   /* GFX_RING_CSS — its own radial distance, not the rect SDF */
  {1,0},   /* GFX_CW_SCRIM — a vertical ramp, clipped by the card's corner */
  {1,0},   /* GFX_CW_BAR   — the same corner, cutting the bar's ends */
  {1,0},   /* GFX_EP_SCRIM — a vertical ramp, clipped by the thumbnail's corner */
  {1,0},   /* GFX_RING_INSET — the rect's own SDF, offset inward */
  {1,0},   /* GFX_CORNER_SCRIM — a dome, clipped by the host's own corner */
  {0,0},   /* GFX_HERO_FIT — cover is worked out in VS_COVER; no SDF */
  {1,0},   /* GFX_SKELETON — the block's own SDF; the shine is untextured */
  {0,0},   /* GFX_VEIL_PLAYER — a full-bleed vertical ramp: no SDF, no texture */
  {0,0},   /* GFX_VEIL_POOL   — its own radial distance, not the rect SDF */
  {0,0},   /* GFX_MENU_FEATHER — a horizontal ramp over a square-cornered panel */
  {0,0},   /* GFX_MENU_SCRIM   — likewise, full-bleed behind it */
  {0,0},   /* GFX_ERAIL_SCRIM  — a full-bleed vertical ramp: no SDF, no texture */
  {0,0},   /* GFX_SRC_VEIL     — two gradients in one fragment: no SDF, no texture */
  {0,0},   /* GFX_ROW_FADE     — a horizontal ramp over a square band: no SDF */
  {0,0},   /* GFX_LOGO         — the art rectangle's own edge ramp: no SDF */
  {1,0},   /* GFX_DROP         — the inflated quad's own SDF */
  {0,0},   /* GFX_SCRIM_HOLE   — its own pixel-space SDF, not the quad's */
  {1,0},   /* GFX_RING_FILL    — the rect's SDF, masked by perimeter progress */
  {1,0},   /* GFX_CARD_DEPTH   — the card's SDF, and again 2px lower for the line */
  {1,0},   /* GFX_RING_INSET_FILL — the inset band, masked by perimeter progress */
  {0,0},   /* GFX_HERO_VEIL    — the hero's ramps alone: no SDF, no texture */
  {1,0},   /* GFX_CW_CARD      — GFX_CARD's art, with the scrim and bar; cover in VS_COVER */
  {1,0}    /* GFX_SEEK_BRAND   — a pill's SDF, the ramp along x */
};

static GLuint compiles(GLenum kind, const char *src) {
  GLuint s = glCreateShader(kind);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) { char log[700]; glGetShaderInfoLog(s, 700, NULL, log); printf("gfx shader: %s\n", log); }
  return s;
}

// WHICH PRECISION THE SDF'S COORDINATE GETS, decided once and given to BOTH
// stages.
//
// It cannot be decided inside the shader. GL_FRAGMENT_PRECISION_HIGH is defined
// by the compiler only in the FRAGMENT stage, so a `#ifdef` would resolve one
// way in the vertex shader and the other in the fragment shader — and a varying
// whose precision disagrees between the two is exactly the kind of thing that
// links on one driver and fails on the next.
//
// glGetShaderPrecisionFormat answers the same question from the C side, where
// the answer can be handed to both. `precision` comes back as the number of
// mantissa bits and is 0 when the format is not supported at all.
static void uvPrecision(char *dst, size_t n) {
#ifdef __APPLE__
  // Desktop GLSL 1.20 has no precision qualifiers and every float is single
  // precision anyway, so the marker expands to nothing.
  snprintf(dst, n, "#define NV_UV_P\n");
#else
  GLint range[2] = { 0, 0 }, bits = 0;
  glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &bits);
  snprintf(dst, n, "#define NV_UV_P %s\n", bits > 0 ? "highp" : "mediump");
  printf("[gfx] SDF coordinate precision: %s (highp mantissa bits %d)\n",
         bits > 0 ? "highp" : "mediump", bits);
#endif
}

// --- COMPILED PROGRAMS, KEPT ON DISK -----------------------------------------
//
// MEASURED on the C3 (2026-09-24): compiling and linking the 44 programs took
// ~780 ms, all of it before the first frame, on every launch. The Mali-G52
// driver offers GL_OES_get_program_binary, so after the first launch the linked
// programs are read back from data_dir()/shaders.bin instead.
//
// The file is keyed on EVERYTHING that makes a binary valid: the source of every
// program, the renderer and the driver version. A firmware update changes the
// version string, and editing a shader changes the source, so either case falls
// back to compiling and rewrites the file. A binary the driver refuses anyway
// (LINK_STATUS 0 after loading) does the same — the cache can only cost one slow
// launch, never a broken one.
#define GL_PROGRAM_BINARY_LENGTH_OES 0x8741
#define SHADER_CACHE_MAGIC 0x4E565348u   /* "NVSH" */
typedef void (*ProgramBinaryFn)(GLuint, GLenum, const void *, GLint);
typedef void (*GetProgramBinaryFn)(GLuint, GLsizei, GLsizei *, GLenum *, void *);

static unsigned long long fnv(unsigned long long h, const char *s) {
  while (s && *s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
  return h;
}

// Builds each program's fragment source into `dst`, the same text both paths use.
//
// EVERY BODY IS WRAPPED so that gfx_dim_group reaches all of them without each
// one learning about it: the body's own main() is renamed and a main() of the
// wrapper's calls it, then scales the colour it wrote. A `discard` inside the
// body still ends the fragment, as it should.
static void fragSource(char *dst, size_t size, const char *uvp, int m) {
  static const char MAIN[] = "void main(){";
  const char *body = FS_BODY[m], *at = strstr(body, MAIN);
  if (!at) {
    snprintf(dst, size, "%s%s%s%s%s%s", NV_GLSL_PREFIX, uvp, FS_HEAD,
             NEEDS[m].sdf ? FS_SDF : "", NEEDS[m].cover ? FS_COVER : "", body);
    return;
  }
  snprintf(dst, size, "%s%s%s%s%s%.*svoid body(){%s"
           "void main(){ body(); gl_FragColor.rgb *= uDim; }\n",
           NV_GLSL_PREFIX, uvp, FS_HEAD,
           NEEDS[m].sdf ? FS_SDF : "", NEEDS[m].cover ? FS_COVER : "",
           (int)(at - body), body, at + sizeof MAIN - 1);
}

static void cachePath(char *dst, size_t size) {
  dst[0] = 0;
  data_path(dst, (unsigned)size, "shaders.bin");
}

// Reads every program from the file into progs[m].progress. 1 only if ALL of
// them loaded and linked; on 0 whatever was created has been deleted again.
static int programsFromCache(unsigned long long key, ProgramBinaryFn load) {
  char path[600];
  FILE *f;
  unsigned hdr[2];
  unsigned long long k = 0;
  int m, ok = 1;
  cachePath(path, sizeof path);
  if (!path[0] || !(f = fopen(path, "rb"))) return 0;
  if (fread(hdr, sizeof hdr, 1, f) != 1 || fread(&k, sizeof k, 1, f) != 1 ||
      hdr[0] != SHADER_CACHE_MAGIC || hdr[1] != GFX_NMODES || k != key) {
    fclose(f);
    return 0;
  }
  for (m = 0; m < GFX_NMODES && ok; m++) {
    unsigned fmt = 0, len = 0;
    void *bin;
    GLint linked = 0;
    if (fread(&fmt, 4, 1, f) != 1 || fread(&len, 4, 1, f) != 1 ||
        !len || len > (8u << 20) || !(bin = malloc(len))) { ok = 0; break; }
    if (fread(bin, 1, len, f) != len) { free(bin); ok = 0; break; }
    progs[m].progress = glCreateProgram();
    load(progs[m].progress, fmt, bin, (GLint)len);
    free(bin);
    glGetProgramiv(progs[m].progress, GL_LINK_STATUS, &linked);
    if (!linked) ok = 0;
  }
  fclose(f);
  if (!ok)
    for (m = 0; m < GFX_NMODES; m++)
      if (progs[m].progress) { glDeleteProgram(progs[m].progress); progs[m].progress = 0; }
  return ok;
}

// Writes the linked programs out, through a temporary and a rename so a launch
// that dies halfway never leaves a half file the next one would trust.
static void programsToCache(unsigned long long key, GetProgramBinaryFn get) {
  char path[600], tmp[610];
  FILE *f;
  unsigned hdr[2] = { SHADER_CACHE_MAGIC, GFX_NMODES };
  int m, ok = 1;
  cachePath(path, sizeof path);
  if (!path[0]) return;
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  if (!(f = fopen(tmp, "wb"))) return;
  fwrite(hdr, sizeof hdr, 1, f);
  fwrite(&key, sizeof key, 1, f);
  for (m = 0; m < GFX_NMODES && ok; m++) {
    GLint len = 0;
    GLsizei got = 0;
    GLenum fmt = 0;
    void *bin;
    glGetProgramiv(progs[m].progress, GL_PROGRAM_BINARY_LENGTH_OES, &len);
    if (len <= 0 || !(bin = malloc((size_t)len))) { ok = 0; break; }
    get(progs[m].progress, len, &got, &fmt, bin);
    if (got <= 0) { free(bin); ok = 0; break; }
    { unsigned f4 = (unsigned)fmt, l4 = (unsigned)got;
      fwrite(&f4, 4, 1, f); fwrite(&l4, 4, 1, f); fwrite(bin, 1, (size_t)got, f); }
    free(bin);
  }
  if (fclose(f) != 0) ok = 0;
  if (ok) rename(tmp, path); else remove(tmp);
}

// THE RAMP LOOKUP. One 256x2 texture on unit 1 for the life of the context, each
// channel a ramp the shaders used to evaluate per fragment, as a function of a
// 0..1 coordinate. Row 0 (v = 0.25): R GFX_HERO_FIT's horizontal ramp, G its
// vertical one, B GFX_CW_CARD's scrim, A GFX_DETAIL's vignette. Row 1 (v = 0.75):
// R GFX_VEIL_PLAYER's band, G GFX_VEIL_POOL's falloff, B GFX_SRC_VEIL's ramp,
// A GFX_HERO_FIT's corner pool.
// Past either end the texture clamps to its edge texel, which is what the
// shaders' own clamps did.
static GLuint lutTex;

// GFX_HERO_FIT's three fields, EASED (2026-12-14; they were straight pieces, and
// each joint read as a band). The same curves as GFX_HERO_FULL's, which works them
// out per fragment; here they are only ever looked up.
//   H  1 - smoothstep from the band's left edge to the clearing point, ^0.9. It
//      peaks at 1, not GFX_HERO_FULL's 0.94: the band's left edge is not the
//      screen's, and 6% of art left there showed as a vertical line.
//   V  smootherstep from NV_HERO_FIT_FADE_Y to the band's base, ^0.75: no slope at
//      either end, so neither where it starts nor where it lands shows as a line
//   Pool  by SQUARED distance (q = d^2 / 3.61) from just off the bottom-left
//      corner, in screen heights: 1 - smoothstep(0.30, 1.75, d), at 0.55
static float lutSmooth(float a, float b, float x) {
  float t = fminf(fmaxf((x - a) / (b - a), 0.0f), 1.0f);
  return t * t * (3.0f - 2.0f * t);
}
static float lutHeroH(float t) {
  float h = 1.0f - lutSmooth(0.0f, 1.0f, t);
  return h > 0.0f ? powf(h, 0.9f) : 0.0f;
}
static float lutHeroV(float v) {
  v = fminf(fmaxf(v, 0.0f), 1.0f);
  v = v * v * v * (v * (v * 6.0f - 15.0f) + 10.0f);
  return v > 0.0f ? powf(v, 0.75f) : 0.0f;
}
static float lutHeroPool(float q) {
  return (1.0f - lutSmooth(0.30f, 1.75f, sqrtf(q * 3.61f))) * 0.55f;
}
static float lutCwScrim(float u) {
  float s = 0.96f;
  #define STOP(a, w, k) s -= fminf(fmaxf((u - (a)) / (w), 0.0f), 1.0f) * (k)
  STOP(0.00f, 0.12f, 0.06f); STOP(0.12f, 0.16f, 0.16f); STOP(0.28f, 0.18f, 0.26f);
  STOP(0.46f, 0.18f, 0.26f); STOP(0.64f, 0.18f, 0.16f); STOP(0.82f, 0.18f, 0.06f);
  #undef STOP
  return s;
}
static float lutDetail(float x) {
  float a = 1.0f;
  #define STOP(s, w, k) a -= fminf(fmaxf((x - (s)) / (w), 0.0f), 1.0f) * (k)
  STOP(0.0000f, 0.0780f, 0.05f); STOP(0.0780f, 0.0936f, 0.11f);
  STOP(0.1716f, 0.1092f, 0.14f); STOP(0.2808f, 0.1248f, 0.18f);
  STOP(0.4056f, 0.1092f, 0.18f); STOP(0.5148f, 0.0936f, 0.16f);
  STOP(0.6084f, 0.0936f, 0.11f); STOP(0.7020f, 0.0780f, 0.07f);
  #undef STOP
  return a;
}
static float lutSeg(float t, const float *at, const float *g, int n) {
  int i;
  for (i = 0; i < n - 1; i++)
    if (t < at[i + 1] || i == n - 2)
      return g[i] + (g[i + 1] - g[i]) * fminf(fmaxf((t - at[i]) / (at[i + 1] - at[i]), 0.0f), 1.0f);
  return g[n - 1];
}
static float lutVeilPlayer(float t) {
  static const float at[] = { 0.00f, 0.30f, 0.58f, 0.78f, 1.00f };
  static const float g[]  = { 0.00f, 0.18f, 0.48f, 0.74f, 0.88f };
  return lutSeg(t, at, g, 5);
}
static float lutVeilPool(float d) {
  static const float at[] = { 0.00f, 0.30f, 0.56f, 0.78f, 1.00f };
  static const float g[]  = { 0.62f, 0.50f, 0.28f, 0.10f, 0.00f };
  return lutSeg(d, at, g, 5);
}
static float lutSrcVeil(float t) {
  static const float at[] = { 0.00f, 0.10f, 0.20f, 0.28f, 0.42f, 0.60f, 0.80f, 1.00f };
  static const float g[]  = { 0.00f, 0.16f, 0.46f, 0.70f, 0.86f, 0.94f, 0.975f, 0.96f };
  return lutSeg(t, at, g, 8);
}
static unsigned char lutByte(float f) {
  f = fminf(fmaxf(f, 0.0f), 1.0f);
  return (unsigned char)(f * 255.0f + 0.5f);
}
static void lutBuilds(void) {
  unsigned char px[256 * 2 * 4];
  for (int i = 0; i < 256; i++) {
    float x = (float)i / 255.0f;
    unsigned char *r0 = px + i * 4, *r1 = px + (256 + i) * 4;
    r0[0] = lutByte(lutHeroH(x));
    r0[1] = lutByte(lutHeroV(x));
    r0[2] = lutByte(lutCwScrim(x));
    r0[3] = lutByte(lutDetail(x));
    r1[0] = lutByte(lutVeilPlayer(x));
    r1[1] = lutByte(lutVeilPool(x));
    r1[2] = lutByte(lutSrcVeil(x));
    r1[3] = lutByte(lutHeroPool(x));
  }
  glGenTextures(1, &lutTex);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, lutTex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glActiveTexture(GL_TEXTURE0);
}
// Put back on unit 1 each frame: nothing in the app binds there, but a library
// sharing the context (libmpv's renderer on the Mac) is free to.
static void lutBinds(void) {
  if (!lutTex) return;
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, lutTex);
  glActiveTexture(GL_TEXTURE0);
}

int gfx_start(void) {
  char uvp[64];
  char vsrc[1200], vsrcCover[1600], vsrcDetail[1600];
  char source[8000];
  unsigned long long key = 1469598103934665603ULL;
  ProgramBinaryFn load = NULL;
  GetProgramBinaryFn get = NULL;
  int cached = 0;
  GLuint vs = 0, vsCover = 0, vsDetail = 0;
  uvPrecision(uvp, sizeof uvp);
  snprintf(vsrc, sizeof vsrc, "%s%s%s", NV_GLSL_PREFIX, uvp, VS);
  snprintf(vsrcCover, sizeof vsrcCover, "%s%s%s", NV_GLSL_PREFIX, uvp, VS_COVER);
  snprintf(vsrcDetail, sizeof vsrcDetail, "%s%s%s", NV_GLSL_PREFIX, uvp, VS_DETAIL);
  { const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    if (ext && strstr(ext, "GL_OES_get_program_binary")) {
      *(void **)&load = SDL_GL_GetProcAddress("glProgramBinaryOES");
      *(void **)&get  = SDL_GL_GetProcAddress("glGetProgramBinaryOES");
    } }
  if (load && get) {
    key = fnv(key, (const char *)glGetString(GL_RENDERER));
    key = fnv(key, (const char *)glGetString(GL_VERSION));
    key = fnv(key, vsrc);
    key = fnv(key, vsrcCover);
    key = fnv(key, vsrcDetail);
    for (int m = 0; m < GFX_NMODES; m++) {
      fragSource(source, sizeof source, uvp, m);
      key = fnv(key, source);
    }
    cached = programsFromCache(key, load);
  }
  mark(cached ? "gfx: programs from cache" : "gfx: programs compiled");
  if (!cached) {
    vs = compiles(GL_VERTEX_SHADER, vsrc);
    vsCover = compiles(GL_VERTEX_SHADER, vsrcCover);
    vsDetail = compiles(GL_VERTEX_SHADER, vsrcDetail);
  }
  for (int m = 0; m < GFX_NMODES; m++) {
    GLuint p;
    if (cached) {
      p = progs[m].progress;
    } else {
      fragSource(source, sizeof source, uvp, m);
      p = glCreateProgram();
      glAttachShader(p, m == GFX_HERO_FIT || m == GFX_CARD || m == GFX_CW_CARD ? vsCover
                        : m == GFX_DETAIL ? vsDetail : vs);
      glAttachShader(p, compiles(GL_FRAGMENT_SHADER, source));
      glBindAttribLocation(p, 0, "aPos");
      glLinkProgram(p);
      GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
      if (!ok) { char log[700]; glGetProgramInfoLog(p, 700, NULL, log);
                 printf("gfx link mode %d: %s\n", m, log); return 0; }
    }
    progs[m].progress = p;
    progs[m].rect = glGetUniformLocation(p, "uRect");
    progs[m].screen = glGetUniformLocation(p, "uScreen");
    progs[m].tex  = glGetUniformLocation(p, "uTex");
    progs[m].focus = glGetUniformLocation(p, "uFocus");
    progs[m].par  = glGetUniformLocation(p, "uPar");
    progs[m].radius = glGetUniformLocation(p, "uRadius");
    progs[m].aa     = glGetUniformLocation(p, "uAA");
    progs[m].color  = glGetUniformLocation(p, "uColor");
    progs[m].aspect  = glGetUniformLocation(p, "uAspect");
    progs[m].texAspect = glGetUniformLocation(p, "uTexAsp");
    progs[m].cell      = glGetUniformLocation(p, "uCell");
    progs[m].dim       = glGetUniformLocation(p, "uDim");
    progs[m].dimLast   = 1.0f;
    progs[m].cellLast[0] = 0.0f; progs[m].cellLast[1] = 0.0f;
    progs[m].cellLast[2] = 1.0f; progs[m].cellLast[3] = 1.0f;
    glUseProgram(p);
    glUniform2f(progs[m].screen, NV_SCREEN_W, NV_SCREEN_H);
    glUniform1i(progs[m].tex, 0);
    // THE DEFAULT HAS TO BE UPLOADED, not merely assumed. A GLSL uniform starts
    // at ZERO, so leaving uCell alone makes the shader compute uv*0 and sample
    // texel (0,0) for the whole quad — every card comes out one flat colour, in
    // silence. The cache above only skips a write it believes has already
    // happened, so seeding the cache without seeding the uniform is what makes
    // the two disagree. Caught by tests/focus_sheet.c.
    if (progs[m].cell >= 0) glUniform4f(progs[m].cell, 0.0f, 0.0f, 1.0f, 1.0f);
    if (progs[m].dim >= 0) glUniform1f(progs[m].dim, 1.0f);
    { GLint lut = glGetUniformLocation(p, "uLut");
      if (lut >= 0) glUniform1i(lut, 1); }
  }
  lutBuilds();
  if (!cached && load && get) programsToCache(key, get);
  glUseProgram(progs[GFX_CARD].progress);
  progressCurrent = GFX_CARD;

  static const GLfloat quad[] = { 0,0, 1,0, 0,1, 1,1 };
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
  glEnable(GL_BLEND);
  // SEPARATE blending for colour and alpha, and the alpha's GL_ONE is no detail.
  //
  // With GL_SRC_ALPHA on both channels, every translucent draw computes
  // dst.a = a*a + dst.a*(1-a) — that is, it PUNCTURES its own surface. A veil at
  // 40% drops the destination's alpha from 1.0 to 0.76. On the TV the compositor
  // mixes the window with what is behind it using that alpha, so the hole appears
  // as a dark smudge; in a glReadPixels capture it is invisible, because the
  // capture reads the colour and not the composition. This holds for ALL the app's
  // veils and fades, not just the video screen.
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  return 1;
}

void gfx_shutdown(void) {
  for (int m = 0; m < GFX_NMODES; m++)
    if (progs[m].progress) { glDeleteProgram(progs[m].progress); progs[m].progress = 0; }
  progressCurrent = -1;
}

// The last texture seen at bind time. The driver does ignore a rebind of the same
// name, but only after paying the entry cost of the call — and in a frame full of
// text the SAME glyph texture is drawn several times in a row.
static GLuint texCurrent = 0;

// Call it when a texture is destroyed (the name may be reused by glGenTextures)
// or when somebody has called glBindTexture outside gfx_rect (an art upload, a
// glyph raster) — in both cases the cache would be lying.
// tex = 0 means "forget everything": that is what the uploads use.
void gfx_tex_forget(GLuint tex) {
  if (tex == 0 || texCurrent == tex) texCurrent = 0;
  if (tex) heroCacheForgets(tex);
}

int    gfx_n_rect = 0, gfx_n_progress = 0, gfx_n_bind = 0, gfx_n_others = 0;
double gfx_ms_rect = 0.0, gfx_ms_others = 0.0;
// FILL SUBMITTED this frame, in full screens (1920x1080 = 1.0).
// On this Mali the cost is per fragment, not per call: the note at the top of this
// file says TWO full-screen layers dropped the frame rate to ~40fps. Without
// counting the area, "how many full layers does this screen have" is a guess —
// with the counter it is a measurement per frame.
double gfx_fill = 0.0;
int    gfx_n_full = 0;   // draws covering >= 50% of the screen
static double gfxFreqMs = 0.0;
// FILL BY MODE, in DEVICE pixels, for NUVIO_FILL=1. gfx_fill above counts layout
// area, which is blind to two things that decide the bill at 4K: the buffer's
// real size, and the off-screen passes (the blur's chain draws "full-screen"
// rects into targets a fraction of the screen's size). Scaling each draw by the
// viewport it actually lands in counts both. Off by default: it reads the
// viewport back on every draw.
static int    fillOn = -1;
static double fillPx[GFX_NMODES], fillOffPx;
static long   fillN[GFX_NMODES], fillFrames;
// WHERE THE SKELETONS' LIGHT IS THIS FRAME, in screen pixels: the centre of the
// band. Advanced once per frame by gfx_new_frame, read by every gfx_skeleton.
static float skelSweep = 0.0f;

void gfx_new_frame(unsigned now) {
  // The band's centre crosses from just off the left edge to just off the right over
  // NV_SKEL_SHINE_SWEEP_MS, then PARKS there for the rest of the period. The travel
  // is exactly the screen plus one band, so the highlight is at precisely zero as it
  // enters and as it leaves — no light appears or vanishes at a screen edge.
  float p = (float)(now % NV_SKEL_SHINE_MS) / (float)NV_SKEL_SHINE_SWEEP_MS;
  if (p > 1.0f) p = 1.0f;
  skelSweep = -NV_SKEL_SHINE_W * 0.5f + p * (NV_SCREEN_W + NV_SKEL_SHINE_W);
  gfx_n_rect = gfx_n_progress = gfx_n_bind = gfx_n_others = 0;
  gfx_ms_rect = gfx_ms_others = 0.0;
  gfx_fill = 0.0; gfx_n_full = 0;
  gfx_dim_group = 1.0f; gfx_content_dim = 1.0f;
  if (fillOn > 0) fillFrames++;
  lutBinds();
  heroCacheBuilds();
}

void gfx_fill_report(void) {
  static const char *NAME[GFX_NMODES] = {
    "card", "shadow", "color", "hero", "veil", "text", "background", "veil_top", "snap", "play", "blur", "detail",
    "hero_full", "ring", "eye", "sources", "brand", "veil_bottom", "social", "avatar",
    "portrait", "disk", "backdrop", "profile_bg", "ring_css", "cw_scrim", "cw_bar",
    "ep_scrim", "ring_inset", "corner_scrim", "hero_fit", "skeleton", "veil_player",
    "veil_pool", "menu_feather", "menu_scrim", "erail_scrim", "src_veil", "row_fade",
    "logo", "drop", "scrim_hole", "ring_fill", "card_depth", "ring_inset_fill",
    "hero_veil", "cw_card" };
  double screen = (double)screenW * screenH, total = 0;
  int order[GFX_NMODES], i, j;
  char line[1024];
  size_t at = 0;
  if (fillOn < 0) fillOn = getenv("NUVIO_FILL") ? atoi(getenv("NUVIO_FILL")) : 0;
  if (fillOn <= 0 || fillFrames <= 0 || screen <= 0) return;
  for (i = 0; i < GFX_NMODES; i++) { order[i] = i; total += fillPx[i]; }
  for (i = 0; i < GFX_NMODES; i++)
    for (j = i + 1; j < GFX_NMODES; j++)
      if (fillPx[order[j]] > fillPx[order[i]]) { int t = order[i]; order[i] = order[j]; order[j] = t; }
  at += snprintf(line + at, sizeof line - at, "[fill] %dx%d per frame %.2f screens (off-screen %.2f):",
                 screenW, screenH, total / fillFrames / screen, fillOffPx / fillFrames / screen);
  for (i = 0; i < GFX_NMODES && at < sizeof line - 48; i++) {
    double s = fillPx[order[i]] / fillFrames / screen;
    if (s < 0.02) break;
    at += snprintf(line + at, sizeof line - at, " %s=%.2f/%ld", NAME[order[i]], s,
                   fillN[order[i]] / fillFrames);
  }
  printf("%s\n", line);
  memset(fillPx, 0, sizeof fillPx); memset(fillN, 0, sizeof fillN);
  fillOffPx = 0; fillFrames = 0;
}
// A clock for the GL points that are NOT gfx_rect: the clip, the snapshot's FBO
// and the blur's three passes. On a tiled GPU, changing render target mid-frame
// forces a tile flush — and that is the natural suspect for the CPU cost left
// inside app_draw once gfx_rect and text have been discounted.
#define GFX_OUTRO_START() \
  if (gfxFreqMs == 0.0) gfxFreqMs = 1000.0 / (double)SDL_GetPerformanceFrequency(); \
  Uint64 tO_ = SDL_GetPerformanceCounter()
#define GFX_OUTRO_END() do { \
  gfx_ms_others += (double)(SDL_GetPerformanceCounter() - tO_) * gfxFreqMs; \
  gfx_n_others++; } while (0)

// THE EDGE'S ANTIALIASING, IN PIXELS AND NOT IN A FRACTION OF THE ELEMENT.
//
// The SDF is normalised by the rect's HEIGHT, so the `smoothstep(0.006,-0.006,d)`
// that used to be written into every mask meant a ramp of 0.012 x height: a
// quarter of a pixel on a 20px chip and SIX pixels on a 500px card. The card is
// where it showed — the poster's 4px focus border is drawn as the gap between two
// of these masks, so with 6px of ramp on each of them the border had no hard edge
// anywhere and read as a grey smear rather than a white line. That is the "the
// focus border looks fuzzy", and it was never about the border's own drawing.
//
// 1.25 device pixels of TOTAL ramp, so an axis-aligned edge lights about one
// partial pixel and a curve still resolves smoothly. `screenH` is the letterboxed
// viewport in device pixels, which is what turns a layout height into the real
// one (2 on a 4K panel, 1 at 1080p, 1.4167 on this Mac's retina window).
static float edgeAA(float h) {
  if (h <= 0.0f) return 0.006f;
  float scale = screenH > 0 ? (float)screenH / NV_SCREEN_H : 1.0f;
  float dev = h * scale;
  if (dev < 1.0f) dev = 1.0f;
  float aa = 0.625f / dev;
  // A floor for mediump: below ~0.0008 the ramp gets close to the precision the
  // varying itself carries, and the edge starts to dither instead of ramping.
  if (aa < 0.0008f) aa = 0.0008f;
  return aa;
}

void gfx_rect(GfxRect r, GLuint tex, GfxMode mode, float focus,
              float parx, float pary, float radius,
              float cr, float cg, float cb, float ca) {
  if ((int)mode < 0 || (int)mode >= GFX_NMODES) return;
  // MEASURING ONLY: NUVIO_SKIP_MODE=n drops every draw in mode n (99 drops them
  // all), so a mode's real GPU cost is the frame time it gives back. Read with
  // the frame rate uncapped (NUVIO_VSYNC=0, main.c), or the cap hides it.
  { static int skip = -2;
    if (skip == -2) skip = getenv("NUVIO_SKIP_MODE") ? atoi(getenv("NUVIO_SKIP_MODE")) : -1;
    if ((int)mode == skip || skip == 99) return; }
  if (gfxFreqMs == 0.0) gfxFreqMs = 1000.0 / (double)SDL_GetPerformanceFrequency();
  (void)gfxFreqMs;
#ifdef NV_PERF_FINE
  Uint64 t0 = SDL_GetPerformanceCounter();
#endif
  gfx_n_rect++;
  { float area = (r.w * r.h) / (NV_SCREEN_W * NV_SCREEN_H);
    gfx_fill += area;
    if (area >= 0.5f) gfx_n_full++;
    if (fillOn < 0) fillOn = getenv("NUVIO_FILL") ? atoi(getenv("NUVIO_FILL")) : 0;
    if (fillOn > 0) {
      GLint vp[4], fb = 0;
      glGetIntegerv(GL_VIEWPORT, vp);
      glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
      double px = (double)area * vp[2] * vp[3];
      fillPx[mode] += px; fillN[mode]++;
      if (fb != 0) fillOffPx += px;
      if (fillOn > 1 && fillFrames == 60 && area > 0.002f && mode != GFX_TEXT)
        printf("[fill] mode=%d %.0f,%.0f %.0fx%.0f r=%.3f rgba=%.3f,%.3f,%.3f,%.3f\n",
               (int)mode, r.x, r.y, r.w, r.h, radius, cr, cg, cb, ca);
    } }
  Program *P = &progs[mode];
  if (progressCurrent != (int)mode) { glUseProgram(P->progress); progressCurrent = (int)mode; gfx_n_progress++; }
  // A uniform the mode's shader does not declare comes back as -1 from the link;
  // passing -1 to glUniform is a valid no-op but still pays the GL call's
  // traversal. In a typical home frame there are hundreds of gfx_rect calls, most
  // in modes that use no focus/parallax/texAsp, so the cheap test here saves the
  // expensive call.
  glUniform4f(P->rect, r.x, r.y, r.w, r.h);
  if (P->focus >= 0)   glUniform1f(P->focus, focus);
  if (P->par >= 0)    glUniform2f(P->par, parx, pary);
  if (P->radius >= 0)   glUniform1f(P->radius, radius);
  if (P->aa >= 0)       glUniform1f(P->aa, edgeAA(r.h));
  if (P->aspect >= 0)    glUniform1f(P->aspect, r.h > 0 ? r.w / r.h : 1.0f);
  if (P->texAspect >= 0) glUniform1f(P->texAspect, gfx_tex_aspect_current);
  if (P->cell >= 0) {
    Program *W = &progs[mode];
    if (W->cellLast[0] != gfx_tex_cell_current.x || W->cellLast[1] != gfx_tex_cell_current.y ||
        W->cellLast[2] != gfx_tex_cell_current.w || W->cellLast[3] != gfx_tex_cell_current.h) {
      glUniform4f(P->cell, gfx_tex_cell_current.x, gfx_tex_cell_current.y,
                           gfx_tex_cell_current.w, gfx_tex_cell_current.h);
      W->cellLast[0] = gfx_tex_cell_current.x; W->cellLast[1] = gfx_tex_cell_current.y;
      W->cellLast[2] = gfx_tex_cell_current.w; W->cellLast[3] = gfx_tex_cell_current.h;
    }
  }
  if (P->color >= 0)    glUniform4f(P->color, cr, cg, cb, ca * gfx_opacity_group);
  if (P->dim >= 0 && P->dimLast != gfx_dim_group) {
    glUniform1f(P->dim, gfx_dim_group);
    P->dimLast = gfx_dim_group;
  }
  if (tex && tex != texCurrent) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    texCurrent = tex;
    gfx_n_bind++;
  }
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
#ifdef NV_PERF_FINE
  gfx_ms_rect += (double)(SDL_GetPerformanceCounter() - t0) * gfxFreqMs;
#endif
}

// A LOADING PLACEHOLDER WITH THE SHINE. See gfx.h, and NV_SKEL_SHINE_W for why the
// sweep is in screen space rather than per block.
//
// All this does is put the band — whose screen position gfx_new_frame already
// worked out — into THIS quad's own coordinates. That conversion is the whole trick:
// one light in screen space, expressed in the local x of every block it crosses, so
// a 360px picker and a 600px card catch the same pass at the same moment.
void gfx_skeleton(GfxRect r, float radius,
                  float cr, float cg, float cb, float ca) {
  float half = NV_SKEL_SHINE_W * 0.5f;
  if (r.w <= 0.0f || r.h <= 0.0f) return;
  gfx_rect(r, 0, GFX_SKELETON, 0.0f,
           (skelSweep - r.x) / r.w,   /* the band's centre, in the quad's x */
           half / r.w,                /* its half-width, likewise */
           radius, cr, cg, cb, ca);
}

void gfx_drop_shadow(GfxRect plate, float radiusPx, float blur, float dropY,
                     float alpha) {
  GfxRect q = { plate.x - blur, plate.y + dropY - blur,
                plate.w + blur * 2.0f, plate.h + blur * 2.0f };
  // The quad's corner is the plate's grown by the band, so the SDF's level sets
  // run parallel to the plate's outline all the way out. Normalised to HEIGHT.
  float r = (radiusPx + blur) / q.h;
  if (q.h <= 0.0f || blur <= 0.0f) return;
  if (r > 0.5f) r = 0.5f;
  gfx_rect(q, 0, GFX_DROP, 0, blur / q.h, 0, r, 0, 0, 0, alpha);
}

void gfx_glow(GfxRect plate, float radiusPx, float blur,
              float cr, float cg, float cb, float alpha) {
  GfxRect q = { plate.x - blur, plate.y - blur,
                plate.w + blur * 2.0f, plate.h + blur * 2.0f };
  float r = (radiusPx + blur) / q.h;
  if (q.h <= 0.0f || blur <= 0.0f || alpha <= 0.002f) return;
  if (r > 0.5f) r = 0.5f;
  gfx_rect(q, 0, GFX_DROP, 0, blur / q.h, 0, r, cr, cg, cb, alpha);
}

void gfx_scrim_hole(GfxRect hole, float radiusPx, float featherPx, float alpha) {
  GfxRect screen = { 0.0f, 0.0f, NV_SCREEN_W, NV_SCREEN_H };
  GfxRect cell = gfx_tex_cell_current;
  if (alpha <= 0.002f) return;
  gfx_tex_cell_current = hole;
  gfx_rect(screen, 0, GFX_SCRIM_HOLE, featherPx, NV_SCREEN_W, NV_SCREEN_H, radiusPx,
           0, 0, 0, alpha);
  gfx_tex_cell_current = cell;
}

// A SQUARE RECT OVER THE WHOLE SCREEN has no edge to antialias, so it skips the
// SDF (radius -1, see GFX_COLOR). The veils behind the menu, the hold menu and
// the player are this: at 3840x2160 a full-screen fill through the SDF and its
// discard cost ~6 ms on the Bravia, which is most of the frame for a flat colour.
// Only the whole screen qualifies: a smaller square rect keeps its ramp, which is
// what stops a sliding plate's edge stepping a pixel at a time.
void gfx_color(GfxRect r, float radius, float cr, float cg, float cb, float ca) {
  if (radius <= 0.0f && r.x <= 0.0f && r.y <= 0.0f &&
      r.x + r.w >= NV_SCREEN_W && r.y + r.h >= NV_SCREEN_H)
    radius = -1.0f;
  gfx_rect(r, 0, GFX_COLOR, 0, 0, 0, radius, cr, cg, cb, ca);
}
void gfx_seek_brand(GfxRect r, float radius, float span, float ca) {
  gfx_rect(r, 0, GFX_SEEK_BRAND, 0, span, 0, radius, 1, 1, 1, ca);
}
float gfx_seek_brand_span(float fill, float rail) {
  float s = rail > 0.0f ? fill / (rail * 0.5f) : 1.0f;
  return s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s;
}
// GFX_SEEK_BRAND's stops: #66D9F5 at 0, #5078F5 at 0.40, #7B4FE8 at 1.
static const float SEEK_BRAND_RGB[3][3] = {
  { 0.400f, 0.851f, 0.961f }, { 0.314f, 0.471f, 0.961f },
  { 0.482f, 0.310f, 0.910f },
};
void gfx_seek_brand_at(float t, float *r, float *g, float *b) {
  float x = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
  int i = x < 0.40f ? 0 : 1;
  float f = i == 0 ? x / 0.40f : (x - 0.40f) / 0.60f;
  const float *a = SEEK_BRAND_RGB[i], *c = SEEK_BRAND_RGB[i + 1];
  *r = a[0] + (c[0] - a[0]) * f; *g = a[1] + (c[1] - a[1]) * f; *b = a[2] + (c[2] - a[2]) * f;
}
// TWO FLAT LAYERS OF ONE SHAPE as one draw: (r1,g1,b1) at a1, then (r2,g2,b2) at
// a2 over it. Straight-alpha compositing of two layers is itself one layer:
//   A = 1 - (1 - a1)(1 - a2),  C = (C1 a1 (1 - a2) + C2 a2) / A
// which is exact for the colour and for the alpha the compositor reads over
// video; only the antialiased rim can differ, by a hair. Half the fill of drawing
// both — the sources sheet's rows were 0.6 of a screen this way at 4K.
void gfx_color_over(GfxRect r, float radius, float r1, float g1, float b1, float a1,
                    float r2, float g2, float b2, float a2) {
  float A = 1.0f - (1.0f - a1) * (1.0f - a2);
  float w1 = a1 * (1.0f - a2);
  if (A <= 0.0005f) return;
  gfx_color(r, radius, (r1 * w1 + r2 * a2) / A, (g1 * w1 + g2 * a2) / A,
            (b1 * w1 + b2 * a2) / A, A);
}

// A transparent hole for the device's video plane to show through.
//
// It has to be done with blending OFF. With blending on, writing alpha 0 merely
// mixes with what is already in the destination and the final alpha stays 1 — the
// surface remains opaque and the video stays invisible, with no error at all. And
// the alpha here is the window's composition channel, so this only has any effect
// with SDL_GL_ALPHA_SIZE 8 requested before the window is created.
void gfx_card_depth(GfxRect card, float radius, float edge, float sheen, float offsetPx) {
  gfx_card_depth_a(card, radius, edge, sheen, offsetPx, 1.0f);
}

void gfx_card_depth_a(GfxRect card, float radius, float edge, float sheen, float offsetPx,
                      float a) {
  if (card.h <= 0.0f || a <= 0.002f || (edge <= 0.001f && sheen <= 0.001f)) return;
  gfx_rect(card, 0, GFX_CARD_DEPTH, 0, card.h, offsetPx, radius, edge, sheen, 0, a);
}

void gfx_card_depth_cw(GfxRect card, float radius, float edge, float sheen, float offsetPx) {
  if (card.h <= 0.0f || (edge <= 0.001f && sheen <= 0.001f)) return;
  gfx_rect(card, 0, GFX_CARD_DEPTH, 1.0f, card.h, offsetPx, radius, edge, sheen, 0, 1.0f);
}

// THE PAGE UNDER A DIM. The background is never drawn — it is main.c's clear —
// so no dim reaches it; this clears again in the dimmed colour. Only before the
// first draw of the frame, which on a tiled GPU makes it free.
void gfx_clear_dimmed(void) {
  if (gfx_dim_group >= 0.999f) return;
  glClearColor(NV_COLOR_BACKGROUND_R * gfx_dim_group, NV_COLOR_BACKGROUND_G * gfx_dim_group,
               NV_COLOR_BACKGROUND_B * gfx_dim_group, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
}

// A HOLE UNDER A DIM still has to take the video down with it, as the veil it
// replaces did: black at (1 - dim) over the hole leaves the surface that much
// opaque, and the compositor darkens the plane by exactly that.
static void holeDims(GfxRect r, float radius) {
  if (gfx_dim_group < 0.999f) gfx_color(r, radius, 0, 0, 0, 1.0f - gfx_dim_group);
}

void gfx_hole(GfxRect r) {
  // The whole screen, as the player's is, skips the SDF like gfx_color's veils:
  // through it, this one transparent rect cost 8 ms a frame at 4K on the Bravia.
  float radius = r.x <= 0.0f && r.y <= 0.0f && r.x + r.w >= NV_SCREEN_W &&
                 r.y + r.h >= NV_SCREEN_H ? -1.0f : 0.0f;
  glDisable(GL_BLEND);
  gfx_rect(r, 0, GFX_COLOR, 0, 0, 0, radius, 0, 0, 0, 0);
  glEnable(GL_BLEND);
  holeDims(r, 0.0f);
}

void gfx_hole_round(GfxRect r, float radius) {
  glBlendFuncSeparate(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
  gfx_color(r, radius, 0, 0, 0, 1);
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  holeDims(r, radius);
}

void gfx_texture(GfxRect r, GLuint tex) {
  gfx_rect(r, tex, GFX_CARD, 0, 0, 0, 0.0f, 0, 0, 0, 1);
}


int gfx_snap_start(int w, int h) {
  snapW = w; snapH = h;
  glGenTextures(1, &snapTex);
  glBindTexture(GL_TEXTURE_2D, snapTex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  gfx_tex_forget(0);  // the bind above went around gfx_rect
  glGenFramebuffers(1, &snapFbo);
  glBindFramebuffer(GL_FRAMEBUFFER, snapFbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, snapTex, 0);
  GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (st != GL_FRAMEBUFFER_COMPLETE) {
    printf("snapshot unavailable (fbo 0x%x) — carrying on without it\n", st);
    glDeleteFramebuffers(1, &snapFbo); glDeleteTextures(1, &snapTex);
    snapFbo = snapTex = 0;
    return 0;
  }
  return 1;
}

// What the screen's dim was when the snapshot began: the snapshot is drawn back
// inside the same dim, so it has to be taken without it or it dims twice.
static float snapDim = 1.0f;

void gfx_snap_begin(void) {
  if (!snapFbo) return;
  snapDim = gfx_dim_group; gfx_dim_group = 1.0f;
  GFX_OUTRO_START();
  glBindFramebuffer(GL_FRAMEBUFFER, snapFbo);
  // uScreen stays in full-screen coordinates: the smaller viewport does the
  // reduction by itself, and no layout code needs to know an FBO exists.
  glViewport(0, 0, snapW, snapH);
  GFX_OUTRO_END();
}

void gfx_snap_finish(void) {
  if (!snapFbo) return;
  GFX_OUTRO_START();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  viewportTarget();
  GFX_OUTRO_END();
  gfx_dim_group = snapDim;
}

void gfx_snap_draw(void) {
  if (!snapTex) return;
  GfxRect r = { 0, 0, NV_SCREEN_W, NV_SCREEN_H };
  gfx_tex_aspect_current = 0.0f;
  gfx_rect(r, snapTex, GFX_SNAP, 0, 0.0f, 1.0f, 0.0f, 0, 0, 0, 1.0f);
}

void gfx_snap_shutdown(void) {
  if (snapFbo) glDeleteFramebuffers(1, &snapFbo);
  if (snapTex) glDeleteTextures(1, &snapTex);
  snapFbo = snapTex = 0;
}

// --- icones ------------------------------------------------------------------
static char dirIcons[512];

void gfx_icons_dir(const char *dirArt) {
  snprintf(dirIcons, sizeof dirIcons, "%s/icons", dirArt ? dirArt : ".");
}

// An ABSOLUTE path: the app's working directory is not the art folder, and with
// a relative path IMG_Load fails silently and the icon disappears with no error.
// The same trap already documented in extras_path_brand.
const char *gfx_icon_path(const char *name) {
  static char cam[600];
  cam[0] = 0;
  if (name && name[0] && dirIcons[0])
    snprintf(cam, sizeof cam, "%s/%s.png", dirIcons, name);
  return cam;
}

void gfx_icon_at(GfxRect r, const char *name, float wRequest,
                 float cr, float cg, float cb, float ca) {
  char cam[600];
  GLuint t;
  if (!name || !name[0] || !dirIcons[0]) return;
  snprintf(cam, sizeof cam, "%s/%s.png", dirIcons, name);
  // Ask by drawing width EXACTLY, not tex_get_width's width-plus-headroom: an icon
  // is drawn at one fixed size and never scales, so any headroom is a texture the
  // GPU has to minify — and the mipmap filter snaps to the half-resolution level
  // once that minification passes 1.414x. The rail's wordmark sat at 1.4147 and was
  // being drawn from an 80px copy of a 221px file. See tex_get_exact.
  //
  // `wRequest` is the size to DECODE at, which is r.w for everything that does not
  // move and the RESTING size for anything that does. See the header.
  t = tex_get_exact(cam, wRequest > 0.0f ? wRequest : r.w);
  if (!t) return;
  gfx_tex_aspect_current = 0.0f;   // the file is already square
  gfx_rect(r, t, GFX_BRAND, 0, 0, 0, 0.0f, cr, cg, cb, ca);
}

void gfx_logo(GfxRect r, GLuint tex, int brand, float cr, float cg, float cb, float ca) {
  gfx_logo_fill(r, tex, brand, 1.0f, cr, cg, cb, ca);
}

void gfx_logo_fill(GfxRect r, GLuint tex, int brand, float fill,
                   float cr, float cg, float cb, float ca) {
  // Two pixels of margin: the one-pixel ramp needs the pixel OUTSIDE the art's
  // edge to exist as a fragment, and the second covers rounding at the far side.
  const float m = 2.0f;
  float scale = screenH > 0 ? (float)screenH / NV_SCREEN_H : 1.0f;
  GfxRect q = { r.x - m, r.y - m, r.w + 2 * m, r.h + 2 * m };
  if (!tex || r.w <= 0.0f || r.h <= 0.0f) return;
  gfx_tex_cell_current = (GfxRect){ -m / r.w, -m / r.h, q.w / r.w, q.h / r.h };
  if (fill <= 0.0f) return;
  gfx_rect(q, tex, GFX_LOGO, brand ? 1.0f : 0.0f, q.w * scale, q.h * scale,
           fill > 1.0f ? 1.0f : fill, cr, cg, cb, ca);
  gfx_tex_cell_current = (GfxRect){ 0.0f, 0.0f, 1.0f, 1.0f };
}

void gfx_icon(GfxRect r, const char *name, float cr, float cg, float cb, float ca) {
  gfx_icon_at(r, name, r.w, cr, cg, cb, ca);
}

void gfx_crop(float x, float y, float w, float h) {
  GFX_OUTRO_START();
  if (w <= 0.0f || h <= 0.0f) { glEnable(GL_SCISSOR_TEST); glScissor(0, 0, 0, 0);
                                GFX_OUTRO_END(); return; }
  // Two conversions happen here, and nowhere else in the app:
  //
  // 1. glScissor counts from the BOTTOM-left corner; everything else works with y
  //    growing downwards.
  // 2. glScissor speaks in BUFFER PIXELS, not layout coordinates. On a retina
  //    screen the buffer is twice the size, and without the scaling the clip
  //    covered a quarter of the requested area — the side menu lost its first two
  //    items and the labels came out cut mid-word.
  float ex = (float)screenW / NV_SCREEN_W, ey = (float)screenH / NV_SCREEN_H;
  // 3. the letterbox moves the origin: the bars are outside the box and the
  //    crop has to be measured from its corner, not the window's.
  int yy = (int)((NV_SCREEN_H - (y + h)) * ey) + screenY;
  glEnable(GL_SCISSOR_TEST);
  glScissor((int)(x * ex) + screenX, yy, (int)(w * ex), (int)(h * ey));
  GFX_OUTRO_END();
}
void gfx_no_crop(void) { glDisable(GL_SCISSOR_TEST); }

// The colour target and the FBO that writes into it, together: every render
// target in this file is the same pair, and the blur's four and the backdrop's
// two used to be two copies of it.
static int createsTargetIn(GLuint *tex, GLuint *fbo, int w, int h) {
  glGenTextures(1, tex);
  glBindTexture(GL_TEXTURE_2D, *tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  gfx_tex_forget(0);  // the bind above went around gfx_rect
  glGenFramebuffers(1, fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
  GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  return st == GL_FRAMEBUFFER_COMPLETE;
}

static int createsTarget(int i, int w, int h) {
  return createsTargetIn(&borderTex[i], &borderFbo[i], w, h);
}

int gfx_blur_start(int w, int h) {
  borderW = w; borderH = h;
  // 0/1 = the detail's pair (the gaussian's ping-pong), 2/3 = the home's pair
  if (!createsTarget(0, w, h) || !createsTarget(1, w, h) ||
      !createsTarget(2, w, h) || !createsTarget(3, w, h) ||
      !createsTarget(4, w * 2, h * 2)) {
    gfx_blur_shutdown();
    printf("blur unavailable: carrying on without it\n");
    return 0;
  }
  return 1;
}

// Draws the art into the target and runs the gaussian over it twice. It only runs
// when the art changes — the result stays in the texture.
void gfx_blur_generate(int via, unsigned int tex, float texAspect) {
  int a0 = via ? 2 : 0, a1 = via ? 3 : 1;
  if (!borderFbo[a0] || !tex) return;
  GfxRect full = { 0, 0, NV_SCREEN_W, NV_SCREEN_H };
  // The blurred art is KEPT across frames: a dim baked into it would stay.
  float dim = gfx_dim_group;
  gfx_dim_group = 1.0f;
  GFX_OUTRO_START();
  glDisable(GL_BLEND);
  glViewport(0, 0, borderW, borderH);

  // THE DESCENT, as the glass's (see "THE DOWNSCALE IS MOST OF THE BLUR" below):
  // the art is a 1920 hero, and drawn straight into the 480 target GL_LINEAR read
  // four of every sixteen pixels — point-sampling, which survived the gaussian as
  // a crunchy, rasterized pause screen. Two halvings, 1920 -> 960 -> 480, each a
  // footprint four taps really do cover.
  glViewport(0, 0, borderW * 2, borderH * 2);
  glBindFramebuffer(GL_FRAMEBUFFER, borderFbo[4]);
  gfx_tex_aspect_current = texAspect;
  gfx_rect(full, tex, GFX_SNAP, 0, 0, 0, 0.0f, 0, 0, 0, 1.0f);
  gfx_tex_aspect_current = 0.0f;
  glViewport(0, 0, borderW, borderH);
  glBindFramebuffer(GL_FRAMEBUFFER, borderFbo[a0]);
  // pary = 1: every draw here turns the picture over once, and the gaussian's
  // passes come in pairs, so before this step the count was odd only by the art's
  // own draw, which is what gfx_blur_draw expects. This copy adds one; the flip
  // takes it back out.
  gfx_rect(full, borderTex[4], GFX_SNAP, 0, 0.0f, 1.0f, 0.0f, 0, 0, 0, 1.0f);

  // The step is larger than one texel: with a one-texel step the blur barely
  // covers 4px of the target, which stretched 4x still leaves the image's
  // structure visible. ONE pass, not the glass's three: the pause screen sits
  // over the paused frame itself, and at three it smeared into a wash.
  float px = NV_PAUSE_BLUR_STEP / (float)borderW, py = NV_PAUSE_BLUR_STEP / (float)borderH;
  for (int i = 0; i < NV_PAUSE_BLUR_PASSES; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, borderFbo[a1]);
    gfx_rect(full, borderTex[a0], GFX_BLUR, 0, px, 0.0f, 0.0f, 0, 0, 0, 1.0f);
    glBindFramebuffer(GL_FRAMEBUFFER, borderFbo[a0]);
    gfx_rect(full, borderTex[a1], GFX_BLUR, 0, 0.0f, py, 0.0f, 0, 0, 0, 1.0f);
  }

  glEnable(GL_BLEND);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  viewportTarget();
  GFX_OUTRO_END();
  gfx_dim_group = dim;
}

void gfx_blur_draw(int via, GfxRect r, float alpha) {
  int a0 = via ? 2 : 0;
  if (!borderTex[a0]) return;
  gfx_tex_aspect_current = 0.0f;
  gfx_rect(r, borderTex[a0], GFX_BACKGROUND, 0, 0, 0, 0.0f, 0, 0, 0, alpha);
}

void gfx_blur_shutdown(void) {
  for (int i = 0; i < 5; i++) {
    if (borderFbo[i]) { glDeleteFramebuffers(1, &borderFbo[i]); borderFbo[i] = 0; }
    if (borderTex[i]) { glDeleteTextures(1, &borderTex[i]); borderTex[i] = 0; }
  }
}

// --- backdrop ----------------------------------------------------------------
//
// The glass under the side menu. The pipeline is the blur's, with ONE difference
// that changes everything: the source is not a texture the caller owns, it is the
// FRAME BUFFER — whatever app_draw has already put on the screen this frame.
//
// THE DOWNSCALE IS MOST OF THE BLUR, and it has to be done in HALVING STEPS.
//
// GL_LINEAR reads exactly four texels. Asked to minify 6x in one draw it does not
// average the 36 source pixels it covers — it picks four of them and interpolates,
// which is point-sampling on a grid. That is an alias, not a blur, and it showed
// as a crosshatch of thin bright streaks over the whole panel, crawling sideways
// whenever the row behind the bar scrolled. The one-shot 64x256 target this
// started as had exactly that defect.
//
// So the strip walks down a chain, each level half the last, where four taps
// really do cover the footprint. The last two levels are the same size: they are
// the separable gaussian's ping-pong pair. Levels 0..GL_FINAL are the descent,
// GL_FINAL is where the blur lands and where the draw reads from.
// The top level is 3x the last, not 4x, and that is sized off THE DEVICE: the TV
// grabs 392x1080, so 192x528 is a clean 2.04x first step — the most four taps can
// average — while costing 44% less fill than the 256x704 it started at. The Mac
// preview grabs at retina and takes a 2.9x first step instead, which is the one
// place the two differ and the softer of the two errors to make.
//
// TWO PANES OF IT. The rail's strip, pinned to the screen's left edge, and the
// hold menu's, which sits wherever the held card puts it. They are the same
// pipeline over different regions, so each is one Glass: its own targets, its
// own clock, and the region of the screen its last grab came from.
#define GL_LEVELS  4
#define GL_FINAL   (GL_LEVELS - 2)
typedef struct {
  int lw[GL_LEVELS], lh[GL_LEVELS];   // the chain's sizes, from the final one
  GLuint grab, fbo[GL_LEVELS], tex[GL_LEVELS];
  float w, h;                          // the largest region it is grabbed at
  GfxRect src;                         // where the last grab came from
  int gw, gh;                          // the grab, in buffer pixels
  unsigned when;
  int has;
  float gain;                          // 1 / gfx_content_dim at the last grab
} Glass;
static Glass glassRail, glassPanel;

static void glassShutdown(Glass *g) {
  for (int i = 0; i < GL_LEVELS; i++) {
    if (g->fbo[i]) { glDeleteFramebuffers(1, &g->fbo[i]); g->fbo[i] = 0; }
    if (g->tex[i]) { glDeleteTextures(1, &g->tex[i]); g->tex[i] = 0; }
  }
  if (g->grab) { glDeleteTextures(1, &g->grab); g->grab = 0; }
  g->gw = g->gh = 0; g->has = 0;
}

// `fw`/`fh` is the size the blur lands at; the descent above it is 1.5x and 3x.
static int glassStart(Glass *g, float w, float h, int fw, int fh) {
  int i;
  g->w = w; g->h = h;
  g->gw = g->gh = 0; g->has = 0; g->when = 0;
  g->lw[0] = fw * 3;      g->lh[0] = fh * 3;
  g->lw[1] = fw + fw / 2; g->lh[1] = fh + fh / 2;
  g->lw[2] = g->lw[3] = fw;
  g->lh[2] = g->lh[3] = fh;
  for (i = 0; i < GL_LEVELS; i++) {
    if (createsTargetIn(&g->tex[i], &g->fbo[i], g->lw[i], g->lh[i])) continue;
    glassShutdown(g);
    printf("backdrop unavailable: carrying on without the glass\n");
    return 0;
  }
  glGenTextures(1, &g->grab);
  return 1;
}

// Grabs the region and runs the gaussian over it. It is the whole cost of the
// glass, and the reason glassGrab rations it by the clock.
static void glassGenerates(Glass *g, GfxRect src) {
  float ex = (float)screenW / NV_SCREEN_W, ey = (float)screenH / NV_SCREEN_H;
  float dim = gfx_dim_group;
  int gw = (int)(src.w * ex), gh = (int)(src.h * ey);
  // glCopyTexImage2D reads from the BOTTOM-left corner, and the letterbox moves
  // the origin — the same two conversions gfx_crop documents.
  int gx = (int)(src.x * ex) + screenX;
  int gy = (int)((NV_SCREEN_H - (src.y + src.h)) * ey) + screenY;
  GfxRect full = { 0, 0, NV_SCREEN_W, NV_SCREEN_H };
  float px, py;
  int i;
  if (gw < 1 || gh < 1) return;

  // The passes run undimmed whatever the screen is doing; the picture they take
  // may already be dimmed (gfx_content_dim), which gain undoes when it is drawn.
  g->gain = gfx_content_dim > 0.05f ? 1.0f / gfx_content_dim : 1.0f;
  gfx_dim_group = 1.0f;
  GFX_OUTRO_START();
  glBindTexture(GL_TEXTURE_2D, g->grab);
  if (gw != g->gw || gh != g->gh) {
    // The first grab, and any window resize: glCopyTexImage2D ALLOCATES as well
    // as copying, so the filter has to be set again with it.
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, gx, gy, gw, gh, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g->gw = gw; g->gh = gh;
  } else {
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, gx, gy, gw, gh);
  }
  gfx_tex_forget(0);  // the bind above went around gfx_rect
  g->src = src;

  glDisable(GL_BLEND);
  gfx_tex_aspect_current = 0.0f;

  // THE DESCENT. Only the FIRST step flips (pary = 1): the grab comes off the
  // frame buffer bottom-up, like an FBO, and GFX_SNAP's flip is what puts it the
  // right way up. Every step after it reads an FBO and writes an FBO, so the two
  // already agree and flipping again would stand the picture back on its head.
  // The number of steps therefore does not reach the final draw at all.
  glViewport(0, 0, g->lw[0], g->lh[0]);
  glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[0]);
  gfx_rect(full, g->grab, GFX_SNAP, 0, 0.0f, 1.0f, 0.0f, 0, 0, 0, 1.0f);
  for (i = 1; i <= GL_FINAL; i++) {
    glViewport(0, 0, g->lw[i], g->lh[i]);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[i]);
    gfx_rect(full, g->tex[i - 1], GFX_SNAP, 0, 0.0f, 0.0f, 0.0f, 0, 0, 0, 1.0f);
  }

  // THE GAUSSIAN, over a picture the descent has already box-filtered. Both halves
  // live at the same size, so the viewport is already right from the last step
  // down. Each iteration is one horizontal pass out to the partner and one
  // vertical pass back, which leaves the result in GL_FINAL whatever the count.
  // See NV_BACKDROP_PASSES for why the count is three and not one wider pass.
  px = NV_BLUR_STEP / (float)g->lw[GL_FINAL];
  py = NV_BLUR_STEP / (float)g->lh[GL_FINAL];
  for (i = 0; i < NV_BACKDROP_PASSES; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[GL_FINAL + 1]);
    gfx_rect(full, g->tex[GL_FINAL], GFX_BLUR, 0, px, 0.0f, 0.0f, 0, 0, 0, 1.0f);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[GL_FINAL]);
    gfx_rect(full, g->tex[GL_FINAL + 1], GFX_BLUR, 0, 0.0f, py, 0.0f, 0, 0, 0, 1.0f);
  }

  glEnable(GL_BLEND);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  viewportTarget();
  GFX_OUTRO_END();
  gfx_dim_group = dim;
}

// THE CLOCK, not the frame: the rail is on screen every frame of the app's life,
// and a grab plus three passes at 60Hz is a bill it does not need to pay. A 52px
// blur simply has no detail left that 12.5 updates a second cannot carry.
// A region that MOVED is grabbed at once, clock or not: the old picture belongs
// somewhere else on the screen.
static void glassGrab(Glass *g, GfxRect src, unsigned now) {
  int moved;
  if (!g->fbo[0] || g->w <= 0) return;
  // Whole pixels: a caller that derives the region from an animated position
  // must not see float noise as movement and re-grab on every frame.
  src.x = floorf(src.x + 0.5f); src.y = floorf(src.y + 0.5f);
  src.w = floorf(src.w + 0.5f); src.h = floorf(src.h + 0.5f);
  if (src.x < 0) src.x = 0;
  if (src.y < 0) src.y = 0;
  if (src.w > g->w) src.w = g->w;
  if (src.h > g->h) src.h = g->h;
  if (src.x + src.w > NV_SCREEN_W) src.x = NV_SCREEN_W - src.w;
  if (src.y + src.h > NV_SCREEN_H) src.y = NV_SCREEN_H - src.h;
  moved = !g->has || src.x != g->src.x || src.y != g->src.y ||
          src.w != g->src.w || src.h != g->src.h;
  if (!moved && now - g->when < (unsigned)NV_BACKDROP_MS) return;
  glassGenerates(g, src);
  g->when = now; g->has = 1;
}

// `radius` is gfx_color's: a fraction of the rect's shorter side; 0 is square.
static int glassDraw(Glass *g, GfxRect r, float radius, float alpha, int tinted) {
  GfxRect s = g->src;
  float u0, u1, v0, v1;
  if (!g->fbo[0] || !g->has || s.w <= 1.0f || s.h <= 1.0f ||
      r.w <= 1.0f || r.h <= 1.0f || alpha <= 0.004f) return 0;
  // The panel takes the slice of the grab it actually covers. Sampling the whole
  // region into a different rect would SQUEEZE the picture, and the glass would
  // stop lining up with the content beside it. Rows run bottom-up in the FBO,
  // which GFX_BACKDROP's flip accounts for.
  u0 = (r.x - s.x) / s.w;            u1 = (r.x + r.w - s.x) / s.w;
  v0 = 1.0f - (r.y + r.h - s.y) / s.h; v1 = 1.0f - (r.y - s.y) / s.h;
  if (u0 < 0.0f) u0 = 0.0f;
  if (u1 > 1.0f) u1 = 1.0f;
  if (v0 < 0.0f) v0 = 0.0f;
  if (v1 > 1.0f) v1 = 1.0f;
  gfx_tex_cell_current = (GfxRect){ u0, v0, u1 - u0, v1 - v0 };
  gfx_tex_aspect_current = 0.0f;
  gfx_rect(r, g->tex[GL_FINAL], GFX_BACKDROP, r.h, g->gain > 0.0f ? g->gain : 1.0f,
           tinted ? 1.0f : 0.0f, radius, 0, 0, 0, alpha);
  gfx_tex_cell_current = (GfxRect){ 0.0f, 0.0f, 1.0f, 1.0f };
  return 1;
}

// The rail's strip: always anchored at the screen's top-left corner, at the
// widest the menu ever gets, so it never has to be reallocated mid-animation.
int gfx_backdrop_start(float w, float h) {
  return glassStart(&glassRail, w, h, NV_BACKDROP_W, NV_BACKDROP_H);
}
void gfx_backdrop_grab(unsigned now) {
  glassGrab(&glassRail, (GfxRect){ 0, 0, glassRail.w, glassRail.h }, now);
}
int gfx_backdrop(GfxRect r, float alpha, int tinted) {
  return glassDraw(&glassRail, r, 0.0f, alpha, tinted);
}
void gfx_backdrop_shutdown(void) { glassShutdown(&glassRail); }

// The floating pane: the same glass over a region the caller places each frame.
// Sized at the same ~6.1 screen pixels per texel as the rail, in both
// directions, so the blur matches the rail's and stays round.
int gfx_glass_start(float w, float h) {
  int fw = (int)(w / 6.125f + 0.5f), fh = (int)(h / 6.125f + 0.5f);
  return glassStart(&glassPanel, w, h, fw < 8 ? 8 : fw, fh < 8 ? 8 : fh);
}
void gfx_glass_grab(GfxRect region, unsigned now) { glassGrab(&glassPanel, region, now); }
int gfx_glass(GfxRect r, float radius, float alpha, int tinted) {
  return glassDraw(&glassPanel, r, radius, alpha, tinted);
}
void gfx_glass_shutdown(void) { glassShutdown(&glassPanel); }

// --- the hero band's cache ---------------------------------------------------
//
// GFX_HERO_FIT composites the art with its two ramps on every pixel of the band,
// every frame, for a picture that changes only when the hero does. At 3840x2160
// that was the largest single cost of a Home frame (3.9 ms of ~12 on the Bravia,
// measured with NUVIO_SKIP_MODE). Here the composite is drawn ONCE into a texture
// and the band becomes a plain textured quad.
//
// BUILT AT THE START OF A FRAME, never in the middle of one. Switching render
// target mid-frame makes a tiled GPU write out everything drawn so far and read
// it back afterwards, which at 4K costs more than the composite saves. So a band
// the cache does not hold is drawn the old way on the frame it is asked for, and
// queued; gfx_new_frame builds it before the screen is cleared, as a pass of its
// own.
//
// ONLY WHAT HOLDS STILL is worth building: a band asked for on two frames running
// with the same art, ramps and shape. While the hero animates (into the title
// screen, or resizing) every frame is a new key, and those frames simply draw
// direct, as they always did.
//
// The texture is capped at 1920 wide: the art itself is the w1920 rung, so a
// larger target would only store the same detail magnified.
#define HC_N 2
typedef struct {
  GLuint src;                  // the art; 0 = empty
  float px, py, rw, rh, asp;   // the ramps, the band's shape, the art's aspect
  float rx, ry;                 // where it sits: the corner pool is in screen space
} HeroKey;
typedef struct {
  HeroKey k;
  GLuint tex, fbo;
  int w, h;                    // the target's size; reallocated when it changes
  int ready, want;
  unsigned used;
} HeroCache;
static HeroCache hc[HC_N];
static struct { HeroKey k; unsigned frame; } hcAsked[HC_N];
static unsigned hcClock;

// GFX_HERO_FIT's uCell: the band's rect as a fraction of the screen, which the
// vertex stage turns into vScr for the corner pool. The mode samples its art
// through vCov, never uCell, so the sprite-sheet meaning does not apply to it.
static GfxRect heroCell(float x, float y, float w, float h) {
  return (GfxRect){ x / NV_SCREEN_W, y / NV_SCREEN_H, w / NV_SCREEN_W, h / NV_SCREEN_H };
}
static int heroKeySame(const HeroKey *a, const HeroKey *b) {
  return a->src == b->src && a->px == b->px && a->py == b->py &&
         a->rw == b->rw && a->rh == b->rh && a->asp == b->asp &&
         a->rx == b->rx && a->ry == b->ry;
}

static void heroCacheForgets(GLuint tex) {
  for (int i = 0; i < HC_N; i++) {
    if (hc[i].k.src == tex) { hc[i].k.src = 0; hc[i].ready = hc[i].want = 0; }
    if (hcAsked[i].k.src == tex) hcAsked[i].k.src = 0;
  }
}

static void heroCacheBuilds(void) {
  hcClock++;
  for (int i = 0; i < HC_N; i++) {
    HeroCache *c = &hc[i];
    int w, h;
    float dim = gfx_dim_group, asp = gfx_tex_aspect_current;
    if (!c->want || !c->k.src) continue;
    c->want = 0;
    w = (int)(c->k.rw * (float)screenW / NV_SCREEN_W + 0.5f);
    if (w > 1920) w = 1920;
    h = (int)(w * c->k.rh / c->k.rw + 0.5f);
    if (w < 8 || h < 8) continue;
    if (w != c->w || h != c->h || !c->fbo) {
      if (c->fbo) { glDeleteFramebuffers(1, &c->fbo); c->fbo = 0; }
      if (c->tex) { glDeleteTextures(1, &c->tex); c->tex = 0; }
      if (!createsTargetIn(&c->tex, &c->fbo, w, h)) { c->w = c->h = 0; continue; }
      c->w = w; c->h = h;
    }
    GFX_OUTRO_START();
    glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
    glViewport(0, 0, w, h);
    glDisable(GL_BLEND);
    gfx_dim_group = 1.0f;
    // The band is drawn over the whole target, which is 16:9 as a quad and the
    // band's shape as pixels. cover() works from the quad's aspect over the art's,
    // so the art's is scaled by the same factor to keep the crop the band had.
    gfx_tex_aspect_current = c->k.asp > 0.0f
      ? c->k.asp * (NV_SCREEN_W / NV_SCREEN_H) / (c->k.rw / c->k.rh) : 0.0f;
    { GfxRect cell = gfx_tex_cell_current;
      gfx_tex_cell_current = heroCell(c->k.rx, c->k.ry, c->k.rw, c->k.rh);
      gfx_rect((GfxRect){ 0, 0, NV_SCREEN_W, NV_SCREEN_H }, c->k.src, GFX_HERO_FIT, 0,
               c->k.px, c->k.py, 0, 0, 0, 0, 1.0f);
      gfx_tex_cell_current = cell; }
    gfx_tex_aspect_current = asp;
    gfx_dim_group = dim;
    glEnable(GL_BLEND);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    viewportTarget();
    GFX_OUTRO_END();
    c->ready = 1;
  }
}

void gfx_hero_fit(GfxRect r, GLuint tex, float px, float py, float alpha) {
  HeroKey k = { tex, px, py, r.w, r.h, gfx_tex_aspect_current, r.x, r.y };
  int i, slot = -1;
  if (!tex || r.w <= 1.0f || r.h <= 1.0f) return;
  for (i = 0; i < HC_N; i++)
    if (hc[i].ready && heroKeySame(&hc[i].k, &k)) {
      hc[i].used = hcClock;
      gfx_rect(r, hc[i].tex, GFX_SNAP, 0, 0.0f, 1.0f, 0.0f, 0, 0, 0, alpha);
      return;
    }
  // Not held: drawn the old way, and queued if it was asked for last frame too.
  { GfxRect cell = gfx_tex_cell_current;
    gfx_tex_cell_current = heroCell(r.x, r.y, r.w, r.h);
    gfx_rect(r, tex, GFX_HERO_FIT, 0, px, py, 0, 0, 0, 0, alpha);
    gfx_tex_cell_current = cell; }
  for (i = 0; i < HC_N; i++)
    if (heroKeySame(&hcAsked[i].k, &k)) break;
  if (i < HC_N) {
    if (hcAsked[i].frame + 1 == hcClock) {
      for (int j = 0; j < HC_N; j++)
        if (hc[j].want && heroKeySame(&hc[j].k, &k)) return;
      // The slot used longest ago: a crossfade holds two bands, never three.
      for (int j = 0; j < HC_N; j++)
        if (slot < 0 || hc[j].used < hc[slot].used) slot = j;
      hc[slot].k = k; hc[slot].ready = 0; hc[slot].want = 1; hc[slot].used = hcClock;
    }
    hcAsked[i].frame = hcClock;
    return;
  }
  slot = hcAsked[0].frame <= hcAsked[1].frame ? 0 : 1;
  hcAsked[slot].k = k; hcAsked[slot].frame = hcClock;
}
