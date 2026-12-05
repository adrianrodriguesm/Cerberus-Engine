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

	// Which phase's buffers a meshlet-granularity cull call reads/writes.
	// Phase1 is the frustum+cone(+HZB, main view only)-tested path; Phase2
	// is populated either by the main view's HZB-occluded rejects (MeshletCull
	// P1 forwarding them for a re-test against the current frame's own HZB)
	// or by the "Debug: force all to phase 2" toggle (main view only, see
	// InstanceCull.comp's DebugForceMainViewToPhase2) -- shadow cascades are
	// always Phase1.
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

	// The view+projection data MeshletCull's HZB occlusion test needs for
	// whichever frame built the HZB it's testing against -- last frame's
	// final camera for phase 1 (tested against the HZB as it stood before
	// this frame's own builds), this frame's own camera for phase 2 (tested
	// against the HZB phase 1 just rebuilt). Mirrors Common/HZBTest.glsl's
	// HZBTestView exactly.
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

	// Extra per-call data for DispatchMeshletCull's HZB occlusion test (T8
	// step 3). Enabled false skips the test entirely (invalid HZB history --
	// first frame, resize -- or no HZB this call) and treats every meshlet
	// as visible, same as before this test existed.
	struct MeshletCullHZBParams
	{
		bool Enabled = false;
		uint64_t TestViewBufferAddress = 0;
		bool UseMinmaxSampler = false;
		glm::vec2 Mip0Size{};
		uint32_t MipCount = 0;
		// Only meaningful when phase == Phase1: a meshlet rejected only by
		// the HZB test (already passed frustum/cone) is appended as a
		// one-meshlet MeshletWorkItem chunk to Phase2's work-item buffer
		// instead of being dropped, for Phase2's re-test against the
		// current frame's own HZB.
		bool ForwardRejectsToPhase2 = false;
		// Phase2's WorkItem/DispatchArgs capacity -- needed to compute the
		// forwarded chunk's offset (ViewIndex * this), same convention as
		// WorkItemChunkBase.
		uint32_t Phase2MaxChunksPerView = 0;
		// Debug aid (T8 step 3's "is this really occluded" investigation):
		// when true, a meshlet this call finally drops as HZB-occluded (i.e.
		// ForwardRejectsToPhase2 is false for this call -- Phase2's own
		// dispatch) is additionally appended to InstanceCulling's dedicated
		// debug-reject buffers (GetDebugHZBReject*) instead of just being
		// counted. Meaningless when ForwardRejectsToPhase2 is true (Phase1
		// never finally drops anything, it only forwards).
		bool DebugCaptureRejects = false;
	};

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
		void EnsureArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView);

		Handle<GPUBuffer> GetArgsBuffer(CullPhase phase, uint32_t frameIndex) const { return m_ArgsBuffers[(size_t)phase][frameIndex]; }

		// Byte offset of one view's region within GetArgsBuffer(frameIndex).
		// Consumers add a bucket's first argument slot * sizeof(IndirectDrawCommand)
		// on top, exactly like RenderScene's single-view CPU args buffer.
		static uint64_t GetViewByteOffset(uint32_t view, uint32_t argsPerView);

		// Ensures this frame-in-flight's Count buffer -- six back-to-back
		// regions of viewCount * RasterBucketCount uint32 counters each:
		// visible-instance, visible-triangle, meshlet-draw, meshlet-frustum-
		// culled, meshlet-cone-culled, meshlet-occluded-by-HZB. All six use [view * RasterBucketCount + bucket] indexing
		// and are copied to the host-visible readback buffer. Call before
		// ClearCounts()/Dispatch(). Creates a readback buffer for whichever
		// phase is passed -- see CopyCountsToReadback/ReadVisibleCounts for
		// which regions are meaningful per phase.
		void EnsureCountCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount);

		Handle<GPUBuffer> GetCountBuffer(CullPhase phase, uint32_t frameIndex) const { return m_CountBuffers[(size_t)phase][frameIndex]; }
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

		// Records the InstanceCull dispatch: one thread per (instance, view).
		// In ZeroInstance mode every instance writes its own fixed slot in
		// GetArgsBuffer(frameIndex) (InstanceCount 0 if culled, 1 if visible);
		// in Compact mode only visible instances write, to a slot allocated
		// from GetCountBuffer(frameIndex) within their bucket's
		// [bucketRanges[b].FirstInstance, +Count) region. Either way,
		// GetCountBuffer(frameIndex) ends the dispatch holding each (view,
		// bucket)'s visible-instance count. When useMeshletGranularity, visible
		// instances append MeshletWorkItem chunks to Phase1's work-item/
		// dispatch-args buffers instead of writing OutArgs directly -- the
		// later MeshletCull dispatch does that -- except the main view
		// (viewIndex 0) when debugForceMainViewToPhase2, which goes to
		// Phase2's buffers instead (phase2MaxChunksPerView is that buffer's
		// per-view stride, see EnsureWorkItemCapacity's comment in
		// HybridDeferredSceneRenderer::PrepareCullingAndSubmission). Shadow
		// cascades (viewIndex > 0) always go to Phase1 regardless of the
		// flag -- the Shadow pass never reads Phase2 (cascades stay
		// occlusion-free by design), so routing them there would silently
		// empty every shadow map. Args/Count stay Phase1's regardless of the
		// flag, since they're ZeroInstance/Compact's direct-draw output and
		// InstanceCull's own stats, neither of which is phase-specific. Call
		// from inside an AddComputePass execute callback, after the pass has
		// declared WriteBuffer on the args/work-item/dispatch-args buffers
		// (both phases', when useMeshletGranularity) and ReadWriteBuffer on
		// the Count buffer.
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
			uint32_t maxChunksPerView,
			uint32_t phase2MaxChunksPerView,
			bool debugForceMainViewToPhase2 = false) const;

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
		void EnsureVisibleMeshletCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView);
		Handle<GPUBuffer> GetVisibleMeshletBuffer(CullPhase phase, uint32_t frameIndex) const { return m_VisibleMeshletBuffers[(size_t)phase][frameIndex]; }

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
		// buffers. hzbParams.Enabled additionally tests each frustum/cone-
		// surviving meshlet's sphere against the HZB
		// (hzbParams.TestViewBufferAddress's view); occluded ones bump the
		// occluded-by-HZB count region instead of the meshlet-draw one, and
		// (hzbParams.ForwardRejectsToPhase2) are appended as a one-meshlet
		// MeshletWorkItem chunk to Phase2's work-item buffer for a later
		// re-test, instead of being dropped.
		void DispatchMeshletCull(
			ComputeCommandList& compute,
			CullPhase phase,
			uint32_t frameIndex,
			uint64_t instanceBufferAddress,
			uint64_t meshletRangeBufferAddress,
			uint64_t meshletBoundsBufferAddress,
			uint32_t viewCount,
			uint32_t argsPerView,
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

		// "Debug: visualize dropped-by-HZB meshlets" (T8 step 3). A dedicated,
		// phase-independent side channel DispatchMeshletCull's Phase2 call
		// additionally writes to (MeshletCullHZBParams::DebugCaptureRejects)
		// instead of touching the real culling/HZB data path at all: one
		// IndirectDrawCommand + one VisibleMeshlet per finally-dropped
		// meshlet, plus a single draw-count scalar, so the renderer can draw
		// them with a separate, depth-tested-but-not-depth-writing overlay
		// pipeline without affecting this frame's real SceneDepth/HZB.
		// Capacity is a flat slot count; the write isn't segregated by view
		// inside MeshletCull.comp (Flags, and so DebugCaptureHZBRejects,
		// apply uniformly across DispatchMeshletCull's per-view loop -- main
		// camera and every shadow cascade), so callers must pass
		// cullViewCount * argsPerView (every view's worst case at once), not
		// just argsPerView -- passing too little under-sizes the buffer
		// relative to what MeshletCull.comp can actually write, which the
		// shader's own DebugCapacity bounds check turns into dropped debug
		// captures instead of an out-of-bounds GPU write, but still loses
		// visualization fidelity under heavy false-occlusion.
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

		Handle<ComputePipeline> m_Pipeline;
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
		// The rest are [CullPhase][frameIndex]: Phase1 is today's path,
		// Phase2 only populated by the "Debug: force all to phase 2" toggle.
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_ArgsBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_ArgsCapacity{};
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_CountBuffers;
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_ReadbackBuffers;
		mutable std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_ReadbackViewCounts{};
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_CountCapacity{}; // viewCount, not slot count
		// Only sized/used in Granularity: Meshlet mode.
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_WorkItemBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_WorkItemCapacity{}; // maxChunksPerView, not slot count
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_DispatchArgsBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_DispatchArgsCapacity{}; // viewCount
		std::array<std::array<Handle<GPUBuffer>, FrameCount>, CullPhaseCount> m_VisibleMeshletBuffers;
		std::array<std::array<uint32_t, FrameCount>, CullPhaseCount> m_VisibleMeshletCapacity{}; // slot count, same convention as m_ArgsCapacity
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
