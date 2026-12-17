#pragma once
#include "Scene/Scene.h"
#include "Asset/Assets/MeshAsset.h"
#include "Asset/Assets/InstanceBatchAsset.h"
#include "Renderer/Scene/Camera.h"
#include "Renderer/Scene/GeometryPool.h"
#include "Renderer/Scene/GlobalTextureRegistry.h"
#include "Renderer/RHI/Image.h"
#include "Renderer/Core/RenderObjectID.h"
#include "Renderer/RenderGraph/RenderGraph.h"
#include <span>
namespace cerberus
{
	struct SceneVisibilitySpecification
	{
		uint32_t MaxVisibleMeshletsPerView = 4u * 1024u * 1024u;
		uint32_t MaxRetestWorkItems = 4u * 1024u * 1024u;
	};

	struct SceneRendererSpecification
	{
		bool SwapChainTarget = false;
		glm::ivec2 Resolution;
		GeometryPoolSpecification GeometryPool;
		SceneVisibilitySpecification Visibility;
	};

	struct SceneRendererCamera
	{
		Camera Camera;
		glm::vec3 ViewPosition;
		glm::vec3 Target;
		glm::mat4 ViewMatrix;
		float Near, Far;
	};

	struct InstanceCullWorkload
	{
		bool HasReadback = false;
		uint32_t RegisteredInstances = 0;
		uint64_t VisibleInstances = 0;
		uint64_t VisibleTriangles = 0;
	};

	class SceneRenderer
	{
	public:
		SceneRenderer() = default;
		virtual ~SceneRenderer() = default;

		virtual void SetViewportSize(uint32_t width, uint32_t height) = 0;

		virtual bool IsRegistered(RenderObjectID renderObjectID) = 0;
		// submeshIndex: -1 registers every submesh (default). >= 0 filters
		// registration down to that single submesh index.
		virtual bool RegisterMesh(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& transform, int32_t submeshIndex = -1) = 0;
		// One RenderObjectID identifies the entire static batch.
		virtual bool RegisterMeshInstances(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& baseTransform, std::span<const InstanceTransform> instanceTransforms) = 0;
		virtual bool UnregisterMesh(RenderObjectID renderObjectID) = 0;
		virtual void UpdateMeshTransform(RenderObjectID renderObjectID, const glm::mat4& transform) = 0;
		virtual bool UpdateMeshMaterials(RenderObjectID renderObjectID, const Ref<MaterialTable>& materialTable) = 0;
		virtual void OnMaterialAssetChanged(const Ref<MaterialAsset>& materialAsset) = 0;
		virtual void SetSkyLight(const Ref<EnvironmentMap>& environment, float intensity, uint32_t sampleLOD) = 0;
		virtual void SetDirectionalLights(std::span<const DirectionalLight> directionalLights) = 0;

		virtual void Render(const SceneRendererCamera& sceneRendererCamera) = 0;
		
		virtual void OnImGuiRender() = 0;
		virtual void UI_RendererSettings(bool embedded) = 0;

		virtual Handle<ImageView> GetFinalPassImage() const = 0;

		// Resolved timings for the last submitted graph; empty before the renderer has rendered.
		virtual std::span<const RGPassTiming> GetLastFramePassTimings() const = 0;

		// Scene geometric complexity, for reporting (e.g. a benchmark CSV
		// header) -- see RenderScene::GetTotalTriangleCount()'s comment for
		// exactly what this counts.
		virtual uint64_t GetTotalTriangleCount() const = 0;
		virtual uint32_t GetMeshInstanceCount() const = 0;
		// Delayed main-view instance-frustum counts, before meshlet/HZB rejection.
		virtual InstanceCullWorkload GetMainViewCullWorkload() const { return {}; }

		// Memory footprint for reporting (e.g. a benchmark CSV's memory
		// section) -- this renderer's RenderScene's GeometryPool usage and
		// bindless texture registry occupancy.
		virtual GeometryPool::Stats GetGeometryPoolStats() const = 0;
		virtual uint32_t GetTextureRegistryUsedCount() const = 0;
		virtual GlobalTextureRegistry::Diagnostics GetTextureRegistryDiagnostics() const = 0;
		virtual uint32_t GetTextureRegistryCapacity() const = 0;
	};
}
