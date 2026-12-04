#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

// Pure-C++ shared command stream between WebGPUGSRender (RSX worker thread)
// and CGSH_WebGPUJs (browser main thread owning wgpu::Device).
// Deliberately avoids RPCS3 headers so GSH_WebGPUJs stays lightweight.

struct WgpuVertex
{
	float pos[4]; // clip-space (x, y, z, w)
	float uv[2];  // texture coordinates
	float col[4]; // RGBA in [0, 1]
};

struct WgpuTextureData
{
	uint64_t key = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<uint8_t> rgba; // tightly packed RGBA8 (width * height * 4)
};

struct WgpuDrawCmd
{
	uint32_t first_vertex = 0;
	uint32_t vertex_count = 0;
	uint64_t tex_key = 0; // 0 => 1x1 white fallback texture
	uint32_t vp_x = 0;
	uint32_t vp_y = 0;
	uint32_t vp_w = 0;
	uint32_t vp_h = 0;
	bool blend_enabled = false;
	bool depth_test = false;
	bool depth_write = false;
};

struct WgpuFrameCommands
{
	uint64_t flip_id = 0;
	uint32_t surf_w = 0;
	uint32_t surf_h = 0;
	bool has_clear = false;
	bool clear_depth = false;
	float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
	std::vector<WgpuVertex> vertices;
	std::vector<WgpuDrawCmd> draws;
	std::vector<WgpuTextureData> textures;

	void Clear()
	{
		flip_id = 0;
		surf_w = 0;
		surf_h = 0;
		has_clear = false;
		clear_depth = false;
		clear_rgba[0] = clear_rgba[1] = clear_rgba[2] = 0.f;
		clear_rgba[3] = 1.f;
		vertices.clear();
		draws.clear();
		textures.clear();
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
