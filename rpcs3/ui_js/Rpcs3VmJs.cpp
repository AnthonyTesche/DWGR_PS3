#include "Rpcs3VmJs.h"

#include <cstdio>
#include <cstdint>
#include <thread>
#include <set>
#include <string>
#include <atomic>
#include <algorithm>

#ifdef __EMSCRIPTEN__
#include <emscripten/threading.h>
#endif

#include "JsDiscBridge.h"

// Implementation mirrors rpcs3qt/main_window.cpp's bootIsoAct → BootISO →
// Boot chain, minus the Qt dialog / gui_settings persistence. The chain is:
//
//   1. main_window::BootISO()                       ← user action
//        ↓
//   2. main_window::Boot(path, "", true, true)      ← shared boot driver
//        ↓
//        ├── Emu.IsBootingRestricted() guard         (skipped in browser — no nested boots)
//        ├── m_gui_settings GetBootConfirmation       (skipped — no Qt dialog)
//        ├── Emu.GracefulShutdown(false)              ← we log this
//        ├── m_game_list_frame->GetConfigDatabase()   (skipped — no game list cache)
//        ├── Emu.BootGame(path, title_id, direct, ...) ← we log this
//        └── (success) AddRecentAction (skipped — no recent-list UI)
//
// In a full integration build, the printf statements below are replaced
// with the real Emu.* calls. For the POC the stubs let the JS side observe
// the same lifecycle (status transitions, [Rpcs3VmJs] BootDiscImage prints)
// so the React UI and the screenshot pipeline already work against the
// shape of the real flow.

#ifdef HAS_EMUCORE
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/system_config_types.h"
#include "Emu/vfs_config.h"
#include "Utilities/File.h"
#include "Crypto/key_vault.h"
#include "Crypto/unself.h"
#include "Loader/PUP.h"
#include "Emu/Io/Null/null_music_handler.h"
#include "Loader/TAR.h"
#include "JsDiscFile.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/Null/NullGSRender.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/Audio/Null/NullAudioBackend.h"
#include "Input/pad_thread.h"
#include "WebGPUGSRender.h"
#include "util/fixed_typemap.hpp"
#include "Emu/Io/Null/NullKeyboardHandler.h"
#include "Emu/Io/Null/NullMouseHandler.h"
#include "Emu/Cell/Modules/cellSaveData.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "util/video_source.h"

namespace fs {
	extern std::unique_ptr<file_base> (*g_emscripten_open_disc_file)();
}
extern std::string g_booted_disc_path;
std::atomic<int> g_firmware_install_status{0};
std::atomic<int> g_boot_progress{0};
std::atomic<u32> g_boot_main_ppu_cia{0};
std::atomic<u32> g_boot_main_ppu_opcode{0};
std::atomic<u32> g_boot_main_ppu_lr{0};
std::atomic<u32> g_boot_main_ppu_r3{0};
std::atomic<u32> g_boot_main_ppu_r4{0};
std::atomic<u32> g_boot_main_ppu_r5{0};
std::atomic<u32> g_boot_main_ppu_r31{0};
std::atomic<u32> g_boot_main_ppu_r11{0};
std::atomic<u32> g_boot_main_ppu_r1{0};
std::atomic<u32> g_boot_main_ppu_join_caller{0};
std::atomic<u32> g_boot_main_ppu_join_target{0};
std::atomic<u32> g_wasm_texture_write_counter{0};
std::atomic<u32> g_wasm_texture_write_seq[48]{};
std::atomic<u32> g_boot_main_ppu_samples{0};
std::atomic<u32> g_boot_main_scan_count{0};
std::atomic<u32> g_boot_main_scan_r3{0};
std::atomic<u32> g_boot_main_branch_count{0};
std::atomic<u32> g_boot_main_branch_site{0};
std::atomic<u32> g_boot_main_branch_target{0};
std::atomic<u32> g_boot_heap0_first_pc{0};
std::atomic<u32> g_boot_heap0_first_addr{0};
std::atomic<u32> g_boot_heap0_first_tid{0};
std::atomic<u32> g_boot_heap0_first_value{0};
std::atomic<u32> g_boot_heap0_first_linear{0};
std::atomic<u32> g_boot_main_wasm_stack_free{0};
std::atomic<u32> g_boot_heap0_dispatch_cia{0};
std::atomic<u32> g_boot_heap0_dispatch_ppc{0};
std::atomic<u32> g_boot_heap0_dispatch_prev{0};
std::atomic<u32> g_boot_heap0_dispatch_block{0};
std::atomic<u32> g_boot_heap0_dispatch_tid{0};
std::atomic<u32> g_boot_heap0_dispatch_number{0};
std::atomic<u32> g_boot_heap0_dispatch_r1{0};
std::atomic<u32> g_boot_heap0_dispatch_r2{0};
std::atomic<u32> g_boot_heap0_dispatch_r5{0};
std::atomic<u32> g_boot_heap0_dispatch_r7{0};
std::atomic<u32> g_boot_main_cmd_pushes{0};
std::atomic<u32> g_boot_main_cmd_lists{0};
std::atomic<u32> g_boot_main_cmd_reads{0};
std::atomic<u32> g_boot_main_cmd_waits{0};
std::atomic<u32> g_boot_main_cmd_last{0};
std::atomic<u32> g_boot_main_cmd_last_list_size{0};
std::atomic<u32> g_boot_main_worker_stage{0};
std::atomic<u32> g_boot_ppu_thread_pc[16]{};
std::atomic<u32> g_boot_ppu_thread_created[16]{};
std::atomic<u32> g_boot_ppu_thread_started[16]{};
std::atomic<u32> g_boot_ppu_thread_entry[16]{};
std::atomic<u32> g_boot_ppu_thread_toc[16]{};
std::atomic<u32> g_boot_ppu_thread_creator[16]{};
std::atomic<u32> g_boot_ppu_thread_create_cia[16]{};
std::atomic<u32> g_boot_ppu_thread_create_lr[16]{};
std::atomic<u32> g_boot_ppu_thread_arg[16]{};
std::atomic<u32> g_boot_ppu_thread_lr[16]{};
std::atomic<u32> g_boot_ppu_thread_r3[16]{};
std::atomic<u32> g_boot_ppu_thread_r4[16]{};
std::atomic<u32> g_boot_ppu_thread_r31[16]{};
std::atomic<u32> g_boot_wait_flag_addr{0};
std::atomic<u32> g_boot_wait_expected_addr{0};
std::atomic<u32> g_boot_wait_store_count{0};
std::atomic<u32> g_boot_wait_store_addr{0};
std::atomic<u32> g_boot_wait_store_value{0};
std::atomic<u32> g_boot_wait_store_cia{0};
std::atomic<u32> g_boot_wait_store_thread{0};
std::atomic<u32> g_boot_wait_store_kind{0};
std::atomic<u32> g_boot_spurs_addr{0};
std::atomic<u32> g_boot_spurs_handler_id{0};
std::atomic<u32> g_boot_spurs_handler_pc{0};
std::atomic<u32> g_boot_spurs_handler_lr{0};
std::atomic<u32> g_boot_spurs_flags{0};
std::atomic<u32> g_boot_spurs_handler_flags{0};
std::atomic<u32> g_boot_spurs_runnable_mask{0};
std::atomic<u32> g_boot_spurs_ready_mask{0};
std::atomic<u32> g_boot_spurs_ready_total{0};
std::atomic<u32> g_boot_spurs_signal1{0};
std::atomic<u32> g_boot_spurs_signal2{0};
std::atomic<u32> g_boot_spurs_group_id{0};
std::atomic<u32> g_boot_spurs_group_state{0xffffffffu};
std::atomic<u32> g_boot_spurs_group_running{0};
std::atomic<u32> g_boot_spurs_spu_id[8]{};
std::atomic<u32> g_boot_spurs_workload_diag[16]{};
char g_boot_detail[256]{};
std::atomic<int> g_boot_failure_status{0};
char g_boot_failure_detail[256]{};

extern "C" void emcc_set_boot_failure_detail(const char* detail)
{
	if (!detail)
	{
		return;
	}
	const auto length = std::min(std::strlen(detail), sizeof(g_boot_failure_detail) - 1);
	std::memcpy(g_boot_failure_detail, detail, length);
	g_boot_failure_detail[length] = '\0';
	g_boot_failure_status.store(1, std::memory_order_release);
}
std::atomic<bool> g_skip_first_load_init{true};
std::atomic<uint64_t> g_browser_disc_size{0};

#include "util/logs.hpp"

struct JseConsoleLogListener final : logs::listener
{
	void log(u64 /*stamp*/, const logs::message& msg, std::string_view prefix, std::string_view text) override
	{
		// Console callbacks from pthreads can block the emu worker while the
		// browser main runtime is busy in the event loop. Keep browser logs on
		// the main runtime thread; atomic boot progress carries worker state.
#ifdef __EMSCRIPTEN__
		if (!emscripten_is_main_runtime_thread())
		{
			return;
		}
#endif
		// Drop low-severity spam (notice/trace) on wasm. The early-boot
		// ppu_loader import/export flood is THOUSANDS of notice logs, each
		// costing a slow emscripten->console->CDP round-trip that throttles
		// the boot AND bloats the headless renderer (a prime suspect for the
		// flaky ~3.5-8min "Debugger connection closed" before the slow but
		// finite boot reaches its first flip). Keep warning/error/fatal/always.
		if (static_cast<logs::level>(msg) > logs::level::warning)
		{
			// Let the lv2 SYNC channels through (even at trace) to expose the
			// first-flip gate: which object EE RenderLoop / main_thread block on
			// in the post-RESC quiet state. These are low-volume (~hundreds/run).
			const std::string_view ch = msg->name ? msg->name : "";
			if (ch != "sys_semaphore" && ch != "sys_cond" && ch != "sys_lwcond" &&
			    ch != "sys_lwmutex" && ch != "sys_event" && ch != "sys_event_flag" &&
			    ch != "sys_mutex" && ch != "sys_rwlock" &&
			    // DIAG: trace the WorkerThread's HLE block after userinfo (it doesn't
			    // exit, doesn't read data.vfs). Add NP/sysutil/savedata/sysmodule —
			    // suspect an offline NP-manager/sysutil state wait at notice level.
			    ch != "sys_ppu_thread" && ch != "sys_timer" && ch != "sys_fs" &&
			    ch != "cellFs" && ch != "sceNp" && ch != "sceNpManager" &&
			    ch != "cellSysutil" && ch != "cellSaveData" && ch != "cellGame" &&
			    ch != "sys_prx" && ch != "cellSysmodule" &&
			    // prime suspect for the WorkerThread's invisible block: a SPURS task
			    // wait (SPU wall on the loader). Plus cellSync/cellFiber HLE waits.
			    ch != "cellSpurs" && ch != "cellSync" && ch != "cellFiber" &&
			    ch != "cellSpursJq" && ch != "cellSpursTask")
			{
				return;
			}
		}
		std::string ch_name = msg->name ? msg->name : "";
		printf("[%s] %.*s: %.*s\n", ch_name.c_str(), (int)prefix.size(), prefix.data(), (int)text.size(), text.data());
	}
};
static JseConsoleLogListener g_consoleLogListener;

struct InitDiscFileCallback {
	InitDiscFileCallback() {
		setvbuf(stdout, nullptr, _IONBF, 0);
		setvbuf(stderr, nullptr, _IONBF, 0);
		fs::g_emscripten_open_disc_file = []() -> std::unique_ptr<fs::file_base> {
			return std::make_unique<JsDiscFile>();
		};
		logs::listener::add(&g_consoleLogListener);
	}
} g_initDiscFileCallback;
#else
std::atomic<uint64_t> g_browser_disc_size{0};
#endif

CRpcs3VmJs* g_virtualMachine = nullptr;

CRpcs3VmJs::CRpcs3VmJs()
{
	printf("[Rpcs3VmJs] constructed\n");
}

CRpcs3VmJs::~CRpcs3VmJs()
{
	printf("[Rpcs3VmJs] destroyed\n");
}

void CRpcs3VmJs::CreateVM()
{
	printf("[Rpcs3VmJs] CreateVM — registering JIT runtime helpers\n");

#ifdef HAS_EMUCORE
	// Point dev_flash at the MEMFS path where Rpcs3Module.ts preloads
	// firmware .sprx files. Default is "$(EmulatorDir)dev_flash/" which
	// resolves to a config-dir-relative path on host (/home/web_user/
	// .config/rpcs3/dev_flash/ under Emscripten); our preload writes to
	// /dev_flash/ directly to keep the JS-side code simple.
	g_cfg_vfs.dev_flash.from_string("/home/web_user/.config/rpcs3/dev_flash/");

	// "Potato" config — minimize memory + work for the wasm32 POC. The
	// wasm linear-memory hard cap is 4 GiB (MAXIMUM_MEMORY in
	// rpcs3/ui_js/CMakeLists.txt). The vm::g_base_addr reservation
	// already eats 1.5 GiB at static-init; everything else has to fit in
	// the remaining ~2.5 GiB. Trim every knob that costs RAM or CPU.
	g_cfg.core.ppu_decoder.set(ppu_decoder_type::_static);   // No LLVM JIT (doesn't compile under emcc anyway)
	g_cfg.core.spu_decoder.set(spu_decoder_type::_static);   // Same for SPU
	g_cfg.core.llvm_precompilation.set(false);               // Skip per-game LLVM precompile cache
	g_cfg.core.max_spurs_threads.set(2);                     // 2 SPURS SPUs — avoids 6-SPU idle-spin contention while allowing parallel tasks
	// Force libsre.sprx (the SPURS runtime) to LLE. RPCS3's HLE SPURS is removed
	// from this build (no RegisterHleFunction), so the empty stub SPU-kernel image
	// can't actually run — the game's SPURS tasks (cellSpursCreateTask/...) never
	// execute, and main_thread's boot poll waits forever on a task result. Running
	// the real libsre.sprx on the SPU interpreter is the only way to execute them.
	g_cfg.core.libraries_control.set_set([]()
	{
		std::set<std::string> libs;
		libs.emplace("libsre.sprx:lle");
		return libs;
	}());
	// clocks_scale balances two opposing LLE-SPURS failure modes: too HIGH and the
	// slow SPU interpreter misses SPURS init deadlines (PPU-side libspurs assert);
	// too LOW (e.g. the wasm default 1) and the boot is ~100x slower in real time
	// (never reaches a flip before the host memory cap) AND the SPURS kernel's idle
	// timeout fires a premature GROUP_EXIT. 10 = 10x deadline relief + 10x faster
	// boot than scale=1. (Overrides the wasm default of 1 in system_config.h.)
	g_cfg.core.clocks_scale.set(10);
	g_cfg.video.resolution.set(video_resolution::_480p);     // 480p framebuffer (vs 720p default) → smaller textures
	g_cfg.video.frame_limit.set(frame_limit_type::_30);      // 30fps cap — half the work
	g_cfg.video.disable_vertex_cache.set(true);              // Skip vertex cache → smaller GPU buffers
	g_cfg.audio.renderer.set(audio_renderer::null);          // Already null'd via callback; make it explicit
#endif
	// In the full build this is where Emu.SetCallbacks(...) lives,
	// mirroring headless_application::InitializeCallbacks() but with
	// WebGPU-friendly substitutions for init_gs_render / get_gs_frame.
	// See plan-poc-ps3-webgpu.md §2.4 for the threading map (PPU + 6 SPU
	// + RSX + IOP across pthread workers) that has to be set up here.

#ifdef HAS_EMUCORE
	EmuCallbacks callbacks = {};

	callbacks.call_from_main_thread = [](std::function<void()> func, atomic_t<u32>* wake_up)
	{
		func();
		if (wake_up)
		{
			*wake_up = true;
			wake_up->notify_one();
		}
	};
	callbacks.on_run    = [](bool) {};
	callbacks.on_pause  = []() {};
	callbacks.on_resume = []() {};
	callbacks.on_stop   = []() {};
	callbacks.on_ready  = []() {};
	callbacks.on_missing_fw = []() {};
	callbacks.on_emulation_stop_no_response = [](std::shared_ptr<atomic_t<bool>>, int) {};
	callbacks.on_save_state_progress = [](std::shared_ptr<atomic_t<bool>>, stx::shared_ptr<utils::serial>, stx::atomic_ptr<std::string>*, std::shared_ptr<void>) {};
	callbacks.enable_disc_eject  = [](bool) {};
	callbacks.enable_disc_insert = [](bool) {};
	callbacks.try_to_quit = [](bool, std::function<void()>) { return false; };
	callbacks.handle_taskbar_progress = [](s32, s32) {};
	callbacks.init_kb_handler = []()
	{
		ensure(g_fxo->init<KeyboardHandlerBase, NullKeyboardHandler>(Emu.DeserialManager()));
	};
	callbacks.init_mouse_handler = []()
	{
		ensure(g_fxo->init<MouseHandlerBase, NullMouseHandler>(Emu.DeserialManager()));
	};
	callbacks.init_pad_handler = [](std::string_view title_id)
	{
		// Construct the stub pad_thread defined in EmscriptenStubs.cpp.
		// Its ctor publishes itself into pad::g_pad_thread + fills m_pads
		// with disconnected stub Pads so cellPadInit's connect-event loop
		// becomes a no-op. nullptr curthread/curwindow — no Qt main loop
		// in the browser; input goes through InputProviderEmscripten.
		g_fxo->init<named_thread<pad_thread>>(nullptr, nullptr, title_id);
	};
	callbacks.update_emu_settings = []() {};
	callbacks.save_emu_settings = []() {};
	callbacks.close_gs_frame = []() {};
	callbacks.get_gs_frame = []() { return std::unique_ptr<GSFrameBase>(); };
	callbacks.get_camera_handler = []() { return std::shared_ptr<camera_handler_base>(); };
	callbacks.get_music_handler = []() { return std::make_shared<null_music_handler>(); };
	callbacks.init_gs_render = [](utils::serial* ar)
	{
		// wasm32 POC: spawn WebGPUGSRender as the rsx::thread fxo singleton.
		// WebGPUGSRender's end() is still a no-op draw (same as NullGSRender)
		// but its flip() bumps g_webgpu_flip_count so the browser-side
		// GSH_WebGPUJs::Render and Main.cpp's mainLoopTick can observe
		// real RSX presents. The BASE rsx::thread runs the full FIFO pump:
		// it pulls cellGcm commands out of guest memory, decodes them,
		// advances the FIFO pointer, and notifies flip-status back to the
		// PPU. That's the bridge Terraria needs to make progress past
		// cellGcmInit.
		//
		// Phase 7+ will replace end()/flip() with WGSL-translated draws +
		// real framebuffer present, but the rsx::thread plumbing is the
		// same — only the backend changes.
		printf("[Rpcs3VmJs] init_gs_render: spawning WebGPUGSRender (wasm32 POC)\n");
		g_fxo->init<rsx::thread, named_thread<WebGPUGSRender>>(ar);
		printf("[Rpcs3VmJs] init_gs_render: rsx::thread initialized\n");
	};
	callbacks.get_audio = []()
	{
		// MUST be non-null — cell_audio_config::reset() does
		// backend->GetName() without a null check, so returning an empty
		// shared_ptr crashes the cellAudio worker with "RuntimeError: null
		// function" on wasm32. NullAudioBackend is a no-op stub (Close/Play
		// /Pause are bools and GetName returns "Null") — perfect for the
		// browser POC where audio is non-essential.
		return std::shared_ptr<AudioBackend>(std::make_shared<NullAudioBackend>());
	};
	callbacks.get_audio_enumerator = [](u64) { return std::shared_ptr<audio_device_enumerator>(); };
	callbacks.get_msg_dialog = []() { return std::shared_ptr<MsgDialogBase>(); };
	callbacks.get_osk_dialog = []() { return std::shared_ptr<OskDialogBase>(); };
	callbacks.get_save_dialog = []() { return std::unique_ptr<SaveDialogBase>(); };
	callbacks.get_sendmessage_dialog = []() { return std::shared_ptr<SendMessageDialogBase>(); };
	callbacks.get_recvmessage_dialog = []() { return std::shared_ptr<RecvMessageDialogBase>(); };
	callbacks.get_trophy_notification_dialog = []() { return std::unique_ptr<TrophyNotificationBase>(); };
	callbacks.get_localized_string = [](localized_string_id, const char*) { return std::string(); };
	callbacks.get_localized_u32string = [](localized_string_id, const char*) { return std::u32string(); };
	callbacks.get_localized_setting = [](const cfg::_base*, u32) { return std::string(); };
	callbacks.get_photo_path = [](std::string_view) { return std::string(); };
	callbacks.play_sound = [](const std::string&, std::optional<f32>) {};
	callbacks.get_image_info = [](const std::string&, std::string&, s32&, s32&, s32&) { return false; };
	callbacks.get_scaled_image = [](const std::string&, s32, s32, s32&, s32&, u8*, bool) { return false; };
	callbacks.get_font_dirs = []() { return std::vector<std::string>(); };
	callbacks.on_install_pkgs = [](const std::vector<std::string>&) { return false; };
	callbacks.add_breakpoint = [](u32) {};
	callbacks.display_sleep_control_supported = []() { return false; };
	callbacks.enable_display_sleep = [](bool) {};
	callbacks.check_microphone_permissions = []() {};
	callbacks.make_video_source = []() { return std::unique_ptr<video_source>(); };
	callbacks.enable_gamemode = [](bool) {};
	callbacks.get_database_config = [](const std::string&) { return std::string("Core:\n  PPU Threads: 8\n"); };

	Emu.SetCallbacks(std::move(callbacks));

	// Initialize VFS + per-user dirs the same way headless_application
	// does on native. Without this, BootGame later hits null vfs state
	// when it tries to resolve the boot path.
	Emu.Init();
	printf("[Rpcs3VmJs] Emu.Init() returned\n");
#endif
}

void CRpcs3VmJs::Boot(const std::string& path, const std::string& title_id, bool direct)
{
	// Mirrors main_window::Boot — log, GracefulShutdown, then BootGame.
	// gui_log.notice in the Qt build becomes a printf here so the JS side
	// can pattern-match the "Booting..." string for screenshot triggers.
	printf("[Rpcs3VmJs] Boot path='%s' title_id='%s' direct=%d\n",
	       path.c_str(), title_id.c_str(), direct ? 1 : 0);

	const bool needs_shutdown = m_status == Status::Running;
	m_status = Status::Booting;
	g_boot_progress.store(1);

#ifdef HAS_EMUCORE
	std::thread([this, path, title_id, direct, needs_shutdown]() {
		g_boot_progress.store(2);
		if (needs_shutdown)
		{
			Emu.GracefulShutdown(false);
		}
		g_boot_progress.store(3);
		g_boot_progress.store(4);
		// Browser builds currently have no per-game config picker or persistent
		// YAML profile store. Use the global settings loaded by Emu.Init and skip
		// RPCS3's native custom-config filesystem probes during boot.
		const auto error = Emu.BootGame(path, title_id, direct, cfg_mode::database_config);
		if (error != game_boot_result::no_errors)
		{
			g_boot_progress.store(-1);
			m_status = Status::Stopped;
			return;
		}
		g_boot_progress.store(7);
		if (Emu.IsReady())
		{
			Emu.Run(true);
		}
		// BootGame's autostart path leaves us in 'starting' state. On
		// native rpcs3 the RSX thread spawns and calls RunPPU() via
		// CallFromMainThread; since we now wire NullGSRender as the
		// rsx::thread, that callback fires automatically. Don't call
		// RunPPU() here (would race with rsx::thread::on_task and can
		// double-clear stop flags before RSX is ready).
		m_bootPath = Emu.GetBoot();
		m_status = Status::Running;
		// RSX may enter RunPPU while BootGame is returning. Preserve that
		// later milestone instead of overwriting it with the generic ready code.
		int expected_progress = 7;
		g_boot_progress.compare_exchange_strong(expected_progress, 6, std::memory_order_release);
	}).detach();
#else
	// POC scaffold path — emucore not linked. Log the same milestones so
	// downstream code (Stats FPS pill, screenshot triggers, the WebGPU
	// render loop's `if (boot ready)` gate) sees the right state edges.
	printf("[Rpcs3VmJs] [POC] Emu.GracefulShutdown(false) [stub]\n");
	printf("[Rpcs3VmJs] [POC] Emu.BootGame('%s', '%s', %d) [stub]\n",
	       path.c_str(), title_id.c_str(), direct ? 1 : 0);
	m_bootPath = path;
	m_status = Status::Running;
	g_boot_progress.store(6);
#endif
}

void CRpcs3VmJs::BootElf(std::string path)
{
	printf("[Rpcs3VmJs] BootElf('%s')\n", path.c_str());
	Boot(path, "", /*direct=*/true);
}

void CRpcs3VmJs::BootDiscImage(std::string path)
{
	printf("[Rpcs3VmJs] BootDiscImage('%s')\n", path.c_str());

#ifdef HAS_EMUCORE
	g_booted_disc_path = path;
#endif

	// `direct=true` matches main_window::BootISO. The full Boot chain
	// (Emu.BootGame) will resolve the path through iso_device when the
	// file is recognised as a PS3 disc image — see Loader/ISO.cpp's
	// iso_archive::mount + Loader/disc.cpp's get_disc_type.
	Boot(path, "", /*direct=*/true);
}

void CRpcs3VmJs::InstallFirmware(std::string path)
{
#ifdef HAS_EMUCORE
	printf("[Firmware] install request received for '%s'\n", path.c_str());
	int expected = 0;
	if (!g_firmware_install_status.compare_exchange_strong(expected, 1))
	{
		printf("[Firmware] installation already started (status=%d)\n", expected);
		return;
	}

	// Emscripten's MEMFS syscalls proxy to the runtime thread. Keep both file
	// access and PUP parsing on that thread; doing lseek/read from a pthread
	// can wait forever when the runtime is already inside the browser loop.
	fs::file pup_file(path);
	if (!pup_file)
	{
		g_firmware_install_status.store(-1);
		return;
	}

	auto install = [pup_file = std::move(pup_file)]() mutable
	{
		auto fail = [](const char* reason)
		{
			(void)reason;
			g_firmware_install_status.store(-1);
		};

		g_firmware_install_status.store(8);
		pup_object pup(std::move(pup_file));
		g_firmware_install_status.store(9);
		if (pup.operator pup_error() != pup_error::ok)
		{
			fail("PUP validation failed");
			return;
		}

		fs::file update_files_file = pup.get_file(0x300);
		g_firmware_install_status.store(10);
		if (!update_files_file)
		{
			fail("PUP has no update package table");
			return;
		}

		tar_object update_files(update_files_file);
		auto packages = update_files.get_filenames();
		packages.erase(std::remove_if(packages.begin(), packages.end(), [](const std::string& name)
		{
			return !name.starts_with("dev_flash_");
		}), packages.end());
		if (packages.empty())
		{
			fail("PUP contains no dev_flash packages");
			return;
		}

		const std::string dev_flash_path = g_cfg_vfs.get_dev_flash();
		fs::create_path(dev_flash_path);
		// Emu.Init() already mounted /dev_flash during browser startup. Avoid
		// remounting it while the emulator's global VFS is live.

		g_firmware_install_status.store(11);
		for (const auto& package_name : packages)
		{
			auto package_stream = update_files.get_file(package_name);
			if (!package_stream)
			{
				fail("could not read a firmware package");
				return;
			}
			if (package_stream->m_file_handler)
			{
				package_stream->m_file_handler->handle_file_op(*package_stream, 0, package_stream->get_size(umax), nullptr);
			}

			fs::file package_file = fs::make_stream(std::move(package_stream->data));
			SCEDecrypter decrypter(package_file);
			if (!decrypter.LoadHeaders() || !decrypter.LoadMetadata(SCEPKG_ERK, SCEPKG_RIV) || !decrypter.DecryptData())
			{
				fail("RPCS3 could not decode a firmware package");
				return;
			}

			auto package_contents = decrypter.MakeFile();
			if (package_contents.size() < 3 || package_contents[2].size() < 3)
			{
				fail("decoded firmware package is incomplete");
				return;
			}
			tar_object dev_flash_tar(package_contents[2]);
			if (!dev_flash_tar.extract())
			{
				fail("RPCS3 could not extract a firmware package");
				return;
			}
		}

		update_files_file.close();
		g_firmware_install_status.store(2);
		printf("[Firmware] installation complete\n");
	};
	install();
#else
	(void)path;
	printf("[Firmware] emulator core is not linked\n");
#endif
}

int CRpcs3VmJs::GetFirmwareInstallStatus() const
{
#ifdef HAS_EMUCORE
	return g_firmware_install_status.load();
#else
	return -1;
#endif
}

int CRpcs3VmJs::GetBootProgress() const
{
	return g_boot_progress.load();
}

std::string CRpcs3VmJs::GetBootDetail() const
{
	return g_boot_failure_status.load(std::memory_order_acquire) ? g_boot_failure_detail : g_boot_detail;
}

void CRpcs3VmJs::BootXmb()
{
	printf("[Rpcs3VmJs] BootXmb\n");
	// main_window::BootVSH passes g_cfg_vfs.get_dev_flash() +
	// "/vsh/module/vsh.self". Hard-code the standard path here — in the
	// browser dev_flash is OPFS-mounted (plan-poc-ps3-webgpu.md §2.3) so
	// the same string resolves.
	Boot("/dev_flash/vsh/module/vsh.self", "", /*direct=*/false);
}

void CRpcs3VmJs::Pause()
{
	printf("[Rpcs3VmJs] Pause\n");
#ifdef HAS_EMUCORE
	Emu.Pause();
#endif
	if (m_status == Status::Running) m_status = Status::Paused;
}

void CRpcs3VmJs::Resume()
{
	printf("[Rpcs3VmJs] Resume\n");
#ifdef HAS_EMUCORE
	Emu.Resume();
#endif
	if (m_status == Status::Paused) m_status = Status::Running;
}

void CRpcs3VmJs::Stop()
{
	printf("[Rpcs3VmJs] Stop\n");
#ifdef HAS_EMUCORE
	Emu.GracefulShutdown(false);
#endif
	m_status = Status::Stopped;
	m_bootPath.clear();
}
