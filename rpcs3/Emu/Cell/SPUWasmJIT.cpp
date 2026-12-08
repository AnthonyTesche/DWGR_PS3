#include "stdafx.h"
#include "SPUWasmJIT.h"

#ifdef __EMSCRIPTEN__

#include "SPUThread.h"
#include "SPUOpcodes.h"
#include "Emu/Cell/SPUAnalyser.h"

#include <emscripten/em_asm.h>
#include <array>
#include <atomic>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace spu_wasm_jit
{
namespace
{
	std::atomic<bool> g_sjit_enabled{true};
	std::atomic<u64> g_jit_compiled{0};
	std::atomic<u64> g_jit_execs{0};
	std::atomic<u64> g_jit_fails{0};
	std::atomic<u64> g_ls_write_gen{1};

	u64 hash_ls_block(const u8* ls_base, u32 start_pc, u32 len_words)
	{
		u64 h = 14695981039346656037ull;
		for (u32 i = 0; i < len_words; ++i)
		{
			const u32 w = *reinterpret_cast<const be_t<u32>*>(ls_base + ((start_pc + (i << 2u)) & 0x3FFFCu));
			h ^= static_cast<u64>(w);
			h *= 1099511628211ull;
		}
		return h;
	}
	constexpr u32 kLsWords = 0x40000u / 4u;
	constexpr u32 kHotThreshold = 32u;
	constexpr u32 kMaxBlockInsns = 64u;
	constexpr u32 kMaxLoopTrips = 64u;
	constexpr u32 kMaxTableSlots = 1024u;

	// Lightweight WebAssembly binary builder for a single (i32 gpr, i32 ls) -> i32 function.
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

		void sleb(s32 v)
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

		// Locals:
		//   0: i32 gpr (param)
		//   1: i32 ls  (param)
		//   2: i32 trips (loop trip counter)
		//   3: i32 tmp0
		//   4: v128 bswap_mask ([15,14,...,0])
		void local_get(u32 idx) { u8b(0x20); uleb(idx); }
		void local_set(u32 idx) { u8b(0x21); uleb(idx); }
		void local_tee(u32 idx) { u8b(0x22); uleb(idx); }
		void i32_const(s32 v)   { u8b(0x41); sleb(v); }
		void i32_eqz()          { u8b(0x45); }
		void i32_ne()           { u8b(0x47); }
		void i32_add()          { u8b(0x6A); }
		void i32_sub()          { u8b(0x6B); }
		void i32_and()          { u8b(0x71); }
		void i32_load(u32 off)  { u8b(0x28); uleb(2); uleb(off); }
		void i32_load16_u(u32 off) { u8b(0x2F); uleb(1); uleb(off); }
		void ret()              { u8b(0x0F); }

		void simd_op(u32 op)    { u8b(0xFD); uleb(op); }
		void v128_load(u32 align, u32 off)  { simd_op(0x00); uleb(align); uleb(off); }
		void v128_store(u32 align, u32 off) { simd_op(0x0B); uleb(align); uleb(off); }

		void v128_const_bytes(const u8 b[16])
		{
			simd_op(0x0C);
			body.insert(body.end(), b, b + 16);
		}

		void v128_const_u32x4(u32 w0, u32 w1, u32 w2, u32 w3)
		{
			u8 b[16];
			std::memcpy(b + 0,  &w0, 4);
			std::memcpy(b + 4,  &w1, 4);
			std::memcpy(b + 8,  &w2, 4);
			std::memcpy(b + 12, &w3, 4);
			v128_const_bytes(b);
		}

		void v128_splat_u32(u32 w) { v128_const_u32x4(w, w, w, w); }

		void load_gpr(u32 r)
		{
			local_get(0);
			v128_load(4, r * 16u);
		}

		void load_gpr_pref_u32(u32 r)
		{
			local_get(0);
			i32_load(r * 16u + 12u);
		}

		void load_gpr_pref_u16(u32 r)
		{
			local_get(0);
			i32_load16_u(r * 16u + 12u);
		}

		void begin_store_gpr()
		{
			local_get(0);
		}

		void end_store_gpr(u32 r)
		{
			v128_store(4, r * 16u);
		}

		void emit_bswap128()
		{
			local_get(4);
			simd_op(0x0E); // i8x16.swizzle
		}

		void emit_init_bswap_mask()
		{
			static constexpr u8 kRev[16] = {15,14,13,12,11,10,9,8,7,6,5,4,3,2,1,0};
			v128_const_bytes(kRev);
			local_set(4);
		}

		// Finalize into a complete valid WebAssembly module importing shared env.memory.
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

			// Magic + version
			static constexpr u8 kHdr[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
			mod.insert(mod.end(), kHdr, kHdr + 8);

			// Section 1: Type [(i32, i32) -> i32]
			put_sec(1, {0x01, 0x60, 0x02, 0x7F, 0x7F, 0x01, 0x7F});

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

			// Section 10: Code (locals: 2 x i32, 1 x v128)
			std::vector<u8> fn;
			fn.reserve(body.size() + 8);
			fn.push_back(0x02);       // 2 local groups
			fn.push_back(0x02); fn.push_back(0x7F); // local 2, 3: i32
			fn.push_back(0x01); fn.push_back(0x7B); // local 4: v128
			fn.insert(fn.end(), body.begin(), body.end());
			fn.push_back(0x0B);       // end func

			std::vector<u8> code_sec;
			code_sec.reserve(fn.size() + 8);
			code_sec.push_back(0x01); // 1 function body
			u32 fsz = static_cast<u32>(fn.size());
			do { u8 b = static_cast<u8>(fsz & 0x7Fu); fsz >>= 7; if (fsz) b |= 0x80u; code_sec.push_back(b); } while (fsz);
			code_sec.insert(code_sec.end(), fn.begin(), fn.end());
			put_sec(10, code_sec);
			return mod;
		}
	};

	enum class EmitResult : u8
	{
		Unsupported = 0,
		Continue    = 1, // straight-line instruction emitted
		TermExit    = 2, // unconditional terminator emitted (returned next pc)
		LoopBack    = 3, // conditional/unconditional branch back to start_pc emitted
	};

	struct EmitCtx
	{
		WasmBuilder& w;
		u32 start_pc;
		u32 pc;
		bool has_loop;
		bool need_bswap;
	};

	// Emit a conditional branch: if cond_is_zero (i32 on stack == 0 or != 0), jump to target.
	// If target == start_pc and has_loop is true, decrements trips and br 0 (back to loop header).
	EmitResult emit_cond_branch(EmitCtx& c, u32 target, bool jump_if_nz)
	{
		if (jump_if_nz)
		{
			c.w.u8b(0x04); c.w.u8b(0x40); // if (void) [non-zero]
		}
		else
		{
			c.w.i32_eqz();
			c.w.u8b(0x04); c.w.u8b(0x40); // if (void) [zero]
		}

		if (c.has_loop && target == c.start_pc)
		{
			// trips = trips - 1; if (trips != 0) br 1 (loop); else return start_pc;
			c.w.local_get(2);
			c.w.i32_const(1);
			c.w.i32_sub();
			c.w.local_tee(2);
			c.w.u8b(0x0D); c.w.uleb(1); // br_if 1 (to enclosing loop!)
			c.w.i32_const(static_cast<s32>(target));
			c.w.ret();
		}
		else
		{
			c.w.i32_const(static_cast<s32>(target));
			c.w.ret();
		}
		c.w.u8b(0x0B); // end if
		return (c.has_loop && target == c.start_pc) ? EmitResult::LoopBack : EmitResult::Continue;
	}

	// Emit a single SPU opcode using RPCS3's exact spu_decoder table.
	struct SPUWasmOps
	{
		using fn_t = EmitResult(*)(EmitCtx&, spu_opcode_t);

		static EmitResult UNK(EmitCtx&, spu_opcode_t) { return EmitResult::Unsupported; }

		static EmitResult NOP(EmitCtx&, spu_opcode_t)  { return EmitResult::Continue; }
		static EmitResult LNOP(EmitCtx&, spu_opcode_t) { return EmitResult::Continue; }

		// Memory loads & stores (128-bit bswap via i8x16.swizzle)
		static EmitResult LQD(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			c.w.begin_store_gpr();
			c.w.local_get(1); // ls
			c.w.load_gpr_pref_u32(op.ra);
			if (op.si10 != 0) { c.w.i32_const(op.si10 * 16); c.w.i32_add(); }
			c.w.i32_const(0x3FFF0); c.w.i32_and();
			c.w.i32_add();
			c.w.v128_load(4, 0);
			c.w.emit_bswap128();
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult STQD(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			c.w.local_get(1); // ls
			c.w.load_gpr_pref_u32(op.ra);
			if (op.si10 != 0) { c.w.i32_const(op.si10 * 16); c.w.i32_add(); }
			c.w.i32_const(0x3FFF0); c.w.i32_and();
			c.w.i32_add();
			c.w.load_gpr(op.rt);
			c.w.emit_bswap128();
			c.w.v128_store(4, 0);
			return EmitResult::Continue;
		}

		static EmitResult LQX(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			c.w.begin_store_gpr();
			c.w.local_get(1);
			c.w.load_gpr_pref_u32(op.ra);
			c.w.load_gpr_pref_u32(op.rb);
			c.w.i32_add();
			c.w.i32_const(0x3FFF0); c.w.i32_and();
			c.w.i32_add();
			c.w.v128_load(4, 0);
			c.w.emit_bswap128();
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult STQX(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			c.w.local_get(1);
			c.w.load_gpr_pref_u32(op.ra);
			c.w.load_gpr_pref_u32(op.rb);
			c.w.i32_add();
			c.w.i32_const(0x3FFF0); c.w.i32_and();
			c.w.i32_add();
			c.w.load_gpr(op.rt);
			c.w.emit_bswap128();
			c.w.v128_store(4, 0);
			return EmitResult::Continue;
		}

		static EmitResult LQA(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			const u32 ea = spu_ls_target(0, op.i16);
			c.w.begin_store_gpr();
			c.w.local_get(1);
			c.w.v128_load(4, ea);
			c.w.emit_bswap128();
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult STQA(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			const u32 ea = spu_ls_target(0, op.i16);
			c.w.local_get(1);
			c.w.load_gpr(op.rt);
			c.w.emit_bswap128();
			c.w.v128_store(4, ea);
			return EmitResult::Continue;
		}

		static EmitResult LQR(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			const u32 ea = spu_ls_target(c.pc, op.i16);
			c.w.begin_store_gpr();
			c.w.local_get(1);
			c.w.v128_load(4, ea);
			c.w.emit_bswap128();
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult STQR(EmitCtx& c, spu_opcode_t op)
		{
			c.need_bswap = true;
			const u32 ea = spu_ls_target(c.pc, op.i16);
			c.w.local_get(1);
			c.w.load_gpr(op.rt);
			c.w.emit_bswap128();
			c.w.v128_store(4, ea);
			return EmitResult::Continue;
		}

		// Immediates
		static EmitResult IL(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.v128_splat_u32(static_cast<u32>(op.si16));
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ILA(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.v128_splat_u32(op.i18);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ILH(EmitCtx& c, spu_opcode_t op)
		{
			const u32 w = (op.i16 << 16) | op.i16;
			c.w.begin_store_gpr();
			c.w.v128_splat_u32(w);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ILHU(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.v128_splat_u32(op.i16 << 16);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult IOHL(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.rt);
			c.w.v128_splat_u32(op.i16);
			c.w.simd_op(0x50); // v128.or
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult FSMBI(EmitCtx& c, spu_opcode_t op)
		{
			u8 b[16];
			const u32 m = op.i16;
			for (u32 i = 0; i < 16; ++i) b[i] = ((m >> i) & 1u) ? 0xFFu : 0x00u;
			c.w.begin_store_gpr();
			c.w.v128_const_bytes(b);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		// Integer add / sub
		static EmitResult A(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0xAE); // i32x4.add
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult AI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra);
			c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.simd_op(0xAE); // i32x4.add
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult AH(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x8E); // i16x8.add
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult AHI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra);
			c.w.v128_splat_u32(op.duplicate_si10());
			c.w.simd_op(0x8E); // i16x8.add
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult SF(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.rb); c.w.load_gpr(op.ra); // rb - ra
			c.w.simd_op(0xB1); // i32x4.sub
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult SFI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.load_gpr(op.ra); // si10 - ra
			c.w.simd_op(0xB1); // i32x4.sub
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult SFH(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.rb); c.w.load_gpr(op.ra);
			c.w.simd_op(0x91); // i16x8.sub
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult SFHI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.v128_splat_u32(op.duplicate_si10());
			c.w.load_gpr(op.ra);
			c.w.simd_op(0x91); // i16x8.sub
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		// Bitwise
		static EmitResult AND(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x4E); // v128.and
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ANDI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.simd_op(0x4E); // v128.and
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ANDHI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_si10());
			c.w.simd_op(0x4E);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ANDBI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_duplicate_si10());
			c.w.simd_op(0x4E);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ANDC(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x4F); // v128.andnot (a & ~b)
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult OR(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x50); // v128.or
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ORI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.simd_op(0x50);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ORHI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_si10());
			c.w.simd_op(0x50);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ORBI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_duplicate_si10());
			c.w.simd_op(0x50);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ORC(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra);
			c.w.load_gpr(op.rb); c.w.simd_op(0x4D); // v128.not
			c.w.simd_op(0x50); // v128.or
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult XOR(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x51); // v128.xor
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult XORI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.simd_op(0x51);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult XORHI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_si10());
			c.w.simd_op(0x51);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult XORBI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_duplicate_si10());
			c.w.simd_op(0x51);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult NOR(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x50); c.w.simd_op(0x4D);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult NAND(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x4E); c.w.simd_op(0x4D);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult EQV(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x51); c.w.simd_op(0x4D);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult SELB(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.rb); // v1 (selected where c == 1)
			c.w.load_gpr(op.ra); // v2 (selected where c == 0)
			c.w.load_gpr(op.rc); // c
			c.w.simd_op(0x52);   // v128.bitselect
			c.w.end_store_gpr(op.rt4);
			return EmitResult::Continue;
		}

		// Compares (word / half / byte)
		static EmitResult CEQ(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x37); // i32x4.eq
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CEQI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.simd_op(0x37);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CEQH(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x2D); // i16x8.eq
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CEQHI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_si10());
			c.w.simd_op(0x2D);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CEQB(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x23); // i8x16.eq
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CEQBI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(op.duplicate_duplicate_si10());
			c.w.simd_op(0x23);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CGT(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x3B); // i32x4.gt_s
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CGTI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.simd_op(0x3B);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CLGT(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0x3C); // i32x4.gt_u
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult CLGTI(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.v128_splat_u32(static_cast<u32>(op.si10));
			c.w.simd_op(0x3C);
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		// Shifts / rotates (word immediate)
		static EmitResult SHLI(EmitCtx& c, spu_opcode_t op)
		{
			const u32 s = op.i7 & 0x3Fu;
			c.w.begin_store_gpr();
			if (s >= 32u)
			{
				c.w.v128_splat_u32(0);
			}
			else
			{
				c.w.load_gpr(op.ra);
				if (s != 0u) { c.w.i32_const(static_cast<s32>(s)); c.w.simd_op(0xAB); } // i32x4.shl
			}
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ROTMI(EmitCtx& c, spu_opcode_t op)
		{
			const u32 s = (0u - op.i7) & 0x3Fu;
			c.w.begin_store_gpr();
			if (s >= 32u)
			{
				c.w.v128_splat_u32(0);
			}
			else
			{
				c.w.load_gpr(op.ra);
				if (s != 0u) { c.w.i32_const(static_cast<s32>(s)); c.w.simd_op(0xAD); } // i32x4.shr_u
			}
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ROTMAI(EmitCtx& c, spu_opcode_t op)
		{
			const u32 s = std::min<u32>((0u - op.i7) & 0x3Fu, 31u);
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra);
			if (s != 0u) { c.w.i32_const(static_cast<s32>(s)); c.w.simd_op(0xAC); } // i32x4.shr_s
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ROTI(EmitCtx& c, spu_opcode_t op)
		{
			const u32 n = op.i7 & 0x1Fu;
			c.w.begin_store_gpr();
			if (n == 0u)
			{
				c.w.load_gpr(op.ra);
			}
			else
			{
				c.w.load_gpr(op.ra); c.w.i32_const(static_cast<s32>(n)); c.w.simd_op(0xAB);      // shl n
				c.w.load_gpr(op.ra); c.w.i32_const(static_cast<s32>(32u - n)); c.w.simd_op(0xAD); // shr_u 32-n
				c.w.simd_op(0x50); // v128.or
			}
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		// Quadword byte shifts/rotates (1 single i8x16.swizzle each!)
		static EmitResult ROTQBYI(EmitCtx& c, spu_opcode_t op)
		{
			const u32 s = op.i7 & 0xFu;
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra);
			if (s != 0u)
			{
				u8 m[16];
				for (u32 i = 0; i < 16u; ++i) m[i] = static_cast<u8>((i + 16u - s) & 15u);
				c.w.v128_const_bytes(m);
				c.w.simd_op(0x0E); // i8x16.swizzle
			}
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult ROTQMBYI(EmitCtx& c, spu_opcode_t op)
		{
			const u32 s = (0u - op.i7) & 0x1Fu;
			c.w.begin_store_gpr();
			if (s >= 16u)
			{
				c.w.v128_splat_u32(0);
			}
			else
			{
				c.w.load_gpr(op.ra);
				if (s != 0u)
				{
					u8 m[16];
					for (u32 i = 0; i < 16u; ++i) m[i] = (i + s < 16u) ? static_cast<u8>(i + s) : 0xFFu;
					c.w.v128_const_bytes(m);
					c.w.simd_op(0x0E); // i8x16.swizzle
				}
			}
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult SHLQBYI(EmitCtx& c, spu_opcode_t op)
		{
			const u32 s = op.i7 & 0x1Fu;
			c.w.begin_store_gpr();
			if (s >= 16u)
			{
				c.w.v128_splat_u32(0);
			}
			else
			{
				c.w.load_gpr(op.ra);
				if (s != 0u)
				{
					u8 m[16];
					for (u32 i = 0; i < 16u; ++i) m[i] = (i >= s) ? static_cast<u8>(i - s) : 0xFFu;
					c.w.v128_const_bytes(m);
					c.w.simd_op(0x0E); // i8x16.swizzle
				}
			}
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		// Float SIMD (FA / FS / FM / FMA / FMS / FNMS)
		static EmitResult FA(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0xE4); // f32x4.add
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult FS(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0xE5); // f32x4.sub
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult FM(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0xE6); // f32x4.mul
			c.w.end_store_gpr(op.rt);
			return EmitResult::Continue;
		}

		static EmitResult FMA(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0xE6); // f32x4.mul
			c.w.load_gpr(op.rc);
			c.w.simd_op(0xE4); // f32x4.add
			c.w.end_store_gpr(op.rt4);
			return EmitResult::Continue;
		}

		static EmitResult FMS(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0xE6); // f32x4.mul
			c.w.load_gpr(op.rc);
			c.w.simd_op(0xE5); // f32x4.sub
			c.w.end_store_gpr(op.rt4);
			return EmitResult::Continue;
		}

		static EmitResult FNMS(EmitCtx& c, spu_opcode_t op)
		{
			c.w.begin_store_gpr();
			c.w.load_gpr(op.rc);
			c.w.load_gpr(op.ra); c.w.load_gpr(op.rb);
			c.w.simd_op(0xE6); // f32x4.mul
			c.w.simd_op(0xE5); // f32x4.sub (rc - ra*rb)
			c.w.end_store_gpr(op.rt4);
			return EmitResult::Continue;
		}

		// Branches (with native loop-back support when target == start_pc)
		static EmitResult BR(EmitCtx& c, spu_opcode_t op)
		{
			const u32 target = spu_branch_target(c.pc, op.i16);
			if (c.has_loop && target == c.start_pc)
			{
				c.w.local_get(2);
				c.w.i32_const(1);
				c.w.i32_sub();
				c.w.local_tee(2);
				c.w.u8b(0x0D); c.w.uleb(0); // br_if 0 (loop)
				c.w.i32_const(static_cast<s32>(target));
				c.w.ret();
				return EmitResult::LoopBack;
			}
			c.w.i32_const(static_cast<s32>(target));
			c.w.ret();
			return EmitResult::TermExit;
		}

		static EmitResult BRA(EmitCtx& c, spu_opcode_t op)
		{
			const u32 target = spu_branch_target(0, op.i16);
			c.w.i32_const(static_cast<s32>(target));
			c.w.ret();
			return EmitResult::TermExit;
		}

		static EmitResult BRSL(EmitCtx& c, spu_opcode_t op)
		{
			const u32 link = spu_branch_target(c.pc + 4u);
			const u32 target = spu_branch_target(c.pc, op.i16);
			c.w.begin_store_gpr();
			c.w.v128_const_u32x4(0, 0, 0, link);
			c.w.end_store_gpr(op.rt);
			c.w.i32_const(static_cast<s32>(target));
			c.w.ret();
			return EmitResult::TermExit;
		}

		static EmitResult BRASL(EmitCtx& c, spu_opcode_t op)
		{
			const u32 link = spu_branch_target(c.pc + 4u);
			const u32 target = spu_branch_target(0, op.i16);
			c.w.begin_store_gpr();
			c.w.v128_const_u32x4(0, 0, 0, link);
			c.w.end_store_gpr(op.rt);
			c.w.i32_const(static_cast<s32>(target));
			c.w.ret();
			return EmitResult::TermExit;
		}

		static EmitResult BI(EmitCtx& c, spu_opcode_t op)
		{
			if (op.de != 0) return EmitResult::Unsupported;
			c.w.load_gpr_pref_u32(op.ra);
			c.w.i32_const(0x3FFFC);
			c.w.i32_and();
			c.w.ret();
			return EmitResult::TermExit;
		}

		static EmitResult BRZ(EmitCtx& c, spu_opcode_t op)
		{
			c.w.load_gpr_pref_u32(op.rt);
			return emit_cond_branch(c, spu_branch_target(c.pc, op.i16), false);
		}

		static EmitResult BRNZ(EmitCtx& c, spu_opcode_t op)
		{
			c.w.load_gpr_pref_u32(op.rt);
			return emit_cond_branch(c, spu_branch_target(c.pc, op.i16), true);
		}

		static EmitResult BRHZ(EmitCtx& c, spu_opcode_t op)
		{
			c.w.load_gpr_pref_u16(op.rt);
			return emit_cond_branch(c, spu_branch_target(c.pc, op.i16), false);
		}

		static EmitResult BRHNZ(EmitCtx& c, spu_opcode_t op)
		{
			c.w.load_gpr_pref_u16(op.rt);
			return emit_cond_branch(c, spu_branch_target(c.pc, op.i16), true);
		}
	};

	// Build a minimal decoder table using spu_decoder_base pattern (only supported opcodes registered).
	const spu_decoder<SPUWasmOps, SPUWasmOps::fn_t>& get_emit_decoder()
	{
		// Derive a helper struct inheriting UNK for all unimplemented opcodes so spu_decoder compiles cleanly.
		struct FullOps : SPUWasmOps
		{
			#define FALLBACK(name) static EmitResult name(EmitCtx&, spu_opcode_t) { return EmitResult::Unsupported; }
			FALLBACK(STOP) FALLBACK(SYNC) FALLBACK(DSYNC) FALLBACK(MFSPR) FALLBACK(RDCH) FALLBACK(RCHCNT)
			FALLBACK(SFW) FALLBACK(BG) FALLBACK(CLZ) FALLBACK(CNTB) FALLBACK(FSMB) FALLBACK(FSMH) FALLBACK(FSM)
			FALLBACK(GBB) FALLBACK(GBH) FALLBACK(GB) FALLBACK(AVGB) FALLBACK(ABSDB) FALLBACK(SUMB)
			FALLBACK(XSBH) FALLBACK(XSHW) FALLBACK(XSWD) FALLBACK(ANDX) FALLBACK(ORX) FALLBACK(XORX)
			FALLBACK(STOPD) FALLBACK(HBR) FALLBACK(HBRR) FALLBACK(HBRA) FALLBACK(MTSPR) FALLBACK(WRCH)
			FALLBACK(BISLED) FALLBACK(IRET) FALLBACK(BISL) FALLBACK(BIZ) FALLBACK(BINZ) FALLBACK(BIHZ) FALLBACK(BIHNZ)
			FALLBACK(ROTQBYBI) FALLBACK(ROTQMBYBI) FALLBACK(SHLQBYBI) FALLBACK(CBD) FALLBACK(CHD) FALLBACK(CWD) FALLBACK(CDD)
			FALLBACK(ROTQBI) FALLBACK(ROTQMBI) FALLBACK(SHLQBI)
			FALLBACK(ROTQBII) FALLBACK(ROTQMBII) FALLBACK(SHLQBII) FALLBACK(ROTQBY) FALLBACK(ROTQMBY) FALLBACK(SHLQBY)
			FALLBACK(ROTH) FALLBACK(ROTHM) FALLBACK(ROTMAH) FALLBACK(SHLH) FALLBACK(ROT) FALLBACK(ROTM) FALLBACK(ROTMA) FALLBACK(SHL)
			FALLBACK(ROTHI) FALLBACK(ROTHMI) FALLBACK(ROTMAHI) FALLBACK(SHLHI)
			FALLBACK(CBX) FALLBACK(CHX) FALLBACK(CWX) FALLBACK(CDX)
			FALLBACK(ADDX) FALLBACK(CG) FALLBACK(CGX) FALLBACK(SFX) FALLBACK(BGX)
			FALLBACK(MPY) FALLBACK(MPYU) FALLBACK(MPYH) FALLBACK(MPYS) FALLBACK(MPYHH) FALLBACK(MPYHHA) FALLBACK(MPYHHAU) FALLBACK(MPYHHU) FALLBACK(MPYI) FALLBACK(MPYUI)
			FALLBACK(MPYA) FALLBACK(FREST) FALLBACK(FRSQEST) FALLBACK(FI)
			FALLBACK(CSFLT) FALLBACK(CFLTS) FALLBACK(CUFLT) FALLBACK(CFLTU) FALLBACK(FRDS) FALLBACK(FESD)
			FALLBACK(DFA) FALLBACK(DFS) FALLBACK(DFM) FALLBACK(DFMA) FALLBACK(DFMS) FALLBACK(DFNMS) FALLBACK(DFNMA)
			FALLBACK(DFCEQ) FALLBACK(DFCMEQ) FALLBACK(DFCGT) FALLBACK(DFCMGT) FALLBACK(DFTSV)
			FALLBACK(FCEQ) FALLBACK(FCMEQ) FALLBACK(FCGT) FALLBACK(FCMGT) FALLBACK(FSCRWR) FALLBACK(FSCRRD)
			FALLBACK(CGTH) FALLBACK(CGTHI) FALLBACK(CGTB) FALLBACK(CGTBI) FALLBACK(CLGTH) FALLBACK(CLGTHI) FALLBACK(CLGTB) FALLBACK(CLGTBI)
			FALLBACK(HEQ) FALLBACK(HEQI) FALLBACK(HGT) FALLBACK(HGTI) FALLBACK(HLGT) FALLBACK(HLGTI)
			FALLBACK(SHUFB)
			#undef FALLBACK
		};
		static const spu_decoder<FullOps, SPUWasmOps::fn_t> s_dec;
		return reinterpret_cast<const spu_decoder<SPUWasmOps, SPUWasmOps::fn_t>&>(s_dec);
	}

	// Compile & register a .wasm module in the current worker's wasmTable.
	// If `reuse_slot > 0`, overwrites that existing wasmTable slot instead of growing.
	int compile_wasm_block_js(const u8* bytes, u32 len, int reuse_slot)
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
				if (!self.__spuJitErrLogged) {
					self.__spuJitErrLogged = true;
					console.error('[SPUWasmJIT] compile/instantiate failed:', e);
				}
				return 0;
			}
		}, bytes, len, reuse_slot);
	}

	struct BlockEntry
	{
		block_fn_t fn = nullptr;
		u64 ls_gen = 0;
		u64 code_hash = 0;
		u16 len = 0;
		u16 hits = 0;
		bool failed = false;
	};

	struct CachedCode
	{
		block_fn_t fn = nullptr;
		int table_slot = 0;
		u16 len = 0;
	};
} // namespace

struct worker_cache
{
	struct RingSlot
	{
		int table_slot = 0;
		u64 map_key = 0;
	};

	std::vector<BlockEntry> entries;
	std::unordered_map<u64, CachedCode> by_hash;
	std::vector<RingSlot> ring_slots;
	u32 ring_pos = 0;
	u32 local_execs = 0;

	worker_cache()
	{
		entries.resize(kLsWords);
		by_hash.reserve(kMaxTableSlots);
	}
};

worker_cache* get_thread_cache()
{
	static thread_local worker_cache s_cache;
	return &s_cache;
}

void notify_ls_write()
{
	g_ls_write_gen.fetch_add(1, std::memory_order_relaxed);
}

bool try_exec_block(worker_cache* cache, spu_thread& spu, const u8* ls_base)
{
	if (!cache || !g_sjit_enabled.load(std::memory_order_relaxed)) return false;
	const u32 start_pc = spu.pc & 0x3FFFCu;
	const u32 slot = start_pc >> 2u;
	const u64 cur_gen = g_ls_write_gen.load(std::memory_order_relaxed);
	BlockEntry& e = cache->entries[slot];

	// Ultra-fast path: zero hashing, zero atomic RMW when LS hasn't been written via DMA.
	if (e.fn && e.ls_gen == cur_gen) [[likely]]
	{
		if ((++cache->local_execs & 0xFFFFu) == 0u) [[unlikely]]
		{
			g_jit_execs.fetch_add(65536u, std::memory_order_relaxed);
		}
		spu.pc = e.fn(spu.gpr.data(), const_cast<u8*>(ls_base)) & 0x3FFFCu;
		return true;
	}

	// If LS was written by DMA since last check, re-verify hash before discarding.
	if (e.fn)
	{
		if (hash_ls_block(ls_base, start_pc, e.len) == e.code_hash)
		{
			e.ls_gen = cur_gen;
			if ((++cache->local_execs & 0xFFFFu) == 0u) [[unlikely]]
			{
				g_jit_execs.fetch_add(65536u, std::memory_order_relaxed);
			}
			spu.pc = e.fn(spu.gpr.data(), const_cast<u8*>(ls_base)) & 0x3FFFCu;
			return true;
		}
		e.fn = nullptr;
		e.hits = 0;
		e.failed = false;
	}

	if (e.failed && e.ls_gen == cur_gen) return false;
	if (e.ls_gen != cur_gen)
	{
		e.failed = false;
		e.hits = 0;
		e.ls_gen = cur_gen;
	}
	if (++e.hits < kHotThreshold) return false;

	// Scan instructions to see if a worthwhile block (>= 2 insns) can be compiled,
	// and whether any branch jumps back to start_pc (so we emit a native Wasm loop).
	const auto& dec = get_emit_decoder();
	bool has_loop = false;
	u32 scan_len = 0;
	for (u32 i = 0; i < kMaxBlockInsns; ++i)
	{
		const u32 cur_pc = (start_pc + i * 4u) & 0x3FFFCu;
		const u32 raw = *reinterpret_cast<const be_t<u32>*>(ls_base + cur_pc);
		const auto fn = dec.decode(raw);
		if (fn == &SPUWasmOps::UNK) break;
		// Check for self-loop branch targets
		const spu_opcode_t op{raw};
		if (fn == &SPUWasmOps::BR || fn == &SPUWasmOps::BRZ || fn == &SPUWasmOps::BRNZ ||
		    fn == &SPUWasmOps::BRHZ || fn == &SPUWasmOps::BRHNZ)
		{
			if (spu_branch_target(cur_pc, op.i16) == start_pc)
			{
				has_loop = true;
			}
		}
		scan_len = i + 1u;
		if (fn == &SPUWasmOps::BR || fn == &SPUWasmOps::BRA || fn == &SPUWasmOps::BRSL ||
		    fn == &SPUWasmOps::BRASL || fn == &SPUWasmOps::BI)
		{
			break;
		}
	}

	if (scan_len < 2u)
	{
		e.failed = true;
		return false;
	}

	// Emit Wasm SIMD body
	WasmBuilder body_builder;
	EmitCtx ctx{body_builder, start_pc, start_pc, has_loop, false};
	bool terminated = false;
	u32 emitted = 0;

	for (u32 i = 0; i < scan_len; ++i)
	{
		ctx.pc = (start_pc + i * 4u) & 0x3FFFCu;
		const u32 raw = *reinterpret_cast<const be_t<u32>*>(ls_base + ctx.pc);
		const auto fn = dec.decode(raw);
		const EmitResult r = fn(ctx, {raw});
		if (r == EmitResult::Unsupported) break;
		++emitted;
		if (r == EmitResult::TermExit)
		{
			terminated = true;
			break;
		}
		if (r == EmitResult::LoopBack && fn == &SPUWasmOps::BR)
		{
			terminated = true;
			break;
		}
	}

	if (emitted < 2u)
	{
		e.failed = true;
		e.ls_gen = cur_gen;
		return false;
	}

	// Check overlay-persistent (start_pc, code_hash) cache before compiling a new WebAssembly.Module!
	const u64 code_hash = hash_ls_block(ls_base, start_pc, emitted);
	const u64 map_key = code_hash ^ (static_cast<u64>(start_pc) << 44u);
	auto hit_it = cache->by_hash.find(map_key);
	if (hit_it != cache->by_hash.end() && hit_it->second.fn && hit_it->second.len == emitted)
	{
		e.fn = hit_it->second.fn;
		e.len = hit_it->second.len;
		e.code_hash = code_hash;
		e.ls_gen = cur_gen;
		spu.pc = e.fn(spu.gpr.data(), const_cast<u8*>(ls_base)) & 0x3FFFCu;
		return true;
	}

	// Wrap prologue (bswap mask + optional loop header) and fallthrough return
	WasmBuilder full;
	if (ctx.need_bswap)
	{
		full.emit_init_bswap_mask();
	}
	if (has_loop)
	{
		full.i32_const(static_cast<s32>(kMaxLoopTrips));
		full.local_set(2);
		full.u8b(0x03); full.u8b(0x40); // loop (void)
	}
	full.body.insert(full.body.end(), body_builder.body.begin(), body_builder.body.end());
	if (has_loop)
	{
		full.u8b(0x0B); // end loop
	}
	if (!terminated)
	{
		const u32 next_pc = (start_pc + emitted * 4u) & 0x3FFFCu;
		full.i32_const(static_cast<s32>(next_pc));
	}
	else if (has_loop)
	{
		// Unreachable fallback after terminated loop to satisfy Wasm block result type
		full.i32_const(static_cast<s32>(start_pc));
	}

	const auto mod_bytes = full.finish_module();

	// Reuse a wasmTable slot if we reached kMaxTableSlots to bound memory.
	int reuse_slot = 0;
	u32 evicted_ring_idx = kMaxTableSlots;
	if (cache->ring_slots.size() >= kMaxTableSlots)
	{
		evicted_ring_idx = cache->ring_pos;
		const auto& old_ring = cache->ring_slots[evicted_ring_idx];
		reuse_slot = old_ring.table_slot;
		auto old_it = cache->by_hash.find(old_ring.map_key);
		if (old_it != cache->by_hash.end())
		{
			const block_fn_t old_fn = old_it->second.fn;
			cache->by_hash.erase(old_it);
			// Clear any direct entry pointing to the evicted function
			for (auto& ent : cache->entries)
			{
				if (ent.fn == old_fn) { ent.fn = nullptr; ent.hits = 0; }
			}
		}
		cache->ring_pos = (cache->ring_pos + 1u) % kMaxTableSlots;
	}

	const int tbl_idx = compile_wasm_block_js(mod_bytes.data(), static_cast<u32>(mod_bytes.size()), reuse_slot);
	if (tbl_idx <= 0)
	{
		g_jit_fails.fetch_add(1, std::memory_order_relaxed);
		e.failed = true;
		e.ls_gen = cur_gen;
		return false;
	}

	g_jit_compiled.fetch_add(1, std::memory_order_relaxed);
	const block_fn_t compiled_fn = reinterpret_cast<block_fn_t>(static_cast<uintptr_t>(tbl_idx));
	cache->by_hash[map_key] = CachedCode{compiled_fn, tbl_idx, static_cast<u16>(emitted)};
	if (evicted_ring_idx < kMaxTableSlots)
	{
		cache->ring_slots[evicted_ring_idx] = worker_cache::RingSlot{tbl_idx, map_key};
	}
	else
	{
		cache->ring_slots.push_back(worker_cache::RingSlot{tbl_idx, map_key});
	}
	e.fn = compiled_fn;
	e.len = static_cast<u16>(emitted);
	e.code_hash = code_hash;
	e.ls_gen = cur_gen;

	spu.pc = e.fn(spu.gpr.data(), const_cast<u8*>(ls_base)) & 0x3FFFCu;
	return true;
}

void set_enabled(bool enabled) { g_sjit_enabled.store(enabled, std::memory_order_relaxed); }
u64 get_compiled_count() { return g_jit_compiled.load(std::memory_order_relaxed); }
u64 get_exec_count()     { return g_jit_execs.load(std::memory_order_relaxed); }
u64 get_fail_count()     { return g_jit_fails.load(std::memory_order_relaxed); }

} // namespace spu_wasm_jit

#endif // __EMSCRIPTEN__
