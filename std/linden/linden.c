/* Linden -- a small game engine for Lin.  THIS FILE DOES NOT LIVE IN std/: an engine is an application's,
 * not the standard library's.  A program loads it by path (std/linden/linden.lin does this):
 *
 *     (load_lib "std/linden/linden.so")
 *
 * Natively that dlopens this file's shared object, whose constructor registers the calls below; in a
 * static build (the browser) the same line starts the copy linked in.  Nothing else differs.
 *
 * THE WHOLE INTERFACE IS ONE CALL A FRAME.  A game is an effect loop over its state (std/io.lin's io_loop):
 *
 *     (io_loop start (\s (io_wait (ccall "linden_frame" (draw s)) (\keys (io_next (update s keys))))))
 *
 * (linden.lin's `game draw update start` is that loop.)
 * `draw s` is a flat list of integers -- the frame's size, then drawing commands -- and the call
 * answers with the input held at that moment.  The game's state is an ordinary Lin value; Linden
 * keeps nothing of it.  So a frame is a pure function of the state, and the loop is the one place the
 * program meets the world.
 *
 *     W H  op args  op args ...
 *
 *     0 c                     clear to colour c
 *     1 x y w h c             filled rectangle
 *     2 x0 y0 x1 y1 c         line
 *     3 cx cy r c             filled circle
 *     4 x0 y0 x1 y1 x2 y2 c   filled triangle
 *     5 x y n s c             the integer n, glyphs s pixels per dot
 *     6 x y ch s c            one character (its code)
 *     7 x y w h c             rectangle outline
 *     8 x y w h p...          an image: w*h pixels, row by row (what a game renders itself -- a 3D view)
 *     9 x y id flags s        sprite `id` (see SPRITES); flags 1 mirror left-right, 2 top-bottom; s pixels a pixel
 *    10 wave f0 f1 ms vol     a sound starts (see SOUND): 0 square 1 triangle 2 saw 3 noise, Hz, ms, percent
 *
 *    16..24                  the 3D view: a camera, a sun, lights, meshes drawn, and where to render it (linden3d.c)
 *
 * A FRAME OF SIZE 0 0 IS THE WINDOW'S OWN SIZE: no resolution but the screen's.  The window starts at LINDEN_RES
 * (WxH, default 1280x720; headless 640x360) and a frame of size 0 0 follows it as it is resized, a pixel a pixel.
 * A frame that states a size is drawn at that size and scaled up to the window, as before.
 *
 * Colours are 0xRRGGBB.  A command cut short by the end of the list is ignored, as is an unknown op
 * (which ends the frame: its length is not known, so nothing after it can be read).
 *
 * THE ANSWER (keys): the buttons held, and in bits 8..15 the ones pressed since the last frame.
 *     1 left  2 right  4 up  8 down  16 A (space, z)  32 B (x, shift)  64 start (enter)  128 quit
 * `quit` is the window closing or Escape -- or, headless, the frame budget running out.
 * Bits 32..47 and 48..62 are the WINDOW'S SIZE in pixels (the size a frame of size 0 0 is drawn at): a game that
 * draws at the screen's resolution learns it as input, like a key -- so a frame is still a pure function of what
 * the game was told, and a page that resizes its canvas changes only an input (linden.lin: width, height).
 *
 *     linden_mouse   x + 65536*y + 2^32*buttons, in frame pixels
 *     linden_rewind  LINDEN_REWIND: how many frames game_with keeps to rewind through (0: none)
 *     linden_ticks   milliseconds since the first frame, as of this frame's input (a replay: the tape's)
 *     linden_sprite  sprites, each 0 and a string of pixel art or 1 and a PNG file's path: how many there are
 *     linden_send    words: what this game tells the other players this frame (see THE OTHER PLAYERS): how many
 *                    there are now
 *
 * THE OTHER PLAYERS.  Linden carries words between a game and its host, and no further: what joins the players
 * (a server, a relay, a room) is the host's.  `linden_send` hands over the game's own words -- a list of integers,
 * a float as its bits (l3.fc) -- and the host passes them on; what the host received from the others is read back
 * with three QUERIES, so a game's pure update and draw can ask them where they need them:
 *     linden_peers          how many other players there are
 *     linden_peer i k       word k of player i (0 past the words that player sent)     linden_peerf: the same, a float
 *     linden_peer_id i      the host's number for player i (it keeps while the player stays: the order may not)
 * What they answer changes only between frames, when the host hands over what it received -- in a page, between
 * one frame and the next (linden_net_in, below); natively, LINDEN_NET=loop is a host that answers each send with
 * the game's own words, as player 1: how a game's multiplayer is tried, and tested, alone.
 *
 * THREE PLACES A FRAME CAN GO, one rasteriser (a 0xRRGGBB buffer of W*H):
 *   an X11 window      when there is a display: scaled up, paced to LINDEN_FPS (default 60).
 *   nowhere (headless) LINDEN_HEADLESS=1, or no display.  LINDEN_FRAMES=n quits after n frames,
 *                      LINDEN_KEYS="m0,m1,..." is the input of frame 0, 1, ... (the last repeats), and
 *                      LINDEN_PPM=path writes the last frame ("%d" in the path: every frame).
 *                      This is how a game is tested, and how it is benchmarked: no pacing.
 *   a canvas           the browser build (web/): the page shows the buffer and the io loop gives the page
 *                      its turn after each frame (lin_io_yield), resuming on the next animation frame.
 */
#include "../../src/lin.h"
#include "linden3d.h"
#include "collide.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define LD_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define LD_EXPORT
#include <unistd.h>
#ifndef LINDEN_NO_X11
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#endif
#endif

enum { K_LEFT = 1, K_RIGHT = 2, K_UP = 4, K_DOWN = 8, K_A = 16, K_B = 32, K_START = 64, K_QUIT = 128,
       K_REWIND = 1 << 16 };   /* (rewind: above the pressed bits, 8..15; pressed itself at bit 24) */

static int W, H;                 /* the current frame's size (the program states it every frame) */
static uint32_t *fb;             /* W*H, 0xRRGGBB */
static int held, prev_held;      /* buttons */
static int mouse_x, mouse_y, mouse_b;
/* A CLICK SHORTER THAN A FRAME is still a click -- a wheel's notch is nothing else: the buttons pressed since the
   last frame are kept (mouse_hit) and the frame's answer is what is down or was (mouse_now, what `mouse` reads). */
static int mouse_hit, mouse_now;
/* the other players (THE OTHER PLAYERS, above): what the game sent last, and what the host received from the
   others -- npeer records of `stride` words, each the player's number and then its words (0 past what it sent) */
static int64_t *net_out; static int net_nout, net_cout, net_seq;
static int64_t *net_in; static int net_npeer, net_stride, net_cin;
static int64_t *net_room(int npeer, int stride) {   /* (a size the host asks for: only what an int index reaches) */
  if (npeer < 0 || stride < 1 || npeer > INT_MAX / stride || (size_t)npeer * (size_t)stride > SIZE_MAX / sizeof *net_in) return NULL;
  if (npeer * stride > net_cin) { int64_t *t = realloc(net_in, sizeof *t * (size_t)(npeer * stride)); if (!t) return NULL; net_in = t; net_cin = npeer * stride; }
  return net_in;
}
static int64_t nframes;

static int native, native_w, native_h;   /* frames of size 0 0: the window's size (follows a resize) */
static int stats = -1; static double t_frame0, t_lin;
static void native_size(void) {
  if (native_w) return;
  const char *r = getenv("LINDEN_RES"), *h = getenv("LINDEN_HEADLESS");
  int hl = (h && *h && strcmp(h, "0")) || !getenv("DISPLAY");
  native_w = hl ? 640 : 1280; native_h = hl ? 360 : 720;
  if (r && *r) { int w = 0, hh = 0; if (sscanf(r, "%dx%d", &w, &hh) == 2 && w > 0 && hh > 0 && w <= 16384 && hh <= 16384) { native_w = w; native_h = hh; } }
}

static double now_ms(void) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* ---------------- the rasteriser ---------------- */
static inline void px(int x, int y, uint32_t c) { if ((unsigned)x < (unsigned)W && (unsigned)y < (unsigned)H) fb[(size_t)y * W + x] = c; }

static void fill_rect(int64_t x, int64_t y, int64_t w, int64_t h, uint32_t c) {
  int64_t x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
  for (int64_t j = y0; j < y1; j++) for (int64_t i = x0; i < x1; i++) fb[(size_t)j * W + i] = c;
}

static void line(int64_t x0, int64_t y0, int64_t x1, int64_t y1, uint32_t c) {
  int64_t dx = x1 > x0 ? x1 - x0 : x0 - x1, dy = -(y1 > y0 ? y1 - y0 : y0 - y1);
  int64_t sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, e = dx + dy;
  /* (clipped by the walk's own bound: a line far off screen still ends, it just draws nothing) */
  for (;;) {
    px((int)x0, (int)y0, c);
    if (x0 == x1 && y0 == y1) break;
    int64_t e2 = 2 * e;
    if (e2 >= dy) { e += dy; x0 += sx; }
    if (e2 <= dx) { e += dx; y0 += sy; }
  }
}

static void circle(int64_t cx, int64_t cy, int64_t r, uint32_t c) {
  if (r < 0) return;
  for (int64_t j = -r; j <= r; j++) {
    int64_t y = cy + j; if (y < 0 || y >= H) continue;
    int64_t w = 0; while ((w + 1) * (w + 1) + j * j <= r * r) w++;
    fill_rect(cx - w, y, 2 * w + 1, 1, c);
  }
}

static void tri(int64_t x0, int64_t y0, int64_t x1, int64_t y1, int64_t x2, int64_t y2, uint32_t c) {
  int64_t minx = x0 < x1 ? x0 : x1; if (x2 < minx) minx = x2;
  int64_t maxx = x0 > x1 ? x0 : x1; if (x2 > maxx) maxx = x2;
  int64_t miny = y0 < y1 ? y0 : y1; if (y2 < miny) miny = y2;
  int64_t maxy = y0 > y1 ? y0 : y1; if (y2 > maxy) maxy = y2;
  minx = minx < 0 ? 0 : minx; miny = miny < 0 ? 0 : miny;
  maxx = maxx >= W ? W - 1 : maxx; maxy = maxy >= H ? H - 1 : maxy;
  int64_t area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
  if (area == 0) return;
  for (int64_t y = miny; y <= maxy; y++)
    for (int64_t x = minx; x <= maxx; x++) {
      int64_t w0 = (x1 - x) * (y2 - y) - (y1 - y) * (x2 - x);
      int64_t w1 = (x2 - x) * (y0 - y) - (y2 - y) * (x0 - x);
      int64_t w2 = (x0 - x) * (y1 - y) - (y0 - y) * (x1 - x);
      if (area > 0 ? (w0 >= 0 && w1 >= 0 && w2 >= 0) : (w0 <= 0 && w1 <= 0 && w2 <= 0)) fb[(size_t)y * W + x] = c;
    }
}

/* A 3x5 font: each glyph is five rows of three dots, written as the dots themselves. */
static const char *font_src[] = {
  "0111101101101111", "1010110010010111", "2111001111100111", "3111001111001111", "4101101111001001",
  "5111100111001111", "6111100111101111", "7111001010010010", "8111101111101111", "9111101111001111",
  "A010101111101101", "B110101110101110", "C011100100100011", "D110101101101110", "E111100110100111",
  "F111100110100100", "G011100101101011", "H101101111101101", "I111010010010111", "J001001001101010",
  "K101101110101101", "L100100100100111", "M101111111101101", "N110101101101101", "O010101101101010",
  "P110101110100100", "Q010101101110011", "R110101110101101", "S011100010001110", "T111010010010010",
  "U101101101101111", "V101101101101010", "W101101111111101", "X101101010101101", "Y101101010010010",
  "Z111001010100111", "-000000111000000", ":000010000010000", ".000000000000010", "!010010010000010",
  "?111001010000010", "/001001010100100", "+000010111010000", "=000111000111000", ",000000000010100",
  "'010010000000000", "(001010010010001", ")100010010010100", "*101010101000000", "<001010100010001",
  ">100010001010100", "#101111101111101", "%101001010100101", "_000000000000111",
};
static uint16_t glyph[128];
static void font_init(void) {
  for (size_t g = 0; g < sizeof font_src / sizeof *font_src; g++) {
    uint16_t m = 0;
    for (int b = 0; b < 15; b++) m = (uint16_t)(m << 1 | (font_src[g][1 + b] == '1'));
    glyph[(unsigned char)font_src[g][0]] = m;
  }
}
static void draw_char(int64_t x, int64_t y, int64_t ch, int64_t s, uint32_t c) {
  if (ch >= 'a' && ch <= 'z') ch -= 32;
  if (ch < 0 || ch >= 128 || s < 1) return;
  uint16_t m = glyph[ch];
  for (int r = 0; r < 5; r++) for (int k = 0; k < 3; k++)
    if (m >> (14 - (r * 3 + k)) & 1) fill_rect(x + k * s, y + r * s, s, s, c);
}
static void draw_num(int64_t x, int64_t y, int64_t n, int64_t s, uint32_t c) {
  char buf[32]; int len = snprintf(buf, sizeof buf, "%lld", (long long)n);
  for (int i = 0; i < len; i++) draw_char(x + i * 4 * s, y, buf[i], s, c);
}

/* ---------------- sprites ----------------
 * A sprite is a picture the plugin keeps, made once when the game starts (linden.lin's `game_with`) and drawn by
 * its number as often as a frame likes: what a frame sends for it is five words, not its pixels.  Its pixels are
 * 0x01RRGGBB where opaque and 0 where not -- a sprite has holes, the frame under it shows through.
 * Two ways to make one:
 *   pixel art, a string: rows split by '/' or a newline, a character a pixel -- '0'..'9' 'a'..'f' the sixteen
 *     colours of the palette below, '.' (or ' ') a hole.  A row shorter than the widest is holes to the right.
 *   a PNG file, by its path: 8-bit grey, grey+alpha, RGB, RGBA, or a palette (1, 2, 4 or 8 bits, with tRNS),
 *     not interlaced.  A pixel less than half opaque is a hole. */
typedef struct { int w, h; uint32_t *px; } Sprite;
static Sprite *sprites; static int nsprites, csprites;
static const uint32_t palette[16] = {
  0x000000, 0xffffff, 0x4a4a52, 0xa8a8b0, 0xd9402b, 0xf08a24, 0xf5d547, 0x8fd14f,
  0x2f8f3a, 0x1f4d2b, 0x5fb8e8, 0x2e5fb8, 0x1d2a5a, 0x8a4fb8, 0xf29ac2, 0x8a5a33,
};
static int sprite_add(int w, int h, uint32_t *px) {
  if (nsprites == csprites) {
    int c = csprites ? csprites * 2 : 16; Sprite *t = realloc(sprites, sizeof *t * (size_t)c);
    if (!t) { free(px); return -1; }
    sprites = t; csprites = c;
  }
  sprites[nsprites] = (Sprite){ w, h, px };
  return nsprites++;
}
static int sprite_art(const char *s) {
  int w = 0, h = 0, x = 0, n;
  while (*s == '\n') s++;                                  /* (a string written from its next line) */
  n = (int)strlen(s);
  for (int i = 0; i <= n; i++) {
    int c = i < n ? (unsigned char)s[i] : '/';
    if (c == '/' || c == '\n') { if (x || i < n) { if (x > w) w = x; h++; } x = 0; }
    else if (c != '\r' && c != '\t') x++;
  }
  if (!w || !h) return -1;
  uint32_t *px = calloc((size_t)w * h, sizeof *px); if (!px) return -1;
  int y = 0; x = 0;
  for (int i = 0; i < n; i++) {
    int c = (unsigned char)s[i];
    if (c == '/' || c == '\n') { y++; x = 0; continue; }
    if (c == '\r' || c == '\t') continue;
    int k = c >= '0' && c <= '9' ? (int)(c - '0') : c >= 'a' && c <= 'f' ? (int)(c - 'a' + 10) : c >= 'A' && c <= 'F' ? (int)(c - 'A' + 10) : -1;
    if (k >= 0 && y < h) px[(size_t)y * w + x] = 0xff000000u | palette[k];
    x++;
  }
  return sprite_add(w, h, px);
}

/* inflate (RFC 1951): what a PNG's pixels are compressed with. */
typedef struct { const unsigned char *p; size_t n, pos; unsigned bit; unsigned char *out; size_t on, oc; } Inf;
static int inf_bit(Inf *z) {
  if (z->pos >= z->n) return -1;
  int b = z->p[z->pos] >> z->bit & 1;
  if (++z->bit == 8) { z->bit = 0; z->pos++; }
  return b;
}
static int inf_bits(Inf *z, int k) { int v = 0; for (int i = 0; i < k; i++) { int b = inf_bit(z); if (b < 0) return -1; v |= b << i; } return v; }
static int inf_put(Inf *z, unsigned char c) {
  if (z->on == z->oc) { size_t c2 = z->oc ? z->oc * 2 : 65536; unsigned char *t = realloc(z->out, c2); if (!t) return 0; z->out = t; z->oc = c2; }
  z->out[z->on++] = c; return 1;
}
/* a canonical Huffman code: counts per length and the symbols in order (lengths up to 15, the format's) */
typedef struct { short count[16], sym[288]; } Huff;
static void huff_build(Huff *h, const unsigned char *len, int n) {
  short offs[16]; memset(h->count, 0, sizeof h->count);
  for (int i = 0; i < n; i++) h->count[len[i]]++;
  h->count[0] = 0; offs[1] = 0;
  for (int i = 1; i < 15; i++) offs[i + 1] = (short)(offs[i] + h->count[i]);
  for (int i = 0; i < n; i++) if (len[i]) h->sym[offs[len[i]]++] = (short)i;
}
static int huff_dec(Inf *z, const Huff *h) {
  int code = 0, first = 0, idx = 0;
  for (int l = 1; l < 16; l++) {
    int b = inf_bit(z); if (b < 0) return -1;
    code |= b; int c = h->count[l];
    if (code - c < first) return h->sym[idx + (code - first)];
    idx += c; first += c; first <<= 1; code <<= 1;
  }
  return -1;
}
static const short len_base[] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const short len_extra[] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const short dist_base[] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const short dist_extra[] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
static int inf_block(Inf *z, const Huff *lit, const Huff *dist) {
  for (;;) {
    int s = huff_dec(z, lit);
    if (s < 0) return 0;
    if (s < 256) { if (!inf_put(z, (unsigned char)s)) return 0; continue; }
    if (s == 256) return 1;
    s -= 257; if (s >= 29) return 0;
    int e = inf_bits(z, len_extra[s]); if (e < 0) return 0;
    int len = len_base[s] + e, d = huff_dec(z, dist);
    if (d < 0 || d >= 30) return 0;
    int de = inf_bits(z, dist_extra[d]); if (de < 0) return 0;
    size_t back = (size_t)(dist_base[d] + de);
    if (back > z->on) return 0;
    for (int i = 0; i < len; i++) if (!inf_put(z, z->out[z->on - back])) return 0;
  }
}
static int inflate_all(Inf *z) {
  for (;;) {
    int last = inf_bit(z), type = inf_bits(z, 2);
    if (last < 0 || type < 0) return 0;
    if (type == 0) {
      if (z->bit) { z->bit = 0; z->pos++; }
      if (z->pos + 4 > z->n) return 0;
      unsigned len = z->p[z->pos] | z->p[z->pos + 1] << 8; z->pos += 4;
      if (z->pos + len > z->n) return 0;
      for (unsigned i = 0; i < len; i++) if (!inf_put(z, z->p[z->pos + i])) return 0;
      z->pos += len;
    } else if (type == 1) {
      static Huff fl, fd; static int made;
      if (!made) {
        unsigned char l[288];
        for (int i = 0; i < 288; i++) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        huff_build(&fl, l, 288);
        for (int i = 0; i < 30; i++) l[i] = 5;
        huff_build(&fd, l, 30); made = 1;
      }
      if (!inf_block(z, &fl, &fd)) return 0;
    } else if (type == 2) {
      int hl = inf_bits(z, 5), hd = inf_bits(z, 5), hc = inf_bits(z, 4);
      if (hl < 0 || hd < 0 || hc < 0) return 0;
      hl += 257; hd += 1; hc += 4;
      static const unsigned char ord[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
      unsigned char cl[19] = {0}, l[320] = {0};
      for (int i = 0; i < hc; i++) { int v = inf_bits(z, 3); if (v < 0) return 0; cl[ord[i]] = (unsigned char)v; }
      Huff ch; huff_build(&ch, cl, 19);
      for (int i = 0; i < hl + hd;) {
        int s = huff_dec(z, &ch); if (s < 0) return 0;
        if (s < 16) { l[i++] = (unsigned char)s; continue; }
        int rep, v = 0;
        if (s == 16) { if (!i) return 0; v = l[i - 1]; rep = 3 + inf_bits(z, 2); }
        else if (s == 17) rep = 3 + inf_bits(z, 3);
        else rep = 11 + inf_bits(z, 7);
        if (rep < 3 || i + rep > hl + hd) return 0;
        while (rep--) l[i++] = (unsigned char)v;
      }
      Huff lit, dist; huff_build(&lit, l, hl); huff_build(&dist, l + hl, hd);
      if (!inf_block(z, &lit, &dist)) return 0;
    } else return 0;
    if (last) return 1;
  }
}
static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int paeth(int a, int b, int c) { int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c); return pa <= pb && pa <= pc ? a : pb <= pc ? b : c; }
static int sprite_png(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) { fprintf(stderr, "linden: cannot open '%s'\n", path); return -1; }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  unsigned char *b = sz > 8 ? malloc((size_t)sz) : NULL;
  if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); fprintf(stderr, "linden: cannot read '%s'\n", path); return -1; }
  fclose(f);
  int id = -1; unsigned char *idat = NULL; size_t nidat = 0;
  uint32_t w = 0, h = 0; int depth = 0, ctype = -1, inter = 0, npal = 0;
  uint32_t pal[256]; for (int i = 0; i < 256; i++) pal[i] = 0xff000000u;
  Inf z = {0};
  if (memcmp(b, "\x89PNG\r\n\x1a\n", 8)) goto bad;
  for (size_t at = 8; at + 12 <= (size_t)sz;) {
    uint32_t len = be32(b + at); const unsigned char *t = b + at + 4, *d = b + at + 8;
    if (at + 12 + len > (size_t)sz) goto bad;
    if (!memcmp(t, "IHDR", 4) && len >= 13) { w = be32(d); h = be32(d + 4); depth = d[8]; ctype = d[9]; inter = d[12]; }
    else if (!memcmp(t, "PLTE", 4)) { npal = (int)len / 3; for (int i = 0; i < npal && i < 256; i++) pal[i] = 0xff000000u | (uint32_t)d[i*3] << 16 | (uint32_t)d[i*3+1] << 8 | d[i*3+2]; }
    else if (!memcmp(t, "tRNS", 4) && ctype == 3) { for (uint32_t i = 0; i < len && i < 256; i++) pal[i] = (pal[i] & 0xffffff) | (uint32_t)d[i] << 24; }
    else if (!memcmp(t, "IDAT", 4)) { unsigned char *q = realloc(idat, nidat + len); if (!q) goto bad; idat = q; memcpy(idat + nidat, d, len); nidat += len; }
    else if (!memcmp(t, "IEND", 4)) break;
    at += 12 + len;
  }
  int chans = ctype == 0 ? 1 : ctype == 2 ? 3 : ctype == 3 ? 1 : ctype == 4 ? 2 : ctype == 6 ? 4 : 0;
  if (!w || !h || !chans || inter || !idat || nidat < 2 || (ctype != 3 && depth != 8) || (ctype == 3 && depth != 1 && depth != 2 && depth != 4 && depth != 8)) {
    fprintf(stderr, "linden: '%s': only 8-bit (or palette) non-interlaced PNGs are read\n", path); goto out;
  }
  size_t stride = ((size_t)w * chans * depth + 7) / 8, bpp = (size_t)(chans * depth + 7) / 8;
  z.p = idat + 2; z.n = nidat - 2;                       /* (past the zlib header; the checksum after is not checked) */
  if (!inflate_all(&z) || z.on < (stride + 1) * h) goto bad;
  unsigned char *prev = calloc(stride, 1); uint32_t *px = calloc((size_t)w * h, sizeof *px);
  if (!prev || !px) { free(prev); free(px); goto bad; }
  for (uint32_t y = 0; y < h; y++) {
    unsigned char *row = z.out + y * (stride + 1), ft = row[0]; row++;
    for (size_t i = 0; i < stride; i++) {
      int a = i >= bpp ? row[i - bpp] : 0, up = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
      row[i] = (unsigned char)(row[i] + (ft == 1 ? a : ft == 2 ? up : ft == 3 ? (a + up) / 2 : ft == 4 ? paeth(a, up, c) : 0));
    }
    for (uint32_t x = 0; x < w; x++) {
      uint32_t argb;
      if (ctype == 3) { int k = (int)(x * depth), v = row[k >> 3] >> (8 - depth - (k & 7)) & ((1 << depth) - 1); argb = pal[v]; }
      else { const unsigned char *p = row + x * chans;
        argb = ctype == 0 ? 0xff000000u | p[0] * 0x010101u : ctype == 4 ? (uint32_t)p[1] << 24 | p[0] * 0x010101u
             : ctype == 2 ? 0xff000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2] : (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
      px[(size_t)y * w + x] = argb >> 24 ? argb : 0;   /* (its opacity kept: `sprite_ex` blends it) */
    }
    memcpy(prev, row, stride);
  }
  free(prev);
  id = sprite_add((int)w, (int)h, px);
  goto out;
bad:
  fprintf(stderr, "linden: '%s' is not a PNG this can read\n", path);
out:
  free(z.out); free(idat); free(b);
  return id;
}
/* a sprite at x y: flags 1 mirrors it left to right, 2 top to bottom; s pixels per pixel */
static void draw_sprite(int64_t x, int64_t y, int64_t id, int64_t flags, int64_t s) {
  if (id < 0 || id >= nsprites || s < 1 || !sprites[id].px) return;
  const Sprite *sp = &sprites[id];
  for (int j = 0; j < sp->h; j++) for (int i = 0; i < sp->w; i++) {
    uint32_t c = sp->px[(size_t)((flags & 2) ? sp->h - 1 - j : j) * sp->w + ((flags & 1) ? sp->w - 1 - i : i)];
    if (c >> 24 >= 128) fill_rect(x + i * s, y + j * s, s, s, c & 0xffffff);
  }
}
/* `13 x y w h id sx sy sw sh flags angle alpha`: the sprite's rectangle sx sy sw sh (sw or sh 0: all of it) drawn
   w by h at x y, turned `angle` degrees clockwise about its middle, and blended: each pixel by its own opacity times
   alpha/255.  Nearest pixel; flags as for a sprite. */
static void draw_sprite_ex(const int64_t *p) {
  int64_t id = p[4], flags = p[9], alpha = p[11] > 255 ? 255 : p[11];
  if (id < 0 || id >= nsprites || !sprites[id].px || alpha <= 0) return;
  for (int k = 0; k < 4; k++) if (p[k] < -(1 << 24) || p[k] > (1 << 24)) return;   /* (far past any screen) */
  const Sprite *sp = &sprites[id];
  int64_t sx = p[5], sy = p[6], sw = p[7], sh = p[8];
  if (sw == 0 || sh == 0) { sx = sy = 0; sw = sp->w; sh = sp->h; }
  if (sx < 0 || sy < 0 || sw < 0 || sh < 0 || sx >= sp->w || sy >= sp->h) return;
  if (sw > sp->w - sx) sw = sp->w - sx;
  if (sh > sp->h - sy) sh = sp->h - sy;
  double w = (double)p[2], h = (double)p[3];
  if (w <= 0 || h <= 0) return;
  double turn = (double)(p[10] % 360) * 3.14159265358979323846 / 180.0, co = cos(turn), si = sin(turn);
  double cx = (double)p[0] + w / 2, cy = (double)p[1] + h / 2;
  double ex = (fabs(co) * w + fabs(si) * h) / 2, ey = (fabs(si) * w + fabs(co) * h) / 2;
  int x0 = cx - ex > 0 ? (int)(cx - ex) : 0, y0 = cy - ey > 0 ? (int)(cy - ey) : 0;
  int x1 = cx + ex < W ? (int)ceil(cx + ex) : W, y1 = cy + ey < H ? (int)ceil(cy + ey) : H;
  for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
    double dx = x + 0.5 - cx, dy = y + 0.5 - cy, u = co * dx + si * dy + w / 2, v = -si * dx + co * dy + h / 2;
    if (!(u >= 0 && u < w && v >= 0 && v < h)) continue;
    int64_t i = (int64_t)(u * (double)sw / w), j = (int64_t)(v * (double)sh / h);
    if (i >= sw) i = sw - 1;
    if (j >= sh) j = sh - 1;
    if (flags & 1) i = sw - 1 - i;
    if (flags & 2) j = sh - 1 - j;
    uint32_t c = sp->px[(size_t)(sy + j) * sp->w + (sx + i)];
    uint32_t a = (c >> 24) * (uint32_t)alpha / 255;
    if (!a) continue;
    uint32_t *d = &fb[(size_t)y * W + x], o = *d, out = 0;
    for (int b = 0; b < 24; b += 8) out |= ((((c >> b) & 255) * a + ((o >> b) & 255) * (255 - a) + 127) / 255) << b;
    *d = out;
  }
}

/* ---------------- sound ----------------
 * A frame can carry sounds as it carries pictures: `10 wave f0 f1 ms vol` starts one when the frame is drawn --
 * a tone sliding from f0 to f1 Hz over ms milliseconds, at vol percent.  Waves: 0 square, 1 triangle, 2 saw,
 * 3 noise.  So a sound is an event of the frame it is in, as pure as the picture: a game plays one by putting it
 * in the frame where the thing happens.  One synthesiser mixes them (mono, 16-bit), and the frame's samples go
 * wherever the frame does: ALSA where there is a window (libasound, opened at run time, when a sound is first
 * played; LINDEN_AUDIO=0 keeps it closed), the page's Web Audio in the browser, and headless a WAV file
 * (LINDEN_WAV=path) -- a frame's worth of samples a frame, so a scripted run sounds the same every time. */
#define RATE 22050                       /* samples a second: enough for a beep's harmonics, and half the work */
typedef struct { int wave; double f0, f1, ph; int64_t n, len; double vol; uint32_t lfsr; int16_t *pcm; int64_t npcm, loop; double to, dvol; } Voice;   /* (wave 4: recorded samples, ph the place in them, f0 the step; loop: its number + 1, played round; to, dvol: a fade) */
static Voice *voices; static int nvoices, cvoices;
static int sound_used;
static void sound_start(int64_t wave, int64_t f0, int64_t f1, int64_t ms, int64_t vol) {
  if (ms <= 0 || vol <= 0 || wave < 0 || wave > 3) return;
  if (nvoices == cvoices) { int c = cvoices ? cvoices * 2 : 8; Voice *t = realloc(voices, sizeof *t * (size_t)c); if (!t) return; voices = t; cvoices = c; }
  voices[nvoices++] = (Voice){ (int)wave, (double)f0, (double)f1, 0, 0, ms * RATE / 1000, (vol > 100 ? 100 : vol) / 100.0, 0xACE1u, NULL, 0, 0, 0, 0 };
  sound_used = 1;
}
/* `12 rate vol n s0..sn-1` plays recorded samples: mono, -32768..32767, `rate` a second */
static void sound_samples(int64_t rate, int64_t vol, const int64_t *s, int64_t n) {
  if (rate <= 0 || vol <= 0 || n <= 0) return;
  if (nvoices == cvoices) { int c = cvoices ? cvoices * 2 : 8; Voice *t = realloc(voices, sizeof *t * (size_t)c); if (!t) return; voices = t; cvoices = c; }
  int16_t *pcm = malloc(sizeof *pcm * (size_t)n); if (!pcm) return;
  for (int64_t i = 0; i < n; i++) pcm[i] = (int16_t)(s[i] > 32767 ? 32767 : s[i] < -32768 ? -32768 : s[i]);
  voices[nvoices++] = (Voice){ 4, (double)rate / RATE, 0, 0, 0, (int64_t)((double)n * RATE / (double)rate), (vol > 100 ? 100 : vol) / 100.0, 0, pcm, n, 0, 0, 0 };
  sound_used = 1;
}
/* MUSIC.  `14 n rate vol count s..` plays samples round and round as loop number n -- given again with the same
   samples it plays on (only the volume is set), with others it starts over -- and `15 n vol ms` takes its volume to
   vol over ms milliseconds, stopping it if that is 0. */
static void sound_loop(int64_t id, int64_t rate, int64_t vol, const int64_t *s, int64_t n) {
  if (id < 0 || id == INT64_MAX || rate <= 0 || n <= 0) return;
  double v = (vol > 100 ? 100 : vol < 0 ? 0 : vol) / 100.0;
  for (int k = 0; k < nvoices; k++) if (voices[k].loop == id + 1) {
    Voice *o = &voices[k];
    int same = o->npcm == n && o->f0 == (double)rate / RATE;
    for (int64_t i = 0; same && i < n; i++) same = o->pcm[i] == (int16_t)(s[i] > 32767 ? 32767 : s[i] < -32768 ? -32768 : s[i]);
    if (same) { o->vol = o->to = v; o->dvol = 0; return; }
    free(o->pcm); voices[k] = voices[--nvoices]; break;
  }
  int was = nvoices; sound_samples(rate, 100, s, n);
  if (nvoices > was) { Voice *o = &voices[was]; o->loop = id + 1; o->vol = o->to = v; }
}
static void sound_fade(int64_t id, int64_t vol, int64_t ms) {
  for (int k = 0; k < nvoices; k++) if (id >= 0 && id < INT64_MAX && voices[k].loop == id + 1) {
    Voice *o = &voices[k];
    o->to = (vol > 100 ? 100 : vol < 0 ? 0 : vol) / 100.0;
    double len = ms > 0 ? (double)ms * RATE / 1000 : 1;
    o->dvol = (o->to - o->vol) / len;
    if (o->dvol == 0 && o->to == 0) o->len = o->n;
  }
}
static void sound_mix(int16_t *out, int n) {
  for (int k = 0; k < n; k++) {
    double s = 0;
    for (int v = 0; v < nvoices; v++) {
      Voice *o = &voices[v];
      if (o->n >= o->len) continue;
      if (o->wave == 4) {                            /* recorded: between the two samples around the place */
        int64_t i = (int64_t)o->ph; double u = o->ph - (double)i;
        double a = i < o->npcm ? o->pcm[i] : 0, b = i + 1 < o->npcm ? o->pcm[i + 1] : a;
        if (o->loop && i + 1 >= o->npcm) b = o->pcm[0];
        s += (a + (b - a) * u) / 32768.0 * o->vol; o->ph += o->f0; o->n++;
        if (o->loop) {
          while (o->ph >= (double)o->npcm) o->ph -= (double)o->npcm;
          o->n = 0;                                  /* (never done, until faded out) */
          if (o->dvol != 0) {
            o->vol += o->dvol;
            if (o->dvol > 0 ? o->vol >= o->to : o->vol <= o->to) { o->vol = o->to; o->dvol = 0; if (o->to == 0) { o->loop = 0; o->len = 0; } }
          }
        }
        continue;
      }
      double t = (double)o->n / (double)o->len, f = o->f0 + (o->f1 - o->f0) * t, ph = o->ph, w;
      switch (o->wave) {
        case 0: w = ph < 0.5 ? 1 : -1; break;
        case 1: w = ph < 0.5 ? 4 * ph - 1 : 3 - 4 * ph; break;
        case 2: w = 2 * ph - 1; break;
        default: w = (o->lfsr & 1) ? 1 : -1; break;
      }
      double env = o->n < RATE / 500 ? (double)o->n / (RATE / 500) : t > 0.7 ? (1 - t) / 0.3 : 1;   /* 2 ms in, the last 30% out: no clicks */
      s += w * env * o->vol * 0.3;
      o->ph += f / RATE;
      if (o->ph >= 1) { o->ph -= 1; if (o->wave == 3) o->lfsr = (o->lfsr >> 1) ^ (-(o->lfsr & 1u) & 0xB400u); }
      o->n++;
    }
    if (s > 1) s = 1; else if (s < -1) s = -1;
    out[k] = (int16_t)(s * 32767);
  }
  int m = 0; for (int v = 0; v < nvoices; v++) if (voices[v].n < voices[v].len) voices[m++] = voices[v]; else free(voices[v].pcm);
  nvoices = m;
}

/* Run a frame's commands.  0: the list does not even state a size. */
static int render(int argc, const int64_t *a) {
  if (argc < 2 || a[0] < 0 || a[1] < 0) return 0;
  int64_t fw = a[0], fh = a[1];
  native = fw == 0 || fh == 0;
  if (native) { native_size(); fw = native_w; fh = native_h; }
  if (fw != W || fh != H || !fb) {
    uint32_t *nb = realloc(fb, (size_t)fw * (size_t)fh * sizeof *fb);
    if (!nb) return 0;
    fb = nb; W = (int)fw; H = (int)fh;
    memset(fb, 0, (size_t)W * H * sizeof *fb);
  }
  static const int len[] = { 1, 5, 5, 4, 7, 5, 5, 5, 0, 5, 5, 0, 0, 12, 0, 3 };
  int i = 2;
  while (i < argc) {
    int64_t op = a[i++];
    if (op == 8) {                                  /* (an image: its length is its size) */
      if (i + 4 > argc) break;
      int64_t x0 = a[i], y0 = a[i + 1], w = a[i + 2], h = a[i + 3]; i += 4;
      if (w < 0 || h < 0 || w * h > argc - i) break;
      for (int64_t y = 0; y < h; y++) {
        int64_t yy = y0 + y; if (yy < 0 || yy >= H) continue;
        for (int64_t x = 0; x < w; x++) { int64_t xx = x0 + x; if (xx >= 0 && xx < W) fb[yy * W + xx] = (uint32_t)a[i + y * w + x]; }
      }
      i += (int)(w * h); continue;
    }
    if (op == 11) {                                 /* (an image drawn at dw x dh: the nearest of its pixels) */
      if (i + 6 > argc) break;
      int64_t x0 = a[i], y0 = a[i + 1], dw = a[i + 2], dh = a[i + 3], sw = a[i + 4], sh = a[i + 5]; i += 6;
      if (sw < 0 || sh < 0 || (sw && sh > (argc - i) / sw)) break;
      if (sw && sh && dw > 0 && dh > 0 && x0 < W && y0 < H && x0 > -dw && y0 > -dh)
        for (int64_t y = y0 < 0 ? -y0 : 0; y < dh && y0 + y < H; y++) {
          const int64_t *row = a + i + (int64_t)((__int128)y * sh / dh) * sw;   /* (any dw, dh: the product is wide) */
          for (int64_t x = x0 < 0 ? -x0 : 0; x < dw && x0 + x < W; x++) fb[(y0 + y) * W + x0 + x] = (uint32_t)row[(int64_t)((__int128)x * sw / dw)];
        }
      i += (int)(sw * sh); continue;
    }
    if (op == 12) {
      if (i + 3 > argc) break;
      int64_t rate = a[i], vol = a[i + 1], n = a[i + 2]; i += 3;
      if (n < 0 || n > argc - i) break;
      sound_samples(rate, vol, a + i, n); i += (int)n; continue;
    }
    if (op == 14) {                                 /* (a loop: its number, then as `12`) */
      if (i + 4 > argc) break;
      int64_t id = a[i], rate = a[i + 1], vol = a[i + 2], n = a[i + 3]; i += 4;
      if (n < 0 || n > argc - i) break;
      sound_loop(id, rate, vol, a + i, n); i += (int)n; continue;
    }
    if (op >= 16) {                                 /* the 3D view (linden3d.c) */
      int n3 = r3d_len(op);
      if (n3 < 0 || i + n3 > argc) break;
      r3d_cmd(op, a + i, fb, W, H); i += n3; continue;
    }
    if (op < 0 || op >= (int64_t)(sizeof len / sizeof *len)) break;
    if (i + len[op] > argc) break;
    const int64_t *p = a + i; i += len[op];
    switch (op) {
      case 0: { uint32_t c = (uint32_t)p[0]; for (size_t k = 0; k < (size_t)W * H; k++) fb[k] = c; } break;
      case 1: fill_rect(p[0], p[1], p[2], p[3], (uint32_t)p[4]); break;
      case 2: line(p[0], p[1], p[2], p[3], (uint32_t)p[4]); break;
      case 3: circle(p[0], p[1], p[2], (uint32_t)p[3]); break;
      case 4: tri(p[0], p[1], p[2], p[3], p[4], p[5], (uint32_t)p[6]); break;
      case 5: draw_num(p[0], p[1], p[2], p[3], (uint32_t)p[4]); break;
      case 6: draw_char(p[0], p[1], p[2], p[3], (uint32_t)p[4]); break;
      case 7: fill_rect(p[0], p[1], p[2], 1, (uint32_t)p[4]); fill_rect(p[0], p[1] + p[3] - 1, p[2], 1, (uint32_t)p[4]);
              fill_rect(p[0], p[1], 1, p[3], (uint32_t)p[4]); fill_rect(p[0] + p[2] - 1, p[1], 1, p[3], (uint32_t)p[4]); break;
      case 9: draw_sprite(p[0], p[1], p[2], p[3], p[4]); break;
      case 10: sound_start(p[0], p[1], p[2], p[3], p[4]); break;
      case 13: draw_sprite_ex(p); break;
      case 15: sound_fade(p[0], p[1], p[2]); break;
    }
  }
  return 1;
}

/* ---------------- the tape: a game played again exactly ----------------
   Everything a game learns from outside is its input -- buttons, mouse -- and the clock.  LINDEN_RECORD=file
   writes one line a frame, "keys mouse_x mouse_y mouse_buttons ms"; LINDEN_REPLAY=file reads them back in
   place of the window's input and the clock.  The game is a pure function of what it is told, so a replay
   draws the same frames: a bug report is a tape.  A replay runs as fast as it can; where it ends, a window
   carries on with the player's input (headless, the game ends there).  So a tape is also a way BACK: play to
   a moment, and every replay of the tape returns there -- with a changed game, too (THE DEVELOPMENT LOOP below).
   LINDEN_WATCH=file: when the file changes, the game ends (exit status 75) with its tape written, so a loop
   (std/linden/dev.sh) runs the new code from the same tape: the edit applied to the world as it was. */
static int headless = -1;
static int64_t frame_budget = -1;
static FILE *tape_out, *tape_in;
static int tape_open = -1;
static int64_t frame_ms = -1;          /* (ticks during a frame: the time it was answered, the same on a replay) */
static double t_begin;
#ifndef __EMSCRIPTEN__
#include <sys/stat.h>
static const char *watch_path; static struct timespec watch_t;
static int watch_changed(void) {
  struct stat st;
  if (!watch_path || stat(watch_path, &st)) return 0;
  return st.st_mtim.tv_sec != watch_t.tv_sec || st.st_mtim.tv_nsec != watch_t.tv_nsec;
}
#endif
static void tape(void) {
  mouse_now = mouse_b | mouse_hit; mouse_hit = 0;
  if (tape_open < 0) {
    const char *r = getenv("LINDEN_RECORD"), *p = getenv("LINDEN_REPLAY");
    if (p && *p && !(tape_in = fopen(p, "r"))) fprintf(stderr, "linden: cannot read the tape %s\n", p);
    if (r && *r && !(tape_out = fopen(r, "w"))) fprintf(stderr, "linden: cannot write the tape %s\n", r);
#ifndef __EMSCRIPTEN__
    const char *w = getenv("LINDEN_WATCH"); struct stat st;
    if (w && *w && !stat(w, &st)) { watch_path = w; watch_t = st.st_mtim; }
#endif
    tape_open = 1;
    t_begin = now_ms();
  }
  frame_ms = (int64_t)(now_ms() - t_begin);
  if (tape_in) {
    long long k, x, y, b, ms;
    if (fscanf(tape_in, "%lld %lld %lld %lld %lld", &k, &x, &y, &b, &ms) == 5) {
      held = (int)k | (held & K_QUIT); mouse_x = (int)x; mouse_y = (int)y; mouse_now = (int)b; mouse_hit = 0; frame_ms = ms;
      t_begin = now_ms() - (double)ms;                      /* (live time goes on from the tape's) */
    } else {
      fclose(tape_in); tape_in = NULL;                       /* the tape is over: the player's turn */
      if (headless) held = K_QUIT;                           /* (or, with no player, the game's end) */
      else fprintf(stderr, "linden: the tape is over at frame %lld: playing live\n", (long long)nframes);
    }
  }
  if (tape_out) { fprintf(tape_out, "%d %d %d %d %lld\n", held, mouse_x, mouse_y, mouse_now, (long long)frame_ms); fflush(tape_out); }
#ifndef __EMSCRIPTEN__
  if (watch_changed()) {
    if (tape_out) fclose(tape_out);
    fprintf(stderr, "linden: %s changed at frame %lld\n", watch_path, (long long)nframes);
    exit(75);
  }
#endif
}

static int64_t answer(void) {
  tape();
  int pressed = held & ~prev_held;
  prev_held = held;
  native_size();
  return (int64_t)(held | pressed << 8) | (int64_t)native_w << 32 | (int64_t)native_h << 48;
}

/* ---------------- the browser: the page reads the buffer and writes the input ---------------- */
#ifdef __EMSCRIPTEN__
LD_EXPORT uint32_t *linden_fb(void) { return fb; }
LD_EXPORT int linden_w(void) { return W; }
LD_EXPORT int linden_h(void) { return H; }
LD_EXPORT void linden_input(int keys, int mx, int my, int mb) { held = keys; mouse_x = mx; mouse_y = my; mouse_b = mb; mouse_hit |= mb; }
/* the other players: the page reads the words the game sent (a new send counts up linden_net_seq), and between
   frames hands over what it received -- linden_net_in(n, stride) gives it n records of stride words to fill, each
   the player's number and then its words; the game's queries answer from them from the next frame */
LD_EXPORT int64_t *linden_net_out(void) { return net_out; }
LD_EXPORT int linden_net_out_len(void) { return net_nout; }
LD_EXPORT int linden_net_seq(void) { return net_seq; }
LD_EXPORT int64_t *linden_net_in(int npeer, int stride) {
  int64_t *b = stride >= 0 && stride < INT_MAX ? net_room(npeer, stride + 1) : NULL;
  if (!b) { net_npeer = 0; return NULL; }
  memset(b, 0, sizeof *b * (size_t)(npeer * (stride + 1)));
  net_npeer = npeer; net_stride = stride + 1;
  return b;
}
/* the canvas's size in device pixels, as the page renders it: a frame of size 0 0 is drawn at it from the next frame */
LD_EXPORT void linden_resize(int w, int h) { native_size(); if (w > 0 && h > 0 && w <= 16384 && h <= 16384) { native_w = w; native_h = h; } }
/* the page's Web Audio asks for the next n samples (at linden_rate a second); 0 while nothing has sounded */
static int16_t *audio_buf; static int audio_cap;
LD_EXPORT int linden_rate(void) { return RATE; }
LD_EXPORT int16_t *linden_audio(int n) {
  if (!sound_used || n <= 0) return NULL;
  if (n > audio_cap) { int16_t *t = realloc(audio_buf, sizeof *t * (size_t)n); if (!t) return NULL; audio_buf = t; audio_cap = n; }
  sound_mix(audio_buf, n);
  return audio_buf;
}
static int64_t present(void) { lin_io_yield = 1; return answer(); }   /* the page's turn: show it, then resume */
#else

/* ---------------- headless ---------------- */
static const char *ppm_path;

static void write_ppm(const char *path) {
  if (!fb) return;
  FILE *f = fopen(path, "wb");
  if (!f) { fprintf(stderr, "linden: cannot write '%s'\n", path); return; }
  fprintf(f, "P6\n%d %d\n255\n", W, H);
  for (size_t i = 0; i < (size_t)W * H; i++) { unsigned char rgb[3] = { fb[i] >> 16, fb[i] >> 8, fb[i] }; fwrite(rgb, 1, 3, f); }
  fclose(f);
}
/* headless sound: a frame's worth of samples a frame (RATE / LINDEN_FPS, the remainder carried), into LINDEN_WAV */
static const char *wav_path; static int16_t *wav; static size_t nwav, cwav; static double wav_carry;
static void wav_frame(double fps) {
  double want = RATE / fps + wav_carry; int n = (int)want; wav_carry = want - n;
  if (nwav + (size_t)n > cwav) { size_t c = (cwav ? cwav * 2 : 65536) + (size_t)n; int16_t *t = realloc(wav, sizeof *t * c); if (!t) return; wav = t; cwav = c; }
  sound_mix(wav + nwav, n); nwav += (size_t)n;
}
static void put32(FILE *f, uint32_t v) { unsigned char b[4] = { v, v >> 8, v >> 16, v >> 24 }; fwrite(b, 1, 4, f); }
static void put16(FILE *f, unsigned v) { unsigned char b[2] = { v, v >> 8 }; fwrite(b, 1, 2, f); }
static void write_wav(const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) { fprintf(stderr, "linden: cannot write '%s'\n", path); return; }
  fwrite("RIFF", 1, 4, f); put32(f, (uint32_t)(36 + nwav * 2)); fwrite("WAVEfmt ", 1, 8, f);
  put32(f, 16); put16(f, 1); put16(f, 1); put32(f, RATE); put32(f, RATE * 2); put16(f, 2); put16(f, 16);
  fwrite("data", 1, 4, f); put32(f, (uint32_t)(nwav * 2));
  for (size_t i = 0; i < nwav; i++) put16(f, (uint16_t)wav[i]);
  fclose(f);
}
static void at_exit(void) {
  if (ppm_path && !strchr(ppm_path, '%')) write_ppm(ppm_path);
  if (wav_path) write_wav(wav_path);
}

/* ALSA, opened at run time (no build dependency: a machine without it is silent, nothing else) */
#ifndef LINDEN_NO_X11
#include <dlfcn.h>
typedef struct snd_pcm snd_pcm_t;
static snd_pcm_t *pcm; static int alsa_state;            /* 0 not tried, 1 open, 2 not available */
static long (*a_avail)(snd_pcm_t *); static long (*a_write)(snd_pcm_t *, const void *, unsigned long);
static int (*a_recover)(snd_pcm_t *, int, int);
static void alsa_frame(void) {
  if (!sound_used || alsa_state == 2) return;
  if (!alsa_state) {
    alsa_state = 2;
    const char *a = getenv("LINDEN_AUDIO"); if (a && !strcmp(a, "0")) return;
    void *lib = dlopen("libasound.so.2", RTLD_NOW); if (!lib) return;
    int (*a_open)(snd_pcm_t **, const char *, int, int) = (int (*)(snd_pcm_t **, const char *, int, int))dlsym(lib, "snd_pcm_open");
    int (*a_set)(snd_pcm_t *, int, int, unsigned, unsigned, int, unsigned) = (int (*)(snd_pcm_t *, int, int, unsigned, unsigned, int, unsigned))dlsym(lib, "snd_pcm_set_params");
    a_avail = (long (*)(snd_pcm_t *))dlsym(lib, "snd_pcm_avail_update");
    a_write = (long (*)(snd_pcm_t *, const void *, unsigned long))dlsym(lib, "snd_pcm_writei");
    a_recover = (int (*)(snd_pcm_t *, int, int))dlsym(lib, "snd_pcm_recover");
    /* playback (0), non-blocking (1); 16-bit little-endian (2), interleaved (3), mono, 80 ms of buffer */
    if (!a_open || !a_set || !a_avail || !a_write || !a_recover || a_open(&pcm, "default", 0, 1) < 0) return;
    if (a_set(pcm, 2, 3, 1, RATE, 1, 80000) < 0) return;
    alsa_state = 1;
  }
  long n = a_avail(pcm);
  if (n < 0) { a_recover(pcm, (int)n, 1); return; }
  if (n == 0) return;
  int16_t buf[1024];
  while (n > 0) {                                          /* (keep the device's buffer full: its length is the latency) */
    int k = n > 1024 ? 1024 : (int)n;
    sound_mix(buf, k);
    long w = a_write(pcm, buf, (unsigned long)k);
    if (w < 0) { a_recover(pcm, (int)w, 1); break; }
    n -= k;
  }
}
#endif

static int scripted_keys(int64_t f) {
  const char *s = getenv("LINDEN_KEYS");
  if (!s || !*s) return 0;
  int64_t k = 0; long v = strtol(s, NULL, 0);
  for (const char *p = s; *p && k < f; p++) if (*p == ',') { k++; v = strtol(p + 1, NULL, 0); }
  return (int)v;
}

/* ---------------- X11 ---------------- */
#ifndef LINDEN_NO_X11
static Display *dpy; static Window win; static XImage *img; static GC gc; static Atom wm_delete;
static int scale = 0, PW, PH;
static int key_bit(KeySym ks) {
  switch (ks) {
    case XK_Left: case XK_a: case XK_A: return K_LEFT;
    case XK_Right: case XK_d: case XK_D: return K_RIGHT;
    case XK_Up: case XK_w: case XK_W: return K_UP;
    case XK_Down: case XK_s: case XK_S: return K_DOWN;
    case XK_space: case XK_z: case XK_Z: case XK_j: return K_A;
    case XK_x: case XK_X: case XK_Shift_L: case XK_Shift_R: case XK_k: return K_B;
    case XK_Return: return K_START;
    case XK_Escape: return K_QUIT;
    case XK_BackSpace: case XK_r: case XK_R: return K_REWIND;
  }
  return 0;
}
static int x_open(void) {
  dpy = XOpenDisplay(NULL);
  if (!dpy) return 0;
  const char *sc = getenv("LINDEN_SCALE");
  scale = sc ? atoi(sc) : 0;
  if (scale < 1) { scale = 960 / W; if (scale < 1) scale = 1; }
  if (native) scale = 1;
  PW = W * scale; PH = H * scale;
  int s = DefaultScreen(dpy);
  win = XCreateSimpleWindow(dpy, RootWindow(dpy, s), 0, 0, (unsigned)PW, (unsigned)PH, 0, BlackPixel(dpy, s), BlackPixel(dpy, s));
  XStoreName(dpy, win, getenv("LINDEN_TITLE") ? getenv("LINDEN_TITLE") : "Linden");
  XSelectInput(dpy, win, KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | StructureNotifyMask);
  wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(dpy, win, &wm_delete, 1);
  XkbSetDetectableAutoRepeat(dpy, True, NULL);   /* a held key is held, not pressed again and again */
  XMapWindow(dpy, win);
  gc = DefaultGC(dpy, s);
  img = XCreateImage(dpy, DefaultVisual(dpy, s), (unsigned)DefaultDepth(dpy, s), ZPixmap, 0, malloc((size_t)PW * PH * 4), (unsigned)PW, (unsigned)PH, 32, 0);
  return img != NULL;
}
static void x_present(void) {
  if (W * scale != PW || H * scale != PH) {    /* the program changed its size: the window follows (a native frame: the window led) */
    PW = W * scale; PH = H * scale;
    if (!native) XResizeWindow(dpy, win, (unsigned)PW, (unsigned)PH);
    XDestroyImage(img);
    int s = DefaultScreen(dpy);
    img = XCreateImage(dpy, DefaultVisual(dpy, s), (unsigned)DefaultDepth(dpy, s), ZPixmap, 0, malloc((size_t)PW * PH * 4), (unsigned)PW, (unsigned)PH, 32, 0);
  }
  uint32_t *d = (uint32_t *)img->data;
  for (int y = 0; y < PH; y++) {
    const uint32_t *row = fb + (size_t)(y / scale) * W;
    for (int x = 0; x < PW; x++) d[(size_t)y * PW + x] = row[x / scale];
  }
  XPutImage(dpy, win, gc, img, 0, 0, 0, 0, (unsigned)PW, (unsigned)PH);
  XFlush(dpy);
  while (XPending(dpy)) {
    XEvent ev; XNextEvent(dpy, &ev);
    switch (ev.type) {
      case KeyPress: held |= key_bit(XLookupKeysym(&ev.xkey, 0)); break;
      case KeyRelease: held &= ~key_bit(XLookupKeysym(&ev.xkey, 0)); break;
      case MotionNotify: mouse_x = ev.xmotion.x / scale; mouse_y = ev.xmotion.y / scale; break;
      case ButtonPress: mouse_b |= 1 << (ev.xbutton.button - 1); mouse_hit |= 1 << (ev.xbutton.button - 1); break;
      case ButtonRelease: mouse_b &= ~(1 << (ev.xbutton.button - 1)); break;
      case ClientMessage: if ((Atom)ev.xclient.data.l[0] == wm_delete) held |= K_QUIT; break;
      case DestroyNotify: held |= K_QUIT; break;
      case ConfigureNotify:                     /* resized: a native frame takes the window's new size next */
        if (native && ev.xconfigure.width > 0 && ev.xconfigure.height > 0) { native_w = ev.xconfigure.width; native_h = ev.xconfigure.height; }
        break;
    }
  }
}
#endif

static int64_t present(void) {
  if (headless < 0) {
    const char *h = getenv("LINDEN_HEADLESS"), *fr = getenv("LINDEN_FRAMES");
    headless = h && *h && strcmp(h, "0");
    if (fr && *fr) frame_budget = strtoll(fr, NULL, 10);
    ppm_path = getenv("LINDEN_PPM"); wav_path = getenv("LINDEN_WAV");
    if (!(ppm_path && *ppm_path)) ppm_path = NULL;
    if (!(wav_path && *wav_path)) wav_path = NULL;
    if (ppm_path || wav_path) atexit(at_exit);
#ifndef LINDEN_NO_X11
    if (!headless && !x_open()) headless = 1;
#else
    headless = 1;
#endif
    if (headless && frame_budget < 0 && !getenv("LINDEN_KEYS"))
      fprintf(stderr, "linden: no window (headless); the game runs until it ends -- LINDEN_FRAMES=n stops it\n");
  }
  if (ppm_path && strchr(ppm_path, '%')) {
    size_t n = strlen(ppm_path) + 32; char path[n];
    snprintf(path, n, ppm_path, (int)nframes);
    write_ppm(path);
  }
  const char *fps = getenv("LINDEN_FPS"); double rate = fps && *fps ? atof(fps) : 60.0;   /* (0: as fast as it goes) */
  if (rate < 0) rate = 60.0;
  if (headless) { held = scripted_keys(nframes); if (wav_path) wav_frame(rate > 0 ? rate : 60.0); else if (sound_used) nvoices = 0; }
#ifndef LINDEN_NO_X11
  else {
    x_present();
    alsa_frame();
    static double next;
    double period = rate > 0 ? 1000.0 / rate : 0, t = now_ms();
    if (next == 0 || t > next + period) next = t;      /* (late: do not try to catch up) */
    next += period;
    if (period > 0 && next > t && !tape_in) usleep((useconds_t)((next - t) * 1000));
  }
#endif
  if (frame_budget >= 0 && nframes + 1 >= frame_budget) held |= K_QUIT;
  return answer();
}
#endif

/* ---------------- the calls ---------------- */
static int linden_ops(const char *fn, int argc, const int64_t *args, int64_t *out, int *outkind) {
  if (strncmp(fn, "linden_", 7)) return 0;
  fn += 7;
  if (argc == LIN_OPS_QUERY) {                    /* (collision, and the other players: queries) */
    int k = col_query_kind(fn);
    if (!k) k = !strcmp(fn, "peers") || !strcmp(fn, "peer") || !strcmp(fn, "peer_id") ? 1 : !strcmp(fn, "peerf") ? 4 : 0;
    if (k) *outkind = k;
    return k != 0;
  }
  if (argc < 0) return 0;                       /* (the ownership query: these calls observe the world -- not pure) */
  *outkind = 1;
  if (!strcmp(fn, "frame")) {
    double t0 = now_ms();
    if (stats < 0) { const char *e = getenv("LINDEN_STATS"); stats = e && *e && strcmp(e, "0"); }
    if (t_frame0 > 0) t_lin = t0 - t_frame0;                 /* (the game's own time: since the last frame was shown) */
    if (!render(argc, args)) { *out = K_QUIT; return 1; }
    double t1 = now_ms();
    *out = present();
    if (stats) { char b[256]; r3d_stats(b, sizeof b); fprintf(stderr, "linden: frame %lld %dx%d  lin %.1f  draw %.1f ms | %s\n", (long long)nframes, W, H, t_lin, t1 - t0, b); }
    t_frame0 = now_ms();
    nframes++;
    return 1;
  }
  if (!strcmp(fn, "size")) { native_size(); *out = (int64_t)native_w + 65536 * (int64_t)native_h; return 1; }
  if (r3d_call(fn, argc, args, out)) return 1;
  if (col_call(fn, argc, args, out, outkind)) return 1;
  if (!strcmp(fn, "mouse")) { *out = (int64_t)mouse_x + 65536 * (int64_t)mouse_y + ((int64_t)mouse_now << 32); return 1; }
  if (!strcmp(fn, "sprite")) {
    /* kind, string, kind, string, ...: every sprite of the game in one call (a string reaches a call as one C
       string).  The answer is how many there are now; the first of these is numbered the count before. */
    for (int i = 0; i + 1 < argc; i += 2) {
      const char *str = (const char *)(intptr_t)args[i + 1];
      int id = !str ? -1 : args[i] == 0 ? sprite_art(str) : sprite_png(str);
      if (id < 0) sprite_add(0, 0, NULL);                  /* (a sprite that failed keeps its number, drawn as nothing) */
    }
    *out = nsprites;
    return 1;
  }
  if (!strcmp(fn, "rewind")) { const char *e = getenv("LINDEN_REWIND"); long v = e ? strtol(e, NULL, 10) : 0; *out = v > 0 ? v : 0; return 1; }
  if (!strcmp(fn, "ticks")) { *out = frame_ms >= 0 ? frame_ms : 0; return 1; }
  if (!strcmp(fn, "send")) {
    if (argc > net_cout) { int64_t *t = realloc(net_out, sizeof *t * (size_t)argc); if (!t) return 0; net_out = t; net_cout = argc; }
    if (argc) memcpy(net_out, args, sizeof *args * (size_t)argc);
    net_nout = argc; net_seq++;
#ifndef __EMSCRIPTEN__
    { static int loop = -1;                       /* LINDEN_NET=loop: a host that hands the game its own words back */
      if (loop < 0) { const char *e = getenv("LINDEN_NET"); loop = e && !strcmp(e, "loop"); }
      if (loop) { int64_t *b = net_room(1, argc + 1);
        if (b) { b[0] = 1; if (argc) memcpy(b + 1, args, sizeof *args * (size_t)argc); net_npeer = 1; net_stride = argc + 1; } } }
#endif
    *out = net_npeer; return 1;
  }
  if (!strcmp(fn, "peers")) { *out = net_npeer; return 1; }
  if (!strcmp(fn, "peer") || !strcmp(fn, "peerf") || !strcmp(fn, "peer_id")) {
    int id = !strcmp(fn, "peer_id");
    if (argc < (id ? 1 : 2)) return 0;
    int64_t i = args[0], k = id ? -1 : args[1];
    *out = i >= 0 && i < net_npeer && k >= -1 && k + 1 < net_stride ? net_in[i * net_stride + k + 1] : 0;
    if (!strcmp(fn, "peerf")) *outkind = 4;
    return 1;
  }
  return 0;
}

LIN_PLUGIN_INIT(linden) {
  static int started;
  if (started) return;
  started = 1;
  font_init();
  lin_scalar_ops_add(linden_ops, 0);
}

/* Registered by name too (`(set_driver "linden")` finds it), though it offers calls, not a reduction strategy. */
LinDriver lin_linden_driver = {
  .magic = LIN_DRIVER_MAGIC, .abi = LIN_DRIVER_ABI, .net_size = sizeof(Net),
  .name = "linden", .description = "Linden: a game engine (frames in, input out)",
  .caps = 0, .priority = 100, .claim = NULL, .reduce = NULL, .size = sizeof(LinDriver),
};
