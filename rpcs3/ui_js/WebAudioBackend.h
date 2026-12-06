#pragma once

#include <array>
#include <atomic>
#include <thread>
#include "Emu/Audio/AudioBackend.h"

// Pulls RPCS3's cellAudio callback on a worker and publishes stereo float
// frames into shared WASM memory for the browser AudioWorklet consumer.
class WebAudioBackend final : public AudioBackend
{
public:
	static constexpr u32 ring_frames = 16384;
	WebAudioBackend() = default;
	~WebAudioBackend() override;
	std::string_view GetName() const override { return "WebAudio"sv; }
	bool Open(std::string_view, AudioFreq, AudioSampleSize, AudioChannelCnt, audio_channel_layout) override;
	void Close() override;
	void SetWriteCallback(std::function<u32(u32, void*)> cb) override;
	f64 GetCallbackFrameLen() override { return 256.0 / 48000.0; }
	void Play() override;
	void Pause() override;
	bool Operational() override { return m_opened.load(std::memory_order_acquire); }

	static WebAudioBackend* active();
	float* samples() { return m_samples.data(); }
	std::atomic<u32>* read_index() { return &m_read; }
	std::atomic<u32>* write_index() { return &m_write; }
	std::atomic<u32>* delivered_frames() { return &m_delivered; }

private:
	void worker();
	alignas(64) std::array<float, ring_frames * 2> m_samples{};
	alignas(64) std::atomic<u32> m_read{0};
	alignas(64) std::atomic<u32> m_write{0};
	std::atomic<u32> m_delivered{0};
	std::atomic<bool> m_opened{false};
	std::atomic<bool> m_running{false};
	std::atomic<bool> m_active{false};
	std::thread m_thread;
	std::array<float, 512> m_scratch{};
	std::function<u32(u32, void*)> m_worker_callback;
};
