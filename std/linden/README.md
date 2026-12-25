# Linden

Linden is a small game engine for Lin. A game is a value and two pure functions of
it: one says what the value looks like, the other what it becomes given the input
of that moment. Linden draws the picture, hands back the input, and keeps none of
the game's state. The same program runs in an X11 window, headless, or in a web
page.

```scheme
(load "std/std.lin")
(load "std/linden/linden.lin")

(define draw   (\s <a frame>))
(define update (\s (\keys <the next state>)))
(game draw update start)
```

`examples/linden/leaves.lin` is a complete game in about 80 lines: move a basket
to catch falling leaves. `examples/linden/three.lin` is a 3D scene: a tree of
Gaussian splats on a checkered ground, rendered per pixel by a shader written in
Lin that runs on the GPU (see [3D, and the GPU](#3d-and-the-gpu)).
`examples/linden/garden.lin` uses sprites (pixel art and a PNG) and sound, and
[docs/linden-tutorial.md](../../docs/linden-tutorial.md) builds it up from an empty
file: start there for your first game. `examples/linden/nebula.lin`,
`mandel.lin` and `marcher.lin` are per-pixel shaders that draw at the window's
own size, up to 4K (see [Shaders at the window's size](#shaders-at-the-windows-size)).

## Files

Linden is a module of the standard library. The engine is here, in `std/linden/`;
the games are in [`examples/linden/`](../../examples/linden).

| File | Contents |
|------|----------|
| `linden.lin` | The Lin side: `game`, `run`, `game_rewind`, the drawing commands, keys and mouse |
| `linden.c` | The plugin: a rasteriser into a `0xRRGGBB` buffer, shown in a window, a PPM file or a canvas |
| `shader.lin` | A per-pixel shader in a window at the window's size: `shader.run`, `run_with`, `layer` (the shader itself, and its helpers, are `std/shader.lin`) |
| `linden3d.lin` | The 3D engine, Lin side (`l3.`): scene commands, mesh builders, the light-field bake |
| `linden3d.c` | The 3D renderer: a threaded rasteriser, shadows, the light field, fog, bloom, tone mapping |
| `linden3d_gl.c` | The same renderer on the GPU (`LINDEN_GPU=1`): OpenGL ES 3 through EGL natively, WebGL 2 in a page |
| `splatpack.c` | A tool, run ahead of the game: a scene of Gaussians (a 3DGS `.ply`) into a splat pack (`.lsp`), with its light probes and fallback collision baked |
| `splatpack_load.h` | The loader of splat packs (`l3.splatpack`) |
| `collide.c` | The collision world, apart from what is drawn: boxes, collision meshes, a pack's cells; the questions `l3.overlap`, `l3.clip`, `l3.ray` |
| `dev.sh` | The development loop: edit a running game and keep its world (below) |

A game loads `std/linden/linden.lin` (and `std/linden/linden3d.lin` for 3D). Both
paths, and the plugin `std/linden/linden.so`, are found in the configured
standard library (`LIN_STD_DIR`), so a game runs from any directory.

## Running

From the repository root:

```bash
make linden
```

```bash
./lin examples/linden/leaves.lin
```

`make linden` (part of `make all`) builds the plugin with X11 when its headers
are present, and a headless-only plugin otherwise.

Headless runs are how a game is tested and timed. There is no pacing, and the
input can be scripted:

```bash
LINDEN_HEADLESS=1 LINDEN_FRAMES=600 LINDEN_PPM=leaves.ppm ./lin examples/linden/leaves.lin
```

| Variable | Meaning |
|----------|---------|
| `LINDEN_HEADLESS=1` | No window (also the default when there is no display) |
| `LINDEN_FRAMES=n` | Quit after `n` frames |
| `LINDEN_KEYS=m0,m1,...` | The keys of frame 0, 1, ...; the last one repeats |
| `LINDEN_PPM=path` | Write the last frame (`%d` in the path writes every frame) |
| `LINDEN_FPS=n` | The window's frame rate (default 60; `0`: uncapped) |
| `LINDEN_RES=WxH` | The size a frame of size `0 0` takes: the window's starting size, or a headless run's (default 1280x720 in a window, 640x360 headless) |
| `LINDEN_STATS=1` | Print what each frame cost, stage by stage |
| `LINDEN_THREADS=n` | The 3D renderer's threads (default: the CPU's) |
| `LINDEN_NET=loop` | A host for [the other players](#the-other-players) that answers each `send` with the game's own words, as player 1 |
| `LINDEN_SHADOW=n` | The sun's shadow map, `n` x `n` texels (default 2048) |
| `LINDEN_SHADOW_NOKEEP=1` | Draw the whole shadow map every frame instead of keeping what stands still (a check: the frames are the same) |
| `LINDEN_SCALE=n` | Window pixels per frame pixel |
| `LINDEN_WAV=path` | Headless: write everything the game played as a WAV file |
| `LINDEN_AUDIO=0` | In a window: play no sound (sound goes through ALSA, loaded when a game first plays one) |
| `LINDEN_RECORD=file` | Write the game's input, a line a frame (below) |
| `LINDEN_REPLAY=file` | Play a recorded input back, at full speed |
| `LINDEN_WATCH=file` | End the game (exit status 75) when the file changes |
| `LINDEN_REWIND=n` | `game_with` games: hold Backspace (or R) to step back up to `n` frames |

## Record, replay, reload

Everything a game learns from outside is its input: the buttons, the mouse and
the clock. `LINDEN_RECORD=file` writes them down, one line a frame
(`keys mouse_x mouse_y mouse_buttons ms`), and `LINDEN_REPLAY=file` reads them
back in place of the window's input and the clock. A game is a pure function of
what it is told, so a replay draws the same frames, bit for bit
(`test/linden_tape.sh` checks it). A bug report can be a tape.

A replay runs as fast as the game can. Where the tape ends, a window carries on
with the player's input; headless, the game ends there. So a tape is also a way
back to a moment in a game: play to it once, and every replay returns there.

That is what the development loop is built on:

```bash
std/linden/dev.sh examples/linden/garden.lin
```

Edit the game while it runs and save. The game ends, the new code starts, the
tape replays, and the controls come back where they were. The world is the one
the old code had, built again by the new code from the same input, so a changed
rule applies from the first frame and a changed picture shows at once. An error
in the edit is printed, and the loop waits for the next save. `LINDEN_TAPE=file`
keeps the session's tape.

A replay costs the time to compute every frame again. For the garden that is
about 0.3 ms a frame, so ten minutes of play (36,000 frames) replays in about
ten seconds.

### Rewind inside a game

Rewind is off unless you ask for it. `LINDEN_REWIND=n` turns it on for any game
built with `game_with`, with no change to the game:

```bash
LINDEN_REWIND=30 ./lin examples/linden/garden.lin
```

Hold Backspace (or R, `key_rewind`) and the game steps back one frame per frame,
at least `n` frames back. Release it and play continues from the world shown.
`game_with` checks the setting once before its loop. With it unset, the loop is
the plain one and a game pays nothing for rewind.

A game can also choose rewind itself, with its own button and length:

```lisp
(linden.game_rewind sprites linden.key_b 30 scene step (start 7))
```

`linden.rewind`, `linden.history` and `linden.now` are the parts, for a game that
runs its own loop. The past is kept in two runs of `n` worlds that replace each
other, so between `n` and `2n` worlds are held and a frame never copies the
history.

Its cost does not grow with `n`. The game's state, history included, stays in
the compiled step's memory between frames (`docs/drivers.md`, Loops), and a
frame copies only the world it adds. The garden's step takes about 0.1 ms a
frame with `n` = 120, as without rewind. (It used to be about 190 ms: the state
was read in from the net and written back every frame.)

## In the browser

```bash
make all
```

```bash
nix shell nixpkgs#emscripten -c web/build.sh examples/linden/leaves.lin
```

Then serve `web/` with any static file server and open `linden.html`. The build
runs the game headless first to compile its functions ahead (WebAssembly cannot
load native code at run time), links Linden in, and copies the game into
`web/dist/games/`, with `examples/linden/assets/` packed in. The page runs one
frame of the game per animation frame, with the keyboard, a gamepad, on-screen
touch buttons (on touch screens) and the mouse as input. Sound starts with the
Start button, since browsers only play it after a click.

The picture fills the window. A game that draws `frame 0 0` is drawn at the
resolution the page chooses: the window's size in display pixels times a
fraction (a quarter, a half, all of it), or 3840x2160 whatever the window
(the "4K" choice). On "auto" the page picks the fraction that keeps a frame of
Lin between 20 and 45 ms, lower when frames are slow and higher when there is
room. The page tells the engine with `linden_resize`, and the game reads the size
from its keys (`width`, `height`). A game of a fixed size is scaled up whole and
letterboxed. The frame buffer goes to the screen as a WebGL texture, so no pass
over the pixels runs in JavaScript. `F` is full screen, `H` hides the panel, and
`linden.html?game=nebula` opens on a game.

The build makes two engines: `lin.js`, on one thread, and `lin-mt.js`, which
splits a compiled loop such as `three.lin`'s per-pixel shader across Web Workers.
Threads need a page that is cross-origin isolated. A server that sends the
`Cross-Origin-Opener-Policy` and `Cross-Origin-Embedder-Policy` headers gives
that. On a host that cannot, such as GitHub Pages, `web/coi.js` registers a
service worker that adds them and reloads the page once. The page picks
`lin-mt.js` when it is isolated and `lin.js` when it is not, and both draw the
same pixels. In Chromium on a 4-core machine, `three.lin` takes 12 ms of Lin a
frame on one thread and 5 to 6 ms on four.

To run a game under Node, frame by frame, the way the page does:

```bash
LIN_WEB_MT=1 LINDEN_FRAMES=6 LINDEN_PPM=frame.ppm node web/run.mjs web/dist examples/linden/three.lin
```

`LIN_WEB_MT=1` picks the threaded engine, and `LINDEN_PPM` gets the last frame.
A game that stops before the frames asked fails, with exit status 3 (set
`LINDEN_MAY_END=1` for a game meant to end).

`test/linden_web.sh web/dist $(cat web/games.txt)` checks the games in
`web/games.txt` against the native engine. CI runs it on every pull request.
It checks that each game:

- runs every frame, with one thread and with threads;
- finds every unit it compiles among those the build compiled ahead;
- draws the native engine's pixels. At most 1 channel in 1000 may differ, by
  any amount. A game's maths goes through each build's C library, and a bake's
  ray can turn a last-bit difference into a pixel on the other side of an edge.

## A frame

A frame is a list of drawing commands, and every command takes the rest of the
frame as its last argument, so a scene is commands nested in drawing order and
ended by `nil`:

```scheme
(frame W H (clear sky (rect x y 24 6 orange (number 4 4 score 1 white nil))))
```

| Command | Draws |
|---------|-------|
| `(clear c r)` | The whole frame in one colour |
| `(rect x y w h c r)`, `(box x y w h c r)` | A filled or outlined rectangle |
| `(line x0 y0 x1 y1 c r)` | A line |
| `(disc x y rad c r)` | A filled circle |
| `(tri x0 y0 x1 y1 x2 y2 c r)` | A filled triangle |
| `(number x y n s c r)`, `(text x y "str" s c r)`, `(glyph x y ch s c r)` | Digits and text, `s` pixels per dot |
| `(image x y w h pixels r)` | A `w` by `h` block of pixels: a vector of colours, row by row |
| `(image_scaled x y dw dh sw sh pixels r)` | The same `sw` by `sh` pixels drawn `dw` by `dh`, nearest pixel |

Coordinates are integers and colours are `0xRRGGBB` numbers (`rgb r g b` builds
one).

## Sprites

Sprites are pictures made once when a game starts and then drawn by number. Give
`game_with` (or `run_with`) a list of them; they are numbered from 0 in that order:

```scheme
(define sprites (list2
  (art "..e.e../.eeeee./..e6e../...8...")        ; 0: pixel art, rows split by /
  (png "examples/linden/assets/hive.png")))      ; 1: a PNG file
(game_with sprites draw update start)
```

In pixel art, `0`-`9` and `a`-`f` are the palette (black, white, dark grey, light
grey, red, orange, yellow, light green, green, dark green, sky blue, blue, navy,
purple, pink, brown) and `.` or a space is see-through. PNGs may be grey, RGB,
RGBA or palette, 8 bits a channel or palette 1 to 8 bits, not interlaced.  `sprite`
and `sprite_at` draw a pixel solid if it is at least half opaque and not at all
otherwise; `sprite_ex` and `sprite_part` blend each pixel by its opacity.

| Command | Draws |
|---------|-------|
| `(sprite x y id r)` | Sprite `id` with its top left at `x y` |
| `(sprite_at x y id flags s r)` | The same, `flip_x` and/or `flip_y` (added), `s` pixels per pixel |
| `(sprite_ex x y id flags w h angle alpha r)` | Sprite `id` drawn `w` by `h`, turned `angle` degrees clockwise about its middle, `alpha` of 255 opaque |
| `(sprite_part x y w h id sx sy sw sh r)` | The rectangle `sx sy sw sh` of sprite `id` stretched to `w` by `h` (a column of a wall's texture, a frame of a sheet) |

## Sound

A sound is a command in the frame it starts in:

| Command | Plays |
|---------|-------|
| `(sound wave f0 f1 ms vol r)` | `wave` (`square`, `triangle`, `saw`, `noise`) sliding from `f0` to `f1` Hz over `ms` milliseconds, `vol` percent loud |
| `(samples data rate vol r)` | Recorded sound: a vector of mono samples (-32768..32767), `rate` a second, `vol` percent loud |
| `(loop_samples n data rate vol r)` | Music: the samples played round and round as loop `n`.  The same samples again only set the volume; others start over |
| `(fade n vol ms r)` | Loop `n`'s volume taken to `vol` over `ms` milliseconds; 0 stops it |
| `(coin r)`, `(jump r)`, `(hit r)`, `(boom r)` | Ready-made effects |

Any number of sounds mix. In a window they play through ALSA, in the browser
through Web Audio, and headless `LINDEN_WAV` records them. A part of a scene is a function that takes the rest too, which keeps a
frame a chain of calls the compiler turns into code.

## Input

`keys` holds the buttons down now and, shifted by 8, the ones pressed since the
last frame: `(down keys key_left)`, `(pressed keys key_start)`.

| Key | Buttons |
|-----|---------|
| `key_left`, `key_right`, `key_up`, `key_down` | Arrows, WASD |
| `key_a`, `key_b` | Space or Z; X or Shift |
| `key_start` | Enter |
| `key_quit` | Escape, closing the window, or the end of a headless run |
| `key_rewind` | Backspace or R (what `LINDEN_REWIND` steps back with; a game may read it too) |

`(mouse)` and `(ticks)` are effects too, read with `io_wait`.  The mouse's buttons
(1 left, 2 middle, 4 right, 8 wheel up, 16 wheel down) are those down now and
those pressed since the last frame, so a click or a wheel notch shorter than a
frame is not lost.

## More than one effect a frame

`game` is `run` with one frame per turn. A turn is any effect that ends in
`io_next` (the next state) or `io_done`, so a game can print, read files or call
other C functions between frames:

```scheme
(define turn (\s (play (draw s) (\keys
  (if (down keys key_quit) io_done (io_print (score s) (io_next (update s keys))))))))
(run turn start)
```

## The 3D engine

`linden3d.lin` and `linden3d.c` make Linden a 3D engine in the manner of the early
2000s: meshes with materials and textures, a sun with soft shadows, point lights,
sky, fog, bloom and a filmic tone curve, at whatever size the window is. Its
indirect light is a **light field**: a grid of probes over the level, each holding
the light arriving there from every direction as spherical harmonics, baked once
and read by every pixel, static or moving. Hedgehog-style lighting, in short: the
bounce of a red wall reaches the sand in front of it, and a character walking past
picks it up too.

A game describes its world once and then, each frame, only what is where:

```scheme
(load "std/std.lin")
(load "std/linden/linden.lin")
(load "linden3d.lin")

(define ground (\_ (l3.box (array 0 0.0) 0.0 -0.5 0.0 10.0 0.5 10.0)))
(define LF (l3.bake (l3.add_tris (array 0 0.0) (ground 0) 0.7 0.7 0.7 0.0 0.0 0.0)
                    (l3.params ...grid, sun, sky...) 2))

(define setup (l3.seq                       ; effects in order, each without its continuation
  (cons (l3.material 0 0.7 0.7 0.7 -1 0.0 0.0 0.0 0.1 16.0 1.0)
  (cons (l3.mesh 0 0 (ground 0))
  (cons (l3.lightfield LF)
  nil)))))

(define draw (\s (linden.frame 0 0
  (l3.camera 0.0 2.0 -6.0 0.0 -0.2 60.0     ; or l3.follow: a camera behind a point
  (l3.sun 0.4 0.8 -0.3 2.6 2.4 2.1
  (l3.draw 0 -1 0.0 0.0 0.0 0.0 0.0 0.0 1.0
  (l3.render 0 0 0 0 nil))))))))

(l3.game setup draw (\s (\keys s)) 0)
```

A frame of size `0 0` is the window's own size: there is no internal resolution,
and resizing the window resizes the render. Commands after `l3.render` draw over
it, so a HUD is ordinary 2D drawing. `examples/linden/courtyard.lin` is a whole
game; `linden3d.lin`'s header lists every command.

**The renderer** (`linden3d.c`) runs on the CPU's threads, in bands of rows. Each
render transforms and culls the meshes drawn, clips them at the near plane,
rasterises a G-buffer (depth, normal, uv, material), and renders the sun's shadow
map. Each pixel is then shaded by the light field's irradiance for its normal,
the sun through a 3x3 PCF of the shadow map, the point lights and a Blinn-Phong
highlight, and fogged toward the sun. Bloom and the tone curve follow, then sRGB.
At 640x360 the courtyard renders in about 10.5 ms a frame on four cores (it was 14):

* **The shadow map keeps what stands still.** The draws that are where they were
  last frame are drawn into a kept map once; each frame copies back only what
  last frame's moving draws covered and draws the moving ones over it. The map is
  drawn again only when the sun's box moves (it is snapped to a sixteenth of its
  size), a mesh is uploaded, or a different set of draws stands still. That stage
  went from 2.3 ms to 0.5. `LINDEN_SHADOW_NOKEEP=1` draws it all every frame, and
  the test checks that the frames are the same, frame by frame.
* **The light field is read at half the columns.** Its light is soft, so the even
  pixels look it up, and an odd pixel between two of the same surface (material,
  depth and normal) takes their mean. At an edge, it looks the field up itself.
* **The threads are kept.** Making and joining them for each of a frame's ten or
  so parallel loops cost most of a millisecond. (In a page they are still made per
  loop: they are workers of the pool that compiled units draw on too.)

**The bake is a shader written in Lin** (`l3.bake`). It works per probe and ray:
it finds the nearest triangle, then the sun's light on it (with a shadow ray), its
colour and the field so far. Each probe-and-ray is independent, so the function
compiler runs the loop as one kernel on the GPU, or across the threads. A second
loop projects each probe's rays onto nine SH coefficients a channel, and a
probe whose rays mostly meet backfaces (one inside a wall) is marked and not
used. Two bounces are a recursion, so the bounce is compiled once. Write it as
`linden3d.lin`'s header says (WRITING IT SO IT COMPILES): the bake as a top-level
value, and geometry built by loops.

The courtyard starts in about 1.3 s (it was 5.5): the bake takes about 0.3 s to
compile from the cache and 0.5 s to run. Four things made the difference:

* Each builder (`box`, `cylinder`, `sphere`) loops over its vertices' numbers, not
  their 8 attributes written out. Every builder is expanded where it is used, and
  the setup's expansion went from 377k terms to 60k.
* The function compiler reads a numeral the net already holds from its structure.
  Before, it applied the numeral to the cell markers bit by bit, and every
  operator's index was read that way. One compile attempt allocated 1.5 GB.
* The bake hands over fixed-point integers (the value times 1024). A top-level
  value lives in the net, where a float's bits are a chain of 64 cells and these
  numbers need about 17. The light field went from 6.1M nodes to 1.0M.
* The light field reaches the plugin flat, as the rest of a list after a leading
  word (the scale).

### Splats for what stands still, meshes for what moves

The world that stands still can be a cloud of **3D Gaussian splats** instead of
triangles, and what moves stays a mesh. Each splat has a centre, three scales
along the axes of a rotation, a colour and an opacity, and its normal is its
thinnest axis. `examples/linden/splatyard.lin` is the small case: splat ground and
walls, and a mesh cube circling them.

```scheme
(cons (l3.splats 0 (l3.splat_box (array 0 0.0)       ; cloud 0: a box's top face
        0.0 -0.5 0.0 12.0 0.5 12.0                    ;   centre, half sizes
        4 0.2                                         ;   faces (bits: +x -x +y -y +z -z), spacing
        0.7 0.62 0.48 0.18 1.0 1))                    ;   colour, its variation, opacity, seed
...
(l3.splats_at 0 ...)                                  ; in a frame: show cloud 0
(l3.shadow 1 0.0 0.0 0.0 0.0 1.0 ...)                 ; mesh 1, seen only by the sun's map
```

* **Lighting.** Splats are lit per splat, not per pixel. The light field's part
  is computed once and kept until the field is baked again. The sun's part is
  computed every frame through the shadow map, so a moving mesh shadows the
  splats. Meshes are lit by the same light field.
  A frame's point lights (`l3.light`) light splats too, with the falloff they
  have on meshes, so a muzzle flash or a lamp carried past is seen on the world.
  A captured splat takes its captured colour for the surface's, and is lit from
  either side (its normal has none). Lamps cast no shadows and do not bounce.
* **Shadows of the splat world.** The sun's map needs triangles, so the splat
  world casts through stand-in meshes drawn with material `-2` (`l3.shadow`): only
  the sun's map sees them. The light field is baked from the same boxes.
* **Drawing.** Each splat in view becomes a 2D Gaussian on the screen (EWA, with
  the projection made affine at its centre). The visible splats are sorted
  nearest first by a stable radix sort across the threads and listed in every 16x16 tile they reach.
  One thread blends each tile, splat by splat, four pixels at a time (SSE, or
  SIMD128 in a page). A pixel stops taking light once less than 1/255 of what is
  behind still shows, or once the next splat lies behind the mesh surface at that
  pixel. Splats are drawn before shading, so a pixel they cover is never shaded.
* **The same picture on any machine.** A tile belongs to one thread, the sort is
  stable, and `exp` is a fixed polynomial (not `expf`). The picture is the same
  bit for bit on one thread and on four, and in scalar or vector code.

On four cores the splatyard draws in about 10 ms a frame at 640x360 and 23 ms at
1280x720 (15k splats, 10 ms of it splats). `test/linden_splats.sh` checks four
things: the picture is the same on any number of threads, a mesh only the sun
sees darkens splats and brightens none, and a mesh behind a splat wall changes no
pixel by more than one level.

### Scenes made somewhere else: splat packs

The light of a scene is worked out where there is time for it -- a capture, or a
high-quality renderer such as Blender -- and the engine draws the result. A scene
of Gaussians (the `.ply` that 3D Gaussian Splatting and the tools after it write)
is converted once, ahead of the game, into a **splat pack**:

```sh
make linden        # builds std/linden/splatpack too
std/linden/splatpack scene.ply scene.lsp --up 0,0,1 --scale 2.5 --origin 0,0,0 \
  --region -20,-1,-20,20,10,20 --min-opacity 0.15 [--collision scene.obj]
```

The pack holds everything that can be worked out ahead:

* **The splats**, moved into the game's frame (metres, y up, left-handed), the
  faintest dropped (`--min-opacity`: mostly a capture's haze, and often a third of
  the splats), in chunks of nearby splats the renderer culls by the view, and
  packed in 17 bytes a splat (26 with the view-dependent colour, `--sh 1`). Their
  colour is the light the camera saw, so they are drawn as they were seen, not lit
  again.
* **Light probes**: a grid of spherical harmonics (`l3.bake`'s), baked from the
  splats themselves, which light the meshes that move through the scene.
* **Collision**: the triangles of a collision mesh when one is given (`--collision`,
  an `.obj` in the game's frame: the way to collide with a scene, made by an
  artist), and always a grid of solid cells worked out from the splats -- the
  fallback, used only when the pack carries no mesh.

```scheme
(l3.splatpack 0 "scene.lsp" 7 k)   ; what: 1 the splats as cloud 0, 2 the probes, 4 the collision
```

**An object out of a capture.** A capture is of a thing and everything around it.
`--crop x0,y0,z0,x1,y1,z1` keeps only the splats whose centres are in that box,
in the game's frame, which is after `--up`, `--origin` and `--scale`. The haze
around an object is mostly faint splats, so a higher `--min-opacity` clears it.
The backhoe of the "dozer" capture shows the effect: [rishitdagli/nerf-gs-datasets](https://huggingface.co/datasets/rishitdagli/nerf-gs-datasets),
`dozer/dozer.ply`, cut out as 30k splats and 0.9 MB from 486k splats and 115 MB.

```sh
std/linden/splatpack dozer.ply dozer.lsp --up 0.0367,-0.9933,-0.1093 --origin -0.476,1.016,0.359 \
  --scale 1.9 --crop -4.2,-0.6,-4.2,4.2,4.0,4.2 --min-opacity 0.3
```

Where the object is and which way is up came from the capture's cameras:
- **up:** the mean of their up directions;
- **the object:** the point nearest all their lines of sight;
- **the ground:** the most common height of the splats in a ring around that point.

### The collision world

What a body cannot pass through is kept apart from what is drawn: boxes the game
places (`l3.col_box`, for development walls and placeholders), collision meshes
(`l3.col_obj`, or a pack's), the triangles of a mesh the game builds
(`l3.col_mesh`, which takes what `l3.mesh` takes), and a pack's cells. A scene's
own collision mesh replaces the cells; a mesh the game places (`l3.col_mesh`)
sits alongside them. Building it is an effect, made before the game runs; asking
it is a question:

```scheme
(l3.overlap x y z hx hy hz)          ; is the box (centre, half sizes) in anything
(l3.clip x y z hx hy hz axis d)      ; how far it can move along an axis, d at most
(l3.ray ox oy oz dx dy dz tmax)      ; how far along the ray the first thing is
```

A question's answer depends on its operands and the world, and the world changes
only by effects, never during a reduction. So a game asks from its pure update,
and the function compiler (`std/drivers/fn.c`) compiles an update that asks: the
plugin declares the calls **queries** (`LIN_OPS_QUERY`, `src/lin.h`), and a
compiled unit makes them as it runs, where the net would have made them. A unit
that reaches one during a build or a precompile is abandoned to the net, so no
answer is ever baked into an artifact. `test/linden_splat.sh` converts a small
scene with and without a collision mesh and checks both worlds.

A list of `l3.col_box` calls a recursion computes works as well: the runner reads
each call's operands from that call's own copy of the recursion
(`src/io.c`, *FOLLOWING THE COPY A WALK CAME DOWN*). A call whose operands still
do not read is reported on stderr (`lin: io_wait: the call to ... was not
made`), never skipped silently. Many boxes go in faster as one mesh:

```scheme
(l3.col_mesh (boxes_at (array 0 0.0) 0))   ; the development boxes, solid as drawn
```

Next: per-pixel material shaders written in Lin (the engine's G-buffer handed to
a compiled kernel), the splats in a WebGPU driver, and the engine moving into
Lin's standard library.

### On the GPU

`LINDEN_GPU=1` draws the 3D view on the GPU (`linden3d_gl.c`). It is the same
renderer: the sun's map, the sky, the meshes shaded as the CPU shades them (the
light field, the sun through its map, every point light, highlights, fog), the
splats blended over them, bloom, and the tone curve from the CPU's own table.
The picture is read back into the frame, so the 2D drawing over it, the PPM
frames and the tests see what they would from the CPU.

Natively it opens `libEGL` when a game asks and loads OpenGL ES 3 by name, with
no window: the plugin builds and runs where there is no GL. In a page,
`linden.html?gpu=1` asks for it, and it draws with WebGL 2 on a hidden canvas of
its own. Where there is no GPU to be had, it says why once on stderr, and the CPU
draws every frame.

The CPU renderer is the reference. `test/linden_gpu.sh` draws courtyard,
splatyard and the Lego at 640x360 and 1920x1080 on both, and fails if the
pictures differ by a mean of 1 level in 255, or 0.5% of the pixels by more than
32. They differ only where the GPU picks a texture's mipmap level as GPUs do,
by a few levels at the edges of a texture's detail. CI runs it on Mesa's
llvmpipe, which draws on the CPU as a GPU would. With `LINDEN_STATS=1`, a frame
the GPU drew reports `gpu: upload … draw … read back …`.

The splats' order is the CPU's on both renderers: their depths are gathered and
sorted across the threads by a stable radix sort (three passes over the depth's
31 bits), so it is the same on any number of threads.

## Shaders at the window's size

A per-pixel shader is a Lin function of one pixel. The standard library's
`std/shader.lin` holds what a shader is written with and the loop that asks it
for every pixel (`shader.pixels`, see [the standard library](../../docs/stdlib.md#shader)).
It needs no engine. `std/linden/shader.lin` loads it and draws its picture at the
window's resolution, whatever that is:

```scheme
(load "std/linden/shader.lin")
(define px (\w (\h (\t (\a (\b (\c (\x (\y
  (shader.rgb (fdiv (i2f x) (i2f w)) (fdiv (i2f y) (i2f h)) (shader.wave t))))))))))))
(shader.run px)
```

`w` and `h` are the picture's size, `t` the time in seconds, `x` and `y` the
pixel. `a`, `b` and `c` are three floats of the program's own (uniforms, as a GPU
shader has them): `(shader.run_with px control start)` moves them from the keys,
where `control` is `(\u (\keys u'))` over `(shader.uniforms a b c)`. Values that
change from frame to frame reach the pixel function as these arguments rather
than through a closure: a closure over the state would make the per-pixel loop
one with free variables, which the compiler runs one pixel at a time.

The library has the helpers a shader needs, all written so that they run in a
kernel: `mix`, `clamp`, `smoothstep`, `len2`/`len3`/`dot3`, `exp` and `log2` in
Lin (and `powf` from them), value `noise` and `fbm`, a cosine `palette`, a filmic
`tone` curve and `rgb`.

The examples:

| Example | What it draws |
|---------|---------------|
| `nebula.lin` | Domain-warped fractal noise: gas, dust lanes and stars, tone mapped |
| `mandel.lin` | The Mandelbrot set, smoothly coloured. The arrows move, A and B zoom, and left alone it dives into the seahorse valley |
| `marcher.lin` | A raymarched scene (a melted sphere and ring, a cube, a ball, a checkered floor) with soft shadows, ambient occlusion, specular light and fog. The arrows turn and raise the camera |

What a frame costs besides its shading is small. A shader that only mixes two
gradients takes about 13 ms a frame at 1920x1080 (4 cores), against 130 ms
before. Three things changed:

- An element is handed only what changes from pixel to pixel. A loop's
  parameter that stays the same (the size, the time, the uniforms) reaches the
  kernel once, as a header, and its counter as the start and step of `i`. No
  state is stored per pixel.
- A loop that pushes its results onto a vector writes each one into place, with
  no serial fold after the threads.
- The picture's words reach the window as the vector they are in. They are not
  built into a list a pixel at a time and read back (A VECTOR'S WORDS, HANDED
  OVER AS THEY ARE).

The same machine, with the old build and the new: a 1080p nebula frame takes
585 → 450 ms on the CPU's threads and 280 → 183 ms on the software Vulkan device
(lavapipe). With the new build the Mandelbrot set takes 85 ms on the threads
and 65 ms on lavapipe, and the raymarcher 505 ms and 280 ms. With a hardware GPU
the kernels take a few milliseconds. In the browser's threaded engine, measured
before these changes, a 640x360 frame took about 92 ms for the nebula, 31 ms for
the Mandelbrot set and 67 ms for the raymarcher, so the page's "auto" resolution
settles at about a third of a 1280x720 window.

The per-pixel function is written into the loop that asks for it, and its lets
become the loop's. The function compiler takes the lets that only the pixel reads
back into the element (`std/drivers/fn.c`, THE ELEMENT'S OWN LETS), so the whole
pixel runs on a thread or as one GPU invocation. It does not stay in the serial
walk over the states. `test/linden_shader.sh` checks that each example's loop is
a kernel and that its picture is the same from the device and the threads, at two
window sizes.

Compiling a shader takes little memory. The function compiler keys a shared
value by the innermost frame it reads, not by the whole environment
(`std/drivers/fn.c`, WHAT A SHARED VALUE READS), so ten lets deep compile in
about 13 MB and the raymarcher in about 74 MB. Before this change they took memory
exponential in their depth, and about 800 MB. A compile that still goes past
`LIN_FN_MEM_MB` (256 by default) is declined and the program runs on the net.

## 3D, and the GPU

A 3D game renders its own picture and draws it with `image`. The picture is a
vector built one pixel at a time:

```scheme
(define tab (\cam (\i (\n (\acc
  (if (eq i n) acc (tab cam (add i 1) n (apush acc (shade cam i)))))))))
(image 0 0 W H (tab cam 0 (mul W H) (array 0 0)) rest)
```

`shade` is the shader: an ordinary Lin function of the pixel's index and of
values the whole frame shares (the camera, a vector of splats). Nothing marks it
as one. Each pixel is independent of the others, so the function compiler
(`std/drivers/fn.c`, A LOOP WHOSE STEPS ARE INDEPENDENT) writes the loop as a
GLSL compute kernel generated from the same definitions. The gpu driver
(`std/drivers/gpu.c`, KERNELS) compiles it with `glslangValidator` and runs it
through Vulkan. Without a device, or for a loop too small to be worth a dispatch
(`LIN_GPU_MIN`, 1024 pixels by default), the same loop runs on the CPU's threads.
Both give the same picture bit for bit. Floats are IEEE doubles on both, and
`fsin`/`fcos` share one argument reduction (`std/runtime/i64.h`). `fpow`,
`fatan2` and `ftan` keep a loop on the CPU, and `three.lin` writes its own `exp`.

`three.lin` projects its splats through the camera and sorts them by depth on
the CPU each frame. Each pixel then composites them front to back over the sky
or the ground its ray meets.

| Variable | Effect |
|----------|--------|
| `LIN_GPU=0` | Never dispatch to the GPU |
| `LIN_GPU_MIN` | The smallest loop sent to the GPU (default 1024 elements) |
| `LIN_GPU_DEBUG=1` | Report the device and each kernel run |
| `LIN_GLSLANG` | The shader compiler (default `glslangValidator` on the `PATH`) |

The Nix build puts `glslangValidator` and the Vulkan loader on `lin`'s path, and
the device's own driver comes from the system. To try it without a GPU, point
`VK_ICD_FILENAMES` at Mesa's lavapipe (`lvp_icd.x86_64.json`).

## Performance

Each turn the effects runner hands the game a fresh copy of its step, forces the
new state as data, and reclaims what the last turn left unreachable, so memory
stays flat over any number of frames. The function compiler
(`std/drivers/fn.c`) compiles the game's recursive functions over its state and
reads the state into them each frame. It also remembers the calls it cannot
compile, so it does not try them again every turn.

A frame's pixels reach the plugin flat, without being built in the net. The
numbers that change every frame, such as the frame counter and the camera, reach
the frame's compiled unit as a table it reads, so the unit is compiled with `cc`
once for the whole run, not once per frame.

`leaves.lin` takes about 25 ms a frame natively, headless, and about 47 ms in
WebAssembly under Node. Most of that is `step` and `scene` evaluated on the net:
their non-recursive parts are not compiled yet.

`three.lin` (160x120, about 160 splats) takes about 110 ms a frame headless on a
CPU-only machine. The shader itself takes about 5 ms on lavapipe. The rest is the
function compiler re-deriving the frame's unit from the net every frame before
it finds the unit already compiled. Recognising the same call without re-deriving
it is the next step.

## The other players

Linden carries words between a game and its host; what joins the players (a
server, a relay, a room) is the host's. Each frame a game can tell the others
its own words, a list of integers (a float as its `bits`):

```scheme
(linden.send (cons (bits x) (cons (bits y) (cons (bits z) nil))) (\n ...))
```

`n` is how many other players there are. What they sent is read with queries,
anywhere, the pure `update` and `draw` included:

| Query | Answer |
|-------|--------|
| `(linden.peers 0)` | How many other players there are |
| `(linden.peer i k)` | Word `k` of player `i`, an integer (0 past what it sent) |
| `(linden.peer_f i k)` | The same, as a float |
| `(linden.peer_id i)` | The host's number for player `i`: it keeps while the player stays; the order may not |

The answers change only between frames. In a page, the host is the page: it
reads what the game sent (`linden_net_out`, `linden_net_out_len`, and
`linden_net_seq`, which counts the sends) and, between one frame and the next,
hands over what it received with `linden_net_in(n, stride)`. That call returns n
records of `stride + 1` words to fill: each record is the player's number and
then its words. Natively, `LINDEN_NET=loop` hears the game's own words back, so a
game's multiplayer can be tried alone (`test/linden_net.sh`).

