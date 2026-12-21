#pragma once

#include "SemtRetinaDef.h"

#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <vector>


namespace SemtRetina
{
	// Per-thread pool of the large SegmBufferVector buffers used by the network segmentation.
	// While one is alive, a buffer the segmentation frees on this thread is kept and handed to
	// the next B-scan instead of going back to the OS. Create and destroy it on the same thread.
	class SEMTRETINA_DLL_API SegmBufferPool
	{
	public:
		SegmBufferPool();
		~SegmBufferPool();

		SegmBufferPool(const SegmBufferPool& rhs) = delete;
		SegmBufferPool& operator=(const SegmBufferPool& rhs) = delete;

	public:
		// Smaller buffers are left to the heap.
		static constexpr std::size_t MIN_BUFFER_BYTES = 64 * 1024;

		static void* acquire(std::size_t bytes);
		static void release(void* buffer, std::size_t bytes) noexcept;

		// Makes the segmentation of one B-scan draw its buffers from the thread's pool.
		// Without a pool on the thread it brings its own, which lasts for that B-scan only.
		class Use
		{
		public:
			Use();
			~Use();

			Use(const Use& rhs) = delete;
			Use& operator=(const Use& rhs) = delete;

		private:
			std::unique_ptr<SegmBufferPool> ownPool;
		};

	private:
		struct SegmBufferPoolImpl;
		std::unique_ptr<SegmBufferPoolImpl> d_ptr;
	};


	// std::vector allocator on top of SegmBufferPool.
	template <typename T>
	struct SegmBufferAllocator
	{
		using value_type = T;

		SegmBufferAllocator() noexcept = default;
		template <typename U>
		SegmBufferAllocator(const SegmBufferAllocator<U>&) noexcept {}

		T* allocate(std::size_t count)
		{
			if (count > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) {
				throw std::bad_array_new_length();
			}
			return static_cast<T*>(SegmBufferPool::acquire(count * sizeof(T)));
		}

		void deallocate(T* buffer, std::size_t count) noexcept
		{
			SegmBufferPool::release(buffer, count * sizeof(T));
		}

		template <typename U>
		bool operator==(const SegmBufferAllocator<U>&) const noexcept { return true; }
		template <typename U>
		bool operator!=(const SegmBufferAllocator<U>&) const noexcept { return false; }
	};

	template <typename T>
	using SegmBufferVector = std::vector<T, SegmBufferAllocator<T>>;
}
