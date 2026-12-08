#pragma once

#include "util/types.hpp"

#ifdef __EMSCRIPTEN__

class spu_thread;

// Dynamic SPU -> WebAssembly SIMD (v128) JIT compiler for wasm32 workers.
// Compiles hot SPU basic blocks and tight loops directly into WebAssembly SIMD
// modules instantiated against Emscripten's shared wasmMemory and registered in
// the worker's wasmTable (requires -sALLOW_TABLE_GROWTH).
// Any unsupported or side-effecting opcode (channels, stop, sync, etc.) cleanly
// returns its PC to the C++ SPU interpreter.
namespace spu_wasm_jit
{
	// Signature of a JIT-compiled SPU block:
	//   gpr_ptr: pointer to spu_thread::gpr[0] (128 * 16 bytes)
	//   ls_ptr:  pointer to SPU 256 KiB Local Store
	// Returns the next SPU PC (masked to 0x3FFFC).
	using block_fn_t = u32(*)(void* gpr_ptr, void* ls_ptr);

	// Per-worker JIT cache (must be thread_local since wasmTable is per-worker).
	struct worker_cache;

	worker_cache* get_thread_cache();

	// Attempt to execute (or profile & compile) a JIT block at `pc`.
	// Returns true if a compiled block ran and updated `spu.pc`; false to fall back
	// to the C++ interpreter for this instruction.
	bool try_exec_block(worker_cache* cache, spu_thread& spu, const u8* ls_base);

	// Notify JIT caches that SPU Local Store memory may have been modified (e.g., DMA GET).
	void notify_ls_write();

	void set_enabled(bool enabled);
	u64 get_compiled_count();
	u64 get_exec_count();
	u64 get_fail_count();
}

#endif // __EMSCRIPTEN__
