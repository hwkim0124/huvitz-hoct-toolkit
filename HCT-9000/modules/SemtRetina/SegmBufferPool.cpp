#include "stdafx.h"
#include "SegmBufferPool.h"

#include <unordered_map>

using namespace SemtRetina;
using namespace std;


namespace
{
	// What one thread may keep; beyond it buffers go back to the OS.
	constexpr size_t MAX_POOLED_BYTES = 256u * 1024 * 1024;

	// Free buffers of one thread, by exact size. Only that thread touches it, so there is no lock.
	struct BufferCache
	{
		unordered_map<size_t, vector<void*>> freeBuffers;
		size_t pooledBytes = 0;

		~BufferCache()
		{
			for (auto& entry : freeBuffers) {
				for (auto* buffer : entry.second) {
					cv::fastFree(buffer);
				}
			}
		}

		void* take(size_t bytes)
		{
			auto found = freeBuffers.find(bytes);
			if (found == freeBuffers.end() || found->second.empty()) {
				return nullptr;
			}
			auto* buffer = found->second.back();
			found->second.pop_back();
			pooledBytes -= bytes;
			return buffer;
		}

		bool give(void* buffer, size_t bytes) noexcept
		{
			if (pooledBytes + bytes > MAX_POOLED_BYTES) {
				return false;
			}
			try {
				freeBuffers[bytes].push_back(buffer);
			}
			catch (const bad_alloc&) {
				return false;
			}
			pooledBytes += bytes;
			return true;
		}
	};

	thread_local BufferCache* t_cache = nullptr;	// this thread's pool, if it has one
	thread_local int t_useDepth = 0;				// above zero while a B-scan is being segmented
}


struct SegmBufferPool::SegmBufferPoolImpl
{
	BufferCache cache;
	bool attached = false;

	SegmBufferPoolImpl()
	{
	}
};


SegmBufferPool::SegmBufferPool() :
	d_ptr(make_unique<SegmBufferPoolImpl>())
{
	// A pool created while the thread already has one leaves that one in charge.
	if (t_cache == nullptr) {
		t_cache = &d_ptr->cache;
		d_ptr->attached = true;
	}
}


SemtRetina::SegmBufferPool::~SegmBufferPool()
{
	if (d_ptr->attached && t_cache == &d_ptr->cache) {
		t_cache = nullptr;
	}
}


void* SemtRetina::SegmBufferPool::acquire(std::size_t bytes)
{
	if (bytes >= MIN_BUFFER_BYTES && t_useDepth > 0 && t_cache != nullptr) {
		if (auto* buffer = t_cache->take(bytes)) {
			return buffer;
		}
	}
	return cv::fastMalloc(bytes);
}


void SemtRetina::SegmBufferPool::release(void* buffer, std::size_t bytes) noexcept
{
	if (buffer == nullptr) {
		return;
	}
	// Kept whenever the thread has a pool, so a frame freed after its segmentation still feeds the next one.
	if (bytes >= MIN_BUFFER_BYTES && t_cache != nullptr && t_cache->give(buffer, bytes)) {
		return;
	}
	cv::fastFree(buffer);
}


SemtRetina::SegmBufferPool::Use::Use()
{
	if (t_cache == nullptr) {
		ownPool = make_unique<SegmBufferPool>();
	}
	t_useDepth++;
}


SemtRetina::SegmBufferPool::Use::~Use()
{
	t_useDepth--;
}
