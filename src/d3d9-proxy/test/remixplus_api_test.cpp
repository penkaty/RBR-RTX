// remixplus_api_test.cpp - remixplus_api.cpp against a fake Remix Plus runtime in this exe: the NVIDIA-layout table it
// fills, lights (stable hash = in-place update, renamed only after a destroy in the same frame, isDynamic), particle
// sType 25 -> 26, the opaque material's bigger struct.
// Build (x86 cl, from src\d3d9-proxy):
//   cl /nologo /EHsc /std:c++17 /DUNICODE /D_UNICODE test\remixplus_api_test.cpp remixplus_api.cpp /Fe:test\remixplus_api_test.exe /Fo:obj\
// Run: test\remixplus_api_test.exe
#define REMIX_ALLOW_X86
#include "../common.hpp"
#include "../third_party/remixplus/remix_c.h"
#include <cstddef>
#include <cstdio>
#include <cstring>

#pragma comment(linker, "/EXPORT:remixapi_InitializeLibrary=_fake_init@8")

namespace {

int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

remixapi_LightInfo g_light = {};
remixapi_LightInfoSphereEXT g_sphere = {};
remixapi_InstanceInfoParticleSystemEXT g_particle = {};
int g_particleSType = 0;
int g_seenSTypes[8] = {};
int g_seenCount = 0;
remixapi_MaterialInfoOpaqueEXT g_opaque = {};
int g_destroyed = 0;

uintptr_t g_nextHandle = 0x100;                        // the bridge client gives every create a new uid
remixapi_ErrorCode REMIXAPI_CALL fake_CreateLight(const remixapi_LightInfo* info, remixapi_LightHandle* out) {
  g_light = *info;
  if (info->pNext) g_sphere = *static_cast<const remixapi_LightInfoSphereEXT*>(info->pNext);
  *out = reinterpret_cast<remixapi_LightHandle>(g_nextHandle++);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}
remixapi_ErrorCode REMIXAPI_CALL fake_DestroyLight(remixapi_LightHandle) { ++g_destroyed; return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_DrawLightInstance(remixapi_LightHandle) { return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL fake_DrawInstance(const remixapi_InstanceInfo* info) {
  g_seenCount = 0;
  for (const auto* node = static_cast<const remixapi_InstanceInfoParticleSystemEXT*>(info->pNext);
       node && g_seenCount < 8;
       node = static_cast<const remixapi_InstanceInfoParticleSystemEXT*>(node->pNext)) {
    g_seenSTypes[g_seenCount++] = static_cast<int>(node->sType);
  }
  const auto* p = static_cast<const remixapi_InstanceInfoParticleSystemEXT*>(info->pNext);
  g_particleSType = p ? p->sType : 0;
  if (p && p->sType == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SYSTEM_EXT) g_particle = *p;
  return REMIXAPI_ERROR_CODE_SUCCESS;
}
remixapi_ErrorCode REMIXAPI_CALL fake_CreateMaterial(const remixapi_MaterialInfo* info, remixapi_MaterialHandle*) {
  if (info->pNext) g_opaque = *static_cast<const remixapi_MaterialInfoOpaqueEXT*>(info->pNext);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

}  // namespace

extern "C" remixapi_ErrorCode REMIXAPI_CALL fake_init(const remixapi_InitializeLibraryInfo* info, remixapi_Interface* out) {
  if (info->version != REMIXAPI_VERSION_MAKE(1, 0, 0)) return REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION;
  *out = {};
  out->CreateLight = fake_CreateLight;
  out->DestroyLight = fake_DestroyLight;
  out->DrawLightInstance = fake_DrawLightInstance;
  out->DrawInstance = fake_DrawInstance;
  out->CreateMaterial = fake_CreateMaterial;
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

int main() {
  void* table[22] = {};
  CHECK(rbrrtx_remixplus_init(GetModuleHandleW(nullptr), table, sizeof(table)) == 0);
  CHECK(table[7] != nullptr && table[8] != nullptr);   // NVIDIA slots 7, 8, 9 (create and destroy go through the adapter)
  CHECK(table[9] == reinterpret_cast<void*>(&fake_DrawLightInstance));
  CHECK(table[5] == nullptr);                                                               // SetupCamera: none

  // NVIDIA LightInfo (no isDynamic / ignoreViewModel) followed by stack garbage.
  struct { remixapi_StructType sType; void* pNext; uint64_t hash; remixapi_Float3D radiance; uint32_t garbage[2]; } nv = {};
  remixapi_LightInfoSphereEXT sphere = {};
  sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
  sphere.radius = 0.05f;
  nv.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  nv.pNext = &sphere;
  nv.hash = 0x524252'53554E00ULL;
  nv.radiance = { 1.0f, 2.0f, 3.0f };
  nv.garbage[0] = nv.garbage[1] = 0xCCCCCCCC;
  auto createLight = reinterpret_cast<PFN_remixapi_CreateLight>(table[7]);
  remixapi_LightHandle h = nullptr;
  CHECK(createLight(reinterpret_cast<const remixapi_LightInfo*>(&nv), &h) == REMIXAPI_ERROR_CODE_SUCCESS);
  CHECK(g_light.isDynamic == 1 && g_light.ignoreViewModel == 0);
  CHECK(g_light.radiance.z == 3.0f && g_sphere.radius == 0.05f);
  CHECK(g_light.hash == nv.hash);                      // the caller's hash passes unchanged
  createLight(reinterpret_cast<const remixapi_LightInfo*>(&nv), &h);
  CHECK(g_light.hash == nv.hash);                      // moved: the same hash again = an in-place update

  // Destroyed and created again in one frame: Remix Plus would drop the create, so it gets another hash, and the
  // caller's next create (in place) keeps that one. After a Present the caller's own hash is free again.
  auto destroyLight = reinterpret_cast<PFN_remixapi_DestroyLight>(table[8]);
  CHECK(destroyLight(h) == REMIXAPI_ERROR_CODE_SUCCESS && g_destroyed == 1);
  createLight(reinterpret_cast<const remixapi_LightInfo*>(&nv), &h);
  const uint64_t renamed = g_light.hash;
  CHECK(renamed != nv.hash && renamed != 0 && rbrrtx_remixplus_renames() == 1);
  createLight(reinterpret_cast<const remixapi_LightInfo*>(&nv), &h);
  CHECK(g_light.hash == renamed);
  rbrrtx_remixplus_frame();
  destroyLight(h);
  rbrrtx_remixplus_frame();
  createLight(reinterpret_cast<const remixapi_LightInfo*>(&nv), &h);
  CHECK(g_light.hash == nv.hash && rbrrtx_remixplus_renames() == 1);

  // Particle system: NVIDIA sType 25 -> Remix Plus 26 (TEXTURE_INFO took 25).
  remixapi_InstanceInfoParticleSystemEXT ps = {};
  ps.sType = static_cast<remixapi_StructType>(25);
  ps.maxNumParticles = 77;
  remixapi_InstanceInfo inst = {};
  inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  inst.pNext = &ps;
  CHECK(reinterpret_cast<PFN_remixapi_DrawInstance>(table[6])(&inst) == REMIXAPI_ERROR_CODE_SUCCESS);
  CHECK(g_particleSType == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SYSTEM_EXT && g_particleSType == 26);
  CHECK(g_particle.maxNumParticles == 77);
  CHECK(ps.sType == 25);                               // the caller's struct is not changed

  // Opaque material: NVIDIA's shorter struct, the bytes after it are garbage; Remix Plus must see zeros there.
  remixapi_MaterialInfoOpaqueEXT big;
  std::memset(&big, 0xCC, sizeof(big));
  std::memset(&big, 0, offsetof(remixapi_MaterialInfoOpaqueEXT, enableDlssControlMask));
  big.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  big.pNext = nullptr;
  big.roughnessConstant = 0.5f;
  remixapi_MaterialInfo mat = {};
  mat.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  mat.pNext = &big;
  remixapi_MaterialHandle mh = nullptr;
  CHECK(reinterpret_cast<PFN_remixapi_CreateMaterial>(table[1])(&mat, &mh) == REMIXAPI_ERROR_CODE_SUCCESS);
  CHECK(g_opaque.roughnessConstant == 0.5f && g_opaque.enableDlssControlMask == 0 && g_opaque.dlssControlMaskIntensity == 0.0f);
  CHECK(rbrrtx_remixplus_converted() == 2);            // the particle chain and the material chain

  // Unknown future pNext struct + kNvGpuInstancing (26) in a chain must pass through without dropping the tail
  // and without mutating caller pNext pointers after DrawInstance returns.
  {
    struct DummyExt { remixapi_StructType sType; void* pNext; uint32_t payload; };
    remixapi_InstanceInfoParticleSystemEXT tail = {};
    tail.sType = static_cast<remixapi_StructType>(25);  // kNvParticleSystem
    tail.maxNumParticles = 55;
    DummyExt midUnknown = { static_cast<remixapi_StructType>(0x7F001234), &tail, 42u };
    remixapi_InstanceInfoGpuInstancingEXT headGpuInst = {};
    headGpuInst.sType = static_cast<remixapi_StructType>(26);  // kNvGpuInstancing
    headGpuInst.pNext = &midUnknown;
    remixapi_InstanceInfo inst2 = {};
    inst2.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    inst2.pNext = &headGpuInst;
    g_particleSType = 0;
    CHECK(reinterpret_cast<PFN_remixapi_DrawInstance>(table[6])(&inst2) == REMIXAPI_ERROR_CODE_SUCCESS);
    CHECK(g_seenCount == 3);
    CHECK(g_seenSTypes[0] == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_GPU_INSTANCING_EXT);
    CHECK(g_seenSTypes[1] == 0x7F001234);
    CHECK(g_seenSTypes[2] == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SYSTEM_EXT);
    CHECK(headGpuInst.sType == 26 && tail.sType == 25);
    CHECK(headGpuInst.pNext == &midUnknown && midUnknown.pNext == &tail && tail.pNext == nullptr);
    CHECK(rbrrtx_remixplus_converted() >= 3);
  }
  std::printf(g_fail ? "%d check(s) failed\n" : "remixplus_api: all checks passed\n", g_fail);
  return g_fail ? 1 : 0;
}
