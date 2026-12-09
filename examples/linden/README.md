# Linden games

Games written with [Linden](../../std/linden/README.md), the game engine in Lin's
standard library. Build everything, then run a game from the repository root:

```bash
make all
./lin examples/linden/leaves.lin
```

| Game | What it shows |
|------|---------------|
| `leaves.lin` | A complete 2D game in about 80 lines: move a basket to catch falling leaves |
| `garden.lin` | The [tutorial](../../docs/linden-tutorial.md) game: sprites, a PNG, sound, lives and a score |
| `moss.lin` | A grid game whose clearing is a vector in the world: walk to plant moss, keep the frost away; try it with `LINDEN_REWIND=120` |
| `wisps.lin` | A first-person shooter whose ray caster is written in Lin |
| `three.lin` | A 3D scene rendered per pixel by a shader written in Lin, on the GPU where there is one |
| `courtyard.lin` | A 3D game on the 3D engine: meshes, a baked light field, orbs to gather |
| `splatyard.lin` | The static world as Gaussian splats (ground, walls), a moving mesh lit by the light field and shadowing them |
| `assets/` | Images the games load; the browser build packs them in |

Headless runs, scripted keys, screenshots and the browser build are described in
the [engine's README](../../std/linden/README.md#running).
