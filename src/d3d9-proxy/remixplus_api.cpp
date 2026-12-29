// remixplus_api.cpp - Remix Plus (API 1.19.0, v-next 1.5+) adapter behind NVIDIA's 0.6.4 table layout.
//
// Exposes all v-next 1.5+ zero-copy D3D9 buffer/texture/instance slots + UpdateMaterial on RbrApiExt.
// Fixes the v0.4.1 convert_chain()/nv_size() bug where kNvGpuInstancing (26) / kNvCameraMedium (27) /
// unlisted extension structs returned size 0 and dropped the entire pNext chain.
#define REMIX_ALLOW_X86
#include "common.hpp"
#include "third_party/remixplus/remix_c.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace {

// NVIDIA 0.6.4 layout of remixapi_Interface (third_party/remix_c.h): 22 function pointers, in this order.
struct NvTable {
  void *Shutdown, *CreateMaterial, *DestroyMaterial, *CreateMesh, *DestroyMesh, *SetupCamera, *DrawInstance,
       *CreateLight, *DestroyLight, *DrawLightInstance, *SetConfigVariable, *dxvk_CreateD3D9, *dxvk_RegisterD3D9Device,
       *dxvk_GetExternalSwapchain, *dxvk_GetVkImage, *dxvk_CopyRenderingOutput, *dxvk_SetDefaultOutput,
       *pick_RequestObjectPicking, *pick_HighlightObjects, *Startup, *Present, *SetCameraMediumMaterial;
};
static_assert(sizeof(NvTable) == 22 * sizeof(void*), "NVIDIA remixapi_Interface has 22 slots");

struct NvLightInfo {
  remixapi_StructType sType;
  void* pNext;
  uint64_t hash;
  remixapi_Float3D radiance;
};

// NVIDIA sType numbers that Remix Plus shifted (+1 from 25 upward).
constexpr int kNvParticleSystem = 25, kNvGpuInstancing = 26, kNvCameraMedium = 27;

remixapi_Interface g_rp = {};
RbrApiExt g_ext = {};
uint32_t g_renames = 0;
unsigned g_converted = 0;
std::unordered_map<uint64_t, uint64_t> g_liveHash;
std::unordered_map<uintptr_t, uint64_t> g_handleHash;
std::unordered_map<uint64_t, uintptr_t> g_callerHandle;
std::unordered_set<uint64_t> g_destroyedThisFrame;

bool in_module(const void* p, HMODULE module) {
  HMODULE m = nullptr;
  return p && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 static_cast<LPCWSTR>(p), &m) && m == module;
}

size_t nv_size(int sType) {
  switch (sType) {
    case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT: return sizeof(remixapi_MaterialInfoTranslucentEXT);
    case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT: return offsetof(remixapi_MaterialInfoOpaqueEXT, enableDlssControlMask);
    case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_SUBSURFACE_EXT: return sizeof(remixapi_MaterialInfoOpaqueSubsurfaceEXT);
    case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_ALBEDO_TINT_EXT: return sizeof(remixapi_MaterialInfoOpaqueAlbedoTintEXT);
    case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT: return sizeof(remixapi_LightInfoDistantEXT);
    case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT: return sizeof(remixapi_LightInfoSphereEXT);
    case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_RECT_EXT: return sizeof(remixapi_LightInfoRectEXT);
    case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISK_EXT: return sizeof(remixapi_LightInfoDiskEXT);
    case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_CYLINDER_EXT: return sizeof(remixapi_LightInfoCylinderEXT);
    case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DOME_EXT: return sizeof(remixapi_LightInfoDomeEXT);
    case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT: return sizeof(remixapi_InstanceInfoBlendEXT);
    case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_OBJECT_PICKING_EXT: return sizeof(remixapi_InstanceInfoObjectPickingEXT);
    case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT: return sizeof(remixapi_InstanceInfoMaterialOverrideEXT);
    case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_TRANSFORMS_EXT: return sizeof(remixapi_InstanceInfoBoneTransformsEXT);
    case REMIXAPI_STRUCT_TYPE_MESH_INFO_REFRESH_GEOMETRY_EXT: return sizeof(remixapi_MeshInfoRefreshGeometryEXT);
    case REMIXAPI_STRUCT_TYPE_CAMERA_INFO_FRAME_EVENTS_EXT: return sizeof(remixapi_CameraInfoFrameEventsEXT);
    case REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT: return sizeof(remixapi_AssetKeyEXT);
    case kNvParticleSystem: return sizeof(remixapi_InstanceInfoParticleSystemEXT);
    case kNvGpuInstancing: return sizeof(remixapi_InstanceInfoGpuInstancingEXT);
    case kNvCameraMedium: return sizeof(remixapi_CameraMediumInfo);
    default: return 0;
  }
}

bool needs_copy(int sType) {
  return sType == REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT || sType == kNvParticleSystem ||
         sType == kNvGpuInstancing || sType == kNvCameraMedium;
}

struct Chain {
  alignas(8) unsigned char buf[12][256];
  struct Saved { void** slot; void* orig; };
  Saved saved[12];
  int savedCount = 0;
  void* head = nullptr;
  ~Chain() {
    for (int i = savedCount - 1; i >= 0; --i) {
      if (*saved[i].slot != saved[i].orig) *saved[i].slot = saved[i].orig;
    }
  }
};

// Rebuilds a pNext chain in Remix Plus layout without ever dropping nodes or mutating caller pNext after return.
void* convert_chain(void* nvHead, Chain& c) {
  int last = -1, n = 0;
  for (auto* p = static_cast<const remixapi_MaterialInfoOpaqueEXT*>(nvHead); p && n < 12;
       p = static_cast<const remixapi_MaterialInfoOpaqueEXT*>(p->pNext), ++n) {
    if (needs_copy(p->sType)) last = n;
  }
  if (last < 0) return nvHead;
  ++g_converted;
  void** link = &c.head;
  void* src = nvHead;
  int outIdx = 0;
  for (int i = 0; i <= last && src && outIdx < 12; ++i) {
    const int sType = *static_cast<const int*>(src);
    const size_t size = nv_size(sType);
    void* const nextSrc = static_cast<const remixapi_MaterialInfoOpaqueEXT*>(src)->pNext;
    if (!size || size > sizeof(c.buf[0])) {
      // Unknown or oversized struct: keep it linked as-is and restore caller's pNext when Chain leaves scope.
      *link = src;
      void** nextSlot = &static_cast<remixapi_MaterialInfoOpaqueEXT*>(src)->pNext;
      if (c.savedCount < 12) c.saved[c.savedCount++] = { nextSlot, nextSrc };
      link = nextSlot;
      src = nextSrc;
      continue;
    }
    void* dst = c.buf[outIdx++];
    std::memset(dst, 0, sizeof(c.buf[0]));
    std::memcpy(dst, src, size);
    int* t = static_cast<int*>(dst);
    if (sType == kNvParticleSystem) *t = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SYSTEM_EXT;
    else if (sType == kNvGpuInstancing) *t = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_GPU_INSTANCING_EXT;
    else if (sType == kNvCameraMedium) *t = REMIXAPI_STRUCT_TYPE_CAMERA_MEDIUM_INFO;
    *link = dst;
    link = &static_cast<remixapi_MaterialInfoOpaqueEXT*>(dst)->pNext;
    src = nextSrc;
  }
  *link = src;
  return c.head;
}

remixapi_ErrorCode REMIXAPI_CALL rp_CreateMaterial(const remixapi_MaterialInfo* info, remixapi_MaterialHandle* out) {
  if (!info) return g_rp.CreateMaterial(info, out);
  remixapi_MaterialInfo m = *info;
  Chain c;
  m.pNext = convert_chain(info->pNext, c);
  return g_rp.CreateMaterial(&m, out);
}

remixapi_ErrorCode REMIXAPI_CALL rp_DrawInstance(const remixapi_InstanceInfo* info) {
  if (!info) return g_rp.DrawInstance(info);
  remixapi_InstanceInfo inst = *info;
  Chain c;
  inst.pNext = convert_chain(info->pNext, c);
  return g_rp.DrawInstance(&inst);
}

remixapi_ErrorCode REMIXAPI_CALL rp_CreateLight(const remixapi_LightInfo* info, remixapi_LightHandle* out) {
  if (!info) return g_rp.CreateLight(info, out);
  const NvLightInfo* nv = reinterpret_cast<const NvLightInfo*>(info);
  remixapi_LightInfo l = {};
  l.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  Chain c;
  l.pNext = convert_chain(nv->pNext, c);
  const uint64_t caller = nv->hash;
  const auto live = g_liveHash.find(caller);
  uint64_t h = live != g_liveHash.end() ? live->second : caller;
  while (!h || g_destroyedThisFrame.count(h)) h = caller ^ (static_cast<uint64_t>(++g_renames) * 0x9E3779B97F4A7C15ULL);
  l.hash = h;
  l.radiance = nv->radiance;
  l.ignoreViewModel = 0;
  const auto prev = g_callerHandle.find(caller);
  if (prev != g_callerHandle.end() && g_rp.UpdateLightDefinition) {
    const remixapi_LightHandle hPrev = reinterpret_cast<remixapi_LightHandle>(prev->second);
    if (g_rp.UpdateLightDefinition(hPrev, &l) == REMIXAPI_ERROR_CODE_SUCCESS) {
      if (out) *out = hPrev;
      return REMIXAPI_ERROR_CODE_SUCCESS;
    }
  }
  const remixapi_ErrorCode err = g_rp.CreateLight(&l, out);
  if (err != REMIXAPI_ERROR_CODE_SUCCESS || !out) return err;
  g_liveHash[caller] = h;
  if (prev != g_callerHandle.end()) g_handleHash.erase(prev->second);
  g_callerHandle[caller] = reinterpret_cast<uintptr_t>(*out);
  g_handleHash[reinterpret_cast<uintptr_t>(*out)] = caller;
  return err;
}

remixapi_ErrorCode REMIXAPI_CALL rp_DestroyLight(remixapi_LightHandle handle) {
  const auto it = g_handleHash.find(reinterpret_cast<uintptr_t>(handle));
  if (it != g_handleHash.end()) {
    const uint64_t caller = it->second;
    const auto live = g_liveHash.find(caller);
    if (live != g_liveHash.end()) { g_destroyedThisFrame.insert(live->second); g_liveHash.erase(live); }
    g_callerHandle.erase(caller);
    g_handleHash.erase(it);
  }
  return g_rp.DestroyLight(handle);
}

}  // namespace

int rbrrtx_remixplus_init(HMODULE backend, void* nvTable, size_t size) {
  if (size != sizeof(NvTable)) return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  auto init = reinterpret_cast<PFN_remixapi_InitializeLibrary>(GetProcAddress(backend, "remixapi_InitializeLibrary"));
  if (!init) return REMIXAPI_ERROR_CODE_GET_PROC_ADDRESS_FAILURE;
  remixapi_InitializeLibraryInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
  info.version = REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR, REMIXAPI_VERSION_PATCH);
  g_rp = {};
  remixapi_ErrorCode err = init(&info, &g_rp);
  if (err == REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION) {
    // Try 1.5.0 (first bridge v-next version), then baseline 1.0.0.
    info.version = REMIXAPI_VERSION_MAKE(1, 5, 0);
    err = init(&info, &g_rp);
    if (err == REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION) {
      info.version = REMIXAPI_VERSION_BASELINE;
      err = init(&info, &g_rp);
    }
  }
  if (err != REMIXAPI_ERROR_CODE_SUCCESS) return err;

  g_ext = {};
  g_ext.createRetainedOne = GetProcAddress(backend, "remixapi_CreateRetainedInstance");
  g_ext.createRetained = GetProcAddress(backend, "remixapi_CreateRetainedInstances");
  g_ext.updateRetainedOne = GetProcAddress(backend, "remixapi_UpdateRetainedInstance");
  g_ext.updateRetained = GetProcAddress(backend, "remixapi_UpdateRetainedInstances");
  g_ext.destroyRetained = GetProcAddress(backend, "remixapi_DestroyRetainedInstances");
  g_ext.drawRetained = GetProcAddress(backend, "remixapi_DrawRetainedInstances");
  g_ext.importD3D9Texture = GetProcAddress(backend, "remixapi_ImportD3D9Texture");
  g_ext.updateMaterial = GetProcAddress(backend, "remixapi_UpdateMaterial");
  g_ext.getInstanceMaterialOverrideVersion = GetProcAddress(backend, "remixapi_GetInstanceMaterialOverrideVersion");
  g_ext.getMaterialAlbedoTintVersion = GetProcAddress(backend, "remixapi_GetMaterialAlbedoTintVersion");

  // v-next 1.5+ interface slots (zero-copy D3D9 buffers/textures + DescribeInstances + flat struct probing)
  g_ext.importD3D9TextureVNext = reinterpret_cast<void*>(g_rp.ImportD3D9TextureVNext);
  g_ext.importD3D9Buffer = reinterpret_cast<void*>(g_rp.ImportD3D9Buffer);
  g_ext.releaseBuffer = reinterpret_cast<void*>(g_rp.ReleaseBuffer);
  g_ext.createHostBuffer = reinterpret_cast<void*>(g_rp.CreateHostBuffer);
  g_ext.bufferWritten = reinterpret_cast<void*>(g_rp.BufferWritten);
  g_ext.createMeshFromBuffers = reinterpret_cast<void*>(g_rp.CreateMeshFromBuffers);
  g_ext.updateMeshFromBuffers = reinterpret_cast<void*>(g_rp.UpdateMeshFromBuffers);
  g_ext.setSceneConventions = reinterpret_cast<void*>(g_rp.SetSceneConventions);
  g_ext.describeInstances = reinterpret_cast<void*>(g_rp.DescribeInstances);
  g_ext.updateInstances = reinterpret_cast<void*>(g_rp.UpdateInstances);
  g_ext.destroyInstances = reinterpret_cast<void*>(g_rp.DestroyInstances);
  g_ext.queryStructSupport = reinterpret_cast<void*>(g_rp.QueryStructSupport);
  g_ext.takeIgnoredStructs = reinterpret_cast<void*>(g_rp.TakeIgnoredStructs);
  g_ext.queryFormatSupport = reinterpret_cast<void*>(g_rp.QueryFormatSupport);

  g_ext.createMesh = reinterpret_cast<void*>(g_rp.CreateMesh);
  g_ext.createMeshBatched = reinterpret_cast<void*>(g_rp.CreateMeshBatched);
  g_ext.setupCamera = reinterpret_cast<void*>(g_rp.SetupCamera);
  g_ext.createMaterial = reinterpret_cast<void*>(g_rp.CreateMaterial);
  g_ext.drawInstance = reinterpret_cast<void*>(g_rp.DrawInstance);
  g_ext.destroyMesh = reinterpret_cast<void*>(g_rp.DestroyMesh);
  g_ext.destroyMaterial = reinterpret_cast<void*>(g_rp.DestroyMaterial);
  g_ext.destroyTexture = reinterpret_cast<void*>(g_rp.DestroyTexture);
  g_ext.setGameValue = reinterpret_cast<void*>(g_rp.SetGameValue);
  g_ext.getGameValue = reinterpret_cast<void*>(g_rp.GetGameValue);
  g_ext.setConfigVariable = reinterpret_cast<void*>(g_rp.SetConfigVariable);
  g_ext.requestVramCompaction = reinterpret_cast<void*>(g_rp.RequestVramCompaction);
  g_ext.requestTextureVramFree = reinterpret_cast<void*>(g_rp.RequestTextureVramFree);
  g_ext.getVramStats = reinterpret_cast<void*>(g_rp.GetVramStats);
  g_ext.version = info.version;

  if (!in_module(reinterpret_cast<const void*>(g_rp.CreateLight), backend) ||
      !in_module(reinterpret_cast<const void*>(g_rp.DestroyLight), backend) ||
      !in_module(reinterpret_cast<const void*>(g_rp.DrawLightInstance), backend))
    return REMIXAPI_ERROR_CODE_GET_PROC_ADDRESS_FAILURE;

  NvTable t = {};
  t.Shutdown = reinterpret_cast<void*>(g_rp.Shutdown);
  t.CreateMaterial = g_rp.CreateMaterial ? reinterpret_cast<void*>(&rp_CreateMaterial) : nullptr;
  t.DestroyMaterial = reinterpret_cast<void*>(g_rp.DestroyMaterial);
  t.CreateMesh = reinterpret_cast<void*>(g_rp.CreateMesh);
  t.DestroyMesh = reinterpret_cast<void*>(g_rp.DestroyMesh);
  t.DrawInstance = g_rp.DrawInstance ? reinterpret_cast<void*>(&rp_DrawInstance) : nullptr;
  t.CreateLight = reinterpret_cast<void*>(&rp_CreateLight);
  t.DestroyLight = reinterpret_cast<void*>(&rp_DestroyLight);
  t.DrawLightInstance = reinterpret_cast<void*>(g_rp.DrawLightInstance);
  t.SetConfigVariable = reinterpret_cast<void*>(g_rp.SetConfigVariable);
  std::memcpy(nvTable, &t, sizeof(t));
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

const RbrApiExt* rbrrtx_api_ext() { return g_ext.version ? &g_ext : nullptr; }
unsigned rbrrtx_remixplus_converted() { return g_converted; }
void rbrrtx_remixplus_frame() { g_destroyedThisFrame.clear(); }
unsigned rbrrtx_remixplus_renames() { return g_renames; }
