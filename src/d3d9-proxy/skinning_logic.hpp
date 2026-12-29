// skinning_logic.hpp - Pure, unit-testable logic for GPU skeletal skinning (v0.5 Track 3).
// Kept free of Windows/D3D9/Remix globals so apiworld_test.cpp can exercise it directly.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rbr_skinning {

constexpr uint32_t kMaxPaletteBones = 256u;
constexpr int32_t kUnusedBoneByteOffset = -0x40;

// Returns true when a CGeomObjectDeformable skinning capture can use Remix's GPU skinning path.
// Palette includes slot 0 (Identity) + numBones bone matrices, so paletteCount = numBones + 1 <= 256.
inline bool is_skinning_palette_supported(uint32_t numBones, bool hasMorphModifier, uint32_t numVerts) {
  if (hasMorphModifier || numVerts == 0 || numBones == 0) return false;
  if (numBones + 1u > kMaxPaletteBones) return false;
  return true;
}

// Truncate an arbitrary list of (weight, boneIndex) pairs to the top-4 weights and renormalize to sum == 1.0f.
// Returns true if >4 active positive influences were truncated.
inline bool truncate_top4_and_renormalize(const float* inWeights, const uint32_t* inIndices, size_t count,
                                          uint32_t paletteCount, float outWeights[4], uint8_t outIndices[4]) {
  outWeights[0] = 1.0f; outWeights[1] = 0.0f; outWeights[2] = 0.0f; outWeights[3] = 0.0f;
  outIndices[0] = 0u;   outIndices[1] = 0u;   outIndices[2] = 0u;   outIndices[3] = 0u;
  if (!inWeights || !inIndices || count == 0 || paletteCount == 0) return false;

  float topW[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
  uint8_t topI[4] = { 0u, 0u, 0u, 0u };
  size_t active = 0;

  for (size_t i = 0; i < count; ++i) {
    const float w = inWeights[i];
    if (!(w > 0.0f) || !std::isfinite(w)) continue;
    const uint32_t idx = (inIndices[i] < paletteCount && inIndices[i] < kMaxPaletteBones) ? inIndices[i] : 0u;
    ++active;
    // Insertion into descending top-4 slots.
    if (w > topW[3]) {
      int pos = 3;
      while (pos > 0 && w > topW[pos - 1]) {
        topW[pos] = topW[pos - 1];
        topI[pos] = topI[pos - 1];
        --pos;
      }
      topW[pos] = w;
      topI[pos] = static_cast<uint8_t>(idx);
    }
  }

  const float sum = topW[0] + topW[1] + topW[2] + topW[3];
  if (sum > 1e-6f) {
    const float inv = 1.0f / sum;
    outWeights[0] = topW[0] * inv;
    outWeights[1] = topW[1] * inv;
    outWeights[2] = topW[2] * inv;
    // Force exact unit sum to match Remix's implicit last weight (1 - sum(others)).
    outWeights[3] = (std::max)(0.0f, 1.0f - (outWeights[0] + outWeights[1] + outWeights[2]));
    outIndices[0] = topI[0];
    outIndices[1] = topI[1];
    outIndices[2] = topI[2];
    outIndices[3] = topI[3];
  }
  return active > 4;
}

// Convert one RBR HedgeHog3D VertexSkin4 (4 weights + 4 byte offsets relative to bonePalette+0x40, -0x40 sentinel)
// into normalized GPU blend weights (sum == 1.0) and 0-based palette indices into bonePalette[0..numBones].
// Matches HH3D_SkinVerticesCPU (0x1007f4c0) exact early-out semantics on slots 1..3.
inline void pack_vertex_skin4(const float rawWeights[4], const int32_t rawByteOffsets[4], uint32_t paletteCount,
                              float outWeights[4], uint8_t outIndices[4]) {
  float w[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
  uint32_t idx[4] = { 0u, 0u, 0u, 0u };
  size_t n = 0;

  auto decode_idx = [&](int32_t byteOff) -> uint32_t {
    if (byteOff == kUnusedBoneByteOffset) return 0u;
    if ((byteOff & 0x3F) != 0) return 0u;
    const int32_t palIdx = (byteOff >> 6) + 1;
    if (palIdx < 0 || static_cast<uint32_t>(palIdx) >= paletteCount) return 0u;
    return static_cast<uint32_t>(palIdx);
  };

  // Slot 0 is always evaluated by HH3D_SkinVerticesCPU (even if byteOff == -0x40 -> Identity slot 0).
  w[0] = (std::isfinite(rawWeights[0]) && rawWeights[0] > 0.0f) ? rawWeights[0] : 0.0f;
  idx[0] = decode_idx(rawByteOffsets[0]);
  n = 1;

  // Slots 1..3 early-out on the first -0x40 sentinel.
  for (int k = 1; k < 4; ++k) {
    if (rawByteOffsets[k] == kUnusedBoneByteOffset) break;
    w[n] = (std::isfinite(rawWeights[k]) && rawWeights[k] > 0.0f) ? rawWeights[k] : 0.0f;
    idx[n] = decode_idx(rawByteOffsets[k]);
    ++n;
  }

  float sum = 0.0f;
  for (size_t i = 0; i < n; ++i) sum += w[i];

  outWeights[0] = outWeights[1] = outWeights[2] = outWeights[3] = 0.0f;
  outIndices[0] = outIndices[1] = outIndices[2] = outIndices[3] = 0u;

  if (sum > 1e-6f) {
    const float inv = 1.0f / sum;
    float acc = 0.0f;
    for (size_t i = 0; i < n; ++i) {
      outIndices[i] = static_cast<uint8_t>(idx[i] < kMaxPaletteBones ? idx[i] : 0u);
      if (i + 1 == n) {
        outWeights[i] = (std::max)(0.0f, 1.0f - acc);
      } else {
        outWeights[i] = w[i] * inv;
        acc += outWeights[i];
      }
    }
  } else {
    outWeights[0] = 1.0f;
    outIndices[0] = static_cast<uint8_t>(idx[0] < kMaxPaletteBones ? idx[0] : 0u);
  }
}

// Deterministic hash over rest-pose POS+NORMAL and packed skinning weights/indices.
// Independent of current animation pose or bone matrices so AssetKeyEXT stays identical across frames.
template <typename HashFn>
inline uint64_t compute_rest_pose_skin_hash(const float* restPosNorm, const float* blendWeights,
                                            const uint8_t* blendIndices, uint32_t numVerts,
                                            uint32_t paletteCount, HashFn&& hashFn) {
  if (!restPosNorm || !blendWeights || !blendIndices || numVerts == 0) return 0ull;
  uint64_t h = 0x524252534B494E31ull; // "RBRSKIN1"
  const uint64_t hp = hashFn(restPosNorm, static_cast<size_t>(numVerts) * sizeof(float) * 6u);
  const uint64_t hw = hashFn(blendWeights, static_cast<size_t>(numVerts) * sizeof(float) * 4u);
  const uint64_t hi = hashFn(blendIndices, static_cast<size_t>(numVerts) * 4u);
  h ^= hp + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
  h ^= hw + 0xBF58476D1CE4E5B9ull + (h << 6) + (h >> 2);
  h ^= hi + 0x94D049BB133111EBull + (h << 6) + (h >> 2);
  h ^= (static_cast<uint64_t>(numVerts) << 32) | static_cast<uint64_t>(paletteCount);
  return h ? h : 1ull;
}

}  // namespace rbr_skinning
