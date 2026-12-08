#include "stdafx.h"
#include "WebGPUGSRender.h"
#include "WebGPUCmdStream.h"
#include "WasmPerformance.h"
#include "RSXVertexExec.h"
#include "Emu/Memory/vm.h"
#include "Emu/RSX/gcm_enums.h"
#include "Emu/RSX/rsx_methods.h"
#include "Emu/RSX/rsx_utils.h"
#include "Emu/RSX/Program/program_util.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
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

#if defined(__EMSCRIPTEN__)
extern std::atomic<u32> g_wasm_texture_write_seq[48];
#endif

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

	inline u32 fp_swap16(u32 w)
	{
		return ((w & 0x00FF00FFu) << 8u) | ((w & 0xFF00FF00u) >> 8u);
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

	inline u8 float_to_unorm8(float v)
	{
		if (!std::isfinite(v)) return 0;
		return static_cast<u8>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f);
	}

	// Non-throwing, bounds-checked RSX address resolver for WASM (-fno-exceptions).
	// rsx::get_address() calls fmt::throw_exception() (which lowers to `unreachable`
	// and kills the RSX worker thread) if a stale/unused attribute, texture, or shader
	// register holds an unmapped offset.
	u32 safe_rsx_addr(u32 offset, u32 location, u32 min_bytes = 4u)
	{
		const auto* render = rsx::get_current_renderer();
		if (!render) return 0u;
		u32 ea = 0u;
		switch (location)
		{
		case CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER:
		case CELL_GCM_LOCATION_LOCAL:
			if (offset < render->local_mem_size && render->local_mem_size - offset >= min_bytes)
				ea = rsx::constants::local_mem_base + offset;
			break;
		case CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER:
		case CELL_GCM_LOCATION_MAIN:
		{
			const u32 mapped = (offset < render->main_mem_size) ? render->iomap_table.get_addr(offset) : u32{umax};
			if (mapped != u32{umax} && render->main_mem_size - offset >= min_bytes)
				ea = mapped;
			break;
		}
		default:
			break;
		}
		if (!ea || !vm::check_addr(ea, vm::page_readable, min_bytes))
			return 0u;
		return ea;
	}

	u32 get_active_color_surface_addr()
	{
		const auto target = rsx::method_registers.surface_color_target();
		if (target == rsx::surface_target::none) return 0u;
		const u32 idx = (target == rsx::surface_target::surface_b) ? 1u : 0u;
		return safe_rsx_addr(rsx::method_registers.surface_offset(idx), rsx::method_registers.surface_dma(idx), 4u);
	}

	u32 get_active_depth_surface_addr()
	{
		return safe_rsx_addr(rsx::method_registers.surface_z_offset(), rsx::method_registers.surface_z_dma(), 4u);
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

	void read_register_vertex_attr(const rsx::register_vertex_data_info& info, float out[4])
	{
		out[0] = 0.f; out[1] = 0.f; out[2] = 0.f; out[3] = 1.f;
		if (info.size == 0) return;
		const u8 n = std::min<u8>(info.size, 4);
		switch (info.type)
		{
		case rsx::vertex_base_type::f:
			for (u8 i = 0; i < n; ++i)
			{
				float f;
				std::memcpy(&f, &info.data[i], sizeof(f));
				out[i] = f;
			}
			break;
		case rsx::vertex_base_type::ub:
		{
			const u32 w = info.data[0];
			if (n > 0) out[0] = ((w >> 0)  & 0xFFu) / 255.0f;
			if (n > 1) out[1] = ((w >> 8)  & 0xFFu) / 255.0f;
			if (n > 2) out[2] = ((w >> 16) & 0xFFu) / 255.0f;
			if (n > 3) out[3] = ((w >> 24) & 0xFFu) / 255.0f;
			break;
		}
		case rsx::vertex_base_type::s1:
			for (u8 i = 0; i < n; ++i)
			{
				const u16 u = static_cast<u16>((info.data[i >> 1] >> ((i & 1) * 16)) & 0xFFFFu);
				out[i] = std::max(-1.0f, static_cast<float>(static_cast<s16>(u)) / 32767.0f);
			}
			break;
		case rsx::vertex_base_type::s32k:
			for (u8 i = 0; i < n; ++i)
			{
				const u16 u = static_cast<u16>((info.data[i >> 1] >> ((i & 1) * 16)) & 0xFFFFu);
				out[i] = static_cast<float>(static_cast<s16>(u));
			}
			break;
		case rsx::vertex_base_type::sf:
			for (u8 i = 0; i < n; ++i)
			{
				const u16 u = static_cast<u16>((info.data[i >> 1] >> ((i & 1) * 16)) & 0xFFFFu);
				out[i] = half_to_float(u);
			}
			break;
		default:
			break;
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
		// S3TC/DXT blocks on RSX (NV40) store RGB565 endpoints and 2-bit indices in little-endian order.
		const u32 c0 = u32(blk[0]) | (u32(blk[1]) << 8);
		const u32 c1 = u32(blk[2]) | (u32(blk[3]) << 8);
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

	// Decode bound fragment_textures[unit] into an RGBA8 WgpuTextureData if supported.
	// Also returns the RSX address via `out_rsx_addr` so GSH_WebGPUJs can bind live RTTs.
	uint64_t capture_bound_texture_unit(u32 unit, WgpuFrameCommands& frame,
	                                    std::unordered_set<uint64_t>& sent_keys,
	                                    u32& out_rsx_addr, bool& out_enabled, u32& out_skip_fmt)
	{
		out_rsx_addr = 0;
		out_enabled = false;
		if (unit >= rsx::method_registers.fragment_textures.size()) return 0;
		const auto& tex = rsx::method_registers.fragment_textures[unit];
		if (!tex.enabled()) return 0;
		out_enabled = true;

		const u32 fmt_reg = rsx::method_registers.registers[NV4097_SET_TEXTURE_FORMAT + (unit * 8u)];
		const u32 dim_raw = std::clamp((fmt_reg >> 4u) & 0xFu, 1u, 3u);
		const u32 rect_reg = rsx::method_registers.registers[NV4097_SET_TEXTURE_IMAGE_RECT + (unit * 8u)];
		const u32 tw = (rect_reg >> 16u) & 0xFFFFu;
		const u32 th = (dim_raw == 1u) ? 1u : (rect_reg & 0xFFFFu);
		if (!tw || !th || tw > 4096u || th > 4096u) { out_skip_fmt = 0x201u; return 0; }
		if (!tex.offset()) { out_skip_fmt = 0x202u; return 0; }

		const u32 taddr = safe_rsx_addr(tex.offset(), tex.location(), 16u);
		if (!taddr) { out_skip_fmt = 0x300u; return 0; }
		out_rsx_addr = taddr;

		const u8* const tbase = static_cast<const u8*>(vm::base(taddr));
		if (!tbase) { out_skip_fmt = 0x400u; return 0; }

		const u32 tfmt = tex.format();
		const u32 tbf  = tfmt & ~0x60u;
		const bool tlin = (tfmt & 0x20u) != 0u;
		const bool is_pow2 = (tw & (tw - 1u)) == 0u && (th & (th - 1u)) == 0u;
		const bool is_dxt = (tbf == 0x86u || tbf == 0x87u || tbf == 0x88u);
		const bool supported_fmt =
			is_dxt ||
			tbf == 0x85u || // A8R8G8B8
			tbf == 0x9Eu || // D8R8G8B8
			tbf == 0x82u || // A1R5G5B5
			tbf == 0x9Du || // D1R5G5B5
			tbf == 0x83u || // A4R4G4B4
			tbf == 0x84u || // R5G6B5
			tbf == 0x81u || // B8
			tbf == 0x8Bu || // G8B8
			tbf == 0x9Fu || // X16
			tbf == 0x9Au;   // W16_Z16_Y16_X16_FLOAT
		if (!supported_fmt || (!tlin && !is_pow2 && !is_dxt)) { out_skip_fmt = (0x500u | tfmt); return 0; }

		const u32 raw_pitch = tex.pitch();
		u32 bpp = 2u;
		u32 blk_bytes = 8u;
		u32 bx_count = 1u;
		u32 by_count = 1u;
		u32 tpitch = 0u;
		u64 max_need = 0ull;
		if (is_dxt)
		{
			blk_bytes = (tbf == 0x86u) ? 8u : 16u;
			bx_count = std::max(1u, (tw + 3u) >> 2);
			by_count = std::max(1u, (th + 3u) >> 2);
			tpitch = raw_pitch ? raw_pitch : bx_count * blk_bytes;
			max_need = (by_count > 0 ? static_cast<u64>(by_count - 1u) * tpitch : 0ull) + static_cast<u64>(bx_count) * blk_bytes;
		}
		else
		{
			if (tbf == 0x85u || tbf == 0x9Eu) bpp = 4u;
			else if (tbf == 0x81u) bpp = 1u;
			else if (tbf == 0x9Au) bpp = 8u;
			tpitch = raw_pitch ? raw_pitch : tw * bpp;
			max_need = tlin
				? ((th > 0 ? static_cast<u64>(th - 1u) * tpitch : 0ull) + static_cast<u64>(tw) * bpp)
				: (static_cast<u64>(tw) * th * bpp);
		}
		if (max_need == 0ull || max_need > 0x10000000ull || !vm::check_addr(taddr, vm::page_readable, static_cast<u32>(max_need))) return 0;

		const auto remap = tex.decoded_remap();

		// Content fingerprint across the full texture so dynamic updates (e.g., Scaleform font atlases)
		// invalidate the cache even when pixel (0,0) does not change.
		uint64_t key = (static_cast<uint64_t>(taddr) << 32) ^ (static_cast<uint64_t>(tw) << 16) ^
		               static_cast<uint64_t>(th) ^ (static_cast<uint64_t>(tfmt) << 24);
		key ^= static_cast<uint64_t>(remap.encoded) * 0x517CC1B727220A95ull;
		if (max_need >= 4ull)
		{
			const u64 limit = max_need - 4ull;
			if (tbf == 0x81u || max_need <= 65536ull)
			{
				const u64 stride = (max_need <= 16384ull) ? 8ull : 16ull;
				for (u64 off = 0; off <= limit; off += stride)
				{
					key ^= static_cast<uint64_t>(read_be_u32(tbase + off));
					key *= 0x9E3779B97F4A7C15ull;
				}
			}
			else
			{
				const u64 step = std::max<u64>(4ull, limit / 64ull);
				for (u64 off = 0; off <= limit; off += step)
				{
					key ^= static_cast<uint64_t>(read_be_u32(tbase + off));
					key *= 0x9E3779B97F4A7C15ull;
				}
			}
			key ^= static_cast<uint64_t>(read_be_u32(tbase + limit)) * 0xBF58476D1CE4E5B9ull;
		}
		else
		{
			key ^= static_cast<uint64_t>(tbase[0]) * 0x9E3779B97F4A7C15ull;
		}
		if (key == 0) key = 1;

		if (sent_keys.count(key)) return key;
		if (sent_keys.size() > 1024) sent_keys.clear();
		sent_keys.insert(key);

		WgpuTextureData td;
		td.key = key;
		td.width = tw;
		td.height = th;
		td.rgba.resize(static_cast<size_t>(tw) * th * 4u);

		if (is_dxt)
		{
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
					else if (tbf == 0x9Eu) // D8R8G8B8 BE -> RGB8 + A=255
					{
						dst[0] = p[1]; dst[1] = p[2]; dst[2] = p[3]; dst[3] = 255;
					}
					else if (tbf == 0x81u) // B8 (replicate to ARGB before unified RSX channel remap)
					{
						dst[0] = dst[1] = dst[2] = dst[3] = p[0];
					}
					else if (tbf == 0x8Bu) // G8B8
					{
						dst[0] = p[0]; dst[1] = p[0]; dst[2] = p[1]; dst[3] = p[1];
					}
					else if (tbf == 0x9Fu) // X16
					{
						const u8 v = p[0]; // high byte of BE u16
						dst[0] = dst[1] = dst[2] = v; dst[3] = 255;
					}
					else if (tbf == 0x9Au) // W16_Z16_Y16_X16_FLOAT (BE FP16 RGBA)
					{
						dst[0] = float_to_unorm8(half_to_float(read_be_u16(p + 0)));
						dst[1] = float_to_unorm8(half_to_float(read_be_u16(p + 2)));
						dst[2] = float_to_unorm8(half_to_float(read_be_u16(p + 4)));
						dst[3] = float_to_unorm8(half_to_float(read_be_u16(p + 6)));
					}
					else if (tbf == 0x84u) // R5G6B5 BE
					{
						const u32 w16 = read_be_u16(p);
						dst[0] = static_cast<u8>(((w16 >> 11) & 0x1Fu) << 3);
						dst[1] = static_cast<u8>(((w16 >> 5)  & 0x3Fu) << 2);
						dst[2] = static_cast<u8>((w16 & 0x1Fu) << 3);
						dst[3] = 255;
					}
					else if (tbf == 0x82u || tbf == 0x9Du) // A1R5G5B5 / D1R5G5B5 BE
					{
						const u32 w16 = read_be_u16(p);
						dst[0] = static_cast<u8>(((w16 >> 10) & 0x1Fu) << 3);
						dst[1] = static_cast<u8>(((w16 >> 5)  & 0x1Fu) << 3);
						dst[2] = static_cast<u8>((w16 & 0x1Fu) << 3);
						dst[3] = (tbf == 0x9Du || (w16 & 0x8000u)) ? 255 : 0;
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

		if (remap.encoded != RSX_TEXTURE_REMAP_IDENTITY)
		{
			const size_t total_px = static_cast<size_t>(tw) * th;
			u8* px = td.rgba.data();
			for (size_t i = 0; i < total_px; ++i, px += 4)
			{
				const std::array<u8, 4> argb = { px[3], px[0], px[1], px[2] };
				const auto out = remap.remap<u8>(argb, 0u, 255u);
				px[0] = out[1];
				px[1] = out[2];
				px[2] = out[3];
				px[3] = out[0];
			}
		}

		frame.textures.push_back(std::move(td));
		return key;
	}

	// Capture active RSX Fragment Program bytecode into `frame.frag_programs` (deduplicated by hash).
	// Returns 0 if no valid fragment program is bound.
	uint64_t capture_fragment_program(WgpuFrameCommands& frame, std::unordered_set<uint64_t>& sent_fp_hashes,
	                                  u32& out_shader_control, u32& out_inst_count,
	                                  u32& out_tex_sample_mask, u32& out_output_mask,
	                                  u64& out_opcode_sequence)
	{
		out_shader_control = rsx::method_registers.shader_control();
		out_inst_count = 0;
		out_tex_sample_mask = 0;
		out_output_mask = 0;
		out_opcode_sequence = 0;
		const auto [prog_off, prog_loc] = rsx::method_registers.shader_program_address();
		const u32 fp_addr = safe_rsx_addr(prog_off, prog_loc, 16u);
		if (!fp_addr) return 0;
		const u32* fp_ptr = static_cast<const u32*>(vm::base(fp_addr));
		if (!fp_ptr) return 0;

		// Scan RSX FP instructions to determine bytecode length (in 16-byte instruction slots).
		constexpr u32 kMaxFpInsts = 512u;
		u32 ip = 0;
		u32 instruction_count = 0;
		u32 max_branch_ip = 0;
		bool found_end = false;
		bool any_nonzero = false;

		while (ip < kMaxFpInsts)
		{
			if (!vm::check_addr(fp_addr + ip * 16u, vm::page_readable, 16u)) break;
			const u32 raw0 = fp_ptr[ip * 4u + 0u];
			const u32 raw1 = fp_ptr[ip * 4u + 1u];
			const u32 raw2 = fp_ptr[ip * 4u + 2u];
			const u32 raw3 = fp_ptr[ip * 4u + 3u];
			if (raw0 | raw1 | raw2 | raw3) any_nonzero = true;

			const u32 w0 = fp_swap16(raw0);
			const u32 w1 = fp_swap16(raw1);
			const u32 w2 = fp_swap16(raw2);
			const u32 w3 = fp_swap16(raw3);

			const bool is_flow = ((w2 >> 31u) & 1u) != 0u;
			const u32 op = (w0 >> 24u) & 0x3Fu;
			const bool end_bit = (w0 & 1u) != 0u;
			if (instruction_count < 10u)
			{
				out_opcode_sequence |= static_cast<u64>(op) << (instruction_count * 6u);
			}
			instruction_count++;
			if (!is_flow && (op == 0x17u || op == 0x18u || op == 0x19u || op == 0x2Fu || op == 0x31u))
			{
				const u32 unit = (w0 >> 17u) & 0xFu;
				out_tex_sample_mask |= 1u << unit;
			}
			if (!is_flow && op != 0x00u && op != 0x3Du && op != 0x3Eu && op != 0x12u &&
				((w0 >> 30u) & 1u) == 0u && ((w0 >> 1u) & 0x3Fu) == 0u)
			{
				const u32 components = (w0 >> 9u) & 0xFu;
				const u32 precision_bit = ((w0 >> 7u) & 1u) ? 4u : 0u;
				out_output_mask |= components << precision_bit;
			}

			u32 inst_len = 1u;
			if (is_flow)
			{
				const u32 fop = op | 0x40u;
				if (fop == 0x42u) // IFE
				{
					const u32 t0 = w2 >> 2u;
					const u32 t1 = w3 >> 2u;
					if (t0 < kMaxFpInsts) max_branch_ip = std::max(max_branch_ip, t0);
					if (t1 < kMaxFpInsts) max_branch_ip = std::max(max_branch_ip, t1);
				}
				else if (fop == 0x43u || fop == 0x44u) // LOOP / REP
				{
					const u32 t1 = w3 >> 2u;
					if (t1 < kMaxFpInsts) max_branch_ip = std::max(max_branch_ip, t1);
				}
			}
			else if (op != 0x00u && op != 0x3Du && op != 0x3Eu && op != 0x12u)
			{
				// Only inspect source operands actually used by this opcode;
				// unused w2/w3 fields may hold arbitrary bits (including 2).
				u32 nsrc = 2u;
				switch (op)
				{
				case 0x01u: case 0x10u: case 0x11u: case 0x13u: case 0x14u:
				case 0x15u: case 0x16u: case 0x17u: case 0x18u: case 0x1Au:
				case 0x1Bu: case 0x1Cu: case 0x1Du: case 0x1Eu: case 0x20u:
				case 0x21u: case 0x22u: case 0x23u: case 0x24u: case 0x25u:
				case 0x27u: case 0x28u: case 0x29u: case 0x2Au: case 0x2Cu:
				case 0x2Du: case 0x39u:
					nsrc = 1u;
					break;
				case 0x04u: case 0x19u: case 0x1Fu: case 0x2Eu:
					nsrc = 3u;
					break;
				default:
					nsrc = 2u;
					break;
				}
				const bool has_const =
					((w1 & 3u) == 2u) ||
					(nsrc >= 2u && (w2 & 3u) == 2u) ||
					(nsrc >= 3u && (w3 & 3u) == 2u);
				if (has_const) inst_len = 2u;
			}

			ip += inst_len;
			if (end_bit && !is_flow && ip > max_branch_ip)
			{
				found_end = true;
				break;
			}
		}

		if (!any_nonzero || !found_end || ip == 0)
		{
			out_inst_count = 0;
			out_tex_sample_mask = 0;
			out_output_mask = 0;
			out_opcode_sequence = 0;
			return 0;
		}
		out_inst_count = instruction_count;

		const u32 word_count = ip * 4u;
		// FNV-1a 64-bit hash over raw ucode words + shader_control
		uint64_t hash = 14695981039346656037ull;
		hash ^= static_cast<uint64_t>(out_shader_control);
		hash *= 1099511628211ull;
		for (u32 i = 0; i < word_count; ++i)
		{
			hash ^= static_cast<uint64_t>(fp_ptr[i]);
			hash *= 1099511628211ull;
		}
		if (hash == 0) hash = 1;

		if (!sent_fp_hashes.count(hash))
		{
			if (sent_fp_hashes.size() > 256) sent_fp_hashes.clear();
			sent_fp_hashes.insert(hash);

			WgpuFragmentProgramData fpd;
			fpd.hash = hash;
			fpd.shader_control = out_shader_control;
			fpd.words.assign(fp_ptr, fp_ptr + word_count);
			frame.frag_programs.push_back(std::move(fpd));
		}
		return hash;
	}

	WgpuBlendMode classify_blend_mode()
	{
		if (!rsx::method_registers.blend_enabled()) return WgpuBlendMode::Opaque;
		const u32 sf = rsx::method_registers.registers[NV4097_SET_BLEND_FUNC_SFACTOR] & 0xFFFFu;
		const u32 df = rsx::method_registers.registers[NV4097_SET_BLEND_FUNC_DFACTOR] & 0xFFFFu;
		// ONE/ZERO is a replace operation even when the RSX blend-enable bit is
		// set. Treating it as alpha blending can erase shaders that output A=0.
		if (sf == CELL_GCM_ONE && df == CELL_GCM_ZERO) return WgpuBlendMode::Opaque;
		if (df == CELL_GCM_ONE) return WgpuBlendMode::Additive;
		if (sf == CELL_GCM_ONE && df == CELL_GCM_ONE_MINUS_SRC_ALPHA) return WgpuBlendMode::PremulAlpha;
		if (sf == CELL_GCM_DST_COLOR && df == CELL_GCM_ZERO) return WgpuBlendMode::Modulate;
		return WgpuBlendMode::Alpha;
	}

	WgpuCullMode classify_cull_mode()
	{
		if (!rsx::method_registers.cull_face_enabled()) return WgpuCullMode::None;
		const u32 cf = rsx::method_registers.registers[NV4097_SET_CULL_FACE];
		const bool ccw = (rsx::method_registers.registers[NV4097_SET_FRONT_FACE] == CELL_GCM_CCW);
		// WebGPU default frontFace is CCW. If RSX frontFace is CW, front and back swap.
		if (cf == CELL_GCM_BACK)  return ccw ? WgpuCullMode::Back  : WgpuCullMode::Front;
		if (cf == CELL_GCM_FRONT) return ccw ? WgpuCullMode::Front : WgpuCullMode::Back;
		return WgpuCullMode::None;
	}

	rsx_vp_cpu::ScaleOffset compute_scale_offset(u32 sw, u32 sh)
	{
		rsx_vp_cpu::ScaleOffset so{};
		const float vsx = rsx::method_registers.viewport_scale_x();
		const float vsy = rsx::method_registers.viewport_scale_y();
		const float vsz = rsx::method_registers.viewport_scale_z();
		const float vox = rsx::method_registers.viewport_offset_x();
		const float voy = rsx::method_registers.viewport_offset_y();
		const float voz = rsx::method_registers.viewport_offset_z();

		const float hw = static_cast<float>(sw) * 0.5f;
		const float hh = static_cast<float>(sh) * 0.5f;
		if (hw > 0.f && hh > 0.f && (std::fabs(vsx) > 1e-6f || std::fabs(vsy) > 1e-6f))
		{
			so.sx = vsx / hw;
			so.ox = (vox - hw) / hw;
			// Flip Y for WebGPU NDC (+1 = top, -1 = bottom)
			so.sy = -(vsy / hh);
			so.oy = -((voy - hh) / hh);
			so.sz = vsz;
			so.oz = voz;
		}
		else
		{
			so.sx = 1.f; so.ox = 0.f;
			so.sy = 1.f; so.oy = 0.f;
			so.sz = 0.5f; so.oz = 0.5f;
		}
		return so;
	}

	void populate_draw_state(WgpuDrawCmd& cmd, WgpuFrameCommands& frame,
	                         std::unordered_set<uint64_t>& sent_tex_keys,
	                         std::unordered_set<uint64_t>& sent_fp_hashes,
	                         rsx::fragment_program_texture_config& fp_texture_params,
	                         u32 surf_addr, u32 sw, u32 sh, u32 first_v, u32 vcount)
	{
		wasm_perf::scoped_timer perf_timer(wasm_perf::rsx_prepare_ns, wasm_perf::rsx_prepare_calls);
		cmd.is_clear = false;
		cmd.surface_addr = surf_addr;
		cmd.depth_addr = get_active_depth_surface_addr();
		cmd.surf_w = sw;
		cmd.surf_h = sh;
		cmd.first_vertex = first_v;
		cmd.vertex_count = vcount;

		cmd.tex_enabled_mask = 0;
		cmd.tex_all_enabled_mask = 0;
		cmd.tex_skip_fmt = 0;
		for (u32 u = 0; u < 3; ++u)
		{
			const u32 base = u * 8u;
			cmd.tex_debug_raw[u][0] = rsx::method_registers.registers[NV4097_SET_TEXTURE_CONTROL0 + base];
			cmd.tex_debug_raw[u][1] = rsx::method_registers.registers[NV4097_SET_TEXTURE_FORMAT + base];
			cmd.tex_debug_raw[u][2] = rsx::method_registers.registers[NV4097_SET_TEXTURE_IMAGE_RECT + base];
			cmd.tex_debug_raw[u][3] = rsx::method_registers.registers[NV4097_SET_TEXTURE_OFFSET + base];
			for (u32 field = 0; field < 4; ++field)
			{
				cmd.tex_debug_write_seq[u][field] = g_wasm_texture_write_seq[u * 4u + field].load(std::memory_order_relaxed);
			}
		}
		for (u32 u = 0; u < 16u && u < rsx::method_registers.fragment_textures.size(); ++u)
		{
			if (rsx::method_registers.fragment_textures[u].enabled())
				cmd.tex_all_enabled_mask |= (1u << u);
		}
		for (u32 u = 0; u < kWgpuMaxFragTextures; ++u)
		{
			u32 taddr = 0;
			bool en = false;
			u32 skip = 0;
			cmd.tex_key[u] = capture_bound_texture_unit(u, frame, sent_tex_keys, taddr, en, skip);
			cmd.tex_rsx_addr[u] = taddr;
			if (en) cmd.tex_enabled_mask |= (1u << u);
			if (skip && !cmd.tex_skip_fmt)
			{
				cmd.tex_skip_fmt = skip | (u << 16u);
				cmd.tex_skip_unit = u;
				cmd.tex_skip_width = (rsx::method_registers.registers[NV4097_SET_TEXTURE_IMAGE_RECT + (u * 8u)] >> 16u) & 0xFFFFu;
				const u32 skip_fmt_reg = rsx::method_registers.registers[NV4097_SET_TEXTURE_FORMAT + (u * 8u)];
				const u32 skip_dim = std::clamp((skip_fmt_reg >> 4u) & 0xFu, 1u, 3u);
				const u32 skip_rect = rsx::method_registers.registers[NV4097_SET_TEXTURE_IMAGE_RECT + (u * 8u)];
				cmd.tex_skip_height = (skip_dim == 1u) ? 1u : (skip_rect & 0xFFFFu);
				cmd.tex_skip_offset = static_cast<u32>(rsx::method_registers.fragment_textures[u].offset());
				cmd.tex_skip_format = rsx::method_registers.fragment_textures[u].format();
				cmd.tex_skip_raw_control0 = rsx::method_registers.registers[NV4097_SET_TEXTURE_CONTROL0 + (u * 8u)];
				cmd.tex_skip_raw_format = skip_fmt_reg;
				cmd.tex_skip_raw_rect = skip_rect;
				cmd.tex_skip_raw_offset = rsx::method_registers.registers[NV4097_SET_TEXTURE_OFFSET + (u * 8u)];
			}
		}

		u32 fp_ctrl = 0;
		cmd.fp_hash = capture_fragment_program(frame, sent_fp_hashes, fp_ctrl,
			cmd.fp_inst_count, cmd.fp_tex_sample_mask, cmd.fp_output_mask, cmd.fp_opcode_sequence);
		cmd.fp_shader_control = fp_ctrl;
		for (u32 u = 0; u < kWgpuMaxFragTextures; ++u)
		{
			if (!(cmd.tex_enabled_mask & (1u << u)))
				continue;
			const auto& params = fp_texture_params[u];
			if (params.scale[0] != 0.f || params.scale[1] != 0.f)
			{
				std::memcpy(cmd.fp_texcoord_scale_bias[u], params.scale, sizeof(float) * 2);
				std::memcpy(cmd.fp_texcoord_scale_bias[u] + 2, params.bias, sizeof(float) * 2);
				std::memcpy(cmd.fp_texcoord_clamp[u], params.clamp_min, sizeof(float) * 2);
				std::memcpy(cmd.fp_texcoord_clamp[u] + 2, params.clamp_max, sizeof(float) * 2);
				cmd.fp_texcoord_control[u] = params.control;
			}
			else
			{
				const u32 fmt_reg = rsx::method_registers.registers[NV4097_SET_TEXTURE_FORMAT + (u * 8u)];
				const u32 fmt = (fmt_reg >> 8u) & 0xFFu;
				const bool unnormalized = (fmt & CELL_GCM_TEXTURE_UN) != 0u;
				const u32 rect = rsx::method_registers.registers[NV4097_SET_TEXTURE_IMAGE_RECT + (u * 8u)];
				const u32 tw = std::max(1u, (rect >> 16u) & 0xFFFFu);
				const u32 th = std::max(1u, rect & 0xFFFFu);
				cmd.fp_texcoord_scale_bias[u][0] = unnormalized ? (1.0f / static_cast<float>(tw)) : 1.0f;
				cmd.fp_texcoord_scale_bias[u][1] = unnormalized ? (1.0f / static_cast<float>(th)) : 1.0f;
				cmd.fp_texcoord_scale_bias[u][2] = 0.0f;
				cmd.fp_texcoord_scale_bias[u][3] = 0.0f;
				cmd.fp_texcoord_control[u] = 0u;
			}
		}

		cmd.vp_x = rsx::method_registers.viewport_origin_x();
		cmd.vp_y = rsx::method_registers.viewport_origin_y();
		cmd.vp_w = rsx::method_registers.viewport_width();
		cmd.vp_h = rsx::method_registers.viewport_height();

		cmd.blend_mode = classify_blend_mode();
		cmd.blend_enabled = rsx::method_registers.blend_enabled();
		{
			const u32 sf_reg = rsx::method_registers.registers[NV4097_SET_BLEND_FUNC_SFACTOR];
			const u32 df_reg = rsx::method_registers.registers[NV4097_SET_BLEND_FUNC_DFACTOR];
			cmd.blend_sf_rgb = static_cast<uint16_t>(sf_reg & 0xFFFFu);
			cmd.blend_sf_a   = static_cast<uint16_t>((sf_reg >> 16u) & 0xFFFFu);
			cmd.blend_df_rgb = static_cast<uint16_t>(df_reg & 0xFFFFu);
			cmd.blend_df_a   = static_cast<uint16_t>((df_reg >> 16u) & 0xFFFFu);
		}
		cmd.cull_mode = classify_cull_mode();
		cmd.color_write_mask =
			(rsx::method_registers.color_mask_r(0) ? 1u : 0u) |
			(rsx::method_registers.color_mask_g(0) ? 2u : 0u) |
			(rsx::method_registers.color_mask_b(0) ? 4u : 0u) |
			(rsx::method_registers.color_mask_a(0) ? 8u : 0u);
		cmd.depth_test = rsx::method_registers.depth_test_enabled();
		cmd.depth_write = rsx::method_registers.depth_write_enabled();
		cmd.depth_func = static_cast<u8>(rsx::method_registers.registers[NV4097_SET_DEPTH_FUNC] & 7u);
		cmd.alpha_test = rsx::method_registers.alpha_test_enabled();
		cmd.alpha_func = static_cast<u8>(rsx::method_registers.registers[NV4097_SET_ALPHA_FUNC] & 7u);
		cmd.alpha_ref = rsx::method_registers.alpha_ref();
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
	wasm_perf::scoped_timer perf_timer(wasm_perf::rsx_end_ns, wasm_perf::rsx_end_calls);
	static thread_local std::unordered_set<uint64_t> s_sent_tex_keys;
	static thread_local std::unordered_set<uint64_t> s_sent_fp_hashes;
	static thread_local float s_vp_consts[512][4];

	const auto& dc = rsx::method_registers.current_draw_clause;
	const u32 total_elems = dc.empty() ? 0u : dc.debug_total_elements();
	const u32 sw = rsx::method_registers.surface_clip_width();
	const u32 sh = rsx::method_registers.surface_clip_height();
	const u32 surf_addr = get_active_color_surface_addr();

	g_webgpu_draw_count.fetch_add(1, std::memory_order_relaxed);
	g_webgpu_last_prim.store(static_cast<u32>(dc.primitive), std::memory_order_relaxed);
	g_webgpu_last_cmd.store(static_cast<u32>(dc.command), std::memory_order_relaxed);
	g_webgpu_last_verts.store(total_elems, std::memory_order_relaxed);
	g_webgpu_last_surf_w.store(sw, std::memory_order_relaxed);
	g_webgpu_last_surf_h.store(sh, std::memory_order_relaxed);

	// Skip draws where both front and back faces are culled.
	const bool cull_all = rsx::method_registers.cull_face_enabled() &&
	                      rsx::method_registers.registers[NV4097_SET_CULL_FACE] == CELL_GCM_FRONT_AND_BACK;

	constexpr size_t kMaxFrameVerts = 400000;

	// Build RSX Vertex Program execution context for this draw.
	auto build_vp_ctx = [&]() -> rsx_vp_cpu::ExecContext {
		rsx_vp_cpu::ExecContext ctx{};
		ctx.program = rsx::method_registers.transform_program.data();
		ctx.start_pc = rsx::method_registers.transform_program_start();
		ctx.has_valid_program = rsx_vp_cpu::is_valid_vp(ctx.program, ctx.start_pc);
		if (ctx.has_valid_program)
		{
			std::memcpy(s_vp_consts, rsx::method_registers.transform_constants.data(), sizeof(s_vp_consts));
			ctx.constants = s_vp_consts;
			ctx.branch_bits = rsx::method_registers.transform_branch_bits();
			ctx.output_mask = rsx::method_registers.vertex_attrib_output_mask();
			ctx.scale_offset = compute_scale_offset(sw, sh);
		}
		return ctx;
	};

	if (!cull_all && !dc.empty() && total_elems > 0 && sw > 0 && sh > 0 &&
	    (dc.command == rsx::draw_command::array || dc.command == rsx::draw_command::indexed))
	{
		auto& frame = GetWebGPUCmdStream().Recording();
		if (frame.vertices.size() < kMaxFrameVerts)
		{
			if (frame.surf_w == 0) { frame.surf_w = sw; frame.surf_h = sh; }

			const u32 vbase = rsx::method_registers.vertex_data_base_offset();
			const auto resolve_va_addr = [&](u32 rawoff) -> u32 {
				return safe_rsx_addr(rsx::get_vertex_offset_from_base(vbase, rawoff & 0x7FFFFFFFu), rawoff >> 31, 4u);
			};

			// Resolve all 16 vertex attribute streams + constant register attributes.
			u32 va_addrs[16]{};
			const u8* va_ptrs[16]{};
			rsx_vp_cpu::Vec4 reg_defaults[16]{};
			bool any_va = false;
			for (u32 i = 0; i < 16u; ++i)
			{
				const auto& ai = rsx::method_registers.vertex_arrays_info[i];
				if (ai.size() > 0)
				{
					va_addrs[i] = resolve_va_addr(ai.offset());
					va_ptrs[i] = va_addrs[i] ? static_cast<const u8*>(vm::base(va_addrs[i])) : nullptr;
					if (va_ptrs[i]) any_va = true;
				}
				read_register_vertex_attr(rsx::method_registers.register_vertex_info[i], reg_defaults[i].v);
			}

			if (any_va)
			{
				const rsx_vp_cpu::ExecContext vp_ctx = build_vp_ctx();

				// Fallback MVP matrix & UV slot if no valid VP is loaded.
				float mat[4][4]{};
				bool mat_valid = false;
				int uv_slot = -1;
				if (!vp_ctx.has_valid_program)
				{
					bool has_mat = false;
					for (int r = 0; r < 4; ++r)
					{
						for (int c = 0; c < 4; ++c)
						{
							float f;
							std::memcpy(&f, &rsx::method_registers.transform_constants[r][c], sizeof(f));
							mat[r][c] = std::isfinite(f) ? f : 0.f;
							if (mat[r][c] != 0.f) has_mat = true;
						}
					}
					mat_valid = has_mat &&
						(std::fabs(mat[0][0]) + std::fabs(mat[0][1]) + std::fabs(mat[0][2]) > 1e-7f) &&
						(std::fabs(mat[1][0]) + std::fabs(mat[1][1]) + std::fabs(mat[1][2]) > 1e-7f);
					for (int c : {8, 9, 1, 2})
					{
						if (rsx::method_registers.vertex_arrays_info[c].size() >= 2) { uv_slot = c; break; }
					}
				}

				const u32 base_index = rsx::method_registers.vertex_data_base_index();
				const bool is_indexed = (dc.command == rsx::draw_command::indexed);
				const bool idx_u16 = (rsx::method_registers.index_type() == rsx::index_array_type::u16);
				const u32 idx_addr = is_indexed ? safe_rsx_addr(rsx::method_registers.index_array_address(), rsx::method_registers.index_array_location(), 4u) : 0u;
				const u8* const ibase = idx_addr ? static_cast<const u8*>(vm::base(idx_addr)) : nullptr;
				const bool restart_en = is_indexed && rsx::method_registers.restart_index_enabled();
				const u32 restart_idx = rsx::method_registers.restart_index();

				// Precompute active vertex attributes once per draw to avoid 16x register lookups per vertex.
				struct ActiveVA
				{
					u32 idx;
					const u8* ptr;
					u32 addr;
					u32 stride;
					u32 freq;
					rsx::vertex_base_type type;
					u8 size;
				};
				ActiveVA active_vas[16];
				u32 active_va_count = 0;
				if (vp_ctx.has_valid_program)
				{
					for (u32 i = 0; i < 16u; ++i)
					{
						if (va_ptrs[i])
						{
							const auto& ai = rsx::method_registers.vertex_arrays_info[i];
							active_vas[active_va_count++] = ActiveVA{
								i, va_ptrs[i], va_addrs[i], ai.stride(), ai.frequency(), ai.type(), ai.size()
							};
						}
					}
				}

				// Zero-alloc L1-sized direct-mapped per-draw vertex index cache (generation-stamped for O(1) clear).
				constexpr u32 kVcacheSize = 4096u;
				constexpr u32 kVcacheMask = kVcacheSize - 1u;
				static thread_local u32 s_vc_gen = 0;
				static thread_local u32 s_vc_slot_gen[kVcacheSize]{};
				static thread_local u32 s_vc_key[kVcacheSize]{};
				static thread_local u32 s_vc_out_idx[kVcacheSize]{};
				if (++s_vc_gen == 0u)
				{
					std::memset(s_vc_slot_gen, 0, sizeof(s_vc_slot_gen));
					s_vc_gen = 1u;
				}
				const u32 vc_gen = s_vc_gen;
				constexpr size_t kMaxFrameIndices = 262144u;

				auto emit_vertex = [&](u32 vidx) -> u32 {
					const u32 slot = vidx & kVcacheMask;
					if (s_vc_slot_gen[slot] == vc_gen && s_vc_key[slot] == vidx)
					{
						return s_vc_out_idx[slot];
					}

					WgpuVertex v{};
					if (vp_ctx.has_valid_program)
					{
						rsx_vp_cpu::Vec4 inputs[16];
						std::memcpy(inputs, reg_defaults, sizeof(inputs));
						for (u32 k = 0; k < active_va_count; ++k)
						{
							const auto& av = active_vas[k];
							const u32 eff_idx = (av.freq > 1u) ? (vidx / av.freq) : vidx;
							const u64 byte_off = static_cast<u64>(eff_idx) * av.stride;
							if (byte_off < 0x10000000ull && vm::check_addr(av.addr + static_cast<u32>(byte_off), vm::page_readable, 16u))
								read_vertex_attr(av.ptr + byte_off, av.type, av.size, inputs[av.idx].v, 0.f, 0.f, 0.f, 1.f);
						}
						v = rsx_vp_cpu::execute_vertex(vp_ctx, inputs);
					}
					else
					{
						float p[4] = {0.f, 0.f, 0.f, 1.f};
						float col[4] = {1.f, 1.f, 1.f, 1.f};
						float uv[4] = {0.f, 0.f, 0.f, 1.f};
						if (va_ptrs[0])
						{
							const auto& a0 = rsx::method_registers.vertex_arrays_info[0];
							const u64 bo0 = static_cast<u64>(vidx) * a0.stride();
							if (bo0 < 0x10000000ull && vm::check_addr(va_addrs[0] + static_cast<u32>(bo0), vm::page_readable, 16u))
								read_vertex_attr(va_ptrs[0] + bo0, a0.type(), a0.size(), p, 0.f, 0.f, 0.f, 1.f);
						}
						if (va_ptrs[3])
						{
							const auto& a3 = rsx::method_registers.vertex_arrays_info[3];
							const u64 bo3 = static_cast<u64>(vidx) * a3.stride();
							if (bo3 < 0x10000000ull && vm::check_addr(va_addrs[3] + static_cast<u32>(bo3), vm::page_readable, 16u))
								read_vertex_attr(va_ptrs[3] + bo3, a3.type(), a3.size(), col, 1.f, 1.f, 1.f, 1.f);
						}
						if (uv_slot >= 0 && va_ptrs[uv_slot])
						{
							const auto& au = rsx::method_registers.vertex_arrays_info[uv_slot];
							const u64 bou = static_cast<u64>(vidx) * au.stride();
							if (bou < 0x10000000ull && vm::check_addr(va_addrs[uv_slot] + static_cast<u32>(bou), vm::page_readable, 16u))
								read_vertex_attr(va_ptrs[uv_slot] + bou, au.type(), au.size(), uv, 0.f, 0.f, 0.f, 1.f);
						}
						if (mat_valid)
						{
							float out[4];
							for (int r = 0; r < 4; ++r)
								out[r] = mat[r][0] * p[0] + mat[r][1] * p[1] + mat[r][2] * p[2] + mat[r][3] * p[3];
							if (std::fabs(out[3]) > 1e-6f)
							{
								if (out[2] < 0.f) out[2] = 0.5f * (out[2] + out[3]);
								std::memcpy(v.pos, out, 16);
							}
							else
							{
								v.pos[0] = p[0]; v.pos[1] = p[1]; v.pos[2] = 0.5f; v.pos[3] = 1.f;
							}
						}
						else if (std::fabs(p[0]) > 2.0f || std::fabs(p[1]) > 2.0f)
						{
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
						std::memcpy(v.col0, col, 16);
						std::memcpy(v.tc0, uv, 16);
					}

					const u32 out_idx = static_cast<u32>(frame.vertices.size());
					frame.vertices.push_back(v);
					s_vc_slot_gen[slot] = vc_gen;
					s_vc_key[slot] = vidx;
					s_vc_out_idx[slot] = out_idx;
					return out_idx;
				};

				const u32 first_idx_out = static_cast<u32>(frame.indices.size());
				const u32 cap_elems = std::min<u32>(total_elems, 65536u);
				std::vector<u32> seq;
				seq.reserve(std::min<u32>(cap_elems, 4096u));

				auto flush_seq = [&]() {
					const size_t n = seq.size();
					if (n < 3) { seq.clear(); return; }
					switch (dc.primitive)
					{
					case rsx::primitive_type::triangles:
						for (size_t i = 0; i + 2 < n && frame.indices.size() + 3 <= kMaxFrameIndices && frame.vertices.size() + 3 <= kMaxFrameVerts; i += 3)
						{
							frame.indices.push_back(emit_vertex(seq[i]));
							frame.indices.push_back(emit_vertex(seq[i + 1]));
							frame.indices.push_back(emit_vertex(seq[i + 2]));
						}
						break;
					case rsx::primitive_type::triangle_strip:
						for (size_t i = 0; i + 2 < n && frame.indices.size() + 3 <= kMaxFrameIndices && frame.vertices.size() + 3 <= kMaxFrameVerts; ++i)
						{
							const u32 i0 = seq[i], i1 = seq[i + 1], i2 = seq[i + 2];
							if (i0 == i1 || i1 == i2 || i0 == i2) continue;
							if (i & 1)
							{
								frame.indices.push_back(emit_vertex(i0));
								frame.indices.push_back(emit_vertex(i2));
								frame.indices.push_back(emit_vertex(i1));
							}
							else
							{
								frame.indices.push_back(emit_vertex(i0));
								frame.indices.push_back(emit_vertex(i1));
								frame.indices.push_back(emit_vertex(i2));
							}
						}
						break;
					case rsx::primitive_type::triangle_fan:
					case rsx::primitive_type::polygon:
						for (size_t i = 1; i + 1 < n && frame.indices.size() + 3 <= kMaxFrameIndices && frame.vertices.size() + 3 <= kMaxFrameVerts; ++i)
						{
							frame.indices.push_back(emit_vertex(seq[0]));
							frame.indices.push_back(emit_vertex(seq[i]));
							frame.indices.push_back(emit_vertex(seq[i + 1]));
						}
						break;
					case rsx::primitive_type::quads:
						for (size_t i = 0; i + 3 < n && frame.indices.size() + 6 <= kMaxFrameIndices && frame.vertices.size() + 4 <= kMaxFrameVerts; i += 4)
						{
							const u32 v0 = emit_vertex(seq[i]);
							const u32 v1 = emit_vertex(seq[i + 1]);
							const u32 v2 = emit_vertex(seq[i + 2]);
							const u32 v3 = emit_vertex(seq[i + 3]);
							frame.indices.push_back(v0); frame.indices.push_back(v1); frame.indices.push_back(v2);
							frame.indices.push_back(v0); frame.indices.push_back(v2); frame.indices.push_back(v3);
						}
						break;
					case rsx::primitive_type::quad_strip:
						for (size_t i = 0; i + 3 < n && frame.indices.size() + 6 <= kMaxFrameIndices && frame.vertices.size() + 4 <= kMaxFrameVerts; i += 2)
						{
							const u32 v0 = emit_vertex(seq[i]);
							const u32 v1 = emit_vertex(seq[i + 1]);
							const u32 v2 = emit_vertex(seq[i + 2]);
							const u32 v3 = emit_vertex(seq[i + 3]);
							frame.indices.push_back(v0); frame.indices.push_back(v1); frame.indices.push_back(v3);
							frame.indices.push_back(v0); frame.indices.push_back(v3); frame.indices.push_back(v2);
						}
						break;
					default:
						break;
					}
					seq.clear();
				};

				u32 consumed = 0;
				const u64 idx_elem_bytes = idx_u16 ? 2ull : 4ull;
				for (const auto& range : dc.get_ranges())
				{
					if (range.count == 0) continue;
					const u32 range_cap = std::min<u32>(range.count, cap_elems - consumed);
					bool range_checked = false;
					if (is_indexed && ibase && range_cap > 0)
					{
						const u64 r_off = static_cast<u64>(range.first) * idx_elem_bytes;
						const u64 r_len = static_cast<u64>(range_cap) * idx_elem_bytes;
						range_checked = (r_off + r_len < 0x10000000ull) &&
							vm::check_addr(idx_addr + static_cast<u32>(r_off), vm::page_readable, static_cast<u32>(r_len));
					}
					for (u32 k = 0; k < range.count && consumed < cap_elems; ++k, ++consumed)
					{
						if (is_indexed)
						{
							if (!ibase) break;
							const u32 elem = range.first + k;
							const u64 ioff = static_cast<u64>(elem) * idx_elem_bytes;
							if (!range_checked && (ioff >= 0x10000000ull || !vm::check_addr(idx_addr + static_cast<u32>(ioff), vm::page_readable, static_cast<u32>(idx_elem_bytes)))) break;
							const u32 idx = idx_u16
								? static_cast<u32>(read_be_u16(ibase + ioff))
								: read_be_u32(ibase + ioff);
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

				const u32 emitted_idx = static_cast<u32>(frame.indices.size()) - first_idx_out;
				if (emitted_idx >= 3)
				{
					WgpuDrawCmd cmd{};
					populate_draw_state(cmd, frame, s_sent_tex_keys, s_sent_fp_hashes, current_fragment_program.texture_params,
					                    surf_addr, sw, sh, 0u, 0u);
					cmd.first_index = first_idx_out;
					cmd.index_count = emitted_idx;
					frame.draws.push_back(cmd);
				}
			}
		}
	}

	if (!cull_all && !dc.empty() && dc.command == rsx::draw_command::inlined_array && sw > 0 && sh > 0)
	{
		const auto& words = dc.get_inline_vertex_array();
		u32 word_offsets[rsx::limits::vertex_count]{};
		u32 words_per_vert = 0;
		for (u8 i = 0; i < rsx::limits::vertex_count; ++i)
		{
			const auto& vi = rsx::method_registers.vertex_arrays_info[i];
			if (vi.size() == 0) continue;
			word_offsets[i] = words_per_vert;
			switch (vi.type())
			{
			case rsx::vertex_base_type::f:     words_per_vert += vi.size(); break;
			case rsx::vertex_base_type::sf:
			case rsx::vertex_base_type::s1:
			case rsx::vertex_base_type::s32k:  words_per_vert += (vi.size() + 1u) / 2u; break;
			default:                           words_per_vert += 1u; break;
			}
		}
		const u32 nverts = words_per_vert ? static_cast<u32>(words.size() / words_per_vert) : 0u;
		g_webgpu_last_verts.store(nverts, std::memory_order_relaxed);
		if (nverts >= 3u)
		{
			auto& frame = GetWebGPUCmdStream().Recording();
			if (frame.vertices.size() < kMaxFrameVerts)
			{
				if (frame.surf_w == 0) { frame.surf_w = sw; frame.surf_h = sh; }
				const rsx_vp_cpu::ExecContext vp_ctx = build_vp_ctx();

				rsx_vp_cpu::Vec4 reg_defaults[16]{};
				for (u32 i = 0; i < 16u; ++i)
					read_register_vertex_attr(rsx::method_registers.register_vertex_info[i], reg_defaults[i].v);

				int uv_slot = -1;
				for (int c : {8, 9, 1, 2})
				{
					if (rsx::method_registers.vertex_arrays_info[c].size() >= 2) { uv_slot = c; break; }
				}

				auto fetch_inline = [&](u32 idx) -> WgpuVertex {
					const u32 base_w = idx * words_per_vert;
					auto rd_attr = [&](int slot, float out[4], float d0, float d1, float d2, float d3) {
						out[0] = d0; out[1] = d1; out[2] = d2; out[3] = d3;
						if (slot < 0) return;
						const auto& vi = rsx::method_registers.vertex_arrays_info[slot];
						if (vi.size() == 0) return;
						const u32 off = base_w + word_offsets[slot];
						if (vi.type() == rsx::vertex_base_type::f)
						{
							for (u8 k = 0; k < std::min<u8>(vi.size(), 4) && off + k < words.size(); ++k)
							{
								std::memcpy(&out[k], &words[off + k], sizeof(float));
							}
						}
						else if (vi.type() == rsx::vertex_base_type::ub && off < words.size())
						{
							const u32 w = words[off];
							out[0] = ((w >> 24) & 0xFFu) / 255.0f;
							out[1] = ((w >> 16) & 0xFFu) / 255.0f;
							out[2] = ((w >> 8)  & 0xFFu) / 255.0f;
							out[3] = (w & 0xFFu) / 255.0f;
						}
					};

					if (vp_ctx.has_valid_program)
					{
						rsx_vp_cpu::Vec4 inputs[16];
						for (int i = 0; i < 16; ++i)
						{
							if (rsx::method_registers.vertex_arrays_info[i].size() > 0)
								rd_attr(i, inputs[i].v, 0.f, 0.f, 0.f, 1.f);
							else
								inputs[i] = reg_defaults[i];
						}
						return rsx_vp_cpu::execute_vertex(vp_ctx, inputs);
					}

					WgpuVertex v{};
					float p[4], col[4], uv[4];
					rd_attr(rsx::method_registers.vertex_arrays_info[0].size() > 0 ? 0 : -1, p, 0.f, 0.f, 0.f, 1.f);
					rd_attr(rsx::method_registers.vertex_arrays_info[3].size() > 0 ? 3 : -1, col, 1.f, 1.f, 1.f, 1.f);
					rd_attr(uv_slot, uv, 0.f, 0.f, 0.f, 1.f);
					if (std::fabs(p[0]) > 2.0f || std::fabs(p[1]) > 2.0f)
					{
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
					std::memcpy(v.col0, col, 16);
					std::memcpy(v.tc0, uv, 16);
					return v;
				};

				const u32 first_out = static_cast<u32>(frame.vertices.size());
				const u32 cap = std::min<u32>(nverts, 16384u);
				if (dc.primitive == rsx::primitive_type::quads)
				{
					for (u32 i = 0; i + 3u < cap && frame.vertices.size() + 6 <= kMaxFrameVerts; i += 4u)
					{
						const WgpuVertex v0 = fetch_inline(i), v1 = fetch_inline(i + 1), v2 = fetch_inline(i + 2), v3 = fetch_inline(i + 3);
						frame.vertices.push_back(v0); frame.vertices.push_back(v1); frame.vertices.push_back(v2);
						frame.vertices.push_back(v0); frame.vertices.push_back(v2); frame.vertices.push_back(v3);
					}
				}
				else if (dc.primitive == rsx::primitive_type::triangle_strip)
				{
					for (u32 i = 0; i + 2u < cap && frame.vertices.size() + 3 <= kMaxFrameVerts; ++i)
					{
						frame.vertices.push_back(fetch_inline(i));
						frame.vertices.push_back(fetch_inline(i + (i & 1 ? 2 : 1)));
						frame.vertices.push_back(fetch_inline(i + (i & 1 ? 1 : 2)));
					}
				}
				else if (dc.primitive == rsx::primitive_type::triangle_fan || dc.primitive == rsx::primitive_type::polygon)
				{
					for (u32 i = 1u; i + 1u < cap && frame.vertices.size() + 3 <= kMaxFrameVerts; ++i)
					{
						frame.vertices.push_back(fetch_inline(0));
						frame.vertices.push_back(fetch_inline(i));
						frame.vertices.push_back(fetch_inline(i + 1));
					}
				}
				else
				{
					for (u32 i = 0; i + 2u < cap && frame.vertices.size() + 3 <= kMaxFrameVerts; i += 3u)
					{
						frame.vertices.push_back(fetch_inline(i));
						frame.vertices.push_back(fetch_inline(i + 1));
						frame.vertices.push_back(fetch_inline(i + 2));
					}
				}
				const u32 emitted = static_cast<u32>(frame.vertices.size()) - first_out;
				if (emitted >= 3u)
				{
					WgpuDrawCmd cmd{};
					populate_draw_state(cmd, frame, s_sent_tex_keys, s_sent_fp_hashes, current_fragment_program.texture_params,
					                    surf_addr, sw, sh, first_out, emitted);
					frame.draws.push_back(cmd);
				}
			}
		}
	}
#endif
	execute_nop_draw();
	rsx::thread::end();
}

bool WebGPUGSRender::scaled_image_from_memory(const rsx::blit_src_info& src_info, const rsx::blit_dst_info& dst_info, bool /*interpolate*/)
{
#ifdef __EMSCRIPTEN__
	if (!src_info.pixels || src_info.width == 0 || src_info.height == 0 || dst_info.clip_width == 0 || dst_info.clip_height == 0)
	{
		return false;
	}
	const u32 sw = src_info.width;
	const u32 sh = src_info.height;
	const u32 spitch = src_info.pitch ? src_info.pitch : sw * src_info.bpp;
	if (src_info.bpp != 4 && src_info.bpp != 2)
	{
		return false;
	}
	// Copy to destination guest VRAM if available (linear 32-bit/16-bit)
	if (dst_info.pixels && dst_info.bpp == src_info.bpp && !dst_info.swizzled)
	{
		const u32 copy_w = std::min<u32>(sw, dst_info.clip_width);
		const u32 copy_h = std::min<u32>(sh, dst_info.clip_height);
		const u32 dpitch = dst_info.pitch ? dst_info.pitch : dst_info.width * dst_info.bpp;
		for (u32 y = 0; y < copy_h; ++y)
		{
			const u8* srow = src_info.pixels + static_cast<u64>(src_info.offset_y + y) * spitch + static_cast<u64>(src_info.offset_x) * src_info.bpp;
			u8* drow = dst_info.pixels + static_cast<u64>(dst_info.offset_y + y) * dpitch + static_cast<u64>(dst_info.offset_x) * dst_info.bpp;
			std::memcpy(drow, srow, static_cast<size_t>(copy_w) * src_info.bpp);
		}
	}
	// Record a GPU textured quad targeting dst_info.rsx_address.
	if (sw <= 4096u && sh <= 4096u)
	{
		auto& frame = GetWebGPUCmdStream().Recording();
		const u32 dw = dst_info.width ? dst_info.width : sw;
		const u32 dh = dst_info.height ? dst_info.height : sh;
		if (frame.surf_w == 0) { frame.surf_w = dw; frame.surf_h = dh; }
		static thread_local uint64_t s_blit_seq = 0x8000000000000000ull;
		const uint64_t key = ++s_blit_seq;
		WgpuTextureData td;
		td.key = key;
		td.width = sw;
		td.height = sh;
		td.rgba.resize(static_cast<size_t>(sw) * sh * 4u);
		for (u32 y = 0; y < sh; ++y)
		{
			const u8* srow = src_info.pixels + static_cast<u64>(src_info.offset_y + y) * spitch + static_cast<u64>(src_info.offset_x) * src_info.bpp;
			u8* drow = td.rgba.data() + static_cast<size_t>(y) * sw * 4u;
			for (u32 x = 0; x < sw; ++x)
			{
				if (src_info.bpp == 4)
				{
					const u8* p = srow + x * 4u;
					drow[x * 4 + 0] = p[1]; drow[x * 4 + 1] = p[2]; drow[x * 4 + 2] = p[3]; drow[x * 4 + 3] = 255;
				}
				else
				{
					const u32 w16 = read_be_u16(srow + x * 2u);
					drow[x * 4 + 0] = static_cast<u8>(((w16 >> 11) & 0x1Fu) << 3);
					drow[x * 4 + 1] = static_cast<u8>(((w16 >> 5)  & 0x3Fu) << 2);
					drow[x * 4 + 2] = static_cast<u8>((w16 & 0x1Fu) << 3);
					drow[x * 4 + 3] = 255;
				}
			}
		}
		frame.textures.push_back(std::move(td));
		const float x0 = (static_cast<float>(dst_info.offset_x) / dw) * 2.0f - 1.0f;
		const float x1 = (static_cast<float>(dst_info.offset_x + dst_info.clip_width) / dw) * 2.0f - 1.0f;
		const float y0 = 1.0f - (static_cast<float>(dst_info.offset_y) / dh) * 2.0f;
		const float y1 = 1.0f - (static_cast<float>(dst_info.offset_y + dst_info.clip_height) / dh) * 2.0f;
		const u32 first_out = static_cast<u32>(frame.vertices.size());
		auto make_blit_v = [](float x, float y, float u, float v) -> WgpuVertex {
			WgpuVertex out{};
			out.pos[0] = x; out.pos[1] = y; out.pos[2] = 0.f; out.pos[3] = 1.f;
			out.col0[0] = out.col0[1] = out.col0[2] = out.col0[3] = 1.f;
			out.tc0[0] = u; out.tc0[1] = v; out.tc0[2] = 0.f; out.tc0[3] = 1.f;
			return out;
		};
		const WgpuVertex v0 = make_blit_v(x0, y0, 0.f, 0.f);
		const WgpuVertex v1 = make_blit_v(x1, y0, 1.f, 0.f);
		const WgpuVertex v2 = make_blit_v(x1, y1, 1.f, 1.f);
		const WgpuVertex v3 = make_blit_v(x0, y1, 0.f, 1.f);
		frame.vertices.push_back(v0); frame.vertices.push_back(v1); frame.vertices.push_back(v2);
		frame.vertices.push_back(v0); frame.vertices.push_back(v2); frame.vertices.push_back(v3);

		WgpuDrawCmd cmd{};
		cmd.is_clear = false;
		cmd.surface_addr = dst_info.rsx_address ? dst_info.rsx_address : get_active_color_surface_addr();
		cmd.surf_w = dw;
		cmd.surf_h = dh;
		cmd.first_vertex = first_out;
		cmd.vertex_count = 6;
		cmd.tex_key[0] = key;
		cmd.tex_enabled_mask = 1u;
		cmd.fp_hash = 0; // simple textured fallback
		cmd.vp_w = dw; cmd.vp_h = dh;
		frame.draws.push_back(cmd);
		g_webgpu_draw_count.fetch_add(1, std::memory_order_relaxed);
		return true;
	}
#endif
	return false;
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
	const u32 surf_addr = get_active_color_surface_addr();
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
		frame.clear_rgba[3] = static_cast<float>(a) / 255.0f;
	}
	if (clear_z)
	{
		frame.clear_depth = true;
	}

	// Record an in-order per-surface clear command so multi-pass RTT clears execute on the exact target!
	if (w > 0 && h > 0)
	{
		WgpuDrawCmd cmd{};
		cmd.is_clear = true;
		cmd.clear_color = clear_col;
		cmd.clear_depth = clear_z;
		cmd.clear_rgba[0] = static_cast<float>(r) / 255.0f;
		cmd.clear_rgba[1] = static_cast<float>(g) / 255.0f;
		cmd.clear_rgba[2] = static_cast<float>(b) / 255.0f;
		cmd.clear_rgba[3] = static_cast<float>(a) / 255.0f;
		const u32 surf_fmt_raw = rsx::method_registers.registers[NV4097_SET_SURFACE_FORMAT];
		const bool is_z24 = (((surf_fmt_raw >> 5u) & 7u) != 1u);
		const u32 zclear_raw = rsx::method_registers.z_clear_value(is_z24);
		cmd.clear_depth_val = is_z24
			? std::clamp(static_cast<float>(zclear_raw) / 16777215.0f, 0.0f, 1.0f)
			: std::clamp(static_cast<float>(zclear_raw & 0xFFFFu) / 65535.0f, 0.0f, 1.0f);
		cmd.surface_addr = surf_addr;
		cmd.depth_addr = get_active_depth_surface_addr();
		cmd.surf_w = w;
		cmd.surf_h = h;
		frame.draws.push_back(cmd);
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
		const u32 addr  = safe_rsx_addr(off, CELL_GCM_LOCATION_LOCAL, 4u);
		const u64 host  = addr ? reinterpret_cast<uintptr_t>(vm::base(addr)) : 0;
		g_webgpu_fb_pitch.store(pitch, std::memory_order_relaxed);
		g_webgpu_fb_width.store(w, std::memory_order_relaxed);
		g_webgpu_fb_height.store(h, std::memory_order_relaxed);
		g_webgpu_fb_host.store(host, std::memory_order_relaxed);
		g_webgpu_fb_addr.store(addr, std::memory_order_release);

		auto& frame = GetWebGPUCmdStream().Recording();
		frame.flip_surface_addr = addr;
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

uint64_t getWebGpuVblankCount()
{
	if (auto* rsx = rsx::get_current_renderer())
	{
		return rsx->vblank_count.load();
	}
	return 0;
}

uint32_t getWebGpuRsxFifoState()
{
	if (auto* rsx = rsx::get_current_renderer())
	{
		return static_cast<uint32_t>(rsx->performance_counters.state);
	}
	return 0;
}
