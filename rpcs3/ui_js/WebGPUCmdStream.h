#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

// Pure-C++ shared command stream between WebGPUGSRender (RSX worker thread)
// and CGSH_WebGPUJs (browser main thread owning wgpu::Device).
// Deliberately avoids RPCS3 headers so GSH_WebGPUJs stays lightweight.

static constexpr uint32_t kWgpuMaxFragTextures = 8;

enum class WgpuBlendMode : uint8_t
{
	Opaque = 0,
	Alpha = 1,       // SrcAlpha, OneMinusSrcAlpha (Add)
	Additive = 2,    // One / SrcAlpha, One (Add)
	PremulAlpha = 3, // One, OneMinusSrcAlpha (Add)
	Modulate = 4,    // DstColor, Zero (Add)
};

enum class WgpuCullMode : uint8_t
{
	None = 0,
	Front = 1,
	Back = 2,
};

struct WgpuVertex
{
	float pos[4];  // clip-space (x, y, z, w) -> @location(0)
	float col0[4]; // RSX COL0 (dest[1])      -> @location(1)
	float col1[4]; // RSX COL1 (dest[2])      -> @location(2)
	float tc0[4];  // RSX TEX0 (dest[7])      -> @location(3)
	float tc1[4];  // RSX TEX1 (dest[8])      -> @location(4)
	float tc2[4];  // RSX TEX2 (dest[9])      -> @location(5)
	float tc3[4];  // RSX TEX3 (dest[10])     -> @location(6)
	float tc4[4];  // RSX TEX4 (dest[11])     -> @location(7)
	float tc5[4];  // RSX TEX5 (dest[12])     -> @location(8)
	float tc6[4];  // RSX TEX6 (dest[13])     -> @location(9)
	float tc7[4];  // RSX TEX7 (dest[14])     -> @location(10)
	float fogc[4]; // RSX FOGC (dest[5])      -> @location(11)
};

struct WgpuTextureData
{
	uint64_t key = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<uint8_t> rgba; // tightly packed RGBA8 (width * height * 4)
};

struct WgpuFragmentProgramData
{
	uint64_t hash = 0;
	uint32_t shader_control = 0;
	std::vector<uint32_t> words; // raw RSX FP ucode words (multiple of 4)
};

struct WgpuDrawCmd
{
	bool is_clear = false;
	bool clear_color = false;
	bool clear_depth = false;
	float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
	float clear_depth_val = 1.0f;

	// Target RSX color and depth surfaces
	uint32_t surface_addr = 0;
	uint32_t depth_addr = 0;
	uint32_t surf_w = 0;
	uint32_t surf_h = 0;

	uint32_t first_vertex = 0;
	uint32_t vertex_count = 0;
	uint32_t first_index = 0;
	uint32_t index_count = 0;

	// Up to 8 bound fragment textures
	uint64_t tex_key[kWgpuMaxFragTextures] = {};
	uint32_t tex_rsx_addr[kWgpuMaxFragTextures] = {};
	uint32_t tex_enabled_mask = 0;
	uint32_t tex_all_enabled_mask = 0;
	uint32_t tex_skip_fmt = 0;
	uint32_t tex_skip_unit = 0xFFFFFFFFu;
	uint32_t tex_skip_width = 0;
	uint32_t tex_skip_height = 0;
	uint32_t tex_skip_offset = 0;
	uint32_t tex_skip_format = 0;
	uint32_t tex_skip_raw_control0 = 0;
	uint32_t tex_skip_raw_format = 0;
	uint32_t tex_skip_raw_rect = 0;
	uint32_t tex_skip_raw_offset = 0;
	uint32_t tex_debug_raw[3][4] = {};
	uint32_t tex_debug_write_seq[3][4] = {};

	// Active RSX fragment program (0 => textured fallback t0 * col0)
	uint64_t fp_hash = 0;
	uint32_t fp_shader_control = 0;
	uint32_t fp_inst_count = 0;
	uint32_t fp_tex_sample_mask = 0;
	uint32_t fp_output_mask = 0;
	uint64_t fp_opcode_sequence = 0; // first 10 opcodes, packed as 6 bits each
	// RSX fragment sampler coordinate transform: scale.xy, bias.xy, clamp bounds, and control flags.
	float fp_texcoord_scale_bias[kWgpuMaxFragTextures][4] = {
		{1.f, 1.f, 0.f, 0.f}, {1.f, 1.f, 0.f, 0.f},
		{1.f, 1.f, 0.f, 0.f}, {1.f, 1.f, 0.f, 0.f},
		{1.f, 1.f, 0.f, 0.f}, {1.f, 1.f, 0.f, 0.f},
		{1.f, 1.f, 0.f, 0.f}, {1.f, 1.f, 0.f, 0.f},
	};
	float fp_texcoord_clamp[kWgpuMaxFragTextures][4] = {};
	uint32_t fp_texcoord_control[kWgpuMaxFragTextures] = {};

	// Viewport
	uint32_t vp_x = 0;
	uint32_t vp_y = 0;
	uint32_t vp_w = 0;
	uint32_t vp_h = 0;

	// Pipeline state
	WgpuBlendMode blend_mode = WgpuBlendMode::Opaque;
	bool blend_enabled = false;
	uint16_t blend_sf_rgb = 1; // CELL_GCM_ONE
	uint16_t blend_df_rgb = 0; // CELL_GCM_ZERO
	uint16_t blend_sf_a = 1;
	uint16_t blend_df_a = 0;
	WgpuCullMode cull_mode = WgpuCullMode::None;
	uint8_t color_write_mask = 0xFu; // bit 0=R, 1=G, 2=B, 3=A
	bool depth_test = false;
	bool depth_write = false;
	uint8_t depth_func = 3; // 0=Never,1=Less,2=Equal,3=LessEqual,4=Greater,5=NotEqual,6=GreaterEqual,7=Always
	bool alpha_test = false;
	uint8_t alpha_func = 7;
	float alpha_ref = 0.0f;
};

struct WgpuFrameCommands
{
	uint64_t flip_id = 0;
	uint32_t flip_surface_addr = 0;
	uint32_t surf_w = 0;
	uint32_t surf_h = 0;
	bool has_clear = false;
	bool clear_depth = false;
	float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
	std::vector<WgpuVertex> vertices;
	std::vector<uint32_t> indices;
	std::vector<WgpuDrawCmd> draws;
	std::vector<WgpuTextureData> textures;
	std::vector<WgpuFragmentProgramData> frag_programs;

	void Clear()
	{
		flip_id = 0;
		flip_surface_addr = 0;
		surf_w = 0;
		surf_h = 0;
		has_clear = false;
		clear_depth = false;
		clear_rgba[0] = clear_rgba[1] = clear_rgba[2] = 0.f;
		clear_rgba[3] = 1.f;
		vertices.clear();
		indices.clear();
		draws.clear();
		textures.clear();
		frag_programs.clear();
	}
};

class WebGPUCmdStream
{
public:
	// Worker-thread API (no lock needed while recording)
	WgpuFrameCommands& Recording() { return m_recording; }

	void Publish(uint64_t flip_id)
	{
		m_recording.flip_id = flip_id;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			std::swap(m_published, m_recording);
			m_has_published = true;
		}
		m_recording.Clear();
	}

	// Main-thread API: returns true if a newer frame was swapped into `out`.
	bool Consume(WgpuFrameCommands& out, uint64_t last_consumed_flip)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_has_published || m_published.flip_id == last_consumed_flip)
		{
			return false;
		}
		std::swap(out, m_published);
		m_has_published = false;
		return true;
	}

private:
	std::mutex m_mutex;
	WgpuFrameCommands m_recording;
	WgpuFrameCommands m_published;
	bool m_has_published = false;
};

inline WebGPUCmdStream& GetWebGPUCmdStream()
{
	static WebGPUCmdStream s_stream;
	return s_stream;
}
