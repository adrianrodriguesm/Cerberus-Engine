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
	class ComputeCommandList;
	class ComputePipeline;
	struct GPUBuffer;

	// Compaction strategy for the InstanceCull compute pass's output args --
	// see docs/tasks/done/T6-gpu-instance-culling.md steps 2-3. Both write
	// the same per-view IndirectDrawCommand array (GetArgsBuffer); only
	// Compact additionally allocates compacted slots via GetCountBuffer and
	// is consumed with DrawIndexedIndirectCount instead of DrawIndexedIndirect.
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

	// Owns the InstanceCull/MeshletCull compute pipelines and this renderer's
	// per-frame-in-flight CullView/output-args buffers, and records the
	// two-stage culling dispatch. Data + functions with real state/lifetime
	// (the pipeline, the GPU buffers), so a concrete class rather than free
	// functions (CLAUDE.md section 3); no inheritance, reusable by any
	// SceneRenderer even though only HybridDeferredSceneRenderer constructs
	// one today.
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
		void EnsureArgsCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView);

		Handle<GPUBuffer> GetArgsBuffer(uint32_t frameIndex) const { return m_ArgsBuffers[frameIndex]; }

		// Byte offset of one view's region within GetArgsBuffer(frameIndex).
		// Consumers add a bucket's first argument slot * sizeof(IndirectDrawCommand)
		// on top, exactly like RenderScene's single-view CPU args buffer.
		static uint64_t GetViewByteOffset(uint32_t view, uint32_t argsPerView);

		// Ensures this frame-in-flight's Count buffer -- five back-to-back
		// regions of viewCount * RasterBucketCount uint32 counters each:
		// visible-instance, visible-triangle, meshlet-draw, meshlet-frustum-
		// culled, meshlet-cone-culled. All five use [view * RasterBucketCount + bucket] indexing
		// and are copied to the host-visible readback buffer. Call before
		// ClearCounts()/Dispatch().
		void EnsureCountCapacity(uint32_t frameIndex, uint32_t viewCount);

		Handle<GPUBuffer> GetCountBuffer(uint32_t frameIndex) const { return m_CountBuffers[frameIndex]; }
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
		void ClearCounts(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const;

		// Records the InstanceCull dispatch: one thread per (instance, view).
		// In ZeroInstance mode every instance writes its own fixed slot in
		// GetArgsBuffer(frameIndex) (InstanceCount 0 if culled, 1 if visible);
		// in Compact mode only visible instances write, to a slot allocated
		// from GetCountBuffer(frameIndex) within their bucket's
		// [bucketRanges[b].FirstInstance, +Count) region. Either way,
		// GetCountBuffer(frameIndex) ends the dispatch holding each (view,
		// bucket)'s visible-instance count. When useMeshletGranularity, visible
		// instances append MeshletWorkItem chunks to GetWorkItemBuffer and
		// bump GetDispatchArgsBuffer's per-view chunk count, instead of
		// writing OutArgs directly -- the later MeshletCull dispatch (below)
		// does that. Call from inside an
		// AddComputePass execute callback, after the pass has declared
		// WriteBuffer on the args/work-item/dispatch-args buffers and
		// ReadWriteBuffer on the Count buffer.
		void Dispatch(
			ComputeCommandList& compute,
			uint32_t frameIndex,
			uint64_t instanceBufferAddress,
			uint32_t instanceCount,
			uint32_t viewCount,
			CullCompactionMode compactionMode,
			const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
			uint32_t argsPerView,
			bool useMeshletGranularity,
			uint32_t maxChunksPerView) const;

		// Ensures this frame-in-flight's work-item buffer holds
		// viewCount * maxChunksPerView MeshletWorkItem slots. Only sized when
		// Granularity: Meshlet is active.
		void EnsureWorkItemCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t maxChunksPerView);
		Handle<GPUBuffer> GetWorkItemBuffer(uint32_t frameIndex) const { return m_WorkItemBuffers[frameIndex]; }
		// Byte offset of one view's region within GetWorkItemBuffer(frameIndex).
		static uint64_t GetWorkItemViewByteOffset(uint32_t view, uint32_t maxChunksPerView);

		// Ensures this frame-in-flight's dispatch-args buffer holds
		// viewCount DispatchIndirectCommand slots, one per view -- what
		// MeshletCull's vkCmdDispatchIndirect reads (ComputeCommandList::
		// DispatchIndirect).
		void EnsureDispatchArgsCapacity(uint32_t frameIndex, uint32_t viewCount);
		Handle<GPUBuffer> GetDispatchArgsBuffer(uint32_t frameIndex) const { return m_DispatchArgsBuffers[frameIndex]; }
		static uint64_t GetDispatchArgsByteOffset(uint32_t view);

		// Zeroes this frame-in-flight's dispatch-args buffer to { x = 0 (the
		// chunk count InstanceCull's Dispatch atomically adds to), y = 1,
		// z = 1 }, one small FillBuffer per field per view (viewCount is at
		// most 1 + ShadowCascadeCount, so this is a handful of calls) --
		// vkCmdFillBuffer can only write one repeated 4-byte value per call,
		// so x/y/z can't be cleared to different values in one call. Call
		// from the same "CullClear" pass as ClearCounts, before Dispatch().
		void ClearDispatchArgs(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const;

		// Ensures this frame-in-flight's visible-meshlet buffer holds the same
		// viewCount * argsPerView slots as GetArgsBuffer(frameIndex) -- every
		// MeshletCull-written draw slot has a matching VisibleMeshlet entry at
		// the same index, read by the raster vertex shaders through
		// gl_InstanceIndex.
		void EnsureVisibleMeshletCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView);
		Handle<GPUBuffer> GetVisibleMeshletBuffer(uint32_t frameIndex) const { return m_VisibleMeshletBuffers[frameIndex]; }

		// Records MeshletCull: one indirect dispatch per view (GetDispatchArgsBuffer's
		// per-view slot gives that view's chunk count), one workgroup (64
		// threads) per chunk, one thread per meshlet. Tests each meshlet's
		// world-space bounding sphere (meshletBoundsBufferAddress, transformed
		// by the instance's WorldTransform) against that view's frustum, then
		// (when useConeCulling, and the instance's bucket isn't two-sided and
		// its scale isn't flagged non-uniform) its cone against backface
		// visibility. A surviving meshlet appends one VisibleMeshlet + one
		// indexed IndirectDrawCommand to GetVisibleMeshletBuffer/GetArgsBuffer
		// and bumps the (view, bucket) meshlet-draw counter in GetCountBuffer
		// that DrawIndexedIndirectCount already reads (GetCountByteOffset's
		// meshletViewCount region); a culled one only bumps the frustum- or
		// cone-culled region instead. When useSubgroupCompaction, surviving
		// threads reserve their output slot via one subgroupBallot-based
		// atomicAdd per subgroup instead of one atomicAdd per thread -- same
		// output, fewer atomics contending on the same counter. Call from
		// inside an AddComputePass execute callback, after the pass has
		// declared ReadIndirectArgs on the dispatch-args buffer, ReadBuffer
		// on the work-item/meshlet-range/meshlet-bounds buffers, and
		// WriteBuffer/ReadWriteBuffer on the args/visible-meshlet/count
		// buffers.
		void DispatchMeshletCull(
			ComputeCommandList& compute,
			uint32_t frameIndex,
			uint64_t instanceBufferAddress,
			uint64_t meshletRangeBufferAddress,
			uint64_t meshletBoundsBufferAddress,
			uint32_t viewCount,
			uint32_t argsPerView,
			uint32_t maxChunksPerView,
			const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
			bool useSubgroupCompaction,
			bool useConeCulling) const;

		// Copies this frame-in-flight's Count buffer into its host-visible
		// readback buffer. Call from a "InstanceCullReadback" compute pass's
		// execute callback, registered after the InstanceCull pass, with that
		// pass having declared ReadTransfer on the imported Count buffer.
		void CopyCountsToReadback(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const;

		// Visible-instance/-triangle counts from the readback
		// CopyCountsToReadback wrote FrameCount frames ago for this exact
		// frameIndex -- by the time that slot is reused, the frame-in-flight
		// fence wait already guarantees the GPU copy finished, the same
		// latency/reasoning as every other per-frame-in-flight buffer here.
		// Call at the very start of this frame's Render(), before this
		// frame's EnsureCountCapacity/ClearCounts/Dispatch/
		// CopyCountsToReadback touch frameIndex's slot again. Layout: visible
		// instances at [view * RasterBucketCount + bucket], visible triangles
		// (sum of IndexCount/3 over visible instances) at the same index
		// offset by viewCount * RasterBucketCount. Empty if nothing has been
		// read back for frameIndex yet (first FrameCount frames).
		std::span<const uint32_t> ReadVisibleCounts(uint32_t frameIndex, uint32_t viewCount) const;

	private:
		static constexpr uint32_t FrameCount = 3;

		Handle<ComputePipeline> m_Pipeline;
		Handle<ComputePipeline> m_MeshletCullPipeline;
		std::array<Handle<GPUBuffer>, FrameCount> m_CullViewBuffers;
		std::array<uint32_t, FrameCount> m_CullViewCapacity{};
		std::array<Handle<GPUBuffer>, FrameCount> m_ArgsBuffers;
		std::array<uint32_t, FrameCount> m_ArgsCapacity{};
		std::array<Handle<GPUBuffer>, FrameCount> m_CountBuffers;
		std::array<Handle<GPUBuffer>, FrameCount> m_ReadbackBuffers;
		mutable std::array<uint32_t, FrameCount> m_ReadbackViewCounts{};
		std::array<uint32_t, FrameCount> m_CountCapacity{}; // viewCount, not slot count
		// Only sized/used in Granularity: Meshlet mode.
		std::array<Handle<GPUBuffer>, FrameCount> m_WorkItemBuffers;
		std::array<uint32_t, FrameCount> m_WorkItemCapacity{}; // maxChunksPerView, not slot count
		std::array<Handle<GPUBuffer>, FrameCount> m_DispatchArgsBuffers;
		std::array<uint32_t, FrameCount> m_DispatchArgsCapacity{}; // viewCount
		std::array<Handle<GPUBuffer>, FrameCount> m_VisibleMeshletBuffers;
		std::array<uint32_t, FrameCount> m_VisibleMeshletCapacity{}; // slot count, same convention as m_ArgsCapacity
		// Scratch buffer ReadVisibleCounts() reads the mapped readback memory
		// into and returns a view of -- reused across calls instead of
		// allocating every call, mutable since the span it returns is logically
		// const output, not hidden object state.
		mutable std::vector<uint32_t> m_VisibleCountsScratch;
	};
}
