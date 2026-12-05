#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "WebGPUCmdStream.h"

// Pure-C++ CPU interpreter for RSX (NV40/NV47) Vertex Programs.
// Mirrors rpcs3/Emu/RSX/Program/GLSLInterpreter/VertexInterpreter.glsl
// so arbitrary UE3 vertex shaders (skinning, instancing, 3D MVP, 2D UI)
// execute accurately during draw recording without hitting WGSL vertex-stage limits.

namespace rsx_vp_cpu
{
	struct Vec4
	{
		float v[4];
		float& operator[](int i) { return v[i]; }
		float operator[](int i) const { return v[i]; }
	};

	inline uint32_t get_bits(uint32_t w, uint32_t off, uint32_t count)
	{
		return (w >> off) & ((1u << count) - 1u);
	}

	inline bool test_bit(uint32_t w, uint32_t bit)
	{
		return ((w >> bit) & 1u) != 0u;
	}

	inline Vec4 make_vec4(float x, float y, float z, float w)
	{
		return Vec4{{x, y, z, w}};
	}

	inline Vec4 make_splat(float s)
	{
		return Vec4{{s, s, s, s}};
	}

	inline float safe_div(float a, float b)
	{
		if (std::fabs(b) < 1e-30f) return (b < 0.f) ? -1e30f : 1e30f;
		return a / b;
	}

	inline Vec4 shuffle4(const Vec4& v, uint32_t sx, uint32_t sy, uint32_t sz, uint32_t sw)
	{
		return Vec4{{v[sx & 3u], v[sy & 3u], v[sz & 3u], v[sw & 3u]}};
	}

	inline void reg_mov(Vec4& dst, const Vec4& src, const bool mask[4])
	{
		for (int i = 0; i < 4; ++i)
		{
			if (mask[i]) dst[i] = src[i];
		}
	}

	inline void test_cond(const Vec4& cond, uint32_t mode, bool out[4])
	{
		// EXEC_LT=1, EXEC_EQ=2, EXEC_GT=4
		for (int i = 0; i < 4; ++i)
		{
			const float c = cond[i];
			switch (mode)
			{
			case 7: out[i] = true; break;
			case 6: out[i] = (c >= 0.f); break;
			case 3: out[i] = (c <= 0.f); break;
			case 5: out[i] = (c != 0.f); break;
			case 4: out[i] = (c > 0.f); break;
			case 1: out[i] = (c < 0.f); break;
			case 2: out[i] = (c == 0.f); break;
			default: out[i] = false; break;
			}
		}
	}

	struct ScaleOffset
	{
		float sx = 1.f, ox = 0.f;
		float sy = 1.f, oy = 0.f;
		float sz = 0.5f, oz = 0.5f;
	};

	struct ExecContext
	{
		const uint32_t* program = nullptr; // 512 * 4 u32 words
		uint32_t start_pc = 0;
		const float (*constants)[4] = nullptr; // 512 * vec4<f32>
		uint32_t branch_bits = 0;
		uint32_t output_mask = 0;
		ScaleOffset scale_offset{};
		bool has_valid_program = false;
	};

	// Check whether transform_program at start_pc contains a non-empty RSX vertex program.
	inline bool is_valid_vp(const uint32_t* program, uint32_t start_pc)
	{
		if (!program || start_pc >= 512u) return false;
		// Check first 4 instructions from start_pc for any non-zero word.
		const uint32_t lim = std::min<uint32_t>(start_pc + 4u, 512u);
		for (uint32_t pc = start_pc; pc < lim; ++pc)
		{
			const uint32_t* w = program + pc * 4u;
			if (w[0] | w[1] | w[2] | w[3]) return true;
		}
		return false;
	}

	inline WgpuVertex execute_vertex(const ExecContext& ctx, const Vec4 inputs[16])
	{
		Vec4 temp[32]{};
		Vec4 dest[16]{};
		for (int i = 0; i < 16; ++i)
		{
			dest[i] = make_vec4(0.f, 0.f, 0.f, 1.f);
		}
		int32_t addr_reg[2][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
		Vec4 cc[2] = {make_splat(0.f), make_splat(0.f)};

		uint32_t callstack[16]{};
		uint32_t stack_ptr = 0;
		uint32_t pc = ctx.start_pc;
		bool end_flag = false;

		for (uint32_t guard = 0; guard < 1024u && pc < 512u && !end_flag; ++guard)
		{
			const uint32_t ix = ctx.program[pc * 4u + 0u];
			const uint32_t iy = ctx.program[pc * 4u + 1u];
			const uint32_t iz = ctx.program[pc * 4u + 2u];
			const uint32_t iw = ctx.program[pc * 4u + 3u];
			++pc;

			// Unpack D0
			const uint32_t d0_addr_swz          = get_bits(ix, 0, 2);
			const uint32_t d0_swz_w             = get_bits(ix, 2, 2);
			const uint32_t d0_swz_z             = get_bits(ix, 4, 2);
			const uint32_t d0_swz_y             = get_bits(ix, 6, 2);
			const uint32_t d0_swz_x             = get_bits(ix, 8, 2);
			const uint32_t d0_cond              = get_bits(ix, 10, 3);
			const bool     d0_cond_test_enable  = test_bit(ix, 13);
			const bool     d0_cond_upd_0        = test_bit(ix, 14);
			const uint32_t d0_dst_tmp           = get_bits(ix, 15, 6);
			const uint32_t d0_addr_reg_sel_1    = get_bits(ix, 24, 1);
			const uint32_t d0_cond_reg_sel_1    = get_bits(ix, 25, 1);
			const bool     d0_saturate          = test_bit(ix, 26);
			const bool     d0_cond_upd_1        = test_bit(ix, 29);
			const bool     d0_vec_result        = test_bit(ix, 30);

			// Unpack D1
			const uint32_t d1_input_src  = get_bits(iy, 8, 4);
			const uint32_t d1_const_src  = get_bits(iy, 12, 10);
			uint32_t       vec_opcode    = get_bits(iy, 22, 5);
			uint32_t       sca_opcode    = get_bits(iy, 27, 5);

			// Unpack D3
			end_flag                     = test_bit(iw, 0);
			const bool     d3_index_const = test_bit(iw, 1);
			const uint32_t d3_dst        = get_bits(iw, 2, 5);
			const uint32_t d3_sca_dst    = get_bits(iw, 7, 6);
			const bool vec_mask[4] = {
				test_bit(iw, 16), test_bit(iw, 15), test_bit(iw, 14), test_bit(iw, 13)
			};
			const bool sca_mask[4] = {
				test_bit(iw, 20), test_bit(iw, 19), test_bit(iw, 18), test_bit(iw, 17)
			};

			auto get_cond = [&]() -> Vec4 {
				return shuffle4(cc[d0_cond_reg_sel_1], d0_swz_x, d0_swz_y, d0_swz_z, d0_swz_w);
			};

			auto dynamic_branch = [&]() -> bool {
				if (d0_cond == 7u) return true;
				if (d0_cond == 0u) return false;
				bool m[4];
				test_cond(get_cond(), d0_cond, m);
				return m[0] || m[1] || m[2] || m[3];
			};

			auto static_branch = [&]() -> bool {
				const uint32_t mask = 1u << get_bits(iw, 23, 5);
				const bool cond = test_bit(iw, 28);
				const bool actual = (ctx.branch_bits & mask) != 0u;
				return cond == actual;
			};

			auto branch_addr = [&]() -> uint32_t {
				const uint32_t ah = get_bits(iz, 0, 6);
				const uint32_t al = get_bits(iw, 29, 3);
				return (ah << 3) + al;
			};

			auto read_src = [&](int index) -> Vec4 {
				uint32_t src = 0;
				bool do_abs = false;
				if (index == 0)
				{
					src = (get_bits(iy, 0, 8) << 9) | get_bits(iz, 23, 9);
					do_abs = test_bit(ix, 21);
				}
				else if (index == 1)
				{
					src = get_bits(iz, 6, 17);
					do_abs = test_bit(ix, 22);
				}
				else
				{
					src = (get_bits(iz, 0, 6) << 11) | get_bits(iw, 21, 11);
					do_abs = test_bit(ix, 23);
				}

				const uint32_t reg_type = get_bits(src, 0, 2);
				const uint32_t tmp_src  = get_bits(src, 2, 6);
				Vec4 val = make_splat(0.f);

				if (reg_type == 1u) // TEMP
				{
					val = temp[tmp_src & 31u];
				}
				else if (reg_type == 2u) // INPUT
				{
					val = inputs[d1_input_src & 15u];
				}
				else if (reg_type == 3u) // CONSTANT
				{
					int32_t cidx = static_cast<int32_t>(d1_const_src);
					if (d3_index_const)
					{
						cidx += addr_reg[d0_addr_reg_sel_1][d0_addr_swz];
					}
					if (cidx >= 0 && cidx < 512)
					{
						const float* cp = ctx.constants[cidx];
						val = make_vec4(cp[0], cp[1], cp[2], cp[3]);
					}
				}

				const uint32_t swz = get_bits(src, 8, 8);
				if (swz != 0x1Bu)
				{
					val = shuffle4(val,
						get_bits(src, 14, 2),
						get_bits(src, 12, 2),
						get_bits(src, 10, 2),
						get_bits(src, 8, 2));
				}

				if (do_abs)
				{
					for (int k = 0; k < 4; ++k) val[k] = std::fabs(val[k]);
				}
				if (test_bit(src, 16))
				{
					for (int k = 0; k < 4; ++k) val[k] = -val[k];
				}
				return val;
			};

			if (d0_cond_test_enable && d0_cond == 0u)
			{
				vec_opcode = 0u;
				sca_opcode = 0u;
			}

			// Vector unit
			if (vec_opcode == 0x0Du) // ARL
			{
				const Vec4 v = read_src(0);
				const uint32_t aid = d0_dst_tmp & 1u;
				for (int k = 0; k < 4; ++k)
				{
					if (vec_mask[k]) addr_reg[aid][k] = static_cast<int32_t>(std::floor(v[k]));
				}
			}
			else if (vec_opcode != 0u)
			{
				Vec4 s0 = read_src(0);
				Vec4 res = s0;
				switch (vec_opcode)
				{
				case 0x01u: break; // MOV
				case 0x02u: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = s0[k] * s1[k]; break; } // MUL
				case 0x03u: { const Vec4 s2 = read_src(2); for (int k = 0; k < 4; ++k) res[k] = s0[k] + s2[k]; break; } // ADD (src0 + src2!)
				case 0x04u: { const Vec4 s1 = read_src(1), s2 = read_src(2); for (int k = 0; k < 4; ++k) res[k] = s0[k] * s1[k] + s2[k]; break; } // MAD
				case 0x05u: { const Vec4 s1 = read_src(1); res = make_splat(s0[0]*s1[0] + s0[1]*s1[1] + s0[2]*s1[2]); break; } // DP3
				case 0x06u: { const Vec4 s1 = read_src(1); res = make_splat(s0[0]*s1[0] + s0[1]*s1[1] + s0[2]*s1[2] + s1[3]); break; } // DPH
				case 0x07u: { const Vec4 s1 = read_src(1); res = make_splat(s0[0]*s1[0] + s0[1]*s1[1] + s0[2]*s1[2] + s0[3]*s1[3]); break; } // DP4
				case 0x08u: { const Vec4 s1 = read_src(1); res = make_vec4(1.f, s0[1]*s1[1], s0[2], s1[3]); break; } // DST
				case 0x09u: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = std::min(s0[k], s1[k]); break; } // MIN
				case 0x0Au: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = std::max(s0[k], s1[k]); break; } // MAX
				case 0x0Bu: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = (s0[k] <  s1[k]) ? 1.f : 0.f; break; } // SLT
				case 0x0Cu: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = (s0[k] >= s1[k]) ? 1.f : 0.f; break; } // SGE
				case 0x0Eu: { for (int k = 0; k < 4; ++k) res[k] = s0[k] - std::floor(s0[k]); break; } // FRC
				case 0x0Fu: { for (int k = 0; k < 4; ++k) res[k] = std::floor(s0[k]); break; } // FLR
				case 0x10u: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = (s0[k] == s1[k]) ? 1.f : 0.f; break; } // SEQ
				case 0x11u: { res = make_splat(0.f); break; } // SFL
				case 0x12u: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = (s0[k] >  s1[k]) ? 1.f : 0.f; break; } // SGT
				case 0x13u: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = (s0[k] <= s1[k]) ? 1.f : 0.f; break; } // SLE
				case 0x14u: { const Vec4 s1 = read_src(1); for (int k = 0; k < 4; ++k) res[k] = (s0[k] != s1[k]) ? 1.f : 0.f; break; } // SNE
				case 0x15u: { res = make_splat(1.f); break; } // STR
				case 0x16u: { for (int k = 0; k < 4; ++k) res[k] = (s0[k] > 0.f) ? 1.f : ((s0[k] < 0.f) ? -1.f : 0.f); break; } // SSG
				default: break;
				}

				if (d0_saturate)
				{
					for (int k = 0; k < 4; ++k) res[k] = std::clamp(res[k], 0.f, 1.f);
				}

				bool wmask[4] = {vec_mask[0], vec_mask[1], vec_mask[2], vec_mask[3]};
				if (d0_cond_test_enable)
				{
					bool cm[4];
					test_cond(get_cond(), d0_cond, cm);
					for (int k = 0; k < 4; ++k) wmask[k] = wmask[k] && cm[k];
				}

				if (d0_cond_upd_0) reg_mov(cc[0], res, wmask);
				if (d0_cond_upd_1) reg_mov(cc[1], res, wmask);

				if (d0_dst_tmp == 0x3Fu && !d0_vec_result)
				{
					reg_mov(cc[d0_cond_reg_sel_1], res, wmask);
				}
				else
				{
					if (d0_vec_result && d3_dst < 16u)
					{
						reg_mov(dest[d3_dst], res, wmask);
					}
					if (d0_dst_tmp != 0x3Fu)
					{
						reg_mov(temp[d0_dst_tmp & 31u], res, wmask);
					}
				}
			}

			// Scalar unit
			if (sca_opcode != 0u)
			{
				bool is_branch = false;
				Vec4 sres = make_splat(0.f);
				switch (sca_opcode)
				{
				case 0x08u: // BRA
					is_branch = true;
					if (dynamic_branch()) pc = static_cast<uint32_t>(addr_reg[d0_addr_reg_sel_1][0]) & 511u;
					break;
				case 0x09u: // BRI
					is_branch = true;
					if (dynamic_branch()) pc = branch_addr();
					break;
				case 0x0Au: // CAL
					is_branch = true;
					if (dynamic_branch() && stack_ptr < 16u)
					{
						callstack[stack_ptr++] = pc;
						pc = branch_addr();
					}
					break;
				case 0x0Bu: // CLI
					is_branch = true;
					break;
				case 0x0Cu: // RET
					is_branch = true;
					if (dynamic_branch())
					{
						if (stack_ptr == 0u) { end_flag = true; }
						else { pc = callstack[--stack_ptr]; }
					}
					break;
				case 0x11u: // BRB
					is_branch = true;
					if (static_branch()) pc = branch_addr();
					break;
				case 0x12u: // CLB
					is_branch = true;
					if (static_branch() && stack_ptr < 16u)
					{
						callstack[stack_ptr++] = pc;
						pc = branch_addr();
					}
					break;
				case 0x13u: // PSH
				case 0x14u: // POP
					is_branch = true;
					break;
				default:
				{
					const Vec4 s2v = read_src(2);
					float sv = s2v[0];
					switch (sca_opcode)
					{
					case 0x01u: sres = make_splat(sv); break; // MOV
					case 0x02u: sres = make_splat(safe_div(1.f, sv)); break; // RCP
					case 0x03u: sres = make_splat(std::clamp(safe_div(1.f, sv), 5.42101e-20f, 1.884467e19f)); break; // RCC
					case 0x04u: sres = make_splat(safe_div(1.f, std::sqrt(std::max(std::fabs(sv), 1e-30f)))); break; // RSQ
					case 0x05u: sres = make_splat(std::exp2(sv)); break; // EXP
					case 0x06u: sres = make_splat(std::log2(std::max(std::fabs(sv), 1e-30f))); break; // LOG
					case 0x07u: // LIT
					{
						const float ndl = std::max(s2v[0], 0.f);
						const float ndh = std::max(s2v[1], 0.f);
						const float exp = std::clamp(s2v[3], -128.f, 128.f);
						const float spec = (s2v[0] > 0.f) ? std::pow(ndh, exp) : 0.f;
						sres = make_vec4(1.f, ndl, spec, 1.f);
						break;
					}
					case 0x0Du: sres = make_splat(std::log2(std::max(std::fabs(sv), 1e-30f))); break; // LG2
					case 0x0Eu: sres = make_splat(std::exp2(sv)); break; // EX2
					case 0x0Fu: sres = make_splat(std::sin(sv)); break; // SIN
					case 0x10u: sres = make_splat(std::cos(sv)); break; // COS
					default: break;
					}
					break;
				}
				}

				if (!is_branch)
				{
					if (d0_saturate)
					{
						for (int k = 0; k < 4; ++k) sres[k] = std::clamp(sres[k], 0.f, 1.f);
					}
					bool wmask[4] = {sca_mask[0], sca_mask[1], sca_mask[2], sca_mask[3]};
					if (d0_cond_test_enable)
					{
						bool cm[4];
						test_cond(get_cond(), d0_cond, cm);
						for (int k = 0; k < 4; ++k) wmask[k] = wmask[k] && cm[k];
					}
					if (d3_sca_dst == 0x3Fu)
					{
						if (!d0_vec_result && d3_dst < 16u)
						{
							reg_mov(dest[d3_dst], sres, wmask);
						}
						else
						{
							reg_mov(cc[d0_cond_reg_sel_1], sres, wmask);
						}
					}
					else
					{
						reg_mov(temp[d3_sca_dst & 31u], sres, wmask);
					}
				}
			}
		}

		// Apply RSX viewport scale/offset transform (Y-flipped for WebGPU NDC +1=top, Z in [0, 1])
		WgpuVertex out{};
		const float px = dest[0][0] * ctx.scale_offset.sx + dest[0][3] * ctx.scale_offset.ox;
		const float py = dest[0][1] * ctx.scale_offset.sy + dest[0][3] * ctx.scale_offset.oy;
		const float pz = dest[0][2] * ctx.scale_offset.sz + dest[0][3] * ctx.scale_offset.oz;
		const float pw = dest[0][3];

		out.pos[0] = std::isfinite(px) ? px : 0.f;
		out.pos[1] = std::isfinite(py) ? py : 0.f;
		out.pos[2] = std::isfinite(pz) ? pz : 0.5f;
		out.pos[3] = (std::isfinite(pw) && std::fabs(pw) > 1e-7f) ? pw : 1.f;

		// Copy vertex outputs to WgpuVertex interpolators.
		// If output_mask bit 0 (COL0) is disabled, default COL0 to white (1,1,1,1) for fallback safety.
		if (ctx.output_mask != 0 && (ctx.output_mask & (1u << 0)) == 0)
		{
			out.col0[0] = out.col0[1] = out.col0[2] = out.col0[3] = 1.f;
		}
		else
		{
			std::memcpy(out.col0, dest[1].v, 16);
		}
		std::memcpy(out.col1, dest[2].v, 16);
		std::memcpy(out.fogc, dest[5].v, 16);
		std::memcpy(out.tc0,  dest[7].v, 16);
		std::memcpy(out.tc1,  dest[8].v, 16);
		std::memcpy(out.tc2,  dest[9].v, 16);
		std::memcpy(out.tc3,  dest[10].v, 16);
		std::memcpy(out.tc4,  dest[11].v, 16);
		std::memcpy(out.tc5,  dest[12].v, 16);
		std::memcpy(out.tc6,  dest[13].v, 16);
		std::memcpy(out.tc7,  dest[14].v, 16);

		return out;
	}
} // namespace rsx_vp_cpu
