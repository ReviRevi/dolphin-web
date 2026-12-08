// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// WebAssembly JIT tier for the Cached Interpreter (Emscripten builds only).
//
// WebAssembly can't run machine code it writes into memory, but it can compile
// a new module at run time and call it through the function table. Once a
// block has run WASM_JIT_THRESHOLD times, its callback list is translated into
// a WebAssembly function that does the same work without the dispatch loop:
//
//   Interpret<..>            -> direct call of the Interpreter instruction
//                               (or inline WebAssembly, see EmitInline)
//   every other callback     -> call it with its operands; return if it
//                               returns 0 (block exit)
//
// The function is compiled with `new WebAssembly.Module`, instantiated with
// the main module's table and memory, and put in the table; its index goes in
// the block's WasmEntry operands, which ExecuteOneBlock checks first.
//
// The table is per thread, so compiled blocks may only run on the thread that
// compiled them. On the web the CPU always runs on the browser's main thread
// (single-core mode, see DolphinLibretro/Boot.cpp), so this holds.

#ifdef __EMSCRIPTEN__

#include "Core/PowerPC/CachedInterpreter/CachedInterpreter.h"

#include <cmath>
#include <limits>
#include <cstdio>
#include <cstddef>
#include <functional>
#include <ostream>
#include <map>
#include <vector>

#include <emscripten.h>
#include <fmt/ostream.h>

#include <algorithm>
#include <string>

#include "Common/Logging/Log.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/ConditionRegister.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/MMU.h"
#include "Core/System.h"
#include "Core/Debugger/BranchWatch.h"
#include "Core/PowerPC/CachedInterpreter/WasmEmitter.h"
#include "Common/GL/GLUtil.h"
#include "Common/FloatUtils.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"

// clang-format off
// Instantiates a module of `count` block functions (exports f0..f<count-1>)
// and puts each in a free table slot; dolphin_wasm_jit_slot(i) then returns
// function i's slot. Returns count, or 0 if the module failed (nothing
// installed). The slots come back as return values: writing them into wasm
// memory from here failed silently on the CPU thread in dual core (a worker
// whose HEAPU32 view wasn't current), which left batched blocks marked
// compiled with no code: they ran in the Interpreter for good.
EM_JS(int, dolphin_wasm_jit_install, (const unsigned char* ptr, int len, int count, unsigned addr), {
  try {
    // Pointers past 2 GB arrive as negative numbers: make them unsigned.
    ptr >>>= 0;
    var mod = new WebAssembly.Module(HEAPU8.slice(ptr, ptr + len));
    var inst = new WebAssembly.Instance(mod, { e: { t: wasmTable, m: wasmMemory } });
    var free = Module["__wasmJitFree"] || (Module["__wasmJitFree"] = []);
    var own = Module["__wasmJitOwn"] || (Module["__wasmJitOwn"] = {});
    var slots = Module["__wasmJitSlots"] = [];
    for (var i = 0; i < count; i++) {
      var idx = free.length ? free.pop() : wasmTable.grow(1);
      wasmTable.set(idx, inst.exports["f" + i]);
      own[idx] = 1;
      slots.push(idx);
    }
    Module["wasmJitBlocks"] = (Module["wasmJitBlocks"] || 0) + count;
    Module["wasmJitModules"] = (Module["wasmJitModules"] || 0) + 1;
    return count;
  } catch (e) {
    // Counted and printed with console.error directly: EmulatorJS may not
    // forward Emscripten's err() to the console.
    Module["wasmJitFailed"] = (Module["wasmJitFailed"] || 0) + 1;
    var list = Module["wasmJitFailures"] || (Module["wasmJitFailures"] = []);
    var a = (addr >>> 0).toString(16);
    if (list.length < 20) list.push(a + ": " + e);
    if (list.length <= 5) console.error("Dolphin WebAssembly JIT: block " + a + ": " + e);
    return 0;
  }
});

EM_JS(int, dolphin_wasm_jit_slot, (int i), { return Module["__wasmJitSlots"][i] | 0; });

// JIT mode, from the page: globalThis.DOLPHIN_WASM_JIT = 0 (off: plain Cached
// Interpreter), 1 (compile blocks, but only as calls into the Interpreter) or
// 2 (default: inline code). Read when a block is compiled.
EM_JS(void, dolphin_print_text, (const char* text), { console.log(UTF8ToString(text >>> 0)); });
EM_JS(int, dolphin_wasm_jit_mode, (), {
  var m = globalThis["DOLPHIN_WASM_JIT"];
  return typeof m === "number" ? m : 2;
});

// Whether the browser supports WebAssembly tail calls (return_call_indirect):
// then a block jumps straight into the next block instead of returning it to
// the C++ loop. Checked once with a tiny module.
EM_JS(int, dolphin_wasm_jit_tailcalls, (), {
  if (Module["__wasmJitTail"] === undefined) {
    // (module (table 1 funcref) (type (func)) (func (return_call_indirect (type 0) (i32.const 0))))
    var bytes = new Uint8Array([0,97,115,109,1,0,0,0, 1,4,1,96,0,0, 3,2,1,0, 4,4,1,112,0,1,
                                10,9,1,7,0,65,0,19,0,0,11]);
    var ok = false;
    try { ok = WebAssembly.validate(bytes); } catch (e) {}
    Module["__wasmJitTail"] = ok ? 1 : 0;
  }
  return Module["__wasmJitTail"];
});

// Debugging aid: globalThis.DOLPHIN_WASM_JIT_DISABLE is a bitmask of
// instruction groups to leave to the Interpreter (see WasmJitGroup).
EM_JS(int, dolphin_wasm_jit_disabled_groups, (), {
  var m = globalThis["DOLPHIN_WASM_JIT_DISABLE"];
  return typeof m === "number" ? m : 0;
});

// Tuning aid: globalThis.DOLPHIN_WASM_JIT_DUMP = "803464e4,8032697c" keeps the
// compiled module of those blocks (hex PPC addresses, as in a profile's
// ppc_<address> names) in Module.wasmJitDumps as base64.
EM_JS(void, dolphin_wasm_jit_maybe_dump, (const unsigned char* ptr, int len, unsigned addr), {
  var list = globalThis["DOLPHIN_WASM_JIT_DUMP"];
  if (!list) return;
  if (!Module["__wasmJitDumpSet"])
    Module["__wasmJitDumpSet"] = new Set(String(list).toLowerCase().split(/[ ,]+/).map(function(x) { return x.replace(/^0x|^ppc_/, ''); }));
  var a = (addr >>> 0).toString(16);
  if (!Module["__wasmJitDumpSet"].has(a) && !Module["__wasmJitDumpSet"].has("all")) return;
  ptr >>>= 0;
  var b = HEAPU8.slice(ptr, ptr + len), s = '';
  for (var i = 0; i < b.length; i++) s += String.fromCharCode(b[i]);
  (Module["wasmJitDumps"] || (Module["wasmJitDumps"] = {}))[a] = btoa(s);
  console.log('[wasm jit] dumped block ' + a + ' (' + len + ' bytes)');
});

// Statistics for tuning: which instructions fell back to the Interpreter.
EM_JS(void, dolphin_wasm_jit_note_fallback, (const char* name), {
  var s = Module["wasmJitFallbacks"] || (Module["wasmJitFallbacks"] = {});
  var n = UTF8ToString(name >>> 0);
  s[n] = (s[n] || 0) + 1;
});

// Every thread has its own function table. In dual core, blocks are compiled
// and installed on the CPU thread (a worker), but may be destroyed from another
// thread: only free slots this thread installed (other threads' indices could
// name unrelated functions here). A slot installed elsewhere just stays
// allocated there; the block's entry no longer points at it.
EM_JS(void, dolphin_wasm_jit_free, (int idx), {
  var own = Module["__wasmJitOwn"];
  if (!own || !own[idx]) return;
  delete own[idx];
  wasmTable.set(idx, null);
  (Module["__wasmJitFree"] || (Module["__wasmJitFree"] = [])).push(idx);
});
// clang-format on


namespace
{
constexpr u32 WASM_JIT_NEVER = 0xffffffff;    // compile failed: stay interpreted
constexpr u32 WASM_JIT_PENDING = 0xfffffffe;  // compiled, waiting in the batch

// Locals of a compiled block function.
enum Local : u32
{
  L_EA = 0,    // effective address
  L_E = 1,     // BAT table entry
  L_PHYS = 2,  // physical address
  L_WI = 3,    // write-through / cache-inhibited bit from the BAT
  L_HOST = 4,  // host address of the access
  L_T = 5,     // scratch
  L_V = 6,     // result value
  L_V2 = 7,    // second value (psq_st's ps1); never touched by Translate
  L_GPR0 = 8,  // r0..r31 cached in locals (Emitter::PushGPR / SetGPR)
  L_I32_COUNT = 8 + 32,
  L_X = L_I32_COUNT,  // i64 scratch
  L_X2,               // i64 scratch
  L_I64_END,
  L_F0 = L_I64_END,   // f64 scratch
  L_F1,
  L_F2,
  L_F3,
  L_F4,
  L_F5,
  L_PS0,  // ps0/ps1 of f0..f31 cached in locals (Emitter::UseF), index 2*r+half
  L_F64_END = L_PS0 + 64,
};
constexpr u32 L_I64_COUNT = L_I64_END - L_X;
constexpr u32 L_F64_COUNT = L_F64_END - L_F0;

// Gather pipe overflow check after an inline write (GPFifoManager::FastCheckGatherPipe).
static void WasmJitGatherCheck(u32 gpfifo, u32)
{
  reinterpret_cast<GPFifo::GPFifoManager*>(static_cast<uintptr_t>(gpfifo))->FastCheckGatherPipe();
}

// Everything the inline code needs to know about the emulated machine. The
// addresses are fixed for the lifetime of the emulation (and blocks are
// thrown away with the JIT cache when they change).
struct Machine
{
  u32 ppc;          // &PowerPCState
  u32 gpr;          // offsetof(gpr)
  u32 cr;           // offsetof(cr.fields)
  u32 msr;          // offsetof(msr)
  u32 xer_ca;       // offsetof(xer_ca)
  u32 xer_so_ov;    // offsetof(xer_so_ov)
  u32 xer_stringctrl;  // offsetof(xer_stringctrl)
  u32 dcache;       // offsetof(m_enable_dcache)
  u32 cr_table;     // &ConditionRegister::s_crTable
  u32 dbat;         // &MMU::m_dbat_table
  u32 ram;          // Memory::GetRAM()
  u32 ram_mask;
  u32 exram;        // Memory::GetEXRAM() (0 on GameCube)
  u32 exram_size;
  u32 pc;           // offsetof(pc)
  u32 npc;          // offsetof(npc)
  u32 spr;          // offsetof(spr)
  u32 downcount;    // offsetof(downcount)
  u32 feature_flags;  // offsetof(feature_flags)
  u32 ps;           // offsetof(ps): paired singles, {u64 ps0, ps1} as double bits
  u32 fpscr;        // offsetof(fpscr)
  u32 gp_ptr;       // offsetof(gather_pipe_ptr)
  u32 gp_base;      // offsetof(gather_pipe_base_ptr)
  u32 gpfifo;       // &GPFifoManager
  u32 ram_size;     // Memory::GetRamSizeReal()
  bool fast_ram;    // 0x80000000 + [0, ram_size) is BAT-mapped to RAM, cached, and
                    // data cache emulation is off: see Translate
  bool dr;          // the block runs with MSR.DR set (blocks are per MSR.DR/IR,
                    // and instructions that change the MSR end the block)
};

class Emitter
{
public:
  Emitter(WasmJit::CodeWriter& c, const Machine& m) : c(c), m(m) {}

  // ---- registers ----
  // GPRs live in locals within a block: loaded on first use, written back
  // (Flush) before anything that reads PowerPCState (Interpreter calls,
  // callbacks, block exit) and reloaded after anything that may write it.
  //
  // Rule for control flow: a register must not be loaded for the first time
  // inside a conditional path (its local would be stale on the other path),
  // so ops Use() their registers before branching.
  void PushGPR(u32 r)
  {
    Use(r);
    c.LocalGet(L_GPR0 + r);
  }
  void Use(u32 r)
  {
    if (loaded & (1u << r))
      return;
    c.I32ConstU(m.ppc);
    c.I32Load(m.gpr + 4 * r);
    c.LocalSet(L_GPR0 + r);
    loaded |= 1u << r;
  }
  // r = value()
  template <typename F>
  void SetGPR(u32 r, F value)
  {
    value();
    c.LocalSet(L_GPR0 + r);
    loaded |= 1u << r;
    dirty |= 1u << r;
  }
  void SetGPRFromLocal(u32 r, u32 local)
  {
    SetGPR(r, [&] { c.LocalGet(local); });
  }
  // Write dirty registers back to PowerPCState. With `keep_dirty`, only emit
  // the stores (for one branch of a conditional; the other branch still has
  // them dirty).
  void Flush(bool keep_dirty = false)
  {
    for (u32 r = 0; r < 32; r++)
    {
      if (!(dirty & (1u << r)))
        continue;
      c.I32ConstU(m.ppc);
      c.LocalGet(L_GPR0 + r);
      c.I32Store(m.gpr + 4 * r);
    }
    if (!keep_dirty)
      dirty = 0;
    FlushF(keep_dirty);
  }
  // After something that may have written registers in PowerPCState.
  void Invalidate() { loaded = dirty = 0; floaded = 0; fdirty = 0; }
  // Reload r from PowerPCState into its local (it stays marked loaded).
  void Reload(u32 r)
  {
    c.I32ConstU(m.ppc);
    c.I32Load(m.gpr + 4 * r);
    c.LocalSet(L_GPR0 + r);
  }

  u32 loaded = 0;
  u32 dirty = 0;

  void PushRAOrZero(u32 ra)
  {
    if (ra)
      PushGPR(ra);
    else
      c.I32Const(0);
  }

  // CR0 from a 32-bit result in `local` (Interpreter::Helper_UpdateCR0).
  void UpdateCR0(u32 local)
  {
    c.I32ConstU(m.ppc);
    c.LocalGet(local);
    c.I64ExtendI32S();
    c.LocalGet(local);
    c.I32Eqz();
    c.I64ExtendI32U();
    c.I64Const(63);
    c.I64Shl();
    c.I64Or();
    c.I64Const(static_cast<s64>(~(1ULL << PowerPC::CR_EMU_SO_BIT)));
    c.I64And();
    PushSO();
    c.I64ExtendI32U();
    c.I64Const(PowerPC::CR_EMU_SO_BIT);
    c.I64Shl();
    c.I64Or();
    c.I64Store(m.cr);
  }
  void PushSO()
  {
    c.I32ConstU(m.ppc);
    c.I32Load8U(m.xer_so_ov);
    c.I32Const(1);
    c.I32ShrU();
  }
  // CR field from an LT/GT/EQ comparison of locals L_T (a) and L_V (b)
  // (Interpreter::Helper_IntCompare).
  void Compare(u32 crf, bool is_signed)
  {
    c.I32ConstU(m.ppc);
    // index = LT*8 | GT*4 | EQ*2 | SO
    c.LocalGet(L_T);
    c.LocalGet(L_V);
    is_signed ? c.I32LtS() : c.I32LtU();
    c.I32Const(3);
    c.I32Shl();
    c.LocalGet(L_T);
    c.LocalGet(L_V);
    is_signed ? c.I32GtS() : c.I32GtU();
    c.I32Const(2);
    c.I32Shl();
    c.I32Or();
    c.LocalGet(L_T);
    c.LocalGet(L_V);
    c.I32Eq();
    c.I32Const(1);
    c.I32Shl();
    c.I32Or();
    PushSO();
    c.I32Or();
    c.I32Const(3);
    c.I32Shl();
    c.I32ConstU(m.cr_table);
    c.I32Add();
    c.I64Load();
    c.I64Store(m.cr + 8 * crf);
  }
  void SetCarryFromStack()
  {
    // value (0/1) on the stack -> xer_ca
    c.LocalSet(L_T);
    c.I32ConstU(m.ppc);
    c.LocalGet(L_T);
    c.I32Store8(m.xer_ca);
  }
  void PushCarry()
  {
    c.I32ConstU(m.ppc);
    c.I32Load8U(m.xer_ca);
  }

  // Pushes CR bit `bi` (0/1), like ConditionRegister::GetBit.
  void PushCRBit(u32 bi)
  {
    c.I32ConstU(m.ppc);
    c.I64Load(m.cr + 8 * (bi >> 2));
    switch (bi & 3)
    {
    case 0:  // LT: bit 62
      c.I64Const(PowerPC::CR_EMU_LT_BIT);
      c.I64ShrU();
      c.I32WrapI64();
      c.I32Const(1);
      c.I32And();
      break;
    case 1:  // GT: (s64)cr_val > 0
      c.I64Const(0);
      c.I64GtS();
      break;
    case 2:  // EQ: low 32 bits are zero
      c.I32WrapI64();
      c.I32Eqz();
      break;
    default:  // SO: bit 59
      c.I64Const(PowerPC::CR_EMU_SO_BIT);
      c.I64ShrU();
      c.I32WrapI64();
      c.I32Const(1);
      c.I32And();
      break;
    }
  }
  // ConditionRegister::GetField: the 4-bit LT|GT|EQ|SO value of a CR field.
  void PushCRField(u32 crf)
  {
    for (u32 i = 0; i < 4; i++)
    {
      PushCRBit(crf * 4 + i);
      if (i != 3)
      {
        c.I32Const(3 - i);
        c.I32Shl();
      }
      if (i != 0)
        c.I32Or();
    }
  }
  // ConditionRegister::SetField from the 4-bit value on the stack.
  void StoreCRField(u32 crf)
  {
    c.I32Const(3);
    c.I32Shl();
    c.I32ConstU(m.cr_table);
    c.I32Add();
    c.I64Load();
    c.LocalSet(L_X);
    c.I32ConstU(m.ppc);
    c.LocalGet(L_X);
    c.I64Store(m.cr + 8 * crf);
  }
  void PushSPR(u32 index)
  {
    c.I32ConstU(m.ppc);
    c.I32Load(m.spr + 4 * index);
  }
  template <typename F>
  void SetSPR(u32 index, F value)
  {
    c.I32ConstU(m.ppc);
    value();
    c.I32Store(m.spr + 4 * index);
  }
  void SetNPC(u32 local)
  {
    c.I32ConstU(m.ppc);
    c.LocalGet(local);
    c.I32Store(m.npc);
  }


  // ---- floating point ----
  // Paired-single registers: write-through cache in locals. UseF loads a
  // register's two halves into locals; it's only called at the start of an
  // instruction (top level), so a cached value is valid on every path. Reads
  // use the local when cached, else PowerPCState. Stores always go to
  // PowerPCState too (no dirty state), and update the local when cached.
  // Anything that may write PowerPCState FPRs invalidates (Invalidate) or
  // refreshes (ReloadF) the cache.
  u32 PSOff(u32 r, u32 half) const { return m.ps + 16 * r + 8 * half; }
  u64 floaded = 0;
  // Deferred FPR stores (fdefer): a store to a cached half only updates its
  // local and marks it dirty; Flush writes dirty halves back, like GPRs.
  u64 fdirty = 0;
  bool fdefer = false;
  bool FCached(u32 r, u32 half) const { return (floaded >> (2 * r + half)) & 1; }
  void FlushF(bool keep_dirty = false)
  {
    for (u32 b = 0; b < 64; b++)
    {
      if (!((fdirty >> b) & 1))
        continue;
      c.I32ConstU(m.ppc);
      c.LocalGet(L_PS0 + b);
      c.F64Store(PSOff(b >> 1, b & 1));
    }
    if (!keep_dirty)
      fdirty = 0;
  }
  void UseF(u32 r)
  {
    for (u32 h = 0; h < 2; h++)
    {
      if (FCached(r, h))
        continue;
      c.I32ConstU(m.ppc);
      c.F64Load(PSOff(r, h));
      c.LocalSet(L_PS0 + 2 * r + h);
      floaded |= 1ull << (2 * r + h);
    }
  }
  // Re-read every cached FPR from PowerPCState (after an Interpreter call on
  // one path, so both paths agree afterwards).
  void ReloadF(u32 r)
  {
    for (u32 h = 0; h < 2; h++)
    {
      if (!FCached(r, h))
        continue;
      c.I32ConstU(m.ppc);
      c.F64Load(PSOff(r, h));
      c.LocalSet(L_PS0 + 2 * r + h);
    }
  }
  void PushPS(u32 r, u32 half)  // as f64
  {
    if (FCached(r, half))
    {
      c.LocalGet(L_PS0 + 2 * r + half);
      return;
    }
    c.I32ConstU(m.ppc);
    c.F64Load(PSOff(r, half));
  }
  void PushPSBits(u32 r, u32 half)  // as i64
  {
    if (FCached(r, half))
    {
      c.LocalGet(L_PS0 + 2 * r + half);
      c.I64ReinterpretF64();
      return;
    }
    c.I32ConstU(m.ppc);
    c.I64Load(PSOff(r, half));
  }
  void StorePSFromLocal(u32 r, u32 half, u32 local_f64)
  {
    if (fdefer && FCached(r, half))
    {
      c.LocalGet(local_f64);
      c.LocalSet(L_PS0 + 2 * r + half);
      fdirty |= 1ull << (2 * r + half);
      return;
    }
    c.I32ConstU(m.ppc);
    c.LocalGet(local_f64);
    c.F64Store(PSOff(r, half));
    if (FCached(r, half))
    {
      c.LocalGet(local_f64);
      c.LocalSet(L_PS0 + 2 * r + half);
    }
  }
  void StorePSBitsFromLocal(u32 r, u32 half, u32 local_i64)
  {
    if (fdefer && FCached(r, half))
    {
      c.LocalGet(local_i64);
      c.F64ReinterpretI64();
      c.LocalSet(L_PS0 + 2 * r + half);
      fdirty |= 1ull << (2 * r + half);
      return;
    }
    c.I32ConstU(m.ppc);
    c.LocalGet(local_i64);
    c.I64Store(PSOff(r, half));
    if (FCached(r, half))
    {
      c.LocalGet(local_i64);
      c.F64ReinterpretI64();
      c.LocalSet(L_PS0 + 2 * r + half);
    }
  }
  // br_if `depth` if local f64 is NaN: NaNs and their FPSCR side effects are
  // left to the Interpreter.
  void BrIfNaN(u32 local_f64, u32 depth)
  {
    c.LocalGet(local_f64);
    c.LocalGet(local_f64);
    c.F64Ne();
    c.BrIf(depth);
  }
  void PushFPSCRBit(u32 mask)
  {
    c.I32ConstU(m.ppc);
    c.I32Load(m.fpscr);
    c.I32ConstU(mask);
    c.I32And();
  }
  // Force25Bit (Interpreter_FPUtils.h), normal-number path: round the
  // mantissa to 25 bits. Pushes the result. (The subnormal-double path is
  // not reproduced; GameCube values never get there.)
  void Force25Bit(u32 local_f64)
  {
    c.LocalGet(local_f64);
    c.I64ReinterpretF64();
    c.LocalTee(L_X);
    c.I64Const(static_cast<s64>(0xFFFFFFFFF8000000ULL));
    c.I64And();
    c.LocalGet(L_X);
    c.I64Const(0x8000000);
    c.I64And();
    c.I64Add();
    c.F64ReinterpretI64();
  }
  // ForceSingle (Interpreter_FPUtils.h): round to single and back, with the
  // FPSCR.NI flush. local -> stack (f64).
  void ForceSingle(u32 local_f64)
  {
    // flushed: sign only (selected when NI && |x| < smallest normal single)
    c.LocalGet(local_f64);
    c.I64ReinterpretF64();
    c.I64Const(static_cast<s64>(0x8000000000000000ULL));
    c.I64And();
    c.F64ReinterpretI64();
    // normal conversion
    c.LocalGet(local_f64);
    c.F32DemoteF64();
    c.F64PromoteF32();
    // NI && (bits & ~sign) < 0x3810000000000000
    PushFPSCRBit(1u << 2);  // NI
    c.I32Const(0);
    c.I32Ne();
    c.LocalGet(local_f64);
    c.I64ReinterpretF64();
    c.I64Const(0x7FFFFFFFFFFFFFFFLL);
    c.I64And();
    c.I64Const(0x3810000000000000LL);
    c.I64LtU();
    c.I32And();
    c.Select();
  }
  // ForceDouble: flush subnormal doubles to zero when FPSCR.NI. local -> stack.
  void ForceDouble(u32 local_f64)
  {
    c.LocalGet(local_f64);
    c.I64ReinterpretF64();
    c.I64Const(static_cast<s64>(0x8000000000000000ULL));
    c.I64And();
    c.F64ReinterpretI64();
    c.LocalGet(local_f64);
    PushFPSCRBit(1u << 2);
    c.I32Const(0);
    c.I32Ne();
    // exponent == 0 && fraction != 0
    c.LocalGet(local_f64);
    c.I64ReinterpretF64();
    c.I64Const(0x7FF0000000000000LL);
    c.I64And();
    c.I64Eqz();
    c.I32And();
    c.LocalGet(local_f64);
    c.I64ReinterpretF64();
    c.I64Const(0x000FFFFFFFFFFFFFLL);
    c.I64And();
    c.I64Const(0);
    c.I64Ne();
    c.I32And();
    c.Select();
  }
  // ConvertToDouble (Interpreter_FPUtils.h) of the single in local i32 `v`
  // -> stack (i64 bits).
  void ConvertToDouble(u32 v)
  {
    // e = (v >> 23) & 0xff; subnormal (e == 0 && frac != 0): exact promote
    c.LocalGet(v);
    c.I32ConstU(0x7f800000);
    c.I32And();
    c.I32Eqz();
    c.LocalGet(v);
    c.I32ConstU(0x007fffff);
    c.I32And();
    c.I32Const(0);
    c.I32Ne();
    c.I32And();
    c.If(WasmJit::I64);
    {
      c.LocalGet(v);
      c.F32ReinterpretI32();
      c.F64PromoteF32();
      c.I64ReinterpretF64();
    }
    c.Else();
    {
      // ((x & 0xc0000000) << 32) | ((x & 0x3fffffff) << 29) | z
      c.LocalGet(v);
      c.I64ExtendI32U();
      c.LocalTee(L_X2);
      c.I64Const(0xc0000000LL);
      c.I64And();
      c.I64Const(32);
      c.I64Shl();
      c.LocalGet(L_X2);
      c.I64Const(0x3fffffffLL);
      c.I64And();
      c.I64Const(29);
      c.I64Shl();
      c.I64Or();
      // z = 0x3800000000000000 if e == 255 || (e != 0 && !(x & 0x40000000))
      c.I64Const(0x3800000000000000LL);
      c.I64Const(0);
      c.LocalGet(v);
      c.I32ConstU(0x7f800000);
      c.I32And();
      c.LocalTee(L_T);
      c.I32ConstU(0x7f800000);
      c.I32Eq();
      c.LocalGet(L_T);
      c.I32Const(0);
      c.I32Ne();
      c.LocalGet(v);
      c.I32ConstU(0x40000000);
      c.I32And();
      c.I32Eqz();
      c.I32And();
      c.I32Or();
      c.Select();
      c.I64Or();
    }
    c.End();
  }
  // Single from double bits in local i64 `x`, the stfs way (ConvertToSingle):
  // pushes the u32, or branches to `depth` for the denormal-result case.
  // With ftz (psq_st: ConvertToSingleFTZ) that case becomes the sign instead.
  void ConvertToSingle(u32 x, bool ftz, u32 depth)
  {
    // exp = (x >> 52) & 0x7ff; simple path when exp > 896 || exp < 874 || |x| == 0
    c.LocalGet(x);
    c.I64Const(52);
    c.I64ShrU();
    c.I32WrapI64();
    c.I32ConstU(0x7ff);
    c.I32And();
    c.LocalTee(L_T);
    c.I32ConstU(896);
    c.I32LeU();
    c.LocalGet(L_T);
    c.I32ConstU(ftz ? 0 : 874);
    c.I32GeU();
    c.I32And();
    c.LocalGet(x);
    c.I64Const(0x7FFFFFFFFFFFFFFFLL);
    c.I64And();
    c.I64Const(0);
    c.I64Ne();
    c.I32And();
    if (ftz)
    {
      c.If(WasmJit::I32);
      c.LocalGet(x);
      c.I64Const(32);
      c.I64ShrU();
      c.I32WrapI64();
      c.I32ConstU(0x80000000);
      c.I32And();
      c.Else();
    }
    else
    {
      c.BrIf(depth);
    }
    // ((x >> 32) & 0xc0000000) | ((x >> 29) & 0x3fffffff)
    c.LocalGet(x);
    c.I64Const(32);
    c.I64ShrU();
    c.I32WrapI64();
    c.I32ConstU(0xc0000000);
    c.I32And();
    c.LocalGet(x);
    c.I64Const(29);
    c.I64ShrU();
    c.I32WrapI64();
    c.I32ConstU(0x3fffffff);
    c.I32And();
    c.I32Or();
    if (ftz)
      c.End();
  }
  void Bswap64()  // i64 on the stack
  {
    c.LocalTee(L_X2);
    c.I32WrapI64();
    Bswap32();
    c.I64ExtendI32U();
    c.I64Const(32);
    c.I64Shl();
    c.LocalGet(L_X2);
    c.I64Const(32);
    c.I64ShrU();
    c.I32WrapI64();
    Bswap32();
    c.I64ExtendI32U();
    c.I64Or();
  }

  void Bswap32()  // value on the stack
  {
    c.LocalTee(L_T);
    c.I32Const(8);
    c.I32Rotl();
    c.I32ConstU(0x00ff00ff);
    c.I32And();
    c.LocalGet(L_T);
    c.I32Const(8);
    c.I32Rotr();
    c.I32ConstU(0xff00ff00);
    c.I32And();
    c.I32Or();
  }

  // ---- memory ----
  // Resolves L_EA to a host address in L_HOST, or branches to `slow` (a label
  // `depth` levels out) when the fast path doesn't apply: page-crossing
  // access, page-table translation, anything that isn't plain RAM, the data
  // cache emulation, or a cache-inhibited store that isn't a full aligned word.
  // Mirrors MMU::ReadFromHardware / WriteToHardware for the RAM case.
  void Translate(u32 size, bool store, u32 depth)
  {
    // Fast path: games keep main RAM at 0x80000000 with the standard cached
    // BAT, so an address in [0x80000000, 0x80000000 + RAM size) is just an
    // offset into RAM. Checked at compile time (fast_ram): blocks are thrown
    // away when the BATs change (MMU::DBATUpdated clears the JIT cache).
    // RAM is contiguous on the host, so page crossings don't matter here.
    if (m.fast_ram && m.dr)
    {
      c.LocalGet(L_EA);
      c.I32ConstU(0x80000000);
      c.I32Sub();
      c.LocalTee(L_PHYS);
      c.I32ConstU(m.ram_size - size);
      c.I32LeU();
      c.If();
      c.LocalGet(L_PHYS);
      c.I32ConstU(m.ram);
      c.I32Add();
      c.LocalSet(L_HOST);
      c.Else();
      TranslateGeneric(size, store, depth + 1);
      c.End();
      return;
    }
    TranslateGeneric(size, store, depth);
  }

  void TranslateGeneric(u32 size, bool store, u32 depth)
  {
    if (size > 1)
    {
      c.LocalGet(L_EA);
      c.I32ConstU(0xfff);
      c.I32And();
      c.I32ConstU(0x1000 - size);
      c.I32GtU();
      c.BrIf(depth);
    }
    if (!m.dr)
    {
      // Real mode: the effective address is physical.
      c.LocalGet(L_EA);
      c.LocalSet(L_PHYS);
      c.I32Const(0);
      c.LocalSet(L_WI);
    }
    else
    {
      // translate through the data BATs
      c.LocalGet(L_EA);
      c.I32Const(PowerPC::BAT_INDEX_SHIFT);
      c.I32ShrU();
      c.I32Const(2);
      c.I32Shl();
      c.I32ConstU(m.dbat);
      c.I32Add();
      c.I32Load();
      c.LocalTee(L_E);
      c.I32Const(PowerPC::BAT_MAPPED_BIT);
      c.I32And();
      c.I32Eqz();
      c.BrIf(depth);  // not BAT-mapped: page tables, take the slow path
      c.LocalGet(L_E);
      c.I32ConstU(PowerPC::BAT_RESULT_MASK);
      c.I32And();
      c.LocalGet(L_EA);
      c.I32ConstU(PowerPC::BAT_PAGE_SIZE - 1);
      c.I32And();
      c.I32Or();
      c.LocalSet(L_PHYS);
      c.LocalGet(L_E);
      c.I32Const(PowerPC::BAT_WI_BIT);
      c.I32And();
      c.LocalSet(L_WI);
    }
    // data cache emulation: slow path
    c.I32ConstU(m.ppc);
    c.I32Load8U(m.dcache);
    c.BrIf(depth);
    if (store)
    {
      // Cache-inhibited stores smaller than an aligned word have odd hardware
      // behaviour (MMU::WriteToHardware): slow path.
      c.LocalGet(L_WI);
      if (size < 4)
      {
        c.BrIf(depth);
      }
      else
      {
        c.LocalGet(L_PHYS);
        c.I32Const(3);
        c.I32And();
        c.I32And();
        c.BrIf(depth);
      }
    }
    // RAM: (phys & 0xF8000000) == 0
    c.LocalGet(L_PHYS);
    c.I32ConstU(0xF8000000);
    c.I32And();
    if (m.exram)
    {
      c.If();
      {
        // MEM2: (phys >> 28) == 1 && (phys & 0x0FFFFFFF) < size
        c.LocalGet(L_PHYS);
        c.I32Const(28);
        c.I32ShrU();
        c.I32Const(1);
        c.I32Ne();
        c.BrIf(depth + 1);
        c.LocalGet(L_PHYS);
        c.I32ConstU(0x0FFFFFFF);
        c.I32And();
        c.LocalTee(L_HOST);
        c.I32ConstU(m.exram_size);
        c.I32GeU();
        c.BrIf(depth + 1);
        c.LocalGet(L_HOST);
        c.I32ConstU(m.exram);
        c.I32Add();
        c.LocalSet(L_HOST);
      }
      c.Else();
      {
        c.LocalGet(L_PHYS);
        c.I32ConstU(m.ram_mask);
        c.I32And();
        c.I32ConstU(m.ram);
        c.I32Add();
        c.LocalSet(L_HOST);
      }
      c.End();
    }
    else
    {
      c.BrIf(depth);
      c.LocalGet(L_PHYS);
      c.I32ConstU(m.ram_mask);
      c.I32And();
      c.I32ConstU(m.ram);
      c.I32Add();
      c.LocalSet(L_HOST);
    }
  }

  // ---- gather pipe ----
  // Games feed the GPU by storing to 0xCC008000 (the write-gather pipe). Those
  // stores aren't RAM, so they used to take the Interpreter path through
  // MMU::WriteToHardware. Instead, when L_EA is in the gather pipe's page,
  // write big-endian at ppcState.gather_pipe_ptr directly (what
  // GPFifoManager::FastWrite* does) and let the pipe flush once it holds 32
  // bytes. Usage: GatherPipeBegin(); <store at L_HOST>; GatherPipeEnd(bytes,
  // depth of $done from inside the If).
  void GatherPipeBegin()
  {
    c.LocalGet(L_EA);
    c.I32ConstU(0xFFFFF000);
    c.I32And();
    c.I32ConstU(m.dr ? 0xCC008000 : 0x0C008000);
    c.I32Eq();
    c.If();
    c.I32ConstU(m.ppc);
    c.I32Load(m.gp_ptr);
    c.LocalSet(L_HOST);
  }
  void GatherPipeEnd(u32 bytes, u32 done_depth)
  {
    c.LocalGet(L_HOST);
    c.I32Const(static_cast<s32>(bytes));
    c.I32Add();
    c.LocalSet(L_HOST);
    c.I32ConstU(m.ppc);
    c.LocalGet(L_HOST);
    c.I32Store(m.gp_ptr);
    c.LocalGet(L_HOST);
    c.I32ConstU(m.ppc);
    c.I32Load(m.gp_base);
    c.I32Sub();
    c.I32ConstU(GPFifo::GATHER_PIPE_SIZE);
    c.I32GeU();
    c.If();
    c.I32ConstU(m.gpfifo);
    c.I32Const(0);
    c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(&WasmJitGatherCheck)));
    c.CallIndirect(WasmJit::TYPE_V_II);
    c.End();
    c.Br(done_depth);
    c.End();
  }

  // Loads `size` bytes big-endian from L_HOST onto the stack.
  void LoadHost(u32 size, bool sign)
  {
    if (size == 1)
    {
      c.LocalGet(L_HOST);
      sign ? c.I32Load8S() : c.I32Load8U();
    }
    else if (size == 2)
    {
      c.LocalGet(L_HOST);
      sign ? c.I32Load8S() : c.I32Load8U();
      c.I32Const(8);
      c.I32Shl();
      c.LocalGet(L_HOST);
      c.I32Load8U(1);
      c.I32Or();
    }
    else
    {
      c.LocalGet(L_HOST);
      c.I32Load();
      Bswap32();
    }
  }
  // Stores the low `size` bytes of `local` big-endian at L_HOST.
  void StoreHost(u32 size, u32 local)
  {
    if (size == 1)
    {
      c.LocalGet(L_HOST);
      c.LocalGet(local);
      c.I32Store8();
    }
    else if (size == 2)
    {
      c.LocalGet(L_HOST);
      c.LocalGet(local);
      c.I32Const(8);
      c.I32ShrU();
      c.I32Store8();
      c.LocalGet(L_HOST);
      c.LocalGet(local);
      c.I32Store8(1);
    }
    else
    {
      c.LocalGet(L_HOST);
      c.LocalGet(local);
      Bswap32();
      c.I32Store();
    }
  }

  WasmJit::CodeWriter& c;
  const Machine& m;
};

}  // namespace


// ---- floating point / paired singles ----
// Matches the Interpreter's results bit for bit: anything that would produce
// a NaN, plus the rare fused-multiply-add cases that need extra precision,
// goes to the Interpreter (which also raises the FPSCR exceptions). FPSCR's
// FPRF/FI/FR are not updated for arithmetic, like Dolphin's JITs (Jit64,
// JitArm64) without the "FPRF" setting; Rc forms go to the Interpreter.
enum WasmJitGroup : u32
{
  GROUP_FP_LOADSTORE = 1,  // lfs/lfd/stfs/stfd
  GROUP_PSQ = 2,           // psq_l/psq_st
  GROUP_FP_SINGLE = 4,     // opcode 59
  GROUP_FP_DOUBLE = 8,     // opcode 63 arithmetic, frsp, fctiwz
  GROUP_FP_MOVE = 16,      // fmr/fneg/fabs/fnabs/fsel, ps moves/merges/sel
  GROUP_FP_COMPARE = 32,   // fcmpu/fcmpo/ps_cmp*
  GROUP_PS_ARITH = 64,     // ps arithmetic
  GROUP_INTEGER = 128,     // everything outside EmitInlineFP
  GROUP_CR = 256,          // CR logic ops, mcrf, mfcr, mtcrf
};
static u32 s_disabled_groups = 0;
static bool Enabled(u32 group)
{
  return (s_disabled_groups & group) == 0;
}

// std::fma as the Interpreter computes it (WebAssembly has no fused multiply-add):
// called from compiled blocks through the function table.
static double WasmJitFma(double a, double b, double c)
{
  return std::fma(a, b, c);
}

// Common::ApproximateReciprocal(SquareRoot): table-based, called like WasmJitFma.
static double WasmJitRecip(double b, double, double)
{
  return Common::ApproximateReciprocal(b);
}
static double WasmJitRsqrte(double b, double, double)
{
  return Common::ApproximateReciprocalSquareRoot(b);
}

// FPR register caching (page switch DOLPHIN_WASM_JIT_FPRCACHE=0 turns it off).
EM_JS(int, dolphin_wasm_jit_fprcache, (), {
  var v = globalThis.DOLPHIN_WASM_JIT_FPRCACHE;
  return v === undefined ? 1 : (+v ? 1 : 0);
});
EM_JS(void, dolphin_wasm_jit_count_loop, (), { Module.wasmJitLoops = (Module.wasmJitLoops || 0) + 1; });
static bool s_fpr_cache = true;
// DOLPHIN_WASM_JIT_FPR_DEFER=0: write every FPR store through to PowerPCState.
EM_JS(int, dolphin_wasm_jit_fpr_defer, (), {
  var v = globalThis.DOLPHIN_WASM_JIT_FPR_DEFER;
  return v === undefined ? 1 : (+v ? 1 : 0);
});
static bool s_fpr_defer = true;
// DOLPHIN_WASM_JIT_INLINE_CHECKFPU=0: keep the FPU check as a callback.
EM_JS(int, dolphin_wasm_jit_inline_checkfpu, (), {
  var v = globalThis.DOLPHIN_WASM_JIT_INLINE_CHECKFPU;
  return v === undefined ? 1 : (+v ? 1 : 0);
});
static bool s_inline_checkfpu = true;
// DOLPHIN_WASM_JIT_PSQ_QUANT=0: psq_l/psq_st with integer GQR types go to the Interpreter.
EM_JS(int, dolphin_wasm_jit_psq_quant, (), {
  var v = globalThis.DOLPHIN_WASM_JIT_PSQ_QUANT;
  return v === undefined ? 1 : (+v ? 1 : 0);
});
static bool s_psq_quant = true;

// Tables for inline quantized psq_l/psq_st (Interpreter_LoadStorePaired.cpp):
// scale factors are powers of two, so the products are exact and match the
// Interpreter's float math bit for bit.
static const double s_psq_dequant[64] = {
#define D(i) (i < 32 ? 1.0 / double(1ULL << i) : double(1ULL << (64 - i)))
    D(0),  D(1),  D(2),  D(3),  D(4),  D(5),  D(6),  D(7),  D(8),  D(9),  D(10), D(11), D(12),
    D(13), D(14), D(15), D(16), D(17), D(18), D(19), D(20), D(21), D(22), D(23), D(24), D(25),
    D(26), D(27), D(28), D(29), D(30), D(31), D(32), D(33), D(34), D(35), D(36), D(37), D(38),
    D(39), D(40), D(41), D(42), D(43), D(44), D(45), D(46), D(47), D(48), D(49), D(50), D(51),
    D(52), D(53), D(54), D(55), D(56), D(57), D(58), D(59), D(60), D(61), D(62), D(63)
#undef D
};
static const float s_psq_quant_scale[64] = {
#define Q(i) (i < 32 ? float(1ULL << i) : float(1.0 / double(1ULL << (64 - i))))
    Q(0),  Q(1),  Q(2),  Q(3),  Q(4),  Q(5),  Q(6),  Q(7),  Q(8),  Q(9),  Q(10), Q(11), Q(12),
    Q(13), Q(14), Q(15), Q(16), Q(17), Q(18), Q(19), Q(20), Q(21), Q(22), Q(23), Q(24), Q(25),
    Q(26), Q(27), Q(28), Q(29), Q(30), Q(31), Q(32), Q(33), Q(34), Q(35), Q(36), Q(37), Q(38),
    Q(39), Q(40), Q(41), Q(42), Q(43), Q(44), Q(45), Q(46), Q(47), Q(48), Q(49), Q(50), Q(51),
    Q(52), Q(53), Q(54), Q(55), Q(56), Q(57), Q(58), Q(59), Q(60), Q(61), Q(62), Q(63)
#undef Q
};
// Clamp range per type, indexed by (type & 3): u8, u16, s8, s16 (types 4..7).
static const float s_psq_min[4] = {0.0f, 0.0f, -128.0f, -32768.0f};
static const float s_psq_max[4] = {255.0f, 65535.0f, 127.0f, 32767.0f};

// Whether an instruction can write an FPR (always frD) when the Interpreter
// runs it.
static bool FPRWritten(UGeckoInstruction inst)
{
  switch (inst.OPCD)
  {
  case 4: case 59: case 63:
  case 48: case 49: case 50: case 51:  // lfs(u) lfd(u)
  case 56: case 57:                    // psq_l(u)
    return true;
  case 31:
    return inst.SUBOP10 == 535 || inst.SUBOP10 == 567 || inst.SUBOP10 == 599 ||
           inst.SUBOP10 == 631;  // lfsx lfsux lfdx lfdux
  default:
    return false;
  }
}

static void PrefetchFPRs(Emitter& e, UGeckoInstruction inst)
{
  switch (inst.OPCD)
  {
  case 4:   // paired singles
  case 59:  // single
  case 63:  // double
    e.UseF(inst.FD);
    e.UseF(inst.FA);
    e.UseF(inst.FB);
    e.UseF(inst.FC);
    break;
  case 48: case 49: case 50: case 51:  // lfs(u) lfd(u)
  case 52: case 53: case 54: case 55:  // stfs(u) stfd(u)
  case 56: case 57: case 60: case 61:  // psq_l(u) psq_st(u)
    e.UseF(inst.FD);
    break;
  case 31:
    switch (inst.SUBOP10)
    {
    case 535: case 567: case 599: case 631:  // lfsx lfsux lfdx lfdux
    case 663: case 695: case 727: case 759:  // stfsx stfsux stfdx stfdux
    case 983:                                // stfiwx
      e.UseF(inst.FD);
      break;
    default:
      break;
    }
    break;
  default:
    break;
  }
}

static bool EmitInlineFP(Emitter& e, UGeckoInstruction inst, bool& handled,
                         const std::function<void()>& fallback)
{
  using namespace WasmJit;
  WasmJit::CodeWriter& c = e.c;
  handled = true;

  // block { block { body (br_if 0 = slow) ; br 1 } ; fallback } ;
  auto with_fallback = [&](auto body, bool reads_gprs) {
    c.Block();
    c.Block();
    body();
    c.Br(1);
    c.End();
    if (reads_gprs)
      e.Flush(true);
    else
      e.FlushF(true);  // the Interpreter reads FPRs from PowerPCState
    fallback();
    c.End();
    return true;
  };

  // Raw result of a single-precision op on halves (ha of a, hb of b/c)
  // into `dst` (f64 local); branches to 0 on cases left to the Interpreter.
  enum class Op { Add, Sub, Mul, Div, Madd, Msub };
  auto single_raw = [&](Op op, u32 fa, u32 ha, u32 fb, u32 hb, u32 fc, u32 hc, u32 dst) {
    switch (op)
    {
    case Op::Add:
    case Op::Sub:
    case Op::Div:
      e.PushPS(fa, ha);
      e.PushPS(fb, hb);
      op == Op::Add ? c.F64Add() : op == Op::Sub ? c.F64Sub() : c.F64Div();
      c.LocalSet(dst);
      break;
    case Op::Mul:
      e.PushPS(fc, hc);
      c.LocalSet(L_F5);
      e.PushPS(fa, ha);
      e.Force25Bit(L_F5);
      c.F64Mul();
      c.LocalSet(dst);
      break;
    case Op::Madd:
    case Op::Msub:
      // NI_madd_msub<single>: fma(a, Force25Bit(c), +-b), with a tie fix-up.
      // a * Force25Bit(c) is exact in a double when a has at most 28
      // significant bits (always, for single-precision values), and then
      // a * c + b rounds once, like the fma. Otherwise: Interpreter.
      e.PushPSBits(fa, ha);
      c.I64Const(0x1FFFFFF);
      c.I64And();
      c.I64Const(0);
      c.I64Ne();
      c.BrIf(0);
      e.PushPS(fc, hc);
      c.LocalSet(L_F5);
      e.PushPS(fa, ha);
      e.Force25Bit(L_F5);
      c.F64Mul();
      e.PushPS(fb, hb);
      op == Op::Madd ? c.F64Add() : c.F64Sub();
      c.LocalTee(dst);
      // the tie case the Interpreter corrects: (bits & 0x1fffffff) == 0x10000000
      c.I64ReinterpretF64();
      c.I64Const(0x1fffffff);
      c.I64And();
      c.I64Const(0x10000000);
      c.I64Eq();
      c.BrIf(0);
      break;
    }
    e.BrIfNaN(dst, 0);
  };
  // dst = ForceSingle(src), negated for the nmadd/nmsub forms (src isn't NaN)
  auto to_single = [&](u32 src, u32 dst, bool negate) {
    e.ForceSingle(src);
    if (negate)
      c.F64Neg();
    c.LocalSet(dst);
  };

  const u32 fd = inst.FD, fa = inst.FA, fb = inst.FB, fc = inst.FC;

  // ---------------- loads / stores ----------------
  enum class Mem { LFS, LFD, STFS, STFD, PSQ_L, PSQ_ST, STFIWX };
  auto fpmem = [&](Mem kind, auto ea, bool update, bool w = false, u32 gqr = 0) {
    if (!Enabled((kind == Mem::PSQ_L || kind == Mem::PSQ_ST) ? GROUP_PSQ : GROUP_FP_LOADSTORE))
      return false;
    const bool store =
        kind == Mem::STFS || kind == Mem::STFD || kind == Mem::PSQ_ST || kind == Mem::STFIWX;
    const u32 size = (kind == Mem::LFD || kind == Mem::STFD) ? 8 :
                     ((kind == Mem::PSQ_L || kind == Mem::PSQ_ST) && !w) ? 8 : 4;
    c.Block();  // $done
    c.Block();  // $slow
    ea();
    c.LocalSet(L_EA);
    bool quant_only = false;  // psq with an integer GQR type: no float path
    if (kind == Mem::PSQ_L || kind == Mem::PSQ_ST)
    {
      // HID2.LSQE must be set
      e.PushSPR(SPR_HID2);
      c.I32ConstU(0x80000000);
      c.I32And();
      c.I32Eqz();
      c.BrIf(0);
      const bool load = kind == Mem::PSQ_L;
      // GQR: st_type 0-2, st_scale 8-13, ld_type 16-18, ld_scale 24-29.
      // Compiled for the format the GQR holds when the block is compiled,
      // behind a guard (the Interpreter takes over if the game changes it):
      // float keeps the float path below (the code from before); integer
      // types (4 u8, 5 u16, 6 s8, 7 s16) are inlined with the type and scale
      // as constants, matching Helper_Dequantize / Helper_Quantize.
      const u32 gqr_now = reinterpret_cast<const PowerPC::PowerPCState*>(
                              static_cast<uintptr_t>(e.m.ppc))->spr[SPR_GQR0 + gqr];
      const u32 half = load ? (gqr_now >> 16) : (gqr_now & 0xffff);
      const u32 qtype = half & 7, qscale = (half >> 8) & 63;
      e.PushSPR(SPR_GQR0 + gqr);
      if (load)
      {
        c.I32Const(16);
        c.I32ShrU();
      }
      if (!s_psq_quant || qtype < 4)
      {
        c.I32Const(7);  // float only
        c.I32And();
        c.BrIf(0);
      }
      else
      {
        quant_only = true;
        c.I32ConstU(0x3F07);  // same type and scale as at compile time
        c.I32And();
        c.I32ConstU(half & 0x3F07);
        c.I32Ne();
        c.BrIf(0);
        const u32 bytes = (qtype & 1) ? 2 : 1;
        const bool sgn = (qtype & 2) != 0;
        const u32 total = w ? bytes : 2 * bytes;
        if (load)
        {
          // element (big-endian, (un)signed) times 2^-scale: exact, as the
          // Interpreter's float math
          const double factor = s_psq_dequant[qscale];
          auto dequant = [&](u32 off, u32 dst) {
            c.LocalGet(L_HOST);
            sgn ? c.I32Load8S(off) : c.I32Load8U(off);
            if (bytes == 2)
            {
              c.I32Const(8);
              c.I32Shl();
              c.LocalGet(L_HOST);
              c.I32Load8U(off + 1);
              c.I32Or();
            }
            c.F64ConvertI32S();
            c.F64Const(factor);
            c.F64Mul();
            c.I64ReinterpretF64();
            c.LocalSet(dst);
          };
          e.Translate(total, false, 0);
          dequant(0, L_X);
          if (w)
          {
            c.I64Const(0x3FF0000000000000LL);  // 1.0
            c.LocalSet(L_X2);
          }
          else
          {
            dequant(bytes, L_X2);
          }
          e.StorePSBitsFromLocal(fd, 0, L_X);
          e.StorePSBitsFromLocal(fd, 1, L_X2);
        }
        else
        {
          // ScaleAndClamp: float(ps) * 2^scale (f32), clamped, truncated;
          // NaN goes to the Interpreter
          const float qf = s_psq_quant_scale[qscale];
          const float lo = s_psq_min[qtype & 3], hi = s_psq_max[qtype & 3];
          auto quant = [&](u32 h, u32 dst) {
            e.PushPS(fd, h);
            c.F32DemoteF64();
            c.F32Const(qf);
            c.F32Mul();
            c.I32ReinterpretF32();
            c.LocalTee(L_T);
            c.I32ConstU(0x7fffffff);
            c.I32And();
            c.I32ConstU(0x7f800000);
            c.I32GtU();
            c.BrIf(0);  // NaN: $slow
            c.LocalGet(L_T);
            c.F32ReinterpretI32();
            c.F32Const(hi);
            c.F32Min();
            c.F32Const(lo);
            c.F32Max();
            c.I32TruncF32S();
            c.LocalSet(dst);
          };
          quant(0, L_V);
          if (!w)
            quant(1, L_V2);
          auto storeq = [&] {
            for (u32 k = 0; k < (w ? 1u : 2u); k++)
            {
              const u32 v = k ? L_V2 : L_V;
              if (bytes == 1)
              {
                c.LocalGet(L_HOST);
                c.LocalGet(v);
                c.I32Store8(k);
              }
              else
              {
                c.LocalGet(L_HOST);
                c.LocalGet(v);
                c.I32Const(8);
                c.I32ShrU();
                c.I32Store8(2 * k);
                c.LocalGet(L_HOST);
                c.LocalGet(v);
                c.I32Store8(2 * k + 1);
              }
            }
          };
          if (!update)
          {
            e.GatherPipeBegin();
            storeq();
            e.GatherPipeEnd(total, 2);  // If -> $slow -> $done
          }
          e.Translate(total, true, 0);
          storeq();
        }
      }
    }
    else
    {
      // lfs/lfd/stfs/stfd: misaligned -> alignment exception (Interpreter)
      c.LocalGet(L_EA);
      c.I32Const(3);
      c.I32And();
      c.BrIf(0);
    }
    if (!quant_only)
    {
    // store values, before translating (stfs may need the Interpreter)
    if (kind == Mem::STFS)
    {
      e.PushPSBits(fd, 0);
      c.LocalSet(L_X);
      e.ConvertToSingle(L_X, false, 0);
      c.LocalSet(L_V);
    }
    else if (kind == Mem::STFD)
    {
      e.PushPSBits(fd, 0);
      c.LocalSet(L_X);
    }
    else if (kind == Mem::STFIWX)  // low 32 bits of ps0, as is
    {
      e.PushPSBits(fd, 0);
      c.I32WrapI64();
      c.LocalSet(L_V);
    }
    else if (kind == Mem::PSQ_ST)
    {
      e.PushPSBits(fd, 0);
      c.LocalSet(L_X);
      e.ConvertToSingle(L_X, true, 0);
      c.LocalSet(L_V);
      if (!w)
      {
        e.PushPSBits(fd, 1);
        c.LocalSet(L_X);
        e.ConvertToSingle(L_X, true, 0);
        c.LocalSet(L_V2);
      }
    }
    if (store && !update)
    {
      e.GatherPipeBegin();
      u32 bytes = 4;
      switch (kind)
      {
      case Mem::STFD:
        c.LocalGet(L_HOST);
        c.LocalGet(L_X);
        e.Bswap64();
        c.I64Store();
        bytes = 8;
        break;
      case Mem::PSQ_ST:
        e.StoreHost(4, L_V);
        if (!w)
        {
          c.LocalGet(L_HOST);
          c.LocalGet(L_V2);
          e.Bswap32();
          c.I32Store(4);
          bytes = 8;
        }
        break;
      default:  // STFS, STFIWX
        e.StoreHost(4, L_V);
        break;
      }
      e.GatherPipeEnd(bytes, 2);  // If -> $slow -> $done
    }
    e.Translate(size, store, 0);
    switch (kind)
    {
    case Mem::LFS:
      c.LocalGet(L_HOST);
      c.I32Load();
      e.Bswap32();
      c.LocalSet(L_V);
      e.ConvertToDouble(L_V);
      c.LocalSet(L_X);
      e.StorePSBitsFromLocal(fd, 0, L_X);
      e.StorePSBitsFromLocal(fd, 1, L_X);
      break;
    case Mem::LFD:
      c.LocalGet(L_HOST);
      c.I64Load();
      e.Bswap64();
      c.LocalSet(L_X);
      e.StorePSBitsFromLocal(fd, 0, L_X);
      break;
    case Mem::PSQ_L:
      c.LocalGet(L_HOST);
      c.I32Load();
      e.Bswap32();
      c.LocalSet(L_V);
      e.ConvertToDouble(L_V);
      c.LocalSet(L_X);
      if (w)
      {
        c.I64Const(0x3FF0000000000000LL);  // 1.0
      }
      else
      {
        c.LocalGet(L_HOST);
        c.I32Load(4);
        e.Bswap32();
        c.LocalSet(L_V);
        e.ConvertToDouble(L_V);
      }
      c.LocalSet(L_X2);
      e.StorePSBitsFromLocal(fd, 0, L_X);
      e.StorePSBitsFromLocal(fd, 1, L_X2);
      break;
    case Mem::STFS:
    case Mem::STFIWX:
      e.StoreHost(4, L_V);
      break;
    case Mem::STFD:
      c.LocalGet(L_HOST);
      c.LocalGet(L_X);
      e.Bswap64();
      c.I64Store();
      break;
    case Mem::PSQ_ST:
      e.StoreHost(4, L_V);
      if (!w)
      {
        c.LocalGet(L_HOST);
        c.LocalGet(L_V2);
        e.Bswap32();
        c.I32Store(4);
      }
      break;
    }
    }
    if (update)
      e.SetGPRFromLocal(inst.RA, L_EA);
    c.Br(1);
    c.End();  // $slow
    e.Flush(true);
    fallback();
    if (update)
      e.Reload(inst.RA);
    c.End();  // $done
    if (update)
    {
      e.loaded |= 1u << inst.RA;
      e.dirty |= 1u << inst.RA;
    }
    return true;
  };
  const u32 ra = inst.RA, rb = inst.RB;
  auto ea_d = [&] { e.PushRAOrZero(ra); c.I32Const(inst.SIMM_16); c.I32Add(); };
  auto ea_du = [&] { e.PushGPR(ra); c.I32Const(inst.SIMM_16); c.I32Add(); };
  auto ea_x = [&] { e.PushRAOrZero(ra); e.PushGPR(rb); c.I32Add(); };
  auto ea_xu = [&] { e.PushGPR(ra); e.PushGPR(rb); c.I32Add(); };
  auto ea_q = [&] { e.PushRAOrZero(ra); c.I32Const(inst.SIMM_12); c.I32Add(); };
  auto ea_qu = [&] { e.PushGPR(ra); c.I32Const(inst.SIMM_12); c.I32Add(); };

  switch (inst.OPCD)
  {
  case 48: return fpmem(Mem::LFS, ea_d, false);
  case 49: return fpmem(Mem::LFS, ea_du, true);
  case 50: return fpmem(Mem::LFD, ea_d, false);
  case 51: return fpmem(Mem::LFD, ea_du, true);
  case 52: return fpmem(Mem::STFS, ea_d, false);
  case 53: return fpmem(Mem::STFS, ea_du, true);
  case 54: return fpmem(Mem::STFD, ea_d, false);
  case 55: return fpmem(Mem::STFD, ea_du, true);
  case 56: return fpmem(Mem::PSQ_L, ea_q, false, inst.W, inst.I);
  case 57: return fpmem(Mem::PSQ_L, ea_qu, true, inst.W, inst.I);
  case 60: return fpmem(Mem::PSQ_ST, ea_q, false, inst.W, inst.I);
  case 61: return fpmem(Mem::PSQ_ST, ea_qu, true, inst.W, inst.I);
  case 4:
    switch (inst.SUBOP6)
    {
    case 6: return fpmem(Mem::PSQ_L, ea_x, false, inst.Wx, inst.Ix);    // psq_lx
    case 7: return fpmem(Mem::PSQ_ST, ea_x, false, inst.Wx, inst.Ix);   // psq_stx
    case 38: return fpmem(Mem::PSQ_L, ea_xu, true, inst.Wx, inst.Ix);   // psq_lux
    case 39: return fpmem(Mem::PSQ_ST, ea_xu, true, inst.Wx, inst.Ix);  // psq_stux
    default: break;
    }
    break;
  case 31:
    switch (inst.SUBOP10)
    {
    case 535: return fpmem(Mem::LFS, ea_x, false);
    case 567: return fpmem(Mem::LFS, ea_xu, true);
    case 599: return fpmem(Mem::LFD, ea_x, false);
    case 631: return fpmem(Mem::LFD, ea_xu, true);
    case 663: return fpmem(Mem::STFS, ea_x, false);
    case 695: return fpmem(Mem::STFS, ea_xu, true);
    case 727: return fpmem(Mem::STFD, ea_x, false);
    case 759: return fpmem(Mem::STFD, ea_xu, true);
    case 983: return fpmem(Mem::STFIWX, ea_x, false);
    default: handled = false; return false;
    }
  case 59:
  case 63:
    break;
  default:
    handled = false;
    return false;
  }

  if (inst.Rc)  // CR1 updates: Interpreter
    return false;

  // ---------------- compare helper ----------------
  // CR field + FPSCR.FPCC from halves of a and b; NaNs -> Interpreter.
  auto fcompare = [&](u32 ha, u32 hb) {
    if (!Enabled(GROUP_FP_COMPARE))
      return false;
    return with_fallback(
        [&] {
          e.PushPS(fa, ha);
          c.LocalSet(L_F0);
          e.PushPS(fb, hb);
          c.LocalSet(L_F1);
          e.BrIfNaN(L_F0, 0);
          e.BrIfNaN(L_F1, 0);
          // code = LT*8 | GT*4 | EQ*2 (FPCC FL/FG/FE)
          c.LocalGet(L_F0);
          c.LocalGet(L_F1);
          c.F64Lt();
          c.I32Const(3);
          c.I32Shl();
          c.LocalGet(L_F0);
          c.LocalGet(L_F1);
          c.F64Gt();
          c.I32Const(2);
          c.I32Shl();
          c.I32Or();
          c.LocalGet(L_F0);
          c.LocalGet(L_F1);
          c.F64Eq();
          c.I32Const(1);
          c.I32Shl();
          c.I32Or();
          c.LocalSet(L_V);
          // fpscr.FPRF = (FPRF & ~0xF) | code   (FPRF is bits 12..16)
          c.I32ConstU(e.m.ppc);
          c.I32ConstU(e.m.ppc);
          c.I32Load(e.m.fpscr);
          c.I32ConstU(~(0xFu << 12));
          c.I32And();
          c.LocalGet(L_V);
          c.I32Const(12);
          c.I32Shl();
          c.I32Or();
          c.I32Store(e.m.fpscr);
          // cr.fields[crfd] = s_crTable[code]
          c.I32ConstU(e.m.ppc);
          c.LocalGet(L_V);
          c.I32Const(3);
          c.I32Shl();
          c.I32ConstU(e.m.cr_table);
          c.I32Add();
          c.I64Load();
          c.I64Store(e.m.cr + 8 * inst.CRFD);
        },
        false);
  };
  // bit ops on ps0 (and ps1): dst = f(src)
  auto bits_op = [&](bool both, auto f) {
    if (!Enabled(GROUP_FP_MOVE))
      return false;
    for (u32 h = 0; h < (both ? 2u : 1u); h++)
    {
      e.PushPSBits(fb, h);
      f();
      c.LocalSet(h ? L_X2 : L_X);
    }
    for (u32 h = 0; h < (both ? 2u : 1u); h++)
      e.StorePSBitsFromLocal(fd, h, h ? L_X2 : L_X);
    return true;
  };
  constexpr s64 SIGN = static_cast<s64>(0x8000000000000000ULL);

  // fres/frsqrte/ps_res/ps_rsqrte: Common::ApproximateReciprocal(SquareRoot) through
  // the function table. Inputs that raise exceptions or clear FI/FR in the Interpreter
  // (zero, NaN, infinity, and negative for rsqrte) go to the Interpreter.
  auto estimate = [&](bool rsqrt, u32 halves, bool fill, bool force_single) {
    return with_fallback(
        [&] {
          for (u32 h = 0; h < halves; h++)
          {
            const u32 in = h ? L_F1 : L_F0;
            e.PushPS(fb, h);
            c.LocalSet(in);
            // rsqrt: 0 < b < inf; reciprocal: 0 < |b| < inf (false for NaN)
            c.LocalGet(in);
            if (!rsqrt)
              c.F64Abs();
            c.F64Const(0.0);
            c.F64Gt();
            c.LocalGet(in);
            c.F64Abs();
            c.F64Const(std::numeric_limits<double>::infinity());
            c.F64Lt();
            c.I32And();
            c.I32Eqz();
            c.BrIf(0);
          }
          for (u32 h = 0; h < halves; h++)
          {
            const u32 in = h ? L_F1 : L_F0;
            const u32 out = h ? L_F3 : L_F2;
            c.LocalGet(in);
            c.F64Const(0.0);
            c.F64Const(0.0);
            c.I32ConstU(static_cast<u32>(
                reinterpret_cast<uintptr_t>(rsqrt ? &WasmJitRsqrte : &WasmJitRecip)));
            c.CallIndirect(WasmJit::TYPE_F_FFF);
            c.LocalSet(out);
            if (force_single)
            {
              e.ForceSingle(out);
              c.LocalSet(out);
            }
          }
          e.StorePSFromLocal(fd, 0, L_F2);
          if (halves == 2)
            e.StorePSFromLocal(fd, 1, L_F3);
          else if (fill)
            e.StorePSFromLocal(fd, 1, L_F2);
        },
        false);
  };

  if (inst.OPCD == 59)
  {
    if (!Enabled(GROUP_FP_SINGLE))
      return false;
    Op op;
    bool neg = false;
    switch (inst.SUBOP5)
    {
    case 18: op = Op::Div; break;
    case 20: op = Op::Sub; break;
    case 21: op = Op::Add; break;
    case 25: op = Op::Mul; break;
    case 28: op = Op::Msub; break;
    case 29: op = Op::Madd; break;
    case 30: op = Op::Msub; neg = true; break;
    case 31: op = Op::Madd; neg = true; break;
    case 24: return estimate(false, 1, true, false);  // fres: ps0 = ps1 = 1/b
    default: return false;
    }
    return with_fallback(
        [&] {
          single_raw(op, fa, 0, fb, 0, fc, 0, L_F0);
          to_single(L_F0, L_F2, neg);
          e.StorePSFromLocal(fd, 0, L_F2);
          e.StorePSFromLocal(fd, 1, L_F2);
        },
        false);
  }

  if (inst.OPCD == 63)
  {
    if (inst.SUBOP5 == 23 && !Enabled(GROUP_FP_MOVE))
      return false;
    if (inst.SUBOP5 != 23 && !Enabled(GROUP_FP_DOUBLE) &&
        !(inst.SUBOP10 == 0 || inst.SUBOP10 == 32 || inst.SUBOP10 == 40 || inst.SUBOP10 == 72 ||
          inst.SUBOP10 == 136 || inst.SUBOP10 == 264))
      return false;
    switch (inst.SUBOP5)
    {
    case 18:  // fdiv
    case 20:  // fsub
    case 21:  // fadd
    case 25:  // fmul
      return with_fallback(
          [&] {
            e.PushPS(fa, 0);
            e.PushPS(inst.SUBOP5 == 25 ? fc : fb, 0);
            switch (inst.SUBOP5)
            {
            case 18: c.F64Div(); break;
            case 20: c.F64Sub(); break;
            case 21: c.F64Add(); break;
            default: c.F64Mul(); break;
            }
            c.LocalSet(L_F0);
            e.BrIfNaN(L_F0, 0);
            e.ForceDouble(L_F0);
            c.LocalSet(L_F2);
            e.StorePSFromLocal(fd, 0, L_F2);
          },
          false);
    case 28:  // fmsub
    case 29:  // fmadd
    case 30:  // fnmsub
    case 31:  // fnmadd
    {
      // NI_madd_msub<double>: fma(a, c, +-b); NaN results -> Interpreter.
      const bool sub = inst.SUBOP5 == 28 || inst.SUBOP5 == 30;
      const bool neg = inst.SUBOP5 >= 30;
      return with_fallback(
          [&] {
            e.PushPS(fa, 0);
            e.PushPS(fc, 0);
            e.PushPS(fb, 0);
            if (sub)
              c.F64Neg();
            c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(&WasmJitFma)));
            c.CallIndirect(WasmJit::TYPE_F_FFF);
            c.LocalSet(L_F0);
            e.BrIfNaN(L_F0, 0);
            e.ForceDouble(L_F0);
            if (neg)
              c.F64Neg();
            c.LocalSet(L_F2);
            e.StorePSFromLocal(fd, 0, L_F2);
          },
          false);
    }
    case 26:  // frsqrte: ps0 only
      return estimate(true, 1, false, false);
    case 23:  // fsel: ps0 = a >= -0.0 ? c : b
      e.PushPSBits(fc, 0);
      e.PushPSBits(fb, 0);
      e.PushPS(fa, 0);
      c.F64Const(-0.0);
      c.F64Ge();
      c.Select();
      c.LocalSet(L_X);
      e.StorePSBitsFromLocal(fd, 0, L_X);
      return true;
    default:
      break;
    }
    switch (inst.SUBOP10)
    {
    case 0:   // fcmpu
    case 32:  // fcmpo
      return fcompare(0, 0);
    case 12:  // frsp
      return with_fallback(
          [&] {
            e.PushPS(fb, 0);
            c.LocalSet(L_F0);
            e.BrIfNaN(L_F0, 0);
            to_single(L_F0, L_F2, false);
            e.StorePSFromLocal(fd, 0, L_F2);
            e.StorePSFromLocal(fd, 1, L_F2);
          },
          false);
    case 15:  // fctiwz
      return with_fallback(
          [&] {
            // in range (and not NaN): -2^31 <= b < 2^31, else Interpreter
            e.PushPS(fb, 0);
            c.LocalTee(L_F0);
            c.F64Const(-2147483648.0);
            c.F64Ge();
            c.LocalGet(L_F0);
            c.F64Const(2147483648.0);
            c.F64Lt();
            c.I32And();
            c.I32Eqz();
            c.BrIf(0);
            // ps0 = 0xfff8000000000000 | u32(trunc(b)), | 0x100000000 for -0 results
            c.LocalGet(L_F0);
            c.I32TruncF64S();
            c.LocalTee(L_V);
            c.I64ExtendI32U();
            c.I64Const(static_cast<s64>(0xfff8000000000000ULL));
            c.I64Or();
            c.I64Const(0x100000000LL);
            c.I64Const(0);
            c.LocalGet(L_V);
            c.I32Eqz();
            c.LocalGet(L_F0);
            c.I64ReinterpretF64();
            c.I64Const(0);
            c.I64LtS();
            c.I32And();
            c.Select();
            c.I64Or();
            c.LocalSet(L_X);
            e.StorePSBitsFromLocal(fd, 0, L_X);
          },
          false);
    case 40:   // fneg
      return bits_op(false, [&] { c.I64Const(SIGN); c.I64Xor(); });
    case 72:   // fmr
      return bits_op(false, [] {});
    case 136:  // fnabs
      return bits_op(false, [&] { c.I64Const(SIGN); c.I64Or(); });
    case 264:  // fabs
      return bits_op(false, [&] { c.I64Const(~SIGN); c.I64And(); });
    default:
      return false;
    }
  }

  // ---------------- opcode 4: paired singles ----------------
  switch (inst.SUBOP10)
  {
  case 0:   return fcompare(0, 0);  // ps_cmpu0
  case 32:  return fcompare(0, 0);  // ps_cmpo0
  case 64:  return fcompare(1, 1);  // ps_cmpu1
  case 96:  return fcompare(1, 1);  // ps_cmpo1
  case 40:  return bits_op(true, [&] { c.I64Const(SIGN); c.I64Xor(); });   // ps_neg
  case 72:  return bits_op(true, [] {});                                    // ps_mr
  case 136: return bits_op(true, [&] { c.I64Const(SIGN); c.I64Or(); });    // ps_nabs
  case 264: return bits_op(true, [&] { c.I64Const(~SIGN); c.I64And(); });  // ps_abs
  case 528:  // ps_merge00
  case 560:  // ps_merge01
  case 592:  // ps_merge10
  case 624:  // ps_merge11
  {
    if (!Enabled(GROUP_FP_MOVE))
      return false;
    const u32 h0 = (inst.SUBOP10 == 592 || inst.SUBOP10 == 624) ? 1 : 0;  // from a
    const u32 h1 = (inst.SUBOP10 == 560 || inst.SUBOP10 == 624) ? 1 : 0;  // from b
    e.PushPSBits(fa, h0);
    c.LocalSet(L_X);
    e.PushPSBits(fb, h1);
    c.LocalSet(L_X2);
    e.StorePSBitsFromLocal(fd, 0, L_X);
    e.StorePSBitsFromLocal(fd, 1, L_X2);
    return true;
  }
  default:
    break;
  }

  auto paired = [&](Op op, bool neg, u32 c_half0, u32 c_half1) {
    if (!Enabled(GROUP_PS_ARITH))
      return false;
    return with_fallback(
        [&] {
          single_raw(op, fa, 0, fb, 0, fc, c_half0, L_F0);
          single_raw(op, fa, 1, fb, 1, fc, c_half1, L_F1);
          to_single(L_F0, L_F2, neg);
          to_single(L_F1, L_F3, neg);
          e.StorePSFromLocal(fd, 0, L_F2);
          e.StorePSFromLocal(fd, 1, L_F3);
        },
        false);
  };
  switch (inst.SUBOP5)
  {
  case 24:  // ps_res
    if (!Enabled(GROUP_PS_ARITH))
      return false;
    return estimate(false, 2, false, false);
  case 26:  // ps_rsqrte: ForceSingle of each estimate
    if (!Enabled(GROUP_PS_ARITH))
      return false;
    return estimate(true, 2, false, true);
  case 10:  // ps_sum0: ps0 = a0 + b1, ps1 = c1
  case 11:  // ps_sum1: ps0 = c0, ps1 = a0 + b1
  {
    if (!Enabled(GROUP_PS_ARITH))
      return false;
    const bool sum0 = inst.SUBOP5 == 10;
    return with_fallback(
        [&] {
          single_raw(Op::Add, fa, 0, fb, 1, 0, 0, L_F0);
          e.PushPS(fc, sum0 ? 1 : 0);
          c.LocalSet(L_F1);
          e.BrIfNaN(L_F1, 0);
          to_single(L_F0, L_F2, false);
          to_single(L_F1, L_F3, false);
          e.StorePSFromLocal(fd, sum0 ? 0 : 1, L_F2);
          e.StorePSFromLocal(fd, sum0 ? 1 : 0, L_F3);
        },
        false);
  }
  case 12: return paired(Op::Mul, false, 0, 0);   // ps_muls0
  case 13: return paired(Op::Mul, false, 1, 1);   // ps_muls1
  case 14: return paired(Op::Madd, false, 0, 0);  // ps_madds0
  case 15: return paired(Op::Madd, false, 1, 1);  // ps_madds1
  case 18: return paired(Op::Div, false, 0, 1);   // ps_div
  case 20: return paired(Op::Sub, false, 0, 1);   // ps_sub
  case 21: return paired(Op::Add, false, 0, 1);   // ps_add
  case 23:  // ps_sel
    if (!Enabled(GROUP_FP_MOVE))
      return false;
    for (u32 h = 0; h < 2; h++)
    {
      e.PushPSBits(fc, h);
      e.PushPSBits(fb, h);
      e.PushPS(fa, h);
      c.F64Const(-0.0);
      c.F64Ge();
      c.Select();
      c.LocalSet(h ? L_X2 : L_X);
    }
    e.StorePSBitsFromLocal(fd, 0, L_X);
    e.StorePSBitsFromLocal(fd, 1, L_X2);
    return true;
  case 25: return paired(Op::Mul, false, 0, 1);   // ps_mul
  case 28: return paired(Op::Msub, false, 0, 1);  // ps_msub
  case 29: return paired(Op::Madd, false, 0, 1);  // ps_madd
  case 30: return paired(Op::Msub, true, 0, 1);   // ps_nmsub
  case 31: return paired(Op::Madd, true, 0, 1);   // ps_nmadd
  default:
    return false;  // ps_res, ps_rsqrte, quantized indexed loads, dcbz_l, ...
  }
}

// Emits inline WebAssembly for one instruction, with `fallback` (a call to
// the Interpreter's version of it) for the cases the inline code doesn't
// handle. Returns false if the instruction isn't handled inline at all.
static bool EmitInline(Emitter& e, UGeckoInstruction inst, u32 pc, bool branch_watch,
                       const std::function<void()>& fallback)
{
  WasmJit::CodeWriter& c = e.c;
  const u32 rd = inst.RD, ra = inst.RA, rb = inst.RB;

  // ---- branches (Interpreter_Branch.cpp). The block's Interpret<true> has
  // already set pc and npc = pc + 4. Left to the Interpreter while the
  // debugger's branch watch is recording. ----
  auto taken_to = [&](auto push_target, bool lk) {
    push_target();
    c.LocalSet(Local::L_V);
    if (lk)
      e.SetSPR(SPR_LR, [&] { c.I32ConstU(pc + 4); });
    e.SetNPC(Local::L_V);
  };
  // Pushes the BO/BI condition (counter && condition) for bc/bclr, updating
  // CTR first unless BO says not to.
  auto push_bo_condition = [&](u32 bo, u32 bi, bool ctr_allowed) {
    bool have = false;
    if (ctr_allowed && (bo & BO_DONT_DECREMENT_FLAG) == 0)
    {
      e.SetSPR(SPR_CTR, [&] {
        e.PushSPR(SPR_CTR);
        c.I32Const(1);
        c.I32Sub();
      });
      // counter: (CTR != 0) ^ BO[1]
      e.PushSPR(SPR_CTR);
      c.I32Const(0);
      ((bo >> 1) & 1) ? c.I32Eq() : c.I32Ne();
      have = true;
    }
    else if (ctr_allowed && ((bo >> 2) & 1) == 0)
    {
      // BO says check CTR but not decrement: (CTR != 0) ^ BO[1]
      e.PushSPR(SPR_CTR);
      c.I32Const(0);
      ((bo >> 1) & 1) ? c.I32Eq() : c.I32Ne();
      have = true;
    }
    if (((bo >> 4) & 1) == 0)  // condition check
    {
      e.PushCRBit(bi);
      if (((bo >> 3) & 1) == 0)
        c.I32Eqz();
      if (have)
        c.I32And();
      have = true;
    }
    if (!have)
      c.I32Const(1);  // branch always
  };

  if (!branch_watch)
  {
    if (inst.OPCD == 18)  // bx
    {
      const u32 dest = u32(SignExt26(inst.LI << 2)) + (inst.AA ? 0 : pc);
      taken_to([&] { c.I32ConstU(dest); }, inst.LK);
      return true;
    }
    if (inst.OPCD == 16)  // bcx
    {
      const u32 dest = u32(SignExt16(s16(inst.BD << 2))) + (inst.AA ? 0 : pc);
      push_bo_condition(inst.BO, inst.BI, true);
      c.If();
      taken_to([&] { c.I32ConstU(dest); }, inst.LK);
      c.End();
      return true;
    }
    if (inst.OPCD == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528))  // bclrx, bcctrx
    {
      const bool lr = inst.SUBOP10 == 16;
      if (!lr && (inst.BO_2 & BO_DONT_DECREMENT_FLAG) == 0)
        return false;  // invalid form
      // Read LR / CTR before LK overwrites LR.
      push_bo_condition(inst.BO_2, inst.BI_2, lr);
      c.If();
      taken_to(
          [&] {
            e.PushSPR(lr ? SPR_LR : SPR_CTR);
            c.I32Const(~3);
            c.I32And();
          },
          inst.LK_3);
      c.End();
      return true;
    }
  }

  // ---- CR logic (Interpreter_SystemRegisters.cpp) ----
  if (inst.OPCD == 19 && Enabled(GROUP_CR))
  {
    const u32 xo = inst.SUBOP10;
    if (xo == 0)  // mcrf
    {
      e.PushCRField(inst.CRFS);
      e.StoreCRField(inst.CRFD);
      return true;
    }
    if (xo == 150)  // isync: nothing to do
      return true;
    if (xo == 33 || xo == 129 || xo == 193 || xo == 225 || xo == 257 || xo == 289 || xo == 417 ||
        xo == 449)
    {
      const u32 bd = inst.CRBD;
      const u32 shift = 3 - (bd & 3);
      // field with bit bd cleared | (a OP b) << shift
      e.PushCRField(bd >> 2);
      c.I32Const(~(1 << shift) & 0xF);
      c.I32And();
      e.PushCRBit(inst.CRBA);
      e.PushCRBit(inst.CRBB);
      switch (xo)
      {
      case 257: c.I32And(); break;                                   // crand
      case 129: c.I32Const(1); c.I32Xor(); c.I32And(); break;        // crandc: a & ~b
      case 289: c.I32Xor(); c.I32Const(1); c.I32Xor(); break;        // creqv
      case 225: c.I32And(); c.I32Const(1); c.I32Xor(); break;        // crnand
      case 33: c.I32Or(); c.I32Const(1); c.I32Xor(); break;          // crnor
      case 449: c.I32Or(); break;                                    // cror
      case 417: c.I32Const(1); c.I32Xor(); c.I32Or(); break;         // crorc: a | ~b
      default: c.I32Xor(); break;                                    // crxor
      }
      if (shift)
      {
        c.I32Const(shift);
        c.I32Shl();
      }
      c.I32Or();
      e.StoreCRField(bd >> 2);
      return true;
    }
  }

  if (inst.OPCD == 4 || inst.OPCD == 59 || inst.OPCD == 63 || (inst.OPCD >= 48 && inst.OPCD <= 61) ||
      (inst.OPCD == 31 && ((inst.SUBOP10 >= 535 && inst.SUBOP10 <= 759) || inst.SUBOP10 == 983)))
  {
    bool handled;
    const bool ok = EmitInlineFP(e, inst, handled, fallback);
    if (handled)
      return ok;
  }
  if (!Enabled(GROUP_INTEGER) && inst.OPCD != 16 && inst.OPCD != 18 && inst.OPCD != 19)
    return false;

  // Memory access with fast path + interpreter fallback.
  //   ea():     pushes the effective address
  //   size, sign, store, update: access kind
  auto mem = [&](auto ea, u32 size, bool sign, bool store, bool update) {
    c.Block();  // $done
    c.Block();  // $slow
    ea();
    c.LocalSet(Local::L_EA);
    if (store)
    {
      e.PushGPR(rd);  // RS
      c.LocalSet(Local::L_V);
    }
    const u32 loaded0 = e.loaded, dirty0 = e.dirty;
    if (store && !update)
    {
      e.GatherPipeBegin();
      e.StoreHost(size, Local::L_V);
      e.GatherPipeEnd(size, 2);  // If -> $slow -> $done
    }
    e.Translate(size, store, 0);
    if (store)
    {
      e.StoreHost(size, Local::L_V);
    }
    else
    {
      e.SetGPR(rd, [&] { e.LoadHost(size, sign); });
    }
    if (update)
      e.SetGPRFromLocal(ra, Local::L_EA);
    c.Br(1);
    c.End();  // $slow
    // Slow path: the Interpreter does the access from PowerPCState, so write
    // back what's only in locals; it may change rD (loads) and rA (update).
    // The fast path's writes to rD/rA didn't happen on this path.
    e.loaded = loaded0;
    e.dirty = dirty0;
    e.Flush(true);
    fallback();
    if (!store)
      e.Reload(rd);
    if (update)
      e.Reload(ra);
    c.End();  // $done
    if (!store)
    {
      e.loaded |= 1u << rd;
      e.dirty |= 1u << rd;
    }
    if (update)
    {
      e.loaded |= 1u << ra;
      e.dirty |= 1u << ra;
    }
    return true;
  };
  auto ea_d = [&] {
    e.PushRAOrZero(ra);
    c.I32Const(inst.SIMM_16);
    c.I32Add();
  };
  auto ea_du = [&] {
    e.PushGPR(ra);
    c.I32Const(inst.SIMM_16);
    c.I32Add();
  };
  auto ea_x = [&] {
    e.PushRAOrZero(ra);
    e.PushGPR(rb);
    c.I32Add();
  };
  auto ea_xu = [&] {
    e.PushGPR(ra);
    e.PushGPR(rb);
    c.I32Add();
  };

  // result of `value()` -> rD/rA, then CR0 if Rc
  auto alu = [&](u32 dst, bool rc, auto value) {
    value();
    c.LocalSet(Local::L_V);
    e.SetGPRFromLocal(dst, Local::L_V);
    if (rc)
      e.UpdateCR0(Local::L_V);
    return true;
  };

  switch (inst.OPCD)
  {
  case 7:  // mulli
    return alu(rd, false, [&] {
      e.PushGPR(ra);
      c.I32Const(inst.SIMM_16);
      c.I32Mul();
    });
  case 8:  // subfic: rD = imm - rA; CA = (a == 0) || carry(0 - a, imm)
    e.PushGPR(ra);
    c.LocalSet(Local::L_T);
    c.I32Const(inst.SIMM_16);
    c.LocalGet(Local::L_T);
    c.I32Sub();
    c.LocalSet(Local::L_V);
    e.SetGPRFromLocal(rd, Local::L_V);
    // carry(x, y) = y > ~x, with x = 0 - a = -a, y = imm  ->  imm > ~(-a) = imm > a - 1
    c.LocalGet(Local::L_T);
    c.I32Eqz();
    c.I32ConstU(static_cast<u32>(inst.SIMM_16));
    c.LocalGet(Local::L_T);
    c.I32Const(1);
    c.I32Sub();
    c.I32GtU();
    c.I32Or();
    e.SetCarryFromStack();
    return true;
  case 10:  // cmpli
  case 11:  // cmpi
    e.PushGPR(ra);
    c.LocalSet(Local::L_T);
    if (inst.OPCD == 11)
      c.I32Const(inst.SIMM_16);
    else
      c.I32ConstU(inst.UIMM);
    c.LocalSet(Local::L_V);
    e.Compare(inst.CRFD, inst.OPCD == 11);
    return true;
  case 12:  // addic
  case 13:  // addic.
  {
    const u32 imm = static_cast<u32>(static_cast<s32>(inst.SIMM_16));
    e.PushGPR(ra);
    c.LocalTee(Local::L_T);
    c.I32ConstU(imm);
    c.I32Add();
    c.LocalSet(Local::L_V);
    e.SetGPRFromLocal(rd, Local::L_V);
    // carry(a, imm) = imm > ~a  <=>  result < a (unsigned)
    c.LocalGet(Local::L_V);
    c.LocalGet(Local::L_T);
    c.I32LtU();
    e.SetCarryFromStack();
    if (inst.OPCD == 13)
      e.UpdateCR0(Local::L_V);
    return true;
  }
  case 14:  // addi
    return alu(rd, false, [&] {
      e.PushRAOrZero(ra);
      c.I32Const(inst.SIMM_16);
      c.I32Add();
    });
  case 15:  // addis
    return alu(rd, false, [&] {
      e.PushRAOrZero(ra);
      c.I32ConstU(static_cast<u32>(inst.SIMM_16) << 16);
      c.I32Add();
    });
  case 20:  // rlwimix
  {
    const u32 mask = MakeRotationMask(inst.MB, inst.ME);
    return alu(ra, inst.Rc, [&] {
      e.PushGPR(ra);
      c.I32ConstU(~mask);
      c.I32And();
      e.PushGPR(inst.RS);
      c.I32Const(inst.SH);
      c.I32Rotl();
      c.I32ConstU(mask);
      c.I32And();
      c.I32Or();
    });
  }
  case 21:  // rlwinmx
  {
    const u32 mask = MakeRotationMask(inst.MB, inst.ME);
    return alu(ra, inst.Rc, [&] {
      e.PushGPR(inst.RS);
      c.I32Const(inst.SH);
      c.I32Rotl();
      c.I32ConstU(mask);
      c.I32And();
    });
  }
  case 23:  // rlwnmx
  {
    const u32 mask = MakeRotationMask(inst.MB, inst.ME);
    return alu(ra, inst.Rc, [&] {
      e.PushGPR(inst.RS);
      e.PushGPR(rb);
      c.I32Rotl();  // wasm rotl uses the amount mod 32, like & 0x1F
      c.I32ConstU(mask);
      c.I32And();
    });
  }
  case 24:  // ori
  case 25:  // oris
  case 26:  // xori
  case 27:  // xoris
  {
    const u32 imm = inst.OPCD & 1 ? (u32{inst.UIMM} << 16) : u32{inst.UIMM};
    return alu(ra, false, [&] {
      e.PushGPR(inst.RS);
      c.I32ConstU(imm);
      inst.OPCD < 26 ? c.I32Or() : c.I32Xor();
    });
  }
  case 28:  // andi.
  case 29:  // andis.
  {
    const u32 imm = inst.OPCD == 29 ? (u32{inst.UIMM} << 16) : u32{inst.UIMM};
    return alu(ra, true, [&] {
      e.PushGPR(inst.RS);
      c.I32ConstU(imm);
      c.I32And();
    });
  }
  case 32: return mem(ea_d, 4, false, false, false);   // lwz
  case 33: return mem(ea_du, 4, false, false, true);   // lwzu
  case 34: return mem(ea_d, 1, false, false, false);   // lbz
  case 35: return mem(ea_du, 1, false, false, true);   // lbzu
  case 36: return mem(ea_d, 4, false, true, false);    // stw
  case 37: return mem(ea_du, 4, false, true, true);    // stwu
  case 38: return mem(ea_d, 1, false, true, false);    // stb
  case 39: return mem(ea_du, 1, false, true, true);    // stbu
  case 40: return mem(ea_d, 2, false, false, false);   // lhz
  case 41: return mem(ea_du, 2, false, false, true);   // lhzu
  case 42: return mem(ea_d, 2, true, false, false);    // lha
  case 43: return mem(ea_du, 2, true, false, true);    // lhau
  case 44: return mem(ea_d, 2, false, true, false);    // sth
  case 45: return mem(ea_du, 2, false, true, true);    // sthu
  case 46:  // lmw
  case 47:  // stmw
  {
    const bool store = inst.OPCD == 47;
    const u32 first = rd;
    const u32 n = 32 - first;
    if (store)
      for (u32 r = first; r < 32; r++)
        e.Use(r);
    c.Block();  // $done
    c.Block();  // $slow
    ea_d();
    c.LocalSet(Local::L_EA);
    // unaligned or little-endian: the Interpreter raises the alignment exception
    c.LocalGet(Local::L_EA);
    c.I32Const(3);
    c.I32And();
    c.BrIf(0);
    c.I32ConstU(e.m.ppc);
    c.I32Load(e.m.msr);
    c.I32Const(1);  // MSR.LE
    c.I32And();
    c.BrIf(0);
    const u32 loaded0 = e.loaded, dirty0 = e.dirty;
    e.Translate(4 * n, store, 0);  // whole range inside one page
    for (u32 i = 0; i < n; i++)
    {
      if (store)
      {
        c.LocalGet(Local::L_HOST);
        e.PushGPR(first + i);
        e.Bswap32();
        c.I32Store(4 * i);
      }
      else
      {
        e.SetGPR(first + i, [&] {
          c.LocalGet(Local::L_HOST);
          c.I32Load(4 * i);
          e.Bswap32();
        });
      }
    }
    c.Br(1);
    c.End();  // $slow
    e.loaded = loaded0;
    e.dirty = dirty0;
    e.Flush(true);
    fallback();
    if (!store)
      for (u32 r = first; r < 32; r++)
        e.Reload(r);
    c.End();  // $done
    if (!store)
    {
      const u32 mask = first == 0 ? ~0u : ~((1u << first) - 1);
      e.loaded |= mask;
      e.dirty |= mask;
    }
    return true;
  }
  case 31:
    break;
  default:
    return false;
  }

  // ---- opcode 31 ----
  if (inst.OE)
  {
    // Overflow-enable forms (rare): leave to the interpreter. OE shares a bit
    // with SUBOP10's top bit, so only XO-form ops reach here with OE set;
    // X-form ops whose SUBOP10 >= 512 are matched before this check below.
  }
  const u32 xo = inst.SUBOP10;
  const u32 rs = inst.RS;
  auto binop = [&](u32 dst, auto op) {  // dst = op(rA/rS, rB)
    return alu(dst, inst.Rc, op);
  };

  switch (xo)
  {
  case 0:   // cmp
  case 32:  // cmpl
    e.PushGPR(ra);
    c.LocalSet(Local::L_T);
    e.PushGPR(rb);
    c.LocalSet(Local::L_V);
    e.Compare(inst.CRFD, xo == 0);
    return true;
  case 23: return mem(ea_x, 4, false, false, false);   // lwzx
  case 55: return mem(ea_xu, 4, false, false, true);   // lwzux
  case 87: return mem(ea_x, 1, false, false, false);   // lbzx
  case 119: return mem(ea_xu, 1, false, false, true);  // lbzux
  case 151: return mem(ea_x, 4, false, true, false);   // stwx
  case 183: return mem(ea_xu, 4, false, true, true);   // stwux
  case 215: return mem(ea_x, 1, false, true, false);   // stbx
  case 247: return mem(ea_xu, 1, false, true, true);   // stbux
  case 279: return mem(ea_x, 2, false, false, false);  // lhzx
  case 311: return mem(ea_xu, 2, false, false, true);  // lhzux
  case 343: return mem(ea_x, 2, true, false, false);   // lhax
  case 375: return mem(ea_xu, 2, true, false, true);   // lhaux
  case 407: return mem(ea_x, 2, false, true, false);   // sthx
  case 439: return mem(ea_xu, 2, false, true, true);   // sthux
  case 24:  // slw
  case 536: // srw
    return binop(ra, [&] {
      // (rB & 0x20) ? 0 : rS shifted by rB & 0x1f
      c.I32Const(0);
      e.PushGPR(rs);
      e.PushGPR(rb);
      xo == 24 ? c.I32Shl() : c.I32ShrU();
      e.PushGPR(rb);
      c.I32Const(0x20);
      c.I32And();
      c.Select();  // select(0, shifted, rB & 0x20): 0 if the bit is set
    });
  case 26:  // cntlzw
    return binop(ra, [&] {
      e.PushGPR(rs);
      c.I32Clz();
    });
  case 28:  // and
  case 60:  // andc
  case 124: // nor
  case 284: // eqv
  case 316: // xor
  case 412: // orc
  case 444: // or
  case 476: // nand
    return binop(ra, [&] {
      e.PushGPR(rs);
      e.PushGPR(rb);
      if (xo == 60 || xo == 412)
      {
        c.I32Const(-1);
        c.I32Xor();
      }
      switch (xo)
      {
      case 28: case 60: case 476: c.I32And(); break;
      case 124: case 412: case 444: c.I32Or(); break;
      default: c.I32Xor(); break;
      }
      if (xo == 124 || xo == 284 || xo == 476)
      {
        c.I32Const(-1);
        c.I32Xor();
      }
    });
  case 824:  // srawi
  case 792:  // sraw
  {
    // rA = rS >> n (arithmetic); CA = rS < 0 && n > 0 && (rS << (32 - n)) != 0
    e.PushGPR(rs);
    c.LocalSet(Local::L_V);  // rs
    if (xo == 824)
    {
      c.I32Const(inst.SH);
    }
    else
    {
      // sraw: amount = rB & 0x3f, anything >= 32 behaves like 31 for the
      // result and carry (all bits shifted out)
      e.PushGPR(rb);
      c.I32Const(0x3f);
      c.I32And();
      c.LocalTee(Local::L_T);
      c.I32Const(31);
      c.LocalGet(Local::L_T);
      c.I32Const(31);
      c.I32LtU();
      c.Select();
    }
    c.LocalSet(Local::L_T);  // n (0..31)
    // carry: rs < 0 && (rs & ((1 << n) - 1)) != 0   [for sraw with amount >= 32: rs < 0]
    c.LocalGet(Local::L_V);
    c.I32Const(0);
    c.I32LtS();
    c.LocalGet(Local::L_V);
    if (xo == 792)
      c.I32Const(-1);  // amount >= 32: every bit is shifted out
    c.I32Const(1);
    c.LocalGet(Local::L_T);
    c.I32Shl();
    c.I32Const(1);
    c.I32Sub();
    if (xo == 792)
    {
      e.PushGPR(rb);
      c.I32Const(0x20);
      c.I32And();
      c.Select();  // select(-1, (1 << n) - 1, rB & 0x20)
    }
    c.I32And();
    c.I32Const(0);
    c.I32Ne();
    c.I32And();
    c.LocalSet(Local::L_E);  // carry
    // result: rs >> n, or rs >> 31 for amounts >= 32 (n is 31 then)
    c.LocalGet(Local::L_V);
    c.LocalGet(Local::L_T);
    c.I32ShrS();
    c.LocalSet(Local::L_V);
    e.SetGPRFromLocal(ra, Local::L_V);
    c.LocalGet(Local::L_E);
    e.SetCarryFromStack();
    if (inst.Rc)
      e.UpdateCR0(Local::L_V);
    return true;
  }
  case 19:  // mfcr: rD = cr.Get()
  {
    if (!Enabled(GROUP_CR))
      return false;
    e.SetGPR(rd, [&] {
      for (u32 f = 0; f < 8; f++)
      {
        e.PushCRField(f);
        if (f != 7)
        {
          c.I32Const(28 - 4 * f);
          c.I32Shl();
        }
        if (f != 0)
          c.I32Or();
      }
    });
    return true;
  }
  case 144:  // mtcrf
  {
    if (!Enabled(GROUP_CR))
      return false;
    const u32 crm = inst.CRM;
    for (u32 f = 0; f < 8; f++)
    {
      if ((crm & (0x80 >> f)) == 0)
        continue;
      e.PushGPR(rd);  // RS
      if (f != 7)
      {
        c.I32Const(28 - 4 * f);
        c.I32ShrU();
      }
      c.I32Const(0xF);
      c.I32And();
      e.StoreCRField(f);
    }
    return true;
  }
  case 83:  // mfmsr
  {
    c.Block();
    c.Block();
    e.Use(rd);
    c.I32ConstU(e.m.ppc);
    c.I32Load(e.m.msr);
    c.LocalTee(L_V);
    c.I32Const(1 << 14);  // MSR.PR: privileged, the Interpreter raises the exception
    c.I32And();
    c.BrIf(0);
    e.SetGPRFromLocal(rd, L_V);
    c.Br(1);
    c.End();
    e.Flush(true);
    fallback();
    e.Reload(rd);
    c.End();
    e.loaded |= 1u << rd;
    e.dirty |= 1u << rd;
    return true;
  }
  case 339:  // mfspr
  case 467:  // mtspr
  {
    const u32 spr = inst.SPR;
    const u32 index = xo == 339 ? (((spr & 0x1F) << 5) + ((spr >> 5) & 0x1F)) :
                                  ((inst.SPRU << 5) | (inst.SPRL & 0x1F));
    const bool user = index == SPR_LR || index == SPR_CTR || index == SPR_XER;
    const bool plain = user || (index >= SPR_GQR0 && index < SPR_GQR0 + 8) ||
                       (index >= SPR_SPRG0 && index < SPR_SPRG0 + 4);
    if (!plain)
      return false;  // side effects: Interpreter
    // Supervisor-only SPRs: in user mode (MSR.PR) the Interpreter raises the
    // program exception.
    c.Block();
    c.Block();
    e.Use(rd);
    if (!user)
    {
      c.I32ConstU(e.m.ppc);
      c.I32Load(e.m.msr);
      c.I32Const(1 << 14);  // MSR.PR
      c.I32And();
      c.BrIf(0);
    }
    if (xo == 339)
    {
      if (index == SPR_XER)
      {
        // GetXER(): stringctrl | ca << 29 | so_ov << 30, also stored in spr[XER]
        c.I32ConstU(e.m.ppc);
        c.I32Load16U(e.m.xer_stringctrl);
        c.I32ConstU(e.m.ppc);
        c.I32Load8U(e.m.xer_ca);
        c.I32Const(XER_CA_SHIFT);
        c.I32Shl();
        c.I32Or();
        c.I32ConstU(e.m.ppc);
        c.I32Load8U(e.m.xer_so_ov);
        c.I32Const(XER_OV_SHIFT);
        c.I32Shl();
        c.I32Or();
        c.LocalSet(L_V);
        e.SetSPR(index, [&] { c.LocalGet(L_V); });
        e.SetGPRFromLocal(rd, L_V);
      }
      else
      {
        e.SetGPR(rd, [&] { e.PushSPR(index); });
      }
    }
    else
    {
      e.PushGPR(rd);
      c.LocalSet(L_V);
      e.SetSPR(index, [&] { c.LocalGet(L_V); });
      if (index == SPR_XER)
      {
        // SetXER: stringctrl = BYTE_COUNT + (BYTE_CMP << 8); ca; so_ov = (SO << 1) + OV
        c.I32ConstU(e.m.ppc);
        c.LocalGet(L_V);
        c.I32Const(0x7f);
        c.I32And();
        c.LocalGet(L_V);
        c.I32Const(8);
        c.I32ShrU();
        c.I32Const(0xff);
        c.I32And();
        c.I32Const(8);
        c.I32Shl();
        c.I32Add();
        c.I32Store16(e.m.xer_stringctrl);
        c.I32ConstU(e.m.ppc);
        c.LocalGet(L_V);
        c.I32Const(XER_CA_SHIFT);
        c.I32ShrU();
        c.I32Const(1);
        c.I32And();
        c.I32Store8(e.m.xer_ca);
        c.I32ConstU(e.m.ppc);
        c.LocalGet(L_V);
        c.I32Const(XER_OV_SHIFT);
        c.I32ShrU();
        c.I32Const(3);
        c.I32And();
        c.I32Store8(e.m.xer_so_ov);
      }
    }
    c.Br(1);
    c.End();
    e.Flush(true);
    fallback();
    if (xo == 339)
      e.Reload(rd);
    c.End();
    if (xo == 339)
    {
      e.loaded |= 1u << rd;
      e.dirty |= 1u << rd;
    }
    return true;
  }
  case 922:  // extsh
  case 954:  // extsb
    return binop(ra, [&] {
      e.PushGPR(rs);
      xo == 922 ? c.I32Extend16S() : c.I32Extend8S();
    });
  default:
    break;
  }

  if (inst.OE)
    return false;

  switch (xo & 0x1ff)  // XO-form: 9-bit opcode
  {
  case 266:  // add
    return binop(rd, [&] {
      e.PushGPR(ra);
      e.PushGPR(rb);
      c.I32Add();
    });
  case 40:  // subf: rB - rA
    return binop(rd, [&] {
      e.PushGPR(rb);
      e.PushGPR(ra);
      c.I32Sub();
    });
  case 104:  // neg
    return binop(rd, [&] {
      c.I32Const(0);
      e.PushGPR(ra);
      c.I32Sub();
    });
  case 235:  // mullw
    return binop(rd, [&] {
      e.PushGPR(ra);
      e.PushGPR(rb);
      c.I32Mul();
    });
  case 75:  // mulhw
  case 11:  // mulhwu
    return binop(rd, [&] {
      e.PushGPR(ra);
      (xo & 0x1ff) == 75 ? c.I64ExtendI32S() : c.I64ExtendI32U();
      e.PushGPR(rb);
      (xo & 0x1ff) == 75 ? c.I64ExtendI32S() : c.I64ExtendI32U();
      c.I64Mul();
      c.I64Const(32);
      c.I64ShrU();
      c.I32WrapI64();
    });
  case 491:  // divw
  {
    // overflow (b == 0 || (a == INT_MIN && b == -1)): rD = a < 0 ? -1 : 0
    e.PushGPR(ra);
    c.LocalSet(Local::L_T);
    e.PushGPR(rb);
    c.LocalSet(Local::L_E);
    c.LocalGet(Local::L_E);
    c.I32Eqz();
    c.LocalGet(Local::L_T);
    c.I32ConstU(0x80000000);
    c.I32Eq();
    c.LocalGet(Local::L_E);
    c.I32Const(-1);
    c.I32Eq();
    c.I32And();
    c.I32Or();
    c.If(WasmJit::I32);
    c.LocalGet(Local::L_T);
    c.I32Const(31);
    c.I32ShrS();
    c.Else();
    c.LocalGet(Local::L_T);
    c.LocalGet(Local::L_E);
    c.I32DivS();
    c.End();
    c.LocalSet(Local::L_V);
    e.SetGPRFromLocal(rd, Local::L_V);
    if (inst.Rc)
      e.UpdateCR0(Local::L_V);
    return true;
  }
  case 459:  // divwu: b == 0 -> 0
    e.Use(ra);
    e.PushGPR(rb);
    c.LocalTee(Local::L_E);
    c.If(WasmJit::I32);
    e.PushGPR(ra);
    c.LocalGet(Local::L_E);
    c.I32DivU();
    c.Else();
    c.I32Const(0);
    c.End();
    c.LocalSet(Local::L_V);
    e.SetGPRFromLocal(rd, Local::L_V);
    if (inst.Rc)
      e.UpdateCR0(Local::L_V);
    return true;
  case 10:   // addc: CA = carry(a, b)
  case 138:  // adde: CA = carry(a, b) || carry(a + b, ca)
  case 202:  // addze: rD = a + ca, CA = carry(a, ca)
  case 200:  // subfze: rD = ~a + ca, CA = carry(~a, ca)
  case 8:    // subfc: rD = ~a + b + 1, CA = ~a == 0xFFFFFFFF || carry(b, ~a + 1)
  case 136:  // subfe: rD = ~a + b + ca, CA = carry(~a, b) || carry(~a + b, ca)
  {
    const u32 op = xo & 0x1ff;
    // Do it in 64 bits: carry is bit 32 of the full sum.
    e.PushGPR(ra);
    if (op == 8 || op == 136 || op == 200)
    {
      c.I32Const(-1);
      c.I32Xor();
    }
    c.I64ExtendI32U();
    if (op != 202 && op != 200)
    {
      e.PushGPR(rb);
      c.I64ExtendI32U();
      c.I64Add();
    }
    if (op == 8)
    {
      c.I64Const(1);
      c.I64Add();
    }
    else if (op != 10)
    {
      e.PushCarry();
      c.I64ExtendI32U();
      c.I64Add();
    }
    c.LocalTee(Local::L_X);
    c.I32WrapI64();
    c.LocalSet(Local::L_V);
    e.SetGPRFromLocal(rd, Local::L_V);
    c.LocalGet(Local::L_X);
    c.I64Const(32);
    c.I64ShrU();
    c.I32WrapI64();
    e.SetCarryFromStack();
    if (inst.Rc)
      e.UpdateCR0(Local::L_V);
    return true;
  }
  default:
    return false;
  }
}

s32 CachedInterpreter::WasmEntry(PowerPC::PowerPCState& ppc_state,
                                 const WasmEntryOperands& operands)
{
  // Only reached when the block isn't compiled; ExecuteOneBlock handles it.
  return sizeof(AnyCallback) + sizeof(operands);
}

s32 CachedInterpreter::WasmEntry(std::ostream& stream, const WasmEntryOperands& operands)
{
  fmt::println(stream, "WasmEntry(fn={}, calls={})", operands.fn, operands.calls);
  return sizeof(AnyCallback) + sizeof(operands);
}

struct CachedInterpreter::WasmBatchItem
{
  WasmEntryOperands* entry;
  u32 addr;
  std::vector<u8> code;  // function body
};
std::vector<CachedInterpreter::WasmBatchItem> CachedInterpreter::s_wasm_batch;
size_t CachedInterpreter::s_wasm_batch_bytes = 0;
u32 CachedInterpreter::s_wasm_batch_age = 0;

namespace
{
// globalThis.DOLPHIN_WASM_JIT_BATCH: most blocks per module (default 64; 1 =
// a module per block, as before). transbench4k (4096 functions), single core:
// 57-61 it/s with 1, 71-74 with 32, 72-76 with 128, 76-78 with 256. Bigger
// batches keep a module alive while any of its blocks is (a module is freed
// when all its blocks are invalidated), so 64 rather than more.
// DOLPHIN_WASM_JIT_BATCH_WAIT: timing slices a batch may wait to fill before
// it's installed anyway (default 64, ~2 ms of emulated time); blocks run
// interpreted meanwhile.
size_t WasmBatchMax()
{
  static const int v = WebGLDebugFlag("DOLPHIN_WASM_JIT_BATCH", 64);
  return static_cast<size_t>(std::clamp(v, 1, 256));
}
u32 WasmBatchWait()
{
  static const int v = WebGLDebugFlag("DOLPHIN_WASM_JIT_BATCH_WAIT", 64);
  return static_cast<u32>(std::max(v, 1));
}
constexpr size_t WASM_BATCH_MAX_BYTES = 1 << 20;
}  // namespace

void CachedInterpreter::OnDestroyBlock(const JitBlock& block)
{
  if (!block.normalEntry)
    return;
  if (*reinterpret_cast<const AnyCallback*>(block.normalEntry) != AnyCallbackCast(WasmEntry))
    return;
  auto& entry =
      *reinterpret_cast<WasmEntryOperands*>(block.normalEntry + sizeof(AnyCallback));
  if (entry.fn != 0)
    dolphin_wasm_jit_free(static_cast<int>(entry.fn));
  if (entry.calls == WASM_JIT_PENDING)
  {
    // Still in the batch: drop it there (its operands are about to go). The
    // CPU thread is paused when another thread destroys blocks.
    for (size_t i = 0; i < s_wasm_batch.size(); i++)
    {
      if (s_wasm_batch[i].entry == &entry)
      {
        s_wasm_batch_bytes -= s_wasm_batch[i].code.size();
        s_wasm_batch.erase(s_wasm_batch.begin() + i);
        break;
      }
    }
  }
  entry.fn = 0;
  entry.calls = WASM_JIT_NEVER;
}

void CachedInterpreter::WasmJitSliceTick()
{
  if (!s_wasm_batch.empty() && ++s_wasm_batch_age >= WasmBatchWait())
    WasmBatchFlush();
}

void CachedInterpreter::CompileWasm(WasmEntryOperands& entry)
{
  using namespace WasmJit;
  const int mode = dolphin_wasm_jit_mode();
  s_disabled_groups = static_cast<u32>(dolphin_wasm_jit_disabled_groups());
  s_fpr_cache = dolphin_wasm_jit_fprcache() != 0;
  s_fpr_defer = dolphin_wasm_jit_fpr_defer() != 0;
  s_inline_checkfpu = dolphin_wasm_jit_inline_checkfpu() != 0;
  s_psq_quant = dolphin_wasm_jit_psq_quant() != 0;
  if (mode <= 0)
  {
    entry.calls = WASM_JIT_NEVER;
    return;
  }
  JitBlock& block = *entry.block;
  const u8* p = reinterpret_cast<const u8*>(&entry) + sizeof(WasmEntryOperands);
  const u8* const end = block.near_end;

  const u32 ppc = static_cast<u32>(reinterpret_cast<uintptr_t>(&m_ppc_state));
  const u32 off_pc = offsetof(PowerPC::PowerPCState, pc);
  const u32 off_npc = offsetof(PowerPC::PowerPCState, npc);

  auto& memory = m_system.GetMemory();
  // Whether main RAM sits at 0x80000000 with the standard cached BAT mapping
  // (and data cache emulation is off), for Emitter::Translate's fast path.
  const auto FastRamMapped = [&] {
    if (m_ppc_state.m_enable_dcache)
      return false;
    const auto& dbat = m_system.GetMMU().GetDBATTable();
    const u32 size = memory.GetRamSizeReal();
    for (u32 ea = 0x80000000; ea < 0x80000000 + size; ea += PowerPC::BAT_PAGE_SIZE)
    {
      const u32 e = dbat[ea >> PowerPC::BAT_INDEX_SHIFT];
      if (!(e & PowerPC::BAT_MAPPED_BIT) || (e & PowerPC::BAT_WI_BIT) ||
          (e & PowerPC::BAT_RESULT_MASK) != ea - 0x80000000)
        return false;
    }
    return true;
  };
  const Machine machine{
      ppc,
      static_cast<u32>(offsetof(PowerPC::PowerPCState, gpr)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, cr) +
                       offsetof(PowerPC::ConditionRegister, fields)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, msr)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, xer_ca)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, xer_so_ov)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, xer_stringctrl)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, m_enable_dcache)),
      static_cast<u32>(reinterpret_cast<uintptr_t>(PowerPC::ConditionRegister::s_crTable.data())),
      static_cast<u32>(reinterpret_cast<uintptr_t>(m_system.GetMMU().GetDBATTable().data())),
      static_cast<u32>(reinterpret_cast<uintptr_t>(memory.GetRAM())),
      memory.GetRamMask(),
      static_cast<u32>(reinterpret_cast<uintptr_t>(memory.GetEXRAM())),
      memory.GetEXRAM() ? memory.GetExRamSizeReal() : 0,
      static_cast<u32>(offsetof(PowerPC::PowerPCState, pc)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, npc)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, spr)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, downcount)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, feature_flags)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, ps)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, fpscr)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, gather_pipe_ptr)),
      static_cast<u32>(offsetof(PowerPC::PowerPCState, gather_pipe_base_ptr)),
      static_cast<u32>(reinterpret_cast<uintptr_t>(&m_system.GetGPFifo())),
      memory.GetRamSizeReal(),
      FastRamMapped(),
      (block.feature_flags & FEATURE_FLAG_MSR_DR) != 0,
  };
  const bool branch_watch = m_system.GetPowerPC().GetBranchWatch().GetRecordingActive();

  CodeWriter c;
  Emitter emitter(c, machine);
  emitter.fdefer = s_fpr_cache && s_fpr_defer;
  auto call_callback = [&](AnyCallback cb, const u8* payload) {
    // if (cb(ppc_state, payload) == 0) return;
    emitter.Flush();
    c.I32ConstU(ppc);
    c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(payload)));
    c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(cb)));
    c.CallIndirect(TYPE_I_II);
    c.I32Eqz();
    c.If();
    c.I32Const(0);
    c.Return();
    c.End();
    emitter.Invalidate();  // callbacks may change any register
  };

  // Block exit: EndBlock<false> inline (pc = npc, downcount, no performance
  // monitor), then block chaining: if there's time left in the slice, look
  // the next block up in the dispatcher's map and return its compiled
  // function (0: let the dispatcher handle it).
  const bool can_chain = m_block_cache.UsesFastBlockMapFallback();
  const bool tail_calls = dolphin_wasm_jit_tailcalls() != 0;
  const u32 entry_addr = static_cast<u32>(reinterpret_cast<uintptr_t>(&entry));
  const u32 fast_map =
      static_cast<u32>(reinterpret_cast<uintptr_t>(m_block_cache.GetFastBlockMapFallback()));
  const u32 wasm_entry_cb = static_cast<u32>(reinterpret_cast<uintptr_t>(AnyCallbackCast(WasmEntry)));
  // loop_depth: how many blocks deep the function-wide loop is from here;
  // in_branch: inside a conditional exit, where the fall-through path still
  // needs the cached registers (flush but keep them dirty).
  auto end_block_inline = [&](const EndBlockOperands<false>& op, u32 loop_depth = 0,
                              bool in_branch = false) {
    emitter.Flush(in_branch);
    // pc = npc
    c.I32ConstU(ppc);
    c.I32ConstU(ppc);
    c.I32Load(machine.npc);
    c.I32Store(machine.pc);
    // downcount -= n
    c.I32ConstU(ppc);
    c.I32ConstU(ppc);
    c.I32Load(machine.downcount);
    c.I32ConstU(op.downcount);
    c.I32Sub();
    c.LocalTee(L_T);
    c.I32Store(machine.downcount);
    if (!can_chain)
    {
      c.I32Const(0);
      c.Return();
      return;
    }
    c.LocalGet(L_T);
    c.I32Const(0);
    c.I32LeS();
    c.If();
    c.I32Const(0);
    c.Return();
    c.End();
    // Tight loop: the block branches to itself. Run it again here, unless it
    // was destroyed meanwhile (OnDestroyBlock clears entry.fn; the operands'
    // memory is only reused at the next compile).
    c.I32ConstU(ppc);
    c.I32Load(machine.pc);
    c.I32ConstU(block.effectiveAddress);
    c.I32Eq();
    c.I32ConstU(entry_addr);
    c.I32Load(offsetof(WasmEntryOperands, fn));
    c.I32Const(0);
    c.I32Ne();
    c.I32And();
    c.BrIf(loop_depth);  // the function-wide loop
    // block = fast_map[(pc >> 2) & mask]
    c.I32ConstU(ppc);
    c.I32Load(machine.pc);
    c.LocalTee(L_V);
    c.I32Const(2);
    c.I32ShrU();
    c.I32ConstU(JitBaseBlockCache::FAST_BLOCK_MAP_FALLBACK_MASK);
    c.I32And();
    c.I32Const(2);
    c.I32Shl();
    c.I32ConstU(fast_map);
    c.I32Add();
    c.I32Load();
    c.LocalTee(L_E);
    c.I32Eqz();
    c.If();
    c.I32Const(0);
    c.Return();
    c.End();
    // block->effectiveAddress == pc && block->feature_flags == feature_flags
    c.LocalGet(L_E);
    c.I32Load(offsetof(JitBlockData, effectiveAddress));
    c.LocalGet(L_V);
    c.I32Ne();
    c.LocalGet(L_E);
    c.I32Load(offsetof(JitBlockData, feature_flags));
    c.I32ConstU(ppc);
    c.I32Load(machine.feature_flags);
    c.I32Ne();
    c.I32Or();
    c.If();
    c.I32Const(0);
    c.Return();
    c.End();
    // entry = block->normalEntry; first callback must be WasmEntry
    c.LocalGet(L_E);
    c.I32Load(offsetof(JitBlockData, normalEntry));
    c.LocalTee(L_E);
    c.I32Load();
    c.I32ConstU(wasm_entry_cb);
    c.I32Ne();
    c.If();
    c.I32Const(0);
    c.Return();
    c.End();
    c.LocalGet(L_E);
    c.I32Load(sizeof(AnyCallback) + offsetof(WasmEntryOperands, fn));
    if (tail_calls)
    {
      // next block compiled: jump into it; otherwise back to the dispatcher
      c.LocalTee(L_E);
      c.I32Eqz();
      c.If();
      c.I32Const(0);
      c.Return();
      c.End();
      c.LocalGet(L_E);
      c.ReturnCallIndirect(TYPE_I_V);
    }
    else
    {
      c.Return();
    }
  };

  c.Loop();  // target of the tight-loop branch in end_block_inline

  // ---- forward branches inside the block ----
  // A conditional branch that skips a few instructions ahead (beq over an
  // `if` body) used to leave the block when taken, so a loop full of them ran
  // as many tiny blocks with a dispatch between each (TTYD: 5 per iteration).
  // When the target is a later instruction of this same block, reached in
  // straight-line order, the taken path jumps there inside the function:
  //   block            ; region
  //     br_if 0 (taken)
  //     ...skipped instructions...
  //   end              ; target instruction follows
  // Registers: dirty ones are written back before the branch (memory is right
  // on the taken path); at the join only registers loaded on both paths stay
  // loaded, and ones first loaded and modified inside are written back at the
  // end of the fall-through path.
  struct ScanEntry
  {
    const u8* p;
    AnyCallback cb;
    u32 pc;  // Interpret ops: the instruction's address, else 0
  };
  std::vector<ScanEntry> scan;
  bool scan_ok = true;
  for (const u8* q = p; q < end;)
  {
    const auto qcb = *reinterpret_cast<const AnyCallback*>(q);
    const u8* qp = q + sizeof(AnyCallback);
    std::size_t qsize = 0;
    u32 qpc = 0;
    if (qcb == AnyCallbackCast(Interpret<false>) || qcb == AnyCallbackCast(Interpret<true>))
    {
      qsize = sizeof(InterpretOperands);
      qpc = reinterpret_cast<const InterpretOperands*>(qp)->current_pc;
    }
    else if (qcb == AnyCallbackCast(InterpretAndCheckExceptions<false>) ||
             qcb == AnyCallbackCast(InterpretAndCheckExceptions<true>))
      qsize = sizeof(InterpretAndCheckExceptionsOperands);
    else if (qcb == AnyCallbackCast(EndBlock<false>))
      qsize = sizeof(EndBlockOperands<false>);
    else if (qcb == AnyCallbackCast(EndBlock<true>))
      qsize = sizeof(EndBlockOperands<true>);
    else if (qcb == AnyCallbackCast(EndBlockIfTaken))
      qsize = sizeof(EndBlockIfTakenOperands);
    else if (qcb == AnyCallbackCast(StartProfiledBlock))
      qsize = sizeof(StartProfiledBlockOperands);
    else if (qcb == AnyCallbackCast(HLEFunction))
      qsize = sizeof(HLEFunctionOperands);
    else if (qcb == AnyCallbackCast(WriteBrokenBlockNPC))
      qsize = sizeof(WriteBrokenBlockNPCOperands);
    else if (qcb == AnyCallbackCast(CheckFPU) || qcb == AnyCallbackCast(CheckBreakpoint))
      qsize = sizeof(CheckHaltOperands);
    else if (qcb == AnyCallbackCast(CheckIdle))
      qsize = sizeof(CheckIdleOperands);
    else
    {
      scan_ok = false;
      break;
    }
    scan.push_back({q, qcb, qpc});
    q = qp + qsize;
  }
  // Whether the instruction at `target` comes later in this block, reached
  // through straight-line code from the entry after `from` (no followed
  // branches or block ends in between).
  auto target_ahead = [&](const u8* from, u32 branch_pc, u32 target) {
    if (!scan_ok || WebGLDebugFlag("DOLPHIN_WASM_JIT_FWDBRANCH", 1) == 0)
      return false;
    std::size_t i = 0;
    while (i < scan.size() && scan[i].p <= from)
      i++;
    u32 last = branch_pc;
    for (; i < scan.size(); i++)
    {
      const auto& se = scan[i];
      if (se.cb == AnyCallbackCast(EndBlock<false>) || se.cb == AnyCallbackCast(EndBlock<true>) ||
          se.cb == AnyCallbackCast(HLEFunction) || se.cb == AnyCallbackCast(WriteBrokenBlockNPC))
        return false;
      if (se.pc == 0)
        continue;
      if (se.pc == target)
        return true;
      if (se.pc <= last || se.pc > target)
        return false;
      last = se.pc;
    }
    return false;
  };
  struct Region
  {
    u32 target;  // loops: the address of the back-branch (the loop's last instruction)
    u32 loaded0;
    u64 floaded0;
    bool is_loop = false;
    u32 head = 0;  // loops: the first instruction
  };
  // Loops inside the block: a taken conditional branch back to an earlier
  // instruction of straight-line code in this block. Instead of leaving the
  // block (and coming back through the dispatcher every iteration), the
  // region from the target to the branch becomes a WebAssembly loop.
  // head -> back-branch address (the outermost when several share a head).
  std::map<u32, u32> loop_heads;
  if (scan_ok && !branch_watch && (block.feature_flags & FEATURE_FLAG_PERFMON) == 0 &&
      WebGLDebugFlag("DOLPHIN_WASM_JIT_LOOPS", 1) != 0)
  {
    std::vector<std::pair<u32, u32>> cand;
    for (std::size_t j = 1; j < scan.size(); j++)
    {
      if (scan[j].cb != AnyCallbackCast(EndBlockIfTaken))
        continue;
      std::size_t k = j;
      while (k > 0 && scan[k - 1].pc == 0)
        k--;
      if (k == 0)
        continue;
      k--;  // the branch instruction
      const auto& bop = *reinterpret_cast<const InterpretOperands*>(scan[k].p + sizeof(AnyCallback));
      const UGeckoInstruction bi = bop.inst;
      if (bi.OPCD != 16 || bi.LK)
        continue;
      const u32 bpc = scan[k].pc;
      const u32 tgt = u32(SignExt16(s16(bi.BD << 2))) + (bi.AA ? 0 : bpc);
      const auto& eop = *reinterpret_cast<const EndBlockIfTakenOperands*>(scan[j].p + sizeof(AnyCallback));
      if (tgt >= bpc || tgt == block.effectiveAddress || eop.fallthrough_pc != bpc + 4)
        continue;
      // walk back: consecutive addresses down to the target, no block ends
      u32 expect = bpc;
      bool ok = false;
      for (std::size_t m = k + 1; m-- > 0;)
      {
        const auto& se = scan[m];
        if (se.cb == AnyCallbackCast(EndBlock<false>) || se.cb == AnyCallbackCast(EndBlock<true>) ||
            se.cb == AnyCallbackCast(HLEFunction) || se.cb == AnyCallbackCast(WriteBrokenBlockNPC) ||
            se.cb == AnyCallbackCast(CheckIdle))
          break;
        if (se.pc == 0)
          continue;
        if (se.pc != expect)
          break;
        if (se.pc == tgt)
        {
          ok = true;
          break;
        }
        expect -= 4;
      }
      if (ok)
        cand.push_back({tgt, bpc});
    }
    // keep properly nested loops (outermost first: earliest head, latest end)
    std::sort(cand.begin(), cand.end(), [](auto a, auto b) {
      return a.first != b.first ? a.first < b.first : a.second > b.second;
    });
    std::vector<std::pair<u32, u32>> kept;
    for (const auto& lc : cand)
    {
      if (loop_heads.count(lc.first))
        continue;  // another back-branch to the same head: it uses that loop
      bool nests = true;
      for (const auto& kl : kept)
        if (lc.first <= kl.second && lc.second > kl.second)  // overlaps without nesting
          nests = false;
      if (!nests)
        continue;
      kept.push_back(lc);
      loop_heads[lc.first] = lc.second;
    }
  }
  std::vector<Region> regions;
  u32 prev_pc = 0;
  UGeckoInstruction prev_inst{};
  auto close_region = [&] {
    const Region r = regions.back();
    regions.pop_back();
    // fall-through path: write back registers first loaded in here and changed
    const u32 spill = emitter.dirty & ~r.loaded0;
    for (u32 reg = 0; reg < 32; reg++)
    {
      if (!(spill & (1u << reg)))
        continue;
      c.I32ConstU(ppc);
      c.LocalGet(L_GPR0 + reg);
      c.I32Store(machine.gpr + 4 * reg);
    }
    // same for FPR halves first cached in here
    const u64 fspill = emitter.fdirty & ~r.floaded0;
    for (u32 b = 0; b < 64; b++)
    {
      if (!((fspill >> b) & 1))
        continue;
      c.I32ConstU(ppc);
      c.LocalGet(L_PS0 + b);
      c.F64Store(machine.ps + 8 * b);
    }
    c.End();
    emitter.loaded &= r.loaded0;
    emitter.dirty &= emitter.loaded;
    emitter.floaded &= r.floaded0;  // FPRs first cached in here: unknown after it
    emitter.fdirty &= emitter.floaded;
  };
  while (p < end)
  {
    const auto cb = *reinterpret_cast<const AnyCallback*>(p);
    const u8* payload = p + sizeof(AnyCallback);

    if (cb == AnyCallbackCast(Interpret<false>) || cb == AnyCallbackCast(Interpret<true>))
    {
      const auto& op = *reinterpret_cast<const InterpretOperands*>(payload);
      while (!regions.empty() && !regions.back().is_loop && regions.back().target == op.current_pc)
        close_region();
      // A loop starts here: registers are written back and forgotten, so
      // every iteration starts from the same state.
      if (const auto lh = loop_heads.find(op.current_pc); lh != loop_heads.end())
      {
        const u32 loop_end = lh->second;
        bool fits = true;  // everything open must end after the loop
        for (const auto& r : regions)
          if (r.is_loop ? r.target < loop_end : r.target <= loop_end)
            fits = false;
        if (fits)
        {
          emitter.Flush();
          emitter.Invalidate();
          c.Loop();
          regions.push_back({loop_end, 0, 0, true, op.current_pc});
          dolphin_wasm_jit_count_loop();
        }
      }
      prev_pc = op.current_pc;
      prev_inst = op.inst;
      if (cb == AnyCallbackCast(Interpret<true>))
      {
        c.I32ConstU(ppc);
        c.I32ConstU(op.current_pc);
        c.I32Store(off_pc);
        c.I32ConstU(ppc);
        c.I32ConstU(op.current_pc + 4);
        c.I32Store(off_npc);
      }
      // func(interpreter, inst): the instruction is passed by pointer in the
      // WebAssembly C ABI, and the operands hold a copy we can point at.
      const auto call_interpreter = [&] {
        c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(&op.interpreter)));
        c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(&op.inst)));
        c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(op.func)));
        c.CallIndirect(TYPE_V_II);
        // It may have written frD (on this path only): refresh that one.
        if (FPRWritten(op.inst))
          emitter.ReloadF(op.inst.FD);
      };
      // Cache the FPRs this instruction may touch, at its top level.
      if (s_fpr_cache)
        PrefetchFPRs(emitter, op.inst);
      if (!(mode >= 2 && EmitInline(emitter, op.inst, op.current_pc, branch_watch,
                                     call_interpreter)))
      {
        emitter.Flush();
        call_interpreter();
        emitter.Invalidate();
        dolphin_wasm_jit_note_fallback(PPCTables::GetInstructionName(op.inst, op.current_pc));
      }
      p = payload + sizeof(InterpretOperands);
      continue;
    }

    std::size_t size;
    if (cb == AnyCallbackCast(InterpretAndCheckExceptions<false>) ||
        cb == AnyCallbackCast(InterpretAndCheckExceptions<true>))
      size = sizeof(InterpretAndCheckExceptionsOperands);
    else if (cb == AnyCallbackCast(EndBlock<false>))
    {
      size = sizeof(EndBlockOperands<false>);
      if ((block.feature_flags & FEATURE_FLAG_PERFMON) == 0)
      {
        end_block_inline(*reinterpret_cast<const EndBlockOperands<false>*>(payload),
                         static_cast<u32>(regions.size()));
        p = payload + size;
        continue;
      }
    }
    else if (cb == AnyCallbackCast(EndBlock<true>))
      size = sizeof(EndBlockOperands<true>);
    else if (cb == AnyCallbackCast(EndBlockIfTaken))
    {
      size = sizeof(EndBlockIfTakenOperands);
      if ((block.feature_flags & FEATURE_FLAG_PERFMON) == 0)
      {
        const auto& op = *reinterpret_cast<const EndBlockIfTakenOperands*>(payload);
        const u32 target = prev_inst.OPCD == 16 && !prev_inst.LK ?
                               u32(SignExt16(s16(prev_inst.BD << 2))) +
                                   (prev_inst.AA ? 0 : prev_pc) :
                               0;
        // Back to the head of an enclosing loop: run another iteration if
        // the time slice allows, else leave the block like EndBlock.
        std::size_t li = regions.size();
        if (target && target < prev_pc && op.fallthrough_pc == prev_pc + 4)
          for (std::size_t r = regions.size(); r-- > 0;)
            if (regions[r].is_loop && regions[r].head == target)
            {
              li = r;
              break;
            }
        if (li < regions.size())
        {
          const u32 iter = (prev_pc - target) / 4 + 1;  // cycles charged per iteration
          c.I32ConstU(ppc);
          c.I32Load(machine.npc);
          c.I32ConstU(op.fallthrough_pc);
          c.I32Ne();
          c.If();
          c.I32ConstU(ppc);
          c.I32Load(machine.downcount);
          c.I32ConstU(iter);
          c.I32Sub();
          c.LocalTee(L_T);
          c.I32Const(0);
          c.I32GtS();
          c.If();
          c.I32ConstU(ppc);
          c.LocalGet(L_T);
          c.I32Store(machine.downcount);
          emitter.Flush(true);
          c.Br(2 + static_cast<u32>(regions.size() - 1 - li));
          c.End();
          end_block_inline({op.downcount, op.num_load_stores, op.num_fp_inst},
                           1 + static_cast<u32>(regions.size()), true);
          c.End();
          if (regions.back().is_loop && regions.back().target == prev_pc)
          {
            c.End();  // the loop
            regions.pop_back();
          }
          p = payload + size;
          continue;
        }
        if (!branch_watch && target > prev_pc && op.fallthrough_pc == prev_pc + 4 &&
            (regions.empty() || target <= regions.back().target) &&
            target_ahead(p, prev_pc, target))
        {
          // taken: npc != fall-through -> jump ahead within the block
          emitter.Flush(true);
          regions.push_back({target, emitter.loaded, emitter.floaded});
          c.Block();
          c.I32ConstU(ppc);
          c.I32Load(machine.npc);
          c.I32ConstU(op.fallthrough_pc);
          c.I32Ne();
          c.BrIf(0);
          p = payload + size;
          continue;
        }
        // taken: npc != fall-through -> leave the block like EndBlock
        c.I32ConstU(ppc);
        c.I32Load(machine.npc);
        c.I32ConstU(op.fallthrough_pc);
        c.I32Ne();
        c.If();
        end_block_inline({op.downcount, op.num_load_stores, op.num_fp_inst},
                         1 + static_cast<u32>(regions.size()), true);
        c.End();
        p = payload + size;
        continue;
      }
    }
    else if (cb == AnyCallbackCast(StartProfiledBlock))
      size = sizeof(StartProfiledBlockOperands);
    else if (cb == AnyCallbackCast(HLEFunction))
      size = sizeof(HLEFunctionOperands);
    else if (cb == AnyCallbackCast(WriteBrokenBlockNPC))
      size = sizeof(WriteBrokenBlockNPCOperands);
    else if (cb == AnyCallbackCast(CheckFPU) && s_inline_checkfpu)
    {
      // Inline: only when MSR.FP is clear does the callback run (it raises
      // the FPU-unavailable exception and ends the block). The common path
      // keeps every cached register, instead of flushing and dropping them
      // all around a call at the start of each block that uses the FPU.
      c.I32ConstU(ppc);
      c.I32Load(machine.msr);
      c.I32ConstU(1u << 13);  // MSR.FP
      c.I32And();
      c.I32Eqz();
      c.If();
      emitter.Flush(true);
      c.I32ConstU(ppc);
      c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(payload)));
      c.I32ConstU(static_cast<u32>(reinterpret_cast<uintptr_t>(cb)));
      c.CallIndirect(TYPE_I_II);
      c.Drop();
      c.I32Const(0);
      c.Return();
      c.End();
      p = payload + sizeof(CheckHaltOperands);
      continue;
    }
    else if (cb == AnyCallbackCast(CheckFPU) || cb == AnyCallbackCast(CheckBreakpoint))
      size = sizeof(CheckHaltOperands);
    else if (cb == AnyCallbackCast(CheckIdle))
      size = sizeof(CheckIdleOperands);
    else
    {
      WARN_LOG_FMT(DYNA_REC, "WebAssembly JIT: unknown callback in block {:08x}",
                   block.effectiveAddress);
      entry.calls = WASM_JIT_NEVER;
      return;
    }
    call_callback(cb, payload);
    p = payload + size;
  }

  while (!regions.empty())  // not expected: targets are checked to be ahead
  {
    if (regions.back().is_loop)
    {
      c.End();
      regions.pop_back();
      continue;
    }
    close_region();
  }
  c.End();        // loop
  c.I32Const(0);  // not reached: every block ends in EndBlock
  // Into the batch: installed with the next module (WasmBatchFlush). Until
  // then the block keeps running interpreted.
  WasmBatchItem item;
  item.entry = &entry;
  item.addr = block.effectiveAddress;
  item.code = std::move(c.bytes);
  s_wasm_batch_bytes += item.code.size();
  s_wasm_batch.push_back(std::move(item));
  entry.calls = WASM_JIT_PENDING;
  if (s_wasm_batch.size() >= WasmBatchMax() || s_wasm_batch_bytes >= WASM_BATCH_MAX_BYTES)
    WasmBatchFlush();
}

// Installs the waiting blocks as one module. One module per block made every
// jump between blocks a call into another module: V8 microbenchmark, 4096
// functions tail-calling in a pseudo-random walk, ~200 ns per call between
// separate modules vs ~90 ns in modules of 64 (~55 ns all in one); with 64
// functions the difference is small (that's why the first batching try,
// measured on a 64-function benchmark, showed nothing). Games run thousands
// of blocks.
void CachedInterpreter::WasmBatchFlush()
{
  using namespace WasmJit;
  if (s_wasm_batch.empty())
    return;
  std::vector<WasmBatchItem> batch;
  batch.swap(s_wasm_batch);
  s_wasm_batch_bytes = 0;
  s_wasm_batch_age = 0;
  auto install = [](WasmBatchItem* items, size_t n) -> bool {
    std::vector<const std::vector<u8>*> codes;
    std::vector<std::string> names;
    std::vector<const char*> name_ptrs;
    codes.reserve(n);
    names.reserve(n);
    for (size_t i = 0; i < n; i++)
    {
      codes.push_back(&items[i].code);
      names.push_back(fmt::format("ppc_{:08x}", items[i].addr));
    }
    for (const std::string& nm : names)
      name_ptrs.push_back(nm.c_str());
    const std::vector<u8> module = BuildModuleMulti(
        {{L_I32_COUNT, I32}, {L_I64_COUNT, I64}, {L_F64_COUNT, F64}}, codes, name_ptrs);
    if (n == 1)
      dolphin_wasm_jit_maybe_dump(module.data(), static_cast<int>(module.size()), items[0].addr);
    if (dolphin_wasm_jit_install(module.data(), static_cast<int>(module.size()),
                                 static_cast<int>(n), items[0].addr) != static_cast<int>(n))
    {
      return false;
    }
    for (size_t i = 0; i < n; i++)
    {
      const int slot = dolphin_wasm_jit_slot(static_cast<int>(i));
      items[i].entry->fn = static_cast<u32>(slot > 0 ? slot : 0);
      items[i].entry->calls = slot > 0 ? WASM_JIT_THRESHOLD : WASM_JIT_NEVER;
    }
    return true;
  };
  if (install(batch.data(), batch.size()))
    return;
  // A module that fails to compile fails as a whole: one at a time, so only
  // the bad block stays interpreted.
  for (WasmBatchItem& item : batch)
  {
    if (!install(&item, 1))
      item.entry->calls = WASM_JIT_NEVER;
  }
}

#endif  // __EMSCRIPTEN__

#ifdef __EMSCRIPTEN__
#include "Common/GekkoDisassembler.h"
#include "Core/Core.h"
#include "Core/PowerPC/MMU.h"
#include "Core/System.h"

// Console helper for profiling: a profile names compiled blocks ppc_<address>;
//   EJS_emulator.Module._dolphin_disasm(0x80123456, 40)
// prints that many PowerPC instructions from there.
extern "C" EMSCRIPTEN_KEEPALIVE void dolphin_disasm(u32 address, int count)
{
  Core::System& system = Core::System::GetInstance();
  Core::CPUThreadGuard guard(system);
  std::string out;
  for (int i = 0; i < count; i++)
  {
    const u32 a = address + 4 * i;
    const u32 op = PowerPC::MMU::HostRead_Instruction(guard, a);
    out += fmt::format("{:08x}  {:08x}  {}\n", a, op, Common::GekkoDisassembler::Disassemble(op, a));
  }
  dolphin_print_text(out.c_str());
}
#endif

#ifdef __EMSCRIPTEN__
bool WasmJitBlocksEnabled()
{
  return dolphin_wasm_jit_mode() != 0 && WebGLDebugFlag("DOLPHIN_WASM_JIT_LONGBLOCKS", 1) != 0;
}
#endif
