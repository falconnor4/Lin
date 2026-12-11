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
| `lego.lin` | A model as 172k Gaussian splats, the Lego bulldozer, turning on its stand; run `assets/lego.sh` first to download and convert it |
| `assets/` | Images and splat packs the games load; the browser build packs them in |

Headless runs, scripted keys, screenshots and the browser build are described in
the [engine's README](../../std/linden/README.md#running).

The Lego bulldozer in `lego.lin` is "lego" of the NeRF synthetic scenes, from
the Blender model by Heinzelnisse
([blendswap.com/blend/11490](https://www.blendswap.com/blend/11490)). It is
licensed CC-BY-NC: credit the author, and don't use it commercially.
`assets/lego.sh` downloads it once, checks it by its SHA-256 and converts it.
The model comes as 3D Gaussian Splatting trained it, from
[datasets/rishitdagli/nerf-gs-datasets](https://huggingface.co/datasets/rishitdagli/nerf-gs-datasets).
