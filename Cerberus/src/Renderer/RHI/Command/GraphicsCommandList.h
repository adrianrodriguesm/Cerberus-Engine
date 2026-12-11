#pragma once

#include "Renderer/RHI/Command/CommandList.h"
#include "Renderer/Draw/DrawStreamBuilder.h"
#include "Renderer/RHI/RenderingInfo.h"

namespace cerberus
{
	// Typed graphics recording view. It borrows a command buffer and never submits it.
	class GraphicsCommandList final : public CommandListBase
	{
	public:
		GraphicsCommandList(
			CommandBufferView commandBuffer,
			RendererFrameStatistics* statistics = nullptr);

		// Opens one Dynamic Rendering scope (vkCmdBeginRendering). Transitions every
		// attachment into its attachment-optimal layout first. A logical pass (Sky,
		// Forward, ...) does not need its own scope; several passes may record
		// between one BeginRendering/EndRendering pair.
		void BeginRendering(const RenderingInfo& renderingInfo);
		// Closes rendering and transitions shader-resource attachments to shader-readable layouts.
		void EndRendering();

		// Open or close dynamic rendering without barriers; the caller must transition attachments first.
		void BeginRenderingAttachments(const RenderingInfo& renderingInfo);
		void EndRenderingAttachments();

		void BindGraphicsPipeline(Handle<GraphicsPipeline> pipeline);
		void BindVertexBuffer(
			Handle<GPUBuffer> vertexBuffer,
			uint32_t binding = 0,
			VkDeviceSize offset = 0);
		void BindIndexBuffer(
			Handle<GPUBuffer> indexBuffer,
			VkDeviceSize offset = 0,
			VkIndexType indexType = VK_INDEX_TYPE_UINT32);
		void BindDescriptorSets(Handle<BindGroup> bindGroup, uint32_t firstSet = 0);
		void BindDescriptorSets(
			std::span<const Handle<BindGroup>> bindGroups,
			uint32_t firstSet = 0);
		void BindDescriptorSets(
			std::span<const VkDescriptorSet> descriptorSets,
			uint32_t firstSet = 0);

		void SetViewport(const VkViewport& viewport);
		void SetScissor(const VkRect2D& scissor);
		// Only meaningful (and only needs calling) for a pipeline built with
		// PrimitiveTopology::Lines/LineStrip -- Pipeline.cpp declares
		// VK_DYNAMIC_STATE_LINE_WIDTH for those, so the actual width is
		// undefined until this is called at least once after binding that
		// pipeline (see Renderer/Debug/DebugLineRenderer.cpp's RenderDebugLinePass).
		void SetLineWidth(float lineWidth);

		// Classifies subsequent submissions for the renderer statistics only.
		void SetMaskedDrawStatistics(bool masked) { m_MaskedDrawStatistics = masked; }

		// Attributes actual submitted geometry to the renderer statistics --
		// independent of whether it took one Direct draw per instance or one
		// Indirect batch, unlike DrawCallCount. The caller (a bucket's range)
		// already knows both counts; this has no way to derive them from a
		// draw call alone. A no-op call for an empty range is harmless.
		void RecordSubmittedGeometry(uint32_t instanceCount, uint32_t triangleCount);

		void Draw(
			uint32_t vertexCount,
			uint32_t instanceCount = 1,
			uint32_t firstVertex = 0,
			uint32_t firstInstance = 0);
		void DrawIndexed(
			uint32_t indexCount,
			uint32_t instanceCount = 1,
			uint32_t firstIndex = 0,
			int32_t vertexOffset = 0,
			uint32_t firstInstance = 0);

		void DrawFullscreen(Handle<GraphicsPipeline> pipeline, Handle<BindGroup> bindGroup = {});

		// args must hold IndirectDrawCommand entries (IndirectBufferUsage) --
		// one vkCmdDrawIndexedIndirect for drawCount commands starting at
		// offset. stride defaults to sizeof(IndirectDrawCommand) (tightly
		// packed); pass a larger stride only if args interleaves other data
		// between commands.
		void DrawIndexedIndirect(
			Handle<GPUBuffer> args,
			uint64_t offset,
			uint32_t drawCount,
			uint32_t stride = sizeof(IndirectDrawCommand));
		// Read the GPU draw count at countOffset, capped at maxDrawCount.
		void DrawIndexedIndirectCount(
			Handle<GPUBuffer> args,
			uint64_t offset,
			Handle<GPUBuffer> count,
			uint64_t countOffset,
			uint32_t maxDrawCount,
			uint32_t stride = sizeof(IndirectDrawCommand));
		// args must hold VkDrawMeshTasksIndirectCommandEXT entries -- one
		// vkCmdDrawMeshTasksIndirectEXT for drawCount commands starting at offset.
		void DrawMeshTasksIndirect(
			Handle<GPUBuffer> args,
			uint64_t offset,
			uint32_t drawCount,
			uint32_t stride = sizeof(VkDrawMeshTasksIndirectCommandEXT));
		// Read the GPU draw count at countOffset, capped at maxDrawCount.
		void DrawMeshTasksIndirectCount(
			Handle<GPUBuffer> args,
			uint64_t offset,
			Handle<GPUBuffer> count,
			uint64_t countOffset,
			uint32_t maxDrawCount,
			uint32_t stride = sizeof(VkDrawMeshTasksIndirectCommandEXT));

		// Replay indexed draws using shared buffer-address push constants and per-draw firstInstance.
		void ExecuteDrawStream(const DrawArea& drawArea, std::span<const uint32_t> drawStream);

		// Submit drawCount indexed indirect commands containing their own firstInstance.
		void ExecuteDrawIndirect(const DrawArea& drawArea, Handle<GPUBuffer> args, uint32_t drawCount, uint64_t byteOffset = 0);

		// Submit indexed indirect commands using a GPU-written count capped at maxDrawCount.
		// The argument buffer must accommodate maxDrawCount commands.
		void ExecuteDrawIndirectCount(
			const DrawArea& drawArea,
			Handle<GPUBuffer> args,
			uint64_t byteOffset,
			Handle<GPUBuffer> count,
			uint64_t countOffset,
			uint32_t maxDrawCount);

		// Submit drawCount mesh-task indirect commands (one per (view, bucket)
		// region); regionBase is that region's VisibleMeshlet slot offset, added
		// to gl_WorkGroupID-derived group index in the mesh shader to recover the
		// slot. stride must be sizeof(cerberus::MeshTaskIndirectCommand),
		// which the mesh shader also reads past the Vulkan-mirrored fields.
		void ExecuteMeshTasksIndirect(
			const MeshDrawArea& drawArea,
			Handle<GPUBuffer> args,
			uint64_t byteOffset,
			uint32_t drawCount,
			uint32_t regionBase,
			uint32_t stride);

		// Pushes against the currently bound pipeline's layout (set by the most
		// recent BindGraphicsPipeline/ExecuteDrawStream call). Lets a pass push
		// data beyond the shared DrawStream shape, e.g. ShadowPass pushing one
		// cascade's light-space matrix once per cascade rather than per draw.
		using CommandListBase::PushConstants;
		void PushConstants(
			VkShaderStageFlags shaderStages,
			std::span<const std::byte> data,
			uint32_t offset = 0);

	private:
		void RecordDrawCall();
		bool m_MaskedDrawStatistics = false;
		VkPipelineLayout m_BoundPipelineLayout = VK_NULL_HANDLE;

		// Attachments of the currently open rendering scope, kept only to drive the
		// post-render layout transition performed by EndRendering.
		std::vector<Handle<RenderTargetTexture>> m_ActiveColorAttachments;
		std::optional<Handle<RenderTargetTexture>> m_ActiveDepthAttachment;
	};
}
