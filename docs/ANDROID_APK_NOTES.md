# Official Android release (Humble Bundle APK): what it gives us

Source: `Game/SonicAndSegaAllStarRacing_1407868443.apk` (package `com.sega.ssasrsa`, 472 MB).
Analysed 2026-12-17. Outputs are in `extract/apk*` (git-ignored). To regenerate, see the end of this file.

## TL;DR
The Android release is **Sumo's own port of the DS/mobile codebase**, not of the console game:
- the same 8 themes and tracks as the DS game (BH, CP, FF, HOTD, JSRF, Samba, Seaside Hill, Monkey Ball);
- game logic still in **fixed point** (`STFx32`, plus a reimplementation of NitroSDK `FX_*`, `MTX_*`, `VEC_*`: 69 functions);
- the **same `SSRT` tuning tables** (Pickup/RacerParams). The racer stats are **identical** to the DS ones;
- the same Sumo **iSAL** audio library and `STAudio`/`STAudioCue`;
- **renderer and assets were replaced**: Siff/Forest models (`.sif`/`.sig`), the `.star` UI and GLES, instead of the DS display-list assets, `.rel` and GX.

`lib/armeabi/libssasrsa.so` (ARMv5/v7 ARM, 2.4 MB) **exports 8,363 demangled C++ symbols**: the `ST*` game classes, `Su*` engine, `iSAL*` audio and UI screens. It is the best naming reference we have for the DS binary's game layer.

## Directly usable findings

### 1. SSRT tuning format, fully decoded (`scripts/analysis/ssrt_dump.py`)
- Layout: `'SSRT', u32 ntables, u32 table_off[]` → table `{u32 hash, char name[32], u32 n, u32 rec_off[n]}` → record `{u32 n, u32 hash, char name[32], {u32 key, u32 type, u32 value}[n]}`. All offsets are file-absolute.
- **Hash = Bob Jenkins lookup2, seed `0x04C11DB7`** (`sumohash()` in the .so). Case-sensitive, no normalisation.
- Types: `fx` (fx32 20.12), `int`, `uint`, `string` (value = file offset); any other type hash = an enum/record name (`On`, `Off`, `Easy`, `Random`, `S2`, ...).
- The field names come from the .so strings: `Max Speed`, `Drift Turn Speed`, `Boost Time 1..3`, `Drift Assist`, `Homing Air Control`, ...
- **The DS RacerParams covers 21 racers**, including the cut Alex Kidd, Opa-Opa, Bonanza Bros, Big, Amy, Virtua_Fighter and House_Of_The_Dead. Android keeps 14.
- Decodes: DS `Params/RacerParams.dat`, `Params/PickupParams.dat`, `FrontEnd/FrontEndParams.dat`, `FrontEnd/FrontEndMissionParams.dat`. Most mission field names are still unresolved (their names are in neither binary).
- Uses: the same hash probably keys entity properties (`STHash` in `SetPropertyFx32(STHash, long)` etc.) and track entity data. A data-driven tuning or mod layer can read and write these tables (the wishlist asks for 8 racers, 9 laps and a 2nd item slot).

### 2. Intro video already in 16:9
`res/raw/intro_full.m4v`: H.264 **480×270 (16:9)** + AAC 44.1 kHz, **96.7 s**, the same length as the DS `Movie/DSintro.mods` (1451 frames @ 15 fps, 256×192).
→ The port can play this through Android `MediaCodec`/`MediaPlayer` instead of recompiling the Mobiclip decoder in `.rodata` (see AGENT_LOG). This is the user's own purchased copy, for personal use.

### 3. Wishlist pointers in the symbols
| Wishlist item | Where Sumo did it on Android (symbol) |
|---|---|
| vibration | `STVibration::{VibrateSmall,Medium,Big,Long,Vibrate(int,int,int,int)}`. The DS has the same layer (Rumble Pak), mapped below. **`Vibrate()` is an empty stub on Android** (`bx lr`), so that build never vibrated. |
| analog steering | `STPlayerControllerHuman::CalcTiltSteer`, `GetTiltScale`, `kMIN/kMAX_TILT_SCALING`, `ControlsMenu::UpdateSteeringAssist` (`Drift Assist` and `DRIFT_STEERING_*` constants in .rodata) |
| drift reliability | `DRIFT_STEERING_DEADZONE/BUMP/MAP/MAX`, `DRIFT_MIN_TURN_SCALE`, `DRIFT_STEP_POINT_*`, `DRIFT_STEP_BOOST_*` (debug-tunable globals) |
| single-screen HUD | `STGameHud`, `HUD`, `STHUD_Sprite*Element`: the Android HUD is already single-screen |
| AI / item tuning | `STPlayerControllerAI::{CheckUsePowerUp,SetWeaponDelay,CheckFireBackwards}` |

### 3a. Rumble: the DS layer, identified via the Android presets
The preset arguments are the same in both builds. That is how the DS functions were found:

| DS (ARM9, Thumb) | Android name | args (r0, r1, r2, r3) | Android callers (= event) |
|---|---|---|---|
| `F_02037304` | `STVibration::Vibrate(int,int,int,int)` | — | — |
| `F_02037364` | `VibrateLong` | 1, 15, 300, 20 | `STRacer::SetState` |
| `F_02037378` | `VibrateBig` | 4, 15, 150, 10 | `FlipInternal`, `UpdateWallCollision`, `SetState` |
| `F_02037388` | `VibrateMedium` | 2, 15, 150, 8 | `NegativeImpact`, `DoImpactBodyRoll`, `UpdateWallCollision` |
| `F_02037398` | `VibrateSmall` | 1, 7, 150, 4 | `UpdateHandling` |
| `F_020373A8`, `F_020373D8` | probably `StopVibration` / `SetPaused` | — | `F_020373D8` is called from `F_02036E98` (frame/pause path) |

- DS callers of the presets: ITCM `0x01FFB00C` and `0x01FFD0B0` (hot racer code), `0x02027F0C`, `0x02028xxx`, `0x02029364`, `0x02054E78`. These are presumably the `STRacer` methods above, so they are also anchors for naming racer functions.
- `F_02037304` (DS) bails out in three cases:
  - the options byte `[*(0x027E0064) + 0x11C]` == 0 (rumble setting?);
  - the state at `0x0211475C` is busy;
  - the boot type `*(u16*)0x02FFFC40 == 2` (Download Play child).

  Otherwise it stores count, r2 and r3 plus r1 per pulse into `0x0211475C+…` and calls the SDK slot driver `F_020E03F4(0x02114760)`.
- Slot (CTRDG) code: around `0x020DFED0`–`0x020E04FC`; `F_020DFF60` probes `0x0801FFFE` (the pak-detection read).
- **Port plan: native override of `F_02037304`** → Android `Vibrator`/`VibrationEffect.createWaveform` (or the controller's vibrator via `InputDevice.getVibratorManager()`, API 31+; API 19 on Shield: `Vibrator.vibrate(long[] pattern, -1)`).
  - Keep the settings and Download Play gates; drop the busy and pak checks.
  - Stub the CTRDG cluster.
  - The exact meaning of r1/r2/r3 (strength / period / duration in frames?) is still to be read from `F_020E03F4`.

### 4. Other content
- `res/raw/music_*`: MP3 streams per theme (`*_intro`, `*_main_a`, `*_ending`), plus menus and rank jingles. The DS uses SDAT sequences (`Audio/ssr.sdat`). These could serve as an optional "HD music" pack.
- `assets/packres.png` = a Sumo **`D0` pack** (not a PNG): 211 files, back to back after the name directory. Tool: `scripts/analysis/apk_packres.py`. Contents: `tracks/*.sif|sig` (+ `_low` LODs, zlib `COMP`), `racers/*.sif|sig` (`FOREST` magic), `*.star` UI, `.ghost`, `params/*.dat` (SSRT; `recordparams.dat` is gzip), and the `audio.ind`/`starindex_*.ind` (`INDF`) indexes.
- **Not** directly reusable: the 3D formats (Siff/Forest ≠ DS track `pNd/pNm/pNt/pNa` display-list data), the ghosts (different format), and the online code (OpenFeint, Tapjoy, ads).

## HQ assets: using the APK in the port (2026-12-19)
When the player's own copy of the APK sits next to the ROM (host: the ROM's folder or `-apk PATH`; Android: the
folder holding `sasr.nds`, any `*.apk` name), the port can use its assets. Three switches, one per class
(`sasr/hq.h`, stored by `sasr/portcfg.h` as `hq.tracks` / `hq.racers` / `hq.audio` in `sasr.cfg`, default on;
script setting ids 16..18, read-only availability 24..26 for the future settings screen). A class is used only
when the APK was found **and** the port supports it, so a missing APK always means the DS data.

| Class | State |
|---|---|
| audio (music) | **Done.** The APK's MP3 themes replace the DS sequenced music. Sound effects and voices stay DS (`audio.wad` not decoded). |
| tracks | APK track model drawn in place of the DS track chunks (16 courses + 3 arenas; others stay DS). DS props the APK model contains are hidden (measured per prop). Format, map and renderer: docs/APK_FOREST_FORMAT.md. |
| racers | Switch only. Same, plus skinning and the racer animation states. |

Settings stub (no settings screen yet): host `-hq MASK` (bit 0 tracks, 1 racers, 2 audio), **F7 in the host window
toggles the music live** (saved to the cfg), `-hqflip F` (debug: flip the music at frame F), `-noapk`; Android
`debug.sasr.hq=MASK`, `debug.sasr.noapk=1`. Log lines `hq: ...` at boot say what was found and what is in use.

### Code
- `runtime/src/apk.c` (`sasr/apk.h`): finds and validates the APK (it must hold `lib/armeabi/libssasrsa.so` and
  `assets/packres.png`), reads the zip central directory, and indexes the packres D0 pack. Stored members are
  read in place at their file offsets (every media file and packres are stored), nothing is extracted.
- `runtime/src/hq.c` (`sasr/hq.h`): availability per class + the switch.
- `runtime/src/sound/snd_music.c`: the music replacement; `third_party/minimp3` (CC0) decodes.

### How the music replacement works
- **The DS sequencer keeps playing** every sequence. The hardware channels owned by a replaced player's tracks are
  left out of the mix (`snd_hw_set_mute`, recomputed by the driver each interval; a channel keeps its mute through
  its release tail). Game-visible sound state is untouched: state hashes with the switch on and off are identical
  (Turbine Loop GP run, 25 hash points), and switching off mid-song gives output bit-identical to the DS run
  26 ms (the fade) after the switch.
- **Which sequence:** matched by its data against the SSEQ files of `/Audio/ssr.sdat` from the ROM image (names
  from SYMB). No game code is hooked; a mod folder's SDAT is matched the same way.
- **Follows the DS player:** held while only prepared (the race intro is prepared during the load and started
  at the countdown) or paused; level = player volume + player fader + track 0 fader (NNS volume and fades); an
  explicit stop fades out over 30 ms; a once-only MP3 outlives its sequence when that ends naturally and stops when
  the next music starts; a once-only MP3 that ends first stays attached (silent) so the DS tail stays muted.
- **Map** (built in, `k_default_map`): `SEQ_menu` → `music_main_menu`, `SEQ_missionmode` → `music_mission_menu`,
  `SEQ_networkmode` → `music_network_menu`, `SEQ_raceintro` → `music_{theme}_intro` (samba/jsr intros direct),
  `SEQ_win` → `music_{theme}_ending`, each theme's 3 DS course songs → `music_<theme>_main_a` (Samba:
  `main_alt`). `{theme}` = the last `/Tracks/<dir>/` read (BH bh, CP cp, FF ff, HOTD hd, JSRF js, SDA sa,
  SMB/Monkey sm, SSH/SeasideHill sh). Unmapped (DS kept): `SEQ_lose`, `*_loserace`, podium, replay, credits.
  Unused APK files: `music_play_mode`, `music_shop_menu`, the mission rank jingles.
- **Override:** `<mods>/Audio/hq_music.txt` (reaches the ROM image like any mod file): `SEQ_name = file [loop|once]`,
  `SEQ_name = ds`, `level = 1.3`, `#` comments. Verified with a test file (SEQ_menu → a looping jingle).
- **Decoding/mixing:** 16 KB read window on the APK, minimp3 frame by frame on the game thread inside the mixer,
  gapless (Xing frame skipped; LAME delay + 529 / padding; the Xing frame count excludes the tag frame, checked
  by counting frames), cubic Hermite resampling to the output clock (which runs on emulated time, so rate control
  applies to the music too). Level 1.3 = RMS match of the menu theme against the DS menu music (host WAVs).
- **Cost:** host within noise; Shield race emulation 11.22 ms (MP3) vs 11.31 ms (DS), same underrun counts
  (the boot and race-load underruns are older and happen either way).

### Tracks and racers: what is missing
The `.sif` (structure, `FOREP` magic; tracks zlib-wrapped in `COMP`) + `.sig` (GPU data: index/vertex buffers)
pairs are Sumo's Forest format (`Siff::Forest::*`, `ForestLoader::Link` relocates its pointers,
`SuRenderForest` / `SuRenderTree` / `SuRenderMesh` draw it, `SuCubicAnimation*` animate it). The work, in order:
1. decode the Forest format offline (`ForestLoader::Link` + `SuRenderMesh` in the .so are the reference);
   a Python dumper to OBJ/glTF + textures to check against the game;
2. tracks: check that APK track coordinates equal the DS ones (same fx32 game logic and collision, so likely a
   fixed scale), then draw the APK mesh with the game's camera instead of the DS track display lists (gx
   already records the game's projection; the DS track sections would be skipped, collision untouched);
3. racers: per-racer skinned meshes driven by the DS racer state (position/rotation from the racer object,
   the animation state from `STRacerAnimation`), drawn in place of the DS racer models;
4. the switches then only need `sasr_hq_available` to say yes for that class.

## Proposed follow-up: name DS functions from the .so
- 267 strings occur in both binaries (entity property names such as `LevelProperties`, `JumpTarget`, `FogColour`, `ClampToGround`, plus heap names, iSAL class names and tuning fields).
- Plan:
  1. Map string → function in the DS binary (absolute literal-pool refs) and in the .so (PIC `ldr rX,=off; add rX,pc,rX`).
  2. Propagate along call graphs and constants such as `0x04C11DB7` (sumohash callers) to name the `ST*` game-layer functions.
  3. Store the results as dsd/Ghidra symbols.
- Importing the .so into the Ghidra project (plain ELF, ARM LE) gives a named side-by-side reference straight away.
- Caveats: the instruction sets differ (DS Thumb vs .so ARM), the compilers differ (mwcc vs GCC 4.x), and the C++ was refactored for mobile. Expect a partial match, not a 1:1 one.

## Regenerate
```
# list / extract the pack (fast; seeks inside the stored zip member)
.venv\Scripts\python.exe -I scripts\analysis\apk_packres.py Game\SonicAndSegaAllStarRacing_1407868443.apk list
.venv\Scripts\python.exe -I scripts\analysis\apk_packres.py Game\SonicAndSegaAllStarRacing_1407868443.apk extract extract\apk_pack params/
# everything else in the APK: unzip all but assets/packres.png into extract\apk
# symbols: <ndk>\llvm-nm -D --defined-only -S libssasrsa.so | llvm-cxxfilt > extract\apk_analysis\symbols.txt
.venv\Scripts\python.exe -I scripts\analysis\ssrt_dump.py extract\files\Params\RacerParams.dat
```
