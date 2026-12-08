// RPCS3 Emscripten / WebGPU entry point — POC scaffold.
//
// This file is the WASM-side equivalent of headless_application.cpp /
// main.cpp combined: it sets up the emulator core, wires it to a WebGPU
// surface backed by the browser's GPUDevice, registers the keyboard
// callback, and exposes a small embind surface so the React UI can drive
// it (initVmWebGPU, bootElf, bootDiscImage, setResolution, getFrames…).
//
// The shape mirrors Play-GamePlaytoo/Source/ui_js/Main.cpp — when the
// rpcs3 emucore can be cross-compiled with emcc, the printf stubs in
// Rpcs3VmJs.cpp should be replaced with real Emu.* calls.

#include <cstdio>
#include <cstdint>
#include <atomic>
#include <string>
#include <algorithm>
#include <cstring>
#include <chrono>
#include "WasmPerformance.h"

#include <emscripten/bind.h>
#include <emscripten/val.h>
#include <emscripten/html5.h>

extern "C" char g_webgpu_frame_diag[1024];
#include "../Emu/Memory/vm.h"
#ifdef __EMSCRIPTEN__
namespace vm
{
	extern std::atomic<std::uint32_t> g_wasm_alloc_scan_pages;
	extern std::atomic<std::uint32_t> g_wasm_alloc_scan_addr;
	extern std::atomic<std::uint32_t> g_wasm_vm_alloc_stage;
	extern std::atomic<std::uint64_t> g_wasm_vm_rlock_t;
	extern std::atomic<std::uint64_t> g_wasm_vm_rlock_f;
}
#endif
#include "../Emu/IdManager.h"
#include "../Emu/system_config.h"
#include "../Emu/Cell/PPUFunction.h"
#include "../Emu/Cell/PPUThread.h"
#include "../Emu/Cell/SPUThread.h"
#include "../Emu/Cell/lv2/sys_spu.h"
#include "../Emu/Cell/lv2/sys_sync.h"

extern std::vector<std::string> g_ppu_function_names;

namespace wasm_perf
{
	std::atomic<bool> enabled{false};
	std::atomic<std::uint64_t> ppu_samples{0}, ppu_active_samples{0};
	std::atomic<std::uint64_t> spu_samples{0}, spu_active_samples{0};
	std::atomic<std::uint64_t> rsx_end_ns{0}, rsx_end_calls{0};
	std::atomic<std::uint64_t> rsx_prepare_ns{0}, rsx_prepare_calls{0};
	std::atomic<std::uint64_t> webgpu_render_ns{0}, webgpu_render_calls{0};
}

extern std::atomic<std::uint32_t> g_boot_main_ppu_cia;
extern std::atomic<std::uint32_t> g_boot_main_ppu_opcode;
extern std::atomic<std::uint32_t> g_boot_main_ppu_lr;
extern std::atomic<std::uint32_t> g_boot_main_ppu_r3;
extern std::atomic<std::uint32_t> g_boot_main_ppu_r4;
extern std::atomic<std::uint32_t> g_boot_main_ppu_r5;
extern std::atomic<std::uint32_t> g_boot_main_ppu_r31;
extern std::atomic<std::uint32_t> g_boot_main_ppu_r11;
extern std::atomic<std::uint32_t> g_boot_main_ppu_r1;
extern std::atomic<std::uint32_t> g_boot_main_ppu_join_caller;
extern std::atomic<std::uint32_t> g_boot_main_ppu_join_target;
extern std::atomic<std::uint32_t> g_boot_sysmem_alloc_phase;
extern std::atomic<std::uint32_t> g_boot_sysmem_alloc_size;
extern std::atomic<std::uint32_t> g_boot_sysmem_alloc_flags;
extern std::atomic<std::uint32_t> g_boot_sysmem_alloc_out;
extern std::atomic<std::uint32_t> g_boot_sysmem_alloc_addr;
extern std::atomic<std::uint32_t> g_boot_sysmem_alloc_location;
extern std::atomic<std::uint32_t> g_wasm_gcm_init_stage;
extern std::atomic<std::uint32_t> g_wasm_gcm_init_result;
extern std::atomic<std::uint32_t> g_wasm_gcm_init_thread;
extern std::atomic<std::uint32_t> g_wasm_gcm_init_calls;
extern std::atomic<std::uint32_t> g_wasm_rsx_context_stage;
extern std::atomic<std::uint32_t> g_wasm_rsx_context_result;
extern std::atomic<std::uint32_t> g_wasm_rsx_context_addr;
extern std::atomic<std::uint32_t> g_wasm_rsx_context_thread;
extern std::atomic<std::uint32_t> g_wasm_rsx_context_calls;
extern std::atomic<std::uint32_t> g_wasm_game_data_stage;
extern std::atomic<std::uint32_t> g_wasm_game_data_type;
extern std::atomic<std::uint32_t> g_wasm_game_data_result;
extern std::atomic<std::uint32_t> g_wasm_game_data_calls;
extern std::atomic<std::uint32_t> g_wasm_lv2_timeout_queued;
extern std::atomic<std::uint32_t> g_wasm_lv2_timeout_fired;
extern std::atomic<std::uint32_t> g_wasm_lv2_timeout_thread;
extern std::atomic<uint32_t> g_wasm_pad_digital1;
extern std::atomic<uint32_t> g_wasm_pad_digital2;
extern std::atomic<uint32_t> g_wasm_pad_get_ok;
extern std::atomic<uint32_t> g_wasm_pad_get_nd;
extern std::atomic<std::uint32_t> g_wasm_lv2_sleep_stage;
extern std::atomic<std::uint32_t> g_wasm_lv2_sleep_timeout;
extern std::atomic<std::uint32_t> g_wasm_lv2_sleep_thread;
extern std::atomic<std::uint32_t> g_wasm_lv2_wait_stage;
extern std::atomic<std::uint32_t> g_wasm_lv2_wait_requested;
extern std::atomic<std::uint32_t> g_wasm_lv2_wait_passed;
extern std::atomic<std::uint32_t> g_wasm_lv2_wait_attempts;
extern std::atomic<std::uint32_t> g_boot_main_worker_stage;
extern std::atomic<std::uint32_t> g_boot_ppu_thread_pc[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_created[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_started[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_entry[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_toc[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_creator[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_create_cia[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_create_lr[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_arg[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_lr[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_r3[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_r4[16];
extern std::atomic<std::uint32_t> g_boot_ppu_thread_r31[16];
extern std::atomic<std::uint32_t> g_boot_wait_flag_addr;
extern std::atomic<std::uint32_t> g_boot_wait_expected_addr;
extern std::atomic<std::uint32_t> g_boot_main_ppu_samples;
extern std::atomic<std::uint32_t> g_boot_main_scan_count;
extern std::atomic<std::uint32_t> g_boot_main_scan_r3;
extern std::atomic<std::uint32_t> g_boot_main_branch_count;
extern std::atomic<std::uint32_t> g_boot_main_branch_site;
extern std::atomic<std::uint32_t> g_boot_main_branch_target;
extern std::atomic<std::uint32_t> g_boot_heap0_first_pc;
extern std::atomic<std::uint32_t> g_boot_heap0_first_addr;
extern std::atomic<std::uint32_t> g_boot_heap0_first_tid;
extern std::atomic<std::uint32_t> g_boot_heap0_first_value;
extern std::atomic<std::uint32_t> g_boot_heap0_first_linear;
extern std::atomic<std::uint32_t> g_boot_main_wasm_stack_free;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_cia;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_ppc;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_prev;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_block;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_tid;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_number;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_r1;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_r2;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_r5;
extern std::atomic<std::uint32_t> g_boot_heap0_dispatch_r7;
extern std::atomic<std::uint32_t> g_boot_main_cmd_pushes;
extern std::atomic<std::uint32_t> g_boot_main_cmd_lists;
extern std::atomic<std::uint32_t> g_boot_main_cmd_reads;
extern std::atomic<std::uint32_t> g_boot_main_cmd_waits;
extern std::atomic<std::uint32_t> g_boot_main_cmd_last;
extern std::atomic<std::uint32_t> g_boot_main_cmd_last_list_size;
extern std::atomic<std::uint32_t> g_boot_wait_store_count;
extern std::atomic<std::uint32_t> g_boot_wait_store_addr;
extern std::atomic<std::uint32_t> g_boot_wait_store_value;
extern std::atomic<std::uint32_t> g_boot_wait_store_cia;
extern std::atomic<std::uint32_t> g_boot_wait_store_thread;
extern std::atomic<std::uint32_t> g_boot_wait_store_kind;
extern std::atomic<std::uint32_t> g_boot_spurs_addr;
extern std::atomic<std::uint32_t> g_boot_spurs_handler_id;
extern std::atomic<std::uint32_t> g_boot_spurs_handler_pc;
extern std::atomic<std::uint32_t> g_boot_spurs_handler_lr;
extern std::atomic<std::uint32_t> g_boot_spurs_flags;
extern std::atomic<std::uint32_t> g_boot_spurs_handler_flags;
extern std::atomic<std::uint32_t> g_boot_spurs_runnable_mask;
extern std::atomic<std::uint32_t> g_boot_spurs_ready_mask;
extern std::atomic<std::uint32_t> g_boot_spurs_ready_total;
extern std::atomic<std::uint32_t> g_boot_spurs_signal1;
extern std::atomic<std::uint32_t> g_boot_spurs_signal2;
extern std::atomic<std::uint32_t> g_boot_spurs_group_id;
extern std::atomic<std::uint32_t> g_boot_spurs_group_state;
extern std::atomic<std::uint32_t> g_boot_spurs_group_running;
extern std::atomic<std::uint32_t> g_boot_spurs_spu_id[8];
extern std::atomic<std::uint32_t> g_boot_spurs_workload_diag[16];

#include "Rpcs3VmJs.h"
#include "JsDiscBridge.h"
#include "InputProviderEmscripten.h"
#include "WebAudioBackend.h"
#include "Emu/Cell/SPUWasmJIT.h"
#include "Emu/Cell/PPUWasmJIT.h"
#ifdef HAS_WEBGPU
#include "GSH_WebGPUJs.h"
#include <webgpu/webgpu.h>
#include <webgpu/webgpu_cpp.h>
#endif

// Globals — see Play!'s Main.cpp for the analogous singletons. They live
// at file scope because they're written from the embind entry points
// (which can be called from any thread) and read by the keyboard callback
// (which runs on the main DOM thread).
EMSCRIPTEN_WEBGL_CONTEXT_HANDLE g_context = 0;
static std::shared_ptr<CInputProviderEmscripten> g_inputProvider;
#ifdef HAS_WEBGPU
static CGSH_WebGPUJs* g_gsHandler = nullptr;
// The game's RSX flip counter (defined in WebGPUGSRender.cpp). Bumped ONLY when
// the game presents a real frame — unlike g_frameCount, which also counts the
// ~2/s boot keep-alive presents. Exposed to JS as getFlipCount() so the loading
// gauge can tell "still booting" (flip == 0) from "game is rendering" (flip > 0).
extern std::atomic<std::uint64_t> g_webgpu_flip_count;
extern std::atomic<std::uint64_t> g_webgpu_draw_count;
extern std::atomic<std::uint64_t> g_webgpu_clear_count;
extern std::atomic<std::uint32_t> g_webgpu_last_prim;
extern std::atomic<std::uint32_t> g_webgpu_last_cmd;
extern std::atomic<std::uint32_t> g_webgpu_last_verts;
extern std::atomic<std::uint32_t> g_webgpu_last_surf_w;
extern std::atomic<std::uint32_t> g_webgpu_last_surf_h;
extern std::atomic<std::uint32_t> g_webgpu_clear_color;
extern std::atomic<std::uint32_t> g_boot_fs_open_count;
extern std::atomic<std::uint32_t> g_boot_fs_last_err;
extern char g_boot_last_fs_path[64];
extern std::atomic<u32> g_boot_tty_count;
extern char g_boot_last_tty[384];
extern std::atomic<u32> g_boot_evq9_stage;
extern std::atomic<u32> g_boot_evq9_calls;
extern std::atomic<u32> g_boot_evq9_loops;
extern std::atomic<u32> g_boot_evq9_id;
extern std::atomic<u64> g_boot_evq9_timeout;
// Count of VARIED (real on-screen content) composites — stays 0 through the
// all-black/navy boot, non-zero once the game is actually VISIBLE. This is the
// signal the loading gauge uses to hide (flip_count alone fires on boot's black
// flips, before anything is visible).
extern std::atomic<std::uint32_t> g_webgpu_content_frames;
#endif

// ───────── stats / pacing knobs exposed to JS ─────────
// Bumped from the frame loop (real backend would update these from the
// RSX present callback). Read from JS via getFrames() / clearStats().
static int g_frameCount = 0;
static int g_renderWidth = 1280;
static int g_renderHeight = 720;
static int g_minDrawIntervalMs = 0;
static int g_frameskip = 0;
static int g_maxTextureUploadsPerFrame = 0;
static long g_lastSleepMicroseconds = 0;

#ifdef HAS_WEBGPU
// Browser main-loop tick. Hooked via emscripten_set_main_loop after
// initVmWebGPU completes; runs at requestAnimationFrame rate (~60 Hz on
// most displays, throttled to 30 Hz on backgrounded tabs). Each tick:
//   1. If the VM has booted, mark the GS handler as 'booted' so it
//      switches from splash colors to running colors.
//   2. Call GSH render — clears the surface, builds a command buffer,
//      submits. emdawnwebgpu auto-presents when the event loop yields.
//   3. Bump g_frameCount so the JS-side Stats pill shows a non-zero FPS.
//
// Once the RSX backend lands (Phase 4), step 2 becomes "replay RSX
// commands captured since last vsync"; the loop shape stays identical.
static void mainLoopTick()
{
	// PPU/SPU pthread workers abort under wasm32 (unaligned access in
	// guest-code emulation, plan-poc-ps3-webgpu.md Phase 4). Their abort
	// can taint our main-thread wgpu state — keep this loop alive
	// regardless so the React canvas stays visible and the boot trigger
	// pipeline keeps logging.
	if (!g_gsHandler) return;
	bool booted = false;
	if (g_virtualMachine)
	{
		booted = g_virtualMachine->IsRunning();
	}
	g_gsHandler->SetBooted(booted);
	if (g_gsHandler->Render())
	{
		g_frameCount++;
	}
}
#endif

extern "C" {

int main(int argc, const char** argv)
{
	printf("RPCS3 (WebGPU POC) - main()\n");
	// The browser keeps using exported RPCS3/Embind functions after main().
	// With pthreads enabled, Emscripten otherwise drops callbacks when main
	// returns because the runtime keepalive counter is zero.
	emscripten_exit_with_live_runtime();
}

void setKeyboardState(const std::string& code, bool down)
{
	if (!g_inputProvider) return;
	if (down) g_inputProvider->OnKeyDown(code.c_str());
	else g_inputProvider->OnKeyUp(code.c_str());
}

void clearKeyboardState()
{
	if (g_inputProvider) g_inputProvider->ClearKeys();
}

// Headless / no-WebGPU init. Useful for testing the PPU/SPU pipeline in
// isolation without a render backend. The JS layer falls back to this when
// navigator.gpu is missing or ?webgpu=false.
void initVm()
{
	printf("[Main] initVm (headless)\n");

	if (!g_virtualMachine)
	{
		g_virtualMachine = new CRpcs3VmJs();
		g_virtualMachine->CreateVM();
	}
	g_inputProvider = std::make_shared<CInputProviderEmscripten>();

}

} // extern "C"

#ifdef HAS_WEBGPU
// Pull the WGPUDevice out of the JS GPUDevice that the page handed us. The
// emdawnwebgpu port exposes Module.WebGPU.importJsDevice (or .mgr.importJs…
// in older builds); we try each location in turn. This is the same dance
// Play!'s Main.cpp does — see js/play_browser/src/Rpcs3Module.ts for the JS
// side.
EM_JS(WGPUDevice, getDeviceHandle, (emscripten::EM_VAL device_val, emscripten::EM_VAL adapter_val), {
	var valObj = typeof Emval !== 'undefined' ? Emval : (typeof EmscriptenVal !== 'undefined' ? EmscriptenVal : null);
	if (!valObj) { console.error('getDeviceHandle: Emval missing'); return 0; }
	var device = valObj.toValue(device_val);
	var adapter = adapter_val ? valObj.toValue(adapter_val) : null;
	if (!device) { console.error('getDeviceHandle: device val null'); return 0; }

	var webgpu = Module['WebGPU'];
	if (!webgpu) { console.error('getDeviceHandle: Module.WebGPU missing'); return 0; }

	if (adapter && typeof webgpu['importJsAdapter'] === 'function') {
		try { webgpu['importJsAdapter'](adapter); } catch (e) { console.warn(e); }
	}
	var importers = [
		webgpu['importJsDevice'],
		webgpu['mgr'] && webgpu['mgr']['importJsDevice'],
		webgpu['Internals'] && webgpu['Internals']['importJsDevice'],
	];
	for (var i = 0; i < importers.length; i++) {
		var fn = importers[i];
		if (typeof fn === 'function') {
			try {
				var h = fn.call(webgpu, device);
				if (h) return h;
			} catch (e) { console.warn('importJsDevice variant failed:', e); }
		}
	}
	console.error('getDeviceHandle: no importJsDevice found');
	return 0;
});

EM_JS(int, canCanvasBeAccessed, (emscripten::EM_VAL canvas_val), {
	try {
		var valObj = typeof Emval !== 'undefined' ? Emval : (typeof EmscriptenVal !== 'undefined' ? EmscriptenVal : null);
		var canvas = (canvas_val && valObj) ? valObj.toValue(canvas_val) : Module.canvas;
		return canvas ? 1 : 0;
	} catch (e) { return 0; }
});

EM_JS(std::uint32_t, getWasmHeapWordZero, (), {
	return new DataView(HEAPU8.buffer).getUint32(0, true) >>> 0;
});

extern "C" void initVmWebGPU(emscripten::val device, emscripten::val adapter, emscripten::val canvas, std::string backend)
{
	printf("[Main] initVmWebGPU backend='%s'\n", backend.c_str());

	if (!canCanvasBeAccessed(canvas.as_handle()))
	{
		printf("ERROR: Canvas not accessible from this thread\n");
		emscripten_throw_string("Canvas not accessible — WebGPU init aborted");
		return;
	}

	try
	{
		WGPUDevice deviceHandle = getDeviceHandle(device.as_handle(), adapter.as_handle());
		if (!deviceHandle)
		{
			printf("ERROR: getDeviceHandle returned 0\n");
			throw std::runtime_error("Failed to import GPUDevice");
		}

		wgpu::InstanceDescriptor instanceDesc = {};
		wgpu::Instance instance = wgpu::CreateInstance(&instanceDesc);
		if (!instance) throw std::runtime_error("Failed to create WebGPU instance");

		wgpu::EmscriptenSurfaceSourceCanvasHTMLSelector canvasDesc = {};
		canvasDesc.selector = "#outputCanvas";
		wgpu::SurfaceDescriptor surfaceDesc = {};
		surfaceDesc.nextInChain = &canvasDesc;
		wgpu::Surface surface = instance.CreateSurface(&surfaceDesc);
		if (!surface) throw std::runtime_error("Failed to create WebGPU surface");

		// Acquire ownership ONCE — see Play!'s Main.cpp comment about
		// double-Acquire freeing the device prematurely.
		wgpu::Device ownedDevice = wgpu::Device::Acquire(deviceHandle);

		// Pre-configure the surface on the main thread; emdawnwebgpu's
		// Configure() reads Module.canvas which is undefined on workers.
		{
			wgpu::SurfaceConfiguration surfConfig = {};
			surfConfig.device      = ownedDevice;
			surfConfig.format      = wgpu::TextureFormat::BGRA8Unorm;
			surfConfig.usage       = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopyDst;
			surfConfig.alphaMode   = wgpu::CompositeAlphaMode::Auto;
			surfConfig.width       = static_cast<uint32_t>(g_renderWidth);
			surfConfig.height      = static_cast<uint32_t>(g_renderHeight);
			surfConfig.presentMode = wgpu::PresentMode::Fifo;
			surface.Configure(&surfConfig);
		}

		if (!g_virtualMachine)
		{
			g_virtualMachine = new CRpcs3VmJs();
			g_virtualMachine->CreateVM();
		}

		g_gsHandler = new CGSH_WebGPUJs(ownedDevice, instance, surface, backend);
		g_gsHandler->SetPresentationParams(g_renderWidth, g_renderHeight);
		g_gsHandler->Initialize();

		g_inputProvider = std::make_shared<CInputProviderEmscripten>();

		// Kick off the render loop. fps=0 + simulateInfiniteLoop=0 lets
		// the browser pick the rate (vsync-aligned). Passing fps>0 forces
		// setInterval which jitters worse on Safari; 0 is the right pick.
		// simulateInfiniteLoop=0 returns control to JS so the embind call
		// returns normally (we're not running argc/argv mode).
		emscripten_set_main_loop(&mainLoopTick, /*fps=*/0, /*simulateInfiniteLoop=*/0);

		printf("[Main] initVmWebGPU completed — main loop armed\n");
	}
	catch (const std::exception& e)
	{
		printf("ERROR initVmWebGPU: %s\n", e.what());
		emscripten_throw_string(e.what());
	}
}

// JS-driven device replacement after a device.lost event. The React shell
// requests a fresh GPUDevice and hands it here; we tear down the GS
// handler, rebuild the surface, and resume.
extern "C" void recreateWebGPUDevice(emscripten::val device, emscripten::val adapter)
{
	printf("[Main] recreateWebGPUDevice\n");
	if (g_gsHandler)
	{
		delete g_gsHandler;
		g_gsHandler = nullptr;
	}
	initVmWebGPU(device, adapter, emscripten::val::global("document").call<emscripten::val>("getElementById", std::string("outputCanvas")), std::string("recovery"));
}
#endif // HAS_WEBGPU

// ───────── small embind surface used by the React UI ─────────
extern std::atomic<uint64_t> g_browser_disc_size;
extern uint64_t getWebGpuVblankCount();
extern uint32_t getWebGpuRsxFifoState();
namespace
{
	std::atomic<int> g_wasm_clocks_override{0};
	std::atomic<int> g_wasm_vblank_override{0};

	void setClockConfig(int clocksScale, int vblankRate)
	{
		if (clocksScale >= 1 && clocksScale <= 300)
		{
			g_wasm_clocks_override.store(clocksScale, std::memory_order_relaxed);
			g_cfg.core.clocks_scale.set(clocksScale);
		}
		if (vblankRate >= 1 && vblankRate <= 120)
		{
			g_wasm_vblank_override.store(vblankRate, std::memory_order_relaxed);
			g_cfg.video.vblank_rate.set(vblankRate);
		}
	}

	void setJitEnabled(bool ppu, bool spu)
	{
		ppu_wasm_jit::set_enabled(ppu);
		spu_wasm_jit::set_enabled(spu);
	}

	std::string getJitCounters()
	{
		char buf[200];
		std::snprintf(buf, sizeof(buf), "%llu,%llu,%llu,%llu,%llu,%llu",
			static_cast<unsigned long long>(ppu_wasm_jit::get_exec_count()),
			static_cast<unsigned long long>(ppu_wasm_jit::get_miss_count()),
			static_cast<unsigned long long>(ppu_wasm_jit::get_compiled_count()),
			static_cast<unsigned long long>(spu_wasm_jit::get_exec_count()),
			static_cast<unsigned long long>(spu_wasm_jit::get_compiled_count()),
			static_cast<unsigned long long>(getWebGpuVblankCount()));
		return buf;
	}

	std::string sampleHotThreads()
	{
		std::string out;
		out.reserve(1536);
		char buf[192];
		const uint32_t hle_base = g_fxo->is_init<ppu_function_manager>() ? g_fxo->get<ppu_function_manager>().addr : 0u;
		for (uint32_t i = 0; i < 64u; ++i)
		{
			if (auto* p = idm::check_unlocked<named_thread<ppu_thread>>(0x01000000u | i))
			{
				const auto st = p->state.load();
				if (st & cpu_flag::exit) continue;
				const int run = (!(st & cpu_flag::wait) && !(st & cpu_flag::suspend) && !(st & cpu_flag::pause)) ? 1 : 0;
				const uint32_t pc = p->get_pc();
				const uint32_t op = (pc >= 0x10000u && vm::check_addr(pc, vm::page_readable))
					? reinterpret_cast<const be_t<u32>*>(vm::base(pc))->value() : 0u;
				const uint32_t sc = (op == 0x44000002u) ? static_cast<uint32_t>(p->gpr[11]) : 0u;
				const char* fn = "";
				if (hle_base && pc >= hle_base)
				{
					const uint32_t idx = (pc - hle_base) / 8u;
					if (idx < g_ppu_function_names.size()) fn = g_ppu_function_names[idx].c_str();
				}
				std::snprintf(buf, sizeof(buf), "P:%x:%d:%x:%x:%u:%x:%s;", i, run, static_cast<uint32_t>(+st), pc, sc, static_cast<uint32_t>(p->gpr[3]), fn);
				out += buf;
			}
		}
		out += "|";
		for (uint32_t i = 0; i < 32u; ++i)
		{
			if (auto* s = idm::check_unlocked<named_thread<spu_thread>>(0x02000000u | i))
			{
				const auto st = s->state.load();
				if (st & cpu_flag::exit) continue;
				const int run = (!(st & cpu_flag::wait) && !(st & cpu_flag::suspend) && !(st & cpu_flag::pause)) ? 1 : 0;
				std::snprintf(buf, sizeof(buf), "S:%x:%d:%x:%x:0:0:;", i, run, static_cast<uint32_t>(+st), s->pc);
				out += buf;
			}
		}
		std::snprintf(buf, sizeof(buf), "|R:%u", getWebGpuRsxFifoState());
		out += buf;
		return out;
	}

	void setPerfTelemetryEnabled(bool value)
	{
		wasm_perf::enabled.store(value, std::memory_order_relaxed);
	}
	std::string getPerfStats()
	{
		char buffer[256];
		std::snprintf(buffer, sizeof(buffer), "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu",
			static_cast<unsigned long long>(wasm_perf::ppu_samples.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::ppu_active_samples.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::spu_samples.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::spu_active_samples.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::rsx_end_ns.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::rsx_end_calls.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::rsx_prepare_ns.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::rsx_prepare_calls.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::webgpu_render_ns.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(wasm_perf::webgpu_render_calls.load(std::memory_order_relaxed)));
		return buffer;
	}
	void setDiscImageSize(uint32_t low, uint32_t high)
	{
		g_browser_disc_size.store((static_cast<uint64_t>(high) << 32) | low, std::memory_order_release);
	}
	uint32_t getDiscReadMailboxAddress()
	{
		return static_cast<uint32_t>(get_disc_read_mailbox_address());
	}
	void bootElf(std::string path)
	{
		if (g_virtualMachine) g_virtualMachine->BootElf(std::move(path));
	}
	void bootDiscImage(std::string path)
	{
		if (g_virtualMachine) g_virtualMachine->BootDiscImage(std::move(path));
	}
	void bootXmb()
	{
		if (g_virtualMachine) g_virtualMachine->BootXmb();
	}
	void installFirmware(std::string path)
	{
		if (g_virtualMachine) g_virtualMachine->InstallFirmware(std::move(path));
	}
	int getFirmwareInstallStatus()
	{
		return g_virtualMachine ? g_virtualMachine->GetFirmwareInstallStatus() : -1;
	}
	int getBootProgress()
	{
		return g_virtualMachine ? g_virtualMachine->GetBootProgress() : -1;
	}
	std::string getBootDetail()
	{
		return g_virtualMachine ? g_virtualMachine->GetBootDetail() : std::string{};
	}
	uint32_t getBootMainPpuCia()
	{
		return g_boot_main_ppu_cia.load(std::memory_order_relaxed);
	}
	std::string getBootMainPpuState()
	{
		char state[3072]{};
		const std::uint32_t cia = g_boot_main_ppu_cia.load(std::memory_order_relaxed);
		const std::uint32_t r3 = g_boot_main_ppu_r3.load(std::memory_order_relaxed);
		const std::uint32_t lr = g_boot_main_ppu_lr.load(std::memory_order_relaxed);
		const std::uint32_t r31 = g_boot_main_ppu_r31.load(std::memory_order_relaxed);
		const std::uint32_t r1 = g_boot_main_ppu_r1.load(std::memory_order_relaxed);
		const bool r3_readable = r3 < 0xfffffffdu && vm::check_addr(r3, vm::page_readable) && vm::check_addr(r3 + 2, vm::page_readable);
		const u16 r3_first = r3_readable ? reinterpret_cast<be_t<u16>*>(vm::base(r3))->value() : 0;
		const u16 r3_wait = r3_readable ? reinterpret_cast<be_t<u16>*>(vm::base(r3 + 2))->value() : 0;
	std::size_t used = std::snprintf(state, sizeof(state), "samples=%u scan=%u@%08x br=%u:%08x>%08x heap0=%08x first=%x:%x/%x/%x@%x stackFree=%u ma=%u/%x/%x/%x/%x@%u vmwalk=%u@%x vmst=%u/%llx/%llx gcm=%u/%x/t%x/c%u rsxctx=%u/%x/%x/t%x/c%u gd=%u/%u/%x/c%u lv2to=%u/%u/t%x slp=%u/%u/t%x wt=%u/%u/%u/a%u firstDispatch=%x:%u tid=%x pc=%x last=%x op=%x vmBase=%08x CIA=0x%x opcode=0x%08x LR=0x%x r3=0x%x r3mem=%04x/%04x r4=0x%x r5=0x%x r11=0x%x r31=0x%x mem=%08x/%08x/%08x [",
			g_boot_main_ppu_samples.load(std::memory_order_relaxed),
			g_boot_main_scan_count.load(std::memory_order_relaxed),
			g_boot_main_scan_r3.load(std::memory_order_relaxed),
			g_boot_main_branch_count.load(std::memory_order_relaxed),
			g_boot_main_branch_site.load(std::memory_order_relaxed),
			g_boot_main_branch_target.load(std::memory_order_relaxed),
			getWasmHeapWordZero(), g_boot_heap0_first_pc.load(std::memory_order_relaxed), g_boot_heap0_first_addr.load(std::memory_order_relaxed), g_boot_heap0_first_tid.load(std::memory_order_relaxed), g_boot_heap0_first_value.load(std::memory_order_relaxed), g_boot_heap0_first_linear.load(std::memory_order_relaxed), g_boot_main_wasm_stack_free.load(std::memory_order_relaxed),
			g_boot_sysmem_alloc_phase.load(std::memory_order_relaxed), g_boot_sysmem_alloc_size.load(std::memory_order_relaxed), g_boot_sysmem_alloc_flags.load(std::memory_order_relaxed), g_boot_sysmem_alloc_out.load(std::memory_order_relaxed), g_boot_sysmem_alloc_addr.load(std::memory_order_relaxed), g_boot_sysmem_alloc_location.load(std::memory_order_relaxed),
#ifdef __EMSCRIPTEN__
			vm::g_wasm_alloc_scan_pages.load(std::memory_order_relaxed), vm::g_wasm_alloc_scan_addr.load(std::memory_order_relaxed),
			vm::g_wasm_vm_alloc_stage.load(std::memory_order_relaxed),
			static_cast<unsigned long long>(vm::g_wasm_vm_rlock_t.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(vm::g_wasm_vm_rlock_f.load(std::memory_order_relaxed)),
			g_wasm_gcm_init_stage.load(std::memory_order_relaxed), g_wasm_gcm_init_result.load(std::memory_order_relaxed),
			g_wasm_gcm_init_thread.load(std::memory_order_relaxed), g_wasm_gcm_init_calls.load(std::memory_order_relaxed),
			g_wasm_rsx_context_stage.load(std::memory_order_relaxed), g_wasm_rsx_context_result.load(std::memory_order_relaxed), g_wasm_rsx_context_addr.load(std::memory_order_relaxed), g_wasm_rsx_context_thread.load(std::memory_order_relaxed), g_wasm_rsx_context_calls.load(std::memory_order_relaxed),
			g_wasm_game_data_stage.load(std::memory_order_relaxed), g_wasm_game_data_type.load(std::memory_order_relaxed), g_wasm_game_data_result.load(std::memory_order_relaxed), g_wasm_game_data_calls.load(std::memory_order_relaxed),
			g_wasm_lv2_timeout_queued.load(std::memory_order_relaxed), g_wasm_lv2_timeout_fired.load(std::memory_order_relaxed), g_wasm_lv2_timeout_thread.load(std::memory_order_relaxed),
			g_wasm_lv2_sleep_stage.load(std::memory_order_relaxed), g_wasm_lv2_sleep_timeout.load(std::memory_order_relaxed), g_wasm_lv2_sleep_thread.load(std::memory_order_relaxed),
			g_wasm_lv2_wait_stage.load(std::memory_order_relaxed), g_wasm_lv2_wait_requested.load(std::memory_order_relaxed), g_wasm_lv2_wait_passed.load(std::memory_order_relaxed), g_wasm_lv2_wait_attempts.load(std::memory_order_relaxed),
#else
			0u, 0u, 0u, 0ull, 0ull, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
#endif
			g_boot_heap0_dispatch_cia.load(std::memory_order_relaxed), g_boot_heap0_dispatch_number.load(std::memory_order_relaxed), g_boot_heap0_dispatch_tid.load(std::memory_order_relaxed), g_boot_heap0_dispatch_ppc.load(std::memory_order_relaxed), g_boot_heap0_dispatch_prev.load(std::memory_order_relaxed), g_boot_heap0_dispatch_block.load(std::memory_order_relaxed), static_cast<u32>(reinterpret_cast<std::uintptr_t>(vm::g_base_addr)),
			cia,
			g_boot_main_ppu_opcode.load(std::memory_order_relaxed),
			g_boot_main_ppu_lr.load(std::memory_order_relaxed),
			r3, r3_first, r3_wait,
			g_boot_main_ppu_r4.load(std::memory_order_relaxed), g_boot_main_ppu_r5.load(std::memory_order_relaxed),
			g_boot_main_ppu_r11.load(std::memory_order_relaxed), r31,
			vm::check_addr(r31, vm::page_readable) ? reinterpret_cast<be_t<u32>*>(vm::base(r31))->value() : 0,
			vm::check_addr(r31 + 0x6c, vm::page_readable) ? reinterpret_cast<be_t<u32>*>(vm::base(r31 + 0x6c))->value() : 0,
			vm::check_addr(r31 + 0x78, vm::page_readable) ? reinterpret_cast<be_t<u32>*>(vm::base(r31 + 0x78))->value() : 0);
		const u32 join_target_id = g_boot_main_ppu_join_target.load(std::memory_order_relaxed);
		if (join_target_id)
		{
			if (auto* join_target = idm::check_unlocked<named_thread<ppu_thread>>(join_target_id))
			{
				char join_diag[128]{};
				std::snprintf(join_diag, sizeof(join_diag), " join=%x>%x targetPc=%x state=%x entry=%x joiner=%x",
					g_boot_main_ppu_join_caller.load(std::memory_order_relaxed), join_target_id,
					join_target->get_pc(), static_cast<u32>(+join_target->state.load()),
					static_cast<u32>(join_target->entry_func.addr), static_cast<u32>(join_target->joiner.load()));
				if (used < sizeof(state))
				{
					used += std::snprintf(state + used, sizeof(state) - used, "%s", join_diag);
				}
			}
			else
			{
				if (used < sizeof(state))
				{
					used += std::snprintf(state + used, sizeof(state) - used, " join=%x>%x target=absent",
						g_boot_main_ppu_join_caller.load(std::memory_order_relaxed), join_target_id);
				}
			}
		}
		for (int offset = -64; offset <= 32 && used + 16 < sizeof(state); offset += 4)
		{
			const std::uint32_t addr = cia + static_cast<std::uint32_t>(offset);
			const std::uint32_t word = vm::check_addr(addr, vm::page_executable)
				? reinterpret_cast<be_t<u32>*>(vm::base(addr))->value() : 0;
			const int written = std::snprintf(state + used, sizeof(state) - used, "%s%+d:%08x", offset == -16 ? "" : " ", offset, word);
			if (written < 0) break;
			used += static_cast<std::size_t>(written);
		}
		if (r3 < 0xfffffff0u)
		{
			for (u32 offset = 4; offset <= 14 && used + 16 < sizeof(state); offset += 2)
			{
				const u16 word = vm::check_addr(r3 + offset, vm::page_readable)
					? reinterpret_cast<be_t<u16>*>(vm::base(r3 + offset))->value() : 0;
				const int written = std::snprintf(state + used, sizeof(state) - used, " r3+%x=%04x", offset, word);
				if (written < 0) break;
				used += static_cast<std::size_t>(written);
			}
		}
		if (lr >= 16 && lr < 0x60000000u)
		{
			for (s32 offset = -16; offset <= 16 && used + 20 < sizeof(state); offset += 4)
			{
				const u32 addr = lr + static_cast<u32>(offset);
				const u32 word = vm::check_addr(addr, vm::page_executable)
					? reinterpret_cast<be_t<u32>*>(vm::base(addr))->value() : 0;
				const int written = std::snprintf(state + used, sizeof(state) - used, " lr%+d:%08x", offset, word);
				if (written < 0) break;
				used += static_cast<std::size_t>(written);
			}
		}
		std::snprintf(state + std::min(used, sizeof(state) - 2), 2, "]");
		used = std::min(used + 1, sizeof(state) - 1);
		std::snprintf(state + used, sizeof(state) - used, " stack r1=0x%x", r1);
		used = std::strlen(state);
		u32 frame = r1;
		for (u32 depth = 0; depth < 12 && frame; depth++)
		{
			const u32 address = frame;
			if (address > 0xfffffff0u || !vm::check_addr(address, vm::page_readable) || !vm::check_addr(address + 16, vm::page_readable)) break;
			const u32 next = reinterpret_cast<be_t<u32>*>(vm::base(address))->value();
			const u64 saved_lr = reinterpret_cast<be_t<u64>*>(vm::base(address + 16))->value();
			const int written = std::snprintf(state + used, sizeof(state) - used, " [0x%x:bc=0x%x,lr=0x%llx]", address, next, static_cast<unsigned long long>(saved_lr));
			if (written < 0 || static_cast<std::size_t>(written) >= sizeof(state) - used) break;
			used += static_cast<std::size_t>(written);
			if (next <= address || next - address > 0x100000u) break;
			frame = next;
		}
		if (auto* main_ppu = idm::check_unlocked<named_thread<ppu_thread>>(0x01000000u))
		{
			const int written = std::snprintf(state + std::min(std::strlen(state), sizeof(state) - 1),
				sizeof(state) - std::min(std::strlen(state), sizeof(state) - 1),
				" mainThread[id=%x pc=%x state=%x entry=%x worker=%x q=%u notify=%u]", main_ppu->id, main_ppu->get_pc(),
				static_cast<u32>(+main_ppu->state.load()), static_cast<u32>(+main_ppu->entry_func.addr),
				g_boot_main_worker_stage.load(std::memory_order_relaxed), main_ppu->cmd_queue.size(),
				main_ppu->cmd_notify.load());
			(void)written;
		}
		used = std::strlen(state);
		std::snprintf(state + used, sizeof(state) - used,
			" commands[p=%u/l=%u/r=%u/w=%u last=%08x n=%u]",
			g_boot_main_cmd_pushes.load(std::memory_order_relaxed),
			g_boot_main_cmd_lists.load(std::memory_order_relaxed),
			g_boot_main_cmd_reads.load(std::memory_order_relaxed),
			g_boot_main_cmd_waits.load(std::memory_order_relaxed),
			g_boot_main_cmd_last.load(std::memory_order_relaxed),
			g_boot_main_cmd_last_list_size.load(std::memory_order_relaxed));
		return state;
	}
	std::string getBootPpuThreads()
	{
		char state[4096]{};
		const u32 flag_addr = g_boot_wait_flag_addr.load(std::memory_order_relaxed);
		const u32 expected_addr = g_boot_wait_expected_addr.load(std::memory_order_relaxed);
		const u32 flag_value = vm::check_addr(flag_addr, vm::page_readable)
			? reinterpret_cast<be_t<u32>*>(vm::base(flag_addr))->value() : 0;
		const u32 expected_value = vm::check_addr(expected_addr, vm::page_readable)
			? reinterpret_cast<be_t<u32>*>(vm::base(expected_addr))->value() : 0;
		std::size_t used = std::snprintf(state, sizeof(state), "probe 0x%x=%x/0x%x=%x writes=%u last[k%u tid%x pc%x 0x%x=%x]", flag_addr, flag_value, expected_addr, expected_value,
			g_boot_wait_store_count.load(std::memory_order_relaxed),
			g_boot_wait_store_kind.load(std::memory_order_relaxed),
			g_boot_wait_store_thread.load(std::memory_order_relaxed),
			g_boot_wait_store_cia.load(std::memory_order_relaxed),
			g_boot_wait_store_addr.load(std::memory_order_relaxed),
			g_boot_wait_store_value.load(std::memory_order_relaxed));
		const int spurs_written = std::snprintf(state + used, sizeof(state) - used,
			" spurs@%x handler=SpursHdlr0#%x pc=%x lr=%x f=%x hf=%x run=%08x ready=%08x:%u sig=%x/%x tg=%x:%u/%u spu=%x,%x,%x,%x,%x,%x,%x,%x",
			g_boot_spurs_addr.load(std::memory_order_relaxed),
			g_boot_spurs_handler_id.load(std::memory_order_relaxed), g_boot_spurs_handler_pc.load(std::memory_order_relaxed),
			g_boot_spurs_handler_lr.load(std::memory_order_relaxed), g_boot_spurs_flags.load(std::memory_order_relaxed),
			g_boot_spurs_handler_flags.load(std::memory_order_relaxed), g_boot_spurs_runnable_mask.load(std::memory_order_relaxed),
			g_boot_spurs_ready_mask.load(std::memory_order_relaxed), g_boot_spurs_ready_total.load(std::memory_order_relaxed),
			g_boot_spurs_signal1.load(std::memory_order_relaxed), g_boot_spurs_signal2.load(std::memory_order_relaxed),
			g_boot_spurs_group_id.load(std::memory_order_relaxed), g_boot_spurs_group_state.load(std::memory_order_relaxed),
			g_boot_spurs_group_running.load(std::memory_order_relaxed),
			g_boot_spurs_spu_id[0].load(std::memory_order_relaxed), g_boot_spurs_spu_id[1].load(std::memory_order_relaxed),
			g_boot_spurs_spu_id[2].load(std::memory_order_relaxed), g_boot_spurs_spu_id[3].load(std::memory_order_relaxed),
			g_boot_spurs_spu_id[4].load(std::memory_order_relaxed), g_boot_spurs_spu_id[5].load(std::memory_order_relaxed),
			g_boot_spurs_spu_id[6].load(std::memory_order_relaxed), g_boot_spurs_spu_id[7].load(std::memory_order_relaxed));
		if (spurs_written > 0 && static_cast<std::size_t>(spurs_written) < sizeof(state) - used)
			used += static_cast<std::size_t>(spurs_written);
		for (u32 i = 0; i < 16; i++)
		{
			const u32 diag = g_boot_spurs_workload_diag[i].load(std::memory_order_relaxed);
			const u32 signal = g_boot_spurs_signal1.load(std::memory_order_relaxed) & (0x8000u >> i);
			const int written = std::snprintf(state + used, sizeof(state) - used, " w%u:s%u/m%x/r%u/p%x/q%u", i,
				diag & 0xffu, (diag >> 8) & 0xffu, (diag >> 16) & 0xffu, diag >> 24, signal ? 1u : 0u);
			if (written < 0 || static_cast<std::size_t>(written) >= sizeof(state) - used) break;
			used += static_cast<std::size_t>(written);
		}
	static std::chrono::steady_clock::time_point next_live_sample{};
	static std::string live_snapshot;
	const auto now = std::chrono::steady_clock::now();
	if (now >= next_live_sample)
	{
		next_live_sample = now + std::chrono::milliseconds(250);
		live_snapshot.clear();
		{
			char lv2diag[768]{};
			const auto* p0 = lv2_obj::get_running_ppu(0);
			const auto* p1 = lv2_obj::get_running_ppu(1);
			const auto* p2 = lv2_obj::get_running_ppu(2);
			auto* wab = WebAudioBackend::active();
			const uint32_t audFrames = wab ? wab->delivered_frames()->load(std::memory_order_relaxed) : 0u;
			if (const int c = g_wasm_clocks_override.load(std::memory_order_relaxed); c >= 1 && g_cfg.core.clocks_scale.get() != c)
			{
				g_cfg.core.clocks_scale.set(c);
			}
			if (const int v = g_wasm_vblank_override.load(std::memory_order_relaxed); v >= 1 && g_cfg.video.vblank_rate.get() != v)
			{
				g_cfg.video.vblank_rate.set(v);
			}
			const unsigned long long pjitExecs = static_cast<unsigned long long>(ppu_wasm_jit::get_exec_count());
			const unsigned long long pjitMisses = static_cast<unsigned long long>(ppu_wasm_jit::get_miss_count());
			const unsigned long long pjitTotal = pjitExecs + pjitMisses;
			const unsigned pjitHitPct = pjitTotal > 0 ? static_cast<unsigned>((pjitExecs * 100ull) / pjitTotal) : 0u;
			std::snprintf(lv2diag, sizeof(lv2diag), " lv2[q=%x>%x>%x flips=%llu cf=%u clk=%d/%d pad(%u/%u %x/%x) aud=%u sjit=%llu/%llu/%llu pjit=%llu/%llu/%llu/%u%% rsx(d=%llu c=%llu cmd=%u prim=%u v=%u %ux%u clr=%08x) fs(#%u err=%x %s) evq9(s=%u c=%u l=%u id=%x t=%llu) tty(#%u %s)]",
				p0 ? p0->id : 0u, p1 ? p1->id : 0u, p2 ? p2->id : 0u,
				static_cast<unsigned long long>(g_webgpu_flip_count.load(std::memory_order_relaxed)),
				g_webgpu_content_frames.load(std::memory_order_relaxed),
				static_cast<int>(g_cfg.core.clocks_scale.get()),
				static_cast<int>(g_cfg.video.vblank_rate.get()),
				g_wasm_pad_get_ok.load(std::memory_order_relaxed),
				g_wasm_pad_get_nd.load(std::memory_order_relaxed),
				g_wasm_pad_digital1.load(std::memory_order_relaxed),
				g_wasm_pad_digital2.load(std::memory_order_relaxed),
				audFrames,
				static_cast<unsigned long long>(spu_wasm_jit::get_compiled_count()),
				static_cast<unsigned long long>(spu_wasm_jit::get_exec_count()),
				static_cast<unsigned long long>(spu_wasm_jit::get_fail_count()),
				static_cast<unsigned long long>(ppu_wasm_jit::get_compiled_count()),
				pjitExecs,
				static_cast<unsigned long long>(ppu_wasm_jit::get_fail_count()),
				pjitHitPct,
				static_cast<unsigned long long>(g_webgpu_draw_count.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(g_webgpu_clear_count.load(std::memory_order_relaxed)),
				g_webgpu_last_cmd.load(std::memory_order_relaxed),
				g_webgpu_last_prim.load(std::memory_order_relaxed),
				g_webgpu_last_verts.load(std::memory_order_relaxed),
				g_webgpu_last_surf_w.load(std::memory_order_relaxed),
				g_webgpu_last_surf_h.load(std::memory_order_relaxed),
				g_webgpu_clear_color.load(std::memory_order_relaxed),
				g_boot_fs_open_count.load(std::memory_order_relaxed),
				g_boot_fs_last_err.load(std::memory_order_relaxed),
				g_boot_last_fs_path,
				g_boot_evq9_stage.load(std::memory_order_relaxed),
				g_boot_evq9_calls.load(std::memory_order_relaxed),
				g_boot_evq9_loops.load(std::memory_order_relaxed),
				g_boot_evq9_id.load(std::memory_order_relaxed),
				static_cast<unsigned long long>(g_boot_evq9_timeout.load(std::memory_order_relaxed)),
				g_boot_tty_count.load(std::memory_order_relaxed),
				g_boot_last_tty);
			live_snapshot += lv2diag;
		}
		if (g_webgpu_frame_diag[0])
		{
			live_snapshot += " ";
			live_snapshot += g_webgpu_frame_diag;
		}
		for (u32 i = 0; i < 24; i++)
		{
			if (auto* ppu = idm::check_unlocked<named_thread<ppu_thread>>(0x01000000u + i))
			{
				const char* cur_fn = ppu->current_function ? ppu->current_function : "-";
				const char* last_fn = ppu->last_function ? ppu->last_function : "-";
				const u32 pc = ppu->get_pc();
				const u32 lr32 = static_cast<u32>(ppu->lr) & ~3u;
				char diag[256]{};
				std::snprintf(diag, sizeof(diag), " PPU#%u st=%x a=%u pc=%x lr=%x r11=%u q=%u n=%u fn=%s(%s)",
					i, static_cast<u32>(+ppu->state.load()), ppu->ack_suspend ? 1u : 0u, pc,
					lr32, static_cast<u32>(ppu->gpr[11]),
					ppu->cmd_queue.size(), ppu->cmd_notify.load(), cur_fn, last_fn);
				live_snapshot += diag;
			}
		}
		for (u32 i = 0; i < 16; i++)
		{
			if (auto* spu = idm::check_unlocked<named_thread<spu_thread>>(0x02000000u + i))
			{
				char diag[128]{};
				std::snprintf(diag, sizeof(diag), " SPU#%u st=%x pc=%x",
					i, static_cast<u32>(+spu->state.load()), spu->pc);
				live_snapshot += diag;
			}
		}
		const u32 handler_id = g_boot_spurs_handler_id.load(std::memory_order_relaxed);
		if (auto* handler = handler_id ? idm::check_unlocked<named_thread<ppu_thread>>(handler_id) : nullptr)
		{
			const auto name = handler->ppu_tname.load();
			char diag[256]{};
			std::snprintf(diag, sizeof(diag), " livePpu#%x:%s pc=%x lr=%x e=%x/t=%x st=%x", handler_id,
				name ? name->c_str() : "?", handler->get_pc(), static_cast<u32>(handler->lr),
				static_cast<u32>(+handler->entry_func.addr), static_cast<u32>(+handler->entry_func.rtoc),
				static_cast<u32>(+handler->state.load()));
			live_snapshot += diag;
		}
		for (u32 i = 0; i < 8; i++)
		{
			const u32 spu_id = g_boot_spurs_spu_id[i].load(std::memory_order_relaxed);
			if (!spu_id) continue;
			if (auto* spu = idm::check_unlocked<named_thread<spu_thread>>(spu_id))
			{
				const u32 pc = spu->pc;
				const u32 opcode = pc <= SPU_LS_SIZE - sizeof(u32) && !(pc & 3)
					? reinterpret_cast<const be_t<u32>*>(spu->ls + pc)->value() : 0;
				const auto name = spu->spu_tname.load();
				char diag[256]{};
				std::snprintf(diag, sizeof(diag), " liveSpu%u#%x:%s pc=%x st=%x op=%08x", i, spu_id,
					name ? name->c_str() : "?", pc, static_cast<u32>(+spu->state.load()), opcode);
				live_snapshot += diag;
			}
		}
	}
	if (!live_snapshot.empty() && used < sizeof(state) - 1)
	{
		const int written = std::snprintf(state + used, sizeof(state) - used, "%s", live_snapshot.c_str());
		if (written > 0 && static_cast<std::size_t>(written) < sizeof(state) - used)
			used += static_cast<std::size_t>(written);
	}
		for (std::uint32_t i = 0; i < 16; ++i)
		{
			const auto cia = g_boot_ppu_thread_pc[i].load(std::memory_order_relaxed);
			const auto created = g_boot_ppu_thread_created[i].load(std::memory_order_relaxed);
			const auto started = g_boot_ppu_thread_started[i].load(std::memory_order_relaxed);
			const auto entry = g_boot_ppu_thread_entry[i].load(std::memory_order_relaxed);
			const auto toc = g_boot_ppu_thread_toc[i].load(std::memory_order_relaxed);
			const auto creator = g_boot_ppu_thread_creator[i].load(std::memory_order_relaxed);
			const auto create_cia = g_boot_ppu_thread_create_cia[i].load(std::memory_order_relaxed);
			const auto create_lr = g_boot_ppu_thread_create_lr[i].load(std::memory_order_relaxed);
			const auto arg = g_boot_ppu_thread_arg[i].load(std::memory_order_relaxed);
			if (!created && !started && !cia) continue;
			const auto hle_base = g_fxo->is_init<ppu_function_manager>() ? g_fxo->get<ppu_function_manager>().addr : 0;
			const u32 fn_index = hle_base && entry >= hle_base ? (entry - hle_base) / 8 : 0xffffffffu;
			const char* fn_name = fn_index < g_ppu_function_names.size() && !g_ppu_function_names[fn_index].empty()
				? g_ppu_function_names[fn_index].c_str() : "?";
			const auto instruction = [cia](u32 offset)
			{
				const u32 address = cia + offset;
				return vm::check_addr(address, vm::page_executable)
					? reinterpret_cast<be_t<u32>*>(vm::base(address))->value() : 0u;
			};
			const int written = std::snprintf(state + used, sizeof(state) - used, "%s%x:c%u/s%u@0x%x[%08x,%08x,%08x,%08x] lr=%x r3=%x r4=%x r31=%x e=%x/t=%x[%s] from=%x@%x/lr%x arg=%x", used ? " " : "", i, created, started, cia,
				instruction(0), instruction(4), instruction(8), instruction(12),
				g_boot_ppu_thread_lr[i].load(std::memory_order_relaxed),
				g_boot_ppu_thread_r3[i].load(std::memory_order_relaxed),
				g_boot_ppu_thread_r4[i].load(std::memory_order_relaxed),
				g_boot_ppu_thread_r31[i].load(std::memory_order_relaxed), entry, toc, fn_name, creator, create_cia, create_lr, arg);
			if (written < 0 || static_cast<std::size_t>(written) >= sizeof(state) - used) break;
			used += static_cast<std::size_t>(written);
		}
		return state;
	}
	void pause()       { if (g_virtualMachine) g_virtualMachine->Pause();  }
	void resume()      { if (g_virtualMachine) g_virtualMachine->Resume(); }
	void stop()        { if (g_virtualMachine) g_virtualMachine->Stop();   }
	int  getFrames()   { return g_frameCount; }
	void clearStats()  { g_frameCount = 0; }
	// Game-render signal for the JS loading gauge: the RSX flip count stays 0 all
	// through boot and goes non-zero only once the game presents its first real
	// frame (getFrames can't be used for this — it also counts boot keep-alives).
	int  getFlipCount()
	{
#ifdef HAS_WEBGPU
		return static_cast<int>(g_webgpu_flip_count.load(std::memory_order_relaxed));
#else
		return 0;
#endif
	}
	// Counts guest-content frames, excluding startup-only renderer keep-alives.
	// The browser uses this to keep the loading overlay up through the video fallback.
	int  getContentFrames()
	{
#ifdef HAS_WEBGPU
		return static_cast<int>(g_webgpu_content_frames.load(std::memory_order_relaxed));
#else
		return 0;
#endif
	}
	// Compile time of this wasm — shown in the UI so the user can tell at a glance
	// whether their browser loaded the freshly-built (flash-fixed) wasm or a stale one.
	std::string getBuildTag() { return std::string(__DATE__ " " __TIME__); }
	void setResolution(int w, int h)
	{
		g_renderWidth = w;
		g_renderHeight = h;
#ifdef HAS_WEBGPU
		if (g_gsHandler) { g_gsHandler->SetPresentationParams(w, h); g_gsHandler->ConfigureSurface(); }
#endif
	}
	void setFrameskip(int n) { g_frameskip = n; }
	void setMinDrawIntervalMs(int n) { g_minDrawIntervalMs = n; }
	void setMaxTextureUploadsPerFrame(int n) { g_maxTextureUploadsPerFrame = n; }
	long getLastSleepMicroseconds() { return g_lastSleepMicroseconds; }
}

extern void setWasmGamepadState(uint32_t d1, uint32_t d2, uint32_t lx, uint32_t ly, uint32_t rx, uint32_t ry);

namespace
{
	void setGamepadState(uint32_t d1, uint32_t d2, uint32_t lx, uint32_t ly, uint32_t rx, uint32_t ry)
	{
		setWasmGamepadState(d1, d2, lx, ly, rx, ry);
	}
}

EMSCRIPTEN_BINDINGS(rpcs3_js_module)
{
	emscripten::function("setClockConfig", &setClockConfig);
	emscripten::function("setJitEnabled", &setJitEnabled);
	emscripten::function("getJitCounters", &getJitCounters);
	emscripten::function("sampleHotThreads", &sampleHotThreads);
	emscripten::function("setPerfTelemetryEnabled", &setPerfTelemetryEnabled);
	emscripten::function("getPerfStats", &getPerfStats);
	emscripten::function("bootElf",                 &bootElf);
	emscripten::function("bootDiscImage",           &bootDiscImage);
	emscripten::function("setDiscImageSize",        &setDiscImageSize);
	emscripten::function("getDiscReadMailboxAddress", &getDiscReadMailboxAddress);
	emscripten::function("bootXmb",                 &bootXmb);
	emscripten::function("installFirmware",          &installFirmware);
	emscripten::function("getFirmwareInstallStatus",  &getFirmwareInstallStatus);
	emscripten::function("getBootProgress",            &getBootProgress);
	emscripten::function("getBootDetail",              &getBootDetail);
	emscripten::function("getBootMainPpuCia",          &getBootMainPpuCia);
	emscripten::function("getBootMainPpuState",        &getBootMainPpuState);
	emscripten::function("getBootPpuThreads",          &getBootPpuThreads);
	emscripten::function("pause",                   &pause);
	emscripten::function("resume",                  &resume);
	emscripten::function("stop",                    &stop);
	emscripten::function("getFrames",               &getFrames);
	emscripten::function("getFlipCount",            &getFlipCount);
	emscripten::function("getContentFrames",        &getContentFrames);
	emscripten::function("getBuildTag",             &getBuildTag);
	emscripten::function("clearStats",              &clearStats);
	emscripten::function("setResolution",           &setResolution);
	emscripten::function("setFrameskip",            &setFrameskip);
	emscripten::function("setMinDrawIntervalMs",    &setMinDrawIntervalMs);
	emscripten::function("setMaxTextureUploadsPerFrame", &setMaxTextureUploadsPerFrame);
	emscripten::function("getLastSleepMicroseconds", &getLastSleepMicroseconds);
	emscripten::function("setGamepadState",          &setGamepadState);
	emscripten::function("setKeyboardState",          &setKeyboardState);
	emscripten::function("clearKeyboardState",         &clearKeyboardState);
#ifdef HAS_WEBGPU
	emscripten::function("initVmWebGPU",            &initVmWebGPU);
	emscripten::function("recreateWebGPUDevice",    &recreateWebGPUDevice);
#endif
	emscripten::function("initVm",                  &initVm);
}
