// rbrhud.cpp - unified live D3D9 sniffer & config bridge for RBRHUD 0.5.0.23 (v0.5).
// Replaces legacy rbrhud.cpp + deleted hudglow.cpp (zero FNV RS 149 hacks, zero USD mod writes).
//
// RBRHUD's CShaderConstantManager::UploadPerFrame (0x107BC8C0) calls normal IDirect3DDevice9 vtable methods:
//   - VS b1..b5 (using_internal_cam, fog_enabled, particle_lighting, particle_headlights, particle_cull)
//   - PS b1..b9 (emissive_elements, headlights, fence_lighting, particle_lighting, particle_cull, ..., car_fog_disabled, has_normal0, has_normal1)
//   - PS c6..c25 (headlights c6..c11, track settings c12, dirt c13, taillights c18..c24, cam pos c25)
//   - PS c32..c39 (sun_to_light, material params, stage map params, ps_wet c36..c39)
//   - VS c240.x (1.0 - vcol_strength)
//   - Samplers: s4/s5 (stage _normal.dds), s8 (HeadlightPattern), s10 (car env cube), s11 (WetEnvMap),
//               s13 (car MaterialMap), s14 (car NormalMap), s15 (car EmissiveMask)
//   - F4 windscreen (CarGlassInternal.pso): PS b0 (regionsOnly), c0.z (-threshold), c0.w (opacity)
//   - Gauge RTs: updated inside EndScene (0x104D1F80 / 0x104D55D0) with SetDepthStencilSurface(NULL) + StretchRect mips;
//     we bump a per-texture generation counter whenever SetRenderTarget(0, surf) targets a D3DUSAGE_RENDERTARGET texture
//     so apiworld.cpp refreshes it in command-stream order via ImportD3D9TextureVNext.
#define CINTERFACE
#include "common.hpp"
#include <d3d9.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#define hlog(...) rbrrtx_log_to(L"rbrrtx_comp.log", __VA_ARGS__)

namespace {

struct IniSettings {
  float opacity = 1.0f, threshold = 1.0f;
  bool regionsOnly = true;
  bool found = false;
  bool warnedRevZ = false, warnedPreset = false, warnedCull = false;
  bool activeRevZ = false;
  std::wstring activePreset;
};

IniSettings g_iniSet;
std::wstring g_ini;
FILETIME g_iniTime = {};
ULONGLONG g_nextCheck = 0;
bool g_hudPresent = false;
bool g_inEndScene = false;
bool g_inFrameSeen = false;

// Live PS/VS register shadow
bool g_psB[16] = {};
bool g_vsB[8] = {};
float g_psC[40][4] = {};
float g_vsC240[4] = {};
bool g_havePsC[40] = {};
bool g_havePsB[16] = {};
bool g_haveVsB[8] = {};
bool g_haveVsC240 = false;

// Live shader binding flags
bool g_curWet = false;
bool g_curPbr = false;
bool g_curEmMask = false;
bool g_curGlassInternal = false;
bool g_sawWetThisFrame = false;

// Live sampler bindings
void* g_tex[16] = {};

// Live F4 windscreen shadow (from CarGlassInternal.pso b0 / c0.z / c0.w)
bool g_liveGlassValid = false;
bool g_liveGlassRegions = true;
float g_liveGlassThresh = 0.85f;
float g_liveGlassOpacity = 1.0f;

// Render-target gauge texture generation tracking (populated when SetRenderTarget(0, surf) runs)
struct RtGen {
  unsigned dirtyGen = 0;
  unsigned importedGen = 0;
};
std::unordered_map<const void*, RtGen> g_rtGen;
std::unordered_map<const void*, void*> g_surfToTex;   // non-owning cache; cleared on reset / device lost
std::unordered_map<const void*, bool> g_isRtTex;      // cached D3DUSAGE_RENDERTARGET check

unsigned g_endSceneRtBumps = 0;

float ini_f(const wchar_t* sec, const wchar_t* key, float dflt) {
  wchar_t v[64] = {};
  GetPrivateProfileStringW(sec, key, L"", v, 64, g_ini.c_str());
  return v[0] ? static_cast<float>(_wtof(v)) : dflt;
}

std::wstring ini_s(const wchar_t* sec, const wchar_t* key, const wchar_t* dflt) {
  wchar_t v[64] = {};
  GetPrivateProfileStringW(sec, key, dflt, v, 64, g_ini.c_str());
  return v;
}

void poll_ini(bool force = false) {
  const ULONGLONG now = GetTickCount64();
  if (!force && now < g_nextCheck) return;
  g_nextCheck = now + 2000;
  if (g_ini.empty()) {
    HMODULE m = GetModuleHandleW(L"RBRHUD.dll");
    g_hudPresent = m != nullptr;
    if (!m) return;
    wchar_t p[MAX_PATH * 2] = {};
    GetModuleFileNameW(m, p, MAX_PATH * 2);
    if (wchar_t* s = wcsrchr(p, L'\\')) s[1] = 0;
    g_ini = std::wstring(p) + L"RBRHUD\\rbrhud.ini";
  }
  WIN32_FILE_ATTRIBUTE_DATA fa = {};
  if (!GetFileAttributesExW(g_ini.c_str(), GetFileExInfoStandard, &fa)) { g_iniSet.found = false; return; }
  if (!force && g_iniSet.found && CompareFileTime(&fa.ftLastWriteTime, &g_iniTime) == 0) return;
  g_iniTime = fa.ftLastWriteTime;

  IniSettings s = g_iniSet;
  s.found = true;
  s.opacity = std::clamp(ini_f(L"windscreen", L"opacity", 1.0f), 0.0f, 1.0f);
  s.threshold = std::clamp(ini_f(L"windscreen", L"transparencythreshold", 0.85f), 0.0f, 1.0f);
  s.regionsOnly = ini_f(L"windscreen", L"transparentregionsonly", 1.0f) != 0.0f;

  if (!g_iniSet.found || s.opacity != g_iniSet.opacity || s.threshold != g_iniSet.threshold || s.regionsOnly != g_iniSet.regionsOnly) {
    hlog(L"rbrhud: windscreen opacity %.2f, %s (threshold %.2f) from %s", s.opacity,
         s.regionsOnly ? L"only below threshold" : L"everywhere", s.threshold, g_ini.c_str());
  }

  const int revZ = static_cast<int>(ini_f(L"rendering", L"reversez", 0.0f));
  s.activeRevZ = (revZ != 0);
  if (s.activeRevZ && !s.warnedRevZ) {
    s.warnedRevZ = true;
    hlog(L"rbrhud: WARNING reversez=%d in %s! Remix lacks FP stencil depth and falls back to D24X8 while still flipping projection. Set reversez=0.", revZ, g_ini.c_str());
  }
  const std::wstring preset = ini_s(L"postfx", L"preset", L"off");
  s.activePreset = (_wcsicmp(preset.c_str(), L"off") != 0) ? preset : L"";
  if (!s.activePreset.empty() && !s.warnedPreset) {
    s.warnedPreset = true;
    hlog(L"rbrhud: WARNING [postfx] preset=%s in %s! PostFX conflicts with Remix path tracing; set preset=off.", preset.c_str(), g_ini.c_str());
  }
  const int pcull = static_cast<int>(ini_f(L"rendering", L"particleculling", 0.0f));
  if (pcull != 0 && !s.warnedCull) {
    s.warnedCull = true;
    hlog(L"rbrhud: note: particleculling=%d in %s (set particleculling=0 under Remix).", pcull, g_ini.c_str());
  }
  g_iniSet = s;
}

bool check_is_rt_texture(IDirect3DBaseTexture9* base) {
  if (!base) return false;
  auto it = g_isRtTex.find(base);
  if (it != g_isRtTex.end()) return it->second;
  bool isRt = false;
  __try {
    if (base->lpVtbl && base->lpVtbl->GetType(base) == D3DRTYPE_TEXTURE) {
      D3DSURFACE_DESC d = {};
      IDirect3DTexture9* tex = reinterpret_cast<IDirect3DTexture9*>(base);
      if (SUCCEEDED(tex->lpVtbl->GetLevelDesc(tex, 0, &d))) {
        isRt = (d.Usage & D3DUSAGE_RENDERTARGET) != 0;
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    isRt = false;
  }
  if (g_isRtTex.size() < 4096) g_isRtTex[base] = isRt;
  return isRt;
}

}  // namespace

// ---- Observer entry points called by comp.cpp's D3D9 vtable hooks ----

void rbrrtx_rbrhud_on_ps_const_b(unsigned start, const int* data, unsigned count) {
  if (!data) return;
  if (g_curGlassInternal && start == 0 && count >= 1) {
    g_liveGlassRegions = data[0] != 0;
    g_liveGlassValid = true;
  }
  for (unsigned i = 0; i < count; ++i) {
    const unsigned reg = start + i;
    if (reg < 16) { g_psB[reg] = data[i] != 0; g_havePsB[reg] = true; }
  }
}

void rbrrtx_rbrhud_on_vs_const_b(unsigned start, const int* data, unsigned count) {
  if (!data) return;
  for (unsigned i = 0; i < count; ++i) {
    const unsigned reg = start + i;
    if (reg < 8) { g_vsB[reg] = data[i] != 0; g_haveVsB[reg] = true; }
  }
}

void rbrrtx_rbrhud_on_ps_const_f(unsigned start, const float* data, unsigned count) {
  if (!data) return;
  if (g_curGlassInternal && start == 0 && count >= 1) {
    // CarGlassInternal.pso: c0.z = -threshold, c0.w = opacity
    g_liveGlassThresh = std::clamp(-data[2], 0.0f, 1.0f);
    g_liveGlassOpacity = std::clamp(data[3], 0.0f, 1.0f);
    g_liveGlassValid = true;
  }
  for (unsigned i = 0; i < count; ++i) {
    const unsigned reg = start + i;
    if (reg < 40) {
      std::memcpy(g_psC[reg], data + i * 4, 16);
      g_havePsC[reg] = true;
    }
  }
}

void rbrrtx_rbrhud_on_vs_const_f(unsigned start, const float* data, unsigned count) {
  if (!data) return;
  if (start <= 240 && start + count > 240) {
    std::memcpy(g_vsC240, data + (240 - start) * 4, 16);
    g_haveVsC240 = true;
  }
}

void rbrrtx_rbrhud_on_texture(unsigned stage, void* baseTex) {
  if (stage < 16) g_tex[stage] = baseTex;
}

void rbrrtx_rbrhud_on_set_rt(unsigned index, void* surface) {
  if (index != 0 || !surface) return;
  IDirect3DSurface9* surf = static_cast<IDirect3DSurface9*>(surface);
  void* tex = nullptr;
  auto it = g_surfToTex.find(surf);
  if (it != g_surfToTex.end()) {
    tex = it->second;
  } else {
    __try {
      IDirect3DTexture9* container = nullptr;
      if (surf->lpVtbl && SUCCEEDED(surf->lpVtbl->GetContainer(surf, IID_IDirect3DTexture9, reinterpret_cast<void**>(&container))) && container) {
        tex = container;
        container->lpVtbl->Release(container);
      }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      tex = nullptr;
    }
    if (g_surfToTex.size() < 2048) g_surfToTex[surf] = tex;
  }
  if (!tex) return;
  // Track every RT texture written (especially RBRHUD EndScene gauge RTs).
  RtGen& rg = g_rtGen[tex];
  if (rg.dirtyGen == 0) rg.dirtyGen = 1;
  else ++rg.dirtyGen;
  if (g_inEndScene) ++g_endSceneRtBumps;
}

void rbrrtx_rbrhud_on_end_scene_enter() { g_inEndScene = true; }
void rbrrtx_rbrhud_on_end_scene_leave() { g_inEndScene = false; }

// ---- Public API declared in common.hpp ----

void rbrrtx_rbrhud_init(void*) {
  g_hudPresent = GetModuleHandleW(L"RBRHUD.dll") != nullptr;
  poll_ini(true);
  hlog(L"rbrhud: %s (v0.5 live register/RT observer)", g_hudPresent ? L"RBRHUD.dll detected" : L"not loaded");
}

void rbrrtx_rbrhud_end_scene(void*) {
  // Called at EndScene hook entry/exit; RT bumps already happen inside on_set_rt during EndScene.
  static unsigned lastLog = 0;
  if (g_endSceneRtBumps && g_endSceneRtBumps != lastLog && (g_endSceneRtBumps <= 4 || g_endSceneRtBumps % 600 == 0)) {
    lastLog = g_endSceneRtBumps;
    hlog(L"rbrhud: EndScene gauge RT updates observed: %u (%zu tracked textures)", g_endSceneRtBumps, g_rtGen.size());
  }
}

void rbrrtx_rbrhud_ps_bind(void*, bool isWet, bool isPbr, bool isEmMask, bool isGlassInternal) {
  static bool s_loggedPbr = false, s_loggedEm = false, s_loggedWet = false;
  if (isPbr && !s_loggedPbr) { s_loggedPbr = true; hlog(L"rbrhud: car PBR shader bound (s13=%p s14=%p)", g_tex[13], g_tex[14]); }
  if (isEmMask && !s_loggedEm) { s_loggedEm = true; hlog(L"rbrhud: car emissive-mask shader bound (s15=%p b1=%d)", g_tex[15], (g_havePsB[1] && g_psB[1]) ? 1 : 0); }
  if (isWet && !s_loggedWet) { s_loggedWet = true; hlog(L"rbrhud: wet world shader bound (c36.x=%.2f s11=%p)", g_havePsC[36] ? g_psC[36][0] : -1.0f, g_tex[11]); }
  g_curWet = isWet;
  g_curPbr = isPbr;
  g_curEmMask = isEmMask;
  g_curGlassInternal = isGlassInternal;
  if (isWet) g_sawWetThisFrame = true;
}

void rbrrtx_rbrhud_begin_frame() {
  g_sawWetThisFrame = false;
  g_inFrameSeen = true;
  poll_ini(false);
}

void rbrrtx_rbrhud_reset() {
  std::memset(g_havePsC, 0, sizeof(g_havePsC));
  std::memset(g_havePsB, 0, sizeof(g_havePsB));
  std::memset(g_haveVsB, 0, sizeof(g_haveVsB));
  g_haveVsC240 = false;
  g_liveGlassValid = false;
  g_sawWetThisFrame = false;
  std::memset(g_tex, 0, sizeof(g_tex));
  g_surfToTex.clear();
  g_isRtTex.clear();
  g_rtGen.clear();
}

void rbrrtx_rbrhud_device_lost() {
  g_surfToTex.clear();
  g_isRtTex.clear();
  g_rtGen.clear();
}

bool rbrrtx_rbrhud_headlights(RbrHudHeadlights* out) {
  if (!out) return false;
  *out = RbrHudHeadlights();
  if (!g_hudPresent || !g_havePsB[2] || !g_havePsC[6] || !g_havePsC[8] || !g_havePsC[9] || !g_havePsC[10]) return false;
  out->valid = true;
  out->enabled = g_psB[2];
  out->fwd[0] = g_psC[6][0]; out->fwd[1] = g_psC[6][1]; out->fwd[2] = g_psC[6][2];
  out->rangeSq = g_psC[6][3];
  out->right[0] = g_psC[8][0]; out->right[1] = g_psC[8][1]; out->right[2] = g_psC[8][2];
  out->center[0] = g_psC[9][0]; out->center[1] = g_psC[9][1]; out->center[2] = g_psC[9][2];
  out->intensity = g_psC[9][3] * g_psC[10][3];
  std::memcpy(out->params, g_psC[10], 16);
  if (g_havePsC[11]) std::memcpy(out->mustache, g_psC[11], 16);
  out->patternTex = g_tex[8];
  return true;
}

bool rbrrtx_rbrhud_taillights(RbrHudTaillights* out) {
  if (!out) return false;
  *out = RbrHudTaillights();
  if (!g_hudPresent || !g_havePsC[18] || !g_havePsC[19] || !g_havePsC[20] || !g_havePsC[21] || !g_havePsC[22] || !g_havePsC[24]) return false;
  out->valid = true;
  out->rearDir[0] = g_psC[18][0]; out->rearDir[1] = g_psC[18][1]; out->rearDir[2] = g_psC[18][2];
  out->maxRangeSq = g_psC[18][3];
  out->leftPos[0] = g_psC[19][0]; out->leftPos[1] = g_psC[19][1]; out->leftPos[2] = g_psC[19][2];
  out->leftInt = g_psC[19][3];
  out->rightPos[0] = g_psC[20][0]; out->rightPos[1] = g_psC[20][1]; out->rightPos[2] = g_psC[20][2];
  out->rightInt = g_psC[20][3];
  out->leftDir[0] = g_psC[21][0]; out->leftDir[1] = g_psC[21][1]; out->leftDir[2] = g_psC[21][2];
  out->rightDir[0] = g_psC[22][0]; out->rightDir[1] = g_psC[22][1]; out->rightDir[2] = g_psC[22][2];
  if (g_havePsC[23]) std::memcpy(out->params, g_psC[23], 16);
  std::memcpy(out->color, g_psC[24], 16);
  return true;
}

bool rbrrtx_rbrhud_wetness(RbrHudWetness* out) {
  if (!out) return false;
  *out = RbrHudWetness();
  if (!g_hudPresent || !g_havePsC[36]) return false;
  out->valid = true;
  out->wetShaderActive = g_sawWetThisFrame || g_curWet;
  out->wetness = std::clamp(g_psC[36][0], 0.0f, 1.0f);
  out->strength = g_psC[36][1];
  out->puddleAmt = g_havePsC[37] ? g_psC[37][3] : 0.0f;
  out->wetEnvCube = g_tex[11];
  return true;
}

bool rbrrtx_rbrhud_pbr_slots(RbrHudPbrSlots* out) {
  if (!out) return false;
  *out = RbrHudPbrSlots();
  if (!g_hudPresent) return false;
  out->hasNormal0 = g_havePsB[8] && g_psB[8];
  out->hasNormal1 = g_havePsB[9] && g_psB[9];
  out->normal0 = out->hasNormal0 ? g_tex[4] : nullptr;
  out->normal1 = out->hasNormal1 ? g_tex[5] : nullptr;
  if (g_havePsC[33]) {
    out->stageNormalStrength = g_psC[33][0];
    out->stageGlossStrength = g_psC[33][1];
    out->stageNormalFormat = std::clamp(static_cast<int>(std::lround(g_psC[33][3])), 0, 2);
  }
  if (g_curPbr) {
    out->carEnvCube = g_tex[10];
    out->carMatMap = g_tex[13];
    out->carNormal = g_tex[14];
  }
  if (g_curEmMask) out->carEmissive = g_tex[15];
  out->emMaskEnabled = g_havePsB[1] && g_psB[1];
  return true;
}

float rbrrtx_rbrhud_vcol_strength() {
  if (!g_hudPresent || !g_haveVsC240) return 1.0f;
  return std::clamp(1.0f - g_vsC240[0], 0.0f, 1.0f);
}

bool rbrrtx_rbrhud_emissive_b1() {
  return g_hudPresent && g_havePsB[1] && g_psB[1];
}

bool rbrrtx_rbrhud_fog_enabled() {
  return !g_hudPresent || !g_haveVsB[2] || g_vsB[2];
}

bool rbrrtx_rbrhud_gauge_rt_dirty(void* baseTex, unsigned* outGen) {
  if (!baseTex) return false;
  auto it = g_rtGen.find(baseTex);
  if (it == g_rtGen.end()) return false;
  if (outGen) *outGen = it->second.dirtyGen;
  return it->second.dirtyGen != it->second.importedGen;
}

void rbrrtx_rbrhud_mark_gauge_rt_imported(void* baseTex, unsigned gen) {
  if (!baseTex) return;
  auto it = g_rtGen.find(baseTex);
  if (it != g_rtGen.end()) it->second.importedGen = gen;
}

bool rbrrtx_rbrhud_is_rt_draw(void* device) {
  if (!device) return false;
  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  IDirect3DBaseTexture9* t0 = nullptr;
  if (FAILED(dev->lpVtbl->GetTexture(dev, 0, &t0)) || !t0) return false;
  const bool rt = check_is_rt_texture(t0);
  t0->lpVtbl->Release(t0);
  return rt;
}

bool rbrrtx_rbrhud_windscreen(float* opacity, float* threshold, bool* regionsOnly) {
  poll_ini(false);
  if (!g_hudPresent) return false;
  float op = g_iniSet.found ? g_iniSet.opacity : 1.0f;
  float th = g_iniSet.found ? g_iniSet.threshold : 0.85f;
  bool reg = g_iniSet.found ? g_iniSet.regionsOnly : true;
  if (g_liveGlassValid) {
    op = g_liveGlassOpacity;
    th = g_liveGlassThresh;
    reg = g_liveGlassRegions;
  }
  if (op >= 0.999f) return false;
  if (opacity) *opacity = op;
  if (threshold) *threshold = th;
  if (regionsOnly) *regionsOnly = reg;
  return true;
}

bool rbrrtx_rbrhud_warning(char* buf, size_t buf_len) {
  poll_ini(false);
  if (!g_hudPresent || !g_iniSet.found) return false;
  if (!g_iniSet.activeRevZ && g_iniSet.activePreset.empty()) return false;
  if (buf && buf_len) {
    if (!g_iniSet.activePreset.empty() && g_iniSet.activeRevZ) {
      std::snprintf(buf, buf_len,
                    "WARNING: RBRHUD PostFX (preset=%ls) and Reverse-Z break Remix! Press F4 and set PostFX=off, Reverse-Z=off.",
                    g_iniSet.activePreset.c_str());
    } else if (!g_iniSet.activePreset.empty()) {
      std::snprintf(buf, buf_len,
                    "WARNING: RBRHUD PostFX (preset=%ls) breaks Remix! Press F4 and set PostFX=off.",
                    g_iniSet.activePreset.c_str());
    } else {
      std::snprintf(buf, buf_len,
                    "WARNING: RBRHUD Reverse-Z breaks Remix! Press F4 and set Reverse-Z=off.");
    }
  }
  return true;
}

bool rbrrtx_rbrhud_present() {
  if (!g_hudPresent && g_ini.empty()) poll_ini(false);
  return g_hudPresent;
}
