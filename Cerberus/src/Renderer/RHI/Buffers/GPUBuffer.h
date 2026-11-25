#pragma once
#include "Renderer/Memory/ResourceAllocator.h"

namespace cerberus 
{
	enum class BufferUsageType
	{
		Default = 0, Static = Default, Dynamic = 1
	};

	enum class GPUBufferUsage
	{
		None = 0,
		IndexBufferUsage,
		VertexBufferUsage,
		ASBufferUsage,
		BLASBufferUsage,
		TLASBufferUsage,
		StagingUsage,
		UniformBufferUsage,
		ShaderBindingTableUsage,
		StorageBufferUsage,
		// Instance data read via buffer_reference (BDA) in the vertex shader
		InstanceBufferUsage,
		// VkDrawIndexedIndirectCommand arrays, read by vkCmdDrawIndexedIndirect(Count);
		// also the compacted-count buffer vkCmdDrawIndexedIndirectCount's countBuffer
		// reads (Vulkan requires INDIRECT_BUFFER_BIT there too), which the T6 instance-
		// culling compute pass also copies out via vkCmdCopyBuffer -- see
		// docs/tasks/T6-hybrid-gpu-instance-culling.md.
		IndirectBufferUsage,
		// Host-visible destination for a GPU->CPU buffer copy (e.g. reading the
		// culling Count buffer back for ImGui/benchmark stats). Transfer-destination
		// only; nothing reads it as a descriptor or via BDA.
		ReadbackBufferUsage,
	};

	struct GPUBufferSpecification
	{
		GPUBufferUsage Usage;
		uint32_t Size;
		VmaMemoryUsage MemoryUsage;
		std::string DebugName;
	};

	struct GPUBuffer
	{
		VkBuffer Buffer;
		uint32_t Size;
		VmaAllocation Allocation;
		std::string DebugName = "None";

		GPUBuffer(const GPUBufferSpecification& bufferSpec);
		GPUBuffer(GPUBuffer&& other) noexcept;
		GPUBuffer(const GPUBuffer&) = delete;
		GPUBuffer& operator=(const GPUBuffer&) = delete;
		GPUBuffer& operator=(GPUBuffer&&) = delete;
		~GPUBuffer();

		VkDeviceAddress GetDeviceAddress() const;
	};


}