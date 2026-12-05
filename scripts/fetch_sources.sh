#!/usr/bin/env bash
# Fetch non-committed sources of truth and verify SHA1. Idempotent.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TP="$ROOT/third_party"
ZL_COMMIT=8a199613428f31df36acbe15b9b0474a46f38c55
ZL_RAW="https://raw.githubusercontent.com/ZalithLauncher/ZalithLauncher2/$ZL_COMMIT/ZalithLauncher"
ZL_RT="$ZL_RAW/src/main/assets/app_runtime/lwjgl/3.3.3"

fetch() { # url dest sha1
  if [ -f "$2" ] && echo "$3  $2" | sha1sum -c --quiet - 2>/dev/null; then return; fi
  mkdir -p "$(dirname "$2")"; curl -fsSL -o "$2.part" "$1"
  echo "$3  $2.part" | sha1sum -c --quiet - || { echo "SHA1 mismatch: $1" >&2; rm -f "$2.part"; exit 1; }
  mv "$2.part" "$2"
}

# Minecraft 1.12.2 client (from piston-meta 1.12.2.json, downloads.client)
fetch https://piston-data.mojang.com/v1/objects/0f275bc1547d01fa5f56ba34bdc87d981ee12daf/client.jar \
      "$TP/mc/1.12.2.jar" 0f275bc1547d01fa5f56ba34bdc87d981ee12daf
# Realms library of 1.12.2 (piston-meta 1.12.2.json SHA1 832d95b9..., libraries: com.mojang:realms:1.10.22);
# calls GL directly, so it is scanned with the client jar (decision D50)
fetch https://libraries.minecraft.net/com/mojang/realms/1.10.22/realms-1.10.22.jar \
      "$TP/mc/realms-1.10.22.jar" bd0dccebdf3744c75f1ca20063f16e8f7d5e663f

# ZalithLauncher2 LWJGL 3.3.3 runtime, exactly as shipped to the game (decision D2)
fetch "$ZL_RT/lwjgl-3.3.3-merged-modules.jar" "$TP/lwjgl/3.3.3/lwjgl-3.3.3-merged-modules.jar" d3793a70e37aed7f9d172359f925c6aa2cfd6be7
fetch "$ZL_RT/lwjgl-freetype.jar" "$TP/lwjgl/3.3.3/lwjgl-freetype.jar" bc32c1ac4111db8271b8d914d352ec0dfd004ff4
fetch "$ZL_RT/lwjgl-lwjglx.jar" "$TP/lwjgl/3.3.3/lwjgl-lwjglx.jar" 81ac7dd58743fe1dac133644753ffea44aed7ad1
fetch "$ZL_RT/lwjgl-nanovg.jar" "$TP/lwjgl/3.3.3/lwjgl-nanovg.jar" 0edf38c8b85ac9dd4dab45fb87813e84d498b244
fetch "$ZL_RT/lwjgl-openal.jar" "$TP/lwjgl/3.3.3/lwjgl-openal.jar" 0556e58827e10fa9ce656982e85f9a72d8d6f2ae
fetch "$ZL_RT/lwjgl-shaderc.jar" "$TP/lwjgl/3.3.3/lwjgl-shaderc.jar" 20ed6a6b3b45c7a27f5d9d6390fe1adfc5e222b2
fetch "$ZL_RT/lwjgl-spvc.jar" "$TP/lwjgl/3.3.3/lwjgl-spvc.jar" 376c2e3dbcccf08343dca85e35fd92f5a69dd626
fetch "$ZL_RT/lwjgl-stb.jar" "$TP/lwjgl/3.3.3/lwjgl-stb.jar" b6bde702ecd330175c8a2952f63d9118ab234535
fetch "$ZL_RT/lwjgl-tinyfd.jar" "$TP/lwjgl/3.3.3/lwjgl-tinyfd.jar" 0d9d996f609463bdc7645800ccb9bf7676ad98cd
fetch "$ZL_RT/lwjgl-vma.jar" "$TP/lwjgl/3.3.3/lwjgl-vma.jar" 200621b736f1285daf10703d98d0345d324ba025
fetch "$ZL_RT/lwjgl-vulkan.jar" "$TP/lwjgl/3.3.3/lwjgl-vulkan.jar" 077e69566b821b1115fd078bb04d1c9e70d41809
fetch "$ZL_RT/lwjgl.jar" "$TP/lwjgl/3.3.3/lwjgl.jar" e6dc610bf49dba90c3676a9222bfcfaadca29a38

# LWJGL 3.3.3 Android natives; only arm64-v8a is extracted (decision D5)
fetch "$ZL_RAW/libs/lwjgl-3.3.3-natives-release.aar" "$TP/lwjgl/3.3.3/lwjgl-3.3.3-natives-release.aar" 8fece7f9aaf08fa021003d15c80b8a0da3464da6
python3 -I - "$TP/lwjgl/3.3.3/lwjgl-3.3.3-natives-release.aar" "$TP/lwjgl/3.3.3/natives/arm64-v8a" <<'PY'
import os, sys, zipfile
src, dst = sys.argv[1], sys.argv[2]; os.makedirs(dst, exist_ok=True)
pre = 'assets/app_runtime/lwjgl/3.3.3/natives/arm64-v8a/'
with zipfile.ZipFile(src) as z:
    for i in z.infolist():
        if i.filename.startswith(pre) and i.filename.endswith('.so'):
            with open(os.path.join(dst, i.filename[len(pre):]), 'wb') as f: f.write(z.read(i))
PY
# OpenGL 3.0 specification (decision D48): default state values and GL semantics
GL_REG_COMMIT=6af574a14089ccfee87efe230ebcdd8742859813
fetch "https://raw.githubusercontent.com/KhronosGroup/OpenGL-Registry/$GL_REG_COMMIT/specs/gl/glspec30.pdf" \
      "$TP/khronos/glspec30.pdf" 9d20fb0d25b0658afdb26943ffa1871499463db4
echo "OK: sources of truth verified"
