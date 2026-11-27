// apiworld.cpp - full-world Retained Remix API engine (Phase 1: stage/foliage/Obj*/IO*, Phase 2: Car*/Glass/Lamps/Drivers).
//
// Zero-lag end-of-3D-pass architecture (docs/research/retained-api-world-plan.md):
//  1. First 3D primary-RT draw calls rbrrtx_apiworld_setup_camera() -> SetupCamera + CameraInfoFrameEventsEXT (CAMERA_CUT).
//  2. During 3D primary-RT draws, eligible classes build/dedup meshes (AssetKeyEXT = deterministic XXH3 content hash,
//     CreateMeshBatched), bind materials (AssetKeyEXT = D3D9 tex hash, UpdateMaterial for dynamic emissives/lamps/discs,
//     InstanceInfoMaterialOverrideEXT for per-instance overrides), update placements with stationary deadband, and skip D3D9.
//  3. Right before trigger_ui() (and end_frame() fallback), rbrrtx_apiworld_flush() hides unseen dynamic instances same-frame,
//     hides in-view unseen static/prop instances every 4th frame (hide_frames = 30), flushes batched UpdateRetainedInstances,
//     and calls DrawRetainedInstances(nullptr). trigger_ui() then injects RTX, draining all commands in FIFO order this frame.
//  4. Hybrid VB::Lock write-watch: car-class or sporadic writes (<= 2 / 120 frames) refresh in place via CreateMesh +
//     MeshInfoRefreshGeometryEXT; continuous non-car writes (> 2 / 120 frames) auto-demote to zero-VCAP D3D9 FF.
//  5. Menu/stage transitions destroy instances -> meshes -> materials -> textures, then RequestTextureVramFree + RequestVramCompaction.
#define CINTERFACE
#define REMIX_ALLOW_X86
#include "common.hpp"
#include "apiworld_logic.hpp"
#include <d3d9.h>
#include "third_party/remixplus/remix_c.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define wlog(...) rbrrtx_log_to(L"rbrrtx_comp.log", __VA_ARGS__)

namespace {

using namespace rbr_apiworld;

bool is_dynamic_class(RbrWorldClass cls) {
  return cls == RBR_WC_CAR || cls == RBR_WC_GLASS || cls == RBR_WC_LAMP || cls == RBR_WC_DRIVER;
}

bool is_car_deformable_class(RbrWorldClass cls) {
  return cls == RBR_WC_CAR || cls == RBR_WC_GLASS || cls == RBR_WC_LAMP;
}

bool is_local_space_class(RbrWorldClass cls) {
  return cls != RBR_WC_STATIC && cls != RBR_WC_FOLIAGE;
}

struct MeshKey {
  const void* vb; const void* ib; const void* decl;
  unsigned vbGen, ibGen;
  UINT offset, stride;
  INT base;
  UINT minIdx, numV, startIdx, prims;
  const void* s1; unsigned s1Gen; UINT s1Off, s1Stride;
  const void* s2; unsigned s2Gen; UINT s2Off, s2Stride;
  uint64_t baseTexHash;
  uint32_t matState;                                   // alpha test + wrap (cull lives on instance doubleSided)
  uint8_t smooth;                                      // 0 = flat face normals, 1 = smooth / model normals
  uint8_t cls;                                         // RbrWorldClass
  uint16_t pad;
  bool operator==(const MeshKey& o) const { return std::memcmp(this, &o, sizeof(MeshKey)) == 0; }
};

struct MeshKeyHash {
  size_t operator()(const MeshKey& k) const {
    return static_cast<size_t>(rbrrtx_xxh3(&k, sizeof(k)));
  }
};

struct BlendState {
  uint8_t alphaTestEnabled = 0;
  uint8_t alphaTestRef = 0;
  uint8_t alphaTestOp = 7;                             // VK_COMPARE_OP_ALWAYS
  uint8_t alphaBlendEnabled = 0;
  uint8_t srcColor = 1, dstColor = 0, colorOp = 0;
  uint8_t colorArg1 = 1, colorArg2 = 2, colorTexOp = 3; // Texture * VertexColor0
  uint8_t alphaArg1 = 1, alphaArg2 = 2, alphaTexOp = 1; // SelectArg1 (Texture)
  uint8_t srcAlpha = 1, dstAlpha = 0, alphaOp = 0;
  uint8_t writeMask = 0xF;
  uint8_t vertexColorBaked = 1;
  uint8_t doubleSided = 0;
  uint8_t pad = 0;
  uint32_t tFactor = 0xFFFFFFFFu;
  bool operator==(const BlendState& o) const { return std::memcmp(this, &o, sizeof(BlendState)) == 0; }
  bool operator!=(const BlendState& o) const { return !(*this == o); }
};

struct PlacementInstance {
  uint64_t inst = 0;
  uint32_t pickingId = 0;
  unsigned passSlot = 0;                               // 0 = default / stickers; 1 = glass blended pass
  bool visible = false;
  unsigned seen = 0;
  float lastTransform[3][4] = {};
  float worldC[3] = {}, worldR = 0.0f;
  remixapi_MaterialHandle matOverride = nullptr;
  BlendState blend = {};
};

struct MeshRecord {
  remixapi_MeshHandle mesh = nullptr;
  uint64_t runtimeMeshHash = 0;                        // hash passed in remixapi_MeshInfo::hash (for RefreshGeometryEXT)
  uint64_t contentHash = 0;                            // deterministic XXH3 content hash (AssetKeyEXT + dedup)
  bool sharedHandle = false;                           // true = owned via g_sharedMeshes[contentHash] refcount
  bool failed = false;
  bool needsRefresh = false;
  RbrWorldClass cls = RBR_WC_STATIC;
  float localC[3] = {}, localR = 0.0f;
  remixapi_MaterialHandle baseMat = nullptr;
  std::vector<PlacementInstance> placements;
};

struct SharedMesh {
  remixapi_MeshHandle handle = nullptr;
  uint64_t runtimeHash = 0;
  unsigned refs = 0;
};

struct MaterialEntry {
  remixapi_MaterialHandle h = nullptr;
  uint64_t hash = 0;
  bool failed = false;
};

struct DynMaterialKey {
  uint64_t texHash = 0;
  uint32_t state = 0;
  uint32_t tag = 0;                                    // 0 = stage/world emissive, 1 = car lamp/disc
  bool operator==(const DynMaterialKey& o) const { return texHash == o.texHash && state == o.state && tag == o.tag; }
};

struct DynMaterialKeyHash {
  size_t operator()(const DynMaterialKey& k) const {
    return static_cast<size_t>(k.texHash * 0x9E3779B97F4A7C15ull ^ (uint64_t(k.state) << 17) ^ k.tag);
  }
};

struct DynMaterialEntry {
  remixapi_MaterialHandle h = nullptr;
  uint64_t runtimeHash = 0;
  bool failed = false;
  uint32_t intensityQ = UINT32_MAX;
  uint32_t roughnessQ = UINT32_MAX;
  uint32_t rgbPack = 0;
  std::wstring maskFile;
  std::wstring solidAlbedoFile;
};

struct BufWriteInfo {
  unsigned windowStartFrame = 0;
  unsigned writesInWindow = 0;
  bool isCarClass = false;
};

const RbrApiExt* g_ext = nullptr;
PFN_remixapi_CreateMesh g_createMesh = nullptr;
PFN_remixapi_CreateMeshBatched g_createMeshBatched = nullptr;
PFN_remixapi_DestroyMesh g_destroyMesh = nullptr;
PFN_remixapi_CreateMaterial g_createMat = nullptr;
PFN_remixapi_UpdateMaterial g_updateMat = nullptr;
PFN_remixapi_DestroyMaterial g_destroyMat = nullptr;
PFN_remixapi_DestroyTexture g_destroyTex = nullptr;
PFN_remixapi_ImportD3D9Texture g_import = nullptr;
PFN_remixapi_SetupCamera g_setupCamera = nullptr;
PFN_remixapi_CreateRetainedInstance g_createInstOne = nullptr;
PFN_remixapi_CreateRetainedInstances g_createInst = nullptr;
PFN_remixapi_UpdateRetainedInstance g_updateInstOne = nullptr;
PFN_remixapi_UpdateRetainedInstances g_updateInst = nullptr;
PFN_remixapi_DestroyRetainedInstances g_destroyInst = nullptr;
PFN_remixapi_DrawRetainedInstances g_replay = nullptr;
PFN_remixapi_DrawInstance g_drawInst = nullptr;
PFN_remixapi_RequestVramCompaction g_reqVramCompact = nullptr;
PFN_remixapi_RequestTextureVramFree g_reqTexVramFree = nullptr;
PFN_remixapi_GetVramStats g_getVramStats = nullptr;

bool g_avail = false;                                  // full Retained API available
bool g_availObjects = false;                           // CreateMesh + ImportD3D9Texture available (DrawInstance fallback)
bool g_hasMatOverride = false;                         // InstanceInfoMaterialOverrideEXT supported
bool g_hasUpdateMat = false;                           // remixapi_UpdateMaterial supported

// Config flags ([api_world] in materials.ini)
bool g_cfgEnabled = true;
bool g_cfgClass[8] = { true, true, true, true, true, true, true, true };
bool g_flat = true;
int g_mode = 0;                                        // 0 = full (all enabled), 1 = phase 1 (stage/foliage/props/io), 2 = foliage only, 3 = off
bool g_active = true;
unsigned g_maxBuilds = 64, g_maxVerts = 60000, g_hideFrames = 30;
float g_roughness = 0.9f;

std::unordered_map<MeshKey, MeshRecord, MeshKeyHash> g_meshes;
std::unordered_map<uint64_t, SharedMesh> g_sharedMeshes;
std::unordered_map<uint64_t, MaterialEntry> g_materials;
std::unordered_map<DynMaterialKey, DynMaterialEntry, DynMaterialKeyHash> g_dynMaterials;
std::unordered_map<uint64_t, remixapi_TextureHandle> g_textures;
std::unordered_map<const void*, unsigned> g_gen;
std::unordered_set<const void*> g_watched, g_dynamic;
std::unordered_map<const void*, BufWriteInfo> g_bufWrites;

std::vector<remixapi_RetainedInstanceUpdate> g_updates;
uint64_t g_meshSerial = 0;
uint32_t g_pickSerial = 0;
unsigned g_frame = 1, g_flushedFrame = 0, g_builtFrame = 0, g_vertsFrame = 0, g_drawnWorld = 0;
unsigned g_live = 0, g_visibleCount = 0;
unsigned g_logFrames = 0, g_taken = 0, g_passed = 0, g_built = 0, g_hidden = 0, g_shown = 0;
unsigned g_moved = 0, g_refreshed = 0, g_matUpdated = 0, g_dedupHits = 0, g_dynamicDemoted = 0;
unsigned g_classDrawn[8] = {};
double g_sentMB = 0;
unsigned g_refused[8] = {};
const wchar_t* kRefuse[8] = { L"no texture hash", L"texture not importable", L"vertex layout", L"buffers not readable",
                              L"material", L"mesh/instance", L"multi-stream", L"empty" };

// Camera state for SetupCamera + CAMERA_CUT detection
bool g_havePrevCam = false;
float g_prevV[16] = {}, g_prevP[16] = {};
ULONGLONG g_prevCamTick = 0;
unsigned g_camCuts = 0;

bool class_enabled_now(RbrWorldClass cls) {
  if (!g_avail || !g_active) return false;
  if (g_mode == 3) return false;                       // off
  if (g_mode == 2) return cls == RBR_WC_FOLIAGE && g_cfgClass[RBR_WC_FOLIAGE];
  if (g_mode == 1) return !is_dynamic_class(cls) && g_cfgClass[cls];
  return g_cfgClass[cls];
}

void identity_3x4(float m[3][4]) {
  std::memset(m, 0, sizeof(float) * 12);
  m[0][0] = m[1][1] = m[2][2] = 1.0f;
}

uint8_t wrap_mode(DWORD a) {
  switch (a) { case D3DTADDRESS_CLAMP: return 0; case D3DTADDRESS_MIRROR: return 2; case D3DTADDRESS_BORDER: return 3; default: return 1; }
}

uint32_t blend_factor(DWORD d3d) {
  switch (d3d) {
    case D3DBLEND_ZERO: return 0;
    case D3DBLEND_ONE: return 1;
    case D3DBLEND_SRCCOLOR: return 2;
    case D3DBLEND_INVSRCCOLOR: return 3;
    case D3DBLEND_DESTCOLOR: return 4;
    case D3DBLEND_INVDESTCOLOR: return 5;
    case D3DBLEND_SRCALPHA: return 6;
    case D3DBLEND_INVSRCALPHA: return 7;
    case D3DBLEND_DESTALPHA: return 8;
    case D3DBLEND_INVDESTALPHA: return 9;
    default: return 1;
  }
}

uint64_t import_hash(uint64_t tex) { return tex ^ 0x5242525449000000ull; }

bool import_texture(IDirect3DBaseTexture9* t, uint64_t hx) {
  if (!t || !hx || !g_import) return false;
  auto it = g_textures.find(hx);
  if (it != g_textures.end()) return it->second != nullptr;
  remixapi_TextureHandle h = nullptr;
  const remixapi_ErrorCode err = g_import(t, import_hash(hx), 0, REMIXAPI_TEXTURE_ENCODING_NONE, &h);
  const bool ok = err == REMIXAPI_ERROR_CODE_SUCCESS && h;
  if (!ok) wlog(L"api world: texture %016llX not importable (error %d), its draws stay D3D9", hx, static_cast<int>(err));
  g_textures[hx] = ok ? h : nullptr;
  return ok;
}

void fill_blend_ext(const BlendState& b, remixapi_InstanceInfoBlendEXT& out) {
  out = {};
  out.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
  out.alphaTestEnabled = b.alphaTestEnabled;
  out.alphaTestReferenceValue = b.alphaTestRef;
  out.alphaTestCompareOp = b.alphaTestOp;
  out.alphaBlendEnabled = b.alphaBlendEnabled;
  out.srcColorBlendFactor = b.srcColor;
  out.dstColorBlendFactor = b.dstColor;
  out.colorBlendOp = b.colorOp;
  out.textureColorArg1Source = b.colorArg1;
  out.textureColorArg2Source = b.colorArg2;
  out.textureColorOperation = b.colorTexOp;
  out.textureAlphaArg1Source = b.alphaArg1;
  out.textureAlphaArg2Source = b.alphaArg2;
  out.textureAlphaOperation = b.alphaTexOp;
  out.tFactor = b.tFactor;
  out.srcAlphaBlendFactor = b.srcAlpha;
  out.dstAlphaBlendFactor = b.dstAlpha;
  out.alphaBlendOp = b.alphaOp;
  out.writeMask = b.writeMask;
  out.isVertexColorBakedLighting = b.vertexColorBaked;
}

remixapi_MaterialHandle base_material_for(IDirect3DBaseTexture9* t, uint64_t hx, uint32_t state,
                                          DWORD alphaFunc, DWORD alphaRef, DWORD wrapU, DWORD wrapV,
                                          float roughness, bool useDrawCallAlpha) {
  const uint32_t rq = static_cast<uint32_t>(std::lround(roughness * 100.0f));
  const uint64_t mk = hx * 0x9E3779B97F4A7C15ull ^ state ^ (uint64_t(rq) << 40) ^ (useDrawCallAlpha ? (1ull << 62) : 0ull);
  auto it = g_materials.find(mk);
  if (it != g_materials.end()) return it->second.failed ? nullptr : it->second.h;
  MaterialEntry& m = g_materials[mk];
  m.failed = true;
  if (!import_texture(t, hx)) return nullptr;
  wchar_t path[24];
  swprintf_s(path, L"0x%016llX", import_hash(hx));
  remixapi_AssetKeyEXT ak = {};
  ak.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
  ak.key = hx;
  remixapi_MaterialInfoOpaqueEXT op = {};
  op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  op.pNext = &ak;
  op.roughnessTexture = L"";
  op.metallicTexture = L"";
  op.albedoConstant = { 1.0f, 1.0f, 1.0f };
  op.opacityConstant = 1.0f;
  op.roughnessConstant = roughness;
  op.heightTexture = L"";
  op.alphaTestType = 7;                                // AlphaTestType::kAlways
  if (alphaFunc >= D3DCMP_NEVER && alphaFunc < D3DCMP_ALWAYS) {
    op.alphaTestType = static_cast<int>(alphaFunc) - 1;
    op.alphaReferenceValue = static_cast<uint8_t>(alphaRef & 0xFF);
  }
  op.useDrawCallAlphaState = useDrawCallAlpha ? 1 : 0;
  op.enableDlssControlMask = 1;
  op.dlssControlMaskIntensity = 1.0f;
  op.dlssControlMaskToneStrength = 0.3f;
  op.dlssControlMaskStructuralStrength = 0.7f;
  remixapi_MaterialInfo mi = {};
  mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  mi.pNext = &op;
  mi.hash = 0x5242525700000000ull ^ mk ^ (mk >> 29);
  if (!mi.hash) mi.hash = 1;
  mi.albedoTexture = path;
  mi.normalTexture = L"";
  mi.tangentTexture = L"";
  mi.emissiveTexture = L"";
  mi.filterMode = 1;
  mi.wrapModeU = wrap_mode(wrapU);
  mi.wrapModeV = wrap_mode(wrapV);
  if (g_createMat(&mi, &m.h) != REMIXAPI_ERROR_CODE_SUCCESS || !m.h) { m.h = nullptr; return nullptr; }
  m.hash = mi.hash;
  m.failed = false;
  return m.h;
}

// Dynamic emissive material (F3 emissives/windows, street-lamp glass glow, car lamps & brake discs).
// Created once per (texHash, state, tag) and updated in place via remixapi_UpdateMaterial when intensity/color/mask changes.
remixapi_MaterialHandle dynamic_material_for(IDirect3DBaseTexture9* t, uint64_t hx, uint32_t state, uint32_t tag,
                                             DWORD alphaFunc, DWORD alphaRef, DWORD wrapU, DWORD wrapV,
                                             float roughness, bool useDrawCallAlpha,
                                             float glow, const float rgb[3],
                                             const wchar_t* maskFile, const wchar_t* solidAlbedoFile) {
  if (!import_texture(t, hx)) return nullptr;
  const uint32_t intensityQ = static_cast<uint32_t>(std::lround((std::max)(0.0f, glow) * 1000.0f));
  const uint32_t roughnessQ = static_cast<uint32_t>(std::lround(std::clamp(roughness, 0.0f, 1.0f) * 100.0f));
  const auto c8 = [](float v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
  const uint32_t rgbPack = (c8(rgb[0]) << 16) | (c8(rgb[1]) << 8) | c8(rgb[2]);
  const std::wstring maskStr = (glow > 0.001f && maskFile && maskFile[0]) ? std::wstring(maskFile) : std::wstring();
  const std::wstring solidStr = (solidAlbedoFile && solidAlbedoFile[0]) ? std::wstring(solidAlbedoFile) : std::wstring();

  // Without UpdateMaterial, key by full quantized state so each look gets its own handle.
  const DynMaterialKey dk = { hx, state, g_hasUpdateMat ? tag : (tag ^ (intensityQ * 2654435761u) ^ rgbPack) };
  DynMaterialEntry& e = g_dynMaterials[dk];
  const bool needCreate = (!e.h && !e.failed);
  const bool changed = needCreate || e.intensityQ != intensityQ || e.roughnessQ != roughnessQ ||
                       e.rgbPack != rgbPack || e.maskFile != maskStr || e.solidAlbedoFile != solidStr;
  if (!changed) return e.failed ? nullptr : e.h;

  wchar_t importPath[24];
  swprintf_s(importPath, L"0x%016llX", import_hash(hx));
  const wchar_t* albedoPath = !solidStr.empty() ? solidStr.c_str() : importPath;
  const wchar_t* emissivePath = glow > 0.001f ? (!maskStr.empty() ? maskStr.c_str() : importPath) : L"";

  remixapi_AssetKeyEXT ak = {};
  ak.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
  ak.key = hx;
  remixapi_MaterialInfoOpaqueEXT op = {};
  op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  op.pNext = &ak;
  op.roughnessTexture = L"";
  op.metallicTexture = L"";
  op.albedoConstant = { 1.0f, 1.0f, 1.0f };
  op.opacityConstant = 1.0f;
  op.roughnessConstant = roughness;
  op.heightTexture = L"";
  op.alphaTestType = 7;
  if (alphaFunc >= D3DCMP_NEVER && alphaFunc < D3DCMP_ALWAYS) {
    op.alphaTestType = static_cast<int>(alphaFunc) - 1;
    op.alphaReferenceValue = static_cast<uint8_t>(alphaRef & 0xFF);
  }
  op.useDrawCallAlphaState = useDrawCallAlpha ? 1 : 0;
  op.enableDlssControlMask = 1;
  op.dlssControlMaskIntensity = 1.0f;
  op.dlssControlMaskToneStrength = 0.3f;
  op.dlssControlMaskStructuralStrength = 0.7f;

  remixapi_MaterialInfo mi = {};
  mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  mi.pNext = &op;
  if (needCreate) {
    const uint64_t hk = rbrrtx_xxh3(&dk, sizeof(dk));
    e.runtimeHash = 0x524252444D000000ull ^ hk ^ (hk >> 23);   // "RBRDM"
    if (!e.runtimeHash) e.runtimeHash = 1;
  }
  mi.hash = e.runtimeHash;
  mi.albedoTexture = albedoPath;
  mi.normalTexture = L"";
  mi.tangentTexture = L"";
  mi.emissiveTexture = emissivePath;
  mi.emissiveIntensity = glow > 0.001f ? glow : 0.0f;
  mi.emissiveColorConstant = { rgb[0], rgb[1], rgb[2] };
  mi.filterMode = 1;
  mi.wrapModeU = wrap_mode(wrapU);
  mi.wrapModeV = wrap_mode(wrapV);

  if (needCreate) {
    if (g_createMat(&mi, &e.h) != REMIXAPI_ERROR_CODE_SUCCESS || !e.h) {
      e.h = nullptr;
      e.failed = true;
      return nullptr;
    }
    e.failed = false;
  } else if (e.h && g_updateMat) {
    mi.hash = 0;                                       // let runtime accept handle without hash mismatch
    if (g_updateMat(e.h, &mi) == REMIXAPI_ERROR_CODE_SUCCESS) {
      ++g_matUpdated;
    }
  }
  e.intensityQ = intensityQ;
  e.roughnessQ = roughnessQ;
  e.rgbPack = rgbPack;
  e.maskFile = maskStr;
  e.solidAlbedoFile = solidStr;
  return e.h;
}

float half_to_float(uint16_t h) {
  const uint32_t e = (h >> 10) & 0x1F, mt = h & 0x3FF, sgn = (h & 0x8000u) << 16;
  const uint32_t f = e == 0 ? sgn : sgn | ((e + 112) << 23) | (mt << 13);
  float r;
  std::memcpy(&r, &f, 4);
  return r;
}

int build_vertices(const MeshKey& k, std::vector<remixapi_HardcodedVertex>& out, std::vector<uint32_t>& idx,
                   float c[3], float& r, bool smoothObj) {
  IDirect3DVertexDeclaration9* decl = static_cast<IDirect3DVertexDeclaration9*>(const_cast<void*>(k.decl));
  D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
  UINT n = MAXD3DDECLLENGTH + 1;
  if (FAILED(decl->lpVtbl->GetDeclaration(decl, el, &n))) return 2;
  int posOff = -1, uvOff = -1, uvType = -1, colOff = -1, norOff = -1, uvStream = 0, colStream = 0;
  for (UINT i = 0; i < n && el[i].Stream != 0xFF; ++i) {
    if (el[i].UsageIndex != 0) continue;
    const int st = el[i].Stream;
    const bool readable = st == 0 || (st == 1 && k.s1) || (st == 2 && k.s2);
    if (el[i].Usage == D3DDECLUSAGE_POSITION) {
      if (el[i].Stream != 0 || (el[i].Type != D3DDECLTYPE_FLOAT3 && el[i].Type != D3DDECLTYPE_FLOAT4)) return 2;
      posOff = el[i].Offset;
    } else if (el[i].Usage == D3DDECLUSAGE_TEXCOORD && readable) {
      uvOff = el[i].Offset; uvType = el[i].Type; uvStream = st;
    } else if (el[i].Usage == D3DDECLUSAGE_COLOR && readable && el[i].Type == D3DDECLTYPE_D3DCOLOR) {
      colOff = el[i].Offset; colStream = st;
    } else if (el[i].Usage == D3DDECLUSAGE_NORMAL && el[i].Stream == 0 && el[i].Type == D3DDECLTYPE_FLOAT3) {
      norOff = el[i].Offset;
    }
  }
  if (posOff < 0 || uvOff < 0 || (uvType != D3DDECLTYPE_FLOAT2 && uvType != D3DDECLTYPE_FLOAT3 &&
      uvType != D3DDECLTYPE_FLOAT4 && uvType != D3DDECLTYPE_FLOAT16_2)) return 2;
  IDirect3DVertexBuffer9* vb = static_cast<IDirect3DVertexBuffer9*>(const_cast<void*>(k.vb));
  IDirect3DIndexBuffer9* ib = static_cast<IDirect3DIndexBuffer9*>(const_cast<void*>(k.ib));
  D3DVERTEXBUFFER_DESC vd = {};
  D3DINDEXBUFFER_DESC id = {};
  if (FAILED(vb->lpVtbl->GetDesc(vb, &vd)) || FAILED(ib->lpVtbl->GetDesc(ib, &id))) return 3;
  if ((vd.Usage & D3DUSAGE_DYNAMIC) || (id.Usage & D3DUSAGE_DYNAMIC)) return 3;
  const UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2;
  const UINT iStart = k.startIdx * isz, iBytes = k.prims * 3 * isz;
  const UINT first = static_cast<UINT>(k.base) + k.minIdx;
  const UINT vStart = k.offset + first * k.stride, vBytes = k.numV * k.stride;
  if (iStart + iBytes > id.Size || vStart + vBytes > vd.Size || k.numV == 0) return 3;
  std::vector<uint32_t> src(static_cast<size_t>(k.prims) * 3);
  void* p = nullptr;
  if (FAILED(ib->lpVtbl->Lock(ib, iStart, iBytes, &p, D3DLOCK_READONLY)) || !p) return 3;
  for (size_t i = 0; i < src.size(); ++i) {
    const uint32_t v = isz == 4 ? static_cast<const uint32_t*>(p)[i] : static_cast<const uint16_t*>(p)[i];
    src[i] = v >= k.minIdx ? v - k.minIdx : UINT32_MAX;
  }
  ib->lpVtbl->Unlock(ib);
  std::vector<uint8_t> raw(vBytes);
  if (FAILED(vb->lpVtbl->Lock(vb, vStart, vBytes, &p, D3DLOCK_READONLY)) || !p) return 3;
  std::memcpy(raw.data(), p, vBytes);
  vb->lpVtbl->Unlock(vb);
  std::vector<uint8_t> sraw[3];
  const UINT sstr[3] = { k.stride, k.s1Stride, k.s2Stride };
  for (int st = 1; st <= 2; ++st) {
    if (uvStream != st && colStream != st) continue;
    auto* b = static_cast<IDirect3DVertexBuffer9*>(const_cast<void*>(st == 1 ? k.s1 : k.s2));
    const UINT so = (st == 1 ? k.s1Off : k.s2Off) + first * sstr[st], sn = k.numV * sstr[st];
    D3DVERTEXBUFFER_DESC sd = {};
    if (!sstr[st] || FAILED(b->lpVtbl->GetDesc(b, &sd)) || (sd.Usage & D3DUSAGE_DYNAMIC) || so + sn > sd.Size) return 3;
    if (FAILED(b->lpVtbl->Lock(b, so, sn, &p, D3DLOCK_READONLY)) || !p) return 3;
    sraw[st].assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + sn);
    b->lpVtbl->Unlock(b);
  }
  const uint8_t* const sbase[3] = { raw.data(), sraw[1].data(), sraw[2].data() };

  std::vector<remixapi_HardcodedVertex> verts(k.numV);
  float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
  for (UINT i = 0; i < k.numV; ++i) {
    const uint8_t* v = raw.data() + static_cast<size_t>(i) * k.stride;
    remixapi_HardcodedVertex& o = verts[i];
    std::memcpy(o.position, v + posOff, 12);
    const uint8_t* uv = sbase[uvStream] + static_cast<size_t>(i) * sstr[uvStream] + uvOff;
    if (uvType == D3DDECLTYPE_FLOAT16_2) {
      uint16_t h[2];
      std::memcpy(h, uv, 4);
      o.texcoord[0] = half_to_float(h[0]); o.texcoord[1] = half_to_float(h[1]);
    } else {
      std::memcpy(o.texcoord, uv, 8);
    }
    o.color = 0xFFFFFFFFu;
    if (colOff >= 0) std::memcpy(&o.color, sbase[colStream] + static_cast<size_t>(i) * sstr[colStream] + colOff, 4);
    if (norOff >= 0) std::memcpy(o.normal, v + norOff, 12);
    for (int a = 0; a < 3; ++a) { lo[a] = (std::min)(lo[a], o.position[a]); hi[a] = (std::max)(hi[a], o.position[a]); }
  }
  for (int a = 0; a < 3; ++a) c[a] = 0.5f * (lo[a] + hi[a]);
  r = 0.5f * std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) + (hi[2] - lo[2]) * (hi[2] - lo[2]));

  auto face = [&](const remixapi_HardcodedVertex& a, const remixapi_HardcodedVertex& b, const remixapi_HardcodedVertex& d, float nrm[3]) {
    const float e1[3] = { b.position[0] - a.position[0], b.position[1] - a.position[1], b.position[2] - a.position[2] };
    const float e2[3] = { d.position[0] - a.position[0], d.position[1] - a.position[1], d.position[2] - a.position[2] };
    nrm[0] = e1[1] * e2[2] - e1[2] * e2[1];
    nrm[1] = e1[2] * e2[0] - e1[0] * e2[2];
    nrm[2] = e1[0] * e2[1] - e1[1] * e2[0];
  };
  auto unit = [](float v[3]) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-12f) { v[0] /= l; v[1] /= l; v[2] /= l; } else { v[0] = 0; v[1] = 1; v[2] = 0; }
  };
  out.clear();
  idx.clear();
  if (smoothObj && norOff >= 0) {
    for (size_t t = 0; t + 2 < src.size(); t += 3) {
      if (src[t] >= k.numV || src[t + 1] >= k.numV || src[t + 2] >= k.numV) continue;
      idx.push_back(src[t]); idx.push_back(src[t + 1]); idx.push_back(src[t + 2]);
    }
    for (auto& v : verts) unit(v.normal);
    out.swap(verts);
  } else if (g_flat && !smoothObj) {
    out.reserve(src.size());
    idx.reserve(src.size());
    for (size_t t = 0; t + 2 < src.size(); t += 3) {
      if (src[t] >= k.numV || src[t + 1] >= k.numV || src[t + 2] >= k.numV) continue;
      remixapi_HardcodedVertex a = verts[src[t]], b = verts[src[t + 1]], d = verts[src[t + 2]];
      float nrm[3];
      face(a, b, d, nrm);
      unit(nrm);
      for (remixapi_HardcodedVertex* v : { &a, &b, &d }) {
        std::memcpy(v->normal, nrm, 12);
        idx.push_back(static_cast<uint32_t>(out.size()));
        out.push_back(*v);
      }
    }
  } else {
    for (auto& v : verts) v.normal[0] = v.normal[1] = v.normal[2] = 0.0f;
    for (size_t t = 0; t + 2 < src.size(); t += 3) {
      if (src[t] >= k.numV || src[t + 1] >= k.numV || src[t + 2] >= k.numV) continue;
      float nrm[3];
      face(verts[src[t]], verts[src[t + 1]], verts[src[t + 2]], nrm);
      for (int j = 0; j < 3; ++j)
        for (int a = 0; a < 3; ++a) verts[src[t + j]].normal[a] += nrm[a];
      idx.push_back(src[t]); idx.push_back(src[t + 1]); idx.push_back(src[t + 2]);
    }
    for (auto& v : verts) unit(v.normal);
    out.swap(verts);
  }
  return idx.empty() ? 7 : -1;
}

void queue_visibility(PlacementInstance& p, bool visible) {
  if (!p.inst || p.visible == visible) return;
  p.visible = visible;
  remixapi_RetainedInstanceUpdate u = {};
  u.handle = p.inst;
  u.flags = REMIXAPI_RETAINED_UPDATE_VISIBILITY;
  u.visible = visible ? 1 : 0;
  g_updates.push_back(u);
  if (visible) { ++g_visibleCount; ++g_shown; } else { --g_visibleCount; ++g_hidden; }
}

void queue_transform_and_show(PlacementInstance& p, const float xf[3][4], bool show, bool exactTransform,
                              const float localC[3], float localR) {
  if (!p.inst) return;
  const bool moved = !transform_within_deadband(p.lastTransform, xf, exactTransform);
  const bool visChange = show && !p.visible;
  if (!moved && !visChange) return;
  remixapi_RetainedInstanceUpdate u = {};
  u.handle = p.inst;
  if (moved) {
    u.flags |= REMIXAPI_RETAINED_UPDATE_TRANSFORM;
    std::memcpy(u.transform.matrix, xf, sizeof(float) * 12);
    std::memcpy(p.lastTransform, xf, sizeof(float) * 12);
    transform_sphere(localC, localR, xf, p.worldC, p.worldR);
    ++g_moved;
  }
  if (visChange) {
    u.flags |= REMIXAPI_RETAINED_UPDATE_VISIBILITY;
    u.visible = 1;
    p.visible = true;
    ++g_visibleCount;
    ++g_shown;
  }
  g_updates.push_back(u);
}

void flush_updates() {
  if (g_updates.empty() || !g_updateInst) { g_updates.clear(); return; }
  for (size_t i = 0; i < g_updates.size(); i += 512)
    g_updateInst(g_updates.data() + i, static_cast<uint32_t>((std::min)(g_updates.size() - i, size_t(512))));
  g_updates.clear();
}

void release_mesh_handle(MeshRecord& rec) {
  if (!rec.mesh) return;
  if (rec.sharedHandle) {
    auto sit = g_sharedMeshes.find(rec.contentHash);
    if (sit != g_sharedMeshes.end()) {
      if (sit->second.refs > 1) {
        --sit->second.refs;
      } else {
        if (g_destroyMesh) g_destroyMesh(sit->second.handle);
        g_sharedMeshes.erase(sit);
      }
    }
  } else {
    if (g_destroyMesh) g_destroyMesh(rec.mesh);
  }
  rec.mesh = nullptr;
}

void destroy_mesh_record(MeshRecord& rec) {
  std::vector<uint64_t> insts;
  insts.reserve(rec.placements.size());
  for (auto& p : rec.placements) {
    if (p.inst) {
      insts.push_back(p.inst);
      --g_live;
      if (p.visible) --g_visibleCount;
      p.inst = 0;
      p.visible = false;
    }
  }
  if (!insts.empty() && g_destroyInst) {
    for (size_t i = 0; i < insts.size(); i += 512)
      g_destroyInst(insts.data() + i, static_cast<uint32_t>((std::min)(insts.size() - i, size_t(512))));
  }
  rec.placements.clear();
  release_mesh_handle(rec);
}

void watch_buffer(const void* buf, bool isCar) {
  if (!buf) return;
  auto& wi = g_bufWrites[buf];
  if (isCar) wi.isCarClass = true;
  if (g_watched.insert(buf).second) {
    rbrrtx_watch_buffer_writes(const_cast<void*>(buf), nullptr);
  }
}

void watch_ib(const void* ib, bool isCar) {
  if (!ib) return;
  auto& wi = g_bufWrites[ib];
  if (isCar) wi.isCarClass = true;
  if (g_watched.insert(ib).second) {
    rbrrtx_watch_buffer_writes(nullptr, const_cast<void*>(ib));
  }
}

// Gather extra streams (1 & 2) referenced by the vertex declaration.
void gather_extra_streams(IDirect3DDevice9* dev, IDirect3DVertexDeclaration9* decl, MeshKey& k,
                          IDirect3DVertexBuffer9* sb[3]) {
  sb[0] = sb[1] = sb[2] = nullptr;
  if (!decl) return;
  D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
  UINT n = MAXD3DDECLLENGTH + 1;
  bool uses[3] = {};
  if (SUCCEEDED(decl->lpVtbl->GetDeclaration(decl, el, &n))) {
    for (UINT i = 0; i < n && el[i].Stream != 0xFF; ++i)
      if (el[i].Stream == 1 || el[i].Stream == 2) uses[el[i].Stream] = true;
  }
  for (int st = 1; st <= 2; ++st) {
    if (!uses[st]) continue;
    UINT so = 0, ss = 0;
    dev->lpVtbl->GetStreamSource(dev, st, &sb[st], &so, &ss);
    if (!sb[st]) continue;
    if (st == 1) { k.s1 = sb[1]; k.s1Gen = g_gen[sb[1]]; k.s1Off = so; k.s1Stride = ss; }
    else { k.s2 = sb[2]; k.s2Gen = g_gen[sb[2]]; k.s2Off = so; k.s2Stride = ss; }
  }
}

bool create_or_refresh_mesh(const MeshKey& k, MeshRecord& rec, IDirect3DBaseTexture9* tex, uint64_t hx,
                            DWORD alphaFunc, DWORD alphaRef, DWORD wrapU, DWORD wrapV,
                            float roughness, bool useDrawCallAlpha, bool isRefresh,
                            IDirect3DVertexBuffer9* vb, IDirect3DIndexBuffer9* ib,
                            IDirect3DVertexBuffer9* sb[3], bool* outHandleChanged = nullptr) {
  if (outHandleChanged) *outHandleChanged = false;
  std::vector<remixapi_HardcodedVertex> verts;
  std::vector<uint32_t> idx;
  int why = -1;
  if (!hx) why = 0;
  else if (tex->lpVtbl->GetType(tex) != D3DRTYPE_TEXTURE) why = 1;
  else {
    why = build_vertices(k, verts, idx, rec.localC, rec.localR, k.smooth != 0);
  }
  if (why < 0 && !isRefresh) {
    rec.baseMat = base_material_for(tex, hx, k.matState, alphaFunc, alphaRef, wrapU, wrapV, roughness, useDrawCallAlpha);
    if (!rec.baseMat) why = g_textures.count(hx) && !g_textures[hx] ? 1 : 4;
  }
  if (why >= 0) {
    if (!isRefresh) {
      ++g_refused[why];
      if (g_refused[why] <= 5)
        wlog(L"api world: draw with texture %016llX (%u vertices, cls %d) stays D3D9: %s", hx, k.numV, static_cast<int>(k.cls), kRefuse[why]);
    }
    return false;
  }

  const uint64_t contentHash = compute_mesh_content_hash(
      verts.empty() ? nullptr : verts[0].position,
      verts.empty() ? nullptr : verts[0].texcoord,
      verts.size(), sizeof(remixapi_HardcodedVertex),
      idx.data(), idx.size(), hx, k.matState, k.smooth != 0,
      [](const void* data, size_t size) -> uint64_t { return rbrrtx_xxh3(data, size); });

  const bool allowShare = !isRefresh && !is_car_deformable_class(rec.cls);
  if (allowShare) {
    auto sit = g_sharedMeshes.find(contentHash);
    if (sit != g_sharedMeshes.end() && sit->second.handle) {
      rec.mesh = sit->second.handle;
      rec.runtimeMeshHash = sit->second.runtimeHash;
      rec.contentHash = contentHash;
      rec.sharedHandle = true;
      ++sit->second.refs;
      ++g_dedupHits;
      return true;
    }
  }

  // If refreshing a shared mesh, detach from g_sharedMeshes first so we never corrupt other sharers
  // or leak refcounts when rec.contentHash changes.
  bool useRefreshExt = isRefresh;
  bool detachedNewHandle = false;
  uint64_t targetRuntimeHash = rec.runtimeMeshHash;
  if (isRefresh && rec.sharedHandle) {
    auto sit = g_sharedMeshes.find(rec.contentHash);
    if (sit != g_sharedMeshes.end() && sit->second.refs > 1) {
      --sit->second.refs;
      rec.sharedHandle = false;
      targetRuntimeHash = 0x5242525757000000ull + ++g_meshSerial;
      if (!targetRuntimeHash) targetRuntimeHash = 1;
      useRefreshExt = false;
      detachedNewHandle = true;
    } else {
      if (sit != g_sharedMeshes.end()) g_sharedMeshes.erase(sit);
      rec.sharedHandle = false;
    }
  }

  remixapi_MeshInfoSurfaceTriangles sf = {};
  sf.vertices_values = verts.data();
  sf.vertices_count = verts.size();
  sf.indices_values = idx.data();
  sf.indices_count = idx.size();
  sf.material = rec.baseMat;

  remixapi_AssetKeyEXT ak = {};
  ak.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
  ak.key = contentHash;

  remixapi_MeshInfoRefreshGeometryEXT refreshExt = {};
  refreshExt.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO_REFRESH_GEOMETRY_EXT;
  refreshExt.pNext = &ak;

  remixapi_MeshInfo mi = {};
  mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  mi.pNext = useRefreshExt ? static_cast<void*>(&refreshExt) : static_cast<void*>(&ak);
  if (isRefresh) {
    rec.runtimeMeshHash = targetRuntimeHash;
    mi.hash = targetRuntimeHash;
  } else {
    rec.runtimeMeshHash = allowShare ? (0x5242525700000000ull ^ contentHash) : (0x5242525757000000ull + ++g_meshSerial);
    if (!rec.runtimeMeshHash) rec.runtimeMeshHash = 1;
    mi.hash = rec.runtimeMeshHash;
  }
  mi.surfaces_values = &sf;
  mi.surfaces_count = 1;

  // IMPORTANT: RefreshGeometryEXT MUST go through CreateMesh (CreateMeshBatched skips live handles in the runtime).
  remixapi_MeshHandle outHandle = nullptr;
  remixapi_ErrorCode err = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  if (useRefreshExt || !g_createMeshBatched) {
    err = g_createMesh(&mi, &outHandle);
  } else {
    err = g_createMeshBatched(&mi, &outHandle);
  }
  if (err != REMIXAPI_ERROR_CODE_SUCCESS || !outHandle) {
    if (!isRefresh) ++g_refused[5];
    return false;
  }

  rec.mesh = outHandle;
  rec.contentHash = contentHash;
  rec.needsRefresh = false;
  if (isRefresh) {
    if (outHandleChanged) *outHandleChanged = detachedNewHandle;
    ++g_refreshed;
    return true;
  }

  if (allowShare) {
    rec.sharedHandle = true;
    g_sharedMeshes[contentHash] = { outHandle, rec.runtimeMeshHash, 1 };
  }
  const bool isCar = is_car_deformable_class(rec.cls);
  watch_buffer(vb, isCar);
  watch_ib(ib, isCar);
  for (int st = 1; st <= 2; ++st)
    if (sb[st]) watch_buffer(sb[st], isCar);
  ++g_built;
  ++g_builtFrame;
  g_vertsFrame += static_cast<unsigned>(verts.size());
  g_sentMB += (verts.size() * sizeof(remixapi_HardcodedVertex) + idx.size() * 4) / 1048576.0;
  return true;
}

void update_placement_desc(const MeshRecord& rec, PlacementInstance& p, const float xf[3][4],
                           const BlendState& blend, remixapi_MaterialHandle matOverride) {
  if (!p.inst || !g_updateInstOne) return;
  remixapi_InstanceInfoBlendEXT bl = {};
  fill_blend_ext(blend, bl);
  remixapi_InstanceInfoObjectPickingEXT pk = {};
  pk.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_OBJECT_PICKING_EXT;
  pk.pNext = &bl;
  pk.objectPickingValue = p.pickingId;
  remixapi_InstanceInfoMaterialOverrideEXT mo = {};
  void* head = &pk;
  if (g_hasMatOverride && matOverride != nullptr) {
    mo.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT;
    mo.pNext = head;
    mo.material = matOverride;
    head = &mo;
  }
  remixapi_InstanceInfo ii = {};
  ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  ii.pNext = head;
  ii.mesh = rec.mesh;
  ii.doubleSided = blend.doubleSided;
  if (is_dynamic_class(rec.cls)) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ANTI_CULLING;
  std::memcpy(ii.transform.matrix, xf, sizeof(float) * 12);
  g_updateInstOne(p.inst, &ii);
  std::memcpy(p.lastTransform, xf, sizeof(float) * 12);
  transform_sphere(rec.localC, rec.localR, xf, p.worldC, p.worldR);
  p.blend = blend;
  p.matOverride = matOverride;
}

bool create_or_update_placement(MeshRecord& rec, const float xf[3][4], bool exactTransform,
                                const BlendState& blend, remixapi_MaterialHandle matOverride,
                                unsigned passSlot) {
  const float worldPos[3] = { xf[0][3], xf[1][3], xf[2][3] };
  // Static/prop classes only match an existing visible slot within a tight radius so off-screen props behind the
  // camera are never stolen and teleported across the stage; IO props allow 6 m (knockable rigid bodies).
  const float maxVisDistSq = is_dynamic_class(rec.cls) ? 1e30f
                           : (rec.cls == RBR_WC_IO) ? 36.0f
                           : 0.25f;
  // Match against existing placements with the same passSlot.
  std::vector<PlacementSlotView> views;
  std::vector<size_t> mapIdx;
  views.reserve(rec.placements.size());
  mapIdx.reserve(rec.placements.size());
  for (size_t i = 0; i < rec.placements.size(); ++i) {
    if (rec.placements[i].passSlot != passSlot) continue;
    PlacementSlotView v;
    v.claimedFrame = rec.placements[i].seen;
    v.visible = rec.placements[i].visible;
    v.pos[0] = rec.placements[i].lastTransform[0][3];
    v.pos[1] = rec.placements[i].lastTransform[1][3];
    v.pos[2] = rec.placements[i].lastTransform[2][3];
    views.push_back(v);
    mapIdx.push_back(i);
  }
  const int picked = views.empty() ? -1 : pick_placement_slot(views.data(), views.size(), g_frame, worldPos, maxVisDistSq);
  if (picked >= 0) {
    PlacementInstance& p = rec.placements[mapIdx[picked]];
    p.seen = g_frame;
    const bool needDescUpdate = (p.blend != blend) || (p.matOverride != matOverride);
    if (needDescUpdate && g_updateInstOne) {
      update_placement_desc(rec, p, xf, blend, matOverride);
      if (!p.visible) queue_visibility(p, true);
    } else {
      queue_transform_and_show(p, xf, true, exactTransform, rec.localC, rec.localR);
    }
    return true;
  }

  // Create a new retained placement instance.
  const uint32_t pickId = 0x40000000u | (++g_pickSerial & 0x3FFFFFFFu);
  remixapi_InstanceInfoBlendEXT bl = {};
  fill_blend_ext(blend, bl);
  remixapi_InstanceInfoObjectPickingEXT pk = {};
  pk.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_OBJECT_PICKING_EXT;
  pk.pNext = &bl;
  pk.objectPickingValue = pickId;
  remixapi_InstanceInfoMaterialOverrideEXT mo = {};
  void* head = &pk;
  if (g_hasMatOverride && matOverride != nullptr) {
    mo.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT;
    mo.pNext = head;
    mo.material = matOverride;
    head = &mo;
  }
  remixapi_InstanceInfo ii = {};
  ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  ii.pNext = head;
  ii.mesh = rec.mesh;
  ii.doubleSided = blend.doubleSided;
  if (is_dynamic_class(rec.cls)) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ANTI_CULLING;
  std::memcpy(ii.transform.matrix, xf, sizeof(float) * 12);

  uint64_t handle = 0;
  const remixapi_ErrorCode err = g_createInst(&ii, 1, &handle);
  if (err != REMIXAPI_ERROR_CODE_SUCCESS || !handle) {
    ++g_refused[5];
    return false;
  }
  PlacementInstance p;
  p.inst = handle;
  p.pickingId = pickId;
  p.passSlot = passSlot;
  p.visible = true;
  p.seen = g_frame;
  std::memcpy(p.lastTransform, xf, sizeof(float) * 12);
  transform_sphere(rec.localC, rec.localR, xf, p.worldC, p.worldR);
  p.matOverride = matOverride;
  p.blend = blend;
  rec.placements.push_back(p);
  ++g_live;
  ++g_visibleCount;
  return true;
}

// Fallback DrawInstance helper when running on an older bridge without Retained exports.
bool draw_instance_immediate(remixapi_MeshHandle mesh, const float xf[3][4], const BlendState& blend,
                             remixapi_MaterialHandle matOverride, bool ignoreAntiCull) {
  if (!g_drawInst || !mesh) return false;
  remixapi_InstanceInfoBlendEXT bl = {};
  fill_blend_ext(blend, bl);
  remixapi_InstanceInfoMaterialOverrideEXT mo = {};
  void* head = &bl;
  if (g_hasMatOverride && matOverride != nullptr) {
    mo.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT;
    mo.pNext = head;
    mo.material = matOverride;
    head = &mo;
  }
  remixapi_InstanceInfo ii = {};
  ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  ii.pNext = head;
  ii.mesh = mesh;
  ii.doubleSided = blend.doubleSided;
  if (ignoreAntiCull) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ANTI_CULLING;
  std::memcpy(ii.transform.matrix, xf, sizeof(float) * 12);
  return g_drawInst(&ii) == REMIXAPI_ERROR_CODE_SUCCESS;
}

// Core unified draw submission path for all Retained classes.
bool submit_draw(IDirect3DDevice9* dev, const RbrWorldDraw& d, const float* world,
                 IDirect3DBaseTexture9* overrideTex, float roughness, bool useDrawCallAlpha,
                 const BlendState* explicitBlend, remixapi_MaterialHandle* outOverrideMat,
                 const RbrEmitGlow* emitGlow, const float* lampGlowRgb, float lampGlow,
                 const wchar_t* lampEmissiveFile, unsigned passSlot, const float nudge[3]) {
  const bool retainedPath = class_enabled_now(d.cls);
  const bool fallbackObjPath = !g_avail && g_availObjects && g_active &&
                               (d.cls == RBR_WC_LAMP || d.cls == RBR_WC_DRIVER || d.cls == RBR_WC_GLASS);
  if (!retainedPath && !fallbackObjPath) return false;

  DWORD blendEn = FALSE, at = FALSE, func = D3DCMP_ALWAYS, ref = 0, cull = D3DCULL_CCW;
  DWORD wu = D3DTADDRESS_WRAP, wv = D3DTADDRESS_WRAP;
  DWORD srcB = D3DBLEND_ONE, dstB = D3DBLEND_ZERO;
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blendEn);
  if (blendEn && !d.allowBlend && !explicitBlend) return false;
  if (blendEn) {
    dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &srcB);
    dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dstB);
  }
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &at);
  if (at) {
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAFUNC, &func);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAREF, &ref);
  } else {
    func = D3DCMP_ALWAYS;
  }
  dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE, &cull);
  dev->lpVtbl->GetSamplerState(dev, 0, D3DSAMP_ADDRESSU, &wu);
  dev->lpVtbl->GetSamplerState(dev, 0, D3DSAMP_ADDRESSV, &wv);

  IDirect3DVertexBuffer9* vb = nullptr;
  IDirect3DIndexBuffer9* ib = nullptr;
  IDirect3DVertexDeclaration9* decl = nullptr;
  IDirect3DBaseTexture9* tex = nullptr;
  UINT offset = 0, stride = 0;
  dev->lpVtbl->GetStreamSource(dev, 0, &vb, &offset, &stride);
  dev->lpVtbl->GetIndices(dev, &ib);
  dev->lpVtbl->GetVertexDeclaration(dev, &decl);
  if (overrideTex) { tex = overrideTex; tex->lpVtbl->AddRef(tex); }
  else dev->lpVtbl->GetTexture(dev, 0, &tex);

  IDirect3DVertexBuffer9* sb[3] = {};
  MeshKey k = {};
  k.vb = vb; k.ib = ib; k.decl = decl;
  k.vbGen = vb ? g_gen[vb] : 0;
  k.ibGen = ib ? g_gen[ib] : 0;
  k.offset = offset; k.stride = stride;
  k.base = d.base; k.minIdx = d.minIdx; k.numV = d.numV; k.startIdx = d.startIdx; k.prims = d.prims;
  gather_extra_streams(dev, decl, k, sb);

  const bool bufDemoted = (vb && g_dynamic.count(vb)) || (ib && g_dynamic.count(ib)) ||
                          (sb[1] && g_dynamic.count(sb[1])) || (sb[2] && g_dynamic.count(sb[2]));
  const uint64_t hx = tex ? rbrrtx_texture_hash(tex) : 0;
  // For car lamps with atlas swaps (unlit <-> _lit), keep ONE MeshKey independent of the swapped texture
  // when MaterialOverrideEXT is available so we never duplicate the mesh/BLAS on lamp toggle.
  const bool keepSingleLampMesh = (d.cls == RBR_WC_LAMP && g_hasMatOverride);
  k.baseTexHash = keepSingleLampMesh ? 0ull : hx;
  // When useDrawCallAlpha is true (car glass split, car lamps, blended car parts), InstanceInfoBlendEXT owns
  // alpha test & blend so both glass split passes (stickers + blended glass) share ONE MeshRecord / ONE BLAS.
  k.matState = useDrawCallAlpha
                 ? (((wu & 0x7) << 14) | ((wv & 0x7) << 17))
                 : ((func & 0xF) | ((ref & 0xFF) << 4) | ((wu & 0x7) << 14) | ((wv & 0x7) << 17));
  k.smooth = (is_local_space_class(d.cls) ? 1u : 0u);
  k.cls = static_cast<uint8_t>(d.cls);

  bool took = false;
  if (!bufDemoted && vb && ib && decl && tex && stride && hx) {
    auto it = g_meshes.find(k);
    const bool isDynamic = is_dynamic_class(d.cls);
    const bool underBudget = isDynamic || (g_builtFrame < g_maxBuilds && g_vertsFrame < g_maxVerts);
    if (it == g_meshes.end() && underBudget) {
      MeshRecord& rec = g_meshes[k];
      rec.cls = d.cls;
      rec.failed = true;
      const DWORD matAlphaFunc = useDrawCallAlpha ? D3DCMP_ALWAYS : func;
      const DWORD matAlphaRef = useDrawCallAlpha ? 0u : ref;
      if (create_or_refresh_mesh(k, rec, tex, hx, matAlphaFunc, matAlphaRef, wu, wv, roughness, useDrawCallAlpha, false, vb, ib, sb)) {
        rec.failed = false;
      }
      it = g_meshes.find(k);
    }
    if (it != g_meshes.end() && !it->second.failed && it->second.mesh) {
      MeshRecord& rec = it->second;
      if (rec.needsRefresh) {
        const DWORD matAlphaFunc = useDrawCallAlpha ? D3DCMP_ALWAYS : func;
        const DWORD matAlphaRef = useDrawCallAlpha ? 0u : ref;
        bool handleChanged = false;
        if (create_or_refresh_mesh(k, rec, tex, hx, matAlphaFunc, matAlphaRef, wu, wv, roughness, useDrawCallAlpha,
                                   true, vb, ib, sb, &handleChanged) && handleChanged) {
          for (auto& pl : rec.placements) {
            update_placement_desc(rec, pl, pl.lastTransform, pl.blend, pl.matOverride);
          }
        }
      }

      // Compute transform
      float xf[3][4];
      if (world) d3d_world_to_remix(world, xf, nudge);
      else identity_3x4(xf);

      // Compute blend state
      BlendState bs = {};
      if (explicitBlend) {
        bs = *explicitBlend;
      } else {
        bs.alphaTestEnabled = useDrawCallAlpha ? (at ? 1 : 0) : 0;
        bs.alphaTestRef = static_cast<uint8_t>(ref & 0xFF);
        bs.alphaTestOp = (useDrawCallAlpha && at && func >= D3DCMP_NEVER && func <= D3DCMP_ALWAYS)
                           ? static_cast<uint8_t>(func - 1) : 7;
        bs.alphaBlendEnabled = blendEn ? 1 : 0;
        bs.srcColor = blendEn ? static_cast<uint8_t>(blend_factor(srcB)) : 1;
        bs.dstColor = blendEn ? static_cast<uint8_t>(blend_factor(dstB)) : 0;
        bs.colorOp = 0;
        const bool isWorldLitVert = (d.cls == RBR_WC_STATIC || d.cls == RBR_WC_FOLIAGE ||
                                     d.cls == RBR_WC_PROP || d.cls == RBR_WC_IO || d.cls == RBR_WC_DRIVER);
        bs.colorArg1 = 1;
        bs.colorArg2 = isWorldLitVert ? 2 : 0;
        bs.colorTexOp = isWorldLitVert ? 3 : 1;
        bs.alphaArg1 = 1;
        bs.alphaArg2 = isWorldLitVert ? 2 : 0;
        bs.alphaTexOp = 1;
        bs.tFactor = 0xFFFFFFFFu;
        bs.srcAlpha = 1; bs.dstAlpha = 0; bs.alphaOp = 0;
        bs.writeMask = 0xF;
        bs.vertexColorBaked = isWorldLitVert ? 1 : 0;
      }
      bs.doubleSided = (cull == D3DCULL_NONE) ? 1 : 0;

      // Dynamic material override (F3 emissives, street-lamp glow, car lamps/brake discs)
      remixapi_MaterialHandle matOverride = nullptr;
      if (emitGlow && emitGlow->active && emitGlow->intensity > 0.001f) {
        matOverride = dynamic_material_for(tex, hx, k.matState, 0u, func, ref, wu, wv,
                                           roughness, useDrawCallAlpha,
                                           emitGlow->intensity, emitGlow->rgb,
                                           emitGlow->maskFile.empty() ? nullptr : emitGlow->maskFile.c_str(),
                                           emitGlow->solidAlbedoFile.empty() ? nullptr : emitGlow->solidAlbedoFile.c_str());
      } else if (d.cls == RBR_WC_LAMP) {
        // Key each car lamp/disc part separately so headlights, taillights, brake lights, and brake discs
        // sharing one car texture atlas never overwrite each other's UpdateMaterial state.
        struct LampPartKey {
          const void* vb; const void* ib; INT base; UINT minIdx, numV, startIdx, prims;
        };
        const LampPartKey lpk = { k.vb, k.ib, k.base, k.minIdx, k.numV, k.startIdx, k.prims };
        const uint32_t partTag = static_cast<uint32_t>(rbrrtx_xxh3(&lpk, sizeof(lpk))) | 0x80000000u;
        const float defRgb[3] = { 1.0f, 1.0f, 1.0f };
        matOverride = dynamic_material_for(tex, hx, k.matState, partTag, func, ref, wu, wv,
                                           roughness, useDrawCallAlpha,
                                           lampGlow, lampGlowRgb ? lampGlowRgb : defRgb,
                                           lampEmissiveFile, nullptr);
      }
      if (outOverrideMat) *outOverrideMat = matOverride;

      if (retainedPath) {
        took = create_or_update_placement(rec, xf, d.exactTransform, bs, matOverride, passSlot);
      } else {
        took = draw_instance_immediate(rec.mesh, xf, bs, matOverride, is_dynamic_class(d.cls));
      }
      if (took) {
        ++g_drawnWorld;
        ++g_classDrawn[d.cls];
      }
    }
  }

  for (int st = 1; st <= 2; ++st)
    if (sb[st]) sb[st]->lpVtbl->Release(sb[st]);
  if (vb) vb->lpVtbl->Release(vb);
  if (ib) ib->lpVtbl->Release(ib);
  if (decl) decl->lpVtbl->Release(decl);
  if (tex) tex->lpVtbl->Release(tex);
  if (took) ++g_taken; else ++g_passed;
  return took;
}

}  // namespace

void rbrrtx_apiworld_init(const RbrApiExt* ext) {
  g_ext = ext;
  wchar_t path[MAX_PATH * 2];
  rbrrtx_config_path(L"RBRRTX_MATERIALS", L"materials.ini", path, MAX_PATH * 2);
  auto geti = [&](const wchar_t* key, int dflt) { return static_cast<int>(GetPrivateProfileIntW(L"api_world", key, dflt, path)); };
  g_cfgEnabled = geti(L"enabled", 1) != 0;
  g_cfgClass[RBR_WC_STATIC]  = geti(L"static", 1) != 0;
  g_cfgClass[RBR_WC_FOLIAGE] = geti(L"foliage", 1) != 0;
  g_cfgClass[RBR_WC_PROP]    = geti(L"props", 1) != 0;
  g_cfgClass[RBR_WC_IO]      = geti(L"io", 1) != 0;
  g_cfgClass[RBR_WC_CAR]     = geti(L"car", 1) != 0;
  g_cfgClass[RBR_WC_GLASS]   = geti(L"glass", 1) != 0;
  g_cfgClass[RBR_WC_LAMP]    = geti(L"lamps", 1) != 0;
  g_cfgClass[RBR_WC_DRIVER]  = geti(L"drivers", 1) != 0;
  g_flat = geti(L"flat_normals", 1) != 0;
  g_maxBuilds = static_cast<unsigned>((std::max)(1, geti(L"max_builds_per_frame", 64)));
  g_maxVerts = static_cast<unsigned>((std::max)(1000, geti(L"max_vertices_per_frame", 60000)));
  g_hideFrames = static_cast<unsigned>((std::max)(0, geti(L"hide_frames", 30)));
  wchar_t v[16] = {};
  if (GetEnvironmentVariableW(L"RBRRTX_API_WORLD", v, 16)) g_cfgEnabled = v[0] != L'0';
  g_mode = g_cfgEnabled ? 0 : 3;

  if (ext) {
    g_createMesh = reinterpret_cast<PFN_remixapi_CreateMesh>(ext->createMesh);
    g_createMeshBatched = reinterpret_cast<PFN_remixapi_CreateMeshBatched>(ext->createMeshBatched);
    g_destroyMesh = reinterpret_cast<PFN_remixapi_DestroyMesh>(ext->destroyMesh);
    g_createMat = reinterpret_cast<PFN_remixapi_CreateMaterial>(ext->createMaterial);
    g_updateMat = reinterpret_cast<PFN_remixapi_UpdateMaterial>(ext->updateMaterial);
    g_destroyMat = reinterpret_cast<PFN_remixapi_DestroyMaterial>(ext->destroyMaterial);
    g_destroyTex = reinterpret_cast<PFN_remixapi_DestroyTexture>(ext->destroyTexture);
    g_import = reinterpret_cast<PFN_remixapi_ImportD3D9Texture>(ext->importD3D9Texture);
    g_setupCamera = reinterpret_cast<PFN_remixapi_SetupCamera>(ext->setupCamera);
    g_createInstOne = reinterpret_cast<PFN_remixapi_CreateRetainedInstance>(ext->createRetainedOne);
    g_createInst = reinterpret_cast<PFN_remixapi_CreateRetainedInstances>(ext->createRetained);
    g_updateInstOne = reinterpret_cast<PFN_remixapi_UpdateRetainedInstance>(ext->updateRetainedOne);
    g_updateInst = reinterpret_cast<PFN_remixapi_UpdateRetainedInstances>(ext->updateRetained);
    g_destroyInst = reinterpret_cast<PFN_remixapi_DestroyRetainedInstances>(ext->destroyRetained);
    g_replay = reinterpret_cast<PFN_remixapi_DrawRetainedInstances>(ext->drawRetained);
    g_drawInst = reinterpret_cast<PFN_remixapi_DrawInstance>(ext->drawInstance);
    g_reqVramCompact = reinterpret_cast<PFN_remixapi_RequestVramCompaction>(ext->requestVramCompaction);
    g_reqTexVramFree = reinterpret_cast<PFN_remixapi_RequestTextureVramFree>(ext->requestTextureVramFree);
    g_getVramStats = reinterpret_cast<PFN_remixapi_GetVramStats>(ext->getVramStats);
    auto getMoVer = reinterpret_cast<PFN_remixapi_GetInstanceMaterialOverrideVersion>(ext->getInstanceMaterialOverrideVersion);
    g_hasMatOverride = getMoVer != nullptr && getMoVer() >= 1;
    g_hasUpdateMat = g_updateMat != nullptr;
  }

  const bool meshCalls = g_createMesh && g_destroyMesh && g_createMat && g_import;
  const bool retainedCalls = meshCalls && g_createInst && g_updateInst && g_destroyInst && g_replay;
  const remixapi_ErrorCode probe = meshCalls ? g_import(nullptr, 0, 0, 0, nullptr) : REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  g_availObjects = meshCalls;
  g_avail = retainedCalls;

  if (g_avail) {
    // Ensure instant visibility hide under Retained API without touching user's rtx.conf.
    rbrrtx_remix_set("rtx.retainedHiddenPolicy", "2");
  }

  wlog(L"api world (materials.ini [api_world]): %s; SetupCamera=%d CreateMeshBatched=%d UpdateMaterial=%d MaterialOverride=%d VRAM=%d; "
       L"classes static=%d foliage=%d props=%d io=%d car=%d glass=%d lamps=%d drivers=%d; "
       L"%s normals, budget %u meshes / %u verts, hide %u frames%s",
       g_mode == 3 && g_avail ? L"off at start (Alt+W cycles)"
       : g_avail ? L"ON (Retained API v2, zero-lag end-of-pass flush)"
       : g_availObjects ? L"objects/lamps ON (CreateMesh fallback; retained bridge exports unavailable)"
       : L"unavailable",
       g_setupCamera != nullptr, g_createMeshBatched != nullptr, g_hasUpdateMat, g_hasMatOverride,
       g_reqVramCompact != nullptr && g_reqTexVramFree != nullptr,
       g_cfgClass[0], g_cfgClass[1], g_cfgClass[2], g_cfgClass[3], g_cfgClass[4], g_cfgClass[5], g_cfgClass[6], g_cfgClass[7],
       g_flat ? L"flat" : L"smooth", g_maxBuilds, g_maxVerts, g_hideFrames,
       meshCalls && probe != REMIXAPI_ERROR_CODE_SUCCESS ? L" (import probe pending)" : L"");
}

bool rbrrtx_apiworld_wants(bool sway) {
  return class_enabled_now(sway ? RBR_WC_FOLIAGE : RBR_WC_STATIC);
}

bool rbrrtx_apiworld_wants_class(RbrWorldClass cls) {
  return class_enabled_now(cls);
}

void rbrrtx_apiworld_setup_camera(const float view[16], const float proj[16], bool forceCut) {
  if (!g_avail || !g_setupCamera || !view || !proj) return;
  if (g_mode == 3 || !g_active) {
    g_havePrevCam = false;
    return;
  }
  const ULONGLONG now = GetTickCount64();
  const double dt = g_prevCamTick ? static_cast<double>(now - g_prevCamTick) * 0.001 : 0.0;
  const bool cut = detect_camera_cut(g_prevV, g_prevP, view, proj, g_havePrevCam, dt, forceCut);
  std::memcpy(g_prevV, view, sizeof(g_prevV));
  std::memcpy(g_prevP, proj, sizeof(g_prevP));
  g_havePrevCam = true;
  g_prevCamTick = now;

  remixapi_CameraInfoFrameEventsEXT events = {};
  events.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_FRAME_EVENTS_EXT;
  events.flags = cut ? REMIXAPI_CAMERA_FRAME_EVENT_CAMERA_CUT : 0u;
  if (cut) ++g_camCuts;

  remixapi_CameraInfo ci = {};
  ci.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  ci.pNext = cut ? &events : nullptr;
  ci.type = REMIXAPI_CAMERA_TYPE_WORLD;
  std::memcpy(ci.view, view, sizeof(ci.view));
  std::memcpy(ci.projection, proj, sizeof(ci.projection));
  g_setupCamera(&ci);
}

bool rbrrtx_apiworld_draw(void* device, const RbrWorldDraw& d) {
  RbrWorldDraw dd = d;
  if (dd.cls == RBR_WC_STATIC && dd.sway) dd.cls = RBR_WC_FOLIAGE;
  dd.exactTransform = true;
  return submit_draw(static_cast<IDirect3DDevice9*>(device), dd, nullptr, nullptr,
                     g_roughness, false, nullptr, nullptr, dd.emitGlow, nullptr, 0.0f, nullptr, 0u, nullptr);
}

bool rbrrtx_apiworld_draw_world(void* device, const RbrWorldDraw& d, const float world[16]) {
  const float rough = (d.cls == RBR_WC_CAR) ? 0.35f : g_roughness;
  const bool useDrawAlpha = (d.cls == RBR_WC_CAR && d.allowBlend);
  return submit_draw(static_cast<IDirect3DDevice9*>(device), d, world, nullptr,
                     rough, useDrawAlpha, nullptr, nullptr, d.emitGlow, nullptr, 0.0f, nullptr, 0u, nullptr);
}

bool rbrrtx_apiworld_object(void* device, const RbrWorldDraw& d, const float world[16]) {
  RbrWorldDraw dd = d;
  dd.cls = RBR_WC_DRIVER;
  dd.exactTransform = false;
  return submit_draw(static_cast<IDirect3DDevice9*>(device), dd, world, nullptr,
                     g_roughness, false, nullptr, nullptr, nullptr, nullptr, 0.0f, nullptr, 0u, nullptr);
}

bool rbrrtx_apiworld_glass(void* device, const RbrWorldDraw& d, const float world[16], const RbrGlassApiDesc& g) {
  if (!device || !world) return false;
  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  DWORD at = FALSE, func = D3DCMP_ALWAYS, ref = 0, srcB = D3DBLEND_SRCALPHA, dstB = D3DBLEND_INVSRCALPHA;
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &at);
  if (at) { dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAFUNC, &func); dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAREF, &ref); }
  if (g.blended) {
    dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &srcB);
    dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dstB);
  }
  BlendState bs = {};
  bs.alphaTestEnabled = at ? 1 : 0;
  bs.alphaTestRef = static_cast<uint8_t>(ref & 0xFF);
  bs.alphaTestOp = (at && func >= D3DCMP_NEVER && func <= D3DCMP_ALWAYS) ? static_cast<uint8_t>(func - 1) : 7;
  bs.alphaBlendEnabled = g.blended ? 1 : 0;
  bs.srcColor = g.blended ? static_cast<uint8_t>(blend_factor(srcB)) : 1;
  bs.dstColor = g.blended ? static_cast<uint8_t>(blend_factor(dstB)) : 0;
  bs.colorOp = 0;
  bs.colorArg1 = 1; bs.colorArg2 = 0; bs.colorTexOp = 1; // SelectArg1 (Texture)
  bs.alphaArg1 = 1;
  if (g.blended && g.alphaOp == D3DTOP_ADD && g.alphaFactor > 0) {
    bs.alphaArg2 = 3; bs.alphaTexOp = 6;                 // Texture + TFactor
    bs.tFactor = (static_cast<uint32_t>(g.alphaFactor & 0xFF) << 24) | 0x00FFFFFFu;
  } else if (g.blended && g.alphaOp == D3DTOP_MODULATE) {
    bs.alphaArg2 = 3; bs.alphaTexOp = 3;                 // Texture * TFactor (RBRHUD F4 windscreen opacity)
    bs.tFactor = (static_cast<uint32_t>(g.alphaFactor & 0xFF) << 24) | 0x00FFFFFFu;
  } else {
    bs.alphaArg2 = 0; bs.alphaTexOp = 1;
    bs.tFactor = 0xFFFFFFFFu;
  }
  bs.srcAlpha = 1; bs.dstAlpha = 0; bs.alphaOp = 0;
  bs.writeMask = 0xF;
  bs.vertexColorBaked = 0;

  RbrWorldDraw dd = d;
  dd.cls = RBR_WC_GLASS;
  dd.allowBlend = true;
  dd.exactTransform = true;
  return submit_draw(dev, dd, world, nullptr, g.roughness, true, &bs, nullptr, nullptr, nullptr, 0.0f, nullptr, g.passSlot, nullptr);
}

bool rbrrtx_apiworld_lamp(void* device, const RbrWorldDraw& d, const float world[16], const RbrLampLook& look) {
  if (!device || !world) return false;
  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  DWORD blendEn = FALSE, at = FALSE, func = D3DCMP_ALWAYS, ref = 0, srcB = D3DBLEND_ONE, dstB = D3DBLEND_ZERO;
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blendEn);
  if (blendEn) {
    dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &srcB);
    dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dstB);
  }
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &at);
  if (at) { dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAFUNC, &func); dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAREF, &ref); }

  BlendState bs = {};
  bs.alphaTestEnabled = at ? 1 : 0;
  bs.alphaTestRef = static_cast<uint8_t>(ref & 0xFF);
  bs.alphaTestOp = (at && func >= D3DCMP_NEVER && func <= D3DCMP_ALWAYS) ? static_cast<uint8_t>(func - 1) : 7;
  bs.alphaBlendEnabled = blendEn ? 1 : 0;
  bs.srcColor = blendEn ? static_cast<uint8_t>(blend_factor(srcB)) : 1;
  bs.dstColor = blendEn ? static_cast<uint8_t>(blend_factor(dstB)) : 0;
  bs.colorOp = 0;
  bs.colorArg1 = 1; bs.colorArg2 = 0; bs.colorTexOp = 1;
  bs.alphaArg1 = 1;
  if (blendEn && look.alphaAdd > 0) {
    bs.alphaArg2 = 3; bs.alphaTexOp = 6;
    bs.tFactor = (static_cast<uint32_t>(look.alphaAdd & 0xFF) << 24) | 0x00FFFFFFu;
  } else {
    bs.alphaArg2 = 0; bs.alphaTexOp = 1;
    bs.tFactor = 0xFFFFFFFFu;
  }
  bs.srcAlpha = 1; bs.dstAlpha = 0; bs.alphaOp = 0;
  bs.writeMask = 0xF;
  bs.vertexColorBaked = 0;

  RbrWorldDraw dd = d;
  dd.cls = RBR_WC_LAMP;
  dd.allowBlend = true;
  dd.exactTransform = true;
  const float white[3] = { 1.0f, 1.0f, 1.0f };
  return submit_draw(dev, dd, world, static_cast<IDirect3DBaseTexture9*>(look.texture),
                     look.roughness, true, &bs, nullptr, nullptr, white, look.glow, look.emissiveFile,
                     0u, look.nudge);
}

// Legacy BeginScene hook kept as a no-op: flush + DrawRetainedInstances now run at end of 3D pass right before trigger_ui().
void rbrrtx_apiworld_replay() {}

// End-of-3D-pass flush: runs right before trigger_ui() (or as fallback in end_frame()).
void rbrrtx_apiworld_flush(const float* viewProj, bool active) {
  if (!g_avail && !g_availObjects) return;
  if (g_flushedFrame == g_frame) return;
  g_flushedFrame = g_frame;

  if (active != g_active) {
    g_active = active;
    if (!active) {
      for (auto& kv : g_meshes)
        for (auto& p : kv.second.placements) queue_visibility(p, false);
    }
    if (g_avail) wlog(L"api world: %s", active ? L"active again" : L"paused (comp layer off or raster)");
  }
  if (!g_avail) return;

  // Hide instances whose class is disabled by current mode, AND hide unseen dynamic instances (car/glass/lamp/driver) same-frame.
  for (auto& kv : g_meshes) {
    MeshRecord& rec = kv.second;
    const bool clsOn = class_enabled_now(rec.cls);
    const bool dyn = is_dynamic_class(rec.cls);
    for (auto& p : rec.placements) {
      if (!p.visible) continue;
      if (!clsOn || (dyn && p.seen != g_frame)) {
        queue_visibility(p, false);
      }
    }
  }

  // Every 4th frame: hide unseen static/foliage/prop/IO instances that lie inside the view frustum (LOD swaps / culled).
  if (g_hideFrames && viewProj && g_drawnWorld > 0 && (g_frame & 3) == 0) {
    float pl[6][4];
    const float* m = viewProj;
    for (int i = 0; i < 4; ++i) {
      const float c0 = m[i * 4 + 0], c1 = m[i * 4 + 1], c2 = m[i * 4 + 2], c3 = m[i * 4 + 3];
      pl[0][i] = c3 + c0; pl[1][i] = c3 - c0; pl[2][i] = c3 + c1; pl[3][i] = c3 - c1; pl[4][i] = c2; pl[5][i] = c3 - c2;
    }
    for (auto& p : pl) {
      const float l = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
      if (l > 0) for (float& x : p) x /= l;
    }
    for (auto& kv : g_meshes) {
      MeshRecord& rec = kv.second;
      if (is_dynamic_class(rec.cls)) continue;
      for (auto& inst : rec.placements) {
        if (!inst.visible || g_frame - inst.seen <= g_hideFrames) continue;
        bool in = true;
        for (auto& p : pl) {
          if (p[0] * inst.worldC[0] + p[1] * inst.worldC[1] + p[2] * inst.worldC[2] + p[3] < -inst.worldR) {
            in = false;
            break;
          }
        }
        if (in) queue_visibility(inst, false);
      }
    }
  }

  flush_updates();
  if (g_replay && g_live > 0) {
    g_replay(nullptr);
  }
}

void rbrrtx_apiworld_frame_end(const float* viewProj, bool active) {
  if (!g_avail && !g_availObjects) return;
  // Fallback flush if trigger_ui() did not execute this frame (e.g. menu/loading without HUD quad).
  if (g_flushedFrame != g_frame) {
    rbrrtx_apiworld_flush(viewProj, active);
  }
  ++g_logFrames;
  if (g_logFrames >= 600) {
    std::wstring ref;
    for (int i = 0; i < 8; ++i)
      if (g_refused[i]) { wchar_t b[64]; swprintf_s(b, L", %s %u", kRefuse[i], g_refused[i]); ref += b; }
    wlog(L"api world: %u insts (%u shown), %zu meshes (%u dedup hits), %.0f API/f, %.0f pass/f | "
         L"cls/f st=%.0f fol=%.0f prop=%.0f io=%.0f car=%.0f gls=%.0f lmp=%.0f drv=%.0f | "
         L"built=%u (%.1f MB) moved=%u ref=%u matUpd=%u hid=%u shw=%u cuts=%u demoted=%u%s",
         g_live, g_visibleCount, g_meshes.size(), g_dedupHits,
         static_cast<double>(g_taken) / g_logFrames, static_cast<double>(g_passed) / g_logFrames,
         static_cast<double>(g_classDrawn[0]) / g_logFrames, static_cast<double>(g_classDrawn[1]) / g_logFrames,
         static_cast<double>(g_classDrawn[2]) / g_logFrames, static_cast<double>(g_classDrawn[3]) / g_logFrames,
         static_cast<double>(g_classDrawn[4]) / g_logFrames, static_cast<double>(g_classDrawn[5]) / g_logFrames,
         static_cast<double>(g_classDrawn[6]) / g_logFrames, static_cast<double>(g_classDrawn[7]) / g_logFrames,
         g_built, g_sentMB, g_moved, g_refreshed, g_matUpdated, g_hidden, g_shown, g_camCuts, g_dynamicDemoted,
         ref.empty() ? L"" : (L"; D3D9: " + ref.substr(2)).c_str());
    g_logFrames = g_taken = g_passed = g_built = g_hidden = g_shown = 0;
    g_moved = g_refreshed = g_matUpdated = g_dedupHits = g_camCuts = g_dynamicDemoted = 0;
    g_sentMB = 0;
    std::memset(g_classDrawn, 0, sizeof(g_classDrawn));
    std::memset(g_refused, 0, sizeof(g_refused));
  }
  ++g_frame;
  g_builtFrame = g_vertsFrame = g_drawnWorld = 0;
}

void rbrrtx_apiworld_reset(const wchar_t* why) {
  g_havePrevCam = false;
  if (g_meshes.empty() && g_materials.empty() && g_dynMaterials.empty() && g_textures.empty()) return;

  // Strict destruction order (RemixApi-Migration.md §3): instances FIRST, then meshes, materials, textures.
  std::vector<uint64_t> handles;
  handles.reserve(g_live);
  for (auto& kv : g_meshes)
    for (auto& p : kv.second.placements)
      if (p.inst) handles.push_back(p.inst);
  if (g_destroyInst && !handles.empty()) {
    for (size_t i = 0; i < handles.size(); i += 512)
      g_destroyInst(handles.data() + i, static_cast<uint32_t>((std::min)(handles.size() - i, size_t(512))));
  }
  for (auto& kv : g_meshes) {
    if (!kv.second.sharedHandle && kv.second.mesh && g_destroyMesh) g_destroyMesh(kv.second.mesh);
  }
  for (auto& kv : g_sharedMeshes) {
    if (kv.second.handle && g_destroyMesh) g_destroyMesh(kv.second.handle);
  }
  for (auto& kv : g_materials) {
    if (kv.second.h && g_destroyMat) g_destroyMat(kv.second.h);
  }
  for (auto& kv : g_dynMaterials) {
    if (kv.second.h && g_destroyMat) g_destroyMat(kv.second.h);
  }
  for (auto& kv : g_textures) {
    if (kv.second && g_destroyTex) g_destroyTex(kv.second);
  }

  wlog(L"api world: %zu instances, %zu meshes, %zu materials (%zu dynamic), %zu textures released (%s)",
       handles.size(), g_meshes.size(), g_materials.size(), g_dynMaterials.size(), g_textures.size(), why);

  g_meshes.clear();
  g_sharedMeshes.clear();
  g_materials.clear();
  g_dynMaterials.clear();
  g_textures.clear();
  g_watched.clear();
  g_dynamic.clear();
  g_bufWrites.clear();
  g_updates.clear();
  g_live = g_visibleCount = 0;

  if (g_reqTexVramFree) g_reqTexVramFree();
  if (g_reqVramCompact) g_reqVramCompact();
}

void rbrrtx_apiworld_forget(const void* buffer) {
  if (!buffer) return;
  ++g_gen[buffer];
  g_dynamic.erase(buffer);
  g_bufWrites.erase(buffer);
}

void rbrrtx_apiworld_written(const void* buffer) {
  if (!buffer || !g_watched.count(buffer)) return;
  auto& wi = g_bufWrites[buffer];
  const BufWriteAction act = classify_buffer_write(g_frame, wi.isCarClass, wi.windowStartFrame, wi.writesInWindow);
  if (act == BufWriteAction::Refresh) {
    unsigned flagged = 0;
    for (auto& kv : g_meshes) {
      if (kv.first.vb == buffer || kv.first.ib == buffer || kv.first.s1 == buffer || kv.first.s2 == buffer) {
        kv.second.needsRefresh = true;
        ++flagged;
      }
    }
    if (flagged > 0 && wi.writesInWindow == 1) {
      wlog(L"api world: buffer %p modified (car=%d): flagged %u mesh(es) for in-place RefreshGeometryEXT",
           buffer, wi.isCarClass ? 1 : 0, flagged);
    }
    return;
  }

  // Continuous non-car writes (> 2 writes in 120 frames): demote cleanly to D3D9 FF.
  g_watched.erase(buffer);
  g_dynamic.insert(buffer);
  unsigned dropped = 0;
  for (auto it = g_meshes.begin(); it != g_meshes.end();) {
    if (it->first.vb == buffer || it->first.ib == buffer || it->first.s1 == buffer || it->first.s2 == buffer) {
      destroy_mesh_record(it->second);
      it = g_meshes.erase(it);
      ++dropped;
    } else {
      ++it;
    }
  }
  if (++g_dynamicDemoted <= 12) {
    wlog(L"api world: buffer %p written continuously (%u/120f): %u mesh(es) auto-demoted to D3D9 FF",
         buffer, wi.writesInWindow, dropped);
  }
}

int rbrrtx_apiworld_get_mode() { return g_mode; }

void rbrrtx_apiworld_set_mode(int mode) {
  g_mode = std::clamp(mode, 0, 3);
}

const wchar_t* rbrrtx_apiworld_cycle() {
  g_mode = (g_mode + 1) % 4;
  return g_mode == 0 ? L"full world + car (Phase 1+2 Retained API)"
       : g_mode == 1 ? L"stage + foliage + props + IO only (Phase 1)"
       : g_mode == 2 ? L"foliage only"
       : L"off (all D3D9 / FF)";
}
