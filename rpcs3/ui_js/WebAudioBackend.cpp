#include "WebAudioBackend.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <cstdint>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define WEB_AUDIO_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define WEB_AUDIO_EXPORT
#endif

namespace
{
	std::atomic<WebAudioBackend*> g_backend{};
}

WebAudioBackend::~WebAudioBackend()
{
	Close();
	WebAudioBackend* expected = this;
	g_backend.compare_exchange_strong(expected, nullptr);
}

bool WebAudioBackend::Open(std::string_view, AudioFreq freq, AudioSampleSize, AudioChannelCnt ch_cnt, audio_channel_layout)
{
	Close();
	if (static_cast<u32>(freq) == 0 || static_cast<u32>(ch_cnt) == 0)
	{
		return false;
	}
	m_sampling_rate = AudioFreq::FREQ_48K;
	m_sample_size = AudioSampleSize::FLOAT;
	m_channels = static_cast<u32>(AudioChannelCnt::STEREO);
	m_layout = audio_channel_layout::stereo;
	{
		std::lock_guard lock(m_cb_mutex);
		m_worker_callback = m_write_callback;
	}
	m_read.store(0, std::memory_order_relaxed);
	m_write.store(0, std::memory_order_relaxed);
	m_delivered.store(0, std::memory_order_relaxed);
	m_opened.store(true, std::memory_order_release);
	g_backend.store(this, std::memory_order_release);
	return true;
}

void WebAudioBackend::SetWriteCallback(std::function<u32(u32, void*)> cb)
{
	std::lock_guard lock(m_cb_mutex);
	m_write_callback = cb;
	m_worker_callback = std::move(cb);
}

void WebAudioBackend::Close()
{
	m_opened.store(false, std::memory_order_release);
	m_active.store(false, std::memory_order_release);
	m_running.store(false, std::memory_order_release);
	if (m_thread.joinable()) m_thread.join();
	m_playing = false;
	WebAudioBackend* expected = this;
	g_backend.compare_exchange_strong(expected, nullptr);
}

void WebAudioBackend::Play()
{
	if (m_playing || !m_opened.load(std::memory_order_acquire)) return;
	m_playing = true;
	m_active.store(true, std::memory_order_release);
	m_running.store(true, std::memory_order_release);
	if (!m_thread.joinable()) m_thread = std::thread(&WebAudioBackend::worker, this);
}

void WebAudioBackend::Pause()
{
	m_playing = false;
	m_active.store(false, std::memory_order_release);
}

void WebAudioBackend::worker()
{
	while (m_running.load(std::memory_order_acquire))
	{
		if (!m_active.load(std::memory_order_acquire))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			continue;
		}

		std::function<u32(u32, void*)> cb;
		{
			std::lock_guard lock(m_cb_mutex);
			cb = m_worker_callback;
		}
		if (!cb)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(4));
			continue;
		}

		const u32 bytes = cb(sizeof(m_scratch), m_scratch.data());
		const u32 frames = std::min<u32>(bytes / (sizeof(float) * 2), 256);
		const u32 write = m_write.load(std::memory_order_relaxed);
		const u32 read = m_read.load(std::memory_order_acquire);
		const u32 available = ring_frames - (write - read);
		const u32 publish = std::min(frames, available);
		for (u32 i = 0; i < publish * 2; ++i)
			m_samples[((write * 2) + i) % (ring_frames * 2)] = m_scratch[i];
		m_write.store(write + publish, std::memory_order_release);
		m_delivered.fetch_add(publish, std::memory_order_relaxed);
		if (publish == 0 || publish < frames)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(4));
		}
		else
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
}

WebAudioBackend* WebAudioBackend::active()
{
	return g_backend.load(std::memory_order_acquire);
}

extern "C" WEB_AUDIO_EXPORT uintptr_t getWebAudioRingAddress() { auto* b = WebAudioBackend::active(); return b ? reinterpret_cast<uintptr_t>(b->samples()) : 0; }
extern "C" WEB_AUDIO_EXPORT uintptr_t getWebAudioReadIndexAddress() { auto* b = WebAudioBackend::active(); return b ? reinterpret_cast<uintptr_t>(b->read_index()) : 0; }
extern "C" WEB_AUDIO_EXPORT uintptr_t getWebAudioWriteIndexAddress() { auto* b = WebAudioBackend::active(); return b ? reinterpret_cast<uintptr_t>(b->write_index()) : 0; }
extern "C" WEB_AUDIO_EXPORT uintptr_t getWebAudioFrameCounterAddress() { auto* b = WebAudioBackend::active(); return b ? reinterpret_cast<uintptr_t>(b->delivered_frames()) : 0; }
extern "C" WEB_AUDIO_EXPORT u32 getWebAudioCapacity() { return WebAudioBackend::ring_frames; }
