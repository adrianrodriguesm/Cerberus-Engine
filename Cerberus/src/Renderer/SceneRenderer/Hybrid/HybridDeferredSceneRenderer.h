#pragma once

#include "Renderer/Visibility/HZBBuilder.h"
#include "Renderer/Visibility/SceneVisibility.h"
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

#include <future>

namespace cerberus
{
	class ComputePipeline;
	enum class ClusterLodExperiment;

	// GPU-driven renderer sharing raster pass implementations with the CPU-driven Forward baseline.
	class HybridDeferredSceneRenderer final : public SceneRenderer
	{
	public:
		HybridDeferredSceneRenderer(Ref<Scene> scene, const SceneRendererSpecification& spec = {});
		~HybridDeferredSceneRenderer() override;

		void SetViewportSize(uint32_t width, uint32_t height) override;

		bool IsRegistered(RenderObjectID renderObjectID) override;
		bool RegisterMesh(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& transform, int32_t submeshIndex = -1) override;
		bool RegisterMeshInstances(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& baseTransform, std::span<const InstanceTransform> instanceTransforms) override;
		bool UnregisterMesh(RenderObjectID renderObjectID) override;
		void UpdateMeshTransform(RenderObjectID renderObjectID, const glm::mat4& transform) override;
		bool UpdateMeshMaterials(RenderObjectID renderObjectID, const Ref<MaterialTable>& materialTable) override;
		void OnMaterialAssetChanged(const Ref<MaterialAsset>& materialAsset) override;
		void SetSkyLight(const Ref<EnvironmentMap>& environment, float intensity, uint32_t sampleLOD) override;
		void SetDirectionalLights(std::span<const DirectionalLight> directionalLights) override;

		void Render(const SceneRendererCamera& sceneRendererCamera) override;
		void OnImGuiRender() override;
		void UI_RendererSettings(bool embedded) override;
		Handle<ImageView> GetFinalPassImage() const override;
		std::span<const RGPassTiming> GetLastFramePassTimings() const override;
		uint64_t GetTotalTriangleCount() const override { return m_RenderScene ? m_RenderScene->GetTotalTriangleCount() : 0u; }
		uint32_t GetMeshInstanceCount() const override { return m_RenderScene ? m_RenderScene->GetMeshInstanceCount() : 0u; }
		InstanceCullWorkload GetMainViewCullWorkload() const override;
		GeometryPool::Stats GetGeometryPoolStats() const override { return m_RenderScene ? m_RenderScene->GetGeometryPool().GetStats() : GeometryPool::Stats{}; }
		uint32_t GetTextureRegistryUsedCount() const override { return m_RenderScene ? m_RenderScene->GetTextureRegistry().GetUsedCount() : 0u; }
		GlobalTextureRegistry::Diagnostics GetTextureRegistryDiagnostics() const override { return m_RenderScene ? m_RenderScene->GetTextureRegistry().CollectDiagnostics() : GlobalTextureRegistry::Diagnostics{}; }
		uint32_t GetTextureRegistryCapacity() const override { return m_RenderScene ? m_RenderScene->GetTextureRegistry().GetCapacity() : 0u; }

		enum class RasterPath : uint8_t
		{
			Invalid,
			Instance,
			MeshletIndexed,
			MeshletMeshShader
		};

		enum class GeometryShadingPath : uint8_t
		{
			None,
			Forward,
			Deferred
		};

		struct EffectiveRenderConfiguration
		{
			RasterPath Rasterization = RasterPath::Invalid;
			GeometryShadingPath Shading = GeometryShadingPath::None;

			bool GPUCullingEnabled = false;
			bool CompactModeEnabled = false;
			bool ConeCullingEnabled = false;
			bool HZBOcclusionEnabled = false;

			bool operator==(const EffectiveRenderConfiguration&) const = default;
		};

		// Byte size of each visibility-buffer-pipeline render target, one mip, no array layers.
		struct GBufferMemoryStats
		{
			uint64_t VisibilityBufferBytes = 0;
			uint64_t GBufferAlbedoBytes = 0;
			uint64_t GBufferNormalBytes = 0;
			uint64_t GBufferRoughnessMetalnessBytes = 0;
		};
		GBufferMemoryStats GetGBufferMemoryStats() const;

		struct VisibilityMemoryStats
		{
			bool Valid = false;
			uint64_t PayloadBytes = 0;
			uint32_t PlannedVisibleSlots = 0;
			uint32_t PlannedRetestWorkItems = 0;
			std::array<uint32_t, RasterBucketCount> PlannedBucketSlots{};
		};
		VisibilityMemoryStats GetVisibilityMemoryStats() const;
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
		bool UsesHZBOcclusion() const { return m_UseHZBOcclusion; }
		void SetConeCulling(bool enabled) { m_UseConeCulling = enabled; }
		bool UsesMeshShaderRasterization() const { return m_UseMeshShaderRasterization; }
		void SetMeshShaderRasterization(bool enabled) { m_UseMeshShaderRasterization = enabled; }
		// A frozen culling view tests against a stale frustum from whatever
		// camera was active when it was frozen -- the benchmark must force
		// this off for the run's duration (see BenchmarkPanel::StartRun) or
		// GPU culling would run against the wrong camera entirely.
		bool IsCullingViewFrozen() const { return m_FreezeCullingView; }
		void SetFreezeCullingView(bool frozen) { m_FreezeCullingView = frozen; }

		// Read-only for the benchmark's CSV column; the UI checkbox
		// (OnImGuiRender) is this toggle's only writer.
		bool UsesDeferredShading() const { return m_UseDeferredShading; }

		// Main-view frustum/cone/HZB rejection counts, summed over buckets.
		// HZB count includes initial rejects, not final occlusion after retest.
		void GetMeshletCullStats(uint32_t& outCulledByFrustum, uint32_t& outCulledByCone, uint32_t& outOccludedByHZB) const;

		// Main-view submitted meshlet counts for initial culling and retest.
		void GetMeshletDrawnByPhaseStats(uint32_t& outInitialDraws, uint32_t& outRetestDraws) const;

		// Main-view instances deferred to the occlusion retest, and how many stayed occluded after it.
		void GetInstanceOcclusionRetestStats(uint32_t& outDeferred, uint32_t& outDroppedAfterRetest) const;

		const EffectiveRenderConfiguration& GetCompletedRenderConfiguration() const;

		struct VisibilityDemandSnapshot
		{
			struct BucketDemand
			{
				uint64_t FrustumCandidates = 0;
				uint64_t InitialRequested = 0, InitialAccepted = 0;
				uint64_t RetestRequested = 0, RetestAccepted = 0;
				uint64_t Capacity = 0;

				uint64_t Requested() const { return InitialRequested + RetestRequested; }
				uint64_t Accepted() const { return InitialAccepted + RetestAccepted; }
				uint64_t Dropped() const { return Requested() > Accepted() ? Requested() - Accepted() : 0; }
				uint64_t Unused() const { return Capacity > Accepted() ? Capacity - Accepted() : 0; }
			};

			bool Valid = false;
			uint32_t OverflowFlags = 0; // Both phases across all views.
			std::array<BucketDemand, RasterBucketCount> MainViewBuckets{};
			uint64_t FrustumCandidates = 0;
			uint64_t TotalRequested = 0, TotalAccepted = 0, TotalDropped = 0, TotalUnused = 0;
			uint64_t RetestWorkItemsRequested = 0, RetestWorkItemsQueued = 0;
			uint64_t CulledByFrustum = 0, CulledByCone = 0, InitiallyOccludedByHZB = 0;
		};

		VisibilityDemandSnapshot GetVisibilityDemandSnapshot() const;

	private:
		void CreateRasterResources();
		void DestroyRasterResources();
		// (Re)creates storageView on target's current underlying image, descriptor forced to GENERAL.
		// SceneColor and the GBuffers are also sampled elsewhere (Composite, DeferredLighting,
		// GBufferDebug), so their own RenderTargetTexture view must keep inferring SHADER_READ_ONLY_OPTIMAL;
		// this second view is for MaterialResolve/DeferredLighting's imageStore writes only.
		void RecreateForcedGeneralStorageView(Handle<RenderTargetTexture> target, Handle<ImageView>& storageView);
		void UpdateCameraBuffer();
		void UpdateLightingBuffer();
		void UpdateShadowBuffer();
		void UpdateShadowMapBindings(bool hasShadowCastingLight);
		void UpdateMaterialBuffer();
		void UpdateTextureTable();
		void UpdateEnvironmentBindings();
		void UpdateCompositeBindings();
		// VisibilityBuffer's view is recreated on resize, same reason as UpdateCompositeBindings.
		void UpdateVisibilityDebugBindings();
		// GBuffer/SceneColor views are recreated on resize, same reason as UpdateCompositeBindings.
		void UpdateMaterialResolveBindings();
		// GBuffer views are recreated on resize, same reason as UpdateCompositeBindings.
		void UpdateGBufferDebugBindings();
		// VisibilityBuffer/SceneDepth/GBuffer/SceneColor views are recreated on resize, same reason as UpdateCompositeBindings.
		void UpdateDeferredLightingBindings();
		void UpdateBuffersAndBindings();

		// Recompute primary-light cascades from the current camera and light direction; upload only when a caster light exists.
		bool UpdateShadowCascadesIfNeeded(const SceneRendererCamera& camera);

		void UpdateFrameBindGroups(uint32_t frameIndex);

		// Resolved per-view draw ranges, submission mode and graph resources for this frame.
		struct CullingSubmissionPlan
		{
			bool UseCompactMode = false;
			CullCompactionMode CompactionMode = CullCompactionMode::ZeroInstance;
			std::array<RasterDrawRange, RasterBucketCount> ArgumentRanges{};
			uint32_t DrawCommandCapacityPerView = 0;
			uint32_t MeshletCountViewOffset = 0;
			RGBufferHandle CullArgsRG{};
			RGBufferHandle CullCountRG{};
			Handle<GPUBuffer> IndirectBufferArgs{};
			Handle<GPUBuffer> CullCountBuffer{};
			uint64_t MainViewByteBase = 0;
			// Zero outside Granularity: Meshlet mode -- see DrawArea's
			// identical field.
			uint64_t VisibleMeshletBufferAddress = 0;
			// GPU-written visible meshlets require a compute-to-vertex read dependency.
			RGBufferHandle VisibleMeshletRG{};

			// Main-view retest resources; invalid when meshlet culling is not
			// active. Resolves geometry via the accumulated VisibleMeshletRG above -- no separate retest-local one.
			RGBufferHandle RetestIndirectDrawArgsRG{};
			RGBufferHandle RetestCountRG{};
			RGBufferHandle RetestWorkItemRG{};
			RGBufferHandle RetestIndirectDispatchArgsRG{};
			Handle<GPUBuffer> RetestIndirectDrawArgsBuffer{};
			Handle<GPUBuffer> RetestCountBuffer{};

			// Mesh-task indirect args, one per (view, bucket): MeshTaskArgsRG is
			// Initial's own count (for PreDepth P1), RetestMeshTaskArgsRG is
			// OcclusionRetest's own count (for PreDepth P2) -- mirrors
			// CullArgsRG/RetestIndirectDrawArgsRG's own P1/P2 split. False when
			// the device lacks VK_EXT_mesh_shader (Device::SupportsMeshShaders()).
			bool UseMeshShaderArgs = false;
			RGBufferHandle MeshTaskArgsRG{};
			RGBufferHandle RetestMeshTaskArgsRG{};
			// Raw handles/addresses for ExecuteMeshTasksIndirect's args parameter
			// and the mesh shader's own excess-workgroup readback; valid only
			// when UseMeshShaderArgs.
			Handle<GPUBuffer> MeshTaskArgsBuffer{};
			Handle<GPUBuffer> RetestMeshTaskArgsBuffer{};
			uint64_t MeshTaskArgsBufferAddress = 0;
			uint64_t RetestMeshTaskArgsBufferAddress = 0;

			// Instance occlusion retest list; consumed by AddInstanceOcclusionRetestPass.
			RGBufferHandle InstanceRetestRG{};
			RGBufferHandle InstanceRetestDispatchArgsRG{};

			uint64_t ClusterIndexRangeBufferAddress = 0;
			uint64_t MeshletBoundsBufferAddress = 0;
			// Mesh-shader path only (UseMeshShaderArgs); see GeometryAllocation's identical fields.
			uint64_t ClusterLocalGeometryRangeBufferAddress = 0;
			uint64_t MeshletVertexReferenceBufferAddress = 0;
			uint64_t MeshletLocalTriangleBufferAddress = 0;
			uint32_t MaxInitialChunksPerView = 0;
			uint32_t MaxRetestChunksPerView = 0;
			// Reuse the imported buffers to preserve graph dependency tracking.
			RGBufferHandle ClusterIndexRangeRG{};
			RGBufferHandle MeshletBoundsRG{};

			// "Debug: visualize dropped-by-HZB meshlets" -- only valid when
			// the HZB rejects view and HZB occlusion are enabled this frame (see
			// SceneVisibility.h's EnsureDebugHZBRejectCapacity comment).
			RGBufferHandle DebugHZBRejectArgsRG{};
			RGBufferHandle DebugHZBRejectCountRG{};
			RGBufferHandle DebugHZBRejectVisibleMeshletRG{};
			Handle<GPUBuffer> DebugHZBRejectArgsBuffer{};
			Handle<GPUBuffer> DebugHZBRejectCountBuffer{};
			uint64_t DebugHZBRejectVisibleMeshletBufferAddress = 0;
		};

		// Resolve submission capacity and register initial culling against the previous frame HZB.
		CullingSubmissionPlan PrepareCullingAndSubmission(
			uint32_t frameIndex, bool useGPUCulling, bool hasShadowCastingLight, uint32_t instanceCount,
			uint64_t instanceBufferAddress, const std::array<RasterDrawRange, RasterBucketCount>& drawRanges,
			RGTextureHandle hzbRG);

		// Retest only pending meshlets against the current frame HZB.
		void AddMeshletOcclusionRetestPass(
			const CullingSubmissionPlan& plan, uint32_t frameIndex, uint32_t cullViewCount, uint64_t instanceBufferAddress, RGTextureHandle hzbRG);

		// Retest instances the Initial pass deferred; recovered instances feed the meshlet occlusion retest.
		void AddInstanceOcclusionRetestPass(
			const CullingSubmissionPlan& plan, uint32_t frameIndex, uint32_t cullViewCount, uint64_t instanceBufferAddress, RGTextureHandle hzbRG);

		// Shared raster-pass inputs and resolved draw submission resources.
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
			uint32_t DrawCommandCapacityPerView = 0;
			uint32_t MeshletCountViewOffset = 0;
			uint64_t MainViewByteBase = 0;
			// Zero outside Granularity: Meshlet mode -- see DrawArea's
			// identical field.
			uint64_t VisibleMeshletBufferAddress = 0;
			// See CullingSubmissionPlan's identical field.
			RGBufferHandle VisibleMeshletRG{};

			// Pending-only retest draw arguments; consumed only by
			// AddRetestPreDepthPass's second PreDepth draw, never by Forward
			// (see CullingSubmissionPlan's identical fields).
			RGBufferHandle RetestIndirectDrawArgsRG{};
			RGBufferHandle RetestCountRG{};
			Handle<GPUBuffer> RetestIndirectDrawArgsBuffer{};
			Handle<GPUBuffer> RetestCountBuffer{};

			// Mesh-shader PreDepth path; mirrors CullingSubmissionPlan's identical fields.
			bool UseMeshShaderPath = false;
			RGBufferHandle MeshTaskArgsRG{};
			RGBufferHandle RetestMeshTaskArgsRG{};
			Handle<GPUBuffer> MeshTaskArgsBuffer{};
			Handle<GPUBuffer> RetestMeshTaskArgsBuffer{};
			uint64_t MeshTaskArgsBufferAddress = 0;
			uint64_t RetestMeshTaskArgsBufferAddress = 0;
			uint64_t ClusterIndexRangeBufferAddress = 0;
			uint64_t ClusterLocalGeometryRangeBufferAddress = 0;
			uint64_t MeshletVertexReferenceBufferAddress = 0;
			uint64_t MeshletLocalTriangleBufferAddress = 0;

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
			const FrameRasterResources& resources, RGTextureHandle sceneDepthRG, RGTextureHandle visibilityBufferRG,
			const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings);

		// One bucket's mesh-task-indirect PreDepth draw -- the alternative to
		// RenderPreDepthPass's indexed draw, selected by resources.UseMeshShaderPath.
		// meshTaskArgs/meshTaskArgsBufferAddress name the phase-appropriate pair
		// (resources.MeshTaskArgsBuffer for P1, resources.RetestMeshTaskArgsBuffer for P2).
		void RenderMeshPreDepthBucket(
			GraphicsCommandList& graphics, const FrameRasterResources& resources,
			const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings,
			Handle<GPUBuffer> meshTaskArgs, uint64_t meshTaskArgsBufferAddress, uint32_t bucket);

		// Append recovered geometry to existing SceneDepth/VisibilityBuffer without clearing them.
		void AddRetestPreDepthPass(
			const FrameRasterResources& resources, RGTextureHandle sceneDepthRG, RGTextureHandle visibilityBufferRG,
			const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings);

		// Each cascade targets a different RenderTargetTexture, so (unlike Sky
		// and Forward) they cannot share one Dynamic Rendering scope; each is
		// registered as its own graph pass, in cascade order.
		void AddShadowPasses(
			const FrameRasterResources& resources, bool hasShadowCastingLight,
			const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG,
			const std::array<Handle<BindGroup>, RasterBucketCount>& shadowBindings);

		// Compute-based Deferred base pass: resolves VisibilityBuffer into the thin GBuffer and
		// accumulates emission into SceneColor. No-op outside Meshlet granularity (see
		// FrameRasterResources::VisibleMeshletRG -- VisibilityBuffer is otherwise unused).
		void AddMaterialResolvePass(
			const FrameRasterResources& resources, RGTextureHandle visibilityBufferRG, RGTextureHandle sceneColorRG,
			RGTextureHandle gBufferAlbedoRG, RGTextureHandle gBufferNormalRG, RGTextureHandle gBufferRoughnessMetalnessRG);

		// Shades the thin GBuffer (sun + CSM + IBL) and adds onto the emission Material Resolve
		// already wrote into SceneColor. Same Meshlet-granularity-only guard as Material Resolve.
		void AddDeferredLightingPass(
			const FrameRasterResources& resources, RGTextureHandle visibilityBufferRG, RGTextureHandle sceneDepthRG, RGTextureHandle sceneColorRG,
			RGTextureHandle gBufferAlbedoRG, RGTextureHandle gBufferNormalRG, RGTextureHandle gBufferRoughnessMetalnessRG,
			bool hasShadowCastingLight, const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG);

		// Fills this frame's debug line list (frustums + one AABB per
		// instance) when "Debug: visualize culling" is enabled, so
		// AddDebugLinePass below has a vertex count/address ready. Returns
		// the vertex count to draw (0 when the debug view is off).
		uint32_t UpdateDebugCullingLines(uint32_t frameIndex, bool useGPUCulling);

		// Sky and forward passes share attachments so consecutive passes can merge into one rendering scope.
		// sceneColorLoadOp: CLEAR in Forward (Sky runs first, Forward repaints every geometry
		// pixel after); LOAD in Deferred (Sky runs after lighting and must not erase it --
		// its own depth test still limits its writes to background pixels either way).
		void AddSkyPass(RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG);
		void AddForwardGeometryPass(
			const FrameRasterResources& resources, RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG,
			bool hasShadowCastingLight, const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG);

		// Draw before Composite, sharing the forward rendering scope.
		void AddDebugLinePass(
			RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG, uint32_t frameIndex,
			uint32_t debugLineVertexCount, bool useGPUCulling);

		// Read final HZB rejects for a debug-only overlay; leave the real culling buffers untouched.
		void AddHZBRejectDebugPass(
			RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG, uint32_t frameIndex,
			const FrameRasterResources& resources);

		// Reads SceneColor and writes the LDR CompositeOutput that
		// GetFinalPassImage() exposes.
		void AddCompositePass(RGTextureHandle sceneColorRG, RGTextureHandle compositeOutputRG);

		// Import the HZB once so both builds share the same graph resource and access history.
		RGTextureHandle ImportHZB();

		// Build from initial depth and then final depth using the same imported HZB.
		void AddHZBBuildPass(RGTextureHandle sceneDepthRG, RGTextureHandle hzbRG, const char* passName);

		// "Debug: HZB" view: replaces the normal Composite output with a
		// linearized visualization of one HZB mip. Mutually exclusive with
		// AddCompositePass for the frame.
		void AddHZBDebugPass(RGTextureHandle hzbRG, RGTextureHandle compositeOutputRG, uint32_t frameIndex);

		// "Debug: visualize visibility buffer" view; mutually exclusive with AddCompositePass/AddHZBDebugPass.
		void AddVisibilityDebugPass(RGTextureHandle visibilityBufferRG, RGTextureHandle compositeOutputRG, const FrameRasterResources& resources);

		// "Debug: visualize GBuffer" view (Albedo/Normal/Roughness-Metalness, selected by
		// m_DebugGBufferChannel); mutually exclusive with the other full-screen debug views.
		void AddGBufferDebugPass(
			RGTextureHandle gBufferAlbedoRG, RGTextureHandle gBufferNormalRG, RGTextureHandle gBufferRoughnessMetalnessRG,
			RGTextureHandle compositeOutputRG);

		// Compiles the graph built up by the Add*Pass calls above, then
		// executes and submits it on the main command buffer. usesMeshShaderPath excludes the
		// recording from the legacy pipeline-statistics query -- see CommandBuffer::BeginRenderThread.
		void CompileAndSubmitFrame(uint32_t frameIndex, bool usesMeshShaderPath);

		// Report completed instance-cull counts; fall back to the CPU range before readback is available.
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
			// in ForwardPBR.glsl), w = 1 disables directional shadow evaluation.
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
		// Separate view onto m_SceneColor's image, its descriptor forced to GENERAL for
		// MaterialResolve/DeferredLighting's storage writes. See RecreateForcedGeneralStorageView.
		Handle<ImageView> m_SceneColorStorageView;
		Handle<RenderTargetTexture> m_SceneDepth;
		// Main view only; packs visible-meshlet slot + triangle index (PackVisibilityId).
		Handle<RenderTargetTexture> m_VisibilityBuffer;
		Handle<RenderTargetTexture> m_CompositeOutput;
		// Material Resolve's thin GBuffer (compute-based Deferred base pass); read back by
		// Deferred Lighting and by the GBuffer debug views.
		Handle<RenderTargetTexture> m_GBufferAlbedo;
		Handle<RenderTargetTexture> m_GBufferNormal;
		Handle<RenderTargetTexture> m_GBufferRoughnessMetalness;
		// Separate views onto the GBuffers above, forced to GENERAL for MaterialResolve's
		// storage writes; same reason as m_SceneColorStorageView.
		Handle<ImageView> m_GBufferAlbedoStorageView;
		Handle<ImageView> m_GBufferNormalStorageView;
		Handle<ImageView> m_GBufferRoughnessMetalnessStorageView;
		std::array<Handle<RenderTargetTexture>, ShadowCascadeCount> m_ShadowMaps;
		bool m_ShadowMapsBound = false;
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
		// Mesh-shader PreDepth alternative; invalid handles when
		// Device::SupportsMeshShaders() is false, since m_UseMeshShaderRasterization
		// is unreachable from the UI in that case.
		std::array<Handle<GraphicsPipeline>, RasterBucketCount> m_PreDepthMeshBucketPipelines;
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
		Handle<BindGroupLayout> m_MaterialResolveBindGroupLayout;
		Handle<BindGroup> m_MaterialResolveBindGroup;
		Handle<ComputePipeline> m_MaterialResolvePipeline;
		Handle<BindGroupLayout> m_DeferredLightingBindGroupLayout;
		Handle<BindGroup> m_DeferredLightingBindGroup;
		Handle<ComputePipeline> m_DeferredLightingPipeline;

		Ref<UniformBufferSet> m_CameraBufferSet;
		Ref<UniformBufferSet> m_LightingBufferSet;
		Ref<UniformBufferSet> m_ShadowBufferSet;
		Ref<StorageBufferSet> m_MaterialBufferSet;
		uint64_t m_TextureRegistryRevision = 0;

		// Pass ordering and barriers for this renderer's frame; rebuilt (Reset()
		// then re-added) every Render() call rather than reconstructed.
		RenderGraph m_RenderGraph;

		// CPU direct or indirect submission baseline; GPU culling forces indirect submission.
		bool m_UseIndirectSubmission = false;
		bool m_SubmissionLockedForBenchmark = false;

		// GPU culling replaces CPU-generated indirect arguments.
		Scope<SceneVisibility> m_SceneVisibility;
		// Defaults on: GPU-driven culling is the engine's normal path now,
		// not an opt-in experiment.
		bool m_UseGPUCulling = true;
		// Freeze the main culling camera independently of the rendering camera.
		bool m_FreezeCullingView = false;
		CullView m_FrozenMainCullView{};
		// View/projection pair backing m_FrozenMainCullView (HZBTestView
		// needs them separately, unlike CullView's combined ViewProjection)
		// -- freezing the culling view also freezes which viewpoint the HZB
		// occlusion test runs from, same reasoning as m_FrozenMainCullView.
		glm::mat4 m_FrozenMainView{};
		glm::mat4 m_FrozenMainProjection{};
		// Debug comparison: restore the cascade near-plane test to reveal missing shadow casters.
		bool m_DebugDisableNearPlaneSkip = false;
		bool m_ShadowsEnabled = true;
		// Order matches the Debug view combo in UI_RendererSettings.
		enum class DebugView
		{
			Lit = 0,
			Culling,
			ShadowCascades,
			Meshlets,
			HZB,
			VisibilityBuffer,
			GBuffer,
			HZBRejects
		};
		DebugView m_DebugView = DebugView::Lit;

		// Compact mode reserves output slots atomically; fixed-slot mode preserves instance order.
		bool m_UseCompactMode = true;
		// In Compact mode, select per-meshlet rather than whole-instance indirect draws.
		bool m_UseMeshletDraws = true;
		bool m_MeshletDrawCapacitySupported = true;
		struct MeshletCapacityDiagnostics
		{
			bool Evaluated = false;
			bool MeshletPathActive = false;
			uint32_t InstanceCount = 0;
			uint32_t ViewCount = 0;
			uint64_t PotentialDrawSlots = 0;
			uint64_t InitialWorkItems = 0;
			std::array<uint64_t, RasterBucketCount> BucketDrawSlots{};
			uint64_t MaxDrawCount = 0;
			uint64_t MaxBucketSlots = 0;
			uint64_t MaxDrawSlotsPerView = 0;
			uint64_t MaxVisibleSlotsPerView = 0;
			uint64_t MaxRetestWorkItems = 0;
			uint64_t MaxInitialWorkItemsPerView = 0;
			uint32_t PlannedVisibleSlots = 0;
			uint32_t PlannedRetestWorkItems = 0;
			std::array<uint32_t, RasterBucketCount> PlannedBucketSlots{};
		};
		void UI_VisibilityDemand();
		void UI_GeometryDiagnostics();
		void StartClusterLodDiagnostic(const GeometryDiagnosticPrototype& prototype, ClusterLodExperiment experiment);
		MeshletCapacityDiagnostics m_MeshletCapacityDiagnostics;
		std::array<MeshletCapacityDiagnostics, SceneVisibility::FrameCount> m_FrameMeshletCapacityDiagnostics{};
		MeshletCapacityDiagnostics m_CompletedMeshletCapacityDiagnostics;

		std::array<EffectiveRenderConfiguration, SceneVisibility::FrameCount> m_FrameRenderConfigurations{};
		EffectiveRenderConfiguration m_CompletedRenderConfiguration;

		SceneVisibility::AllocationStats m_CompletedVisibilityAllocations;
		std::array<uint64_t, RasterBucketCount> m_PeakVisibleRequests{};
		uint64_t m_PeakTotalVisibleRequests = 0;
		uint32_t m_PeakRetestRequests = 0;
		// Only read when m_UseMeshletDraws: toggles MeshletCull's output-slot
		// reservation between a plain atomic per surviving thread and
		// subgroup-ballot compaction (one atomic per subgroup). Same visible
		// output either way -- this exists to A/B the two paths.
		bool m_UseSubgroupCompaction = true;
		// Only read when m_UseMeshletDraws: toggles MeshletCull's backface
		// cone test (skipped per-instance for two-sided buckets and
		// non-uniform scale regardless). On by default -- cone culling only
		// removes triangles backface culling would discard anyway.
		bool m_UseConeCulling = true;
		// "Shading" toggle: Forward vs Deferred (visibility buffer + GBuffer).
		// Deferred skips AddForwardGeometryPass and needs Meshlet granularity, same as
		// the GBuffer debug view -- VisibilityBuffer is otherwise all InvalidVisibilityId.
		bool m_UseDeferredShading = true;
		// Enable HZB occlusion in both meshlet culling stages.
		bool m_UseHZBOcclusion = true;
		// Only read when m_UseMeshletDraws and Device::SupportsMeshShaders():
		// rasterizes main-view PreDepth (P1 + P2, opaque + masked) with mesh
		// shaders instead of vertex-pulling + the indexed index buffer. An
		// alternative rasterization path for A/B comparison, not a replacement --
		// off by default, Indexed stays the validated baseline everywhere else.
		bool m_UseMeshShaderRasterization = true;
		// Initial culling readback cached after fram
		// e-slot completion for statistics.
		std::vector<uint32_t> m_CullStatsCache;
		uint32_t m_CullStatsViewCount = 0;
		// Retest readback contains meshlet counters only, not a second instance-cull count.
		std::vector<uint32_t> m_RetestCullStatsCache;
		uint32_t m_RetestCullStatsViewCount = 0;

		// Reuse the uploaded culling views for debug drawing, including a frozen main view.
		std::vector<CullView> m_LastFrameCullViews;

		// "Debug: sphere sanity stats" checkbox in OnImGuiRender --
		// min/median/max/histogram of WorldBoundingSphere.w, read from
		// RenderScene's cached CPU instance array (see
		// SetCacheInstanceDataForDebug in Render()).
		bool m_ShowSphereSanityStats = false;
		bool m_ShowGeometryDiagnosticReport = false;
		GeometryDiagnosticReport m_GeometryDiagnosticReport;
		size_t m_SelectedPrototype = 0;
		std::string m_ClusterLodReport;
		Handle<ComputePipeline> m_ClusterValidationPipeline;
		bool m_ClusterValidationRequested = false;
		std::string m_ClusterValidationReport;
		std::future<std::string> m_ClusterLodJob;

		// Debug frusta and instance bounds colored by main-view frustum visibility.
		Scope<DebugLineRenderer> m_DebugLineRenderer;
		Handle<GraphicsPipeline> m_DebugLinePipeline;
		Handle<BindGroupLayout> m_DebugLineBindGroupLayout;
		Handle<BindGroup> m_DebugLineBindGroup;

		Scope<HZBBuilder> m_HZBBuilder;
		// "Debug: HZB" view; m_DebugHZBMip is clamped to
		// [0, m_HZBBuilder->GetMipCount() - 1] when drawn.
		int32_t m_DebugHZBMip = 0;
		Handle<GraphicsPipeline> m_HZBDebugPipeline;
		Handle<BindGroupLayout> m_HZBDebugBindGroupLayout;
		Handle<BindGroup> m_HZBDebugBindGroup;

		// "Debug: visualize visibility buffer" view.
		Handle<GraphicsPipeline> m_VisibilityDebugPipeline;
		Handle<BindGroupLayout> m_VisibilityDebugBindGroupLayout;
		Handle<BindGroup> m_VisibilityDebugBindGroup;

		// "Debug: visualize GBuffer" view; m_DebugGBufferChannel selects Albedo/Normal/Roughness-Metalness.
		int32_t m_DebugGBufferChannel = 0;
		Handle<GraphicsPipeline> m_GBufferDebugPipeline;
		Handle<BindGroupLayout> m_GBufferDebugBindGroupLayout;
		Handle<BindGroup> m_GBufferDebugBindGroup;

		// Debug-only routing for the main camera; shadow cascades remain on the initial path.
		bool m_DebugForceMainViewToRetest = false;

		// Overlay final HZB rejects against scene depth without writing depth; visible rejects indicate possible false positives.
		Handle<GraphicsPipeline> m_HZBRejectDebugPipeline;

		// History is invalid after construction or resize until depth has been built.
		HZBTestView m_PreviousMainHZBTestView{};
		bool m_HZBHistoryValid = false;
	};
}
