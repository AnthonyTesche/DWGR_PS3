#include "JsDiscFile.h"

#ifdef HAS_EMUCORE

#include <array>
#include <cstring>
#include <mutex>
#include <vector>

namespace
{
	constexpr u64 kSharedBlockSize = 64 * 1024; // 64 KiB blocks (paired with instant emscripten_futex_wake)
	constexpr size_t kSharedCacheSlots = 256;   // 16 MiB shared across all ISO file handles

	struct SharedCacheSlot
	{
		u64 offset = static_cast<u64>(-1);
		u64 length = 0;
		u64 lru = 0;
		std::vector<u8> data;
	};

	std::mutex g_shared_disc_cache_mutex;
	std::array<SharedCacheSlot, kSharedCacheSlots> g_shared_disc_cache{};
	u64 g_shared_disc_cache_clock = 0;
	u64 g_shared_disc_cache_file_size = 0;
}


// fs::file_base adapter — delegates all reads to JsDiscBridge, which
// proxies into the JS DiscImageDevice. See header for the integration
// contract; this file is compiled only when the rpcs3 emucore is in
// the build.

fs::stat_t JsDiscFile::get_stat()
{
	fs::stat_t st = {};
	st.is_directory = false;
	st.is_symlink   = false;
	st.is_writable  = false;
	st.size         = ResolveSize();
	// PS3 ISOs are read-only inputs to the emulator; leaving the time
	// fields as zero is fine — the emu's only consumer of these fields
	// is the game-list dialog, which we don't run in the browser.
	return st;
}

bool JsDiscFile::trunc(u64 /*length*/)
{
	return false;
}

u64 JsDiscFile::read(void* buffer, u64 size)
{
const u64 got = read_at(m_pos, buffer, size);
	m_pos += got;
	return got;
}

u64 JsDiscFile::read_at(u64 offset, void* buffer, u64 size)
{
	if (!buffer || size == 0)
	{
		return 0;
	}

	const u64 file_size = ResolveSize();
	if (offset >= file_size)
	{
		return 0;
	}

	const u64 requested = std::min(size, file_size - offset);
	if (requested >= kSharedBlockSize)
	{
		return m_bridge.ReadAt(offset, buffer, requested);
	}

	// Shared 16 MiB LRU cache across all JsDiscFile instances so games that
	// open thousands of small files on /dev_bdvd (e.g., Drakengard 3's 5,426
	// COOKEDSOUND files) hit C++ RAM directly without per-file allocations or
	// redundant JS worker round-trips.
	std::lock_guard lock(g_shared_disc_cache_mutex);
	if (g_shared_disc_cache_file_size != file_size)
	{
		g_shared_disc_cache_file_size = file_size;
		for (auto& slot : g_shared_disc_cache)
		{
			slot.offset = static_cast<u64>(-1);
			slot.length = 0;
			slot.lru = 0;
		}
	}

	u64 copied = 0;
	while (copied < requested)
	{
		const u64 current = offset + copied;
		const u64 block_offset = current & ~(kSharedBlockSize - 1);

		SharedCacheSlot* hit = nullptr;
		SharedCacheSlot* victim = &g_shared_disc_cache[0];
		for (auto& slot : g_shared_disc_cache)
		{
			if (slot.offset == block_offset && current - slot.offset < slot.length)
			{
				hit = &slot;
				break;
			}
			if (slot.offset == static_cast<u64>(-1) || slot.lru < victim->lru)
			{
				victim = &slot;
			}
		}

		if (!hit)
		{
			hit = victim;
			if (hit->data.size() < kSharedBlockSize)
			{
				hit->data.resize(kSharedBlockSize);
			}
			const u64 want = std::min(kSharedBlockSize, file_size - block_offset);
			const u64 got = m_bridge.ReadAt(block_offset, hit->data.data(), want);
			if (got == 0)
			{
				hit->offset = static_cast<u64>(-1);
				hit->length = 0;
				break;
			}
			hit->offset = block_offset;
			hit->length = got;
		}

		hit->lru = ++g_shared_disc_cache_clock;
		const u64 in_cache = current - hit->offset;
		const u64 chunk = std::min(requested - copied, hit->length - in_cache);
		std::memcpy(static_cast<u8*>(buffer) + copied, hit->data.data() + in_cache, chunk);
		copied += chunk;
	}

	return copied;
}

u64 JsDiscFile::write(const void* /*buffer*/, u64 /*size*/)
{
	return 0;
}

u64 JsDiscFile::seek(s64 offset, fs::seek_mode whence)
{
	const u64 sz = ResolveSize();
	u64 newPos = 0;
	switch (whence)
	{
	case fs::seek_set: newPos = static_cast<u64>(std::max<s64>(0, offset)); break;
	case fs::seek_cur: newPos = m_pos + static_cast<u64>(offset); break;
	case fs::seek_end: newPos = sz + static_cast<u64>(offset); break;
	}
	m_pos = std::min(newPos, sz);
	return m_pos;
}

u64 JsDiscFile::size()
{
	return ResolveSize();
}

u64 JsDiscFile::ResolveSize()
{
	if (!m_sizeKnown)
	{
		m_cachedSize = m_bridge.GetSize();
		m_sizeKnown = m_cachedSize > 0;
	}
	return m_cachedSize;
}

#endif // HAS_EMUCORE
