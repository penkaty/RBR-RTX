# Changelog

Each entry says what changed and why it was done that way. Newest first. Measurements are frame times on an
RTX 2080 Ti at 1080p (RTX Remix 1.5.2 up to 0.3.0, Remix Plus from 0.4.0), same view, repeated runs agreeing within 0.1 ms.

## 0.4.2 (2026-12-29)

> **Intermediate / unfinished release:** This packages the current RSF v76 + Remix Plus v-next work in progress ahead of **0.5.0**, where these systems will be expanded and polished. Development has been slower lately because I have been busy developing an rFactor 2 framework.

### RSF Update & Runtime Compatibility
- **Supports the latest RallySimFans (RSF v76) update and RBRHUD 0.5.0.23:** proxy compiled with `/Oy- /hotpatch` and non-inlined `IDirect3DDevice9` hooks so RBRHUD's PolyHook2 detours attach cleanly without crashing.
- **Rebuilt on Remix Plus v-next (`API 1.19.0`) & upstream `dxvk-remix` sync:** includes `AssetKeyEXT` USD diffuse inheritance, 32-bit bridge forwarding for `UpdateMaterial`, `ClearCoatEXT`, `TextureTransformEXT`, and `DetailLayersEXT`, `REMIXAPI_WIND_MODEL_VERTEX_SINE` (rev 3) + `TEXCOORD1` mesh slot, generic `EMISSIVE_MASK_MULTIPLIES_ALBEDO`, GPU car rain killbox & camera-relative rain trails, and bridge child-teardown safety guards.
- **Packaged runtime updated to `RemixPlus-v05`** (`6741cacd1`; `build.ps1` default path updated).

### Retained Remix API World (`apiworld`), Foliage & Skinning
- **Zero-D3D9 3D world/car/sky/spray completion (Track 1):** opaque/z-writing `CarGlass.vso` routed to `RBR_WC_CAR`; untextured 3D perspective FF draws routed through `rbrrtx_apiworld_draw_ff_untextured()`; start-gantry countdown clock (`544BB1AB506B2F73`) routed via `rbrrtx_apiworld_draw_clock()`; `SH_ANIM` (`RL*Anim.vso`) enabled with `c85.yz` UV scrolling; `SkyDome`/`Clouds` auto-skipped under NUMOS unless manually toggled via Key `6`; wet/water/splash emitters moved into API spray (`fx_wet`/`fx_splash`/`fx_carwater`, Key `0` restores game emitters).
- **GPU foliage sway & water UV scroll (Track 2):** `RLSingleTextureSway.vso` wired through `REMIXAPI_WIND_MODEL_VERTEX_SINE` (rev 3) with distance fade/hysteresis, hybrid NUMOS rain/snow wind coupling (preserving `|c36|` scaling), hybrid flag separation with Flag enthusiasm control and per-chunk variation, live Foliage Wind controls in **F3 -> Atmosphere** (`atmosphere.ini [wind]`), and `c85.yz` UV scrolling on `SH_WATER`.
- **GPU skeletal skinning (Track 3, WIP):** `skinning.cpp` / `skinning_logic.hpp` shadow-capture `HedgeHog3D.dll` `UpdateSkinning` bone palettes and forward them through `BonePaletteEXT` (`gpu_skinning = 1` in `materials.ini`, `CreateHostBuffer` / `BufferWritten` bridge forwarding).

### Materials, Glass, Lighting, Rain & Fixes
- **OpenPBR / Clearcoat & surface detail normals:** fixed unlinked `openPbr`/`coat` chains; added tiled ground/road/rock `DetailLayersEXT` micro-detail normals with shipped `*_n.dds` and `surface-classes.txt`; tuned car paint clearcoat (`0.55`/`0.12`, `roughness <= 0.32`, `metallic 0.18`) and matte car rims (`0.62`/`0.12`, `diffuseRoughness 0.55`) to reduce stationary DLSS-RR blur.
- **2-pass car glass, stickers & windscreen raindrops:** `unlitBlendedGlass` falls through to `TranslucentEXT` (fixes black unlit outer taillights); zero-copy `glassPass == 1` stickers with 5 mm `-camForward` nudge; animated windscreen raindrops routed via `rbrrtx_apiworld_draw_ff_sprites()` with sky-oriented normals.
- **Headlights, taillights & F3 dashboard controls:** exact `.sgc` split bootlid taillights (`e_light_brake_m`) bypass `kLensMaxPrims` with AABB filtering to avoid swallowing windows; flat-white `kLamps` suppressed on 3D-lens headlamps; F3 Per-Car dashboard backlight/display sliders (`1.15` default).
- **Rain, clouds & stability:** GPU car rain killbox enabled with `shelter = 0` on rain presets; `skyAmbientScale = 0.20` and `SkyLitParticleEXT` on rain/snow/outdoor dust; `rtx.atmosphere.cloudShadowStrength` lowered from `1` to `0.66` in `user-seed.conf` to avoid full sun dropouts under rain clouds; fixed `8.5 GB` `RTXMaterialTexture` VRAM leak (RT-backed car/gauge draws routed to D3D9, VRAM stays flat at ~13 MiB); `override:` prefix for `rtx.wet.*` + puddle tuning; chassis/physics pose snapping for non-`c8` `SH_CAR` draws; one-shot `ShowWindow` startup focus guard; `rtx.conf` dead-option cleanup.

### Performance
- **XXH3 VB slice change-gating:** SEH-guarded hashing skips redundant dynamic/driver VB refits by **~75–100%** (stationary and driving).
- **Deferred `before_draw()`:** API-routed draws skip redundant D3D9 `SetTransform` and stage-0 state mutations.
- **Measured on RTX 2080 Ti (1080p):** light test runs reach **~83–89 fps** in the menu and **~65–79 fps** on stages; heavier presets (DLSS Performance at `960×540` internal with 2.25× rays + DLSS-RR Transformer Preset F + NUMOS cloud raymarching) drop from ~77 fps (`640×360`) to ~49 fps (`960×540`).
- **Packaging notes:** only the **Transformer** DLSS-RR DLL (`310.9.1.0`) is bundled in this archive (the old `remix-1.5.2` CNN `310.2.1.0` DLL is no longer present in the local build environment); runtime packaging in this intermediate build also includes a larger `.trex\d3d9.dll` (`RemixPlus-v05`) than `0.4.1`. Both will be addressed for `0.5.0`.

## 0.4.1 (2026-11-25)

### Runtime & Weather (Remix Plus upstream sync)
- **Synced Remix Plus and NUMOS sky with upstream** (`RemixProjGroup/dxvk-remix` `dev` and `Kim2091/numos-sky`): depth-aware haze upsampling, cheaper cloud pass, cirrus clouds, night star/moonlight split, light gobos, in-menu Weather Presets UI, FSR Frame Generation and DLSS-NR NaN fixes, and 32-bit bridge API mesh/light updates (`CreateMesh` / `UpdateLightDefinition`).

### Performance & DLSS Ray Reconstruction Model Switcher
- **Bundled both DLSS Ray Reconstruction models (`rbr-rtx\dlss-rr-model.bat` / `.ps1`):** ships both the default **Transformer** DLL (`310.9.1.0`) for better motion clarity and image quality, and the **CNN-compatible** DLL (`310.2.1.0`, unlocks Presets A/B/C in `Alt+X -> Rendering -> DLSS Ray Reconstruction`) for higher performance on RTX 20/30 and laptop GPUs at the cost of softer image clarity and more artifacts (`-3.1 to -3.4 ms` on the `UpscalingOrRayReconstruction` pass at 1080p on an RTX 2080 Ti).

### RBRHUD, Car Lights & Fixes
- **RBRHUD always-on vs headlight-switched gauge glow (`hudglow.cpp`):** `emissive_mask` alpha (`mask.a`, digital dashes and gear indicators) now stays lit day and night, while `mask.rgb` (dash/console backlights) switches with the headlights. Gated `hudglow` on pixel shaders that actually declare sampler `s15` (`CarTextureNoDirtEmMask.pso`), reading live `GetTexture(15)` and clearing cached `s15` on stage/device changes so cars without an `emissive_mask` (such as BMW M3 E30) never inherit a previous car's mask onto interior or exterior meshes.
- **Reject scaled sub-nodes in car body pose matching (`headlights.cpp`):** `unit_axes` now rejects scaled nodes (such as `fabia_rs_rally2` and `C3_r5` `0.188x` `e_parts`) across all `compose()` paths so outside-view headlights cannot shrink inside the car body and track exterior geometry smoothly.
- **Smooth moving headlights:** `remixapi_UpdateLightDefinition` now emits immediately on the command stream instead of batching across frames, fixing headlight beams stalling or disappearing when moving.
- **Moving/replay head-lamp and rear-lens face-block detection (`headlights.cpp`, `litparts.cpp`):** use the current frame's drawn model root when available and avoid locking multi-block lamps to unlit on frame 1 or while moving (fixes Skoda Fabia RS Rally2 and similar split-block cars on replays).
- **Reduced stale trailing brake/lamp meshes (`rtx_translator_lifetime.h`, `rtx_draw_call_tracker.cpp`):** capped unseen lifetime to 1 frame for moving objects, `IgnoreAntiCulling` instances, and single-frame D3D9 swaps so momentary brake/lamp meshes clear cleanly.
- **Config fixes (`rtx.conf`):** removed Skoda Fabia RS Rally2's opaque/glass external atlases (`0xC84C9BE5E651C0C7` and `0x7F2019735C19AE38`) from `rtx.decalTextures` (fixes black front headlight housings day and night), and added the cracked windshield texture (`0x355169658E1DCD3F`) to `rtx.decalTextures` to stop banner Z-fighting flicker after damage.

## 0.4.0 (release candidate, 2026-11-14)

The big change: RBR-RTX now runs on **Remix Plus** instead of RTX Remix 1.5.2. That brought a new sky and weather system, wet roads, a material per kind of surface, every game effect as real particles, and car lamps that sit on the car's own lamp parts. What each system is: [How it works](docs/how-it-works.md). What we found on the way: [technical notes](docs/release-0.4.0.md).

### What you will see
- A new sky: real clouds, fog and haze that follow each stage's weather and time of day, a moon at night, lightning in heavy rain.
- Wet roads with puddles, ripples and raindrop rings. Puddles stay on the road; grass and verges get wet without standing water.
- Gravel, tarmac, snow, grass, rock, wood and metal no longer share one shine: each kind of surface has its own material.
- Rain and snow as real particles with streaks, lit by the sun, the sky and your headlights.
- Dust that takes the colour of the ground, tyre smoke on dry tarmac, and every other game effect (splashes, engine steam) as particles.
- Car lamps on the car's own lamp parts: lenses that glow, tail and brake lamps, reversing lamp, brake discs that glow when hot.
- Street lamps, floodlights and lit windows at night, which you can make yourself in the **F3** menu.
- An in-game menu on **F3**: [The F3 menu](docs/f3-menu.md).
- Trees and distant ground no longer blink out, and road textures are sharper.

### Before you update
- **NVIDIA driver 610.47 or newer** is needed now (0.3.0: 572.18). The RTX Remix runtime that Remix Plus is built on raised its minimum. AMD and Intel GPUs with ray tracing are experimental: choose FSR or XeSS in the Alt+X menu.
- Delete `rtx.conf` and `user.conf` in the RBR folder, or the new defaults do not apply. See [Installation](docs/installation.md).
- Installing is now: unpack into the RBR folder, then double-click `rbr-rtx\install.bat`. `uninstall.cmd` also removes the `rbr-rtx` folder itself (it used to stay behind, empty).
- The RSF launcher settings changed: particles, cube maps and car shadows no longer have to be off. Keep **Particles on** for raindrops on the windscreen.

### Licence
From here on RBR-RTX is under the PolyForm Noncommercial License 1.0.0: free to use, change and share, never to be sold. Versions up to 0.3.0 stay under MIT. The Remix welcome window has buttons for this licence and for donations ([Patreon](https://www.patreon.com/cw/penkaty), also [Ko-fi](https://ko-fi.com/penkaty)).

### Weather and sky (NUMOS)
- **NUMOS owns the weather.** RBR-RTX names the stage's weather and sends the game's sun and time; a NUMOS preset per RBR sky type (`rbr-rtx\config\weather\rbr-*.conf`) carries the clouds, fog and haze. Why: two systems setting fog fought each other, and the presets can be tuned and saved in **Alt+X** by anyone.
- **Fog is NUMOS fog only.** Remix's own volumetric fog is off: it cost frame time and doubled the haze.
- **The main menu** drifts slowly between random skies.
- **Heavy rain** has lightning, low cloud banks and thicker fog. Heavy fog, light fog and heavy rain were retuned in game.

### Roads and surfaces
- **Wet roads and puddles** follow the track condition and the rain. Saved F3 wetness values apply from the start.
- **Puddles only on the road.** The game's physics knows where the road is; RBR-RTX turns that into a mask, 5 m wider than the road with a soft edge. Everything else can be wet but holds no water.
- **Surface classes from the game's physics.** The physics says gravel, tarmac, snow or grass under each wheel; RBR-RTX reads the same data for each ground texture and gives it that class's material. Other textures are classed by what they are: rock, wood, metal, building, fence, sign.
- **Foliage is matte.** Leaves no longer shine like plastic in the sun or the headlights.
- **Automatic Terrain tags are off.** This removed grey ground and sliding textures. Textures tagged by hand keep the flag.
- **Car paint** takes its shine from the game's own reflectivity mask, set in the F3 **Car paint** page.

### Particles
- **One effects module.** Every particle emitter of the game goes through the Remix API at the place the game fired it, so effects the mod never covered before (splashes, engine steam and fire from the bonnet, debris) now show.
- **Rain and snow** fall in a disk around the camera that is denser near you and turns with the view, with streaks that follow your speed. They stop where the stage's fog ends.
- **Headlights and lamps light the rain.** Particles used to take light only from a coarse cache, so a beam never showed in the drops at night.
- **Windscreen drops are the game's own now,** drawn as particles. They need **Particles on** in the launcher. The mod's own drops are off: they cost too much.
- **Tyre smoke only on dry tarmac,** while moving and not in rain. **Snow surfaces** throw their own, smaller snow dust.
- **Cheaper:** fewer and smaller rain and snow particles, no screen collision for rain, and particles fade before they fill the screen.
- **Each flake and drop drawn once.** Snow and rain showed every particle three times, a frame's fall apart: the runtime kept the last frames' particles in the scene. It keeps particles for one frame now.

### Lights
- **Car lamp parts, car glass and brake discs go through the Remix API** as real meshes with their own materials. Why: the earlier way waited for a generated material, so lamps lagged and switched unnaturally.
- **Lamps are learnt per car.** When a stage starts, the mod pulses the game's lamp signal once and watches which parts of the model answer. This is why lamps now work on cars nobody tuned by hand.
- **Fixed on specific cars, each fix general:** Celica TA64 (extras, rear lamps dimming under braking), Porsche 911 SC RS (brights), Lada Kalina (beams off-centre), Skoda Fabia RS Rally2 (head lamps), Toyota Yaris Rally2 (rear lamps), Hyundai i20 WRC (tail lamps), BMW M3 E30 (lamps in the main menu).
- **Headlights come on by themselves** below 12 degrees of sun and in rain, snow or fog. Daytime running lamps are off by default. Beams start in front of each car's own lamp glass.
- **Brights reach further:** 1.5 times the candela, about 1.2 times the distance. Extra lamps light with the brights when the car has them fitted.
- **Street lamps and windows** are made in the F3 **Lamps** page; the ones made during development ship with the mod.
- **Lamps, glow and texture tags hold on dry, damp and wet tracks.** A stage loads a different set of textures for each track condition, so anything made on one set used to hold only there (Sardian Night's street lamps stayed dark on a dry track). The mod knows the other sets' textures of the same objects now, from the stage files and from the shapes it sees in game (`rbr-rtx\config\texture-variants.txt`).
- **The crew** is drawn through the Remix API too, placed with the exact matrix.

### F3 in-game menu
- **A menu inside the game window** (key `F3`, `menu` in `keys.ini`; Alt+X stays Remix's own). Pages: Info, Wetness, Textures, Car paint, Atmosphere, Per stage, Headlights, Lamps, Debug, Save. See [The F3 menu](docs/f3-menu.md).
- **Time of day slider** at the top of the Info page: sets the NUMOS sun's clock (as the `;` and `'` keys do) and shows the current time. **Game's time** gives the sun back to the game; a new stage does too.
- It takes the keyboard and mouse while open, also from other plugins, and saves to `rbr-rtx\config\menu.ini`, never to Remix's `user.conf`. Saves swap in whole, so a crash cannot empty the file.

### Reporting tools
- **The three tools are 9, 8 and Alt+K.** Key 9 marks a problem (now in the main menu too), key 8 records one frame, Alt+K runs the stage sweep.
- **The detailed log starts when you ask.** A release install keeps only the small per-stage report while you just drive; key 8 or Alt+K switches the log on for that session. Why: the timers behind the developer log ran about 8000 times a frame for a file nobody read.
- **Key 8 works in every build** and also lists what the lamp code did with each car lamp part.
- **The sweep** reads frame times from RTSS when it runs (median, so one hitch does not spoil a step), and has steps for rain, lamps, glass and lamp glow in the air.

### RBRHUD
- **F4 windscreen opacity and banner threshold work under Remix.** RBRHUD does this in a pixel shader Remix never runs; RBR-RTX applies the same rule to the windscreen texture.
- **Gauge displays glow** with the lamps, and the needle layers of analogue gauges are left out (they turned black).

### Faster
- `rtx.conf` is read once, not twice per frame (9 of 10.6 ms in the menu).
- Car draws and the cockpit interior skip vertex capture (menu 16.57 to 13.83 ms).
- A state block a plugin created every frame is reused: 1.3 to 12 ms a frame down to 0.06 ms.
- The game's car shadow and cube map passes are skipped whatever the launcher says.
- No developer timers or periodic bridge statistics in a release install.

### Fixed
- Car body and tyres vanishing (the dirt layer; it is off by default now), the car drawn black over the scene (the game's shadow pass).
- Outside windows and lamp covers missing in ray tracing.
- The ray traced world disappearing while the game window is in the background.
- A crash at stage load from the road mask.
- No headlight beam at the start line after a stage load.
- The Alt+K sweep crashing the GPU (the opacity micromap steps are gone).

### Settings
- `rtx.conf` and `user.conf` live in the RBR folder, as in any Remix game. The mod creates them once and never rewrites them: what you save in Alt+X stays.
- A few options Remix resets at every start are sent by the mod instead (`rbr-rtx\config\start-options.ini`).

## 0.3.0 (2026-10-25)

### Particles, rain, snow and weather on the Remix API
The game's particles are stacked flat sprites that path tracing renders slowly and wrongly lit. In 0.3 the game makes
none; RBR-RTX creates real Remix particles instead. Details and settings: [Particles, rain, snow and weather](docs/particles-and-weather.md).
- **Dust and tyre smoke** (key `7`): dust per wheel coloured by the ground under it, tyre smoke on tarmac after a slide.
- **Rain and snow** (`Alt+7` compares with the game's own): light and heavy presets, falling around the camera, ahead
  of it as fast as you drive (at speed the rain used to fall behind the car); snow keeps a car-sized gap so no flake
  starts inside the car, and follows TV cameras far from the car. Snow kicked up by the car in outside views.
- **Windscreen drops and melting snow** in the cockpit: drops run down when slow and are pushed to the edges above
  40 km/h; snow lands and melts into drops. Why it took a while: the drops have to sit exactly on the glass you see,
  and every live measurement (the car's physics position, the drawn interior, the cockpit glass draw) was off by
  centimetres to half a metre on some cars. The working answer reads the game's own cockpit windscreen plane and the
  driving camera from each car's files, with your field of view, and was checked on all 109 car models.
- **Bad weather looks closed in again:** rain, snow and fog take their haze from each stage's own fog distances (they
  looked almost clear before). Stage weather descriptions that name the weather or time ("Rainy night") are used.
  `atmosphere.ini` is read again when saved, for tuning while driving.
- **Fixed:** a stutter every 7-9 s (the log file was opened and closed per line); snow vanishing after editing
  `particles.ini` while driving.


### Car lights
RBR has no light sources: headlights, tail lights and brake lights are glow sprites painted on the car. Path tracing
needs real lights, so the mod now creates them through the Remix API and attaches them to the car.

- **Headlights (key `L`):** off, two lamps, brights (four lamps, two extra tight high beams). They switch on by
  themselves when the sun is below 12 degrees and off again above it; pressing `L` on a stage overrides this until the
  next stage. Night weathers hold the sun between -5 and +5 degrees, so the lights come on there too.
  Settings: `rbr-rtx\config\headlights.ini`.
- **Tail lights, brake lights and backfire flash:** tail lights come on with the headlights, brake lights light up
  whenever you brake, a backfire flashes an orange light at the exhaust and the flame glows. In reverse gear the right rear lamp turns white (one lamp, as on real rally cars).
- **The game's own lamp flares** switch with `L`, and lit lamp textures glow, so the original skins keep their look.

Why it is built this way:
- *Lamp positions come from RBR's own car object*, plus a per-car offset measured at stage load. Earlier
  attempts that placed lamps from the car's draw calls failed on rotated bodies and wrong 3rd-person transforms. The
  car object is smooth in every camera, and held on every car tried.
- *Tail and brake lights share one lamp per side* (two lights, not four), because noise in Remix's light sampling
  grows with the number of lights. The brake light position exists on all 109 car models; the tail one is broken on some.
- *Head lamps sit a little ahead of the car* (0.50 m in outside views, 0.40 m in the cockpit, both tuned in game).
  The car's own body blocked the light and the beams dropped out; moving the lamp ahead stopped it.

### Picture
- **Key `P`: secondary ray bounces 2 (default) or 1.** 1 is faster; on some heavily forested stages it leaves a black
  background behind the first two rows of trees, so 2 stays the default.
- **Remix fallback light is off** by default (it was a faint night light that fought the new headlights).

### Documentation
- New main page with requirements and the sun fix up front, new `docs/` pages (installation, keybinds, particles and
  weather, fixing the sun, troubleshooting, known issues, settings for strong PCs, contributing) and this changelog.
- Community files: code of conduct, contributing guide, security policy, issue and pull request templates.

## 0.2.5 (2026-10-22)

### Faster: up to about 24 % more FPS on forest stages
| Stage / view | 0.2 | 0.2.5 |
|---|---:|---:|
| Legazpi-Gabiria 2004, start line | 19.8 ms (50 fps) | 16.0 ms (62 fps) |
| Chirdonhead | 13.96 ms (72 fps) | 13.0 ms (77 fps) |

- **Opacity micromaps off.** They are meant to speed up see-through foliage but gave no gain on RBR's alpha-tested
  foliage (Legazpi was 1 ms slower with them).
- **No foliage sway by default.** Swaying trees are captured by Remix again every frame (about 1 million triangles
  on Legazpi). Static foliage costs 0.2 to 2.3 ms less, and the smudged trails behind swaying trees are gone.
- **V-Sync off by default**, and a slower free camera in the Remix menu (20 m/s instead of 200).
- **Retuned `rtx.conf`:** 27 values (exposure, material defaults, sky, bloom, tone mapping) promoted from settings
  tested in game.
- *Tried and not shipped:* cutting foliage cards to the leaf outline. It looked right but was slower on swaying
  foliage (+2.2 ms on Legazpi), so it stays an experimental key (`Alt+O`).

### Sun and weather
- **The sun follows each stage's own sun direction 1:1** (before it was capped at 60 degrees). Why: the stage's baked
  shadows are painted for that direction, and a capped sun put the path-traced shadows elsewhere. Only a missing
  or overhead sun gets a fallback, which follows the time of day and the country.
- **Fix the sun yourself:** `/` debug sun, `[ ] ; '` to move it, `\` to keep it for that stage and time of day
  (`rbr-rtx\config\sun-saved.ini`). Why: 169 of the 224 stages with several times of day use a different sun per time,
  and some do not match their own bake. Nothing in the files reveals which, so players have to show us.
- **Stage suns fixed from player input:** Carvalho de Rei 2008 (reverse, morning), Santa Lucia (morning, noon),
  Olocau Gatova (morning), Gestel I (morning), La Atalaya II (noon), Whaanga Coast Sprint (morning). Rosciszow-Walim
  and Walim-Rosciszow got a weaker sun (x0.23): they are baked with deliberately soft shadows and a full sharp sun
  was harsher than the bake.
- **Main-menu sun** turned to azimuth 28.0, only while no stage is loaded.

### Fixed
- **DirectorsCut menu text** and plugin HUDs (PaceNote and others) in replays: they were blank under ray tracing.
  Cause was our own proxy (stale vertex format, state blocks, draw order of the UI), not Remix.
- **Start clock** counts down again (it froze) and is lit as a screen, so Ray Reconstruction smears the fast digits less.
- **Car dirt** shows with ray tracing on. Dirt is pixel-shader only, so it is redrawn as a Remix decal on the paint.
- **Shader recognition** also works on builds without comment blocks and logs a warning when shaders are unknown.

### Easier to report problems
- **Stage reports:** every stage you drive is zipped locally (frame rate and stutter per second, stage, car, PC,
  settings). Key `9` marks a problem and keeps that zip. Nothing is sent anywhere.
- **Keys moved to the number row** because several clashed with the game's own keys:

| Function | 0.2 | 0.2.5 |
|---|---|---|
| Ray tracing on/off | K | **0** |
| Frame dump | P | **8** |
| Sky | N | **6** |
| Distance culling | M | **U** |
| Faster scenery mode | Alt+J | **K** |
| Sun brighter / dimmer | Alt+H / Alt+N | **Alt+N / Alt+M** |
| Performance test | Alt+T | **Alt+P** |

### Experimental
- **Ground blending (`Alt+Y`, off):** stages that mix two ground textures (sea and coast, cliffs, road markings)
  show only the first under path tracing. `Alt+Y` draws the second too (Whaanga Coast Sprint's sea is grass without
  it). It is off because road markings can turn into black mirror-like holes and it holds up to about 1 GB of memory.

### Known issues
- Bob's Track Builder stages (e.g. Ruuhimaki) do not work with path tracing; press `0` there. Three attempts gave
  the same broken picture.
- Fog weather is too weak; the first load of a new stage can very rarely hang.

## 0.2 (2026-10-17)

First version for outside testers.

- **Camera and objects for Remix.** RBR draws everything with vertex shaders, so Remix sees draws without a place in
  the world. The proxy reads the game's shader constants, rebuilds camera, world matrices and the sun, and hands them
  to Remix. The Remix runtime is started by the proxy's `d3d9.dll`, so no game file is replaced.
- **RBR's sky meshes are dropped and Remix draws the sky.** The sky dome and clouds surround the stage, and once ray
  traced they blocked all light (proved by switching them on and off: lit stage versus dark).
- **Ray Reconstruction on, Neural Radiance Cache for indirect light.** Gabiria interior: 40.7 fps with the cache against
  36.9 with ReSTIR GI, and less smearing on grass. Tuned for 60 fps at 1080p on an RTX 2080 Ti (23 fps before tuning).
  Everything can be raised in the Remix menu, see [settings for strong PCs](docs/remix-settings.md).
- **Faster scenery.** Static terrain, rocks and buildings are drawn fixed-function, because Remix re-runs shader
  draws every frame and so never keeps them in its cached acceleration structure. Same textures and pixel shaders, so
  texture hashes still match.
- **Stage atmosphere.** RBR's sky type, clouds, time of day and the stage's country set haze, sky light and sun strength
  (`rbr-rtx\config\atmosphere.ini`).
- **Car shadow blob hidden.** RBR's baked car shadow acted like a dark mirror under the car; Remix traces the real shadow.
- **Debug sun and Alt+K stage sweep** for judging light and for bug reports.
- **Hotkeys on plain keys** in `keys.ini`, because compact keyboards lack Scroll Lock and Pause.
- **Default settings seeded** into `user.conf` on first start, so the Remix menu does not show settings as unsaved.
