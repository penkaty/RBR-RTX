// texhash.cpp - lightweight texture mip-0 XXH3 hashing, min-alpha, avg-rgb, and DDS readback helpers.
// Replaces the old harvest.cpp dumper & D3D9 ground-layer twin allocator (dropped in v0.5).
#define CINTERFACE
#include "common.hpp"
#include "alpha_min.hpp"
#include <d3d9.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#define XXH_INLINE_ALL
#include "third_party/xxhash.h"

namespace {

struct {
  decltype(IDirect3DDevice9Vtbl::CreateTexture) CreateTexture;
  decltype(IDirect3DDevice9Vtbl::UpdateTexture) UpdateTexture;
  decltype(IDirect3DTexture9Vtbl::LockRect) TexLock;
  decltype(IDirect3DTexture9Vtbl::UnlockRect) TexUnlock;
  decltype(IDirect3DSurface9Vtbl::LockRect) SurfLock;
  decltype(IDirect3DSurface9Vtbl::UnlockRect) SurfUnlock;
} ho{};

struct Lock { void* bits; INT pitch; };
struct SavedCopy { std::string data; UINT levels = 0; };
std::mutex g_mx;
std::unordered_map<void*, Lock> g_texLocks, g_surfLocks;
std::unordered_map<void*, unsigned long long> g_texHash;
std::unordered_map<void*, int> g_texMinAlpha;
std::unordered_map<void*, uint32_t> g_texAvg;
std::unordered_map<void*, SavedCopy> g_savedCopies;

bool read_levels(IDirect3DTexture9* t, std::string& data, UINT& levels);

bool layout(D3DFORMAT f, UINT w, UINT h, UINT& rowBytes, UINT& rows) {
  UINT block = 0, bpp = 0;
  switch (f) {
    case D3DFMT_DXT1: block = 8; break;
    case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5: block = 16; break;
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8: bpp = 4; break;
    case D3DFMT_R8G8B8: bpp = 3; break;
    case D3DFMT_R5G6B5: case D3DFMT_A1R5G5B5: case D3DFMT_X1R5G5B5: case D3DFMT_A4R4G4B4: case D3DFMT_A8L8: bpp = 2; break;
    case D3DFMT_L8: case D3DFMT_A8: bpp = 1; break;
    default: return false;
  }
  if (block) { rowBytes = ((w + 3) / 4) * block; rows = (h + 3) / 4; }
  else { rowBytes = w * bpp; rows = h; }
  return true;
}

bool avg_rgb(D3DFORMAT f, const unsigned char* d, size_t size, uint32_t& out) {
  double r = 0, g = 0, b = 0;
  size_t n = 0;
  if (f == D3DFMT_DXT1 || f == D3DFMT_DXT3 || f == D3DFMT_DXT5) {
    const size_t blk = f == D3DFMT_DXT1 ? 8 : 16, colour = f == D3DFMT_DXT1 ? 0 : 8, blocks = size / blk;
    const size_t step = blocks > 1024 ? blocks / 1024 : 1;
    for (size_t i = 0; i < blocks; i += step) {
      const unsigned char* c = d + i * blk + colour;
      for (int e = 0; e < 2; ++e) {
        const unsigned v = c[e * 2] | (c[e * 2 + 1] << 8);
        r += ((v >> 11) & 31) / 31.0; g += ((v >> 5) & 63) / 63.0; b += (v & 31) / 31.0;
        ++n;
      }
    }
  } else if (f == D3DFMT_A8R8G8B8 || f == D3DFMT_X8R8G8B8) {
    const size_t px = size / 4, step = px > 1024 ? px / 1024 : 1;
    for (size_t i = 0; i < px; i += step) {
      b += d[i * 4] / 255.0; g += d[i * 4 + 1] / 255.0; r += d[i * 4 + 2] / 255.0;
      ++n;
    }
  }
  if (!n) return false;
  auto to8 = [&](double v) { return static_cast<uint32_t>(v / n * 255.0 + 0.5) & 0xFF; };
  out = (to8(r) << 16) | (to8(g) << 8) | to8(b);
  return true;
}

void write_dds(const wchar_t* path, D3DFORMAT f, UINT w, UINT h, const std::string& data, UINT levels = 1) {
  DWORD hdr[32] = {};
  hdr[0] = 0x20534444;
  hdr[1] = 124;
  hdr[2] = 0x1 | 0x2 | 0x4 | 0x1000;
  hdr[3] = h; hdr[4] = w; hdr[7] = levels;
  if (levels > 1) hdr[2] |= 0x20000;
  hdr[19] = 32;
  if (f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 || f == D3DFMT_DXT5) {
    hdr[2] |= 0x80000;
    hdr[5] = static_cast<DWORD>(levels > 1 ? ((w + 3) / 4) * ((h + 3) / 4) * (f == D3DFMT_DXT1 ? 8 : 16) : data.size());
    hdr[20] = 0x4; hdr[21] = static_cast<DWORD>(f);
  } else {
    hdr[2] |= 0x8;
    struct M { D3DFORMAT f; DWORD flags, bits, r, g, b, a; };
    static const M masks[] = {
      { D3DFMT_A8R8G8B8, 0x41, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000 }, { D3DFMT_X8R8G8B8, 0x40, 32, 0xFF0000, 0xFF00, 0xFF, 0 },
      { D3DFMT_R5G6B5, 0x40, 16, 0xF800, 0x7E0, 0x1F, 0 }, { D3DFMT_A1R5G5B5, 0x41, 16, 0x7C00, 0x3E0, 0x1F, 0x8000 },
      { D3DFMT_A4R4G4B4, 0x41, 16, 0xF00, 0xF0, 0xF, 0xF000 }, { D3DFMT_A8L8, 0x20001, 16, 0xFF, 0, 0, 0xFF00 },
      { D3DFMT_L8, 0x20000, 8, 0xFF, 0, 0, 0 }, { D3DFMT_A8, 0x2, 8, 0, 0, 0, 0xFF } };
    for (const M& m : masks)
      if (m.f == f) { hdr[20] = m.flags; hdr[22] = m.bits; hdr[23] = m.r; hdr[24] = m.g; hdr[25] = m.b; hdr[26] = m.a; }
    hdr[5] = w * (hdr[22] / 8);
  }
  hdr[27] = levels > 1 ? (0x1000 | 0x8 | 0x400000) : 0x1000;
  FILE* fp = nullptr;
  if (_wfopen_s(&fp, path, L"wb") || !fp) return;
  fwrite(hdr, sizeof(hdr), 1, fp);
  fwrite(data.data(), 1, data.size(), fp);
  fclose(fp);
}

void record(IDirect3DTexture9* tex, const D3DSURFACE_DESC& d, const Lock& lk) {
  if (!tex || (d.Usage & D3DUSAGE_DYNAMIC) || !lk.bits) return;
  UINT rowBytes = 0, rows = 0;
  if (!layout(d.Format, d.Width, d.Height, rowBytes, rows) || lk.pitch < static_cast<INT>(rowBytes)) return;
  std::string data(static_cast<size_t>(rowBytes) * rows, '\0');
  for (UINT r = 0; r < rows; ++r)
    memcpy(&data[static_cast<size_t>(r) * rowBytes], static_cast<const char*>(lk.bits) + static_cast<size_t>(r) * lk.pitch, rowBytes);
  g_texHash[tex] = XXH3_64bits(data.data(), data.size());
  g_texMinAlpha[tex] = rbrrtx_min_alpha(d.Format, reinterpret_cast<const unsigned char*>(data.data()), data.size());
  uint32_t avg = 0;
  if (avg_rgb(d.Format, reinterpret_cast<const unsigned char*>(data.data()), data.size(), avg)) g_texAvg[tex] = avg;
  else g_texAvg.erase(tex);
}

bool whole_write_lock(const RECT* rect, DWORD flags) { return !rect && !(flags & D3DLOCK_READONLY); }

HRESULT STDMETHODCALLTYPE hk_TexLock(IDirect3DTexture9* t, UINT level, D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) {
  const HRESULT hr = ho.TexLock(t, level, lr, rect, flags);
  if (SUCCEEDED(hr) && level == 0 && lr && whole_write_lock(rect, flags)) {
    std::lock_guard<std::mutex> g(g_mx);
    g_texLocks[t] = { lr->pBits, lr->Pitch };
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_TexUnlock(IDirect3DTexture9* t, UINT level) {
  if (level == 0) {
    std::lock_guard<std::mutex> g(g_mx);
    auto it = g_texLocks.find(t);
    if (it != g_texLocks.end()) {
      D3DSURFACE_DESC d = {};
      if (SUCCEEDED(t->lpVtbl->GetLevelDesc(t, 0, &d))) record(t, d, it->second);
      g_texLocks.erase(it);
    }
  }
  return ho.TexUnlock(t, level);
}

HRESULT STDMETHODCALLTYPE hk_SurfLock(IDirect3DSurface9* s, D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) {
  const HRESULT hr = ho.SurfLock(s, lr, rect, flags);
  if (SUCCEEDED(hr) && lr && whole_write_lock(rect, flags)) {
    std::lock_guard<std::mutex> g(g_mx);
    g_surfLocks[s] = { lr->pBits, lr->Pitch };
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_SurfUnlock(IDirect3DSurface9* s) {
  Lock lk = {};
  bool had = false;
  {
    std::lock_guard<std::mutex> g(g_mx);
    auto it = g_surfLocks.find(s);
    if (it != g_surfLocks.end()) { lk = it->second; had = true; g_surfLocks.erase(it); }
  }
  if (had) {
    IDirect3DTexture9* tex = nullptr;
    if (SUCCEEDED(s->lpVtbl->GetContainer(s, IID_IDirect3DTexture9, reinterpret_cast<void**>(&tex))) && tex) {
      IDirect3DSurface9* s0 = nullptr;
      if (SUCCEEDED(tex->lpVtbl->GetSurfaceLevel(tex, 0, &s0)) && s0) {
        if (s0 == s) {
          D3DSURFACE_DESC d = {};
          std::lock_guard<std::mutex> g(g_mx);
          if (SUCCEEDED(s->lpVtbl->GetDesc(s, &d))) record(tex, d, lk);
        }
        s0->lpVtbl->Release(s0);
      }
      tex->lpVtbl->Release(tex);
    }
  }
  return ho.SurfUnlock(s);
}

HRESULT STDMETHODCALLTYPE hk_CreateTexture(IDirect3DDevice9* dev, UINT w, UINT hgt, UINT levels, DWORD usage, D3DFORMAT fmt,
                                           D3DPOOL pool, IDirect3DTexture9** out, HANDLE* share) {
  const HRESULT hr = ho.CreateTexture(dev, w, hgt, levels, usage, fmt, pool, out, share);
  ++g_rbrrtxCreates;
  if (SUCCEEDED(hr) && out && *out) {
    IDirect3DTexture9* t = *out;
    {
      std::lock_guard<std::mutex> g(g_mx);
      g_texHash.erase(t);
      g_texMinAlpha.erase(t);
      g_texAvg.erase(t);
      g_savedCopies.erase(t);
    }
    patch(&t->lpVtbl->LockRect, &hk_TexLock, ho.TexLock);
    patch(&t->lpVtbl->UnlockRect, &hk_TexUnlock, ho.TexUnlock);
    IDirect3DSurface9* s0 = nullptr;
    if (!ho.SurfLock && SUCCEEDED(t->lpVtbl->GetSurfaceLevel(t, 0, &s0)) && s0) {
      patch(&s0->lpVtbl->LockRect, &hk_SurfLock, ho.SurfLock);
      patch(&s0->lpVtbl->UnlockRect, &hk_SurfUnlock, ho.SurfUnlock);
      s0->lpVtbl->Release(s0);
    }
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_UpdateTexture(IDirect3DDevice9* dev, IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst) {
  const HRESULT hr = ho.UpdateTexture(dev, src, dst);
  if (SUCCEEDED(hr) && src && dst && src != dst) {
    unsigned long long dstHash = 0;
    {
      std::lock_guard<std::mutex> g(g_mx);
      g_savedCopies.erase(dst);
      auto h = g_texHash.find(src);
      if (h != g_texHash.end()) { dstHash = h->second; g_texHash[dst] = dstHash; }
      else g_texHash.erase(dst);
      auto a = g_texMinAlpha.find(src);
      if (a != g_texMinAlpha.end()) g_texMinAlpha[dst] = a->second; else g_texMinAlpha.erase(dst);
      auto av = g_texAvg.find(src);
      if (av != g_texAvg.end()) g_texAvg[dst] = av->second; else g_texAvg.erase(dst);
    }
    if (dstHash && rbrrtx_emit_has(dstHash) && src->lpVtbl->GetType(src) == D3DRTYPE_TEXTURE) {
      SavedCopy sc;
      if (read_levels(reinterpret_cast<IDirect3DTexture9*>(src), sc.data, sc.levels) && !sc.data.empty()) {
        std::lock_guard<std::mutex> g(g_mx);
        g_savedCopies[dst] = std::move(sc);
      }
    }
  }
  return hr;
}

bool read_levels(IDirect3DTexture9* t, std::string& data, UINT& levels) {
  levels = (std::max)(1u, static_cast<UINT>(t->lpVtbl->GetLevelCount(t)));
  data.clear();
  for (UINT l = 0; l < levels; ++l) {
    D3DSURFACE_DESC ld = {};
    UINT rowBytes = 0, rows = 0;
    if (FAILED(t->lpVtbl->GetLevelDesc(t, l, &ld)) || !layout(ld.Format, ld.Width, ld.Height, rowBytes, rows)) return false;
    D3DLOCKED_RECT lr = {};
    if (FAILED(t->lpVtbl->LockRect(t, l, &lr, nullptr, D3DLOCK_READONLY)) || !lr.pBits) return false;
    const size_t at = data.size();
    data.resize(at + static_cast<size_t>(rowBytes) * rows);
    for (UINT r = 0; r < rows; ++r)
      memcpy(&data[at + static_cast<size_t>(r) * rowBytes], static_cast<const char*>(lr.pBits) + static_cast<size_t>(r) * lr.Pitch, rowBytes);
    t->lpVtbl->UnlockRect(t, l);
  }
  return true;
}

}  // namespace

unsigned long long rbrrtx_xxh3(const void* data, size_t size) { return XXH3_64bits(data, size); }

unsigned long long rbrrtx_texture_hash(void* base_texture) {
  if (!base_texture) return 0;
  std::lock_guard<std::mutex> g(g_mx);
  auto it = g_texHash.find(base_texture);
  return it != g_texHash.end() ? it->second : 0;
}

int rbrrtx_texture_min_alpha(void* base_texture) {
  if (!base_texture) return -1;
  std::lock_guard<std::mutex> g(g_mx);
  auto it = g_texMinAlpha.find(base_texture);
  return it != g_texMinAlpha.end() ? it->second : -1;
}

bool rbrrtx_texture_avg_rgb(void* base_texture, float rgb[3]) {
  if (!base_texture) return false;
  std::lock_guard<std::mutex> g(g_mx);
  auto it = g_texAvg.find(base_texture);
  if (it == g_texAvg.end()) return false;
  rgb[0] = ((it->second >> 16) & 0xFF) / 255.0f;
  rgb[1] = ((it->second >> 8) & 0xFF) / 255.0f;
  rgb[2] = (it->second & 0xFF) / 255.0f;
  return true;
}

bool rbrrtx_save_texture_dds(void* base_texture, const wchar_t* path) {
  IDirect3DBaseTexture9* bt = static_cast<IDirect3DBaseTexture9*>(base_texture);
  if (!bt || bt->lpVtbl->GetType(bt) != D3DRTYPE_TEXTURE) return false;
  IDirect3DTexture9* t = reinterpret_cast<IDirect3DTexture9*>(bt);
  D3DSURFACE_DESC d = {};
  UINT rowBytes = 0, rows = 0;
  if (FAILED(t->lpVtbl->GetLevelDesc(t, 0, &d)) || !layout(d.Format, d.Width, d.Height, rowBytes, rows)) return false;
  D3DLOCKED_RECT lr = {};
  if (FAILED(t->lpVtbl->LockRect(t, 0, &lr, nullptr, D3DLOCK_READONLY)) || !lr.pBits) return false;
  std::string data(static_cast<size_t>(rowBytes) * rows, '\0');
  for (UINT r = 0; r < rows; ++r)
    memcpy(&data[static_cast<size_t>(r) * rowBytes], static_cast<const char*>(lr.pBits) + static_cast<size_t>(r) * lr.Pitch, rowBytes);
  t->lpVtbl->UnlockRect(t, 0);
  write_dds(path, d.Format, d.Width, d.Height, data);
  return true;
}

bool rbrrtx_dds_is_texture(const wchar_t* path, unsigned long long hash) {
  FILE* fp = nullptr;
  if (_wfopen_s(&fp, path, L"rb") || !fp) return false;
  DWORD hdr[32] = {};
  bool ok = fread(hdr, sizeof(hdr), 1, fp) == 1 && hdr[0] == 0x20534444;
  UINT rowBytes = 0, rows = 0;
  ok = ok && (hdr[20] & 0x4) && layout(static_cast<D3DFORMAT>(hdr[21]), hdr[4], hdr[3], rowBytes, rows);
  std::string data;
  if (ok) {
    data.resize(static_cast<size_t>(rowBytes) * rows);
    ok = fread(&data[0], 1, data.size(), fp) == data.size();
  }
  fclose(fp);
  return ok && XXH3_64bits(data.data(), data.size()) == hash;
}

bool rbrrtx_save_texture_dds_mips(void* base_texture, const wchar_t* path) {
  IDirect3DBaseTexture9* bt = static_cast<IDirect3DBaseTexture9*>(base_texture);
  if (!bt || bt->lpVtbl->GetType(bt) != D3DRTYPE_TEXTURE) return false;
  IDirect3DTexture9* t = reinterpret_cast<IDirect3DTexture9*>(bt);
  D3DSURFACE_DESC d = {};
  if (FAILED(t->lpVtbl->GetLevelDesc(t, 0, &d))) return false;
  std::string data;
  UINT levels = 0;
  if (d.Pool == D3DPOOL_DEFAULT) {
    std::lock_guard<std::mutex> g(g_mx);
    auto it = g_savedCopies.find(base_texture);
    if (it == g_savedCopies.end() || it->second.data.empty()) return false;
    data = it->second.data;
    levels = it->second.levels;
  } else if (!read_levels(t, data, levels)) {
    return false;
  }
  UINT rowBytes = 0, rows = 0;
  if (!layout(d.Format, d.Width, d.Height, rowBytes, rows) || data.size() < static_cast<size_t>(rowBytes) * rows) return false;
  const unsigned long long expected = rbrrtx_texture_hash(base_texture);
  if (expected && XXH3_64bits(data.data(), static_cast<size_t>(rowBytes) * rows) != expected) return false;
  write_dds(path, d.Format, d.Width, d.Height, data, levels);
  return true;
}

void rbrrtx_texhash_install(void* device) {
  if (!device || !rbrrtx_env_flag(L"RBRRTX_TEXHASH", true)) return;
  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  patch(&dev->lpVtbl->CreateTexture, &hk_CreateTexture, ho.CreateTexture);
  patch(&dev->lpVtbl->UpdateTexture, &hk_UpdateTexture, ho.UpdateTexture);
}

void rbrrtx_harvest_install(void* device) { rbrrtx_texhash_install(device); }
void rbrrtx_harvest_note_draw(void*, const wchar_t*) {}

bool rbrrtx_texture_on_stage(unsigned long long hash) {
  if (!hash) return false;
  std::lock_guard<std::mutex> g(g_mx);
  for (const auto& kv : g_texHash)
    if (kv.second == hash) return true;
  return false;
}
