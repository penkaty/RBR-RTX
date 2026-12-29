// apiworld_test.cpp - unit tests for Retained API world logic (apiworld_logic.hpp) and bridge binding (remixplus_api.cpp).
// Build (x86 cl, from src\d3d9-proxy):
//   cl /nologo /W4 /EHsc /std:c++17 /DUNICODE /D_UNICODE test\apiworld_test.cpp remixplus_api.cpp /Fe:test\apiworld_test.exe /Fo:obj\
// Run: test\apiworld_test.exe
#define REMIX_ALLOW_X86
#include "../common.hpp"
#include "../apiworld_logic.hpp"
#include "../skinning_logic.hpp"
#include "../third_party/remixplus/remix_c.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(linker, "/EXPORT:remixapi_InitializeLibrary=_fake_init@8")
#pragma comment(linker, "/EXPORT:remixapi_CreateRetainedInstance=_fake_create_ret1@8")
#pragma comment(linker, "/EXPORT:remixapi_CreateRetainedInstances=_fake_create_ret@12")
#pragma comment(linker, "/EXPORT:remixapi_UpdateRetainedInstance=_fake_update_ret1@12")
#pragma comment(linker, "/EXPORT:remixapi_UpdateRetainedInstances=_fake_update_ret@8")
#pragma comment(linker, "/EXPORT:remixapi_DestroyRetainedInstances=_fake_destroy_ret@8")
#pragma comment(linker, "/EXPORT:remixapi_DrawRetainedInstances=_fake_draw_ret@4")
#pragma comment(linker, "/EXPORT:remixapi_UpdateMaterial=_fake_update_mat@8")
#pragma comment(linker, "/EXPORT:remixapi_GetInstanceMaterialOverrideVersion=_fake_mo_ver@0")
#pragma comment(linker, "/EXPORT:remixapi_GetMaterialAlbedoTintVersion=_fake_at_ver@0")
#pragma comment(linker, "/EXPORT:remixapi_ImportD3D9Texture=_fake_import_tex@24")

namespace {

using namespace rbr_apiworld;

int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

remixapi_ErrorCode REMIXAPI_CALL fake_CreateLight(const remixapi_LightInfo*, remixapi_LightHandle* out) { *out = reinterpret_cast<remixapi_LightHandle>(1); return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_DestroyLight(remixapi_LightHandle) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_DrawLightInstance(remixapi_LightHandle) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_CreateMesh(const remixapi_MeshInfo*, remixapi_MeshHandle*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_CreateMeshBatched(const remixapi_MeshInfo*, remixapi_MeshHandle*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_SetupCamera(const remixapi_CameraInfo*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_RequestVramCompaction(void) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_RequestTextureVramFree(void) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_GetVramStats(remixapi_VramStats*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_CreateHostBuffer(uint64_t, remixapi_BufferId, uint32_t, void**) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_BufferWritten(remixapi_BufferId, uint64_t, uint64_t) { return REMIXAPI_ERROR_CODE_SUCCESS; }

uint64_t fnv1a_64(const void* data, size_t size) {
  uint64_t h = 14695981039346656037ull;
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
}

void make_view(float posX, float posY, float posZ, float yawRad, float outV[16]) {
  const float c = std::cos(yawRad), s = std::sin(yawRad);
  // Left-handed look along (sin yaw, 0, cos yaw), right = (cos yaw, 0, -sin yaw), up = (0, 1, 0)
  const float rx = c, ry = 0.0f, rz = -s;
  const float ux = 0.0f, uy = 1.0f, uz = 0.0f;
  const float fx = s, fy = 0.0f, fz = c;
  std::memset(outV, 0, sizeof(float) * 16);
  outV[0] = rx; outV[1] = ux; outV[2] = fx;
  outV[4] = ry; outV[5] = uy; outV[6] = fy;
  outV[8] = rz; outV[9] = uz; outV[10] = fz;
  outV[12] = -(rx * posX + ry * posY + rz * posZ);
  outV[13] = -(ux * posX + uy * posY + uz * posZ);
  outV[14] = -(fx * posX + fy * posY + fz * posZ);
  outV[15] = 1.0f;
}

void make_proj(float fovYDeg, float aspect, float outP[16]) {
  std::memset(outP, 0, sizeof(float) * 16);
  const float f = 1.0f / std::tan(fovYDeg * 0.5f * 3.14159265f / 180.0f);
  outP[0] = f / aspect;
  outP[5] = f;
  outP[10] = 1.0001f;
  outP[11] = 1.0f;
  outP[14] = -0.1f;
}

void test_deadband() {
  float a[3][4] = { {1,0,0,10.0f}, {0,1,0,2.0f}, {0,0,1,-5.0f} };
  float b[3][4];
  std::memcpy(b, a, sizeof(a));
  CHECK(transform_within_deadband(a, b, true));
  CHECK(transform_within_deadband(a, b, false));

  // 3 mm jitter: suppressed for non-exact (world_from_c0), triggers for exact (c8)
  b[0][3] += 0.003f;
  CHECK(transform_within_deadband(a, b, false));
  CHECK(!transform_within_deadband(a, b, true));

  // 6 mm motion: triggers for both
  b[0][3] = a[0][3] + 0.006f;
  CHECK(!transform_within_deadband(a, b, false));
  CHECK(!transform_within_deadband(a, b, true));

  // Small rotation jitter (0.0015) suppressed for non-exact, 0.003 triggers
  std::memcpy(b, a, sizeof(a));
  b[0][1] = 0.0015f;
  CHECK(transform_within_deadband(a, b, false));
  CHECK(!transform_within_deadband(a, b, true));
  b[0][1] = 0.003f;
  CHECK(!transform_within_deadband(a, b, false));
}

void test_camera_cut() {
  float v0[16], p0[16], v1[16], p1[16];
  make_view(100.0f, 5.0f, -200.0f, 0.0f, v0);
  make_proj(60.0f, 16.0f / 9.0f, p0);

  // First frame always cuts
  CHECK(detect_camera_cut(v0, p0, v0, p0, false, 0.016, false));
  // Explicit forceCut always cuts
  CHECK(detect_camera_cut(v0, p0, v0, p0, true, 0.016, true));
  // Normal driving (1 m forward in 16 ms = 225 km/h) does NOT cut
  make_view(100.0f, 5.0f, -199.0f, 0.05f, v1);
  CHECK(!detect_camera_cut(v0, p0, v1, p0, true, 0.016, false));
  // Jump > 15 m (Director's Cut / replay rewind) cuts
  make_view(120.0f, 5.0f, -200.0f, 0.0f, v1);
  CHECK(detect_camera_cut(v0, p0, v1, p0, true, 0.016, false));
  // Direction flip (> ~75 deg, reverse camera) cuts
  make_view(100.0f, 5.0f, -200.0f, 3.14159f, v1);
  CHECK(detect_camera_cut(v0, p0, v1, p0, true, 0.016, false));
  // FOV jump > 8 deg (Chase 60 -> Cockpit 48) cuts
  make_proj(48.0f, 16.0f / 9.0f, p1);
  CHECK(detect_camera_cut(v0, p0, v0, p1, true, 0.016, false));
  // Pause / Alt-Tab resume (dt > 0.5 s) cuts
  CHECK(detect_camera_cut(v0, p0, v0, p0, true, 0.75, false));
}

void test_write_watch() {
  unsigned winStart = 0, writes = 0;
  // Non-car sporadic writes: 1st and 2nd in 120 frames refresh; 3rd demotes!
  CHECK(classify_buffer_write(10, false, winStart, writes) == BufWriteAction::Refresh);
  CHECK(classify_buffer_write(40, false, winStart, writes) == BufWriteAction::Refresh);
  CHECK(classify_buffer_write(80, false, winStart, writes) == BufWriteAction::Demote);

  // Window reset after > 120 frames: sporadic writes > 120f apart keep refreshing
  winStart = 0; writes = 0;
  CHECK(classify_buffer_write(10, false, winStart, writes) == BufWriteAction::Refresh);
  CHECK(classify_buffer_write(200, false, winStart, writes) == BufWriteAction::Refresh);
  CHECK(classify_buffer_write(400, false, winStart, writes) == BufWriteAction::Refresh);

  // Car-class deformable panels ALWAYS refresh even on repeated crash hits
  winStart = 0; writes = 0;
  for (unsigned f = 1; f <= 10; ++f) {
    CHECK(classify_buffer_write(f, true, winStart, writes) == BufWriteAction::Refresh);
  }
}

void test_placement_matching() {
  PlacementSlotView slots[3] = {
    { 9, true,  { 10.0f, 0.0f, 0.0f } },
    { 10, true, { 0.0f, 0.0f, 0.0f } },  // already claimed on frame 10!
    { 5, false, { 0.1f, 0.0f, 0.0f } },  // hidden reusable slot
  };
  const float q[3] = { 0.2f, 0.0f, 0.0f };
  // Slot 0 is visible and unclaimed, preferred over hidden slot 2
  CHECK(pick_placement_slot(slots, 3, 10, q) == 0);
  // Once slot 0 is also claimed on frame 10, hidden slot 2 is reused
  slots[0].claimedFrame = 10;
  CHECK(pick_placement_slot(slots, 3, 10, q) == 2);
  // Once all claimed, returns -1 (caller allocates a new placement)
  slots[2].claimedFrame = 10;
  CHECK(pick_placement_slot(slots, 3, 10, q) == -1);

  // Static-prop distance cap (0.25 m^2 = 0.5 m): off-screen visible prop 200 m away must NOT be stolen!
  PlacementSlotView staticSlots[2] = {
    { 10, true,  { 0.0f, 0.0f, 0.0f } },   // still visible behind camera
    { 10, false, { 50.0f, 0.0f, 0.0f } },  // hidden reusable slot
  };
  const float farProp[3] = { 200.0f, 0.0f, 0.0f };
  CHECK(pick_placement_slot(staticSlots, 2, 11, farProp, 0.25f) == 1);  // reuses hidden slot, does NOT steal slot 0
  staticSlots[1].visible = true;                                         // both visible far away
  CHECK(pick_placement_slot(staticSlots, 2, 11, farProp, 0.25f) == -1); // allocates new slot instead of teleporting
}

void test_mesh_hash_and_sphere() {
  struct V { float p[3]; float n[3]; float uv[2]; uint32_t c; };
  V v1[3] = {
    { { 0.0f, 1.0f, -0.0f }, {0,1,0}, { 0.0f, 1.0f }, 0xFFFFFFFFu },
    { { 1.0f, 0.0f,  0.0f }, {0,1,0}, { 1.0f, 0.0f }, 0xFFFFFFFFu },
    { { 0.0f, 0.0f,  1.0f }, {0,1,0}, { 0.5f, 0.5f }, 0xFFFFFFFFu },
  };
  V v2[3] = {
    { { -0.0f, 1.0f, 0.0f }, {1,0,0}, { -0.0f, 1.0f }, 0x12345678u }, // -0.0f canonicalized; normal/color don't break geom identity
    { { 1.0f, 0.0f,  0.0f }, {0,0,1}, { 1.0f, 0.0f }, 0xFFFFFFFFu },
    { { 0.0f, 0.0f,  1.0f }, {0,1,0}, { 0.5f, 0.5f }, 0xFFFFFFFFu },
  };
  const uint32_t idx[3] = { 0, 1, 2 };
  const uint64_t h1 = compute_mesh_content_hash(v1[0].p, v1[0].uv, 3, sizeof(V), idx, 3, 0xABCD1234ull, 7u, true, fnv1a_64);
  const uint64_t h2 = compute_mesh_content_hash(v2[0].p, v2[0].uv, 3, sizeof(V), idx, 3, 0xABCD1234ull, 7u, true, fnv1a_64);
  const uint64_t h3 = compute_mesh_content_hash(v1[0].p, v1[0].uv, 3, sizeof(V), idx, 3, 0x99999999ull, 7u, true, fnv1a_64);
  CHECK(h1 != 0 && h1 == h2);
  CHECK(h1 != h3);

  float d3dW[16] = {
    2, 0, 0, 0,
    0, 2, 0, 0,
    0, 0, 2, 0,
    10, 20, 30, 1
  };
  float xf[3][4] = {};
  const float nudge[3] = { 0.5f, -0.5f, 1.0f };
  d3d_world_to_remix(d3dW, xf, nudge);
  const float lc[3] = { 1.0f, 2.0f, 3.0f };
  float wc[3] = {}, wr = 0.0f;
  transform_sphere(lc, 5.0f, xf, wc, wr);
  CHECK(std::fabs(wc[0] - 12.5f) < 1e-4f && std::fabs(wc[1] - 23.5f) < 1e-4f && std::fabs(wc[2] - 37.0f) < 1e-4f);
  CHECK(std::fabs(wr - 10.0f) < 1e-4f);
}

void test_remixplus_ext_bindings() {
  void* table[22] = {};
  CHECK(rbrrtx_remixplus_init(GetModuleHandleW(nullptr), table, sizeof(table)) == 0);
  const RbrApiExt* ext = rbrrtx_api_ext();
  CHECK(ext != nullptr);
  CHECK(ext->createRetainedOne != nullptr);
  CHECK(ext->createRetained != nullptr);
  CHECK(ext->updateRetainedOne != nullptr);
  CHECK(ext->updateRetained != nullptr);
  CHECK(ext->destroyRetained != nullptr);
  CHECK(ext->drawRetained != nullptr);
  CHECK(ext->updateMaterial != nullptr);
  CHECK(ext->createMeshBatched != nullptr);
  CHECK(ext->setupCamera != nullptr);
  CHECK(ext->requestVramCompaction != nullptr);
  CHECK(ext->requestTextureVramFree != nullptr);
  CHECK(ext->getVramStats != nullptr);
  CHECK(ext->createHostBuffer != nullptr);
  CHECK(ext->bufferWritten != nullptr);
  CHECK(ext->getInstanceMaterialOverrideVersion != nullptr);
  CHECK(ext->getMaterialAlbedoTintVersion != nullptr);
  auto moVer = reinterpret_cast<PFN_remixapi_GetInstanceMaterialOverrideVersion>(ext->getInstanceMaterialOverrideVersion);
  auto atVer = reinterpret_cast<PFN_remixapi_GetMaterialAlbedoTintVersion>(ext->getMaterialAlbedoTintVersion);
  CHECK(moVer() == 1);
  CHECK(atVer() == 1);
}

void test_surface_hint_priority() {
  uint8_t src = 99;
  // Explicit car/water shader hint wins over physics and catalog.
  CHECK(resolve_surface_hint_priority(3, 7, 15, 6, true, &src) == 3 && src == 1);
  CHECK(resolve_surface_hint_priority(14, 7, 15, 0, true, &src) == 14 && src == 1);
  // Physics ground class wins over catalog and non-explicit shader/class fallback.
  CHECK(resolve_surface_hint_priority(1, 7, 15, 1, false, &src) == 7 && src == 2);
  // Catalog wins over non-explicit shader/class fallback when physics is unknown.
  CHECK(resolve_surface_hint_priority(1, 0, 15, 2, false, &src) == 15 && src == 3);
  CHECK(resolve_surface_hint_priority(0, 0, 16, 0, false, &src) == 16 && src == 3);
  // Non-explicit shader hint wins over class fallback.
  CHECK(resolve_surface_hint_priority(1, 0, 0, 2, false, &src) == 1 && src == 1);
  // Class fallback when nothing else matches.
  CHECK(resolve_surface_hint_priority(0, 0, 0, 20, false, &src) == 20 && src == 1);
  CHECK(resolve_surface_hint_priority(0, 0, 0, 0, false, &src) == 0 && src == 0);
}

void test_vb_change_gating() {
  uint8_t buf[128] = {};
  for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = static_cast<uint8_t>(i * 3u + 1u);

  bool hasHash = false;
  uint64_t lastHash = 0;

  // First lock over whole buffer: seeds hash and triggers initial refresh.
  CHECK(check_vb_slice_changed(buf, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));
  CHECK(hasHash && lastHash != 0);

  // Second lock with identical bytes: skipped (returns false).
  CHECK(!check_vb_slice_changed(buf, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));

  // Sub-range lock covering the mesh slice identically: still skipped.
  CHECK(!check_vb_slice_changed(buf + 16, 16, 48, 16, 48, hasHash, lastHash, fnv1a_64));

  // Byte change outside the mesh slice: still skipped!
  buf[0] ^= 0xFFu;
  buf[100] ^= 0xAAu;
  CHECK(!check_vb_slice_changed(buf, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));

  // Byte change inside the mesh slice: triggers refresh and updates hash.
  buf[32] ^= 0x01u;
  const uint64_t prevHash = lastHash;
  CHECK(check_vb_slice_changed(buf, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));
  CHECK(hasHash && lastHash != prevHash);
  CHECK(!check_vb_slice_changed(buf, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));

  // Partial lock not covering the full mesh slice: invalidates hasHash and forces refresh.
  CHECK(check_vb_slice_changed(buf + 20, 20, 16, 16, 48, hasHash, lastHash, fnv1a_64));
  CHECK(!hasHash);

  // Subsequent full lock after partial lock must re-seed (returns true once), then skip again.
  CHECK(check_vb_slice_changed(buf, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));
  CHECK(hasHash);
  CHECK(!check_vb_slice_changed(buf, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));

  // Null pointer / zero size defensively invalidates and returns true.
  CHECK(check_vb_slice_changed(nullptr, 0, sizeof(buf), 16, 48, hasHash, lastHash, fnv1a_64));
  CHECK(!hasHash);
}

void test_foliage_wind_fade() {
  const float ref[3] = { 0.0f, 0.0f, 0.0f };
  bool active = false;

  // Unlimited mode (radius <= 0): always active with fade 1.0, even for huge chunks far away.
  const float farC[3] = { 1000.0f, 0.0f, 0.0f };
  CHECK(eval_foliage_wind_fade(farC, 600.0f, ref, 0.0f, false, &active) == 1.0f && active);

  // Finite radius: unbounded fallback chunk (chunkR > 500) is skipped.
  CHECK(eval_foliage_wind_fade(ref, 600.0f, ref, 150.0f, true, &active) == 0.0f && !active);

  // Inside 80% of 150 m (<= 120 m): full fade 1.0.
  const float nearC[3] = { 100.0f, 0.0f, 0.0f };
  CHECK(eval_foliage_wind_fade(nearC, 10.0f, ref, 150.0f, false, &active) == 1.0f && active);

  // Hysteresis band [0.95*R, R) = [142.5, 150): inactive chunk stays inactive, active chunk stays active with smooth fade.
  const float hystC[3] = { 145.0f, 0.0f, 0.0f };
  CHECK(eval_foliage_wind_fade(hystC, 0.0f, ref, 150.0f, false, &active) == 0.0f && !active);
  const float fadeHyst = eval_foliage_wind_fade(hystC, 0.0f, ref, 150.0f, true, &active);
  CHECK(active && fadeHyst > 0.0f && fadeHyst < 0.2f);

  // Midpoint of outer fade [120, 150] = 135 m: smoothstep(0.5) == 0.5.
  const float midC[3] = { 135.0f, 0.0f, 0.0f };
  const float fadeMid = eval_foliage_wind_fade(midC, 0.0f, ref, 150.0f, false, &active);
  CHECK(active && std::fabs(fadeMid - 0.5f) < 1e-4f);

  // Beyond radius (>= 150 m): inactive and 0.0.
  const float outC[3] = { 160.0f, 0.0f, 0.0f };
  CHECK(eval_foliage_wind_fade(outC, 5.0f, ref, 150.0f, true, &active) == 0.0f && !active);
}

void test_weather_wind_coupling() {
  const float rbrDir[3] = { 0.5f, 0.0f, 0.0f };  // RBR c36.xyz has length 0.50!

  // Good weather (Crisp = 0) or Fog (LightFog = 8): strictly 1:1 RBR even with weatherCoupling=true.
  const FoliageWindResolved crisp = resolve_foliage_wind_params(rbrDir, 0.15f, 0, true, 45.0f, 0.035f, 1.5f);
  CHECK(!crisp.numosCoupled);
  CHECK(std::fabs(crisp.dir[0] - 0.5f) < 1e-5f && std::fabs(crisp.dir[2]) < 1e-5f);
  CHECK(std::fabs(crisp.strength - 0.225f) < 1e-5f && std::fabs(crisp.speed - 1.0f) < 1e-5f);

  const FoliageWindResolved fog = resolve_foliage_wind_params(rbrDir, 0.15f, 8, true, 45.0f, 0.006f, 1.0f);
  CHECK(!fog.numosCoupled && std::fabs(fog.strength - 0.15f) < 1e-5f);

  // HeavyRain (4) with weatherCoupling=false: stays 1:1 RBR.
  const FoliageWindResolved rainOff = resolve_foliage_wind_params(rbrDir, 0.15f, 4, false, 45.0f, 0.035f, 1.0f);
  CHECK(!rainOff.numosCoupled && std::fabs(rainOff.dir[0] - 0.5f) < 1e-5f);

  // LightRain (3) with weatherCoupling=true: |rbrDir|*0.15 = 0.075, speedScale = 0.025/0.02 = 1.25 -> 0.075 * 1.25 = 0.09375 (no 2x jump!).
  const FoliageWindResolved lightRain = resolve_foliage_wind_params(rbrDir, 0.15f, 3, true, 45.0f, 0.025f, 1.0f);
  CHECK(lightRain.numosCoupled);
  CHECK(std::fabs(lightRain.dir[0] - 0.70710678f) < 1e-4f && std::fabs(lightRain.dir[1]) < 1e-5f && std::fabs(lightRain.dir[2] - 0.70710678f) < 1e-4f);
  CHECK(std::fabs(lightRain.speed - 1.25f) < 1e-5f);
  CHECK(std::fabs(lightRain.strength - 0.075f * 1.25f) < 1e-5f);

  // Tiny RBR wind floored at 0.06 in HeavyRain (4): speedScale = 0.035/0.02 = 1.75 -> 0.06 * 1.75.
  const FoliageWindResolved rainFloor = resolve_foliage_wind_params(rbrDir, 0.02f, 4, true, 45.0f, 0.035f, 1.0f);
  CHECK(rainFloor.numosCoupled && std::fabs(rainFloor.speed - 1.75f) < 1e-5f && std::fabs(rainFloor.strength - 0.06f * 1.75f) < 1e-5f);

  // HeavySnow (7) speed clamp: 0.01/0.02 -> 1.15; 0.10/0.02 -> 2.25.
  const FoliageWindResolved snowLow = resolve_foliage_wind_params(rbrDir, 0.20f, 7, true, 90.0f, 0.01f, 2.0f);
  CHECK(snowLow.numosCoupled && std::fabs(snowLow.speed - 1.15f) < 1e-5f && std::fabs(snowLow.strength - 0.10f * 1.15f * 2.0f) < 1e-5f);
  const FoliageWindResolved snowHi = resolve_foliage_wind_params(rbrDir, 0.20f, 7, true, 0.0f, 0.10f, 1.0f);
  CHECK(snowHi.numosCoupled && std::fabs(snowHi.speed - 2.25f) < 1e-5f && std::fabs(snowHi.strength - 0.10f * 2.25f) < 1e-5f);

  // Flag mild rain coupling (50% of NUMOS boost) without variation: 1.75 -> 1.375, strength scaled by 1.375/1.75.
  float fStr = 0.10f * 1.75f, fSpd = 1.75f, fPh = 1.5707963f;
  apply_chunk_wind_modulation(true, true, 1.75f, 1.0f, false, 12345ull, fStr, fSpd, fPh);
  CHECK(std::fabs(fSpd - 1.375f) < 1e-5f && std::fabs(fStr - 0.10f * 1.375f) < 1e-5f);

  // Flag enthusiasm 0 freezes flags cleanly.
  float zeroStr = 0.10f, zeroSpd = 1.0f, zeroPh = 0.0f;
  apply_chunk_wind_modulation(true, false, 1.0f, 0.0f, true, 999ull, zeroStr, zeroSpd, zeroPh);
  CHECK(zeroStr == 0.0f);

  // Deterministic per-chunk variation stays within bounds and varies across chunks.
  float minFlagSpd = 10.0f, maxFlagSpd = 0.0f, minFolSpd = 10.0f, maxFolSpd = 0.0f;
  for (uint64_t seed = 1; seed <= 64; ++seed) {
    float s = 1.0f, sp = 1.0f, ph = 0.0f;
    apply_chunk_wind_modulation(true, false, 1.0f, 1.0f, true, seed * 0x10001ull, s, sp, ph);
    CHECK(sp >= 0.599f && sp <= 1.351f && s >= 0.699f && s <= 1.251f);
    if (sp < minFlagSpd) minFlagSpd = sp;
    if (sp > maxFlagSpd) maxFlagSpd = sp;

    float fs = 1.0f, fsp = 1.0f, fph = 0.0f;
    apply_chunk_wind_modulation(false, false, 1.0f, 1.0f, true, seed * 0x10001ull, fs, fsp, fph);
    CHECK(fsp >= 0.849f && fsp <= 1.151f && fs >= 0.849f && fs <= 1.151f);
    if (fsp < minFolSpd) minFolSpd = fsp;
    if (fsp > maxFolSpd) maxFolSpd = fsp;
  }
  CHECK(maxFlagSpd - minFlagSpd > 0.4f);
  CHECK(maxFolSpd - minFolSpd > 0.15f);
}

void test_gpu_skinning_weights_and_fallback() {
  using namespace rbr_skinning;

  // 1. Palette & modifier fallback rules (paletteCount = numBones + 1 <= 256).
  CHECK(is_skinning_palette_supported(1, false, 10));
  CHECK(is_skinning_palette_supported(255, false, 100));   // 255 + 1 = 256 OK
  CHECK(!is_skinning_palette_supported(256, false, 100));  // 256 + 1 = 257 -> fallback
  CHECK(!is_skinning_palette_supported(40, true, 100));    // stacked CHH_ModifierMorph -> fallback
  CHECK(!is_skinning_palette_supported(0, false, 100));
  CHECK(!is_skinning_palette_supported(10, false, 0));

  // 2. Top-4 truncation & renormalization (>4 influences, out-of-order weights).
  const float rawW6[6] = { 0.05f, 0.40f, 0.10f, 0.30f, 0.25f, 0.02f };
  const uint32_t rawI6[6] = { 1, 5, 2, 7, 9, 3 };
  float outW[4] = {};
  uint8_t outI[4] = {};
  const bool truncated = truncate_top4_and_renormalize(rawW6, rawI6, 6, 32, outW, outI);
  CHECK(truncated);
  // Top 4 should be (0.40@5, 0.30@7, 0.25@9, 0.10@2), sum = 1.05.
  CHECK(outI[0] == 5 && outI[1] == 7 && outI[2] == 9 && outI[3] == 2);
  const float sumTop4 = outW[0] + outW[1] + outW[2] + outW[3];
  CHECK(std::fabs(sumTop4 - 1.0f) < 1e-6f);
  CHECK(std::fabs(outW[0] - (0.40f / 1.05f)) < 1e-5f);

  // Zero-weight edge case: falls back cleanly to (1, 0, 0, 0) on bone 0 (Identity).
  const float zeroW[4] = { 0.0f, -1.0f, 0.0f, 0.0f };
  const uint32_t zeroI[4] = { 2, 3, 4, 5 };
  CHECK(!truncate_top4_and_renormalize(zeroW, zeroI, 4, 16, outW, outI));
  CHECK(std::fabs(outW[0] - 1.0f) < 1e-6f && outW[1] == 0.0f && outI[0] == 0);

  // 3. RBR VertexSkin4 packing: -0x40 sentinel in slot 0 -> Identity (0), and early-out on slot 2 ignores slot 3.
  const float rw1[4] = { 0.6f, 0.3f, 0.5f, 0.9f };
  const int32_t ro1[4] = { 0x00, 0x80, -0x40, 0x40 }; // bone 0 (->1), bone 2 (->3), stop, ignored
  pack_vertex_skin4(rw1, ro1, 16, outW, outI);
  CHECK(outI[0] == 1 && outI[1] == 3 && outI[2] == 0 && outI[3] == 0);
  CHECK(std::fabs(outW[0] - (0.6f / 0.9f)) < 1e-5f);
  CHECK(std::fabs(outW[1] - (0.3f / 0.9f)) < 1e-5f);
  CHECK(outW[2] == 0.0f && outW[3] == 0.0f);
  CHECK(std::fabs((outW[0] + outW[1] + outW[2] + outW[3]) - 1.0f) < 1e-6f);

  const float rw0[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
  const int32_t ro0[4] = { -0x40, -0x40, -0x40, -0x40 };
  pack_vertex_skin4(rw0, ro0, 16, outW, outI);
  CHECK(outI[0] == 0 && std::fabs(outW[0] - 1.0f) < 1e-6f);

  // 4. Deterministic rest-pose hash invariance.
  const float rest1[12] = { 0.0f, 1.0f, 2.0f, 0.0f, 1.0f, 0.0f,  1.0f, 2.0f, 3.0f, 0.0f, 0.0f, 1.0f };
  const float bw1[8]    = { 1.0f, 0.0f, 0.0f, 0.0f,  0.5f, 0.5f, 0.0f, 0.0f };
  const uint8_t bi1[8]  = { 1, 0, 0, 0,  1, 2, 0, 0 };
  const uint64_t hA = compute_rest_pose_skin_hash(rest1, bw1, bi1, 2, 16, fnv1a_64);
  const uint64_t hB = compute_rest_pose_skin_hash(rest1, bw1, bi1, 2, 16, fnv1a_64);
  float rest2[12];
  std::memcpy(rest2, rest1, sizeof(rest1));
  rest2[0] = 0.25f;
  const uint64_t hC = compute_rest_pose_skin_hash(rest2, bw1, bi1, 2, 16, fnv1a_64);
  CHECK(hA != 0 && hA == hB && hA != hC);
}

}  // namespace

extern "C" {
remixapi_ErrorCode REMIXAPI_CALL fake_init(const remixapi_InitializeLibraryInfo* info, remixapi_Interface* out) {
  if (info->version != REMIXAPI_VERSION_MAKE(1, 0, 0)) return REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION;
  *out = {};
  out->CreateLight = fake_CreateLight;
  out->DestroyLight = fake_DestroyLight;
  out->DrawLightInstance = fake_DrawLightInstance;
  out->CreateMesh = fake_CreateMesh;
  out->CreateMeshBatched = fake_CreateMeshBatched;
  out->SetupCamera = fake_SetupCamera;
  out->RequestVramCompaction = fake_RequestVramCompaction;
  out->RequestTextureVramFree = fake_RequestTextureVramFree;
  out->GetVramStats = fake_GetVramStats;
  out->CreateHostBuffer = fake_CreateHostBuffer;
  out->BufferWritten = fake_BufferWritten;
  return REMIXAPI_ERROR_CODE_SUCCESS;
}
remixapi_ErrorCode REMIXAPI_CALL fake_create_ret1(const remixapi_InstanceInfo*, uint64_t* h) { *h = 1; return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_create_ret(const remixapi_InstanceInfo*, uint32_t, uint64_t*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_update_ret1(uint64_t, const remixapi_InstanceInfo*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_update_ret(const remixapi_RetainedInstanceUpdate*, uint32_t) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_destroy_ret(const uint64_t*, uint32_t) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_draw_ret(const float*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_update_mat(remixapi_MaterialHandle, const remixapi_MaterialInfo*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
uint32_t REMIXAPI_CALL fake_mo_ver(void) { return 1; }
uint32_t REMIXAPI_CALL fake_at_ver(void) { return 1; }
remixapi_ErrorCode REMIXAPI_CALL fake_import_tex(void*, uint64_t, uint32_t, uint32_t, remixapi_TextureHandle*) { return REMIXAPI_ERROR_CODE_SUCCESS; }
}

int main() {
  test_deadband();
  test_camera_cut();
  test_write_watch();
  test_placement_matching();
  test_mesh_hash_and_sphere();
  test_remixplus_ext_bindings();
  test_surface_hint_priority();
  test_vb_change_gating();
  test_foliage_wind_fade();
  test_weather_wind_coupling();
  test_gpu_skinning_weights_and_fallback();
  if (g_fail) { std::printf("%d failure(s)\n", g_fail); return 1; }
  std::printf("apiworld_test: OK\n");
  return 0;
}
