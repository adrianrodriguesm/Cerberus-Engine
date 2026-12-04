#include "pch.h"
#include "ComputeCommandList.h"

#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Renderer/RHI/Pipeline/ComputePipeline.h"
#include "Renderer/RHI/ResourceManager.h"

namespace cerberus
{
	ComputeCommandList::ComputeCommandList(
		CommandBufferView commandBuffer,
		RendererFrameStatistics* statistics)
		: CommandListBase(commandBuffer, statistics)
	{
	}

	void ComputeCommandList::BindDescriptorSets(Handle<BindGroup> bindGroupHandle, uint32_t firstSet)
	{
		BindDescriptorSetInternal(
			VK_PIPELINE_BIND_POINT_COMPUTE,
			m_BoundPipelineLayout,
			bindGroupHandle,
			firstSet);
	}

	void ComputeCommandList::BindDescriptorSets(
		std::span<const Handle<BindGroup>> bindGroups,
		uint32_t firstSet)
	{
		BindDescriptorSetsInternal(
			VK_PIPELINE_BIND_POINT_COMPUTE,
			m_BoundPipelineLayout,
			bindGroups,
			firstSet);
	}

	void ComputeCommandList::BindPipeline(Handle<ComputePipeline> pipelineHandle)
	{
		ComputePipeline* pipeline = ResourceManager::GetComputePipeline(pipelineHandle);
		CORE_ASSERT(pipeline && pipeline->GetHandle() != VK_NULL_HANDLE, "Invalid compute pipeline handle");
		vkCmdBindPipeline(GetNative(), VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->GetHandle());
		m_BoundPipelineLayout = pipeline->GetVulkanPipelineLayout();
	}

	void ComputeCommandList::BindDescriptorSets(
		std::span<const VkDescriptorSet> descriptorSets,
		uint32_t firstSet)
	{
		BindDescriptorSetsInternal(
			VK_PIPELINE_BIND_POINT_COMPUTE,
			m_BoundPipelineLayout,
			descriptorSets,
			firstSet);
	}

	void ComputeCommandList::SetPushConstants(std::span<const std::byte> data, uint32_t offset)
	{
		CORE_ASSERT(m_BoundPipelineLayout != VK_NULL_HANDLE, "Bind a compute pipeline before push constants");
		PushConstants(m_BoundPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, data, offset);
	}

	void ComputeCommandList::Dispatch(
		uint32_t groupCountX,
		uint32_t groupCountY,
		uint32_t groupCountZ)
	{
		CORE_ASSERT(m_BoundPipelineLayout != VK_NULL_HANDLE, "Bind a compute pipeline before dispatch");
		vkCmdDispatch(GetNative(), groupCountX, groupCountY, groupCountZ);
		if (RendererFrameStatistics* statistics = GetStatistics())
		{
			++statistics->ComputeDispatchCount;
		}
	}

	void ComputeCommandList::DispatchIndirect(Handle<GPUBuffer> args, uint64_t byteOffset)
	{
		CORE_ASSERT(m_BoundPipelineLayout != VK_NULL_HANDLE, "Bind a compute pipeline before dispatch");
		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(args);
		CORE_ASSERT(gpuBuffer, "DispatchIndirect received an invalid buffer handle");
		vkCmdDispatchIndirect(GetNative(), gpuBuffer->Buffer, byteOffset);
		if (RendererFrameStatistics* statistics = GetStatistics())
		{
			++statistics->ComputeDispatchCount;
		}
	}

	void ComputeCommandList::FillBuffer(Handle<GPUBuffer> buffer, VkDeviceSize offset, VkDeviceSize size, uint32_t value)
	{
		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(buffer);
		CORE_ASSERT(gpuBuffer, "FillBuffer received an invalid buffer handle");
		vkCmdFillBuffer(GetNative(), gpuBuffer->Buffer, offset, size, value);
	}

	void ComputeCommandList::CopyBuffer(
		Handle<GPUBuffer> source,
		Handle<GPUBuffer> destination,
		VkDeviceSize size,
		VkDeviceSize sourceOffset,
		VkDeviceSize destinationOffset)
	{
		GPUBuffer* sourceBuffer = ResourceManager::GetBuffer(source);
		GPUBuffer* destinationBuffer = ResourceManager::GetBuffer(destination);
		CORE_ASSERT(sourceBuffer && destinationBuffer, "CopyBuffer received an invalid buffer handle");

		VkBufferCopy region{};
		region.srcOffset = sourceOffset;
		region.dstOffset = destinationOffset;
		region.size = size;
		vkCmdCopyBuffer(GetNative(), sourceBuffer->Buffer, destinationBuffer->Buffer, 1, &region);
	}
}
