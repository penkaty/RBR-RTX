// apiworld.cpp - full-world Retained Remix API engine on RemixPlus v-next 1.5+ (1.19.0).
//
// v0.5 zero-copy architecture:
//  1. Calls SetSceneConventions() once before the first CreateMeshFromBuffers / DescribeInstances call.
//  2. Zero-copy D3D9 buffers: ImportD3D9Buffer / ReleaseBuffer + CreateMeshFromBuffers / UpdateMeshFromBuffers
//     (parses IDirect3DVertexDeclaration9 directly, REMIXAPI_VERTEX_DECODE_SWIZZLE_BGRA for D3DCOLOR,
//      VkIndexType UINT16/UINT32, REMIXAPI_MESH_FLAG_UPDATABLE for sporadic/deformable car crash panels).
//     VB::Release / IB::Release & CreateVertexBuffer/IndexBuffer reuse call rbrrtx_apiworld_forget() which
//     immediately bumps generation, destroys old-gen meshes/instances, and calls ReleaseBuffer() (Audit Bug #1).
//  3. Zero-copy textures: ImportD3D9TextureVNext(IN_PLACE) for static textures, GPU copy refreshed in command-stream
//     order when rbrrtx_rbrhud_gauge_rt_dirty() reports an EndScene gauge RT update (zero FNV RS 149 hacks).
//  4. Instances by id: DescribeInstances / batched UpdateInstances (transform/visibility/material-override) /
//     DestroyInstances + DrawRetainedInstances(nullptr) once per frame right before trigger_ui().
//  5. Native dynamic materials via UpdateMaterial (falling back cleanly to quantized-state keys if null; Audit Bug #5).
//  6. Keeps legacy CreateMesh / CreateRetainedInstances fallback only when v-next 1.5+ bridge slots are absent.
#define CINTERFACE
#define REMIX_ALLOW_X86
#include "common.hpp"
#include "apiworld_logic.hpp"
#include <d3d9.h>
#include <cstddef>
#include "third_party/remixplus/remix_c.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define wlog(...) rbrrtx_log_to(L"rbrrtx_comp.log", __VA_ARGS__)

namespace {

using namespace rbr_apiworld;

// Standard Vulkan enum values (avoids pulling vulkan.h into the 32-bit proxy).
constexpr uint32_t kVkFormatR8G8B8A8Unorm     = 37u;
constexpr uint32_t kVkFormatR16G16Sfloat      = 83u;
constexpr uint32_t kVkFormatR32G32Sfloat      = 103u;
constexpr uint32_t kVkFormatR32G32B32Sfloat   = 106u;
constexpr uint32_t kVkFormatR32G32B32A32Sfloat= 109u;
constexpr uint32_t kVkIndexTypeUint16         = 0u;
constexpr uint32_t kVkIndexTypeUint32         = 1u;
constexpr uint32_t kVkTopologyTriangleList    = 3u;

bool is_dynamic_class(RbrWorldClass cls) {
  return cls == RBR_WC_CAR || cls == RBR_WC_GLASS || cls == RBR_WC_LAMP || cls == RBR_WC_DRIVER;
}

bool is_car_deformable_class(RbrWorldClass cls) {
  return cls == RBR_WC_CAR || cls == RBR_WC_GLASS || cls == RBR_WC_LAMP;
}

bool is_local_space_class(RbrWorldClass cls) {
  return cls != RBR_WC_STATIC && cls != RBR_WC_FOLIAGE;
}

struct BufKey {
  const void* ptr = nullptr;
  unsigned gen = 0;
  bool operator==(const BufKey& o) const { return ptr == o.ptr && gen == o.gen; }
};
struct BufKeyHash {
  size_t operator()(const BufKey& k) const {
    return static_cast<size_t>(reinterpret_cast<uintptr_t>(k.ptr) * 0x9E3779B97F4A7C15ull ^ (uint64_t(k.gen) * 0xBF58476D1CE4E5B9ull));
  }
};

struct MeshKey {
  const void* vb; const void* ib; const void* decl;
  unsigned vbGen, ibGen;
  UINT offset, stride;
  INT base;
  UINT minIdx, numV, startIdx, prims;
  const void* s1; unsigned s1Gen; UINT s1Off, s1Stride;
  const void* s2; unsigned s2Gen; UINT s2Off, s2Stride;
  uint64_t baseTexHash;
  uint32_t matState;
  uint8_t smooth;
  uint8_t cls;
  uint8_t passSlot;
  uint8_t skinned;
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
  uint8_t alphaTestOp = 7;
  uint8_t alphaBlendEnabled = 0;
  uint8_t srcColor = 1, dstColor = 0, colorOp = 0;
  uint8_t colorArg1 = 1, colorArg2 = 2, colorTexOp = 3;
  uint8_t alphaArg1 = 1, alphaArg2 = 2, alphaTexOp = 1;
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
  unsigned passSlot = 0;
  bool visible = false;
  unsigned seen = 0;
  float lastTransform[3][4] = {};
  float worldC[3] = {}, worldR = 0.0f;
  remixapi_MaterialHandle matOverride = nullptr;
  BlendState blend = {};
};

struct MeshRecord {
  remixapi_MeshHandle mesh = nullptr;
  uint64_t runtimeMeshHash = 0;
  uint64_t contentHash = 0;
  bool sharedHandle = false;
  bool vnextBuffers = false;
  bool updatable = false;
  bool hasWindParams = false;
  bool windActive = false;
  unsigned windSeenFrame = 0;
  uint64_t texHash = 0;
  float windAvgWeight = 0.0f;
  float windAvgFreq = 0.0f;
  float windMaxFreq = 0.0f;
  bool failed = false;
  bool needsRefresh = false;
  bool hasVbHash[3] = {};
  uint64_t lastVbHash[3] = {};
  RbrWorldClass cls = RBR_WC_STATIC;
  float localC[3] = {}, localR = 0.0f;
  remixapi_MaterialHandle baseMat = nullptr;
  std::vector<PlacementInstance> placements;
};

struct OpenVbLock {
  const void* ptr = nullptr;
  uint64_t off = 0;
  uint64_t size = 0;
};

struct SharedMesh {
  remixapi_MeshHandle handle = nullptr;
  uint64_t runtimeHash = 0;
  unsigned refs = 0;
};

struct PbrMatInputs {
  uint64_t normalImp = 0;
  uint64_t matMapImp = 0;
  int stageNormFmt = 0;
  float stageGlossStrength = 1.0f;
  bool isCarPbr = false;
  int glossQ() const { return static_cast<int>(std::lround(stageGlossStrength * 20.0f)); }
  uint64_t mixHash() const {
    return (normalImp * 0x9E3779B97F4A7C15ull) ^ (matMapImp * 0xBF58476D1CE4E5B9ull) ^
           (static_cast<uint64_t>(stageNormFmt & 3) << 1) ^ (isCarPbr ? 1ull : 0ull) ^
           (static_cast<uint64_t>(glossQ() & 0xFF) << 3);
  }
  bool operator==(const PbrMatInputs& o) const {
    return normalImp == o.normalImp && matMapImp == o.matMapImp &&
           stageNormFmt == o.stageNormFmt && isCarPbr == o.isCarPbr &&
           glossQ() == o.glossQ();
  }
};

struct MaterialEntry {
  remixapi_MaterialHandle h = nullptr;
  uint64_t hash = 0;
  uint64_t texHash = 0;
  uint64_t impHash = 0;
  DWORD alphaFunc = D3DCMP_ALWAYS;
  DWORD alphaRef = 0;
  DWORD wrapU = D3DTADDRESS_WRAP;
  DWORD wrapV = D3DTADDRESS_WRAP;
  float roughness = 0.9f;
  bool useDrawCallAlpha = false;
  bool attachAssetKey = true;
  uint8_t glassPass = 0;
  RbrWorldClass cls = RBR_WC_STATIC;
  RbrMatHint shaderHint = RBR_MAT_DEFAULT;
  RbrMatHint matHint = RBR_MAT_DEFAULT;
  float uvScroll[2] = { 0.0f, 0.0f };
  PbrMatInputs pbr;
  bool failed = false;
};

struct DynMaterialKey {
  uint64_t texHash = 0;
  uint32_t state = 0;
  uint32_t tag = 0;
  uint8_t matHint = 0;
  bool operator==(const DynMaterialKey& o) const { return texHash == o.texHash && state == o.state && tag == o.tag && matHint == o.matHint; }
};

struct DynMaterialKeyHash {
  size_t operator()(const DynMaterialKey& k) const {
    return static_cast<size_t>(k.texHash * 0x9E3779B97F4A7C15ull ^ (uint64_t(k.state) << 17) ^ k.tag ^ (uint64_t(k.matHint) << 56));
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
  PbrMatInputs pbr;
  RbrMatHint matHint = RBR_MAT_DEFAULT;
  bool emissiveMaskMulAlbedo = false;
};

struct BufWriteInfo {
  unsigned windowStartFrame = 0;
  unsigned writesInWindow = 0;
  bool isCarClass = false;
};

struct TexEntry {
  remixapi_TextureHandle h = nullptr;
  uint64_t importHash = 0;
  unsigned rtGen = 0;
};

const RbrApiExt* g_ext = nullptr;
PFN_remixapi_CreateMesh g_createMesh = nullptr;
PFN_remixapi_CreateMeshBatched g_createMeshBatched = nullptr;
PFN_remixapi_DestroyMesh g_destroyMesh = nullptr;
PFN_remixapi_CreateMaterial g_createMat = nullptr;
PFN_remixapi_UpdateMaterial g_updateMat = nullptr;
PFN_remixapi_DestroyMaterial g_destroyMat = nullptr;
PFN_remixapi_DestroyTexture g_destroyTex = nullptr;
using PFN_RbrLegacyImportTex = remixapi_ErrorCode(REMIXAPI_CALL*)(void*, uint64_t, uint32_t, uint32_t, remixapi_TextureHandle*);
PFN_RbrLegacyImportTex g_import = nullptr;
PFN_remixapi_ImportD3D9TextureVNext g_importVNext = nullptr;
PFN_remixapi_ImportD3D9Buffer g_importBuffer = nullptr;
PFN_remixapi_ReleaseBuffer g_releaseBuffer = nullptr;
PFN_remixapi_CreateHostBuffer g_createHostBuffer = nullptr;
PFN_remixapi_BufferWritten g_bufferWritten = nullptr;
PFN_remixapi_CreateMeshFromBuffers g_createMeshFromBuffers = nullptr;
PFN_remixapi_UpdateMeshFromBuffers g_updateMeshFromBuffers = nullptr;
PFN_remixapi_SetSceneConventions g_setSceneConventions = nullptr;
PFN_remixapi_DescribeInstances g_describeInst = nullptr;
PFN_remixapi_UpdateInstances g_updateVNextInst = nullptr;
PFN_remixapi_DestroyInstances g_destroyVNextInst = nullptr;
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
PFN_remixapi_QueryStructSupport g_queryStructSupport = nullptr;

bool g_avail = false;
bool g_availObjects = false;
bool g_useVNextBufs = false;     // ImportD3D9Buffer + CreateMeshFromBuffers + ReleaseBuffer
bool g_useVNextInst = false;     // DescribeInstances + UpdateInstances + DestroyInstances
bool g_conventionsSet = false;
bool g_hasMatOverride = false;
bool g_hasUpdateMat = false;
bool g_hasMatMapping = false;
bool g_hasOpenPbr = false;
bool g_hasClearCoat = false;
bool g_hasDetailLayers = false;
uint32_t g_windRev = 0;
bool g_hasBonePalette = false;
bool g_gpuSkinningEnabled = true;
uint32_t g_skinDrawsFrame = 0, g_skinFallbackDrawsFrame = 0;
uint32_t g_skinDrawsLast = 0, g_skinFallbackDrawsLast = 0;
uint32_t g_skinDrawsLog = 0, g_skinFallbackDrawsLog = 0;
struct SkinHostBufEntry {
  remixapi_BufferId id = 0;
  uint64_t restPoseHash = 0;
  uint32_t numVerts = 0;
};
std::unordered_map<BufKey, SkinHostBufEntry, BufKeyHash> g_skinHostBufs;
RbrFoliageWindCfg g_windCfg = {};
uint32_t g_windActiveChunksFrame = 0, g_windTotalChunksFrame = 0, g_windActiveFlagsFrame = 0;
uint32_t g_windActiveChunksLast = 0, g_windTotalChunksLast = 0, g_windActiveFlagsLast = 0;
bool g_windNumosCoupledLast = false;
uint32_t g_windDrawsLog = 0;
std::unordered_set<uint64_t> g_flagWindTextures;
std::unordered_set<uint64_t> g_loggedSwayTextures;

bool g_cfgEnabled = true;
bool g_cfgClass[8] = { true, true, true, true, true, true, true, true };
bool g_flat = true;
int g_mode = 0;
bool g_active = true;
unsigned g_maxBuilds = 64, g_maxVerts = 60000, g_hideFrames = 30;
float g_roughness = 0.9f;

std::unordered_map<MeshKey, MeshRecord, MeshKeyHash> g_meshes;
std::unordered_map<uint64_t, SharedMesh> g_sharedMeshes;
std::unordered_map<uint64_t, MaterialEntry> g_materials;
std::unordered_map<DynMaterialKey, DynMaterialEntry, DynMaterialKeyHash> g_dynMaterials;
std::unordered_map<uint64_t, TexEntry> g_textures;
std::unordered_map<BufKey, remixapi_BufferId, BufKeyHash> g_bufIds;
std::unordered_map<const void*, unsigned> g_gen;
std::unordered_set<const void*> g_watched, g_dynamic;
std::unordered_map<const void*, BufWriteInfo> g_bufWrites;
std::unordered_map<const void*, std::vector<MeshKey>> g_bufToMeshes;
std::unordered_map<const void*, OpenVbLock> g_openVbLocks;

std::vector<remixapi_RetainedInstanceUpdate> g_legacyUpdates;
std::vector<remixapi_InstanceUpdate> g_vnextUpdates;
uint64_t g_meshSerial = 0;
uint64_t g_nextInstId = 1;
remixapi_BufferId g_nextBufId = 1;
uint32_t g_pickSerial = 0;

unsigned g_frame = 1, g_flushedFrame = 0, g_builtFrame = 0, g_vertsFrame = 0, g_drawnWorld = 0;
unsigned g_live = 0, g_visibleCount = 0;
unsigned g_logFrames = 0, g_taken = 0, g_passed = 0, g_built = 0, g_hidden = 0, g_shown = 0;
unsigned g_moved = 0, g_refreshed = 0, g_refSkipped = 0, g_matUpdated = 0, g_dedupHits = 0, g_dynamicDemoted = 0;
unsigned g_vnextMeshBuilt = 0, g_rtTexRefreshes = 0, g_bufReleases = 0;
unsigned g_classDrawn[8] = {};
unsigned g_matSrcCount[4] = {};   // 0=default, 1=shader/class, 2=surfmap physics, 3=catalog
unsigned g_surfmapGenSeen = 0;
std::unordered_map<uint64_t, RbrMatHint> g_surfaceClasses;
std::unordered_map<uint64_t, bool> g_texIsGround;
unsigned g_texGroundGen = 1;
unsigned g_texGroundGenSeen = 0;
std::wstring g_detailNormals[RBR_MAT_COUNT];
double g_sentMB = 0;
unsigned g_refused[8] = {};
const wchar_t* kRefuse[8] = { L"no texture hash", L"texture not importable", L"vertex layout", L"buffers not readable",
                              L"material", L"mesh/instance", L"multi-stream", L"empty" };

constexpr uint64_t kFallbackUntexHash = 0x524252554E544558ull;
IDirect3DTexture9* g_fallbackTex = nullptr;
bool g_loggedStagePbr = false;
bool g_loggedCarPbr = false;

float default_roughness_for_hint(RbrMatHint hint, float fallback) {
  switch (hint) {
    case RBR_MAT_FOLIAGE:      return 0.82f;
    case RBR_MAT_PROP:         return 0.75f;
    case RBR_MAT_CAR_PAINT:    return 0.28f;
    case RBR_MAT_CAR_PLASTIC:  return 0.45f;
    case RBR_MAT_CAR_RIM:      return 0.22f;
    case RBR_MAT_CAR_INTERIOR: return 0.78f;
    case RBR_MAT_TARMAC:       return 0.72f;
    case RBR_MAT_ROAD_LINE:    return 0.60f;
    case RBR_MAT_GRAVEL:       return 0.85f;
    case RBR_MAT_SNOW:         return 0.50f;
    case RBR_MAT_GRASS:        return 0.88f;
    case RBR_MAT_DIRT:         return 0.82f;
    case RBR_MAT_ROCK:         return 0.80f;
    case RBR_MAT_WATER:        return 0.04f;
    case RBR_MAT_BUILDING:     return 0.84f;
    case RBR_MAT_WOOD:         return 0.75f;
    case RBR_MAT_METAL:        return 0.42f;
    case RBR_MAT_FENCE:        return 0.60f;
    case RBR_MAT_SIGN:         return 0.58f;
    case RBR_MAT_PEOPLE:       return 0.80f;
    case RBR_MAT_VEHICLE_PROP: return 0.48f;
    case RBR_MAT_SMOKE:        return 0.95f;
    default:                   return fallback;
  }
}

RbrMatHint parse_surface_class_name(const char* name) {
  if (!name || !name[0]) return RBR_MAT_DEFAULT;
  if (!std::strcmp(name, "road_tarmac"))    return RBR_MAT_TARMAC;
  if (!std::strcmp(name, "road_line"))      return RBR_MAT_ROAD_LINE;
  if (!std::strcmp(name, "road_gravel"))    return RBR_MAT_GRAVEL;
  if (!std::strcmp(name, "road_generic"))   return RBR_MAT_GRAVEL;
  if (!std::strcmp(name, "road_snow"))      return RBR_MAT_SNOW;
  if (!std::strcmp(name, "ground_grass"))   return RBR_MAT_GRASS;
  if (!std::strcmp(name, "ground_far"))     return RBR_MAT_GRASS;
  if (!std::strcmp(name, "ground_dirt"))    return RBR_MAT_DIRT;
  if (!std::strcmp(name, "ground_generic")) return RBR_MAT_DIRT;
  if (!std::strcmp(name, "rock"))           return RBR_MAT_ROCK;
  if (!std::strcmp(name, "building"))       return RBR_MAT_BUILDING;
  if (!std::strcmp(name, "wood"))           return RBR_MAT_WOOD;
  if (!std::strcmp(name, "metal"))          return RBR_MAT_METAL;
  if (!std::strcmp(name, "fence_cutout"))   return RBR_MAT_FENCE;
  if (!std::strcmp(name, "sign_banner"))    return RBR_MAT_SIGN;
  if (!std::strcmp(name, "flag"))           return RBR_MAT_FLAG;
  if (!std::strcmp(name, "people"))         return RBR_MAT_PEOPLE;
  if (!std::strcmp(name, "vehicle_prop"))   return RBR_MAT_VEHICLE_PROP;
  if (!std::strcmp(name, "cutout_generic")) return RBR_MAT_FOLIAGE;
  if (!std::strcmp(name, "prop"))           return RBR_MAT_PROP;
  return RBR_MAT_DEFAULT;
}

void load_surface_classes_and_normals(const wchar_t* materialsIniPath) {
  g_surfaceClasses.clear();
  for (int i = 0; i < RBR_MAT_COUNT; ++i) g_detailNormals[i].clear();
  std::wstring dir(materialsIniPath ? materialsIniPath : L"");
  const size_t sl = dir.find_last_of(L"\\/");
  if (sl == std::wstring::npos) return;
  const std::wstring matDir = dir.substr(0, sl + 1) + L"materials\\";
  auto set_nrm = [&](RbrMatHint h, const wchar_t* file) {
    const std::wstring p = matDir + file;
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) g_detailNormals[h] = p;
  };
  set_nrm(RBR_MAT_TARMAC,    L"asphalt_035_n.dds");
  set_nrm(RBR_MAT_ROAD_LINE, L"asphalt_020_n.dds");
  set_nrm(RBR_MAT_GRAVEL,    L"gravel_045_n.dds");
  set_nrm(RBR_MAT_SNOW,      L"snow_020_n.dds");
  set_nrm(RBR_MAT_DIRT,      L"dirt_035_n.dds");
  set_nrm(RBR_MAT_ROCK,      L"rock_050_n.dds");
  set_nrm(RBR_MAT_BUILDING,  L"concrete_025_n.dds");
  set_nrm(RBR_MAT_WOOD,      L"wood_030_n.dds");

  const std::wstring tablePath = matDir + L"surface-classes.txt";
  std::ifstream in(tablePath);
  for (std::string line; std::getline(in, line);) {
    if (line.empty() || line[0] == '#') continue;
    unsigned long long hx = 0;
    char clsName[64] = {};
    if (sscanf_s(line.c_str(), "%llx %63s", &hx, clsName, static_cast<unsigned>(sizeof(clsName))) != 2 || !hx) continue;
    const RbrMatHint mh = parse_surface_class_name(clsName);
    if (mh != RBR_MAT_DEFAULT) g_surfaceClasses[hx] = mh;
  }
  unsigned nrmCount = 0;
  for (int i = 0; i < RBR_MAT_COUNT; ++i) if (!g_detailNormals[i].empty()) ++nrmCount;
  wlog(L"api world PBR: loaded %zu surface class hashes, %u detail normal maps from %s",
       g_surfaceClasses.size(), nrmCount, matDir.c_str());
}

RbrMatHint stage_dominant_surface() {
  RbrStageInfo si = {};
  if (!rbrrtx_stage_info(&si)) return RBR_MAT_GRAVEL;
  if (si.snow >= si.tarmac && si.snow >= si.gravel && si.snow > 0) return RBR_MAT_SNOW;
  if (si.tarmac >= si.gravel && si.tarmac > 0) return RBR_MAT_TARMAC;
  if (si.gravel > 0) return RBR_MAT_GRAVEL;
  return RBR_MAT_TARMAC;
}

RbrMatHint resolve_effective_mat_hint(uint64_t hx, RbrWorldClass cls, RbrMatHint shaderHint, uint8_t* outSrc = nullptr,
                                      bool isAlphaTested = true) {
  const bool isExplicit = (shaderHint == RBR_MAT_CAR_PAINT || shaderHint == RBR_MAT_CAR_RIM ||
                           shaderHint == RBR_MAT_CAR_PLASTIC || shaderHint == RBR_MAT_CAR_INTERIOR ||
                           shaderHint == RBR_MAT_WATER || shaderHint == RBR_MAT_SMOKE);
  const uint8_t phys = static_cast<uint8_t>(rbrrtx_surfmap_mat_hint(hx));
  uint8_t cat = 0;
  auto it = g_surfaceClasses.find(hx);
  if (it != g_surfaceClasses.end()) cat = static_cast<uint8_t>(it->second);
  uint8_t fb = RBR_MAT_DEFAULT;
  if (cls == RBR_WC_FOLIAGE) {
    if (isAlphaTested) fb = RBR_MAT_FOLIAGE;
    else {
      auto git = g_texIsGround.find(hx);
      if (git != g_texIsGround.end()) fb = git->second ? static_cast<uint8_t>(stage_dominant_surface()) : static_cast<uint8_t>(RBR_MAT_BUILDING);
      else fb = RBR_MAT_DEFAULT;
    }
  }
  else if (cls == RBR_WC_PROP || cls == RBR_WC_IO) fb = RBR_MAT_PROP;
  else if (cls == RBR_WC_DRIVER) fb = RBR_MAT_PEOPLE;
  else if (cls == RBR_WC_CAR) fb = RBR_MAT_CAR_INTERIOR;
  else if (cls == RBR_WC_STATIC) {
    auto git = g_texIsGround.find(hx);
    if (git != g_texIsGround.end()) fb = git->second ? static_cast<uint8_t>(stage_dominant_surface()) : static_cast<uint8_t>(RBR_MAT_BUILDING);
    else fb = static_cast<uint8_t>(stage_dominant_surface());
  }
  return static_cast<RbrMatHint>(resolve_surface_hint_priority(
      static_cast<uint8_t>(shaderHint), phys, cat, fb, isExplicit, outSrc));
}

IDirect3DTexture9* ensure_fallback_tex(IDirect3DDevice9* dev) {
  if (g_fallbackTex) return g_fallbackTex;
  if (!dev) return nullptr;
  IDirect3DTexture9* t = nullptr;
  if (FAILED(dev->lpVtbl->CreateTexture(dev, 1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr)) || !t)
    return nullptr;
  D3DLOCKED_RECT lr = {};
  if (SUCCEEDED(t->lpVtbl->LockRect(t, 0, &lr, nullptr, 0)) && lr.pBits) {
    *static_cast<uint32_t*>(lr.pBits) = 0xFF404040u;
    t->lpVtbl->UnlockRect(t, 0);
  }
  g_fallbackTex = t;
  return g_fallbackTex;
}

bool g_havePrevCam = false;
float g_prevV[16] = {}, g_prevP[16] = {};
ULONGLONG g_prevCamTick = 0;
unsigned g_camCuts = 0;

bool class_enabled_now(RbrWorldClass cls) {
  if (!g_avail || !g_active) return false;
  if (g_mode == 3) return false;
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

void ensure_scene_conventions() {
  if (g_conventionsSet || (!g_useVNextBufs && !g_useVNextInst) || !g_setSceneConventions) return;
  g_conventionsSet = true;
  remixapi_SceneConventionsInfo sc = {};
  sc.sType = REMIXAPI_STRUCT_TYPE_SCENE_CONVENTIONS_INFO;
  sc.flags = 0;  // CW front face matches D3D9 & CreateMesh; transforms stay in Remix world space
  sc.matrixLayout = REMIXAPI_MATRIX_LAYOUT_TRANSFORM_3X4;
  sc.uvOrigin = REMIXAPI_UV_ORIGIN_TOP_LEFT;
  sc.zUp = 0;
  sc.leftHanded = 1;
  sc.unitsPerMeter = 1.0f;
  const remixapi_ErrorCode err = g_setSceneConventions(&sc);
  wlog(L"api world: SetSceneConventions (3x4, top-left UV, CW) -> %d", static_cast<int>(err));
}

uint64_t import_hash(uint64_t tex) { return tex ^ 0x5242525449000000ull; }

bool import_texture(IDirect3DBaseTexture9* t, uint64_t hx, uint64_t* outImportHash = nullptr) {
  if (!t || !hx || (!g_importVNext && !g_import)) return false;

  unsigned dirtyGen = 0;
  const bool isRtDirty = rbrrtx_rbrhud_gauge_rt_dirty(t, &dirtyGen);

  auto it = g_textures.find(hx);
  if (it != g_textures.end()) {
    if (!it->second.h) return false;
    if (isRtDirty && it->second.rtGen != dirtyGen && g_importVNext) {
      // Stable hash in-place GPU copy replace: re-points bindless slot with zero VRAM leak and zero UpdateMaterial.
      remixapi_TextureHandle h = nullptr;
      const remixapi_ErrorCode err = g_importVNext(t, it->second.importHash, REMIXAPI_TEXTURE_ENCODING_NONE,
                                                   REMIXAPI_D3D9_TEXTURE_IMPORT_IN_PLACE, nullptr, &h);
      if (err == REMIXAPI_ERROR_CODE_SUCCESS && h) {
        it->second.h = h;
        it->second.rtGen = dirtyGen;
        rbrrtx_rbrhud_mark_gauge_rt_imported(t, dirtyGen);
        ++g_rtTexRefreshes;
      }
    }
    if (outImportHash) *outImportHash = it->second.importHash;
    return true;
  }

  const uint64_t texImportHash = import_hash(hx);

  remixapi_TextureHandle h = nullptr;
  remixapi_ErrorCode err = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  if (g_importVNext) {
    err = g_importVNext(t, texImportHash, REMIXAPI_TEXTURE_ENCODING_NONE, REMIXAPI_D3D9_TEXTURE_IMPORT_IN_PLACE, nullptr, &h);
  } else {
    err = g_import(t, texImportHash, 0, REMIXAPI_TEXTURE_ENCODING_NONE, &h);
  }
  const bool ok = (err == REMIXAPI_ERROR_CODE_SUCCESS && h != nullptr);
  if (!ok) {
    wlog(L"api world: texture %016llX not importable (error %d), its draws stay D3D9", hx, static_cast<int>(err));
    g_textures[hx] = { nullptr, 0, 0 };
    return false;
  }
  g_textures[hx] = { h, texImportHash, isRtDirty ? dirtyGen : 0u };
  if (isRtDirty) rbrrtx_rbrhud_mark_gauge_rt_imported(t, dirtyGen);
  if (outImportHash) *outImportHash = texImportHash;
  return true;
}

remixapi_BufferId ensure_imported_buffer(const void* buf, unsigned gen, bool isDynamicHint) {
  if (!buf || !g_importBuffer) return 0;
  const BufKey bk = { buf, gen };
  auto it = g_bufIds.find(bk);
  if (it != g_bufIds.end()) return it->second;
  const remixapi_BufferId id = g_nextBufId++;
  const uint32_t flags = isDynamicHint ? REMIXAPI_BUFFER_FLAG_HOST_WRITES : REMIXAPI_BUFFER_FLAG_IMMUTABLE;
  const remixapi_ErrorCode err = g_importBuffer(const_cast<void*>(buf), id, flags);
  if (err != REMIXAPI_ERROR_CODE_SUCCESS) {
    g_bufIds[bk] = 0;
    return 0;
  }
  g_bufIds[bk] = id;
  return id;
}

struct SkinHostVertex {
  float pos[3];        // offset 0  (VK_FORMAT_R32G32B32_SFLOAT = 106)
  float norm[3];       // offset 12 (VK_FORMAT_R32G32B32_SFLOAT = 106)
  float weights[4];    // offset 24 (VK_FORMAT_R32G32B32A32_SFLOAT = 109)
  uint8_t indices[4];  // offset 40 (VK_FORMAT_R8G8B8A8_UINT = 41)
};
static_assert(sizeof(SkinHostVertex) == 44, "SkinHostVertex stride must be 44 bytes");

constexpr uint32_t kVkFmtR32G32B32Sfloat = 106u;
constexpr uint32_t kVkFmtR32G32B32A32Sfloat = 109u;
constexpr uint32_t kVkFmtR8G8B8A8Uint = 41u;

remixapi_BufferId ensure_skin_host_buffer(const void* vb, unsigned gen, const RbrSkinnedVbSnapshot& snap) {
  if (!vb || !g_createHostBuffer || !g_bufferWritten || !snap.restPosNorm ||
      !snap.blendWeights || !snap.blendIndices || snap.numVerts == 0) return 0;
  const BufKey bk = { vb, gen };
  auto it = g_skinHostBufs.find(bk);
  if (it != g_skinHostBufs.end() && it->second.id && it->second.restPoseHash == snap.restPoseHash &&
      it->second.numVerts == snap.numVerts) {
    return it->second.id;
  }
  if (it != g_skinHostBufs.end() && it->second.id && g_releaseBuffer) {
    g_releaseBuffer(it->second.id);
    ++g_bufReleases;
  }
  const uint64_t byteSize = static_cast<uint64_t>(snap.numVerts) * sizeof(SkinHostVertex);
  const remixapi_BufferId id = g_nextBufId++;
  void* mapped = nullptr;
  if (g_createHostBuffer(byteSize, id, 0u, &mapped) != REMIXAPI_ERROR_CODE_SUCCESS || !mapped) {
    g_skinHostBufs[bk] = { 0, 0, 0 };
    return 0;
  }
  auto* dst = static_cast<SkinHostVertex*>(mapped);
  for (uint32_t v = 0; v < snap.numVerts; ++v) {
    const float* pn = snap.restPosNorm + static_cast<size_t>(v) * 6u;
    const float* bw = snap.blendWeights + static_cast<size_t>(v) * 4u;
    const uint8_t* bi = snap.blendIndices + static_cast<size_t>(v) * 4u;
    dst[v].pos[0] = pn[0]; dst[v].pos[1] = pn[1]; dst[v].pos[2] = pn[2];
    dst[v].norm[0] = pn[3]; dst[v].norm[1] = pn[4]; dst[v].norm[2] = pn[5];
    dst[v].weights[0] = bw[0]; dst[v].weights[1] = bw[1]; dst[v].weights[2] = bw[2]; dst[v].weights[3] = bw[3];
    dst[v].indices[0] = bi[0]; dst[v].indices[1] = bi[1]; dst[v].indices[2] = bi[2]; dst[v].indices[3] = bi[3];
  }
  if (g_bufferWritten(id, 0u, byteSize) != REMIXAPI_ERROR_CODE_SUCCESS) {
    if (g_releaseBuffer) { g_releaseBuffer(id); ++g_bufReleases; }
    g_skinHostBufs[bk] = { 0, 0, 0 };
    return 0;
  }
  g_skinHostBufs[bk] = { id, snap.restPoseHash, snap.numVerts };
  return id;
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
  out.isTextureFactorBlend = (b.colorArg2 == 3) ? 1 : 0;
  out.isVertexColorBakedLighting = b.vertexColorBaked;
}

struct MatChainStorage {
  wchar_t pathBuf[24];
  remixapi_AssetKeyEXT ak;
  remixapi_MaterialInfoOpaqueEXT op;
  remixapi_MaterialInfoOpaqueSubsurfaceEXT sss;
  remixapi_MaterialInfoTranslucentEXT trans;
  remixapi_MaterialInfoMappingEXT map;
  remixapi_MaterialInfoOpaqueClearCoatEXT coat;
  remixapi_MaterialInfoOpaqueDetailLayersEXT detail;
  remixapi_MaterialInfoOpenPbrEXT openPbr;
  remixapi_MaterialInfoTextureTransformEXT texXf;
  remixapi_MaterialInfo mi;
};

void resolve_pbr_inputs(RbrWorldClass cls, PbrMatInputs& out) {
  out = {};
  if (!g_hasMatMapping) return;
  RbrHudPbrSlots pbr = {};
  if (!rbrrtx_rbrhud_pbr_slots(&pbr)) return;
  if (cls == RBR_WC_CAR) {
    if (!pbr.carMatMap && !pbr.carNormal) return;
    out.isCarPbr = true;
    if (pbr.carMatMap) {
      IDirect3DBaseTexture9* t = static_cast<IDirect3DBaseTexture9*>(pbr.carMatMap);
      const uint64_t h = rbrrtx_texture_hash(t);
      if (h) import_texture(t, h, &out.matMapImp);
    }
    if (pbr.carNormal) {
      IDirect3DBaseTexture9* t = static_cast<IDirect3DBaseTexture9*>(pbr.carNormal);
      const uint64_t h = rbrrtx_texture_hash(t);
      if (h) import_texture(t, h, &out.normalImp);
    }
    if (!g_loggedCarPbr && (out.matMapImp || out.normalImp)) {
      g_loggedCarPbr = true;
      wlog(L"api world PBR: car maps bound (s13 mat=%016llX, s14 nrm=%016llX)", out.matMapImp, out.normalImp);
    }
  } else if (cls == RBR_WC_STATIC || cls == RBR_WC_PROP || cls == RBR_WC_IO || cls == RBR_WC_FOLIAGE) {
    if (!pbr.hasNormal0 || !pbr.normal0) return;
    IDirect3DBaseTexture9* t = static_cast<IDirect3DBaseTexture9*>(pbr.normal0);
    const uint64_t h = rbrrtx_texture_hash(t);
    if (h && import_texture(t, h, &out.normalImp)) {
      out.stageNormFmt = pbr.stageNormalFormat;
      out.stageGlossStrength = (pbr.stageGlossStrength > 0.001f) ? pbr.stageGlossStrength : 1.0f;
      if (!g_loggedStagePbr) {
        g_loggedStagePbr = true;
        wlog(L"api world PBR: stage normal map bound (s4=%016llX, fmt=%d, gloss=%.2f)", out.normalImp, out.stageNormFmt, out.stageGlossStrength);
      }
    }
  }
}

void fill_material_chain(uint64_t hx, uint64_t impHash, DWORD alphaFunc, DWORD alphaRef, DWORD wrapU, DWORD wrapV,
                         float roughness, bool useDrawCallAlpha, const PbrMatInputs& pbr,
                         MatChainStorage& s, uint64_t matHash, bool attachAssetKey = true,
                         uint8_t glassPass = 0, RbrMatHint matHint = RBR_MAT_DEFAULT,
                         bool emissiveMaskMulAlbedo = false, const float* uvScroll = nullptr) {
  swprintf_s(s.pathBuf, 24, L"0x%016llX", impHash);
  void* tail = nullptr;
  if (attachAssetKey) {
    s.ak = {};
    s.ak.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
    s.ak.key = hx;
    tail = &s.ak;
  }

  if (g_hasMatMapping && (pbr.normalImp || pbr.matMapImp)) {
    s.map = {};
    s.map.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_EXT;
    s.map.bodySize = static_cast<uint32_t>(sizeof(s.map) - offsetof(remixapi_MaterialInfoMappingEXT, bodySize));
    s.map.revision = 1;
    if (!pbr.isCarPbr && pbr.normalImp) {
      s.map.normal.texture = pbr.normalImp;
      s.map.normal.channel = (pbr.stageNormFmt == 2) ? REMIXAPI_TEXTURE_CHANNEL_A : REMIXAPI_TEXTURE_CHANNEL_R;
      s.map.normal.encoding = REMIXAPI_TEXTURE_ENCODING_NORMAL_TANGENT_XY;
      if (pbr.stageNormFmt == 0) {
        s.map.roughness.texture = pbr.normalImp;
        s.map.roughness.channel = REMIXAPI_TEXTURE_CHANNEL_A;
        s.map.roughness.flags = REMIXAPI_TEXTURE_SLOT_FLAG_INVERT;
        s.map.roughness.scale = std::clamp(pbr.stageGlossStrength, 0.25f, 2.0f);
      }
    } else if (pbr.isCarPbr) {
      if (pbr.normalImp) {
        s.map.normal.texture = pbr.normalImp;
        s.map.normal.channel = REMIXAPI_TEXTURE_CHANNEL_R;
        s.map.normal.encoding = REMIXAPI_TEXTURE_ENCODING_NORMAL_TANGENT_XY;
      }
      if (pbr.matMapImp) {
        s.map.metallic.texture = pbr.matMapImp;
        s.map.metallic.channel = REMIXAPI_TEXTURE_CHANNEL_R;
        s.map.roughness.texture = pbr.matMapImp;
        s.map.roughness.channel = REMIXAPI_TEXTURE_CHANNEL_G;
      }
    }
    s.map.pNext = tail;
    tail = &s.map;
  }

  if (glassPass == 2) {
    // True thin-walled Translucent glass (useDiffuseLayer = 0; stickers handled by glassPass == 1).
    s.trans = {};
    s.trans.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    s.trans.pNext = tail;
    s.trans.transmittanceTexture = L"";
    s.trans.refractiveIndex = 1.48f;
    s.trans.transmittanceColor = { 0.93f, 0.95f, 0.95f };
    s.trans.transmittanceMeasurementDistance = 1.0f;
    s.trans.thinWallThickness_hasvalue = 1;
    s.trans.thinWallThickness_value = 0.002f;
    s.trans.useDiffuseLayer = 0;
    s.mi = {};
    s.mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    s.mi.pNext = &s.trans;
    s.mi.hash = matHash ? matHash : 1;
    s.mi.albedoTexture = L"";
    s.mi.normalTexture = L"";
    s.mi.tangentTexture = L"";
    s.mi.emissiveTexture = L"";
    s.mi.filterMode = 1;
    s.mi.wrapModeU = wrap_mode(wrapU);
    s.mi.wrapModeV = wrap_mode(wrapV);
    return;
  }

  // Tiled micro-detail normal maps on ground/road/rock surfaces only when no native stage normal map (s4) is bound.
  const bool wantDetailNormal = g_hasDetailLayers && glassPass == 0 && !pbr.normalImp &&
                                (matHint == RBR_MAT_TARMAC || matHint == RBR_MAT_ROAD_LINE ||
                                 matHint == RBR_MAT_GRAVEL || matHint == RBR_MAT_DIRT ||
                                 matHint == RBR_MAT_ROCK || matHint == RBR_MAT_SNOW) &&
                                !g_detailNormals[matHint].empty();
  if (wantDetailNormal) {
    s.detail = {};
    s.detail.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_DETAIL_LAYERS_EXT;
    s.detail.pNext = tail;
    s.detail.detailNormalTexture = g_detailNormals[matHint].c_str();
    const bool isTarmac = (matHint == RBR_MAT_TARMAC || matHint == RBR_MAT_ROAD_LINE);
    s.detail.detailNormalStrength = isTarmac ? 0.55f : 0.65f;
    s.detail.detailNormalTexcoordScale = isTarmac ? remixapi_Float2D{ 12.0f, 12.0f } : remixapi_Float2D{ 8.0f, 8.0f };
    s.detail.layerMaskTexture = L"";
    s.detail.layerMaskStrength = 0.0f;
    tail = &s.detail;
  }

  s.op = {};
  s.op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  s.op.pNext = tail;
  s.op.roughnessTexture = L"";
  s.op.metallicTexture = L"";
  s.op.albedoConstant = { 1.0f, 1.0f, 1.0f };
  s.op.opacityConstant = 1.0f;
  s.op.roughnessConstant = roughness;
  s.op.metallicConstant = 0.0f;
  if (g_hasOpenPbr && (glassPass == 0 || glassPass == 2)) {
    s.openPbr = {};
    s.openPbr.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPEN_PBR_EXT;
    s.openPbr.bodySize = static_cast<uint32_t>(sizeof(s.openPbr) - offsetof(remixapi_MaterialInfoOpenPbrEXT, bodySize));
    s.openPbr.revision = 1;
    s.openPbr.flags = REMIXAPI_OPEN_PBR_FLAG_USE_NEW_BSDF;
    bool attachCoat = false;
    s.coat = {};
    s.coat.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_CLEAR_COAT_EXT;
    s.coat.pearlescentWeight = 0.0f;
    s.coat.pearlescentExponent = 3.0f;

    if (glassPass == 2) {
      s.op.roughnessConstant = 0.01f;
      s.op.metallicConstant = 0.0f;
      s.op.albedoConstant = { 0.28f, 0.28f, 0.28f };
      s.op.opacityConstant = 1.0f;
      s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
      s.openPbr.specularWeight = 1.0f;
      s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
      s.openPbr.specularIor = 1.50f;
    } else if (pbr.isCarPbr && pbr.matMapImp) {
      if (g_hasClearCoat) {
        s.coat.clearCoatWeight = 1.0f;
        s.coat.clearCoatRoughness = 0.05f;
        attachCoat = true;
        s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_COAT;
        s.openPbr.coatColor = { 1.0f, 1.0f, 1.0f };
        s.openPbr.coatIor = 1.5f;
        s.openPbr.coatDarkening = 0.35f;
        s.openPbr.coatWeightTexture = pbr.matMapImp;
        s.openPbr.coatWeightTextureChannel = 2u;  // B channel = clearcoat weight
      }
    } else {
      switch (matHint) {
        case RBR_MAT_CAR_PAINT:
          s.op.roughnessConstant = (std::min)(roughness, 0.32f);
          s.op.metallicConstant = 0.18f;
          if (g_hasClearCoat) {
            s.coat.clearCoatWeight = 0.55f;
            s.coat.clearCoatRoughness = 0.12f;
            attachCoat = true;
            s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_COAT;
            s.openPbr.coatColor = { 1.0f, 1.0f, 1.0f };
            s.openPbr.coatIor = 1.5f;
            s.openPbr.coatDarkening = 0.35f;
          }
          break;
        case RBR_MAT_CAR_RIM:
          s.op.roughnessConstant = 0.62f;
          s.op.metallicConstant = 0.12f;
          s.openPbr.diffuseRoughness = 0.55f;
          break;
        case RBR_MAT_CAR_PLASTIC:
          s.op.roughnessConstant = 0.45f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.40f;
          break;
        case RBR_MAT_CAR_INTERIOR:
          s.op.roughnessConstant = 0.78f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.75f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_FUZZ;
          s.openPbr.fuzzWeight = 0.25f;
          s.openPbr.fuzzColor = { 0.85f, 0.85f, 0.85f };
          s.openPbr.fuzzRoughness = 0.60f;
          break;
        case RBR_MAT_TARMAC:
        case RBR_MAT_ROAD_LINE:
          s.op.roughnessConstant = (matHint == RBR_MAT_ROAD_LINE) ? 0.60f : 0.72f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.65f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.70f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.50f;
          break;
        case RBR_MAT_GRAVEL:
          s.op.roughnessConstant = 0.85f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.85f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.50f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.45f;
          break;
        case RBR_MAT_DIRT:
          s.op.roughnessConstant = 0.82f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.85f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.45f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.45f;
          break;
        case RBR_MAT_GRASS:
        case RBR_MAT_FOLIAGE:
          s.op.roughnessConstant = (matHint == RBR_MAT_GRASS) ? 0.88f : 0.82f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.75f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR | REMIXAPI_OPEN_PBR_FLAG_FUZZ;
          s.openPbr.specularWeight = 0.35f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.40f;
          s.openPbr.fuzzWeight = 0.30f;
          s.openPbr.fuzzColor = { 0.85f, 0.92f, 0.75f };
          s.openPbr.fuzzRoughness = 0.65f;
          break;
        case RBR_MAT_SNOW:
          s.op.roughnessConstant = 0.50f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.35f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.85f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.31f;
          break;
        case RBR_MAT_BUILDING:
          s.op.roughnessConstant = 0.84f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.80f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.45f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.48f;
          break;
        case RBR_MAT_WOOD:
          s.op.roughnessConstant = 0.75f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.65f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.55f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.50f;
          break;
        case RBR_MAT_ROCK:
          s.op.roughnessConstant = 0.80f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.80f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.50f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.52f;
          break;
        case RBR_MAT_METAL:
          s.op.roughnessConstant = 0.42f;
          s.op.metallicConstant = 0.75f;
          break;
        case RBR_MAT_FENCE:
          s.op.roughnessConstant = 0.60f;
          s.op.metallicConstant = 0.45f;
          break;
        case RBR_MAT_WATER:
          s.op.roughnessConstant = 0.04f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 1.0f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.333f;
          break;
        case RBR_MAT_SIGN:
          s.op.roughnessConstant = 0.58f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.30f;
          break;
        case RBR_MAT_VEHICLE_PROP:
          s.op.roughnessConstant = 0.48f;
          s.op.metallicConstant = 0.30f;
          break;
        case RBR_MAT_PEOPLE:
          s.op.roughnessConstant = 0.80f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.75f;
          break;
        case RBR_MAT_PROP:
          s.op.roughnessConstant = 0.72f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 0.65f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.50f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.48f;
          break;
        case RBR_MAT_SMOKE:
          s.op.roughnessConstant = 0.95f;
          s.op.metallicConstant = 0.0f;
          s.openPbr.diffuseRoughness = 1.0f;
          s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_SPECULAR;
          s.openPbr.specularWeight = 0.05f;
          s.openPbr.specularColor = { 1.0f, 1.0f, 1.0f };
          s.openPbr.specularIor = 1.05f;
          break;
        default:
          break;
      }
    }
    if (emissiveMaskMulAlbedo && glassPass == 0) {
      s.openPbr.flags |= REMIXAPI_OPEN_PBR_FLAG_EMISSIVE_MASK_MULTIPLIES_ALBEDO;
    }
    if (attachCoat) {
      s.coat.pNext = tail;
      tail = &s.coat;
    }
    s.openPbr.pNext = tail;
    tail = &s.openPbr;
    s.op.pNext = tail;
  } else if (glassPass == 0 && !(pbr.isCarPbr && pbr.matMapImp)) {
    switch (matHint) {
      case RBR_MAT_CAR_PAINT:    s.op.roughnessConstant = (std::min)(roughness, 0.12f); s.op.metallicConstant = 0.25f; break;
      case RBR_MAT_CAR_RIM:      s.op.roughnessConstant = 0.62f; s.op.metallicConstant = 0.12f; break;
      case RBR_MAT_CAR_PLASTIC:  s.op.roughnessConstant = 0.45f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_CAR_INTERIOR: s.op.roughnessConstant = 0.78f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_FOLIAGE:      s.op.roughnessConstant = 0.82f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_TARMAC:       s.op.roughnessConstant = 0.72f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_GRAVEL:       s.op.roughnessConstant = 0.85f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_GRASS:        s.op.roughnessConstant = 0.88f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_SNOW:         s.op.roughnessConstant = 0.50f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_BUILDING:     s.op.roughnessConstant = 0.84f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_WOOD:         s.op.roughnessConstant = 0.75f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_ROCK:         s.op.roughnessConstant = 0.80f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_METAL:        s.op.roughnessConstant = 0.42f; s.op.metallicConstant = 0.75f; break;
      case RBR_MAT_FENCE:        s.op.roughnessConstant = 0.60f; s.op.metallicConstant = 0.45f; break;
      case RBR_MAT_WATER:        s.op.roughnessConstant = 0.04f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_SMOKE:        s.op.roughnessConstant = 0.95f; s.op.metallicConstant = 0.0f; break;
      case RBR_MAT_PROP:         s.op.roughnessConstant = 0.72f; s.op.metallicConstant = 0.0f; break;
      default: break;
    }
  }
  s.op.heightTexture = L"";
  s.op.alphaTestType = 7;
  if (glassPass == 1 || glassPass == 2) {
    // Match v0.4.1 lamp_material: InstanceInfoBlendEXT drives alpha test, alpha blend, and D3DTOP_ADD tFactor.
    s.op.alphaTestType = 7;
    s.op.useDrawCallAlphaState = 1;
    s.op.blendType_hasvalue = 0;
    s.op.roughnessConstant = (glassPass == 1) ? 0.38f : 0.01f;
    s.op.metallicConstant = 0.0f;
  } else {
    if (alphaFunc >= D3DCMP_NEVER && alphaFunc < D3DCMP_ALWAYS) {
      s.op.alphaTestType = static_cast<int>(alphaFunc) - 1;
      s.op.alphaReferenceValue = static_cast<uint8_t>(alphaRef & 0xFF);
    }
    s.op.useDrawCallAlphaState = useDrawCallAlpha ? 1 : 0;
  }
  s.op.enableDlssControlMask = 1;
  s.op.dlssControlMaskIntensity = 1.0f;
  s.op.dlssControlMaskToneStrength = 0.3f;
  s.op.dlssControlMaskStructuralStrength = 0.7f;
  const bool hasUvScroll = uvScroll && (uvScroll[0] != 0.0f || uvScroll[1] != 0.0f);
  if (hasUvScroll) {
    const float rate = std::sqrt(uvScroll[0] * uvScroll[0] + uvScroll[1] * uvScroll[1]);
    if (rate > 1e-5f) {
      s.texXf = {};
      s.texXf.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TEXTURE_TRANSFORM_EXT;
      s.texXf.pNext = s.op.pNext;
      s.texXf.textureScrollRate = rate;
      s.texXf.textureScrollAngle = std::atan2(uvScroll[1], uvScroll[0]) * 57.2957795f;
      s.op.pNext = &s.texXf;
    }
  } else if (matHint == RBR_MAT_SMOKE) {
    s.texXf = {};
    s.texXf.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TEXTURE_TRANSFORM_EXT;
    s.texXf.pNext = s.op.pNext;
    s.texXf.textureScrollRate = 0.12f;
    s.texXf.textureScrollAngle = 90.0f;  // rise upward along +V when c85.yz == 0
    s.op.pNext = &s.texXf;
  }
  s.mi = {};
  s.mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  s.mi.pNext = &s.op;
  s.mi.hash = matHash ? matHash : 1;
  s.mi.albedoTexture = s.pathBuf;
  s.mi.normalTexture = L"";
  s.mi.tangentTexture = L"";
  s.mi.emissiveTexture = L"";
  s.mi.filterMode = 1;
  s.mi.wrapModeU = wrap_mode(wrapU);
  s.mi.wrapModeV = wrap_mode(wrapV);
}

remixapi_MaterialHandle base_material_for(IDirect3DBaseTexture9* t, uint64_t hx, uint32_t state,
                                          DWORD alphaFunc, DWORD alphaRef, DWORD wrapU, DWORD wrapV,
                                          float roughness, bool useDrawCallAlpha, const PbrMatInputs& pbr,
                                          bool attachAssetKey = true, uint8_t glassPass = 0,
                                          RbrMatHint shaderHint = RBR_MAT_DEFAULT,
                                          RbrWorldClass cls = RBR_WC_STATIC,
                                          const float* uvScroll = nullptr) {
  const uint32_t rq = static_cast<uint32_t>(std::lround(roughness * 100.0f));
  const int32_t suQ = uvScroll ? static_cast<int32_t>(std::lround(uvScroll[0] * 1000.0f)) : 0;
  const int32_t svQ = uvScroll ? static_cast<int32_t>(std::lround(uvScroll[1] * 1000.0f)) : 0;
  const uint64_t uvMix = (static_cast<uint64_t>(static_cast<uint32_t>(suQ)) * 0xBF58476D1CE4E5B9ull) ^
                         (static_cast<uint64_t>(static_cast<uint32_t>(svQ)) * 0x94D049BB133111EBull);
  const uint64_t mk = hx * 0x9E3779B97F4A7C15ull ^ state ^ (uint64_t(rq) << 40) ^
                      (useDrawCallAlpha ? (1ull << 62) : 0ull) ^
                      (attachAssetKey ? 0ull : (1ull << 61)) ^
                      (static_cast<uint64_t>(glassPass & 3u) << 59) ^
                      (static_cast<uint64_t>(shaderHint) << 52) ^
                      (pbr.mixHash() * 0xD6E8FEB86659FD93ull) ^ uvMix;

  uint64_t impHash = 0;
  if (!import_texture(t, hx, &impHash)) return nullptr;

  auto it = g_materials.find(mk);
  if (it != g_materials.end()) {
    if (it->second.failed) return nullptr;
    return it->second.h;
  }

  uint8_t src = 0;
  const bool isAlphaTested = (alphaFunc != D3DCMP_ALWAYS && alphaRef > 0);
  const RbrMatHint effHint = (glassPass != 0) ? RBR_MAT_DEFAULT : resolve_effective_mat_hint(hx, cls, shaderHint, &src, isAlphaTested);
  MaterialEntry& m = g_materials[mk];
  m.failed = true;
  m.texHash = hx;
  m.impHash = impHash;
  m.alphaFunc = alphaFunc;
  m.alphaRef = alphaRef;
  m.wrapU = wrapU;
  m.wrapV = wrapV;
  m.roughness = roughness;
  m.useDrawCallAlpha = useDrawCallAlpha;
  m.attachAssetKey = attachAssetKey;
  m.glassPass = glassPass;
  m.cls = cls;
  m.shaderHint = shaderHint;
  m.matHint = effHint;
  if (uvScroll) { m.uvScroll[0] = uvScroll[0]; m.uvScroll[1] = uvScroll[1]; }
  m.pbr = pbr;
  MatChainStorage s;
  fill_material_chain(hx, impHash, alphaFunc, alphaRef, wrapU, wrapV, roughness, useDrawCallAlpha, pbr, s,
                      0x5242525700000000ull ^ mk ^ (mk >> 29), attachAssetKey, glassPass, effHint, false, uvScroll);
  if (g_createMat(&s.mi, &m.h) != REMIXAPI_ERROR_CODE_SUCCESS || !m.h) { m.h = nullptr; return nullptr; }
  m.hash = s.mi.hash;
  m.failed = false;
  if (src < 4) ++g_matSrcCount[src];
  return m.h;
}

void refresh_surfmap_materials() {
  const unsigned gen = rbrrtx_surfmap_generation();
  if (gen == g_surfmapGenSeen && g_texGroundGen == g_texGroundGenSeen) return;
  g_surfmapGenSeen = gen;
  g_texGroundGenSeen = g_texGroundGen;
  if (!g_updateMat) return;
  for (auto& kv : g_materials) {
    MaterialEntry& m = kv.second;
    if (m.failed || !m.h || m.glassPass != 0) continue;
    uint8_t src = 0;
    const bool isAlphaTested = (m.alphaFunc != D3DCMP_ALWAYS && m.alphaRef > 0);
    const RbrMatHint effHint = resolve_effective_mat_hint(m.texHash, m.cls, m.shaderHint, &src, isAlphaTested);
    if (effHint == m.matHint) continue;
    MatChainStorage s;
    const float* scrollPtr = (m.uvScroll[0] != 0.0f || m.uvScroll[1] != 0.0f) ? m.uvScroll : nullptr;
    fill_material_chain(m.texHash, m.impHash, m.alphaFunc, m.alphaRef, m.wrapU, m.wrapV,
                        m.roughness, m.useDrawCallAlpha, m.pbr, s, 0,
                        m.attachAssetKey, m.glassPass, effHint, false, scrollPtr);
    s.mi.hash = 0;
    if (g_updateMat(m.h, &s.mi) == REMIXAPI_ERROR_CODE_SUCCESS) {
      m.matHint = effHint;
      if (src < 4) ++g_matSrcCount[src];
      ++g_matUpdated;
    }
  }
}

remixapi_MaterialHandle dynamic_material_for(IDirect3DBaseTexture9* t, uint64_t hx, uint32_t state, uint32_t tag,
                                             DWORD alphaFunc, DWORD alphaRef, DWORD wrapU, DWORD wrapV,
                                             float roughness, bool useDrawCallAlpha,
                                             float glow, const float rgb[3],
                                             const wchar_t* maskFile, const wchar_t* solidAlbedoFile,
                                             const PbrMatInputs& pbr, RbrMatHint matHint = RBR_MAT_DEFAULT,
                                             bool attachAssetKey = true, RbrWorldClass cls = RBR_WC_STATIC,
                                             bool emissiveMaskMulAlbedo = false) {
  const bool isAlphaTested = (alphaFunc != D3DCMP_ALWAYS && alphaRef > 0);
  matHint = resolve_effective_mat_hint(hx, cls, matHint, nullptr, isAlphaTested);
  uint64_t impHash = 0;
  if (!import_texture(t, hx, &impHash)) return nullptr;
  const uint32_t intensityQ = static_cast<uint32_t>(std::lround((std::max)(0.0f, glow) * 1000.0f));
  const uint32_t roughnessQ = static_cast<uint32_t>(std::lround(std::clamp(roughness, 0.0f, 1.0f) * 100.0f));
  const auto c10 = [](float v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 16.0f) * 63.0f)) & 0x3FFu; };
  const uint32_t rgbPack = (c10(rgb[0]) << 20) | (c10(rgb[1]) << 10) | c10(rgb[2]);
  const std::wstring maskStr = (glow > 0.001f && maskFile && maskFile[0]) ? std::wstring(maskFile) : std::wstring();
  const std::wstring solidStr = (solidAlbedoFile && solidAlbedoFile[0]) ? std::wstring(solidAlbedoFile) : std::wstring();

  // Audit Bug #5: when UpdateMaterial is unavailable, key by full quantized look + mask hash so updates are never dropped.
  uint32_t fallbackKey = tag;
  if (!g_hasUpdateMat) {
    fallbackKey ^= (intensityQ * 2654435761u) ^ rgbPack ^ (roughnessQ << 8);
    if (!maskStr.empty()) fallbackKey ^= static_cast<uint32_t>(rbrrtx_xxh3(maskStr.data(), maskStr.size() * sizeof(wchar_t)));
    fallbackKey ^= static_cast<uint32_t>(pbr.mixHash());
  }
  const DynMaterialKey dk = { hx, state, fallbackKey, static_cast<uint8_t>(matHint) };
  DynMaterialEntry& e = g_dynMaterials[dk];
  const bool needCreate = (!e.h && !e.failed);
  const bool changed = needCreate || e.intensityQ != intensityQ || e.roughnessQ != roughnessQ ||
                       e.rgbPack != rgbPack || e.maskFile != maskStr || e.solidAlbedoFile != solidStr ||
                       !(e.pbr == pbr) || e.matHint != matHint ||
                       e.emissiveMaskMulAlbedo != emissiveMaskMulAlbedo;
  if (!changed) return e.failed ? nullptr : e.h;

  MatChainStorage s;
  if (needCreate) {
    const uint64_t hk = rbrrtx_xxh3(&dk, sizeof(dk));
    e.runtimeHash = 0x524252444D000000ull ^ hk ^ (hk >> 23);
    if (!e.runtimeHash) e.runtimeHash = 1;
  }
  fill_material_chain(hx, impHash, alphaFunc, alphaRef, wrapU, wrapV, roughness, useDrawCallAlpha, pbr, s, e.runtimeHash,
                      attachAssetKey, 0, matHint, emissiveMaskMulAlbedo);
  s.mi.albedoTexture = !solidStr.empty() ? solidStr.c_str() : s.pathBuf;
  s.mi.emissiveTexture = glow > 0.001f ? (!maskStr.empty() ? maskStr.c_str() : s.pathBuf) : L"";
  s.mi.emissiveIntensity = glow > 0.001f ? glow : 0.0f;
  s.mi.emissiveColorConstant = { rgb[0], rgb[1], rgb[2] };

  if (needCreate) {
    if (g_createMat(&s.mi, &e.h) != REMIXAPI_ERROR_CODE_SUCCESS || !e.h) {
      e.h = nullptr;
      e.failed = true;
      return nullptr;
    }
    e.failed = false;
  } else if (e.h && g_updateMat) {
    s.mi.hash = 0;
    if (g_updateMat(e.h, &s.mi) == REMIXAPI_ERROR_CODE_SUCCESS) ++g_matUpdated;
  }
  e.intensityQ = intensityQ;
  e.roughnessQ = roughnessQ;
  e.rgbPack = rgbPack;
  e.maskFile = maskStr;
  e.solidAlbedoFile = solidStr;
  e.pbr = pbr;
  e.matHint = matHint;
  e.emissiveMaskMulAlbedo = emissiveMaskMulAlbedo;
  return e.h;
}

float half_to_float(uint16_t h) {
  const uint32_t e = (h >> 10) & 0x1F, mt = h & 0x3FF, sgn = (h & 0x8000u) << 16;
  const uint32_t f = e == 0 ? sgn : sgn | ((e + 112) << 23) | (mt << 13);
  float r;
  std::memcpy(&r, &f, 4);
  return r;
}

uint32_t vk_format_for_d3d_decl(BYTE type, uint32_t* decodeOut) {
  if (decodeOut) *decodeOut = 0;
  switch (type) {
    case D3DDECLTYPE_FLOAT2:    return kVkFormatR32G32Sfloat;
    case D3DDECLTYPE_FLOAT3:    return kVkFormatR32G32B32Sfloat;
    case D3DDECLTYPE_FLOAT4:    return kVkFormatR32G32B32A32Sfloat;
    case D3DDECLTYPE_FLOAT16_2: return kVkFormatR16G16Sfloat;
    case D3DDECLTYPE_D3DCOLOR:
      if (decodeOut) *decodeOut = REMIXAPI_VERTEX_DECODE_SWIZZLE_BGRA;
      return kVkFormatR8G8B8A8Unorm;
    default: return 0;
  }
}

// Compute tight object-space AABB + bounding sphere by read-locking only the position attribute.
// When windParamOff >= 0 (RLSingleTextureSway TEXCOORD1 FLOAT3), also samples (weight, freq) stats in the same lock.
bool compute_bounds_from_vb(const MeshKey& k, int posOff, float bmin[3], float bmax[3], float c[3], float& r,
                            int windParamOff = -1, float* outAvgW = nullptr, float* outAvgF = nullptr, float* outMaxF = nullptr) {
  IDirect3DVertexBuffer9* vb = static_cast<IDirect3DVertexBuffer9*>(const_cast<void*>(k.vb));
  D3DVERTEXBUFFER_DESC vd = {};
  if (FAILED(vb->lpVtbl->GetDesc(vb, &vd)) || k.numV == 0 || k.stride < 12) return false;
  const int64_t first = static_cast<int64_t>(k.base) + static_cast<int64_t>(k.minIdx);
  const int64_t vStart = static_cast<int64_t>(k.offset) + first * static_cast<int64_t>(k.stride);
  const int64_t vBytes = static_cast<int64_t>(k.numV) * static_cast<int64_t>(k.stride);
  if (vStart < 0 || vBytes <= 0 || static_cast<uint64_t>(vStart + vBytes) > vd.Size) return false;
  void* p = nullptr;
  if (FAILED(vb->lpVtbl->Lock(vb, static_cast<UINT>(vStart), static_cast<UINT>(vBytes), &p, D3DLOCK_READONLY)) || !p) return false;
  float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
  const bool sampleWind = (windParamOff >= 0 && static_cast<UINT>(windParamOff + 12) <= k.stride);
  double sumW = 0.0, sumF = 0.0;
  float maxF = 0.0f;
  unsigned windVerts = 0;
  const uint8_t* bytes = static_cast<const uint8_t*>(p);
  for (UINT i = 0; i < k.numV; ++i) {
    const uint8_t* vptr = bytes + static_cast<size_t>(i) * k.stride;
    float pos[3];
    std::memcpy(pos, vptr + posOff, 12);
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) continue;
    for (int a = 0; a < 3; ++a) {
      lo[a] = (std::min)(lo[a], pos[a]);
      hi[a] = (std::max)(hi[a], pos[a]);
    }
    if (sampleWind) {
      float wp[3];
      std::memcpy(wp, vptr + windParamOff, 12);
      if (std::isfinite(wp[0]) && std::isfinite(wp[1]) && std::fabs(wp[0]) > 1e-4f) {
        sumW += std::fabs(wp[0]);
        const float af = std::fabs(wp[1]);
        sumF += af;
        if (af > maxF) maxF = af;
        ++windVerts;
      }
    }
  }
  vb->lpVtbl->Unlock(vb);
  if (lo[0] > hi[0]) return false;
  for (int a = 0; a < 3; ++a) {
    bmin[a] = lo[a];
    bmax[a] = hi[a];
    c[a] = 0.5f * (lo[a] + hi[a]);
  }
  r = 0.5f * std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) + (hi[2] - lo[2]) * (hi[2] - lo[2]));
  if (outAvgW) *outAvgW = windVerts ? static_cast<float>(sumW / windVerts) : 0.0f;
  if (outAvgF) *outAvgF = windVerts ? static_cast<float>(sumF / windVerts) : 0.0f;
  if (outMaxF) *outMaxF = maxF;
  return true;
}

bool is_flag_wind_chunk(const MeshRecord& rec) {
  if (rec.texHash && g_flagWindTextures.count(rec.texHash) != 0) return true;
  if (rec.texHash) {
    auto it = g_surfaceClasses.find(rec.texHash);
    if (it != g_surfaceClasses.end() && (it->second == RBR_MAT_FLAG || it->second == RBR_MAT_SIGN)) return true;
  }
  // Auto-detect uncatalogued rapid-flutter flag chunks via TEXCOORD1 frequency signature on compact chunks.
  if (rec.hasWindParams && rec.windAvgFreq >= 3.5f && rec.localR > 0.0f && rec.localR <= 20.0f) return true;
  return false;
}

// Legacy CPU vertex extraction (used only when v-next buffer calls are unavailable).
int build_vertices_legacy(const MeshKey& k, std::vector<remixapi_HardcodedVertex>& out, std::vector<uint32_t>& idx,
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
  const bool allowMissingUv = (k.baseTexHash == kFallbackUntexHash) || is_car_deformable_class(static_cast<RbrWorldClass>(k.cls));
  if (posOff < 0 || (!allowMissingUv && uvOff < 0) ||
      (uvOff >= 0 && uvType != D3DDECLTYPE_FLOAT2 && uvType != D3DDECLTYPE_FLOAT3 &&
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
    if (uvOff < 0) {
      o.texcoord[0] = 0.0f; o.texcoord[1] = 0.0f;
    } else {
      const uint8_t* uv = sbase[uvStream] + static_cast<size_t>(i) * sstr[uvStream] + uvOff;
      if (uvType == D3DDECLTYPE_FLOAT16_2) {
        uint16_t h[2];
        std::memcpy(h, uv, 4);
        o.texcoord[0] = half_to_float(h[0]); o.texcoord[1] = half_to_float(h[1]);
      } else {
        std::memcpy(o.texcoord, uv, 8);
      }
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
    nrm[0] = e1[1] * e2[2] - e1[2] * e2[1]; nrm[1] = e1[2] * e2[0] - e1[0] * e2[2]; nrm[2] = e1[0] * e2[1] - e1[1] * e2[0];
  };
  auto unit = [](float v[3]) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-12f) { v[0] /= l; v[1] /= l; v[2] /= l; } else { v[0] = 0; v[1] = 1; v[2] = 0; }
  };
  out.clear(); idx.clear();
  if (smoothObj && norOff >= 0) {
    for (size_t t = 0; t + 2 < src.size(); t += 3) {
      if (src[t] >= k.numV || src[t + 1] >= k.numV || src[t + 2] >= k.numV) continue;
      idx.push_back(src[t]); idx.push_back(src[t + 1]); idx.push_back(src[t + 2]);
    }
    for (auto& v : verts) unit(v.normal);
    out.swap(verts);
  } else if (g_flat && !smoothObj) {
    out.reserve(src.size()); idx.reserve(src.size());
    for (size_t t = 0; t + 2 < src.size(); t += 3) {
      if (src[t] >= k.numV || src[t + 1] >= k.numV || src[t + 2] >= k.numV) continue;
      remixapi_HardcodedVertex a = verts[src[t]], b = verts[src[t + 1]], d = verts[src[t + 2]];
      float nrm[3]; face(a, b, d, nrm); unit(nrm);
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
      float nrm[3]; face(verts[src[t]], verts[src[t + 1]], verts[src[t + 2]], nrm);
      for (int j = 0; j < 3; ++j) for (int a = 0; a < 3; ++a) verts[src[t + j]].normal[a] += nrm[a];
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
  if (g_useVNextInst) {
    remixapi_InstanceUpdate u = {};
    u.id = p.inst;
    u.flags = REMIXAPI_INSTANCE_UPDATE_VISIBILITY;
    u.visible = visible ? 1 : 0;
    g_vnextUpdates.push_back(u);
  } else {
    remixapi_RetainedInstanceUpdate u = {};
    u.handle = p.inst;
    u.flags = REMIXAPI_RETAINED_UPDATE_VISIBILITY;
    u.visible = visible ? 1 : 0;
    g_legacyUpdates.push_back(u);
  }
  if (visible) { ++g_visibleCount; ++g_shown; } else { --g_visibleCount; ++g_hidden; }
}

void queue_transform_and_show(PlacementInstance& p, const float xf[3][4], bool show, bool exactTransform,
                              const float localC[3], float localR) {
  if (!p.inst) return;
  const bool moved = !transform_within_deadband(p.lastTransform, xf, exactTransform);
  const bool visChange = show && !p.visible;
  if (!moved && !visChange) return;
  if (g_useVNextInst) {
    remixapi_InstanceUpdate u = {};
    u.id = p.inst;
    if (moved) {
      u.flags |= REMIXAPI_INSTANCE_UPDATE_TRANSFORM;
      std::memcpy(u.transform, xf, sizeof(float) * 12);
      std::memcpy(p.lastTransform, xf, sizeof(float) * 12);
      transform_sphere(localC, localR, xf, p.worldC, p.worldR);
      ++g_moved;
    }
    if (visChange) {
      u.flags |= REMIXAPI_INSTANCE_UPDATE_VISIBILITY;
      u.visible = 1;
      p.visible = true;
      ++g_visibleCount; ++g_shown;
    }
    g_vnextUpdates.push_back(u);
  } else {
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
      ++g_visibleCount; ++g_shown;
    }
    g_legacyUpdates.push_back(u);
  }
}

void flush_updates() {
  if (g_useVNextInst) {
    if (!g_vnextUpdates.empty() && g_updateVNextInst) {
      for (size_t i = 0; i < g_vnextUpdates.size(); i += 512)
        g_updateVNextInst(g_vnextUpdates.data() + i, static_cast<uint32_t>((std::min)(g_vnextUpdates.size() - i, size_t(512))));
    }
    g_vnextUpdates.clear();
  } else {
    if (!g_legacyUpdates.empty() && g_updateInst) {
      for (size_t i = 0; i < g_legacyUpdates.size(); i += 512)
        g_updateInst(g_legacyUpdates.data() + i, static_cast<uint32_t>((std::min)(g_legacyUpdates.size() - i, size_t(512))));
    }
    g_legacyUpdates.clear();
  }
}

void destroy_inst_batch(const std::vector<uint64_t>& ids) {
  if (ids.empty()) return;
  if (g_useVNextInst && g_destroyVNextInst) {
    for (size_t i = 0; i < ids.size(); i += 512)
      g_destroyVNextInst(ids.data() + i, static_cast<uint32_t>((std::min)(ids.size() - i, size_t(512))));
  } else if (g_destroyInst) {
    for (size_t i = 0; i < ids.size(); i += 512)
      g_destroyInst(ids.data() + i, static_cast<uint32_t>((std::min)(ids.size() - i, size_t(512))));
  }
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
  // Flush any pending updates before destroying instances so UpdateInstances never sees a dead ID.
  flush_updates();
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
  destroy_inst_batch(insts);
  rec.placements.clear();
  release_mesh_handle(rec);
}

void watch_buffer(const void* buf, bool isCar) {
  if (!buf) return;
  auto& wi = g_bufWrites[buf];
  if (isCar) wi.isCarClass = true;
  if (g_watched.insert(buf).second) rbrrtx_watch_buffer_writes(const_cast<void*>(buf), nullptr);
}

void watch_ib(const void* ib, bool isCar) {
  if (!ib) return;
  auto& wi = g_bufWrites[ib];
  if (isCar) wi.isCarClass = true;
  if (g_watched.insert(ib).second) rbrrtx_watch_buffer_writes(nullptr, const_cast<void*>(ib));
}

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

// Zero-copy v-next 1.5+ mesh builder (ImportD3D9Buffer + CreateMeshFromBuffers).
// When skinSnap != nullptr, stream 0 uses our static host rest-pose + blend weights/indices buffer (zero per-frame VB uploads).
// Returns: -1 success, >= 0 refusal code, -2 fallback to legacy CPU builder.
int create_mesh_vnext(const MeshKey& k, MeshRecord& rec, uint64_t hx,
                      IDirect3DVertexBuffer9* vb, IDirect3DIndexBuffer9* ib,
                      IDirect3DVertexBuffer9* sb[3], bool forceUpdatable = false,
                      const RbrSkinnedVbSnapshot* skinSnap = nullptr) {
  if (!g_useVNextBufs || !k.decl || !vb || !ib || k.numV == 0 || k.prims == 0) return -2;
  if ((k.stride & 3u) != 0) return -2;
  const bool useSkin = (skinSnap != nullptr && !skinSnap->fallback && k.base == 0 &&
                        k.minIdx + k.numV <= skinSnap->numVerts);

  IDirect3DVertexDeclaration9* decl = static_cast<IDirect3DVertexDeclaration9*>(const_cast<void*>(k.decl));
  D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
  UINT n = MAXD3DDECLLENGTH + 1;
  if (FAILED(decl->lpVtbl->GetDeclaration(decl, el, &n))) return 2;

  D3DVERTEXBUFFER_DESC vd = {};
  D3DINDEXBUFFER_DESC id = {};
  if (FAILED(vb->lpVtbl->GetDesc(vb, &vd)) || FAILED(ib->lpVtbl->GetDesc(ib, &id))) return 3;
  const bool isCar = !useSkin && (is_car_deformable_class(rec.cls) || forceUpdatable);
  const bool anyDynamic = !useSkin && (((vd.Usage & D3DUSAGE_DYNAMIC) != 0) || ((id.Usage & D3DUSAGE_DYNAMIC) != 0));

  const UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2;
  const uint64_t iStart = static_cast<uint64_t>(k.startIdx) * isz;
  const uint64_t iBytes = static_cast<uint64_t>(k.prims) * 3 * isz;
  if (iStart + iBytes > id.Size) return 3;

  // Map D3D streams used by position / normal / texcoord0 / texcoord1 (foliage wind params) / color0 / skinning.
  int posOff = -1;
  int windParamOff = -1;
  int streamMap[3] = { -1, -1, -1 };
  remixapi_VertexStream streams[3] = {};
  uint32_t streamCount = 0;
  remixapi_VertexAttribute attrs[7] = {};
  uint32_t attrCount = 0;
  bool havePos = false, haveUv = false;
  rec.hasWindParams = false;
  rec.texHash = hx;
  rec.windAvgWeight = rec.windAvgFreq = rec.windMaxFreq = 0.0f;

  if (useSkin) {
    const remixapi_BufferId hostBuf = ensure_skin_host_buffer(vb, k.vbGen, *skinSnap);
    if (!hostBuf) return -2;
    const int sIdx = static_cast<int>(streamCount++);
    streams[sIdx] = {};
    streams[sIdx].range.buffer = hostBuf;
    streams[sIdx].range.offset = 0;
    streams[sIdx].range.size = static_cast<uint64_t>(skinSnap->numVerts) * sizeof(SkinHostVertex);
    streams[sIdx].stride = sizeof(SkinHostVertex);
    streamMap[0] = sIdx;

    auto add_skin_attr = [&](uint32_t sem, uint32_t off, uint32_t fmt) {
      remixapi_VertexAttribute& a = attrs[attrCount++];
      a = {};
      a.semantic = sem;
      a.stream = static_cast<uint32_t>(sIdx);
      a.offset = off;
      a.format = fmt;
    };
    add_skin_attr(REMIXAPI_VERTEX_SEMANTIC_POSITION, offsetof(SkinHostVertex, pos), kVkFmtR32G32B32Sfloat);
    add_skin_attr(REMIXAPI_VERTEX_SEMANTIC_NORMAL, offsetof(SkinHostVertex, norm), kVkFmtR32G32B32Sfloat);
    add_skin_attr(REMIXAPI_VERTEX_SEMANTIC_BLEND_WEIGHTS, offsetof(SkinHostVertex, weights), kVkFmtR32G32B32A32Sfloat);
    add_skin_attr(REMIXAPI_VERTEX_SEMANTIC_BLEND_INDICES, offsetof(SkinHostVertex, indices), kVkFmtR8G8B8A8Uint);
    posOff = 0;
    havePos = true;
  }

  auto ensure_stream = [&](int d3dSt) -> int {
    if (d3dSt < 0 || d3dSt > 2) return -1;
    if (streamMap[d3dSt] >= 0) return streamMap[d3dSt];
    IDirect3DVertexBuffer9* b = (d3dSt == 0) ? vb : sb[d3dSt];
    if (!b) return -1;
    const unsigned bGen = (d3dSt == 0) ? k.vbGen : (d3dSt == 1 ? k.s1Gen : k.s2Gen);
    const UINT bOff = (d3dSt == 0) ? k.offset : (d3dSt == 1 ? k.s1Off : k.s2Off);
    const UINT bStr = (d3dSt == 0) ? k.stride : (d3dSt == 1 ? k.s1Stride : k.s2Stride);
    if (!bStr || (bStr & 3u) != 0) {
      if (is_dynamic_class(rec.cls)) {
        static std::unordered_set<uint64_t> s_logged;
        if (s_logged.insert(hx ^ 0x1111ull).second)
          wlog(L"api world vnext fallback: tex=%016llX cls=%d st=%d bad stride=%u", hx, static_cast<int>(rec.cls), d3dSt, bStr);
      }
      return -1;
    }
    const int64_t baseOff = static_cast<int64_t>(bOff) + static_cast<int64_t>(k.base) * static_cast<int64_t>(bStr);
    if (baseOff < 0 || (baseOff & 3) != 0) {
      if (is_dynamic_class(rec.cls)) {
        static std::unordered_set<uint64_t> s_logged;
        if (s_logged.insert(hx ^ 0x2222ull).second)
          wlog(L"api world vnext fallback: tex=%016llX cls=%d st=%d bad baseOff=%lld (bOff=%u base=%d stride=%u)",
               hx, static_cast<int>(rec.cls), d3dSt, static_cast<long long>(baseOff), bOff, k.base, bStr);
      }
      return -1;
    }
    D3DVERTEXBUFFER_DESC bd = {};
    if (FAILED(b->lpVtbl->GetDesc(b, &bd))) return -1;
    if (static_cast<uint64_t>(baseOff) + static_cast<uint64_t>(k.minIdx + k.numV) * bStr > bd.Size) {
      if (is_dynamic_class(rec.cls)) {
        static std::unordered_set<uint64_t> s_logged;
        if (s_logged.insert(hx ^ 0x3333ull).second)
          wlog(L"api world vnext fallback: tex=%016llX cls=%d st=%d vb OOB baseOff=%lld minIdx=%u numV=%u stride=%u size=%u",
               hx, static_cast<int>(rec.cls), d3dSt, static_cast<long long>(baseOff), k.minIdx, k.numV, bStr, bd.Size);
      }
      return -1;
    }
    const bool dynBuf = isCar || ((bd.Usage & D3DUSAGE_DYNAMIC) != 0);
    const remixapi_BufferId bufId = ensure_imported_buffer(b, bGen, dynBuf);
    if (!bufId) {
      if (is_dynamic_class(rec.cls)) {
        static std::unordered_set<uint64_t> s_logged;
        if (s_logged.insert(hx ^ 0x4444ull).second)
          wlog(L"api world vnext fallback: tex=%016llX cls=%d st=%d ImportD3D9Buffer failed (dyn=%d usage=0x%lX)",
               hx, static_cast<int>(rec.cls), d3dSt, dynBuf ? 1 : 0, bd.Usage);
      }
      return -1;
    }
    const int idx = static_cast<int>(streamCount++);
    streams[idx] = {};
    streams[idx].range.buffer = bufId;
    streams[idx].range.offset = static_cast<uint64_t>(baseOff);
    streams[idx].range.size = static_cast<uint64_t>(bd.Size - baseOff);
    streams[idx].stride = bStr;
    streamMap[d3dSt] = idx;
    return idx;
  };

  for (UINT i = 0; i < n && el[i].Stream != 0xFF && attrCount < 7; ++i) {
    if ((el[i].Offset & 3u) != 0) continue;
    if (useSkin && el[i].Stream == 0 && (el[i].Usage == D3DDECLUSAGE_POSITION || el[i].Usage == D3DDECLUSAGE_NORMAL)) {
      continue; // Already bound from static host rest-pose + skinning stream 0.
    }
    uint32_t sem = 0, decode = 0;
    bool take = false;
    bool isWindParams = false;
    if (el[i].UsageIndex == 1) {
      if (rec.cls == RBR_WC_FOLIAGE && g_windRev >= 3 &&
          el[i].Usage == D3DDECLUSAGE_TEXCOORD && el[i].Type == D3DDECLTYPE_FLOAT3) {
        sem = REMIXAPI_VERTEX_SEMANTIC_TEXCOORD1;
        take = true;
        isWindParams = true;
      } else {
        continue;
      }
    } else if (el[i].UsageIndex != 0) {
      continue;
    } else if (el[i].Usage == D3DDECLUSAGE_POSITION && el[i].Stream == 0 &&
               (el[i].Type == D3DDECLTYPE_FLOAT3 || el[i].Type == D3DDECLTYPE_FLOAT4)) {
      sem = REMIXAPI_VERTEX_SEMANTIC_POSITION;
      posOff = el[i].Offset;
      take = true;
      havePos = true;
    } else if (el[i].Usage == D3DDECLUSAGE_NORMAL && el[i].Type == D3DDECLTYPE_FLOAT3) {
      sem = REMIXAPI_VERTEX_SEMANTIC_NORMAL;
      take = true;
    } else if (el[i].Usage == D3DDECLUSAGE_TEXCOORD) {
      sem = REMIXAPI_VERTEX_SEMANTIC_TEXCOORD0;
      take = true;
      haveUv = true;
    } else if (el[i].Usage == D3DDECLUSAGE_COLOR && el[i].Type == D3DDECLTYPE_D3DCOLOR) {
      sem = REMIXAPI_VERTEX_SEMANTIC_COLOR0;
      take = true;
    }
    if (!take) continue;
    const uint32_t fmt = vk_format_for_d3d_decl(el[i].Type, &decode);
    if (!fmt) continue;
    const int sIdx = ensure_stream(el[i].Stream);
    if (sIdx < 0) return -2;
    remixapi_VertexAttribute& a = attrs[attrCount++];
    a = {};
    a.semantic = sem;
    a.stream = static_cast<uint32_t>(sIdx);
    a.offset = el[i].Offset;
    a.format = fmt;
    a.decode = decode;
    if (isWindParams) {
      rec.hasWindParams = true;
      if (el[i].Stream == 0) windParamOff = el[i].Offset;
    }
  }

  if (!havePos || posOff < 0 || streamCount == 0) {
    if (is_dynamic_class(rec.cls)) {
      static std::unordered_set<uint64_t> s_logged;
      if (s_logged.insert(hx ^ 0x5555ull).second)
        wlog(L"api world vnext fallback: tex=%016llX cls=%d missing pos/stream (havePos=%d haveUv=%d posOff=%d streamCount=%u)",
             hx, static_cast<int>(rec.cls), havePos ? 1 : 0, haveUv ? 1 : 0, posOff, streamCount);
    }
    return -2;
  }
  (void)haveUv;

  float bmin[3], bmax[3];
  if (useSkin) {
    bmin[0] = bmin[1] = bmin[2] = 1e30f;
    bmax[0] = bmax[1] = bmax[2] = -1e30f;
    for (UINT vi = 0; vi < k.numV; ++vi) {
      const float* p = skinSnap->restPosNorm + static_cast<size_t>(k.minIdx + vi) * 6u;
      for (int c = 0; c < 3; ++c) {
        if (p[c] < bmin[c]) bmin[c] = p[c];
        if (p[c] > bmax[c]) bmax[c] = p[c];
      }
    }
    for (int c = 0; c < 3; ++c) {
      rec.localC[c] = 0.5f * (bmin[c] + bmax[c]);
    }
    const float dx = bmax[0] - bmin[0], dy = bmax[1] - bmin[1], dz = bmax[2] - bmin[2];
    rec.localR = 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);
  } else {
    // Static D3DUSAGE_WRITEONLY VBs are still readable via D3DLOCK_READONLY under DXVK/bridge;
    // only skip D3DUSAGE_DYNAMIC VBs to avoid stalling dynamic ring buffers.
    const bool canReadVb = (vd.Usage & D3DUSAGE_DYNAMIC) == 0;
    if (!canReadVb || !compute_bounds_from_vb(k, posOff, bmin, bmax, rec.localC, rec.localR,
                                              windParamOff, &rec.windAvgWeight, &rec.windAvgFreq, &rec.windMaxFreq)) {
      const float ext = isCar ? 4.0f : (is_local_space_class(rec.cls) ? 50.0f : 2000.0f);
      bmin[0] = bmin[1] = bmin[2] = -ext;
      bmax[0] = bmax[1] = bmax[2] = ext;
      rec.localC[0] = rec.localC[1] = rec.localC[2] = 0.0f;
      rec.localR = ext * 1.7321f;
    } else if (rec.hasWindParams && g_loggedSwayTextures.insert(hx).second) {
      wlog(L"api world sway: tex=%016llX verts=%u r=%.1fm avgW=%.3f avgF=%.3f maxF=%.3f -> %s",
           hx, k.numV, rec.localR, rec.windAvgWeight, rec.windAvgFreq, rec.windMaxFreq,
           is_flag_wind_chunk(rec) ? L"FLAG" : L"foliage");
    }
  }

  const bool dynIb = isCar || ((id.Usage & D3DUSAGE_DYNAMIC) != 0);
  const remixapi_BufferId ibId = ensure_imported_buffer(ib, k.ibGen, dynIb);
  if (!ibId) return -2;

  ensure_scene_conventions();

  struct HashData {
    uint64_t hx; uint32_t matState; uint8_t smooth; uint8_t passSlot; uint32_t minIdx, numV, prims, startIdx;
    float bmin[3], bmax[3];
    uint64_t restPoseHash;
  } hd = { hx, k.matState, k.smooth, k.passSlot, k.minIdx, k.numV, k.prims, k.startIdx,
           { bmin[0], bmin[1], bmin[2] }, { bmax[0], bmax[1], bmax[2] },
           useSkin ? skinSnap->restPoseHash : 0ull };
  const uint64_t contentHash = rbrrtx_xxh3(&hd, sizeof(hd));

  remixapi_SubmeshDesc sm = {};
  sm.firstIndex = k.startIdx;
  sm.indexCount = k.prims * 3;
  sm.baseVertex = 0;  // k.base already baked into stream.range.offset
  sm.firstVertex = k.minIdx;
  sm.vertexCount = k.numV;
  sm.flags = 0;
  sm.material = reinterpret_cast<uint64_t>(rec.baseMat);
  sm.boundsMin = { bmin[0], bmin[1], bmin[2] };
  sm.boundsMax = { bmax[0], bmax[1], bmax[2] };

  remixapi_AssetKeyEXT ak = {};
  ak.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
  ak.key = contentHash;

  remixapi_MeshDescInfo mdi = {};
  mdi.sType = REMIXAPI_STRUCT_TYPE_MESH_DESC_INFO;
  mdi.pNext = &ak;
  mdi.flags = (isCar || anyDynamic) ? REMIXAPI_MESH_FLAG_UPDATABLE : 0u;
  mdi.hash = 0x5242525656000000ull + ++g_meshSerial;
  mdi.streams_values = streams;
  mdi.streams_count = streamCount;
  mdi.attributes_values = attrs;
  mdi.attributes_count = attrCount;
  mdi.indices.range.buffer = ibId;
  mdi.indices.range.offset = 0;
  mdi.indices.range.size = id.Size;
  mdi.indices.indexType = (isz == 4) ? kVkIndexTypeUint32 : kVkIndexTypeUint16;
  mdi.indices.topology = kVkTopologyTriangleList;
  mdi.submeshes_values = &sm;
  mdi.submeshes_count = 1;

  remixapi_MeshHandle outHandle = nullptr;
  const remixapi_ErrorCode err = g_createMeshFromBuffers(&mdi, &outHandle);
  if (err != REMIXAPI_ERROR_CODE_SUCCESS || !outHandle) {
    if (is_dynamic_class(rec.cls)) {
      static std::unordered_set<uint64_t> s_logged;
      if (s_logged.insert(hx ^ 0x6666ull).second)
        wlog(L"api world vnext fallback: tex=%016llX cls=%d CreateMeshFromBuffers failed err=%d (haveUv=%d attrCount=%u streams=%u)",
             hx, static_cast<int>(rec.cls), static_cast<int>(err), haveUv ? 1 : 0, attrCount, streamCount);
    }
    return -2;
  }

  rec.mesh = outHandle;
  rec.runtimeMeshHash = mdi.hash;
  rec.contentHash = contentHash;
  rec.vnextBuffers = true;
  rec.updatable = (mdi.flags & REMIXAPI_MESH_FLAG_UPDATABLE) != 0;
  rec.sharedHandle = false;
  rec.needsRefresh = false;

  auto index_mesh_buffers = [&](const MeshKey& mk) {
    auto add = [&](const void* buf) {
      if (!buf) return;
      g_bufToMeshes[buf].push_back(mk);
    };
    add(mk.vb);
    if (mk.ib && mk.ib != mk.vb) add(mk.ib);
    if (mk.s1 && mk.s1 != mk.vb && mk.s1 != mk.ib) add(mk.s1);
    if (mk.s2 && mk.s2 != mk.vb && mk.s2 != mk.ib && mk.s2 != mk.s1) add(mk.s2);
  };
  if (!useSkin) watch_buffer(vb, isCar);
  watch_ib(ib, isCar);
  for (int st = 1; st <= 2; ++st)
    if (sb[st]) watch_buffer(sb[st], isCar);
  index_mesh_buffers(k);
  ++g_built;
  ++g_vnextMeshBuilt;
  ++g_builtFrame;
  g_vertsFrame += k.numV;
  return -1;
}

bool create_or_refresh_mesh(const MeshKey& k, MeshRecord& rec, IDirect3DBaseTexture9* tex, uint64_t hx,
                            DWORD alphaFunc, DWORD alphaRef, DWORD wrapU, DWORD wrapV,
                            float roughness, bool useDrawCallAlpha, bool isRefresh,
                            IDirect3DVertexBuffer9* vb, IDirect3DIndexBuffer9* ib,
                            IDirect3DVertexBuffer9* sb[3], bool* outHandleChanged = nullptr,
                            const PbrMatInputs& pbrInputs = PbrMatInputs{},
                            uint8_t glassPass = 0, RbrMatHint matHint = RBR_MAT_DEFAULT,
                            bool forceUpdatable = false, const float* uvScroll = nullptr,
                            const RbrSkinnedVbSnapshot* skinSnap = nullptr) {
  if (outHandleChanged) *outHandleChanged = false;

  // Fast path: in-place v-next UpdateMeshFromBuffers for updatable meshes (Audit Bug #2).
  if (isRefresh && rec.vnextBuffers && rec.updatable && g_updateMeshFromBuffers && rec.mesh) {
    remixapi_MeshUpdateInfo upd = {};
    upd.sType = REMIXAPI_STRUCT_TYPE_MESH_UPDATE_INFO;
    upd.submesh = ~0u;
    upd.firstVertex = k.minIdx;
    upd.vertexCount = k.numV;
    if (g_updateMeshFromBuffers(rec.mesh, &upd) == REMIXAPI_ERROR_CODE_SUCCESS) {
      rec.needsRefresh = false;
      ++g_refreshed;
      return true;
    }
  }
  // Sporadic non-car refresh on a v-next non-updatable mesh: recreate with REMIXAPI_MESH_FLAG_UPDATABLE.
  if (isRefresh && rec.vnextBuffers && !rec.updatable && g_useVNextBufs) {
    release_mesh_handle(rec);
    if (create_mesh_vnext(k, rec, hx, vb, ib, sb, true) == -1) {
      if (outHandleChanged) *outHandleChanged = true;
      ++g_refreshed;
      return true;
    }
    return false;
  }

  if (!isRefresh) {
    if (!hx) { ++g_refused[0]; return false; }
    if (tex->lpVtbl->GetType(tex) != D3DRTYPE_TEXTURE) { ++g_refused[1]; return false; }
    // Omit AssetKeyEXT on RBR_WC_GLASS so rbr_car_glass\mod.usda (no diffuse_texture) does not replace API glass outright.
    rec.baseMat = base_material_for(tex, hx, k.matState, alphaFunc, alphaRef, wrapU, wrapV, roughness, useDrawCallAlpha, pbrInputs,
                                    rec.cls != RBR_WC_GLASS, glassPass, matHint, rec.cls, uvScroll);
    if (!rec.baseMat) {
      ++g_refused[g_textures.count(hx) && !g_textures[hx].h ? 1 : 4];
      return false;
    }
    if (g_useVNextBufs) {
      const int vres = create_mesh_vnext(k, rec, hx, vb, ib, sb, forceUpdatable, skinSnap);
      if (vres == -1) return true;
      if (vres >= 0) { ++g_refused[vres]; return false; }
      // vres == -2: fall through to legacy CPU builder
    }
  }

  std::vector<remixapi_HardcodedVertex> verts;
  std::vector<uint32_t> idx;
  int why = build_vertices_legacy(k, verts, idx, rec.localC, rec.localR, k.smooth != 0);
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
      [](const void* data, size_t size) -> uint64_t { return rbrrtx_xxh3(data, size); }) ^
      (static_cast<uint64_t>(k.passSlot) * 0x9E3779B97F4A7C15ull);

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

  bool useRefreshExt = isRefresh;
  bool detachedNewHandle = false;
  uint64_t targetRuntimeHash = rec.runtimeMeshHash;
  if (isRefresh && rec.sharedHandle) {
    auto sit = g_sharedMeshes.find(rec.contentHash);
    if (sit != g_sharedMeshes.end() && sit->second.refs > 1) {
      --sit->second.refs;
      rec.sharedHandle = false;
      targetRuntimeHash = 0x5242525757000000ull + ++g_meshSerial;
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
  rec.runtimeMeshHash = isRefresh ? targetRuntimeHash
                                  : (allowShare ? (0x5242525700000000ull ^ contentHash) : (0x5242525757000000ull + ++g_meshSerial));
  if (!rec.runtimeMeshHash) rec.runtimeMeshHash = 1;
  mi.hash = rec.runtimeMeshHash;
  mi.surfaces_values = &sf;
  mi.surfaces_count = 1;

  remixapi_MeshHandle outHandle = nullptr;
  const remixapi_ErrorCode err = (useRefreshExt || !g_createMeshBatched) ? g_createMesh(&mi, &outHandle)
                                                                        : g_createMeshBatched(&mi, &outHandle);
  if (err != REMIXAPI_ERROR_CODE_SUCCESS || !outHandle) {
    if (!isRefresh) ++g_refused[5];
    return false;
  }

  rec.mesh = outHandle;
  rec.contentHash = contentHash;
  rec.vnextBuffers = false;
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
  {
    auto add = [&](const void* buf) {
      if (!buf) return;
      g_bufToMeshes[buf].push_back(k);
    };
    add(k.vb);
    if (k.ib && k.ib != k.vb) add(k.ib);
    if (k.s1 && k.s1 != k.vb && k.s1 != k.ib) add(k.s1);
    if (k.s2 && k.s2 != k.vb && k.s2 != k.ib && k.s2 != k.s1) add(k.s2);
  }
  ++g_built;
  ++g_builtFrame;
  g_vertsFrame += static_cast<unsigned>(verts.size());
  g_sentMB += (verts.size() * sizeof(remixapi_HardcodedVertex) + idx.size() * 4) / 1048576.0;
  return true;
}

void describe_or_replace_inst(const MeshRecord& rec, PlacementInstance& p, const float xf[3][4],
                              const BlendState& blend, remixapi_MaterialHandle matOverride, bool isNew) {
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

  if (g_useVNextInst) {
    ensure_scene_conventions();
    remixapi_InstanceDescInfo di = {};
    di.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_DESC_INFO;
    di.pNext = head;
    di.id = p.inst;
    di.mesh = rec.mesh;
    di.doubleSided = blend.doubleSided;
    if (is_dynamic_class(rec.cls)) di.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ANTI_CULLING;
    if (blend.alphaBlendEnabled != 0) di.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_OPACITY_MICROMAP;
    std::memcpy(di.transform, xf, sizeof(float) * 12);
    g_describeInst(&di, 1);
  } else if (isNew) {
    remixapi_InstanceInfo ii = {};
    ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    ii.pNext = head;
    ii.mesh = rec.mesh;
    ii.doubleSided = blend.doubleSided;
    if (is_dynamic_class(rec.cls)) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ANTI_CULLING;
    if (blend.alphaBlendEnabled != 0) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_OPACITY_MICROMAP;
    std::memcpy(ii.transform.matrix, xf, sizeof(float) * 12);
    uint64_t handle = 0;
    if (g_createInst(&ii, 1, &handle) == REMIXAPI_ERROR_CODE_SUCCESS && handle) p.inst = handle;
    else p.inst = 0;
  } else if (g_updateInstOne) {
    remixapi_InstanceInfo ii = {};
    ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    ii.pNext = head;
    ii.mesh = rec.mesh;
    ii.doubleSided = blend.doubleSided;
    if (is_dynamic_class(rec.cls)) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ANTI_CULLING;
    if (blend.alphaBlendEnabled != 0) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_OPACITY_MICROMAP;
    std::memcpy(ii.transform.matrix, xf, sizeof(float) * 12);
    g_updateInstOne(p.inst, &ii);
  }
  std::memcpy(p.lastTransform, xf, sizeof(float) * 12);
  transform_sphere(rec.localC, rec.localR, xf, p.worldC, p.worldR);
  p.blend = blend;
  p.matOverride = matOverride;
}

bool create_or_update_placement(MeshRecord& rec, const float xf[3][4], bool exactTransform,
                                const BlendState& blend, remixapi_MaterialHandle matOverride,
                                unsigned passSlot) {
  const float worldPos[3] = { xf[0][3], xf[1][3], xf[2][3] };
  const float maxVisDistSq = is_dynamic_class(rec.cls) ? 1e30f : (rec.cls == RBR_WC_IO) ? 36.0f : 0.25f;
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
    if (p.blend != blend) {
      describe_or_replace_inst(rec, p, xf, blend, matOverride, false);
      if (!p.visible) queue_visibility(p, true);
    } else if (p.matOverride != matOverride) {
      if (g_useVNextInst) {
        p.matOverride = matOverride;
        remixapi_InstanceUpdate u = {};
        u.id = p.inst;
        u.flags = REMIXAPI_INSTANCE_UPDATE_MATERIAL;
        u.material = reinterpret_cast<uint64_t>(matOverride);
        g_vnextUpdates.push_back(u);
        queue_transform_and_show(p, xf, true, exactTransform, rec.localC, rec.localR);
      } else {
        describe_or_replace_inst(rec, p, xf, blend, matOverride, false);
        if (!p.visible) queue_visibility(p, true);
      }
    } else {
      queue_transform_and_show(p, xf, true, exactTransform, rec.localC, rec.localR);
    }
    return true;
  }

  PlacementInstance p;
  p.pickingId = 0x40000000u | (++g_pickSerial & 0x3FFFFFFFu);
  p.passSlot = passSlot;
  p.visible = true;
  p.seen = g_frame;
  if (g_useVNextInst) p.inst = g_nextInstId++;
  describe_or_replace_inst(rec, p, xf, blend, matOverride, true);
  if (!p.inst) { ++g_refused[5]; return false; }
  rec.placements.push_back(p);
  ++g_live;
  ++g_visibleCount;
  return true;
}

bool draw_instance_immediate(remixapi_MeshHandle mesh, const float xf[3][4], const BlendState& blend,
                             remixapi_MaterialHandle matOverride, bool ignoreAntiCull, bool ignoreOmm = false,
                             const remixapi_InstanceInfoWindEXT* windExt = nullptr,
                             const remixapi_InstanceInfoBonePaletteEXT* boneExt = nullptr) {
  if (!g_drawInst || !mesh) return false;
  remixapi_InstanceInfoBlendEXT bl = {};
  fill_blend_ext(blend, bl);
  remixapi_InstanceInfoMaterialOverrideEXT mo = {};
  remixapi_InstanceInfoWindEXT windCopy = {};
  remixapi_InstanceInfoBonePaletteEXT boneCopy = {};
  void* head = &bl;
  if (g_hasMatOverride && matOverride != nullptr) {
    mo.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT;
    mo.pNext = head;
    mo.material = matOverride;
    head = &mo;
  }
  if (windExt != nullptr) {
    windCopy = *windExt;
    windCopy.pNext = head;
    head = &windCopy;
  }
  if (boneExt != nullptr) {
    boneCopy = *boneExt;
    boneCopy.pNext = head;
    head = &boneCopy;
  }
  remixapi_InstanceInfo ii = {};
  ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  ii.pNext = head;
  ii.mesh = mesh;
  ii.doubleSided = blend.doubleSided;
  if (ignoreAntiCull) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ANTI_CULLING;
  if (ignoreOmm) ii.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_OPACITY_MICROMAP;
  std::memcpy(ii.transform.matrix, xf, sizeof(float) * 12);
  return g_drawInst(&ii) == REMIXAPI_ERROR_CODE_SUCCESS;
}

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

  // Route untextured car/lamp/prop draws (e.g. Lada #480 taillight, Fiesta #272 mirror triangle, untextured 3D FF) via 1x1 fallback texture.
  bool usedFallbackTex = false;
  if (!tex && (d.cls == RBR_WC_CAR || d.cls == RBR_WC_LAMP || d.cls == RBR_WC_PROP)) {
    if (IDirect3DTexture9* fb = ensure_fallback_tex(dev)) {
      tex = reinterpret_cast<IDirect3DBaseTexture9*>(fb);
      tex->lpVtbl->AddRef(tex);
      usedFallbackTex = true;
    }
  }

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
  const uint64_t hx = tex ? (usedFallbackTex ? kFallbackUntexHash : rbrrtx_texture_hash(tex)) : 0;
  const bool keepSingleLampMesh = (d.cls == RBR_WC_LAMP && g_hasMatOverride);
  k.baseTexHash = keepSingleLampMesh ? 0ull : hx;
  k.matState = useDrawCallAlpha
                 ? (((wu & 0x7) << 14) | ((wv & 0x7) << 17))
                 : ((func & 0xF) | ((ref & 0xFF) << 4) | ((wu & 0x7) << 14) | ((wv & 0x7) << 17));
  k.smooth = (is_local_space_class(d.cls) ? 1u : 0u);
  k.cls = static_cast<uint8_t>(d.cls);
  k.passSlot = static_cast<uint8_t>(passSlot & 0xFF);
  k.skinned = 0;

  RbrSkinnedVbSnapshot skinSnap = {};
  const bool hasSkinCapture = (vb != nullptr) && rbrrtx_skinning_lookup(vb, &skinSnap);
  const bool canGpuSkin = hasSkinCapture && g_gpuSkinningEnabled && g_hasBonePalette &&
                          g_createHostBuffer && g_bufferWritten && g_drawInst &&
                          !skinSnap.fallback && k.base == 0 && (k.minIdx + k.numV <= skinSnap.numVerts) &&
                          skinSnap.restPosNorm && skinSnap.blendWeights && skinSnap.blendIndices && skinSnap.bonePalette;
  if (canGpuSkin) {
    // Hide any active Track 1 retained placement on the non-skinned counterpart when switching into GPU skinning.
    if (auto prevIt = g_meshes.find(k); prevIt != g_meshes.end()) {
      for (auto& p : prevIt->second.placements) {
        p.seen = g_frame;
        if (p.visible) queue_visibility(p, false);
      }
    }
    k.skinned = 1;
  } else if (hasSkinCapture) {
    ++g_skinFallbackDrawsFrame;
    ++g_skinFallbackDrawsLog;
  }

  const uint8_t glassPass = (d.cls == RBR_WC_GLASS) ? ((passSlot == 1u || (explicitBlend && explicitBlend->alphaBlendEnabled)) ? 2u : 1u) : 0u;
  const DWORD matAlphaFunc = (glassPass == 1u) ? D3DCMP_GREATEREQUAL
                           : (glassPass == 2u) ? ((explicitBlend && explicitBlend->alphaTestEnabled)
                                                    ? static_cast<DWORD>(explicitBlend->alphaTestOp + 1) : D3DCMP_ALWAYS)
                           : (useDrawCallAlpha ? D3DCMP_ALWAYS : func);
  const DWORD matAlphaRef = (glassPass != 0u) ? (explicitBlend ? explicitBlend->alphaTestRef : ref)
                          : (useDrawCallAlpha ? 0u : ref);

  bool took = false;
  if (!bufDemoted && vb && ib && decl && tex && stride && hx) {
    PbrMatInputs pbrInputs;
    resolve_pbr_inputs(d.cls, pbrInputs);

    const float* scrollPtr = (d.uvScroll[0] != 0.0f || d.uvScroll[1] != 0.0f) ? d.uvScroll : nullptr;
    const RbrSkinnedVbSnapshot* skinPtr = canGpuSkin ? &skinSnap : nullptr;
    auto it = g_meshes.find(k);
    const bool isDynamic = is_dynamic_class(d.cls) || canGpuSkin;
    const bool underBudget = isDynamic || (g_builtFrame < g_maxBuilds && g_vertsFrame < g_maxVerts);
    if (it == g_meshes.end() && underBudget) {
      MeshRecord& rec = g_meshes[k];
      rec.cls = d.cls;
      rec.failed = true;
      if (create_or_refresh_mesh(k, rec, tex, hx, matAlphaFunc, matAlphaRef, wu, wv, roughness, useDrawCallAlpha,
                                 false, vb, ib, sb, nullptr, pbrInputs, glassPass, d.matHint, d.updatable, scrollPtr, skinPtr)) {
        rec.failed = false;
      }
      it = g_meshes.find(k);
    }
    if (it != g_meshes.end() && !it->second.failed && it->second.mesh) {
      MeshRecord& rec = it->second;
      if (rec.needsRefresh && !canGpuSkin) {
        bool handleChanged = false;
        if (create_or_refresh_mesh(k, rec, tex, hx, matAlphaFunc, matAlphaRef, wu, wv, roughness, useDrawCallAlpha,
                                   true, vb, ib, sb, &handleChanged, pbrInputs, glassPass, d.matHint, d.updatable, scrollPtr) && handleChanged) {
          for (auto& pl : rec.placements) describe_or_replace_inst(rec, pl, pl.lastTransform, pl.blend, pl.matOverride, false);
        }
      }

      float xf[3][4];
      float stickerNudge[3] = {};
      const float* effNudge = nudge;
      if (glassPass == 1 && world && g_havePrevCam && !nudge) {
        const float fx = -g_prevV[2], fy = -g_prevV[6], fz = -g_prevV[10];
        const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
        if (flen > 1e-4f) {
          const float s = 0.005f / flen;
          stickerNudge[0] = fx * s;
          stickerNudge[1] = fy * s;
          stickerNudge[2] = fz * s;
          effNudge = stickerNudge;
        }
      }
      if (world) d3d_world_to_remix(world, xf, effNudge);
      else identity_3x4(xf);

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
        const bool useVcol = isWorldLitVert && (rbrrtx_rbrhud_vcol_strength() >= 0.05f);
        bs.colorArg1 = 1; bs.colorArg2 = useVcol ? 2 : 0; bs.colorTexOp = useVcol ? 3 : 1;
        bs.alphaArg1 = 1; bs.alphaArg2 = useVcol ? 2 : 0; bs.alphaTexOp = 1;
        if (d.matHint == RBR_MAT_SMOKE) {
          bs.alphaArg1 = 1;  // TEXTURE
          bs.alphaArg2 = 2;  // DIFFUSE (vertex COLOR0)
          bs.alphaTexOp = 3; // MODULATE
        }
        bs.tFactor = 0xFFFFFFFFu;
        bs.srcAlpha = 1; bs.dstAlpha = 0; bs.alphaOp = 0;
        bs.writeMask = 0xF;
        bs.vertexColorBaked = useVcol ? 1 : 0;
      }
      bs.doubleSided = (cull == D3DCULL_NONE || d.matHint == RBR_MAT_SMOKE) ? 1 : 0;

      remixapi_MaterialHandle matOverride = nullptr;
      if (emitGlow && emitGlow->active && emitGlow->intensity > 0.001f) {
        matOverride = dynamic_material_for(tex, hx, k.matState, 0u, func, ref, wu, wv,
                                           roughness, useDrawCallAlpha,
                                           emitGlow->intensity, emitGlow->rgb,
                                           emitGlow->maskFile.empty() ? nullptr : emitGlow->maskFile.c_str(),
                                           emitGlow->solidAlbedoFile.empty() ? nullptr : emitGlow->solidAlbedoFile.c_str(),
                                           pbrInputs, d.matHint, true, d.cls);
      } else if (d.cls == RBR_WC_CAR) {
        // RBRHUD s15 emissive mask (CarTextureNoDirtEmMask.pso / *EmMaskPBR* gauge displays):
        // mask.a = always-on digital displays/needles, mask.rgb = headlight-switched backlit gauges (PS b1).
        RbrHudPbrSlots pbr = {};
        if (rbrrtx_rbrhud_pbr_slots(&pbr) && pbr.carEmissive) {
          IDirect3DBaseTexture9* emTex = static_cast<IDirect3DBaseTexture9*>(pbr.carEmissive);
          const uint64_t emHash = rbrrtx_texture_hash(emTex);
          uint64_t emImp = 0;
          if (emHash && import_texture(emTex, emHash, &emImp)) {
            wchar_t emPath[32];
            swprintf_s(emPath, L"0x%016llX", emImp);
            const bool backLitOn = rbrrtx_headlights_on() != 0;
            const float alphaScale = rbrrtx_car_dash_displays();
            const float rgbScale = backLitOn ? rbrrtx_car_dash_backlight() : 0.0f;
            const float sunEl = rbrrtx_sun_shown_elevation();
            const float dayT = std::clamp(sunEl / 25.0f, 0.0f, 1.0f);
            const float baseGlow = 0.008f + (0.08f - 0.008f) * dayT;
            float emGlow = 0.0f;
            float rgbSwitch[3] = { 0.0f, 0.0f, 0.0f };
            if (alphaScale > 0.0001f) {
              emGlow = baseGlow * alphaScale;
              const float r = rgbScale / alphaScale;
              rgbSwitch[0] = rgbSwitch[1] = rgbSwitch[2] = r;
            } else if (rgbScale > 0.0001f) {
              emGlow = baseGlow * 0.001f;
              const float r = rgbScale / 0.001f;
              rgbSwitch[0] = rgbSwitch[1] = rgbSwitch[2] = r;
            }
            matOverride = dynamic_material_for(tex, hx, k.matState, 0x70000001u, func, ref, wu, wv,
                                               roughness, useDrawCallAlpha, emGlow, rgbSwitch, emPath, nullptr,
                                               pbrInputs, d.matHint, true, d.cls, true);
          }
        }
      } else if (d.cls == RBR_WC_LAMP) {
        struct LampPartKey { const void* vb; const void* ib; INT base; UINT minIdx, numV, startIdx, prims; };
        const LampPartKey lpk = { k.vb, k.ib, k.base, k.minIdx, k.numV, k.startIdx, k.prims };
        const uint32_t partTag = static_cast<uint32_t>(rbrrtx_xxh3(&lpk, sizeof(lpk))) | 0x80000000u;
        const float defRgb[3] = { 1.0f, 1.0f, 1.0f };
        matOverride = dynamic_material_for(tex, hx, k.matState, partTag, func, ref, wu, wv,
                                           roughness, useDrawCallAlpha,
                                           lampGlow, lampGlowRgb ? lampGlowRgb : defRgb,
                                           lampEmissiveFile, nullptr, pbrInputs, d.matHint, false, d.cls);
      }
      if (outOverrideMat) *outOverrideMat = matOverride;

      const bool useRetained = retainedPath && !(g_drawInst && is_dynamic_class(d.cls));
      const bool ignoreOmm = (d.matHint == RBR_MAT_SMOKE) ||
                             (d.cls == RBR_WC_GLASS) ||
                             (d.cls == RBR_WC_LAMP && bs.alphaBlendEnabled != 0);
      bool usedWind = false;
      if (d.cls == RBR_WC_FOLIAGE && rec.hasWindParams && d.windValid && g_windRev >= 3 && g_drawInst) {
        if (rec.windSeenFrame != g_frame) {
          rec.windSeenFrame = g_frame;
          ++g_windTotalChunksFrame;
        }
        if (g_windCfg.enabled && std::fabs(d.windStrength) > 1e-6f) {
          float worldC[3] = {}, worldR = 0.0f;
          transform_sphere(rec.localC, rec.localR, xf, worldC, worldR);
          float camPos[3] = { worldC[0], worldC[1], worldC[2] };
          float camFwd[3] = {}, camFov = 0.0f;
          if (g_havePrevCam) extract_camera_pose(g_prevV, g_prevP, camPos, camFwd, camFov);
          const float fade = eval_foliage_wind_fade(worldC, worldR, camPos, g_windCfg.radius, rec.windActive, &rec.windActive);
          if (fade > 0.0f) {
            const bool isFlag = is_flag_wind_chunk(rec);
            float effStrength = d.windStrength;
            float effSpeed = d.windSpeed;
            float effPhase = d.windPhaseOffset;
            const uint64_t chunkSeed = rec.contentHash ^ (static_cast<uint64_t>(std::lround(worldC[0])) * 0x9E3779B97F4A7C15ull) ^
                                       (static_cast<uint64_t>(std::lround(worldC[2])) * 0xBF58476D1CE4E5B9ull);
            apply_chunk_wind_modulation(isFlag, d.windNumosCoupled, d.windSpeed,
                                        g_windCfg.flagEnthusiasm, g_windCfg.perChunkVariation, chunkSeed,
                                        effStrength, effSpeed, effPhase);
            if (std::fabs(effStrength) > 1e-6f) {
              for (auto& p : rec.placements) {
                p.seen = g_frame;
                if (p.visible) queue_visibility(p, false);
              }
              remixapi_InstanceInfoWindEXT windExt = {};
              windExt.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WIND_EXT;
              windExt.bodySize = static_cast<uint32_t>(sizeof(remixapi_InstanceInfoWindEXT) - offsetof(remixapi_InstanceInfoWindEXT, bodySize));
              windExt.revision = 3;
              windExt.model = REMIXAPI_WIND_MODEL_VERTEX_SINE;
              windExt.amplitude = fade;
              windExt.ampMin = effStrength;
              windExt.direction[0] = d.windDir[0];
              windExt.direction[1] = d.windDir[1];
              windExt.direction[2] = d.windDir[2];
              windExt.time = d.windTime;
              windExt.speed = effSpeed;
              windExt.phaseOffset = effPhase;
              took = draw_instance_immediate(rec.mesh, xf, bs, matOverride, true, ignoreOmm, &windExt);
              if (took) {
                usedWind = true;
                ++g_windActiveChunksFrame;
                if (isFlag) ++g_windActiveFlagsFrame;
                ++g_windDrawsLog;
                g_windNumosCoupledLast = d.windNumosCoupled;
              }
            }
          }
        } else {
          rec.windActive = false;
        }
      }
      if (!usedWind) {
        if (canGpuSkin) {
          remixapi_InstanceInfoBonePaletteEXT boneExt = {};
          boneExt.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_PALETTE_EXT;
          boneExt.data = skinSnap.bonePalette;
          boneExt.boneCount = skinSnap.paletteCount;
          boneExt.stride = 64u;
          boneExt.layout = REMIXAPI_MATRIX_LAYOUT_ROW_VECTOR_4X4;
          boneExt.firstBone = 0u;
          took = draw_instance_immediate(rec.mesh, xf, bs, matOverride, true, ignoreOmm, nullptr, &boneExt);
          if (took) {
            ++g_skinDrawsFrame;
            ++g_skinDrawsLog;
          }
        } else if (useRetained) {
          took = create_or_update_placement(rec, xf, d.exactTransform, bs, matOverride, passSlot);
        } else {
          took = draw_instance_immediate(rec.mesh, xf, bs, matOverride, true, ignoreOmm);
        }
      }
      if (took) { ++g_drawnWorld; ++g_classDrawn[d.cls]; }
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
  g_gpuSkinningEnabled       = geti(L"gpu_skinning", 1) != 0;
  g_flat = geti(L"flat_normals", 1) != 0;
  g_maxBuilds = static_cast<unsigned>((std::max)(1, geti(L"max_builds_per_frame", 64)));
  g_maxVerts = static_cast<unsigned>((std::max)(1000, geti(L"max_vertices_per_frame", 60000)));
  g_hideFrames = static_cast<unsigned>((std::max)(0, geti(L"hide_frames", 30)));
  wchar_t v[16] = {};
  if (GetEnvironmentVariableW(L"RBRRTX_API_WORLD", v, 16)) g_cfgEnabled = v[0] != L'0';
  if (GetEnvironmentVariableW(L"RBRRTX_GPU_SKINNING", v, 16)) g_gpuSkinningEnabled = v[0] != L'0';
  g_mode = g_cfgEnabled ? 0 : 3;

  g_conventionsSet = false;
  if (ext) {
    g_createMesh = reinterpret_cast<PFN_remixapi_CreateMesh>(ext->createMesh);
    g_createMeshBatched = reinterpret_cast<PFN_remixapi_CreateMeshBatched>(ext->createMeshBatched);
    g_destroyMesh = reinterpret_cast<PFN_remixapi_DestroyMesh>(ext->destroyMesh);
    g_createMat = reinterpret_cast<PFN_remixapi_CreateMaterial>(ext->createMaterial);
    g_updateMat = reinterpret_cast<PFN_remixapi_UpdateMaterial>(ext->updateMaterial);
    g_destroyMat = reinterpret_cast<PFN_remixapi_DestroyMaterial>(ext->destroyMaterial);
    g_destroyTex = reinterpret_cast<PFN_remixapi_DestroyTexture>(ext->destroyTexture);
    g_import = reinterpret_cast<PFN_RbrLegacyImportTex>(ext->importD3D9Texture);
    g_importVNext = reinterpret_cast<PFN_remixapi_ImportD3D9TextureVNext>(ext->importD3D9TextureVNext);
    g_importBuffer = reinterpret_cast<PFN_remixapi_ImportD3D9Buffer>(ext->importD3D9Buffer);
    g_releaseBuffer = reinterpret_cast<PFN_remixapi_ReleaseBuffer>(ext->releaseBuffer);
    g_createHostBuffer = reinterpret_cast<PFN_remixapi_CreateHostBuffer>(ext->createHostBuffer);
    g_bufferWritten = reinterpret_cast<PFN_remixapi_BufferWritten>(ext->bufferWritten);
    g_createMeshFromBuffers = reinterpret_cast<PFN_remixapi_CreateMeshFromBuffers>(ext->createMeshFromBuffers);
    g_updateMeshFromBuffers = reinterpret_cast<PFN_remixapi_UpdateMeshFromBuffers>(ext->updateMeshFromBuffers);
    g_setSceneConventions = reinterpret_cast<PFN_remixapi_SetSceneConventions>(ext->setSceneConventions);
    g_describeInst = reinterpret_cast<PFN_remixapi_DescribeInstances>(ext->describeInstances);
    g_updateVNextInst = reinterpret_cast<PFN_remixapi_UpdateInstances>(ext->updateInstances);
    g_destroyVNextInst = reinterpret_cast<PFN_remixapi_DestroyInstances>(ext->destroyInstances);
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
    g_queryStructSupport = reinterpret_cast<PFN_remixapi_QueryStructSupport>(ext->queryStructSupport);
    auto getMoVer = reinterpret_cast<PFN_remixapi_GetInstanceMaterialOverrideVersion>(ext->getInstanceMaterialOverrideVersion);
    g_hasMatOverride = (getMoVer != nullptr && getMoVer() >= 1) || (g_describeInst != nullptr);
    g_hasUpdateMat = g_updateMat != nullptr;
    auto structRev = [&](uint32_t fn, remixapi_StructType st) -> uint32_t {
      if (!g_queryStructSupport) return 0;
      uint32_t rev = 0;
      return (g_queryStructSupport(fn, st, &rev) == REMIXAPI_ERROR_CODE_SUCCESS) ? rev : 0;
    };
    g_hasMatMapping = structRev(REMIXAPI_FUNCTION_CREATE_MATERIAL, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_EXT) >= 1;
    g_hasOpenPbr = structRev(REMIXAPI_FUNCTION_CREATE_MATERIAL, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPEN_PBR_EXT) >= 1;
    g_hasClearCoat = structRev(REMIXAPI_FUNCTION_CREATE_MATERIAL, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_CLEAR_COAT_EXT) >= 1;
    g_hasDetailLayers = structRev(REMIXAPI_FUNCTION_CREATE_MATERIAL, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_DETAIL_LAYERS_EXT) >= 1;
    g_windRev = structRev(REMIXAPI_FUNCTION_DRAW_INSTANCE, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WIND_EXT);
    g_hasBonePalette = structRev(REMIXAPI_FUNCTION_DRAW_INSTANCE, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_PALETTE_EXT) >= 1 &&
                       g_createHostBuffer != nullptr && g_bufferWritten != nullptr;
  } else {
    g_queryStructSupport = nullptr;
    g_createHostBuffer = nullptr;
    g_bufferWritten = nullptr;
    g_hasMatMapping = g_hasOpenPbr = g_hasClearCoat = g_hasDetailLayers = false;
    g_windRev = 0;
    g_hasBonePalette = false;
  }

  g_useVNextBufs = g_importBuffer && g_releaseBuffer && g_createMeshFromBuffers && g_destroyMesh && g_createMat && (g_importVNext || g_import);
  g_useVNextInst = g_describeInst && g_updateVNextInst && g_destroyVNextInst && g_replay;
  const bool meshCalls = (g_useVNextBufs || (g_createMesh && g_destroyMesh && g_createMat)) && (g_importVNext || g_import);
  const bool retainedCalls = meshCalls && (g_useVNextInst || (g_createInst && g_updateInst && g_destroyInst && g_replay));
  g_availObjects = meshCalls;
  g_avail = retainedCalls;

  if (g_avail) {
    rbrrtx_remix_set("rtx.retainedHiddenPolicy", "2");
    if (g_windRev >= 3) rbrrtx_remix_set("rtx.windDeform.enable", g_windCfg.enabled ? "True" : "False");
  }
  load_surface_classes_and_normals(path);

  wlog(L"api world v0.5: %s | vnextBufs=%d vnextTex=%d vnextInst=%d SetSceneConv=%d UpdateMat=%d MatOverride=%d Map=%d OpenPBR=%d CC=%d DL=%d Wind=%u Skin=%d VRAM=%d | "
       L"classes st=%d fol=%d prop=%d io=%d car=%d gls=%d lmp=%d drv=%d",
       g_mode == 3 && g_avail ? L"off (Alt+W cycles)" : g_avail ? L"ON" : L"unavailable",
       g_useVNextBufs, g_importVNext != nullptr, g_useVNextInst, g_setSceneConventions != nullptr,
       g_hasUpdateMat, g_hasMatOverride, g_hasMatMapping, g_hasOpenPbr, g_hasClearCoat, g_hasDetailLayers, g_windRev,
       g_hasBonePalette ? 1 : 0,
       g_reqVramCompact != nullptr && g_reqTexVramFree != nullptr,
       g_cfgClass[0], g_cfgClass[1], g_cfgClass[2], g_cfgClass[3], g_cfgClass[4], g_cfgClass[5], g_cfgClass[6], g_cfgClass[7]);
}

void rbrrtx_apiworld_get_wind_cfg(RbrFoliageWindCfg* out) {
  if (out) *out = g_windCfg;
}

void rbrrtx_apiworld_set_wind_cfg(const RbrFoliageWindCfg& cfg) {
  const bool prevEnabled = g_windCfg.enabled;
  g_windCfg = cfg;
  g_windCfg.radius = std::clamp(g_windCfg.radius, 0.0f, 500.0f);
  g_windCfg.strength = std::clamp(g_windCfg.strength, 0.0f, 3.0f);
  g_windCfg.flagEnthusiasm = std::clamp(g_windCfg.flagEnthusiasm, 0.0f, 2.0f);
  if (g_avail && g_windRev >= 3 && (prevEnabled != g_windCfg.enabled || g_frame <= 2)) {
    rbrrtx_remix_set("rtx.windDeform.enable", g_windCfg.enabled ? "True" : "False");
  }
}

void rbrrtx_apiworld_set_flag_textures(const uint64_t* hashes, size_t count) {
  g_flagWindTextures.clear();
  if (!hashes) return;
  for (size_t i = 0; i < count; ++i) {
    if (hashes[i]) g_flagWindTextures.insert(hashes[i]);
  }
}

void rbrrtx_apiworld_get_wind_stats(RbrFoliageWindStats* out) {
  if (!out) return;
  out->windRev = g_windRev;
  out->activeChunks = g_windActiveChunksLast;
  out->totalChunks = g_windTotalChunksLast;
  out->activeFlagChunks = g_windActiveFlagsLast;
  out->numosCoupledNow = g_windNumosCoupledLast;
}

bool rbrrtx_apiworld_get_gpu_skinning() { return g_gpuSkinningEnabled; }

void rbrrtx_apiworld_set_gpu_skinning(bool on) {
  if (g_gpuSkinningEnabled == on) return;
  g_gpuSkinningEnabled = on;
  wlog(L"api world: GPU skeletal skinning toggled %s (hook=%d runtime=%d)",
       on ? L"ON" : L"OFF", rbrrtx_skinning_hook_installed() ? 1 : 0, g_hasBonePalette ? 1 : 0);
}

void rbrrtx_apiworld_get_skinning_stats(RbrGpuSkinningStats* out) {
  if (!out) return;
  out->hookInstalled = rbrrtx_skinning_hook_installed();
  out->runtimeSupported = g_hasBonePalette;
  out->enabled = g_gpuSkinningEnabled;
  out->gpuSkinnedDraws = g_skinDrawsLast;
  out->fallbackDraws = g_skinFallbackDrawsLast;
  out->cachedMeshes = rbrrtx_skinning_cached_vb_count();
  out->maxBonesSeen = rbrrtx_skinning_max_bones_seen();
}

bool rbrrtx_apiworld_wants(bool sway) { return class_enabled_now(sway ? RBR_WC_FOLIAGE : RBR_WC_STATIC); }
bool rbrrtx_apiworld_wants_class(RbrWorldClass cls) { return class_enabled_now(cls); }

void rbrrtx_apiworld_setup_camera(const float view[16], const float proj[16], bool forceCut) {
  if (!g_avail || !g_setupCamera || !view || !proj) return;
  if (g_mode == 3 || !g_active) { g_havePrevCam = false; return; }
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
  if (dd.matHint == RBR_MAT_DEFAULT && dd.cls == RBR_WC_FOLIAGE) dd.matHint = RBR_MAT_FOLIAGE;
  dd.exactTransform = true;
  const float rough = default_roughness_for_hint(dd.matHint, g_roughness);
  const bool useDrawAlpha = (dd.matHint == RBR_MAT_SMOKE || dd.matHint == RBR_MAT_WATER);
  return submit_draw(static_cast<IDirect3DDevice9*>(device), dd, nullptr, nullptr,
                     rough, useDrawAlpha, nullptr, nullptr, dd.emitGlow, nullptr, 0.0f, nullptr, 0u, nullptr);
}

bool rbrrtx_apiworld_draw_world(void* device, const RbrWorldDraw& d, const float world[16]) {
  RbrWorldDraw dd = d;
  if (dd.matHint == RBR_MAT_DEFAULT) {
    if (dd.cls == RBR_WC_CAR) dd.matHint = RBR_MAT_CAR_INTERIOR;
    else if (dd.cls == RBR_WC_PROP || dd.cls == RBR_WC_IO) dd.matHint = RBR_MAT_PROP;
    else if (dd.cls == RBR_WC_FOLIAGE) dd.matHint = RBR_MAT_FOLIAGE;
  }
  const float rough = default_roughness_for_hint(dd.matHint, (dd.cls == RBR_WC_CAR) ? 0.35f : g_roughness);
  const bool useDrawAlpha = (dd.cls == RBR_WC_CAR && dd.allowBlend);
  return submit_draw(static_cast<IDirect3DDevice9*>(device), dd, world, nullptr,
                     rough, useDrawAlpha, nullptr, nullptr, dd.emitGlow, nullptr, 0.0f, nullptr, 0u, nullptr);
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
  if (g.blended) { dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &srcB); dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dstB); }
  BlendState bs = {};
  if (g.blended) {
    // Thin-walled Translucent glass (useDiffuseLayer = 1) handles reflections, transmission, and stickers without blend or alpha-test.
    bs.alphaTestEnabled = 0;
    bs.alphaTestRef = 0;
    bs.alphaTestOp = 7;
    bs.alphaBlendEnabled = 0;
    bs.srcColor = 1;
    bs.dstColor = 0;
    bs.colorArg1 = 1; bs.colorTexOp = 1; bs.alphaArg1 = 1;
    bs.alphaArg2 = 0; bs.alphaTexOp = 1; bs.tFactor = 0xFFFFFFFFu;
  } else {
    bs.alphaTestEnabled = at ? 1 : 0;
    bs.alphaTestRef = static_cast<uint8_t>(ref & 0xFF);
    bs.alphaTestOp = (at && func >= D3DCMP_NEVER && func <= D3DCMP_ALWAYS) ? static_cast<uint8_t>(func - 1) : 7;
    bs.alphaBlendEnabled = 0;
    bs.srcColor = 1;
    bs.dstColor = 0;
    bs.colorArg1 = 1; bs.colorTexOp = 1; bs.alphaArg1 = 1;
    bs.alphaArg2 = 0; bs.alphaTexOp = 1; bs.tFactor = 0xFFFFFFFFu;
  }
  bs.srcAlpha = 1; bs.dstAlpha = 0; bs.writeMask = 0xF; bs.vertexColorBaked = 0;
  RbrWorldDraw dd = d; dd.cls = RBR_WC_GLASS; dd.allowBlend = true; dd.exactTransform = true;
  return submit_draw(dev, dd, world, nullptr, g.roughness, true, &bs, nullptr, nullptr, nullptr, 0.0f, nullptr, g.passSlot, nullptr);
}

bool rbrrtx_apiworld_lamp(void* device, const RbrWorldDraw& d, const float world[16], const RbrLampLook& look) {
  if (!device || !world) return false;
  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  DWORD blendEn = FALSE, at = FALSE, func = D3DCMP_ALWAYS, ref = 0, srcB = D3DBLEND_ONE, dstB = D3DBLEND_ZERO;
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blendEn);
  if (blendEn) { dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &srcB); dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dstB); }
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &at);
  if (at) { dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAFUNC, &func); dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAREF, &ref); }
  BlendState bs = {};
  bs.alphaTestEnabled = at ? 1 : 0;
  bs.alphaTestRef = static_cast<uint8_t>(ref & 0xFF);
  bs.alphaTestOp = (at && func >= D3DCMP_NEVER && func <= D3DCMP_ALWAYS) ? static_cast<uint8_t>(func - 1) : 7;
  bs.alphaBlendEnabled = blendEn ? 1 : 0;
  bs.srcColor = blendEn ? static_cast<uint8_t>(blend_factor(srcB)) : 1;
  bs.dstColor = blendEn ? static_cast<uint8_t>(blend_factor(dstB)) : 0;
  bs.colorArg1 = 1; bs.colorTexOp = 1; bs.alphaArg1 = 1;
  if (blendEn && look.alphaAdd > 0) {
    bs.alphaArg2 = 3; bs.alphaTexOp = 6;
    bs.tFactor = (static_cast<uint32_t>(look.alphaAdd & 0xFF) << 24) | 0x00FFFFFFu;
  } else {
    bs.alphaArg2 = 0; bs.alphaTexOp = 1; bs.tFactor = 0xFFFFFFFFu;
  }
  bs.srcAlpha = 1; bs.dstAlpha = 0; bs.writeMask = 0xF; bs.vertexColorBaked = 0;
  RbrWorldDraw dd = d; dd.cls = RBR_WC_LAMP; dd.allowBlend = true; dd.exactTransform = true;
  const float white[3] = { 1.0f, 1.0f, 1.0f };
  return submit_draw(dev, dd, world, static_cast<IDirect3DBaseTexture9*>(look.texture),
                     look.roughness, true, &bs, nullptr, nullptr, white, look.glow, look.emissiveFile,
                     0u, look.nudge);
}

// Dynamic per-frame meshes (e.g. game windscreen raindrops FVF 0x142, untextured 3D FF) retired with 2-frame latency.
std::vector<remixapi_MeshHandle> g_frameDynMeshes;
std::vector<remixapi_MeshHandle> g_retireDynMeshes[2];
uint64_t g_dynSpriteSerial = 0;

// Cached start-gantry countdown clock mesh, refreshed only when g_clockVersion changes.
struct ClockMeshCache {
  remixapi_MeshHandle mesh = nullptr;
  const void* vb = nullptr;
  uint64_t texHash = 0;
  unsigned startIdx = 0, primCount = 0, version = ~0u;
} g_clockMesh;

bool rbrrtx_apiworld_draw_ff_sprites(void* device, unsigned primType, unsigned primCount,
                                     const void* upVerts, unsigned upStride,
                                     const void* upIndices, bool idx32,
                                     unsigned startVert, unsigned minIdx, unsigned numV, unsigned startIdx,
                                     bool isIndexed, const float* worldOverride) {
  if (!g_avail || !g_drawInst || !g_createMesh || !g_destroyMesh || !device) return false;
  if (primCount == 0 || primCount > 4096) return false;
  if (primType != D3DPT_TRIANGLELIST && primType != D3DPT_TRIANGLESTRIP && primType != D3DPT_TRIANGLEFAN) return false;

  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  IDirect3DBaseTexture9* tex = nullptr;
  if (FAILED(dev->lpVtbl->GetTexture(dev, 0, &tex)) || !tex) return false;
  const uint64_t hx = rbrrtx_texture_hash(tex);
  if (!hx) { tex->lpVtbl->Release(tex); return false; }

  DWORD wu = D3DTADDRESS_WRAP, wv = D3DTADDRESS_WRAP;
  dev->lpVtbl->GetSamplerState(dev, 0, D3DSAMP_ADDRESSU, &wu);
  dev->lpVtbl->GetSamplerState(dev, 0, D3DSAMP_ADDRESSV, &wv);
  DWORD blendEn = FALSE, srcB = D3DBLEND_SRCALPHA, dstB = D3DBLEND_ONE;
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blendEn);
  if (blendEn) {
    dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &srcB);
    dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dstB);
  }
  DWORD at = FALSE, func = D3DCMP_ALWAYS, ref = 0;
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &at);
  if (at) {
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAFUNC, &func);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAREF, &ref);
  }
  D3DMATRIX wm = {};
  if (worldOverride) std::memcpy(&wm._11, worldOverride, sizeof(float) * 16);
  else dev->lpVtbl->GetTransform(dev, D3DTS_WORLD, &wm);

  const uint8_t* vbBytes = nullptr;
  UINT vbStride = 0;
  UINT vbSize = 0;
  IDirect3DVertexBuffer9* vb = nullptr;
  UINT vbOff = 0;
  IDirect3DIndexBuffer9* ib = nullptr;
  const uint8_t* ibBytes = nullptr;
  bool useIdx32 = idx32;
  UINT ibSize = 0;
  bool vbLocked = false, ibLocked = false;

  if (upVerts) {
    if (upStride < 24) { tex->lpVtbl->Release(tex); return false; }
    vbBytes = static_cast<const uint8_t*>(upVerts);
    vbStride = upStride;
  } else {
    if (FAILED(dev->lpVtbl->GetStreamSource(dev, 0, &vb, &vbOff, &vbStride)) || !vb || vbStride < 24) {
      if (vb) vb->lpVtbl->Release(vb);
      tex->lpVtbl->Release(tex);
      return false;
    }
    D3DVERTEXBUFFER_DESC vbd = {};
    vb->lpVtbl->GetDesc(vb, &vbd);
    vbSize = vbd.Size;
    void* pV = nullptr;
    if (FAILED(vb->lpVtbl->Lock(vb, 0, 0, &pV, D3DLOCK_READONLY)) || !pV) {
      vb->lpVtbl->Release(vb);
      tex->lpVtbl->Release(tex);
      return false;
    }
    vbLocked = true;
    vbBytes = static_cast<const uint8_t*>(pV) + vbOff;
    if (vbSize >= vbOff) vbSize -= vbOff; else vbSize = 0;
  }

  if (isIndexed) {
    if (upIndices) {
      ibBytes = static_cast<const uint8_t*>(upIndices);
    } else {
      if (FAILED(dev->lpVtbl->GetIndices(dev, &ib)) || !ib) {
        if (vbLocked) vb->lpVtbl->Unlock(vb);
        if (vb) vb->lpVtbl->Release(vb);
        tex->lpVtbl->Release(tex);
        return false;
      }
      D3DINDEXBUFFER_DESC ibd = {};
      ib->lpVtbl->GetDesc(ib, &ibd);
      useIdx32 = (ibd.Format == D3DFMT_INDEX32);
      ibSize = ibd.Size;
      void* pI = nullptr;
      if (FAILED(ib->lpVtbl->Lock(ib, 0, 0, &pI, D3DLOCK_READONLY)) || !pI) {
        ib->lpVtbl->Release(ib);
        if (vbLocked) vb->lpVtbl->Unlock(vb);
        if (vb) vb->lpVtbl->Release(vb);
        tex->lpVtbl->Release(tex);
        return false;
      }
      ibLocked = true;
      ibBytes = static_cast<const uint8_t*>(pI);
    }
  }

  const unsigned rawCount = (primType == D3DPT_TRIANGLELIST) ? primCount * 3u : (primCount + 2u);
  const unsigned outIdxCount = primCount * 3u;
  const unsigned maxVertsAvail = vbLocked ? (vbSize / vbStride) : (isIndexed ? (minIdx + numV + startVert) : (startVert + rawCount));

  auto read_index = [&](unsigned k, unsigned& outV) -> bool {
    if (!isIndexed) {
      outV = startVert + k;
      return !vbLocked || outV < maxVertsAvail;
    }
    const unsigned pos = startIdx + k;
    const unsigned strideI = useIdx32 ? 4u : 2u;
    if (ibLocked && (static_cast<uint64_t>(pos) + 1u) * strideI > ibSize) return false;
    unsigned raw = 0;
    if (useIdx32) std::memcpy(&raw, ibBytes + pos * 4u, 4);
    else { uint16_t s = 0; std::memcpy(&s, ibBytes + pos * 2u, 2); raw = s; }
    outV = startVert + raw;
    return !vbLocked || outV < maxVertsAvail;
  };

  std::vector<remixapi_HardcodedVertex> verts;
  std::vector<uint32_t> indices;
  verts.reserve(rawCount);
  indices.reserve(outIdxCount);

  bool ok = true;
  auto push_vert = [&](unsigned vIdx) -> uint32_t {
    const uint8_t* ptr = vbBytes + static_cast<size_t>(vIdx) * vbStride;
    remixapi_HardcodedVertex hv = {};
    std::memcpy(hv.position, ptr, 12);
    hv.normal[0] = 0.0f; hv.normal[1] = 0.0f; hv.normal[2] = -1.0f;
    std::memcpy(&hv.color, ptr + 12, 4);
    std::memcpy(hv.texcoord, ptr + 16, 8);
    const uint32_t idxOut = static_cast<uint32_t>(verts.size());
    verts.push_back(hv);
    return idxOut;
  };

  if (primType == D3DPT_TRIANGLELIST) {
    for (unsigned i = 0; i < primCount * 3u; ++i) {
      unsigned vIdx = 0;
      if (!read_index(i, vIdx)) { ok = false; break; }
      indices.push_back(push_vert(vIdx));
    }
  } else if (primType == D3DPT_TRIANGLESTRIP) {
    for (unsigned p = 0; p < primCount; ++p) {
      unsigned a = 0, b = 0, c = 0;
      if (!read_index(p, a) || !read_index(p + 1u, b) || !read_index(p + 2u, c)) { ok = false; break; }
      if (p & 1u) std::swap(b, c);
      indices.push_back(push_vert(a));
      indices.push_back(push_vert(b));
      indices.push_back(push_vert(c));
    }
  } else if (primType == D3DPT_TRIANGLEFAN) {
    unsigned a = 0;
    if (!read_index(0, a)) ok = false;
    else {
      const uint32_t aOut = push_vert(a);
      for (unsigned p = 0; p < primCount; ++p) {
        unsigned b = 0, c = 0;
        if (!read_index(p + 1u, b) || !read_index(p + 2u, c)) { ok = false; break; }
        indices.push_back(aOut);
        indices.push_back(push_vert(b));
        indices.push_back(push_vert(c));
      }
    }
  }

  if (ibLocked) ib->lpVtbl->Unlock(ib);
  if (ib) ib->lpVtbl->Release(ib);
  if (vbLocked) vb->lpVtbl->Unlock(vb);
  if (vb) vb->lpVtbl->Release(vb);

  if (!ok || verts.empty() || indices.empty()) {
    tex->lpVtbl->Release(tex);
    return false;
  }

  for (size_t i = 0; i + 2 < indices.size(); i += 3) {
    remixapi_HardcodedVertex& v0 = verts[indices[i]];
    remixapi_HardcodedVertex& v1 = verts[indices[i + 1]];
    remixapi_HardcodedVertex& v2 = verts[indices[i + 2]];
    const float e1x = v1.position[0] - v0.position[0], e1y = v1.position[1] - v0.position[1], e1z = v1.position[2] - v0.position[2];
    const float e2x = v2.position[0] - v0.position[0], e2y = v2.position[1] - v0.position[1], e2z = v2.position[2] - v0.position[2];
    float nx = e1y * e2z - e1z * e2y;
    float ny = e1z * e2x - e1x * e2z;
    float nz = e1x * e2y - e1y * e2x;
    const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (nl > 1e-6f) {
      nx /= nl; ny /= nl; nz /= nl;
      if (ny < 0.0f) { nx = -nx; ny = -ny; nz = -nz; }
    } else {
      nx = 0.0f; ny = 1.0f; nz = 0.0f;
    }
    v0.normal[0] = v1.normal[0] = v2.normal[0] = nx;
    v0.normal[1] = v1.normal[1] = v2.normal[1] = ny;
    v0.normal[2] = v1.normal[2] = v2.normal[2] = nz;
  }

  const uint32_t matState = (((wu & 0x7u) << 14) | ((wv & 0x7u) << 17));
  PbrMatInputs emptyPbr;
  remixapi_MaterialHandle mat = base_material_for(tex, hx, matState, D3DCMP_ALWAYS, 0, wu, wv,
                                                  0.35f, true, emptyPbr, false, 0, RBR_MAT_DEFAULT, RBR_WC_GLASS);
  tex->lpVtbl->Release(tex);
  if (!mat) return false;

  remixapi_MeshInfoSurfaceTriangles sf = {};
  sf.vertices_values = verts.data();
  sf.vertices_count = verts.size();
  sf.indices_values = indices.data();
  sf.indices_count = indices.size();
  sf.material = mat;

  remixapi_MeshInfo mi = {};
  mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  mi.hash = 0x5242524452500000ull + ++g_dynSpriteSerial;
  mi.surfaces_values = &sf;
  mi.surfaces_count = 1;

  remixapi_MeshHandle mesh = nullptr;
  if (g_createMesh(&mi, &mesh) != REMIXAPI_ERROR_CODE_SUCCESS || !mesh) return false;
  g_frameDynMeshes.push_back(mesh);

  float xf[3][4];
  d3d_world_to_remix(&wm._11, xf, nullptr);
  BlendState bs = {};
  bs.alphaTestEnabled = at ? 1 : 0;
  bs.alphaTestRef = static_cast<uint8_t>(ref & 0xFF);
  bs.alphaTestOp = (at && func >= D3DCMP_NEVER && func <= D3DCMP_ALWAYS) ? static_cast<uint8_t>(func - 1) : 7;
  bs.alphaBlendEnabled = blendEn ? 1 : 0;
  bs.srcColor = blendEn ? static_cast<uint8_t>(blend_factor(srcB)) : 1;
  bs.dstColor = blendEn ? static_cast<uint8_t>(blend_factor(dstB)) : 0;
  bs.colorArg1 = 1; bs.colorArg2 = 2; bs.colorTexOp = 3;
  bs.alphaArg1 = 1; bs.alphaArg2 = 2; bs.alphaTexOp = 3;
  bs.tFactor = 0xFFFFFFFFu;
  bs.srcAlpha = 1; bs.dstAlpha = 0; bs.writeMask = 0xF;
  bs.vertexColorBaked = 1;
  bs.doubleSided = 1;

  const bool took = draw_instance_immediate(mesh, xf, bs, nullptr, true, true);
  if (took) { ++g_drawnWorld; ++g_classDrawn[RBR_WC_GLASS]; ++g_taken; }
  return took;
}

bool rbrrtx_apiworld_draw_ff_untextured(void* device, RbrWorldClass cls, RbrMatHint matHint,
                                        unsigned primType, unsigned primCount,
                                        const void* upVerts, unsigned upStride,
                                        const void* upIndices, bool idx32,
                                        unsigned startVert, unsigned minIdx, unsigned numV, unsigned startIdx,
                                        bool isIndexed, bool useDecl, const float world[16]) {
  if (!g_avail || !g_drawInst || !g_createMesh || !g_destroyMesh || !device || !world) return false;
  if (!class_enabled_now(cls)) return false;
  if (primCount == 0 || primCount > 16384) return false;
  if (primType != D3DPT_TRIANGLELIST && primType != D3DPT_TRIANGLESTRIP && primType != D3DPT_TRIANGLEFAN) return false;

  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  int posOff = -1, norOff = -1, colOff = -1;
  if (useDecl) {
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (FAILED(dev->lpVtbl->GetVertexDeclaration(dev, &decl)) || !decl) return false;
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1] = {};
    UINT n = MAXD3DDECLLENGTH + 1;
    const bool okDecl = SUCCEEDED(decl->lpVtbl->GetDeclaration(decl, el, &n));
    decl->lpVtbl->Release(decl);
    if (!okDecl) return false;
    for (UINT i = 0; i < n && el[i].Stream != 0xFF; ++i) {
      if (el[i].Stream != 0 || el[i].UsageIndex != 0) continue;
      if (el[i].Usage == D3DDECLUSAGE_POSITION && (el[i].Type == D3DDECLTYPE_FLOAT3 || el[i].Type == D3DDECLTYPE_FLOAT4))
        posOff = el[i].Offset;
      else if (el[i].Usage == D3DDECLUSAGE_NORMAL && el[i].Type == D3DDECLTYPE_FLOAT3)
        norOff = el[i].Offset;
      else if (el[i].Usage == D3DDECLUSAGE_COLOR && el[i].Type == D3DDECLTYPE_D3DCOLOR)
        colOff = el[i].Offset;
    }
  } else {
    DWORD fvf = 0;
    dev->lpVtbl->GetFVF(dev, &fvf);
    if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZ) return false;
    int cur = 12;
    posOff = 0;
    if (fvf & D3DFVF_NORMAL) { norOff = cur; cur += 12; }
    if (fvf & D3DFVF_PSIZE) cur += 4;
    if (fvf & D3DFVF_DIFFUSE) { colOff = cur; cur += 4; }
  }
  if (posOff < 0) return false;
  const UINT minStride = static_cast<UINT>((std::max)({ posOff + 12, norOff >= 0 ? norOff + 12 : 0, colOff >= 0 ? colOff + 4 : 0 }));

  const uint8_t* vbBytes = nullptr;
  UINT vbStride = 0, vbSize = 0, vbOff = 0;
  IDirect3DVertexBuffer9* vb = nullptr;
  IDirect3DIndexBuffer9* ib = nullptr;
  const uint8_t* ibBytes = nullptr;
  bool useIdx32 = idx32;
  UINT ibSize = 0;
  bool vbLocked = false, ibLocked = false;

  if (upVerts) {
    if (upStride < minStride) return false;
    vbBytes = static_cast<const uint8_t*>(upVerts);
    vbStride = upStride;
  } else {
    if (FAILED(dev->lpVtbl->GetStreamSource(dev, 0, &vb, &vbOff, &vbStride)) || !vb || vbStride < minStride) {
      if (vb) vb->lpVtbl->Release(vb);
      return false;
    }
    D3DVERTEXBUFFER_DESC vbd = {};
    vb->lpVtbl->GetDesc(vb, &vbd);
    vbSize = vbd.Size;
    void* pV = nullptr;
    if (FAILED(vb->lpVtbl->Lock(vb, 0, 0, &pV, D3DLOCK_READONLY)) || !pV) {
      vb->lpVtbl->Release(vb);
      return false;
    }
    vbLocked = true;
    vbBytes = static_cast<const uint8_t*>(pV) + vbOff;
    if (vbSize >= vbOff) vbSize -= vbOff; else vbSize = 0;
  }

  if (isIndexed) {
    if (upIndices) {
      ibBytes = static_cast<const uint8_t*>(upIndices);
    } else {
      if (FAILED(dev->lpVtbl->GetIndices(dev, &ib)) || !ib) {
        if (vbLocked) vb->lpVtbl->Unlock(vb);
        if (vb) vb->lpVtbl->Release(vb);
        return false;
      }
      D3DINDEXBUFFER_DESC ibd = {};
      ib->lpVtbl->GetDesc(ib, &ibd);
      useIdx32 = (ibd.Format == D3DFMT_INDEX32);
      ibSize = ibd.Size;
      void* pI = nullptr;
      if (FAILED(ib->lpVtbl->Lock(ib, 0, 0, &pI, D3DLOCK_READONLY)) || !pI) {
        ib->lpVtbl->Release(ib);
        if (vbLocked) vb->lpVtbl->Unlock(vb);
        if (vb) vb->lpVtbl->Release(vb);
        return false;
      }
      ibLocked = true;
      ibBytes = static_cast<const uint8_t*>(pI);
    }
  }

  const unsigned rawCount = (primType == D3DPT_TRIANGLELIST) ? primCount * 3u : (primCount + 2u);
  const unsigned outIdxCount = primCount * 3u;
  const unsigned maxVertsAvail = vbLocked ? (vbSize / vbStride) : (isIndexed ? (minIdx + numV + startVert) : (startVert + rawCount));

  auto read_index = [&](unsigned k, unsigned& outV) -> bool {
    if (!isIndexed) {
      outV = startVert + k;
      return !vbLocked || outV < maxVertsAvail;
    }
    const unsigned pos = startIdx + k;
    const unsigned strideI = useIdx32 ? 4u : 2u;
    if (ibLocked && (static_cast<uint64_t>(pos) + 1u) * strideI > ibSize) return false;
    unsigned raw = 0;
    if (useIdx32) std::memcpy(&raw, ibBytes + pos * 4u, 4);
    else { uint16_t s = 0; std::memcpy(&s, ibBytes + pos * 2u, 2); raw = s; }
    outV = startVert + raw;
    return !vbLocked || outV < maxVertsAvail;
  };

  std::vector<remixapi_HardcodedVertex> verts;
  std::vector<uint32_t> indices;
  verts.reserve(rawCount);
  indices.reserve(outIdxCount);

  bool ok = true;
  auto push_vert = [&](unsigned vIdx) -> uint32_t {
    const uint8_t* ptr = vbBytes + static_cast<size_t>(vIdx) * vbStride;
    remixapi_HardcodedVertex hv = {};
    std::memcpy(hv.position, ptr + posOff, 12);
    if (norOff >= 0) std::memcpy(hv.normal, ptr + norOff, 12);
    else { hv.normal[0] = 0.0f; hv.normal[1] = 1.0f; hv.normal[2] = 0.0f; }
    if (colOff >= 0) std::memcpy(&hv.color, ptr + colOff, 4);
    else hv.color = 0xFFFFFFFFu;
    hv.texcoord[0] = 0.0f; hv.texcoord[1] = 0.0f;
    const uint32_t idxOut = static_cast<uint32_t>(verts.size());
    verts.push_back(hv);
    return idxOut;
  };

  if (primType == D3DPT_TRIANGLELIST) {
    for (unsigned i = 0; i < primCount * 3u; ++i) {
      unsigned vIdx = 0;
      if (!read_index(i, vIdx)) { ok = false; break; }
      indices.push_back(push_vert(vIdx));
    }
  } else if (primType == D3DPT_TRIANGLESTRIP) {
    for (unsigned p = 0; p < primCount; ++p) {
      unsigned a = 0, b = 0, c = 0;
      if (!read_index(p, a) || !read_index(p + 1u, b) || !read_index(p + 2u, c)) { ok = false; break; }
      if (p & 1u) std::swap(b, c);
      indices.push_back(push_vert(a));
      indices.push_back(push_vert(b));
      indices.push_back(push_vert(c));
    }
  } else if (primType == D3DPT_TRIANGLEFAN) {
    unsigned a = 0;
    if (!read_index(0, a)) ok = false;
    else {
      const uint32_t aOut = push_vert(a);
      for (unsigned p = 0; p < primCount; ++p) {
        unsigned b = 0, c = 0;
        if (!read_index(p + 1u, b) || !read_index(p + 2u, c)) { ok = false; break; }
        indices.push_back(aOut);
        indices.push_back(push_vert(b));
        indices.push_back(push_vert(c));
      }
    }
  }

  if (ibLocked) ib->lpVtbl->Unlock(ib);
  if (ib) ib->lpVtbl->Release(ib);
  if (vbLocked) vb->lpVtbl->Unlock(vb);
  if (vb) vb->lpVtbl->Release(vb);

  if (!ok || verts.empty() || indices.empty()) return false;

  if (norOff < 0) {
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
      remixapi_HardcodedVertex& v0 = verts[indices[i]];
      remixapi_HardcodedVertex& v1 = verts[indices[i + 1]];
      remixapi_HardcodedVertex& v2 = verts[indices[i + 2]];
      const float e1x = v1.position[0] - v0.position[0], e1y = v1.position[1] - v0.position[1], e1z = v1.position[2] - v0.position[2];
      const float e2x = v2.position[0] - v0.position[0], e2y = v2.position[1] - v0.position[1], e2z = v2.position[2] - v0.position[2];
      float nx = e1y * e2z - e1z * e2y;
      float ny = e1z * e2x - e1x * e2z;
      float nz = e1x * e2y - e1y * e2x;
      const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
      if (nl > 1e-6f) { nx /= nl; ny /= nl; nz /= nl; }
      else { nx = 0.0f; ny = 1.0f; nz = 0.0f; }
      v0.normal[0] = v1.normal[0] = v2.normal[0] = nx;
      v0.normal[1] = v1.normal[1] = v2.normal[1] = ny;
      v0.normal[2] = v1.normal[2] = v2.normal[2] = nz;
    }
  } else {
    for (auto& v : verts) {
      const float nl = std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
      if (nl > 1e-6f) { v.normal[0] /= nl; v.normal[1] /= nl; v.normal[2] /= nl; }
      else { v.normal[0] = 0.0f; v.normal[1] = 1.0f; v.normal[2] = 0.0f; }
    }
  }

  IDirect3DTexture9* fb = ensure_fallback_tex(dev);
  if (!fb) return false;
  IDirect3DBaseTexture9* tex = reinterpret_cast<IDirect3DBaseTexture9*>(fb);
  DWORD blendEn = FALSE, srcB = D3DBLEND_ONE, dstB = D3DBLEND_ZERO, cull = D3DCULL_CCW;
  dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blendEn);
  if (blendEn) {
    dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &srcB);
    dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dstB);
  }
  dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE, &cull);

  PbrMatInputs emptyPbr;
  const float rough = default_roughness_for_hint(matHint, (cls == RBR_WC_CAR) ? 0.35f : g_roughness);
  remixapi_MaterialHandle mat = base_material_for(tex, kFallbackUntexHash, 0u, D3DCMP_ALWAYS, 0,
                                                  D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, rough,
                                                  blendEn != FALSE, emptyPbr, false, 0, matHint, cls);
  if (!mat) return false;

  remixapi_MeshInfoSurfaceTriangles sf = {};
  sf.vertices_values = verts.data();
  sf.vertices_count = verts.size();
  sf.indices_values = indices.data();
  sf.indices_count = indices.size();
  sf.material = mat;

  remixapi_MeshInfo mi = {};
  mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  mi.hash = 0x5242524646550000ull + ++g_dynSpriteSerial;
  mi.surfaces_values = &sf;
  mi.surfaces_count = 1;

  remixapi_MeshHandle mesh = nullptr;
  if (g_createMesh(&mi, &mesh) != REMIXAPI_ERROR_CODE_SUCCESS || !mesh) return false;
  g_frameDynMeshes.push_back(mesh);

  float xf[3][4];
  d3d_world_to_remix(world, xf, nullptr);
  BlendState bs = {};
  bs.alphaTestEnabled = 0; bs.alphaTestRef = 0; bs.alphaTestOp = 7;
  bs.alphaBlendEnabled = blendEn ? 1 : 0;
  bs.srcColor = blendEn ? static_cast<uint8_t>(blend_factor(srcB)) : 1;
  bs.dstColor = blendEn ? static_cast<uint8_t>(blend_factor(dstB)) : 0;
  bs.colorArg1 = 1; bs.colorArg2 = (colOff >= 0) ? 2 : 0; bs.colorTexOp = (colOff >= 0) ? 3 : 1;
  bs.alphaArg1 = 1; bs.alphaArg2 = (colOff >= 0) ? 2 : 0; bs.alphaTexOp = 1;
  bs.tFactor = 0xFFFFFFFFu;
  bs.srcAlpha = 1; bs.dstAlpha = 0; bs.writeMask = 0xF;
  bs.vertexColorBaked = (colOff >= 0) ? 1 : 0;
  bs.doubleSided = (cull == D3DCULL_NONE) ? 1 : 0;

  const bool took = draw_instance_immediate(mesh, xf, bs, nullptr, true, false);
  if (took) { ++g_drawnWorld; ++g_classDrawn[cls]; ++g_taken; }
  return took;
}

bool rbrrtx_apiworld_draw_clock(void* device, unsigned clockVersion,
                                unsigned primType, unsigned primCount,
                                unsigned startVert, unsigned minIdx, unsigned numV, unsigned startIdx,
                                bool isIndexed, const float world[16]) {
  if (!g_avail || !g_drawInst || !g_createMesh || !g_destroyMesh || !device || !world) return false;
  if (primCount == 0 || primCount > 1024 || primType != D3DPT_TRIANGLELIST || !isIndexed) return false;

  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  IDirect3DBaseTexture9* tex = nullptr;
  if (FAILED(dev->lpVtbl->GetTexture(dev, 0, &tex)) || !tex) return false;
  const uint64_t hx = rbrrtx_texture_hash(tex);
  if (!hx) { tex->lpVtbl->Release(tex); return false; }

  IDirect3DVertexBuffer9* vb = nullptr;
  UINT vbOff = 0, vbStride = 0;
  if (FAILED(dev->lpVtbl->GetStreamSource(dev, 0, &vb, &vbOff, &vbStride)) || !vb || vbStride < 24) {
    if (vb) vb->lpVtbl->Release(vb);
    tex->lpVtbl->Release(tex);
    return false;
  }

  const bool cacheHit = g_clockMesh.mesh && g_clockMesh.vb == vb && g_clockMesh.texHash == hx &&
                        g_clockMesh.startIdx == startIdx && g_clockMesh.primCount == primCount &&
                        g_clockMesh.version == clockVersion;
  if (!cacheHit) {
    IDirect3DIndexBuffer9* ib = nullptr;
    if (FAILED(dev->lpVtbl->GetIndices(dev, &ib)) || !ib) {
      vb->lpVtbl->Release(vb);
      tex->lpVtbl->Release(tex);
      return false;
    }
    D3DVERTEXBUFFER_DESC vbd = {};
    D3DINDEXBUFFER_DESC ibd = {};
    vb->lpVtbl->GetDesc(vb, &vbd);
    ib->lpVtbl->GetDesc(ib, &ibd);
    const bool useIdx32 = (ibd.Format == D3DFMT_INDEX32);
    void* pV = nullptr;
    void* pI = nullptr;
    const bool okV = SUCCEEDED(vb->lpVtbl->Lock(vb, 0, 0, &pV, D3DLOCK_READONLY)) && pV;
    const bool okI = okV && SUCCEEDED(ib->lpVtbl->Lock(ib, 0, 0, &pI, D3DLOCK_READONLY)) && pI;
    std::vector<remixapi_HardcodedVertex> verts;
    std::vector<uint32_t> indices;
    bool ok = okV && okI;
    if (ok) {
      const uint8_t* vbBytes = static_cast<const uint8_t*>(pV) + vbOff;
      const UINT vbSize = (vbd.Size >= vbOff) ? (vbd.Size - vbOff) : 0;
      const unsigned maxVerts = vbSize / vbStride;
      const uint8_t* ibBytes = static_cast<const uint8_t*>(pI);
      const unsigned strideI = useIdx32 ? 4u : 2u;
      verts.reserve(primCount * 3u);
      indices.reserve(primCount * 3u);
      for (unsigned i = 0; i < primCount * 3u; ++i) {
        const unsigned pos = startIdx + i;
        if ((static_cast<uint64_t>(pos) + 1u) * strideI > ibd.Size) { ok = false; break; }
        unsigned raw = 0;
        if (useIdx32) std::memcpy(&raw, ibBytes + pos * 4u, 4);
        else { uint16_t s = 0; std::memcpy(&s, ibBytes + pos * 2u, 2); raw = s; }
        const unsigned vIdx = startVert + raw;
        if (vIdx >= maxVerts) { ok = false; break; }
        const uint8_t* ptr = vbBytes + static_cast<size_t>(vIdx) * vbStride;
        remixapi_HardcodedVertex hv = {};
        std::memcpy(hv.position, ptr, 12);
        std::memcpy(&hv.color, ptr + 12, 4);
        std::memcpy(hv.texcoord, ptr + 16, 8);
        indices.push_back(static_cast<uint32_t>(verts.size()));
        verts.push_back(hv);
      }
    }
    if (okI) ib->lpVtbl->Unlock(ib);
    if (okV) vb->lpVtbl->Unlock(vb);
    ib->lpVtbl->Release(ib);
    if (!ok || verts.empty() || indices.empty()) {
      vb->lpVtbl->Release(vb);
      tex->lpVtbl->Release(tex);
      return false;
    }
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
      remixapi_HardcodedVertex& v0 = verts[indices[i]];
      remixapi_HardcodedVertex& v1 = verts[indices[i + 1]];
      remixapi_HardcodedVertex& v2 = verts[indices[i + 2]];
      const float e1x = v1.position[0] - v0.position[0], e1y = v1.position[1] - v0.position[1], e1z = v1.position[2] - v0.position[2];
      const float e2x = v2.position[0] - v0.position[0], e2y = v2.position[1] - v0.position[1], e2z = v2.position[2] - v0.position[2];
      float nx = e1y * e2z - e1z * e2y;
      float ny = e1z * e2x - e1x * e2z;
      float nz = e1x * e2y - e1y * e2x;
      const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
      if (nl > 1e-6f) { nx /= nl; ny /= nl; nz /= nl; }
      else { nx = 0.0f; ny = 0.0f; nz = -1.0f; }
      v0.normal[0] = v1.normal[0] = v2.normal[0] = nx;
      v0.normal[1] = v1.normal[1] = v2.normal[1] = ny;
      v0.normal[2] = v1.normal[2] = v2.normal[2] = nz;
    }

    DWORD wu = D3DTADDRESS_WRAP, wv = D3DTADDRESS_WRAP;
    dev->lpVtbl->GetSamplerState(dev, 0, D3DSAMP_ADDRESSU, &wu);
    dev->lpVtbl->GetSamplerState(dev, 0, D3DSAMP_ADDRESSV, &wv);
    const uint32_t matState = (((wu & 0x7u) << 14) | ((wv & 0x7u) << 17));
    PbrMatInputs emptyPbr;
    remixapi_MaterialHandle mat = base_material_for(tex, hx, matState, D3DCMP_ALWAYS, 0, wu, wv,
                                                    0.5f, false, emptyPbr, true, 0, RBR_MAT_SIGN, RBR_WC_PROP);
    if (!mat) {
      vb->lpVtbl->Release(vb);
      tex->lpVtbl->Release(tex);
      return false;
    }

    remixapi_MeshInfoSurfaceTriangles sf = {};
    sf.vertices_values = verts.data();
    sf.vertices_count = verts.size();
    sf.indices_values = indices.data();
    sf.indices_count = indices.size();
    sf.material = mat;

    remixapi_MeshInfo mi = {};
    mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    mi.hash = 0x524252434C4B0000ull + ++g_dynSpriteSerial;
    mi.surfaces_values = &sf;
    mi.surfaces_count = 1;

    remixapi_MeshHandle newMesh = nullptr;
    if (g_createMesh(&mi, &newMesh) != REMIXAPI_ERROR_CODE_SUCCESS || !newMesh) {
      vb->lpVtbl->Release(vb);
      tex->lpVtbl->Release(tex);
      return false;
    }
    if (g_clockMesh.mesh) g_frameDynMeshes.push_back(g_clockMesh.mesh);
    g_clockMesh.mesh = newMesh;
    g_clockMesh.vb = vb;
    g_clockMesh.texHash = hx;
    g_clockMesh.startIdx = startIdx;
    g_clockMesh.primCount = primCount;
    g_clockMesh.version = clockVersion;
  }
  (void)minIdx;
  (void)numV;
  vb->lpVtbl->Release(vb);
  tex->lpVtbl->Release(tex);

  float xf[3][4];
  d3d_world_to_remix(world, xf, nullptr);
  BlendState bs = {};
  bs.alphaTestEnabled = 0; bs.alphaTestRef = 0; bs.alphaTestOp = 7;
  bs.alphaBlendEnabled = 0; bs.srcColor = 1; bs.dstColor = 0;
  bs.colorArg1 = 1; bs.colorArg2 = 2; bs.colorTexOp = 3;
  bs.alphaArg1 = 1; bs.alphaArg2 = 2; bs.alphaTexOp = 1;
  bs.tFactor = 0xFFFFFFFFu;
  bs.srcAlpha = 1; bs.dstAlpha = 0; bs.writeMask = 0xF;
  bs.vertexColorBaked = 1;
  bs.doubleSided = 1;

  const bool took = draw_instance_immediate(g_clockMesh.mesh, xf, bs, nullptr, true, false);
  if (took) { ++g_drawnWorld; ++g_classDrawn[RBR_WC_PROP]; ++g_taken; }
  return took;
}

void rbrrtx_apiworld_replay() {}

void rbrrtx_apiworld_flush(const float* viewProj, bool active) {
  if (!g_avail && !g_availObjects) return;
  if (g_flushedFrame == g_frame) return;
  g_flushedFrame = g_frame;

  if (g_destroyMesh) {
    for (remixapi_MeshHandle mh : g_retireDynMeshes[1])
      if (mh) g_destroyMesh(mh);
  }
  g_retireDynMeshes[1] = std::move(g_retireDynMeshes[0]);
  g_retireDynMeshes[0] = std::move(g_frameDynMeshes);
  g_frameDynMeshes.clear();

  if (active != g_active) {
    g_active = active;
    if (!active) {
      for (auto& kv : g_meshes)
        for (auto& p : kv.second.placements) queue_visibility(p, false);
    }
    if (g_avail) wlog(L"api world: %s", active ? L"active again" : L"paused");
  }
  if (!g_avail) return;

  for (auto& kv : g_meshes) {
    MeshRecord& rec = kv.second;
    const bool clsOn = class_enabled_now(rec.cls);
    const bool dyn = is_dynamic_class(rec.cls);
    for (auto& p : rec.placements) {
      if (!p.visible) continue;
      if (!clsOn || (dyn && p.seen != g_frame)) queue_visibility(p, false);
    }
  }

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
            in = false; break;
          }
        }
        if (in) queue_visibility(inst, false);
      }
    }
  }

  flush_updates();
  if (g_replay && g_live > 0) g_replay(nullptr);
}

void rbrrtx_apiworld_frame_end(const float* viewProj, bool active) {
  rbrrtx_skinning_init();
  if (!g_avail && !g_availObjects) return;
  if (g_flushedFrame != g_frame) rbrrtx_apiworld_flush(viewProj, active);
  g_windActiveChunksLast = g_windActiveChunksFrame;
  g_windTotalChunksLast = g_windTotalChunksFrame;
  g_windActiveFlagsLast = g_windActiveFlagsFrame;
  if (g_windActiveChunksFrame == 0) g_windNumosCoupledLast = false;
  g_windActiveChunksFrame = g_windTotalChunksFrame = g_windActiveFlagsFrame = 0;
  g_skinDrawsLast = g_skinDrawsFrame;
  g_skinFallbackDrawsLast = g_skinFallbackDrawsFrame;
  g_skinDrawsFrame = g_skinFallbackDrawsFrame = 0;
  refresh_surfmap_materials();
  ++g_logFrames;
  if (g_logFrames >= 600) {
    std::wstring ref;
    for (int i = 0; i < 8; ++i)
      if (g_refused[i]) { wchar_t b[64]; swprintf_s(b, L", %s %u", kRefuse[i], g_refused[i]); ref += b; }
    wlog(L"api world: %u insts (%u shown), %zu meshes (%u vnext, %u dedup), %.0f API/f, %.0f pass/f | "
         L"built=%u (%.1f MB) moved=%u ref=%u refSkipped=%u matUpd=%u rtTex=%u bufRel=%u hid=%u shw=%u cuts=%u demoted=%u wind=%u skin=%u/%u | "
         L"mats: shdr=%u phys=%u cat=%u dflt=%u | cls: st=%u fol=%u prop=%u io=%u car=%u gls=%u lmp=%u drv=%u%s",
         g_live, g_visibleCount, g_meshes.size(), g_vnextMeshBuilt, g_dedupHits,
         static_cast<double>(g_taken) / g_logFrames, static_cast<double>(g_passed) / g_logFrames,
         g_built, g_sentMB, g_moved, g_refreshed, g_refSkipped, g_matUpdated, g_rtTexRefreshes, g_bufReleases,
         g_hidden, g_shown, g_camCuts, g_dynamicDemoted, g_windDrawsLog, g_skinDrawsLog, g_skinFallbackDrawsLog,
         g_matSrcCount[1], g_matSrcCount[2], g_matSrcCount[3], g_matSrcCount[0],
         g_classDrawn[0], g_classDrawn[1], g_classDrawn[2], g_classDrawn[3],
         g_classDrawn[4], g_classDrawn[5], g_classDrawn[6], g_classDrawn[7],
         ref.empty() ? L"" : (L"; D3D9: " + ref.substr(2)).c_str());
    g_logFrames = g_taken = g_passed = g_built = g_hidden = g_shown = 0;
    g_moved = g_refreshed = g_refSkipped = g_matUpdated = g_dedupHits = g_camCuts = g_dynamicDemoted = g_windDrawsLog = 0;
    g_skinDrawsLog = g_skinFallbackDrawsLog = 0;
    g_vnextMeshBuilt = g_rtTexRefreshes = g_bufReleases = 0;
    g_sentMB = 0;
    std::memset(g_classDrawn, 0, sizeof(g_classDrawn));
    std::memset(g_refused, 0, sizeof(g_refused));
  }
  ++g_frame;
  g_builtFrame = g_vertsFrame = g_drawnWorld = 0;
}

void rbrrtx_apiworld_reset(const wchar_t* why) {
  g_havePrevCam = false;
  g_loggedStagePbr = false;
  g_loggedCarPbr = false;
  g_windActiveChunksFrame = g_windTotalChunksFrame = g_windActiveFlagsFrame = 0;
  g_windActiveChunksLast = g_windTotalChunksLast = g_windActiveFlagsLast = 0;
  g_windNumosCoupledLast = false;
  g_skinDrawsFrame = g_skinFallbackDrawsFrame = g_skinDrawsLast = g_skinFallbackDrawsLast = 0;
  g_skinDrawsLog = g_skinFallbackDrawsLog = 0;
  rbrrtx_skinning_reset();
  g_loggedSwayTextures.clear();
  if (g_fallbackTex) {
    g_fallbackTex->lpVtbl->Release(g_fallbackTex);
    g_fallbackTex = nullptr;
  }
  if (g_meshes.empty() && g_materials.empty() && g_dynMaterials.empty() && g_textures.empty() && g_bufIds.empty()) return;

  std::vector<uint64_t> handles;
  handles.reserve(g_live);
  for (auto& kv : g_meshes)
    for (auto& p : kv.second.placements)
      if (p.inst) handles.push_back(p.inst);
  destroy_inst_batch(handles);

  for (auto& kv : g_meshes)
    if (!kv.second.sharedHandle && kv.second.mesh && g_destroyMesh) g_destroyMesh(kv.second.mesh);
  for (auto& kv : g_sharedMeshes)
    if (kv.second.handle && g_destroyMesh) g_destroyMesh(kv.second.handle);
  if (g_destroyMesh) {
    for (remixapi_MeshHandle mh : g_frameDynMeshes) if (mh) g_destroyMesh(mh);
    for (remixapi_MeshHandle mh : g_retireDynMeshes[0]) if (mh) g_destroyMesh(mh);
    for (remixapi_MeshHandle mh : g_retireDynMeshes[1]) if (mh) g_destroyMesh(mh);
    if (g_clockMesh.mesh) g_destroyMesh(g_clockMesh.mesh);
  }
  g_frameDynMeshes.clear();
  g_retireDynMeshes[0].clear();
  g_retireDynMeshes[1].clear();
  g_clockMesh = {};
  g_openVbLocks.clear();
  for (auto& kv : g_materials)
    if (kv.second.h && g_destroyMat) g_destroyMat(kv.second.h);
  for (auto& kv : g_dynMaterials)
    if (kv.second.h && g_destroyMat) g_destroyMat(kv.second.h);
  for (auto& kv : g_textures)
    if (kv.second.h && g_destroyTex) g_destroyTex(kv.second.h);
  if (g_releaseBuffer) {
    for (auto& kv : g_bufIds)
      if (kv.second) g_releaseBuffer(kv.second);
    for (auto& kv : g_skinHostBufs)
      if (kv.second.id) g_releaseBuffer(kv.second.id);
  }

  wlog(L"api world: %zu insts, %zu meshes, %zu mats (%zu dyn), %zu tex, %zu bufs released (%s)",
       handles.size(), g_meshes.size(), g_materials.size(), g_dynMaterials.size(), g_textures.size(), g_bufIds.size(), why);

  g_meshes.clear();
  g_sharedMeshes.clear();
  g_materials.clear();
  g_dynMaterials.clear();
  g_textures.clear();
  g_bufIds.clear();
  g_skinHostBufs.clear();
  g_watched.clear();
  g_dynamic.clear();
  g_bufWrites.clear();
  g_bufToMeshes.clear();
  g_legacyUpdates.clear();
  g_vnextUpdates.clear();
  g_live = g_visibleCount = 0;
  g_matSrcCount[0] = g_matSrcCount[1] = g_matSrcCount[2] = g_matSrcCount[3] = 0;
  g_texIsGround.clear();
  g_surfmapGenSeen = 0;
  g_texGroundGenSeen = 0;

  if (g_reqTexVramFree) g_reqTexVramFree();
  if (g_reqVramCompact) g_reqVramCompact();
}

// Audit Bug #1 fix: bump generation AND immediately destroy old-gen meshes/instances + ReleaseBuffer().
void rbrrtx_apiworld_forget(const void* buffer) {
  if (!buffer) return;
  rbrrtx_skinning_forget_vb(buffer);
  const unsigned oldGen = g_gen[buffer];
  g_gen[buffer] = oldGen + 1;
  g_watched.erase(buffer);
  g_dynamic.erase(buffer);
  g_bufWrites.erase(buffer);
  g_openVbLocks.erase(buffer);
  if (g_clockMesh.vb == buffer) {
    if (g_clockMesh.mesh) g_frameDynMeshes.push_back(g_clockMesh.mesh);
    g_clockMesh = {};
  }

  if (auto bit = g_bufToMeshes.find(buffer); bit != g_bufToMeshes.end()) {
    for (const MeshKey& mk : bit->second) {
      auto mit = g_meshes.find(mk);
      if (mit == g_meshes.end()) continue;
      const bool stale = (mk.vb == buffer && mk.vbGen <= oldGen) ||
                         (mk.ib == buffer && mk.ibGen <= oldGen) ||
                         (mk.s1 == buffer && mk.s1Gen <= oldGen) ||
                         (mk.s2 == buffer && mk.s2Gen <= oldGen);
      if (stale) {
        destroy_mesh_record(mit->second);
        g_meshes.erase(mit);
      }
    }
    g_bufToMeshes.erase(bit);
  }
  for (auto it = g_bufIds.begin(); it != g_bufIds.end();) {
    if (it->first.ptr == buffer && it->first.gen <= oldGen) {
      if (it->second && g_releaseBuffer) { g_releaseBuffer(it->second); ++g_bufReleases; }
      it = g_bufIds.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = g_skinHostBufs.begin(); it != g_skinHostBufs.end();) {
    if (it->first.ptr == buffer && it->first.gen <= oldGen) {
      if (it->second.id && g_releaseBuffer) { g_releaseBuffer(it->second.id); ++g_bufReleases; }
      it = g_skinHostBufs.erase(it);
    } else {
      ++it;
    }
  }
}

static bool seh_xxh3(const void* data, size_t size, uint64_t* out) {
  __try {
    *out = rbrrtx_xxh3(data, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void rbrrtx_apiworld_vb_locked(void* vb, unsigned offset, unsigned size, const void* data) {
  if (!vb || !g_watched.count(vb)) return;
  if (!data) { rbrrtx_apiworld_written(vb, offset, size); return; }
  uint64_t actualSize = size;
  if (size == 0) {
    D3DVERTEXBUFFER_DESC d = {};
    if (SUCCEEDED(static_cast<IDirect3DVertexBuffer9*>(vb)->lpVtbl->GetDesc(static_cast<IDirect3DVertexBuffer9*>(vb), &d)) &&
        d.Size > offset) {
      actualSize = static_cast<uint64_t>(d.Size - offset);
    }
  }
  g_openVbLocks[vb] = { data, static_cast<uint64_t>(offset), actualSize };
}

void rbrrtx_apiworld_vb_unlocked(const void* vb) {
  if (!vb) return;
  auto lit = g_openVbLocks.find(vb);
  if (lit == g_openVbLocks.end()) return;
  const OpenVbLock lk = lit->second;
  g_openVbLocks.erase(lit);
  if (!g_watched.count(vb)) return;
  auto bit = g_bufToMeshes.find(vb);
  if (bit == g_bufToMeshes.end()) return;

  const uint64_t lockLo = lk.off;
  const uint64_t lockHi = lk.off + lk.size;
  const bool whole = (lk.size == 0);
  std::vector<MeshRecord*> changedMeshes;

  auto check_stream = [&](MeshRecord& rec, int st, UINT stOff, UINT stStride, INT base, UINT minIdx, UINT numV) -> bool {
    if (stStride == 0 || numV == 0) { rec.hasVbHash[st] = false; return true; }
    const int64_t startV = static_cast<int64_t>(base) + static_cast<int64_t>(minIdx);
    if (startV < 0) { rec.hasVbHash[st] = false; return true; }
    const uint64_t mLo = static_cast<uint64_t>(stOff) + static_cast<uint64_t>(startV) * stStride;
    const uint64_t mSize = static_cast<uint64_t>(numV) * stStride;
    const uint64_t mHi = mLo + mSize;
    if (!whole && !(lockLo < mHi && lockHi > mLo)) return false;
    bool sehOk = true;
    const bool changed = check_vb_slice_changed(
        lk.ptr, lk.off, lk.size, mLo, mSize, rec.hasVbHash[st], rec.lastVbHash[st],
        [&](const void* p, size_t n) -> uint64_t {
          uint64_t h = 0;
          if (!seh_xxh3(p, n, &h)) { sehOk = false; return rec.lastVbHash[st] ^ 1ull; }
          return h;
        });
    if (!sehOk) rec.hasVbHash[st] = false;
    if (!changed) { ++g_refSkipped; return false; }
    return true;
  };

  for (const MeshKey& mk : bit->second) {
    auto mit = g_meshes.find(mk);
    if (mit == g_meshes.end()) continue;
    MeshRecord& rec = mit->second;
    bool hitChanged = false;
    if (mk.vb == vb) hitChanged |= check_stream(rec, 0, mk.offset, mk.stride, mk.base, mk.minIdx, mk.numV);
    if (mk.s1 == vb) hitChanged |= check_stream(rec, 1, mk.s1Off, mk.s1Stride, mk.base, mk.minIdx, mk.numV);
    if (mk.s2 == vb) hitChanged |= check_stream(rec, 2, mk.s2Off, mk.s2Stride, mk.base, mk.minIdx, mk.numV);
    if (hitChanged) changedMeshes.push_back(&rec);
  }
  if (changedMeshes.empty()) return;

  auto& wi = g_bufWrites[vb];
  const bool canGpuRefresh = (g_useVNextBufs && g_updateMeshFromBuffers != nullptr);
  const BufWriteAction act = classify_buffer_write(g_frame, wi.isCarClass || canGpuRefresh, wi.windowStartFrame, wi.writesInWindow);
  if (act == BufWriteAction::Refresh) {
    for (MeshRecord* r : changedMeshes) r->needsRefresh = true;
    return;
  }
  g_watched.erase(vb);
  g_dynamic.insert(vb);
  for (const MeshKey& mk : bit->second) {
    auto mit = g_meshes.find(mk);
    if (mit != g_meshes.end()) {
      destroy_mesh_record(mit->second);
      g_meshes.erase(mit);
    }
  }
  g_bufToMeshes.erase(bit);
  ++g_dynamicDemoted;
}

void rbrrtx_apiworld_written(const void* buffer, unsigned offset, unsigned size) {
  if (!buffer || !g_watched.count(buffer)) return;
  auto bit = g_bufToMeshes.find(buffer);
  if (bit == g_bufToMeshes.end()) return;
  auto& wi = g_bufWrites[buffer];
  const bool canGpuRefresh = (g_useVNextBufs && g_updateMeshFromBuffers != nullptr);
  const BufWriteAction act = classify_buffer_write(g_frame, wi.isCarClass || canGpuRefresh, wi.windowStartFrame, wi.writesInWindow);
  if (act == BufWriteAction::Refresh) {
    const bool whole = (size == 0);
    const uint64_t lockLo = offset;
    const uint64_t lockHi = static_cast<uint64_t>(offset) + static_cast<uint64_t>(size);
    auto overlaps_stream = [&](UINT stOff, UINT stStride, INT base, UINT minIdx, UINT numV) -> bool {
      if (whole || stStride == 0 || numV == 0) return true;
      const int64_t startV = static_cast<int64_t>(base) + static_cast<int64_t>(minIdx);
      if (startV < 0) return true;
      const uint64_t mLo = static_cast<uint64_t>(stOff) + static_cast<uint64_t>(startV) * stStride;
      const uint64_t mHi = mLo + static_cast<uint64_t>(numV) * stStride;
      return lockLo < mHi && lockHi > mLo;
    };
    for (const MeshKey& mk : bit->second) {
      auto mit = g_meshes.find(mk);
      if (mit == g_meshes.end()) continue;
      bool hit = false;
      if (mk.vb == buffer) hit |= overlaps_stream(mk.offset, mk.stride, mk.base, mk.minIdx, mk.numV);
      if (!hit && mk.s1 == buffer) hit |= overlaps_stream(mk.s1Off, mk.s1Stride, mk.base, mk.minIdx, mk.numV);
      if (!hit && mk.s2 == buffer) hit |= overlaps_stream(mk.s2Off, mk.s2Stride, mk.base, mk.minIdx, mk.numV);
      if (!hit && mk.ib == buffer) hit = true;
      if (hit) mit->second.needsRefresh = true;
    }
    return;
  }
  g_watched.erase(buffer);
  g_dynamic.insert(buffer);
  for (const MeshKey& mk : bit->second) {
    auto mit = g_meshes.find(mk);
    if (mit != g_meshes.end()) {
      destroy_mesh_record(mit->second);
      g_meshes.erase(mit);
    }
  }
  g_bufToMeshes.erase(bit);
  ++g_dynamicDemoted;
}

void rbrrtx_apiworld_note_ground(uint64_t texHash, bool isGround) {
  if (!texHash) return;
  auto it = g_texIsGround.find(texHash);
  if (it != g_texIsGround.end() && it->second == isGround) return;
  g_texIsGround[texHash] = isGround;
  ++g_texGroundGen;
}

int rbrrtx_apiworld_get_mode() { return g_mode; }
void rbrrtx_apiworld_set_mode(int mode) { g_mode = std::clamp(mode, 0, 3); }
const wchar_t* rbrrtx_apiworld_cycle() {
  g_mode = (g_mode + 1) % 4;
  return g_mode == 0 ? L"full world + car (v-next 1.5+)"
       : g_mode == 1 ? L"stage + foliage + props + IO only"
       : g_mode == 2 ? L"foliage only"
       : L"off (all D3D9 / FF)";
}
