#pragma once

#if defined(__EMSCRIPTEN__)
#include <atomic>
#include <chrono>
#include <cstdint>

namespace wasm_perf
{
	extern std::atomic<bool> enabled;
	extern std::atomic<std::uint64_t> ppu_samples;
	extern std::atomic<std::uint64_t> ppu_active_samples;
	extern std::atomic<std::uint64_t> spu_samples;
	extern std::atomic<std::uint64_t> spu_active_samples;
	extern std::atomic<std::uint64_t> rsx_end_ns;
	extern std::atomic<std::uint64_t> rsx_end_calls;
	extern std::atomic<std::uint64_t> rsx_prepare_ns;
	extern std::atomic<std::uint64_t> rsx_prepare_calls;
	extern std::atomic<std::uint64_t> webgpu_render_ns;
	extern std::atomic<std::uint64_t> webgpu_render_calls;

	class scoped_timer
	{
	public:
		scoped_timer(std::atomic<std::uint64_t>& elapsed_ns, std::atomic<std::uint64_t>& calls)
			: m_elapsed_ns(elapsed_ns), m_calls(calls), m_enabled(enabled.load(std::memory_order_relaxed))
		{
			if (m_enabled) m_start = std::chrono::steady_clock::now();
		}

		~scoped_timer()
		{
			if (!m_enabled) return;
			const auto elapsed = std::chrono::steady_clock::now() - m_start;
			m_elapsed_ns.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()), std::memory_order_relaxed);
			m_calls.fetch_add(1, std::memory_order_relaxed);
		}

	private:
		std::atomic<std::uint64_t>& m_elapsed_ns;
		std::atomic<std::uint64_t>& m_calls;
		bool m_enabled;
		std::chrono::steady_clock::time_point m_start{};
	};
}
#endif
