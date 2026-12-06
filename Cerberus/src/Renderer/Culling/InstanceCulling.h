#pragma once

#include "Core/Handle.h"
#include "Renderer/Draw/DrawStreamBuilder.h" // IndirectDrawCommand
#include "Renderer/Scene/RenderScene.h" // RasterDrawRange, RasterBucketCount

#include <array>
#include <cstdint>
#include <glm/glm.hpp>
#include <span>
#include <vector>

namespace cerberus
{
	class BindGroup;
	class BindGroupLayout;
	class ComputeCommandList;
	class ComputePipeline;
	class ImageView;
	struct GPUBuffer;

	// Fixed-slot or compacted indexed indirect submission; compact mode also uses a draw-count buffer.
	enum class CullCompactionMode
	{
		// Fixed slot per instance; rejected instances have InstanceCount = 0.
		ZeroInstance,
		// Only visible instances write, to a slot atomically allocated within
		// their bucket's region.
		Compact,
	};

	// Initial culling tests all views; only the main view may enter the current-frame HZB retest.
	enum class CullPhase : uint32_t
	{
		Initial = 0,
		OcclusionRetest = 1,
	};
	constexpr uint32_t CullPhaseCount = 2;

	enum CullViewFlagBits : uint32_t
	{
		CullView_None = 0,
		// Shadow casters before the cascade near plane must remain eligible.
		CullView_SkipNearPlane = 1u << 0,
		// Orthographic (shadow cascade) view: the meshlet cone test uses a
		// fixed view direction (ConeTestReference) instead of a camera
		// position, since parallel rays have no single origin.
		CullView_Orthographic = 1u << 1,
	};

	// Matches the GLSL std430 layout; ViewProjection is retained for debug drawing.
	struct CullView
	{
		glm::mat4 ViewProjection = glm::mat4(1.0f);
		glm::vec4 FrustumPlanes[6]{};
		// xyz: camera position (perspective) or a fixed unit view direction
		// (orthographic, CullView_Orthographic) -- see Common/CullView.glsl's
		// ConeTestReference comment.
		glm::vec4 ConeTestReference{};
		uint32_t Flags = CullView_None;
		// std430 pads an array of this struct to a 16-byte stride (mat4/vec4
		// members force 16-byte base alignment) whether or not this is
		// explicit in GLSL -- spelled out here so the C++ side matches it
		// exactly instead of relying on incidental compiler packing.
		uint32_t Padding[3]{};
	};
	static_assert(sizeof(CullView) == 192, "CullView must match Common/CullView.glsl's std430 layout");

	// One visible meshlet: which instance it belongs to and which of that
	// instance's meshlets (indexes into GeometryPool's MeshletRange table via
	// GPUInstanceData::MeshletOffset). Mirrors Common/MeshletData.glsl's
	// VisibleMeshlet exactly.
	struct VisibleMeshlet
	{
		uint32_t InstanceIndex = 0;
		uint32_t MeshletIndex = 0;
	};
	static_assert(sizeof(VisibleMeshlet) == 8, "VisibleMeshlet must match Common/MeshletData.glsl's std430 layout");

	// One InstanceCull-emitted work item for MeshletCull: up to 64 meshlets of
	// one visible instance. Mirrors Common/MeshletData.glsl's MeshletWorkItem
	// exactly.
	struct MeshletWorkItem
	{
		uint32_t InstanceIndex = 0;
		uint32_t FirstMeshlet = 0;
		uint32_t MeshletCount = 0;
	};
	static_assert(sizeof(MeshletWorkItem) == 12, "MeshletWorkItem must match Common/MeshletData.glsl's std430 layout");

	// Mirrors VkDispatchIndirectCommand's layout exactly (same field order and
	// widths), same reasoning as IndirectDrawCommand mirroring
	// VkDrawIndexedIndirectCommand. Written by InstanceCull.comp, consumed by
	// vkCmdDispatchIndirect (ComputeCommandList::DispatchIndirect).
	struct DispatchIndirectCommand
	{
		uint32_t X = 0;
		uint32_t Y = 0;
		uint32_t Z = 0;
	};
	static_assert(sizeof(DispatchIndirectCommand) == 12, "DispatchIndirectCommand must match VkDispatchIndirectCommand's layout");

	// Normalized inward-facing frustum planes in left, right, bottom, top, near, far order.
	// ConeTestReference is a camera position for perspective or a unit direction for orthographic views.
	CullView BuildCullView(const glm::mat4& viewProjection, const glm::vec3& coneTestReference, uint32_t flags = CullView_None);

	// Camera data matching the HZB being sampled; layout mirrors GLSL.
	struct HZBTestView
	{
		glm::mat4 View{};
		float P00 = 0.0f;
		float P11 = 0.0f;
		float Proj22 = 0.0f;
		float Proj32 = 0.0f;
		float ZNear = 0.0f;
		float _Padding0 = 0.0f;
		float _Padding1 = 0.0f;
		float _Padding2 = 0.0f;
	};
	static_assert(sizeof(HZBTestView) == 96, "HZBTestView must match Common/HZBTest.glsl's std430 layout");

	// Builds an HZBTestView from a camera's view matrix and (GLM,
	// GLM_FORCE_DEPTH_ZERO_TO_ONE, right-handed) projection matrix.
	HZBTestView BuildHZBTestView(const glm::mat4& view, const glm::mat4& projection);

	struct MeshletCullHZBParams
	{
		bool Enabled = false;
		uint64_t TestViewBufferAddress = 0;
		bool UseMinmaxSampler = false;
		glm::vec2 Mip0Size{};
		uint32_t MipCount = 0;
		// Queue initial HZB rejects for retest instead of discarding them.
		bool QueueOccludedMeshletsForRetest = false;
		uint32_t MaxRetestChunksPerView = 0;
		// Capture final HZB rejects for the debug overlay only.
		bool DebugCaptureRejects = false;
	};

	// Owns culling pipelines, per-frame buffers and instance/meshlet dispatch recording.
	class InstanceCulling
	{
	public:
		InstanceCulling();
		~InstanceCulling();

		InstanceCulling(const InstanceCulling&) = delete;
		InstanceCulling& operator=(const InstanceCulling&) = delete;

		// Rewrites this frame-in-flight's CullView buffer. Host-visible,
		// CPU-written before the submit -- same reasoning as
		// RenderScene::BuildInstanceBuffer.
		void UploadViews(uint32_t frameIndex, std::span<const CullView> views);

		// Ensures this frame-in-flight's output args buffer holds
		// viewCount * drawCommandCapacityPerView IndirectDrawCommand slots,
		// recreating it only when it grows -- same capacity-tracking pattern
		// as RenderScene::BuildIndirectArgs.
		void EnsureArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t drawCommandCapacityPerView);

		Handle<GPUBuffer> GetArgsBuffer(CullPhase phase, uint32_t frameIndex) const { return m_DrawCommandBuffers[(size_t)phase][frameIndex]; }

		// Byte offset of one view's region within GetArgsBuffer(frameIndex).
		// Consumers add a bucket's first argument slot * sizeof(IndirectDrawCommand)
		// on top, exactly like RenderScene's single-view CPU args buffer.
		static uint64_t GetViewByteOffset(uint32_t view, uint32_t drawCommandCapacityPerView);

		// Six counter regions: instances, triangles, meshlet draws, frustum rejects, cone rejects and HZB rejects.
		// Each region is indexed by view * RasterBucketCount + bucket.
		void EnsureCountCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount);

		Handle<GPUBuffer> GetCountBuffer(CullPhase phase, uint32_t frameIndex) const { return m_CullingCounterBuffers[(size_t)phase][frameIndex]; }
		// Byte offset of one (view, bucket) pair's uint32 within
		// GetCountBuffer(frameIndex) -- what DrawIndexedIndirectCount's
		// countOffset needs. Pass the active view count to select the meshlet draw region.
		static uint64_t GetCountByteOffset(uint32_t view, uint32_t bucket, uint32_t meshletViewCount = 0);

		// Clear counters before culling using a transfer write; fixed-slot mode still needs statistics.
		void ClearCounts(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// One thread per instance/view; meshlet mode emits work items instead of draw commands.
		// Declare output writes and counter read/write access before dispatch; shadow views always use initial buffers.
		void Dispatch(
			ComputeCommandList& compute,
			uint32_t frameIndex,
			uint64_t instanceBufferAddress,
			uint32_t instanceCount,
			uint32_t viewCount,
			CullCompactionMode compactionMode,
			const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
			uint32_t drawCommandCapacityPerView,
			bool useMeshletGranularity,
			uint32_t maxChunksPerView,
			uint32_t maxRetestChunksPerView,
			bool debugForceMainViewToRetest = false) const;

		// Ensures this frame-in-flight's work-item buffer holds
		// viewCount * maxChunksPerView MeshletWorkItem slots. Only sized when
		// Granularity: Meshlet is active.
		void EnsureWorkItemCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t maxChunksPerView);
		Handle<GPUBuffer> GetWorkItemBuffer(CullPhase phase, uint32_t frameIndex) const { return m_WorkItemBuffers[(size_t)phase][frameIndex]; }
		// Byte offset of one view's region within GetWorkItemBuffer(frameIndex).
		static uint64_t GetWorkItemViewByteOffset(uint32_t view, uint32_t maxChunksPerView);

		// Ensures this frame-in-flight's dispatch-args buffer holds
		// viewCount DispatchIndirectCommand slots, one per view -- what
		// MeshletCull's vkCmdDispatchIndirect reads (ComputeCommandList::
		// DispatchIndirect).
		void EnsureDispatchArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount);
		Handle<GPUBuffer> GetDispatchArgsBuffer(CullPhase phase, uint32_t frameIndex) const { return m_DispatchArgsBuffers[(size_t)phase][frameIndex]; }
		static uint64_t GetDispatchArgsByteOffset(uint32_t view);

		// Initialize each indirect dispatch to {0, 1, 1}; culling atomically increments x.
		// vkCmdFillBuffer requires separate writes for different field values.
		void ClearDispatchArgs(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// Each draw command slot has a corresponding VisibleMeshlet read through gl_InstanceIndex.
		void EnsureVisibleMeshletCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t drawCommandCapacityPerView);
		Handle<GPUBuffer> GetVisibleMeshletBuffer(CullPhase phase, uint32_t frameIndex) const { return m_VisibleMeshletBuffers[(size_t)phase][frameIndex]; }

		// One indirect dispatch per view, with 64 threads per work item.
		// Declare indirect/work-item/bounds reads and output writes; initial HZB rejects may be queued for retest.
		void DispatchMeshletCull(
			ComputeCommandList& compute,
			CullPhase phase,
			uint32_t frameIndex,
			uint64_t instanceBufferAddress,
			uint64_t meshletRangeBufferAddress,
			uint64_t meshletBoundsBufferAddress,
			uint32_t viewCount,
			uint32_t drawCommandCapacityPerView,
			uint32_t maxChunksPerView,
			const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
			bool useSubgroupCompaction,
			bool useConeCulling,
			const MeshletCullHZBParams& hzbParams) const;

		// Rewrites this frame-in-flight's HZBTestView buffer (one 1-entry
		// host-visible buffer per phase, same upload pattern as UploadViews).
		void UploadHZBTestView(CullPhase phase, uint32_t frameIndex, const HZBTestView& view);
		uint64_t GetHZBTestViewBufferAddress(CullPhase phase, uint32_t frameIndex) const;

		// Rebinds MeshletCull's HZB sampler to hzbFullChainSampledView --
		// call once after HZBBuilder construction and after every
		// HZBBuilder::Resize.
		void SetHZBView(Handle<ImageView> hzbFullChainSampledView);

		// Declare a transfer read of the counter buffer before copying it to host-visible readback.
		// Instance and triangle regions belong to initial culling; meshlet regions exist in both stages.
		void CopyCountsToReadback(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// Read the previous counters for this frame slot after its fence wait, before reusing its buffers.
		// Returns an empty span before the slot has completed a readback.
		std::span<const uint32_t> ReadVisibleCounts(CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// Capture finally rejected meshlets for a depth-tested overlay without writing scene depth.
		// Capacity must cover all views; the shader bounds-checks the flat output buffer.
		void EnsureDebugHZBRejectCapacity(uint32_t frameIndex, uint32_t capacity);
		Handle<GPUBuffer> GetDebugHZBRejectArgsBuffer(uint32_t frameIndex) const { return m_DebugHZBRejectArgsBuffers[frameIndex]; }
		Handle<GPUBuffer> GetDebugHZBRejectVisibleMeshletBuffer(uint32_t frameIndex) const { return m_DebugHZBRejectVisibleMeshletBuffers[frameIndex]; }
		Handle<GPUBuffer> GetDebugHZBRejectCountBuffer(uint32_t frameIndex) const { return m_DebugHZBRejectCountBuffers[frameIndex]; }
		// Upper bound for the overlay pass's indirect draw count (see
		// RenderPreDepthPass's IndirectDrawCount) -- the slot count last
		// passed to EnsureDebugHZBRejectCapacity for this frame slot.
		uint32_t GetDebugHZBRejectCapacity(uint32_t frameIndex) const { return m_DebugHZBRejectCapacity[frameIndex]; }
		// Clear the debug draw count before the occlusion retest whenever reject capture is enabled.
		void ClearDebugHZBRejectCount(ComputeCommandList& compute, uint32_t frameIndex) const;

	private:
		static constexpr uint32_t FrameCount = 3;

		Handle<ComputePipeline> m_InstanceCullPipeline;
		Handle<ComputePipeline> m_MeshletCullPipeline;
		// MeshletCull's HZB occlusion-test sampler binding (set 0) -- one
		// BindGroup, rebuilt by SetHZBView whenever the HZB resizes.
		Handle<BindGroupLayout> m_HZBBindGroupLayout;
		Handle<BindGroup> m_HZBBindGroup;
		// Phase-independent: one InstanceCull dispatch, one view list, either way.
		std::array<Handle<GPUBuffer>, FrameCount> m_CullViewBuffers;
		std::array<uint32_t, FrameCount> m_CullViewCapacity{};
		// The initial stage uses the previous HZB camera; the retest uses the current camera.
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_HZBTestViewBuffers;
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_DrawCommandBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_DrawCommandCapacity{};
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_CullingCounterBuffers;
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_ReadbackBuffers;
		mutable std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_ReadbackViewCounts{};
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_CountCapacity{}; // viewCount, not slot count
		// Only sized/used in Granularity: Meshlet mode.
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_WorkItemBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_WorkItemCapacity{}; // maxChunksPerView, not slot count
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_DispatchArgsBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_DispatchArgsCapacity{}; // viewCount
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_VisibleMeshletBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_VisibleMeshletCapacity{}; // slot count, same convention as m_DrawCommandCapacity
		// "Debug: visualize dropped-by-HZB meshlets" -- phase-independent,
		// see EnsureDebugHZBRejectCapacity's comment.
		std::array<Handle<GPUBuffer>, FrameCount> m_DebugHZBRejectArgsBuffers;
		std::array<Handle<GPUBuffer>, FrameCount> m_DebugHZBRejectVisibleMeshletBuffers;
		std::array<Handle<GPUBuffer>, FrameCount> m_DebugHZBRejectCountBuffers;
		std::array<uint32_t, FrameCount> m_DebugHZBRejectCapacity{}; // slot count
		// Scratch buffer ReadVisibleCounts() reads the mapped readback memory
		// into and returns a view of -- reused across calls instead of
		// allocating every call, mutable since the span it returns is logically
		// const output, not hidden object state.
		mutable std::vector<uint32_t> m_VisibleCountsScratch;
	};
}
