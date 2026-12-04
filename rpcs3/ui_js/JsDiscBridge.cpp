#include "JsDiscBridge.h"

#include <algorithm>

#ifdef __EMSCRIPTEN__
#include <emscripten/threading.h>
#include <unistd.h>
#endif

JsDiscReadMailbox g_js_disc_read_mailbox;

uintptr_t get_disc_read_mailbox_address()
{
	return reinterpret_cast<uintptr_t>(&g_js_disc_read_mailbox);
}

uint64_t JsDiscBridge::ReadAt(uint64_t offset, void* dst, uint64_t size)
{
	if (!dst || size == 0 || g_browser_disc_size.load(std::memory_order_acquire) == 0)
	{
		return 0;
	}

#ifdef __EMSCRIPTEN__
	std::lock_guard<std::mutex> lock(m_callMutex);
	auto& mailbox = g_js_disc_read_mailbox;
	const uint32_t request_seq = static_cast<uint32_t>(mailbox.request.load(std::memory_order_relaxed)) + 1;
	const int32_t request = static_cast<int32_t>(request_seq);
	const uint32_t requested = static_cast<uint32_t>(std::min<uint64_t>(size, UINT32_MAX));

	mailbox.bytes.store(0, std::memory_order_relaxed);
	mailbox.dst = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(dst));
	mailbox.offset_low = static_cast<uint32_t>(offset);
	mailbox.offset_high = static_cast<uint32_t>(offset >> 32);
	mailbox.size = requested;
	mailbox.request.store(request, std::memory_order_release);
	// Wake JS Atomics.wait(view, 0, ...) directly on &mailbox.request via wasm
	// memory.atomic.notify (libc++ std::atomic::notify_one uses an internal hash
	// table and does NOT wake JS Atomics.wait on the mailbox address!).
	emscripten_futex_wake(reinterpret_cast<volatile void*>(&mailbox.request), 1);

	for (;;)
	{
		const int32_t cur = mailbox.complete.load(std::memory_order_acquire);
		if (cur == request)
		{
			break;
		}
		emscripten_futex_wait(reinterpret_cast<volatile void*>(&mailbox.complete), cur, 10.0);
	}

	return mailbox.bytes.load(std::memory_order_acquire);
#else
	(void)offset;
	return 0;
#endif
}

uint64_t JsDiscBridge::GetSize()
{
	return g_browser_disc_size.load(std::memory_order_acquire);
}

bool JsDiscBridge::HasFile()
{
	return g_browser_disc_size.load(std::memory_order_acquire) != 0;
}
