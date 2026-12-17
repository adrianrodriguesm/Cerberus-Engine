#pragma once
#include "Cerberus.h"

#include "Panels/EditorPanel.h"
#include "Panels/BenchmarkPanel.h"
#include "ImGui/ImGuizmo.h"
#include <limits>
#include <unordered_map>
namespace cerberus
{
	class EditorLayer : public Layer
	{
		struct ViewportRay
		{
			glm::vec3 Origin = glm::vec3(0.0f);
			glm::vec3 Direction = glm::vec3(0.0f, 0.0f, -1.0f);
		};

		struct ViewportHit
		{
			Entity HitEntity;
			glm::vec3 Position = glm::vec3(0.0f);
			float Distance = std::numeric_limits<float>::max();
			uint32_t MaterialSlot = 0;
		};

		struct MeshBounds
		{
			glm::vec3 Min = glm::vec3(0.0f);
			glm::vec3 Max = glm::vec3(0.0f);
			bool Valid = false;
		};

	public:
		// benchmarkScenePath/benchmarkOutputCSVPath come from the --benchmark
		// <scene> <out.csv> CLI flag, openScenePath from --scene <scene>,
		// assetTestPath from --asset-test <path>, usdSceneTestPath from
		// --usd-scene-test <path> (see EditorApplication::CreateApplication);
		// all empty means the normal interactive editor, which loads
		// "First Scene.cscene" and never auto-starts a benchmark run.
		EditorLayer(std::string benchmarkScenePath = {}, std::string benchmarkOutputCSVPath = {}, std::string openScenePath = {}, std::string assetTestPath = {}, std::string usdSceneTestPath = {}, std::vector<std::string> sceneRoundTripArguments = {});
		~EditorLayer() = default;
		virtual void OnAttach() override;
		virtual void OnDetach() override;
		virtual void OnImGuiRender() override;
		virtual void OnFrameEnd() override;
		virtual void OnEvent(Event& event) override;
		virtual void OnUpdate(Timestep ts) override;

		void SelectEntities(const std::vector<Entity>& entities);
		// Convenience wrapper for the many call sites that only ever select one
		// entity at a time.
		void SelectEntity(const Entity& entity) { SelectEntities({ entity }); }
		void DuplicateSelectedEntity();
		void DeleteSelectedEntities();
		void FocusEntity(Entity entity);

		void NewScene();
		void OpenScene();
		void OpenScene(const Ref<Scene>& scene);
		void SaveSceneAs();
		void SaveScene();
		// Restore / capture the viewport camera pose persisted in the scene file.
		void ApplyEditorCameraFromScene();
		void StoreEditorCameraToScene();
		// Events
		bool OnWindowResize(WindowResizeEvent& event);
		bool OnKeyPress(KeyPressedEvent& event);

		void UI_RenderTittleBar();
		void UI_Viewport();
		void UI_DockSpace();
		// FPS and per-pass GPU times, undocked so it stays visible with the viewport maximized.
		void UI_PerformanceOverlay();

	private:
		bool BuildViewportRay(const ImVec2& viewportPosition, const ImVec2& viewportSize, ViewportRay& ray) const;
		bool RaycastScene(const ViewportRay& ray, ViewportHit& closestHit);
		MeshBounds GetMeshBounds(const Ref<MeshSource>& meshSource);
		// AABB center of what the gizmo should be anchored to for this entity,
		// in the entity's own local space: the whole mesh's bounds for a
		// normal MeshComponent, or just that one submesh's raw (un-baked)
		// bounds for a split entity -- see GetEntityGizmoPivotOffset's body
		// for why those two cases need different bounds. Zero for anything
		// without a MeshComponent.
		glm::vec3 GetEntityGizmoPivotOffset(Entity entity);
		AssetHandle ResolveDroppedMesh(AssetHandle assetHandle);
		glm::vec3 ComputeDropPlacement(const ViewportRay& ray, const ViewportHit* surfaceHit) const;
		Entity CreateMeshEntityFromDrop(AssetHandle meshHandle, const glm::vec3& placement, Entity parent = {});
		Entity CreateSplitMeshEntitiesFromDrop(AssetHandle meshHandle, const glm::vec3& placement, Entity parent = {});
		// Dropping a USD asset that UsdGeometryImporterBackend::IsCompleteScene
		// flagged as scene-level content, instead of a single importable mesh
		// -- routes through UsdSceneImporter and places the resulting
		// hierarchy's root at placement. Returns an invalid Entity on failure.
		Entity ImportUsdSceneFromDrop(const std::filesystem::path& usdFilePath, const glm::vec3& placement, Entity parent = {});
		void RenderSubmeshSplitPopup();
		// Dropping a mesh asset onto an existing Scene Hierarchy node instead of
		// the viewport -- same resolve/split-popup flow, but parented under the
		// dropped-on entity at identity local transform instead of root-level at
		// a ray/hit position.
		void OnAssetDroppedOnEntity(AssetHandle assetHandle, Entity parent);
		bool ApplyMaterialFromDrop(AssetHandle materialHandle, const ViewportHit& hit);
		void RequestSceneRenderer(SceneRendererType rendererType);
		void RecreateSceneRenderer();
		void UI_EngineSettings();
		void UI_GeometryPoolSettings(bool reviewBeforeRender = false);
		void MeasureGeometryPool();
		void BeginGeometryPoolReview();
		void UI_GeometryPoolReview();

		Ref<Scene> m_Scene;
		std::vector<Entity> m_SelectedEntities;

		int m_GizmoType = -1;
		bool m_ViewportPanelMouseOver = false, m_ViewportPanelFocused = false;
		bool m_IsViewportMaximized = false;

		std::function<void(const std::vector<Entity>&)> m_SelectionChangedCallback = [&](const std::vector<Entity>& entities) { SelectEntities(entities); };

		// The editor owns exactly one concrete renderer. Scope prevents inactive
		// renderers from remaining alive through shared references.
		Scope<SceneRenderer> m_SceneRenderer;
		SceneRendererType m_ActiveRendererType = SceneRendererType::PathTracer;
		SceneRendererType m_PendingRendererType = SceneRendererType::PathTracer;
		bool m_RendererRecreationRequested = false;
		GeometryPoolSpecification m_GeometryPoolSpecification;
		GeometryPoolSpecification m_PendingGeometryPoolSpecification;
		SceneVisibilitySpecification m_VisibilitySpecification;
		SceneVisibilitySpecification m_PendingVisibilitySpecification;
		std::string m_GeometryPoolMeasurementStatus;
		GeometryPoolRequirements m_LastGeometryPoolRequirements;
		bool m_ShowEngineSettings = false;
		bool m_GeometryPoolReviewPending = false;
		glm::uvec2 m_RendererViewportSize = glm::uvec2(1u);
		Ref<EditorPanelManager> m_EditorPanelManager;
		// Kept as a typed member (unlike the panels only reached through
		// m_EditorPanelManager->GetPanels()) because OnUpdate calls its
		// BeginFrame()/EndFrame() every frame -- a string lookup each frame
		// for that would be pointless overhead. Still registered in
		// m_EditorPanelManager too, for the usual open/close + SetSceneContext
		// dispatch every other panel gets.
		Ref<BenchmarkPanel> m_BenchmarkPanel;
		// --benchmark <scene> <out.csv> CLI state: the scene/output path
		// requested at startup, and whether OnAttach() has kicked off that
		// run yet -- OnUpdate() closes the application once it finishes.
		std::string m_BenchmarkScenePath;
		std::string m_BenchmarkOutputCSVPath;
		bool m_BenchmarkRunRequested = false;
		// --scene <scene>: opens that scene interactively instead of "First
		// Scene.cscene" (only consulted when a benchmark run wasn't requested).
		std::string m_OpenScenePath;
		bool m_BenchmarkRunStarted = false;
		// --asset-test <path>: T16/T17 headless validation path, same status
		// as --usd-inspect/--benchmark. Resolves one asset through the real
		// AssetManager/MeshSourceSerializer path (ContentBrowserPanel must
		// already exist, since that's what registers it), logs the result,
		// and closes the application -- see OnAttach()/OnUpdate().
		std::string m_AssetTestPath;
		// --usd-scene-test <path>: headless validation path for
		// UsdSceneImporter, same status as --asset-test above. Imports the
		// full stage into m_Scene (the real Scene a drag-and-drop would
		// target) and logs UsdSceneImportResult's metrics before closing.
		std::string m_UsdSceneTestPath;
		std::vector<std::string> m_SceneRoundTripArguments;
		FlyingCamera m_Camera;
		std::vector<Entity> m_Entities;
		std::unordered_map<AssetHandle, MeshBounds> m_MeshBoundsCache;
		std::unordered_map<AssetHandle, std::vector<MeshBounds>> m_SubmeshBoundsCache;
		// Same per-submesh bounds as m_SubmeshBoundsCache, but without each
		// submesh's own node Transform applied -- i.e. in the space a split
		// entity actually renders in, where that Transform is already baked
		// into the entity's own TransformComponent instead of being reapplied
		// (RenderScene::RegisterMesh skips it for a submesh-filtered instance).
		std::unordered_map<AssetHandle, std::vector<MeshBounds>> m_RawSubmeshBoundsCache;

		// Stashed between opening "Split Into Submeshes?" and the user's choice
		// on a later frame.
		AssetHandle m_PendingSplitMeshHandle = 0;
		glm::vec3 m_PendingSplitPlacement = glm::vec3(0.0f);
		// Valid only when the split was triggered by dropping onto a Hierarchy
		// node rather than the viewport.
		Entity m_PendingSplitParent;
	};
}
