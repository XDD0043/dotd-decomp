# DotD Studio & Modding Platform — Architecture, Capabilities & Roadmap

> **Status:** Design & Feasibility Analysis (no implementation yet)  
> **Target codebase:** `dotd/` (Native C++17 decompilation of *The Legend of Spyro: Dawn of the Dragon*, PS3 BLUS30205, running on Windows x64 + WebAssembly/WebGL2)

---

## Executive Summary: How Far Can We Push It?

**Short answer: All the way to a true, live game-engine studio ("KalStudio" / "DotD Engine") — while keeping 100% bit-exact vanilla parity intact.**

Most game modding tools are forced to work from the *outside* (memory trainers, binary file patchers, DLL detours, or offline map viewers like `XXL-Editor`). Because `dotd` is now a **complete, native, cleanly structured C++17 port** (997 `.cpp` + 868 `.h` files, 16,444 ported functions, 6,378 recovered struct fields, running at ~1.8 ms CPU/frame on desktop and in Chrome via WebAssembly + WebGL2), we have something extraordinarily rare: **full source ownership of Étranges Libellules' K/Kal engine + RenderWare 3.7.0.2 + Spyro2008 gameplay logic.**

Even better, five unique properties of `dotd` give us massive architectural shortcuts that most decompilations do not have:

1. **Everything hangs off one root singleton (`g_pEngine`, `GameEngineContext`)** and one unified object database (`CKLoadingManager`, 562 registered classes across 15 categories, all deriving from `IKSerializable`).
2. **Original developer object names are still inside the disc files:** every `GAME.KP3` and `LVLnnn.KP3` carries tool-only Latin-1 name tables at the end of the file (skipped by the game, already parsed by `work/kp3_parse.py`) with Étranges Libellules' original French studio names for objects, triggers, cameras, lights, and waves.
3. **Zero-boilerplate reflection is already halfway built:** the project already used `libclang` (`work/scratch-structapply/`) to parse all headers and rename fields. The same compiler frontend can auto-generate runtime reflection tables for all 562 classes — giving us a full Unity/Unreal-style Inspector without hand-writing 562 UI panels.
4. **Runtime shader translation + clean platform abstraction:** Cg uber-shaders are already compiled to GLSL at runtime (`platform/gfx/cg_program.h`), all disc IO passes through one read-only shim (`platform/cell/fs.cpp` → `hostfs.h`), all controller input passes through one pluggable hook (`platform::SetPadSource`), and all engine allocations flow through `Mem_AllocAligned16` (`k2000/memory/Mem.h`).
5. **Bit-exact determinism + native 2-player co-op already exist:** `dotd` already reproduces full levels bit-for-bit (82,411/82,411 RNG draws in LVL010), has a 60 Hz logic accumulator (`Fps60Hz.h`), and already ships local 2-player co-op (`CKGrpS08Hero`, `CKS08GameManager::GetMaxPlayers() == 2`). That makes **2-player online rollback co-op (desktop AND browser WebRTC!)** dramatically easier than on typical single-player games.

**Where the real ceilings/hard work lie** (being honest up front):
- **Binary KP3 saving (`Save()`):** 1,955 level-export `Save()` methods were dead code in the PS3 EBOOT and were not ported (only memcard save modes 4–7 in `CKSavingManager` exist).
- **Fixed contiguous class arrays & single-sector streaming:** `CKLoadingManager` allocates objects of each class in fixed contiguous arrays (`CreateArray`), encodes references as packed `(cat | clsIdx<<6 | objIdx<<17)` indices, and `CKLevel` only keeps **one sector (`STRnnnss.KP3`) loaded at a time**.
- **Hardcoded 2-hero assumptions:** Going beyond 2 players requires lifting `GetHeroCount() == 2` and 2-element lookup tables in `CKGrpS08Hero`, plus decoupling the shared-screen tether camera.
- **Level-unload cleanup edge cases:** Some level-exit/shutdown paths still have cleanup fragility (noted in `HANDOFF.md`), which must be hardened before heavy hot-reloading and Play-in-Editor (PIE) loops.

Every one of those constraints is solvable cleanly in C++ — and this document lays out the exact architecture to do it in progressive, shippable phases.

---

## 1. Deep Audit of `dotd` as a Modding Foundation

| Engine / Platform Layer | Current Reality in `dotd` | Modding & Engine-Editor Leverage | Key Constraint to Address |
|---|---|---|---|
| **Core Singleton & Services** | `GameEngineContext` (`k2000/misc/Engine.h`) owns all 48 managers/services (`CKSrvTrigger`, `CKSrvCinematic`, `CKSrvPhysics`, `CKSrvCollision`, `CKSrvFx`, `CKSrvCamera`, `CKSrvPathFinding`, `CKSrvSekensor`, `PS3_CKSrvNetwork`, etc.). | Single entry point to inspect, pause, hook, or replace any engine subsystem cleanly. | Services expect strict update order inside `CKGameLoop::RunFrame()`. |
| **Object Model & Factory** | `ClassManager` (`ClassManager.h`) registers 562 classes in 15 categories; `CKLoadingManager` (`CKLoadingManager.h`) tracks all loaded instances + `Kp3_ForEachLoadedObject` + `CKCoreManager` UUID map. | Instant global Object Manager & Hierarchy Viewer; `ClassRegistry_CreateObjectByKey` can spawn any class. | KP3 objects live in fixed contiguous arrays; dynamic spawning needs a parallel "Dynamic Object Arena" with safe reference IDs. |
| **File Formats (KP3)** | 175 uncompressed little-endian files (`GAME`, 12 `LVL`, 32 `STR`, 10 `GLC`, 120 `LLC`). Full parser in `work/kp3_parse.py`. Embedded RW chunks (`ELB:`) + tail name tables. | Easy to inspect, diff, patch, and compile. Tail name tables supply human-readable names for free. | Mode 0/1 `Save()` methods are unported; raw binary re-packing needs either delta patches or a schema-driven KP3 writer. |
| **File System (IO)** | `platform/cell/fs.cpp` → `platform/hostfs.h` (native stdio/SDL or web HTTP/OPFS). Original `PS3_GAME/USRDIR` is strictly read-only. | Ideal choke point for a **Layered Virtual File System (VFS)** mounting mod folders/zips over `USRDIR`. | `.RWS` files are pre-opened at boot (`KHostFS_PreopenRwsFiles`); VFS must be mounted before `GameMain()`. |
| **Rendering & Shaders** | OpenGL 3.3 Core / WebGL2 (`platform/gfx/device.h`), 23 render stages (`CRenderer.h`), runtime Cg→GLSL translator (`cg_program.h`), `gpuprof.h` stage/item skipper, MSAA/FXAA/custom res, ~1.8 ms/frame CPU. | Massive GPU/CPU headroom for docked ImGui + 3D gizmos + debug wireframes; **live GLSL shader hot-reload** and post-FX injection are natural fits. | OpenGL state shadowing in `platform/gfx` must save/restore cleanly around ImGui and custom debug passes. |
| **Camera & Freecam** | `platform/sdl/freecam.h` (F1 free-fly) already overrides the RenderWare main/far cameras without mutating gameplay camera state. | Already 60% of an **Editor Viewport Camera** (just add orbit/pan/focus-on-selected/speed presets/viewport raycasting). | Currently fullscreen only; Editor mode benefits from rendering the game FBO into a dockable ImGui Viewport texture (`RenderTargetTexture(0)`!). |
| **Animation & Rigging** | `CAnimatedNode`, `RpHAnimHierarchy`, `RtAnim`, `AnimBlendSlot`, `CAnimationDictionary`, `CKAnimationMarkContainer`. Matches RPCS3 to `7e-9`. | Direct read/write access to bone matrices, blend weights, playback scrubbing, event marks, and bone attachments (`AttachChildToBone`). | Animations are packed in `CSectorAnimation` / `CAnimationDictionary`; external glTF import needs an `RtAnimAnimation` builder. |
| **Scripting & Cutscenes** | `CKSrvTrigger` (data-driven condition/action graph, `CKTriggerDomain`), `CKSrvCinematic` (27 bloc types + `CKLogicalAnd`/`Or`), `CKSrvSekensor`. | The game ALREADY uses a node-graph architecture! We can render and edit it visually like Unreal Blueprints. | `CKSrvTrigger` allocates actions/starter-datas from fixed pre-sized pools (`m_aAllocatedActions`) at level load; editor needs resizable pools. |
| **Physics & Collision** | Custom `CKSrvPhysics` (`CKPxBody`, boxes/capsules/spheres/cylinders/meshes, D6/fixed/prismatic/spring/wheel joints) + `CKSrvCollision` + `NavGrid` + `CKQuadtreeCell`. | Full access to draw collision meshes, nav grids, triggers, bounding volumes, physics contacts, and edit gravity/joints live. | Two Z7 joint edge cases and level-unload pointer lifetimes need tightening for live physics authoring. |
| **Memory Management** | `Mem_AllocAligned16` / `Mem_FreeAligned16` (`k2000/memory/Mem.h`) wraps libc malloc; `KMemoryManager` wasn't instantiated on PS3. | Trivial to instrument every engine allocation with call-site/category tags for a live Memory Profiler & Leak Tracker. | Raw `new`/`delete` in a few ported helpers should also be routed or tracked via global `operator new` hooks in editor builds. |
| **Time & Determinism** | `CTimeManager` (`m_fTimeScale`), `platform/fps.h` (60 Hz accumulator), deterministic `Rand_Int()`, `platform::SetPadSource()`. | Free time-dilation, pause/single-frame step, deterministic replays, TAS tools, and **rollback netcode**. | Real-time clock paths (e.g. animation clock jitter) need a deterministic toggle for rollback/TAS sessions. |
| **Co-op & Network** | Native 2P local co-op (`CKGrpS08Hero`, tether spring, dual pads); unused `PS3_CKSrvNetwork` service stub already wired into `g_pEngine`. | Ready-made foundation for both 2P online co-op and multi-player engine expansion. | `GetHeroCount() == 2` and 2-entry static tables are baked into `CKGrpS08Hero` and HUD code. |
| **Launcher** | `dotd/launcher.cmd` → `dotd/launcher.ps1` (1,252-line zero-install WinForms app: disc/ISO verification, MSVC build, `dotd.ini` config, RPCS3-style keybinder). | Existing user-friendly entry point that can grow into a Mod Manager, Profile Switcher, and Studio/Multiplayer Hub. | PowerShell WinForms is Windows-only and gets heavy for rich asset/mod browsing (see §7 for hybrid strategy). |

---

## 2. Core Platform Architecture (The 5 Pillars)

To prevent the modding platform from turning into spaghetti hacks — and to guarantee that **vanilla speedrun/parity mode never regresses** — the platform should be built as a clean, opt-in layer sitting alongside `dotd_game` and `dotd_platform`.

```mermaid
flowchart TB
    subgraph Launcher["Launcher & Ecosystem"]
        L1["Launcher / Mod Hub<br/>(Profiles, Mod Order, Build, Multiplayer)"]
        L2["CLI / Headless Tools<br/>(KP3 Compiler, Asset Importer, Dedicated Server)"]
    end

    subgraph Runtime["dotd Runtime (Native x64 & WebAssembly)"]
        subgraph ModLayer["Modding & Studio Layer (Opt-In: --editor / --mods)"]
            UI["DotD Studio UI<br/>(ImGui Docking + ImGuizmo + ImNodes)"]
            REF["Auto-Generated C++ Reflection<br/>(libclang -> 562 classes, offsets, refs)"]
            SCRIPT["Scripting & Plugins<br/>(LuaJIT/Luau + C++ DLL Mod API + Event Bus)"]
            NET["Multiplayer Runtime<br/>(Rollback 2P + CKSrvNetworkNative ENet/WebRTC)"]
            MEM["Memory & Perf Profiler<br/>(Tagged Allocator + GPU Stage Profiler)"]
        end

        subgraph Platform["dotd_platform (Clean Hook Points)"]
            VFS["Layered VFS Mounts<br/>(Mods > Overrides > Read-Only USRDIR)"]
            GFX["GL 3.3 / WebGL2 + Hot-Reload Cg/GLSL<br/>(RenderTargetTexture -> Editor Viewport)"]
            INP["Input Router<br/>(Local Pads + TAS + Net Input + Editor Capture)"]
        end

        subgraph Engine["dotd_game (Untouched Vanilla Parity Core)"]
            KAL["K/Kal Engine (k2000)<br/>CKLoadingManager, Services, SceneGraph, CKPx"]
            RW["RenderWare 3.7.0.2<br/>RpWorld, RpHAnim, RpSkin, RpPrtStd, Rt2d"]
            SPY["Spyro2008 Gameplay<br/>Heroes, Enemies, Abilities, Menus, Co-op"]
        end
    end

    Launcher --> Runtime
    ModLayer --> Platform
    ModLayer --> Engine
    Platform --> Engine
```

### Pillar 1: Non-Destructive Layered VFS & `.dotdmod` Package Format
Original disc files (`PS3_GAME/USRDIR`) remain **100% read-only**. Inside `platform/cell/fs.cpp` (and `hostfs_web.cpp` for browser builds), we insert a priority-ordered **Virtual File System mount table**:

```
Priority 0 (highest): Active Editor Workspace (hot-reload scratch edits)
Priority 1..N:        Enabled Mods in load order (mods/<mod-id>/ or .dotdmod zip)
Priority 99 (base):   Original PS3_GAME/USRDIR (read-only)
```

A standard **`.dotdmod`** package (either a loose folder during development or a `.zip`/`.dotdmod` archive for sharing) has a clean manifest:

```toml
# mod.toml
id = "com.author.dragon-arena"
name = "Twilight Arena Expansion"
version = "1.0.0"
dotd_api = ">=1.0"
load_after = ["com.core.framework"]
multiplayer_sync = "required"   # required | client_only (cosmetic/UI) | host_only

[mounts]
files = "fs/"                   # virtual overrides of USRDIR paths (textures, RWS, KP3, shaders)
patches = "patches/"            # JSON/TOML object & level delta patches (applied post-Load)
assets = "assets/"              # modern formats: .gltf/.glb, .png/.dds, .ogg/.wav, .glsl
scripts = "scripts/main.lua"    # Lua entrypoint
native_plugin = "bin/mod.dll"   # optional C++ plugin (sandboxed/opt-in warning)
```

### Pillar 2: Build-Time C++ Reflection via `libclang` (The Secret Weapon)
Writing property editors by hand for 562 classes is unmaintainable. Because `dotd` already has:
- clean C++ headers with named fields (`outputs/recovered-structs.md` applied),
- explicit `DOTD_CLASS_KEY(category, id)` macros,
- and an established `libclang` pipeline (`work/scratch-structapply/drefs.py`),

we can add a single build-time Python/libclang code generator (`work/gen_reflection.py`) that parses `dotd/src/{k2000,Spyro2008}/**/*.h` and emits `ReflectionTable.gen.cpp`:

- **For every class:** `classKey`, `className`, `baseClassKey`, `sizeof(T)`, field array.
- **For every field:** `name`, `offset`, `typeKind` (`f32`, `i32`, `u32`, `u8`, `bool`, `CVector3`, `CMatrix34`, `CTriggerStarter`, `TVector<...>`, `IKSerializable*`, `RwTexture*`, bitfield/enum, fixed array), comment/doc string extracted straight from the header (`// +0x110 tether spring radius`), and read-only vs editable flag.
- **Automatic UI & Serialization for ALL 562 classes:**
  - The Object Inspector automatically renders sliders, color pickers, 3D vectors, clickable object-reference links (jumping straight to the referenced `IKSerializable*`!), expandable `TVector`s, and bitflag checkboxes for *every class in the entire game*.
  - The Delta Patch Serializer can diff any object against its freshly-loaded baseline and save/load property overrides by field name (resilient to struct layout shifts across versions!).
  - Lua scripts automatically get reflection-backed property access (`obj.m_fTetherSpringRadius = 50.0`) without hand-binding 6,000 struct fields!

### Pillar 3: Docked "DotD Studio" In-Engine Editor (Dear ImGui Docking + ImGuizmo + ImNodes)
Because `dotd` renders its entire frame into an offscreen OpenGL/WebGL2 FBO (`device.h` internal target 0, accessible via `RenderTargetTexture(0)`), **we do not even need a separate engine renderer for the editor!**

- **Game Mode (Default):** Fullscreen/windowed game with zero ImGui overhead. Pressing `F4` (or `Select+L3` on pad, or launching with `--editor`) toggles either:
  - **Overlay Mode:** Lightweight floating windows over the live game (cheats, stats, ESP, quick warp, profiler — direct successor to `imgui-test/ppu/module.cpp`).
  - **Full Studio Mode:** Docked multi-window IDE (Unity/Godot/Unreal layout) where the live game FBO is displayed inside an interactive **Scene Viewport** pane alongside:
    - Scene Hierarchy & Object Manager (left)
    - Property Inspector & Component Editor (right)
    - Asset Browser / Console / Animation Timeline / Trigger Node Graph / Profiler (bottom)
    - Top Toolbar: **Play | Pause | Step Frame | Time Scale | Camera Mode (Game / Free / Orbit) | Gizmo (Move / Rotate / Scale / Local / World) | Save Delta Patch | Snapshot / Revert (PIE)**
- **Works on WebAssembly too:** Dear ImGui has official `imgui_impl_sdl3` + `imgui_impl_opengl3` (supporting GLES 3.0 / WebGL2), meaning **DotD Studio can even run inside a browser tab**!

### Pillar 4: Two-Tier Authoring & Persistence (Solving the Unported `Save()` Problem)
Because 1,955 KP3 level `Save()` methods were never ported — and because editing binary KP3 files directly is brittle for multi-mod compatibility — persistence should work in **two complementary tiers**:

1. **Tier 1 — Non-Destructive Delta Patch Format (`.dotd-patch.json`, Immediate & Composable)**
   - Every edit made in Studio (moving a `CNode`, changing an enemy's HP/damage, editing a `CKTrigger` condition/action, tweaking lighting/fog, spawning new entities, replacing a mesh/texture) is recorded as a structured patch keyed by **stable object address** (`level + sector + classKey + objIndex` or `UUID` + developer name hint).
   - Applied deterministically right after `CKLoadingManager::LoadLevel` / `LoadSector` (`PostLoad` hook), AND hot-applied live in memory without reloading the level!
   - **Huge bonus:** Multiple mods can edit *different objects in the same level* cleanly without file conflicts (something raw `.KP3` replacement can never do!).

2. **Tier 2 — Open Custom Level Format (`.dotd-scene`) & Optional KP3 Compiler ("Full Game Engine Mode")**
   - For total-conversion mods and brand-new custom levels built from scratch (no donor `LVLnnn.KP3` required):
     - A clean open container (`.dotd-scene`: `glTF 2.0` geometry/skeletons/animations + JSON scene graph + trigger/cinematic graphs + collision/navmesh + audio banks) loaded by a new `DotdCustomLevelLoader` that instantiates real K/Kal engine objects (`CNode`, `CAnimatedNode`, `CKHkS08Enemy`, `CKSrvCollision`, `CKSrvPhysics`, `CKSrvTrigger`) directly into the engine!
     - Optionally, a reflection-driven KP3 exporter (`work/kp3_compile.py` or C++ `Kp3Writer`) for users who also want to export modified levels back to PS3/RPCS3-compatible `.KP3` files (leveraging `thirdparty/XXL-Editor`'s KEnvironment format knowledge).

### Pillar 5: Dual Extensibility — Lua Scripting + C++ Native Plugins + Event Bus
Generalizing the event architecture already pioneered in `imgui-test/ppu/sdk/events.h`:

- **Engine Event Bus (`dotd::mod::Events`)**: Synchronous, typed hooks with pre/post & cancellation support at every major engine boundary:
  - `OnFrameStart / OnFrameEnd / OnRenderStage(0..22)`
  - `OnLevelLoad / OnLevelUnload / OnSectorLoad / OnSectorUnload`
  - `OnHeroUpdate / OnEnemyUpdate / OnEntitySpawn / OnEntityDestroy`
  - `OnDamagePre / OnDamagePost` (can modify damage, element, knockback, or cancel!)
  - `OnAbilityCast / OnElementSwitch / OnBreathTick`
  - `OnTriggerFired(trigger, msgId, target, param)` (can intercept or emit any K-engine message!)
  - `OnInputPoll(port, padData)` (can read, remap, or synthesize pad input!)
  - `OnNetworkPacket(peer, channel, bytes)`
- **Lua Scripting (Luau or LuaJIT + Sol2):**
  - Sandboxed, fast, **hot-reloadable on file save** (edit a boss AI or custom mechanic in VS Code, press Ctrl+S, see it live next frame!).
  - Full access to reflected engine objects, `SendMessage(obj, msgId, param)`, spawning helpers, ImGui custom mod windows, 3D debug drawing, and audio/FX triggers.
  - Safe to share across Windows, Linux, and WebAssembly!
- **C++ Native Plugins (`.dll` / `.so`):**
  - Versioned C/C++ ABI header (`dotd_plugin_api.h`) for heavy mods (custom render pipelines, custom physics solvers, custom netcode protocols, external hardware/VR bridges).

---

## 3. Feature Blueprint: Every Subsystem in Detail

Below is a comprehensive breakdown of all requested features **plus** high-value capabilities uniquely enabled by a full decompilation.

### 3.1 Level & World Editor ("Unreal/Unity Viewport")
- **Level & Spawn Warper:** Instant dropdown of all 12 levels (`LVL000`–`LVL120`), all 32 sectors (`STRnnnss`), and all 108 named `CKS08GameSpawnPoint`s — with optional cutscene skip, progress/chapter state presets (`CKS08GameState`), and "Load Directly Into Level on Boot" (`--level 10 --spawn 3`) for sub-second iteration.
- **Interactive 3D Viewport & Gizmos:**
  - Click-to-select any object in the 3D scene (GPU picking ID buffer pass or BVH raycast against `CNode`/`CGeometry`/`CKBoundingVolume`/`CKPxBody`).
  - **ImGuizmo** Translate / Rotate / Scale manipulators in World or Local space, with grid/angle snapping and surface drop-to-ground raycast (using `CKSrvCollision`).
  - Multi-select, duplicate (cloning into the Dynamic Object Arena), group/reparent in `CSGBranch` / `CAnimatedNode`, hide/isolate, and full **Undo / Redo command stack**.
- **Seamless Multi-Sector Mode (Engine Upgrade):**
  - Vanilla `CKLevel` forces one sector at a time (`m_ai8LoadedStream[0]`, unloading the old sector before loading the next). In Engine/Mod mode, lifting `m_ai8LoadedStream` to support **simultaneous multi-sector residency** lets you view and fly across an entire level seamlessly, place objects across sector boundaries, and author open-world levels!
- **Environment, Lighting & Atmosphere Studio:**
  - Live editor for `CLightManager`, `CLightSet`, `CSGLight`, `CSGPointLight`, `CKCameraFogDatas` (near/far/color curves), `CBackgroundManager` skyboxes, `CCloudsNodeFx`, `CFogBoxNodeFx`, and `CPostRenderingFx` (HDR glow, bloom thresholds, color grading).
  - Time-of-day / lighting preset switcher that can be keyframed or triggered via `CKSrvTrigger`.
- **Collision, Ground & NavMesh Editor:**
  - 3D overlay of `CKSrvCollision` static meshes, climbable walls (e.g., all 58 climb zones in LVL010), death planes, `CKQuadtreeCell` spatial partitions, `CKSrvDetect` trigger volumes, and `NavGrid` pathfinding cells/links.
  - Sculpt/place invisible walls, climbable surfaces, air currents (`CKHkS08AirCurrent`), crumbly walls (`CKHkS08CrumblyZone`), and trigger boxes directly in 3D, with automatic navmesh rebaking.
- **Play-In-Editor (PIE) & State Snapshots:**
  - Press **Play** to test your edited level live; press **Stop** to instantly restore the exact pre-play state (positions, health, triggers, fight zones, broken walls) without waiting for a full level reload.

### 3.2 Object Manager Viewer & Scene Inspector
- **Dual-View Browser:**
  1. **Scene Graph Tree:** Walks `m_mainSceneRoot`, `m_secondarySceneRoot`, and `m_dynamicSceneRoot` (`CSGRootNode` → `CSGBranch` → `CNode` / `CAnimatedNode` / `CParticlesNodeFx` / `CSGLight` / bone attachments).
  2. **KP3 Object Database Browser:** Walks all 15 `CKTypeBundleLoad` categories in `CKLoadingManager` (`Manager`, `Service`, `Hook`, `Group`, `Component`, `Camera`, `CinematicBloc`, `Dictionary`, `Geometry`, `SceneNode`, `Logic`, `Graphical`, etc.) + `CKCoreManager` UUID objects + Dynamic Arena objects.
- **Original Studio Names Automatically Restored:** On level load, the editor reads the ignored tail name tables from `GAME.KP3` and `LVLnnn.KP3` (Section 3.6 of `kp3-format.md`) into a sidecar `ObjectNameMap`, so instead of opaque pointers you see `"Gestionnaire des sons"`, `"Service collision"`, `"030_exp_siege_tower_01"`, etc. — searchable by name, class, category, sector, UUID, or address!
- **Auto-Reflected Property Inspector:**
  - Displays every member of the object's full inheritance chain (`IKSerializable` → `CSGLeaf` → `CSGBranch` → `CNode` → `CAnimatedNode`).
  - Live diff highlighting (fields changing every frame pulse softly so you can spot active timers/velocities/flags immediately!).
  - **Reference Graph ("Referenced By / References"):** Scans reflected `IKSerializable*` fields to show every incoming and outgoing pointer — invaluable for understanding how a puzzle, fight zone, or trigger is wired.
  - **Live Message Dispatcher:** Dropdown of known `MessageProc` IDs for that class (`0x500` Start, `0x908` Enable, `0x90a` Visible, `0x90c` MoveTo, `0x2200` Enable Domain, etc.) with custom parameter input and a **"Send Message"** button!
- **Prefab / Entity Spawner:**
  - Save any configured object + its scene node + hook + components + FX as a reusable **Prefab (`.dotd-prefab.json`)** and drag-and-drop it into any level (including cross-level enemy/boss/prop importing!).

### 3.3 Animation, Skeleton & State Machine Studio
- **Animation Browser & Timeline Scrubber:**
  - Browse every clip in `CAnimationDictionary` / `CAnimationManager` / `CSectorAnimation` for any selected `CAnimatedNode` (Spyro, Cynder, Sparx, enemies, Golem, Malefor, interactive mecas).
  - Real-time timeline with Play/Pause/Loop, playback speed, frame-exact scrubbing (`SetCurrentAnimTime`), and **live blend-slot inspector** (`AnimBlendSlot` crossfade weights, track A vs track B).
- **3D Skeleton & Attachment Viewer:**
  - Overlay the `RpHAnimHierarchy` bone tree in 3D (joints, bone links, local axes, bone indices/names).
  - Interactive **Bone Attachment Editor** (`AttachChildToBone` / `DetachChild`) for attaching custom weapons, armor pieces, particle emitters, or cameras to any bone.
- **Animation Event Marks Editor (`CKAnimationMarkContainer`):**
  - Visualize and edit timeline marks (`MarkI_Sound`, `MarkI_Activate`, footstep FX, hitbox active frames, combo cancel windows) right on the animation scrubber!
- **Hero & Enemy State Machine Visualizer:**
  - Live state-graph view of `IKHkHero` / `CKHkS08Hero` state tables (`SHeroStateRow` tables A/B/C/D, ground/fly/climb mode `hero+0x1808`) and enemy AI states (`CKHkS08Enemy`, `CKS08EnemyCpnt`), showing current active state, transition history, and live input conditions.
- **External Animation & Model Pipeline (glTF 2.0):**
  - Export any game character mesh + skeleton + animations to `.glb` (for Blender editing), and import custom `.glb` meshes/skins/animations directly back into `RpGeometry` + `RpSkin` + `RtAnimAnimation`!

### 3.4 Visual Scripting: Trigger, Cinematic & Sekensor Node Graph Editor
Because K/Kal's level logic is ALREADY structured as declarative object graphs (`CKSrvTrigger`, `CKSrvCinematic`, `CKSrvSekensor`), we can build a **live Unreal Blueprint-style graph editor** (`ImNodes` / `imgui-node-editor`):

- **Trigger Graph (`CKSrvTrigger`):**
  - Visualizes `CKTriggerDomain` hierarchies, event emitters (`CTriggerStarter`), condition trees (`CKCombiner` AND/OR, `CKComparator` property getters via `GetInfo`), and outgoing `CTriggerAction` message wires.
  - **Live Signal Debugger:** While the game runs, wires **light up in real time** whenever `QueueTriggerSignals` fires an event or a `CKTrigger` evaluates true, with a searchable chronological Event Log (upgrading `imgui-test/ppu/event_logger.cpp`) and **trigger breakpoints** (auto-pause the game when a specific trigger or message fires!).
  - Full authoring: add/rewire/delete triggers, conditions, delays (`CKTimeCounter`), and actions, plus add **Lua Script Trigger Nodes** that execute custom Lua callbacks when fired.
- **Cinematic Graph (`CKSrvCinematic`):**
  - Visual node editor for `CKCinematicScene`s: `CKStartDoor`, `CKEndDoor`, `CKLogicalAnd`/`Or`, and all 27 `CK*CinematicBloc` types (camera paths, play anim, play sound, play video, black bands, teleport, lock/unlock, particle, lightning, Flash UI, pathfinding).
  - Preview any cutscene in-place, scrub through streamed `.KCS` cutscenes, or build brand-new custom cutscenes!

### 3.5 Memory Manager & Unified Performance Profiler
- **Live Memory Manager (`dotd::mem::Tracker`):**
  - Instruments `Mem_AllocAligned16`, `Mem_ReallocateAligned`, `Mem_FreeAligned16` (`k2000/memory/Mem.h`), `ClassManager::CreateObjectArray`, RenderWare rasters/geometries, and GPU VRAM buffers/textures.
  - **Subsystem Breakdown & Treemap:** Live RAM & VRAM usage split by Engine Core, Level KP3, Active Sector, Textures (BC1/BC2/BC3/RGBA8), Geometries, Audio/RWS, Video Buffers, Lua Heap, and Mod Assets.
  - **Class Instance Census:** Table of all 562 classes sorted by live instance count and total byte footprint (spot runaway pools or bloated mods instantly).
  - **Heap Integrity & Lifetime Watchdog:** Optional guard pages / poison fills (building on `platform/heap_fill.h`) + dangling-reference scanner on level/sector unload — directly helping catch unload bugs like the freed-hero-group crash documented in `HANDOFF.md`!
  - **Live Hex & Struct Memory Viewer:** Inspect any `IKSerializable*` raw memory side-by-side with its reflected C++ fields, set hardware/software **Watchpoints** ("break/log whenever `hero->m_fHealth` changes and print the C++ callstack!").
- **Unified CPU & GPU Profiler:**
  - Built directly on `platform/gfx/perf.h` and `platform/gfx/gpuprof.h`:
  - Per-frame stacked timeline (SceneGraph, Services, Physics, Particles, Mesh Draws, Post-FX, HUD, ImGui, Swap).
  - **Render Stage Inspector (Stages 0–22):** Toggle any of the 23 `CRenderer` queues on/off live, step draw-by-draw through a frame (mini built-in RenderDoc!), inspect active `ShaderVariantKey` defines & generated GLSL, view texture/render-target previews (depth buffer, shadow map, HDR bloom targets), and toggle wireframe / normals / UV / overdraw / mipmap-density debug shaders.

### 3.6 Cheat, Sandbox & Debug Visualization Suite
Building on and vastly expanding the RPCS3 ImGui mod (`imgui-test/ppu/module.cpp`):

- **Hero Cheats & Sandbox:** God mode / invulnerability, 1-hit kill, infinite mana / fury / flight stamina, free flight anywhere (remove altitude ceiling `m_fFlightFloorLevel` & flight stamina drain), noclip, super speed, jump multiplier, instant element switching & all-element max upgrades, instant armor/costume swap, Spyro/Cynder swap anywhere, gem/XP editor, unlock all chapters/bonuses/artwork.
- **Physics & World Tuning:** Live sliders for `CKSrvPhysics` gravity, time scale (`g_pTimeManager->m_fTimeScale` — slow-mo combat!), tether spring radius/stiffness/disable (`CKGrpS08Hero::m_fTetherSpringRadius`), and wind/air-current forces.
- **Entity & Encounter Sandbox:** Spawn any enemy, wave (`CKGrpSquad`), boss (Golem, Malefor, Destroyer), transportable prop, bomb, or bonus orb at crosshair; freeze AI, force AI aggression/faction wars (make enemies fight each other!), toggle HUD/letterbox/UI.
- **3D Debug Overlays (Im3D / Viewport DrawList):**
  - Skeleton-envelope boxes & HP/state/AI-target labels (upgraded from `module.cpp`'s ESP).
  - Attack hitboxes, hurtboxes, projectile arcs, damage spheres (`CKSrvProjectiles`, `CKAbilityElement`).
  - `CKSrvCollision` meshes, `CKPxBody` rigidbodies & joint constraints, `CKSrvDetect` volumes, `NavGrid` cells, `CKGrpS08Hero` catch-up points (`SCatchUpPoint`), camera rail tracks (`CKCameraClassicTrack2` / `PassivePathTrack`), and light radii.

### 3.7 Multiplayer Platform (3 Progressive Tiers)
DotD is a **dream candidate** for multiplayer because it already has two playable dragons, local 2P co-op logic, deterministic simulation, and even a dormant `PS3_CKSrvNetwork` service slot! We can roll out multiplayer in three progressively ambitious tiers:

#### Tier 1: Deterministic 2-Player Online Co-op (Rollback / Input-Delay Netcode)
- **How it works:** Both peers run the exact same deterministic `dotd` simulation (60 Hz logic step, deterministic `Rand_Int`, deterministic animation clock toggle). Only **24-word `CellPadData` inputs** (~32 bytes/frame) are exchanged over UDP (**ENet / GameNetworkingSockets**) or **WebRTC DataChannels** (for zero-install browser-to-browser co-op!).
- **Why it's brilliant:** Requires **almost zero changes to `Spyro2008` gameplay code!** All bosses, puzzles, cutscenes, triggers, physics, and particle effects stay 100% synchronized automatically.
- **Rollback vs Delay:**
  - Start with simple **2–4 frame adaptive input-delay lockstep** (rock-solid, works immediately, zero savestate overhead).
  - Upgrade to **GGPO-style Rollback** once our PIE State Snapshot system (§3.1) can serialize/restore dynamic game state in <1 ms, giving lag-free local feel up to ~150 ms RTT!
- **Desync Detection:** Hash key game state every 30 frames (reusing the exact state-hash infrastructure from `dotd`'s parity tests!) and auto-resync via host snapshot if a desync ever occurs.

#### Tier 2: Untethered Co-op & Local Split-Screen
- **Local Split-Screen:** Render two `RwCamera` viewports (horizontal or vertical split) per frame — one tracking Spyro, one tracking Cynder — using `dotd::gfx`'s flexible render targets.
- **Untethered Online Co-op:** Each client runs its own camera following its own dragon (no forced shared-screen camera!), with optional toggle to disable or widen the tether (`CKGrpS08Hero::ApplyTetherPullToHero`) so Spyro and Cynder can explore freely!

#### Tier 3: 3–8+ Player Custom Multiplayer & Dedicated Server (Client-Server State Sync)
- **Engine Lift:**
  - Revive `PS3_CKSrvNetwork` into `CKSrvNetworkNative` (still sitting at `g_pEngine->m_srvNetwork`, key `0x601`).
  - Generalize `CKGrpS08Hero` beyond 2 heroes (`GetMaxPlayers()`, `GetHeroCount()`, dynamic vectors replacing `kNbHotSpots[2]`, `kNbObjects[2]`, `kNbBoundingVolumes[2]`, and player input stride `player * 50`).
  - Dynamic hero spawning via the Dynamic Object Arena (3+ dragons — Spyro, Cynder, custom-skinned dragons, or even playable enemies/Malefor!).
- **Replication Model:** Authoritative host (or headless dedicated server using `dotd --headless --server`!) replicates entity transforms, animation clips/times, elemental states, attacks/projectiles, HP/damage events, and trigger broadcasts at 30–60 Hz with client-side interpolation & prediction.
- **Unlocks Entirely New Game Modes (via Lua mods):**
  - 4-Player Campaign Co-op (with dynamic enemy HP/wave scaling!)
  - Dragon PvP Battle Arenas (elemental deathmatch / capture the crystal)
  - Flight Racing / Ring Courses (with custom checkpoints & leaderboards)
  - Survival / Boss Rush Co-op & Hide-and-Seek / Prop Hunt

---

## 4. "Next-Level" Features Unique to a Decompiled Game

Beyond the core features requested, here are high-impact ideas that take full advantage of having the complete decompiled engine:

| Feature | Why It's Uniquely Awesome in `dotd` | Engine Hook Points |
|---|---|---|
| **1. Live Shader & Modern Rendering Lab** | `dotd` translates Cg → GLSL at runtime (`cg_to_glsl.cpp`). Editing shaders live lets modders add **PBR lighting, SSAO, dynamic directional shadows (beyond LVL020's shadow service), volumetric fog, cel-shading/toon outlines, water reflections, or CRT/retro filters** with instant Ctrl+S hot-reload! | `platform/gfx/cg_program.h`, `CRenderer` post-FX stages, `CPostRenderingFx`. |
| **2. Asset Replacement Pipeline (HD Remaster Kit)** | Drop-in replacement of DXT textures with **4K PNG/BC7 textures + custom normal/specular maps**, replacement of `RpGeometry` meshes with **glTF 2.0** high-poly models, and replacement of `.RWS` PCM/ATRAC3 audio with **OGG/FLAC** orchestrated soundtracks or custom voice packs. | `CTextureDictionary`, `platform/gfx/raster.cpp`, `platform/audio/rws.cpp`, VFS. |
| **3. Ability, Combat & Particle VFX Designer** | DotD's combat is data-driven (`CKAbilityElement`, `CKS08HeroAbilityHost`, `CKDamage`, `CKSrvProjectiles`, `RpPrtStd` emitters, `CTrailNodeFx`, `CKLightningBoltFxData`). A dedicated **Spell & Combo Forge** lets modders invent brand-new dragon elements (e.g., Water, Crystal, Aether, Plasma), custom breath beams, custom melee combos, and custom particle systems! | `Spyro2008/misc/CKS08*AbilityHost.h`, `k2000/fx/`, `Renderware/rpprtstd/`. |
| **4. TAS, Speedrun Practice & Replay Studio** | `dotd` already has deterministic input playback (`SetPadSource`). Add **Savestates** (save/load slot with F5/F9), a **Piano-Roll Input Editor** (frame-by-frame TAS authoring), **3D Ghost Dragons** (race your PB or a friend's replay!), live speed/altitude/RNG-counter HUD, and one-click practice warps to any fight/skip. | `platform/cell/pad.h`, `CTimeManager`, `CKLoadingManager` snapshotter. |
| **5. Built-In Randomizer & Archipelago Support** | Because `CKS08GameLevelCollectible`, armor chests, elemental upgrades, `CKGrpSquad` enemy pools, and `CKS08GameSpawnPoint` level exits are all structured objects in `GAME.KP3`/`LVLnnn.KP3`, a **native Randomizer** (and Archipelago multiworld client over WebSocket!) can shuffle upgrades, elements, armor, enemies, bosses, and level order cleanly without corrupting progression. | `GAME.KP3` glob objects, `CKS08GameManager`, `CKGrpSquad`, Lua/Network API. |
| **6. Photo Mode & Machinima Camera Studio** | Combine `freecam.h` + `CTimeManager` pause + depth-of-field + custom camera spline keyframes (`CKAnimatedCameraData`) + pose/animation overrides + direct 4K/8K supersampled PNG/video capture (`DOTD_RESOLUTION` + FFmpeg) to turn `dotd` into a **Dragon Machinima Studio**! | `platform/sdl/freecam.h`, `platform/gfx/device.h`, `CKSrvCinematic`. |
| **7. Localization, Dialogue & Flash HUD Editor** | Edit all `CKStdText` strings in `CLocManager` (`00GLC` / `00LLC`) for fan translations, custom quests, or memes, and inspect/skin `Rt2d` / `CKFlashUI` HUD screens — or hide the Flash HUD completely and replace it with sleek Lua/ImGui custom HUDs. | `CLocManager`, `CKFlashManager`, `CManager2d`. |
| **8. In-Browser WebAssembly Modding & Sharing** | Since `dotd` already runs in Chrome via WASM + WebGL2 + OPFS, **drag-and-drop `.dotdmod` files** (Lua scripts, JSON level patches, HD textures, GLSL shaders) can run straight in the browser — and with WebRTC Tier 1 co-op, friends can click a link, load the same mod, and play co-op together with zero install! | `dotd/web/`, `platform/web/hostfs_web.cpp`, Emscripten JS bridge. |
| **9. AI & Boss Behavior Studio** | Edit `CKGrpFightZone` encounter waves, `CKS08EnemyCpnt` aggro/stats, `CKGolemPhaseBase` / `CKHkS08Malefor` boss phases, or attach custom Lua behavior trees to create brand-new bosses, custom gauntlets, or "Play as Malefor / Golem / Enemy" possession modes! | `Spyro2008/hooks/CKHkS08Enemy.h`, `CKGrpFightZone`, `CKGolemPhaseBase`. |
| **10. Headless Automated Mod Validator & CI** | Because `dotd --headless` already runs full game logic at 10x+ real-time speed, mod authors can run `dotd --headless --validate-mod mymod/` to automatically verify VFS paths, delta patch targets, Lua syntax, missing object references, and memory leaks before publishing! | `dotd --headless`, `Kp3_LoadCheckStats`, `dotd::mem::Tracker`. |

---

## 5. Deep Dive: Can We Make It an "Almost Game-Engine"?

Yes — let's compare what makes Unity / Godot / Unreal a "game engine" versus what `dotd` already has and what's needed to cross that threshold:

| Game Engine Capability | Already in `dotd`? | What We Add to Reach "Engine Grade" |
|---|---|---|
| **Scene Graph & Transforms** | Yes (`CSGRootNode`, `CSGBranch`, `CNode`, `RwFrame` LTMs) | Dynamic reparenting, ImGuizmo TRS editing, Undo/Redo, Prefabs |
| **3D Renderer & Materials** | Yes (GL 3.3 / WebGL2, 23 render stages, MatFX, Cg→GLSL, HDR, MSAA/FXAA) | Live GLSL shader hot-reload, render-to-viewport FBO, glTF 2.0 mesh/texture importer |
| **Physics & Collision** | Yes (`CKSrvPhysics` rigidbodies + 6 joint types + `CKSrvCollision` + `NavGrid`) | Runtime collider/body creation API, 3D debug wireframe, navmesh rebaker |
| **Animation & Skinning** | Yes (`RpHAnim`, `RpSkin`, `RtAnim`, `AnimBlendSlot`, event marks) | Timeline scrubber, bone attachment UI, glTF animation importer |
| **Visual & Text Scripting** | Visual triggers & cinematics ALREADY in engine (`CKSrvTrigger`, `CKSrvCinematic`) | ImNodes visual graph editor + hot-reloadable Lua scripting + C++ Event Bus |
| **Audio & Video** | Yes (SDL3 mixer, RWS music/speech, Bink/VP9 video via FFmpeg) | Loose OGG/WAV/MP4 VFS overrides + live audio mixer/soundbank previewer |
| **Asset & Level Pipeline** | Read-only KP3 loader (fixed arrays, 1 sector at a time) | **Dynamic Object Arena + Multi-Sector Residency + `.dotd-patch` & `.dotd-scene` Open Level Loader** |
| **Inspector & Reflection** | Typed C++ headers + libclang tooling exist | Build-time `libclang` reflection table generator for all 562 classes |
| **Packaging & Standalone Mods** | `launcher.cmd` builds/runs native exe; `pack_wasm.bat` builds web site | Mod packager, dependency resolver, standalone "Mod Profile" shortcuts |

### The 4 Structural Upgrades That Unlock True "Game Engine" Mode
If we only focus on the 4 highest-leverage engine upgrades, everything else snaps onto them naturally:
1. **Dynamic Object Arena (`DotdDynamicArena`):** Allows spawning/destroying any of the 562 `IKSerializable` classes at runtime *outside* `CKLoadingManager`'s fixed KP3 arrays, using a reserved high-bit object reference namespace (`0x80000000 | arenaId`) so `DecodeObjectId` / `CKSrvTrigger` / `CKSrvCollision` treat spawned objects identically to disc objects.
2. **Resizable Service Pools:** Lift fixed load-time allocations in `CKSrvTrigger` (`m_aAllocatedActions`, `m_apAllocatedStarterDatas`), `CKSrvFx`, `CKSrvCollision`, and `CKSrvPhysics` (`m_unk114` contact joint pool) to dynamic vectors when `--editor` or `--mods` is active.
3. **Hardened Level Unload & State Reset:** Finish the remaining unload/shutdown cleanup paths noted in `HANDOFF.md` (`CKBundle_ShutdownHooks`, `OnDeactivate`, stale pointer clearing across `PS3PadDevice` / render queues / shadow service) so PIE Stop/Restart, quick level warps, and hot-reloads are 100% crash-free.
4. **Multi-Sector Residency & Open Scene Loader:** Allow `CKLevel` to keep all sectors of a level loaded simultaneously on modern PCs (32 GB RAM vs PS3's 256 MB!), and allow loading a brand-new blank level template (`.dotd-scene`) so creators aren't limited to modifying the 12 original levels.

---

## 6. Evolving `launcher.cmd` / `launcher.ps1` into a Modding Hub

Right now, `dotd/launcher.cmd` → `dotd/launcher.ps1` is a clever zero-dependency Windows Forms launcher (game folder/ISO check, MSVC build, `dotd.ini` graphics/game settings, RPCS3-style keybinder). As the modding platform grows, how should the launcher evolve?

### Recommended Architecture: Keep `launcher.cmd` Lightweight + Upgrade into a Tabbed Hub (or Hybrid C++/ImGui Launcher)

There are two strong options — **Option B (Hybrid)** is strongly recommended:

- **Option A — Expand `launcher.ps1` (Short-Term / Phase 1):**
  Add two new tabs to the existing WinForms launcher:
  - **Mods Tab:** Checklist of discovered mods in `mods/`, drag-or-up/down load-order priority, conflict detector (shows if two mods override the same VFS file or object ID), profile selector (`Vanilla (Parity)`, `Modded Play`, `Creator Studio`, `Co-op Online`), and "Install `.dotdmod`..." button.
  - **Launch Mode Split:** `Play` | `Play + Studio (--editor)` | `Host / Join Co-op` | `Quick Warp (--level N)`.
  - *Pros:* Zero extra dependencies, works immediately. *Cons:* Windows-only, WinForms gets clunky for rich mod thumbnails, multiplayer lobbies, and asset browsers.

- **Option B — Hybrid Bootstrapper + Native Cross-Platform ImGui/SDL3 Hub (Recommended for Phase 2+):**
  - Keep `launcher.cmd` / `launcher.ps1` purely as the **Windows zero-install bootstrapper & builder** (checks compiler/game disc, builds `dotd.exe` + `dotd_studio.exe` if missing).
  - Add a **built-in Launcher / Mod Hub mode** right inside the SDL3 + ImGui app (`dotd.exe --launcher`, default when double-clicked):
    - Works identically on **Windows, Linux, macOS, Steam Deck, and WebAssembly**!
    - Features: **Play / Mod Manager / Profiles / Graphics & Controls / Multiplayer Lobby & Server Browser / Create New Mod Wizard / Launch DotD Studio / Build & Package Mod**.
    - Eliminates duplicating `dotd.ini` parsing, key tables, and game checks between PowerShell and C++!

---

## 7. Critical Guardrails (Protecting What Makes `dotd` Special)

Before writing a single line of modding code, four non-negotiable rules should be baked into the design:

1. **Zero-Regression Vanilla Parity Mode:**
   - Default `dotd.exe` (without `--mods` / `--editor`) MUST execute the exact original code paths, keeping all 49+ tests, `newgame_test`, all 8 bit-exact RPCS3 replays (`lvl010 full`, `lvl020-full`, `fight`, `breath2`, etc.), and the heap fill test 100% passing.
   - All engine-lifting changes (dynamic arena, resizable pools, multi-sector, custom shaders, unlocked hero count) sit behind explicit runtime flags (`dotd::mod::IsModMode()`) or clean virtual/hook seams that are no-ops in vanilla mode.
   - Keep `DOTD_PS3_LAYOUT=1` (x86 parity build) unbroken — never insert editor-only fields directly into `DOTD_ASSERT_SIZE`-checked K/Kal engine structs! Store editor metadata (names, selection state, undo history, Lua user-data, tags) in **external sidecar hash maps keyed by `IKSerializable*`**.
2. **Original Disc Files Remain Strictly Read-Only:**
   - Every save, patch, exported asset, shader edit, and compiled level writes exclusively to user workspace folders (`mods/`, `%LOCALAPPDATA%\dotd\`), never touching `PS3_GAME/USRDIR`.
3. **Clean License & Copyright Separation:**
   - Mods distribute only original creator assets, Lua scripts, GLSL shaders, and **delta patches** (referencing disc assets by ID/path) — never redistributed copyrighted `.KP3`, `.RWS`, `.VID`, or `EBOOT` bytes.
4. **Memory & Safety Hygiene:**
   - Respect the repo's memory discipline (streaming large assets, bounded undo stack & snapshot ring buffer so PIE snapshots don't balloon RAM).
   - Explicitly warn users before loading native C++ `.dll` plugins (whereas Lua scripts and `.dotd-patch` files are sandboxed and safe to auto-load, even in multiplayer!).

---

## 8. Phased Implementation Roadmap

A realistic, incremental roadmap where **every phase delivers immediate playable/usable value** rather than waiting months for a monolithic rewrite:

```mermaid
flowchart LR
    P0["Phase 0<br/>Guardrails & Hooks"] --> P1["Phase 1<br/>VFS, Reflection &<br/>In-Game Dev Suite"]
    P1 --> P2["Phase 2<br/>DotD Studio<br/>(Level/Anim/Trigger)"]
    P2 --> P3["Phase 3<br/>Lua SDK &<br/>Asset Pipeline"]
    P1 --> P4["Phase 4<br/>Multiplayer<br/>(Tiers 1 -> 3)"]
    P3 --> P5["Phase 5<br/>Full Engine Mode<br/>(Custom Levels & Hub)"]
    P4 --> P5
```

### Phase 0 — Foundation & Hardening (1–2 weeks)
- Harden level-unload / sector-unload cleanup paths (zero crashes when rapidly switching levels or restarting).
- Add sidecar `ObjectNameMap` loader reading the hidden Latin-1 name tables from `GAME.KP3` and `LVLnnn.KP3`.
- Establish `dotd_mod` CMake static library (opt-in `DOTD_ENABLE_STUDIO=ON`, zero binary impact when `OFF`) and ensure `work/tests_x64.cmd` stays 100% green.

### Phase 1 — VFS, Auto-Reflection, Memory Profiler & In-Game Overlay (2–4 weeks)
- Implement **Layered VFS** in `platform/cell/fs.cpp` + `.dotdmod` manifest parser + `launcher.ps1` Mods tab.
- Build **`work/gen_reflection.py` (libclang)** generating runtime metadata for all 562 classes.
- Integrate **Dear ImGui (Docking)** into SDL3 + GL 3.3 (and WebGL2!), toggled with `F4`.
- Ship first live tools:
  - **Object Manager Viewer & Reflected Inspector** (with original studio names & live `MessageProc` sender)
  - **Level / Sector / Spawn Warper**
  - **Cheat, Sandbox & 3D ESP / Hitbox / Collision Visualizer**
  - **Memory Manager & Unified CPU/GPU Render-Stage Profiler**

### Phase 2 — DotD Studio: Level, Animation & Trigger Visual Editors (4–6 weeks)
- Docked **Viewport Mode** (render game FBO into ImGui pane) + upgraded Editor Camera (orbit/focus/freecam) + **3D Object Picking + ImGuizmo TRS** + Undo/Redo.
- **Delta Patch Serializer (`.dotd-patch.json`)** — save/load non-destructive level & object edits + PIE Snapshot/Revert.
- **Animation & Skeleton Studio** — clip browser, timeline scrubber, blend slot viewer, bone overlay, attachment & mark editor.
- **Trigger & Cinematic Node Graph (`ImNodes`)** — live signal visualization, trigger breakpoints, condition/action editing.
- **Live Cg/GLSL Shader Hot-Reloader** + Lighting/Fog/Post-FX Studio.

### Phase 3 — Scripting SDK, Dynamic Spawning & Modern Asset Pipeline (4–6 weeks)
- **Dynamic Object Arena** + resizable service pools (spawn arbitrary enemies, props, FX, triggers at runtime).
- **Lua (Luau/LuaJIT) Scripting Runtime** with reflection bindings, Event Bus, ImGui mod UI API, and Ctrl+S hot-reload.
- **glTF 2.0 Importer/Exporter** (meshes, skeletons, animations) + loose **PNG/BC7 Texture** & **OGG/WAV Audio** loaders.
- **Ability / Spell / Particle VFX Editor** + **TAS / Replay / Savestate Studio** + **Randomizer Framework**.

### Phase 4 — Multiplayer Platform (Can Run in Parallel After Phase 1!)
- **Tier 1 (2–3 weeks):** Deterministic 2-Player Online Co-op via `SetPadSource` over ENet (native) + WebRTC DataChannels (WASM browser!), with lockstep delay → GGPO rollback upgrade + state-hash desync checks.
- **Tier 2 (2–3 weeks):** Local Split-Screen (dual `RwCamera`) + Untethered Online Co-op (independent cameras, configurable tether).
- **Tier 3 (4–8 weeks):** Revive `PS3_CKSrvNetwork` → `CKSrvNetworkNative`, lift 2-hero limit in `CKGrpS08Hero`, add headless dedicated server (`--headless --server`), state-delta replication, and Lua custom game modes (4P Co-op, PvP Arena, Dragon Racing).

### Phase 5 — Full "KalStudio" Game-Engine Mode & Ecosystem
- Lift 1-sector-at-a-time cap (**Multi-Sector Residency**).
- **Open Custom Level Loader (`.dotd-scene`)** — author brand-new levels from scratch (blank template, terrain/glTF world, collision/navmesh baker, custom cutscenes, custom music, custom objectives).
- **Native Cross-Platform ImGui Mod Hub & SDK** (graduating from `launcher.ps1` WinForms while keeping `launcher.cmd` as the Windows bootstrapper), plus optional **KP3 Exporter** for PS3/RPCS3 back-porting and a headless `--validate-mod` CLI.

---

## 9. Recommended Concrete Technology Stack (Minimal Bloat, Native + WASM Compatible)

| Need | Recommended Library | Why It Fits `dotd` |
|---|---|---|
| **Editor UI & Docking** | **Dear ImGui** (`docking` branch) | Already proven in `imgui-test/`; official SDL3 + OpenGL3/WebGL2 backends; zero heavy runtime. |
| **3D Gizmos** | **ImGuizmo** | Single-header/tiny C++, drops straight onto ImGui viewport with RenderWare camera matrices. |
| **Visual Node Graphs** | **ImNodes** (or `imgui-node-editor`) | Lightweight, native ImGui styling, perfect for `CKSrvTrigger` & `CKSrvCinematic` graphs. |
| **Scripting** | **Luau** (or **LuaJIT + Sol2**) | Luau is sandboxed, fast, typed, compiles cleanly to **both MSVC x64 and Emscripten WASM** (LuaJIT does not run in WASM). |
| **3D Assets (Import/Export)** | **cgltf** + **tinygltf** (or **fastgltf**) | Lightweight C/C++17, zero external deps, handles meshes, skins, rigs, and animations cleanly. |
| **Textures (HD Packs)** | **stb_image** + existing S3TC/ASTC path | Single-header PNG/JPG/TGA loading straight into `dotd::gfx::CreateTexture`. |
| **Audio (Custom Music/SFX)** | **stb_vorbis** / **dr_wav** (or existing FFmpeg) | `dotd` already builds FFmpeg & Vorbis (`OgvFile` in `rws.cpp`)! Zero new deps needed. |
| **Networking (Native)** | **ENet** or **Valve GameNetworkingSockets** | ENet is tiny, reliable/unreliable UDP channels, MIT license; GNS adds NAT punchthrough & relay. |
| **Networking (Web/WASM)** | **WebRTC DataChannels** (via thin JS bridge) | Enables serverless P2P browser-to-browser co-op using the existing `dotd/web/` build! |
| **Serialization (Patches/Manifests)** | **nlohmann/json** + **toml++** | Header-only C++17, human-readable, git-friendly diffs for collaborative mod teams. |
| **Reflection Codegen** | **Python + libclang** (`work/gen_reflection.py`) | Already installed and proven in this exact repo (`work/scratch-structapply/drefs.py`)! |

> **Key takeaway on LuaJIT vs Luau:** Because `dotd` already has a working, high-performance **WebAssembly browser build**, choosing **Luau** (or standard Lua 5.4 + Sol2) over LuaJIT guarantees that **every script mod works identically on Windows, Linux, phones, and Chrome WebAssembly** without maintaining two scripting runtimes.

---

## 10. Open Design Decisions to Confirm Before Phase 0

Before starting implementation, a few architectural choices are worth deciding together:

1. **Primary First Target:** Would you rather prioritize **In-Engine Studio & Level/Object/Animation Editing** first (Phases 0→2), or fast-track **Tier 1 Online 2P Co-op** right after Phase 0?
2. **Scripting Language Preference:** **Luau** (fast, sandboxed, optional gradual typing, works on WASM + native), **Lua 5.4**, or **C# / AngelScript / C++ DLLs only**?
3. **Launcher Direction:** Keep extending **`launcher.ps1`** for Windows speed/simplicity first, or move straight toward a **built-in SDL3 + ImGui Launcher/Mod Hub** inside `dotd.exe`?
4. **PS3/RPCS3 Round-Tripping:** Is exporting edited levels back to binary `.KP3` for PS3/RPCS3 important to you, or should we optimize purely for native/WASM `dotd` using modern `.dotd-patch` + `.dotd-scene` formats?
5. **Single Binary vs Separate Studio Build:** Should the Studio UI live inside `dotd.exe` behind `--editor` / `F4` (convenient toggle during play), or as a separate `dotd_studio.exe` target linking `dotd_game`? *(Recommended: single `dotd.exe` with compile-time `DOTD_ENABLE_STUDIO` toggle — off for lean/parity releases, on for dev/modding builds.)*
