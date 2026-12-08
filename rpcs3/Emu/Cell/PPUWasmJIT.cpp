#include "stdafx.h"
#include "PPUWasmJIT.h"

#ifdef __EMSCRIPTEN__

#include "PPUThread.h"
#include "Emu/Memory/vm.h"

namespace vm
{
	extern std::array<memory_page, 0x100000000ull / 4096ull> g_pages;
}

#include <emscripten/em_asm.h>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

namespace ppu_wasm_jit
{
namespace
{
	constexpr u32 kCacheSlots     = 65536u; // power of 2 direct-mapped hot table
	constexpr u32 kCacheMask      = kCacheSlots - 1u;
	constexpr u32 kHotThreshold   = 128u;
	constexpr u32 kMaxBlockInsns  = 64u;
	constexpr u32 kMaxLoopTrips   = 64u;
	constexpr u32 kMaxTableSlots  = 32768u;
	constexpr u32 kChainLimit     = 64u;

	std::atomic<bool> g_pjit_enabled{true};
	std::atomic<u64> g_pjit_compiled{0};
	std::atomic<u64> g_pjit_execs{0};
	std::atomic<u64> g_pjit_fails{0};
	std::atomic<u64> g_pjit_misses{0};

	// Precomputed ppu_thread field offsets (100% ABI-safe via offsetof).
	const u32 kOffGpr     = static_cast<u32>(offsetof(ppu_thread, gpr));
	const u32 kOffFpr     = static_cast<u32>(offsetof(ppu_thread, fpr));
	const u32 kOffCr      = static_cast<u32>(offsetof(ppu_thread, cr));
	const u32 kOffFpscrFl = static_cast<u32>(offsetof(ppu_thread, fpscr)) + 16u;
	const u32 kOffLr      = static_cast<u32>(offsetof(ppu_thread, lr));
	const u32 kOffCtr     = static_cast<u32>(offsetof(ppu_thread, ctr));
	const u32 kOffXerSo   = static_cast<u32>(offsetof(ppu_thread, xer)) + static_cast<u32>(offsetof(decltype(ppu_thread::xer), so));
	const u32 kOffXerCa   = static_cast<u32>(offsetof(ppu_thread, xer)) + static_cast<u32>(offsetof(decltype(ppu_thread::xer), ca));

	// Minimal WebAssembly binary builder for (i32 ppu, i32 vm_base, i32 g_pages) -> i32.
	// Locals:
	//   0: i32 ppu     (param)
	//   1: i32 vm_base (param)
	//   2: i32 g_pages (param)
	//   3: i32 trips   (loop counter)
	//   4: i32 ea      (effective address)
	//   5: i32 t32     (scratch i32)
	//   6: i64 t64_a   (scratch i64)
	//   7: i64 t64_b   (scratch i64)
	class WasmBuilder
	{
	public:
		std::vector<u8> body;

		void u8b(u8 v) { body.push_back(v); }

		void uleb(u32 v)
		{
			do
			{
				u8 b = static_cast<u8>(v & 0x7Fu);
				v >>= 7;
				if (v) b |= 0x80u;
				body.push_back(b);
			} while (v);
		}

		void sleb32(s32 v)
		{
			bool more = true;
			while (more)
			{
				u8 b = static_cast<u8>(v & 0x7Fu);
				v >>= 7;
				if ((v == 0 && (b & 0x40u) == 0) || (v == -1 && (b & 0x40u) != 0))
					more = false;
				else
					b |= 0x80u;
				body.push_back(b);
			}
		}

		void sleb64(s64 v)
		{
			bool more = true;
			while (more)
			{
				u8 b = static_cast<u8>(v & 0x7Fu);
				v >>= 7;
				if ((v == 0 && (b & 0x40u) == 0) || (v == -1 && (b & 0x40u) != 0))
					more = false;
				else
					b |= 0x80u;
				body.push_back(b);
			}
		}

		void local_get(u32 idx) { u8b(0x20); uleb(idx); }
		void local_set(u32 idx) { u8b(0x21); uleb(idx); }
		void local_tee(u32 idx) { u8b(0x22); uleb(idx); }
		void i32_const(s32 v)   { u8b(0x41); sleb32(v); }
		void i64_const(s64 v)   { u8b(0x42); sleb64(v); }

		void i32_load(u32 off)    { u8b(0x28); uleb(2); uleb(off); }
		void i64_load(u32 off)    { u8b(0x29); uleb(3); uleb(off); }
		void i32_load8_u(u32 off) { u8b(0x2D); uleb(0); uleb(off); }
		void i32_load16_u(u32 off){ u8b(0x2F); uleb(1); uleb(off); }
		void i32_store(u32 off)   { u8b(0x36); uleb(2); uleb(off); }
		void i64_store(u32 off)   { u8b(0x37); uleb(3); uleb(off); }
		void i32_store8(u32 off)  { u8b(0x3A); uleb(0); uleb(off); }
		void i32_store16(u32 off) { u8b(0x3B); uleb(1); uleb(off); }

		// Unaligned-safe loads/stores (align=0 hint) for guest RAM
		void guest_load8_u()  { u8b(0x2D); uleb(0); uleb(0); }
		void guest_load16_u() { u8b(0x2F); uleb(0); uleb(0); }
		void guest_load32()   { u8b(0x28); uleb(0); uleb(0); }
		void guest_load64()   { u8b(0x29); uleb(0); uleb(0); }
		void guest_store8()   { u8b(0x3A); uleb(0); uleb(0); }
		void guest_store16()  { u8b(0x3B); uleb(0); uleb(0); }
		void guest_store32()  { u8b(0x36); uleb(0); uleb(0); }
		void guest_store64()  { u8b(0x37); uleb(0); uleb(0); }

		void i32_eqz()   { u8b(0x45); }
		void i32_eq()    { u8b(0x46); }
		void i32_ne()    { u8b(0x47); }
		void i32_lt_s()  { u8b(0x48); }
		void i32_lt_u()  { u8b(0x49); }
		void i32_gt_s()  { u8b(0x4A); }
		void i32_gt_u()  { u8b(0x4B); }
		void i32_ge_u()  { u8b(0x4F); }
		void i32_clz()   { u8b(0x67); }
		void i32_add()   { u8b(0x6A); }
		void i32_sub()   { u8b(0x6B); }
		void i32_mul()   { u8b(0x6C); }
		void i32_and()   { u8b(0x71); }
		void i32_or()    { u8b(0x72); }
		void i32_xor()   { u8b(0x73); }
		void i32_shl()   { u8b(0x74); }
		void i32_shr_s() { u8b(0x75); }
		void i32_shr_u() { u8b(0x76); }
		void i32_rotl()  { u8b(0x77); }
		void i32_rotr()  { u8b(0x78); }

		void i64_eqz()   { u8b(0x50); }
		void i64_eq()    { u8b(0x51); }
		void i64_ne()    { u8b(0x52); }
		void i64_lt_s()  { u8b(0x53); }
		void i64_lt_u()  { u8b(0x54); }
		void i64_gt_s()  { u8b(0x55); }
		void i64_gt_u()  { u8b(0x56); }
		void i64_clz()   { u8b(0x79); }
		void i64_add()   { u8b(0x7C); }
		void i64_sub()   { u8b(0x7D); }
		void i64_mul()   { u8b(0x7E); }
		void i64_and()   { u8b(0x83); }
		void i64_or()    { u8b(0x84); }
		void i64_xor()   { u8b(0x85); }
		void i64_shl()   { u8b(0x86); }
		void i64_shr_s() { u8b(0x87); }
		void i64_shr_u() { u8b(0x88); }
		void i64_rotl()  { u8b(0x89); }

		void i32_wrap_i64()     { u8b(0xA7); }
		void i64_extend_i32_s() { u8b(0xAC); }
		void i64_extend_i32_u() { u8b(0xAD); }
		void i64_extend8_s()    { u8b(0xC2); }
		void i64_extend16_s()   { u8b(0xC3); }
		void i64_extend32_s()   { u8b(0xC4); }
		void ret()              { u8b(0x0F); }
		void select()           { u8b(0x1B); }

		// Floating-point Wasm opcodes
		void f64_load(u32 off)     { u8b(0x2B); uleb(3); uleb(off); }
		void f64_store(u32 off)    { u8b(0x39); uleb(3); uleb(off); }
		void f64_const_zero()      { u8b(0x44); for (int i = 0; i < 8; ++i) u8b(0x00); }
		void f64_eq()              { u8b(0x61); }
		void f64_ne()              { u8b(0x62); }
		void f64_lt()              { u8b(0x63); }
		void f64_gt()              { u8b(0x64); }
		void f64_ge()              { u8b(0x66); }
		void f64_abs()             { u8b(0x99); }
		void f64_neg()             { u8b(0x9A); }
		void f64_sqrt()            { u8b(0x9F); }
		void f64_add()             { u8b(0xA0); }
		void f64_sub()             { u8b(0xA1); }
		void f64_mul()             { u8b(0xA2); }
		void f64_div()             { u8b(0xA3); }
		void f32_demote_f64()      { u8b(0xB6); }
		void f64_promote_f32()     { u8b(0xBB); }
		void i32_reinterpret_f32() { u8b(0xBC); }
		void i64_reinterpret_f64() { u8b(0xBD); }
		void f32_reinterpret_i32() { u8b(0xBE); }
		void f64_reinterpret_i64() { u8b(0xBF); }

		void load_gpr(u32 r)  { local_get(0); i64_load(kOffGpr + r * 8u); }
		void begin_gpr()      { local_get(0); }
		void end_gpr(u32 r)   { i64_store(kOffGpr + r * 8u); }
		void load_fpr(u32 r)  { local_get(0); f64_load(kOffFpr + r * 8u); }
		void begin_fpr()      { local_get(0); }
		void end_fpr(u32 r)   { f64_store(kOffFpr + r * 8u); }
		void load_lr()        { local_get(0); i64_load(kOffLr); }
		void load_ctr()       { local_get(0); i64_load(kOffCtr); }

		// Emit CR0 update from i64 value in local 6 (signed 64-bit compare vs 0).
		void emit_cr0_from_local6()
		{
			// LT = (s64(t64_a) < 0)
			local_get(0); local_get(6); i64_const(0); i64_lt_s(); i32_store8(kOffCr + 0u);
			// GT = (s64(t64_a) > 0)
			local_get(0); local_get(6); i64_const(0); i64_gt_s(); i32_store8(kOffCr + 1u);
			// EQ = (t64_a == 0)
			local_get(0); local_get(6); i64_eqz(); i32_store8(kOffCr + 2u);
			// SO = xer.so
			local_get(0); local_get(0); i32_load8_u(kOffXerSo); i32_store8(kOffCr + 3u);
		}

		// Emit CR[bf] update from two i32 values (a in local 5, b on stack? Better: both in local 6/7 as i64).
		void emit_cr_cmp64(u32 bf, bool is_unsigned)
		{
			const u32 base = kOffCr + bf * 4u;
			local_get(0); local_get(6); local_get(7); if (is_unsigned) i64_lt_u(); else i64_lt_s(); i32_store8(base + 0u);
			local_get(0); local_get(6); local_get(7); if (is_unsigned) i64_gt_u(); else i64_gt_s(); i32_store8(base + 1u);
			local_get(0); local_get(6); local_get(7); i64_eq(); i32_store8(base + 2u);
			local_get(0); local_get(0); i32_load8_u(kOffXerSo); i32_store8(base + 3u);
		}

		// Byte-swap u16 in local 5 (returns swapped u16 on stack).
		void emit_bswap16_local5()
		{
			local_get(5); i32_const(8); i32_shr_u(); i32_const(0xFF); i32_and();
			local_get(5); i32_const(0xFF); i32_and(); i32_const(8); i32_shl();
			i32_or();
		}

		// Byte-swap u32 in local 5 (returns swapped u32 on stack).
		void emit_bswap32_local5()
		{
			local_get(5); i32_const(0x00FF00FF); i32_and(); i32_const(8); i32_rotr();
			local_get(5); i32_const(static_cast<s32>(0xFF00FF00u)); i32_and(); i32_const(8); i32_rotl();
			i32_or();
		}

		// Byte-swap u64 in local 6 (returns swapped u64 on stack).
		void emit_bswap64_local6()
		{
			// Swap low 32 -> high 32, high 32 -> low 32
			local_get(6); i32_wrap_i64(); local_set(5);
			emit_bswap32_local5();
			i64_extend_i32_u(); i64_const(32); i64_shl();
			local_get(6); i64_const(32); i64_shr_u(); i32_wrap_i64(); local_set(5);
			emit_bswap32_local5();
			i64_extend_i32_u();
			i64_or();
		}

		// Emit page-permission + alignment guard for `ea` (in local 4).
		// If unsafe (MMIO / unmapped / page_fault_notification / unaligned), returns `cur_pc` immediately.
		void emit_mem_guard(u32 cur_pc, u32 size, bool is_write)
		{
			constexpr u32 kMask = vm::page_allocated | vm::page_fault_notification;
			const u32 req_mask = kMask | (is_write ? vm::page_writable : vm::page_readable);
			const u32 req_val  = vm::page_allocated | (is_write ? vm::page_writable : vm::page_readable);

			// Range check: exclude >= 0xE0000000 for reads; for writes allow only < 0x40000000 or 0xD0000000..0xDFFFFFFF
			if (is_write)
			{
				// fail if (ea >= 0x40000000 && (ea - 0xD0000000) >= 0x10000000)
				local_get(4); i32_const(0x40000000); i32_ge_u();
				local_get(4); i32_const(static_cast<s32>(0xD0000000u)); i32_sub(); i32_const(0x10000000); i32_ge_u();
				i32_and();
			}
			else
			{
				local_get(4); i32_const(static_cast<s32>(0xE0000000u)); i32_ge_u();
			}

			// Alignment check (prevents page-boundary crossing!)
			if (size > 1u)
			{
				local_get(4); i32_const(static_cast<s32>(size - 1u)); i32_and(); i32_const(0); i32_ne();
				i32_or();
			}

			// Page flags check: (g_pages[ea >> 12] & req_mask) != req_val
			local_get(2); // g_pages
			local_get(4); i32_const(12); i32_shr_u();
			i32_add();
			i32_load8_u(0);
			i32_const(static_cast<s32>(req_mask)); i32_and();
			i32_const(static_cast<s32>(req_val)); i32_ne();
			i32_or();

			u8b(0x04); u8b(0x40); // if (unsafe) return cur_pc | 1 (signal interpreter fallback for 1 insn)
			i32_const(static_cast<s32>(cur_pc | 1u));
			ret();
			u8b(0x0B); // end if
		}

		std::vector<u8> finish_module() const
		{
			std::vector<u8> mod;
			mod.reserve(body.size() + 96);
			auto put_u8 = [&](u8 v) { mod.push_back(v); };
			auto put_uleb = [&](u32 v) {
				do { u8 b = static_cast<u8>(v & 0x7Fu); v >>= 7; if (v) b |= 0x80u; mod.push_back(b); } while (v);
			};
			auto put_sec = [&](u8 id, const std::vector<u8>& sec) {
				put_u8(id);
				put_uleb(static_cast<u32>(sec.size()));
				mod.insert(mod.end(), sec.begin(), sec.end());
			};

			static constexpr u8 kHdr[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
			mod.insert(mod.end(), kHdr, kHdr + 8);

			// Section 1: Type [(i32, i32, i32) -> i32]
			put_sec(1, {0x01, 0x60, 0x03, 0x7F, 0x7F, 0x7F, 0x01, 0x7F});

			// Section 2: Import env.memory (shared, min=1, max=65536)
			put_sec(2, {
				0x01,
				0x03, 'e','n','v',
				0x06, 'm','e','m','o','r','y',
				0x02, 0x03, 0x01, 0x80, 0x80, 0x04
			});

			// Section 3: Function [type 0]
			put_sec(3, {0x01, 0x00});

			// Section 7: Export "run" -> func 0
			put_sec(7, {0x01, 0x03, 'r','u','n', 0x00, 0x00});

			// Section 10: Code (locals: 3 x i32 [3,4,5], 2 x i64 [6,7], 2 x f64 [8,9])
			std::vector<u8> fn;
			fn.reserve(body.size() + 10);
			fn.push_back(0x03);
			fn.push_back(0x03); fn.push_back(0x7F); // locals 3,4,5: i32
			fn.push_back(0x02); fn.push_back(0x7E); // locals 6,7: i64
			fn.push_back(0x02); fn.push_back(0x7C); // locals 8,9: f64
			fn.insert(fn.end(), body.begin(), body.end());
			fn.push_back(0x0B);

			std::vector<u8> code_sec;
			code_sec.reserve(fn.size() + 8);
			code_sec.push_back(0x01);
			u32 fsz = static_cast<u32>(fn.size());
			do { u8 b = static_cast<u8>(fsz & 0x7Fu); fsz >>= 7; if (fsz) b |= 0x80u; code_sec.push_back(b); } while (fsz);
			code_sec.insert(code_sec.end(), fn.begin(), fn.end());
			put_sec(10, code_sec);
			return mod;
		}
	};

	// PowerPC 64-bit mask helper for rlwinm/rlwimi (32-bit mb..me, duplicated in low 32)
	u64 ppc_mask32(u32 mb, u32 me)
	{
		u32 m = 0;
		if (mb <= me)
		{
			for (u32 i = mb; i <= me; ++i) m |= (0x80000000u >> i);
		}
		else
		{
			for (u32 i = mb; i < 32u; ++i) m |= (0x80000000u >> i);
			for (u32 i = 0; i <= me; ++i) m |= (0x80000000u >> i);
		}
		return static_cast<u64>(m);
	}

	enum class EmitRes : u8 { Unsupported = 0, Continue = 1, TermExit = 2, LoopBack = 3 };

	EmitRes emit_ppc_insn(WasmBuilder& w, u32 start_pc, u32 pc, u32 raw, bool has_loop)
	{
		const u32 op = raw >> 26u;
		const u32 rd = (raw >> 21u) & 31u; // also rs / bo
		const u32 ra = (raw >> 16u) & 31u; // also bi
		const u32 rb = (raw >> 11u) & 31u; // also sh
		const s32 simm16 = static_cast<s16>(raw & 0xFFFFu);
		const u32 uimm16 = raw & 0xFFFFu;
		const bool rc = (raw & 1u) != 0u;

		auto store_rd_and_cr0 = [&](u32 dst, bool do_rc) {
			if (do_rc)
			{
				w.local_tee(6);
				w.end_gpr(dst);
				w.emit_cr0_from_local6();
			}
			else
			{
				w.end_gpr(dst);
			}
		};

		auto compute_ea_d = [&]() {
			if (ra == 0u)
			{
				w.i32_const(simm16);
			}
			else
			{
				w.load_gpr(ra);
				w.i32_wrap_i64();
				if (simm16 != 0) { w.i32_const(simm16); w.i32_add(); }
			}
			w.local_set(4);
		};

		auto compute_ea_x = [&]() {
			if (ra == 0u)
			{
				w.load_gpr(rb); w.i32_wrap_i64();
			}
			else
			{
				w.load_gpr(ra); w.i32_wrap_i64();
				w.load_gpr(rb); w.i32_wrap_i64();
				w.i32_add();
			}
			w.local_set(4);
		};

		switch (op)
		{
		case 7u: // MULLI
			w.begin_gpr();
			w.load_gpr(ra); w.i64_const(simm16); w.i64_mul();
			w.end_gpr(rd);
			return EmitRes::Continue;

		case 10u: // CMPLI (bf = rd >> 2, L = rd & 1)
		{
			const u32 bf = rd >> 2u;
			const bool is64 = (rd & 1u) != 0u;
			w.load_gpr(ra);
			if (!is64) { w.i32_wrap_i64(); w.i64_extend_i32_u(); }
			w.local_set(6);
			w.i64_const(static_cast<s64>(uimm16));
			w.local_set(7);
			w.emit_cr_cmp64(bf, true);
			return EmitRes::Continue;
		}

		case 11u: // CMPI
		{
			const u32 bf = rd >> 2u;
			const bool is64 = (rd & 1u) != 0u;
			w.load_gpr(ra);
			if (!is64) { w.i32_wrap_i64(); w.i64_extend_i32_s(); }
			w.local_set(6);
			w.i64_const(static_cast<s64>(simm16));
			w.local_set(7);
			w.emit_cr_cmp64(bf, false);
			return EmitRes::Continue;
		}

		case 14u: // ADDI
			w.begin_gpr();
			if (ra == 0u) w.i64_const(static_cast<s64>(simm16));
			else { w.load_gpr(ra); if (simm16 != 0) { w.i64_const(static_cast<s64>(simm16)); w.i64_add(); } }
			w.end_gpr(rd);
			return EmitRes::Continue;

		case 15u: // ADDIS
		{
			const s64 imm = static_cast<s64>(simm16) << 16;
			w.begin_gpr();
			if (ra == 0u) w.i64_const(imm);
			else { w.load_gpr(ra); if (imm != 0) { w.i64_const(imm); w.i64_add(); } }
			w.end_gpr(rd);
			return EmitRes::Continue;
		}

		case 16u: // BC / BCL
		{
			const u32 bo = rd;
			const u32 bi = ra;
			const bool aa = (raw & 2u) != 0u;
			const bool lk = (raw & 1u) != 0u;
			const s32 bd = static_cast<s16>(raw & 0xFFFCu);
			const u32 target = aa ? static_cast<u32>(bd) : (pc + static_cast<u32>(bd));
			const bool dec_ctr = ((bo & 4u) == 0u);
			const bool chk_cr  = ((bo & 16u) == 0u);

			if (dec_ctr)
			{
				w.local_get(0);
				w.load_ctr(); w.i64_const(1); w.i64_sub();
				w.local_tee(6);
				w.i64_store(kOffCtr);
				if (bo & 2u) w.local_get(6), w.i64_eqz();       // ctr == 0
				else         w.local_get(6), w.i64_const(0), w.i64_ne(); // ctr != 0
			}
			if (chk_cr)
			{
				w.local_get(0); w.i32_load8_u(kOffCr + bi);
				if ((bo & 8u) == 0u) w.i32_eqz(); // branch if CR[bi] == 0
				if (dec_ctr) w.i32_and();
			}
			if (!dec_ctr && !chk_cr)
			{
				if (lk) { w.local_get(0); w.i64_const(static_cast<s64>(pc + 4u)); w.i64_store(kOffLr); }
				if (has_loop && !lk && target == start_pc)
				{
					w.local_get(3); w.i32_const(1); w.i32_sub(); w.local_tee(3);
					w.u8b(0x0D); w.uleb(0); // br_if 0 (loop)
					w.i32_const(static_cast<s32>(target)); w.ret();
					return EmitRes::LoopBack;
				}
				w.i32_const(static_cast<s32>(target)); w.ret();
				return EmitRes::TermExit;
			}

			w.u8b(0x04); w.u8b(0x40); // if (taken)
			if (lk) { w.local_get(0); w.i64_const(static_cast<s64>(pc + 4u)); w.i64_store(kOffLr); }
			if (has_loop && !lk && target == start_pc)
			{
				w.local_get(3); w.i32_const(1); w.i32_sub(); w.local_tee(3);
				w.u8b(0x0D); w.uleb(1); // br_if 1 (loop)
				w.i32_const(static_cast<s32>(target)); w.ret();
			}
			else
			{
				w.i32_const(static_cast<s32>(target)); w.ret();
			}
			w.u8b(0x0B); // end if
			return (has_loop && !lk && target == start_pc) ? EmitRes::LoopBack : EmitRes::Continue;
		}

		case 18u: // B / BL
		{
			const bool aa = (raw & 2u) != 0u;
			const bool lk = (raw & 1u) != 0u;
			s32 li = static_cast<s32>(raw & 0x03FFFFFCu);
			if (li & 0x02000000) li |= static_cast<s32>(0xFC000000u);
			const u32 target = aa ? static_cast<u32>(li) : (pc + static_cast<u32>(li));
			if (lk) { w.local_get(0); w.i64_const(static_cast<s64>(pc + 4u)); w.i64_store(kOffLr); }
			if (has_loop && !lk && target == start_pc)
			{
				w.local_get(3); w.i32_const(1); w.i32_sub(); w.local_tee(3);
				w.u8b(0x0D); w.uleb(0); // br_if 0 (loop)
				w.i32_const(static_cast<s32>(target)); w.ret();
				return EmitRes::LoopBack;
			}
			w.i32_const(static_cast<s32>(target)); w.ret();
			return EmitRes::TermExit;
		}

		case 19u: // BCLR / BCCTR / CR logical ops
		{
			const u32 xo = (raw >> 1u) & 1023u;
			if (xo == 33u || xo == 129u || xo == 193u || xo == 225u ||
			    xo == 257u || xo == 289u || xo == 417u || xo == 449u)
			{
				w.local_get(0);
				w.local_get(0); w.i32_load8_u(kOffCr + ra);
				w.local_get(0); w.i32_load8_u(kOffCr + rb);
				switch (xo)
				{
				case 257u: w.i32_and(); break;                                       // CRAND
				case 449u: w.i32_or(); break;                                        // CROR
				case 193u: w.i32_xor(); break;                                       // CRXOR
				case 225u: w.i32_and(); w.i32_const(1); w.i32_xor(); break;          // CRNAND
				case 33u:  w.i32_or();  w.i32_const(1); w.i32_xor(); break;          // CRNOR
				case 289u: w.i32_xor(); w.i32_const(1); w.i32_xor(); break;          // CREQV
				case 129u: w.i32_const(1); w.i32_xor(); w.i32_and(); break;          // CRANDC
				case 417u: w.i32_const(1); w.i32_xor(); w.i32_or(); break;           // CRORC
				default: break;
				}
				w.i32_store8(kOffCr + rd);
				return EmitRes::Continue;
			}
			if (xo != 16u && xo != 528u) return EmitRes::Unsupported;
			const u32 bo = rd;
			const u32 bi = ra;
			const bool lk = (raw & 1u) != 0u;
			const bool dec_ctr = (xo == 16u) && ((bo & 4u) == 0u);
			const bool chk_cr  = ((bo & 16u) == 0u);

			if (dec_ctr)
			{
				w.local_get(0); w.load_ctr(); w.i64_const(1); w.i64_sub(); w.local_tee(6); w.i64_store(kOffCtr);
				if (bo & 2u) w.local_get(6), w.i64_eqz();
				else         w.local_get(6), w.i64_const(0), w.i64_ne();
			}
			if (chk_cr)
			{
				w.local_get(0); w.i32_load8_u(kOffCr + bi);
				if ((bo & 8u) == 0u) w.i32_eqz();
				if (dec_ctr) w.i32_and();
			}
			auto emit_jump_spr = [&]() {
				if (xo == 16u) w.load_lr(); else w.load_ctr();
				w.i32_wrap_i64(); w.i32_const(static_cast<s32>(0xFFFFFFFCu)); w.i32_and();
				w.local_set(5);
				if (lk) { w.local_get(0); w.i64_const(static_cast<s64>(pc + 4u)); w.i64_store(kOffLr); }
				w.local_get(5); w.ret();
			};
			if (!dec_ctr && !chk_cr)
			{
				emit_jump_spr();
				return EmitRes::TermExit;
			}
			w.u8b(0x04); w.u8b(0x40);
			emit_jump_spr();
			w.u8b(0x0B);
			return EmitRes::Continue;
		}

		case 20u: // RLWIMI
		{
			const u32 sh = rb;
			const u32 mb = (raw >> 6u) & 31u;
			const u32 me = (raw >> 1u) & 31u;
			const u64 mask = ppc_mask32(mb, me);
			w.begin_gpr();
			w.load_gpr(rd); w.i32_wrap_i64();
			if (sh != 0u) { w.i32_const(static_cast<s32>(sh)); w.i32_rotl(); }
			w.i64_extend_i32_u();
			w.i64_const(static_cast<s64>(mask)); w.i64_and();
			w.load_gpr(ra);
			w.i64_const(static_cast<s64>(~mask)); w.i64_and();
			w.i64_or();
			store_rd_and_cr0(ra, rc);
			return EmitRes::Continue;
		}

		case 21u: // RLWINM
		{
			const u32 sh = rb;
			const u32 mb = (raw >> 6u) & 31u;
			const u32 me = (raw >> 1u) & 31u;
			const u64 mask = ppc_mask32(mb, me);
			w.begin_gpr();
			w.load_gpr(rd); w.i32_wrap_i64();
			if (sh != 0u) { w.i32_const(static_cast<s32>(sh)); w.i32_rotl(); }
			w.i64_extend_i32_u();
			if (mask != 0xFFFFFFFFull) { w.i64_const(static_cast<s64>(mask)); w.i64_and(); }
			store_rd_and_cr0(ra, rc);
			return EmitRes::Continue;
		}

		case 24u: // ORI (nop when rd==0 && ra==0 && uimm16==0)
			if (rd == 0u && ra == 0u && uimm16 == 0u) return EmitRes::Continue;
			w.begin_gpr();
			w.load_gpr(rd);
			if (uimm16 != 0u) { w.i64_const(static_cast<s64>(uimm16)); w.i64_or(); }
			w.end_gpr(ra);
			return EmitRes::Continue;

		case 25u: // ORIS
			w.begin_gpr();
			w.load_gpr(rd);
			if (uimm16 != 0u) { w.i64_const(static_cast<s64>(uimm16) << 16); w.i64_or(); }
			w.end_gpr(ra);
			return EmitRes::Continue;

		case 26u: // XORI
			w.begin_gpr();
			w.load_gpr(rd);
			if (uimm16 != 0u) { w.i64_const(static_cast<s64>(uimm16)); w.i64_xor(); }
			w.end_gpr(ra);
			return EmitRes::Continue;

		case 27u: // XORIS
			w.begin_gpr();
			w.load_gpr(rd);
			if (uimm16 != 0u) { w.i64_const(static_cast<s64>(uimm16) << 16); w.i64_xor(); }
			w.end_gpr(ra);
			return EmitRes::Continue;

		case 28u: // ANDI.
			w.begin_gpr();
			w.load_gpr(rd); w.i64_const(static_cast<s64>(uimm16)); w.i64_and();
			store_rd_and_cr0(ra, true);
			return EmitRes::Continue;

		case 29u: // ANDIS.
			w.begin_gpr();
			w.load_gpr(rd); w.i64_const(static_cast<s64>(uimm16) << 16); w.i64_and();
			store_rd_and_cr0(ra, true);
			return EmitRes::Continue;

		case 30u: // RLDICL / RLDICR / RLDIC
		{
			const u32 xo = (raw >> 2u) & 7u;
			const u32 sh = rb | (((raw >> 1u) & 1u) << 5u);
			const u32 mb_me = ((raw >> 6u) & 31u) | (((raw >> 5u) & 1u) << 5u);
			if (xo == 0u) // RLDICL: rotl64(rs, sh) & (0xFFFFFFFFFFFFFFFF >> mb)
			{
				const u64 mask = (~0ull) >> mb_me;
				w.begin_gpr();
				w.load_gpr(rd);
				if (sh != 0u) { w.i64_const(static_cast<s64>(sh)); w.i64_rotl(); }
				if (mask != ~0ull) { w.i64_const(static_cast<s64>(mask)); w.i64_and(); }
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			}
			if (xo == 1u) // RLDICR: rotl64(rs, sh) & (0xFFFFFFFFFFFFFFFF << (63 - me))
			{
				const u64 mask = (~0ull) << (63u - mb_me);
				w.begin_gpr();
				w.load_gpr(rd);
				if (sh != 0u) { w.i64_const(static_cast<s64>(sh)); w.i64_rotl(); }
				if (mask != ~0ull) { w.i64_const(static_cast<s64>(mask)); w.i64_and(); }
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			}
			if (xo == 2u) // RLDIC
			{
				const u32 me = 63u - sh;
				const u64 mask = (mb_me <= me) ? (((~0ull) >> mb_me) & ((~0ull) << (63u - me))) : 0ull;
				w.begin_gpr();
				w.load_gpr(rd);
				if (sh != 0u) { w.i64_const(static_cast<s64>(sh)); w.i64_rotl(); }
				w.i64_const(static_cast<s64>(mask)); w.i64_and();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			}
			return EmitRes::Unsupported;
		}

		// Memory loads & stores (D-form)
		case 32u: // LWZ
		case 33u: // LWZU
			if (op == 33u && (ra == 0u || ra == rd)) return EmitRes::Unsupported;
			compute_ea_d();
			w.emit_mem_guard(pc, 4u, false);
			w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load32(); w.local_set(5);
			w.begin_gpr(); w.emit_bswap32_local5(); w.i64_extend_i32_u(); w.end_gpr(rd);
			if (op == 33u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 34u: // LBZ
		case 35u: // LBZU
			if (op == 35u && (ra == 0u || ra == rd)) return EmitRes::Unsupported;
			compute_ea_d();
			w.emit_mem_guard(pc, 1u, false);
			w.begin_gpr();
			w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load8_u(); w.i64_extend_i32_u();
			w.end_gpr(rd);
			if (op == 35u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 36u: // STW
		case 37u: // STWU
			if (op == 37u && ra == 0u) return EmitRes::Unsupported;
			compute_ea_d();
			w.emit_mem_guard(pc, 4u, true);
			w.load_gpr(rd); w.i32_wrap_i64(); w.local_set(5);
			w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap32_local5(); w.guest_store32();
			if (op == 37u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 38u: // STB
		case 39u: // STBU
			if (op == 39u && ra == 0u) return EmitRes::Unsupported;
			compute_ea_d();
			w.emit_mem_guard(pc, 1u, true);
			w.local_get(1); w.local_get(4); w.i32_add();
			w.load_gpr(rd); w.i32_wrap_i64(); w.guest_store8();
			if (op == 39u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 40u: // LHZ
		case 41u: // LHZU
		case 42u: // LHA
			if (op == 41u && (ra == 0u || ra == rd)) return EmitRes::Unsupported;
			compute_ea_d();
			w.emit_mem_guard(pc, 2u, false);
			w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load16_u(); w.local_set(5);
			w.begin_gpr();
			w.emit_bswap16_local5(); w.i64_extend_i32_u();
			if (op == 42u) w.i64_extend16_s();
			w.end_gpr(rd);
			if (op == 41u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 44u: // STH
		case 45u: // STHU
			if (op == 45u && ra == 0u) return EmitRes::Unsupported;
			compute_ea_d();
			w.emit_mem_guard(pc, 2u, true);
			w.load_gpr(rd); w.i32_wrap_i64(); w.local_set(5);
			w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap16_local5(); w.guest_store16();
			if (op == 45u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 58u: // LD / LDU / LWA
		{
			const u32 ds_op = raw & 3u;
			const s32 ds = static_cast<s16>(raw & 0xFFFCu);
			if (ds_op == 1u && (ra == 0u || ra == rd)) return EmitRes::Unsupported;
			if (ds_op == 3u) return EmitRes::Unsupported;
			if (ra == 0u) w.i32_const(ds);
			else { w.load_gpr(ra); w.i32_wrap_i64(); if (ds != 0) { w.i32_const(ds); w.i32_add(); } }
			w.local_set(4);
			if (ds_op == 2u) // LWA
			{
				w.emit_mem_guard(pc, 4u, false);
				w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load32(); w.local_set(5);
				w.begin_gpr(); w.emit_bswap32_local5(); w.i64_extend_i32_s(); w.end_gpr(rd);
			}
			else // LD / LDU
			{
				w.emit_mem_guard(pc, 8u, false);
				w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load64(); w.local_set(6);
				w.begin_gpr(); w.emit_bswap64_local6(); w.end_gpr(rd);
				if (ds_op == 1u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			}
			return EmitRes::Continue;
		}

		case 62u: // STD / STDU
		{
			const u32 ds_op = raw & 3u;
			if (ds_op > 1u) return EmitRes::Unsupported;
			if (ds_op == 1u && ra == 0u) return EmitRes::Unsupported;
			const s32 ds = static_cast<s16>(raw & 0xFFFCu);
			if (ra == 0u) w.i32_const(ds);
			else { w.load_gpr(ra); w.i32_wrap_i64(); if (ds != 0) { w.i32_const(ds); w.i32_add(); } }
			w.local_set(4);
			w.emit_mem_guard(pc, 8u, true);
			w.load_gpr(rd); w.local_set(6);
			w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap64_local6(); w.guest_store64();
			if (ds_op == 1u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;
		}

		case 31u: // Extended opcodes
		{
			const u32 xo = (raw >> 1u) & 1023u;
			switch (xo)
			{
			case 0u: // CMP
			case 32u: // CMPL
			{
				const u32 bf = rd >> 2u;
				const bool is64 = (rd & 1u) != 0u;
				const bool is_u = (xo == 32u);
				w.load_gpr(ra);
				if (!is64) { w.i32_wrap_i64(); if (is_u) w.i64_extend_i32_u(); else w.i64_extend_i32_s(); }
				w.local_set(6);
				w.load_gpr(rb);
				if (!is64) { w.i32_wrap_i64(); if (is_u) w.i64_extend_i32_u(); else w.i64_extend_i32_s(); }
				w.local_set(7);
				w.emit_cr_cmp64(bf, is_u);
				return EmitRes::Continue;
			}
			case 266u: // ADD
				w.begin_gpr(); w.load_gpr(ra); w.load_gpr(rb); w.i64_add();
				store_rd_and_cr0(rd, rc);
				return EmitRes::Continue;
			case 40u: // SUBF (rb - ra)
				w.begin_gpr(); w.load_gpr(rb); w.load_gpr(ra); w.i64_sub();
				store_rd_and_cr0(rd, rc);
				return EmitRes::Continue;
			case 104u: // NEG
				w.begin_gpr(); w.i64_const(0); w.load_gpr(ra); w.i64_sub();
				store_rd_and_cr0(rd, rc);
				return EmitRes::Continue;
			case 235u: // MULLW
				w.begin_gpr();
				w.load_gpr(ra); w.i32_wrap_i64(); w.i64_extend_i32_s();
				w.load_gpr(rb); w.i32_wrap_i64(); w.i64_extend_i32_s();
				w.i64_mul();
				store_rd_and_cr0(rd, rc);
				return EmitRes::Continue;
			case 233u: // MULLD
				w.begin_gpr(); w.load_gpr(ra); w.load_gpr(rb); w.i64_mul();
				store_rd_and_cr0(rd, rc);
				return EmitRes::Continue;
			case 28u: // AND
				w.begin_gpr(); w.load_gpr(rd); w.load_gpr(rb); w.i64_and();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 60u: // ANDC (rs & ~rb)
				w.begin_gpr(); w.load_gpr(rd); w.load_gpr(rb); w.i64_const(-1); w.i64_xor(); w.i64_and();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 444u: // OR (incl. MR when rd==rb)
				w.begin_gpr();
				if (rd == rb) w.load_gpr(rd);
				else { w.load_gpr(rd); w.load_gpr(rb); w.i64_or(); }
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 412u: // ORC (rs | ~rb)
				w.begin_gpr(); w.load_gpr(rd); w.load_gpr(rb); w.i64_const(-1); w.i64_xor(); w.i64_or();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 316u: // XOR
				w.begin_gpr(); w.load_gpr(rd); w.load_gpr(rb); w.i64_xor();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 124u: // NOR
				w.begin_gpr(); w.load_gpr(rd); w.load_gpr(rb); w.i64_or(); w.i64_const(-1); w.i64_xor();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 476u: // NAND
				w.begin_gpr(); w.load_gpr(rd); w.load_gpr(rb); w.i64_and(); w.i64_const(-1); w.i64_xor();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 284u: // EQV
				w.begin_gpr(); w.load_gpr(rd); w.load_gpr(rb); w.i64_xor(); w.i64_const(-1); w.i64_xor();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 954u: // EXTSB
				w.begin_gpr(); w.load_gpr(rd); w.i64_extend8_s();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 922u: // EXTSH
				w.begin_gpr(); w.load_gpr(rd); w.i64_extend16_s();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 986u: // EXTSW
				w.begin_gpr(); w.load_gpr(rd); w.i64_extend32_s();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 26u: // CNTLZW
				w.begin_gpr(); w.load_gpr(rd); w.i32_wrap_i64(); w.i32_clz(); w.i64_extend_i32_u();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 58u: // CNTLZD
				w.begin_gpr(); w.load_gpr(rd); w.i64_clz();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 339u: // MFSPR (LR=8, CTR=9)
			{
				const u32 spr = ((raw >> 16u) & 31u) | (((raw >> 11u) & 31u) << 5u);
				if (spr == 8u)      { w.begin_gpr(); w.load_lr(); w.end_gpr(rd); return EmitRes::Continue; }
				if (spr == 9u)      { w.begin_gpr(); w.load_ctr(); w.end_gpr(rd); return EmitRes::Continue; }
				return EmitRes::Unsupported;
			}
			case 467u: // MTSPR (LR=8, CTR=9)
			{
				const u32 spr = ((raw >> 16u) & 31u) | (((raw >> 11u) & 31u) << 5u);
				if (spr == 8u)      { w.local_get(0); w.load_gpr(rd); w.i64_store(kOffLr); return EmitRes::Continue; }
				if (spr == 9u)      { w.local_get(0); w.load_gpr(rd); w.i64_store(kOffCtr); return EmitRes::Continue; }
				return EmitRes::Unsupported;
			}
			// Indexed loads & stores
			case 23u: // LWZX
				compute_ea_x(); w.emit_mem_guard(pc, 4u, false);
				w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load32(); w.local_set(5);
				w.begin_gpr(); w.emit_bswap32_local5(); w.i64_extend_i32_u(); w.end_gpr(rd);
				return EmitRes::Continue;
			case 151u: // STWX
				compute_ea_x(); w.emit_mem_guard(pc, 4u, true);
				w.load_gpr(rd); w.i32_wrap_i64(); w.local_set(5);
				w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap32_local5(); w.guest_store32();
				return EmitRes::Continue;
			case 87u: // LBZX
				compute_ea_x(); w.emit_mem_guard(pc, 1u, false);
				w.begin_gpr(); w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load8_u(); w.i64_extend_i32_u(); w.end_gpr(rd);
				return EmitRes::Continue;
			case 215u: // STBX
				compute_ea_x(); w.emit_mem_guard(pc, 1u, true);
				w.local_get(1); w.local_get(4); w.i32_add(); w.load_gpr(rd); w.i32_wrap_i64(); w.guest_store8();
				return EmitRes::Continue;
			case 279u: // LHZX
				compute_ea_x(); w.emit_mem_guard(pc, 2u, false);
				w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load16_u(); w.local_set(5);
				w.begin_gpr(); w.emit_bswap16_local5(); w.i64_extend_i32_u(); w.end_gpr(rd);
				return EmitRes::Continue;
			case 407u: // STHX
				compute_ea_x(); w.emit_mem_guard(pc, 2u, true);
				w.load_gpr(rd); w.i32_wrap_i64(); w.local_set(5);
				w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap16_local5(); w.guest_store16();
				return EmitRes::Continue;
			case 21u: // LDX
				compute_ea_x(); w.emit_mem_guard(pc, 8u, false);
				w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load64(); w.local_set(6);
				w.begin_gpr(); w.emit_bswap64_local6(); w.end_gpr(rd);
				return EmitRes::Continue;
			case 149u: // STDX
				compute_ea_x(); w.emit_mem_guard(pc, 8u, true);
				w.load_gpr(rd); w.local_set(6);
				w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap64_local6(); w.guest_store64();
				return EmitRes::Continue;
			case 343u: // LHAX
				compute_ea_x(); w.emit_mem_guard(pc, 2u, false);
				w.begin_gpr(); w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load16_u();
				w.local_set(5); w.emit_bswap16_local5(); w.i64_extend_i32_u(); w.i64_extend16_s(); w.end_gpr(rd);
				return EmitRes::Continue;
			case 341u: // LWAX
				compute_ea_x(); w.emit_mem_guard(pc, 4u, false);
				w.begin_gpr(); w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load32();
				w.local_set(5); w.emit_bswap32_local5(); w.i64_extend_i32_s(); w.end_gpr(rd);
				return EmitRes::Continue;
			case 535u: // LFSX
				compute_ea_x(); w.emit_mem_guard(pc, 4u, false);
				w.begin_fpr(); w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load32();
				w.local_set(5); w.emit_bswap32_local5(); w.f32_reinterpret_i32(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 599u: // LFDX
				compute_ea_x(); w.emit_mem_guard(pc, 8u, false);
				w.begin_fpr(); w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load64();
				w.local_set(6); w.emit_bswap64_local6(); w.f64_reinterpret_i64(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 663u: // STFSX
				compute_ea_x(); w.emit_mem_guard(pc, 4u, true);
				w.load_fpr(rd); w.f32_demote_f64(); w.i32_reinterpret_f32(); w.local_set(5);
				w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap32_local5(); w.guest_store32();
				return EmitRes::Continue;
			case 727u: // STFDX
				compute_ea_x(); w.emit_mem_guard(pc, 8u, true);
				w.load_fpr(rd); w.i64_reinterpret_f64(); w.local_set(6);
				w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap64_local6(); w.guest_store64();
				return EmitRes::Continue;
			case 24u: // SLW
				w.begin_gpr();
				w.load_gpr(rd); w.load_gpr(rb); w.i64_const(0x3F); w.i64_and(); w.i64_shl();
				w.i64_const(0xFFFFFFFFLL); w.i64_and();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 536u: // SRW
				w.begin_gpr();
				w.load_gpr(rd); w.i64_const(0xFFFFFFFFLL); w.i64_and();
				w.load_gpr(rb); w.i64_const(0x3F); w.i64_and(); w.i64_shr_u();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 27u: // SLD
				w.begin_gpr();
				w.load_gpr(rd); w.load_gpr(rb); w.i64_shl();
				w.i64_const(0);
				w.load_gpr(rb); w.i32_wrap_i64(); w.i32_const(64); w.i32_and(); w.i32_eqz();
				w.select();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 539u: // SRD
				w.begin_gpr();
				w.load_gpr(rd); w.load_gpr(rb); w.i64_shr_u();
				w.i64_const(0);
				w.load_gpr(rb); w.i32_wrap_i64(); w.i32_const(64); w.i32_and(); w.i32_eqz();
				w.select();
				store_rd_and_cr0(ra, rc);
				return EmitRes::Continue;
			case 824u: // SRAWI (sh = rb)
			{
				const u32 sh = rb;
				w.load_gpr(rd); w.i32_wrap_i64(); w.local_set(5);
				w.begin_gpr();
				w.local_get(5);
				if (sh > 0u) { w.i32_const(static_cast<s32>(sh)); w.i32_shr_s(); }
				w.i64_extend_i32_s();
				store_rd_and_cr0(ra, rc);
				w.local_get(0);
				if (sh == 0u)
				{
					w.i32_const(0);
				}
				else
				{
					w.local_get(5); w.i32_const(0); w.i32_lt_s();
					w.local_get(5); w.i32_const(static_cast<s32>((1u << sh) - 1u)); w.i32_and(); w.i32_const(0); w.i32_ne();
					w.i32_and();
				}
				w.i32_store8(kOffXerCa);
				return EmitRes::Continue;
			}
			default:
				return EmitRes::Unsupported;
			}
		}

		case 48u: // LFS
		case 49u: // LFSU
			if (op == 49u && ra == 0u) return EmitRes::Unsupported;
			compute_ea_d(); w.emit_mem_guard(pc, 4u, false);
			w.begin_fpr(); w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load32();
			w.local_set(5); w.emit_bswap32_local5(); w.f32_reinterpret_i32(); w.f64_promote_f32(); w.end_fpr(rd);
			if (op == 49u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 50u: // LFD
		case 51u: // LFDU
			if (op == 51u && ra == 0u) return EmitRes::Unsupported;
			compute_ea_d(); w.emit_mem_guard(pc, 8u, false);
			w.begin_fpr(); w.local_get(1); w.local_get(4); w.i32_add(); w.guest_load64();
			w.local_set(6); w.emit_bswap64_local6(); w.f64_reinterpret_i64(); w.end_fpr(rd);
			if (op == 51u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 52u: // STFS
		case 53u: // STFSU
			if (op == 53u && ra == 0u) return EmitRes::Unsupported;
			compute_ea_d(); w.emit_mem_guard(pc, 4u, true);
			w.load_fpr(rd); w.f32_demote_f64(); w.i32_reinterpret_f32(); w.local_set(5);
			w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap32_local5(); w.guest_store32();
			if (op == 53u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 54u: // STFD
		case 55u: // STFDU
			if (op == 55u && ra == 0u) return EmitRes::Unsupported;
			compute_ea_d(); w.emit_mem_guard(pc, 8u, true);
			w.load_fpr(rd); w.i64_reinterpret_f64(); w.local_set(6);
			w.local_get(1); w.local_get(4); w.i32_add(); w.emit_bswap64_local6(); w.guest_store64();
			if (op == 55u) { w.begin_gpr(); w.local_get(4); w.i64_extend_i32_u(); w.end_gpr(ra); }
			return EmitRes::Continue;

		case 59u: // Single-precision FP arithmetic (rc == 0)
		{
			if (rc) return EmitRes::Unsupported;
			const u32 xo5 = (raw >> 1u) & 31u;
			const u32 frc = (raw >> 6u) & 31u;
			switch (xo5)
			{
			case 18u: // FDIVS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(rb); w.f64_div(); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 20u: // FSUBS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(rb); w.f64_sub(); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 21u: // FADDS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(rb); w.f64_add(); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 22u: // FSQRTS
				w.begin_fpr(); w.load_fpr(rb); w.f64_sqrt(); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 25u: // FMULS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 28u: // FMSUBS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_sub(); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 29u: // FMADDS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_add(); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 30u: // FNMSUBS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_sub(); w.f32_demote_f64(); w.f64_promote_f32(); w.f64_neg(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 31u: // FNMADDS
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_add(); w.f32_demote_f64(); w.f64_promote_f32(); w.f64_neg(); w.end_fpr(rd);
				return EmitRes::Continue;
			default:
				return EmitRes::Unsupported;
			}
		}

		case 63u: // Double-precision FP arithmetic & compares
		{
			const u32 xo10 = (raw >> 1u) & 1023u;
			if (xo10 == 0u || xo10 == 32u) // FCMPU / FCMPO
			{
				const u32 bf = rd >> 2u;
				const u32 cr_base = kOffCr + bf * 4u;
				w.load_fpr(ra); w.local_set(8);
				w.load_fpr(rb); w.local_set(9);
				// LT
				w.local_get(8); w.local_get(9); w.f64_lt(); w.local_set(5);
				w.local_get(0); w.local_get(5); w.i32_store8(cr_base + 0u);
				w.local_get(0); w.local_get(5); w.i32_store8(kOffFpscrFl + 0u);
				// GT
				w.local_get(8); w.local_get(9); w.f64_gt(); w.local_set(5);
				w.local_get(0); w.local_get(5); w.i32_store8(cr_base + 1u);
				w.local_get(0); w.local_get(5); w.i32_store8(kOffFpscrFl + 1u);
				// EQ
				w.local_get(8); w.local_get(9); w.f64_eq(); w.local_set(5);
				w.local_get(0); w.local_get(5); w.i32_store8(cr_base + 2u);
				w.local_get(0); w.local_get(5); w.i32_store8(kOffFpscrFl + 2u);
				// UN (NaN)
				w.local_get(8); w.local_get(8); w.f64_ne();
				w.local_get(9); w.local_get(9); w.f64_ne();
				w.i32_or(); w.local_set(5);
				w.local_get(0); w.local_get(5); w.i32_store8(cr_base + 3u);
				w.local_get(0); w.local_get(5); w.i32_store8(kOffFpscrFl + 3u);
				return EmitRes::Continue;
			}
			if (rc) return EmitRes::Unsupported;
			switch (xo10)
			{
			case 12u: // FRSP
				w.begin_fpr(); w.load_fpr(rb); w.f32_demote_f64(); w.f64_promote_f32(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 40u: // FNEG
				w.begin_fpr(); w.load_fpr(rb); w.f64_neg(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 72u: // FMR
				w.begin_fpr(); w.load_fpr(rb); w.end_fpr(rd);
				return EmitRes::Continue;
			case 136u: // FNABS
				w.begin_fpr(); w.load_fpr(rb); w.f64_abs(); w.f64_neg(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 264u: // FABS
				w.begin_fpr(); w.load_fpr(rb); w.f64_abs(); w.end_fpr(rd);
				return EmitRes::Continue;
			default:
				break;
			}
			const u32 xo5 = xo10 & 31u;
			const u32 frc = (raw >> 6u) & 31u;
			switch (xo5)
			{
			case 18u: // FDIV
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(rb); w.f64_div(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 20u: // FSUB
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(rb); w.f64_sub(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 21u: // FADD
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(rb); w.f64_add(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 22u: // FSQRT
				w.begin_fpr(); w.load_fpr(rb); w.f64_sqrt(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 23u: // FSEL
				w.begin_fpr();
				w.load_fpr(frc); w.load_fpr(rb);
				w.load_fpr(ra); w.f64_const_zero(); w.f64_ge();
				w.select();
				w.end_fpr(rd);
				return EmitRes::Continue;
			case 25u: // FMUL
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 28u: // FMSUB
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_sub(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 29u: // FMADD
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_add(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 30u: // FNMSUB
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_sub(); w.f64_neg(); w.end_fpr(rd);
				return EmitRes::Continue;
			case 31u: // FNMADD
				w.begin_fpr(); w.load_fpr(ra); w.load_fpr(frc); w.f64_mul(); w.load_fpr(rb); w.f64_add(); w.f64_neg(); w.end_fpr(rd);
				return EmitRes::Continue;
			default:
				return EmitRes::Unsupported;
			}
		}

		default:
			return EmitRes::Unsupported;
		}
	}

	int compile_ppu_wasm_js(const u8* bytes, u32 len, int reuse_slot)
	{
		return EM_ASM_INT({
			try {
				var buf = HEAPU8.slice($0, $0 + $1);
				var mod = new WebAssembly.Module(buf);
				var inst = new WebAssembly.Instance(mod, { env: { memory: wasmMemory } });
				var fn = inst.exports.run;
				if (!fn) return 0;
				var slot = $2;
				if (slot <= 0) {
					slot = wasmTable.grow(1);
				}
				wasmTable.set(slot, fn);
				return slot;
			} catch (e) {
				if (!self.__ppuJitErrLogged) {
					self.__ppuJitErrLogged = true;
					console.error('[PPUWasmJIT] compile/instantiate failed:', e);
				}
				return 0;
			}
		}, bytes, len, reuse_slot);
	}

	struct BlockEntry
	{
		u32 cia = 0;
		block_fn_t fn = nullptr;
		u16 hits = 0;
		bool failed = false;
	};
} // namespace

struct worker_cache
{
	struct RingSlot
	{
		int table_slot = 0;
		u32 cache_idx = 0;
	};

	std::vector<BlockEntry> slots;
	std::vector<RingSlot> ring;
	u32 ring_pos = 0;
	u32 local_execs = 0;
	u32 local_misses = 0;

	worker_cache()
	{
		slots.resize(kCacheSlots);
		ring.reserve(kMaxTableSlots);
	}
};

worker_cache* get_thread_cache()
{
	static thread_local worker_cache s_cache;
	return &s_cache;
}

bool try_exec_block(worker_cache* cache, ppu_thread& ppu, u8* vm_base)
{
	if (!cache || !g_pjit_enabled.load(std::memory_order_relaxed)) return false;
	u32 start_pc = ppu.cia;
	// Only JIT normal executable PPU code (skip HLE trampolines / low null region)
	if (start_pc < 0x10000u || start_pc >= 0x40000000u) return false;

	const u32 idx = ((start_pc >> 2u) ^ (start_pc >> 16u)) & kCacheMask;
	BlockEntry& e = cache->slots[idx];

	if (e.cia == start_pc) [[likely]]
	{
		if (e.fn) [[likely]]
		{
			const void* const pages = vm::g_pages.data();
			block_fn_t cur_fn = e.fn;
			u32 ran = 0;
			for (;;)
			{
				if ((++cache->local_execs & 0xFFFFu) == 0u) [[unlikely]]
				{
					g_pjit_execs.fetch_add(65536u, std::memory_order_relaxed);
				}
				const u32 ret_pc = cur_fn(&ppu, vm_base, pages);
				const u32 next_pc = ret_pc & ~3u;
				ppu.cia = next_pc;
				if ((ret_pc & 1u) != 0u) [[unlikely]]
				{
					// Bailout on mem-guard: let interpreter execute this 1 instruction
					return false;
				}
				if (++ran >= kChainLimit) [[unlikely]]
				{
					return true;
				}
				if (next_pc < 0x10000u || next_pc >= 0x40000000u) [[unlikely]]
				{
					return true;
				}
				const BlockEntry& ne = cache->slots[((next_pc >> 2u) ^ (next_pc >> 16u)) & kCacheMask];
				if (ne.cia != next_pc || !ne.fn)
				{
					return true;
				}
				cur_fn = ne.fn;
			}
		}
		if ((++cache->local_misses & 0xFFFFu) == 0u) [[unlikely]]
		{
			g_pjit_misses.fetch_add(65536u, std::memory_order_relaxed);
		}
		if (e.failed) return false;
		if (++e.hits < kHotThreshold) return false;
	}
	else
	{
		if ((++cache->local_misses & 0xFFFFu) == 0u) [[unlikely]]
		{
			g_pjit_misses.fetch_add(65536u, std::memory_order_relaxed);
		}
		// Collision or cold slot: only evict if slot isn't already a compiled hot block
		if (e.fn) return false;
		e.cia = start_pc;
		e.hits = 1u;
		e.failed = false;
		return false;
	}

	// Pre-scan for self-loop back to start_pc
	bool has_loop = false;
	WasmBuilder probe;
	u32 scan_len = 0;
	for (u32 i = 0; i < kMaxBlockInsns; ++i)
	{
		const u32 pc = start_pc + i * 4u;
		if (!vm::check_addr(pc, vm::page_executable)) break;
		const u32 raw = reinterpret_cast<const be_t<u32>*>(vm_base + u64{pc})->value();
		const u32 op = raw >> 26u;
		if (op == 16u && (raw & 1u) == 0u) // BC (not BCL)
		{
			const bool aa = (raw & 2u) != 0u;
			const s32 bd = static_cast<s16>(raw & 0xFFFCu);
			const u32 tgt = aa ? static_cast<u32>(bd) : (pc + static_cast<u32>(bd));
			if (tgt == start_pc) has_loop = true;
		}
		else if (op == 18u && (raw & 1u) == 0u) // B (not BL)
		{
			const bool aa = (raw & 2u) != 0u;
			s32 li = static_cast<s32>(raw & 0x03FFFFFCu);
			if (li & 0x02000000) li |= static_cast<s32>(0xFC000000u);
			const u32 tgt = aa ? static_cast<u32>(li) : (pc + static_cast<u32>(li));
			if (tgt == start_pc) has_loop = true;
		}
		const EmitRes r = emit_ppc_insn(probe, start_pc, pc, raw, false);
		if (r == EmitRes::Unsupported) break;
		scan_len = i + 1u;
		if (r == EmitRes::TermExit) break;
	}

	if (scan_len < 3u)
	{
		e.failed = true;
		return false;
	}

	// Emit final Wasm body
	WasmBuilder body_builder;
	bool terminated = false;
	u32 emitted = 0;
	for (u32 i = 0; i < scan_len; ++i)
	{
		const u32 pc = start_pc + i * 4u;
		const u32 raw = reinterpret_cast<const be_t<u32>*>(vm_base + u64{pc})->value();
		const EmitRes r = emit_ppc_insn(body_builder, start_pc, pc, raw, has_loop);
		if (r == EmitRes::Unsupported) break;
		++emitted;
		if (r == EmitRes::TermExit || (r == EmitRes::LoopBack && (raw >> 26u) == 18u))
		{
			terminated = true;
			break;
		}
	}

	if (emitted < 3u)
	{
		e.failed = true;
		return false;
	}

	WasmBuilder full;
	if (has_loop)
	{
		full.i32_const(static_cast<s32>(kMaxLoopTrips));
		full.local_set(3);
		full.u8b(0x03); full.u8b(0x40); // loop (void)
	}
	full.body.insert(full.body.end(), body_builder.body.begin(), body_builder.body.end());
	if (has_loop)
	{
		full.u8b(0x0B); // end loop
	}
	if (!terminated)
	{
		full.i32_const(static_cast<s32>(start_pc + emitted * 4u));
	}
	else if (has_loop)
	{
		full.i32_const(static_cast<s32>(start_pc));
	}

	const auto mod_bytes = full.finish_module();

	int reuse_slot = 0;
	u32 evicted_ring_idx = kMaxTableSlots;
	if (cache->ring.size() >= kMaxTableSlots)
	{
		evicted_ring_idx = cache->ring_pos;
		const auto& old_r = cache->ring[evicted_ring_idx];
		reuse_slot = old_r.table_slot;
		auto& old_e = cache->slots[old_r.cache_idx];
		old_e.fn = nullptr;
		old_e.cia = 0;
		old_e.hits = 0;
		cache->ring_pos = (cache->ring_pos + 1u) % kMaxTableSlots;
	}

	const int tbl_idx = compile_ppu_wasm_js(mod_bytes.data(), static_cast<u32>(mod_bytes.size()), reuse_slot);
	if (tbl_idx <= 0)
	{
		g_pjit_fails.fetch_add(1, std::memory_order_relaxed);
		e.failed = true;
		return false;
	}

	g_pjit_compiled.fetch_add(1, std::memory_order_relaxed);
	e.fn = reinterpret_cast<block_fn_t>(static_cast<uintptr_t>(tbl_idx));
	if (evicted_ring_idx < kMaxTableSlots)
	{
		cache->ring[evicted_ring_idx] = worker_cache::RingSlot{tbl_idx, idx};
	}
	else
	{
		cache->ring.push_back(worker_cache::RingSlot{tbl_idx, idx});
	}

	const u32 ret_pc = e.fn(&ppu, vm_base, vm::g_pages.data());
	ppu.cia = ret_pc & ~3u;
	return (ret_pc & 1u) == 0u;
}

void set_enabled(bool enabled) { g_pjit_enabled.store(enabled, std::memory_order_relaxed); }
u64 get_compiled_count() { return g_pjit_compiled.load(std::memory_order_relaxed); }
u64 get_exec_count()     { return g_pjit_execs.load(std::memory_order_relaxed); }
u64 get_fail_count()     { return g_pjit_fails.load(std::memory_order_relaxed); }
u64 get_miss_count()     { return g_pjit_misses.load(std::memory_order_relaxed); }

} // namespace ppu_wasm_jit

#endif // __EMSCRIPTEN__
