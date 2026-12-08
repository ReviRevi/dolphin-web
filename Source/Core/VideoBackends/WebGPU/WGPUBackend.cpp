// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/WebGPU/WGPUBackend.h"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <atomic>
#include <cstring>

#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>

#include <mutex>
#include <set>
#include <string>
#include <type_traits>

#include <fmt/format.h>

#include "Common/Align.h"
#include "Common/GL/GLUtil.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Core/System.h"
#include "VideoBackends/Null/NullBoundingBox.h"
#include "VideoBackends/Null/PerfQuery.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/Spirv.h"
#include "VideoCommon/VertexShaderGen.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoConfig.h"

// Generated: kWgpuRuntime (WGPURuntime.js), kNagaGlue, kNagaWasmB64.
#include "VideoBackends/WebGPU/WGPUEmbedded.inc"

// ---------------------------------------------------------------------------
// JS bridge
// ---------------------------------------------------------------------------
EM_JS(void, wgpu_install, (const char* runtime, const char* glue, const char* b64), {
  if (Module.__wgpu) return;
  var env = {
    heap: function() { return HEAPU8; },
    gl: function() { return typeof GLctx !== 'undefined' ? GLctx : null; },
    GL: GL,
    str: function(p) { return UTF8ToString(p >>> 0); },
    nagaGlue: UTF8ToString(glue >>> 0),
    nagaB64: UTF8ToString(b64 >>> 0)
  };
  Module.__wgpu = (new Function('env', UTF8ToString(runtime >>> 0)))(env);
  // Background shader/pipeline compilation, for readouts and the console:
  //   EJS_emulator.Module.dolphinShaderStats()
  Module.dolphinShaderStats = function() { return Module.__wgpu && Module.__wgpu.shaderStats ? Module.__wgpu.shaderStats() : null; };
  Module.dolphinFailedShaders = function() { return Module.__wgpu ? Module.__wgpu.failedShaders() : []; };
  Module.dolphinDownloadFailedShaders = function() { return Module.__wgpu ? Module.__wgpu.downloadFailedShaders() : 0; };
  Module.__wgpu.kick();
});
EM_JS(int, wgpu_state_js, (), { return Module.__wgpu ? Module.__wgpu.state() : 0; });
EM_JS(int, wgpu_feature_js, (int i), { return Module.__wgpu.feature(i); });
EM_JS(int, wgpu_tex_create_js, (int w, int h, int layers, int levels, int fmt, int rt),
      { return Module.__wgpu.texCreate(w, h, layers, levels, fmt, rt); });
EM_JS(void, wgpu_tex_destroy_js, (int id), { Module.__wgpu.texDestroy(id); });
EM_JS(void, wgpu_tex_upload_js, (int id, int level, int layer, int x, int y, int w, int h, int row_length, const void* ptr,
       int size),
      { Module.__wgpu.texUpload(id, level, layer, x, y, w, h, row_length, ptr >>> 0, size); });
EM_JS(void, wgpu_tex_copy_js, (int src, int sl, int slev, int sx, int sy, int dst, int dl, int dlev, int dx, int dy, int w,
       int h),
      { Module.__wgpu.texCopy(src, sl, slev, sx, sy, dst, dl, dlev, dx, dy, w, h); });
EM_JS(void, wgpu_set_texture_js, (int slot, int id), { Module.__wgpu.setTexture(slot, id); });
EM_JS(void, wgpu_set_sampler_js, (int slot, unsigned tm0, unsigned tm1),
      { Module.__wgpu.setSampler(slot, tm0 >>> 0, tm1 >>> 0); });
EM_JS(int, wgpu_fb_create_js, (int color, int depth, const int* adds, int count),
      { return Module.__wgpu.fbCreate(color, depth, adds >>> 0, count); });
EM_JS(void, wgpu_fb_destroy_js, (int id), { Module.__wgpu.fbDestroy(id); });
EM_JS(void, wgpu_set_framebuffer_js, (int id, int mode, float r, float g, float b, float a, float z),
      { Module.__wgpu.setFramebuffer(id, mode, r, g, b, a, z); });
EM_JS(void, wgpu_set_viewport_js, (float x, float y, float w, float h, float n, float f),
      { Module.__wgpu.setViewport(x, y, w, h, n, f); });
EM_JS(void, wgpu_set_scissor_js, (int x, int y, int w, int h),
      { Module.__wgpu.setScissor(x, y, w, h); });
EM_JS(int, wgpu_shader_create_js, (int stage, const char* src),
      { return Module.__wgpu.shaderCreate(stage, src >>> 0); });
EM_JS(void, wgpu_shader_destroy_js, (int id), { Module.__wgpu.shaderDestroy(id); });
EM_JS(int, wgpu_vfmt_create_js, (const int* desc), { return Module.__wgpu.vfmtCreate(desc >>> 0); });
EM_JS(int, wgpu_pipeline_create_js, (int vs, int fs, int vf, unsigned raster, unsigned depth, unsigned blend, unsigned fb,
       int usage),
      {
        return Module.__wgpu.pipelineCreate(vs, fs, vf, raster >>> 0, depth >>> 0, blend >>> 0,
                                            fb >>> 0, usage);
      });
EM_JS(void, wgpu_pipeline_destroy_js, (int id), { Module.__wgpu.pipelineDestroy(id); });
EM_JS(int, wgpu_pipeline_ready_js, (int id), { return Module.__wgpu.pipelineReady(id); });
EM_JS(void, wgpu_set_pipeline_js, (int id), { Module.__wgpu.setPipeline(id); });
EM_JS(void, wgpu_set_rings_js, (const void* dirty, const void* v, unsigned vs, const void* i, unsigned is,
       const void* u, unsigned us),
      { Module.__wgpu.setRings(dirty >>> 0, v >>> 0, vs >>> 0, i >>> 0, is >>> 0, u >>> 0, us >>> 0); });
EM_JS(void, wgpu_ubo_js, (int slot, unsigned off), { Module.__wgpu.setUbo(slot, off >>> 0); });
EM_JS(void, wgpu_draw_js, (int base, int count), { Module.__wgpu.draw(base, count); });
EM_JS(void, wgpu_draw_indexed_js, (int bi, int count, int bv),
      { Module.__wgpu.drawIndexed(bi, count, bv); });
EM_JS(int, wgpu_st_create_js, (void* data), { return Module.__wgpu.stCreate(data >>> 0); });
EM_JS(void, wgpu_st_destroy_js, (int id), { Module.__wgpu.stDestroy(id); });
EM_JS(void, wgpu_st_copy_from_js, (int sid, int tid, int layer, int level, int sx, int sy, int w, int h, int off, int stride),
      { Module.__wgpu.stCopyFrom(sid, tid, layer, level, sx, sy, w, h, off, stride); });
EM_JS(void, wgpu_st_flush_js, (int id), { Module.__wgpu.stFlush(id); });
EM_JS(int, wgpu_st_read_js, (int id, void* p), { return Module.__wgpu.stRead(id, p >>> 0); });
EM_JS(void, wgpu_flush_js, (), { if (Module.__wgpu) Module.__wgpu.flush(); });
EM_JS(void, wgpu_present_js, (int tid, unsigned fbo), { Module.__wgpu.present(tid, fbo); });


// The thread that owns the WebGPU device (the browser's main thread unless the
// GPU worker took it over). Calls from other threads are proxied to it.
static pthread_t s_wgpu_owner = 0;
static std::atomic<bool> s_worker_active{false};
static bool OnWgpuThread()
{
  const pthread_t owner = s_wgpu_owner ? s_wgpu_owner : emscripten_main_runtime_thread_id();
  return pthread_equal(pthread_self(), owner);
}

// Command batching: state changes, uniform uploads and draws are queued in
// wasm memory and run by JS in one call (at the next call that needs an
// answer, or at a flush/present), instead of one wasm->JS call each.
// globalThis.DOLPHIN_WEBGPU_BATCH = 0 turns it off.
enum WgpuOp : u32
{
  OP_TEX = 1,
  OP_SAMP,
  OP_VP,
  OP_SC,
  OP_PIPE,
  OP_DRAW,
  OP_DRAWI,
  OP_UBO,  // slot, byte offset of the block in the uniform ring
};
EM_JS(void, wgpu_exec_js, (const u32* p, int words), { Module.__wgpu.exec(p >>> 0, words); });
EM_JS(int, wgpu_batch_flag, (), {
  var v = globalThis.DOLPHIN_WEBGPU_BATCH;
  return v === undefined ? 1 : (+v ? 1 : 0);
});
static std::vector<u32> s_cmds;
static bool WgpuBatching()
{
  static const bool on = wgpu_batch_flag() != 0;
  return on;
}
static u32 WgpuBits(float f)
{
  u32 u;
  std::memcpy(&u, &f, 4);
  return u;
}
static void WgpuPush(std::initializer_list<u32> words)
{
  s_cmds.insert(s_cmds.end(), words);
}
static void WgpuFlushCmds()
{
  if (s_cmds.empty())
    return;
  wgpu_exec_js(s_cmds.data(), static_cast<int>(s_cmds.size()));
  s_cmds.clear();
}

// Dual core: the WebGPU device and all its objects live in the browser's main
// thread. A call from another thread (the CPU thread) would find no device
// there and throw, so run it on the main thread instead, and say so once.
template <typename F>
static void WgpuProxySync(F&& f)
{
  emscripten_proxy_sync(emscripten_proxy_get_system_queue(),
                        s_wgpu_owner ? s_wgpu_owner : emscripten_main_runtime_thread_id(),
                        [](void* a) { (*static_cast<std::remove_reference_t<F>*>(a))(); }, &f);
}
static void WgpuOffMain(const char* name)
{
  if (s_worker_active.load())
    return;  // expected with the GPU worker: everything goes through it
  static std::mutex mtx;
  static std::set<std::string> seen;
  {
    std::lock_guard lk(mtx);
    if (!seen.insert(name).second)
      return;
  }
  EM_ASM({ console.warn('[wgpu] call from a non-main thread, proxied: ' + UTF8ToString($0 >>> 0)); console.trace(); }, name);
}

static int wgpu_state()
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_state");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_state_js(); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_state_js();
}

static int wgpu_feature(int i)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_feature");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_feature_js(i); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_feature_js(i);
}

static int wgpu_tex_create(int w, int h, int layers, int levels, int fmt, int rt)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_tex_create");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_tex_create_js(w, h, layers, levels, fmt, rt); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_tex_create_js(w, h, layers, levels, fmt, rt);
}

static void wgpu_tex_destroy(int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_tex_destroy");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_tex_destroy_js(id); });
    return;
  }
  WgpuFlushCmds();
  wgpu_tex_destroy_js(id);
}

static void wgpu_tex_upload(int id, int level, int layer, int x, int y, int w, int h, int row_length, const void* ptr, int size)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_tex_upload");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_tex_upload_js(id, level, layer, x, y, w, h, row_length, ptr, size); });
    return;
  }
  WgpuFlushCmds();
  wgpu_tex_upload_js(id, level, layer, x, y, w, h, row_length, ptr, size);
}

static void wgpu_tex_copy(int src, int sl, int slev, int sx, int sy, int dst, int dl, int dlev, int dx, int dy, int w, int h)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_tex_copy");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_tex_copy_js(src, sl, slev, sx, sy, dst, dl, dlev, dx, dy, w, h); });
    return;
  }
  WgpuFlushCmds();
  wgpu_tex_copy_js(src, sl, slev, sx, sy, dst, dl, dlev, dx, dy, w, h);
}

EM_JS(int, wgpu_palette_upload_js, (const void* ptr, int size), { return Module.__wgpu.paletteUpload(ptr, size); });
static int wgpu_palette_upload(const void* ptr, int size)
{
  int r = 0;
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_palette_upload");
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_palette_upload_js(ptr, size); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_palette_upload_js(ptr, size);
}

static void wgpu_set_texture(int slot, int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_set_texture");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_set_texture_js(slot, id); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_TEX, static_cast<u32>(slot), static_cast<u32>(id)});
    return;
  }
  WgpuFlushCmds();
  wgpu_set_texture_js(slot, id);
}

static void wgpu_set_sampler(int slot, unsigned tm0, unsigned tm1)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_set_sampler");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_set_sampler_js(slot, tm0, tm1); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_SAMP, static_cast<u32>(slot), static_cast<u32>(tm0), static_cast<u32>(tm1)});
    return;
  }
  WgpuFlushCmds();
  wgpu_set_sampler_js(slot, tm0, tm1);
}

static int wgpu_fb_create(int color, int depth, const int* adds, int count)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_fb_create");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_fb_create_js(color, depth, adds, count); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_fb_create_js(color, depth, adds, count);
}

static void wgpu_fb_destroy(int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_fb_destroy");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_fb_destroy_js(id); });
    return;
  }
  WgpuFlushCmds();
  wgpu_fb_destroy_js(id);
}

static void wgpu_set_framebuffer(int id, int mode, float r, float g, float b, float a, float z)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_set_framebuffer");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_set_framebuffer_js(id, mode, r, g, b, a, z); });
    return;
  }
  WgpuFlushCmds();
  wgpu_set_framebuffer_js(id, mode, r, g, b, a, z);
}

static void wgpu_set_viewport(float x, float y, float w, float h, float n, float f)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_set_viewport");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_set_viewport_js(x, y, w, h, n, f); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_VP, WgpuBits(x), WgpuBits(y), WgpuBits(w), WgpuBits(h), WgpuBits(n), WgpuBits(f)});
    return;
  }
  WgpuFlushCmds();
  wgpu_set_viewport_js(x, y, w, h, n, f);
}

static void wgpu_set_scissor(int x, int y, int w, int h)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_set_scissor");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_set_scissor_js(x, y, w, h); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_SC, static_cast<u32>(x), static_cast<u32>(y), static_cast<u32>(w), static_cast<u32>(h)});
    return;
  }
  WgpuFlushCmds();
  wgpu_set_scissor_js(x, y, w, h);
}

static int wgpu_shader_create(int stage, const char* src)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_shader_create");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_shader_create_js(stage, src); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_shader_create_js(stage, src);
}

static void wgpu_shader_destroy(int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_shader_destroy");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_shader_destroy_js(id); });
    return;
  }
  WgpuFlushCmds();
  wgpu_shader_destroy_js(id);
}

static int wgpu_vfmt_create(const int* desc)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_vfmt_create");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_vfmt_create_js(desc); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_vfmt_create_js(desc);
}

static int wgpu_pipeline_create(int vs, int fs, int vf, unsigned raster, unsigned depth, unsigned blend, unsigned fb, int usage)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_pipeline_create");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_pipeline_create_js(vs, fs, vf, raster, depth, blend, fb, usage); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_pipeline_create_js(vs, fs, vf, raster, depth, blend, fb, usage);
}

static void wgpu_pipeline_destroy(int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_pipeline_destroy");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_pipeline_destroy_js(id); });
    return;
  }
  WgpuFlushCmds();
  wgpu_pipeline_destroy_js(id);
}

static void wgpu_set_pipeline(int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_set_pipeline");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_set_pipeline_js(id); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_PIPE, static_cast<u32>(id)});
    return;
  }
  WgpuFlushCmds();
  wgpu_set_pipeline_js(id);
}

static void wgpu_set_rings(const void* dirty, const void* v, u32 vs, const void* i, u32 is,
                           const void* u, u32 us)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_set_rings");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_set_rings_js(dirty, v, vs, i, is, u, us); });
    return;
  }
  WgpuFlushCmds();
  wgpu_set_rings_js(dirty, v, vs, i, is, u, us);
}

static void wgpu_ubo(int slot, u32 off)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_ubo");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_ubo_js(slot, off); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_UBO, static_cast<u32>(slot), off});
    return;
  }
  WgpuFlushCmds();
  wgpu_ubo_js(slot, off);
}

static void wgpu_draw(int base, int count)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_draw");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_draw_js(base, count); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_DRAW, static_cast<u32>(base), static_cast<u32>(count)});
    return;
  }
  WgpuFlushCmds();
  wgpu_draw_js(base, count);
}

static void wgpu_draw_indexed(int bi, int count, int bv)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_draw_indexed");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_draw_indexed_js(bi, count, bv); });
    return;
  }
  if (WgpuBatching())
  {
    WgpuPush({OP_DRAWI, static_cast<u32>(bi), static_cast<u32>(count), static_cast<u32>(bv)});
    return;
  }
  WgpuFlushCmds();
  wgpu_draw_indexed_js(bi, count, bv);
}

static int wgpu_st_create(void* data)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_st_create");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_st_create_js(data); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_st_create_js(data);
}

static void wgpu_st_destroy(int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_st_destroy");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_st_destroy_js(id); });
    return;
  }
  WgpuFlushCmds();
  wgpu_st_destroy_js(id);
}

static void wgpu_st_copy_from(int sid, int tid, int layer, int level, int sx, int sy, int w, int h, int off, int stride)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_st_copy_from");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_st_copy_from_js(sid, tid, layer, level, sx, sy, w, h, off, stride); });
    return;
  }
  WgpuFlushCmds();
  wgpu_st_copy_from_js(sid, tid, layer, level, sx, sy, w, h, off, stride);
}

static void wgpu_st_flush(int id)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_st_flush");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_st_flush_js(id); });
    return;
  }
  WgpuFlushCmds();
  wgpu_st_flush_js(id);
}

static int wgpu_st_read(int id, void* p)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_st_read");
    int r = 0;
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_st_read_js(id, p); });
    return r;
  }
  WgpuFlushCmds();
  return wgpu_st_read_js(id, p);
}

static void wgpu_flush()
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_flush");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_flush_js(); });
    return;
  }
  WgpuFlushCmds();
  wgpu_flush_js();
}

static void wgpu_present(int tid, unsigned fbo)
{
  if (!OnWgpuThread())
  {
    WgpuOffMain("wgpu_present");
    WgpuProxySync([&] { WgpuFlushCmds(); wgpu_present_js(tid, fbo); });
    return;
  }
  WgpuFlushCmds();
  wgpu_present_js(tid, fbo);
}

namespace WGPU
{
int g_surface_width = 640;
int g_surface_height = 528;
unsigned (*g_get_frontend_framebuffer)() = nullptr;
void (*g_frontend_present)(int width, int height) = nullptr;

void Kick()
{
  if (s_worker_active.load())
    return;  // the GPU worker installed its own runtime and device
  wgpu_install(kWgpuRuntime, kNagaGlue, kNagaWasmB64);
}

bool IsReady()
{
  return wgpu_state() == 1;
}

// ---------------------------------------------------------------------------
// GPU worker (DOLPHIN_GPU_WORKER=1, with dual core): the WebGPU device and the
// GPU loop live in their own worker thread. The thread returns to its event
// loop every few milliseconds (WebGPU promises, readbacks and proxied calls
// need that), running the GPU loop in slices from a MessageChannel callback.
// Frames go to the page as ImageBitmaps; retro_run draws the latest one.
// ---------------------------------------------------------------------------
EM_JS(void, wgpu_worker_apply_flags, (const char* json), {
  try { Object.assign(globalThis, JSON.parse(UTF8ToString(json >>> 0))); } catch (e) {}
});
EM_JS(void, wgpu_worker_open_channel, (const char* name), {
  Module.__wgpu.setFrameChannel(UTF8ToString(name >>> 0));
});
EM_JS(void, wgpu_worker_start_ticks, (int tick), {
  var fn = wasmTable.get(tick >>> 0);
  var ch = new MessageChannel();
  ch.port1.onmessage = function() {
    try { fn(); } catch (e) { if (e !== 'unwind') { console.error('[wgpu worker] tick failed', e); return; } }
    ch.port2.postMessage(0);
  };
  ch.port2.postMessage(0);
});
EM_JS(char*, wgpu_main_collect_flags, (), {
  var o = {};
  for (var k in globalThis) if (k.indexOf('DOLPHIN_') === 0) { var v = globalThis[k]; if (typeof v !== 'function' && typeof v !== 'object') o[k] = v; }
  return stringToNewUTF8(JSON.stringify(o));
});
EM_JS(void, wgpu_main_listen, (const char* name), {
  var M = Module.__wgpuMain || (Module.__wgpuMain = { latest: null, glTex: null, glFbo: null, hooked: new Set() });
  var onmsg = function(e) {
    var d = e.data;
    if (!d || !d.wgpuFrame) return;
    if (M.latest && M.latest.b && M.latest !== M.cur) M.latest.b.close();
    M.latest = d;
    M.recv = (M.recv || 0) + 1;
  };
  // The GPU worker is one of the pthread workers; listen on all of them (other
  // messages are ignored).
  var all = (PThread.runningWorkers || []).concat(PThread.unusedWorkers || []);
  all.forEach(function(w) { if (!M.hooked.has(w)) { M.hooked.add(w); w.addEventListener('message', onmsg); } });
});
// Draws the newest frame from the worker into RetroArch's framebuffer.
// Returns (w << 16) | h, or 0 when no new frame arrived.
EM_JS(int, wgpu_main_present, (unsigned fbo), {
  var M = Module.__wgpuMain;
  if (!M || typeof GLctx === 'undefined') return 0;
  // No new frame (30 fps games draw every other field): draw the last one
  // again rather than a duplicate-frame callback, which left the
  // framebuffer cleared (strobing).
  if (M.latest) {
    if (M.cur && M.cur.b && M.cur !== M.latest) M.cur.b.close();
    M.cur = M.latest; M.latest = null;
    M.drawn = (M.drawn || 0) + 1;
  }
  var f = M.cur;
  if (!f) return 0;
  var gl = GLctx;
  if (!M.glFbo) M.glFbo = gl.createFramebuffer();
  var pTex = gl.getParameter(gl.TEXTURE_BINDING_2D), pRead = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING),
      pDraw = gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING), sci = gl.isEnabled(gl.SCISSOR_TEST),
      pPBO = gl.getParameter(gl.PIXEL_UNPACK_BUFFER_BINDING);
  gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, null);
  // Immutable storage once per size; new frames only replace the contents.
  if (!M.glTex || M.allocW !== f.w || M.allocH !== f.h) {
    if (M.glTex) gl.deleteTexture(M.glTex);
    M.glTex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, M.glTex);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, f.w, f.h);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    M.allocW = f.w; M.allocH = f.h; M.uploaded = null;
  } else gl.bindTexture(gl.TEXTURE_2D, M.glTex);
  if (f !== M.uploaded) { gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, f.b); f.b.close(); M.uploaded = f; }
  gl.bindFramebuffer(gl.READ_FRAMEBUFFER, M.glFbo);
  gl.framebufferTexture2D(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, M.glTex, 0);
  gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbo ? GL.framebuffers[fbo] : null);
  if (sci) gl.disable(gl.SCISSOR_TEST);
  gl.blitFramebuffer(0, 0, f.w, f.h, 0, f.h, f.w, 0, gl.COLOR_BUFFER_BIT, gl.NEAREST);
  if (sci) gl.enable(gl.SCISSOR_TEST);
  gl.bindTexture(gl.TEXTURE_2D, pTex);
  gl.bindFramebuffer(gl.READ_FRAMEBUFFER, pRead);
  gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, pDraw);
  gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, pPBO);
  return (f.w << 16) | f.h;
});

static std::string s_worker_flags, s_frame_channel;
static std::atomic<bool> s_worker_ready{false}, s_ticks_enabled{false};

bool WantGpuWorker()
{
  return WebGLDebugFlag("DOLPHIN_GPU_WORKER", 0) != 0 && WebGLDebugFlag("DOLPHIN_DUALCORE", 0) != 0;
}
bool GpuWorkerActive()
{
  return s_worker_active.load();
}
void EnableGpuTicks(bool on)
{
  s_ticks_enabled.store(on);
}

static void GpuWorkerTick()
{
  if (!s_ticks_enabled.load())
    return;
  Core::System::GetInstance().GetFifo().RunGpuSlice(3000);
}

static void* GpuWorkerThread(void*)
{
  s_wgpu_owner = pthread_self();
  wgpu_worker_apply_flags(s_worker_flags.c_str());
  wgpu_install(kWgpuRuntime, kNagaGlue, kNagaWasmB64);
  wgpu_worker_open_channel(s_frame_channel.c_str());
  wgpu_worker_start_ticks(static_cast<int>(reinterpret_cast<uintptr_t>(&GpuWorkerTick)));
  s_worker_ready.store(true);
  // Keep the thread (and its event loop) alive after returning.
  emscripten_exit_with_live_runtime();
  return nullptr;
}

// Starts the worker without waiting. Called as early as possible (static
// init): the worker's device only finishes creating while the main thread runs
// its event loop, so it has to be underway long before the backend needs it.
static bool SpawnGpuWorker()
{
  if (s_worker_active.load())
    return true;
  char* flags = wgpu_main_collect_flags();
  s_worker_flags = flags ? flags : "{}";
  free(flags);
  s_frame_channel = fmt::format("dolphin-wgpu-{}", static_cast<u64>(emscripten_get_now() * 1000.0));
  wgpu_main_listen(s_frame_channel.c_str());

  pthread_t th;
  if (pthread_create(&th, nullptr, GpuWorkerThread, nullptr) != 0)
  {
    ERROR_LOG_FMT(VIDEO, "GPU worker: thread creation failed; staying on the main thread");
    return false;
  }
  pthread_detach(th);
  wgpu_main_listen(s_frame_channel.c_str());  // now that the worker is assigned
  s_wgpu_owner = th;
  s_worker_active.store(true);
  return true;
}

bool StartGpuWorker()
{
  if (!SpawnGpuWorker())
    return false;
  // Wait for the runtime to be installed there, then for the device.
  const double t0 = emscripten_get_now();
  while (!s_worker_ready.load() && emscripten_get_now() - t0 < 10000)
    emscripten_thread_sleep(1);
  int st = 0, polls = 0;
  while ((st = wgpu_state()) == 0 && emscripten_get_now() - t0 < 10000)
  {
    if (++polls % 200 == 0)
      EM_ASM({ console.log('[wgpu worker] waiting for device, state', $0, 'ready', $1); }, st, (int)s_worker_ready.load());
    emscripten_thread_sleep(5);
  }
  INFO_LOG_FMT(VIDEO, "GPU worker: started, device state {}", wgpu_state());
  return true;
}

int MainPresent(unsigned fbo)
{
  return wgpu_main_present(fbo);
}

void RunOnGpuWorker(const std::function<void()>& op)
{
  if (!s_worker_active.load() || OnWgpuThread())
  {
    op();
    return;
  }
  WgpuProxySync([&] {
    WgpuFlushCmds();
    op();
  });
}

static int TexId(const AbstractTexture* t)
{
  return t ? static_cast<const Texture*>(t)->GetId() : 0;
}

// ---------------------------------------------------------------------------
// Textures
// ---------------------------------------------------------------------------
Texture::~Texture()
{
  wgpu_tex_destroy(m_id);
}
void Texture::CopyRectangleFromTexture(const AbstractTexture* src,
                                       const MathUtil::Rectangle<int>& src_rect, u32 src_layer,
                                       u32 src_level, const MathUtil::Rectangle<int>& dst_rect,
                                       u32 dst_layer, u32 dst_level)
{
  wgpu_tex_copy(TexId(src), src_layer, src_level, src_rect.left, src_rect.top, m_id, dst_layer,
                dst_level, dst_rect.left, dst_rect.top, src_rect.GetWidth(), src_rect.GetHeight());
}
void Texture::ResolveFromTexture(const AbstractTexture* src, const MathUtil::Rectangle<int>& rect,
                                 u32 layer, u32 level)
{
  // No MSAA in this backend: a resolve is a plain copy.
  wgpu_tex_copy(TexId(src), layer, level, rect.left, rect.top, m_id, layer, level, rect.left,
                rect.top, rect.GetWidth(), rect.GetHeight());
}
void Texture::Load(u32 level, u32 width, u32 height, u32 row_length, const u8* buffer,
                   size_t buffer_size, u32 layer)
{
  wgpu_tex_upload(m_id, level, layer, 0, 0, width, height, row_length, buffer,
                  static_cast<int>(buffer_size));
}

StagingTexture::StagingTexture(StagingTextureType type, const TextureConfig& config)
    : AbstractStagingTexture(type, config)
{
  m_map_stride = config.GetStride();
  m_data.resize(m_map_stride * config.height);
  // Readbacks land directly in m_data (the runtime writes it when a map completes).
  m_id = wgpu_st_create(m_data.data());
}
StagingTexture::~StagingTexture()
{
  wgpu_st_destroy(m_id);
}
void StagingTexture::CopyFromTexture(const AbstractTexture* src,
                                     const MathUtil::Rectangle<int>& src_rect, u32 src_layer,
                                     u32 src_level, const MathUtil::Rectangle<int>& dst_rect)
{
  const int off = static_cast<int>(dst_rect.top * m_map_stride + dst_rect.left * m_texel_size);
  wgpu_st_copy_from(m_id, TexId(src), src_layer, src_level, src_rect.left, src_rect.top,
                    src_rect.GetWidth(), src_rect.GetHeight(), off,
                    static_cast<int>(m_map_stride));
  m_needs_flush = true;
}
void StagingTexture::CopyToTexture(const MathUtil::Rectangle<int>& src_rect, AbstractTexture* dst,
                                   const MathUtil::Rectangle<int>& dst_rect, u32 dst_layer,
                                   u32 dst_level)
{
  const u8* p = m_data.data() + src_rect.top * m_map_stride + src_rect.left * m_texel_size;
  wgpu_tex_upload(TexId(dst), dst_level, dst_layer, dst_rect.left, dst_rect.top,
                  dst_rect.GetWidth(), dst_rect.GetHeight(),
                  static_cast<int>(m_map_stride / m_texel_size), p,
                  static_cast<int>(m_data.size() - (p - m_data.data())));
}
bool StagingTexture::Map()
{
  // Readbacks are asynchronous in WebGPU: this returns whatever has arrived so
  // far (usually last frame's data) instead of stalling. The runtime has
  // already written arrived data into m_data; this only reports the count.
  wgpu_st_read(m_id, m_data.data());
  m_map_pointer = reinterpret_cast<char*>(m_data.data());
  return true;
}
void StagingTexture::Unmap()
{
  m_map_pointer = nullptr;
}
void StagingTexture::Flush()
{
  wgpu_st_flush(m_id);
  m_needs_flush = false;
}

Framebuffer::~Framebuffer()
{
  wgpu_fb_destroy(m_id);
}
Shader::~Shader()
{
  wgpu_shader_destroy(m_id);
}
Pipeline::~Pipeline()
{
  wgpu_pipeline_destroy(m_id);
}
bool Pipeline::IsReady() const
{
  if (m_ready)
    return true;
  int r = 0;
  if (!OnWgpuThread())
  {
    WgpuProxySync([&] { WgpuFlushCmds(); r = wgpu_pipeline_ready_js(m_id); });
  }
  else
  {
    WgpuFlushCmds();
    r = wgpu_pipeline_ready_js(m_id);
  }
  m_ready = r != 0;
  return m_ready;
}

VertexFormat::VertexFormat(const PortableVertexDeclaration& decl) : NativeVertexFormat(decl)
{
  int d[1 + 16 * 6] = {};
  d[0] = decl.stride;
  auto set = [&](ShaderAttrib loc, const AttributeFormat& f) {
    const int i = static_cast<int>(loc);
    int* a = &d[1 + i * 6];
    a[0] = i;
    a[1] = static_cast<int>(f.type) >= 4 ? 4 : static_cast<int>(f.type);
    a[2] = f.components;
    a[3] = f.offset;
    a[4] = f.enable;
    a[5] = f.integer;
  };
  set(ShaderAttrib::Position, decl.position);
  for (int i = 0; i < 3; i++)
    set(ShaderAttrib::Normal + i, decl.normals[i]);
  for (int i = 0; i < 2; i++)
    set(ShaderAttrib::Color0 + i, decl.colors[i]);
  for (int i = 0; i < 8; i++)
    set(ShaderAttrib::TexCoord0 + i, decl.texcoords[i]);
  set(ShaderAttrib::PositionMatrix, decl.posmtx);
  m_id = wgpu_vfmt_create(d);
}

// ---------------------------------------------------------------------------
// Gfx
// ---------------------------------------------------------------------------
Gfx::Gfx() = default;
Gfx::~Gfx()
{
  m_backbuffer_fb.reset();
  m_backbuffer.reset();
  wgpu_flush();
}

std::unique_ptr<AbstractTexture> Gfx::CreateTexture(const TextureConfig& config,
                                                    std::string_view name)
{
  const int id = wgpu_tex_create(config.width, config.height, config.layers, config.levels,
                                 static_cast<int>(config.format), config.IsRenderTarget());
  if (!id)
    return nullptr;
  return std::make_unique<Texture>(config, id);
}
std::unique_ptr<AbstractStagingTexture> Gfx::CreateStagingTexture(StagingTextureType type,
                                                                  const TextureConfig& config)
{
  return std::make_unique<StagingTexture>(type, config);
}
std::unique_ptr<AbstractFramebuffer>
Gfx::CreateFramebuffer(AbstractTexture* color, AbstractTexture* depth,
                       std::vector<AbstractTexture*> additional)
{
  std::vector<int> adds;
  for (auto* t : additional)
    adds.push_back(TexId(t));
  const AbstractTexture* any = color ? color : depth;
  const int id = wgpu_fb_create(TexId(color), TexId(depth), adds.data(),
                                static_cast<int>(adds.size()));
  return std::make_unique<Framebuffer>(
      color, depth, std::move(additional),
      color ? color->GetFormat() : AbstractTextureFormat::Undefined,
      depth ? depth->GetFormat() : AbstractTextureFormat::Undefined, any->GetWidth(),
      any->GetHeight(), id);
}

// Same conventions as the Metal backend (GLSL 4.5 with explicit sets), so the
// shared shader generators produce code we can translate to WGSL.
static constexpr std::string_view SHADER_HEADER = R"(#version 450 core
#define ATTRIBUTE_LOCATION(x) layout(location = x)
#define FRAGMENT_OUTPUT_LOCATION(x) layout(location = x)
#define FRAGMENT_OUTPUT_LOCATION_INDEXED(x, y) layout(location = x, index = y)
#define UBO_BINDING(packing, x) layout(packing, set = 0, binding = (x - 1))
#define SAMPLER_BINDING(x) layout(set = 1, binding = x)
#define TEXEL_BUFFER_BINDING(x) layout(set = 1, binding = (x + 8))
#define SSBO_BINDING(x) layout(std430, set = 2, binding = x)
#define VARYING_LOCATION(x) layout(location = x)
#define FORCE_EARLY_Z layout(early_fragment_tests) in
#define API_METAL 1
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define uint2 uvec2
#define uint3 uvec3
#define uint4 uvec4
#define int2 ivec2
#define int3 ivec3
#define int4 ivec4
#define frac fract
#define lerp mix
#define gl_VertexID gl_VertexIndex
#define gl_InstanceID gl_InstanceIndex
)";

std::unique_ptr<AbstractShader> Gfx::CreateShaderFromSource(ShaderStage stage,
                                                            std::string_view source,
                                                            VideoCommon::ShaderIncluder* includer,
                                                            std::string_view name)
{
  std::string full(SHADER_HEADER);
  // Shaders that read the framebuffer (exact logic ops) get it from a copy the
  // runtime makes before their draws, bound at sampler slot 12.
  if (stage == ShaderStage::Pixel && source.find("FRAGMENT_INOUT") != std::string_view::npos)
  {
    full.append("#define FRAGMENT_INOUT out\n"
                "layout(set = 1, binding = 12) uniform sampler2D dolphin_fbcopy;\n"
                "#define FB_FETCH_VALUE texelFetch(dolphin_fbcopy, ivec2(gl_FragCoord.xy), 0)\n");
  }
  full.append(source);
  const EShLanguage lang = stage == ShaderStage::Vertex   ? EShLangVertex :
                           stage == ShaderStage::Geometry ? EShLangGeometry :
                           stage == ShaderStage::Pixel    ? EShLangFragment :
                                                            EShLangCompute;
  auto pp = SPIRV::PreprocessShader(lang, full);
  if (!pp)
  {
    ERROR_LOG_FMT(VIDEO, "WebGPU: preprocessing failed for shader '{}'", name);
    return nullptr;
  }
  const int id = wgpu_shader_create(static_cast<int>(stage), pp->c_str());
  if (!id)
  {
    ERROR_LOG_FMT(VIDEO, "WebGPU: shader '{}' failed to translate", name);
    return nullptr;
  }
  return std::make_unique<Shader>(stage, id);
}
std::unique_ptr<AbstractShader> Gfx::CreateShaderFromBinary(ShaderStage, const void*, size_t,
                                                            std::string_view)
{
  return nullptr;
}
std::unique_ptr<NativeVertexFormat>
Gfx::CreateNativeVertexFormat(const PortableVertexDeclaration& vtx_decl)
{
  return std::make_unique<VertexFormat>(vtx_decl);
}
std::unique_ptr<AbstractPipeline> Gfx::CreatePipeline(const AbstractPipelineConfig& config,
                                                      const void*, size_t)
{
  auto sid = [](const AbstractShader* s) {
    return s ? static_cast<const Shader*>(s)->GetId() : 0;
  };
  const int vf = config.vertex_format ?
                     static_cast<const VertexFormat*>(config.vertex_format)->GetId() :
                     0;
  const int usage = config.usage == AbstractPipelineUsage::Utility ? 2 :
                    config.usage == AbstractPipelineUsage::GXUber ? 1 :
                                                                    0;
  const int id = wgpu_pipeline_create(sid(config.vertex_shader), sid(config.pixel_shader), vf,
                                      config.rasterization_state.hex, config.depth_state.hex,
                                      config.blending_state.hex, config.framebuffer_state.hex,
                                      usage);
  if (!id)
    return nullptr;
  return std::make_unique<Pipeline>(config, id);
}

void Gfx::SetPipeline(const AbstractPipeline* pipeline)
{
  wgpu_set_pipeline(pipeline ? static_cast<const Pipeline*>(pipeline)->GetId() : 0);
}
void Gfx::SetFramebuffer(AbstractFramebuffer* framebuffer)
{
  if (m_current_framebuffer == framebuffer)
    return;
  AbstractGfx::SetFramebuffer(framebuffer);
  wgpu_set_framebuffer(static_cast<Framebuffer*>(framebuffer)->GetId(), 0, 0, 0, 0, 0, 0);
}
void Gfx::SetAndDiscardFramebuffer(AbstractFramebuffer* framebuffer)
{
  AbstractGfx::SetFramebuffer(framebuffer);
  wgpu_set_framebuffer(static_cast<Framebuffer*>(framebuffer)->GetId(), 1, 0, 0, 0, 0, 0);
}
void Gfx::SetAndClearFramebuffer(AbstractFramebuffer* framebuffer, const ClearColor& c, float z)
{
  AbstractGfx::SetFramebuffer(framebuffer);
  wgpu_set_framebuffer(static_cast<Framebuffer*>(framebuffer)->GetId(), 2, c[0], c[1], c[2], c[3],
                       z);
}
void Gfx::ClearRegion(const MathUtil::Rectangle<int>& target_rc, bool color_enable,
                      bool alpha_enable, bool z_enable, u32 color, u32 z)
{
  // Whole-target clears become a cleared render pass (like Metal); anything
  // partial draws a quad through the shared utility path.
  const int fw = m_current_framebuffer->GetWidth(), fh = m_current_framebuffer->GetHeight();
  if (target_rc == MathUtil::Rectangle<int>(0, 0, fw, fh))
  {
    if (bpmem.zcontrol.pixel_format == PixelFormat::RGB565_Z16 ||
        bpmem.zcontrol.pixel_format == PixelFormat::RGB8_Z24 ||
        bpmem.zcontrol.pixel_format == PixelFormat::Z24)
    {
      alpha_enable = true;
      color &= 0x00FFFFFF;
    }
    const bool c_ok = (color_enable && alpha_enable) || !m_current_framebuffer->HasColorBuffer();
    const bool z_ok = z_enable || !m_current_framebuffer->HasDepthBuffer();
    if (c_ok && z_ok)
    {
      float zn = static_cast<float>(z & 0xFFFFFF) / 16777216.0f;
      if (!g_backend_info.bSupportsReversedDepthRange)
        zn = 1.0f - zn;
      wgpu_set_framebuffer(static_cast<Framebuffer*>(m_current_framebuffer)->GetId(), 2,
                           ((color >> 16) & 0xFF) / 255.0f, ((color >> 8) & 0xFF) / 255.0f,
                           (color & 0xFF) / 255.0f, ((color >> 24) & 0xFF) / 255.0f, zn);
      return;
    }
  }
  AbstractGfx::ClearRegion(target_rc, color_enable, alpha_enable, z_enable, color, z);
}
void Gfx::SetScissorRect(const MathUtil::Rectangle<int>& rc)
{
  wgpu_set_scissor(rc.left, rc.top, rc.GetWidth(), rc.GetHeight());
}
void Gfx::SetTexture(u32 index, const AbstractTexture* texture)
{
  if (index < 16)
    m_bound_textures[index] = static_cast<const Texture*>(texture);
  wgpu_set_texture(index, TexId(texture));
}
void Gfx::SetSamplerState(u32 index, const SamplerState& state)
{
  wgpu_set_sampler(index, state.tm0.hex, state.tm1.hex);
}
void Gfx::UnbindTexture(const AbstractTexture* texture)
{
  for (u32 i = 0; i < 16; i++)
  {
    if (m_bound_textures[i] == texture)
    {
      m_bound_textures[i] = nullptr;
      wgpu_set_texture(i, 0);
    }
  }
}
void Gfx::SetViewport(float x, float y, float width, float height, float near_depth,
                      float far_depth)
{
  wgpu_set_viewport(x, y, width, height, near_depth, far_depth);
}
void Gfx::Draw(u32 base_vertex, u32 num_vertices)
{
  wgpu_draw(base_vertex, num_vertices);
}
void Gfx::DrawIndexed(u32 base_index, u32 num_indices, u32 base_vertex)
{
  wgpu_draw_indexed(base_index, num_indices, base_vertex);
}

void Gfx::EnsureBackbuffer()
{
  const int w = std::max(1, g_surface_width), h = std::max(1, g_surface_height);
  if (m_backbuffer && static_cast<int>(m_backbuffer->GetWidth()) == w &&
      static_cast<int>(m_backbuffer->GetHeight()) == h)
    return;
  m_backbuffer_fb.reset();
  m_backbuffer.reset();
  TextureConfig cfg(w, h, 1, 1, 1, AbstractTextureFormat::RGBA8, AbstractTextureFlag_RenderTarget,
                    AbstractTextureType::Texture_2DArray);
  m_backbuffer.reset(static_cast<Texture*>(CreateTexture(cfg, "backbuffer").release()));
  m_backbuffer_fb.reset(
      static_cast<Framebuffer*>(CreateFramebuffer(m_backbuffer.get(), nullptr, {}).release()));
}
bool Gfx::BindBackbuffer(const ClearColor& clear_color)
{
  EnsureBackbuffer();
  SetAndClearFramebuffer(m_backbuffer_fb.get(), clear_color, 1.0f);
  return true;
}
void Gfx::PresentBackbuffer()
{
  if (s_worker_active.load())
  {
    // Worker: the frame goes to the page; retro_run hands it to RetroArch.
    wgpu_present(m_backbuffer ? m_backbuffer->GetId() : 0, 0);
    return;
  }
  wgpu_present(m_backbuffer ? m_backbuffer->GetId() : 0,
               g_get_frontend_framebuffer ? g_get_frontend_framebuffer() : 0);
  if (g_frontend_present && m_backbuffer)
    g_frontend_present(m_backbuffer->GetWidth(), m_backbuffer->GetHeight());
}
void Gfx::Flush()
{
  wgpu_flush();
}
void Gfx::WaitForGPUIdle()
{
  wgpu_flush();
}
SurfaceInfo Gfx::GetSurfaceInfo() const
{
  return {static_cast<u32>(std::max(1, g_surface_width)),
          static_cast<u32>(std::max(1, g_surface_height)), 1.0f, AbstractTextureFormat::RGBA8};
}

// ---------------------------------------------------------------------------
// Vertex manager
// ---------------------------------------------------------------------------
// Vertex, index and uniform data live in rings in wasm memory. Dolphin's vertex
// loader writes vertices and indices straight into them (ResetBuffer points it
// there), uniform blocks are copied in once, and at each submit the runtime
// writes every ring's dirty range to its GPU buffer with one writeBuffer that
// reads HEAPU8 directly. Draws only carry offsets, so nothing crosses into JS
// per draw except the batched commands. Positions only grow until a ring is
// full; then everything recorded so far is submitted (its data is written to
// the GPU first) and the ring starts over at 0.
namespace
{
enum Ring : int
{
  RING_VERTEX,
  RING_INDEX,
  RING_UNIFORM,
  RING_COUNT
};
// Dirty byte range of each ring since the last submit; the runtime reads it
// at submit and resets it (lo = ~0, hi = 0).
struct alignas(16) RingDirty
{
  u32 lo[RING_COUNT];
  u32 hi[RING_COUNT];
};
RingDirty s_ring_dirty = {{~0u, ~0u, ~0u}, {0, 0, 0}};
constexpr u32 RING_SIZE[RING_COUNT] = {VertexManagerBase::VERTEX_STREAM_BUFFER_SIZE,
                                       VertexManagerBase::INDEX_STREAM_BUFFER_SIZE, 8u << 20};
// Each uniform block is bound with this size at a dynamic offset (multiple of
// 256), so a block's offset + this must stay inside the ring.
constexpr u32 UBO_BIND_SIZE = 16384;
u8* s_ring[RING_COUNT] = {};
u32 s_ring_pos[RING_COUNT] = {};

// Last upload of each GX constants block (pixel, vertex, geometry): Dolphin
// marks a block dirty on any register write, often with the same values, so a
// block identical to its last upload just keeps its offset. Forgotten when the
// uniform ring starts over (the old data gets overwritten).
struct LastBlock
{
  std::vector<u8> data;
  u32 offset = 0;
  bool valid = false;
};
LastBlock s_last_block[3];
void ForgetUniformBlocks()
{
  for (LastBlock& b : s_last_block)
    b.valid = false;
}
bool UniformDedupe()
{
  static const bool on = WebGLDebugFlag("DOLPHIN_WEBGPU_UBO_DEDUPE", 1) != 0;
  return on;
}

void RingMark(int r, u32 lo, u32 hi)
{
  s_ring_dirty.lo[r] = std::min(s_ring_dirty.lo[r], lo);
  s_ring_dirty.hi[r] = std::max(s_ring_dirty.hi[r], hi);
}
}  // namespace

VertexManager::~VertexManager()
{
  // The runtime must not read the rings after they're freed.
  wgpu_flush();
  wgpu_set_rings(nullptr, nullptr, 0, nullptr, 0, nullptr, 0);
  for (u8*& r : s_ring)
  {
    std::free(r);
    r = nullptr;
  }
}

bool VertexManager::Initialize()
{
  if (!VertexManagerBase::Initialize())
    return false;
  for (int r = 0; r < RING_COUNT; r++)
  {
    if (!s_ring[r])
      s_ring[r] = static_cast<u8*>(std::aligned_alloc(256, RING_SIZE[r]));
    if (!s_ring[r])
    {
      PanicAlertFmt("WebGPU: failed to allocate the vertex/index/uniform rings");
      return false;
    }
    s_ring_pos[r] = 0;
  }
  ForgetUniformBlocks();
  s_ring_dirty = {{~0u, ~0u, ~0u}, {0, 0, 0}};
  wgpu_set_rings(&s_ring_dirty, s_ring[RING_VERTEX], RING_SIZE[RING_VERTEX], s_ring[RING_INDEX],
                 RING_SIZE[RING_INDEX], s_ring[RING_UNIFORM], RING_SIZE[RING_UNIFORM]);
  return true;
}

void VertexManager::ResetBuffer(u32 vertex_stride)
{
  // The base vertex is offset / stride, so the offset must be a multiple of the
  // stride (and of 4 for writeBuffer).
  const u32 align = vertex_stride % 4 ? vertex_stride * 4 : std::max(vertex_stride, 4u);
  u32 voff = Common::AlignUp(s_ring_pos[RING_VERTEX], align);
  u32 ioff = Common::AlignUp(s_ring_pos[RING_INDEX], 4);
  // Room for the largest possible batch (as Vulkan's stream buffer reserves).
  if (voff + MAXVBUFFERSIZE + 64 > RING_SIZE[RING_VERTEX] ||
      ioff + MAXIBUFFERSIZE * sizeof(u16) + 64 > RING_SIZE[RING_INDEX])
  {
    // Nothing is committed and undrawn here, so both rings can start over.
    wgpu_flush();
    s_ring_pos[RING_VERTEX] = s_ring_pos[RING_INDEX] = 0;
    voff = ioff = 0;
  }
  m_vertex_start = voff;
  m_index_start = ioff;
  m_base_buffer_pointer = s_ring[RING_VERTEX] + voff;
  m_cur_buffer_pointer = m_base_buffer_pointer;
  m_end_buffer_pointer = s_ring[RING_VERTEX] + RING_SIZE[RING_VERTEX];
  m_index_generator.Start(reinterpret_cast<u16*>(s_ring[RING_INDEX] + ioff));
}

void VertexManager::CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices,
                                 u32* out_base_vertex, u32* out_base_index)
{
  const u32 vbytes = num_vertices * vertex_stride;
  const u32 vend = m_vertex_start + Common::AlignUp(vbytes, 4u);
  if (vbytes)
    RingMark(RING_VERTEX, m_vertex_start, vend);
  s_ring_pos[RING_VERTEX] = std::max(s_ring_pos[RING_VERTEX], vend);
  *out_base_vertex = vertex_stride ? m_vertex_start / vertex_stride : 0;

  const u32 iend = m_index_start + Common::AlignUp(num_indices * static_cast<u32>(sizeof(u16)), 4u);
  if (num_indices)
    RingMark(RING_INDEX, m_index_start, iend);
  s_ring_pos[RING_INDEX] = std::max(s_ring_pos[RING_INDEX], iend);
  *out_base_index = m_index_start / sizeof(u16);
}

// Returns a 256-aligned offset in the uniform ring for a block of `size` bytes.
u32 VertexManager::UniformAlloc(u32 size)
{
  const u32 off = Common::AlignUp(s_ring_pos[RING_UNIFORM], 256u);
  s_ring_pos[RING_UNIFORM] = off + Common::AlignUp(size, 4u);
  return off;
}

void VertexManager::UploadUniformBlock(int slot, const void* data, u32 size)
{
  LastBlock* last = slot < 3 && UniformDedupe() ? &s_last_block[slot] : nullptr;
  if (last && last->valid && last->data.size() == size && std::memcmp(last->data.data(), data, size) == 0)
  {
    wgpu_ubo(slot, last->offset);  // same data: point at the previous upload
    return;
  }
  const u32 off = UniformAlloc(size);
  std::memcpy(s_ring[RING_UNIFORM] + off, data, size);
  RingMark(RING_UNIFORM, off, off + Common::AlignUp(size, 4u));
  wgpu_ubo(slot, off);
  if (last)
  {
    last->data.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
    last->offset = off;
    last->valid = true;
  }
}

void VertexManager::UploadUniforms()
{
  auto& system = Core::System::GetInstance();
  auto& vsm = system.GetVertexShaderManager();
  auto& gsm = system.GetGeometryShaderManager();
  auto& psm = system.GetPixelShaderManager();
  if (!psm.dirty && !vsm.dirty && !gsm.dirty)
    return;
  // Room for all three blocks. When the ring is full, submit and start over;
  // the blocks still bound point at data the next writes would overwrite, so
  // upload all three again.
  if (Common::AlignUp(s_ring_pos[RING_UNIFORM], 256u) + 3 * UBO_BIND_SIZE >
      RING_SIZE[RING_UNIFORM])
  {
    wgpu_flush();
    s_ring_pos[RING_UNIFORM] = 0;
    ForgetUniformBlocks();
    psm.dirty = vsm.dirty = gsm.dirty = true;
  }
  static_assert(sizeof(psm.constants) <= UBO_BIND_SIZE && sizeof(vsm.constants) <= UBO_BIND_SIZE &&
                sizeof(gsm.constants) <= UBO_BIND_SIZE);
  if (psm.dirty)
  {
    UploadUniformBlock(0, &psm.constants, sizeof(psm.constants));
    psm.dirty = false;
  }
  if (vsm.dirty)
  {
    UploadUniformBlock(1, &vsm.constants, sizeof(vsm.constants));
    vsm.dirty = false;
  }
  if (gsm.dirty)
  {
    UploadUniformBlock(2, &gsm.constants, sizeof(gsm.constants));
    gsm.dirty = false;
  }
}
// Palette conversion: WebGPU has no texel buffers, so palettes go into rows of
// an r16uint texture bound at slot 0; the offset is in texels (row * 256).
bool VertexManager::UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                      u32* out_offset)
{
  if (format != TexelBufferFormat::TEXEL_BUFFER_FORMAT_R16_UINT || data_size > 512)
    return false;
  const int off = wgpu_palette_upload(data, static_cast<int>(data_size));
  if (off < 0)
    return false;
  *out_offset = static_cast<u32>(off);
  return true;
}

void VertexManager::UploadUtilityUniforms(const void* uniforms, u32 uniforms_size)
{
  InvalidateConstants();
  if (uniforms_size > UBO_BIND_SIZE)
  {
    ERROR_LOG_FMT(VIDEO, "WebGPU: utility uniforms too large ({} bytes)", uniforms_size);
    uniforms_size = UBO_BIND_SIZE;
  }
  if (Common::AlignUp(s_ring_pos[RING_UNIFORM], 256u) + UBO_BIND_SIZE > RING_SIZE[RING_UNIFORM])
  {
    wgpu_flush();
    s_ring_pos[RING_UNIFORM] = 0;
    ForgetUniformBlocks();
  }
  UploadUniformBlock(3, uniforms, uniforms_size);
}

// ---------------------------------------------------------------------------
// Backend
// ---------------------------------------------------------------------------
void VideoBackend::InitBackendInfo(const WindowSystemInfo&)
{
  auto& b = g_backend_info;
  b.api_type = APIType::Metal;  // same GLSL conventions as the Metal backend
  b.MaxTextureSize = 8192;
  b.bUsesLowerLeftOrigin = false;
  b.bSupportsExclusiveFullscreen = false;
  b.bSupportsDualSourceBlend = IsReady() && wgpu_feature(0);
  // Strip topologies always restart at 0xFFFF in WebGPU (uint16 indices), so
  // the index generator can emit strips instead of lists.
  b.bSupportsPrimitiveRestart = WebGLDebugFlag("DOLPHIN_WEBGPU_PRIMRESTART", 1) != 0;
  b.bSupportsGeometryShaders = false;
  b.bSupportsComputeShaders = false;
  b.bSupports3DVision = false;
  b.bSupportsEarlyZ = true;
  b.bSupportsBindingLayout = true;
  b.bSupportsBBox = false;
  b.bSupportsGSInstancing = false;
  b.bSupportsPostProcessing = true;
  b.bSupportsPaletteConversion = true;
  b.bSupportsClipControl = true;
  b.bSupportsSSAA = false;
  b.bSupportsFragmentStoresAndAtomics = false;
  b.bSupportsReversedDepthRange = false;
  b.bSupportsLogicOp = false;
  b.bSupportsMultithreading = false;
  b.bSupportsGPUTextureDecoding = false;
  b.bSupportsCopyToVram = true;
  b.bSupportsBitfield = true;
  b.bSupportsDynamicSamplerIndexing = false;
  b.bSupportsFramebufferFetch = false;
  b.bSupportsBackgroundCompiling = false;
  b.bSupportsLargePoints = false;
  b.bSupportsPartialDepthCopies = true;
  b.bSupportsDepthReadback = true;
  b.bSupportsShaderBinaries = false;
  b.bSupportsPipelineCacheData = false;
  b.bSupportsCoarseDerivatives = false;
  b.bSupportsTextureQueryLevels = true;
  b.bSupportsLodBiasInSampler = false;
  b.bSupportsSettingObjectNames = false;
  b.bSupportsPartialMultisampleResolve = false;
  b.bSupportsDynamicVertexLoader = false;
  b.bSupportsVSLinePointExpand = false;
  b.bLogicOpViaFramebufferCopy = WebGLDebugFlag("DOLPHIN_WEBGPU_LOGICOP", 0) != 0;
  // Depth clamp needs unclipped depth (depth-clip-control) and clip distances
  // in shaders (clip-distances). Opt-in until it's been tried on real games.
  b.bSupportsDepthClamp = IsReady() && WebGLDebugFlag("DOLPHIN_WEBGPU_DEPTHCLAMP", 0) != 0 &&
                          wgpu_feature(3) && wgpu_feature(4);
  b.bSupportsST3CTextures = IsReady() && wgpu_feature(2);
  b.bSupportsBPTCTextures = b.bSupportsST3CTextures;
  b.bSupportsHDROutput = false;
  b.Adapters.clear();
  b.AAModes = {1};
}

bool VideoBackend::Initialize(const WindowSystemInfo& wsi)
{
  Kick();
  if (!IsReady())
  {
    PanicAlertFmt("WebGPU is not available (device not ready). Reload with WebGPU off.");
    return false;
  }
  InitBackendInfo(wsi);
  UpdateActiveConfig();
  return InitializeShared(std::make_unique<Gfx>(), std::make_unique<VertexManager>(),
                          std::make_unique<Null::PerfQuery>(),
                          std::make_unique<Null::NullBoundingBox>());
}
void VideoBackend::Shutdown()
{
  ShutdownShared();
  wgpu_flush();
}
// Defined last: static initializers run in order, and this one uses the
// worker globals above.
// Device creation is asynchronous; start it while the page is still loading the
// game so it's ready when the backend initializes.
namespace
{
struct AutoKick
{
  AutoKick()
  {
    // With the GPU worker the device is created in the worker instead.
    if (WebGLDebugFlag("DOLPHIN_WEBGPU", 0) == 0)
      return;
    if (WantGpuWorker())
      SpawnGpuWorker();
    else
      Kick();
  }
} s_auto_kick;
}  // namespace
}  // namespace WGPU
