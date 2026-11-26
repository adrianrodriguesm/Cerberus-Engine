#pragma once
#include "Core/Base.h"
#include "VulkanMemoryAllocator/vk_mem_alloc.h"
#include "Renderer/RHI/Device.h"
namespace cerberus
{
	struct GPUMemoryStats
	{
		uint64_t Used = 0;
		uint64_t Free = 0;
	};

	class ResourceAllocator
	{
	public:
		ResourceAllocator() = default;
		ResourceAllocator(const std::string& tag);
		~ResourceAllocator();

		VmaAllocation AllocateBuffer(VkBufferCreateInfo bufferCreateInfo, VmaMemoryUsage usage, VkBuffer& outBuffer);
		VmaAllocation AllocateBuffer(VkBufferCreateInfo bufferCreateInfo, VmaMemoryUsage usage, VmaAllocationCreateFlags flags, VkBuffer& outBuffer);
		VmaAllocation AllocateImage(VkImageCreateInfo imageCreateInfo, VmaMemoryUsage usage, VkImage& outImage);

		void DestroyBuffer(VkBuffer buffer, VmaAllocation allocation);
		void DestroyImage(VkImage image, VmaAllocation allocation);

		void Free(VmaAllocation allocation);


		template<typename T>
		T* MapMemory(VmaAllocation allocation)
		{
			T* mappedMemory;
			vmaMapMemory(ResourceAllocator::GetVMAAllocator(), allocation, (void**)&mappedMemory);
			return mappedMemory;
		}

		void UnmapMemory(VmaAllocation allocation);

		// Invalidates the CPU's view of a mapped range after a GPU write, for
		// memory types VMA didn't make HOST_COHERENT (e.g. the
		// VMA_MEMORY_USAGE_GPU_TO_CPU heap discrete GPUs typically expose as
		// host-visible but host-cached, not coherent) -- without it, a CPU
		// read after MapMemory() can see stale (often all-zero) data even
		// though the GPU's write already completed and its fence was waited
		// on. A no-op when the allocation IS coherent, so safe to call always
		// on anything read back from the GPU. offset/size are 0/VK_WHOLE_SIZE
		// by default, matching invalidating the whole allocation.
		void InvalidateMemory(VmaAllocation allocation, VkDeviceSize offset = 0, VkDeviceSize size = VK_WHOLE_SIZE);

		
		static GPUMemoryStats GetStats();
		static void Init(Ref<Device> device);
		static VmaAllocator& GetVMAAllocator();
		static void Shutdown();
	private:
		std::string m_Tag;
	};
}
