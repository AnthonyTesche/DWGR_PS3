#include "JsDiscFile.h"

#ifdef HAS_EMUCORE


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
	if (requested >= read_cache_size)
	{
		return m_bridge.ReadAt(offset, buffer, requested);
	}

	// ISO directory parsing issues several tiny reads for every record. Read
	// the surrounding 64 KiB once so thousands of browser-worker round trips
	// collapse to a handful of range reads during the initial disc scan.
	std::lock_guard lock(m_read_cache_mutex);
	u64 copied = 0;
	while (copied < requested)
	{
		const u64 current = offset + copied;
		if (m_read_cache_offset == static_cast<u64>(-1) || current < m_read_cache_offset ||
			current - m_read_cache_offset >= m_read_cache_length)
		{
			m_read_cache_offset = current & ~(read_cache_size - 1);
			m_read_cache_length = std::min(read_cache_size, file_size - m_read_cache_offset);
			m_read_cache_length = m_bridge.ReadAt(m_read_cache_offset, m_read_cache.data(), m_read_cache_length);
			if (m_read_cache_length == 0)
			{
				m_read_cache_offset = static_cast<u64>(-1);
				break;
			}
		}

		const u64 in_cache = current - m_read_cache_offset;
		const u64 chunk = std::min(requested - copied, m_read_cache_length - in_cache);
		std::memcpy(static_cast<u8*>(buffer) + copied, m_read_cache.data() + in_cache, chunk);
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
