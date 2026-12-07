#pragma once

#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>

#ifdef HAS_WEBGPU
#include <webgpu/webgpu_cpp.h>
#include "WebGPUCmdStream.h"
#endif

// WebGPU-backed RSX (PS3 GPU) graphics handler for the browser build.
class CGSH_WebGPUJs
{
public:
#ifdef HAS_WEBGPU
	CGSH_WebGPUJs(wgpu::Device device, wgpu::Instance instance, wgpu::Surface surface, const std::string& backend);
#else
	CGSH_WebGPUJs(const std::string& backend);
#endif
	~CGSH_WebGPUJs();

	void Initialize();
	void Release();

	void SetPresentationParams(int windowWidth, int windowHeight);
	void PresentBackbuffer();
	void ConfigureSurface();

	// Render one frame. Called from the Emscripten main loop in Main.cpp
	// at the browser's `requestAnimationFrame` rate. Returns `true` if a frame was presented.
	bool Render();

	void SetBooted(bool booted) { m_booted = booted; }

private:
#ifdef HAS_WEBGPU
	struct SurfaceTarget
	{
		wgpu::Texture     colorTex;
		wgpu::Texture     depthTex;
		wgpu::TextureView colorView;
		wgpu::TextureView depthView;
		uint32_t          width = 0;
		uint32_t          height = 0;
	};

	struct TexGpuEntry
	{
		wgpu::Texture     tex;
		wgpu::TextureView view;
	};

	struct DepthTarget
	{
		wgpu::Texture     depthTex;
		wgpu::TextureView depthView;
		uint32_t          width = 0;
		uint32_t          height = 0;
		bool              initialized = false;
	};

	struct FpGpuEntry
	{
		wgpu::Buffer buf;
		uint32_t     inst_count = 0; // number of vec4<u32> instruction slots
	};

	void InitRsxPipelineResources();
	wgpu::RenderPipeline GetOrCreateRsxPipeline(const WgpuDrawCmd& cmd);
	SurfaceTarget* GetOrCreateSurface(uint32_t addr, uint32_t w, uint32_t h);
	DepthTarget* GetOrCreateDepthSurface(uint32_t addr, uint32_t w, uint32_t h);

	wgpu::Device m_device;
	wgpu::Queue m_queue;
	wgpu::Instance m_instance;
	wgpu::Surface m_surface;

	// Legacy VRAM front-buffer fallback texture
	wgpu::Texture m_fbTexture;
	uint32_t m_fbTexW = 0;
	uint32_t m_fbTexH = 0;
	uint64_t m_lastFlip = 0;
	uint64_t m_lastDrawnFlip = ~0ull;
	std::vector<uint32_t> m_fbStaging;

	// Blit pipeline for presenting RTT / front-buffer to swapchain
	wgpu::RenderPipeline  m_blitPipeline;
	wgpu::Sampler         m_blitSampler;
	wgpu::BindGroupLayout m_blitBGL;
	wgpu::RenderPipeline  m_geomPipeline;
	wgpu::Buffer          m_geomVbuf;

	// Real RSX->WebGPU WGSL Fragment Program Interpreter pipeline resources
	wgpu::ShaderModule    m_rsxShaderMod;
	wgpu::BindGroupLayout m_rsxBGL;
	wgpu::PipelineLayout  m_rsxPipelineLayout;
	wgpu::Sampler         m_rsxSampler;
	std::unordered_map<uint64_t, wgpu::RenderPipeline> m_rsxPipelines;

	// Per-RSX-surface-address RTT cache (color) and separate zeta-address depth cache
	std::unordered_map<uint32_t, SurfaceTarget> m_surfaces;
	std::unordered_map<uint32_t, DepthTarget>   m_depthSurfaces;
	uint32_t              m_lastDrawnSurface = 0;
	uint32_t              m_presentSurface = 0;

	// Shared vertex/index buffers, dynamic uniform buffer, fallback 1x1 white tex, dummy FP buffer
	wgpu::Buffer          m_rsxVbuf;
	size_t                m_rsxVbufCap = 0;
	wgpu::Buffer          m_rsxIbuf;
	size_t                m_rsxIbufCap = 0;
	wgpu::Buffer          m_drawUniBuf;
	size_t                m_drawUniCap = 0;
	wgpu::Buffer          m_dummyFpBuf;
	wgpu::Texture         m_whiteTex;
	wgpu::TextureView     m_whiteView;
	wgpu::Texture         m_videoYTex;
	wgpu::Texture         m_videoChromaTex;
	wgpu::TextureView     m_videoYView;
	wgpu::TextureView     m_videoChromaView;

	// GPU caches for decoded textures, RSX fragment programs, and draw BindGroups
	std::unordered_map<uint64_t, TexGpuEntry> m_texCache;
	std::unordered_map<uint64_t, FpGpuEntry>  m_fpCache;
	std::unordered_map<uint64_t, wgpu::BindGroup> m_bindGroupCache;

	WgpuFrameCommands     m_activeFrame;
	uint64_t              m_lastConsumedFlip = 0;
	bool                  m_hasGpuFrame = false;
#endif
	std::string m_backend;
	int m_windowWidth = 1280;
	int m_windowHeight = 720;
	int m_framesRendered = 0;
	bool m_booted = false;
};
