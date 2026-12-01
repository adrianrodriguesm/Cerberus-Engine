#pragma once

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
	// eventually a deferred shading path) for the rest of the project -- see
	// docs/tasks/done/T6-gpu-instance-culling.md.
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
		// Culling: Off uses this same T4 CPU-args/DrawStream toggle as the
		// baseline; GPU instance culling (docs/tasks/T6-...) replaces it with its
		// own path without removing this one.
		bool UsesIndirectSubmission() const { return m_UseIndirectSubmission; }
		void SetIndirectSubmission(bool enabled) { m_UseIndirectSubmission = enabled; }
		void LockSubmissionForBenchmark(bool locked) { m_SubmissionLockedForBenchmark = locked; }

		// T6 step 4 (docs/tasks/done/T6-gpu-instance-culling.md): the
		// benchmark's culling/compaction sweep drives these the same way it
		// already drives SetIndirectSubmission above.
		bool UsesGPUCulling() const { return m_UseGPUCulling; }
		void SetGPUCulling(bool enabled) { m_UseGPUCulling = enabled; }
		bool UsesCompactMode() const { return m_UseCompactMode; }
		void SetCompactMode(bool compact) { m_UseCompactMode = compact; }
		// A frozen culling view tests against a stale frustum from whatever
		// camera was active when it was frozen -- the benchmark must force
		// this off for the run's duration (see BenchmarkPanel::StartRun) or
		// GPU culling would run against the wrong camera entirely.
		bool IsCullingViewFrozen() const { return m_FreezeCullingView; }
		void SetFreezeCullingView(bool frozen) { m_FreezeCullingView = frozen; }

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
			// cascades, z = debug: visualize meshlets (docs/tasks/T7-meshlets.md
			// Step 2 -- see MeshletDebugColor in ForwardPBR.glsl), w = unused.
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
		// filled by the CPU) -- same T4 toggle Forward exposes; GPU instance
		// culling (T6) adds its own Culling mode alongside this one rather than
		// replacing it. Both must produce the same image.
		bool m_UseIndirectSubmission = false;
		bool m_SubmissionLockedForBenchmark = false;

		// T6 step 2 (docs/tasks/done/T6-gpu-instance-culling.md): GPU instance
		// frustum culling, ZeroInstance mode. Off leaves T4's CPU args
		// (m_RenderScene->GetIndirectArgsBuffer) as the baseline; GPU replaces
		// them with m_InstanceCulling's per-view culled args and forces
		// indirect submission (the CPU can't skip individual instances in a
		// DrawStream replay).
		Scope<InstanceCulling> m_InstanceCulling;
		// Defaults on: GPU-driven culling is the engine's normal path now,
		// not an opt-in experiment -- see docs/tasks/done/T6-gpu-instance-culling.md.
		bool m_UseGPUCulling = true;
		// Freezes the main camera's cull view while the camera keeps moving,
		// so geometry leaving the frozen frustum visibly disappears -- the
		// acceptance check for this step.
		bool m_FreezeCullingView = false;
		CullView m_FrozenMainCullView{};
		// Debug-only: forces cascade CullViews to skip the CullView_SkipNearPlane
		// flag, so a caster between the light and the cascade's near slice gets
		// wrongly culled -- the acceptance check for the "holes in shadows
		// without the near-plane fix" known risk (docs/tasks/done/T6-gpu-
		// instance-culling.md). Off by default; never touches ZeroInstance vs
		// Compact or the baseline CPU path.
		bool m_DebugDisableNearPlaneSkip = false;
		// Debug-only: ForwardPBR.glsl replaces the shaded color with a flat
		// tint per shadow cascade actually sampled by EvaluateShadow (cyan
		// means it fell through every cascade) -- see CascadeDebugColor.
		bool m_DebugVisualizeCascades = false;
		// docs/tasks/T7-meshlets.md Step 2: see MeshletDebugColor in
		// ForwardPBR.glsl -- same pattern as m_DebugVisualizeCascades, its own
		// uvec4 component (DirectionalLightParameters.z) so it doesn't need a
		// new UBO field.
		bool m_DebugVisualizeMeshlets = false;

		// T6 step 3: Compact mode allocates slots atomically (consumed with
		// DrawIndexedIndirectCount), instead of step 2's ZeroInstance mode
		// (the deterministic reference -- see docs/tasks/T6-..., "Known
		// risks" -- still available via the Compaction combo). Defaults on:
		// the benchmark found ZeroInstance/Compact statistically
		// indistinguishable, so Compact's real draw-count reduction is the
		// better default.
		bool m_UseCompactMode = true;
		bool m_DrawMeshlets = false;
		bool m_MeshletDrawCapacitySupported = true;
		// Visible-instance counts InstanceCulling::ReadVisibleCounts last
		// returned, [view * RasterBucketCount + bucket] -- cached here so
		// OnImGuiRender() can display them without re-reading GPU memory
		// outside Render()'s frame-in-flight timing. Empty until GPU culling
		// has run for FrameCount frames.
		std::vector<uint32_t> m_CullStatsCache;
		uint32_t m_CullStatsViewCount = 0;

		// This frame's CullView[] (main view then shadow cascades, same
		// order as the local `cullViews` array in Render()), kept here so
		// the visualize-culling debug draw (docs/tasks/T7-meshlets.md Step 0)
		// can reuse exactly what the GPU was actually given instead of
		// rebuilding it (which could drift, e.g. under "Freeze culling
		// view"). Empty when GPU culling didn't run.
		std::vector<CullView> m_LastFrameCullViews;

		// docs/tasks/T7-meshlets.md Step 0: "Debug: sphere sanity stats"
		// checkbox in OnImGuiRender -- min/median/max/histogram of
		// WorldBoundingSphere.w, read from RenderScene's cached CPU instance
		// array (see SetCacheInstanceDataForDebug in Render()).
		bool m_ShowSphereSanityStats = false;

		// docs/tasks/T7-meshlets.md Step 0: "Debug: visualize culling"
		// checkbox -- draws the main view's and each cascade's frustum, plus
		// an AABB per instance colored by a CPU-side frustum/sphere test
		// against the main view (green visible, red culled), so the
		// acceptance check ("does cascade 0 actually contain near geometry
		// in Street view?") has something to look at instead of only
		// numbers. Pipeline
		// and bind group follow this renderer's usual pattern (owned here,
		// alongside Composite's -- see CreateRasterResources); the buffer
		// and CPU-side line list are DebugLineRenderer's own (see its
		// header's CLAUDE.md section 3 reasoning).
		bool m_DebugVisualizeCulling = false;
		Scope<DebugLineRenderer> m_DebugLineRenderer;
		Handle<GraphicsPipeline> m_DebugLinePipeline;
		Handle<BindGroupLayout> m_DebugLineBindGroupLayout;
		Handle<BindGroup> m_DebugLineBindGroup;
	};
}
