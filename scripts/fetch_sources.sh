#!/usr/bin/env bash
# Fetch non-committed sources of truth and verify SHA1. Idempotent.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TP="$ROOT/third_party"
ZL_COMMIT=8a199613428f31df36acbe15b9b0474a46f38c55
ZL_BASE="https://raw.githubusercontent.com/ZalithLauncher/ZalithLauncher2/$ZL_COMMIT/LWJGL/3.3.3/libs/3.3.3"

fetch() { # url dest sha1
  if [ -f "$2" ] && echo "$3  $2" | sha1sum -c --quiet - 2>/dev/null; then return; fi
  mkdir -p "$(dirname "$2")"; curl -fsSL -o "$2.part" "$1"
  echo "$3  $2.part" | sha1sum -c --quiet - || { echo "SHA1 mismatch: $1" >&2; rm -f "$2.part"; exit 1; }
  mv "$2.part" "$2"
}

# Minecraft 1.12.2 client (from piston-meta 1.12.2.json, downloads.client)
fetch https://piston-data.mojang.com/v1/objects/0f275bc1547d01fa5f56ba34bdc87d981ee12daf/client.jar \
      "$TP/mc/1.12.2.jar" 0f275bc1547d01fa5f56ba34bdc87d981ee12daf

# ZalithLauncher2 LWJGL 3.3.3 (pinned commit)
fetch "$ZL_BASE/jsr305.jar" "$TP/lwjgl/3.3.3/jsr305.jar" 25ea2e8b0c338a877313bd4672d3fe056ea78f0d
fetch "$ZL_BASE/lwjgl-freetype.jar" "$TP/lwjgl/3.3.3/lwjgl-freetype.jar" bc32c1ac4111db8271b8d914d352ec0dfd004ff4
fetch "$ZL_BASE/lwjgl-glfw.jar" "$TP/lwjgl/3.3.3/lwjgl-glfw.jar" e464eb46d2f204a7fb12c76c9da5fc71ba14a2e5
fetch "$ZL_BASE/lwjgl-lwjglx.jar" "$TP/lwjgl/3.3.3/lwjgl-lwjglx.jar" 81ac7dd58743fe1dac133644753ffea44aed7ad1
fetch "$ZL_BASE/lwjgl-nanovg.jar" "$TP/lwjgl/3.3.3/lwjgl-nanovg.jar" 0edf38c8b85ac9dd4dab45fb87813e84d498b244
fetch "$ZL_BASE/lwjgl-openal.jar" "$TP/lwjgl/3.3.3/lwjgl-openal.jar" 0556e58827e10fa9ce656982e85f9a72d8d6f2ae
fetch "$ZL_BASE/lwjgl-opengl.jar" "$TP/lwjgl/3.3.3/lwjgl-opengl.jar" 6e2787e969103555d4112597bd8ff4bbd9371eb6
fetch "$ZL_BASE/lwjgl-shaderc.jar" "$TP/lwjgl/3.3.3/lwjgl-shaderc.jar" 20ed6a6b3b45c7a27f5d9d6390fe1adfc5e222b2
fetch "$ZL_BASE/lwjgl-spvc.jar" "$TP/lwjgl/3.3.3/lwjgl-spvc.jar" 376c2e3dbcccf08343dca85e35fd92f5a69dd626
fetch "$ZL_BASE/lwjgl-stb.jar" "$TP/lwjgl/3.3.3/lwjgl-stb.jar" b6bde702ecd330175c8a2952f63d9118ab234535
fetch "$ZL_BASE/lwjgl-tinyfd.jar" "$TP/lwjgl/3.3.3/lwjgl-tinyfd.jar" 0d9d996f609463bdc7645800ccb9bf7676ad98cd
fetch "$ZL_BASE/lwjgl-vma.jar" "$TP/lwjgl/3.3.3/lwjgl-vma.jar" 200621b736f1285daf10703d98d0345d324ba025
fetch "$ZL_BASE/lwjgl-vulkan.jar" "$TP/lwjgl/3.3.3/lwjgl-vulkan.jar" 077e69566b821b1115fd078bb04d1c9e70d41809
fetch "$ZL_BASE/lwjgl.jar" "$TP/lwjgl/3.3.3/lwjgl.jar" e6dc610bf49dba90c3676a9222bfcfaadca29a38
echo "OK: sources of truth verified"
