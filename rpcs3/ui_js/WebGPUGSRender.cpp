#include "stdafx.h"
#include "WebGPUGSRender.h"
#include "WebGPUCmdStream.h"
#include "Emu/Memory/vm.h"
#include "Emu/RSX/gcm_enums.h"
#include "Emu/RSX/rsx_methods.h"
#include "Emu/RSX/rsx_utils.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#include <vector>

std::atomic<u64> g_webgpu_flip_count{0};
std::atomic<u64> g_webgpu_draw_count{0};
std::atomic<u64> g_webgpu_clear_count{0};
std::atomic<u32> g_webgpu_last_prim{0};
std::atomic<u32> g_webgpu_last_cmd{0};
std::atomic<u32> g_webgpu_last_verts{0};
std::atomic<u32> g_webgpu_last_surf_w{0};
std::atomic<u32> g_webgpu_last_surf_h{0};
std::atomic<u32> g_webgpu_content_frames{0};

std::atomic<u32> g_webgpu_fb_addr{0};
std::atomic<u32> g_webgpu_fb_width{0};
std::atomic<u32> g_webgpu_fb_height{0};
std::atomic<u32> g_webgpu_fb_pitch{0};
std::atomic<u64> g_webgpu_fb_host{0};
std::atomic<u32> g_webgpu_clear_color{0xFF000000u};
std::atomic<u64> g_webgpu_tex_host{0};
std::atomic<u32> g_webgpu_tex_w{0};
std::atomic<u32> g_webgpu_tex_h{0};
std::atomic<u32> g_webgpu_tex_pitch{0};
std::atomic<u64> g_webgpu_tex_flip{0};

namespace
{
	inline float read_be_f32(const u8* p)
	{
		return reinterpret_cast<const be_t<f32>*>(p)->value();
	}

	inline u16 read_be_u16(const u8* p)
	{
		return (static_cast<u16>(p[0]) << 8) | static_cast<u16>(p[1]);
	}

	inline s16 read_be_s16(const u8* p)
	{
		return static_cast<s16>(read_be_u16(p));
	}

	inline u32 read_be_u32(const u8* p)
	{
		return (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) |
		       (static_cast<u32>(p[2]) << 8) | static_cast<u32>(p[3]);
	}

	inline float half_to_float(u16 h)
	{
		const u32 sign = (h >> 15) & 1u;
		const u32 exp  = (h >> 10) & 0x1Fu;
		const u32 mant = h & 0x3FFu;
		u32 f = 0;
		if (exp == 0)
		{
			if (mant == 0)
			{
				f = sign << 31;
			}
			else
			{
				float v = std::ldexp(static_cast<float>(mant), -24);
				return sign ? -v : v;
			}
		}
		else if (exp == 31)
		{
			f = (sign << 31) | 0x7F800000u | (mant << 13);
		}
		else
		{
			f = (sign << 31) | ((exp + 112u) << 23) | (mant << 13);
		}
		float out;
		std::memcpy(&out, &f, sizeof(out));
		return out;
	}

	void read_vertex_attr(const u8* ptr, rsx::vertex_base_type type, u8 count, float out[4],
	                      float def0, float def1, float def2, float def3)
	{
		out[0] = def0; out[1] = def1; out[2] = def2; out[3] = def3;
		if (!ptr || count == 0) return;
		const u8 n = std::min<u8>(count, 4);
		switch (type)
		{
		case rsx::vertex_base_type::f:
			for (u8 i = 0; i < n; ++i) out[i] = read_be_f32(ptr + i * 4);
			break;
		case rsx::vertex_base_type::sf:
			for (u8 i = 0; i < n; ++i) out[i] = half_to_float(read_be_u16(ptr + i * 2));
			break;
		case rsx::vertex_base_type::s1:
			for (u8 i = 0; i < n; ++i) out[i] = std::max(-1.0f, static_cast<float>(read_be_s16(ptr + i * 2)) / 32767.0f);
			break;
		case rsx::vertex_base_type::s32k:
			for (u8 i = 0; i < n; ++i) out[i] = static_cast<float>(read_be_s16(ptr + i * 2));
			break;
		case rsx::vertex_base_type::ub:
			for (u8 i = 0; i < n; ++i) out[i] = static_cast<float>(ptr[i]) / 255.0f;
			break;
		case rsx::vertex_base_type::ub256:
			for (u8 i = 0; i < n; ++i) out[i] = static_cast<float>(ptr[i]);
			break;
		case rsx::vertex_base_type::cmp:
		{
			const u32 v = read_be_u32(ptr);
			auto sext = [](u32 val, int bits) -> float {
				const u32 mask = 1u << (bits - 1);
				const s32 s = static_cast<s32>((val ^ mask) - mask);
				return static_cast<float>(s) / static_cast<float>((1u << (bits - 1)) - 1u);
			};
			out[0] = sext(v & 0x7FFu, 11);
			out[1] = sext((v >> 11) & 0x7FFu, 11);
			out[2] = sext((v >> 22) & 0x3FFu, 10);
			out[3] = 1.0f;
			break;
		}
		}
	}

	u32 morton_offset(u32 x, u32 y, u32 w, u32 h)
	{
		u32 off = 0, shift = 0, mx = w - 1u, my = h - 1u;
		while (mx || my)
		{
			if (mx) { off |= (x & 1u) << shift; x >>= 1; ++shift; mx >>= 1; }
			if (my) { off |= (y & 1u) << shift; y >>= 1; ++shift; my >>= 1; }
		}
		return off;
	}

	void decode_dxt_color_block(const u8* blk, u8 rgb[16][4], bool allow_transparent)
	{
		const u32 c0 = (u32(blk[0]) << 8) | blk[1];
		const u32 c1 = (u32(blk[2]) << 8) | blk[3];
		const u32 bits = u32(blk[4]) | (u32(blk[5]) << 8) | (u32(blk[6]) << 16) | (u32(blk[7]) << 24);
		u8 pal[4][4];
		pal[0][0] = static_cast<u8>(((c0 >> 11) & 0x1Fu) << 3);
		pal[0][1] = static_cast<u8>(((c0 >> 5)  & 0x3Fu) << 2);
		pal[0][2] = static_cast<u8>((c0 & 0x1Fu) << 3);
		pal[0][3] = 255;
		pal[1][0] = static_cast<u8>(((c1 >> 11) & 0x1Fu) << 3);
		pal[1][1] = static_cast<u8>(((c1 >> 5)  & 0x3Fu) << 2);
		pal[1][2] = static_cast<u8>((c1 & 0x1Fu) << 3);
		pal[1][3] = 255;
		if (c0 > c1 || !allow_transparent)
		{
			for (int c = 0; c < 3; ++c)
			{
				pal[2][c] = static_cast<u8>((2u * pal[0][c] + pal[1][c]) / 3u);
				pal[3][c] = static_cast<u8>((pal[0][c] + 2u * pal[1][c]) / 3u);
			}
			pal[2][3] = 255;
			pal[3][3] = 255;
		}
		else
		{
			for (int c = 0; c < 3; ++c) pal[2][c] = static_cast<u8>((pal[0][c] + pal[1][c]) / 2u);
			pal[2][3] = 255;
			pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
		}
		for (int i = 0; i < 16; ++i)
		{
			const u32 sel = (bits >> (2 * i)) & 3u;
			std::memcpy(rgb[i], pal[sel], 4);
		}
	}

	// Decode bound fragment_textures[0] into an RGBA8 WgpuTextureData if supported.
	// Returns the texture cache key (0 if untextured or unsupported).
	uint64_t capture_bound_texture(WgpuFrameCommands& frame, std::unordered_set<uint64_t>& sent_keys)
	{
		const auto& tex = rsx::method_registers.fragment_textures[0];
		if (!tex.enabled()) return 0;
		const u32 tw = tex.width();
		const u32 th = tex.height();
		if (!tw || !th || tw > 4096u || th > 4096u || !tex.offset()) return 0;

		const u32 taddr = rsx::get_address(tex.offset(), tex.location());
		if (!taddr) return 0;
		const u8* const tbase = static_cast<const u8*>(vm::base(taddr));
		if (!tbase) return 0;

		const u32 tfmt = tex.format();
		const u32 tbf  = tfmt & ~0x60u;
		const bool tlin = (tfmt & 0x20u) != 0u;
		const bool is_pow2 = (tw & (tw - 1u)) == 0u && (th & (th - 1u)) == 0u;
		const bool supported =
			(tbf == 0x85u || tbf == 0x82u || tbf == 0x83u || tbf == 0x81u || tbf == 0x86u || tbf == 0x87u || tbf == 0x88u) &&
			(tlin || is_pow2 || tbf == 0x86u || tbf == 0x87u || tbf == 0x88u);
		if (!supported) return 0;

		// Fast content fingerprint (addr + dims + fmt + 4 sampled words)
		uint64_t key = (static_cast<uint64_t>(taddr) << 32) ^ (static_cast<uint64_t>(tw) << 16) ^
		               static_cast<uint64_t>(th) ^ (static_cast<uint64_t>(tfmt) << 24);
		key ^= static_cast<uint64_t>(read_be_u32(tbase)) * 0x9E3779B97F4A7C15ull;
		if (key == 0) key = 1;

		if (sent_keys.count(key)) return key;
		if (sent_keys.size() > 512) sent_keys.clear();
		sent_keys.insert(key);

		WgpuTextureData td;
		td.key = key;
		td.width = tw;
		td.height = th;
		td.rgba.resize(static_cast<size_t>(tw) * th * 4u);

		const u32 raw_pitch = tex.pitch();
		if (tbf == 0x86u || tbf == 0x87u || tbf == 0x88u) // DXT1 / DXT3 / DXT5
		{
			const u32 blk_bytes = (tbf == 0x86u) ? 8u : 16u;
			const u32 bx_count = std::max(1u, (tw + 3u) >> 2);
			const u32 by_count = std::max(1u, (th + 3u) >> 2);
			const u32 tpitch = raw_pitch ? raw_pitch : bx_count * blk_bytes;
			for (u32 by = 0; by < by_count; ++by)
			{
				for (u32 bx = 0; bx < bx_count; ++bx)
				{
					const u8* blk = tbase + static_cast<u64>(by) * tpitch + static_cast<u64>(bx) * blk_bytes;
					u8 pix[16][4];
					if (tbf == 0x86u)
					{
						decode_dxt_color_block(blk, pix, true);
					}
					else if (tbf == 0x87u) // DXT3
					{
						decode_dxt_color_block(blk + 8, pix, false);
						for (int i = 0; i < 16; ++i)
						{
							const u8 a4 = (blk[i >> 1] >> ((i & 1) * 4)) & 0xFu;
							pix[i][3] = static_cast<u8>(a4 * 17u);
						}
					}
					else // DXT5
					{
						decode_dxt_color_block(blk + 8, pix, false);
						const u8 a0 = blk[0], a1 = blk[1];
						u8 apal[8];
						apal[0] = a0; apal[1] = a1;
						if (a0 > a1)
						{
							for (int k = 1; k <= 6; ++k) apal[k + 1] = static_cast<u8>(((7 - k) * a0 + k * a1) / 7);
						}
						else
						{
							for (int k = 1; k <= 4; ++k) apal[k + 1] = static_cast<u8>(((5 - k) * a0 + k * a1) / 5);
							apal[6] = 0; apal[7] = 255;
						}
						u64 abits = 0;
						for (int b = 0; b < 6; ++b) abits |= static_cast<u64>(blk[2 + b]) << (b * 8);
						for (int i = 0; i < 16; ++i) pix[i][3] = apal[(abits >> (3 * i)) & 7u];
					}
					for (u32 py = 0; py < 4u && (by * 4u + py) < th; ++py)
					{
						for (u32 px = 0; px < 4u && (bx * 4u + px) < tw; ++px)
						{
							u8* dst = td.rgba.data() + (static_cast<size_t>(by * 4u + py) * tw + (bx * 4u + px)) * 4u;
							std::memcpy(dst, pix[py * 4u + px], 4);
						}
					}
				}
			}
		}
		else
		{
			const u32 bpp = (tbf == 0x85u) ? 4u : (tbf == 0x81u ? 1u : 2u);
			const u32 tpitch = raw_pitch ? raw_pitch : tw * bpp;
			for (u32 y = 0; y < th; ++y)
			{
				u8* dst_row = td.rgba.data() + static_cast<size_t>(y) * tw * 4u;
				for (u32 x = 0; x < tw; ++x)
				{
					const u8* p = tlin
						? (tbase + static_cast<u64>(y) * tpitch + static_cast<u64>(x) * bpp)
						: (tbase + static_cast<u64>(morton_offset(x, y, tw, th)) * bpp);
					u8* dst = dst_row + static_cast<size_t>(x) * 4u;
					if (tbf == 0x85u) // A8R8G8B8 BE -> RGBA8
					{
						dst[0] = p[1]; dst[1] = p[2]; dst[2] = p[3]; dst[3] = p[0];
					}
					else if (tbf == 0x81u) // B8
					{
						dst[0] = dst[1] = dst[2] = p[0]; dst[3] = 255;
					}
					else if (tbf == 0x82u) // A1R5G5B5 BE
					{
						const u32 w16 = read_be_u16(p);
						dst[0] = static_cast<u8>(((w16 >> 10) & 0x1Fu) << 3);
						dst[1] = static_cast<u8>(((w16 >> 5)  & 0x1Fu) << 3);
						dst[2] = static_cast<u8>((w16 & 0x1Fu) << 3);
						dst[3] = (w16 & 0x8000u) ? 255 : 0;
					}
					else // 0x83 A4R4G4B4 BE
					{
						const u32 w16 = read_be_u16(p);
						dst[0] = static_cast<u8>(((w16 >> 8) & 0xFu) * 17u);
						dst[1] = static_cast<u8>(((w16 >> 4) & 0xFu) * 17u);
						dst[2] = static_cast<u8>((w16 & 0xFu) * 17u);
						dst[3] = static_cast<u8>(((w16 >> 12) & 0xFu) * 17u);
					}
				}
			}
		}

		frame.textures.push_back(std::move(td));
		return key;
	}
} // namespace

u64 WebGPUGSRender::get_cycles()
{
	return thread_ctrl::get_cycles(static_cast<named_thread<WebGPUGSRender>&>(*this));
}

WebGPUGSRender::WebGPUGSRender(utils::serial* ar) noexcept : GSRender(ar)
{
	printf("[WebGPUGSRender] constructed\n");
}

void WebGPUGSRender::end()
{
#ifdef __EMSCRIPTEN__
	static thread_local std::unordered_set<uint64_t> s_sent_tex_keys;
	const auto& dc = rsx::method_registers.current_draw_clause;
	const u32 total_elems = dc.empty() ? 0u : dc.debug_total_elements();
	const u32 sw = rsx::method_registers.surface_clip_width();
	const u32 sh = rsx::method_registers.surface_clip_height();

	g_webgpu_draw_count.fetch_add(1, std::memory_order_relaxed);
	g_webgpu_last_prim.store(static_cast<u32>(dc.primitive), std::memory_order_relaxed);
	g_webgpu_last_cmd.store(static_cast<u32>(dc.command), std::memory_order_relaxed);
	g_webgpu_last_verts.store(total_elems, std::memory_order_relaxed);
	g_webgpu_last_surf_w.store(sw, std::memory_order_relaxed);
	g_webgpu_last_surf_h.store(sh, std::memory_order_relaxed);

	if (!dc.empty() && total_elems > 0 && sw > 0 && sh > 0 &&
	    (dc.command == rsx::draw_command::array || dc.command == rsx::draw_command::indexed))
	{
		auto& frame = GetWebGPUCmdStream().Recording();
		// Cap per-frame vertex budget so a huge scene doesn't exhaust WASM heap.
		constexpr size_t kMaxFrameVerts = 200000;
		if (frame.vertices.size() < kMaxFrameVerts)
		{
			if (frame.surf_w == 0) { frame.surf_w = sw; frame.surf_h = sh; }

			const auto& a0 = rsx::method_registers.vertex_arrays_info[0];
			const auto& a3 = rsx::method_registers.vertex_arrays_info[3];
			// Find first valid texcoord attribute (prefer 8, then 9, 1, 2)
			const int uv_candidates[4] = {8, 9, 1, 2};
			int uv_slot = -1;
			for (int c : uv_candidates)
			{
				if (rsx::method_registers.vertex_arrays_info[c].size() >= 2)
				{
					uv_slot = c;
					break;
				}
			}

			const u32 vbase = rsx::method_registers.vertex_data_base_offset();
			const auto resolve_va = [&](u32 rawoff) -> const u8* {
				const u32 a = rsx::get_address(rsx::get_vertex_offset_from_base(vbase, rawoff & 0x7FFFFFFFu), rawoff >> 31);
				return a ? static_cast<const u8*>(vm::base(a)) : nullptr;
			};

			const u8* const pbase = (a0.size() > 0) ? resolve_va(a0.offset()) : nullptr;
			const u8* const cbase = (a3.size() > 0) ? resolve_va(a3.offset()) : nullptr;
			const u8* const ubase = (uv_slot >= 0) ? resolve_va(rsx::method_registers.vertex_arrays_info[uv_slot].offset()) : nullptr;

			if (pbase)
			{
				// Check transform_constants[0..3] for a valid 4x4 MVP / ortho matrix.
				float mat[4][4];
				bool has_mat = false;
				for (int r = 0; r < 4; ++r)
				{
					for (int c = 0; c < 4; ++c)
					{
						union { u32 u; float f; } cv;
						cv.u = rsx::method_registers.transform_constants[r][c];
						mat[r][c] = std::isfinite(cv.f) ? cv.f : 0.f;
						if (mat[r][c] != 0.f) has_mat = true;
					}
				}
				const bool mat_valid = has_mat &&
					(std::fabs(mat[0][0]) + std::fabs(mat[0][1]) + std::fabs(mat[0][2]) > 1e-7f) &&
					(std::fabs(mat[1][0]) + std::fabs(mat[1][1]) + std::fabs(mat[1][2]) > 1e-7f);

				const u32 base_index = rsx::method_registers.vertex_data_base_index();
				const bool is_indexed = (dc.command == rsx::draw_command::indexed);
				const bool idx_u16 = (rsx::method_registers.index_type() == rsx::index_array_type::u16);
				const u32 idx_addr = is_indexed ? rsx::get_address(rsx::method_registers.index_array_address(), rsx::method_registers.index_array_location()) : 0u;
				const u8* const ibase = idx_addr ? static_cast<const u8*>(vm::base(idx_addr)) : nullptr;
				const bool restart_en = is_indexed && rsx::method_registers.restart_index_enabled();
				const u32 restart_idx = rsx::method_registers.restart_index();

				auto fetch_vertex = [&](u32 vidx) -> WgpuVertex {
					WgpuVertex v{};
					float p[4], col[4], uv[4];
					read_vertex_attr(pbase + static_cast<u64>(vidx) * a0.stride(), a0.type(), a0.size(), p, 0.f, 0.f, 0.f, 1.f);
					if (cbase)
						read_vertex_attr(cbase + static_cast<u64>(vidx) * a3.stride(), a3.type(), a3.size(), col, 1.f, 1.f, 1.f, 1.f);
					else
						col[0] = col[1] = col[2] = col[3] = 1.f;
					if (ubase && uv_slot >= 0)
					{
						const auto& au = rsx::method_registers.vertex_arrays_info[uv_slot];
						read_vertex_attr(ubase + static_cast<u64>(vidx) * au.stride(), au.type(), au.size(), uv, 0.f, 0.f, 0.f, 0.f);
					}
					else
					{
						uv[0] = uv[1] = 0.f;
					}

					if (mat_valid)
					{
						float out[4];
						for (int r = 0; r < 4; ++r)
							out[r] = mat[r][0] * p[0] + mat[r][1] * p[1] + mat[r][2] * p[2] + mat[r][3] * p[3];
						if (std::fabs(out[3]) > 1e-6f)
						{
							// Map GL/RSX Z [-w, w] into WebGPU Z [0, w] if negative.
							if (out[2] < 0.f) out[2] = 0.5f * (out[2] + out[3]);
							v.pos[0] = out[0]; v.pos[1] = out[1]; v.pos[2] = out[2]; v.pos[3] = out[3];
						}
						else
						{
							v.pos[0] = p[0]; v.pos[1] = p[1]; v.pos[2] = 0.5f; v.pos[3] = 1.f;
						}
					}
					else if (std::fabs(p[0]) > 2.0f || std::fabs(p[1]) > 2.0f)
					{
						// Screen-space coordinates -> NDC
						v.pos[0] = (p[0] / static_cast<float>(sw)) * 2.0f - 1.0f;
						v.pos[1] = 1.0f - (p[1] / static_cast<float>(sh)) * 2.0f;
						v.pos[2] = std::clamp(p[2], 0.0f, 1.0f);
						v.pos[3] = 1.0f;
					}
					else
					{
						v.pos[0] = p[0]; v.pos[1] = p[1];
						v.pos[2] = std::clamp(p[2] * 0.5f + 0.5f, 0.0f, 1.0f);
						v.pos[3] = (std::fabs(p[3]) > 1e-6f) ? p[3] : 1.0f;
					}
					v.uv[0] = uv[0]; v.uv[1] = uv[1];
					v.col[0] = col[0]; v.col[1] = col[1]; v.col[2] = col[2]; v.col[3] = col[3];
					return v;
				};

				const u32 first_out = static_cast<u32>(frame.vertices.size());
				const u32 cap_elems = std::min<u32>(total_elems, 65536u);
				std::vector<u32> seq;
				seq.reserve(std::min<u32>(cap_elems, 4096u));

				auto flush_seq = [&]() {
					const size_t n = seq.size();
					if (n < 3) { seq.clear(); return; }
					switch (dc.primitive)
					{
					case rsx::primitive_type::triangles:
						for (size_t i = 0; i + 2 < n && frame.vertices.size() + 3 <= kMaxFrameVerts; i += 3)
						{
							frame.vertices.push_back(fetch_vertex(seq[i]));
							frame.vertices.push_back(fetch_vertex(seq[i + 1]));
							frame.vertices.push_back(fetch_vertex(seq[i + 2]));
						}
						break;
					case rsx::primitive_type::triangle_strip:
						for (size_t i = 0; i + 2 < n && frame.vertices.size() + 3 <= kMaxFrameVerts; ++i)
						{
							const u32 i0 = seq[i], i1 = seq[i + 1], i2 = seq[i + 2];
							if (i0 == i1 || i1 == i2 || i0 == i2) continue;
							if (i & 1)
							{
								frame.vertices.push_back(fetch_vertex(i0));
								frame.vertices.push_back(fetch_vertex(i2));
								frame.vertices.push_back(fetch_vertex(i1));
							}
							else
							{
								frame.vertices.push_back(fetch_vertex(i0));
								frame.vertices.push_back(fetch_vertex(i1));
								frame.vertices.push_back(fetch_vertex(i2));
							}
						}
						break;
					case rsx::primitive_type::triangle_fan:
					case rsx::primitive_type::polygon:
						for (size_t i = 1; i + 1 < n && frame.vertices.size() + 3 <= kMaxFrameVerts; ++i)
						{
							frame.vertices.push_back(fetch_vertex(seq[0]));
							frame.vertices.push_back(fetch_vertex(seq[i]));
							frame.vertices.push_back(fetch_vertex(seq[i + 1]));
						}
						break;
					case rsx::primitive_type::quads:
						for (size_t i = 0; i + 3 < n && frame.vertices.size() + 6 <= kMaxFrameVerts; i += 4)
						{
							const WgpuVertex v0 = fetch_vertex(seq[i]);
							const WgpuVertex v1 = fetch_vertex(seq[i + 1]);
							const WgpuVertex v2 = fetch_vertex(seq[i + 2]);
							const WgpuVertex v3 = fetch_vertex(seq[i + 3]);
							frame.vertices.push_back(v0); frame.vertices.push_back(v1); frame.vertices.push_back(v2);
							frame.vertices.push_back(v0); frame.vertices.push_back(v2); frame.vertices.push_back(v3);
						}
						break;
					case rsx::primitive_type::quad_strip:
						for (size_t i = 0; i + 3 < n && frame.vertices.size() + 6 <= kMaxFrameVerts; i += 2)
						{
							const WgpuVertex v0 = fetch_vertex(seq[i]);
							const WgpuVertex v1 = fetch_vertex(seq[i + 1]);
							const WgpuVertex v2 = fetch_vertex(seq[i + 2]);
							const WgpuVertex v3 = fetch_vertex(seq[i + 3]);
							frame.vertices.push_back(v0); frame.vertices.push_back(v1); frame.vertices.push_back(v3);
							frame.vertices.push_back(v0); frame.vertices.push_back(v3); frame.vertices.push_back(v2);
						}
						break;
					default:
						break;
					}
					seq.clear();
				};

				u32 consumed = 0;
				for (const auto& range : dc.get_ranges())
				{
					if (range.count == 0) continue;
					for (u32 k = 0; k < range.count && consumed < cap_elems; ++k, ++consumed)
					{
						if (is_indexed)
						{
							if (!ibase) break;
							const u32 elem = range.first + k;
							const u32 idx = idx_u16
								? static_cast<u32>(read_be_u16(ibase + static_cast<u64>(elem) * 2u))
								: read_be_u32(ibase + static_cast<u64>(elem) * 4u);
							if (restart_en && idx == restart_idx)
							{
								flush_seq();
								continue;
							}
							seq.push_back(idx + base_index);
						}
						else
						{
							seq.push_back(range.first + k + base_index);
						}
					}
					flush_seq();
				}

				const u32 emitted = static_cast<u32>(frame.vertices.size()) - first_out;
				if (emitted >= 3)
				{
					WgpuDrawCmd cmd{};
					cmd.first_vertex = first_out;
					cmd.vertex_count = emitted;
					cmd.tex_key = capture_bound_texture(frame, s_sent_tex_keys);
					cmd.vp_x = rsx::method_registers.viewport_origin_x();
					cmd.vp_y = rsx::method_registers.viewport_origin_y();
					cmd.vp_w = rsx::method_registers.viewport_width();
					cmd.vp_h = rsx::method_registers.viewport_height();
					cmd.blend_enabled = rsx::method_registers.blend_enabled();
					cmd.depth_test = rsx::method_registers.depth_test_enabled();
					cmd.depth_write = rsx::method_registers.depth_write_enabled();
					frame.draws.push_back(cmd);
				}
			}
		}
	}
#endif
	execute_nop_draw();
	rsx::thread::end();
}

void WebGPUGSRender::clear_surface(u32 arg)
{
#ifdef __EMSCRIPTEN__
	const bool clear_col = (arg & RSX_GCM_CLEAR_COLOR_RGBA_MASK) != 0;
	const bool clear_z   = (arg & RSX_GCM_CLEAR_DEPTH_BIT) != 0;
	if (!clear_col && !clear_z) return;

	const u32 r = rsx::method_registers.clear_color_r();
	const u32 g = rsx::method_registers.clear_color_g();
	const u32 b = rsx::method_registers.clear_color_b();
	const u32 a = rsx::method_registers.clear_color_a();
	const u32 argb = (a << 24) | (r << 16) | (g << 8) | b;
	if (clear_col)
	{
		g_webgpu_clear_color.store(argb, std::memory_order_release);
	}

	auto& frame = GetWebGPUCmdStream().Recording();
	const u32 w = rsx::method_registers.surface_clip_width();
	const u32 h = rsx::method_registers.surface_clip_height();
	if (w > 0 && h > 0 && frame.surf_w == 0)
	{
		frame.surf_w = w;
		frame.surf_h = h;
	}
	if (clear_col && frame.draws.empty())
	{
		frame.has_clear = true;
		frame.clear_rgba[0] = static_cast<float>(r) / 255.0f;
		frame.clear_rgba[1] = static_cast<float>(g) / 255.0f;
		frame.clear_rgba[2] = static_cast<float>(b) / 255.0f;
		frame.clear_rgba[3] = 1.0f;
	}
	if (clear_z)
	{
		frame.clear_depth = true;
	}

	g_webgpu_clear_count.fetch_add(1, std::memory_order_relaxed);
#endif
}

void WebGPUGSRender::flip(const rsx::display_flip_info_t& info)
{
	if (info.buffer < display_buffers_count)
	{
		const auto& db = display_buffers[info.buffer];
		const u32 off       = db.offset;
		const u32 w         = db.width;
		const u32 h         = db.height;
		const u32 raw_pitch = db.pitch;
		const u32 pitch = raw_pitch ? raw_pitch : w * 4;
		const u32 addr  = rsx::get_address(off, CELL_GCM_LOCATION_LOCAL);
		const u64 host  = addr ? reinterpret_cast<uintptr_t>(vm::base(addr)) : 0;
		g_webgpu_fb_pitch.store(pitch, std::memory_order_relaxed);
		g_webgpu_fb_width.store(w, std::memory_order_relaxed);
		g_webgpu_fb_height.store(h, std::memory_order_relaxed);
		g_webgpu_fb_host.store(host, std::memory_order_relaxed);
		g_webgpu_fb_addr.store(addr, std::memory_order_release);

		auto& frame = GetWebGPUCmdStream().Recording();
		if (w > 0 && h > 0)
		{
			frame.surf_w = w;
			frame.surf_h = h;
		}
	}

	const u64 next_flip = g_webgpu_flip_count.load(std::memory_order_relaxed) + 1;
	GetWebGPUCmdStream().Publish(next_flip);
	g_webgpu_flip_count.store(next_flip, std::memory_order_release);
}
