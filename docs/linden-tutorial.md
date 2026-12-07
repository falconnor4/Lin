# Your first Linden game

This tutorial builds `examples/linden/garden.lin` from an empty file: a bee flies
around a meadow gathering flowers while wasps patrol it. Along the way it covers
everything a small game needs: a world, input, sprites, collisions, a score, sound,
and running it in the browser.

You need Lin built with the Linden plugin. From the repository root:

```bash
make all
```

Every step below is a complete program. Save it as `my_garden.lin` in
`examples/linden/` (where the assets it loads are) and run it from the
repository root:

```bash
./lin examples/linden/my_garden.lin
```

A window opens; Escape closes it. Without a display, add `LINDEN_HEADLESS=1
LINDEN_FRAMES=60 LINDEN_PPM=shot.ppm` to run 60 frames and write the last one to an
image file.

## 1. A frame

A Linden game draws one **frame** at a time. A frame is its size in pixels and a
list of drawing commands. Each command takes the rest of the frame as its last
argument, so commands nest in the order they are drawn, and the innermost one ends
with `nil`:

```scheme
(load "std/std.lin")
(load "std/linden/linden.lin")

(define W 160)
(define H 120)

(define scene (\w
  (frame W H
    (clear 7914842                      ; a green meadow, 0xRRGGBB
    (rect 20 20 30 10 16111943          ; a yellow rectangle at (20, 20), 30 by 10
    (text 4 4 "HELLO" 1 16777215 nil))))))

(game scene (\w (\keys w)) 0)
```

`game` takes three things: the function that draws the world, the function that
updates it, and the world to start with. Here the world is just the number `0`, and
the update gives back the same world, so the picture never changes.

The frame is 160 by 120 pixels. Linden scales it up to fit the window, so a small
frame means big, chunky pixels.

## 2. A world that moves

A game's state is any Lin value. A `datatype` gives it named fields. The update
function receives the world and the keys held this frame, and returns the next
world:

```scheme
(datatype World (world (bx num) (by num)))

(define clamp (\lo (\hi (\v (if (lt v lo) lo (if (gt v hi) hi v))))))
(define axis (\keys (\neg (\pos (sub (if (down keys pos) 2 0) (if (down keys neg) 2 0))))))

(define step (\w (\keys (match w ((world bx by)
  (world (clamp 0 (sub W 8) (add bx (axis keys key_left key_right)))
         (clamp 12 (sub H 7) (add by (axis keys key_up key_down)))))))))

(define scene (\w (match w ((world bx by)
  (frame W H (clear 7914842 (rect bx by 8 7 16111943 nil)))))))

(game scene step (world 76 60))
```

`(down keys key_right)` is true while the right arrow (or D) is held. The keys are
`key_left`, `key_right`, `key_up`, `key_down`, `key_a` (Space or Z), `key_b` (X or
Shift) and `key_start` (Enter). `(pressed keys k)` is true only on the frame a key
went down.

Notice what is not here: no variables changing over time and no game loop to write.
`step` and `scene` are ordinary functions of the world, which is why Linden can
compile them to native code and run each frame in well under a millisecond.

## 3. Sprites

A rectangle is not much of a bee. **Sprites** are pictures Linden keeps, made once
when the game starts and then drawn by number. Pixel art is the quickest way to make
one: a string with a character per pixel and rows separated by `/`.

```scheme
(define BEE 0)
(define sprites (list1
  (art ".33...../3113..../.336c6c./66c6c6c0/66c6c6c./.6c6c6../..0.0...")))
```

The characters `0`–`9` and `a`–`f` are the sixteen palette colours: `0` black, `1`
white, `2` dark grey, `3` light grey, `4` red, `5` orange, `6` yellow, `7` light
green, `8` green, `9` dark green, `a` sky blue, `b` blue, `c` navy, `d` purple, `e`
pink and `f` brown. A `.` is see-through.

Start the game with `game_with` and the list of sprites. They are numbered in order
from 0, so this bee is sprite `0`. Then draw it with `sprite`:

```scheme
(define scene (\w (match w ((world bx by)
  (frame W H (clear 7914842 (sprite bx by BEE nil)))))))

(game_with sprites scene step (world 76 60))
```

To make the bee face the way it flies, store a direction in the world and draw with
`sprite_at`, which also takes flags and a scale:

```scheme
(sprite_at x y BEE flip_x 1 r)     ; mirrored left to right, at its own size
(sprite_at x y BEE 0 3 r)          ; not mirrored, three times as big
```

## 4. Things to collect

The garden needs flowers. A flower is a position, and the garden holds a list of
them:

```scheme
(datatype Flower (flower (x num) (y num)))
```

Drawing a list follows the same pattern as every command: draw the first item onto
the drawing of the rest.

```scheme
(define flowers_pic (\fl (\r (match fl
  ((cons f rest) (match f ((flower x y) (sprite x y FLOWER (flowers_pic rest r)))))
  (nil r)))))
```

To collect them, count the flowers the bee is touching and keep the ones it is not:

```scheme
(define abs (\v (if (lt v 0) (sub 0 v) v)))
(define near (\ax (\ay (\bx (\by (and (lt (abs (sub ax bx)) 6) (lt (abs (sub ay by)) 6)))))))

(define picked (\x (\y (\fl (match fl
  ((cons f rest) (match f ((flower fx fy) (add (if (near x y fx fy) 1 0) (picked x y rest)))))
  (nil 0))))))
```

`garden.lin` adds the count to the score, and plants that many new flowers in random
places. Random numbers come from a seed the world carries:

```scheme
(define rnd (\s (mod (add (mul s 1103515245) 12345) 2147483648)))
```

Because the seed is part of the world, the whole game is a function of the keys
pressed. The same keys always play the same game, which is what makes it testable.

## 5. Enemies, lives and a score

Wasps are a list too, each with a speed `dx` that flips sign when it reaches an
edge:

```scheme
(define patrol (\ws (match ws
  ((cons a rest) (match a ((wasp x y dx)
    (let ((nx (add x dx)))
      (cons (if (or (lt nx 0) (gt nx (sub W 8))) (wasp x y (sub 0 dx)) (wasp nx y dx)) (patrol rest))))))
  (nil nil))))
```

A sting costs a life and makes the bee safe for 60 frames, so one wasp cannot take
all three lives at once. While it is safe, the bee blinks: it is drawn on alternate
groups of four frames.

The score sits in a strip at the top. `text` draws a string and `number` draws a
number, both in Linden's built-in 3×5 font:

```scheme
(define hud (\score (\r (rect 0 0 W 12 1911386 (text 4 4 "HONEY" 1 16111943 (number 28 4 score 1 16777215 r))))))
```

When the lives run out, `step` keeps the world as it is until Enter is pressed, and
`scene` draws a "GAME OVER" box on top.

## 6. Sound

A sound is part of the frame it starts in, like a picture. `coin`, `jump`, `hit` and
`boom` are ready-made:

```scheme
(frame W H (clear 7914842 (... (coin nil))))
```

To play a sound when something happens, the world remembers what happened this
frame. In `garden.lin` that is the `sfx` field: `step` sets it to `CHIME` when a
flower is picked, `STING` when a wasp stings, and `OVER` on the last life. `scene`
turns it into a sound:

```scheme
(define noise_of (\sfx (\r (if (eq sfx CHIME) (coin r) (if (eq sfx STING) (hit r) (if (eq sfx OVER) (boom r) r))))))
```

For your own sounds, `sound` takes a wave (`square`, `triangle`, `saw` or `noise`),
a start and end frequency in Hz, a length in milliseconds and a volume in percent:

```scheme
(sound triangle 440 880 200 40 r)   ; a rising whistle
```

Headless runs can save the sound: `LINDEN_WAV=out.wav` writes everything the game
played.

## 7. Images from files

For bigger pictures, draw them in any image editor and save a PNG. `png` loads one
as a sprite:

```scheme
(define sprites (list4
  (art "...")                                  ; 0: the bee
  (art "...")                                  ; 1: a flower
  (art "...")                                  ; 2: a wasp
  (png "examples/linden/assets/hive.png")))    ; 3: the hive
```

Linden reads 8-bit and palette PNGs that aren't interlaced. A pixel that is less
than half opaque is see-through. The path is relative to where you run `lin` from,
which is the repository root in this tutorial.

## 8. In the browser

The same file runs in a web page. Build the engine for WebAssembly with the game
included (this needs Emscripten):

```bash
nix shell nixpkgs#emscripten -c web/build.sh examples/linden/garden.lin
```

Then serve `web/` with any static file server and open `linden.html`. The keyboard,
a gamepad and on-screen touch buttons all work, and sound plays after you click
Start. Images in `examples/linden/assets/` are packed into the build.

To publish your game with the repository's GitHub Pages site, add it to the
`web/build.sh` line in `.github/workflows/pages.yml`.

## Where to go next

- `examples/linden/leaves.lin` is a smaller game built the same way.
- `examples/linden/wisps.lin` is a first-person shooter whose ray caster is written
  in Lin.
- `examples/linden/three.lin` renders a 3D scene per pixel; on a machine with a GPU,
  its shader runs there.
- `examples/linden/courtyard.lin` is a 3D game on Linden's 3D engine: meshes, a
  sun with shadows, glowing orbs that light what is near them, and a light field
  baked by a shader written in Lin. The engine's section of
  `std/linden/README.md` explains how it fits together.
- `std/linden/linden.lin` lists every drawing command, sound and input, and
  `std/linden/linden3d.lin` every 3D one.
