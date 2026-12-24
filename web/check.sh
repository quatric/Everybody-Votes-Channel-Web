#!/bin/bash
# Compiles every runtime file the browser build uses, without any game. This is what CI can check:
# the full build (web/build.sh) needs your own copy of a channel.
set -euo pipefail
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
skip='gx_vulkan|audio_output_(mac|win|linux)|remote_link_(mac|win|linux|hidraw)|net_win|win_compat|^window$'
for f in recomp/runtime/*.c; do
  name=$(basename "$f" .c)
  [[ $name =~ $skip ]] && continue
  emcc -O1 -w -fno-strict-aliasing -fwrapv -fsigned-char -ffp-contract=off -pthread -DGX_WITH_OPENGL -DGX_FIRST_OPENGL \
    --use-port=sdl3 -Irecomp/runtime -c "$f" -o "$out/$name.o" || { echo "failed: $f" >&2; exit 1; }
done
bash -n web/build.sh
node --check web/args-mii.js
echo "the web runtime compiles"
