#pragma once

#include "Renderer/Culling/HZBBuilder.h"
#include "Renderer/Culling/InstanceCulling.h"
#include "Renderer/Debug/DebugLineRenderer.h"
#include "Renderer/Descriptor/BindGroup.h"
#include "Renderer/RenderGraph/RenderGraph.h"
#include "Renderer/RHI/RenderingInfo.h"
#include "Renderer/RHI/Pipeline/Pipeline.h"
#include "Renderer/RHI/Buffers/StorageBufferSet.h"
#include "Renderer/RHI/Buffers/UniformBufferSet.h"
#include "Renderer/Scene/RenderScene.h"
#include "Renderer/SceneRenderer/SceneRenderer.h"
#include "Renderer/SceneRenderer/Forward/Passes/ForwardPass.h"
#include "Renderer/SceneRenderer/Forward/Passes/SkyPass.h"
#include "Renderer/SceneRenderer/Forward/Passes/PreDepthPass.h"
#include "Renderer/SceneRenderer/Forward/Passes/ShadowPass.h"
#include "Renderer/SceneRenderer/Forward/Passes/CompositePass.h"

namespace cerberus
{
	// GPU-driven renderer: the renderer that evolves towards the hybrid deferred
	// pipeline (RenderGraph buffer tracking, GPU instance culling, meshlets,
	// eventually a deferred shading path) for the rest of the project.
	//
	// Starts as a functional copy of ForwardSceneRenderer's frame (PreDepth ->
	// Shadow CSM -> Sky/Forward -> Composite), reusing the same logical pass
	// functions (RenderPreDepthPass/RenderShadowPass/RenderSkyPass/
	// RenderForwardPass/RenderCompositePass) and the same Forward shaders --
	// only this class's own resource ownership/orchestration is duplicated, not
	// any pass body. ForwardSceneRenderer itself is left untouched and stays the
	// frozen CPU-args baseline; GPU-driven work (starting with instance culling)
	// is added only here.
	class HybridDeferredSceneRenderer final : public SceneRenderer
	{
	public:
		HybridDeferredSceneRenderer(Ref<Scene> scene, const SceneRendererSpecification& spec = {});
		~HybridDeferredSceneRenderer() override;

		void SetViewportSize(uint32_t width, uint32_t height) override;

		bool IsRegistered(RenderObjectID renderObjectID) override;
		bool RegisterMesh(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& transform, int32_t submeshIndex = -1) override;
		bool UnregisterMesh(RenderObjectID renderObjectID) override;
		void UpdateMeshTransform(RenderObjectID renderObjectID, const glm::mat4& transform) override;
		bool UpdateMeshMaterials(RenderObjectID renderObjectID, const Ref<MaterialTable>& materialTable) override;
		void OnMaterialAssetChanged(const Ref<MaterialAsset>& materialAsset) override;
		void SetSkyLight(const Ref<EnvironmentMap>& environment, float intensity, uint32_t sampleLOD) override;
		void SetDirectionalLights(std::span<const DirectionalLight> directionalLights) override;

		void Render(const SceneRendererCamera& sceneRendererCamera) override;
		void OnImGuiRender() override;
		Handle<ImageView> GetFinalPassImage() const override;
		std::span<const RGPassTiming> GetLastFramePassTimings() const override;
		uint32_t GetTotalTriangleCount() const override { return m_RenderScene ? m_RenderScene->GetTotalTriangleCount() : 0u; }
		uint32_t GetMeshInstanceCount() const override { return m_RenderScene ? m_RenderScene->GetMeshInstanceCount() : 0u; }
		GeometryPool::Stats GetGeometryPoolStats() const override { return m_RenderScene ? m_RenderScene->GetGeometryPool().GetStats() : GeometryPool::Stats{}; }
		uint32_t GetTextureRegistryUsedCount() const override { return m_RenderScene ? m_RenderScene->GetTextureRegistry().GetUsedCount() : 0u; }
		uint32_t GetTextureRegistryCapacity() const override { return m_RenderScene ? m_RenderScene->GetTextureRegistry().GetCapacity() : 0u; }
		// Culling: Off uses this same CPU-args/DrawStream toggle as the
		// baseline; GPU instance culling replaces it with its own path
		// without removing this one.
		bool UsesIndirectSubmission() const { return m_UseIndirectSubmission; }
		void SetIndirectSubmission(bool enabled) { m_UseIndirectSubmission = enabled; }
		void LockSubmissionForBenchmark(bool locked) { m_SubmissionLockedForBenchmark = locked; }

		// The benchmark's culling/compaction sweep drives these the same way
		// it already drives SetIndirectSubmission above.
		bool UsesGPUCulling() const { return m_UseGPUCulling; }
		void SetGPUCulling(bool enabled) { m_UseGPUCulling = enabled; }
		bool UsesCompactMode() const { return m_UseCompactMode; }
		void SetCompactMode(bool compact) { m_UseCompactMode = compact; }
		bool UsesMeshletDraws() const { return m_UseMeshletDraws; }
		void SetMeshletDraws(bool enabled) { m_UseMeshletDraws = enabled; }
		bool UsesSubgroupCompaction() const { return m_UseSubgroupCompaction; }
		void SetSubgroupCompaction(bool enabled) { m_UseSubgroupCompaction = enabled; }
		bool UsesConeCulling() const { return m_UseConeCulling; }
		void SetConeCulling(bool enabled) { m_UseConeCulling = enabled; }
		// A frozen culling view tests against a stale frustum from whatever
		// camera was active when it was frozen -- the benchmark must force
		// this off for the run's duration (see BenchmarkPanel::StartRun) or
		// GPU culling would run against the wrong camera entirely.
		bool IsCullingViewFrozen() const { return m_FreezeCullingView; }
		void SetFreezeCullingView(bool frozen) { m_FreezeCullingView = frozen; }

		// Main-view meshlet counts culled by the frustum/cone/HZB test,
		// summed over all buckets, from the same m_CullStatsCache readback
		// GetSubmittedGeometry reads -- feeds the benchmark CSV's
		// meshlets_culled_by_frustum/_cone columns. All 0 when Granularity:
		// Meshlet isn't active or no readback has landed yet. outOccludedByHZB
		// is Phase1's count only -- i.e. meshlets Phase1's own HZB test
		// rejected before forwarding them to Phase2, not Phase2's final
		// occluded count (see GetMeshletDrawnByPhaseStats for that).
		void GetMeshletCullStats(uint32_t& outCulledByFrustum, uint32_t& outCulledByCone, uint32_t& outOccludedByHZB) const;

		// Main-view meshlet-draw counts (region 2 of each phase's CountBuffer,
		// summed over buckets) actually submitted through Phase1 vs Phase2 --
		// a debug aid for diagnosing HZB-occlusion bugs empirically, since
		// screenshots/stats-only comparisons have proven ambiguous (see T8
		// step 3's task doc notes). Both 0 when Granularity: Meshlet isn't
		// active or no readback has landed yet.
		void GetMeshletDrawnByPhaseStats(uint32_t& outPhase1Drawn, uint32_t& outPhase2Drawn) const;

	private:
		void CreateRasterResources();
		void DestroyRasterResources();
		void UpdateCameraBuffer();
		void UpdateLightingBuffer();
		void UpdateShadowBuffer();
		void UpdateMaterialBuffer();
		void UpdateTextureTable();
		void UpdateEnvironmentBindings();
		void UpdateCompositeBindings();
		void UpdateBuffersAndBindings();

		// Primary-light-only shadows for now: cascades are a pure function of
		// the current camera and light direction, so they're recomputed every
		// frame rather than cached on a proxy. Returns whether there's a
		// shadow-casting light at all; when true, m_ShadowCascades has been
		// refilled and UpdateShadowBuffer() already ran.
		bool UpdateShadowCascadesIfNeeded(const SceneRendererCamera& camera);

		void UpdateFrameBindGroups(uint32_t frameIndex);

		// Everything the raster passes need to know about this frame's
		// submission mode, beyond the plain useGPUCulling/useIndirect flags:
		// Compact mode's per-bucket meshlet draw ranges, the GPU culling
		// dispatch's output buffers (imported into the RenderGraph), and the
		// resolved indirect-args buffer/byte-offset base each pass reads from.
		struct CullingSubmissionPlan
		{
			bool UseCompactMode = false;
			CullCompactionMode CompactionMode = CullCompactionMode::ZeroInstance;
			std::array<RasterDrawRange, RasterBucketCount> ArgumentRanges{};
			uint32_t ArgsPerView = 0;
			uint32_t MeshletCountViewOffset = 0;
			RGBufferHandle CullArgsRG{};
			RGBufferHandle CullCountRG{};
			Handle<GPUBuffer> IndirectBufferArgs{};
			Handle<GPUBuffer> CullCountBuffer{};
			uint64_t MainViewByteBase = 0;
			// Zero outside Granularity: Meshlet mode -- see DrawArea's
			// identical field.
			uint64_t VisibleMeshletBufferAddress = 0;
			// Invalid outside Granularity: Meshlet mode. Declared (ReadBuffer,
			// ShaderStage::Vertex) by the raster passes below so the
			// RenderGraph barriers MeshletCull's write before the vertex
			// shader's raw-BDA read of VisibleMeshletBufferAddress -- unlike
			// InstanceBufferAddress, this buffer is GPU-written, not CPU-written.
			RGBufferHandle VisibleMeshletRG{};

			// Phase2's counterparts of the fields above -- populated by
			// "Debug: force all to phase 2" and by MeshletCull P1's real HZB
			// rejects forwarded as singleton chunks. Invalid outside
			// Granularity: Meshlet mode.
			RGBufferHandle Phase2CullArgsRG{};
			RGBufferHandle Phase2CullCountRG{};
			RGBufferHandle Phase2VisibleMeshletRG{};
			RGBufferHandle Phase2WorkItemRG{};
			RGBufferHandle Phase2DispatchArgsRG{};
			Handle<GPUBuffer> Phase2IndirectBufferArgs{};
			Handle<GPUBuffer> Phase2CullCountBuffer{};
			uint64_t Phase2VisibleMeshletBufferAddress = 0;

			// T8 step 3: carried through to AddMeshletCullPhase2Pass, called
			// separately from Render() after the Phase1-depth HZB build
			// (unlike MeshletCull Phase1, which PrepareCullingAndSubmission
			// itself still registers -- Phase2 needs a real HZB, Phase1 only
			// needs last frame's). Zero/MeshletCountViewOffset == 0 when
			// meshlet granularity is off, same signal as that field.
			uint64_t MeshletRangeBufferAddress = 0;
			uint64_t MeshletBoundsBufferAddress = 0;
			uint32_t MaxChunksPerView = 0;
			// Same RGBufferHandle MeshletCull Phase1 already declared
			// ReadBuffer on -- reused here instead of a second ImportBuffer
			// call, same reasoning as the HZB image's single ImportHZB().
			RGBufferHandle MeshletRangeRG{};
			RGBufferHandle MeshletBoundsRG{};

			// "Debug: visualize dropped-by-HZB meshlets" -- only valid when
			// m_DebugVisualizeHZBRejects && m_UseHZBOcclusion this frame (see
			// InstanceCulling.h's EnsureDebugHZBRejectCapacity comment).
			RGBufferHandle DebugHZBRejectArgsRG{};
			RGBufferHandle DebugHZBRejectCountRG{};
			RGBufferHandle DebugHZBRejectVisibleMeshletRG{};
			Handle<GPUBuffer> DebugHZBRejectArgsBuffer{};
			Handle<GPUBuffer> DebugHZBRejectCountBuffer{};
			uint64_t DebugHZBRejectVisibleMeshletBufferAddress = 0;
		};

		// Computes Compact mode's meshlet-draw-capacity fallback, and -- when
		// useGPUCulling -- registers the CullClear/InstanceCull/MeshletCull
		// (phase 1 only)/InstanceCullReadback compute passes that produce
		// this frame's GPU-culled args/count buffers. hzbRG is phase 1's
		// MeshletCull declaring a read on the HZB as it stood at the start of
		// this frame (last frame's final build) for its occlusion test.
		// Mutates m_MeshletDrawCapacitySupported, m_LastFrameCullViews,
		// m_FrozenMainCullView, m_CullStatsCache and m_CullStatsViewCount,
		// same as the inline code this replaces did.
		CullingSubmissionPlan PrepareCullingAndSubmission(
			uint32_t frameIndex, bool useGPUCulling, bool hasShadowCastingLight, uint32_t instanceCount,
			uint64_t instanceBufferAddress, const std::array<RasterDrawRange, RasterBucketCount>& drawRanges,
			RGTextureHandle hzbRG);

		// Phase2's counterpart of the MeshletCull pass PrepareCullingAndSubmission
		// registers: re-tests the meshlets phase 1's HZB test rejected (now
		// singleton chunks in Phase2's work-item buffer) against hzbRG as it
		// stands after the Phase1-depth HZB build. No-op (indirect dispatch
		// count 0) when nothing was rejected, i.e. whenever the HZB test or
		// meshlet granularity is off. Call from Render(), after that build.
		void AddMeshletCullPhase2Pass(
			const CullingSubmissionPlan& plan, uint32_t frameIndex, uint32_t cullViewCount, uint64_t instanceBufferAddress, RGTextureHandle hzbRG);

		// Everything the PreDepth/Shadow/ForwardGeometry pass-registration
		// methods below read: the geometry/instance addressing every bucket
		// draws from, this frame's submission-mode flags, and
		// CullingSubmissionPlan's fields flattened in alongside them so each
		// pass method takes one argument instead of ~15.
		struct FrameRasterResources
		{
			std::span<const uint32_t> DrawStream;
			uint64_t VertexBufferAddress = 0;
			uint64_t InstanceBufferAddress = 0;
			Handle<GPUBuffer> IndexBuffer{};
			std::array<RasterDrawRange, RasterBucketCount> DrawRanges{};
			bool UseIndirect = false;
			bool UseGPUCulling = false;
			bool UseCompactMode = false;
			Handle<GPUBuffer> IndirectBufferArgs{};
			Handle<GPUBuffer> CullCountBuffer{};
			RGBufferHandle CullArgsRG{};
			RGBufferHandle CullCountRG{};
			std::array<RasterDrawRange, RasterBucketCount> ArgumentRanges{};
			uint32_t ArgsPerView = 0;
			uint32_t MeshletCountViewOffset = 0;
			uint64_t MainViewByteBase = 0;
			// Zero outside Granularity: Meshlet mode -- see DrawArea's
			// identical field.
			uint64_t VisibleMeshletBufferAddress = 0;
			// See CullingSubmissionPlan's identical field.
			RGBufferHandle VisibleMeshletRG{};

			// Phase2's counterparts -- see CullingSubmissionPlan's identical
			// fields. Only PreDepth/ForwardGeometry read these; Shadow never
			// does (cascades stay Phase1-only).
			RGBufferHandle Phase2CullArgsRG{};
			RGBufferHandle Phase2CullCountRG{};
			RGBufferHandle Phase2VisibleMeshletRG{};
			Handle<GPUBuffer> Phase2IndirectBufferArgs{};
			Handle<GPUBuffer> Phase2CullCountBuffer{};
			uint64_t Phase2VisibleMeshletBufferAddress = 0;

			// "Debug: visualize dropped-by-HZB meshlets" -- see
			// CullingSubmissionPlan's identical fields. Only
			// AddHZBRejectDebugPass reads these.
			RGBufferHandle DebugHZBRejectArgsRG{};
			RGBufferHandle DebugHZBRejectCountRG{};
			RGBufferHandle DebugHZBRejectVisibleMeshletRG{};
			Handle<GPUBuffer> DebugHZBRejectArgsBuffer{};
			Handle<GPUBuffer> DebugHZBRejectCountBuffer{};
			uint64_t DebugHZBRejectVisibleMeshletBufferAddress = 0;
		};

		void AddPreDepthPass(
			const FrameRasterResources& resources, RGTextureHandle sceneDepthRG,
			const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings);

		// Phase2's counterpart of AddPreDepthPass: draws only Phase2's range,
		// accumulating on top of Phase1's depth (LOAD_OP::LOAD, not CLEAR).
		// No-op (indirect count 0) when Phase2 is empty, i.e. whenever
		// "Debug: force all to phase 2" is off.
		void AddPreDepthPhase2Pass(
			const FrameRasterResources& resources, RGTextureHandle sceneDepthRG,
			const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings);

		// Each cascade targets a different RenderTargetTexture, so (unlike Sky
		// and Forward) they cannot share one Dynamic Rendering scope; each is
		// registered as its own graph pass, in cascade order.
		void AddShadowPasses(
			const FrameRasterResources& resources, bool hasShadowCastingLight,
			const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG,
			const std::array<Handle<BindGroup>, RasterBucketCount>& shadowBindings);

		// Fills this frame's debug line list (frustums + one AABB per
		// instance) when "Debug: visualize culling" is enabled, so
		// AddDebugLinePass below has a vertex count/address ready. Returns
		// the vertex count to draw (0 when the debug view is off).
		uint32_t UpdateDebugCullingLines(uint32_t frameIndex, bool useGPUCulling);

		// Sky and ForwardGeometry are separate logical passes, registered as
		// separate graph passes -- they declare the same SceneColor/SceneDepth
		// attachment set, so RenderGraph::Compile() folds this consecutive,
		// identical-attachment run into one Dynamic Rendering scope (see
		// RenderGraph.md). Kept as two methods, called in this fixed order, so
		// that folding keeps working -- see AddDebugLinePass too.
		void AddSkyPass(RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG);
		void AddForwardGeometryPass(
			const FrameRasterResources& resources, RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG,
			bool hasShadowCastingLight, const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG);

		// Drawn after ForwardGeometry and before Composite (so debug lines land
		// in the tonemapped output), with the same attachment set as
		// Sky/ForwardGeometry so RenderGraph folds all three into one scope.
		// No-op when the debug view is off (debugLineVertexCount == 0 in that
		// case, but the condition is checked explicitly to match Render()'s
		// previous inline behavior exactly).
		void AddDebugLinePass(
			RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG, uint32_t frameIndex,
			uint32_t debugLineVertexCount, bool useGPUCulling);

		// "Debug: visualize dropped-by-HZB meshlets" overlay -- drawn in the
		// same attachment set as Sky/ForwardGeometry/DebugLines so RenderGraph
		// folds it into the same scope. No-op (and the underlying debug
		// buffers untouched) unless m_DebugVisualizeHZBRejects and
		// m_UseHZBOcclusion are both on. See InstanceCulling.h's
		// EnsureDebugHZBRejectCapacity comment for why this is safe to add
		// without touching the real culling/HZB data path.
		void AddHZBRejectDebugPass(
			RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG, uint32_t frameIndex,
			const FrameRasterResources& resources);

		// Reads SceneColor and writes the LDR CompositeOutput that
		// GetFinalPassImage() exposes.
		void AddCompositePass(RGTextureHandle sceneColorRG, RGTextureHandle compositeOutputRG);

		// Imports m_HZBBuilder's HZB image once per frame. Both HZB builds
		// below (Phase1 depth, then final depth) read/write this same
		// RGTextureHandle, so the graph sees one resource written twice in
		// sequence, not two unrelated resources aliasing the same image.
		RGTextureHandle ImportHZB();

		// Builds m_HZBBuilder's HZB from sceneDepthRG's current contents.
		// Call twice per frame (Phase1 depth, then final depth) with the
		// same hzbRG from ImportHZB.
		void AddHZBBuildPass(RGTextureHandle sceneDepthRG, RGTextureHandle hzbRG, const char* passName);

		// "Debug: HZB" view: replaces the normal Composite output with a
		// linearized visualization of one HZB mip. Mutually exclusive with
		// AddCompositePass for the frame.
		void AddHZBDebugPass(RGTextureHandle hzbRG, RGTextureHandle compositeOutputRG, uint32_t frameIndex);

		// Compiles the graph built up by the Add*Pass calls above, then
		// executes and submits it on the main command buffer.
		void CompileAndSubmitFrame(uint32_t frameIndex);

		// Real visible-instance/-triangle counts for (view, bucket) from the
		// last completed InstanceCull readback (m_CullStatsCache), so
		// RecordSubmittedGeometry (-> the benchmark CSV's submitted_instances/
		// submitted_triangles columns) reflects what GPU culling actually let
		// through instead of the full CPU-known bucket range. Falls back to
		// that range when GPU culling is off or hasn't produced a readback
		// yet (the first FrameCount frames).
		void GetSubmittedGeometry(
			bool useGPUCulling, uint32_t view, uint32_t bucket, const RasterDrawRange& range,
			uint32_t& outInstances, uint32_t& outTriangles) const;



	private:
		struct CameraUB
		{
			glm::mat4 ViewProjection = glm::mat4(1.0f);
			glm::mat4 InverseViewProjection = glm::mat4(1.0f);
			glm::vec4 CameraPosition = glm::vec4(0.0f);
			// x = exposure, y/z/w = unused.
			glm::vec4 Presentation = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
		};
		static_assert(sizeof(CameraUB) == 160, "CameraUB must match the shared Forward/Hybrid shaders");

		struct DirectionalLightGPU
		{
			glm::vec4 DirectionAndIntensity = glm::vec4(0.0f);
			glm::vec4 Radiance = glm::vec4(0.0f);
		};

		struct HybridLightingUB
		{
			// x = SkyLight intensity, y = display radiance LOD, z/w = unused.
			glm::vec4 SkyLightParameters = glm::vec4(0.0f);
			// x = active directional-light count, y = debug: visualize shadow
			// cascades, z = debug: visualize meshlets (see MeshletDebugColor
			// in ForwardPBR.glsl), w = unused.
			glm::uvec4 DirectionalLightParameters = glm::uvec4(0u);
			std::array<DirectionalLightGPU, MaxDirectionalLightCount> DirectionalLights{};
		};
		static_assert(sizeof(HybridLightingUB) == 160, "HybridLightingUB must match the shared Forward/Hybrid shaders");

		struct ShadowUB
		{
			std::array<glm::mat4, ShadowCascadeCount> CascadeViewProjection{};
			// One component per cascade; distance-from-camera thresholds, not
			// view-space Z, so the fragment shader doesn't need a view matrix.
			glm::vec4 CascadeSplitDepths = glm::vec4(0.0f);
			// One component per cascade; each cascade's own light-space depth
			// range (world units) -- see ShadowCascadeData::DepthRange.
			glm::vec4 CascadeDepthRange = glm::vec4(0.0f);
		};
		static_assert(sizeof(ShadowUB) == 288, "ShadowUB must match ForwardPBR.frag");

		SceneRendererSpecification m_Specification;
		glm::uvec2 m_ViewportResolution = glm::uvec2(1u);
		Ref<Scene> m_Scene;
		SceneRendererCamera m_SceneRendererCamera{};
		Scope<RenderScene> m_RenderScene;

		// Dynamic Rendering has no framebuffer object; the SceneRenderer owns its
		// render targets directly so passes can reference the same target, e.g.
		// PreDepth and Forward both target SceneDepth.
		Handle<RenderTargetTexture> m_SceneColor;
		Handle<RenderTargetTexture> m_SceneDepth;
		Handle<RenderTargetTexture> m_CompositeOutput;
		std::array<Handle<RenderTargetTexture>, ShadowCascadeCount> m_ShadowMaps;
		std::array<ShadowCascadeData, ShadowCascadeCount> m_ShadowCascades;
		Handle<GraphicsPipeline> m_PreDepthPipeline;
		Handle<GraphicsPipeline> m_ShadowPipeline;
		Handle<GraphicsPipeline> m_SkyPipeline;
		Handle<GraphicsPipeline> m_GeometryPipeline;
		Handle<GraphicsPipeline> m_CompositePipeline;
		// Opaque back/none, Masked back/none; slot zero aliases the existing PSO.
		std::array<Handle<GraphicsPipeline>, RasterBucketCount> m_PreDepthBucketPipelines;
		std::array<Handle<GraphicsPipeline>, RasterBucketCount> m_ShadowBucketPipelines;
		std::array<Handle<GraphicsPipeline>, RasterBucketCount> m_ForwardBucketPipelines;
		Handle<BindGroupLayout> m_MaskedPreDepthLayout;
		Handle<BindGroupLayout> m_MaskedShadowLayout;
		Handle<BindGroup> m_MaskedPreDepthBindGroup;
		Handle<BindGroup> m_MaskedShadowBindGroup;

		Handle<BindGroupLayout> m_PreDepthBindGroupLayout;
		Handle<BindGroup> m_PreDepthBindGroup;
		Handle<BindGroupLayout> m_SkyBindGroupLayout;
		Handle<BindGroup> m_SkyBindGroup;
		Handle<BindGroupLayout> m_GeometryBindGroupLayout;
		Handle<BindGroup> m_GeometryBindGroup;
		Handle<BindGroupLayout> m_CompositeBindGroupLayout;
		Handle<BindGroup> m_CompositeBindGroup;

		Ref<UniformBufferSet> m_CameraBufferSet;
		Ref<UniformBufferSet> m_LightingBufferSet;
		Ref<UniformBufferSet> m_ShadowBufferSet;
		Ref<StorageBufferSet> m_MaterialBufferSet;
		uint64_t m_TextureRegistryRevision = 0;

		// Pass ordering and barriers for this renderer's frame; rebuilt (Reset()
		// then re-added) every Render() call rather than reconstructed.
		RenderGraph m_RenderGraph;

		// Direct (DrawStream replay, one vkCmdDrawIndexed per instance) vs
		// Indirect (one vkCmdDrawIndexedIndirect per nonempty pipeline range, args
		// filled by the CPU) -- same toggle Forward exposes; GPU instance
		// culling adds its own Culling mode alongside this one rather than
		// replacing it. Both must produce the same image.
		bool m_UseIndirectSubmission = false;
		bool m_SubmissionLockedForBenchmark = false;

		// GPU instance frustum culling, ZeroInstance mode. Off leaves the
		// CPU args (m_RenderScene->GetIndirectArgsBuffer) as the baseline;
		// GPU replaces them with m_InstanceCulling's per-view culled args
		// and forces indirect submission (the CPU can't skip individual
		// instances in a DrawStream replay).
		Scope<InstanceCulling> m_InstanceCulling;
		// Defaults on: GPU-driven culling is the engine's normal path now,
		// not an opt-in experiment.
		bool m_UseGPUCulling = true;
		// Freezes the main camera's cull view while the camera keeps moving,
		// so geometry leaving the frozen frustum visibly disappears -- the
		// acceptance check for this step.
		bool m_FreezeCullingView = false;
		CullView m_FrozenMainCullView{};
		// View/projection pair backing m_FrozenMainCullView (HZBTestView
		// needs them separately, unlike CullView's combined ViewProjection)
		// -- freezing the culling view also freezes which viewpoint the HZB
		// occlusion test runs from, same reasoning as m_FrozenMainCullView.
		glm::mat4 m_FrozenMainView{};
		glm::mat4 m_FrozenMainProjection{};
		// Debug-only: forces cascade CullViews to skip the CullView_SkipNearPlane
		// flag, so a caster between the light and the cascade's near slice gets
		// wrongly culled -- shows the shadow holes that flag normally prevents.
		// Off by default; never touches ZeroInstance vs Compact or the
		// baseline CPU path.
		bool m_DebugDisableNearPlaneSkip = false;
		// Debug-only: ForwardPBR.glsl replaces the shaded color with a flat
		// tint per shadow cascade actually sampled by EvaluateShadow (cyan
		// means it fell through every cascade) -- see CascadeDebugColor.
		bool m_DebugVisualizeCascades = false;
		// See MeshletDebugColor in ForwardPBR.glsl -- same pattern as
		// m_DebugVisualizeCascades, its own uvec4 component
		// (DirectionalLightParameters.z) so it doesn't need a new UBO field.
		bool m_DebugVisualizeMeshlets = false;

		// Compact mode allocates slots atomically (consumed with
		// DrawIndexedIndirectCount), instead of ZeroInstance mode's fixed
		// per-instance slot (the deterministic reference, still available
		// via the Compaction combo). Defaults on: ZeroInstance/Compact are
		// statistically indistinguishable, so Compact's real draw-count
		// reduction is the better default.
		bool m_UseCompactMode = true;
		// Only read in Compact mode; off expands each visible instance into
		// one whole-instance indirect command instead of one per meshlet.
		// Defaults off: culling is still per-instance, so per-meshlet draws
		// add indirect-command overhead with no culling benefit yet.
		bool m_UseMeshletDraws = false;
		bool m_MeshletDrawCapacitySupported = true;
		// Only read when m_UseMeshletDraws: toggles MeshletCull's output-slot
		// reservation between a plain atomic per surviving thread and
		// subgroup-ballot compaction (one atomic per subgroup). Same visible
		// output either way -- this exists to A/B the two paths.
		bool m_UseSubgroupCompaction = false;
		// Only read when m_UseMeshletDraws: toggles MeshletCull's backface
		// cone test (skipped per-instance for two-sided buckets and
		// non-uniform scale regardless). On by default -- cone culling only
		// removes triangles backface culling would discard anyway.
		bool m_UseConeCulling = true;
		// Only read when m_UseMeshletDraws: master switch for the HZB
		// occlusion test in MeshletCull P1/P2 (see m_PreviousMainHZBTestView
		// below). Off by default until validated against Occlusion Off at
		// all saved cameras (T8 spec section 5).
		bool m_UseHZBOcclusion = false;
		// Visible-instance counts InstanceCulling::ReadVisibleCounts last
		// returned, [view * RasterBucketCount + bucket] -- cached here so
		// OnImGuiRender() can display them without re-reading GPU memory
		// outside Render()'s frame-in-flight timing. Empty until GPU culling
		// has run for FrameCount frames.
		std::vector<uint32_t> m_CullStatsCache;
		uint32_t m_CullStatsViewCount = 0;
		// Same as m_CullStatsCache/m_CullStatsViewCount above, but for
		// Phase2's own CountBuffer -- only the meshlet-draw/-culled/-occluded
		// regions (2 onward) are meaningful, since Phase2 never gets its own
		// InstanceCull dispatch (see CopyCountsToReadback's comment). Used by
		// the "Debug: Phase1 vs Phase2 drawn meshlets" stat to narrow down
		// HZB-occlusion bugs empirically.
		std::vector<uint32_t> m_CullStatsCachePhase2;
		uint32_t m_CullStatsViewCountPhase2 = 0;

		// This frame's CullView[] (main view then shadow cascades, same
		// order as PrepareCullingAndSubmission's local `cullViews`), kept
		// here so the visualize-culling debug draw can reuse exactly what
		// the GPU was actually given instead of rebuilding it (which could
		// drift, e.g. under "Freeze culling view"). Empty when GPU culling
		// didn't run.
		std::vector<CullView> m_LastFrameCullViews;

		// "Debug: sphere sanity stats" checkbox in OnImGuiRender --
		// min/median/max/histogram of WorldBoundingSphere.w, read from
		// RenderScene's cached CPU instance array (see
		// SetCacheInstanceDataForDebug in Render()).
		bool m_ShowSphereSanityStats = false;

		// "Debug: visualize culling" checkbox -- draws the main view's and
		// each cascade's frustum, plus an AABB per instance colored by a
		// CPU-side frustum/sphere test against the main view (green
		// visible, red culled). Pipeline and bind group follow this
		// renderer's usual pattern (owned here, alongside Composite's --
		// see CreateRasterResources); the buffer and CPU-side line list are
		// DebugLineRenderer's own.
		bool m_DebugVisualizeCulling = false;
		Scope<DebugLineRenderer> m_DebugLineRenderer;
		Handle<GraphicsPipeline> m_DebugLinePipeline;
		Handle<BindGroupLayout> m_DebugLineBindGroupLayout;
		Handle<BindGroup> m_DebugLineBindGroup;

		Scope<HZBBuilder> m_HZBBuilder;
		// "Debug: HZB" view; m_DebugHZBMip is clamped to
		// [0, m_HZBBuilder->GetMipCount() - 1] when drawn.
		bool m_DebugVisualizeHZB = false;
		int32_t m_DebugHZBMip = 0;
		Handle<GraphicsPipeline> m_HZBDebugPipeline;
		Handle<BindGroupLayout> m_HZBDebugBindGroupLayout;
		Handle<BindGroup> m_HZBDebugBindGroup;

		// Routes the main view's InstanceCull meshlet work-item output into
		// Phase2's buffers instead of Phase1's -- validates the whole Phase2
		// pass path independently of the real occlusion test below. Shadow
		// cascades always stay on Phase1 regardless (see InstanceCull.comp's
		// DebugForceMainViewToPhase2 -- Shadow never reads Phase2).
		bool m_DebugForceAllToPhase2 = false;

		// "Debug: visualize dropped-by-HZB meshlets" -- draws every meshlet
		// Phase2's dispatch finally drops as HZB-occluded with a translucent
		// red overlay (HZBRejectDebugOverlay pass), depth-tested against the
		// real final SceneDepth but never writing it, so it can't affect the
		// real culling/HZB/shadow pipeline. A visible patch with nothing
		// really in front of it is a false-positive occlusion. Only
		// meaningful alongside m_UseHZBOcclusion.
		bool m_DebugVisualizeHZBRejects = false;
		Handle<GraphicsPipeline> m_HZBRejectDebugPipeline;

		// Last frame's main-view HZBTestView, captured at the end of Render()
		// for next frame's MeshletCull phase-1 occlusion test (see
		// InstanceCulling.h's HZBTestView comment). m_HZBHistoryValid is
		// false on the first frame after construction/resize, when the HZB
		// hasn't been built from a real frame yet -- phase 1 skips the test
		// entirely that frame rather than risk testing against stale/empty
		// data.
		HZBTestView m_PreviousMainHZBTestView{};
		bool m_HZBHistoryValid = false;
	};
}
