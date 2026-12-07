/* linden3d.h -- the 3D half of Linden (linden3d.c), as linden.c sees it.
 *
 * A game describes its world to the engine twice over: ONCE, when it starts, what the world is made of (meshes,
 * materials, textures, the light field -- calls of their own, `linden_mesh` and the rest), and EVERY FRAME, as
 * commands in the frame's list, what is where now (the camera, the sun, the lights, each mesh drawn and where) and
 * where on the frame to render it.  The engine keeps what it was given once and nothing of a frame after it is shown.
 */
#ifndef LINDEN3D_H
#define LINDEN3D_H
#include <stdint.h>

/* The words a frame command takes, by its op (16 and up), or -1: not a 3D command. */
int r3d_len(int64_t op);
/* One frame command: its op and its words.  `render` (op 16) draws into fb (W*H) and starts the next view afresh. */
void r3d_cmd(int64_t op, const int64_t *p, uint32_t *fb, int W, int H);
/* The calls made once (linden_mesh, linden_material, linden_texture, linden_lightfield): 1 when fn is one of them. */
int r3d_call(const char *fn, int argc, const int64_t *args, int64_t *out);
/* What the last frame cost, by stage, for LINDEN_STATS. */
void r3d_stats(char *buf, int n);

#endif
