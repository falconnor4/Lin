#!/usr/bin/env bash
# examples/linden/assets/lego.sh: the Lego bulldozer as a splat pack, examples/linden/assets/lego.lsp (lego.lin's).
#
#   examples/linden/assets/lego.sh        (from the repository root, after make linden)
#
# THE MODEL: "lego" of the NeRF synthetic scenes (Mildenhall et al., 2020), rendered from the Blender model by
# Heinzelnisse (https://www.blendswap.com/blend/11490, CC-BY-NC: credit the author, not for commercial use), as
# 3D Gaussian Splatting trained it (exported by Brush), from datasets/rishitdagli/nerf-gs-datasets on Hugging Face.
# A standalone object, 173k splats: small enough for a test to draw at once, and for the browser build to carry.
#
# The .ply (41 MB) is downloaded once, checked by its SHA-256, and kept outside this directory (the browser build
# packs all of assets/); the pack (4.5 MB) is made from it.  Its frame: z up (the header's "y" is not), the base of
# the model on y = 0 in the game's frame, 1 unit a metre: a bulldozer 2.3 m long.
set -euo pipefail
cd "$(dirname "$0")/../../.."
URL=https://huggingface.co/datasets/rishitdagli/nerf-gs-datasets/resolve/main/lego/lego.ply
SHA=41a72ccffd2310054d330be2704d56da2f3b71c155bbd92bf6c555d213531710
CACHE=${XDG_CACHE_HOME:-$HOME/.cache}/lin-assets
PLY=$CACHE/lego.ply PACK=examples/linden/assets/lego.lsp
mkdir -p "$CACHE"
if ! echo "$SHA  $PLY" | sha256sum -c --status 2>/dev/null; then
  echo "lego.sh: downloading the model (41 MB)"
  curl -fsL --retry 4 -o "$PLY.part" "$URL"
  echo "$SHA  $PLY.part" | sha256sum -c --status || { echo "lego.sh: the download is not the model this pack is made from" >&2; rm -f "$PLY.part"; exit 1; }
  mv "$PLY.part" "$PLY"
fi
[ -x std/linden/splatpack ] || make -s std/linden/splatpack
std/linden/splatpack "$PLY" "$PACK" --up 0,0,1 --origin 0,0,-0.43
