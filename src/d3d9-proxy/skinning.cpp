// skinning.cpp - Shadow-capture of HedgeHog3D.dll CPU skeletal skinning (CGeomObjectDeformable::UpdateSkinning)
// for GPU skeletal skinning via Remix Plus BonePaletteEXT (v0.5 Track 3).
//
// Verified RE (re/kb/systems/skinning.md):
//   HedgeHog3D.dll (SSE)  : CGeomObjectDeformable::UpdateSkinning @ RVA 0x00005890
//   HedgeHog3D_NoSSE.dll  : CGeomObjectDeformable::UpdateSkinning @ RVA 0x00005720
//   Prologue (32 B identical in both DLLs; first instruction is 6 B, zero relocations):
//     8B 86 64 01 00 00   MOV EAX, dword ptr [ESI + 0x164]
//     83 EC 44            SUB ESP, 0x44
//     53 55 57            PUSH EBX; PUSH EBP; PUSH EDI
//     8B 78 04            MOV EDI, dword ptr [EAX + 0x4]
//     8B ...
//   Calling convention: ESI = CGeomObjectDeformable* this, 0 stack args, ESI preserved, plain RET.
//   Phase 1 (shadow-capture): calls original UpdateSkinning first so RBR still populates the dynamic D3D9 VB
//   (keeping Key 0 raster mode, mirror/cubemap passes, and live F3 A/B toggling 100% safe), then copies the
//   freshly-computed object-local ROW_VECTOR_4X4 bonePalette (+0x168) into our VB-keyed cache.
#define NOMINMAX
#include "common.hpp"
#include "skinning_logic.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

#define slog(...) rbrrtx_log_to(L"rbrrtx_comp.log", __VA_ARGS__)

constexpr uint32_t kRvaUpdateSkinningSse   = 0x00005890u;
constexpr uint32_t kRvaUpdateSkinningNoSse = 0x00005720u;
constexpr uint8_t kUpdateSkinningPrologue[16] = {
  0x8B, 0x86, 0x64, 0x01, 0x00, 0x00,
  0x83, 0xEC, 0x44,
  0x53, 0x55, 0x57,
  0x8B, 0x78, 0x04,
  0x8B
};
constexpr size_t kPatchLen = 6; // 8B 86 64 01 00 00

// Verified CGeomObjectDeformable & CHH_ModifierSkin struct offsets (re/kb/systems/skinning.md).
constexpr size_t kOffStreamsBegin  = 0x124;
constexpr size_t kOffStreamsEnd    = 0x128;
constexpr size_t kOffMorphModifier = 0x160;
constexpr size_t kOffSkinModifier  = 0x164;
constexpr size_t kOffBonePalette   = 0x168;
constexpr size_t kOffNumBones      = 0x16C;
constexpr size_t kOffRestPosBegin  = 0x174;
constexpr size_t kOffRestPosEnd    = 0x178;
constexpr size_t kOffSkinWeights   = 0x8C;

struct SkinnedVbEntry {
  uint32_t numVerts = 0;
  uint32_t numBones = 0;
  uint32_t paletteCount = 0;
  uint64_t restPoseHash = 0;
  bool fallback = false;
  bool staticBuilt = false;
  std::vector<float> restPosNorm;      // numVerts * 6 floats (px,py,pz, nx,ny,nz)
  std::vector<float> blendWeights;     // numVerts * 4 floats (normalized, sum == 1.0)
  std::vector<uint8_t> blendIndices;   // numVerts * 4 uint8_t (0..255)
  std::vector<float> bonePalette;      // paletteCount * 16 floats (ROW_VECTOR_4X4, 64 B each)
};

struct RawSkinRead {
  const void* vb = nullptr;
  bool hasMorph = false;
  uint32_t numBones = 0;
  uint32_t numVerts = 0;
  const float* restPosNorm = nullptr;
  const uint8_t* rawWeights = nullptr;
  const float* bonePalette = nullptr;
};

std::mutex g_mtx;
std::unordered_map<const void*, SkinnedVbEntry> g_vbMap;
uint32_t g_maxBonesSeen = 0;
bool g_warnedFallback = false;

bool g_hookInstalled = false;
bool g_hookFailed = false;
bool g_loggedNotLoaded = false;
uint8_t* g_hookTarget = nullptr;
uint8_t* g_hookStub = nullptr;

bool seh_read_bytes(const void* addr, void* out, size_t n) {
  __try {
    std::memcpy(out, addr, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// Read CGeomObjectDeformable fields synchronously under SEH.
bool seh_read_geom(const void* geom, RawSkinRead* out) {
  __try {
    const auto* g = static_cast<const uint8_t*>(geom);
    if (!g) return false;
    const auto* skin = *reinterpret_cast<const uint8_t* const*>(g + kOffSkinModifier);
    if (!skin) return false;
    const void* morph = *reinterpret_cast<const void* const*>(g + kOffMorphModifier);
    const float* palette = *reinterpret_cast<const float* const*>(g + kOffBonePalette);
    const uint32_t numBones = *reinterpret_cast<const uint32_t*>(g + kOffNumBones);
    const uint8_t* restBegin = *reinterpret_cast<const uint8_t* const*>(g + kOffRestPosBegin);
    const uint8_t* restEnd = *reinterpret_cast<const uint8_t* const*>(g + kOffRestPosEnd);
    if (!restBegin || restEnd <= restBegin) return false;
    const ptrdiff_t restBytes = restEnd - restBegin;
    if (restBytes <= 0 || (restBytes % 24) != 0) return false;
    const uint32_t numVerts = static_cast<uint32_t>(restBytes / 24);
    if (numVerts == 0 || numVerts > 500000u) return false;

    const auto* const* stBegin = *reinterpret_cast<const uint8_t* const* const*>(g + kOffStreamsBegin);
    const auto* const* stEnd = *reinterpret_cast<const uint8_t* const* const*>(g + kOffStreamsEnd);
    if (!stBegin || stEnd <= stBegin) return false;
    const size_t stCount = static_cast<size_t>(stEnd - stBegin);
    if (stCount > 32u) return false;
    const void* stream0Vb = nullptr;
    for (size_t i = 0; i < stCount; ++i) {
      const uint8_t* s = stBegin[i];
      if (!s) continue;
      if (*reinterpret_cast<const uint32_t*>(s + 0x0C) == 0u) {
        stream0Vb = *reinterpret_cast<const void* const*>(s + 0x04);
        break;
      }
    }
    if (!stream0Vb) return false;

    const uint8_t* rawWeights = *reinterpret_cast<const uint8_t* const*>(skin + kOffSkinWeights);
    if (!rawWeights || !palette) return false;

    out->vb = stream0Vb;
    out->hasMorph = (morph != nullptr);
    out->numBones = numBones;
    out->numVerts = numVerts;
    out->restPosNorm = reinterpret_cast<const float*>(restBegin);
    out->rawWeights = rawWeights;
    out->bonePalette = palette;
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

bool seh_copy_floats(float* dst, const float* src, size_t count) {
  __try {
    std::memcpy(dst, src, count * sizeof(float));
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

bool seh_pack_weights(const uint8_t* rawWeights, uint32_t numVerts, uint32_t paletteCount,
                      float* outWeights, uint8_t* outIndices) {
  __try {
    for (uint32_t v = 0; v < numVerts; ++v) {
      const uint8_t* row = rawWeights + static_cast<size_t>(v) * 32u;
      const auto* rw = reinterpret_cast<const float*>(row);
      const auto* ro = reinterpret_cast<const int32_t*>(row + 16);
      rbr_skinning::pack_vertex_skin4(rw, ro, paletteCount, outWeights + static_cast<size_t>(v) * 4u,
                                      outIndices + static_cast<size_t>(v) * 4u);
    }
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void __stdcall on_update_skinning(void* geom) {
  RawSkinRead rd = {};
  if (!seh_read_geom(geom, &rd)) return;

  const uint32_t palCount = rd.numBones + 1u;
  const bool supported = rbr_skinning::is_skinning_palette_supported(rd.numBones, rd.hasMorph, rd.numVerts);

  std::lock_guard<std::mutex> lock(g_mtx);
  if (palCount > g_maxBonesSeen) g_maxBonesSeen = palCount;

  SkinnedVbEntry& e = g_vbMap[rd.vb];
  if (!supported) {
    e.fallback = true;
    e.numVerts = rd.numVerts;
    e.numBones = rd.numBones;
    e.paletteCount = palCount;
    if (!g_warnedFallback) {
      g_warnedFallback = true;
      slog(L"skinning: auto-fallback for vb=%p (numBones=%u, hasMorph=%d, numVerts=%u)",
           rd.vb, rd.numBones, rd.hasMorph ? 1 : 0, rd.numVerts);
    }
    return;
  }

  if (!e.staticBuilt || e.numVerts != rd.numVerts || e.numBones != rd.numBones) {
    e.numVerts = rd.numVerts;
    e.numBones = rd.numBones;
    e.paletteCount = palCount;
    e.fallback = false;
    e.restPosNorm.resize(static_cast<size_t>(rd.numVerts) * 6u);
    e.blendWeights.resize(static_cast<size_t>(rd.numVerts) * 4u);
    e.blendIndices.resize(static_cast<size_t>(rd.numVerts) * 4u);
    if (!seh_copy_floats(e.restPosNorm.data(), rd.restPosNorm, e.restPosNorm.size()) ||
        !seh_pack_weights(rd.rawWeights, rd.numVerts, palCount, e.blendWeights.data(), e.blendIndices.data())) {
      e.fallback = true;
      e.staticBuilt = false;
      return;
    }
    e.restPoseHash = rbr_skinning::compute_rest_pose_skin_hash(
        e.restPosNorm.data(), e.blendWeights.data(), e.blendIndices.data(),
        rd.numVerts, palCount,
        [](const void* p, size_t n) -> uint64_t { return rbrrtx_xxh3(p, n); });
    e.staticBuilt = true;
  }

  e.bonePalette.resize(static_cast<size_t>(palCount) * 16u);
  if (!seh_copy_floats(e.bonePalette.data(), rd.bonePalette, e.bonePalette.size())) {
    e.fallback = true;
  }
}

}  // namespace

void rbrrtx_skinning_init() {
  if (g_hookInstalled || g_hookFailed) return;
  HMODULE hh = GetModuleHandleW(L"HedgeHog3D.dll");
  uint32_t rva = kRvaUpdateSkinningSse;
  const wchar_t* dllName = L"HedgeHog3D.dll";
  if (!hh) {
    hh = GetModuleHandleW(L"HedgeHog3D_NoSSE.dll");
    rva = kRvaUpdateSkinningNoSse;
    dllName = L"HedgeHog3D_NoSSE.dll";
  }
  if (!hh) {
    if (!g_loggedNotLoaded) {
      g_loggedNotLoaded = true;
      slog(L"skinning: HedgeHog3D.dll not loaded yet; will attach when loaded");
    }
    return;
  }

  uint8_t* entry = reinterpret_cast<uint8_t*>(hh) + rva;
  uint8_t now[sizeof(kUpdateSkinningPrologue)] = {};
  if (!seh_read_bytes(entry, now, sizeof(now)) || std::memcmp(now, kUpdateSkinningPrologue, sizeof(now)) != 0) {
    g_hookFailed = true;
    slog(L"skinning: prologue mismatch at %s+0x%X; GPU skinning hook disabled", dllName, rva);
    return;
  }

  uint8_t* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (!page) {
    g_hookFailed = true;
    slog(L"skinning: VirtualAlloc failed; GPU skinning hook disabled");
    return;
  }

  // [0..10]: trampoline = original 6 bytes + JMP (entry + 6)
  uint8_t* tramp = page;
  std::memcpy(tramp, kUpdateSkinningPrologue, kPatchLen);
  tramp[kPatchLen] = 0xE9;
  const int32_t toRest = static_cast<int32_t>(
      reinterpret_cast<intptr_t>(entry + kPatchLen) - reinterpret_cast<intptr_t>(tramp + kPatchLen + 5));
  std::memcpy(tramp + kPatchLen + 1, &toRest, 4);

  // [16..35]: wrapper stub (ESI = CGeomObjectDeformable* this):
  //   CALL tramp              ; E8 rel32  (original UpdateSkinning; preserves ESI)
  //   PUSH EAX; PUSH ECX; PUSH EDX ; 50 51 52
  //   PUSH ESI                ; 56
  //   CALL on_update_skinning ; E8 rel32  (__stdcall pops ESI)
  //   POP EDX; POP ECX; POP EAX    ; 5A 59 58
  //   RET                     ; C3
  uint8_t* wrap = page + 16;
  size_t off = 0;
  wrap[off++] = 0xE8;
  const int32_t toTramp = static_cast<int32_t>(
      reinterpret_cast<intptr_t>(tramp) - reinterpret_cast<intptr_t>(wrap + off + 4));
  std::memcpy(wrap + off, &toTramp, 4); off += 4;
  wrap[off++] = 0x50; // PUSH EAX
  wrap[off++] = 0x51; // PUSH ECX
  wrap[off++] = 0x52; // PUSH EDX
  wrap[off++] = 0x56; // PUSH ESI
  wrap[off++] = 0xE8;
  const int32_t toCb = static_cast<int32_t>(
      reinterpret_cast<intptr_t>(&on_update_skinning) - reinterpret_cast<intptr_t>(wrap + off + 4));
  std::memcpy(wrap + off, &toCb, 4); off += 4;
  wrap[off++] = 0x5A; // POP EDX
  wrap[off++] = 0x59; // POP ECX
  wrap[off++] = 0x58; // POP EAX
  wrap[off++] = 0xC3; // RET

  DWORD oldProt = 0;
  if (!VirtualProtect(entry, kPatchLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
    VirtualFree(page, 0, MEM_RELEASE);
    g_hookFailed = true;
    slog(L"skinning: VirtualProtect failed; GPU skinning hook disabled");
    return;
  }
  entry[0] = 0xE9;
  const int32_t toWrap = static_cast<int32_t>(
      reinterpret_cast<intptr_t>(wrap) - reinterpret_cast<intptr_t>(entry + 5));
  std::memcpy(entry + 1, &toWrap, 4);
  entry[5] = 0x90;
  VirtualProtect(entry, kPatchLen, oldProt, &oldProt);
  FlushInstructionCache(GetCurrentProcess(), entry, kPatchLen);
  FlushInstructionCache(GetCurrentProcess(), page, 64);

  g_hookTarget = entry;
  g_hookStub = page;
  g_hookInstalled = true;
  slog(L"skinning: installed UpdateSkinning shadow-capture hook at %s+0x%X", dllName, rva);
}

void rbrrtx_skinning_shutdown() {
  if (g_hookInstalled && g_hookTarget) {
    DWORD oldProt = 0;
    if (VirtualProtect(g_hookTarget, kPatchLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
      std::memcpy(g_hookTarget, kUpdateSkinningPrologue, kPatchLen);
      VirtualProtect(g_hookTarget, kPatchLen, oldProt, &oldProt);
      FlushInstructionCache(GetCurrentProcess(), g_hookTarget, kPatchLen);
    }
    g_hookInstalled = false;
    g_hookTarget = nullptr;
  }
  if (g_hookStub) {
    VirtualFree(g_hookStub, 0, MEM_RELEASE);
    g_hookStub = nullptr;
  }
  g_hookFailed = false;
  g_loggedNotLoaded = false;
  rbrrtx_skinning_reset();
}

void rbrrtx_skinning_forget_vb(const void* vb) {
  if (!vb) return;
  std::lock_guard<std::mutex> lock(g_mtx);
  g_vbMap.erase(vb);
}

void rbrrtx_skinning_reset() {
  std::lock_guard<std::mutex> lock(g_mtx);
  g_vbMap.clear();
  g_maxBonesSeen = 0;
  g_warnedFallback = false;
}

bool rbrrtx_skinning_lookup(const void* vb, RbrSkinnedVbSnapshot* out) {
  if (!vb || !out) return false;
  std::lock_guard<std::mutex> lock(g_mtx);
  auto it = g_vbMap.find(vb);
  if (it == g_vbMap.end()) return false;
  const SkinnedVbEntry& e = it->second;
  out->numVerts = e.numVerts;
  out->numBones = e.numBones;
  out->paletteCount = e.paletteCount;
  out->restPoseHash = e.restPoseHash;
  out->fallback = e.fallback || !e.staticBuilt || e.bonePalette.empty();
  out->restPosNorm = e.restPosNorm.empty() ? nullptr : e.restPosNorm.data();
  out->blendWeights = e.blendWeights.empty() ? nullptr : e.blendWeights.data();
  out->blendIndices = e.blendIndices.empty() ? nullptr : e.blendIndices.data();
  out->bonePalette = e.bonePalette.empty() ? nullptr : e.bonePalette.data();
  return true;
}

bool rbrrtx_skinning_hook_installed() { return g_hookInstalled; }
uint32_t rbrrtx_skinning_max_bones_seen() {
  std::lock_guard<std::mutex> lock(g_mtx);
  return g_maxBonesSeen;
}
uint32_t rbrrtx_skinning_cached_vb_count() {
  std::lock_guard<std::mutex> lock(g_mtx);
  return static_cast<uint32_t>(g_vbMap.size());
}
