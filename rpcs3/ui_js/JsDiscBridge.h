#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

// Shared request mailbox for synchronous RPCS3 reads serviced by a dedicated
// FileReaderSync worker. The worker writes into the shared WASM heap and does
// not need to proxy each read through the browser's main runtime.
struct JsDiscReadMailbox
{
	std::atomic<int32_t> request{0};
	std::atomic<int32_t> complete{0};
	std::atomic<uint32_t> bytes{0};
	uint32_t dst = 0;
	uint32_t offset_low = 0;
	uint32_t offset_high = 0;
	uint32_t size = 0;
};

static_assert(sizeof(JsDiscReadMailbox) == 28);

extern JsDiscReadMailbox g_js_disc_read_mailbox;
extern std::atomic<uint64_t> g_browser_disc_size;

uintptr_t get_disc_read_mailbox_address();

class JsDiscBridge
{
public:
	JsDiscBridge() = default;

	// Blocks the calling thread until the reader worker copies available bytes.
	uint64_t ReadAt(uint64_t offset, void* dst, uint64_t size);

	uint64_t GetSize();
	bool HasFile();

private:
	std::mutex m_callMutex;
};
