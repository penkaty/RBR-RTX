// apiworld_logic.hpp - pure state-machine and math helpers for apiworld.cpp (unit-tested by test/apiworld_test.cpp).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rbr_apiworld {

// Stationary deadband for local-space transforms.
// Exact transforms (c8, worldSpace identity) compare tightly; world_from_c0 solved transforms apply a
// 5 mm translation / 0.002 rotation deadband so camera solver jitter never wakes static props.
inline bool transform_within_deadband(const float a[3][4], const float b[3][4], bool exact) {
  if (std::memcmp(a, b, sizeof(float) * 12) == 0) return true;
  const float posEpsSq = exact ? (1e-5f * 1e-5f) : (0.005f * 0.005f);
  const float rotEps = exact ? 1e-5f : 0.002f;
  const float dx = a[0][3] - b[0][3];
  const float dy = a[1][3] - b[1][3];
  const float dz = a[2][3] - b[2][3];
  if (dx * dx + dy * dy + dz * dz > posEpsSq) return false;
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      if (std::fabs(a[r][c] - b[r][c]) > rotEps) return false;
    }
  }
  return true;
}

// Convert D3D row-vector 4x4 world matrix (translation in row 3: w[12..14]) to Remix 3x4 (translation in col 3).
inline void d3d_world_to_remix(const float w[16], float out[3][4], const float nudge[3] = nullptr) {
  for (int r = 0; r < 3; ++r)
    for (int c = 0; c < 4; ++c)
      out[r][c] = w[c * 4 + r];
  if (nudge) {
    out[0][3] += nudge[0];
    out[1][3] += nudge[1];
    out[2][3] += nudge[2];
  }
}

// Transform a local-space bounding sphere by a Remix 3x4 transform matrix.
inline void transform_sphere(const float localC[3], float localR, const float m[3][4], float worldC[3], float& worldR) {
  for (int r = 0; r < 3; ++r)
    worldC[r] = m[r][0] * localC[0] + m[r][1] * localC[1] + m[r][2] * localC[2] + m[r][3];
  float maxScaleSq = 0.0f;
  for (int c = 0; c < 3; ++c) {
    const float s2 = m[0][c] * m[0][c] + m[1][c] * m[1][c] + m[2][c] * m[2][c];
    if (s2 > maxScaleSq) maxScaleSq = s2;
  }
  worldR = localR * std::sqrt(maxScaleSq > 0.0f ? maxScaleSq : 1.0f);
}

// Extract camera world position, forward vector, and vertical FOV (degrees) from D3D row-vector View & Proj matrices.
inline bool extract_camera_pose(const float V[16], const float P[16], float pos[3], float fwd[3], float& fovYDeg) {
  // V is orthonormal rotation in upper 3x3 (columns = right, up, forward) and translation t = -R^T * pos in row 3.
  const float rx = V[0], ry = V[4], rz = V[8];
  const float ux = V[1], uy = V[5], uz = V[9];
  const float fx = V[2], fy = V[6], fz = V[10];
  const float tx = V[12], ty = V[13], tz = V[14];
  const float fLen = std::sqrt(fx * fx + fy * fy + fz * fz);
  if (!(fLen > 1e-5f) || !(std::fabs(P[5]) > 1e-4f)) return false;
  fwd[0] = fx / fLen; fwd[1] = fy / fLen; fwd[2] = fz / fLen;
  pos[0] = -(rx * tx + ux * ty + fx * tz);
  pos[1] = -(ry * tx + uy * ty + fy * tz);
  pos[2] = -(rz * tx + uz * ty + fz * tz);
  fovYDeg = 2.0f * std::atan(1.0f / std::fabs(P[5])) * 57.2957795f;
  return std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]) && std::isfinite(fovYDeg);
}

// Detect camera cuts (Chase <-> Cockpit, Director's Cut jump, replay rewind, pause/Alt-Tab resume, stage load).
inline bool detect_camera_cut(const float prevV[16], const float prevP[16],
                              const float curV[16], const float curP[16],
                              bool hasPrev, double dtSec, bool forceCut) {
  if (forceCut || !hasPrev) return true;
  if (dtSec > 0.5) return true;
  float pPos[3], pFwd[3], pFov = 0.0f;
  float cPos[3], cFwd[3], cFov = 0.0f;
  if (!extract_camera_pose(prevV, prevP, pPos, pFwd, pFov) ||
      !extract_camera_pose(curV, curP, cPos, cFwd, cFov)) {
    return true;
  }
  const float dx = cPos[0] - pPos[0], dy = cPos[1] - pPos[1], dz = cPos[2] - pPos[2];
  if (dx * dx + dy * dy + dz * dz > 15.0f * 15.0f) return true;
  const float dot = pFwd[0] * cFwd[0] + pFwd[1] * cFwd[1] + pFwd[2] * cFwd[2];
  if (dot < 0.25f) return true;
  if (std::fabs(cFov - pFov) > 8.0f) return true;
  return false;
}

// Hybrid VB::Lock write-watch classification:
// - Car-class buffers (CGeomObjectDeformable crash panels) ALWAYS refresh in place via MeshInfoRefreshGeometryEXT.
// - Non-car buffers: <= 2 writes in a 120-frame sliding window refresh in place; > 2 writes auto-demote to D3D9 FF.
enum class BufWriteAction { Refresh, Demote };

inline BufWriteAction classify_buffer_write(unsigned frame, bool isCarClass,
                                            unsigned& windowStartFrame, unsigned& writesInWindow) {
  if (writesInWindow == 0 || frame < windowStartFrame || (frame - windowStartFrame) > 120u) {
    windowStartFrame = frame;
    writesInWindow = 1;
  } else {
    ++writesInWindow;
  }
  if (!isCarClass && writesInWindow > 2u) {
    return BufWriteAction::Demote;
  }
  return BufWriteAction::Refresh;
}

// Deterministic placement slot matching for a multi-placement MeshRecord.
// Picks an unclaimed visible slot within maxVisibleDistSq (preventing off-screen static props from being
// stolen and teleported across the stage); otherwise reuses the closest unclaimed hidden slot, or returns -1.
struct PlacementSlotView {
  unsigned claimedFrame = 0;
  bool visible = false;
  float pos[3] = {};
};

inline int pick_placement_slot(const PlacementSlotView* slots, size_t count, unsigned curFrame,
                               const float worldPos[3], float maxVisibleDistSq = 1e30f) {
  int bestVis = -1, bestHid = -1;
  float bestVisD2 = maxVisibleDistSq, bestHidD2 = 1e30f;
  for (size_t i = 0; i < count; ++i) {
    if (slots[i].claimedFrame == curFrame) continue;
    const float dx = slots[i].pos[0] - worldPos[0];
    const float dy = slots[i].pos[1] - worldPos[1];
    const float dz = slots[i].pos[2] - worldPos[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    if (slots[i].visible) {
      if (d2 <= bestVisD2) { bestVisD2 = d2; bestVis = static_cast<int>(i); }
    } else {
      if (d2 < bestHidD2) { bestHidD2 = d2; bestHid = static_cast<int>(i); }
    }
  }
  if (bestVis >= 0) return bestVis;
  return bestHid;
}

// Deterministic canonical geometry content hash (independent of D3D9 pointers or session order).
// HashFn signature: uint64_t(const void* data, size_t size).
template <class HashFn>
inline uint64_t compute_mesh_content_hash(const float* positions, const float* texcoords, size_t vertCount,
                                          size_t vertStrideBytes, const uint32_t* indices, size_t indexCount,
                                          uint64_t baseTexHash, uint32_t matState, bool smooth, HashFn hashFn) {
  struct Header {
    uint64_t tag;
    uint64_t baseTexHash;
    uint64_t vertCount;
    uint64_t indexCount;
    uint32_t matState;
    uint32_t smooth;
    uint64_t posHash;
    uint64_t uvHash;
    uint64_t idxHash;
  } hdr = {};
  hdr.tag = 0x5242524D45534831ull;  // "RBRMESH1"
  hdr.baseTexHash = baseTexHash;
  hdr.vertCount = vertCount;
  hdr.indexCount = indexCount;
  hdr.matState = matState;
  hdr.smooth = smooth ? 1u : 0u;
  if (vertCount > 0 && positions && texcoords) {
    // Pack canonical quantized positions + UVs (canonicalizing -0.0f to +0.0f) so identical meshes match identically.
    std::vector<float> posBuf(vertCount * 3);
    std::vector<float> uvBuf(vertCount * 2);
    const auto* pBase = reinterpret_cast<const uint8_t*>(positions);
    const auto* uBase = reinterpret_cast<const uint8_t*>(texcoords);
    for (size_t i = 0; i < vertCount; ++i) {
      const auto* p = reinterpret_cast<const float*>(pBase + i * vertStrideBytes);
      const auto* u = reinterpret_cast<const float*>(uBase + i * vertStrideBytes);
      for (int k = 0; k < 3; ++k) posBuf[i * 3 + k] = (p[k] == 0.0f) ? 0.0f : p[k];
      for (int k = 0; k < 2; ++k) uvBuf[i * 2 + k] = (u[k] == 0.0f) ? 0.0f : u[k];
    }
    hdr.posHash = hashFn(posBuf.data(), posBuf.size() * sizeof(float));
    hdr.uvHash = hashFn(uvBuf.data(), uvBuf.size() * sizeof(float));
  }
  if (indexCount > 0 && indices) {
    hdr.idxHash = hashFn(indices, indexCount * sizeof(uint32_t));
  }
  uint64_t h = hashFn(&hdr, sizeof(hdr));
  return h ? h : 1ull;
}

// Surface-class priority for native OpenPBR materials:
//   1. Explicit car / water shader hint (shaderHint != 0 and != prop/foliage)
//   2. Live physics ground class from surfmap.cpp (physHint != 0)
//   3. Catalog hash table from surface-classes.txt (catHint != 0)
//   4. Shader / world-class fallback (shaderHint or classFallback)
// Returns outSrc: 0=default, 1=shader/class, 2=physics, 3=catalog.
inline uint8_t resolve_surface_hint_priority(uint8_t shaderHint, uint8_t physHint, uint8_t catHint,
                                             uint8_t classFallback, bool isExplicitShader, uint8_t* outSrc = nullptr) {
  if (isExplicitShader && shaderHint != 0) {
    if (outSrc) *outSrc = 1;
    return shaderHint;
  }
  if (physHint != 0) {
    if (outSrc) *outSrc = 2;
    return physHint;
  }
  if (catHint != 0) {
    if (outSrc) *outSrc = 3;
    return catHint;
  }
  if (shaderHint != 0) {
    if (outSrc) *outSrc = 1;
    return shaderHint;
  }
  if (outSrc) *outSrc = classFallback ? 1 : 0;
  return classFallback;
}

// Content-hash change-gating for watched dynamic VBs (drivers, spectators, animated props).
// Compares the mesh slice [meshOff, meshOff + meshSize) inside a locked region [lockOff, lockOff + lockSize)
// against its last submitted hash. Returns false when bytes are provably identical so UpdateMeshFromBuffers
// can be skipped; returns true on first hash, byte change, or partial/unreadable lock (invalidating lastHash).
template <class HashFn>
inline bool check_vb_slice_changed(const void* lockPtr, uint64_t lockOff, uint64_t lockSize,
                                   uint64_t meshOff, uint64_t meshSize,
                                   bool& hasHash, uint64_t& lastHash, HashFn hashFn) {
  if (!lockPtr || meshSize == 0 || lockSize == 0) {
    hasHash = false;
    return true;
  }
  const uint64_t lockHi = lockOff + lockSize;
  const uint64_t meshHi = meshOff + meshSize;
  if (meshOff < lockOff || meshHi > lockHi) {
    hasHash = false;
    return true;
  }
  const auto* bytes = static_cast<const uint8_t*>(lockPtr) + static_cast<size_t>(meshOff - lockOff);
  const uint64_t h = hashFn(bytes, static_cast<size_t>(meshSize));
  if (hasHash && lastHash == h) return false;
  lastHash = h;
  hasHash = true;
  return true;
}

// Distance fade + hysteresis for GPU foliage sway chunks.
// swayRadius <= 0: unlimited (returns 1.0, active=true).
// swayRadius > 0: skips unbounded fallback chunks (chunkR > 500 m), activates below 0.95*R, stays active below R,
// and applies a smoothstep fade from 1.0 -> 0.0 across [0.80*R, R].
inline float eval_foliage_wind_fade(const float chunkC[3], float chunkR, const float refPos[3],
                                    float swayRadius, bool wasActive, bool* outActive) {
  if (swayRadius <= 0.0f) {
    if (outActive) *outActive = true;
    return 1.0f;
  }
  if (chunkR > 500.0f) {
    if (outActive) *outActive = false;
    return 0.0f;
  }
  const float dx = chunkC[0] - refPos[0];
  const float dy = chunkC[1] - refPos[1];
  const float dz = chunkC[2] - refPos[2];
  const float dist = (std::max)(0.0f, std::sqrt(dx * dx + dy * dy + dz * dz) - (std::max)(0.0f, chunkR));
  const float activateDist = swayRadius * 0.95f;
  const float fadeStart = swayRadius * 0.80f;
  const bool active = wasActive ? (dist < swayRadius) : (dist < activateDist);
  if (outActive) *outActive = active;
  if (!active) return 0.0f;
  if (dist <= fadeStart) return 1.0f;
  const float t = std::clamp((swayRadius - dist) / (swayRadius - fadeStart), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

struct FoliageWindResolved {
  float dir[3] = { 0.0f, 0.0f, 0.0f };
  float strength = 0.0f;
  float speed = 1.0f;
  bool numosCoupled = false;
};

inline bool is_bad_weather_sky(int skyType) {
  // LightRain=3, HeavyRain=4, LightSnow=6, HeavySnow=7.
  return skyType == 3 || skyType == 4 || skyType == 6 || skyType == 7;
}

// Hybrid weather wind coupling:
// - Good weather / fog or !weatherCoupling: strictly 1:1 RBR direction & strength * userStrengthScale.
// - Rain / snow + weatherCoupling: direction from NUMOS cloudWindDirection (deg), speed scale clamp(speed / 0.02, 1.15, 2.25).
//   RBR folds part of the sway amplitude into |c36.xyz| (typically 0.50), so base strength uses |rbrDir| * |rbrStrength|
//   (floored at 0.06) before applying speedScale so switching to a unit NUMOS direction never doubles amplitude.
inline FoliageWindResolved resolve_foliage_wind_params(const float rbrDir[3], float rbrStrength,
                                                       int skyType, bool weatherCoupling,
                                                       float numosWindDirDeg, float numosWindSpeed,
                                                       float userStrengthScale) {
  FoliageWindResolved out = {};
  const float userScale = (std::max)(0.0f, userStrengthScale);
  if (weatherCoupling && is_bad_weather_sky(skyType)) {
    const float rad = numosWindDirDeg * 0.0174532925f;
    out.dir[0] = std::cos(rad);
    out.dir[1] = 0.0f;
    out.dir[2] = std::sin(rad);
    const float rbrDirLen = std::sqrt(rbrDir[0] * rbrDir[0] + rbrDir[1] * rbrDir[1] + rbrDir[2] * rbrDir[2]);
    const float speedScale = std::clamp(numosWindSpeed / 0.02f, 1.15f, 2.25f);
    const float baseStrength = (std::max)(rbrDirLen * std::fabs(rbrStrength), 0.06f);
    out.strength = baseStrength * speedScale * userScale;
    out.speed = speedScale;
    out.numosCoupled = true;
  } else {
    out.dir[0] = rbrDir[0];
    out.dir[1] = rbrDir[1];
    out.dir[2] = rbrDir[2];
    out.strength = rbrStrength * userScale;
    out.speed = 1.0f;
    out.numosCoupled = false;
  }
  return out;
}

inline uint64_t wind_splitmix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

inline float wind_hash_unit(uint64_t h) {
  return static_cast<float>((h >> 40) & 0xFFFFFFu) * (1.0f / 16777215.0f);
}

// Per-chunk modulation for flag enthusiasm, mild flag rain coupling (~50% of NUMOS boost),
// and deterministic per-chunk speed/amplitude/phase variation.
inline void apply_chunk_wind_modulation(bool isFlag, bool numosCoupled, float numosSpeedScale,
                                        float flagEnthusiasm, bool perChunkVariation, uint64_t chunkHash,
                                        float& ioStrength, float& ioSpeed, float& ioPhaseOffset) {
  if (isFlag) {
    if (numosCoupled && numosSpeedScale > 1.0f) {
      const float flagRainScale = 1.0f + 0.5f * (numosSpeedScale - 1.0f);
      ioStrength *= (flagRainScale / numosSpeedScale);
      ioSpeed = flagRainScale;
    }
    const float enth = std::clamp(flagEnthusiasm, 0.0f, 2.0f);
    ioStrength *= enth;
    ioSpeed *= (0.65f + 0.35f * enth);
  }
  if (perChunkVariation) {
    const uint64_t h0 = wind_splitmix64(chunkHash ^ 0x57494E4430303031ull);
    const uint64_t h1 = wind_splitmix64(h0);
    const uint64_t h2 = wind_splitmix64(h1);
    const float u0 = wind_hash_unit(h0);
    const float u1 = wind_hash_unit(h1);
    const float u2 = wind_hash_unit(h2);
    if (isFlag) {
      ioSpeed *= (0.60f + u0 * 0.75f);     // [0.60, 1.35]
      ioStrength *= (0.70f + u1 * 0.55f);  // [0.70, 1.25]
      ioPhaseOffset += u2 * 6.2831853f;
    } else {
      ioSpeed *= (0.85f + u0 * 0.30f);     // [0.85, 1.15]
      ioStrength *= (0.85f + u1 * 0.30f);  // [0.85, 1.15]
    }
  }
}

}  // namespace rbr_apiworld
