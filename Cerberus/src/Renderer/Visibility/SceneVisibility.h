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
	// OcclusionRetest appends its accepted meshlets into Initial's own buffers too
	// (MeshletCull.comp's FLAG_ACCUMULATE_ACCEPTED) and has no VisibleMeshlets of its own.
	enum class CullPhase : uint32_t
	{
		Initial = 0,
		OcclusionRetest = 1,
	};
	constexpr uint32_t CullPhaseCount = 2;
	constexpr uint32_t VisibilityMeshletSlotLimit = 1u << 25; // PackVisibilityId in MeshletData.glsl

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
	// instance's meshlets (indexes into GeometryPool's ClusterIndexRange table via
	// GPUSubmeshGeometry::MeshletOffset). Mirrors Common/MeshletData.glsl's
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

	// Vulkan consumes X/Y/Z; shaders use WorkGroupCount (requests, clamped for bounded queues) to guard padded dispatches.
	struct DispatchIndirectCommand
	{
		uint32_t X = 0;
		uint32_t Y = 0;
		uint32_t Z = 0;
		uint32_t WorkGroupCount = 0;
	};
	static_assert(sizeof(DispatchIndirectCommand) == 16);
	static_assert(offsetof(DispatchIndirectCommand, WorkGroupCount) == 12);

	// The first three fields mirror VkDrawMeshTasksIndirectCommandEXT. The mesh
	// shader reads the trailing admitted count and bucket-relative offset to
	// address its P1/P2 slice and reject padded workgroups.
	struct MeshTaskIndirectCommand
	{
		uint32_t GroupCountX = 0;
		uint32_t GroupCountY = 0;
		uint32_t GroupCountZ = 0;
		uint32_t VisibleMeshletCount = 0;
		uint32_t FirstVisibleMeshlet = 0; // offset within the bucket (P2 starts after P1)
	};
	static_assert(sizeof(MeshTaskIndirectCommand) == 20, "MeshTaskIndirectCommand must match Common/MeshTaskIndirectCommand.glsl's layout");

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

	// HZB test inputs shared by InstanceCull.comp and InstanceCullOcclusionRetest.comp.
	struct InstanceCullHZBParams
	{
		bool Enabled = false;
		uint64_t TestViewBufferAddress = 0;
		bool UseMinmaxSampler = false;
		glm::vec2 Mip0Size{};
		uint32_t MipCount = 0;
	};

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
	class SceneVisibility
	{
	public:
		static constexpr uint32_t FrameCount = 3;
		static constexpr uint32_t RequestedVisibleCountRegion = 12;
		static constexpr uint32_t RequestedRetestCountRegion = 13;

		struct AllocationStats
		{
			uint32_t InitialDrawSlots = 0;
			uint32_t RetestDrawSlots = 0;
			uint32_t VisibleSlots = 0;
			uint32_t InitialWorkItems = 0;
			uint32_t RetestWorkItems = 0;

			uint64_t GetPayloadBytes() const
			{
				return (uint64_t(InitialDrawSlots) + RetestDrawSlots) * sizeof(IndirectDrawCommand)
					+ uint64_t(VisibleSlots) * sizeof(VisibleMeshlet)
					+ (uint64_t(InitialWorkItems) + RetestWorkItems) * sizeof(MeshletWorkItem);
			}
		};
		AllocationStats GetAllocationStats(uint32_t frameIndex) const;

		SceneVisibility();
		~SceneVisibility();

		SceneVisibility(const SceneVisibility&) = delete;
		SceneVisibility& operator=(const SceneVisibility&) = delete;

		// Rewrites this frame-in-flight's CullView buffer. Host-visible,
		// CPU-written before the submit -- same reasoning as
		// RenderScene::BuildInstanceBuffer.
		void UploadViews(uint32_t frameIndex, std::span<const CullView> views);

		// Ensures this frame-in-flight's indirect draw-args buffer holds
		// viewCount * drawCommandCapacityPerView IndirectDrawCommand slots,
		// recreating it only when it grows -- same capacity-tracking pattern
		// as RenderScene::BuildIndirectArgs.
		void EnsureIndirectDrawArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t drawCommandCapacityPerView);

		Handle<GPUBuffer> GetIndirectDrawArgsBuffer(CullPhase phase, uint32_t frameIndex) const { return m_FrameResources[frameIndex].Phases[(size_t)phase].IndirectDrawArgs.Buffer; }

		// Byte offset of one view's region within GetIndirectDrawArgsBuffer(frameIndex).
		// Consumers add a bucket's first argument slot * sizeof(IndirectDrawCommand)
		// on top, exactly like RenderScene's single-view CPU args buffer.
		static uint64_t GetIndirectDrawArgsViewByteOffset(uint32_t view, uint32_t drawCommandCapacityPerView);

		// Counter regions share view/bucket indexing; the final two preserve demand before clamping.
		void EnsureCountCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount);

		Handle<GPUBuffer> GetCountBuffer(CullPhase phase, uint32_t frameIndex) const { return m_FrameResources[frameIndex].Phases[(size_t)phase].Counts.Buffer; }
		// Byte offset of one (view, bucket) pair's uint32 within
		// GetCountBuffer(frameIndex) -- what DrawIndexedIndirectCount's
		// countOffset needs. Pass the active view count to select the meshlet draw region.
		static uint64_t GetCountByteOffset(uint32_t view, uint32_t bucket, uint32_t meshletViewCount = 0);

		// Ensures this frame-in-flight's mesh-task indirect-args buffer holds
		// viewCount * RasterBucketCount MeshTaskIndirectCommand slots -- one
		// per (view, bucket), the same domain BuildMeshTaskArgs.comp reads
		// Counts from (GetCountByteOffset's meshletViewCount region). One
		// buffer per CullPhase: Initial's own count (read before occlusion
		// retest writes into it) and OcclusionRetest's own count (its
		// newly-accepted meshlets this frame) are each needed at a different
		// point in the frame, mirroring the indexed path's own PreDepth P1/P2 split.
		void EnsureMeshTaskArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount);
		Handle<GPUBuffer> GetMeshTaskArgsBuffer(CullPhase phase, uint32_t frameIndex) const { return m_FrameResources[frameIndex].Phases[(size_t)phase].MeshTaskArgs.Buffer; }
		static uint64_t GetMeshTaskArgsByteOffset(uint32_t view, uint32_t bucket);

		// Clamp request counts after culling, before any indirect draw or readback.
		// Optionally emit mesh-task args in the same dispatch. Retest also clamps
		// the accumulated count and, if enabled, the HZB debug draw count.
		// Declare read/write access for count buffers, a retest dispatch-args read in P2, and a write for mesh-task args.
		void DispatchFinalizeMeshletCounts(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t meshletCountViewOffset,
			const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges, bool writeMeshTaskArgs, bool clampDebugCount,
			uint32_t maxMeshWorkGroupCountX, uint32_t maxMeshWorkGroupCountY, uint32_t maxMeshWorkGroupTotalCount) const;

		// Clear counters before culling using a transfer write; fixed-slot mode still needs statistics.
		void ClearCounts(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// One thread per instance/view; meshlet mode emits work items instead of draw commands.
		// Declare output writes and counter read/write access before dispatch; shadow views always use initial buffers.
		void DispatchInstanceCulling(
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
			bool debugForceMainViewToRetest = false,
			const InstanceCullHZBParams& hzbParams = {}) const;

		// Ensures this frame-in-flight's work-item buffer holds
		// viewCount * maxChunksPerView MeshletWorkItem slots. Only sized when
		// Granularity: Meshlet is active.
		void EnsureWorkItemCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t maxChunksPerView);
		Handle<GPUBuffer> GetWorkItemBuffer(CullPhase phase, uint32_t frameIndex) const { return m_FrameResources[frameIndex].Phases[(size_t)phase].MeshletWorkItems.Buffer; }
		// Byte offset of one view's region within GetWorkItemBuffer(frameIndex).
		static uint64_t GetWorkItemViewByteOffset(uint32_t view, uint32_t maxChunksPerView);

		// Ensures this frame-in-flight's indirect dispatch-args buffer holds
		// viewCount DispatchIndirectCommand slots, one per view -- what
		// MeshletCull's vkCmdDispatchIndirect reads (ComputeCommandList::
		// DispatchIndirect).
		void EnsureIndirectDispatchArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount);
		Handle<GPUBuffer> GetIndirectDispatchArgsBuffer(CullPhase phase, uint32_t frameIndex) const { return m_FrameResources[frameIndex].Phases[(size_t)phase].IndirectDispatchArgs.Buffer; }
		static uint64_t GetIndirectDispatchArgsByteOffset(uint32_t view);

		// Initialize each indirect dispatch to {0, 1, 1}; culling atomically increments x.
		// vkCmdFillBuffer requires separate writes for different field values.
		void ClearIndirectDispatchArgs(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// Each draw command slot has a corresponding VisibleMeshlet read through gl_InstanceIndex.
		void EnsureVisibleMeshletCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t drawCommandCapacityPerView);
		Handle<GPUBuffer> GetVisibleMeshletBuffer(CullPhase phase, uint32_t frameIndex) const { return m_FrameResources[frameIndex].Phases[(size_t)phase].VisibleMeshlets.Buffer; }

		// One indirect dispatch per view, with 64 threads per work item.
		// Declare indirect/work-item/bounds reads and output writes; initial HZB rejects may be queued for retest.
		// phase == OcclusionRetest additionally appends every accepted meshlet into
		// Phases[Initial]'s own IndirectDrawArgs/VisibleMeshlets/Counts (see CullPhase's
		// comment) -- the caller only needs to declare the RenderGraph write on those too.
		void DispatchMeshletCulling(
			ComputeCommandList& compute,
			CullPhase phase,
			uint32_t frameIndex,
			uint64_t instanceBufferAddress,
			uint64_t clusterIndexRangeBufferAddress,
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

		// Rebind the shared HZB sampler after creation or resize.
		void SetHZBView(Handle<ImageView> hzbFullChainSampledView);

		// Declare a transfer read of the counter buffer before copying it to host-visible readback.
		// Instance and triangle regions belong to initial culling; meshlet regions exist in both stages.
		void CopyCountsToReadback(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// Read the previous counters for this frame slot after its fence wait, before reusing its buffers.
		// Returns an empty span before the slot has completed a readback.
		std::span<const uint32_t> ReadVisibleCounts(CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;
		void InvalidateReadback(CullPhase phase, uint32_t frameIndex)
		{
			m_FrameResources[frameIndex].Phases[(size_t)phase].ReadbackViewCount = 0;
		}

		// Capture finally rejected meshlets for a depth-tested overlay without writing scene depth.
		// Capacity covers the main view; the shader bounds-checks the flat output buffer.
		void EnsureDebugHZBRejectCapacity(uint32_t frameIndex, uint32_t capacity);
		Handle<GPUBuffer> GetDebugHZBRejectArgsBuffer(uint32_t frameIndex) const { return m_FrameResources[frameIndex].DebugHZBRejects.IndirectDrawArgsBuffer; }
		Handle<GPUBuffer> GetDebugHZBRejectVisibleMeshletBuffer(uint32_t frameIndex) const { return m_FrameResources[frameIndex].DebugHZBRejects.VisibleMeshletBuffer; }
		Handle<GPUBuffer> GetDebugHZBRejectCountBuffer(uint32_t frameIndex) const { return m_FrameResources[frameIndex].DebugHZBRejects.CountBuffer; }
		// Upper bound for the overlay pass's indirect draw count (see
		// RenderPreDepthPass's IndirectDrawCount) -- the slot count last
		// passed to EnsureDebugHZBRejectCapacity for this frame slot.
		uint32_t GetDebugHZBRejectCapacity(uint32_t frameIndex) const { return m_FrameResources[frameIndex].DebugHZBRejects.Capacity; }
		// Clear the debug draw count before the occlusion retest whenever reject capture is enabled.
		void ClearDebugHZBRejectCount(ComputeCommandList& compute, uint32_t frameIndex) const;

		// Pending instance retest work: deferred instance indices, consumed
		// entirely by DispatchInstanceOcclusionRetest; also lazily creates
		// its indirect dispatch-args buffer.
		void EnsureInstanceRetestCapacity(uint32_t frameIndex, uint32_t instanceCount);
		Handle<GPUBuffer> GetInstanceRetestBuffer(uint32_t frameIndex) const { return m_FrameResources[frameIndex].InstanceRetest.Instances.Buffer; }
		Handle<GPUBuffer> GetInstanceRetestIndirectDispatchArgsBuffer(uint32_t frameIndex) const { return m_FrameResources[frameIndex].InstanceRetest.IndirectDispatchArgsBuffer; }
		// Initialize the single indirect dispatch to {0, 1, 1}; the pretest atomically increments x.
		void ClearInstanceRetestIndirectDispatchArgs(ComputeCommandList& compute, uint32_t frameIndex) const;

		// One workgroup per deferred instance; recovered instances feed the
		// OcclusionRetest phase's existing meshlet work-item buffer.
		void DispatchInstanceOcclusionRetest(
			ComputeCommandList& compute,
			uint32_t frameIndex,
			uint64_t instanceBufferAddress,
			uint32_t viewCount,
			uint32_t maxRetestChunksPerView,
			const InstanceCullHZBParams& hzbParams) const;

	private:

		Handle<ComputePipeline> m_InstanceCullPipeline;
		Handle<ComputePipeline> m_MeshletCullPipeline;
		Handle<ComputePipeline> m_InstanceOcclusionRetestPipeline;
		Handle<ComputePipeline> m_BuildMeshTaskArgsPipeline;
		// Shared HZB sampler binding for all three culling pipelines.
		Handle<BindGroupLayout> m_HZBBindGroupLayout;
		Handle<BindGroup> m_HZBBindGroup;
		struct VisibilityBuffer
		{
			Handle<GPUBuffer> Buffer;
			// Number of elements allocated in memory
			uint32_t Capacity = 0;
		};

		struct VisibilityPhaseResources
		{
			Handle<GPUBuffer> HZBTestViewBuffer;
			VisibilityBuffer IndirectDrawArgs; // Total draw slots.
			VisibilityBuffer Counts; // View count.
			Handle<GPUBuffer> ReadbackBuffer;
			mutable uint32_t ReadbackViewCount = 0;
			VisibilityBuffer MeshletWorkItems; // Total chunk slots across views.
			VisibilityBuffer IndirectDispatchArgs; // View count.
			VisibilityBuffer VisibleMeshlets; // Total draw slots.
			VisibilityBuffer MeshTaskArgs; // viewCount * RasterBucketCount slots, this phase's own count.
		};

		// Pending instance retest work: consumed entirely by
		// DispatchInstanceOcclusionRetest, never read afterward this frame.
		struct InstanceRetestResources
		{
			VisibilityBuffer Instances; // Instance count.
			Handle<GPUBuffer> IndirectDispatchArgsBuffer;
		};

		struct DebugHZBRejectResources
		{
			Handle<GPUBuffer> IndirectDrawArgsBuffer;
			Handle<GPUBuffer> VisibleMeshletBuffer;
			Handle<GPUBuffer> CountBuffer;
			uint32_t Capacity = 0; // Shared draw slot count.
		};

		struct VisibilityFrameResources
		{
			VisibilityBuffer CullViews;
			std::array<VisibilityPhaseResources, CullPhaseCount> Phases;
			InstanceRetestResources InstanceRetest;
			DebugHZBRejectResources DebugHZBRejects;
		};

		std::array<VisibilityFrameResources, FrameCount> m_FrameResources{};
		// Scratch buffer ReadVisibleCounts() reads the mapped readback memory
		// into and returns a view of -- reused across calls instead of
		// allocating every call, mutable since the span it returns is logically
		// const output, not hidden object state.
		mutable std::vector<uint32_t> m_VisibleCountsScratch;
	};
}
