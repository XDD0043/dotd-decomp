# dotd on the web (WebAssembly + WebGL2)

The same game code as the native build, compiled with Emscripten to wasm32 and drawn with WebGL2. The page holds
only the game code: the game's files are read from your own `PS3_GAME/USRDIR` on disk, as they are, through the
small local server here. Nothing is converted, packed or copied.

## Build and run

```
build_wasm.bat          (repo root; = work\build_wasm.cmd)   ->  dotd\build\wasm\{dotd.js, dotd.wasm, index.html, serve.py}
run_wasm.bat            (repo root)                          ->  serves it on http://localhost:8080/ and opens Chrome
```

- **Toolchain:** the Emscripten SDK in `toolchain\emsdk` (git-ignored). To fetch it again:
  `git clone https://github.com/emscripten-core/emsdk toolchain\emsdk`, then in that folder `emsdk install latest`
  and `emsdk activate latest`. Built and tested with Emscripten 7.0.0. `work\build_wasm.cmd` sets the environment
  itself (`EMSDK`, which the `wasm` CMake preset's toolchain file path uses); nothing is added to the system PATH.
- **Game files:** `serve.py --usrdir PATH`; without it `DOTD_USRDIR`, then the `usrdir` of a `dotd.ini` (current
  folder, the build folder, the native build folders). `EBOOT.elf` must be in that folder, as for the native build
  (the Cg shader sources are read from it).
- **Options:** URL parameters become command-line options: `http://localhost:8080/?fps=0&lang=3` is
  `dotd --fps 0 --lang 3`. `fps=0` runs one game frame per browser animation frame (the display's refresh, with the
  60 Hz timing calculation of `platform/fps.h`). **The page starts the game with `--fps 0`** unless the address
  says `?fps=N` or the "60 fps cap" box was ticked on an earlier visit: the web build's default is the display's
  rate, not the native build's 60.
- **60 fps cap** (a check box, off by default): off, every animation frame is a game frame; on, 60 a second as on
  the PS3. It switches while the game runs (`dotd_web_set_fps` -> `platform::SetFps`: the pacing and the 60 Hz
  timing calculation change between two frames; the game keeps its speed) and is kept in the browser for the next
  visit. The native build has the same switch on F2 (and `--fps 0` / `fps = 0` at the start, as before; its
  default stays 60).
- **Vsync** (a check box, on by default; `?novsync` starts with it off): on, the game's frames are the browser's
  animation frames, so without the cap the game runs at the display's refresh rate. Off, the page runs the
  frames from its own queue (`index.html`, "vsync"): without the cap as fast as the game goes (at most 1000
  frames a second: a menu alone ran 13,000), with it the 60 fps grid from a 1 ms timer. The browser still shows
  one picture per refresh; the others are made and dropped. Kept in the browser like the cap. Not measured on a
  phone (a 120 Hz one should show 120 with vsync on and more with it off).
- **Resolution** (2026-11-27; a drop-down list on a desktop, < > in a touch screen's menu; 1280x720 by default):
  the game's pixels and the canvas's, from 16:9 sizes (640x360 and 960x540 always, for a slow GPU: fewer pixels drawn,
  2026-11-28; 1280x720, 1600x900, 1920x1080, 2560x1440, 3200x1800, 3840x2160, 5120x2880, 7680x4320) up to what the screen has (`screen` size times `devicePixelRatio`; Chrome's page zoom above
  100 % inflates that), plus the largest 16:9 picture the screen holds when it is none of them (marked "screen"). At
  16:9 the game keeps its 1280x720 frame buffer (the native `--resolution`, top README), so a choice switches while
  the game runs (`dotd_web_set_resolution` -> `gfx::SetPixelSize` + `sdl::SetWindowSize`) and play is unchanged.
  Kept in the browser for the next visit (a smaller screen then gets the largest that fits, the stored choice
  stays). Not full screen, the canvas is as wide as its pixels are on the screen while the page has room for it and
  the bar, never narrower than its old 1280 page pixels; full screen it is fitted as before. `?resolution=WxH` in the
  address goes first and is not changed by the page (another aspect works there: the game's frame buffer changes as
  natively, and the fitted canvas keeps that aspect).
- **Anti-aliasing** (2026-11-27): `?msaa=4` and `?fxaa=1` in the address, the native `--msaa` / `--fxaa` (top README,
  "Anti-aliasing"; off by default as on the PS3). WebGL 2 allows the browser's MAX_SAMPLES (8 in desktop Chrome, often
  4 on phones). With MSAA, alpha-to-coverage smooths the cut-out leaves and grass (`?alpha-to-coverage=0` turns it off).
  No control on the page yet; the native F3 / Shift+F3 / Ctrl+F3 keys are not read here.
- **Full screen:** the "Full screen" check box puts the whole page full screen and fits the picture to the screen
  (below, "Phones").
- What is on or off on the page is a check box (full screen, the 60 fps cap, vsync, the log); "Delete downloaded data"
  is a button, and only on the desktop page (on a phone it is too easy to hit).
- **Frame rate counter:** the presented frame rate is drawn in the top right corner of the picture, in the game's
  own font through its own text drawing (`DrawFpsCounter`, CManager2d.cpp). On by default here, `?show-fps=0`
  turns it off; the native build has it too (`--show-fps`, `show_fps = 1` in dotd.ini; off by default).
- **Runs in a hidden window:** `?DOTD_WEB_TICKER=1` takes the animation frames from a worker's timer (a browser
  runs a hidden page's frames and timers once a second), for automated tests.
- **Debug aids:** a URL parameter named `DOTD_...` is an environment variable, as for the native build:
  `?DOTD_GFX_STATS=600` logs frame statistics and every long frame with what it spent ("gfxstats hitch", and
  "web: the game frame took ... of which ... waiting for file reads"); `?DOTD_SHADER_LIST=off` runs without the
  shader variant list; `?DOTD_SHADER_SALT=word` makes every shader new to the browser's shader cache (the timings
  of a first visit). The log is in the browser's console (the page's "Show log" box was removed on 2026-11-28; `?diag` still sends it).
- **Input:** the same as the native build (SDL: keyboard in RPCS3's default layout, gamepads through the browser's
  Gamepad API), and a pad drawn on a touch screen ("Phones"). Click the page once so the browser lets the sound
  start.
- The window's title is not rewritten with the frame rate any more (the native window's still is): the page
  keeps its title, the counter in the picture stays.
- **A first full build** compiles about 1000 files (a few minutes); the link takes under a minute.
  `-DDOTD_WEB_LINK_OPT=-O1` (through `DOTD_WASM_CMAKE_ARGS` before the first configure) links faster.

## Phones (2026-11-18): the picture fitted to the screen, a pad on the touch screen

On a device whose main pointer is a finger (`(pointer: coarse)` with touch points; `?touch=1` / `?touch=0` says
so by hand, for example to try it on a desktop) the page changes (`index.html`, the `body.fit` and `body.touch`
styles and the "pad" script):

- **The picture** is the largest 16:9 that fits the screen, centred (at the top in portrait), with nothing else
  on the page: the status and download lines lie over its bottom edge, the buttons that were under it are a
  panel behind the &#9776; button. The game still renders at its own 1280x720: the page only scales the canvas.
  (SDL takes a canvas that CSS sizes when the window is created for a window of that CSS size and would render
  at 693x390 on a phone: the scaling style applies after `main()` made the window, `body.sized`.)
- **Full screen** is the default: the "Full screen" box in the panel is ticked, and while it is, any tap that
  finds the page out of full screen asks the browser for full screen and landscape (Android; a browser only lets
  a page ask from a tap, so the page cannot open in full screen by itself). Unticking the box is kept for the
  next visit. The page's own full-screen events are kept from SDL, which would give the canvas the
  screen's resolution. An iPhone has no full screen for pages: there, and anywhere else, "Add to Home Screen"
  opens the page without the browser's bars (`manifest.webmanifest`: display fullscreen, landscape; `icon.svg`).
- **The pad** is a DualShock 3 laid out for two thumbs:

  | On the screen | Pad | In the game |
  |---|---|---|
  | left half: a stick that starts where the thumb lands | left stick (analog) | move; menus |
  | right half, the same | right stick | camera |
  | four round buttons, bottom right (`btn-*.png`, half transparent) | &#9651; &#9675; &#10005; &#9633; | attacks, grab, jump; &#10005; accepts and &#9675; goes back in menus |
  | L1 over L2 at the top left edge, R1 over R2 at the top right | shoulders | block, switch dragon, element (R2) |
  | small cross under L2 | d-pad | choose the element; menus |
  | SELECT, &#9776;, START at the top | select, the page's panel, start | pause |

  L3 / R3 have no button (the game does not need them). A stick is at full deflection 13 (camera: 16) hundredths
  of the screen's short side from where the thumb landed, with a small dead zone. Past that the move stick's base
  stays where the thumb landed (full deflection, the knob on the rim; the user found a base that follows the thumb
  uncomfortable: holding forward dragged it ever further out, 2026-11-19); the camera stick's base follows the
  thumb. Several buttons and both sticks work at once (pointer events, one capture per finger).
- **A real pad** (a DualShock over Bluetooth or USB, any pad the browser's Gamepad API knows): the drawn pad
  goes away but for the &#9776; button, and comes back when the last real pad is disconnected. A browser tells a
  page about a pad at its first button press, so the drawn pad is there until then.
- **Into the game:** the page keeps the pad as CellPadData words and calls `dotd_web_touch` when they change;
  `sdl::SetTouchPad` / `ReadTouch` (app.cpp) merge them into port 0 like the keyboard, with the pressure words.
- **Checked** in the browser pane at 844x390 and 390x844 with `?touch=1`: the canvas stays 1280x720 and is shown
  693x390 with no page scroll; START, &#10005;, the d-pad and the left stick drive the front end into LVL010's first
  fight; both sticks send their values; the frame rate cap switches while the game runs. **Not checked on a real phone:**
  the full-screen request, the orientation lock, the home-screen app, the feel of the sticks, the speed.
- **Textures on a GPU without S3TC (2026-11-19):** most phone GPUs lack S3TC (a Xiaomi with an Adreno 730 offers
  ASTC, ETC2 and ETC1). Where the browser has ASTC, each DXT texture is rewritten as ASTC 4x4 where the level file is
  read (the loader thread, with up to 3 helper threads for large mip levels), and the loading screen only uploads it:
  a quarter of the RGBA8 bytes it uploaded before, and the GPU reads 4 to 8 times less memory per texel. No search:
  each DXT block becomes one ASTC block directly (`platform/gfx/texture_transcode.h`, the block layout by ARM's
  astc-encoder, `thirdparty/README.md`). Against the RGBA8 decode, on LVL010's 5.2 M blocks
  (`tests/astc_transcode_test.cpp`, every block decoded by astc-encoder): DXT1 and the DXT5 blocks of one alpha
  within 2 of 255 per channel; the DXT5 blocks of varying alpha (64 %) keep 4 alpha levels instead of 8: colour
  within 4, alpha 3.9 off on average (1.7 % of their texels more than 16). 63 ns a block natively with the helpers,
  97 ns in wasm on this PC. A desktop with S3TC is unchanged; `DOTD_ASTC=0` in the address keeps the RGBA8 path,
  `DOTD_ASTC=bench` (a GPU with S3TC) transcodes and times without using the result.
- **Half precision (2026-11-19, `?DOTD_FP16=1`, off by default):** the PS3 game compiles its pixel shaders with
  `-fastprecision -fastmath` (`ShaderGen_BuildCompilerArgs_maybe` 0xfe518 -> the built-in Cg compiler, profile
  `sce_fp_rsx`): float maths at the RSX's 16-bit precision. With the switch the translated pixel GLSL gets
  `precision mediump float` (phone GPUs run it at twice the rate; desktops ignore it) and stays `highp` for the
  varyings, every struct field, every `vec2` (the uber-shader's texture coordinates, its helpers take them as
  `float2`), every uniform but a list of colours and directions, and every uniform the vertex stage shares
  (`cg_program.cpp`, `PixelAtHalfPrecision`). Integers and samplers stay `highp`. Measured on the Adreno 730 phone
  in LVL010's slow spot: no gain (28 fps with and without). `DOTD_ALPHATEST=0` (a measurement only: no alpha-test
  `discard` in any pixel shader, cut-outs draw solid) gained nothing either (~28-29 fps, both switches on): the cost
  is the visible world pixels' shading itself, not precision, early depth rejection or the draw order.
- **Light arrays (2026-11-28, on by default on the web, `?DOTD_SCALARIZE=0` turns it off; natively off, `=1` on):**
  with it the Adreno 730 runs LVL010's arena at the display's 120 fps (vsync bound), 25-37 fps without. LVL010 ran at ~100 fps on
  the Adreno 730 in the first fight and at 25-37 fps in the arena after its cutscene. The cause test there: stage 5
  off 93 fps, its pixel shading rejected ("no shading") 86, 1x1 textures no gain, so ~28 ms of the ~40 ms frame is
  the opaque world's pixel shaders. The variant statistics (`DOTD_VARIANT_STATS`, gpuprof.h) on the replay of capture G
  show why only there: the opaque world covers about the same pixels in both places (1.5-2.5 screens a frame), but the
  fight's world draws with a variant without point lights and the arena's with `PointLight=1`. That variant only adds
  a few instructions (a distance, an attenuation, a dot product, one more read of the diffuse texture), and it brings
  arrays into the pixel shader: the input `v_m_af4LightTS[1]`, copied into a struct, and the global
  `g_af4PointLight[1]`, written and read in loops of one. Adreno's compiler is known to put such arrays in slow memory.
  The switch (`platform/gfx/glsl_scalarize.h`) unrolls the loops with a literal count and writes every such array as
  plain variables (`name_0`, `name_1`, ...) in both stages; uniform arrays and the bone palette stay. Checked natively
  on the whole capture G replay (85,080 frames hashed per 80x80 tile): 786 frames have a tile that differs, and the six
  of them captured as pictures differ in at most 11 pixels by 1/255 (rounding from the reordered maths); all 399
  variants built, none kept an array.
- **Rewrites for other phone GPUs (2026-11-28, all off by default, URL parameters; not measured on a phone yet):**
  an audit of the translated GLSL for constructs simpler compilers (ARM Mali first) handle badly
  (`work/scratch-mobile-shaders/report.md`) gave three equivalent rewrites (`platform/gfx/glsl_mobile.h`):
  `?DOTD_DISCARD_SPLIT=1` draws every mesh whose alpha test cannot change anything (95 % of LVL010's mesh draws: the
  opaque queues' function 8) with a twin program without the alpha-test tail, so those pixel shaders have no
  `discard` (Mali then keeps Forward Pixel Kill and early depth updates, which the far-to-near opaque order needs);
  `?DOTD_TRIM_VARYINGS=1` passes the texture coordinates as a vec2 instead of a vec4 whose `.zw` are always 0;
  `?DOTD_UNROLL_SKIN=1` unrolls the skinning loop. On the capture G replay: the trim and the unroll bit-identical on
  all 85,080 frames, the split 18 pixels by 1/255 in 3 frames.
- **Wide screen (2026-11-28, the menu's "Wide screen" box; on by default on a touch screen):** a screen wider than
  16:9 (the user's phone: 3200x1440, 20:9) gets a picture of its shape instead of bars at the sides. The page starts
  the game with `--resolution` at 720 rows and the screen's shape (the width a multiple of 4, at most 12:5: 20:9 ->
  1600x720), and the resolution list then holds sizes of that shape (800x360, 1200x540, 1600x720, ..., 3200x1440), which
  still switch live. On a touch screen the shape is the page's own in full screen, not the screen's: the game waits for
  the first tap ("Tap the screen to start"), which asks for full screen and landscape, and starts once the page's size
  has been still for 0.4 s (3 s at most). A phone keeps its camera cutout out of the page: on the user's 3200x1440
  phone the screen's 20:9 picture had bars above and below, the page being about 3062x1440 (checked in the pane with
  a 708x333 view: 1532x720, filling it). A game that starts in full screen made SDL leave it (SDL_ShowWindow applies
  the window's flags: SDL_SetWindowFullscreen(false) -> emscripten_exit_fullscreen), so the phone fell back to
  portrait and needed a second tap; the page owns full screen and drops every exit but its own "Full screen" box's. That is the original engine on a wider frame buffer (`device.h` ScreenSizeFor): the camera widens
  the view and culls for it, the HUD keeps its height and stays in the corners, videos keep 16:9 with bars. The shape
  is fixed at the start, so the box takes effect after a reload. Not the PS3's exact frames: glows in view draw from
  the shared random numbers. The capture G replay at 1600x720 (newgame_test, `DOTD_RESOLUTION`, the recording's
  random numbers fed) gives the same check results as at 1280x720, and its pictures at the fight, the catacombs and
  the arena show nothing missing at the edges. `?resolution=WxH` in the address still overrides it.
- **Still open for phones:** the page asks for 1 GB of wasm memory at the start; the video decoding speed (above).

### Trying it on a phone without a host

`run_wasm_phone.bat` serves the site folder to the local network (`serve.py --site ... --lan`) and prints the
address, for example `http://192.168.1.20:8081/`. Windows asks once whether Python may accept connections: allow
it for private networks. While it runs, every device on the network can fetch the folder.

A browser only gives a page threads (which the game needs) and a service worker on a "secure" address: https,
or localhost. A plain `http://192.168...` address is neither, and the page then says it must be opened through
serve.py. Two ways round it, both for Chrome on Android:

- **Mark the address as secure:** on the phone open `chrome://flags/#unsafely-treat-insecure-origin-as-secure`,
  enter the printed address (with `http://` and the port), set the flag to Enabled, relaunch Chrome, open the
  address. Take the entry out again afterwards.
- **Or forward the port over USB:** with USB debugging on and the phone plugged in, open `chrome://inspect` in
  the desktop Chrome, "Port forwarding", port 8081 -> `localhost:8081`; the phone then opens
  `http://localhost:8081/`, which is secure as it is (`--lan` is not needed for this).

An iPhone has neither: Safari needs a real https address (a host, or a certificate the phone trusts). Not tried
with a phone from here: only that the folder is reachable on the network address.

## Download mode (2026-11-18): the game's files sent by the site

The mode above reads your own USRDIR. A web site's players have no files, so in download mode the level data is
downloaded, kept in the browser and fetched ahead level by level; nobody waits for more than one level's worth.

```
pack_wasm.bat             ->  dotd\build\web-data\  the pack (pack.py: about 12 minutes for the level data, 55 for
                              the videos, 1 for the music), then
                              dotd\build\site\      the folder a static host serves (make_site.py): 828 files, 3.2 GB
run_wasm_download.bat     ->  http://localhost:8081/  serves that folder as a host would (add --rate 50 to send the
                              data over one 50 Mbit/s line, --no-range to answer like a host without range requests)
```

**What is sent how** (`pack.py`; measured on the whole disc):

| Files | On the disc | Sent |
|---|---|---|
| Level data, localisation, speech, cinematic streams (`.KP3`, `SPEECH/*.RWS`, `.KCS`) | 3130 MB | downloaded as zstd blobs: 1634 MB, 1496 MB with the differences; about 1370 MB over a whole playthrough in one language |
| Videos (`.VID`: Bink, 8 to 10 Mbit/s) | 3966 MB | re-encoded (the one lossy step, see "Videos"): 672 MB with one voice language, 1.5 Mbit/s on average; streamed by ranges or fetched ahead into the store |
| Music (`MUSIC/*.RWS`: PCM, 1.5 Mbit/s) | 1547 MB | re-encoded (the other lossy step, see "Music"): 140 MB, 0.15 Mbit/s; streamed while it plays |
| `EBOOT.BIN`, `Shader/` | 86 MB | left out (the port does not read them) |
| `EBOOT.elf` | 12 MB | replaced by zeros of the same size holding only the two Cg shader source texts the renderer reads (40 KB sent): the site ships no executable |

- A file is one zstd frame (level 19, with a checksum). Files with the same content are one blob (each level folder
  holds the same localisation files).
- **Differences:** a level's main file is also compressed against the previous level's, a sector against the
  sector before it (the first against the level's main file); kept when at least 10% smaller. The browser takes
  the difference when it has the base. LVL020: 60 MB alone, 41 MB as a difference; zstd level 15 finds more of a
  far base than 19 does, so both are tried.
- **Before a level can be played** (main file, first sector, its small files): the menu 26 MB; then 126, 74, 95,
  120, 125, 114, 117, 103, 147, 98 and 56 MB for LVL010 .. LVL120. The later sectors (up to 34 MB) follow.

**Videos** (`pack_video.py`, called by `pack.py`; needs an `ffmpeg` with libvpx-vp9 on the PATH or `--ffmpeg`,
else, or with `--video-crf 0`, the videos stay as they are and are streamed at their 8 Mbit/s):

- The disc's 50 videos are 61 minutes of Bink 1 at 8 Mbit/s; the 23 story scenes (1280x544) also carry eleven
  audio tracks in every frame (music and effects, then a voice track per language: 0.12 to 0.25 Mbit/s each), of
  which the game plays two.
- **The picture** is re-encoded as VP9 at a constant quality (`--video-crf`, default 34; two passes; 55 minutes on
  16 threads). On a 20 s action sample of PS3_026: crf 30 gives 2.35 Mbit/s (VMAF 95.9 against the Bink
  picture), 36 gives 1.33 (92.6), 42 gives 0.76 (87.3); 36 and the source were compared by eye. The source's
  keyframes stay keyframes (the menu background loops by jumping to them).
- **The audio** is the disc's own Bink audio, copied packet for packet. The first track stays in the video's
  frames; every other track is a file of its own next to it (`PS3_019.VID.A01` ..), so only the voice language in
  use is fetched.
- **The file** ("DVP9", described in `pack_video.py`) keeps Bink's layout, so the game's player
  (`platform/video/bink.cpp`) reads both; the picture goes to FFmpeg's VP9 decoder (`thirdparty/ffmpeg-bink`).
- **Decoding is on a thread of its own**, up to 12 frames ahead, with the file reads: the game's frame only copies
  a finished picture. When a frame is not there in time (a slow device or connection), the game keeps the last
  one and the video's clock starts again from the late frame, so picture and sound stay together. Before a
  video's first picture is there (one to five frames at every start, more on a slow connection) the game already
  draws the video: its planes start as a black picture (`PS3Video_CreateFrameBuffers`), else that was a green
  screen (planes of zeros). One 1280x720
  frame takes 2.5 ms here in Chromium (2.9 ms without wasm SIMD, which the decoders are built with); that is a
  desktop: **not measured on a phone**, where the two 50 fps backgrounds of the front end are the tight ones.
- **The front end's music is video sound:** the game starts no music stream before a level; what plays on the
  logos and the title screen is those videos' own audio track. It was silent on most starts for a few hours
  (2026-11-18): the game rewinds a video it has just opened, the thread had usually decoded frame 1 by then, and
  a jump to the frame the decoder already holds decoded nothing, so no frame's sound was ever read again. A jump
  now decodes its target again. Checked by measuring the page's audio output: 0.000 on the logos and the title
  before, 0.05 to 0.3 after, on two starts; about 0.03 on the main menu (not listened to).
- **Sound and the browser's autoplay rule:** a page that has had no click or key press may not make a sound (a
  gamepad button does not count), and what the game plays until then is lost. The page says so under the picture
  while it lasts and starts the sound with the first click or key.
- **In the browser** a video is never waited for: it plays from the store when `pack-worker.js` fetched it ahead,
  and is streamed by ranges from `pack/video/<path>` otherwise. Fetched ahead: right after the boot set, the
  front end's videos in the order they play (loading strip, four logos, title and menu backgrounds: 26 MB) and
  the one-second strips; then always the story scene after the furthest one played (the first one before any),
  with its voice track. The 73 names are all in GAME.KP3, not in the levels, so "next" is the files' order.
  On a connection measured below 8 Mbit/s the downloads that fetch ahead stand still while a video is streamed.

**Music** (`pack_music.py`, called by `pack.py`; needs an `ffmpeg` with libvorbis, else, or with
`--music-quality 0`, the music stays the PCM it is):

- The 143 music files are RenderWare Audio streams of 16-bit PCM, 48 kHz stereo: 2.2 hours, 1547 MB, 1.5 Mbit/s
  for as long as music plays. Re-encoded as Vorbis at quality 5 (about 150 kbit/s) they are 140 MB: 11 times
  smaller. Lossless compression would only have saved about a quarter.
- The pack keeps each `.RWS` file's header (2 KB: the game reads the stream's items and their lengths from it, so
  nothing about its timing changes; the file still has its size in the listing and reads as zeros past the
  header) and puts the samples next to it as `<file>.RWS.OGV` (our container: per item the Vorbis setup and
  packets). The web build's music player (`rwa_stream.cpp`, `OgvFile` in `rws.cpp`) decodes that on the thread
  that already fed the music, with FFmpeg's Vorbis decoder (`thirdparty/ffmpeg-bink`); the native build is
  untouched.
- Vorbis has no encoder delay (checked on a track: the decode lines up with the source at lag 0 and has the same
  number of frames), and the player stops at the item's frame count, so a looping item still meets its own start.
- Checked: LVL010's two tracks start "re-encoded" in the first scene and fight, output level 0.11 to 0.19, 60 fps.
  Not listened to.

**The site folder** (`make_site.py` -> `dotd/build/site`): what is uploaded to a static host, as it is.

- **What the hosts ask for** (looked up 2026-11-18): Cloudflare Pages takes no file over 25 MiB and at most
  20,000 files (1,000 by drag and drop); Netlify has no hard limits but serves large files badly and its free
  plan now meters bandwidth in credits (check its pricing page: a whole playthrough is about 2.2 GB). Whether
  Pages answers range requests on static files could not be confirmed. So the folder has no file over 16 MiB,
  828 files, and the page only ever fetches whole files.
- **Streams:** the data is in `pack/s/<stream>.<n>`: a stream is a run of bytes cut into parts (16 MiB for a blob,
  4 MiB for a video with a first part of 256 KiB so that opening one does not cost a whole part, 2 MiB for the
  music). Each blob and each video is a stream; things that are small and go together share one (the voice tracks
  of one language in the videos' order, the music's samples, the music files' headers, the one-second video
  strips). A stream is named by the hash of its bytes, so the host may cache its parts for ever
  (`_headers` says so). `pack/manifest.json` (version 2) gives each file its place: `"loc": [stream, offset, length]`.
- `_headers` (read by both hosts) sets the cross-origin isolation headers the game's threads need; `404.html`
  keeps Cloudflare Pages from answering a missing file with the page.
- **Trying it here:** `run_wasm_download.bat` (`serve.py --site`) serves the folder and nothing else. Checked with
  `--no-range --rate 100`: the game starts, LVL010's 105 MB arrive from seven parts in 9.5 s, the differences
  apply, the videos and their voice track play from the store, the music plays.
- **To put it online:** upload the folder `dotd\build\site` itself (Netlify: "Deploy manually", drag the folder;
  Cloudflare Pages: "Upload assets", or `wrangler pages deploy dotd/build/site`). Nothing else is needed: no
  server code, no build step on the host. Not done from here: no deploy was made, so the two hosts' own
  behaviour (upload of 3.2 GB, their caches, their headers) is untested.

**In the browser:**

- `pack-worker.js` (a worker) downloads blobs, decodes them with `zstddec.wasm` (zstd's decoder as a 74 KB module of
  its own, `web/zstddec/`) and stores the content in the browser's private file system (OPFS). Order: what the
  game is waiting for; the boot set (GAME.KP3, the EBOOT stand-in, the menu level: the page starts the game when
  it is stored); the front end's videos; the rest of the level being played; the next level; the next story
  video. Two downloads at a time.
- `sw.js` (a service worker) answers the game's reads of `usrdir/<path>`: from the store for a packed file, from the
  store or the pack's `video/` folder for a re-encoded video, from the network for the music. A packed file that
  is not stored yet gets 503 and is fetched at once; the
  game's file layer asks again until it is there (`hostfs_web.cpp`), which blocks only the thread that reads:
  the level loader waits while the loading screen keeps running. The game code does not know about any of this.
- Which level and language to fetch ahead is read off the paths the game asks for (`LVL010/LVL010.KP3`,
  `00GLC.KP3`): opening a level's main file queues its sectors and then the next level in the pack's order.
- The line under the picture shows what is downloading: yellow when the game waits for it, grey when it is
  fetched ahead. "Delete downloaded data" empties the store.
- The music is played as it is read (a mixer stream fed by a thread, `rwa_stream.cpp`) instead of after the whole
  track has arrived.

**Checked** (the app's browser pane; `--pack-rate` is one budget for everything the site sends: before the
videos' work it was per download, so two downloads got twice the rate, and the numbers this section had then
were that much too good):

- **The store empty, 50 Mbit/s:** the game starts 5 s after the page opens (26 MB); the front end's videos are
  stored at 9 s; LVL010 can be played at 32 s; the intro video and its voice track are stored at 39 s. "New
  game" pressed at 56 s: the intro plays at once, from the store, with the English voice track, 60 fps; LVL020
  (41 MB as a difference) is nearly there at 64 s.
- **6 Mbit/s, the level data already stored:** each logo is stored before it plays (1 to 3 s each), the intro
  (18.5 MB) in 26 s and its voice track (3.2 MB) in 5 s during the title screen, the next story video during the
  intro. A logo that was streamed next to a download (before the order above) waited 2.4 s for data once; the
  game kept 60 fps while its video stood still.
- A second visit downloads nothing and loads LVL010 from the store in 0.7 s (1.1 s over HTTP).

**Not done / to know:**

- The site folder was only served locally (`serve.py --site`), not deployed to a host.
- The music is streamed each visit (the browser's own cache may keep its parts; it is not put in the store).
- **Phones:** the page and the pad are there ("Phones"), not tried on a real phone; S3TC, the 1 GB of wasm
  memory and the decoding speed are open.
- **The title screen and the attract video** (looked into, no fault): the title waits 30 s for START, then plays
  the attract video; START during it only brings the title back, and from then on the title waits 10 s (the
  original's two constants, `CKS08MenuPressStart::OnMenuState`). A START that seems ignored was pressed while the
  attract video played.
- Only the videos up to the intro and the next one were played re-encoded (front end, PS3_019; PS3_020 was
  fetched, not watched); the sound was not checked by ear.
- A download that is interrupted (the tab closed) starts again from zero. Nothing is ever removed from the store
  by itself (the whole game in one language is about 2.2 GB there).
- A player who enters a level without the previous one stored (from a save) gets the whole blob, not the
  difference. Only LVL000 -> LVL010 -> LVL020 was run; the other levels' packs were made but not played.
- The game's data is copyrighted: putting a pack on a public site distributes the game.

## How it differs from the native build

| Part | Native | Web |
|---|---|---|
| Compiler | MSVC, x64 | Emscripten (clang), wasm32; `-pthread`; the PS3-layout static asserts stay off (as on x64) |
| Graphics | OpenGL 3.3 core | WebGL2 = OpenGL ES 3.0. The backend only ever used entry points both have (`platform/gfx/gl.h`); the shaders get `#version 300 es` and `precision highp` instead of `#version 330 core` (`gl::ShaderSourceForContext`), the game's Cg uber-shader translation included. DXT textures go to the GPU compressed (`WEBGL_compressed_texture_s3tc`) |
| Window, input, sound | SDL3 | SDL3's Emscripten backends (canvas `#canvas`) |
| Main loop | `for (;;) Run();` in the game's main | one `Run()` per `requestAnimationFrame` (`platform/frame_loop.cpp`): a browser must get control back every frame. Frames are held to 60 per second on a fixed time grid whatever the display's refresh |
| Threads | `std::thread` | the same (pthreads on web workers, a pool of 12 created before `main`), so the level loader still runs beside the frames. This needs a cross-origin isolated page: `serve.py` sends the COOP / COEP headers |
| Game files | read from disk (`platform/hostfs.cpp`) | read from disk by `serve.py`, fetched with HTTP range requests (`platform/web/hostfs_web.cpp`): a listing fetched once answers stat / directory listing; reads are synchronous, from a worker (the main thread hands its reads to an I/O thread; in Firefox it reads by itself, "Firefox" below); a 64 MB cache of 1 MB blocks with read-ahead for the small sequential reads (videos, sound streams) |
| Videos, speech | FFmpeg's Bink / ATRAC3 decoders | the same, compiled to wasm; in download mode the videos are VP9 re-encodes decoded on a thread of their own ("Videos") |
| Shader programs | built at the first draw that needs them (7 ms each), or on the loading screen from the variant list | built by the browser in the background (`KHR_parallel_shader_compile`, `cg_program.h`): a first draw never waits, what uses a program still building is not drawn for those few frames; on the loading screen from the variant list as natively, all started at once and then waited for |
| Textures | the device texture made at a texture's first use | all of a level's made on its loading screen (`MakeRasterTexturesAhead`, raster.h) |
| Music, speech streams | an item read and decoded when its voice starts | the music is played as it is read, on a thread (`rwa_stream.cpp`; in download mode from its Vorbis re-encode, "Music"); a speech item is decoded on a thread and its voice starts when the samples are there |
| Saves, shader variant list | `%LOCALAPPDATA%\dotd` | the home folder `/home/web_user` (`.local/share/dotd/savedata`, `.cache/dotd/shader-variants.txt`), kept in the browser's IndexedDB by the page (IDBFS: restored before `main`, written back every 5 s and when the tab is hidden) |

`serve.py` listens on 127.0.0.1 only and only reads: `/` is the build folder, `/usrdir/...` the game folder
(GET / HEAD with ranges, `Cache-Control: no-store` so the browser does not copy 8.7 GB into its cache),
`/usrdir.manifest` the listing, `/shader-variants.txt` the native build's shader variant list when this machine
has one (the page adds its lines to the web build's own list before the game starts, so the levels already played
natively get their programs built on the loading screen at the first web visit too).

## Long frames (2026-11-18)

Measured with `?DOTD_GFX_STATS=...` on the new-game flow (LVL010: loading, opening video, in-engine scene, first
fight). What a long frame was, before and after:

| Where | Before | Cause | Now |
|---|---|---|---|
| The opening video cuts to the in-engine scene | 1207 ms + 260 ms | 24 shader programs built at their first draw (55 ms each the first time the browser sees them, 5 ms from its cache) and 95 textures uploaded | 42 ms (the list known: programs and textures made on the loading screen, one 250 ms frame there); 40-50 ms for three frames on a first visit with nothing known (background builds) |
| 5 s into the scene, the music starts | 570-640 ms | the whole music track (45.6 MB, 46 requests) read on the main thread when its voice starts | none: read and decoded on a thread |
| New effects in the fight | 170 + 87 + 40 ms | programs built at their first draw | under 30 ms |

Nothing else in that flow is over 30 ms. The native build does not have these because a desktop driver builds a
program in 7 ms and takes a texture in microseconds, and a 45 MB read from disk takes 20 ms.

## Checked (2026-11-17 / 18, Chromium, the app's browser pane)

Boot, the copyright / logo videos, press start, the main and game menus, a new game: LVL010 loads (34272 objects,
about 1 s), the opening video and its skip dialog, the in-engine scene, the first fight with the tutorial, moving,
jumping and attacking. 60 fps, about 1.9 ms of CPU per game frame in the fight, no shader or GL error in the log;
the fight's picture matches the native build's by eye (`work/scratch-c27/capD/control+300.png`).

## Diagnostics (2026-11-19): performance reports from a phone

`?diag` in the address (e.g. `http://192.168.1.5:8081/?diag` with `run_wasm_phone.bat`) makes the page post a report
to `serve.py` every 5 s (`POST /diag`, written to `dotd/build/diag/<session>.jsonl`, one console line each; the
line in the picture's top left shows the gist). `python dotd/web/diag_report.py [SESSION.jsonl]` (the newest session
without one) prints a timeline and compares the slow windows (`--slow 30` fps) with the fast ones.
- Per game frame: the main thread's time in the animation frame callback, the time between frames, and whether the
  GPU had finished the previous frame when the next one began (a WebGL fence checked at the next frame: "gpu late";
  Android's browsers seldom have GPU timer queries). A main thread that is quick while frames are slow and the GPU
  is late = GPU bound.
- The browser's sampling profiler (JS Self-Profiling API; `serve.py` sends `Document-Policy: js-profiling`) on the
  main thread: self and total samples per function, the wasm functions by their C++ names (`--profiling-funcs`),
  samples with no stack = the main thread idle. Workers (loader, video, music) are not sampled.
- Long animation frames (render / layout time), the game's own `gfxstats` lines (`DOTD_GFX_STATS=120` unless the
  address gives one: draws, programs, uploads per frame), memory, battery and CPU pressure where the browser tells,
  the device, its GPU and the canvas size once.
- **GPU test** (a button in the page's panel, `?diag` only; stand still about 80 s): the frame rate with each switch
  of the renderer against baselines taken in between: the picture at 75 % and 50 % of its pixels, each render stage
  that draws something switched off, all 3D stages (0-16) off; then 14 s of measured frames. The table of frame time
  saved per switch goes to the log, the server and `diag_report.py` ("GPU test").
- **Cause test** (the next button, ~45 s; 2026-11-28, it replaced the fix test below): which part of the opaque
  queues' cost the GPU pays, each switch twice against baselines and "stage 5 off" as the best case (gpuprof.h
  `OpaqueMode` bits 2-4 -> `gfx::SetDrawExperiment`, on the opaque queues' draws only): **no pixels** (a 1x1 scissor:
  the geometry is still sent, binned and clipped), **no shading** (a depth test that never passes: vertices and
  rasterisation stay, the pixel shader is rejected early), **1x1 textures** (no texture bandwidth), **half the pixels**
  (the resolution scale). Read it as: "no pixels" saves little = geometry / binning / commands; "no shading" saves
  nearly all = the pixel shaders; "1x1 textures" saves most = texture reads. Open the page with `&DOTD_ALPHATEST=0`
  for it (no shader with a `discard`, so a GPU can reject early in "no shading"; cut-outs draw solid meanwhile).
  `DOTD_OPAQUE=nopixels|noshading|tinytex` in the address sets one from the start (natively too; checked on the
  LVL010 arena replay: the world's opaque items vanish or turn white, nothing else changes).
- **Fix test** (2026-11-19, no longer a button; `DOTD_OPAQUE=reverse,prepass` still sets its modes): the opaque queues
  near to far, with a depth pre-pass (the same items first with the colour writes off), and both. The original sorts
  every sorted queue far to near (`CompareFarToNear`: squared distance, descending), so a phone's GPU shades hidden
  world pixels again and again; neither mode changes the picture (LVL010: 1 pixel of 227,840 differed). On the Adreno
  730: near to far no gain, the pre-pass up to twice the cost.
- The switches (also as address parameters, natively too): `DOTD_SKIP_STAGES=5,9` (stages not drawn:
  `platform/gfx/gpuprof.h`, the hook in `RenderQueue::Execute`), `DOTD_RES_SCALE=0.5` (the internal target and every
  render target of its size at that fraction of the pixels; the game still sees 1280x720: `gfx::SetResolutionScale`),
  `DOTD_GPU_PROF=N` (every Nth frame measured: a glFinish at the start and end of each render stage, so each segment's
  time is its whole cost, CPU issue plus the wait for the GPU; "gpuprof" log lines with draws and the item classes of
  each stage; Android's WebGL has no GPU timer queries, this does not need them).

## Firefox (2026-11-19)

The game stopped in Firefox (160) right after `00GLC.KP3` and the page froze: **Firefox carries out a worker's
request (synchronous XHR or fetch, a service worker's answer included) on the page's main thread.** Measured with a
worker's 8 KB request while the main thread was busy for 3 s: Chromium 3 ms, Firefox 3055 ms (it ended when the main
thread was free). A main thread that waits for a worker that is in a request therefore waits for ever. Three such
waits were met: the main thread's file reads (handed to the I/O thread), `BinkDoFrame` waiting for the decoder
thread at the new game's video, and `RenderLock_Lock` while the level loader reads LVL010. What
`platform/web/hostfs_web.cpp` does about it, in Firefox only (`navigator.userAgentData` names no Chromium;
`?DOTD_WEB_MAIN_PUMP=1` or `=0` forces it):
- the main thread reads by itself: a synchronous range request read as text in the x-user-defined charset (a
  synchronous request may not be an arraybuffer on the main thread);
- a busy wait of the main thread that lasts 50 ms is pumped: synchronous requests of a `data:` URL until it ends.
  Firefox runs the waiting work, the workers' requests included, while one is in progress (a worker's request:
  21 ms instead of never; about 20 microseconds per pump, no network). The hook is Emscripten's
  `_emscripten_check_timers`, which every turn of the main thread's futex spin calls (a weak no-op unless setitimer
  is linked). The log names each pumped wait's functions (`[web] the main thread waited 50 ms ...`, the first 8).
  Pumping in every wait was tried first: the game's own 5 ms sleep per menu frame then made the page crawl (input
  20 s late), hence the 50 ms and the reset at each animation frame (`web::NoteMainThreadTask`).

Checked in Firefox 160 (a fresh profile driven over WebDriver BiDi): the site folder from nothing and again from
the store, boot, logos, title, menus, a new game, LVL010's load (one pumped wait, `RenderLock_Lock`), the opening
video, the skip dialog, the first fight at the display's 165 fps with the music; the local USRDIR mode (port 8080)
to the title. Chromium unchanged (its log line: "the main thread's reads go through the I/O thread"). Firefox has no
`KHR_parallel_shader_compile` here, so shader programs are built at their first use (20 variants took 1.1 s on
LVL010's loading screen). Not tried: Safari (WebKit also does a worker's network on the main thread; whether the
pump works there is unknown), Firefox on Android.

## Not done yet

- **Only LVL010's flow was measured for long frames.** Other levels may have other first-use work (a streamed
  sector's textures are still made at their first use, a level's meshes too: 158 meshes took 1-5 ms).
- On a first visit an object whose shader program is still being built is missing for a few frames (never seen
  to matter at the cut to LVL010's scene; not looked at elsewhere).
- Music and speech start when their samples have arrived (a music track about half a second after the native
  build would start it; the game's own notion of the stream position does not wait).
- **Saves** are kept the same way but saving and loading a game was not tried in the browser.
- Not compared frame by frame with the native build (the replay harness and `newgame_test` are native only), and
  only LVL000 / LVL010 were run. Sound was only checked as "the device runs", not by ear.
- The canvas is 1280x720, scaled down by the page when the window is narrower; no fullscreen button.
- Sound goes through SDL's ScriptProcessorNode path (Chrome logs a deprecation warning).
- The native build's debug aids that write files (`DOTD_SCREENSHOT`, `DOTD_DUMP_GLSL`, ...) write into the
  in-memory file system, where nothing reads them.
