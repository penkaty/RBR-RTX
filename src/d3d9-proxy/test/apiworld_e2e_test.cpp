// apiworld_e2e_test.cpp - end-to-end harness linking directly against apiworld.cpp with fake D3D9 COM objects and
// fake Remix Plus API callbacks. Verifies mesh dedup, AssetKeyEXT, glass split single-mesh sharing, UpdateMaterial,
// MaterialOverrideEXT, stationary deadband, hybrid VB::Lock refresh vs auto-demote, same-frame dynamic hide,
// zero-lag flush order, strict reset destruction order + VRAM compaction, and SetupCamera CAMERA_CUT.
#define CINTERFACE
#define REMIX_ALLOW_X86
#include "../common.hpp"
#include <d3d9.h>
#include "../third_party/remixplus/remix_c.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Stubs required by apiworld.cpp
void rbrrtx_log_to(const wchar_t*, const wchar_t*, ...) {}
void rbrrtx_config_path(const wchar_t*, const wchar_t*, wchar_t* out, size_t size) { if (out && size) out[0] = 0; }
bool rbrrtx_remix_set(const char*, const char*) { return true; }
bool rbrrtx_rbrhud_gauge_rt_dirty(void*, unsigned*) { return false; }
void rbrrtx_rbrhud_mark_gauge_rt_imported(void*, unsigned) {}
static RbrHudPbrSlots g_mockPbr = {};
static float g_mockVcol = 1.0f;
bool rbrrtx_rbrhud_pbr_slots(RbrHudPbrSlots* out) {
  if (!out) return false;
  if (!g_mockPbr.hasNormal0 && !g_mockPbr.carMatMap && !g_mockPbr.carNormal && !g_mockPbr.carEmissive) return false;
  *out = g_mockPbr;
  return true;
}
float rbrrtx_rbrhud_vcol_strength() { return g_mockVcol; }
int rbrrtx_headlights_on() { return 0; }
bool rbrrtx_stage_info(RbrStageInfo*) { return false; }
float rbrrtx_sun_shown_elevation() { return 30.0f; }
RbrMatHint rbrrtx_surfmap_mat_hint(unsigned long long) { return RBR_MAT_DEFAULT; }
unsigned rbrrtx_surfmap_generation() { return 0; }
float rbrrtx_car_dash_backlight() { return 1.15f; }
float rbrrtx_car_dash_displays() { return 1.15f; }
void rbrrtx_skinning_init() {}
void rbrrtx_skinning_forget_vb(const void*) {}
void rbrrtx_skinning_reset() {}
bool rbrrtx_skinning_lookup(const void*, RbrSkinnedVbSnapshot*) { return false; }
bool rbrrtx_skinning_hook_installed() { return false; }
uint32_t rbrrtx_skinning_max_bones_seen() { return 0; }
uint32_t rbrrtx_skinning_cached_vb_count() { return 0; }
unsigned long long rbrrtx_xxh3(const void* data, size_t size) {
  uint64_t h = 14695981039346656037ull;
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) { h ^= p[i]; h *= 1099511628211ull; }
  return h;
}

namespace {

int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

std::unordered_map<const void*, uint64_t> g_texHashes;
unsigned g_watchCalls = 0;

}  // namespace

unsigned long long rbrrtx_texture_hash(void* bt) {
  auto it = g_texHashes.find(bt);
  return it != g_texHashes.end() ? it->second : 0ull;
}
void rbrrtx_watch_buffer_writes(void*, void*) { ++g_watchCalls; }

namespace {

// ---- Fake D3D9 COM objects (CINTERFACE) ----
struct FakeTex {
  IDirect3DTexture9Vtbl* lpVtbl;
};
ULONG STDMETHODCALLTYPE tex_AddRef(IDirect3DTexture9*) { return 1; }
ULONG STDMETHODCALLTYPE tex_Release(IDirect3DTexture9*) { return 1; }
D3DRESOURCETYPE STDMETHODCALLTYPE tex_GetType(IDirect3DTexture9*) { return D3DRTYPE_TEXTURE; }
IDirect3DTexture9Vtbl g_texVtbl = {};

struct FakeDecl {
  IDirect3DVertexDeclaration9Vtbl* lpVtbl;
  std::vector<D3DVERTEXELEMENT9> elems;
};
ULONG STDMETHODCALLTYPE decl_AddRef(IDirect3DVertexDeclaration9*) { return 1; }
ULONG STDMETHODCALLTYPE decl_Release(IDirect3DVertexDeclaration9*) { return 1; }
HRESULT STDMETHODCALLTYPE decl_GetDecl(IDirect3DVertexDeclaration9* self, D3DVERTEXELEMENT9* out, UINT* count) {
  auto* d = reinterpret_cast<FakeDecl*>(self);
  if (!out || !count || *count < d->elems.size()) return E_FAIL;
  std::memcpy(out, d->elems.data(), d->elems.size() * sizeof(D3DVERTEXELEMENT9));
  *count = static_cast<UINT>(d->elems.size());
  return S_OK;
}
IDirect3DVertexDeclaration9Vtbl g_declVtbl = {};

struct FakeVB {
  IDirect3DVertexBuffer9Vtbl* lpVtbl;
  std::vector<uint8_t> data;
};
ULONG STDMETHODCALLTYPE vb_AddRef(IDirect3DVertexBuffer9*) { return 1; }
ULONG STDMETHODCALLTYPE vb_Release(IDirect3DVertexBuffer9*) { return 1; }
HRESULT STDMETHODCALLTYPE vb_GetDesc(IDirect3DVertexBuffer9* self, D3DVERTEXBUFFER_DESC* d) {
  auto* b = reinterpret_cast<FakeVB*>(self);
  *d = {};
  d->Size = static_cast<UINT>(b->data.size());
  d->Pool = D3DPOOL_MANAGED;
  return S_OK;
}
HRESULT STDMETHODCALLTYPE vb_Lock(IDirect3DVertexBuffer9* self, UINT off, UINT, void** p, DWORD) {
  auto* b = reinterpret_cast<FakeVB*>(self);
  *p = b->data.data() + off;
  return S_OK;
}
HRESULT STDMETHODCALLTYPE vb_Unlock(IDirect3DVertexBuffer9*) { return S_OK; }
IDirect3DVertexBuffer9Vtbl g_vbVtbl = {};

struct FakeIB {
  IDirect3DIndexBuffer9Vtbl* lpVtbl;
  std::vector<uint16_t> data;
};
ULONG STDMETHODCALLTYPE ib_AddRef(IDirect3DIndexBuffer9*) { return 1; }
ULONG STDMETHODCALLTYPE ib_Release(IDirect3DIndexBuffer9*) { return 1; }
HRESULT STDMETHODCALLTYPE ib_GetDesc(IDirect3DIndexBuffer9* self, D3DINDEXBUFFER_DESC* d) {
  auto* b = reinterpret_cast<FakeIB*>(self);
  *d = {};
  d->Size = static_cast<UINT>(b->data.size() * 2);
  d->Format = D3DFMT_INDEX16;
  d->Pool = D3DPOOL_MANAGED;
  return S_OK;
}
HRESULT STDMETHODCALLTYPE ib_Lock(IDirect3DIndexBuffer9* self, UINT off, UINT, void** p, DWORD) {
  auto* b = reinterpret_cast<FakeIB*>(self);
  *p = reinterpret_cast<uint8_t*>(b->data.data()) + off;
  return S_OK;
}
HRESULT STDMETHODCALLTYPE ib_Unlock(IDirect3DIndexBuffer9*) { return S_OK; }
IDirect3DIndexBuffer9Vtbl g_ibVtbl = {};

struct FakeDev {
  IDirect3DDevice9Vtbl* lpVtbl;
  DWORD rs[256] = {};
  DWORD samp[8][16] = {};
  IDirect3DVertexBuffer9* stream[4] = {};
  UINT streamOff[4] = {}, streamStride[4] = {};
  IDirect3DIndexBuffer9* ib = nullptr;
  IDirect3DVertexDeclaration9* decl = nullptr;
  IDirect3DBaseTexture9* tex[8] = {};
};
HRESULT STDMETHODCALLTYPE dev_GetRS(IDirect3DDevice9* self, D3DRENDERSTATETYPE s, DWORD* v) {
  *v = reinterpret_cast<FakeDev*>(self)->rs[s];
  return S_OK;
}
HRESULT STDMETHODCALLTYPE dev_GetSamp(IDirect3DDevice9* self, DWORD st, D3DSAMPLERSTATETYPE t, DWORD* v) {
  *v = reinterpret_cast<FakeDev*>(self)->samp[st][t];
  return S_OK;
}
HRESULT STDMETHODCALLTYPE dev_GetStream(IDirect3DDevice9* self, UINT st, IDirect3DVertexBuffer9** vb, UINT* off, UINT* str) {
  auto* d = reinterpret_cast<FakeDev*>(self);
  *vb = d->stream[st];
  *off = d->streamOff[st];
  *str = d->streamStride[st];
  return S_OK;
}
HRESULT STDMETHODCALLTYPE dev_GetIB(IDirect3DDevice9* self, IDirect3DIndexBuffer9** ib) {
  *ib = reinterpret_cast<FakeDev*>(self)->ib;
  return S_OK;
}
HRESULT STDMETHODCALLTYPE dev_GetDecl(IDirect3DDevice9* self, IDirect3DVertexDeclaration9** decl) {
  *decl = reinterpret_cast<FakeDev*>(self)->decl;
  return S_OK;
}
HRESULT STDMETHODCALLTYPE dev_GetTex(IDirect3DDevice9* self, DWORD st, IDirect3DBaseTexture9** t) {
  *t = reinterpret_cast<FakeDev*>(self)->tex[st];
  return S_OK;
}
IDirect3DDevice9Vtbl g_devVtbl = {};

// ---- Fake Remix Plus API tracking ----
struct ApiRec {
  unsigned meshCreates = 0, meshBatchedCreates = 0, meshRefreshes = 0, meshDestroys = 0;
  unsigned matCreates = 0, matUpdates = 0, matDestroys = 0;
  unsigned texImports = 0, texDestroys = 0;
  unsigned instCreates = 0, instDescUpdates = 0, instBatchUpdates = 0, instDestroys = 0, replays = 0;
  unsigned transformUpdates = 0, visShows = 0, visHides = 0;
  unsigned camSetups = 0, camCuts = 0;
  unsigned vramCompacts = 0, texVramFrees = 0;
  unsigned meshAssetKeys = 0, matAssetKeys = 0, pickExts = 0, matOverrideExts = 0;
  bool destroyedMeshBeforeInst = false;
  uint64_t lastRefreshMeshHash = 0;
  float lastUpdatedEmissive = -1.0f;
  std::unordered_set<uint64_t> liveInsts;
  std::unordered_map<uint64_t, uintptr_t> meshHandleByHash;
  std::unordered_set<uintptr_t> liveMeshes;
  uintptr_t nextMesh = 0x1000, nextMat = 0x2000, nextTex = 0x3000;
  uint64_t nextInst = 1;
} g_rec;

const void* find_ext(const void* pNext, remixapi_StructType sType) {
  while (pNext) {
    struct Hdr { remixapi_StructType sType; const void* pNext; };
    const auto* h = static_cast<const Hdr*>(pNext);
    if (h->sType == sType) return pNext;
    pNext = h->pNext;
  }
  return nullptr;
}

remixapi_ErrorCode REMIXAPI_CALL api_CreateMesh(const remixapi_MeshInfo* info, remixapi_MeshHandle* out) {
  const bool refresh = find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_MESH_INFO_REFRESH_GEOMETRY_EXT) != nullptr;
  if (find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT)) ++g_rec.meshAssetKeys;
  if (refresh) {
    ++g_rec.meshRefreshes;
    g_rec.lastRefreshMeshHash = info->hash;
    auto it = g_rec.meshHandleByHash.find(info->hash);
    if (it == g_rec.meshHandleByHash.end()) return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    *out = reinterpret_cast<remixapi_MeshHandle>(it->second);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }
  ++g_rec.meshCreates;
  const uintptr_t h = g_rec.nextMesh++;
  g_rec.meshHandleByHash[info->hash] = h;
  g_rec.liveMeshes.insert(h);
  *out = reinterpret_cast<remixapi_MeshHandle>(h);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_CreateMeshBatched(const remixapi_MeshInfo* info, remixapi_MeshHandle* out) {
  // Must NOT be called with MeshInfoRefreshGeometryEXT!
  CHECK(find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_MESH_INFO_REFRESH_GEOMETRY_EXT) == nullptr);
  ++g_rec.meshBatchedCreates;
  if (find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT)) ++g_rec.meshAssetKeys;
  const uintptr_t h = g_rec.nextMesh++;
  g_rec.meshHandleByHash[info->hash] = h;
  g_rec.liveMeshes.insert(h);
  *out = reinterpret_cast<remixapi_MeshHandle>(h);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_DestroyMesh(remixapi_MeshHandle h) {
  ++g_rec.meshDestroys;
  g_rec.liveMeshes.erase(reinterpret_cast<uintptr_t>(h));
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_CreateMat(const remixapi_MaterialInfo* info, remixapi_MaterialHandle* out) {
  ++g_rec.matCreates;
  if (find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT)) ++g_rec.matAssetKeys;
  *out = reinterpret_cast<remixapi_MaterialHandle>(g_rec.nextMat++);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_UpdateMat(remixapi_MaterialHandle, const remixapi_MaterialInfo* info) {
  ++g_rec.matUpdates;
  g_rec.lastUpdatedEmissive = info->emissiveIntensity;
  if (find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT)) ++g_rec.matAssetKeys;
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_DestroyMat(remixapi_MaterialHandle) { ++g_rec.matDestroys; return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL api_DestroyTex(remixapi_TextureHandle) { ++g_rec.texDestroys; return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL api_ImportTex(IDirect3DBaseTexture9* t, uint64_t, uint32_t, uint32_t, remixapi_TextureHandle* out) {
  if (!t && !out) return REMIXAPI_ERROR_CODE_SUCCESS;
  ++g_rec.texImports;
  *out = reinterpret_cast<remixapi_TextureHandle>(g_rec.nextTex++);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_SetupCamera(const remixapi_CameraInfo* info) {
  ++g_rec.camSetups;
  if (const auto* ev = static_cast<const remixapi_CameraInfoFrameEventsEXT*>(find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_CAMERA_INFO_FRAME_EVENTS_EXT))) {
    if (ev->flags & REMIXAPI_CAMERA_FRAME_EVENT_CAMERA_CUT) ++g_rec.camCuts;
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_CreateRetained(const remixapi_InstanceInfo* infos, uint32_t count, uint64_t* out) {
  for (uint32_t i = 0; i < count; ++i) {
    ++g_rec.instCreates;
    if (find_ext(infos[i].pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_OBJECT_PICKING_EXT)) ++g_rec.pickExts;
    if (find_ext(infos[i].pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT)) ++g_rec.matOverrideExts;
    const uint64_t h = g_rec.nextInst++;
    g_rec.liveInsts.insert(h);
    out[i] = h;
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_UpdateRetainedOne(uint64_t, const remixapi_InstanceInfo* info) {
  ++g_rec.instDescUpdates;
  if (find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT)) ++g_rec.matOverrideExts;
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_UpdateRetainedBatch(const remixapi_RetainedInstanceUpdate* u, uint32_t count) {
  ++g_rec.instBatchUpdates;
  for (uint32_t i = 0; i < count; ++i) {
    if (u[i].flags & REMIXAPI_RETAINED_UPDATE_TRANSFORM) ++g_rec.transformUpdates;
    if (u[i].flags & REMIXAPI_RETAINED_UPDATE_VISIBILITY) {
      if (u[i].visible) ++g_rec.visShows; else ++g_rec.visHides;
    }
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_DestroyRetained(const uint64_t* handles, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) {
    ++g_rec.instDestroys;
    g_rec.liveInsts.erase(handles[i]);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL api_DrawRetained(const float*) { ++g_rec.replays; return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL api_ReqCompact(void) { ++g_rec.vramCompacts; return REMIXAPI_ERROR_CODE_SUCCESS; }
remixapi_ErrorCode REMIXAPI_CALL api_ReqTexFree(void) { ++g_rec.texVramFrees; return REMIXAPI_ERROR_CODE_SUCCESS; }
uint32_t REMIXAPI_CALL api_MoVer(void) { return 1; }

struct SimpleVert { float p[3]; float n[3]; float uv[2]; };

void make_tri_buffers(FakeVB& vb, FakeIB& ib, float dx = 0.0f) {
  vb.lpVtbl = &g_vbVtbl;
  SimpleVert v[3] = {
    { { 0 + dx, 0, 0 }, { 0, 1, 0 }, { 0, 0 } },
    { { 1 + dx, 0, 0 }, { 0, 1, 0 }, { 1, 0 } },
    { { 0 + dx, 1, 0 }, { 0, 1, 0 }, { 0, 1 } },
  };
  vb.data.resize(sizeof(v));
  std::memcpy(vb.data.data(), v, sizeof(v));
  ib.lpVtbl = &g_ibVtbl;
  ib.data = { 0, 1, 2 };
}

void make_identity_world(float w[16], float x, float y, float z) {
  std::memset(w, 0, sizeof(float) * 16);
  w[0] = w[5] = w[10] = w[15] = 1.0f;
  w[12] = x; w[13] = y; w[14] = z;
}

}  // namespace

int main() {
  // Initialize vtables
  g_texVtbl.AddRef = tex_AddRef; g_texVtbl.Release = tex_Release; g_texVtbl.GetType = tex_GetType;
  g_declVtbl.AddRef = decl_AddRef; g_declVtbl.Release = decl_Release; g_declVtbl.GetDeclaration = decl_GetDecl;
  g_vbVtbl.AddRef = vb_AddRef; g_vbVtbl.Release = vb_Release; g_vbVtbl.GetDesc = vb_GetDesc; g_vbVtbl.Lock = vb_Lock; g_vbVtbl.Unlock = vb_Unlock;
  g_ibVtbl.AddRef = ib_AddRef; g_ibVtbl.Release = ib_Release; g_ibVtbl.GetDesc = ib_GetDesc; g_ibVtbl.Lock = ib_Lock; g_ibVtbl.Unlock = ib_Unlock;
  g_devVtbl.GetRenderState = dev_GetRS; g_devVtbl.GetSamplerState = dev_GetSamp;
  g_devVtbl.GetStreamSource = dev_GetStream; g_devVtbl.GetIndices = dev_GetIB;
  g_devVtbl.GetVertexDeclaration = dev_GetDecl; g_devVtbl.GetTexture = dev_GetTex;

  RbrApiExt ext = {};
  ext.createMesh = reinterpret_cast<void*>(&api_CreateMesh);
  ext.createMeshBatched = reinterpret_cast<void*>(&api_CreateMeshBatched);
  ext.destroyMesh = reinterpret_cast<void*>(&api_DestroyMesh);
  ext.createMaterial = reinterpret_cast<void*>(&api_CreateMat);
  ext.updateMaterial = reinterpret_cast<void*>(&api_UpdateMat);
  ext.destroyMaterial = reinterpret_cast<void*>(&api_DestroyMat);
  ext.destroyTexture = reinterpret_cast<void*>(&api_DestroyTex);
  ext.importD3D9Texture = reinterpret_cast<void*>(&api_ImportTex);
  ext.setupCamera = reinterpret_cast<void*>(&api_SetupCamera);
  ext.createRetained = reinterpret_cast<void*>(&api_CreateRetained);
  ext.updateRetainedOne = reinterpret_cast<void*>(&api_UpdateRetainedOne);
  ext.updateRetained = reinterpret_cast<void*>(&api_UpdateRetainedBatch);
  ext.destroyRetained = reinterpret_cast<void*>(&api_DestroyRetained);
  ext.drawRetained = reinterpret_cast<void*>(&api_DrawRetained);
  ext.requestVramCompaction = reinterpret_cast<void*>(&api_ReqCompact);
  ext.requestTextureVramFree = reinterpret_cast<void*>(&api_ReqTexFree);
  ext.getInstanceMaterialOverrideVersion = reinterpret_cast<void*>(&api_MoVer);
  ext.version = REMIXAPI_VERSION_MAKE(1, 0, 0);

  rbrrtx_apiworld_init(&ext);
  CHECK(rbrrtx_apiworld_wants_class(RBR_WC_STATIC));
  CHECK(rbrrtx_apiworld_wants_class(RBR_WC_PROP));
  CHECK(rbrrtx_apiworld_wants_class(RBR_WC_CAR));
  CHECK(rbrrtx_apiworld_wants_class(RBR_WC_GLASS));

  FakeDev dev = {};
  dev.lpVtbl = &g_devVtbl;
  dev.rs[D3DRS_CULLMODE] = D3DCULL_CCW;
  dev.samp[0][D3DSAMP_ADDRESSU] = D3DTADDRESS_WRAP;
  dev.samp[0][D3DSAMP_ADDRESSV] = D3DTADDRESS_WRAP;

  FakeDecl decl;
  decl.lpVtbl = &g_declVtbl;
  decl.elems = {
    { 0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0 },
    { 0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0 },
    { 0, 24, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 },
    D3DDECL_END()
  };
  dev.decl = reinterpret_cast<IDirect3DVertexDeclaration9*>(&decl);

  FakeTex texStage = { &g_texVtbl }, texLampOff = { &g_texVtbl }, texLampOn = { &g_texVtbl }, texGlass = { &g_texVtbl }, texCar = { &g_texVtbl };
  g_texHashes[&texStage] = 0x1111111111111111ull;
  g_texHashes[&texLampOff] = 0x2222222222222222ull;
  g_texHashes[&texLampOn] = 0x3333333333333333ull;
  g_texHashes[&texGlass] = 0x4444444444444444ull;
  g_texHashes[&texCar] = 0x5555555555555555ull;

  // 1. SetupCamera cut on first frame, no cut on smooth move, skipped when Alt+W mode == 3 (off), cut on re-enable
  float view[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
  float proj[16] = { 1,0,0,0, 0,1.732f,0,0, 0,0,1.0001f,1, 0,0,-0.1f,0 };
  rbrrtx_apiworld_setup_camera(view, proj, false);
  CHECK(g_rec.camSetups == 1 && g_rec.camCuts == 1);
  view[14] = -0.5f;  // smooth 0.5 m step
  rbrrtx_apiworld_setup_camera(view, proj, false);
  CHECK(g_rec.camSetups == 2 && g_rec.camCuts == 1);
  rbrrtx_apiworld_set_mode(3);
  rbrrtx_apiworld_setup_camera(view, proj, false);
  CHECK(g_rec.camSetups == 2); // Off mode must not emit SetupCamera
  rbrrtx_apiworld_set_mode(0);
  rbrrtx_apiworld_setup_camera(view, proj, false);
  CHECK(g_rec.camSetups == 3 && g_rec.camCuts == 2); // Re-enabling emits CAMERA_CUT

  // 2. Mesh deduplication across two distinct VBs with identical prop geometry + stationary deadband
  FakeVB propVbA, propVbB;
  FakeIB propIbA, propIbB;
  make_tri_buffers(propVbA, propIbA);
  make_tri_buffers(propVbB, propIbB);
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texStage);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&propVbA);
  dev.streamStride[0] = sizeof(SimpleVert);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&propIbA);
  float w1[16], w2[16];
  make_identity_world(w1, 10, 0, 20);
  make_identity_world(w2, 30, 0, 40);
  RbrWorldDraw propD = { 0, 0, 3, 0, 1, false, RBR_WC_PROP, false, false, nullptr };
  CHECK(rbrrtx_apiworld_draw_world(&dev, propD, w1));
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&propVbB);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&propIbB);
  CHECK(rbrrtx_apiworld_draw_world(&dev, propD, w2));
  // Identical geometry -> ONLY 1 CreateMeshBatched call, 2 retained instances, both with ObjectPicking + AssetKeyEXT!
  CHECK(g_rec.meshBatchedCreates == 1);
  CHECK(g_rec.instCreates == 2);
  CHECK(g_rec.pickExts == 2);
  CHECK(g_rec.meshAssetKeys == 1 && g_rec.matAssetKeys == 1);

  // 3. Car glass split: 2 passes (stickers + blended glass) share ONE MeshRecord / ONE BLAS!
  FakeVB glassVb; FakeIB glassIb;
  make_tri_buffers(glassVb, glassIb, 2.0f);
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texGlass);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&glassVb);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&glassIb);
  float wCar[16];
  make_identity_world(wCar, 5, 1, 5);
  dev.rs[D3DRS_ALPHATESTENABLE] = TRUE; dev.rs[D3DRS_ALPHAFUNC] = D3DCMP_GREATEREQUAL; dev.rs[D3DRS_ALPHAREF] = 200;
  RbrWorldDraw glassD = { 0, 0, 3, 0, 1, false, RBR_WC_GLASS, true, true, nullptr };
  RbrGlassApiDesc g0 = { false, D3DTOP_SELECTARG1, 0, 0u, 0.05f };
  CHECK(rbrrtx_apiworld_glass(&dev, glassD, wCar, g0));
  dev.rs[D3DRS_ALPHAFUNC] = D3DCMP_LESS;
  RbrGlassApiDesc g1 = { true, D3DTOP_MODULATE, 128, 1u, 0.05f }; // RBRHUD F4 opacity
  CHECK(rbrrtx_apiworld_glass(&dev, glassD, wCar, g1));
  CHECK(g_rec.meshBatchedCreates == 3); // 1 prop + 2 glass passes (opaque stickers + TranslucentEXT glass)
  CHECK(g_rec.instCreates == 4);        // 2 prop + 2 glass passes

  // 4. Car lamp with UpdateMaterial + MaterialOverrideEXT atlas swap (ONE mesh!)
  FakeVB lampVb; FakeIB lampIb;
  make_tri_buffers(lampVb, lampIb, 5.0f);
  dev.rs[D3DRS_ALPHATESTENABLE] = FALSE;
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texLampOff);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&lampVb);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&lampIb);
  RbrLampLook look;
  look.glow = 0.0f;
  look.roughness = 0.35f;
  RbrWorldDraw lampD = { 0, 0, 3, 0, 1, false, RBR_WC_LAMP, true, true, nullptr };
  CHECK(rbrrtx_apiworld_lamp(&dev, lampD, wCar, look));
  CHECK(g_rec.meshBatchedCreates == 4);
  CHECK(g_rec.instCreates == 5);

  // Flush frame 1 -> Replay runs once, zero hides
  rbrrtx_apiworld_flush(nullptr, true);
  rbrrtx_apiworld_frame_end(nullptr, true);
  CHECK(g_rec.replays == 1);
  CHECK(g_rec.visHides == 0);

  // Frame 2:
  // - Prop A jitters by 3 mm -> stationary deadband MUST suppress UPDATE_TRANSFORM!
  // - Lamp glows (UpdateMaterial in place, zero new mesh!)
  // - Glass NOT drawn -> same-frame visibility hide on both glass instances!
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texStage);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&propVbA);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&propIbA);
  float w1Jitter[16];
  make_identity_world(w1Jitter, 10.003f, 0, 20.0f);
  CHECK(rbrrtx_apiworld_draw_world(&dev, propD, w1Jitter));

  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texLampOff);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&lampVb);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&lampIb);
  look.glow = 12.5f;
  CHECK(rbrrtx_apiworld_lamp(&dev, lampD, wCar, look));
  CHECK(g_rec.meshBatchedCreates == 4); // Zero new meshes!
  CHECK(g_rec.matUpdates == 1 && std::fabs(g_rec.lastUpdatedEmissive - 12.5f) < 1e-3f);

  rbrrtx_apiworld_flush(nullptr, true);
  rbrrtx_apiworld_frame_end(nullptr, true);
  CHECK(g_rec.transformUpdates == 0);   // 3 mm jitter suppressed!
  CHECK(g_rec.visHides == 2);           // 2 unseen glass instances hidden SAME FRAME!

  // Frame 3: Car deformable crash refresh (MeshInfoRefreshGeometryEXT via CreateMesh, NOT CreateMeshBatched)
  FakeVB carVb; FakeIB carIb;
  make_tri_buffers(carVb, carIb, 9.0f);
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texCar);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&carVb);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&carIb);
  RbrWorldDraw carD = { 0, 0, 3, 0, 1, false, RBR_WC_CAR, true, false, nullptr };
  CHECK(rbrrtx_apiworld_draw_world(&dev, carD, wCar));
  const unsigned batchedBeforeCrash = g_rec.meshBatchedCreates;
  rbrrtx_apiworld_flush(nullptr, true);
  rbrrtx_apiworld_frame_end(nullptr, true);

  // Simulate car crash VB::Lock write
  rbrrtx_apiworld_written(&carVb);
  CHECK(rbrrtx_apiworld_draw_world(&dev, carD, wCar));
  CHECK(g_rec.meshRefreshes == 1);
  CHECK(g_rec.meshBatchedCreates == batchedBeforeCrash); // Refresh used CreateMesh, NOT CreateMeshBatched!

  // Frame 4: Regression tests for:
  // (a) Multi-placement static prop off-screen persistence: drawing propVbA 200 m away must NOT steal its visible
  //     slot at (10, 0, 20) — must allocate a new placement with zero transformUpdates!
  // (b) Two car lamps sharing the exact same texture atlas (texLampOff): headlight ON (12.5) + taillight OFF (0.0)
  //     must get distinct dynamic materials and zero UpdateMaterial thrashing on steady-state frames.
  // (c) Shared non-car mesh (propVbA + propVbB share 1 handle): 1 write on propVbA + draw detaches propVbA to a
  //     fresh unshared mesh and rebinds its placements without corrupting propVbB or leaking handles!
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texStage);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&propVbA);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&propIbA);
  float w1Far[16];
  make_identity_world(w1Far, 210.0f, 0.0f, 20.0f);
  const unsigned instBeforeFar = g_rec.instCreates;
  const unsigned xformBeforeFar = g_rec.transformUpdates;
  CHECK(rbrrtx_apiworld_draw_world(&dev, propD, w1Far));
  CHECK(g_rec.instCreates == instBeforeFar + 1);       // Created new placement instead of teleporting off-screen prop!
  CHECK(g_rec.transformUpdates == xformBeforeFar);     // Zero transform teleports!

  FakeVB lampVb2; FakeIB lampIb2;
  make_tri_buffers(lampVb2, lampIb2, 6.0f);
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texLampOff);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&lampVb);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&lampIb);
  look.glow = 12.5f;
  CHECK(rbrrtx_apiworld_lamp(&dev, lampD, wCar, look));
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&lampVb2);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&lampIb2);
  RbrLampLook tailLook;
  tailLook.glow = 0.0f;
  tailLook.roughness = 0.35f;
  CHECK(rbrrtx_apiworld_lamp(&dev, lampD, wCar, tailLook));
  rbrrtx_apiworld_flush(nullptr, true);
  rbrrtx_apiworld_frame_end(nullptr, true);

  // Next steady-state frame with both lamps on the same atlas -> ZERO UpdateMaterial thrashing!
  const unsigned matUpdBeforeSteady = g_rec.matUpdates;
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texLampOff);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&lampVb);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&lampIb);
  CHECK(rbrrtx_apiworld_lamp(&dev, lampD, wCar, look));
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&lampVb2);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&lampIb2);
  CHECK(rbrrtx_apiworld_lamp(&dev, lampD, wCar, tailLook));
  CHECK(g_rec.matUpdates == matUpdBeforeSteady);
  rbrrtx_apiworld_flush(nullptr, true);
  rbrrtx_apiworld_frame_end(nullptr, true);

  // Shared non-car mesh: 1 write on propVbA + draw -> detaches from shared handle and rebinds its 2 placements!
  const unsigned descBeforeDetach = g_rec.instDescUpdates;
  const size_t liveMeshesBeforeDetach = g_rec.liveMeshes.size();
  rbrrtx_apiworld_written(&propVbA);
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texStage);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&propVbA);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&propIbA);
  CHECK(rbrrtx_apiworld_draw_world(&dev, propD, w1));
  CHECK(g_rec.liveMeshes.size() == liveMeshesBeforeDetach + 1); // Detached fresh unshared mesh; propVbB's shared mesh intact!
  CHECK(g_rec.instDescUpdates == descBeforeDetach + 2);         // Both placements of propVbA rebound to new mesh!

  // Non-car continuous writes (2 more writes on propVbA -> total 3 in 120 frames) -> auto-demote to D3D9 FF!
  rbrrtx_apiworld_written(&propVbA);
  const unsigned instDestBefore = g_rec.instDestroys;
  rbrrtx_apiworld_written(&propVbA);
  CHECK(g_rec.instDestroys == instDestBefore + 2);              // Both placements of propVbA destroyed cleanly!
  dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texStage);
  dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&propVbA);
  dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&propIbA);
  CHECK(!rbrrtx_apiworld_draw_world(&dev, propD, w1)); // Demoted: returns false so D3D9 FF draws it!

  // Stage transition reset -> destroys all remaining instances BEFORE meshes, ZERO leaks, then requests VRAM compaction!
  rbrrtx_apiworld_reset(L"test stage exit");
  CHECK(g_rec.liveInsts.empty());
  CHECK(g_rec.liveMeshes.empty());
  CHECK(g_rec.texVramFrees == 1 && g_rec.vramCompacts == 1);

  // ---- v-next 1.5+ zero-copy buffer / texture / DescribeInstances / forget() test ----
  {
    struct VnState {
      unsigned conv = 0, bufImp = 0, bufRel = 0, meshCreate = 0, meshUpd = 0, texImp = 0;
      unsigned desc = 0, upd = 0, dest = 0;
      std::unordered_set<uint64_t> liveBufs, liveIds;
      std::unordered_set<remixapi_MeshHandle> liveMeshes;
      uintptr_t nextMesh = 0x9000, nextTex = 0xA000;
    };
    static VnState vnSt;
    struct VnCallbacks {
      static remixapi_ErrorCode REMIXAPI_CALL conv(const remixapi_SceneConventionsInfo*) { ++vnSt.conv; return REMIXAPI_ERROR_CODE_SUCCESS; }
      static remixapi_ErrorCode REMIXAPI_CALL impBuf(void*, remixapi_BufferId id, uint32_t) { ++vnSt.bufImp; vnSt.liveBufs.insert(id); return REMIXAPI_ERROR_CODE_SUCCESS; }
      static remixapi_ErrorCode REMIXAPI_CALL relBuf(remixapi_BufferId id) { ++vnSt.bufRel; vnSt.liveBufs.erase(id); return REMIXAPI_ERROR_CODE_SUCCESS; }
      static remixapi_ErrorCode REMIXAPI_CALL createMesh(const remixapi_MeshDescInfo* info, remixapi_MeshHandle* out) {
        if (!info || !info->submeshes_values || info->submeshes_values[0].boundsMin.x > info->submeshes_values[0].boundsMax.x)
          return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
        ++vnSt.meshCreate;
        *out = reinterpret_cast<remixapi_MeshHandle>(vnSt.nextMesh++);
        vnSt.liveMeshes.insert(*out);
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
      static remixapi_ErrorCode REMIXAPI_CALL updMesh(remixapi_MeshHandle, const remixapi_MeshUpdateInfo*) { ++vnSt.meshUpd; return REMIXAPI_ERROR_CODE_SUCCESS; }
      static remixapi_ErrorCode REMIXAPI_CALL destroyMesh(remixapi_MeshHandle h) { vnSt.liveMeshes.erase(h); return REMIXAPI_ERROR_CODE_SUCCESS; }
      static remixapi_ErrorCode REMIXAPI_CALL impTex(void*, uint64_t, uint32_t, uint32_t, uint64_t*, remixapi_TextureHandle* out) {
        ++vnSt.texImp; *out = reinterpret_cast<remixapi_TextureHandle>(vnSt.nextTex++); return REMIXAPI_ERROR_CODE_SUCCESS;
      }
      static remixapi_ErrorCode REMIXAPI_CALL desc(const remixapi_InstanceDescInfo* infos, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) { ++vnSt.desc; vnSt.liveIds.insert(infos[i].id); }
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
      static remixapi_ErrorCode REMIXAPI_CALL upd(const remixapi_InstanceUpdate* upds, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
          if (!vnSt.liveIds.count(upds[i].id)) return REMIXAPI_ERROR_CODE_UNKNOWN_OBJECT;
          ++vnSt.upd;
        }
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
      static remixapi_ErrorCode REMIXAPI_CALL dest(const uint64_t* ids, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) { ++vnSt.dest; vnSt.liveIds.erase(ids[i]); }
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
    };

    RbrApiExt vn = ext;
    vn.version = REMIXAPI_VERSION_MAKE(1, 19, 0);
    vn.setSceneConventions = reinterpret_cast<void*>(&VnCallbacks::conv);
    vn.importD3D9Buffer = reinterpret_cast<void*>(&VnCallbacks::impBuf);
    vn.releaseBuffer = reinterpret_cast<void*>(&VnCallbacks::relBuf);
    vn.createMeshFromBuffers = reinterpret_cast<void*>(&VnCallbacks::createMesh);
    vn.updateMeshFromBuffers = reinterpret_cast<void*>(&VnCallbacks::updMesh);
    vn.destroyMesh = reinterpret_cast<void*>(&VnCallbacks::destroyMesh);
    vn.importD3D9TextureVNext = reinterpret_cast<void*>(&VnCallbacks::impTex);
    vn.describeInstances = reinterpret_cast<void*>(&VnCallbacks::desc);
    vn.updateInstances = reinterpret_cast<void*>(&VnCallbacks::upd);
    vn.destroyInstances = reinterpret_cast<void*>(&VnCallbacks::dest);

    rbrrtx_apiworld_init(&vn);
    FakeVB vvb; FakeIB vib;
    make_tri_buffers(vvb, vib, 0.0f);
    dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texCar);
    dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&vvb);
    dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&vib);
    RbrWorldDraw vnCar = { 0, 0, 3, 0, 1, false, RBR_WC_CAR, true, false, nullptr };
    CHECK(rbrrtx_apiworld_draw_world(&dev, vnCar, wCar));
    CHECK(vnSt.conv == 1 && vnSt.bufImp == 2 && vnSt.meshCreate == 1 && vnSt.texImp == 1 && vnSt.desc == 1);

    // UpdateMeshFromBuffers in place for car deformable panel write
    rbrrtx_apiworld_written(&vvb);
    CHECK(rbrrtx_apiworld_draw_world(&dev, vnCar, wCar));
    CHECK(vnSt.meshUpd == 1 && vnSt.meshCreate == 1);

    // Audit Bug #1: forget() must immediately destroy old-gen instances + mesh AND call ReleaseBuffer()
    rbrrtx_apiworld_forget(&vvb);
    CHECK(vnSt.liveIds.empty() && vnSt.liveMeshes.empty() && vnSt.bufRel >= 1);
    rbrrtx_apiworld_reset(L"vnext test exit");
    CHECK(vnSt.liveBufs.empty());
  }

  // ---- M2.4 RBRHUD PBR/Normal MappingEXT + ClearCoatEXT + OpenPbrEXT + vcol_strength ----
  {
    struct PbrRec {
      bool sawMap = false, sawCoat = false, sawOpenPbr = false, sawVcolOff = false;
      remixapi_MaterialInfoMappingEXT lastMap = {};
      remixapi_MaterialInfoOpenPbrEXT lastOpenPbr = {};
      uintptr_t nextMat = 0xB000, nextTex = 0xC000;
    };
    static PbrRec pr;
    struct PbrCb {
      static remixapi_ErrorCode REMIXAPI_CALL query(uint32_t fn, remixapi_StructType st, uint32_t* rev) {
        if (fn == REMIXAPI_FUNCTION_CREATE_MATERIAL &&
            (st == REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_EXT ||
             st == REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPEN_PBR_EXT ||
             st == REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_CLEAR_COAT_EXT)) {
          *rev = 1;
          return REMIXAPI_ERROR_CODE_SUCCESS;
        }
        *rev = 0;
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
      static remixapi_ErrorCode REMIXAPI_CALL createMat(const remixapi_MaterialInfo* info, remixapi_MaterialHandle* out) {
        if (const auto* m = static_cast<const remixapi_MaterialInfoMappingEXT*>(find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_EXT))) {
          pr.sawMap = true;
          pr.lastMap = *m;
        }
        if (find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_CLEAR_COAT_EXT)) pr.sawCoat = true;
        if (const auto* o = static_cast<const remixapi_MaterialInfoOpenPbrEXT*>(find_ext(info->pNext, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPEN_PBR_EXT))) {
          pr.sawOpenPbr = true;
          pr.lastOpenPbr = *o;
        }
        *out = reinterpret_cast<remixapi_MaterialHandle>(pr.nextMat++);
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
      static remixapi_ErrorCode REMIXAPI_CALL impTex(void*, uint64_t, uint32_t, uint32_t, uint64_t*, remixapi_TextureHandle* out) {
        *out = reinterpret_cast<remixapi_TextureHandle>(pr.nextTex++);
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
      static remixapi_ErrorCode REMIXAPI_CALL createInst(const remixapi_InstanceInfo* infos, uint32_t count, uint64_t* out) {
        for (uint32_t i = 0; i < count; ++i) {
          if (const auto* b = static_cast<const remixapi_InstanceInfoBlendEXT*>(find_ext(infos[i].pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT))) {
            if (b->isVertexColorBakedLighting == 0) pr.sawVcolOff = true;
          }
          out[i] = g_rec.nextInst++;
        }
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
    };

    RbrApiExt pe = ext;
    pe.version = REMIXAPI_VERSION_MAKE(1, 19, 0);
    pe.queryStructSupport = reinterpret_cast<void*>(&PbrCb::query);
    pe.createMaterial = reinterpret_cast<void*>(&PbrCb::createMat);
    pe.importD3D9TextureVNext = reinterpret_cast<void*>(&PbrCb::impTex);
    pe.createRetained = reinterpret_cast<void*>(&PbrCb::createInst);
    rbrrtx_apiworld_init(&pe);

    FakeTex texStN = { &g_texVtbl }, texCarM = { &g_texVtbl }, texCarN = { &g_texVtbl };
    g_texHashes[&texStN] = 0x6666666666666666ull;
    g_texHashes[&texCarM] = 0x7777777777777777ull;
    g_texHashes[&texCarN] = 0x8888888888888888ull;

    // 1. Stage normal+gloss (fmt=0) + vcol_strength=0.0
    g_mockPbr = {};
    g_mockPbr.hasNormal0 = true;
    g_mockPbr.normal0 = &texStN;
    g_mockPbr.stageNormalFormat = 0;
    g_mockVcol = 0.0f;
    FakeVB stVb; FakeIB stIb;
    make_tri_buffers(stVb, stIb, 12.0f);
    dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texStage);
    dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&stVb);
    dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&stIb);
    RbrWorldDraw stDraw = { 0, 0, 3, 0, 1, false, RBR_WC_STATIC, false, false, nullptr };
    CHECK(rbrrtx_apiworld_draw_world(&dev, stDraw, w1));
    CHECK(pr.sawMap);
    CHECK(pr.lastMap.bodySize == sizeof(remixapi_MaterialInfoMappingEXT) - offsetof(remixapi_MaterialInfoMappingEXT, bodySize));
    CHECK(pr.lastMap.normal.encoding == REMIXAPI_TEXTURE_ENCODING_NORMAL_TANGENT_XY);
    CHECK(pr.lastMap.normal.channel == REMIXAPI_TEXTURE_CHANNEL_R);
    CHECK(pr.lastMap.roughness.channel == REMIXAPI_TEXTURE_CHANNEL_A);
    CHECK(pr.lastMap.roughness.flags == REMIXAPI_TEXTURE_SLOT_FLAG_INVERT);
    CHECK(pr.sawVcolOff);

    // 2. Car PBR (s13 + s14) -> metallic R, roughness G, normal R, ClearCoatEXT + OpenPbrEXT (channel 2)
    pr.sawMap = pr.sawCoat = pr.sawOpenPbr = false;
    g_mockPbr = {};
    g_mockPbr.carMatMap = &texCarM;
    g_mockPbr.carNormal = &texCarN;
    g_mockVcol = 1.0f;
    FakeVB cVb; FakeIB cIb;
    make_tri_buffers(cVb, cIb, 15.0f);
    dev.tex[0] = reinterpret_cast<IDirect3DBaseTexture9*>(&texCar);
    dev.stream[0] = reinterpret_cast<IDirect3DVertexBuffer9*>(&cVb);
    dev.ib = reinterpret_cast<IDirect3DIndexBuffer9*>(&cIb);
    RbrWorldDraw cDraw = { 0, 0, 3, 0, 1, false, RBR_WC_CAR, true, false, nullptr };
    CHECK(rbrrtx_apiworld_draw_world(&dev, cDraw, wCar));
    CHECK(pr.sawMap && pr.sawCoat && pr.sawOpenPbr);
    CHECK(pr.lastMap.metallic.channel == REMIXAPI_TEXTURE_CHANNEL_R);
    CHECK(pr.lastMap.roughness.channel == REMIXAPI_TEXTURE_CHANNEL_G);
    CHECK(pr.lastMap.normal.channel == REMIXAPI_TEXTURE_CHANNEL_R);
    CHECK(pr.lastOpenPbr.bodySize == 104);
    CHECK(pr.lastOpenPbr.coatWeightTextureChannel == 2);
    CHECK(pr.lastOpenPbr.coatWeightTexture != 0);
    g_mockPbr = {};
    rbrrtx_apiworld_reset(L"pbr test exit");
  }

  if (g_fail) { std::printf("%d failure(s)\n", g_fail); return 1; }
  std::printf("apiworld_e2e_test: OK\n");
  return 0;
}
