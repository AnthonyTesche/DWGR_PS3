#pragma once

#include "util/types.hpp"

#ifdef __EMSCRIPTEN__

class ppu_thread;

// Dynamic PPU (PowerPC 64-bit) -> WebAssembly JIT compiler for wasm32 workers.
// Compiles hot PPU basic blocks and tight loops into WebAssembly modules using
// native i64/i32 instructions, instantiated against Emscripten's shared wasmMemory
// and registered in the worker's wasmTable (-sALLOW_TABLE_GROWTH).
// Any unsupported opcode (syscalls, reservations, MMIO, rare FP/VMX) cleanly
// returns its CIA to ppu_thread::exec_task() for exact interpreter execution.
namespace ppu_wasm_jit
{
	// Signature of a JIT-compiled PPU block:
	//   ppu_ptr: pointer to ppu_thread
	//   vm_base: vm::g_base_addr
	//   g_pages: vm::g_pages.data()
	// Returns the next PPU CIA (u32).
	using block_fn_t = u32(*)(void* ppu_ptr, void* vm_base, const void* g_pages);

	struct worker_cache;

	worker_cache* get_thread_cache();

	// Attempt to execute (or profile & compile) a JIT block at `ppu.cia`.
	// Returns true if a compiled block ran and updated `ppu.cia`; false to fall back
	// to the C++ PPU interpreter.
	bool try_exec_block(worker_cache* cache, ppu_thread& ppu, u8* vm_base);

	void set_enabled(bool enabled);
	u64 get_compiled_count();
	u64 get_exec_count();
	u64 get_fail_count();
	u64 get_miss_count();
}

#endif // __EMSCRIPTEN__
