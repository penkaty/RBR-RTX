// Shared declarations of the RBR-RTX d3d9 proxy.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>
#include <cmath>
#include <cstdint>

// Appends one timestamped line to <RBRRTX_LOG_DIR>\<file>; does nothing when RBRRTX_LOG_DIR is unset.
void rbrrtx_log_to(const wchar_t* file, const wchar_t* fmt, ...);
// Installed add-on without diagnostics.txt: no log is written until the player asks for one (frame dump key, stage sweep).
// Points RBRRTX_LOG_DIR at <game>\rbr-rtx\logs for the rest of the session; false when a log folder was already set.
bool rbrrtx_log_on_demand();

// d3d9_proxy.cpp: full path of the loaded D3D9 backend (Remix bridge or system d3d9).
const wchar_t* rbrrtx_backend_path();

// report.cpp: per-stage player report, zipped to <logs>\reports\ (key report_mark marks a problem). Per frame: a few
// additions; files and zip on a background thread after the stage.
struct RbrReportFrame { unsigned draws, xformed, ff, btb; float carPos[3]; };
void rbrrtx_report_frame(HWND wnd, const RbrReportFrame& f);   // once per Present
void rbrrtx_report_event(const wchar_t* text);                  // hotkey toggles, sweeps (log_frame reasons)
void rbrrtx_report_log_line(const wchar_t* line);               // every comp log line; warnings go to problems.txt
void rbrrtx_report_sweep(const wchar_t* dir);                   // an Alt+K sweep folder finished during the stage
extern unsigned g_rbrrtxCreates;                                // textures + shaders created (hitch causes)
extern unsigned g_rbrrtxRemixSets;                              // Remix settings sent by rbrrtx_remix_set (menu hitch causes)

// True when the environment variable is set to something other than "0" (default when unset).
bool rbrrtx_env_flag(const wchar_t* name, bool default_value);

// comp.cpp: hooks IDirect3D9::CreateDevice on `d3d9` (an IDirect3D9*) to install the compatibility layer.
void rbrrtx_comp_install(void* d3d9, HMODULE backend);

// texhash.cpp: lightweight texture mip-0 XXH3 hashing, min-alpha, avg-rgb, and DDS helpers.
void rbrrtx_texhash_install(void* device);
void rbrrtx_harvest_install(void* device);
void rbrrtx_harvest_note_draw(void* device, const wchar_t* shader);
unsigned long long rbrrtx_texture_hash(void* base_texture);
unsigned long long rbrrtx_xxh3(const void* data, size_t size);   // Remix's texture hash = XXH3_64 of mip 0
int rbrrtx_texture_min_alpha(void* base_texture);
bool rbrrtx_texture_avg_rgb(void* base_texture, float rgb[3]);
bool rbrrtx_save_texture_dds(void* base_texture, const wchar_t* path);
bool rbrrtx_dds_is_texture(const wchar_t* path, unsigned long long hash);
bool rbrrtx_save_texture_dds_mips(void* base_texture, const wchar_t* path);

// game_state.cpp: what the player picked, read from RBR's globals (NGPCarMenu RBRAPI.h offsets) and RSF's
// rsfdata\cache\stages_data.json (name, country, surface). -1 / empty = unknown.
struct RbrStageInfo {
  int trackId, carId, tyreType, weatherType, damage;          // RBRMapSettings 0x1660800
  int clouds, wetness, surfaceAge, timeOfDay, skyType;        // RBRMapSettingsEx 0x8938F8
  int gameMode;                                               // 1 driving, 2 pause, 3 menu, 5 loading, 8 replay, 10 pre-stage
  wchar_t name[80];
  char country[8];                                            // ISO code from RSF ("PL"), "" if unknown
  int tarmac, gravel, snow;                                   // surface percent from RSF
};
bool rbrrtx_stage_info(RbrStageInfo* out);
// RBR's car movement object (0x8EF660) +0x100, 20 floats; car position = out[16..18] in physics space (= render world
// with Y and Z swapped). Pre-stage/stage/replay only; false if not readable.
bool rbrrtx_player_car_raw(float out[20]);
bool rbrrtx_player_car_gear(int* gear);                        // 0 reverse, 1 neutral, 2.. forward (0x165FC68 +0x170)
bool rbrrtx_player_car_brake(float* brake);                    // brake input 0..1 (car object +0x860)
const wchar_t* rbrrtx_sky_name(int skyType);                  // Crisp, Hazy, NoRain, LightRain, ...
const wchar_t* rbrrtx_cloud_name(int clouds);
const wchar_t* rbrrtx_time_name(int timeOfDay);
const wchar_t* rbrrtx_wetness_name(int wetness);
// weather.cpp: the stage's TrackSettings section for this weather (its description: Comment + text after the section
// name; its fog) and the weather a description names (any of several languages; -1 = not named).
struct StageWeather {
  bool found = false;
  std::wstring section, description;
  std::wstring descriptionAbove;                               // comment lines right above the section header (<= 2 lines, <= 60 chars)
  bool descAbove = false;                                      // description is that comment (the section has no words of its own)
  bool useFog = true, haveUseFog = false;
  int haveFog = 0;                                             // bit 1 FogStart, bit 2 FogEnd
  float fogStart = 0.0f, fogEnd = 0.0f, fogCol[3] = { -1.0f, -1.0f, -1.0f };
};
struct WeatherText { int sky = -1, clouds = -1, time = -1; bool night = false; };   // time: 0..5, rbrrtx_weather_time_name
bool rbrrtx_stage_weather(const RbrStageInfo& si, StageWeather* out);
float rbrrtx_stage_fog_end();                                  // comp.cpp: this stage's fog end (m), 0 = none
bool rbrrtx_weather_from_text(const std::wstring& text, int gameSky, WeatherText* out);
const wchar_t* rbrrtx_weather_time_name(int t);               // Morning Noon Evening Night Dawn Sunset
// Copies the window's client area from the screen into a PNG (what Remix presented). mean_luma = 0..255 (0 = black:
// exclusive full screen hides the image from GDI).
bool rbrrtx_screenshot(HWND wnd, const wchar_t* png_path, double* mean_luma);

// exception_trace.cpp
void rbrrtx_exception_trace_install();

const std::string* rbrrtx_conf_value(const char* key);   // the live rtx.conf's value of key (comp.cpp), nullptr = not in it
// remixplus_api.cpp: the Remix API on Remix Plus (API 1.19.0) behind NVIDIA's table layout (third_party/remix_c.h).
// Fills `nvTable` (a remixapi_Interface, `size` bytes); returns the remixapi_ErrorCode (0 = success).
int rbrrtx_remixplus_init(HMODULE backend, void* nvTable, size_t size);
unsigned rbrrtx_remixplus_converted();                         // pNext chains rebuilt for Remix Plus so far
// Remix Plus 1.19.0 calls beyond NVIDIA's table (v-next 1.5+ zero-copy D3D9 buffers/textures + DescribeInstances).
struct RbrApiExt {
  void *createRetained, *createRetainedOne, *updateRetainedOne, *updateRetained, *destroyRetained, *drawRetained,
       *importD3D9Texture, *importD3D9TextureVNext,
       *importD3D9Buffer, *releaseBuffer, *createHostBuffer, *bufferWritten,
       *createMeshFromBuffers, *updateMeshFromBuffers,
       *setSceneConventions, *describeInstances, *updateInstances, *destroyInstances,
       *queryStructSupport, *takeIgnoredStructs, *queryFormatSupport,
       *createMesh, *createMeshBatched, *setupCamera, *createMaterial, *updateMaterial,
       *drawInstance, *destroyMesh, *destroyMaterial, *destroyTexture,
       *setGameValue, *getGameValue, *setConfigVariable,
       *requestVramCompaction, *requestTextureVramFree, *getVramStats,
       *getInstanceMaterialOverrideVersion, *getMaterialAlbedoTintVersion;
  unsigned long long version;                                  // the API version the library accepted
};
const RbrApiExt* rbrrtx_api_ext();                              // nullptr before init / without Remix Plus
void rbrrtx_remixplus_frame();                                 // after each Present: a new frame for the light hashes
unsigned rbrrtx_remixplus_renames();                           // light creates renamed (their hash destroyed that frame)
bool rbrrtx_remix_plus();                                      // comp.cpp: the API runs through remixplus_api.cpp

// headlights.cpp: car headlights as Remix API spot lights (headlights key: two lamps -> brights -> off;
// day running lights, brights below brights_below_sun; rbr-rtx\config\headlights.ini). Lamp positions from the car model's nodes.
struct remixapi_Interface;
void rbrrtx_headlights_init(const remixapi_Interface* api);   // nullptr = no Remix API: headlights off
// each car draw on the primary target (row-major W); cockpitGlass = CarGlassInternal.vso (the windscreen seen from the cockpit)
void rbrrtx_headlights_car_draw(const float* world, unsigned prims, bool blended, bool cockpitGlass);
void rbrrtx_headlights_mute(bool on);                          // a sweep step without the car's lamps
void rbrrtx_headlights_emit();                                 // once per frame at the first BeginScene (with the sun)
void rbrrtx_headlights_refine();                               // before Remix takes the frame's lights (UI trigger, else Present)
void rbrrtx_headlights_frame_end(float sunElevation, bool layerOn);   // per Present: key, automatic switch
void rbrrtx_headlights_destroy();
int rbrrtx_headlights_history_frames();                          // NUMOS froxel history while car lamps are lit (0 = none)
bool rbrrtx_headlights_keep_fallback();                        // lights on and keep_fallback_light: Remix fallback light Always
unsigned long long rbrrtx_headlights_pop_texture();            // Remix hash of the backfire sprite to watch for (0 = none now)
unsigned long long rbrrtx_headlights_halo_texture();            // Remix hash of the lamp halo sprite (light.dds), 0 = leave it
void* rbrrtx_headlights_halo_twin(void* device);               // its thinned twin texture to bind (nullptr = none)
void rbrrtx_headlights_pop_drawn();                            // a draw with that texture: backfire flash
void rbrrtx_headlights_write_lit_mod();                         // before Remix starts: lit lamp textures made emissive (genmod)
int rbrrtx_headlights_game_lamps();                             // the game's lamp switch as last sent: 1 on, 0 off, -1 unknown
int rbrrtx_headlights_on();                                     // 1 while the car's lamps are on for the player (L, automatic), whatever the pulse sends
int rbrrtx_headlights_lamp_end(const float worldPos[3]);        // a point on the car: +1 nearer the head lamps, -1 nearer the rear lamps, 0 unknown
bool rbrrtx_headlights_has_lens();                              // this car's model has lamp glass / lens / cover meshes of its own
bool rbrrtx_headlights_bonnet(float back, float up, float out[3]);   // bonnet point in the world (render space), false before the first pose
bool rbrrtx_headlights_forward(float out[3]);                   // the car's forward direction in the world, false before its first pose
bool rbrrtx_headlights_is_lamp_glass(unsigned numV);            // a draw of this vertex count is one of the model's front lamp glass meshes
bool rbrrtx_headlights_is_aux_glass(unsigned numV);             // the same for the auxiliary lamps' glass
bool rbrrtx_headlights_has_aux_glass();                         // this model's auxiliary lamps have glass of their own
bool rbrrtx_dds_neutral_mask(const wchar_t* src, const wchar_t* dst);   // custom.cpp: an emission mask of a DDS's brightness, near white
bool rbrrtx_headlights_is_aux(unsigned numV);                   // a draw of this vertex count is one of the model's auxiliary lamp meshes
bool rbrrtx_headlights_aux_on();                                // the auxiliary lamps are on now
bool rbrrtx_headlights_is_head_lamp(unsigned numV);             // a draw of this vertex count is one of the model's head lamp parts (e_light_lf / _rf, lit or unlit)
bool rbrrtx_dds_bright_mask(const wchar_t* src, const wchar_t* dst);    // custom.cpp: an emission mask of a DDS's bright parts only, near white
bool rbrrtx_headlights_is_brake_lens(unsigned numV);            // a draw of this vertex count is one of the model's unlit brake lamp lenses
// A rear lens of the model: 1 tail lens (e_light_lb / _rb), 2 unlit brake lens, 0 none / not known. When a tail and a
// brake lens share the vertex count (*needPos = true) only the draw's place (world, its vertices' centre) tells them apart.
int rbrrtx_headlights_rear_lens(unsigned numV, const float* worldPos, bool* needPos, bool* exactOut = nullptr);
int rbrrtx_headlights_head_lamp_at(unsigned numV, const float* worldPos, bool* needPos);
bool rbrrtx_headlights_is_lamp_count(unsigned numV);            // a lamp part of the model (e_*light* / *lamp*) has this vertex count   // + one face block of a head lamp part, by place
const wchar_t* rbrrtx_car_model_path();                         // the player's car model (.sgc), empty off a stage
bool rbrrtx_menu_sun_elevation(float* el);                     // menu sun height under NUMOS (comp.cpp); false off the menu
float rbrrtx_sun_shown_elevation();                             // the sun's height as lit now (comp.cpp; debug sun, night hold)
bool rbrrtx_car_body_draw(float m[16]);                         // the matrix the car body was drawn with this frame (headlights.cpp)
float rbrrtx_numos_lux_per_unit();                              // lux per unit of API light irradiance under NUMOS; 0 without
void rbrrtx_headlights_status(wchar_t* out, size_t n);
int rbrrtx_car_body_visible();                                 // 1 outside view (body drawn), 0 cockpit, -1 not known yet
void rbrrtx_headlights_camera(const float camToWorld[16]);     // comp.cpp: this frame's camera (cockpit = camera in the cabin)

// worldlights.cpp: lamps the game only paints (street lamps, the menu's lamp post) as Remix sphere lights from dusk to
// dawn; rbr-rtx\config\lights.ini [lamp.<name>] texture = <Remix hash>.
void rbrrtx_world_lights_init(const remixapi_Interface* api);
bool rbrrtx_world_lights_wanted();                              // any lamp texture listed (else no per-draw work)
bool rbrrtx_world_lights_texture(unsigned long long hash);
// Lamp in an atlas: its TEXCOORD0 rectangles (count, up to max); poleMinHeight > 0 = keep only groups on a pole;
// anchor: 0 top, 1 centre, 2 bottom of each group.
int rbrrtx_world_lights_kinds(unsigned long long hash);          // lamp kinds on this texture (F3: one per emissive that casts light)
int rbrrtx_world_lights_uvs(unsigned long long hash, int kind, float rects[][4], int max, float* poleMinHeight, int* anchor);
void rbrrtx_world_lights_seen(unsigned long long hash, int kind, const float c[3], float r, bool inMenu);   // world bounding sphere
void rbrrtx_world_lights_frame(float sunElevation, const float cam[3], bool layerOn);           // per Present
void rbrrtx_world_lights_reset();                               // menu <-> stage: the last scene's lamps go
void rbrrtx_world_lights_reload();
// rbrhud.cpp: the cockpit windscreen with RBRHUD's F4 opacity / threshold (rbrhud.ini [windscreen]); nullptr = unchanged.
bool rbrrtx_rbrhud_windscreen(float* opacity, float* threshold, bool* regionsOnly);   // RBRHUD F4 windscreen settings, while opacity < 1
// An F3 emissive that casts light (custom.cpp): a lamp kind of its own on its texture; lumens <= 0 removes it. Lamps go and are
// found again from the next draws.
void rbrrtx_world_lights_set_emit(int id, unsigned long long tex, const float rgb[3], float lumens, float cone, float softness,
                                  const float dir[3], int aim, const float aimAt[3], int always, const float offset[3],
                                  const float (*rects)[4] = nullptr, int nrects = 0, int anchor = 1);                              // lights*.ini read again (after the lamp_mark key; lamps go)
float rbrrtx_world_lights_mark_glow();                         // lights.ini [lights] mark_glow: the glow a new lamp mark gets
void rbrrtx_world_lights_startup();                             // before the backend loads, after rbrrtx_genmod_init: glowing lamp materials of earlier runs
// A draw with a marked lamp texture (kind with glow > 0) while the lamps are on: the twin texture to bind (its generated
// material = the texture + an emissive mask on the marked rectangles), else nullptr. baseTexture = what is bound now.
void* rbrrtx_world_lights_glow(void* device, unsigned long long hash, void* baseTexture, bool inMenu);
// Dynamic API emissive look (F3 emissives/windows & street-lamp glass glow) for Retained API materials via UpdateMaterial.
struct RbrEmitGlow {
  bool active = false;
  float intensity = 0.0f;
  float rgb[3] = { 1.0f, 1.0f, 1.0f };
  std::wstring maskFile;
  std::wstring solidAlbedoFile;
};
bool rbrrtx_world_lights_api_glow(unsigned long long hash, void* baseTexture, bool inMenu, RbrEmitGlow* out);
bool rbrrtx_emit_api_glow(unsigned long long hash, void* baseTexture, float night, RbrEmitGlow* out);

// apiworld.cpp: full-world retained Remix API rendering (materials.ini [api_world]).
enum RbrWorldClass : int {
  RBR_WC_STATIC  = 0,  // RL* world-space terrain & scenery, Water*
  RBR_WC_FOLIAGE = 1,  // RL*Sway foliage cards
  RBR_WC_PROP    = 2,  // ObjPosNormalTexture* placed stage props (local space, c0 solved)
  RBR_WC_IO      = 3,  // IOSingle/DoubleTexture interactive props (local space, c8)
  RBR_WC_CAR     = 4,  // Car* body/wheels/interior (dynamic, same-frame visibility)
  RBR_WC_GLASS   = 5,  // CarGlass* split passes (dynamic, same-frame visibility)
  RBR_WC_LAMP    = 6,  // Car lamps & hot brake discs (dynamic, same-frame visibility)
  RBR_WC_DRIVER  = 7,  // Drivers & co-drivers (dynamic, same-frame visibility)
};
enum RbrMatHint : uint8_t {
  RBR_MAT_DEFAULT      = 0,  // terrain, roads, static world
  RBR_MAT_FOLIAGE      = 1,  // RL*Sway leaves/grass cutouts (thin-walled SSS + fuzz)
  RBR_MAT_PROP         = 2,  // ObjPosNormalTexture* / IO* stage props
  RBR_MAT_CAR_PAINT    = 3,  // CarPaint* clear-coated bodywork
  RBR_MAT_CAR_PLASTIC  = 4,  // CarPlastic* exterior trim/bumpers
  RBR_MAT_CAR_RIM      = 5,  // CarRim* painted/alloy wheels
  RBR_MAT_CAR_INTERIOR = 6,  // CarTexture* / CarTextureNoDirt* / EmMask / FF cockpit trim
  RBR_MAT_TARMAC       = 7,  // asphalt / tarmac road surface
  RBR_MAT_ROAD_LINE    = 8,  // painted road lines / markings
  RBR_MAT_GRAVEL       = 9,  // gravel road surface
  RBR_MAT_SNOW         = 10, // snow / ice road surface
  RBR_MAT_GRASS        = 11, // grass verge / meadow
  RBR_MAT_DIRT         = 12, // dirt / mud / rough ground
  RBR_MAT_ROCK         = 13, // rock / cliff / stone
  RBR_MAT_WATER        = 14, // water surface (Water* shaders or river/puddle)
  RBR_MAT_BUILDING     = 15, // concrete / plaster / brick buildings
  RBR_MAT_WOOD         = 16, // timber / fences / wooden buildings
  RBR_MAT_METAL        = 17, // bare / painted structural metal
  RBR_MAT_FENCE        = 18, // wire / mesh / wooden cutout fences
  RBR_MAT_SIGN         = 19, // signs / banners / sponsors
  RBR_MAT_PEOPLE       = 20, // spectators / drivers / co-drivers
  RBR_MAT_VEHICLE_PROP = 21, // parked / roadside vehicle props
  RBR_MAT_SMOKE        = 22, // vertical/blended Water* smoke plumes (matte + scrolling UV)
  RBR_MAT_FLAG         = 23, // waving flags / cloth banners (RLSingleTextureSway.vso)
  RBR_MAT_COUNT
};
struct RbrWorldDraw {
  int base = 0;
  unsigned minIdx = 0, numV = 0, startIdx = 0, prims = 0;
  bool sway = false;
  RbrWorldClass cls = RBR_WC_STATIC;
  bool exactTransform = true;
  bool allowBlend = false;
  const RbrEmitGlow* emitGlow = nullptr;
  RbrMatHint matHint = RBR_MAT_DEFAULT;
  bool updatable = false;
  float uvScroll[2] = { 0.0f, 0.0f };
  bool windValid = false;
  float windTime = 0.0f;
  float windSpeed = 1.0f;
  float windStrength = 0.0f;
  float windDir[3] = { 0.0f, 0.0f, 0.0f };
  float windPhaseOffset = 0.0f;
  bool windNumosCoupled = false;
};
struct RbrGlassApiDesc {
  bool blended = false;
  DWORD alphaOp = 0;
  unsigned alphaFactor = 0;
  unsigned passSlot = 0;
  float roughness = 0.05f;
};
void rbrrtx_apiworld_init(const RbrApiExt* ext);                // after the API is up (null = unavailable)
bool rbrrtx_apiworld_wants(bool sway);                          // legacy wrapper for static/foliage
bool rbrrtx_apiworld_wants_class(RbrWorldClass cls);            // this object class is routed to Retained API now
bool rbrrtx_apiworld_draw(void* device, const RbrWorldDraw& d); // static world-space (identity transform)
bool rbrrtx_apiworld_draw_world(void* device, const RbrWorldDraw& d, const float world[16]); // local-space or world-space
bool rbrrtx_apiworld_glass(void* device, const RbrWorldDraw& d, const float world[16], const RbrGlassApiDesc& g);
// A car lamp part's look through the API (apiworld.cpp rbrrtx_apiworld_lamp): glow 0 = off; emissiveFile = mask file
// (null = the part's own texture); alphaAdd = alpha raised on a blended (glass) draw; nudge = metres off the surface.
// texture: drawn instead of the bound texture 0 (a lit-atlas car: the unlit atlas with the lamps off, the lit one with them on).
struct RbrLampLook { float glow = 0.0f; const wchar_t* emissiveFile = nullptr; float roughness = 0.4f; unsigned alphaAdd = 0; float nudge[3] = {}; void* texture = nullptr; };
bool rbrrtx_apiworld_lamp(void* device, const RbrWorldDraw& d, const float world[16], const RbrLampLook& look);
bool rbrrtx_apiworld_draw_ff_sprites(void* device, unsigned primType, unsigned primCount,
                                     const void* upVerts, unsigned upStride,
                                     const void* upIndices, bool idx32,
                                     unsigned startVert, unsigned minIdx, unsigned numV, unsigned startIdx,
                                     bool isIndexed, const float* worldOverride = nullptr);
bool rbrrtx_apiworld_draw_ff_untextured(void* device, RbrWorldClass cls, RbrMatHint matHint,
                                        unsigned primType, unsigned primCount,
                                        const void* upVerts, unsigned upStride,
                                        const void* upIndices, bool idx32,
                                        unsigned startVert, unsigned minIdx, unsigned numV, unsigned startIdx,
                                        bool isIndexed, bool useDecl, const float world[16]);
bool rbrrtx_apiworld_draw_clock(void* device, unsigned clockVersion,
                                unsigned primType, unsigned primCount,
                                unsigned startVert, unsigned minIdx, unsigned numV, unsigned startIdx,
                                bool isIndexed, const float world[16]);
bool rbrrtx_is_glass_split_tex(unsigned long long texHash);
bool rbrrtx_apiworld_object(void* device, const RbrWorldDraw& d, const float world[16]);   // drivers: retained or DrawInstance
void rbrrtx_apiworld_setup_camera(const float view[16], const float proj[16], bool forceCut);
void rbrrtx_apiworld_flush(const float* viewProj, bool active); // end-of-3D-pass flush + DrawRetainedInstances (zero lag)
void rbrrtx_apiworld_replay();                                  // kept as no-op when end-of-pass flush is active
void rbrrtx_apiworld_frame_end(const float* viewProj, bool active);   // Present (fallback flush + stats + frame advance)
void rbrrtx_apiworld_reset(const wchar_t* why);                 // menu <-> stage, device released
void rbrrtx_apiworld_forget(const void* buffer);                // the game created a buffer at this address
void rbrrtx_apiworld_written(const void* buffer, unsigned offset = 0, unsigned size = 0); // the game locked a buffer for writing
void rbrrtx_apiworld_vb_locked(void* vb, unsigned offset, unsigned size, const void* data);
void rbrrtx_apiworld_vb_unlocked(const void* vb);
void rbrrtx_apiworld_note_ground(uint64_t texHash, bool isGround); // comp.cpp ground_verdict -> uncatalogued stage PBR fallback
void rbrrtx_watch_buffer_writes(void* vb, void* ib);           // comp.cpp: report write locks of these buffers' kinds
int rbrrtx_apiworld_get_mode();
void rbrrtx_apiworld_set_mode(int mode);
struct RbrFoliageWindCfg {
  bool enabled = true;
  bool weatherCoupling = true;
  float radius = 150.0f;
  float strength = 1.0f;
  float flagEnthusiasm = 1.0f;
  bool perChunkVariation = true;
};
struct RbrFoliageWindStats {
  uint32_t windRev = 0;
  uint32_t activeChunks = 0;
  uint32_t totalChunks = 0;
  uint32_t activeFlagChunks = 0;
  bool numosCoupledNow = false;
};
void rbrrtx_apiworld_get_wind_cfg(RbrFoliageWindCfg* out);
void rbrrtx_apiworld_set_wind_cfg(const RbrFoliageWindCfg& cfg);
void rbrrtx_apiworld_set_flag_textures(const uint64_t* hashes, size_t count);
void rbrrtx_apiworld_get_wind_stats(RbrFoliageWindStats* out);

// skinning.cpp: GPU skeletal skinning (HedgeHog3D.dll CGeomObjectDeformable::UpdateSkinning -> BonePaletteEXT).
struct RbrGpuSkinningStats {
  bool hookInstalled = false;
  bool runtimeSupported = false;
  bool enabled = true;
  uint32_t gpuSkinnedDraws = 0;   // last frame
  uint32_t fallbackDraws = 0;     // last frame
  uint32_t cachedMeshes = 0;      // active skinned VB entries
  uint32_t maxBonesSeen = 0;      // max (numBones + 1) observed
};
struct RbrSkinnedVbSnapshot {
  uint32_t numVerts = 0;
  uint32_t numBones = 0;
  uint32_t paletteCount = 0;      // numBones + 1 (slot 0 = Identity)
  uint64_t restPoseHash = 0;      // deterministic XXH3 over rest-pose POS+NORMAL + normalized weights/indices
  bool fallback = false;          // true if >256 bones, stacked morph, or invalid data
  const float* restPosNorm = nullptr;    // numVerts * 6 floats (px,py,pz, nx,ny,nz)
  const float* blendWeights = nullptr;   // numVerts * 4 floats (normalized, sum == 1.0)
  const uint8_t* blendIndices = nullptr; // numVerts * 4 uint8_t (0..255)
  const float* bonePalette = nullptr;    // paletteCount * 16 floats (ROW_VECTOR_4X4, stride 64 B)
};
void rbrrtx_skinning_init();
void rbrrtx_skinning_shutdown();
void rbrrtx_skinning_forget_vb(const void* vb);
void rbrrtx_skinning_reset();
bool rbrrtx_skinning_lookup(const void* vb, RbrSkinnedVbSnapshot* out);
bool rbrrtx_skinning_hook_installed();
uint32_t rbrrtx_skinning_max_bones_seen();
uint32_t rbrrtx_skinning_cached_vb_count();
bool rbrrtx_apiworld_get_gpu_skinning();
void rbrrtx_apiworld_set_gpu_skinning(bool on);
void rbrrtx_apiworld_get_skinning_stats(RbrGpuSkinningStats* out);
// Unified rbrhud.cpp (v0.5): live D3D9 constant/sampler/RT sniffer for RBRHUD 0.5.0.23.
// Captures headlights/taillights (b2, c6..c11, c18..c24, s8), track settings/time (b1, c12, c32..c35, c240),
// wetness (ps_wet, c36..c39, s11), stage normals (b8/b9, s4/s5), car PBR (s10, s13, s14, s15),
// F4 windscreen (b0, c0.z/w), and EndScene gauge RT updates (refreshed via ImportD3D9TextureVNext).
struct RbrHudHeadlights {
  bool valid = false;
  bool enabled = false;
  float fwd[3] = { 0, 0, -1 }, rangeSq = 0.0f;
  float right[3] = { 1, 0, 0 };
  float center[3] = { 0, 0, 0 }, intensity = 0.0f;
  float params[4] = {};     // c10: range, scale, ..., gain
  float mustache[4] = {};   // c11
  void* patternTex = nullptr; // s8
};
struct RbrHudTaillights {
  bool valid = false;
  float rearDir[3] = { 0, 0, 1 }, maxRangeSq = 0.0f;
  float leftPos[3] = {}, leftInt = 0.0f;
  float rightPos[3] = {}, rightInt = 0.0f;
  float leftDir[3] = {}, rightDir[3] = {};
  float params[4] = {};     // c23
  float color[4] = {};      // c24 (rgb + intensity)
};
struct RbrHudWetness {
  bool valid = false;
  bool wetShaderActive = false;
  float wetness = 0.0f;     // c36.x
  float strength = 0.0f;    // c36.y
  float puddleAmt = 0.0f;   // c37.w
  void* wetEnvCube = nullptr; // s11
};
struct RbrHudPbrSlots {
  bool hasNormal0 = false, hasNormal1 = false;
  void* normal0 = nullptr;  // s4 (stage _normal.dds: RGB=N, A=gloss)
  void* normal1 = nullptr;  // s5
  int stageNormalFormat = 0;       // c33.w: 0=RGB/BC3 (gloss in A), 1=BC5/ATI2, 2=DXT5nm (X in A, Y in G)
  float stageNormalStrength = 1.0f; // c33.x
  float stageGlossStrength = 1.0f;  // c33.y
  void* carEnvCube = nullptr; // s10
  void* carMatMap = nullptr;  // s13 (R=met, G=rough, B=cc, A=ccRough)
  void* carNormal = nullptr;  // s14 (RGB=N, A=AO)
  void* carEmissive = nullptr;// s15 (emissive mask)
  bool emMaskEnabled = false; // b1
};
void rbrrtx_rbrhud_init(void* device);
void rbrrtx_rbrhud_end_scene(void* device);                     // snapshot / mark EndScene gauge RT updates
void rbrrtx_rbrhud_ps_bind(void* ps, bool isWet, bool isPbr, bool isEmMask, bool isGlassInternal);
void rbrrtx_rbrhud_on_ps_const_b(unsigned start, const int* data, unsigned count);
void rbrrtx_rbrhud_on_vs_const_b(unsigned start, const int* data, unsigned count);
void rbrrtx_rbrhud_on_ps_const_f(unsigned start, const float* data, unsigned count);
void rbrrtx_rbrhud_on_vs_const_f(unsigned start, const float* data, unsigned count);
void rbrrtx_rbrhud_on_texture(unsigned stage, void* baseTex);
void rbrrtx_rbrhud_on_set_rt(unsigned index, void* surface);
void rbrrtx_rbrhud_on_end_scene_enter();
void rbrrtx_rbrhud_on_end_scene_leave();
void rbrrtx_rbrhud_begin_frame();
void rbrrtx_rbrhud_reset();                                     // stage/device reset
void rbrrtx_rbrhud_device_lost();
bool rbrrtx_rbrhud_headlights(RbrHudHeadlights* out);
bool rbrrtx_rbrhud_taillights(RbrHudTaillights* out);
bool rbrrtx_rbrhud_wetness(RbrHudWetness* out);
bool rbrrtx_rbrhud_pbr_slots(RbrHudPbrSlots* out);
float rbrrtx_rbrhud_vcol_strength();                            // 1.0 - c240.x
bool rbrrtx_rbrhud_emissive_b1();                               // PS b1
bool rbrrtx_rbrhud_fog_enabled();                               // VS b2
bool rbrrtx_rbrhud_gauge_rt_dirty(void* baseTex, unsigned* outGen); // true if EndScene updated this RT
void rbrrtx_rbrhud_mark_gauge_rt_imported(void* baseTex, unsigned gen);
bool rbrrtx_rbrhud_is_rt_draw(void* device);                    // true = draw binds a D3DUSAGE_RENDERTARGET texture
bool rbrrtx_rbrhud_windscreen(float* opacity, float* threshold, bool* regionsOnly);
bool rbrrtx_rbrhud_warning(char* buf, size_t buf_len);         // active PostFX/Reverse-Z warning for F3 menu
bool rbrrtx_rbrhud_present();                                   // RBRHUD.dll loaded

// Compatibility inline wrappers for legacy call sites inside comp.cpp / apiworld.cpp:
inline bool rbrrtx_hudglow_is_rt_draw(void* device) { return rbrrtx_rbrhud_is_rt_draw(device); }
inline void rbrrtx_hudglow_init(void* device, bool) { rbrrtx_rbrhud_init(device); }
inline void rbrrtx_hudglow_car_draw(void*) {}
inline void* rbrrtx_hudglow_layer_bind(void*, unsigned) { return nullptr; }
inline void rbrrtx_hudglow_device_lost() { rbrrtx_rbrhud_device_lost(); }
inline float rbrrtx_hudglow_emissive_gain(float) { return 1.0f; }
inline float rbrrtx_hudglow_ui_emissive(bool) { return 0.05f; }
inline const char* rbrrtx_hudglow_ui_list() { return nullptr; }
inline void rbrrtx_hudglow_before(void*) {}
inline void rbrrtx_hudglow_after(void*) {}
inline void rbrrtx_hudglow_forget() { rbrrtx_rbrhud_reset(); }
inline void rbrrtx_hudglow_log() {}
const wchar_t* rbrrtx_apiworld_cycle();                         // key: all -> foliage only -> off

// litparts.cpp: lit car parts (hot brake discs, lit lamp lenses) glow through native API UpdateMaterial.
void rbrrtx_litparts_frame(const wchar_t* carFile, int lamps); // per Present
void* rbrrtx_litparts_draw(void* device, int base, unsigned minIdx, unsigned numV, unsigned startIdx, unsigned prims, const float* world, bool glassShader);
struct RbrLitDecision { bool lampPart = false, disc = false, glass = false, brakeDisc = false; int kind = -1; float glow = 0.0f; std::wstring mask; void* texture = nullptr; };
const RbrLitDecision& rbrrtx_litparts_decision();
void rbrrtx_litparts_drop_twin();
bool rbrrtx_litparts_nudge(float out[3]);
bool rbrrtx_litparts_lamps_done();
void rbrrtx_litparts_status(wchar_t* out, size_t n);
void rbrrtx_litparts_destroy();
void rbrrtx_litparts_note_lit_atlas(unsigned long long litHash, const wchar_t* unlitFile);
// surfmap.cpp: physics collision surface probe feeding rtx.wetTextures / rtx.wetNoPuddleTextures (wetness only in v0.5).
bool rbrrtx_surfmap_wants(unsigned long long hash);
void rbrrtx_surfmap_samples(unsigned long long hash, const float* pts, unsigned n);
void rbrrtx_surfmap_twins(const char* list);
void rbrrtx_surfmap_frame(bool inMenu, bool apiOk);
void rbrrtx_surfmap_status(wchar_t* out, size_t n);
RbrMatHint rbrrtx_surfmap_mat_hint(uint64_t hash);
unsigned rbrrtx_surfmap_generation();
// comp.cpp: set a Remix option through the API (logged to rbrrtx_api_options.log; dropped from user.conf at the next start
// if listed in d3d9_proxy.cpp proxy_owned_option). False before the API is up.
bool rbrrtx_remix_set(const char* key, const char* value);
// Automatic froxel consumer cache driver (rain/snow/dust lighting under NUMOS) + F3 menu controls.
float rbrrtx_particle_cache_gain_now();
int rbrrtx_particle_cache_quality_now();
bool rbrrtx_particle_cache_is_auto();
void rbrrtx_particle_cache_set_gain(float gain);
void rbrrtx_particle_cache_set_quality(int quality);
void rbrrtx_particle_cache_reset_auto();
// wetness.cpp: rtx.wet.globalWetness from the stage (track Dry/Damp/Wet, the game's rain over time); wetness.ini
void rbrrtx_wetness_frame(bool hold);                         // per Present; hold = a sweep owns the options
float rbrrtx_wetness_now();

// particles.cpp: Remix particles test build (docs/research/particles-remix.md): RBRRTX_EMIT_PROBE logs RBR's
// CEmitter_Emit calls, RBRRTX_PARTICLE_TEST = Remix dust at the wheels (key dust = 7) and the game's dust never spawned.
void rbrrtx_particles_init(const remixapi_Interface* api);    // nullptr = no Remix API: probe only
void rbrrtx_particles_menu_rain(float percent);                // rain in the main menu's weather, percent as the game's intensity; 0 = none
void rbrrtx_particles_emit(bool sweeping);                     // once per frame at the first BeginScene; none during a sweep
// rtss.cpp: the last frame time RTSS measured for the presenting process (the Remix bridge), false without RTSS.
bool rbrrtx_rtss_frame_ms(double* ms);
extern bool rbrrtx_precip_half;                                // sweep proxy.precip_half: half the rain/snow (rate and cap)
extern bool rbrrtx_precip_near;                                // sweep proxy.precip_near: the rain disk cut to 45 m, same density near
void rbrrtx_particles_frame_end();                            // per Present: key, probe report
void rbrrtx_particles_destroy();
// effects.cpp: the camera for the distance cull of the game-emitter rows.
void rbrrtx_particles_camera(const float camToWorld[16]);       // comp.cpp: this frame's camera (distance cull)
bool rbrrtx_particles_active();                               // Remix dust in this run: the dust key toggles it
// Ground lookup for a wheel's new surface (particles.cpp asks, comp.cpp answers during the next draws). The flag is
// false almost always: then the draw hooks do nothing for it.
extern bool rbrrtx_surface_lookup_on;
bool rbrrtx_surface_lookup_point(float out[3]);               // wheel contact point, render space (Y up)
void rbrrtx_surface_lookup_hit(float dh, const float rgb[3], unsigned long long textureHash);
void rbrrtx_particles_toggle();
// particles.cpp rain/snow probe (RBRRTX_RAIN_PROBE=1): game particle draws per texture, rain key cuts the game's rain.
bool rbrrtx_rain_probe_on();
void rbrrtx_rain_note_draw(unsigned long long hash, unsigned prims, bool ff);
void rbrrtx_rain_toggle();
void rbrrtx_particles_raster(bool raster);                   // key 0: raster = the game's own rain/snow, back = Remix's
bool rbrrtx_rain_cutting();                                  // Remix rain/snow replaces the game's (its emitters live)
bool rbrrtx_rain_skip_texture(unsigned long long hash);       // a game rain/snow texture: skip the draw
int rbrrtx_precip_state(float* intensity);                    // 1 rain, 2 snow, 0 none; intensity in percent
// windscreen.cpp: rain drops and snow on the windscreen as Remix API meshes (particles.ini [windscreen]).
void rbrrtx_windscreen_init(const remixapi_Interface* api);
void rbrrtx_windscreen_emit(bool sweeping);                   // once per frame with the particles
void rbrrtx_windscreen_destroy();
void rbrrtx_windscreen_car_drawn(const float M[16]);           // headlights.cpp: this frame's drawn model root (rows x,y,z,pos)
void rbrrtx_windscreen_camera(const float camToWorld[16], float fovY);   // comp.cpp: this frame's camera
void rbrrtx_windscreen_cockpit_drawn(const float M[16]);      // headlights.cpp: the car as drawn from the cockpit, mid-frame
void rbrrtx_windscreen_frame_end();                           // comp.cpp per Present, after headlights: cockpit drops
// headlights.cpp: the car's model root in render space (rows x, y, z, position), head lamp nodes, model forward.
bool rbrrtx_car_model_frame(float M[16], float lf[3], float rf[3], float fwd[3]);
bool rbrrtx_car_object_frame(float M[16]);                     // RBR's car object + model offset, no drift
bool rbrrtx_car_windscreen_glass(float bottom[3], float top[3], float n[3], float* widthBottom, float* widthTop);   // model frame
int rbrrtx_car_windscreen_source();                            // 2 interior glass (i_window_f), 1 e_window_f, 0 none
float rbrrtx_car_internal_fov();                               // [Cam_internal] FOV of the car's ini (radians), 0 unknown
const wchar_t* rbrrtx_car_model_name();                       // model file name without folder/extension (BMW_M3_E30)
bool rbrrtx_camera_in_cabin();                                  // this frame's camera is inside the car's cabin
// The windscreen RBR drew from the cockpit in the frame that just ended (world space; headlights.cpp), and how often
// it was found / not found in cockpit frames.
bool rbrrtx_car_cockpit_quad(float c[4][3]);                   // RBR's cockpit windscreen quad in driving-camera space
bool rbrrtx_cockpit_root(float M[16]);                         // the car as drawn from the cockpit (CarGlassInternal matrix)
void rbrrtx_cockpit_glass_stats(unsigned* found, unsigned* missed);

// keys.cpp: hotkeys from rbr-rtx\config\keys.ini (defaults in keys.cpp). Order = g_actions in keys.cpp.
enum RbrKey {
  RBRKEY_DUMP, RBRKEY_LAYER, RBRKEY_SUN, RBRKEY_FOLIAGE, RBRKEY_DUST, RBRKEY_WINDSCREEN, RBRKEY_SKY,
  RBRKEY_DEBUG_SUN, RBRKEY_SUN_LEFT, RBRKEY_SUN_RIGHT, RBRKEY_SUN_DOWN, RBRKEY_SUN_UP, RBRKEY_EXPERIMENT, RBRKEY_CULLING,
  RBRKEY_SUN_BRIGHTER, RBRKEY_SUN_DIMMER, RBRKEY_FF_SCENERY, RBRKEY_SWEEP, RBRKEY_RAYTRACING, RBRKEY_OPAQUE_ALPHA, RBRKEY_ALPHACUT, RBRKEY_REPORT, RBRKEY_SUN_SAVE, RBRKEY_GROUND_LAYER, RBRKEY_HEADLIGHTS, RBRKEY_FOLIAGE_NORMALS, RBRKEY_RAIN, RBRKEY_BOUNCES, RBRKEY_API_WORLD, RBRKEY_LAMP_MARK, RBRKEY_MENU, RBRKEY_FF_CAR, RBRKEY_COUNT
};
// <env> if set, else <proxy dir>\rbr-rtx\config\<file>.
void rbrrtx_config_path(const wchar_t* env, const wchar_t* file, wchar_t* out, size_t size);
void rbrrtx_lights_marked_path(wchar_t* out, size_t size, bool create);  // lights-marked.ini next to lights.ini
void rbrrtx_keys_load();
// True once per press (call every frame), only while the game window has the focus, Ctrl is up and Alt is held
// only for Alt+ keys.
bool rbrrtx_key_pressed(int action);
// True while held (same conditions).
bool rbrrtx_key_held(int action);
const wchar_t* rbrrtx_key_name(int action);
const wchar_t* rbrrtx_key_label(int action);                   // what the action does (Info page of the F3 menu)
// Windows key code of the action (0 = none). withAlt false: 0 as well for an Alt+ key (the F3 menu reads plain key messages).
int rbrrtx_key_vk(int action, bool withAlt);

// menu/menu.cpp (the F3 menu): hooks pass their calls through while it draws; the wetness driver leaves options alone
// that the user moved in the menu (key such as "rtx.wet.globalWetness"; value = the menu's).
extern "C" int rbrrtx_menu_is_drawing(void);
extern "C" int rbrrtx_menu_option_locked(const char* key, float* value);
extern "C" void rbrrtx_menu_release_stage_locks(void);
// comp.cpp: DLL_PROCESS_DETACH through FreeLibrary: the menu and its window subclass go.
void rbrrtx_comp_shutdown();

// dinput_block.cpp: neutral DirectInput state while the F3 menu is open (vtable patch of GetDeviceState / GetDeviceData;
// RBRRTX_MENU_BLOCK_INPUT=0 leaves it out). Install after the menu exists; remove at exit.
void rbrrtx_dinput_block_install();

// custom.cpp (+ custom.hpp): lights and emissives made in the F3 menu (pages Lights, Windows); menu.ini [lights.<stage>], [emissive], [windows].
void rbrrtx_custom_init(const remixapi_Interface* api);
void rbrrtx_custom_frame(int stageKey, float sunElevation, bool on);               // per Present: the stage's custom lights
bool rbrrtx_emit_on_stage(unsigned long long tex);             // F3 lists: this texture belongs to the loaded stage
bool rbrrtx_texture_on_stage(unsigned long long hash);         // uploaded for the stage being driven (cached for a second)
bool rbrrtx_emit_wanted();                                                         // any emissive texture set (else no per-draw work)
bool rbrrtx_emit_has(unsigned long long tex);                                      // the texture carries emissives of its own
void rbrrtx_emit_startup();                                    // before the backend loads, after rbrrtx_genmod_init: saved emissives' materials
void* rbrrtx_emit_twin(void* device, unsigned long long hash, void* baseTexture, float night);   // twin texture to draw instead, or null
void rbrrtx_custom_ini_set(const char* section, const char* key, const char* value);
int rbrrtx_custom_ini_dump(void (*emit)(const char* line, void* user), void* user);
float rbrrtx_world_lights_night_fraction(float sunElevation);                     // 0..1: how far the street lamps are lit at that sun height
void rbrrtx_dinput_block_remove();

// Per-car dashboard brightness (cars.ini [<car_folder>]: dash_backlight, dash_displays; default 1.15).
const wchar_t* rbrrtx_car_name_now();
float rbrrtx_car_dash_backlight();
float rbrrtx_car_dash_displays();
void rbrrtx_car_set_dash_backlight(float v);
void rbrrtx_car_set_dash_displays(float v);
void rbrrtx_car_dash_reset();

// ---- Small helpers that several files used to carry their own copy of (2026-11-13) ----
// Vtable slot patch: stores the original once, then points the slot at the hook.
template <class F>
inline void patch(F* slot, F hook, F& orig) {
  DWORD old = 0;
  if (!VirtualProtect(slot, sizeof(F), PAGE_EXECUTE_READWRITE, &old)) return;
  if (*slot != hook) { orig = *slot; *slot = hook; }
  VirtualProtect(slot, sizeof(F), old, &old);
}

// An int of game state at a fixed address in RichardBurnsRally_SSE.exe, read defensively (-1 when unreadable).
inline int read_int(uintptr_t addr) {
  __try { return *reinterpret_cast<volatile int*>(addr); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Kelvin -> linear RGB with the brightest channel 1 (Tanner Helland's fit of the Planckian locus): world lamps and the
// F3 lamp pages. The car lamps use the luminance-1 fit in headlights.cpp instead.
inline void rbrrtx_kelvin_rgb_max1(float k, float out[3]) {
  const float t = (k < 1000.0f ? 1000.0f : k > 40000.0f ? 40000.0f : k) / 100.0f;
  const float r = t <= 66 ? 255 : 329.7f * std::pow(t - 60, -0.1332f);
  const float g = t <= 66 ? 99.47f * std::log(t) - 161.1f : 288.1f * std::pow(t - 60, -0.0755f);
  const float b = t >= 66 ? 255 : t <= 19 ? 0 : 138.5f * std::log(t - 10) - 305.0f;
  const float c[3] = { r, g, b };
  for (int i = 0; i < 3; ++i) {
    const float v = (c[i] < 0.0f ? 0.0f : c[i] > 255.0f ? 255.0f : c[i]) / 255.0f;
    out[i] = v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
  }
  const float m = out[0] > out[1] ? (out[0] > out[2] ? out[0] : out[2]) : (out[1] > out[2] ? out[1] : out[2]);
  for (int i = 0; i < 3; ++i) out[i] /= m;
}
