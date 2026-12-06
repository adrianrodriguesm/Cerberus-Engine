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
		// Deterministic, no compaction: every instance writes its own fixed
		// slot (InstanceCount 0 if culled, 1 if visible). Reference mode --
		// see the task doc's "Known risks" on Compact's draw-order flicker.
		ZeroInstance,
		// Only visible instances write, to a slot atomically allocated within
		// their bucket's region.
		Compact,
	};

	// Initial culling tests all views; only the main view may enter the current-frame HZB retest.
	enum class CullPhase : uint32_t
	{
		Phase1 = 0,
		Phase2 = 1,
	};
	constexpr uint32_t CullPhaseCount = 2;

	enum CullViewFlagBits : uint32_t
	{
		CullView_None = 0,
		// Shadow cascades: a caster between the light and the cascade's near
		// slice must still cast a shadow (docs/tasks/done/T6-gpu-instance-culling.md), so the compute shader skips the near plane for any view
		// with this flag instead of relying solely on ComputeShadowCascades'
		// nearPlaneOffset push-back.
		CullView_SkipNearPlane = 1u << 0,
		// Orthographic (shadow cascade) view: the meshlet cone test uses a
		// fixed view direction (ConeTestReference) instead of a camera
		// position, since parallel rays have no single origin.
		CullView_Orthographic = 1u << 1,
	};

	// One frustum (main camera or one shadow cascade) the instance-cull compute
	// shader tests every instance's WorldBoundingSphere against. Mirrors
	// Common/CullView.glsl's std430 layout exactly -- ViewProjection is kept
	// alongside the extracted planes only for debug visualization (e.g. drawing
	// the frozen frustum, docs/tasks/T6-...), the compute shader itself only
	// reads FrustumPlanes/Flags.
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

	// Gribb-Hartmann extraction of the 6 frustum half-space planes from a
	// combined view-projection matrix, normalized so each plane's xyz is a
	// unit normal pointing into the frustum: dot(plane.xyz, point) + plane.w
	// is that point's signed distance to the plane, and a sphere with
	// (distance < -radius) is fully outside it. Order is Left, Right, Bottom,
	// Top, Near, Far -- CullView_SkipNearPlane refers to index 4 in that order.
	// coneTestReference is the camera position for a perspective view, or a
	// fixed unit view direction for an orthographic one (pass
	// CullView_Orthographic in flags) -- see CullView::ConeTestReference.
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
		// viewCount * argsPerView IndirectDrawCommand slots,
		// recreating it only when it grows -- same capacity-tracking pattern
		// as RenderScene::BuildIndirectArgs.
		void EnsureArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t drawCommandCapacityPerView);

		Handle<GPUBuffer> GetArgsBuffer(CullPhase phase, uint32_t frameIndex) const { return m_DrawCommandBuffers[(size_t)phase][frameIndex]; }

		// Byte offset of one view's region within GetArgsBuffer(frameIndex).
		// Consumers add a bucket's first argument slot * sizeof(IndirectDrawCommand)
		// on top, exactly like RenderScene's single-view CPU args buffer.
		static uint64_t GetViewByteOffset(uint32_t view, uint32_t drawCommandCapacityPerView);

		// Ensures this frame-in-flight's Count buffer -- six back-to-back
		// regions of viewCount * RasterBucketCount uint32 counters each:
		// visible-instance, visible-triangle, meshlet-draw, meshlet-frustum-
		// culled, meshlet-cone-culled, meshlet-occluded-by-HZB. All six use [view * RasterBucketCount + bucket] indexing
		// and are copied to the host-visible readback buffer. Call before
		// ClearCounts()/Dispatch(). Creates a readback buffer for whichever
		// phase is passed -- see CopyCountsToReadback/ReadVisibleCounts for
		// which regions are meaningful per phase.
		void EnsureCountCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount);

		Handle<GPUBuffer> GetCountBuffer(CullPhase phase, uint32_t frameIndex) const { return m_CullingCounterBuffers[(size_t)phase][frameIndex]; }
		// Byte offset of one (view, bucket) pair's uint32 within
		// GetCountBuffer(frameIndex) -- what DrawIndexedIndirectCount's
		// countOffset needs. Pass the active view count to select the meshlet draw region.
		static uint64_t GetCountByteOffset(uint32_t view, uint32_t bucket, uint32_t meshletViewCount = 0);

		// Zeroes this frame-in-flight's Count buffer. Both compaction modes
		// need a clean counter every frame (Compact allocates slots from it;
		// ZeroInstance only uses it for stats, see Dispatch()) -- call from a
		// "CullClear" compute pass's execute callback, after the pass has
		// declared WriteTransfer on the imported Count buffer, before
		// InstanceCull's Dispatch().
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

		// Zeroes this frame-in-flight's dispatch-args buffer to { x = 0 (the
		// chunk count InstanceCull's Dispatch atomically adds to), y = 1,
		// z = 1 }, one small FillBuffer per field per view (viewCount is at
		// most 1 + ShadowCascadeCount, so this is a handful of calls) --
		// vkCmdFillBuffer can only write one repeated 4-byte value per call,
		// so x/y/z can't be cleared to different values in one call. Call
		// from the same "CullClear" pass as ClearCounts, before Dispatch().
		void ClearDispatchArgs(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// Ensures this frame-in-flight's visible-meshlet buffer holds the same
		// viewCount * argsPerView slots as GetArgsBuffer(frameIndex) -- every
		// MeshletCull-written draw slot has a matching VisibleMeshlet entry at
		// the same index, read by the raster vertex shaders through
		// gl_InstanceIndex.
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

		// Copies this frame-in-flight's Count buffer into its host-visible
		// readback buffer. Call from a readback compute pass's execute
		// callback -- "InstanceCullReadback" for Phase1 (registered after
		// InstanceCull), a similar pass for Phase2 (registered after
		// AddMeshletCullPhase2Pass's dispatch) -- with that pass having
		// declared ReadTransfer on the imported Count buffer. Phase1's
		// layout includes the visible-instance/-triangle regions (written by
		// InstanceCull, which always targets Phase1's CountBuffer regardless
		// of phase routing -- see InstanceCullPushConstants::CountBufferAddress);
		// Phase2's readback only ever has meaningful data in the meshlet-
		// draw/-culled regions (2 onward), since Phase2 never gets its own
		// InstanceCull dispatch.
		void CopyCountsToReadback(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const;

		// This phase's counters from the readback CopyCountsToReadback wrote
		// FrameCount frames ago for this exact frameIndex -- by the time
		// that slot is reused, the frame-in-flight fence wait already
		// guarantees the GPU copy finished, the same latency/reasoning as
		// every other per-frame-in-flight buffer here. Call at the very
		// start of this frame's Render(), before this frame's
		// EnsureCountCapacity/ClearCounts/Dispatch/CopyCountsToReadback
		// touch frameIndex's slot again. Layout: visible instances at
		// [view * RasterBucketCount + bucket] (Phase1 only, see
		// CopyCountsToReadback's comment), visible triangles at the same
		// index offset by viewCount * RasterBucketCount, then the four
		// meshlet-granularity regions GetMeshletCullStats reads (both
		// phases). Empty if nothing has been read back for frameIndex yet
		// (first FrameCount frames).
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
		// Zeroes the single draw-count scalar -- call once per frame before
		// DispatchMeshletCull's Phase2 call, gated the same way the debug
		// RG buffers are imported (debug toggle on and HZB occlusion on):
		// the writer (Phase2's dispatch) and reader (the overlay draw) are
		// gated identically, so a stale count left from the last "on" frame
		// is always overwritten before anything reads it again.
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
		// [CullPhase][frameIndex]: one 1-entry buffer each for MeshletCull's
		// HZB test -- Phase1's slot holds last frame's main view, Phase2's
		// this frame's (see HZBTestView's comment).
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
