# Mii Channel in a browser

Wii Recomp's translated Mii Channel running as WebAssembly, in the layout of the News and
Forecast Channel web ports: the game on a worker thread, WebGL 2 for the picture, SDL3 for
sound, a page served with COOP and COEP so threads work.

    python3 -m venv web/.venv && web/.venv/bin/pip install libWiiPy     # once, to open the WAD
    web/build.sh --wad "Mii Channel.wad"                                 # or --nand <storage folder>
    python3 web/build/serve.py                                           # then open http://localhost:8000/

The build holds Nintendo's code and data: keep it on your computer, never host it.
Miis and the channel's save live in the browser's IndexedDB (/nand).

Known limits (each is a `shortcut:` in the code): no dual-source blending, early depth tests,
depth read-back or anisotropic filtering on WebGL 2; graphics run on the game's thread;
`guest_setjmp` is not supported on the web; the mouse pointer sits lower than the cursor
(not yet compared with a native run); speed in a browser has not been measured.

## Checking speed

Open the page with `?log=2` on the end of the address and look at the browser's console. Each
second it prints a `web:` line (frames drawn, time spent showing them, time spent reading the
picture back), and each frame a `frame` line. The picture is 16:9 when the console's own
setting (IPL.AR, on by default in the fresh settings file) says so.

## Shaders built before play

A new shader built in the middle of a frame holds that frame up (without the list below, the
first play-through had 829 slow frames in 5,452; with it, 74 in 6,713). The page keeps the
list of shaders the channel has drawn with in the browser's storage (`/nand/title-data`), and
builds them all before the first picture. `web/data/shaders.bin`, if it exists, is put in the
build as the starting list, so a first visit has it too. To make one, play the channel through
(gender screen and every editor tab), then copy `/nand/title-data/00010002-48414341/shaders.bin`
out of the page's file system (`Module.FS.readFile`) into `web/data/`. It holds only shader
keys, but `web/` is kept out of git like the rest of the build.

With six Miis in the plaza (made by pressing + five times) it is slower: in one 60-second run the
first half averaged about 45 frames a second (a quarter of its frames took 30 ms instead of
16.7: the game's work ran a little over a tick, and a late frame waits for the next one) and the
second half about 58. What the work is made of in those frames: about 8-9 ms of drawing
commands, 5 ms of showing the picture and the rest the game's own code. A smaller picture or less
work per draw would bring it under; neither is done.
