// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/GL/GLUtil.h"

#include "Common/GL/GLContext.h"
#include "Common/Logging/Log.h"

namespace GLUtil
{
GLuint CompileProgram(const std::string& vertexShader, const std::string& fragmentShader)
{
  // generate objects
  GLuint vertexShaderID = glCreateShader(GL_VERTEX_SHADER);
  GLuint fragmentShaderID = glCreateShader(GL_FRAGMENT_SHADER);
  GLuint programID = glCreateProgram();

  // compile vertex shader
  const char* shader = vertexShader.c_str();
  glShaderSource(vertexShaderID, 1, &shader, nullptr);
  glCompileShader(vertexShaderID);
#if defined(_DEBUG) || defined(DEBUGFAST)
  GLint Result = GL_FALSE;
  char stringBuffer[1024];
  GLsizei stringBufferUsage = 0;
  glGetShaderiv(vertexShaderID, GL_COMPILE_STATUS, &Result);
  glGetShaderInfoLog(vertexShaderID, 1024, &stringBufferUsage, stringBuffer);

  if (Result && stringBufferUsage)
  {
    ERROR_LOG_FMT(VIDEO, "GLSL vertex shader warnings:\n{}{}", stringBuffer, vertexShader);
  }
  else if (!Result)
  {
    ERROR_LOG_FMT(VIDEO, "GLSL vertex shader error:\n{}{}", stringBuffer, vertexShader);
  }
  else
  {
    INFO_LOG_FMT(VIDEO, "GLSL vertex shader compiled:\n{}", vertexShader);
  }

  bool shader_errors = !Result;
#endif

  // compile fragment shader
  shader = fragmentShader.c_str();
  glShaderSource(fragmentShaderID, 1, &shader, nullptr);
  glCompileShader(fragmentShaderID);
#if defined(_DEBUG) || defined(DEBUGFAST)
  glGetShaderiv(fragmentShaderID, GL_COMPILE_STATUS, &Result);
  glGetShaderInfoLog(fragmentShaderID, 1024, &stringBufferUsage, stringBuffer);

  if (Result && stringBufferUsage)
  {
    ERROR_LOG_FMT(VIDEO, "GLSL fragment shader warnings:\n{}{}", stringBuffer, fragmentShader);
  }
  else if (!Result)
  {
    ERROR_LOG_FMT(VIDEO, "GLSL fragment shader error:\n{}{}", stringBuffer, fragmentShader);
  }
  else
  {
    INFO_LOG_FMT(VIDEO, "GLSL fragment shader compiled:\n{}", fragmentShader);
  }

  shader_errors |= !Result;
#endif

  // link them
  glAttachShader(programID, vertexShaderID);
  glAttachShader(programID, fragmentShaderID);
  glLinkProgram(programID);
#if defined(_DEBUG) || defined(DEBUGFAST)
  glGetProgramiv(programID, GL_LINK_STATUS, &Result);
  glGetProgramInfoLog(programID, 1024, &stringBufferUsage, stringBuffer);

  if (Result && stringBufferUsage)
  {
    ERROR_LOG_FMT(VIDEO, "GLSL linker warnings:\n{}{}{}", stringBuffer, vertexShader,
                  fragmentShader);
  }
  else if (!Result && !shader_errors)
  {
    ERROR_LOG_FMT(VIDEO, "GLSL linker error:\n{}{}{}", stringBuffer, vertexShader, fragmentShader);
  }
#endif

  // cleanup
  glDeleteShader(vertexShaderID);
  glDeleteShader(fragmentShaderID);

  return programID;
}

void EnablePrimitiveRestart(const GLContext* context)
{
  constexpr GLuint PRIMITIVE_RESTART_INDEX = 65535;

  if (context->IsGLES())
  {
    glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
  }
  else
  {
    if (GLExtensions::Version() >= 310)
    {
      glEnable(GL_PRIMITIVE_RESTART);
      glPrimitiveRestartIndex(PRIMITIVE_RESTART_INDEX);
    }
    else
    {
      glEnableClientState(GL_PRIMITIVE_RESTART_NV);
      glPrimitiveRestartIndexNV(PRIMITIVE_RESTART_INDEX);
    }
  }
}
}  // namespace GLUtil

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

EM_JS(int, dolphin_debug_flag, (const char* name, int def), {
  var n = UTF8ToString(name);
  var v = globalThis[n];
  // WebGPU is the default wherever the browser has it; DOLPHIN_WEBGPU = 0
  // forces WebGL.
  if (v === undefined && n === "DOLPHIN_WEBGPU")
    return (typeof navigator !== "undefined" && navigator.gpu) ? 1 : def;
  // Frame pipelining is the default on desktops with 8+ threads (where it
  // measured faster); off on phones and smaller machines.
  if (v === undefined && n === "DOLPHIN_PIPELINE_FRAMES" && typeof navigator !== "undefined") {
    var mobile = (navigator.userAgentData && navigator.userAgentData.mobile) ||
                 /Android|iPhone|iPad|Mobile/i.test(navigator.userAgent || "");
    return (!mobile && (navigator.hardwareConcurrency | 0) >= 8) ? 1 : def;
  }
  return v === undefined ? def : (v | 0);
});
int WebGLDebugFlag(const char* name, int def)
{
  return dolphin_debug_flag(name, def);
}
EM_JS(void, dolphin_trace_line, (const char* line), { console.log("[gltrace] " + UTF8ToString(line >>> 0)); });
static unsigned s_trace_event = 0;
bool WebGLTraceActive()
{
  static const int from = WebGLDebugFlag("DOLPHIN_GL_TRACE_FROM", -1);
  static const int count = WebGLDebugFlag("DOLPHIN_GL_TRACE_COUNT", 300);
  const unsigned n = s_trace_event++;
  return from >= 0 && n >= static_cast<unsigned>(from) && n < static_cast<unsigned>(from + count);
}
void WebGLTrace(const char* line)
{
  dolphin_trace_line(line);
}
// WebGL call filter, installed on the context object so every caller (Dolphin
// and the RetroArch frontend) goes through it. In Chrome each WebGL call costs a
// fixed amount in the GPU process, regardless of size, so fewer calls is what
// matters.
//  - dedup: state calls that set what's already set are dropped (binds, enable/
//    disable, blend/depth/scissor/viewport state). Element-array bindings are
//    tracked per VAO; deleting an object forgets the bindings that used it.
//  - batch: after a draw, following calls are recorded instead of executed.
//    Vertex and index uploads to Dolphin's stream buffers are appended to JS
//    staging arrays; each draw is rewritten to point at its data there (WebGL
//    has no base-vertex draws, so indices are rebased on the CPU and widened to
//    32 bits). On flush the staged data goes up in one bufferSubData each and the
//    recorded calls are replayed in order. Any call not on the record list
//    (queries, texture uploads, deletes, readbacks ...) flushes first, so
//    ordering is preserved.
EM_JS(void, dolphin_webgl_install_call_filter, (int dedup, int batch), {
  if (!GLctx || GLctx.__dolphinFilter) return;
  var gl = GLctx;
  gl.__dolphinFilter = true;
  var ARRAY = 0x8892, ELEMENT = 0x8893, USHORT = 0x1403, UINT = 0x1405;
  var raw = {}, names = [];
  for (var p = gl; p && p !== Object.prototype; p = Object.getPrototypeOf(p)) {
    Object.getOwnPropertyNames(p).forEach(function(k) {
      if (k === 'constructor' || k in raw) return;
      var d = Object.getOwnPropertyDescriptor(p, k);
      if (!d || typeof d.value !== 'function') return;
      raw[k] = d.value.bind(gl);
      names.push(k);
    });
  }
  // ---- executed-state layer (tracking + dedup) ----
  var ex = {};
  names.forEach(function(k) { ex[k] = raw[k]; });
  var bound = {}, vao = null, elem = new Map(), unit = -1, st = {}, tex = new Map(), smp = new Map(),
      prog, strides = new Map();
  ex.bindBuffer = function(t, b) {
    b = b || null;
    if (t === ELEMENT) { if (dedup && elem.has(vao) && elem.get(vao) === b) return; elem.set(vao, b); }
    else { if (dedup && (t in bound) && bound[t] === b) return; bound[t] = b; }
    raw.bindBuffer(t, b);
  };
  // Indexed bindings (uniform buffer ranges): a rebind of the same range is
  // dropped; the generic binding it would also set is set with bindBuffer.
  var ranges = new Map();
  function rangeSame(t, i, b, o, s) {
    var k = t * 64 + i, r = ranges.get(k);
    if (dedup && r && r[0] === b && r[1] === o && r[2] === s) {
      if (bound[t] !== b) { bound[t] = b; raw.bindBuffer(t, b); }
      return true;
    }
    ranges.set(k, [b, o, s]); bound[t] = b;
    return false;
  }
  ex.bindBufferRange = function(t, i, b, o, s) { b = b || null; if (!rangeSame(t, i, b, o, s)) raw.bindBufferRange(t, i, b, o, s); };
  ex.bindBufferBase = function(t, i, b) { b = b || null; if (!rangeSame(t, i, b, -1, -1)) raw.bindBufferBase(t, i, b); };
  ex.bindVertexArray = function(v) { v = v || null; if (dedup && v === vao) return; vao = v; raw.bindVertexArray(v); };
  // Vertex stride per VAO (needed to rebase indices): the common stride of the
  // enabled attributes, 0 if none, -1 if they differ. Stride 0 in a pointer call
  // means tightly packed.
  var attrs = new Map();
  function attrOf(i) { if (!attrs.has(vao)) attrs.set(vao, new Map()); var m = attrs.get(vao); if (!m.has(i)) m.set(i, { s: 0, en: false }); return m.get(i); }
  function restride() {
    var m = attrs.get(vao), r = 0;
    if (m) m.forEach(function(a) { if (a.en) r = (r === 0 || r === a.s) ? a.s : -1; });
    strides.set(vao, r);
  }
  function tsize(t) { return (t === 0x1400 || t === 0x1401) ? 1 : (t === 0x1402 || t === 0x1403 || t === 0x140B) ? 2 : 4; }
  ex.vertexAttribPointer = function(i, n, t, nm, s, o) { attrOf(i).s = s || n * tsize(t); restride(); raw.vertexAttribPointer(i, n, t, nm, s, o); };
  ex.vertexAttribIPointer = function(i, n, t, s, o) { attrOf(i).s = s || n * tsize(t); restride(); raw.vertexAttribIPointer(i, n, t, s, o); };
  ex.enableVertexAttribArray = function(i) { attrOf(i).en = true; restride(); raw.enableVertexAttribArray(i); };
  ex.disableVertexAttribArray = function(i) { attrOf(i).en = false; restride(); raw.disableVertexAttribArray(i); };
  ex.createVertexArray = function() { var v = raw.createVertexArray(); elem.set(v, null); strides.set(v, 0); return v; };
  function dropValue2(m, o) { m.forEach(function(v, k) { if (v[0] === o) m.delete(k); }); }
  function dropValue(m, o) { m.forEach(function(v, k) { if (v === o) m.delete(k); }); }
  ex.deleteBuffer = function(o) {
    dropValue2(ranges, o);
    for (var t in bound) if (bound[t] === o) bound[t] = null;
    elem.forEach(function(v, k) { if (v === o) { if (k === vao) elem.set(k, null); else elem.delete(k); } });
    raw.deleteBuffer(o);
  };
  ex.deleteTexture = function(o) { dropValue(tex, o); raw.deleteTexture(o); };
  ex.deleteSampler = function(o) { dropValue(smp, o); raw.deleteSampler(o); };
  ex.deleteProgram = function(o) { if (o === prog) prog = undefined; raw.deleteProgram(o); };
  ex.deleteVertexArray = function(v) { elem.delete(v); strides.delete(v); attrs.delete(v); if (v === vao) vao = null; raw.deleteVertexArray(v); };
  ex.activeTexture = function(u) { if (dedup && u === unit) return; unit = u; raw.activeTexture(u); };
  ex.bindTexture = function(t, o) {
    o = o || null;
    if (unit < 0) return raw.bindTexture(t, o);
    var k = unit * 65536 + t;
    if (dedup && tex.has(k) && tex.get(k) === o) return;
    tex.set(k, o); raw.bindTexture(t, o);
  };
  ex.bindSampler = function(u, o) { o = o || null; if (dedup && smp.has(u) && smp.get(u) === o) return; smp.set(u, o); raw.bindSampler(u, o); };
  ex.useProgram = function(o) { o = o || null; if (dedup && o === prog) return; prog = o; raw.useProgram(o); };
  ex.enable = function(c) { var k = 'e' + c; if (dedup && st[k] === 1) return; st[k] = 1; raw.enable(c); };
  ex.disable = function(c) { var k = 'e' + c; if (dedup && st[k] === 0) return; st[k] = 0; raw.disable(c); };
  ['colorMask', 'blendEquationSeparate', 'blendFuncSeparate', 'blendColor', 'depthFunc', 'depthMask', 'depthRange',
   'scissor', 'viewport', 'cullFace', 'frontFace', 'polygonOffset', 'clearColor', 'clearDepth', 'clearStencil'].forEach(function(k) {
    var f = raw[k];
    ex[k] = function() {
      var v = Array.prototype.join.call(arguments, ',');
      if (dedup && st[k] === v) return;
      st[k] = v; f.apply(null, arguments);
    };
  });
  ex.blendEquation = function(m) { delete st.blendEquationSeparate; raw.blendEquation(m); };
  ex.blendFunc = function(a, b) { delete st.blendFuncSeparate; raw.blendFunc(a, b); };

  if (!batch) {
    names.forEach(function(k) { if (ex[k] !== raw[k]) gl[k] = ex[k]; });
    return;
  }

  // ---- recording layer ----
  var REC = ['bindBufferRange', 'bindBufferBase', 'useProgram', 'bindTexture', 'activeTexture', 'bindSampler',
             'enable', 'disable', 'colorMask', 'blendEquationSeparate', 'blendFuncSeparate', 'blendEquation', 'blendFunc',
             'blendColor', 'depthFunc', 'depthMask', 'depthRange', 'scissor', 'viewport', 'cullFace', 'frontFace',
             'polygonOffset', 'stencilFunc', 'stencilOp', 'stencilMask', 'stencilFuncSeparate', 'stencilOpSeparate',
             'stencilMaskSeparate', 'clear', 'clearColor', 'clearDepth', 'clearStencil', 'bindFramebuffer'];
  var VCAP = 16 << 20, ICAP = (8 << 20) / 4 - 300000, MAXDRAWS = 4096;
  var rec = false, cmds = [], vbo = null, ibo = null;
  var vtx = new Uint8Array(1 << 20), vtxLen = 0, idx = new Uint32Array(1 << 18), idxLen = 0;
  var misc = new Uint8Array(1 << 18), miscLen = 0;
  var pend = -1, pendLen = 0, base = -1, lastIdx = null, lastVtx = null, nDraws = 0;
  var lvao = null, larray = null, lelem = new Map();
  var stats = gl.__dolphinBatchStats = { flushes: 0, recorded: 0, immediate: 0, uploads: 0, by: {} };

  function reset() { vtxLen = idxLen = miscLen = 0; pend = -1; base = -1; nDraws = 0; lelem.clear(); }
  function grow(a, n) { var c = a.length; while (c < n) c *= 2; var b = new a.constructor(c); b.set(a); return b; }
  function bytesOf(src, so, len) {
    if (so === undefined) return new Uint8Array(src.buffer, src.byteOffset, src.byteLength);
    var e = src.BYTES_PER_ELEMENT || 1;
    if (len === undefined) len = src.length - so;
    return new Uint8Array(src.buffer, src.byteOffset + so * e, len * e);
  }
  function flush() {
    rec = false;
    if (!cmds.length) { reset(); return; }
    var c = cmds; cmds = [];
    stats.flushes++;
    if (idxLen || vtxLen) {
      var pv = vao, pa = (ARRAY in bound) ? bound[ARRAY] : null;
      if (idxLen) { ex.bindVertexArray(null); ex.bindBuffer(ELEMENT, ibo); raw.bufferSubData(ELEMENT, 0, idx, 0, idxLen); stats.uploads++; }
      if (vtxLen) { ex.bindBuffer(ARRAY, vbo); raw.bufferSubData(ARRAY, 0, vtx, 0, vtxLen); stats.uploads++; }
      ex.bindBuffer(ARRAY, pa); ex.bindVertexArray(pv);
    }
    for (var i = 0; i < c.length; i += 2) c[i].apply(null, c[i + 1]);
    reset();
  }
  function lelemOf(v) { return lelem.has(v) ? lelem.get(v) : (elem.has(v) ? elem.get(v) : undefined); }
  // Vertex base for the next recorded draw, or -1 if it can't be recorded.
  function drawBase() {
    var s = strides.has(lvao) ? strides.get(lvao) : 0;
    if (s < 0) return -1;
    if (pend >= 0) {
      if (s === 0) { pend = -1; return (base = 0); }
      var at = Math.ceil(pend / s) * s;
      if (at !== pend) { if (at + pendLen > vtx.length) vtx = grow(vtx, at + pendLen); vtx.copyWithin(at, pend, pend + pendLen); vtxLen = at + pendLen; }
      pend = -1;
      return (base = at / s);
    }
    if (s === 0) return 0;
    if (base < 0 && lastVtx) {
      // Same data drawn again (e.g. a second pass) after it was uploaded outside
      // this run: stage it again.
      if (vtxLen + lastVtx.length + 64 > VCAP) return -1;
      var at2 = (vtxLen + 3) & ~3;
      if (at2 + lastVtx.length > vtx.length) vtx = grow(vtx, at2 + lastVtx.length);
      vtx.set(lastVtx, at2); pend = at2; pendLen = lastVtx.length; vtxLen = at2 + lastVtx.length;
      return drawBase();
    }
    return base;
  }
  names.forEach(function(k) {
    var e = ex[k];
    if (REC.indexOf(k) >= 0) {
      gl[k] = function() {
        if (!rec) return e.apply(null, arguments);
        if ((k === 'bindBufferRange' || k === 'bindBufferBase') && arguments[0] === ARRAY) larray = arguments[2] || null;
        cmds.push(e, Array.prototype.slice.call(arguments));
      };
    } else {
      gl[k] = function() { if (rec) { if (cmds.length) { var kk = k === 'getParameter' ? 'gp' + arguments[0] : k; stats.by[kk] = (stats.by[kk] || 0) + 1; } flush(); } return e.apply(null, arguments); };
    }
  });
  gl.bindVertexArray = function(v) {
    if (!rec) return ex.bindVertexArray(v);
    lvao = v || null; cmds.push(ex.bindVertexArray, [lvao]);
  };
  gl.bindBuffer = function(t, b) {
    if (!rec) return ex.bindBuffer(t, b);
    b = b || null;
    if (t === ELEMENT) lelem.set(lvao, b); else if (t === ARRAY) larray = b;
    cmds.push(ex.bindBuffer, [t, b]);
  };
  gl.bufferSubData = function(t, off, src, so, len) {
    if (!rec) {
      if (off === 0 && vbo && t === ARRAY && bound[ARRAY] === vbo) { lastVtx = bytesOf(src, so, len).slice(); base = -1; }
      else if (off === 0 && ibo && t === ELEMENT && elem.get(vao) === ibo) { var bb = bytesOf(src, so, len); lastIdx = new Uint16Array(bb.slice(0, bb.length & ~1).buffer); }
      return raw.bufferSubData.apply(null, arguments);
    }
    var by = bytesOf(src, so, len);
    if (off === 0 && vbo && t === ARRAY && larray === vbo) {
      if (vtxLen + by.length + 64 > VCAP || idxLen > ICAP || nDraws >= MAXDRAWS) { flush(); return raw.bufferSubData.apply(null, arguments); }
      var at = (vtxLen + 3) & ~3;
      if (at + by.length > vtx.length) vtx = grow(vtx, at + by.length);
      vtx.set(by, at); pend = at; pendLen = by.length; vtxLen = at + by.length;
      lastVtx = by.slice();
      return;
    }
    if (off === 0 && ibo && t === ELEMENT && lelemOf(lvao) === ibo && !(by.length & 1)) {
      if (idxLen > ICAP || nDraws >= MAXDRAWS) { flush(); return raw.bufferSubData.apply(null, arguments); }
      lastIdx = new Uint16Array(by.slice().buffer);
      return;
    }
    var at2 = (miscLen + 15) & ~15;
    if (at2 + by.length > misc.length) misc = grow(misc, at2 + by.length);
    misc.set(by, at2); miscLen = at2 + by.length;
    cmds.push(raw.bufferSubData, [t, off, misc.subarray(at2, at2 + by.length)]);
  };
  gl.drawElements = function(m, n, type, off) {
    if (!rec) return ex.drawElements(m, n, type, off);
    var b = (type === USHORT && lastIdx && !(off & 1)) ? drawBase() : -1;
    if (b < 0 || (off >> 1) + n > lastIdx.length) { var why = type !== USHORT ? 'type' : !lastIdx ? 'noidx' : (off & 1) ? 'odd' : b < 0 ? ('base' + (strides.has(lvao) ? strides.get(lvao) : 'none') + (pend >= 0 ? 'p' : '')) : 'len'; stats.by[why] = (stats.by[why] || 0) + 1; flush(); stats.immediate++; return raw.drawElements(m, n, type, off); }
    if (idxLen + n > idx.length) idx = grow(idx, idxLen + n);
    var s = off >> 1, o = idxLen;
    for (var i = 0; i < n; i++) { var v = lastIdx[s + i]; idx[o + i] = v === 0xFFFF ? 0xFFFFFFFF : v + b; }
    idxLen += n; nDraws++; stats.recorded++;
    cmds.push(raw.drawElements, [m, n, UINT, o * 4]);
  };
  gl.drawArrays = function(m, first, n) {
    if (!rec) return ex.drawArrays(m, first, n);
    var b = drawBase();
    if (b < 0) { stats.by.arr = (stats.by.arr || 0) + 1; flush(); stats.immediate++; return raw.drawArrays(m, first, n); }
    nDraws++; stats.recorded++;
    cmds.push(raw.drawArrays, [m, first + b, n]);
  };
  var getParameter = gl.getParameter;
  gl.getParameter = function(pn) {
    if (pn === 0x8895) { var e2 = rec ? lelemOf(lvao) : (elem.has(vao) ? elem.get(vao) : undefined); if (e2 !== undefined) return e2; }
    else if (pn === 0x8894) { var a2 = rec ? larray : bound[ARRAY]; if (a2 !== undefined) return a2; }
    else if (pn === 0x85B5) return rec ? lvao : vao;
    return getParameter.apply(null, arguments);
  };
  gl.__dolphinBatchBegin = function() {
    if (rec) return;
    rec = true; lvao = vao; larray = (ARRAY in bound) ? bound[ARRAY] : null; lelem.clear();
  };
  gl.__dolphinBatchFlush = flush;
  gl.__dolphinSetStream = function(v, i) { vbo = v || null; ibo = i || null; };
});
EM_JS(void, dolphin_webgl_batch_begin, (), { if (GLctx && GLctx.__dolphinBatchBegin) GLctx.__dolphinBatchBegin(); });
EM_JS(void, dolphin_webgl_batch_flush, (), { if (GLctx && GLctx.__dolphinBatchFlush) GLctx.__dolphinBatchFlush(); });
EM_JS(void, dolphin_webgl_set_stream, (unsigned v, unsigned i), {
  if (GLctx && GLctx.__dolphinSetStream) GLctx.__dolphinSetStream(GL.buffers[v], GL.buffers[i]);
});
static bool s_webgl_batch = false;
void WebGLInstallCallFilter(bool dedup, bool batch)
{
  s_webgl_batch = batch;
  dolphin_webgl_install_call_filter(dedup, batch);
}
void WebGLSetStreamBuffers(GLuint vertex_buffer, GLuint index_buffer)
{
  dolphin_webgl_set_stream(vertex_buffer, index_buffer);
}
void WebGLBatchBegin()
{
  if (s_webgl_batch)
    dolphin_webgl_batch_begin();
}
void WebGLBatchFlush()
{
  if (s_webgl_batch)
    dolphin_webgl_batch_flush();
}
#endif
