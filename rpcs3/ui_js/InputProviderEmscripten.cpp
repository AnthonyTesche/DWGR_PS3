#include "InputProviderEmscripten.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

std::atomic<uint32_t> g_wasm_pad_digital1{0};
std::atomic<uint32_t> g_wasm_pad_digital2{0};
std::atomic<uint32_t> g_wasm_pad_lx{128};
std::atomic<uint32_t> g_wasm_pad_ly{128};
std::atomic<uint32_t> g_wasm_pad_rx{128};
std::atomic<uint32_t> g_wasm_pad_ry{128};

namespace
{
	std::unordered_set<std::string> g_pressed;
	std::recursive_mutex g_input_mutex;
	uint32_t g_gp_d1 = 0, g_gp_d2 = 0;
	uint32_t g_gp_lx = 128, g_gp_ly = 128, g_gp_rx = 128, g_gp_ry = 128;

	void syncPadAtomics()
	{
		std::lock_guard lock(g_input_mutex);
		const auto down = [](const char* k) { return g_pressed.find(k) != g_pressed.end(); };
		uint32_t d1 = g_gp_d1;
		uint32_t d2 = g_gp_d2;
		if (down("ShiftRight") || down("Backspace")) d1 |= 0x01; // SELECT
		if (down("Enter") || down("NumpadEnter"))    d1 |= 0x08; // START
		if (down("ArrowUp"))                         d1 |= 0x10; // UP
		if (down("ArrowRight"))                      d1 |= 0x20; // RIGHT
		if (down("ArrowDown"))                       d1 |= 0x40; // DOWN
		if (down("ArrowLeft"))                       d1 |= 0x80; // LEFT

		if (down("Digit1") || down("KeyU"))          d2 |= 0x01; // L2
		if (down("Digit3") || down("KeyO"))          d2 |= 0x02; // R2
		if (down("KeyQ"))                            d2 |= 0x04; // L1
		if (down("KeyE"))                            d2 |= 0x08; // R1
		if (down("KeyI") || down("KeyV"))            d2 |= 0x10; // TRIANGLE
		if (down("KeyL") || down("KeyX"))            d2 |= 0x20; // CIRCLE
		if (down("KeyK") || down("KeyZ") || down("Space")) d2 |= 0x40; // CROSS
		if (down("KeyJ") || down("KeyC"))            d2 |= 0x80; // SQUARE

		uint32_t lx = g_gp_lx, ly = g_gp_ly;
		if (down("KeyA")) lx = 0;
		else if (down("KeyD")) lx = 255;
		if (down("KeyW")) ly = 0;
		else if (down("KeyS")) ly = 255;

		g_wasm_pad_digital1.store(d1, std::memory_order_relaxed);
		g_wasm_pad_digital2.store(d2, std::memory_order_relaxed);
		g_wasm_pad_lx.store(lx, std::memory_order_relaxed);
		g_wasm_pad_ly.store(ly, std::memory_order_relaxed);
		g_wasm_pad_rx.store(g_gp_rx, std::memory_order_relaxed);
		g_wasm_pad_ry.store(g_gp_ry, std::memory_order_relaxed);
	}
}

void setWasmGamepadState(uint32_t d1, uint32_t d2, uint32_t lx, uint32_t ly, uint32_t rx, uint32_t ry)
{
	std::lock_guard lock(g_input_mutex);
	g_gp_d1 = d1; g_gp_d2 = d2;
	g_gp_lx = lx; g_gp_ly = ly;
	g_gp_rx = rx; g_gp_ry = ry;
	syncPadAtomics();
}

void CInputProviderEmscripten::OnKeyDown(const char* code)
{
	if (!code) return;
	std::lock_guard lock(g_input_mutex);
	g_pressed.insert(code);
	syncPadAtomics();
}

void CInputProviderEmscripten::OnKeyUp(const char* code)
{
	if (!code) return;
	std::lock_guard lock(g_input_mutex);
	g_pressed.erase(code);
	syncPadAtomics();
}

void CInputProviderEmscripten::ClearKeys()
{
	std::lock_guard lock(g_input_mutex);
	g_pressed.clear();
	syncPadAtomics();
}

bool CInputProviderEmscripten::IsKeyDown(const char* code) const
{
	if (!code) return false;
	std::lock_guard lock(g_input_mutex);
	return g_pressed.find(code) != g_pressed.end();
}
