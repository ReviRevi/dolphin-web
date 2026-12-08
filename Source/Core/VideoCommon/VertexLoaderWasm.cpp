// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VertexLoaderWasm.h"

#include <array>
#include <cstdint>

#include <emscripten.h>

#include "Common/Logging/Log.h"
#include "Core/PowerPC/CachedInterpreter/WasmEmitter.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/VertexLoader.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexLoaderUtils.h"

// Installs a compiled module in this thread's function table (each thread has
// its own table) and returns the slot, or 0 on failure.
EM_JS(int, dolphin_vl_install, (const unsigned char* ptr, int len), {
  try {
    ptr >>>= 0;
    var mod = new WebAssembly.Module(HEAPU8.slice(ptr, ptr + len));
    var inst = new WebAssembly.Instance(mod, { e: { t: wasmTable, m: wasmMemory } });
    var free = Module["__vlFree"] || (Module["__vlFree"] = []);
    var idx = free.length ? free.pop() : wasmTable.grow(1);
    wasmTable.set(idx, inst.exports["f"]);
    Module["wasmVertexLoaders"] = (Module["wasmVertexLoaders"] || 0) + 1;
    return idx;
  } catch (e) {
    Module["wasmVertexLoaderFailed"] = (Module["wasmVertexLoaderFailed"] || 0) + 1;
    if (Module["wasmVertexLoaderFailed"] <= 5) console.error("Dolphin vertex loader JIT: " + e);
    return 0;
  }
});
EM_JS(void, dolphin_vl_free, (int idx), {
  wasmTable.set(idx, null);
  (Module["__vlFree"] || (Module["__vlFree"] = [])).push(idx);
});
EM_JS(int, dolphin_vl_enabled, (), {
  var v = globalThis.DOLPHIN_WASM_VERTEX_LOADER;
  return v === undefined ? 1 : (+v ? 1 : 0);
});

bool VertexLoaderWasm::Enabled()
{
  static const bool enabled = dolphin_vl_enabled() != 0;
  return enabled;
}

namespace
{
using namespace WasmJit;

enum Local : u32
{
  L_SRC = 0,
  L_DST = 1,
  L_COUNT = 2,
  L_REM = 3,   // vertices left after this one (count - 1 down to 0), for zfreeze
  L_SKIP = 4,  // vertices skipped (position index 0xFF / 0xFFFF)
  L_ADDR = 5,  // base address of the current indexed attribute
  L_T = 6,
  L_V = 7,
  L_F0 = 8,  // f32 lanes of the current attribute
};

u32 Addr(const void* p)
{
  return static_cast<u32>(reinterpret_cast<uintptr_t>(p));
}

struct Data
{
  u32 base;  // local holding the base address
  u32 off;
};

class Gen
{
public:
  CodeWriter c;
  u32 src_ofs = 0;
  u32 dst_ofs = 0;
  PortableVertexDeclaration& decl;

  explicit Gen(PortableVertexDeclaration& d) : decl(d) {}

  void Bswap16()  // u16 in the low bits on the stack
  {
    c.LocalTee(L_T);
    c.I32Const(8);
    c.I32ShrU();
    c.LocalGet(L_T);
    c.I32Const(8);
    c.I32Shl();
    c.I32Or();
    c.I32ConstU(0xFFFF);
    c.I32And();
  }
  void Bswap32()
  {
    c.LocalTee(L_T);
    c.I32Const(8);
    c.I32Rotr();
    c.I32ConstU(0xFF00FF00);
    c.I32And();
    c.LocalGet(L_T);
    c.I32Const(8);
    c.I32Rotl();
    c.I32ConstU(0x00FF00FF);
    c.I32And();
    c.I32Or();
  }

  // Must be emitted at the top level of the vertex body: a skipped position
  // branches out of it with depth 0.
  Data GetVertexAddr(CPArray array, VertexComponentFormat attribute)
  {
    if (!IsIndexed(attribute))
      return {L_SRC, src_ofs};
    const bool i8 = attribute == VertexComponentFormat::Index8;
    c.LocalGet(L_SRC);
    if (i8)
    {
      c.I32Load8U(src_ofs);
    }
    else
    {
      c.I32Load16U(src_ofs);
      Bswap16();
    }
    src_ofs += i8 ? 1 : 2;
    c.LocalSet(L_ADDR);
    if (array == CPArray::Position)
    {
      c.LocalGet(L_ADDR);
      c.I32ConstU(i8 ? 0xFF : 0xFFFF);
      c.I32Eq();
      c.BrIf(0);
    }
    c.I32ConstU(Addr(&VertexLoaderManager::cached_arraybases[array]));
    c.I32Load();
    c.LocalGet(L_ADDR);
    c.I32ConstU(Addr(&g_main_cp_state.array_strides[array]));
    c.I32Load();
    c.I32Mul();
    c.I32Add();
    c.LocalSet(L_ADDR);
    return {L_ADDR, 0};
  }

  void Lane(int i, int count_in)
  {
    if (i < count_in)
      c.LocalGet(L_F0 + i);
    else
      c.F32Const(0.0f);
  }

  void ReadVertex(Data data, VertexComponentFormat attribute, ComponentFormat format, int count_in,
                  int count_out, bool dequantize, u8 scaling_exponent,
                  AttributeFormat* native_format)
  {
    const int elem_size = GetElementSize(format);
    const int load_bytes = elem_size * count_in;
    const u32 dest = dst_ofs;

    native_format->components = count_out;
    native_format->enable = true;
    native_format->offset = dst_ofs;
    native_format->type = ComponentFormat::Float;
    native_format->integer = false;
    dst_ofs += sizeof(float) * count_out;
    if (attribute == VertexComponentFormat::Direct)
      src_ofs += load_bytes;

    const bool is_float = format >= ComponentFormat::Float;
    for (int i = 0; i < count_in; i++)
    {
      c.LocalGet(data.base);
      switch (format)
      {
      case ComponentFormat::UByte:
        c.I32Load8U(data.off + i);
        c.F32ConvertI32S();
        break;
      case ComponentFormat::Byte:
        c.I32Load8S(data.off + i);
        c.F32ConvertI32S();
        break;
      case ComponentFormat::UShort:
        c.I32Load16U(data.off + 2 * i);
        Bswap16();
        c.F32ConvertI32S();
        break;
      case ComponentFormat::Short:
        c.I32Load16U(data.off + 2 * i);
        Bswap16();
        c.I32Extend16S();
        c.F32ConvertI32S();
        break;
      default:  // Float and the invalid formats, read as float like VertexLoaderX64
        c.I32Load(data.off + 4 * i);
        Bswap32();
        c.F32ReinterpretI32();
        break;
      }
      if (!is_float && dequantize && scaling_exponent)
      {
        c.F32Const(1.0f / static_cast<float>(1u << scaling_exponent));
        c.F32Mul();
      }
      c.LocalSet(L_F0 + i);
    }
    for (int i = 0; i < count_out; i++)
    {
      c.LocalGet(L_DST);
      Lane(i, count_in);
      c.F32Store(dest + 4 * i);
    }

    // zfreeze: the last vertices' positions and the last normal are cached.
    if (native_format == &decl.position)
    {
      c.LocalGet(L_REM);
      c.I32Const(3);
      c.I32LtU();
      c.If();
      for (int j = 0; j < 4; j++)
      {
        c.I32ConstU(Addr(VertexLoaderManager::position_cache.data()));
        c.LocalGet(L_REM);
        c.I32Const(16);
        c.I32Mul();
        c.I32Add();
        Lane(j, count_in);
        c.F32Store(4 * j);
      }
      c.End();
    }
    else
    {
      const float* cache = nullptr;
      if (native_format == &decl.normals[0])
        cache = VertexLoaderManager::normal_cache.data();
      else if (native_format == &decl.normals[1])
        cache = VertexLoaderManager::tangent_cache.data();
      else if (native_format == &decl.normals[2])
        cache = VertexLoaderManager::binormal_cache.data();
      if (cache)
      {
        c.LocalGet(L_REM);
        c.I32Eqz();
        c.If();
        for (int j = 0; j < 4; j++)
        {
          c.I32ConstU(Addr(cache));
          Lane(j, count_in);
          c.F32Store(4 * j);
        }
        c.End();
      }
    }
  }

  // 5- or 6- or 4-bit field to 8 bits, with the value of `field` in L_T.
  void Expand(int bits)
  {
    c.LocalTee(L_T);
    c.I32Const(8 - bits);
    c.I32Shl();
    c.LocalGet(L_T);
    c.I32Const(2 * bits - 8);
    c.I32ShrU();
    c.I32Or();
  }
  // Pushes ((L_V >> shift) & mask) expanded to 8 bits, shifted to byte `byte`.
  void Field(int shift, int bits, int byte)
  {
    c.LocalGet(L_V);
    if (shift)
    {
      c.I32Const(shift);
      c.I32ShrU();
    }
    c.I32ConstU((1u << bits) - 1);
    c.I32And();
    if (bits == 4)
    {
      c.I32Const(17);
      c.I32Mul();
    }
    else
    {
      Expand(bits);
    }
    if (byte)
    {
      c.I32Const(8 * byte);
      c.I32Shl();
    }
  }

  void ReadColor(Data data, VertexComponentFormat attribute, ColorFormat format)
  {
    int load_bytes = 0;
    c.LocalGet(L_DST);
    switch (format)
    {
    case ColorFormat::RGB888:
    case ColorFormat::RGB888x:
    case ColorFormat::RGBA8888:
      c.LocalGet(data.base);
      c.I32Load(data.off);
      if (format != ColorFormat::RGBA8888)
      {
        c.I32ConstU(0xFF000000);
        c.I32Or();
      }
      load_bytes = format == ColorFormat::RGB888 ? 3 : 4;
      break;
    case ColorFormat::RGB565:
      c.LocalGet(data.base);
      c.I32Load16U(data.off);
      Bswap16();
      c.LocalSet(L_V);
      Field(11, 5, 0);
      Field(5, 6, 1);
      c.I32Or();
      Field(0, 5, 2);
      c.I32Or();
      c.I32ConstU(0xFF000000);
      c.I32Or();
      load_bytes = 2;
      break;
    case ColorFormat::RGBA4444:
      c.LocalGet(data.base);
      c.I32Load16U(data.off);
      Bswap16();
      c.LocalSet(L_V);
      Field(12, 4, 0);
      Field(8, 4, 1);
      c.I32Or();
      Field(4, 4, 2);
      c.I32Or();
      Field(0, 4, 3);
      c.I32Or();
      load_bytes = 2;
      break;
    case ColorFormat::RGBA6666:
    default:
      c.LocalGet(data.base);
      c.I32Load8U(data.off);
      c.I32Const(16);
      c.I32Shl();
      c.LocalGet(data.base);
      c.I32Load8U(data.off + 1);
      c.I32Const(8);
      c.I32Shl();
      c.I32Or();
      c.LocalGet(data.base);
      c.I32Load8U(data.off + 2);
      c.I32Or();
      c.LocalSet(L_V);
      Field(18, 6, 0);
      Field(12, 6, 1);
      c.I32Or();
      Field(6, 6, 2);
      c.I32Or();
      Field(0, 6, 3);
      c.I32Or();
      load_bytes = 3;
      break;
    }
    c.I32Store(dst_ofs);
    if (attribute == VertexComponentFormat::Direct)
      src_ofs += load_bytes;
  }
};
}  // namespace

VertexLoaderWasm::VertexLoaderWasm(const TVtxDesc& vtx_desc, const VAT& vtx_att)
    : VertexLoaderBase(vtx_desc, vtx_att), m_thread(std::this_thread::get_id())
{
  Generate();
}

VertexLoaderWasm::~VertexLoaderWasm()
{
  if (m_fn && std::this_thread::get_id() == m_thread)
    dolphin_vl_free(m_fn);
}

void VertexLoaderWasm::Generate()
{
  Gen g(m_native_vtx_decl);
  CodeWriter& c = g.c;

  // remaining = count - 1; skipped = 0
  c.LocalGet(L_COUNT);
  c.I32Const(1);
  c.I32Sub();
  c.LocalSet(L_REM);

  c.Loop();
  c.Block();  // $after
  c.Block();  // $skipped (a skipped vertex branches here: src advances, dst doesn't)

  if (m_VtxDesc.low.PosMatIdx)
  {
    c.LocalGet(L_SRC);
    c.I32Load8U(g.src_ofs);
    c.I32Const(0x3F);
    c.I32And();
    c.LocalSet(L_V);
    c.LocalGet(L_DST);
    c.LocalGet(L_V);
    c.I32Store(g.dst_ofs);
    c.LocalGet(L_REM);
    c.I32Const(3);
    c.I32LtU();
    c.If();
    c.I32ConstU(Addr(VertexLoaderManager::position_matrix_index_cache.data()));
    c.LocalGet(L_REM);
    c.I32Const(4);
    c.I32Mul();
    c.I32Add();
    c.LocalGet(L_V);
    c.I32Store(0);
    c.End();

    m_native_vtx_decl.posmtx.components = 4;
    m_native_vtx_decl.posmtx.enable = true;
    m_native_vtx_decl.posmtx.offset = g.dst_ofs;
    m_native_vtx_decl.posmtx.type = ComponentFormat::UByte;
    m_native_vtx_decl.posmtx.integer = true;
    g.src_ofs += sizeof(u8);
    g.dst_ofs += sizeof(u32);
  }

  std::array<u32, 8> texmatidx_ofs{};
  for (size_t i = 0; i < m_VtxDesc.low.TexMatIdx.Size(); i++)
  {
    if (m_VtxDesc.low.TexMatIdx[i])
      texmatidx_ofs[i] = g.src_ofs++;
  }

  Data data = g.GetVertexAddr(CPArray::Position, m_VtxDesc.low.Position);
  const int pos_elements = m_VtxAttr.g0.PosElements == CoordComponentCount::XY ? 2 : 3;
  g.ReadVertex(data, m_VtxDesc.low.Position, m_VtxAttr.g0.PosFormat, pos_elements, pos_elements,
               m_VtxAttr.g0.ByteDequant, m_VtxAttr.g0.PosFrac, &m_native_vtx_decl.position);

  if (m_VtxDesc.low.Normal != VertexComponentFormat::NotPresent)
  {
    static constexpr Common::EnumMap<u8, ComponentFormat::InvalidFloat7> SCALE_MAP = {7, 6, 15, 14,
                                                                                      0, 0, 0,  0};
    const u8 scaling_exponent = SCALE_MAP[m_VtxAttr.g0.NormalFormat];

    data = g.GetVertexAddr(CPArray::Normal, m_VtxDesc.low.Normal);
    g.ReadVertex(data, m_VtxDesc.low.Normal, m_VtxAttr.g0.NormalFormat, 3, 3, true,
                 scaling_exponent, &m_native_vtx_decl.normals[0]);

    if (m_VtxAttr.g0.NormalElements == NormalComponentCount::NTB)
    {
      const bool index3 = IsIndexed(m_VtxDesc.low.Normal) && m_VtxAttr.g0.NormalIndex3;
      const int elem_size = GetElementSize(m_VtxAttr.g0.NormalFormat);
      const u32 load_bytes = elem_size * 3;

      if (index3)
        data = g.GetVertexAddr(CPArray::Normal, m_VtxDesc.low.Normal);
      Data tangent = data;
      tangent.off += load_bytes;
      g.ReadVertex(tangent, m_VtxDesc.low.Normal, m_VtxAttr.g0.NormalFormat, 3, 3, true,
                   scaling_exponent, &m_native_vtx_decl.normals[1]);

      if (index3)
        data = g.GetVertexAddr(CPArray::Normal, m_VtxDesc.low.Normal);
      Data binormal = data;
      binormal.off += load_bytes * 2;
      g.ReadVertex(binormal, m_VtxDesc.low.Normal, m_VtxAttr.g0.NormalFormat, 3, 3, true,
                   scaling_exponent, &m_native_vtx_decl.normals[2]);
    }
  }

  for (u8 i = 0; i < m_VtxDesc.low.Color.Size(); i++)
  {
    if (m_VtxDesc.low.Color[i] != VertexComponentFormat::NotPresent)
    {
      data = g.GetVertexAddr(CPArray::Color0 + i, m_VtxDesc.low.Color[i]);
      g.ReadColor(data, m_VtxDesc.low.Color[i], m_VtxAttr.GetColorFormat(i));
      m_native_vtx_decl.colors[i].components = 4;
      m_native_vtx_decl.colors[i].enable = true;
      m_native_vtx_decl.colors[i].offset = g.dst_ofs;
      m_native_vtx_decl.colors[i].type = ComponentFormat::UByte;
      m_native_vtx_decl.colors[i].integer = false;
      g.dst_ofs += 4;
    }
  }

  for (u8 i = 0; i < m_VtxDesc.high.TexCoord.Size(); i++)
  {
    const int elements = m_VtxAttr.GetTexElements(i) == TexComponentCount::ST ? 2 : 1;
    if (m_VtxDesc.high.TexCoord[i] != VertexComponentFormat::NotPresent)
    {
      data = g.GetVertexAddr(CPArray::TexCoord0 + i, m_VtxDesc.high.TexCoord[i]);
      g.ReadVertex(data, m_VtxDesc.high.TexCoord[i], m_VtxAttr.GetTexFormat(i), elements,
                   m_VtxDesc.low.TexMatIdx[i] ? 2 : elements, m_VtxAttr.g0.ByteDequant,
                   m_VtxAttr.GetTexFrac(i), &m_native_vtx_decl.texcoords[i]);
    }
    if (m_VtxDesc.low.TexMatIdx[i])
    {
      m_native_vtx_decl.texcoords[i].components = 3;
      m_native_vtx_decl.texcoords[i].enable = true;
      m_native_vtx_decl.texcoords[i].type = ComponentFormat::Float;
      m_native_vtx_decl.texcoords[i].integer = false;
      if (m_VtxDesc.high.TexCoord[i] != VertexComponentFormat::NotPresent)
      {
        c.LocalGet(L_DST);
        c.LocalGet(L_SRC);
        c.I32Load8U(texmatidx_ofs[i]);
        c.F32ConvertI32S();
        c.F32Store(g.dst_ofs);
        g.dst_ofs += sizeof(float);
      }
      else
      {
        m_native_vtx_decl.texcoords[i].offset = g.dst_ofs;
        c.LocalGet(L_DST);
        c.F32Const(0.0f);
        c.F32Store(g.dst_ofs);
        c.LocalGet(L_DST);
        c.F32Const(0.0f);
        c.F32Store(g.dst_ofs + 4);
        c.LocalGet(L_DST);
        c.LocalGet(L_SRC);
        c.I32Load8U(texmatidx_ofs[i]);
        c.F32ConvertI32S();
        c.F32Store(g.dst_ofs + 8);
        g.dst_ofs += sizeof(float) * 3;
      }
    }
  }

  // Written vertex: advance dst.
  c.LocalGet(L_DST);
  c.I32ConstU(g.dst_ofs);
  c.I32Add();
  c.LocalSet(L_DST);
  c.Br(1);  // -> $after
  c.End();  // $skipped
  c.LocalGet(L_SKIP);
  c.I32Const(1);
  c.I32Add();
  c.LocalSet(L_SKIP);
  c.End();  // $after

  c.LocalGet(L_SRC);
  c.I32ConstU(g.src_ofs);
  c.I32Add();
  c.LocalSet(L_SRC);
  c.LocalGet(L_REM);
  c.I32Const(1);
  c.I32Sub();
  c.LocalTee(L_REM);
  c.I32Const(0);
  c.I32GeS();
  c.BrIf(0);  // -> loop
  c.End();    // loop

  c.LocalGet(L_COUNT);
  c.LocalGet(L_SKIP);
  c.I32Sub();

  m_native_vtx_decl.stride = g.dst_ofs;
  if (g.src_ofs != m_vertex_size)
  {
    ERROR_LOG_FMT(VIDEO, "Wasm vertex loader: size {} != expected {}", g.src_ofs, m_vertex_size);
    return;
  }

  const std::vector<u8> module =
      BuildModule({{5, I32}, {3, F32}}, c.bytes, "vertex_loader", TYPE_I_III);
  m_fn = dolphin_vl_install(module.data(), static_cast<int>(module.size()));
}

int VertexLoaderWasm::RunVertices(const u8* src, u8* dst, int count)
{
  m_numLoadedVertices += count;
  if (count <= 0)
    return 0;
  if (std::this_thread::get_id() != m_thread)
  {
    // The function only exists in the table of the thread that compiled it.
    if (!m_fallback)
      m_fallback = std::make_unique<VertexLoader>(m_VtxDesc, m_VtxAttr);
    return m_fallback->RunVertices(src, dst, count);
  }
  using Fn = int (*)(const u8*, u8*, int);
  return reinterpret_cast<Fn>(static_cast<uintptr_t>(m_fn))(src, dst, count);
}
