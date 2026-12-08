// WebGPU backend runtime for Dolphin (browser side). Evaluated once with `env`:
//   env.heap()  -> current HEAPU8      env.gl() -> current WebGL context (RetroArch's)
//   env.GL      -> Emscripten GL object tables    env.str(ptr) -> UTF8ToString
//   env.nagaGlue / env.nagaB64 -> naga (GLSL -> WGSL translator) glue + wasm
// The C++ side (WGPUBackend.cpp) talks to the returned object `W` through small
// EM_JS stubs; objects are referred to by integer ids.
'use strict';
var W = {};
var dev = null, queue = null, state = 0, feats = {}, nerr = 0;
var O = [null], freeIds = [];
// Object ids are reused after their object is destroyed (the table would
// otherwise grow for as long as the game runs: the texture cache and EFB
// copies create and drop textures constantly).
function put(o) {
  if (freeIds.length) { var id = freeIds.pop(); O[id] = o; return id; }
  O.push(o); return O.length - 1;
}
function drop(id) { if (id > 0 && O[id]) { O[id] = null; freeIds.push(id); } }
function H() { return env.heap(); }
function log() { console.log.apply(console, ['[wgpu]'].concat([].slice.call(arguments))); }
function err() { if (nerr++ < 200) console.error.apply(console, ['[wgpu]'].concat([].slice.call(arguments))); }
function align(v, a) { return Math.ceil(v / a) * a; }

// ---------------- naga ----------------
var naga = null, nagaWasm = null;
function nagaBytes() {
  if (!nagaWasm) {
    var s = atob(env.nagaB64), b = new Uint8Array(s.length);
    for (var i = 0; i < s.length; i++) b[i] = s.charCodeAt(i);
    nagaWasm = b;
  }
  return nagaWasm;
}
function initNaga() {
  if (naga) return;
  var glue = (new Function(env.nagaGlue + '\nreturn {initSync: initSync, parseGlsl: parseGlsl, validate: validate, writeWgsl: writeWgsl};'))();
  glue.initSync({ module: nagaBytes() });
  naga = glue;
}
function bump(k) { stats[k] = (stats[k] || 0) + 1; }

// ---------------- device ----------------
var WANT = ['dual-source-blending', 'float32-filterable', 'texture-compression-bc', 'depth32float-stencil8',
            'depth-clip-control', 'clip-distances'];
W.kick = function() {
  if (W._kicked) return;
  W._kicked = true;
  try { initNaga(); } catch (e) { state = -1; err('naga init failed', e); return; }
  try { cacheInit(); } catch (e) { err('shader cache init failed', e); }
  if (!navigator.gpu) { state = -1; err('navigator.gpu missing'); return; }
  navigator.gpu.requestAdapter({ powerPreference: 'high-performance' }).then(function(a) {
    if (!a) throw new Error('no WebGPU adapter');
    var want = WANT.filter(function(f) { return a.features.has(f); });
    want.forEach(function(f) { feats[f] = true; });
    return a.requestDevice({ requiredFeatures: want,
      requiredLimits: { maxUniformBufferBindingSize: Math.min(65536, a.limits.maxUniformBufferBindingSize) } });
  }).then(function(d) {
    dev = d; queue = d.queue;
    d.lost.then(function(i) { err('device lost:', i.message); });
    d.onuncapturederror = function(e) { err(e.error.message); };
    setup();
    state = 1;
    log('device ready; features:', Object.keys(feats).join(','));
  }).catch(function(e) { state = -1; err('init failed', e); });
};
W.state = function() { return state; };
var FEATURE_IDS = ['dual-source-blending', 'float32-filterable', 'texture-compression-bc', 'depth-clip-control', 'clip-distances'];
W.feature = function(i) { return feats[FEATURE_IDS[i]] ? 1 : 0; };
// Same decision as the C++ side (bSupportsDepthClamp): opt-in, both features.
function depthClampOn() { return (globalThis.DOLPHIN_WEBGPU_DEPTHCLAMP | 0) !== 0 && !!feats['depth-clip-control'] && !!feats['clip-distances']; }

// ---------------- formats (AbstractTextureFormat order) ----------------
var FMT = [
  { name: 'rgba8unorm', bytes: 4 }, { name: 'bgra8unorm', bytes: 4 }, { name: 'rgb10a2unorm', bytes: 4 },
  { name: 'rgba16float', bytes: 8 }, { name: 'bc1-rgba-unorm', bytes: 8, block: 4 },
  { name: 'bc2-rgba-unorm', bytes: 16, block: 4 }, { name: 'bc3-rgba-unorm', bytes: 16, block: 4 },
  { name: 'bc7-rgba-unorm', bytes: 16, block: 4 }, { name: 'r16float', bytes: 2 },
  { name: 'depth16unorm', bytes: 2, depth: true }, { name: 'depth24plus-stencil8', bytes: 4, depth: true, stencil: true },
  { name: 'r32float', bytes: 4 }, { name: 'depth32float', bytes: 4, depth: true },
  { name: 'depth32float-stencil8', bytes: 4, depth: true, stencil: true }, null];

// ---------------- frame state ----------------
var encoder = null, pass = null, trash = [], curFb = 0, pendingClear = null;
var curPipe = 0, vp = [0, 0, 1, 1, 0, 1], sc = [0, 0, 1, 1];
var dPipe = true, dVP = true, dSC = true, dVB = true, dBG0 = true, dBG1 = true;
var slots = [], samplers = [], samplerCache = new Map();
var vbuf = null, ibuf = null, ubuf = null, bgl0, bg0 = null, dummy, UBIND = 16384;
var gxOff = [0, 0, 0], utilOff = 0, lastOff0 = [-1, -1, -1], boundL = null;
var stats = W.stats = { bufWrites: 0, directUploads: 0, draws: 0, passes: 0, submits: 0, pipelines: 0, shaders: 0, shaderFails: 0, uploads: 0 };

function setup() {
  var vis = GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT;
  var e = [];
  for (var i = 0; i < 3; i++) e.push({ binding: i, visibility: vis, buffer: { type: 'uniform', hasDynamicOffset: true } });
  bgl0 = dev.createBindGroupLayout({ entries: e });
  var t = dev.createTexture({ size: [1, 1, 1], format: 'rgba8unorm', usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
  queue.writeTexture({ texture: t }, new Uint8Array([0, 0, 0, 255]), { bytesPerRow: 4 }, [1, 1, 1]);
  dummy = { t: t, w: 1, h: 1, layers: 1, levels: 1, f: FMT[0], views: {} };
}

function enc() { if (!encoder) encoder = dev.createCommandEncoder(); return encoder; }
function endPass() { if (pass) { pass.end(); pass = null; } }
// Vertex, index and uniform rings live in wasm memory (the C++ VertexManager
// fills them and records each ring's dirty byte range in a small struct). At
// each submit the dirty ranges go to the GPU buffers with one writeBuffer per
// ring, straight from HEAPU8; draws only reference ring offsets.
var R = null, encEpoch = 1;
W.setRings = function(st, v, vs, i, is, u, us) {
  if (!st) { R = null; return; }
  var U = GPUBufferUsage;
  if (!vbuf || vbuf.size !== vs) { if (vbuf) trash.push(vbuf); vbuf = dev.createBuffer({ size: vs, usage: U.VERTEX | U.COPY_DST }); dVB = true; }
  if (!ibuf || ibuf.size !== is) { if (ibuf) trash.push(ibuf); ibuf = dev.createBuffer({ size: is, usage: U.INDEX | U.COPY_DST }); dVB = true; }
  if (!ubuf || ubuf.size !== us) {
    if (ubuf) trash.push(ubuf);
    ubuf = dev.createBuffer({ size: us, usage: U.UNIFORM | U.COPY_DST });
    bg0 = dev.createBindGroup({ layout: bgl0, entries: [0, 1, 2].map(function(k) { return { binding: k, resource: { buffer: ubuf, offset: 0, size: UBIND } }; }) });
    dBG0 = true;
  }
  R = { st: st, base: [v, i, u], buf: [vbuf, ibuf, ubuf] };
};
W.setUbo = function(slot, off) { if (slot === 3) utilOff = off; else gxOff[slot] = off; dBG0 = true; };
function flushStage() {
  if (!R) return;
  var heap = H(), d = new Uint32Array(heap.buffer, R.st, 6);
  for (var k = 0; k < 3; k++) {
    var lo = d[k], hi = d[3 + k];
    if (hi > lo) { queue.writeBuffer(R.buf[k], lo, heap, R.base[k] + lo, hi - lo); stats.bufWrites++; }
    d[k] = 0xFFFFFFFF; d[3 + k] = 0;
  }
}
function submit() {
  endPass();
  flushStage();
  if (encoder) { queue.submit([encoder.finish()]); encoder = null; stats.submits++; }
  encEpoch++;
  for (var i = 0; i < trash.length; i++) trash[i].destroy();
  trash = [];
  afterSubmit();
}
W.flush = submit;
function dirtyAll() { dPipe = dVP = dSC = dVB = dBG0 = dBG1 = true; boundL = null; }
// A depth texture's r32float copy (for sampling) is stale; depthEpoch tells
// applyState to refresh the copies of bound depth textures before the pass.
var depthEpoch = 0, prepEpoch = -1;
function markDepthDirty(o) { if (!o.shadowDirty) { o.shadowDirty = true; depthEpoch++; } }

function view(o, kind) {
  var v = o.views[kind];
  if (v) return v;
  if (kind === 'rt') v = o.t.createView({ dimension: '2d', baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, arrayLayerCount: 1 });
  else if (kind === '2d') v = o.t.createView({ dimension: '2d', baseArrayLayer: 0, arrayLayerCount: 1 });
  else v = o.t.createView({ dimension: '2d-array' });
  return (o.views[kind] = v);
}

// ---------------- textures ----------------
W.texCreate = function(w, h, layers, levels, fmt, rt) {
  var f = FMT[fmt];
  if (!f) { err('bad texture format', fmt); return 0; }
  var U = GPUTextureUsage, usage = U.TEXTURE_BINDING | U.COPY_DST | U.COPY_SRC;
  if (rt && !f.block) usage |= U.RENDER_ATTACHMENT;
  var t = dev.createTexture({ size: [w, h, layers], mipLevelCount: levels, format: f.name, usage: usage });
  return put({ t: t, w: w, h: h, layers: layers, levels: levels, fmt: fmt, f: f, views: {}, shadow: null, shadowDirty: true });
};
W.texDestroy = function(id) {
  var o = O[id];
  if (!o) return;
  trash.push(o.t);
  if (o.shadow) trash.push(o.shadow.t);
  drop(id);
  for (var i = 0; i < slots.length; i++) if (slots[i] === o) { slots[i] = null; dBG1 = true; }
};
// Upload staging buffers for copies that must stay inside the command stream.
// Buffers are pooled by power-of-two size: after the submit that used them they
// are mapped for writing again (mapAsync) and come back to the free list.
var upFree = [], upUsed = [], upPoolBytes = 0, UP_MIN = 64 << 10, UP_POOL_MAX = 48 << 20;
function upAcquire(size) {
  var sz = UP_MIN; while (sz < size) sz *= 2;
  for (var i = upFree.length - 1; i >= 0; i--) {
    if (upFree[i].size === sz) { var b = upFree[i]; upFree.splice(i, 1); return b; }
  }
  stats.uploadBufs = (stats.uploadBufs || 0) + 1;
  upPoolBytes += sz;
  return { buf: dev.createBuffer({ size: sz, usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.MAP_WRITE, mappedAtCreation: true }), size: sz };
}
function upRecycle() {
  var used = upUsed; upUsed = [];
  used.forEach(function(b) {
    if (upPoolBytes > UP_POOL_MAX) { upPoolBytes -= b.size; b.buf.destroy(); return; }
    b.buf.mapAsync(GPUMapMode.WRITE).then(function() { upFree.push(b); },
      function() { upPoolBytes -= b.size; });
  });
}
function uploadBytes(o, level, layer, x, y, w, h, src, srcRowBytes, rows) {
  var bpr = align(srcRowBytes, 256), b = upAcquire(Math.max(4, bpr * rows));
  var m = new Uint8Array(b.buf.getMappedRange(0, b.size));
  if (bpr === srcRowBytes && src.length >= srcRowBytes * rows) m.set(src.subarray(0, srcRowBytes * rows));
  else for (var r = 0; r < rows; r++) {
    var s0 = r * srcRowBytes;
    if (s0 >= src.length) break;
    m.set(src.subarray(s0, Math.min(src.length, s0 + srcRowBytes)), r * bpr);
  }
  b.buf.unmap();
  endPass();
  o.ep = encEpoch;
  enc().copyBufferToTexture({ buffer: b.buf, bytesPerRow: bpr, rowsPerImage: rows },
                            { texture: o.t, mipLevel: level, origin: [x, y, layer] }, [w, h, 1]);
  upUsed.push(b);
  stats.uploads++;
}
// rowLength: texels per source row
W.texUpload = function(id, level, layer, x, y, w, h, rowLength, ptr, size) {
  var o = O[id];
  if (!o) return;
  var f = o.f, rowBytes, rows;
  if (f.block) { rowBytes = Math.ceil(rowLength / 4) * f.bytes; rows = Math.ceil(h / 4); }
  else { rowBytes = rowLength * f.bytes; rows = h; }
  var mw = Math.max(1, o.w >> level), mh = Math.max(1, o.h >> level);
  if (f.block) { w = Math.min(align(w, 4), align(mw, 4)); h = Math.min(align(h, 4), align(mh, 4)); }
  // Not referenced by the commands recorded since the last submit: write it
  // through the queue, which doesn't interrupt the render pass. Otherwise copy
  // inside the command stream so earlier draws still see the old contents.
  var lastRow = f.block ? Math.ceil(w / 4) * f.bytes : w * f.bytes;
  if (o.ep !== encEpoch && size >= rowBytes * (rows - 1) + lastRow) {
    queue.writeTexture({ texture: o.t, mipLevel: level, origin: [x, y, layer] }, H().subarray(ptr, ptr + size),
                       { bytesPerRow: rowBytes, rowsPerImage: rows }, [w, h, 1]);
    stats.directUploads++;
    if (f.depth) markDepthDirty(o);
    return;
  }
  uploadBytes(o, level, layer, x, y, w, h, H().subarray(ptr, ptr + size), rowBytes, rows);
  if (f.depth) markDepthDirty(o);
};
W.texCopy = function(src, sl, slev, sx, sy, dst, dl, dlev, dx, dy, w, h) {
  var a = O[src], b = O[dst];
  if (!a || !b) return;
  endPass();
  a.ep = b.ep = encEpoch;
  enc().copyTextureToTexture({ texture: a.t, mipLevel: slev, origin: [sx, sy, sl] },
                             { texture: b.t, mipLevel: dlev, origin: [dx, dy, dl] }, [w, h, 1]);
  if (b.f.depth) markDepthDirty(b);
};
// Depth textures can't be sampled as float with filtering: keep an r32float
// copy, made by a tiny render pass that textureLoad()s the depth (one GPU pass,
// no staging buffer; works for every depth format, D24S8 included). It's only
// redone when the depth changed: a draw with depth writes, a depth clear, an
// upload or a copy into it.
var depthCopy = null;
function depthCopyPipeline() {
  if (depthCopy) return depthCopy;
  var code = 'struct V { @builtin(position) p: vec4f };\n' +
    '@vertex fn vs(@builtin(vertex_index) i: u32) -> V {\n' +
    '  var o: V; let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));\n' +
    '  o.p = vec4f(uv * 2.0 - 1.0, 0.0, 1.0); return o; }\n' +
    '@group(0) @binding(0) var d: texture_depth_2d;\n' +
    '@fragment fn fs(v: V) -> @location(0) vec4f {\n' +
    '  return vec4f(textureLoad(d, vec2i(v.p.xy), 0), 0.0, 0.0, 1.0); }\n';
  var mod = dev.createShaderModule({ code: code });
  var bgl = dev.createBindGroupLayout({ entries: [{ binding: 0, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'depth', viewDimension: '2d' } }] });
  depthCopy = { bgl: bgl, pl: dev.createRenderPipeline({ layout: dev.createPipelineLayout({ bindGroupLayouts: [bgl] }),
    vertex: { module: mod, entryPoint: 'vs' }, fragment: { module: mod, entryPoint: 'fs', targets: [{ format: 'r32float' }] },
    primitive: { topology: 'triangle-list' } }) };
  return depthCopy;
}
function shadowOf(o) {
  if (!o.f.depth) return o;
  if (!o.shadow) {
    o.shadow = { t: dev.createTexture({ size: [o.w, o.h, 1], format: 'r32float',
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.RENDER_ATTACHMENT }), w: o.w, h: o.h, f: FMT[11], views: {} };
    o.shadowDirty = true;
  }
  if (o.shadowDirty) {
    var dc = depthCopyPipeline();
    if (!o.depthBg) {
      var dv = o.t.createView({ dimension: '2d', aspect: 'depth-only', baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, arrayLayerCount: 1 });
      o.depthBg = dev.createBindGroup({ layout: dc.bgl, entries: [{ binding: 0, resource: dv }] });
    }
    var resume = !!pass;
    endPass();
    o.ep = encEpoch;
    var p = enc().beginRenderPass({ colorAttachments: [{ view: view(o.shadow, 'rt'), loadOp: 'clear', clearValue: [0, 0, 0, 0], storeOp: 'store' }] });
    p.setPipeline(dc.pl); p.setBindGroup(0, o.depthBg); p.draw(3); p.end();
    stats.depthCopies = (stats.depthCopies || 0) + 1;
    o.shadowDirty = false;
    if (resume) dirtyAll();
  }
  return o.shadow;
}
// Palettes for palette conversion, one 256-entry row each (no texel buffers in
// WebGPU). Rows are written with queue.writeTexture, which runs before the
// pending commands, so rows are never reused before a submit.
var palTex = null, palRow = 0, PAL_ROWS = 256;
W.paletteUpload = function(ptr, size) {
  if (!palTex) {
    var t = dev.createTexture({ size: [256, PAL_ROWS, 1], format: 'r16uint', usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING });
    palTex = { t: t, w: 256, h: PAL_ROWS, layers: 1, levels: 1, f: { name: 'r16uint', depth: false, bytes: 2 }, views: {} };
  }
  if (palRow >= PAL_ROWS) { submit(); palRow = 0; }
  var n = Math.min(256, size >> 1);
  if (!n) return -1;
  stats.palettes = (stats.palettes || 0) + 1;
  queue.writeTexture({ texture: palTex.t, origin: [0, palRow, 0] }, H().subarray(ptr, ptr + n * 2), { bytesPerRow: 512 }, [n, 1, 1]);
  if (slots[0] !== palTex) { slots[0] = palTex; dBG1 = true; }
  return (palRow++) * 256;
};
// Depth copies for sampling are refreshed by applyState before the pass
// (prepShadows), skipping textures that are attachments of the current target.
W.setTexture = function(slot, id) {
  var o = id ? O[id] : null;
  if (slots[slot] !== o) { slots[slot] = o; dBG1 = true; }
};
var ADDR = ['clamp-to-edge', 'repeat', 'mirror-repeat', 'clamp-to-edge'];
W.setSampler = function(slot, tm0, tm1) {
  // numeric key (tm1 only uses its low 16 bits): no string per call
  var key = tm0 * 65536 + (tm1 & 0xFFFF), s = samplerCache.get(key);
  if (!s) {
    var lin = function(b) { return (tm0 >> b) & 1 ? 'linear' : 'nearest'; };
    var aniso = (tm0 >>> 25) & 15, minL = (tm1 & 255) / 16, maxL = ((tm1 >> 8) & 255) / 16;
    var d = { minFilter: lin(0), magFilter: lin(1), mipmapFilter: lin(2), addressModeU: ADDR[(tm0 >> 3) & 3],
              addressModeV: ADDR[(tm0 >> 5) & 3], lodMinClamp: minL, lodMaxClamp: Math.max(minL, maxL) };
    if (aniso && d.minFilter === 'linear' && d.magFilter === 'linear' && d.mipmapFilter === 'linear')
      d.maxAnisotropy = Math.min(16, 1 << aniso);
    s = dev.createSampler(d);
    samplerCache.set(key, s);
  }
  if (samplers[slot] !== s) { samplers[slot] = s; dBG1 = true; }
};

// ---------------- framebuffers ----------------
W.fbCreate = function(color, depth, addPtr, addCount) {
  var adds = [], h32 = new Int32Array(H().buffer);
  for (var i = 0; i < addCount; i++) adds.push(O[h32[(addPtr >> 2) + i]]);
  var c = color ? O[color] : null, d = depth ? O[depth] : null, r = c || d;
  return put({ color: c, depth: d, adds: adds, w: r ? r.w : 1, h: r ? r.h : 1 });
};
W.fbDestroy = function(id) { if (curFb === id) { endPass(); curFb = 0; } drop(id); };
// mode 0: load, 1: discard (contents undefined), 2: clear to the given values
W.setFramebuffer = function(id, mode, r, g, b, a, z) {
  endPass();
  curFb = id;
  pendingClear = mode ? { c: mode === 2 ? [r, g, b, a] : [0, 0, 0, 0], d: mode === 2 ? z : 1 } : null;
};
function beginPass() {
  if (pass) return true;
  var fb = O[curFb];
  if (!fb) return false;
  var pc = pendingClear;
  pendingClear = null;
  var att = function(o) { o.ep = encEpoch; return { view: view(o, 'rt'), loadOp: pc ? 'clear' : 'load', clearValue: pc ? pc.c : [0, 0, 0, 0], storeOp: 'store' }; };
  var desc = { colorAttachments: [] };
  if (fb.color) desc.colorAttachments.push(att(fb.color));
  fb.adds.forEach(function(o) { desc.colorAttachments.push(att(o)); });
  if (fb.depth) {
    fb.depth.ep = encEpoch;
    var dd = { view: view(fb.depth, 'rt'), depthLoadOp: pc ? 'clear' : 'load', depthClearValue: pc ? pc.d : 1, depthStoreOp: 'store' };
    if (fb.depth.f.stencil) { dd.stencilLoadOp = pc ? 'clear' : 'load'; dd.stencilClearValue = 0; dd.stencilStoreOp = 'store'; }
    desc.depthStencilAttachment = dd;
    if (pc) markDepthDirty(fb.depth);  // draws with depth writes mark it too
  }
  pass = enc().beginRenderPass(desc);
  stats.passes++;
  dirtyAll();
  return true;
}
W.setViewport = function(x, y, w, h, n, f) {
  if (vp[0] === x && vp[1] === y && vp[2] === w && vp[3] === h && vp[4] === n && vp[5] === f) return;
  vp[0] = x; vp[1] = y; vp[2] = w; vp[3] = h; vp[4] = n; vp[5] = f; dVP = true;
};
W.setScissor = function(x, y, w, h) {
  if (sc[0] === x && sc[1] === y && sc[2] === w && sc[3] === h) return;
  sc[0] = x; sc[1] = y; sc[2] = w; sc[3] = h; dSC = true;
};

// ---------------- shaders (GLSL -> WGSL) ----------------
var TEXFN = /\b(texture|textureLod|textureGrad|textureOffset|textureLodOffset|textureProj|textureProjLod|texelFetch|texelFetchOffset|textureSize|textureQueryLevels|textureQueryLod|textureGather|textureGatherOffset|textureSamples)\s*\(\s*@@(\w+)@@/g;
function texType(st) { return st.replace('sampler', 'texture'); }
// WGSL has no combined image-samplers: split every `samplerXX` into a texture
// (binding 2n) and a sampler (binding 2n+1). Array elements must be indexed by
// constants (dynamic sampler indexing is disabled for this backend).
function splitSamplers(src) {
  var ph = {};
  src = src.replace(/layout\s*\(([^)]*)\)\s*uniform\s+([iu]?sampler\w+)\s+(\w+)\s*(\[\s*(\d+)\s*\])?\s*;/g,
    function(m, lay, type, name, arr, n) {
      var set = /set\s*=\s*(\d+)/.exec(lay), bind = /binding\s*=\s*(\d+)/.exec(lay);
      set = set ? +set[1] : 1; bind = bind ? +bind[1] : 0;
      var out = '', cnt = arr ? +n : 1;
      for (var i = 0; i < cnt; i++) {
        var t = name + '_T' + (arr ? i : ''), s = name + '_S' + (arr ? i : ''), b = bind + i;
        out += 'layout(set = ' + set + ', binding = ' + (2 * b) + ') uniform ' + texType(type) + ' ' + t + ';\n';
        out += 'layout(set = ' + set + ', binding = ' + (2 * b + 1) + ') uniform sampler ' + s + ';\n';
        ph[arr ? name + '_' + i : name] = { t: t, s: s, type: type };
      }
      ph['$arr_' + name] = arr ? 1 : 0;
      return out;
    });
  Object.keys(ph).forEach(function(k) {
    if (k.indexOf('$arr_') !== 0) return;
    var name = k.substr(5);
    if (ph[k]) {
      src = src.replace(new RegExp('\\b' + name + '\\s*\\[\\s*(\\d+)u?\\s*\\]', 'g'), function(m, i) { return '@@' + name + '_' + i + '@@'; });
    } else {
      src = src.replace(new RegExp('(^|[^.\\w])' + name + '\\b(?!_[TS])', 'g'), function(m, p) { return p + '@@' + name + '@@'; });
    }
  });
  // function parameters of sampler type
  src = src.replace(/\b(in\s+)?([iu]?sampler(?:2D|2DArray|3D|Cube)\w*)\s+(\w+)\s*(?=[,)])/g, function(m, inq, type, name) {
    ph[name] = { t: name + '_T', s: name + '_S', type: type };
    return texType(type) + ' ' + name + '_T, sampler ' + name + '_S';
  });
  Object.keys(ph).forEach(function(k) {
    var p = ph[k];
    if (k.indexOf('$') === 0 || p.t !== k + '_T' || !/^[a-z]/i.test(k)) return;
    if (src.indexOf('@@' + k + '@@') >= 0) return;
    src = src.replace(new RegExp('(^|[^.\\w@])' + k + '\\b(?!_[TS])', 'g'), function(m, pre) { return pre + '@@' + k + '@@'; });
    // undo inside the parameter list we just wrote
    src = src.split(texType(p.type) + ' @@' + k + '@@_T').join(texType(p.type) + ' ' + k + '_T');
  });
  src = src.replace(TEXFN, function(m, fn, k) {
    var p = ph[k];
    return p ? fn + '(' + p.type + '(' + p.t + ', ' + p.s + ')' : m;
  });
  src = src.replace(/@@(\w+)@@/g, function(m, k) { var p = ph[k]; return p ? p.t + ', ' + p.s : m; });
  return src;
}
// WGSL uniform buffers can't hold bool: store uint and compare at each use.
function fixUniformBools(src) {
  var names = [];
  src = src.replace(/uniform\s+\w+\s*\{[^}]*\}/g, function(block) {
    return block.replace(/\bbool\s+(\w+)\s*;/g, function(m, n) { names.push(n); return 'uint ' + n + '_u;'; });
  });
  names.forEach(function(n) { src = src.replace(new RegExp('([^.\\w])' + n + '\\b(?!_u)', 'g'), '$1(' + n + '_u != 0u)'); });
  return src;
}
// Replace fn(args) with f(args) where args may contain nested parentheses.
// Index of the brace matching the '{' at `open` (comments aren't expected:
// glslang's preprocessing has removed them).
function matchBrace(src, open) {
  for (var i = open, d = 0; i < src.length; i++) {
    var ch = src[i];
    if (ch === '{') d++;
    else if (ch === '}' && --d === 0) return i;
  }
  return -1;
}
// Switch statements naga's GLSL front end can't take (ubershaders): a case
// that returns counts as falling through (even with a break after the
// return), and WGSL has no fall-through. Dolphin's are non-void functions
// whose body ends in a switch where every case returns; those become
//   T _sw_r = T(0); switch (...) { case X: _sw_r = ...; break; ... } return _sw_r;
// Index of the brace matching the '{' at `open` (glslang has removed comments).
function matchBrace(src, open) {
  for (var i = open, d = 0; i < src.length; i++) {
    var ch = src[i];
    if (ch === '{') d++;
    else if (ch === '}' && --d === 0) return i;
  }
  return -1;
}
// Rewrites the cases of the switch body `body`: a top-level case ending in
// `return X;` -> `_sw_r = X; break;`.
function switchReturnsToAssign(body) {
  var labels = [], d = 0, lab = /\b(?:case\b[^:]*|default\s*):/g, l;
  for (var i = 0; i < body.length; i++) {
    var ch = body[i];
    if (ch === '{' || ch === '(') d++;
    else if (ch === '}' || ch === ')') d--;
    else if (d === 0 && (body.startsWith('case', i) || body.startsWith('default', i)) && !/\w/.test(body[i - 1] || ' ')) {
      lab.lastIndex = i;
      if ((l = lab.exec(body)) && l.index === i) { labels.push([i, i + l[0].length]); i += l[0].length - 1; }
    }
  }
  if (!labels.length) return body;
  var out = body.slice(0, labels[0][1]);
  for (var k = 0; k < labels.length; k++) {
    var seg = body.slice(labels[k][1], k + 1 < labels.length ? labels[k + 1][0] : body.length);
    seg = seg.replace(/\breturn\b([^;]*);(\s*)$/, '_sw_r = $1; break;$2');
    out += seg + (k + 1 < labels.length ? body.slice(labels[k + 1][0], labels[k + 1][1]) : '');
  }
  return out;
}
function fixSwitches(src) {
  var fre = /(^|\n)\s*((?:[iu]?vec[234]|float|int|uint|bool))\s+(\w+)\s*\([^)]*\)\s*\{/g, f, res = '', p2 = 0;
  while ((f = fre.exec(src))) {
    var o = f.index + f[0].length - 1, c = matchBrace(src, o);
    if (c < 0) break;
    var inner = src.slice(o + 1, c).replace(/\s+$/, ''), sw = inner.lastIndexOf('switch');
    var so = sw >= 0 ? inner.indexOf('{', sw) : -1;
    if (/\}$/.test(inner) && so >= 0 && matchBrace(inner, so) === inner.length - 1 &&
        /\breturn\b/.test(inner.slice(so))) {
      var T = f[2];
      inner = inner.slice(0, so + 1) + switchReturnsToAssign(inner.slice(so + 1, inner.length - 1)) + '}';
      res += src.slice(p2, o + 1) + ' ' + T + ' _sw_r = ' + T + '(0);' + inner + '\n  return _sw_r;\n';
      p2 = c;
    }
    fre.lastIndex = c + 1;
  }
  return res + src.slice(p2);
}
function replaceCalls(src, fn, f) {
  var re = new RegExp('\\b' + fn + '\\s*\\(', 'g'), out = '', last = 0, m;
  while ((m = re.exec(src))) {
    var i = re.lastIndex, depth = 1;
    while (i < src.length && depth) { var c = src[i++]; if (c === '(') depth++; else if (c === ')') depth--; }
    out += src.slice(last, m.index) + f(src.slice(re.lastIndex, i - 1));
    last = i; re.lastIndex = i;
  }
  return out + src.slice(last);
}
// ---------------- shader cache ----------------
// Translated WGSL is kept in IndexedDB, so shaders seen in an earlier session
// skip the GLSL->WGSL translation (the expensive, synchronous part of a first
// draw). Keys carry a hash of the translator code, so changing it invalidates
// the cache. globalThis.DOLPHIN_WEBGPU_SHADER_CACHE = 0 turns it off.
var wcache = new Map(), wdb = null, wqueue = [], wtimer = 0, wver = '';
function hash53(str) {
  var h1 = 0xdeadbeef, h2 = 0x41c6ce57;
  for (var i = 0, ch; i < str.length; i++) {
    ch = str.charCodeAt(i);
    h1 = Math.imul(h1 ^ ch, 2654435761);
    h2 = Math.imul(h2 ^ ch, 1597334677);
  }
  h1 = Math.imul(h1 ^ (h1 >>> 16), 2246822507) ^ Math.imul(h2 ^ (h2 >>> 13), 3266489909);
  h2 = Math.imul(h2 ^ (h2 >>> 16), 2246822507) ^ Math.imul(h1 ^ (h1 >>> 13), 3266489909);
  return (4294967296 * (2097151 & h2) + (h1 >>> 0)).toString(36);
}
function cacheOn() { var v = globalThis.DOLPHIN_WEBGPU_SHADER_CACHE; return (v === undefined || !!+v) && typeof indexedDB !== 'undefined'; }
function cacheInit() {
  wver = hash53(translate.toString() + splitSamplers.toString() + fixUniformBools.toString() + replaceCalls.toString() +
                fixSwitches.toString() + matchBrace.toString() + switchReturnsToAssign.toString());
  if (!cacheOn()) return;
  try {
    var req = indexedDB.open('dolphin-wgsl', 1);
    req.onupgradeneeded = function() { req.result.createObjectStore('w'); };
    req.onsuccess = function() {
      wdb = req.result;
      var tx = wdb.transaction('w', 'readwrite'), st = tx.objectStore('w');
      var kr = st.getAllKeys(), vr = st.getAll();
      tx.oncomplete = function() {
        var stale = [];
        kr.result.forEach(function(k, i) { if (k.indexOf(wver + ':') === 0) { if (!wcache.has(k)) wcache.set(k, vr.result[i]); } else stale.push(k); });
        if (stale.length) { var t2 = wdb.transaction('w', 'readwrite'); stale.forEach(function(k) { t2.objectStore('w').delete(k); }); }
        log('shader cache: ' + wcache.size + ' shaders' + (stale.length ? ', dropped ' + stale.length + ' stale' : ''));
        cacheFlush();
      };
    };
    req.onerror = function() { wdb = null; };
  } catch (e) { wdb = null; }
}
function cacheFlush() {
  wtimer = 0;
  if (!wdb || !wqueue.length) return;
  try {
    var tx = wdb.transaction('w', 'readwrite'), st = tx.objectStore('w');
    wqueue.forEach(function(e) { st.put(e[1], e[0]); });
  } catch (e) { /* storage full or closed: keep going without it */ }
  wqueue = [];
}
function wkey(glsl, stage) { return wver + ':' + stage + ':' + glsl.length + ':' + hash53(glsl); }
function wstore(key, out) {
  if (!out || !cacheOn()) return;
  wcache.set(key, out);
  wqueue.push([key, out]);
  if (!wtimer) wtimer = setTimeout(cacheFlush, 2000);
}
function toWgsl(glsl, stage) {
  var key = wkey(glsl, stage), hit = wcache.get(key);
  if (hit) { bump('cacheHits'); return hit; }
  var out = translate(glsl, stage);
  wstore(key, out);
  return out;
}
function translate(glsl, stage) {
  var src = glsl.replace(/^\s*#\s*(line|extension|pragma)\b.*$/gm, '').replace(/^\s*#\s*version.*$/m, '#version 450');
  if (src.indexOf('#version') < 0) src = '#version 450\n' + src;
  src = splitSamplers(src);
  src = fixUniformBools(src);
  src = fixSwitches(src);
  // a lone index-0 output (dual-source declared but unused) isn't valid WGSL
  if (!/index\s*=\s*1\b/.test(src)) src = src.replace(/,\s*index\s*=\s*0\b/g, '');
  src = replaceCalls(src, 'isnan', function(a) { return '((' + a + ') != (' + a + '))'; });
  var m = null, info = null;
  try {
    m = naga.parseGlsl(src, { stage: stage });
    info = naga.validate(m);
    return 'diagnostic(off, derivative_uniformity);\n' + naga.writeWgsl(m, info);
  } catch (e) {
    stats.shaderFails++;
    translate.lastError = String(e && e.message || e).slice(0, 2000);
    err('shader translation failed (' + stage + '):', translate.lastError);
    if (W.dumpFailed !== false && stats.shaderFails <= 5) console.log('[wgpu] failed GLSL:\n' + glsl);
    return null;
  } finally {
    if (info) info.free();
    if (m) m.free();
  }
}
// stage: 0 vertex, 1 geometry, 2 pixel, 3 compute
// GLSL -> WGSL translation off this thread: a Web Worker runs the same
// translator (naga + the rewrites above). A shader not in the cache is created
// right away without a module; game (GX) pipelines that use it wait for it
// (draws are skipped until then, as with async pipelines), and any other
// pipeline translates it here synchronously instead of waiting.
// DOLPHIN_WEBGPU_ASYNC_SHADERS = 0 turns it off.
var xw = null, xwSeq = 0, xwJobs = new Map(), xwOk = true;
function asyncShadersOn() {
  var v = globalThis.DOLPHIN_WEBGPU_ASYNC_SHADERS;
  return (v === undefined || !!+v) && xwOk && !globalThis.DOLPHIN_WEBGPU_SYNC_PIPELINES &&
         typeof Worker !== 'undefined' && typeof Blob !== 'undefined' && typeof URL !== 'undefined';
}
function xlatFail(why) {
  if (!xwOk) return;
  xwOk = false;
  err('shader worker failed (' + why + '); translating on this thread');
  var jobs = Array.from(xwJobs.values()); xwJobs.clear();
  jobs.forEach(function(j) { j(undefined); });
}
function xlatWorker() {
  if (xw || !xwOk) return xw;
  var src = ['"use strict";',
    'var naga = null, stats = { shaderFails: 0 }, W = {};',
    'function err() { console.error.apply(console, ["[wgpu xlat]"].concat([].slice.call(arguments))); }',
    'var TEXFN = ' + TEXFN.toString() + ';',
    texType.toString(), splitSamplers.toString(), fixUniformBools.toString(), replaceCalls.toString(),
    matchBrace.toString(), switchReturnsToAssign.toString(), fixSwitches.toString(), translate.toString(),
    'self.onmessage = function(e) {',
    '  var d = e.data;',
    '  if (d.init) {',
    '    var g = (new Function(d.glue + "\\nreturn {initSync: initSync, parseGlsl: parseGlsl, validate: validate, writeWgsl: writeWgsl};"))();',
    '    g.initSync({ module: d.wasm }); naga = g; return;',
    '  }',
    '  var out = null;',
    '  translate.lastError = null;',
    '  try { out = translate(d.glsl, d.stage); } catch (x) { out = null; translate.lastError = String(x); }',
    '  self.postMessage({ id: d.id, wgsl: out, error: out ? null : translate.lastError });',
    '};'].join('\n');
  try {
    xw = new Worker(URL.createObjectURL(new Blob([src], { type: 'text/javascript' })));
    xw.onmessage = function(e) {
      var j = xwJobs.get(e.data.id);
      if (!j) return;
      xwJobs.delete(e.data.id);
      j(e.data.wgsl, e.data.error);
    };
    xw.onerror = function(e) { xlatFail(e && e.message || 'error'); };
    xw.postMessage({ init: 1, glue: env.nagaGlue, wasm: nagaBytes() });
  } catch (e) { xw = null; xlatFail(String(e)); }
  return xw;
}
var BINDRE = /@group\((\d+)\)\s*@binding\((\d+)\)\s*var(?:<[^>]*>)?\s+\w+\s*:\s*([^;]+);/g;
function finishShader(S, wgsl) {
  if (!wgsl) { S.failed = true; }
  else {
    // Dolphin writes gl_ClipDistance only with depth clamp on (needs the feature).
    if (wgsl.indexOf('clip_distances') >= 0 && !/enable\s+clip_distances/.test(wgsl)) wgsl = 'enable clip_distances;\n' + wgsl;
    var binds = [], r;
    BINDRE.lastIndex = 0;
    while ((r = BINDRE.exec(wgsl))) binds.push({ group: +r[1], binding: +r[2], type: r[3].trim() });
    S.mod = dev.createShaderModule({ code: wgsl });
    S.binds = binds; S.wgsl = wgsl;
    stats.shaders++;
  }
  S.glsl = null;
  var w = S.waiters; S.waiters = null;
  if (w) w.forEach(function(f) { f(); });
}
// Shaders that failed to translate (GLSL and naga's error), for bug reports:
//   EJS_emulator.Module.dolphinFailedShaders()          the list
//   EJS_emulator.Module.dolphinDownloadFailedShaders()  saves it as a .json file
var failedShaders = [], failedSeen = new Set();
function noteFailed(stage, glsl, why) {
  if (!glsl || failedShaders.length >= 64) return;
  var k = wkey(glsl, stage);
  if (failedSeen.has(k)) return;
  failedSeen.add(k);
  failedShaders.push({ stage: stage, error: why || null, glsl: glsl });
}
W.failedShaders = function() { return failedShaders.slice(); };
W.downloadFailedShaders = function() {
  var a = document.createElement('a');
  a.href = URL.createObjectURL(new Blob([JSON.stringify(failedShaders, null, 1)], { type: 'application/json' }));
  a.download = 'dolphin-failed-shaders.json';
  document.body.appendChild(a); a.click(); a.remove();
  return failedShaders.length;
};
// Pipelines that can't wait (utility, ubershader) translate a pending shader now.
function ensureShader(S) {
  if (!S.mod && !S.failed) {
    bump('shadersForcedSync');
    var glsl = S.glsl;
    translate.lastError = null;
    var wgsl = toWgsl(glsl, S.stage);
    if (!wgsl) noteFailed(S.stage, glsl, translate.lastError);
    finishShader(S, wgsl);
  }
  return !S.failed;
}
W.shaderCreate = function(stage, ptr) {
  var st = stage === 0 ? 'vertex' : stage === 2 ? 'fragment' : null;
  if (!st) { err('unsupported shader stage', stage); return 0; }
  var glsl = env.str(ptr), key = wkey(glsl, st), hit = wcache.get(key);
  var S = { mod: null, binds: null, stage: st, wgsl: null, glsl: null, waiters: null, failed: false };
  if (!hit && asyncShadersOn() && xlatWorker()) {
    S.glsl = glsl; S.waiters = [];
    var jid = ++xwSeq;
    bump('shadersAsync');
    xwJobs.set(jid, function(wgsl, why) {
      if (S.mod || S.failed) return;  // already translated here meanwhile
      if (wgsl === undefined) { translate.lastError = null; wgsl = toWgsl(S.glsl, st); if (!wgsl) noteFailed(st, S.glsl, translate.lastError); }  // worker died: translate here
      else if (wgsl) wstore(key, wgsl);
      else { stats.shaderFails++; noteFailed(st, S.glsl, why); err('shader translation failed in the worker (' + st + ')'); }
      try { finishShader(S, wgsl); } catch (e) { err('shader module creation failed', e); S.failed = true; }
    });
    xw.postMessage({ id: jid, glsl: glsl, stage: st });
    return put(S);
  }
  translate.lastError = null;
  var wgsl = hit || toWgsl(glsl, st);
  if (hit) bump('cacheHits');
  if (!wgsl) { noteFailed(st, glsl, translate.lastError); return 0; }
  finishShader(S, wgsl);
  return put(S);
};
W.shaderDestroy = function(id) { drop(id); };
W._toWgsl = toWgsl; W._initNaga = initNaga; W._fixSwitches = fixSwitches;
// Debugging: list textures / show one in a visible canvas.
W._read = function(id) {
  var o = O[id]; if (!o) return Promise.resolve(null);
  var src = o.f.depth ? shadowOf(o) : o, bpp = src.f.bytes, bpr = align(o.w * bpp, 256);
  var buf = dev.createBuffer({ size: bpr * o.h, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
  endPass();
  enc().copyTextureToBuffer({ texture: src.t }, { buffer: buf, bytesPerRow: bpr }, [o.w, o.h, 1]);
  submit();
  return buf.mapAsync(GPUMapMode.READ).then(function() {
    var d = new Uint8Array(buf.getMappedRange()), out = new Uint8Array(o.w * o.h * bpp);
    for (var r = 0; r < o.h; r++) out.set(d.subarray(r * bpr, r * bpr + o.w * bpp), r * o.w * bpp);
    buf.unmap(); buf.destroy();
    var s = ''; for (var i = 0; i < out.length; i += 8192) s += String.fromCharCode.apply(null, out.subarray(i, i + 8192));
    return { w: o.w, h: o.h, fmt: src.f.name, b64: btoa(s) };
  });
};
W._pix = function() { submit(); var b = W._pixBuf; return b.mapAsync(GPUMapMode.READ).then(function() { var d = new Uint8Array(b.getMappedRange()), o = []; for (var i = 0; i < d.length; i += 256) o.push([d[i], d[i+1], d[i+2], d[i+3]]); b.unmap(); return o; }); };
W._list = function() { var r = []; O.forEach(function(o, i) { if (o && o.t && o.f) r.push([i, o.w, o.h, o.layers, o.levels, o.f.name]); }); return r; };
W._show = function(id, x) {
  var o = O[id]; if (!o) return 'none';
  var c = document.createElement('canvas'); c.width = o.w; c.height = o.h;
  c.style.cssText = 'position:fixed;top:0;width:320px;z-index:99999;border:2px solid lime;left:' + (x || 0) + 'px';
  document.body.appendChild(c);
  var k = c.getContext('webgpu'), src = o.f.depth ? shadowOf(o) : o;
  if (src.f.name !== 'rgba8unorm' && src.f.name !== 'bgra8unorm') return 'format ' + src.f.name;
  k.configure({ device: dev, format: src.f.name, usage: GPUTextureUsage.COPY_DST, alphaMode: 'opaque' });
  endPass();
  enc().copyTextureToTexture({ texture: src.t }, { texture: k.getCurrentTexture() }, [o.w, o.h, 1]);
  submit();
  return 'ok';
};

// ---------------- vertex formats ----------------
// ptr -> int32[]: stride, then 16 x (location, type, components, offset, enable, integer)
var VTX = {
  0: ['uint8', 'uint8x2', 'uint8x4', 'uint8x4', 'unorm8', 'unorm8x2', 'unorm8x4', 'unorm8x4'],
  1: ['sint8', 'sint8x2', 'sint8x4', 'sint8x4', 'snorm8', 'snorm8x2', 'snorm8x4', 'snorm8x4'],
  2: ['uint16', 'uint16x2', 'uint16x4', 'uint16x4', 'unorm16', 'unorm16x2', 'unorm16x4', 'unorm16x4'],
  3: ['sint16', 'sint16x2', 'sint16x4', 'sint16x4', 'snorm16', 'snorm16x2', 'snorm16x4', 'snorm16x4'] };
var VSIZEB = { 0: 1, 1: 1, 2: 2, 3: 2 };
W.vfmtCreate = function(ptr) {
  var a = new Int32Array(H().buffer, ptr, 1 + 16 * 6), stride = a[0], attrs = [];
  for (var i = 0; i < 16; i++) {
    var b = 1 + i * 6;
    if (!a[b + 4]) continue;
    var type = a[b + 1], n = a[b + 2], off = a[b + 3], integer = a[b + 5], f;
    if (type >= 4) f = n === 1 ? 'float32' : 'float32x' + n;
    else {
      f = VTX[type][(integer ? 0 : 4) + n - 1];
      if (n === 3 && off + 4 * VSIZEB[type] > stride) { err('vertex attribute does not fit', i); continue; }
    }
    attrs.push({ shaderLocation: a[b], format: f, offset: off });
  }
  return put({ stride: stride, attrs: attrs });
};

// ---------------- pipelines ----------------
var CMP = ['never', 'greater', 'equal', 'greater-equal', 'less', 'not-equal', 'less-equal', 'always'];
function srcF(v, dual) { return ['zero', 'one', 'dst', 'one-minus-dst', dual ? 'src1-alpha' : 'src-alpha', dual ? 'one-minus-src1-alpha' : 'one-minus-src-alpha', 'dst-alpha', 'one-minus-dst-alpha'][v]; }
function dstF(v, dual) { return ['zero', 'one', 'src', 'one-minus-src', dual ? 'src1-alpha' : 'src-alpha', dual ? 'one-minus-src1-alpha' : 'one-minus-src-alpha', 'dst-alpha', 'one-minus-dst-alpha'][v]; }
function bindEntry(b) {
  var vis = GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT, t = b.type;
  if (t === 'sampler') return { binding: b.binding, visibility: vis, sampler: { type: 'filtering' } };
  var m = /^texture_(2d_array|2d|3d|cube)<(f32|u32|i32)>$/.exec(t);
  if (!m) return null;
  return { binding: b.binding, visibility: vis, texture: {
    sampleType: m[2] === 'f32' ? 'float' : m[2] === 'u32' ? 'uint' : 'sint', viewDimension: m[1].replace('_', '-') } };
}
// usage: 0 GX, 1 GX ubershader, 2 utility
// Bind group layouts (and pipeline layouts) are shared by every pipeline with
// the same texture/sampler bindings. Bind groups are cached per layout, so all
// those pipelines reuse them, and switching between them inside a pass keeps
// group 1 bound (WebGPU keeps bind groups across setPipeline).
var layoutCache = new Map();
function layoutFor(list) {
  var key = list.map(function(e) { return e.binding + (e.sampler ? 's' : e.texture.sampleType + e.texture.viewDimension); }).join(',');
  var L = layoutCache.get(key);
  if (!L) {
    var bgl1 = dev.createBindGroupLayout({ entries: list });
    L = { bgl: bgl1, layout: dev.createPipelineLayout({ bindGroupLayouts: [bgl0, bgl1] }), ents: list,
          bg: new Map(), res: new Array(list.length), lastBg: null, lastFb: -1,
          empty: list.length ? null : dev.createBindGroup({ layout: bgl1, entries: [] }) };
    layoutCache.set(key, L);
    bump('layouts');
  }
  return L;
}
// Background shader work, for the readout (Module.dolphinShaderStats()).
// A wave is the pipelines queued since the queue was last empty (e.g. a new
// area's shaders): progress is done / total of the current wave.
var wave = { total: 0, done: 0 };
function pipeQueued(rec) {
  if (!stats.asyncPending) { wave.total = 0; wave.done = 0; }
  wave.total++;
  stats.asyncPending = (stats.asyncPending || 0) + 1;
  if (rec.usage === 1) stats.uberPending = (stats.uberPending || 0) + 1;
}
function pipeDone(rec, ok) {
  stats.asyncPending--;
  if (rec.usage === 1) stats.uberPending--;
  wave.done++;
  if (ok) bump('asyncReady'); else bump('asyncFailed');
}
W.shaderStats = function() {
  return {
    pending: stats.asyncPending | 0,     // pipelines not ready yet (translating or compiling)
    translating: xwJobs.size,            // shaders in the GLSL -> WGSL worker
    uberPending: stats.uberPending | 0,  // ubershader pipelines among them
    waveDone: wave.done, waveTotal: wave.total,
    ready: stats.asyncReady | 0,
    failed: stats.shaderFails | 0,             // shaders that didn't translate
    pipelinesFailed: stats.asyncFailed | 0,    // pipelines not built (mostly from those shaders)
    skippedDraws: stats.skipped | 0,     // draws with no ready pipeline (running total)
  };
};
// Fills in rec (layout, flags) and creates its pipeline; async: rec.pl is set
// when the pipeline is ready. Returns false if it can't be built.
function buildPipeline(rec, V, F, VF, raster, depth, blend, fbst, async) {
  if (V.failed || (F && F.failed)) { if (async) pipeDone(rec, false); return false; }
  var ents = {}, list = [];
  [V, F].forEach(function(S) { if (S) S.binds.forEach(function(b) { if (b.group === 1 && !ents[b.binding]) { var e = bindEntry(b); if (e) { ents[b.binding] = e; list.push(e); } } }); });
  list.sort(function(a, b) { return a.binding - b.binding; });
  var L = layoutFor(list);
  var prim = (raster >> 3) & 3, cull = raster & 3;
  var colorFmt = FMT[fbst & 255], depthFmt = FMT[(fbst >> 8) & 255], adds = (fbst >>> 25) & 7;
  var dual = (blend >> 7) & 1;
  var targets = [];
  if (colorFmt && !colorFmt.depth) {
    var t = { format: colorFmt.name, writeMask: ((blend >> 3) & 1 ? 7 : 0) | ((blend >> 4) & 1 ? 8 : 0) };
    if (blend & 1) t.blend = {
      color: { srcFactor: srcF((blend >> 11) & 7, dual), dstFactor: dstF((blend >> 8) & 7, dual), operation: (blend >> 5) & 1 ? 'reverse-subtract' : 'add' },
      alpha: { srcFactor: srcF((blend >> 17) & 7, dual), dstFactor: dstF((blend >> 14) & 7, dual), operation: (blend >> 6) & 1 ? 'reverse-subtract' : 'add' } };
    targets.push(t);
    for (var i = 0; i < adds; i++) targets.push({ format: colorFmt.name, writeMask: t.writeMask });
  }
  var desc = {
    layout: L.layout,
    vertex: { module: V.mod, entryPoint: 'main', buffers: VF && VF.attrs.length ? [{ arrayStride: VF.stride, attributes: VF.attrs }] : [] },
    primitive: { topology: ['point-list', 'line-list', 'triangle-list', 'triangle-strip'][prim], cullMode: cull === 1 ? 'back' : cull === 2 ? 'front' : 'none', frontFace: 'cw' },
    multisample: { count: 1 } };
  if (prim === 3) desc.primitive.stripIndexFormat = 'uint16';
  if (depthClampOn()) desc.primitive.unclippedDepth = true;
  if (F) desc.fragment = { module: F.mod, entryPoint: 'main', targets: targets };
  var dwrite = false;
  if (depthFmt && depthFmt.depth) {
    var test = depth & 1;
    dwrite = !!(test && (depth >> 1) & 1);
    desc.depthStencil = { format: depthFmt.name, depthWriteEnabled: dwrite, depthCompare: test ? CMP[(depth >> 2) & 7] : 'always' };
  }
  rec.L = L; rec.depthWrite = dwrite;
  rec.fbfetch = list.some(function(e) { return e.binding === 24; });
  stats.pipelines++;
  if (async) {
    dev.createRenderPipelineAsync(desc).then(function(pl) { rec.pl = pl; pipeDone(rec, true); },
      function(e) { pipeDone(rec, false); err('async pipeline creation failed', e); });
    return true;
  }
  try { rec.pl = dev.createRenderPipeline(desc); } catch (e) { err('pipeline creation threw', e); return false; }
  return true;
}
W.pipelineCreate = function(vs, fs, vf, raster, depth, blend, fbst, usage) {
  var V = O[vs], F = fs ? O[fs] : null, VF = vf ? O[vf] : null;
  if (!V || (fs && !F)) return 0;
  var rec = { pl: null, L: null, usage: usage, fbfetch: false, depthWrite: false };
  var shaders = F ? [V, F] : [V];
  var pending = shaders.filter(function(S) { return !S.mod && !S.failed; });
  // Game (GX) and ubershader pipelines are created asynchronously (their
  // shaders translated in the worker). The C++ side asks pipelineReady():
  // while a specialized pipeline isn't ready it draws with the ubershader one,
  // and skips the draw while neither is. Utility pipelines stay synchronous.
  var async = usage !== 2 && !!dev.createRenderPipelineAsync && !globalThis.DOLPHIN_WEBGPU_SYNC_PIPELINES;
  if (async) {
    var id = put(rec), left = pending.length;
    pipeQueued(rec);
    if (!left) buildPipeline(rec, V, F, VF, raster, depth, blend, fbst, true);
    else pending.forEach(function(S) {
      S.waiters.push(function() { if (--left === 0) buildPipeline(rec, V, F, VF, raster, depth, blend, fbst, true); });
    });
    return id;
  }
  if (!shaders.every(ensureShader)) return 0;
  if (!buildPipeline(rec, V, F, VF, raster, depth, blend, fbst, false)) return 0;
  return put(rec);
};
W.pipelineReady = function(id) { var p = O[id]; return p && p.pl ? 1 : 0; };
W.pipelineDestroy = function(id) { if (curPipe === id) { curPipe = 0; dPipe = true; } drop(id); };
W.setPipeline = function(id) { if (curPipe !== id) { curPipe = id; dPipe = true; } };

function bindGroup1(L) {
  if (L.empty) return L.empty;
  var res = L.res, fb = O[curFb], same = L.lastBg && L.lastFb === curFb;
  for (var i = 0; i < L.ents.length; i++) {
    var e = L.ents[i], slot = e.binding >> 1, r;
    if (e.sampler) {
      r = samplers[slot] || (samplers[slot] = dev.createSampler({}));
    } else {
      if (slot === 12 && fbCopy) { r = fbCopy.view; if (res[i] !== r) { res[i] = r; same = false; } continue; }
      var o = slots[slot] || dummy;
      if (fb && (o === fb.color || o === fb.depth || fb.adds.indexOf(o) >= 0)) o = dummy;
      o.ep = encEpoch;
      if (o.f.depth) o = shadowOf(o);
      r = view(o, e.texture.viewDimension === '2d' ? '2d' : 'arr');
    }
    if (res[i] !== r) { res[i] = r; same = false; }
  }
  if (same) return L.lastBg;
  // Views have unique ids, so a cached group never refers to a destroyed
  // texture's view under another texture's key (no need to clear on destroy).
  var key = curFb + ':';
  for (var k = 0; k < res.length; k++) key += (res[k].__id || (res[k].__id = ++bindId)) + ',';
  var bg = L.bg.get(key);
  if (!bg) {
    bg = dev.createBindGroup({ layout: L.bgl, entries: res.map(function(r, k) { return { binding: L.ents[k].binding, resource: r }; }) });
    if (L.bg.size > 512) L.bg.clear();
    L.bg.set(key, bg);
    bump('bindGroups');
  }
  L.lastBg = bg; L.lastFb = curFb;
  return bg;
}
var bindId = 0;

var fbCopy = null;
function copyForFetch(fb) {
  var c = fb && fb.color;
  if (!c) return;
  if (!fbCopy || fbCopy.w !== c.w || fbCopy.h !== c.h || fbCopy.fmt !== c.f.name) {
    if (fbCopy) trash.push(fbCopy.t);
    var t = dev.createTexture({ size: [c.w, c.h, 1], format: c.f.name, usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING });
    fbCopy = { t: t, view: t.createView(), w: c.w, h: c.h, fmt: c.f.name };
  }
  var x = Math.max(0, Math.min(c.w, sc[0])), y = Math.max(0, Math.min(c.h, sc[1]));
  var w = Math.max(0, Math.min(c.w, sc[0] + sc[2]) - x), h = Math.max(0, Math.min(c.h, sc[1] + sc[3]) - y);
  if (!w || !h) return;
  if (pendingClear) beginPass();  // the copy must see the clear
  endPass();
  c.ep = encEpoch;
  enc().copyTextureToTexture({ texture: c.t, origin: [x, y, 0] }, { texture: fbCopy.t, origin: [x, y, 0] }, [w, h, 1]);
  stats.fbCopies = (stats.fbCopies || 0) + 1;
}
function isAttachment(fb, o) { return fb && (o === fb.color || o === fb.depth || fb.adds.indexOf(o) >= 0); }
// Refreshes stale depth copies of the textures the pipeline samples. Done
// before the pass begins: a copy is its own render pass.
function prepShadows(L) {
  var fb = O[curFb];
  for (var i = 0; i < L.ents.length; i++) {
    var e = L.ents[i];
    if (e.sampler) continue;
    var o = slots[e.binding >> 1];
    if (o && o.f.depth && o.shadowDirty && !isAttachment(fb, o)) shadowOf(o);
  }
}
function applyState() {
  var p = O[curPipe];
  if (!p || !p.pl) {
    if (!p) bump('skipNoPipe'); else bump('skipPending');
    if (!pass && !pendingClear) return false;
    beginPass();  // a pending clear still has to happen
    return false;
  }
  if (!R) { bump('skipNoRings'); return false; }
  if (p.fbfetch) copyForFetch(O[curFb]);
  if (dPipe || dBG1 || prepEpoch !== depthEpoch) { prepShadows(p.L); prepEpoch = depthEpoch; }
  if (!beginPass()) { bump('skipNoFb'); return false; }
  var fb = O[curFb];
  if (dPipe) { pass.setPipeline(p.pl); dPipe = false; if (p.L !== boundL) dBG1 = true; }
  if (dVP) {
    var x = Math.max(0, vp[0]), y = Math.max(0, vp[1]);
    var w = Math.min(fb.w, vp[0] + vp[2]) - x, h = Math.min(fb.h, vp[1] + vp[3]) - y;
    var n = Math.min(1, Math.max(0, vp[4])), f = Math.min(1, Math.max(0, vp[5]));
    if (w > 0 && h > 0) pass.setViewport(x, y, w, h, Math.min(n, f), Math.max(n, f));
    dVP = false;
  }
  if (dSC) {
    var sx = Math.max(0, Math.min(fb.w, sc[0])), sy = Math.max(0, Math.min(fb.h, sc[1]));
    var sw = Math.max(0, Math.min(fb.w, sc[0] + sc[2]) - sx), sh = Math.max(0, Math.min(fb.h, sc[1] + sc[3]) - sy);
    pass.setScissorRect(sx, sy, sw, sh);
    dSC = false;
  }
  if (dVB) { pass.setVertexBuffer(0, vbuf); pass.setIndexBuffer(ibuf, 'uint16'); dVB = false; }
  // Group 0: only when the dynamic offsets change (uniform uploads, or a
  // switch between utility and game pipelines).
  var util = p.usage === 2, u0 = util ? utilOff : gxOff[0], u1 = util ? utilOff : gxOff[1], u2 = util ? utilOff : gxOff[2];
  if (dBG0 || u0 !== lastOff0[0] || u1 !== lastOff0[1] || u2 !== lastOff0[2]) {
    lastOff0[0] = u0; lastOff0[1] = u1; lastOff0[2] = u2;
    pass.setBindGroup(0, bg0, lastOff0);
    dBG0 = false;
  }
  if (dBG1) { pass.setBindGroup(1, bindGroup1(p.L)); boundL = p.L; dBG1 = false; }
  if (p.depthWrite && fb.depth) markDepthDirty(fb.depth);
  return true;
}
var dbgOn = !!globalThis.WGPU_DEBUG;
function traceDraw(n) {
  if (!(globalThis.WGPU_TRACE > 0)) return;
  globalThis.WGPU_TRACE--;
  var fb = O[curFb], ids = [];
  for (var i = 0; i < 8; i++) ids.push(slots[i] ? O.indexOf(slots[i]) : 0);
  if (W.trace && W.trace.length + 1 === globalThis.WGPU_SNAP_AT) W._snapNext = true;
  (W.trace || (W.trace = [])).push([fb && fb.color ? O.indexOf(fb.color) : -1, curPipe, ids.join(','), sc.join(','), n, O[curPipe] && O[curPipe].pl ? 1 : 0]);
}
function snapAfter() {
  var R = globalThis.WGPU_PIX;  // [first, last, x, y]: pixel after each draw in range
  if (R && W.trace) { var k = W.trace.length; if (k >= R[0] && k <= R[1]) { var fb0 = O[curFb], c0 = fb0 && fb0.color;
    if (!W._pixBuf) W._pixBuf = dev.createBuffer({ size: 256 * (R[1] - R[0] + 1), usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
    if (c0 && c0.w > R[2] && c0.h > R[3]) { endPass(); enc().copyTextureToBuffer({ texture: c0.t, origin: [R[2], R[3], 0] }, { buffer: W._pixBuf, offset: 256 * (k - R[0]), bytesPerRow: 256 }, [1, 1, 1]); } } }
  if (!W._snapNext) return; W._snapNext = false; var fb = O[curFb], c = fb && fb.color; if (!c) return; var t = dev.createTexture({ size: [c.w, c.h, 1], format: c.f.name, usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC }); endPass(); enc().copyTextureToTexture({ texture: c.t }, { texture: t }, [c.w, c.h, 1]); W.snapId = put({ t: t, w: c.w, h: c.h, layers: 1, levels: 1, f: c.f, views: {} }); }
W.draw = function(base, count) { if (dbgOn) traceDraw(count); if (applyState()) { pass.draw(count, 1, base, 0); stats.draws++; if (dbgOn) snapAfter(); } else stats.skipped = (stats.skipped || 0) + 1; };
W.drawIndexed = function(bi, count, bv) { if (dbgOn) traceDraw(count); if (applyState()) { pass.drawIndexed(count, 1, bi, bv, 0); stats.draws++; if (dbgOn) snapAfter(); } else stats.skipped = (stats.skipped || 0) + 1; };

// ---------------- batched commands ----------------
// Run a queue of state changes and draws written by the C++ side (see
// WgpuFlushCmds): one call from wasm instead of one per command.
W.exec = function(ptr, words) {
  try { execCmds(ptr, words); } catch (e) { err('batched commands failed', e); }
};
function execCmds(ptr, words) {
  var heap = H(), u32 = new Uint32Array(heap.buffer, ptr, words), f32 = new Float32Array(heap.buffer, ptr, words);
  var i = 0;
  while (i < words) {
    switch (u32[i]) {
    case 1: W.setTexture(u32[i + 1], u32[i + 2]); i += 3; break;
    case 2: W.setSampler(u32[i + 1], u32[i + 2], u32[i + 3]); i += 4; break;
    case 3: W.setViewport(f32[i + 1], f32[i + 2], f32[i + 3], f32[i + 4], f32[i + 5], f32[i + 6]); i += 7; break;
    case 4: W.setScissor(u32[i + 1] | 0, u32[i + 2] | 0, u32[i + 3] | 0, u32[i + 4] | 0); i += 5; break;
    case 5: W.setPipeline(u32[i + 1]); i += 2; break;
    case 6: W.draw(u32[i + 1], u32[i + 2]); i += 3; break;
    case 7: W.drawIndexed(u32[i + 1], u32[i + 2], u32[i + 3] | 0); i += 4; break;
    case 8: W.setUbo(u32[i + 1], u32[i + 2]); i += 3; break;
    default: err('bad batched command', u32[i], 'at', i); return;
    }
  }
}

// ---------------- readback / staging ----------------
// Staging textures (EFB readbacks, EFB copies to RAM). Map() on the C++ side
// never waits: it takes whatever has arrived. So a flush doesn't submit early;
// its buffers are mapped after the next natural submit (normally the frame's
// present), and the rows are written straight into the staging texture's
// memory in the wasm heap (`ptr`) when the map completes. Readback buffers are
// reused per staging texture (one free list per size).
var pendingMaps = [];
W.stCreate = function(ptr) { return put({ ptr: ptr, jobs: [], free: {}, arrived: 0, dead: false }); };
W.stDestroy = function(id) {
  var s = O[id];
  if (s) {
    s.dead = true;
    s.jobs.forEach(function(j) { trash.push(j.buf); });  // recorded copies may still use them
    Object.keys(s.free).forEach(function(k) { s.free[k].forEach(function(b) { b.destroy(); }); });
  }
  drop(id);
};
W.stCopyFrom = function(sid, tid, layer, level, sx, sy, w, h, dstOff, dstStride) {
  var s = O[sid], o = O[tid];
  if (!s || !o) return;
  var src = o, aspect = 'all';
  if (o.f.depth) {
    // D24S8 can't be copied out; read its r32float copy instead (same size).
    if (o.fmt === 10) { src = shadowOf(o); if (level || layer) return; }
    else aspect = 'depth-only';
  }
  o.ep = encEpoch;
  var bpt = src.f.bytes, bpr = align(w * bpt, 256), size = bpr * h;
  var list = s.free[size], buf = list && list.length ? list.pop() : null;
  if (!buf) { buf = dev.createBuffer({ size: size, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ }); bump('readbackBufs'); }
  endPass();
  enc().copyTextureToBuffer({ texture: src.t, mipLevel: level, origin: [sx, sy, layer], aspect: aspect },
                            { buffer: buf, bytesPerRow: bpr }, [w, h, 1]);
  s.jobs.push({ buf: buf, size: size, bpr: bpr, w: w, h: h, bpt: bpt, off: dstOff, stride: dstStride });
};
W.stFlush = function(sid) {
  var s = O[sid];
  if (!s || !s.jobs.length) return;
  for (var i = 0; i < s.jobs.length; i++) pendingMaps.push([s, s.jobs[i]]);
  s.jobs = [];
};
function mapReadbacks() {
  var list = pendingMaps; pendingMaps = [];
  list.forEach(function(e) {
    var s = e[0], j = e[1];
    j.buf.mapAsync(GPUMapMode.READ).then(function() {
      if (!s.dead) {
        var d = new Uint8Array(j.buf.getMappedRange()), heap = H(), rowBytes = j.w * j.bpt;
        if (rowBytes === j.bpr && rowBytes === j.stride) heap.set(d.subarray(0, rowBytes * j.h), s.ptr + j.off);
        else for (var r = 0; r < j.h; r++) heap.set(d.subarray(r * j.bpr, r * j.bpr + rowBytes), s.ptr + j.off + r * j.stride);
        s.arrived++;
      }
      j.buf.unmap();
      if (s.dead) { j.buf.destroy(); return; }
      (s.free[j.size] || (s.free[j.size] = [])).push(j.buf);
    }, function() { j.buf.destroy(); });
  });
}
// Data already sits in the staging texture's memory; report how many copies arrived.
W.stRead = function(sid, ptr) {
  var s = O[sid];
  if (!s) return 0;
  var n = s.arrived;
  s.arrived = 0;
  return n;
};
function afterSubmit() {
  if (pendingMaps.length) mapReadbacks();
  if (upUsed.length) upRecycle();
}

var bc = null, bctx = null, bfmt = null;
var IS_MOBILE = typeof navigator !== 'undefined' && /Android|iPhone|iPad|iPod|Mobile/i.test(navigator.userAgent || '');
var cv = null, cctx = null, cfmt = null, glTex = null, glFbo = null, glW = 0, glH = 0, glAllocW = 0, glAllocH = 0;
// The GL texture the frame goes through gets immutable storage once per size;
// each frame only replaces its contents (texSubImage2D) instead of
// re-specifying (reallocating) it with texImage2D.
function glFrameTex(gl, w, h) {
  if (!glTex || glAllocW !== w || glAllocH !== h) {
    if (glTex) gl.deleteTexture(glTex);
    glTex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, glTex);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, w, h);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    glAllocW = w; glAllocH = h;
  } else gl.bindTexture(gl.TEXTURE_2D, glTex);
}
var rb = [], rbData = null, rbW = 0, rbH = 0, rbFresh = false;
function readbackFrame(o) {
  var bpr = align(o.w * 4, 256), size = bpr * o.h, b = null;
  for (var i = 0; i < rb.length; i++) if (!rb[i].busy && rb[i].size === size) { b = rb[i]; break; }
  if (!b) {
    if (rb.length >= 3) { rb = rb.filter(function(x) { return x.busy; }); if (rb.length >= 3) { submit(); return; } }
    b = { buf: dev.createBuffer({ size: size, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ }), size: size, busy: false };
    rb.push(b);
  }
  endPass();
  enc().copyTextureToBuffer({ texture: o.t }, { buffer: b.buf, bytesPerRow: bpr }, [o.w, o.h, 1]);
  submit();
  b.busy = true;
  var w = o.w, h = o.h;
  b.buf.mapAsync(GPUMapMode.READ).then(function() {
    var d = new Uint8Array(b.buf.getMappedRange());
    if (!rbData || rbData.length !== w * h * 4) rbData = new Uint8Array(w * h * 4);
    if (bpr === w * 4) rbData.set(d.subarray(0, w * h * 4));
    else for (var r = 0; r < h; r++) rbData.set(d.subarray(r * bpr, r * bpr + w * 4), r * w * 4);
    b.buf.unmap(); b.busy = false;
    rbW = w; rbH = h; rbFresh = true;
  }, function() { b.busy = false; });
}
// GPU worker: frames go to the page as ImageBitmaps over a BroadcastChannel;
// the main thread draws the latest one into RetroArch's framebuffer.
var frameChan = false, foc = null, fctx = null, ffmt = null;
// Frames are posted to the page (the worker's own postMessage: the ImageBitmap
// is transferred, not copied). The page listens on this worker.
W.setFrameChannel = function() { frameChan = true; };
function presentToChannel(o) {
  if (!foc) foc = new OffscreenCanvas(o.w, o.h);
  if (foc.width !== o.w || foc.height !== o.h) { foc.width = o.w; foc.height = o.h; ffmt = null; }
  if (!fctx) fctx = foc.getContext('webgpu');
  if (ffmt !== o.f.name) {
    ffmt = o.f.name;
    fctx.configure({ device: dev, format: ffmt, usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT, alphaMode: 'opaque' });
  }
  endPass();
  enc().copyTextureToTexture({ texture: o.t }, { texture: fctx.getCurrentTexture() }, [o.w, o.h, 1]);
  submit();
  var bmp = foc.transferToImageBitmap();
  postMessage({ wgpuFrame: 1, b: bmp, w: o.w, h: o.h }, [bmp]);
  stats.framesSent = (stats.framesSent || 0) + 1;
}
W.present = function(tid, raFbo) {
  stats.presentTex = tid; stats.presentFbo = raFbo;
  var o = O[tid];
  if (!o) { submit(); return; }
  if (frameChan) {
    // Never throw from here: the page thread may be waiting on this call.
    try { presentToChannel(o); } catch (e) { err('worker present failed', e); }
    return;
  }
  // DOLPHIN_WEBGPU_PRESENT: 1 canvas (desktop default), 2 ImageBitmap (phone
  // default), 0 readback. A WebGPU canvas that isn't on the page is only
  // updated when the browser composites it, which phones seem to do rarely:
  // a picture every few seconds. transferToImageBitmap takes the frame now.
  var mode = globalThis.DOLPHIN_WEBGPU_PRESENT;
  mode = mode === undefined ? (globalThis.__wgpuHeadless ? 0 : (IS_MOBILE ? 2 : 1)) : +mode;
  if (mode === 2 && typeof OffscreenCanvas === 'undefined') mode = 1;
  var useCanvas = mode === 1, bmp = null;
  if (mode === 2) {
    if (!bc) bc = new OffscreenCanvas(o.w, o.h);
    if (bc.width !== o.w || bc.height !== o.h) { bc.width = o.w; bc.height = o.h; bfmt = null; }
    if (!bctx) bctx = bc.getContext('webgpu');
    if (bfmt !== o.f.name) {
      bfmt = o.f.name;
      bctx.configure({ device: dev, format: bfmt, usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT, alphaMode: 'opaque' });
    }
    endPass();
    enc().copyTextureToTexture({ texture: o.t }, { texture: bctx.getCurrentTexture() }, [o.w, o.h, 1]);
    submit();
    try { bmp = bc.transferToImageBitmap(); } catch (e) { bmp = null; }
  } else if (useCanvas) {
    if (!cv) {
      cv = document.createElement('canvas'); cctx = cv.getContext('webgpu');
      if (globalThis.DOLPHIN_WEBGPU_SHOW) { cv.style.cssText = 'position:fixed;left:0;top:0;width:480px;z-index:99999;border:2px solid red'; document.body.appendChild(cv); }
    }
    if (cv.width !== o.w || cv.height !== o.h) { cv.width = o.w; cv.height = o.h; cfmt = null; }
    if (cfmt !== o.f.name) {
      cfmt = o.f.name;
      cctx.configure({ device: dev, format: cfmt, usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT, alphaMode: 'opaque' });
    }
    endPass();
    enc().copyTextureToTexture({ texture: o.t }, { texture: cctx.getCurrentTexture() }, [o.w, o.h, 1]);
    submit();
  } else {
    readbackFrame(o);
  }
  var gl = env.gl();
  if (!gl) return;
  if (!glFbo) glFbo = gl.createFramebuffer();
  var pTex = gl.getParameter(gl.TEXTURE_BINDING_2D), pRead = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING),
      pDraw = gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING), sci = gl.isEnabled(gl.SCISSOR_TEST),
      pPBO = gl.getParameter(gl.PIXEL_UNPACK_BUFFER_BINDING);
  if (pPBO) gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, null);  // DOM/array uploads need no unpack buffer
  if (bmp) {
    glFrameTex(gl, o.w, o.h);
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, bmp);
    bmp.close();
    glW = o.w; glH = o.h;
  } else if (useCanvas) {
    glFrameTex(gl, o.w, o.h);
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, cv);
    glW = o.w; glH = o.h;
  } else if (rbFresh) {
    var pRow = gl.getParameter(gl.UNPACK_ROW_LENGTH),
        pAl = gl.getParameter(gl.UNPACK_ALIGNMENT), pSkR = gl.getParameter(gl.UNPACK_SKIP_ROWS), pSkP = gl.getParameter(gl.UNPACK_SKIP_PIXELS);
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0); gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
    gl.pixelStorei(gl.UNPACK_SKIP_ROWS, 0); gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, 0);
    glFrameTex(gl, rbW, rbH);
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, rbW, rbH, gl.RGBA, gl.UNSIGNED_BYTE, rbData);
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, pRow); gl.pixelStorei(gl.UNPACK_ALIGNMENT, pAl);
    gl.pixelStorei(gl.UNPACK_SKIP_ROWS, pSkR); gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, pSkP);
    glW = rbW; glH = rbH; rbFresh = false;
  }
  if (pPBO) gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, pPBO);
  if (glW) {
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, glFbo);
    gl.framebufferTexture2D(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, glTex, 0);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, raFbo ? env.GL.framebuffers[raFbo] : null);
    if (sci) gl.disable(gl.SCISSOR_TEST);
    gl.blitFramebuffer(0, 0, glW, glH, 0, glH, glW, 0, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    if (sci) gl.enable(gl.SCISSOR_TEST);
  }
  gl.bindTexture(gl.TEXTURE_2D, pTex);
  gl.bindFramebuffer(gl.READ_FRAMEBUFFER, pRead);
  gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, pDraw);
};
return W;
