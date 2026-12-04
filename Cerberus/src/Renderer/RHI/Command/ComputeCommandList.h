#pragma once

#include "Core/Handle.h"
#include "Renderer/RHI/Command/CommandList.h"

namespace cerberus
{
	class BindGroup;
	class ComputePipeline;
	struct GPUBuffer;

	// Typed compute recording view. Pipeline and submission lifetime stay external.
	class ComputeCommandList final : public CommandListBase
	{
	public:
		explicit ComputeCommandList(
			CommandBufferView commandBuffer,
			RendererFrameStatistics* statistics = nullptr);

		void BindPipeline(Handle<ComputePipeline> pipeline);
		void BindDescriptorSets(Handle<BindGroup> bindGroup, uint32_t firstSet = 0);
		void BindDescriptorSets(
			std::span<const Handle<BindGroup>> bindGroups,
			uint32_t firstSet = 0);
		void BindDescriptorSets(
			std::span<const VkDescriptorSet> descriptorSets,
			uint32_t firstSet = 0);
		void SetPushConstants(std::span<const std::byte> data, uint32_t offset = 0);
		void Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);

		// vkCmdDispatchIndirect: groupCount is read from a DispatchIndirectCommand
		// (Common/DispatchIndirectCommand.glsl) at byteOffset within args.
		// Barrier is RGAccessKind::ReadIndirectArgs, same as a graphics
		// indirect draw -- see RenderGraph.h.
		void DispatchIndirect(Handle<GPUBuffer> args, uint64_t byteOffset = 0);

		// vkCmdFillBuffer: writes value (a uint32_t, repeated) over [offset,
		// offset + size). No pipeline/descriptor state needed -- this is a
		// transfer-class command recorded here only because ComputeCommandList
		// is where the RenderGraph culling pass's buffer-clear (zeroing the
		// count buffers every frame, docs/tasks/T6-...) needs it to live.
		// Barrier for this is RGAccessKind::WriteTransfer, not a compute
		// read/write -- see RenderGraph.h.
		void FillBuffer(Handle<GPUBuffer> buffer, VkDeviceSize offset, VkDeviceSize size, uint32_t value);

		// vkCmdCopyBuffer: another transfer-class command recorded here for the
		// same reason FillBuffer is -- the T6 instance-culling Count buffer is
		// copied to a host-visible readback buffer right after the culling
		// compute dispatch writes it (docs/tasks/T6-...). Barrier is
		// RGAccessKind::ReadTransfer on the source, same as FillBuffer's
		// WriteTransfer -- see RenderGraph.h.
		void CopyBuffer(
			Handle<GPUBuffer> source,
			Handle<GPUBuffer> destination,
			VkDeviceSize size,
			VkDeviceSize sourceOffset = 0,
			VkDeviceSize destinationOffset = 0);

	private:
		VkPipelineLayout m_BoundPipelineLayout = VK_NULL_HANDLE;
	};
}
