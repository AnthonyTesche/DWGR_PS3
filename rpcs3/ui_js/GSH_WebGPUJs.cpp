#include "GSH_WebGPUJs.h"
#include "WasmPerformance.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef HAS_WEBGPU
#include <emscripten/em_asm.h>
#include <emscripten/heap.h>
// Front display-buffer descriptor published by WebGPUGSRender::flip() on the RSX worker.
extern std::atomic<uint64_t> g_webgpu_flip_count;
extern std::atomic<uint32_t> g_webgpu_content_frames;
extern std::atomic<uint32_t> g_webgpu_fb_addr;
extern std::atomic<uint32_t> g_webgpu_fb_width;
extern std::atomic<uint32_t> g_webgpu_fb_height;
extern std::atomic<uint32_t> g_webgpu_fb_pitch;
extern std::atomic<uint64_t> g_webgpu_fb_host;
extern std::atomic<uint32_t> g_webgpu_clear_color;
extern std::atomic<uint64_t> g_webgpu_tex_host;
extern std::atomic<uint32_t> g_webgpu_tex_w;
extern std::atomic<uint32_t> g_webgpu_tex_h;
extern std::atomic<uint32_t> g_webgpu_tex_pitch;
extern std::atomic<uint64_t> g_webgpu_tex_flip;
extern "C" char g_webgpu_frame_diag[1024] = "";

namespace
{
	struct DrawUniformsGPU
	{
		uint32_t flags;         // bit 0: has_fp, bit 1: fp16_out, bits 4..7: tex_en_mask, bit 8: alpha_test, bits 9..11: alpha_func
		uint32_t fp_inst_count; // number of vec4<u32> instruction slots in prog
		float    alpha_ref;
		uint32_t _pad0;
		float texcoord_scale_bias[kWgpuMaxFragTextures][4];
		float texcoord_clamp[kWgpuMaxFragTextures][4];
	};
	static_assert(sizeof(DrawUniformsGPU) == 272, "DrawUniformsGPU must match WGSL uniform layout");
	static constexpr uint32_t kDrawUniStride = 512u; // WebGPU minUniformBufferOffsetAlignment

	wgpu::CompareFunction to_wgpu_compare(uint8_t fn)
	{
		switch (fn & 7u)
		{
		case 0: return wgpu::CompareFunction::Never;
		case 1: return wgpu::CompareFunction::Less;
		case 2: return wgpu::CompareFunction::Equal;
		case 3: return wgpu::CompareFunction::LessEqual;
		case 4: return wgpu::CompareFunction::Greater;
		case 5: return wgpu::CompareFunction::NotEqual;
		case 6: return wgpu::CompareFunction::GreaterEqual;
		default: return wgpu::CompareFunction::Always;
		}
	}

	uint8_t encode_rsx_blend_factor(uint16_t f)
	{
		switch (f)
		{
		case 0x0000u: return 0u;  // ZERO
		case 0x0001u: return 1u;  // ONE
		case 0x0300u: return 2u;  // SRC_COLOR
		case 0x0301u: return 3u;  // ONE_MINUS_SRC_COLOR
		case 0x0302u: return 4u;  // SRC_ALPHA
		case 0x0303u: return 5u;  // ONE_MINUS_SRC_ALPHA
		case 0x0304u: return 6u;  // DST_ALPHA
		case 0x0305u: return 7u;  // ONE_MINUS_DST_ALPHA
		case 0x0306u: return 8u;  // DST_COLOR
		case 0x0307u: return 9u;  // ONE_MINUS_DST_COLOR
		case 0x0308u: return 10u; // SRC_ALPHA_SATURATE
		case 0x8001u: case 0x8003u: return 11u; // CONSTANT_COLOR / CONSTANT_ALPHA
		case 0x8002u: case 0x8004u: return 12u; // ONE_MINUS_CONSTANT_*
		default: return 1u;
		}
	}

	wgpu::BlendFactor decode_wgpu_blend_factor(uint8_t code)
	{
		switch (code)
		{
		case 0u:  return wgpu::BlendFactor::Zero;
		case 1u:  return wgpu::BlendFactor::One;
		case 2u:  return wgpu::BlendFactor::Src;
		case 3u:  return wgpu::BlendFactor::OneMinusSrc;
		case 4u:  return wgpu::BlendFactor::SrcAlpha;
		case 5u:  return wgpu::BlendFactor::OneMinusSrcAlpha;
		case 6u:  return wgpu::BlendFactor::DstAlpha;
		case 7u:  return wgpu::BlendFactor::OneMinusDstAlpha;
		case 8u:  return wgpu::BlendFactor::Dst;
		case 9u:  return wgpu::BlendFactor::OneMinusDst;
		case 10u: return wgpu::BlendFactor::SrcAlphaSaturated;
		case 11u: return wgpu::BlendFactor::Constant;
		case 12u: return wgpu::BlendFactor::OneMinusConstant;
		default:  return wgpu::BlendFactor::One;
		}
	}

	uint64_t make_pipeline_key(const WgpuDrawCmd& cmd)
	{
		const uint64_t be = cmd.blend_enabled ? 1ull : 0ull;
		const uint64_t sr = be ? encode_rsx_blend_factor(cmd.blend_sf_rgb) : 1ull;
		const uint64_t dr = be ? encode_rsx_blend_factor(cmd.blend_df_rgb) : 0ull;
		const uint64_t sa = be ? encode_rsx_blend_factor(cmd.blend_sf_a) : 1ull;
		const uint64_t da = be ? encode_rsx_blend_factor(cmd.blend_df_a) : 0ull;
		const uint64_t c  = static_cast<uint64_t>(cmd.cull_mode) & 3ull;
		const uint64_t dt = cmd.depth_test ? 1ull : 0ull;
		const uint64_t dw = cmd.depth_write ? 1ull : 0ull;
		const uint64_t df = dt ? (cmd.depth_func & 7ull) : 7ull;
		const uint64_t cm = static_cast<uint64_t>(cmd.color_write_mask) & 0xFull;
		return be | (sr << 1u) | (dr << 5u) | (sa << 9u) | (da << 13u) |
		       (c << 17u) | (dt << 19u) | (dw << 20u) | (df << 21u) | (cm << 24u);
	}
} // namespace

CGSH_WebGPUJs::CGSH_WebGPUJs(wgpu::Device device, wgpu::Instance instance, wgpu::Surface surface, const std::string& backend)
    : m_device(device)
    , m_instance(instance)
    , m_surface(surface)
    , m_backend(backend)
{
	printf("[GSH_WebGPUJs] constructed with backend='%s'\n", backend.c_str());
	m_queue = m_device.GetQueue();
}
#else
CGSH_WebGPUJs::CGSH_WebGPUJs(const std::string& backend)
    : m_backend(backend)
{
	printf("[GSH_WebGPUJs] constructed (no-WebGPU build) with backend='%s'\n", backend.c_str());
}
#endif

CGSH_WebGPUJs::~CGSH_WebGPUJs()
{
	Release();
}

void CGSH_WebGPUJs::Initialize()
{
	printf("[GSH_WebGPUJs] Initialize — surface configured %dx%d\n", m_windowWidth, m_windowHeight);
	ConfigureSurface();
}

void CGSH_WebGPUJs::Release()
{
	printf("[GSH_WebGPUJs] Release\n");
}

void CGSH_WebGPUJs::SetPresentationParams(int windowWidth, int windowHeight)
{
	m_windowWidth = windowWidth;
	m_windowHeight = windowHeight;
	printf("[GSH_WebGPUJs] SetPresentationParams %dx%d\n", windowWidth, windowHeight);
}

void CGSH_WebGPUJs::PresentBackbuffer()
{
}

void CGSH_WebGPUJs::ConfigureSurface()
{
#ifdef HAS_WEBGPU
	if (!m_surface || !m_device) return;
	wgpu::SurfaceConfiguration cfg = {};
	cfg.device      = m_device;
	cfg.format      = wgpu::TextureFormat::BGRA8Unorm;
	cfg.usage       = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopyDst;
	cfg.alphaMode   = wgpu::CompositeAlphaMode::Opaque;
	cfg.width       = static_cast<uint32_t>(m_windowWidth);
	cfg.height      = static_cast<uint32_t>(m_windowHeight);
	cfg.presentMode = wgpu::PresentMode::Fifo;
	m_surface.Configure(&cfg);
	printf("[GSH_WebGPUJs] ConfigureSurface %dx%d BGRA8Unorm Fifo\n", m_windowWidth, m_windowHeight);
#endif
}

#ifdef HAS_WEBGPU
void CGSH_WebGPUJs::InitRsxPipelineResources()
{
	if (m_rsxShaderMod) return;

	// Unified RSX Vertex-Passthrough + WGSL RSX Fragment Program Interpreter shader.
	// Vertex attributes carry CPU-executed RSX VP outputs (pos, col0, col1, tc0..tc7, fogc).
	// Fragment stage either executes the bound RSX FP bytecode (flags & 1) or falls back to t0 * col0.
	static const char* kRsxInterpWGSL = R"WGSL(
diagnostic(off, derivative_uniformity);

struct VSIn {
  @location(0)  pos  : vec4<f32>,
  @location(1)  col0 : vec4<f32>,
  @location(2)  col1 : vec4<f32>,
  @location(3)  tc0  : vec4<f32>,
  @location(4)  tc1  : vec4<f32>,
  @location(5)  tc2  : vec4<f32>,
  @location(6)  tc3  : vec4<f32>,
  @location(7)  tc4  : vec4<f32>,
  @location(8)  tc5  : vec4<f32>,
  @location(9)  tc6  : vec4<f32>,
  @location(10) tc7  : vec4<f32>,
  @location(11) fogc : vec4<f32>,
};

struct VSOut {
  @builtin(position) pos : vec4<f32>,
  @location(0)  col0 : vec4<f32>,
  @location(1)  col1 : vec4<f32>,
  @location(2)  tc0  : vec4<f32>,
  @location(3)  tc1  : vec4<f32>,
  @location(4)  tc2  : vec4<f32>,
  @location(5)  tc3  : vec4<f32>,
  @location(6)  tc4  : vec4<f32>,
  @location(7)  tc5  : vec4<f32>,
  @location(8)  tc6  : vec4<f32>,
  @location(9)  tc7  : vec4<f32>,
  @location(10) fogc : vec4<f32>,
};

@vertex fn vs_main(i : VSIn) -> VSOut {
  var o : VSOut;
  o.pos  = i.pos;
  o.col0 = i.col0;
  o.col1 = i.col1;
  o.tc0  = i.tc0;
  o.tc1  = i.tc1;
  o.tc2  = i.tc2;
  o.tc3  = i.tc3;
  o.tc4  = i.tc4;
  o.tc5  = i.tc5;
  o.tc6  = i.tc6;
  o.tc7  = i.tc7;
  o.fogc = i.fogc;
  return o;
}

struct DrawUniforms {
  flags         : u32,
  fp_inst_count : u32,
  alpha_ref     : f32,
  _pad0         : u32,
  texcoord_scale_bias : array<vec4<f32>, 8>,
  texcoord_clamp : array<vec4<f32>, 8>,
};

@group(0) @binding(0) var samp : sampler;
@group(0) @binding(1) var tex0 : texture_2d<f32>;
@group(0) @binding(2) var tex1 : texture_2d<f32>;
@group(0) @binding(3) var tex2 : texture_2d<f32>;
@group(0) @binding(4) var tex3 : texture_2d<f32>;
@group(0) @binding(5) var tex4 : texture_2d<f32>;
@group(0) @binding(6) var tex5 : texture_2d<f32>;
@group(0) @binding(7) var tex6 : texture_2d<f32>;
@group(0) @binding(8) var tex7 : texture_2d<f32>;
@group(0) @binding(9) var<storage, read> prog : array<vec4<u32>>;
@group(0) @binding(10) var<uniform> uni : DrawUniforms;

fn swap16(w : u32) -> u32 {
  return ((w & 0x00FF00FFu) << 8u) | ((w & 0xFF00FF00u) >> 8u);
}

fn comp(v : vec4<f32>, i : u32) -> f32 {
  if (i == 0u) { return v.x; }
  if (i == 1u) { return v.y; }
  if (i == 2u) { return v.z; }
  return v.w;
}

fn swizzle4(v : vec4<f32>, sw : u32) -> vec4<f32> {
  if (sw == 0xE4u) { return v; }
  return vec4<f32>(
    comp(v, sw & 3u),
    comp(v, (sw >> 2u) & 3u),
    comp(v, (sw >> 4u) & 3u),
    comp(v, (sw >> 6u) & 3u)
  );
}

fn sample_unit(unit : u32, uv : vec2<f32>, lod : f32) -> vec4<f32> {
  let idx = min(unit, 7u);
  let xform = uni.texcoord_scale_bias[idx];
  var coord = uv * xform.xy + xform.zw;
  if ((uni.flags & (1u << (16u + idx))) != 0u) {
    let bounds = uni.texcoord_clamp[idx];
    coord = clamp(coord, bounds.xy, bounds.zw);
  }
  switch unit {
    case 0u: { return textureSampleLevel(tex0, samp, coord, lod); }
    case 1u: { return textureSampleLevel(tex1, samp, coord, lod); }
    case 2u: { return textureSampleLevel(tex2, samp, coord, lod); }
    case 3u: { return textureSampleLevel(tex3, samp, coord, lod); }
    case 4u: { return textureSampleLevel(tex4, samp, coord, lod); }
    case 5u: { return textureSampleLevel(tex5, samp, coord, lod); }
    case 6u: { return textureSampleLevel(tex6, samp, coord, lod); }
    case 7u: { return textureSampleLevel(tex7, samp, coord, lod); }
    default: { return vec4<f32>(1.0); }
  }
}

fn decode_cond(mode : u32, c : vec4<f32>) -> vec4<bool> {
  let z = vec4<f32>(0.0);
  switch mode {
    case 7u: { return vec4<bool>(true); }
    case 6u: { return c >= z; }
    case 3u: { return c <= z; }
    case 5u: { return c != z; }
    case 4u: { return c > z; }
    case 1u: { return c < z; }
    case 2u: { return c == z; }
    default: { return vec4<bool>(false); }
  }
}

fn mod_scale(code : u32) -> f32 {
  switch code {
    case 1u: { return 2.0; }
    case 2u: { return 4.0; }
    case 3u: { return 8.0; }
    case 5u: { return 0.5; }
    case 6u: { return 0.25; }
    case 7u: { return 0.125; }
    default: { return 1.0; }
  }
}

fn alpha_test_fail(a : f32, fn_code : u32, ref_val : f32) -> bool {
  switch fn_code {
    case 0u: { return true; }             // Never
    case 1u: { return !(a < ref_val); }   // Less
    case 2u: { return !(a == ref_val); }  // Equal
    case 3u: { return !(a <= ref_val); }  // LessEqual
    case 4u: { return !(a > ref_val); }   // Greater
    case 5u: { return !(a != ref_val); }  // NotEqual
    case 6u: { return !(a >= ref_val); }  // GreaterEqual
    default: { return false; }            // Always
  }
}

@fragment fn fs_main(v : VSOut, @builtin(front_facing) ff : bool) -> @location(0) vec4<f32> {
  var out_col : vec4<f32>;

  if ((uni.flags & 1u) == 0u || uni.fp_inst_count == 0u) {
    // Fallback textured mode when no RSX fragment program is bound.
    let uv = select(v.tc0.xy, v.tc1.xy, v.tc0.x < 0.0 || v.tc0.y < 0.0);
    let t = textureSampleLevel(tex0, samp, uv, 0.0);
    out_col = t * v.col0;
  } else {
    var R32 : array<vec4<f32>, 48>;
    var R16 : array<vec4<f32>, 48>;
    var cc  : array<vec4<f32>, 2>;
    cc[0] = vec4<f32>(0.0);
    cc[1] = vec4<f32>(0.0);
    for (var k = 0u; k < 24u; k = k + 1u) {
      R32[k] = vec4<f32>(0.0);
      R16[k] = vec4<f32>(0.0);
    }

    let n = min(uni.fp_inst_count, arrayLength(&prog));
    var ip : u32 = 0u;
    var test_addr : i32 = -1;
    var jump_addr : i32 = -1;
    var loop_start : i32 = -1;
    var loop_end : i32 = -1;
    var loop_cnt : i32 = 0;

    for (var guard = 0u; guard < 1024u; guard = guard + 1u) {
      if (i32(ip) == test_addr) {
        ip = u32(max(jump_addr, 0));
        test_addr = -1;
        jump_addr = -1;
      } else if (i32(ip) == loop_end) {
        if (loop_cnt > 0) {
          loop_cnt = loop_cnt - 1;
          ip = u32(max(loop_start, 0));
        } else {
          loop_end = -1;
          loop_start = -1;
        }
      }
      if (ip >= n) { break; }

      let raw = prog[ip];
      let w0 = swap16(raw.x);
      let w1 = swap16(raw.y);
      let w2 = swap16(raw.z);
      let w3 = swap16(raw.w);

      let op = (w0 >> 24u) & 0x3Fu;
      let end_bit = (w0 & 1u) != 0u;
      let is_flow = ((w2 >> 31u) & 1u) != 0u;
      var inst_len : u32 = 1u;

      if (is_flow) {
        let fop = op | 0x40u;
        let cmode = (w1 >> 18u) & 7u;
        var cond_ok = true;
        if (cmode != 7u) {
          let cv = swizzle4(cc[(w1 >> 31u) & 1u], (w1 >> 21u) & 0xFFu);
          let cb = decode_cond(cmode, cv);
          cond_ok = cb.x || cb.y || cb.z || cb.w;
        }
        if (fop == 0x45u) { // RET
          break;
        } else if (fop == 0x42u) { // IFE
          if (cond_ok) {
            if (w2 < w3) {
              test_addr = i32(w2 >> 2u);
              jump_addr = i32(w3 >> 2u);
            }
            ip = ip + 1u;
          } else {
            ip = w2 >> 2u;
          }
          continue;
        } else if (fop == 0x43u || fop == 0x44u) { // LOOP / REP
          if (cond_ok) {
            let cnt_a = i32((w2 >> 2u) & 0xFFu);
            let cnt_b = i32((w2 >> 10u) & 0xFFu);
            let step  = max(i32((w2 >> 19u) & 0xFFu), 1);
            loop_cnt = max((cnt_a - cnt_b) / step, 0);
            loop_start = i32(ip + 1u);
            loop_end = i32(w3 >> 2u);
            ip = ip + 1u;
          } else {
            ip = w3 >> 2u;
          }
          continue;
        } else if (fop == 0x40u) { // BRK
          if (loop_end > 0) {
            ip = u32(loop_end);
            loop_cnt = 0;
            continue;
          }
        }
        ip = ip + 1u;
        continue;
      }

      // Class 1: no src/dst
      if (op == 0x00u || op == 0x3Du || op == 0x3Eu) {
        if (end_bit) { break; }
        ip = ip + 1u;
        continue;
      }
      if (op == 0x12u) { // KIL
        let cmode = (w1 >> 18u) & 7u;
        var kill_it = true;
        if (cmode != 7u) {
          let cv = swizzle4(cc[(w1 >> 31u) & 1u], (w1 >> 21u) & 0xFFu);
          let cb = decode_cond(cmode, cv);
          kill_it = cb.x || cb.y || cb.z || cb.w;
        }
        if (kill_it) {
          discard;
        }
        if (end_bit) { break; }
        ip = ip + 1u;
        continue;
      }

      // Determine how many source operands this opcode actually reads.
      // Unused w2/w3 fields may hold arbitrary bits (including type==2), which must NOT advance ip by 2!
      var nsrc : u32 = 2u;
      switch op {
        case 0x01u, 0x10u, 0x11u, 0x13u, 0x14u, 0x15u, 0x16u, 0x17u, 0x18u,
             0x1Au, 0x1Bu, 0x1Cu, 0x1Du, 0x1Eu, 0x20u, 0x21u, 0x22u, 0x23u,
             0x24u, 0x25u, 0x27u, 0x28u, 0x29u, 0x2Au, 0x2Cu, 0x2Du, 0x39u: { nsrc = 1u; }
        case 0x04u, 0x19u, 0x1Fu, 0x2Eu: { nsrc = 3u; }
        default: { nsrc = 2u; }
      }

      // Decode inline constant only if a USED source uses RSX_FP_REGISTER_TYPE_CONSTANT (2)
      let t0 = w1 & 3u;
      let t1 = select(3u, w2 & 3u, nsrc >= 2u);
      let t2 = select(3u, w3 & 3u, nsrc >= 3u);
      var inline_const = vec4<f32>(0.0);
      if (t0 == 2u || t1 == 2u || t2 == 2u) {
        inst_len = 2u;
        let craw = prog[min(ip + 1u, n - 1u)];
        inline_const = vec4<f32>(
          bitcast<f32>(swap16(craw.x)),
          bitcast<f32>(swap16(craw.y)),
          bitcast<f32>(swap16(craw.z)),
          bitcast<f32>(swap16(craw.w))
        );
      }

      // Fetch input register if any source uses RSX_FP_REGISTER_TYPE_INPUT (1)
      var in_val = vec4<f32>(0.0, 0.0, 0.0, 1.0);
      if (t0 == 1u || t1 == 1u || t2 == 1u) {
        let in_idx = (w0 >> 13u) & 0xFu;
        switch in_idx {
          case 0u:  { in_val = v.pos; }
          case 1u:  { in_val = v.col0; }
          case 2u:  { in_val = v.col1; }
          case 3u:  { in_val = v.fogc; }
          case 4u:  { in_val = v.tc0; }
          case 5u:  { in_val = v.tc1; }
          case 6u:  { in_val = v.tc2; }
          case 7u:  { in_val = v.tc3; }
          case 8u:  { in_val = v.tc4; }
          case 9u:  { in_val = v.tc5; }
          case 10u: { in_val = v.tc6; }
          case 11u: { in_val = v.tc7; }
          case 13u: { in_val = v.tc0; } // GLSL interpreter maps RSX input 13 to in_regs[6] (tc0).
          case 14u: { in_val = select(vec4<f32>(-1.0), vec4<f32>(1.0), ff); }
          default:  { in_val = vec4<f32>(0.0, 0.0, 0.0, 1.0); }
        }
      }

      // Read s0
      var s0 = vec4<f32>(0.0);
      if (t0 == 0u) {
        let idx = (w1 >> 2u) & 0x3Fu;
        s0 = select(R32[min(idx, 47u)], R16[min(idx, 47u)], ((w1 >> 8u) & 1u) != 0u);
      } else if (t0 == 1u) {
        s0 = in_val;
      } else if (t0 == 2u) {
        s0 = inline_const;
      }
      s0 = swizzle4(s0, (w1 >> 9u) & 0xFFu);
      if (((w1 >> 29u) & 1u) != 0u) { s0 = abs(s0); }
      if (((w1 >> 17u) & 1u) != 0u) { s0 = -s0; }

      // Read s1
      var s1 = vec4<f32>(0.0);
      if (t1 == 0u) {
        let idx = (w2 >> 2u) & 0x3Fu;
        s1 = select(R32[min(idx, 47u)], R16[min(idx, 47u)], ((w2 >> 8u) & 1u) != 0u);
      } else if (t1 == 1u) {
        s1 = in_val;
      } else if (t1 == 2u) {
        s1 = inline_const;
      }
      s1 = swizzle4(s1, (w2 >> 9u) & 0xFFu);
      if (((w2 >> 18u) & 1u) != 0u) { s1 = abs(s1); }
      if (((w2 >> 17u) & 1u) != 0u) { s1 = -s1; }

      // Read s2
      var s2 = vec4<f32>(0.0);
      if (t2 == 0u) {
        let idx = (w3 >> 2u) & 0x3Fu;
        s2 = select(R32[min(idx, 47u)], R16[min(idx, 47u)], ((w3 >> 8u) & 1u) != 0u);
      } else if (t2 == 1u) {
        s2 = in_val;
      } else if (t2 == 2u) {
        s2 = inline_const;
      }
      s2 = swizzle4(s2, (w3 >> 9u) & 0xFFu);
      if (((w3 >> 18u) & 1u) != 0u) { s2 = abs(s2); }
      if (((w3 >> 17u) & 1u) != 0u) { s2 = -s2; }

      var res = vec4<f32>(0.0);
      switch op {
        case 0x01u: { res = s0; }                                              // MOV
        case 0x02u: { res = s0 * s1; }                                         // MUL
        case 0x03u: { res = s0 + s1; }                                         // ADD
        case 0x04u: { res = s0 * s1 + s2; }                                    // MAD
        case 0x05u: { res = vec4<f32>(dot(s0.xyz, s1.xyz)); }                  // DP3
        case 0x06u: { res = vec4<f32>(dot(s0, s1)); }                          // DP4
        case 0x07u: { res = vec4<f32>(1.0, s0.y * s1.y, s0.z, s1.w); }         // DST
        case 0x08u: { res = min(s0, s1); }                                     // MIN
        case 0x09u: { res = max(s0, s1); }                                     // MAX
        case 0x0Au: { res = select(vec4<f32>(0.0), vec4<f32>(1.0), s0 <  s1); }// SLT
        case 0x0Bu: { res = select(vec4<f32>(0.0), vec4<f32>(1.0), s0 >= s1); }// SGE
        case 0x0Cu: { res = select(vec4<f32>(0.0), vec4<f32>(1.0), s0 <= s1); }// SLE
        case 0x0Du: { res = select(vec4<f32>(0.0), vec4<f32>(1.0), s0 >  s1); }// SGT
        case 0x0Eu: { res = select(vec4<f32>(0.0), vec4<f32>(1.0), s0 != s1); }// SNE
        case 0x0Fu: { res = select(vec4<f32>(0.0), vec4<f32>(1.0), s0 == s1); }// SEQ
        case 0x10u: { res = fract(s0); }                                       // FRC
        case 0x11u: { res = floor(s0); }                                       // FLR
        case 0x15u: { res = dpdx(s0); }                                        // DDX
        case 0x16u: { res = dpdy(s0); }                                        // DDY
        case 0x17u, 0x19u, 0x31u: {                                            // TEX / TXD / TXB
          let u = (w0 >> 17u) & 0xFu;
          res = sample_unit(u, s0.xy, 0.0);
          if (((w0 >> 21u) & 1u) != 0u) { res = res * 2.0 - 1.0; }
        }
        case 0x18u: {                                                          // TXP
          let u = (w0 >> 17u) & 0xFu;
          let invw = select(1.0 / s0.w, 1.0, abs(s0.w) < 1e-6);
          res = sample_unit(u, s0.xy * invw, 0.0);
          if (((w0 >> 21u) & 1u) != 0u) { res = res * 2.0 - 1.0; }
        }
        case 0x2Fu: {                                                          // TXL
          let u = (w0 >> 17u) & 0xFu;
          res = sample_unit(u, s0.xy, s1.x);
          if (((w0 >> 21u) & 1u) != 0u) { res = res * 2.0 - 1.0; }
        }
        case 0x1Au: { res = vec4<f32>(1.0 / select(s0.x, 1e-6, abs(s0.x) < 1e-6)); } // RCP
        case 0x1Bu: { res = vec4<f32>(inverseSqrt(max(abs(s0.x), 1e-12))); }         // RSQ
        case 0x1Cu: { res = vec4<f32>(exp2(s0.x)); }                                 // EX2
        case 0x1Du: { res = vec4<f32>(log2(max(abs(s0.x), 1e-12))); }                // LG2
        case 0x1Eu: {                                                                // LIT
          let ndl = max(s0.x, 0.0);
          let ndh = max(s0.y, 0.0);
          let pw  = clamp(s0.w, -128.0, 128.0);
          let sp  = select(0.0, pow(ndh, pw), s0.x > 0.0);
          res = vec4<f32>(1.0, ndl, sp, 1.0);
        }
        case 0x1Fu: { res = mix(s1, s2, s0); }                                 // LRP
        case 0x20u: { res = vec4<f32>(1.0); }                                  // STR
        case 0x21u: { res = vec4<f32>(0.0); }                                  // SFL
        case 0x22u: { res = vec4<f32>(cos(s0.x)); }                            // COS
        case 0x23u: { res = vec4<f32>(sin(s0.x)); }                            // SIN
        case 0x26u: { res = vec4<f32>(pow(max(s0.x, 1e-6), clamp(s1.x, -32.0, 32.0))); } // POW
        case 0x2Eu: { res = vec4<f32>(dot(s0.xy, s1.xy) + s2.x); }             // DP2A
        case 0x36u: { res = vec4<f32>(reflect(s0.xyz, s1.xyz), 1.0); }         // REFL
        case 0x38u: { res = vec4<f32>(dot(s0.xy, s1.xy)); }                    // DP2
        case 0x39u: {                                                          // NRM
          let len2 = dot(s0.xyz, s0.xyz);
          res = vec4<f32>(s0.xyz * inverseSqrt(max(len2, 1e-12)), 1.0);
        }
        case 0x13u: { res = vec4<f32>(bitcast<f32>(pack4x8snorm(s0))); }         // PK4
        case 0x14u: { res = unpack4x8snorm(bitcast<u32>(s0.x)); }                // UP4
        case 0x24u: { res = vec4<f32>(bitcast<f32>(pack2x16float(s0.xy))); }     // PK2
        case 0x25u: { res = unpack2x16float(bitcast<u32>(s0.x)).xyxy; }          // UP2
        case 0x27u, 0x2Cu: { res = vec4<f32>(bitcast<f32>(pack4x8unorm(s0))); }  // PKB / PKG
        case 0x28u, 0x2Du: { res = unpack4x8unorm(bitcast<u32>(s0.x)); }         // UPB / UPG
        case 0x29u: { res = vec4<f32>(bitcast<f32>(pack2x16snorm(s0.xy))); }     // PK16
        case 0x2Au: { res = unpack2x16snorm(bitcast<u32>(s0.x)).xyxy; }          // UP16
        case 0x3Au: { res = s0 / vec4<f32>(s1.x); }                            // DIV
        case 0x3Bu: { res = s0 * inverseSqrt(max(abs(s1.x), 1e-12)); }              // DIVSQ
        default:    { res = s0; }
      }

      // Write destination
      var wmask = vec4<bool>(
        ((w0 >> 9u)  & 1u) != 0u,
        ((w0 >> 10u) & 1u) != 0u,
        ((w0 >> 11u) & 1u) != 0u,
        ((w0 >> 12u) & 1u) != 0u
      );
      if (((w0 >> 8u) & 1u) != 0u) { // SET COND
        let cid = (w1 >> 30u) & 1u;
        cc[cid] = select(cc[cid], res, wmask);
      }
      if (((w0 >> 30u) & 1u) == 0u) { // !NO_DEST
        var dst_val = res * mod_scale((w2 >> 28u) & 7u);
        if (((w0 >> 31u) & 1u) != 0u) { // SAT
          dst_val = clamp(dst_val, vec4<f32>(0.0), vec4<f32>(1.0));
        }
        let cmode = (w1 >> 18u) & 7u;
        if (cmode != 7u) {
          let cv = swizzle4(cc[(w1 >> 31u) & 1u], (w1 >> 21u) & 0xFFu);
          let cb = decode_cond(cmode, cv);
          wmask = vec4<bool>(wmask.x && cb.x, wmask.y && cb.y, wmask.z && cb.z, wmask.w && cb.w);
        }
        let dst_reg = (w0 >> 1u) & 0x3Fu;
        if (((w0 >> 7u) & 1u) != 0u) {
          let di = min(dst_reg, 47u);
          R16[di] = select(R16[di], dst_val, wmask);
        } else {
          let di = min(dst_reg, 47u);
          R32[di] = select(R32[di], dst_val, wmask);
        }
      }

      if (end_bit) { break; }
      ip = ip + inst_len;
    }

    if ((uni.flags & 2u) != 0u) {
      out_col = R16[0];
    } else {
      out_col = R32[0];
    }
  }

  if ((uni.flags & 256u) != 0u) {
    let afn = (uni.flags >> 9u) & 7u;
    if (alpha_test_fail(out_col.a, afn, uni.alpha_ref)) {
      discard;
    }
  }
  return out_col;
}
	)WGSL";

	wgpu::ShaderSourceWGSL wgsl = {};
	wgsl.code = kRsxInterpWGSL;
	wgpu::ShaderModuleDescriptor smd = {};
	smd.nextInChain = &wgsl;
	m_rsxShaderMod = m_device.CreateShaderModule(&smd);

	wgpu::BindGroupLayoutEntry bgle[11] = {};
	bgle[0].binding = 0; bgle[0].visibility = wgpu::ShaderStage::Fragment; bgle[0].sampler.type = wgpu::SamplerBindingType::Filtering;
	for (uint32_t i = 0; i < kWgpuMaxFragTextures; ++i)
	{
		bgle[1 + i].binding = 1 + i;
		bgle[1 + i].visibility = wgpu::ShaderStage::Fragment;
		bgle[1 + i].texture.sampleType = wgpu::TextureSampleType::Float;
		bgle[1 + i].texture.viewDimension = wgpu::TextureViewDimension::e2D;
	}
	bgle[9].binding = 9; bgle[9].visibility = wgpu::ShaderStage::Fragment; bgle[9].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
	bgle[10].binding = 10; bgle[10].visibility = wgpu::ShaderStage::Fragment; bgle[10].buffer.type = wgpu::BufferBindingType::Uniform;
	bgle[10].buffer.hasDynamicOffset = true;
	bgle[10].buffer.minBindingSize = sizeof(DrawUniformsGPU);

	wgpu::BindGroupLayoutDescriptor bgld = {};
	bgld.entryCount = 11;
	bgld.entries = bgle;
	m_rsxBGL = m_device.CreateBindGroupLayout(&bgld);

	wgpu::PipelineLayoutDescriptor pld = {};
	pld.bindGroupLayoutCount = 1;
	pld.bindGroupLayouts = &m_rsxBGL;
	m_rsxPipelineLayout = m_device.CreatePipelineLayout(&pld);

	wgpu::SamplerDescriptor sd = {};
	sd.magFilter = wgpu::FilterMode::Linear;
	sd.minFilter = wgpu::FilterMode::Linear;
	sd.addressModeU = wgpu::AddressMode::Repeat;
	sd.addressModeV = wgpu::AddressMode::Repeat;
	m_rsxSampler = m_device.CreateSampler(&sd);

	// 1x1 white fallback texture
	wgpu::TextureDescriptor wtd = {};
	wtd.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
	wtd.dimension = wgpu::TextureDimension::e2D;
	wtd.size = {1, 1, 1};
	wtd.format = wgpu::TextureFormat::RGBA8Unorm;
	wtd.mipLevelCount = 1;
	wtd.sampleCount = 1;
	m_whiteTex = m_device.CreateTexture(&wtd);
	const uint32_t whitePx = 0xFFFFFFFFu;
	wgpu::TexelCopyTextureInfo dst = {}; dst.texture = m_whiteTex; dst.aspect = wgpu::TextureAspect::All;
	wgpu::TexelCopyBufferLayout lay = {}; lay.bytesPerRow = 4; lay.rowsPerImage = 1;
	wgpu::Extent3D ext = {1, 1, 1};
	m_queue.WriteTexture(&dst, &whitePx, 4, &lay, &ext);
	m_whiteView = m_whiteTex.CreateView();

	// Neutral black YUV fallback for the known three-plane startup shader. Keep
	// the general invalid-texture fallback white for shaders that expect identity.
	m_videoYTex = m_device.CreateTexture(&wtd);
	m_videoChromaTex = m_device.CreateTexture(&wtd);
	const uint8_t blackY[4] = {0, 0, 0, 255};
	const uint8_t neutralChroma[4] = {128, 128, 128, 255};
	dst.texture = m_videoYTex;
	m_queue.WriteTexture(&dst, blackY, sizeof(blackY), &lay, &ext);
	dst.texture = m_videoChromaTex;
	m_queue.WriteTexture(&dst, neutralChroma, sizeof(neutralChroma), &lay, &ext);
	m_videoYView = m_videoYTex.CreateView();
	m_videoChromaView = m_videoChromaTex.CreateView();

	// 16-byte dummy FP storage buffer for untextured/fallback draws
	const uint32_t zero4[4] = {0, 0, 0, 0};
	wgpu::BufferDescriptor dbd = {};
	dbd.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
	dbd.size = sizeof(zero4);
	m_dummyFpBuf = m_device.CreateBuffer(&dbd);
	m_queue.WriteBuffer(m_dummyFpBuf, 0, zero4, sizeof(zero4));

	printf("[GSH_WebGPUJs] RSX WGSL FP-interpreter pipeline resources initialized (mod=%d bgl=%d)\n",
	       m_rsxShaderMod ? 1 : 0, m_rsxBGL ? 1 : 0);
}

wgpu::RenderPipeline CGSH_WebGPUJs::GetOrCreateRsxPipeline(const WgpuDrawCmd& cmd)
{
	const uint64_t key = make_pipeline_key(cmd);
	auto it = m_rsxPipelines.find(key);
	if (it != m_rsxPipelines.end()) return it->second;
	if (!m_rsxShaderMod || !m_rsxPipelineLayout) return nullptr;

	wgpu::VertexAttribute attrs[12] = {};
	for (uint32_t i = 0; i < 12; ++i)
	{
		attrs[i].format = wgpu::VertexFormat::Float32x4;
		attrs[i].offset = i * 16u;
		attrs[i].shaderLocation = i;
	}
	wgpu::VertexBufferLayout vbl = {};
	vbl.arrayStride = sizeof(WgpuVertex);
	vbl.attributeCount = 12;
	vbl.attributes = attrs;

	wgpu::BlendState blend = {};
	const bool useBlend = cmd.blend_enabled && !(cmd.blend_sf_rgb == 1u && cmd.blend_df_rgb == 0u && cmd.blend_sf_a == 1u && cmd.blend_df_a == 0u);
	if (useBlend)
	{
		blend.color.srcFactor = decode_wgpu_blend_factor(encode_rsx_blend_factor(cmd.blend_sf_rgb));
		blend.color.dstFactor = decode_wgpu_blend_factor(encode_rsx_blend_factor(cmd.blend_df_rgb));
		blend.color.operation = wgpu::BlendOperation::Add;
		blend.alpha.srcFactor = decode_wgpu_blend_factor(encode_rsx_blend_factor(cmd.blend_sf_a));
		blend.alpha.dstFactor = decode_wgpu_blend_factor(encode_rsx_blend_factor(cmd.blend_df_a));
		blend.alpha.operation = wgpu::BlendOperation::Add;
	}

	wgpu::ColorTargetState cts = {};
	cts.format = wgpu::TextureFormat::BGRA8Unorm;
	wgpu::ColorWriteMask cwm = wgpu::ColorWriteMask::None;
	if (cmd.color_write_mask & 1u) cwm |= wgpu::ColorWriteMask::Red;
	if (cmd.color_write_mask & 2u) cwm |= wgpu::ColorWriteMask::Green;
	if (cmd.color_write_mask & 4u) cwm |= wgpu::ColorWriteMask::Blue;
	if (cmd.color_write_mask & 8u) cwm |= wgpu::ColorWriteMask::Alpha;
	cts.writeMask = cwm;
	if (useBlend) cts.blend = &blend;

	wgpu::FragmentState fs = {};
	fs.module = m_rsxShaderMod;
	fs.entryPoint = "fs_main";
	fs.targetCount = 1;
	fs.targets = &cts;

	wgpu::DepthStencilState ds = {};
	ds.format = wgpu::TextureFormat::Depth24Plus;
	ds.depthWriteEnabled = cmd.depth_write ? wgpu::OptionalBool::True : wgpu::OptionalBool::False;
	ds.depthCompare = cmd.depth_test ? to_wgpu_compare(cmd.depth_func) : wgpu::CompareFunction::Always;

	wgpu::RenderPipelineDescriptor rpd = {};
	rpd.layout = m_rsxPipelineLayout;
	rpd.vertex.module = m_rsxShaderMod;
	rpd.vertex.entryPoint = "vs_main";
	rpd.vertex.bufferCount = 1;
	rpd.vertex.buffers = &vbl;
	rpd.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
	rpd.primitive.frontFace = wgpu::FrontFace::CCW;
	if (cmd.cull_mode == WgpuCullMode::Back)       rpd.primitive.cullMode = wgpu::CullMode::Back;
	else if (cmd.cull_mode == WgpuCullMode::Front) rpd.primitive.cullMode = wgpu::CullMode::Front;
	else                                           rpd.primitive.cullMode = wgpu::CullMode::None;
	rpd.depthStencil = &ds;
	rpd.multisample.count = 1;
	rpd.multisample.mask = 0xFFFFFFFFu;
	rpd.fragment = &fs;

	wgpu::RenderPipeline pipe = m_device.CreateRenderPipeline(&rpd);
	m_rsxPipelines.emplace(key, pipe);
	return pipe;
}

CGSH_WebGPUJs::SurfaceTarget* CGSH_WebGPUJs::GetOrCreateSurface(uint32_t addr, uint32_t w, uint32_t h)
{
	w = std::clamp(w ? w : static_cast<uint32_t>(m_windowWidth), 1u, 4096u);
	h = std::clamp(h ? h : static_cast<uint32_t>(m_windowHeight), 1u, 4096u);

	auto it = m_surfaces.find(addr);
	if (it != m_surfaces.end() && it->second.width == w && it->second.height == h && it->second.colorTex)
	{
		return &it->second;
	}

	if (m_surfaces.size() > 64)
	{
		m_surfaces.clear();
		m_bindGroupCache.clear();
		m_presentSurface = 0;
		m_lastDrawnSurface = 0;
	}

	SurfaceTarget st{};
	st.width = w;
	st.height = h;

	wgpu::TextureDescriptor ctd = {};
	ctd.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
	ctd.dimension = wgpu::TextureDimension::e2D;
	ctd.size = {w, h, 1};
	ctd.format = wgpu::TextureFormat::BGRA8Unorm;
	ctd.mipLevelCount = 1;
	ctd.sampleCount = 1;
	st.colorTex = m_device.CreateTexture(&ctd);
	st.colorView = st.colorTex.CreateView();

	wgpu::TextureDescriptor dtd = {};
	dtd.usage = wgpu::TextureUsage::RenderAttachment;
	dtd.dimension = wgpu::TextureDimension::e2D;
	dtd.size = {w, h, 1};
	dtd.format = wgpu::TextureFormat::Depth24Plus;
	dtd.mipLevelCount = 1;
	dtd.sampleCount = 1;
	st.depthTex = m_device.CreateTexture(&dtd);
	st.depthView = st.depthTex.CreateView();

	auto [ins_it, _] = m_surfaces.insert_or_assign(addr, std::move(st));
	m_bindGroupCache.clear();
	return &ins_it->second;
}

CGSH_WebGPUJs::DepthTarget* CGSH_WebGPUJs::GetOrCreateDepthSurface(uint32_t addr, uint32_t w, uint32_t h)
{
	w = std::clamp(w ? w : static_cast<uint32_t>(m_windowWidth), 1u, 4096u);
	h = std::clamp(h ? h : static_cast<uint32_t>(m_windowHeight), 1u, 4096u);

	auto it = m_depthSurfaces.find(addr);
	if (it != m_depthSurfaces.end() && it->second.width == w && it->second.height == h && it->second.depthTex)
	{
		return &it->second;
	}

	if (m_depthSurfaces.size() > 64)
	{
		m_depthSurfaces.clear();
	}

	DepthTarget dt{};
	dt.width = w;
	dt.height = h;
	dt.initialized = false;

	wgpu::TextureDescriptor dtd = {};
	dtd.usage = wgpu::TextureUsage::RenderAttachment;
	dtd.dimension = wgpu::TextureDimension::e2D;
	dtd.size = {w, h, 1};
	dtd.format = wgpu::TextureFormat::Depth24Plus;
	dtd.mipLevelCount = 1;
	dtd.sampleCount = 1;
	dt.depthTex = m_device.CreateTexture(&dtd);
	dt.depthView = dt.depthTex.CreateView();

	auto [ins_it, _] = m_depthSurfaces.insert_or_assign(addr, std::move(dt));
	return &ins_it->second;
}
#endif

bool CGSH_WebGPUJs::Render()
{
#ifdef HAS_WEBGPU
	wasm_perf::scoped_timer perf_timer(wasm_perf::webgpu_render_ns, wasm_perf::webgpu_render_calls);
	if (!m_surface || !m_device || !m_queue) return false;

	{
		const uint64_t flipNow = g_webgpu_flip_count.load(std::memory_order_acquire);
		const bool firstFrame  = (m_framesRendered == 0);
		const bool flipped     = (flipNow != m_lastDrawnFlip);
		const bool keepAlive   = m_hasGpuFrame ? ((m_framesRendered % 2) == 0) : ((m_framesRendered % 30) == 0);
		if (!firstFrame && !flipped && !keepAlive)
		{
			m_framesRendered++;
			return true;
		}
		m_lastDrawnFlip = flipNow;
	}

	wgpu::SurfaceTexture surfaceTex = {};
	m_surface.GetCurrentTexture(&surfaceTex);
	if (!surfaceTex.texture) return false;

	const uint64_t flip     = g_webgpu_flip_count.load(std::memory_order_acquire);
	const uint32_t fb_addr  = g_webgpu_fb_addr.load(std::memory_order_acquire);
	const uint32_t fb_w     = g_webgpu_fb_width.load(std::memory_order_relaxed);
	const uint32_t fb_h     = g_webgpu_fb_height.load(std::memory_order_relaxed);
	const uint32_t fb_pitch = g_webgpu_fb_pitch.load(std::memory_order_relaxed);

	static int s_pendingW = 0, s_pendingH = 0, s_pendingCount = 0;
	if (fb_w > 0 && fb_h > 0 && (static_cast<int>(fb_w) != m_windowWidth || static_cast<int>(fb_h) != m_windowHeight))
	{
		if (static_cast<int>(fb_w) == s_pendingW && static_cast<int>(fb_h) == s_pendingH) s_pendingCount++;
		else { s_pendingW = static_cast<int>(fb_w); s_pendingH = static_cast<int>(fb_h); s_pendingCount = 1; }
		if (s_pendingCount >= 10)
		{
			printf("[GSH_WebGPUJs] resolution change %dx%d -> %ux%u (reconfigure)\n", m_windowWidth, m_windowHeight, fb_w, fb_h);
			m_windowWidth = fb_w;
			m_windowHeight = fb_h;
			ConfigureSurface();
			m_surface.GetCurrentTexture(&surfaceTex);
			if (!surfaceTex.texture) return false;
			s_pendingCount = 0;
		}
	}
	else { s_pendingCount = 0; }

	const uint32_t surfW = static_cast<uint32_t>(m_windowWidth);
	const uint32_t surfH = static_cast<uint32_t>(m_windowHeight);
	const bool haveFrame = fb_addr && fb_w == surfW && fb_h == surfH && fb_pitch >= fb_w * 4;

	wgpu::CommandEncoderDescriptor encDesc = {};
	wgpu::CommandEncoder encoder = m_device.CreateCommandEncoder(&encDesc);
	if (!encoder) return false;

	InitRsxPipelineResources();

	// Consume and replay recorded RSX commands into per-address RTT surface cache.
	if (GetWebGPUCmdStream().Consume(m_activeFrame, m_lastConsumedFlip))
	{
		m_lastConsumedFlip = m_activeFrame.flip_id;

		// Upload newly decoded textures into GPU texture cache.
		if (m_texCache.size() > 1024)
		{
			m_texCache.clear();
			m_bindGroupCache.clear();
		}
		for (const auto& tdata : m_activeFrame.textures)
		{
			if (!tdata.width || !tdata.height || tdata.rgba.empty()) continue;
			wgpu::TextureDescriptor td = {};
			td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
			td.dimension = wgpu::TextureDimension::e2D;
			td.size = {tdata.width, tdata.height, 1};
			td.format = wgpu::TextureFormat::RGBA8Unorm;
			td.mipLevelCount = 1;
			td.sampleCount = 1;
			wgpu::Texture tex = m_device.CreateTexture(&td);
			wgpu::TexelCopyTextureInfo dst = {}; dst.texture = tex; dst.aspect = wgpu::TextureAspect::All;
			wgpu::TexelCopyBufferLayout lay = {}; lay.bytesPerRow = tdata.width * 4; lay.rowsPerImage = tdata.height;
			wgpu::Extent3D ext = {tdata.width, tdata.height, 1};
			m_queue.WriteTexture(&dst, tdata.rgba.data(), tdata.rgba.size(), &lay, &ext);
			TexGpuEntry entry{};
			entry.tex = tex;
			entry.view = tex.CreateView();
			m_texCache[tdata.key] = std::move(entry);
		}

		// Upload newly captured RSX Fragment Program bytecode into GPU storage buffer cache.
		if (m_fpCache.size() > 256)
		{
			m_fpCache.clear();
			m_bindGroupCache.clear();
		}
		for (const auto& fpd : m_activeFrame.frag_programs)
		{
			if (fpd.hash == 0 || fpd.words.empty()) continue;
			const size_t nbytes = std::max<size_t>(fpd.words.size() * sizeof(uint32_t), 16u);
			wgpu::BufferDescriptor bd = {};
			bd.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
			bd.size = (nbytes + 15u) & ~size_t(15u);
			wgpu::Buffer buf = m_device.CreateBuffer(&bd);
			m_queue.WriteBuffer(buf, 0, fpd.words.data(), fpd.words.size() * sizeof(uint32_t));
			FpGpuEntry entry{};
			entry.buf = buf;
			entry.inst_count = static_cast<uint32_t>(fpd.words.size() / 4u);
			m_fpCache[fpd.hash] = std::move(entry);
		}

		if (!m_activeFrame.draws.empty())
		{
			// Upload frame vertex buffer if there are vertices.
			if (!m_activeFrame.vertices.empty())
			{
				const size_t vbytes = m_activeFrame.vertices.size() * sizeof(WgpuVertex);
				if (!m_rsxVbuf || m_rsxVbufCap < vbytes)
				{
					m_rsxVbufCap = std::max(vbytes, size_t(512 * 1024));
					wgpu::BufferDescriptor bd = {};
					bd.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst;
					bd.size = m_rsxVbufCap;
					m_rsxVbuf = m_device.CreateBuffer(&bd);
				}
				m_queue.WriteBuffer(m_rsxVbuf, 0, m_activeFrame.vertices.data(), vbytes);
			}
			// Upload frame index buffer if there are indices.
			if (!m_activeFrame.indices.empty())
			{
				const size_t ibytes = m_activeFrame.indices.size() * sizeof(uint32_t);
				if (!m_rsxIbuf || m_rsxIbufCap < ibytes)
				{
					m_rsxIbufCap = std::max(ibytes, size_t(128 * 1024));
					wgpu::BufferDescriptor ibd = {};
					ibd.usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst;
					ibd.size = m_rsxIbufCap;
					m_rsxIbuf = m_device.CreateBuffer(&ibd);
				}
				m_queue.WriteBuffer(m_rsxIbuf, 0, m_activeFrame.indices.data(), ibytes);
			}

			// Count non-clear draws and build dynamic uniform buffer.
			uint32_t drawCount = 0;
			for (const auto& cmd : m_activeFrame.draws)
			{
				if (!cmd.is_clear && (cmd.vertex_count > 0 || cmd.index_count > 0)) drawCount++;
			}

			std::vector<uint8_t> uniStaging;
			if (drawCount > 0)
			{
				const size_t uniBytes = static_cast<size_t>(drawCount) * kDrawUniStride;
				uniStaging.assign(uniBytes, 0);
				uint32_t dIdx = 0;
				for (const auto& cmd : m_activeFrame.draws)
				{
					if (cmd.is_clear || (cmd.vertex_count == 0 && cmd.index_count == 0)) continue;
					DrawUniformsGPU u{};
					auto fpIt = (cmd.fp_hash != 0) ? m_fpCache.find(cmd.fp_hash) : m_fpCache.end();
					const bool hasFp = (fpIt != m_fpCache.end() && fpIt->second.inst_count > 0);
					// RSX CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS = 0x40; if unset, output is FP16 (R16[0]).
					const bool fp16Out = hasFp && ((cmd.fp_shader_control & 0x40u) == 0u);
					u.flags = (hasFp ? 1u : 0u) |
					          (fp16Out ? 2u : 0u) |
					          ((cmd.tex_enabled_mask & 0xFu) << 4u) |
					          (cmd.alpha_test ? 256u : 0u) |
					          ((static_cast<uint32_t>(cmd.alpha_func) & 7u) << 9u);
					for (uint32_t unit = 0; unit < kWgpuMaxFragTextures; ++unit)
					{
						std::memcpy(u.texcoord_scale_bias[unit], cmd.fp_texcoord_scale_bias[unit], sizeof(u.texcoord_scale_bias[unit]));
						std::memcpy(u.texcoord_clamp[unit], cmd.fp_texcoord_clamp[unit], sizeof(u.texcoord_clamp[unit]));
						if ((cmd.fp_texcoord_control[unit] & (1u << 17u)) != 0u)
							u.flags |= 1u << (16u + unit);
					}
					u.fp_inst_count = hasFp ? fpIt->second.inst_count : 0u;
					u.alpha_ref = cmd.alpha_ref;
					std::memcpy(uniStaging.data() + static_cast<size_t>(dIdx) * kDrawUniStride, &u, sizeof(u));
					++dIdx;
				}
				if (!m_drawUniBuf || m_drawUniCap < uniBytes)
				{
					m_drawUniCap = std::max(uniBytes, size_t(64 * 1024));
					wgpu::BufferDescriptor ubd = {};
					ubd.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
					ubd.size = m_drawUniCap;
					m_drawUniBuf = m_device.CreateBuffer(&ubd);
					m_bindGroupCache.clear();
				}
				m_queue.WriteBuffer(m_drawUniBuf, 0, uniStaging.data(), uniBytes);
			}

			// Replay commands in chronological order, batching consecutive draws on the same color+depth surface pair.
			wgpu::RenderPassEncoder pass = nullptr;
			uint32_t activeSurfAddr = 0xFFFFFFFFu;
			uint32_t activeDepthAddr = 0xFFFFFFFFu;
			uint32_t activeSurfW = 0;
			uint32_t activeSurfH = 0;
			uint32_t dIdx = 0;
			bool anyDraw = false;
			bool anyContentDraw = false;

			auto end_pass = [&]() {
				if (pass)
				{
					pass.End();
					pass = nullptr;
					activeSurfAddr = 0xFFFFFFFFu;
					activeDepthAddr = 0xFFFFFFFFu;
				}
			};

			auto begin_pass = [&](uint32_t saddr, uint32_t daddr, uint32_t sw, uint32_t sh,
			                      bool clearCol, const float clearRgba[4],
			                      bool clearDepth, float clearDepthVal) -> bool {
				end_pass();
				SurfaceTarget* st = GetOrCreateSurface(saddr, sw, sh);
				if (!st || !st->colorView) return false;
				const uint32_t effDepthAddr = daddr ? daddr : saddr;
				DepthTarget* dt = GetOrCreateDepthSurface(effDepthAddr, st->width, st->height);
				if (!dt || !dt->depthView) return false;

				wgpu::RenderPassColorAttachment ca = {};
				ca.view = st->colorView;
				ca.loadOp = clearCol ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;
				ca.storeOp = wgpu::StoreOp::Store;
				ca.clearValue = {clearRgba[0], clearRgba[1], clearRgba[2], clearRgba[3]};
				ca.depthSlice = wgpu::kDepthSliceUndefined;

				const bool doClearDepth = clearDepth || !dt->initialized;
				wgpu::RenderPassDepthStencilAttachment da = {};
				da.view = dt->depthView;
				da.depthLoadOp = doClearDepth ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;
				da.depthStoreOp = wgpu::StoreOp::Store;
				da.depthClearValue = clearDepth ? clearDepthVal : 1.0f;
				dt->initialized = true;

				wgpu::RenderPassDescriptor rpd = {};
				rpd.colorAttachmentCount = 1;
				rpd.colorAttachments = &ca;
				rpd.depthStencilAttachment = &da;

				pass = encoder.BeginRenderPass(&rpd);
				if (!pass) return false;
				if (m_rsxVbuf) pass.SetVertexBuffer(0, m_rsxVbuf);
				if (m_rsxIbuf) pass.SetIndexBuffer(m_rsxIbuf, wgpu::IndexFormat::Uint32);
				activeSurfAddr = saddr;
				activeDepthAddr = effDepthAddr;
				activeSurfW = st->width;
				activeSurfH = st->height;
				return true;
			};

			for (const auto& cmd : m_activeFrame.draws)
			{
				const uint32_t cw = cmd.surf_w ? cmd.surf_w : (m_activeFrame.surf_w ? m_activeFrame.surf_w : surfW);
				const uint32_t ch = cmd.surf_h ? cmd.surf_h : (m_activeFrame.surf_h ? m_activeFrame.surf_h : surfH);
				const uint32_t effDepthAddr = cmd.depth_addr ? cmd.depth_addr : cmd.surface_addr;

				if (cmd.is_clear)
				{
					begin_pass(cmd.surface_addr, effDepthAddr, cw, ch,
					           cmd.clear_color, cmd.clear_rgba,
					           cmd.clear_depth, cmd.clear_depth_val);
					if (m_lastDrawnSurface == 0) m_lastDrawnSurface = cmd.surface_addr;
					continue;
				}

				if ((cmd.vertex_count == 0 && cmd.index_count == 0) || !m_rsxVbuf) continue;
				if (cmd.index_count > 0 && !m_rsxIbuf) continue;
				const uint32_t dynOffset = dIdx * kDrawUniStride;
				++dIdx;
				constexpr uint64_t yuv_startup_opcode_sequence = 0x0f860450575c1057ull;
				const bool neutral_video_fallback = cmd.fp_inst_count == 11 &&
					cmd.fp_tex_sample_mask == 0x7u && cmd.fp_opcode_sequence == yuv_startup_opcode_sequence &&
					(cmd.tex_enabled_mask & 0x7u) == 0x7u &&
					cmd.tex_key[0] == 0 && cmd.tex_key[1] == 0 && cmd.tex_key[2] == 0 &&
					cmd.tex_rsx_addr[0] == 0 && cmd.tex_rsx_addr[1] == 0 && cmd.tex_rsx_addr[2] == 0;

				if (!pass || activeSurfAddr != cmd.surface_addr || activeDepthAddr != effDepthAddr || activeSurfW != cw || activeSurfH != ch)
				{
					const float zeroRgba[4] = {0.f, 0.f, 0.f, 1.f};
					if (!begin_pass(cmd.surface_addr, effDepthAddr, cw, ch, false, zeroRgba, false, 1.0f)) continue;
				}

				wgpu::RenderPipeline pipe = GetOrCreateRsxPipeline(cmd);
				if (!pipe) continue;

				// Build BindGroup for this draw: sampler + 8 textures (RTT-aware!) + FP buffer + dynamic uniform.
				wgpu::BindGroupEntry bge[11] = {};
				bge[0].binding = 0;
				bge[0].sampler = m_rsxSampler;
				for (uint32_t u = 0; u < kWgpuMaxFragTextures; ++u)
				{
					wgpu::TextureView tv = m_whiteView;
					bool foundView = neutral_video_fallback && u < 3;
					if (foundView)
					{
						tv = u == 0 ? m_videoYView : m_videoChromaView;
					}
					const uint32_t taddr = cmd.tex_rsx_addr[u];
					// Prefer live RTT surface if this unit points to another RSX surface (avoiding self-sampling).
					if (taddr != 0 && taddr != cmd.surface_addr)
					{
						auto sit = m_surfaces.find(taddr);
						if (sit != m_surfaces.end() && sit->second.colorView)
						{
							tv = sit->second.colorView;
							foundView = true;
						}
					}
					if (!foundView && cmd.tex_key[u] != 0)
					{
						auto tit = m_texCache.find(cmd.tex_key[u]);
						if (tit != m_texCache.end() && tit->second.view)
						{
							tv = tit->second.view;
						}
					}
					bge[1 + u].binding = 1 + u;
					bge[1 + u].textureView = tv;
				}
				wgpu::Buffer fpBuf = m_dummyFpBuf;
				if (cmd.fp_hash != 0)
				{
					auto fit = m_fpCache.find(cmd.fp_hash);
					if (fit != m_fpCache.end() && fit->second.buf) fpBuf = fit->second.buf;
				}
				bge[9].binding = 9;
				bge[9].buffer = fpBuf;
				bge[9].size = wgpu::kWholeSize;

				bge[10].binding = 10;
				bge[10].buffer = m_drawUniBuf;
				bge[10].offset = 0;
				bge[10].size = sizeof(DrawUniformsGPU);

				// Cache BindGroup by underlying GPU view/buffer handles to avoid per-draw allocations.
				uint64_t bgKey = 14695981039346656037ull;
				auto mix_ptr = [&](uintptr_t p) {
					bgKey ^= static_cast<uint64_t>(p);
					bgKey *= 1099511628211ull;
				};
				for (uint32_t u = 0; u < kWgpuMaxFragTextures; ++u)
				{
					mix_ptr(reinterpret_cast<uintptr_t>(bge[1 + u].textureView.Get()));
				}
				mix_ptr(reinterpret_cast<uintptr_t>(fpBuf.Get()));
				mix_ptr(reinterpret_cast<uintptr_t>(m_drawUniBuf.Get()));

				wgpu::BindGroup bg;
				auto bgit = m_bindGroupCache.find(bgKey);
				if (bgit != m_bindGroupCache.end())
				{
					bg = bgit->second;
				}
				else
				{
					wgpu::BindGroupDescriptor bgd = {};
					bgd.layout = m_rsxBGL;
					bgd.entryCount = 11;
					bgd.entries = bge;
					bg = m_device.CreateBindGroup(&bgd);
					if (!bg) continue;
					if (m_bindGroupCache.size() > 512) m_bindGroupCache.clear();
					m_bindGroupCache.emplace(bgKey, bg);
				}

				pass.SetPipeline(pipe);
				if (cmd.vp_w > 0 && cmd.vp_h > 0 &&
				    cmd.vp_x + cmd.vp_w <= activeSurfW &&
				    cmd.vp_y + cmd.vp_h <= activeSurfH)
				{
					pass.SetViewport(static_cast<float>(cmd.vp_x), static_cast<float>(cmd.vp_y),
					                 static_cast<float>(cmd.vp_w), static_cast<float>(cmd.vp_h), 0.0f, 1.0f);
				}
				else
				{
					pass.SetViewport(0.f, 0.f, static_cast<float>(activeSurfW), static_cast<float>(activeSurfH), 0.0f, 1.0f);
				}
				pass.SetBindGroup(0, bg, 1, &dynOffset);
				if (cmd.index_count > 0)
				{
					pass.DrawIndexed(cmd.index_count, 1, cmd.first_index, 0, 0);
				}
				else
				{
					pass.Draw(cmd.vertex_count, 1, cmd.first_vertex, 0);
				}

				m_lastDrawnSurface = cmd.surface_addr;
				anyDraw = true;
				anyContentDraw = anyContentDraw || !neutral_video_fallback;
			}

			end_pass();

			if (anyDraw)
			{
				m_hasGpuFrame = true;
			}
			if (anyContentDraw)
			{
				g_webgpu_content_frames.fetch_add(1, std::memory_order_relaxed);
			}
			// Select presentation surface: exact flip buffer if rendered, else last drawn surface.
			if (m_activeFrame.flip_surface_addr != 0 && m_surfaces.count(m_activeFrame.flip_surface_addr))
			{
				m_presentSurface = m_activeFrame.flip_surface_addr;
			}
			else if (m_surfaces.count(m_lastDrawnSurface))
			{
				m_presentSurface = m_lastDrawnSurface;
			}

			// Compact frame telemetry for diagnosing rendering pipeline.
			uint32_t clrCnt = 0, fpOk = 0, fp16Cnt = 0, texOk = 0, rttBindCnt = 0;
			const WgpuDrawCmd* presentCmd = nullptr;
			uint32_t uniqueSurfs[4]{};
			uint32_t uniqueSurfDraws[4]{};
			uint32_t nUnique = 0;
			for (const auto& c : m_activeFrame.draws)
			{
				uint32_t slot = nUnique;
				for (uint32_t k = 0; k < nUnique; ++k) { if (uniqueSurfs[k] == c.surface_addr) { slot = k; break; } }
				if (slot == nUnique && nUnique < 4) { uniqueSurfs[nUnique] = c.surface_addr; uniqueSurfDraws[nUnique] = 0; nUnique++; }
				if (c.is_clear) { clrCnt++; continue; }
				if (slot < 4) uniqueSurfDraws[slot]++;
				if (c.vertex_count >= 3 && c.surface_addr == m_presentSurface) presentCmd = &c;
				if (c.fp_hash != 0 && m_fpCache.count(c.fp_hash)) { fpOk++; if ((c.fp_shader_control & 0x40u) == 0u) fp16Cnt++; }
				for (uint32_t u = 0; u < kWgpuMaxFragTextures; ++u)
				{
					if (c.tex_rsx_addr[u] != 0 && c.tex_rsx_addr[u] != c.surface_addr && m_surfaces.count(c.tex_rsx_addr[u])) rttBindCnt++;
					if (c.tex_key[u] != 0 && m_texCache.count(c.tex_key[u])) texOk++;
				}
			}
			char vbuf[192] = "g=-";
			if (presentCmd && presentCmd->first_vertex + 2 < m_activeFrame.vertices.size())
			{
				const auto& v0 = m_activeFrame.vertices[presentCmd->first_vertex];
				const auto& v2 = m_activeFrame.vertices[presentCmd->first_vertex + 2];
				const float iw = (std::fabs(v0.pos[3]) > 1e-6f) ? (1.0f / v0.pos[3]) : 1.0f;
				const float iw2 = (std::fabs(v2.pos[3]) > 1e-6f) ? (1.0f / v2.pos[3]) : 1.0f;
				std::snprintf(vbuf, sizeof(vbuf),
					"g=%u/%u vp=%u,%u,%u,%u s=%x(%ux%u) p0=(%.1f,%.1f,%.1f) p2=(%.1f,%.1f,%.1f)",
					presentCmd->vertex_count, presentCmd->first_vertex,
					presentCmd->vp_x, presentCmd->vp_y, presentCmd->vp_w, presentCmd->vp_h,
					presentCmd->surface_addr, presentCmd->surf_w, presentCmd->surf_h,
					v0.pos[0] * iw, v0.pos[1] * iw, v0.pos[2] * iw,
					v2.pos[0] * iw2, v2.pos[1] * iw2, v2.pos[2] * iw2);
			}
			// Hold three complete texture-register snapshots plus shader metadata.
			char pbuf[512] = "p=-";
			if (presentCmd)
			{
				std::snprintf(pbuf, sizeof(pbuf), "p=%u/%u/%u c=%u b=%u a=%u tm=%x sk=%x(u%u %ux%u@%x f%x raw=%x/%x/%x/%x) t0=%x/%x/%x/%x@%u/%u/%u/%u t1=%x/%x/%x/%x@%u/%u/%u/%u t2=%x/%x/%x/%x@%u/%u/%u/%u fp=%llx fc=%x fn=%u ft=%x fo=%x fq=%llx",
					presentCmd->depth_test ? 1u : 0u, presentCmd->depth_write ? 1u : 0u,
					presentCmd->depth_func, static_cast<unsigned>(presentCmd->cull_mode),
					static_cast<unsigned>(presentCmd->blend_mode), presentCmd->alpha_test ? 1u : 0u,
					presentCmd->tex_all_enabled_mask, presentCmd->tex_skip_fmt,
					presentCmd->tex_skip_unit, presentCmd->tex_skip_width, presentCmd->tex_skip_height,
					presentCmd->tex_skip_offset, presentCmd->tex_skip_format,
					presentCmd->tex_skip_raw_control0, presentCmd->tex_skip_raw_format,
					presentCmd->tex_skip_raw_rect, presentCmd->tex_skip_raw_offset,
					presentCmd->tex_debug_raw[0][0], presentCmd->tex_debug_raw[0][1], presentCmd->tex_debug_raw[0][2], presentCmd->tex_debug_raw[0][3],
					presentCmd->tex_debug_write_seq[0][0], presentCmd->tex_debug_write_seq[0][1], presentCmd->tex_debug_write_seq[0][2], presentCmd->tex_debug_write_seq[0][3],
					presentCmd->tex_debug_raw[1][0], presentCmd->tex_debug_raw[1][1], presentCmd->tex_debug_raw[1][2], presentCmd->tex_debug_raw[1][3],
					presentCmd->tex_debug_write_seq[1][0], presentCmd->tex_debug_write_seq[1][1], presentCmd->tex_debug_write_seq[1][2], presentCmd->tex_debug_write_seq[1][3],
					presentCmd->tex_debug_raw[2][0], presentCmd->tex_debug_raw[2][1], presentCmd->tex_debug_raw[2][2], presentCmd->tex_debug_raw[2][3],
					presentCmd->tex_debug_write_seq[2][0], presentCmd->tex_debug_write_seq[2][1], presentCmd->tex_debug_write_seq[2][2], presentCmd->tex_debug_write_seq[2][3],
					static_cast<unsigned long long>(presentCmd->fp_hash & 0xFFFFull),
					presentCmd->fp_shader_control, presentCmd->fp_inst_count,
					presentCmd->fp_tex_sample_mask, presentCmd->fp_output_mask,
					static_cast<unsigned long long>(presentCmd->fp_opcode_sequence));
			}
			std::snprintf(g_webgpu_frame_diag, sizeof(g_webgpu_frame_diag),
				"WGP[pres=%x flip=%x last=%x ns=%zu dr=%u cl=%u v=%zu fp=%u/%u(h=%u) tx=%u rtt=%u s0=%x:%u s1=%x:%u s2=%x:%u %s %s]",
				m_presentSurface, m_activeFrame.flip_surface_addr, m_lastDrawnSurface, m_surfaces.size(),
				drawCount, clrCnt, m_activeFrame.vertices.size(), fpOk, drawCount, fp16Cnt, texOk, rttBindCnt,
				uniqueSurfs[0], uniqueSurfDraws[0], uniqueSurfs[1], uniqueSurfDraws[1], uniqueSurfs[2], uniqueSurfDraws[2],
				vbuf, pbuf);
		}
	}

	// Present the active RTT surface to the swapchain via fullscreen blit pipeline.
	bool blitted = false;
	wgpu::TextureView presentView = nullptr;
	if (m_hasGpuFrame)
	{
		auto pit = m_surfaces.find(m_presentSurface);
		if (pit != m_surfaces.end() && pit->second.colorView)
		{
			presentView = pit->second.colorView;
		}
		else if (!m_surfaces.empty())
		{
			presentView = m_surfaces.begin()->second.colorView;
		}
	}

	if (presentView)
	{
		if (!m_blitPipeline)
		{
			static const char* kBlitWGSL = R"WGSL(
@group(0) @binding(0) var samp : sampler;
@group(0) @binding(1) var tex  : texture_2d<f32>;
struct VSOut { @builtin(position) pos : vec4<f32>, @location(0) uv : vec2<f32>, };
@vertex fn vs_main(@builtin(vertex_index) vid : u32) -> VSOut {
  var c = array<vec2<f32>,3>(vec2<f32>(-1.0,-1.0), vec2<f32>(3.0,-1.0), vec2<f32>(-1.0,3.0));
  let xy = c[vid]; var o : VSOut; o.pos = vec4<f32>(xy,0.0,1.0);
  o.uv = vec2<f32>((xy.x+1.0)*0.5, (1.0-xy.y)*0.5); return o;
}
@fragment fn fs_main(v : VSOut) -> @location(0) vec4<f32> {
  return textureSample(tex, samp, v.uv);
}
			)WGSL";
			wgpu::ShaderSourceWGSL wgsl = {}; wgsl.code = kBlitWGSL;
			wgpu::ShaderModuleDescriptor smDesc = {}; smDesc.nextInChain = &wgsl;
			wgpu::ShaderModule mod = m_device.CreateShaderModule(&smDesc);
			wgpu::BindGroupLayoutEntry bgle[2] = {};
			bgle[0].binding = 0; bgle[0].visibility = wgpu::ShaderStage::Fragment; bgle[0].sampler.type = wgpu::SamplerBindingType::Filtering;
			bgle[1].binding = 1; bgle[1].visibility = wgpu::ShaderStage::Fragment;
			bgle[1].texture.sampleType = wgpu::TextureSampleType::Float; bgle[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
			wgpu::BindGroupLayoutDescriptor bgld = {}; bgld.entryCount = 2; bgld.entries = bgle;
			m_blitBGL = m_device.CreateBindGroupLayout(&bgld);
			wgpu::PipelineLayoutDescriptor pld = {}; pld.bindGroupLayoutCount = 1; pld.bindGroupLayouts = &m_blitBGL;
			wgpu::PipelineLayout pl = m_device.CreatePipelineLayout(&pld);
			wgpu::ColorTargetState cts = {}; cts.format = wgpu::TextureFormat::BGRA8Unorm; cts.writeMask = wgpu::ColorWriteMask::All;
			wgpu::FragmentState fs = {}; fs.module = mod; fs.entryPoint = "fs_main"; fs.targetCount = 1; fs.targets = &cts;
			wgpu::RenderPipelineDescriptor rpd = {}; rpd.layout = pl;
			rpd.vertex.module = mod; rpd.vertex.entryPoint = "vs_main";
			rpd.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
			rpd.multisample.count = 1; rpd.multisample.mask = 0xFFFFFFFFu;
			rpd.fragment = &fs;
			m_blitPipeline = m_device.CreateRenderPipeline(&rpd);
			wgpu::SamplerDescriptor sd = {}; sd.magFilter = wgpu::FilterMode::Linear; sd.minFilter = wgpu::FilterMode::Linear;
			sd.addressModeU = wgpu::AddressMode::ClampToEdge; sd.addressModeV = wgpu::AddressMode::ClampToEdge;
			m_blitSampler = m_device.CreateSampler(&sd);
		}
		if (m_blitPipeline && m_blitSampler && m_blitBGL)
		{
			wgpu::BindGroupEntry bge[2] = {};
			bge[0].binding = 0; bge[0].sampler = m_blitSampler;
			bge[1].binding = 1; bge[1].textureView = presentView;
			wgpu::BindGroupDescriptor bgd = {}; bgd.layout = m_blitBGL; bgd.entryCount = 2; bgd.entries = bge;
			wgpu::BindGroup bg = m_device.CreateBindGroup(&bgd);
			wgpu::RenderPassColorAttachment ca = {}; ca.view = surfaceTex.texture.CreateView();
			ca.loadOp = wgpu::LoadOp::Clear; ca.storeOp = wgpu::StoreOp::Store;
			ca.clearValue = {0.0, 0.0, 0.0, 1.0}; ca.depthSlice = wgpu::kDepthSliceUndefined;
			wgpu::RenderPassDescriptor pd = {}; pd.colorAttachmentCount = 1; pd.colorAttachments = &ca;
			wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&pd);
			pass.SetPipeline(m_blitPipeline); pass.SetBindGroup(0, bg); pass.Draw(3); pass.End();
			blitted = true;
		}
	}

	// Legacy guest-VRAM front-buffer fallback (if no GPU draws recorded yet)
	if (!blitted && haveFrame)
	{
		if (!m_fbTexture || m_fbTexW != fb_w || m_fbTexH != fb_h)
		{
			wgpu::TextureDescriptor td = {};
			td.usage         = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::TextureBinding;
			td.dimension     = wgpu::TextureDimension::e2D;
			td.size          = { fb_w, fb_h, 1 };
			td.format        = wgpu::TextureFormat::BGRA8Unorm;
			td.mipLevelCount = 1;
			td.sampleCount   = 1;
			m_fbTexture = m_device.CreateTexture(&td);
			m_fbTexW = fb_w;
			m_fbTexH = fb_h;
			m_lastFlip = 0;
		}

		if (m_fbTexture && flip != m_lastFlip)
		{
			const uint8_t* base = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(
				g_webgpu_fb_host.load(std::memory_order_relaxed)));
			if (base)
			{
				const size_t npix = static_cast<size_t>(fb_w) * fb_h;
				m_fbStaging.resize(npix);
				for (uint32_t y = 0; y < fb_h; y++)
				{
					const uint8_t* srcRow = base + static_cast<size_t>(y) * fb_pitch;
					uint32_t* dstRow = m_fbStaging.data() + static_cast<size_t>(y) * fb_w;
					for (uint32_t x = 0; x < fb_w; x++)
					{
						const uint8_t* p = srcRow + static_cast<size_t>(x) * 4;
						dstRow[x] = 0xFF000000u | (static_cast<uint32_t>(p[1]) << 16) |
						            (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
					}
				}
				wgpu::TexelCopyTextureInfo dst = {}; dst.texture = m_fbTexture; dst.aspect = wgpu::TextureAspect::All;
				wgpu::TexelCopyBufferLayout layout = {}; layout.bytesPerRow = fb_w * 4; layout.rowsPerImage = fb_h;
				wgpu::Extent3D ext = { fb_w, fb_h, 1 };
				m_queue.WriteTexture(&dst, m_fbStaging.data(), npix * 4, &layout, &ext);
				m_lastFlip = flip;
			}
		}

		if (m_fbTexture)
		{
			if (!m_blitPipeline)
			{
				static const char* kBlitWGSL = R"WGSL(
@group(0) @binding(0) var samp : sampler;
@group(0) @binding(1) var tex  : texture_2d<f32>;
struct VSOut { @builtin(position) pos : vec4<f32>, @location(0) uv : vec2<f32>, };
@vertex fn vs_main(@builtin(vertex_index) vid : u32) -> VSOut {
  var c = array<vec2<f32>,3>(vec2<f32>(-1.0,-1.0), vec2<f32>(3.0,-1.0), vec2<f32>(-1.0,3.0));
  let xy = c[vid]; var o : VSOut; o.pos = vec4<f32>(xy,0.0,1.0);
  o.uv = vec2<f32>((xy.x+1.0)*0.5, (1.0-xy.y)*0.5); return o;
}
@fragment fn fs_main(v : VSOut) -> @location(0) vec4<f32> {
  return textureSample(tex, samp, v.uv);
}
				)WGSL";
				wgpu::ShaderSourceWGSL wgsl = {}; wgsl.code = kBlitWGSL;
				wgpu::ShaderModuleDescriptor smDesc = {}; smDesc.nextInChain = &wgsl;
				wgpu::ShaderModule mod = m_device.CreateShaderModule(&smDesc);
				wgpu::BindGroupLayoutEntry bgle[2] = {};
				bgle[0].binding = 0; bgle[0].visibility = wgpu::ShaderStage::Fragment; bgle[0].sampler.type = wgpu::SamplerBindingType::Filtering;
				bgle[1].binding = 1; bgle[1].visibility = wgpu::ShaderStage::Fragment;
				bgle[1].texture.sampleType = wgpu::TextureSampleType::Float; bgle[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
				wgpu::BindGroupLayoutDescriptor bgld = {}; bgld.entryCount = 2; bgld.entries = bgle;
				m_blitBGL = m_device.CreateBindGroupLayout(&bgld);
				wgpu::PipelineLayoutDescriptor pld = {}; pld.bindGroupLayoutCount = 1; pld.bindGroupLayouts = &m_blitBGL;
				wgpu::PipelineLayout pl = m_device.CreatePipelineLayout(&pld);
				wgpu::ColorTargetState cts = {}; cts.format = wgpu::TextureFormat::BGRA8Unorm; cts.writeMask = wgpu::ColorWriteMask::All;
				wgpu::FragmentState fs = {}; fs.module = mod; fs.entryPoint = "fs_main"; fs.targetCount = 1; fs.targets = &cts;
				wgpu::RenderPipelineDescriptor rpd = {}; rpd.layout = pl;
				rpd.vertex.module = mod; rpd.vertex.entryPoint = "vs_main";
				rpd.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
				rpd.multisample.count = 1; rpd.multisample.mask = 0xFFFFFFFFu;
				rpd.fragment = &fs;
				m_blitPipeline = m_device.CreateRenderPipeline(&rpd);
				wgpu::SamplerDescriptor sd = {}; sd.magFilter = wgpu::FilterMode::Linear; sd.minFilter = wgpu::FilterMode::Linear;
				sd.addressModeU = wgpu::AddressMode::ClampToEdge; sd.addressModeV = wgpu::AddressMode::ClampToEdge;
				m_blitSampler = m_device.CreateSampler(&sd);
			}
			if (m_blitPipeline && m_blitSampler && m_blitBGL)
			{
				wgpu::BindGroupEntry bge[2] = {};
				bge[0].binding = 0; bge[0].sampler = m_blitSampler;
				bge[1].binding = 1; bge[1].textureView = m_fbTexture.CreateView();
				wgpu::BindGroupDescriptor bgd = {}; bgd.layout = m_blitBGL; bgd.entryCount = 2; bgd.entries = bge;
				wgpu::BindGroup bg = m_device.CreateBindGroup(&bgd);
				wgpu::RenderPassColorAttachment ca = {}; ca.view = surfaceTex.texture.CreateView();
				ca.loadOp = wgpu::LoadOp::Clear; ca.storeOp = wgpu::StoreOp::Store;
				ca.clearValue = {0.0, 0.0, 0.0, 1.0}; ca.depthSlice = wgpu::kDepthSliceUndefined;
				wgpu::RenderPassDescriptor pd = {}; pd.colorAttachmentCount = 1; pd.colorAttachments = &ca;
				wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&pd);
				pass.SetPipeline(m_blitPipeline); pass.SetBindGroup(0, bg); pass.Draw(3); pass.End();
				blitted = true;
			}
		}
	}

	if (!blitted)
	{
		wgpu::TextureView view = surfaceTex.texture.CreateView();
		if (!view) return false;
		wgpu::RenderPassColorAttachment ca = {};
		ca.view       = view;
		ca.loadOp     = wgpu::LoadOp::Clear;
		ca.storeOp    = wgpu::StoreOp::Store;
		const uint32_t cc = g_webgpu_clear_color.load(std::memory_order_acquire);
		ca.clearValue = { ((cc>>16)&0xFF)/255.0, ((cc>>8)&0xFF)/255.0, (cc&0xFF)/255.0, ((cc>>24)&0xFF)/255.0 };
		ca.depthSlice = wgpu::kDepthSliceUndefined;
		wgpu::RenderPassDescriptor pd = {};
		pd.colorAttachmentCount = 1;
		pd.colorAttachments     = &ca;
		wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&pd);
		pass.End();
	}

	if (g_webgpu_frame_diag[0])
	{
		const size_t len = std::strlen(g_webgpu_frame_diag);
		if (len > 0 && len < sizeof(g_webgpu_frame_diag) && g_webgpu_frame_diag[len - 1] == ']' &&
			std::strstr(g_webgpu_frame_diag, " blit=") == nullptr)
		{
			std::snprintf(g_webgpu_frame_diag + len - 1, sizeof(g_webgpu_frame_diag) - len + 1,
				" blit=%u gpu=%u src=%x]", blitted ? 1u : 0u, m_hasGpuFrame ? 1u : 0u, m_presentSurface);
		}
	}

	wgpu::CommandBuffer cmd = encoder.Finish();
	m_queue.Submit(1, &cmd);

	m_framesRendered++;
	{
		static thread_local unsigned s_pfb = 0xFFFFFFFFu;
		static thread_local unsigned long long s_pflip = ~0ull;
		static thread_local int s_pblit = -1;
		const bool changed = (fb_addr != s_pfb) || (static_cast<unsigned long long>(flip) != s_pflip) || ((blitted ? 1 : 0) != s_pblit);
		if (changed || (m_framesRendered % 1200) == 1)
		{
			const double heapMiB = static_cast<double>(emscripten_get_heap_size()) / (1024.0 * 1024.0);
			printf("[GSH_WebGPUJs] Render frame=%d booted=%d blit=%d fb=0x%x %ux%u flip=%llu surfs=%zu fps=%zu texs=%zu pipes=%zu heap=%.0fMiB%s\n",
			       m_framesRendered, m_booted ? 1 : 0, blitted ? 1 : 0,
			       fb_addr, fb_w, fb_h, static_cast<unsigned long long>(flip),
			       m_surfaces.size(), m_fpCache.size(), m_texCache.size(), m_rsxPipelines.size(),
			       heapMiB, changed ? " <CHANGED>" : "");
			s_pfb = fb_addr; s_pflip = static_cast<unsigned long long>(flip); s_pblit = blitted ? 1 : 0;
		}
	}
	return true;
#else
	return false;
#endif
}
