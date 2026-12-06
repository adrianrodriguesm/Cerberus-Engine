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
		// Indirect draw commands and count buffers, including GPU counter readback sources.
		IndirectBufferUsage,
		// Host-visible transfer destination for GPU readback; no shader access.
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