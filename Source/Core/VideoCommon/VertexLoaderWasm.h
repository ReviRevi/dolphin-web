// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Vertex loader for the browser build: each vertex format is compiled to a
// small WebAssembly function, the way VertexLoaderX64 / VertexLoaderARM64 emit
// native code. Mirrors VertexLoaderX64's output exactly (same native vertex
// declaration, same zfreeze caches, same skipped-vertex handling).

#pragma once

#include <memory>
#include <thread>

#include "VideoCommon/VertexLoaderBase.h"

class VertexLoaderWasm final : public VertexLoaderBase
{
public:
  VertexLoaderWasm(const TVtxDesc& vtx_desc, const VAT& vtx_att);
  ~VertexLoaderWasm() override;

  // False when compiling or installing the function failed; the caller then
  // uses the software loader.
  bool IsValid() const { return m_fn != 0; }

  int RunVertices(const u8* src, u8* dst, int count) override;

  // Page switch: globalThis.DOLPHIN_WASM_VERTEX_LOADER = 0 turns it off.
  static bool Enabled();

private:
  void Generate();

  int m_fn = 0;  // function table index (per thread: only valid on m_thread)
  std::thread::id m_thread;
  std::unique_ptr<VertexLoaderBase> m_fallback;  // used from any other thread
};
