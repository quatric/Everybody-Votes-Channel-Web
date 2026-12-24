#!/bin/bash
# Builds a channel (the Mii Channel, Everybody Votes, ...) for a browser from your own copy of it.
#
#   web/build.sh --wad "Mii Channel.wad" [--out web/build] [--work recomp/build-web] [--name "Mii Channel"] [--mii file]
#   web/build.sh --nand <Wii storage folder with the channel installed>     (skips opening a WAD)
#
# Needs Emscripten (emcc), python3, and for --wad libWiiPy in web/.venv (web/tools/extract_wad.py).
# The result in the output folder holds Nintendo's code: keep it on your computer.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=web/build WAD="" NAND="" WORK=recomp/build-web NAME="Mii Channel" MII="" NEEDS_MII=""
while [ $# -gt 0 ]; do
  case "$1" in
    --wad) WAD="$2"; shift 2 ;;
    --nand) NAND="$2"; shift 2 ;;
    --out) OUT="$2"; shift 2 ;;
    --work) WORK="$2"; shift 2 ;;  # One per channel, so their generated code never mixes.
    --name) NAME="$2"; shift 2 ;;
    --needs-mii) NEEDS_MII="$2"; shift 2 ;;  # For a channel that needs a Mii: the address of the Mii Channel's page, linked from a note.
    --mii) MII="$2"; shift 2 ;;  # A file with one Mii in hex (web/data/mii-default.hex): a console that starts with it.
    *) echo "unknown option $1" >&2; exit 1 ;;
  esac
done
[ -n "$WAD$NAND" ] || { echo "give --wad <file> or --nand <folder>" >&2; exit 1; }
command -v emcc >/dev/null || { echo "emcc (Emscripten) isn't on the path" >&2; exit 1; }
PY=python3; [ -x web/.venv/bin/python ] && PY=web/.venv/bin/python
# $WORK holds the generated code, which includes ../../runtime, so it has to sit two folders down from recomp/.
mkdir -p "$WORK" "$OUT"

if [ -n "$WAD" ]; then
  rm -rf "$WORK/nand"
  $PY web/tools/extract_wad.py "$WAD" "$WORK/nand"
  NAND="$WORK/nand"
fi

# The translator reads the channel's program; its C comes out as parts the compiler takes one by one.
TMD=$(ls "$NAND"/title/000100??/????????/content/title.tmd) && [ "$(echo "$TMD" | wc -l)" -eq 1 ] || { echo "expected one channel under $NAND/title" >&2; exit 1; }
LOW=$(basename "$(dirname "$(dirname "$TMD")")"); HIGH=$(basename "$(dirname "$(dirname "$(dirname "$TMD")")")")
$PY recomp/translate/prepare_title.py "$NAND" $HIGH $LOW "$WORK/disc"
if [ ! -f "$WORK/generated/title.c" ] || [ "$WORK/disc/sys/main.dol" -nt "$WORK/generated/title.c" ]; then
  $PY recomp/translate/emit.py "$WORK/disc/sys/main.dol" "$WORK/generated" --all-code --virtual-bluetooth
fi

# Only the channel's own files go to the page: its program and contents, not a whole NAND.
$PY web/tools/pack_title.py "$NAND" "$WORK/base"
# The shaders a play-through recorded (web/data/shaders.bin, see web/README.md), built before the first picture.
if [ -f "web/data/shaders-$HIGH$LOW.bin" ]; then
  mkdir -p "$WORK/base/title-data/$HIGH-$LOW"
  cp "web/data/shaders-$HIGH$LOW.bin" "$WORK/base/title-data/$HIGH-$LOW/shaders.bin"
fi

# Tables the console reads, made into C.
mkdir -p "$WORK/data"
for pair in dsp_coef:dsp_coef.bin dsp_rom:dsp_rom.bin font_japanese:font_japanese.bin font_western:font_western.bin; do
  $PY recomp/translate/embed.py "recomp/runtime/data/${pair#*:}" "$WORK/data/data_${pair%%:*}.c" "data_${pair%%:*}"
done

FLAGS="-O2 -w -fno-strict-aliasing -fwrapv -fsigned-char -ffp-contract=off -pthread -DGX_WITH_OPENGL -DGX_FIRST_OPENGL --use-port=sdl3 -Irecomp/runtime -I$WORK/generated"
SKIP='gx_vulkan|audio_output_(mac|win|linux)|remote_link_(mac|win|linux|hidraw)|net_win|win_compat|^window$'
mkdir -p "$WORK/obj"
{ ls recomp/runtime/*.c | while read -r f; do b=$(basename "$f" .c); [[ $b =~ $SKIP ]] || echo "$f"; done
  ls "$WORK"/generated/*.c "$WORK"/data/*.c; } > "$WORK/sources.txt"
export FLAGS WORK
# Each source compiles to an object named for its folder and file, once, and again only if it changed.
compile() {
  src="$1"; obj="$WORK/obj/$(basename "$(dirname "$src")")_$(basename "$src" .c).o"
  if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ] || [ recomp/runtime/cpu.h -nt "$obj" ] || [ recomp/runtime/guest_memory.h -nt "$obj" ]; then
    emcc $FLAGS -c "$src" -o "$obj" || { echo "failed: $src" >&2; exit 1; }
  fi
}
export -f compile
xargs -P "$(sysctl -n hw.ncpu 2>/dev/null || nproc)" -I{} bash -c 'compile {}' < "$WORK/sources.txt"

mkdir -p "$OUT/site"
{ echo "Module[\"newMii\"] = \"$([ -n "$MII" ] && tr -d '[:space:]' < "$MII")\";"; echo "Module[\"needsMii\"] = \"$NEEDS_MII\";"; } > "$WORK/seed.js"
emcc "$WORK"/obj/*.o ${LINK_EXTRA:-} -O2 -pthread -sASYNCIFY -sPROXY_TO_PTHREAD -sPTHREAD_POOL_SIZE=8 \
  -sINITIAL_MEMORY=1073741824 -sSTACK_SIZE=2097152 \
  --use-port=sdl3 -sFULL_ES3 -sOFFSCREEN_FRAMEBUFFER=1 -lidbfs.js -sFORCE_FILESYSTEM=1 \
  -sEXPORTED_RUNTIME_METHODS=FS,IDBFS,callMain -sENVIRONMENT=web,worker \
  --shell-file web/shell.html --pre-js "$WORK/seed.js" --pre-js web/data/regions.js --pre-js web/args-mii.js \
  --preload-file "$WORK/disc@/disc" --preload-file "$WORK/base@/base" \
  -o "$OUT/site/index.html"
sed -i.bak "s|@NAME@|$NAME|" "$OUT/site/index.html" && rm "$OUT/site/index.html.bak"
cp web/serve.py "$OUT/serve.py"
echo "built: python3 $OUT/serve.py   then open http://localhost:8000/"
