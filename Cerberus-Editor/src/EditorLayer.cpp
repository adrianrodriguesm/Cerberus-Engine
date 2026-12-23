#include "pch.h"
#include "EditorLayer.h"
#include "Core/Application.h"
#include "Core/Profiler.h"
#include "Renderer/Core/Renderer.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/Visibility/SceneVisibility.h"
#include "Renderer/Draw/DrawStreamBuilder.h"
#include "Renderer/SceneRenderer/Forward/Passes/ShadowPass.h"
#include <imgui/imgui.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#include <limits>
#include <utility>
#include "ImGui/ImGuiUtils.h"
#include "Panels/SceneHierarchyPanel.h"
#include "Panels/ScenePropertiesPanel.h"
#include "Panels/ContentBrowserPanel.h"
#include "Panels/AssetEditor.h"
#include "Panels/UsdInspectorPanel.h"
#include "Asset/USD/UsdSceneImporter.h"
#include "Scene/SceneRoundTripTest.h"
#include "Asset/Geometry/Importers/UsdGeometryImporterBackend.h"
namespace cerberus
{
	namespace
	{
		// A raw USD stage file, as opposed to UsdSceneImporter's own internal
		// ".usdmesh" dedup-key extension (see AssetExtension.h) -- only a raw
		// stage is worth re-surveying for scene-level content on drop.
		bool IsUsdStageExtension(const std::filesystem::path& path)
		{
			std::string extension = path.extension().string();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return extension == ".usd" || extension == ".usda" || extension == ".usdc" || extension == ".usdz";
		}

		bool RayIntersectsBounds(const glm::vec3& rayOrigin, const glm::vec3& rayDirection,
			const glm::vec3& boundsMin, const glm::vec3& boundsMax)
		{
			float nearDistance = 0.0f;
			float farDistance = std::numeric_limits<float>::max();
			constexpr float epsilon = 1.0e-8f;

			for (uint32_t axis = 0; axis < 3; ++axis)
			{
				if (std::abs(rayDirection[axis]) < epsilon)
				{
					if (rayOrigin[axis] < boundsMin[axis] || rayOrigin[axis] > boundsMax[axis])
					{
						return false;
					}
					continue;
				}

				const float inverseDirection = 1.0f / rayDirection[axis];
				float firstDistance = (boundsMin[axis] - rayOrigin[axis]) * inverseDirection;
				float secondDistance = (boundsMax[axis] - rayOrigin[axis]) * inverseDirection;
				if (firstDistance > secondDistance)
				{
					std::swap(firstDistance, secondDistance);
				}

				nearDistance = glm::max(nearDistance, firstDistance);
				farDistance = glm::min(farDistance, secondDistance);
				if (nearDistance > farDistance)
				{
					return false;
				}
			}

			return farDistance >= 0.0f;
		}

		bool RayIntersectsTriangle(const glm::vec3& rayOrigin, const glm::vec3& rayDirection,
			const glm::vec3& vertex0, const glm::vec3& vertex1, const glm::vec3& vertex2,
			float& hitDistance)
		{
			constexpr float epsilon = 1.0e-7f;
			const glm::vec3 edge1 = vertex1 - vertex0;
			const glm::vec3 edge2 = vertex2 - vertex0;
			const glm::vec3 perpendicular = glm::cross(rayDirection, edge2);
			const float determinant = glm::dot(edge1, perpendicular);
			if (std::abs(determinant) < epsilon)
			{
				return false;
			}

			const float inverseDeterminant = 1.0f / determinant;
			const glm::vec3 vertexOffset = rayOrigin - vertex0;
			const float barycentricU = glm::dot(vertexOffset, perpendicular) * inverseDeterminant;
			if (barycentricU < 0.0f || barycentricU > 1.0f)
			{
				return false;
			}

			const glm::vec3 crossOffset = glm::cross(vertexOffset, edge1);
			const float barycentricV = glm::dot(rayDirection, crossOffset) * inverseDeterminant;
			if (barycentricV < 0.0f || barycentricU + barycentricV > 1.0f)
			{
				return false;
			}

			hitDistance = glm::dot(edge2, crossOffset) * inverseDeterminant;
			return hitDistance >= 0.0f;
		}
	}

	EditorLayer::EditorLayer(std::string benchmarkScenePath, std::string benchmarkOutputCSVPath, std::string openScenePath, std::string assetTestPath, std::string usdSceneTestPath,
		std::vector<std::string> sceneRoundTripArguments)
		: Layer("EditorLayer")
		, m_BenchmarkScenePath(std::move(benchmarkScenePath))
		, m_BenchmarkOutputCSVPath(std::move(benchmarkOutputCSVPath))
		, m_BenchmarkRunRequested(!m_BenchmarkScenePath.empty())
		, m_OpenScenePath(std::move(openScenePath))
		, m_AssetTestPath(std::move(assetTestPath))
		, m_UsdSceneTestPath(std::move(usdSceneTestPath))
		, m_SceneRoundTripArguments(std::move(sceneRoundTripArguments))
	{
	}

	void EditorLayer::OnAttach()
	{
		AssetEditorManager::Init();
		auto resolution = Application::Get().GetWindow()->GetSize();
		m_Scene = AssetManager::GetAsset<Scene>(m_BenchmarkRunRequested
			? m_BenchmarkScenePath
			: (!m_OpenScenePath.empty() ? m_OpenScenePath : "Resources/Scenes/First Scene.cscene"));
		m_RendererViewportSize = {
			std::max(resolution.first, 1u),
			std::max(resolution.second, 1u)
		};
		m_PendingRendererType = m_Scene
			? m_Scene->GetRendererType()
			: SceneRendererType::PathTracer;
		m_RendererRecreationRequested = true;
		RecreateSceneRenderer();
		m_Camera = FlyingCamera(
			45.f,
			static_cast<float>(resolution.first) / static_cast<float>(std::max(resolution.second, 1u)),
			0.1f,
			10000.f);
		ApplyEditorCameraFromScene();


		Ref<ScenePropertiesPanel> scenePropertiesPanel = CreateRef<ScenePropertiesPanel>(m_Scene);
		Ref<SceneHierarchyPanel> sceneHierarchyPanel = CreateRef<SceneHierarchyPanel>(m_Scene);
		Ref<ContentBrowserPanel> contentBrowserPanel = CreateRef<ContentBrowserPanel>();

		if (!m_AssetTestPath.empty())
		{
			// Skips the rest of OnAttach (scene renderer, benchmark panel) and
			// the normal Application::Close() shutdown path on purpose -- this
			// is a run-once-and-exit diagnostic, same as --usd-inspect/
			// --usd-test-import, so it never reaches another frame that would
			// dereference the scene-renderer state this path never creates.
			const AssetHandle handle = AssetManager::ImportAsset(m_AssetTestPath);
			const Ref<MeshSource> meshSource = handle ? AssetManager::GetAsset<MeshSource>(handle) : nullptr;
			const bool succeeded = meshSource && meshSource->GetIndices().size() > 0;
			if (succeeded)
			{
				NV_CORE_INFO("[--asset-test] '{0}': submeshes={1} vertices={2} indices={3}", m_AssetTestPath,
					meshSource->GetSubmeshes().size(), meshSource->GetVertices().size(), meshSource->GetIndices().size() * 3);
			}
			else
			{
				NV_CORE_ERROR("[--asset-test] '{0}': import failed or produced no geometry", m_AssetTestPath);
			}
			std::exit(succeeded ? EXIT_SUCCESS : EXIT_FAILURE);
		}

		if (!m_SceneRoundTripArguments.empty())
		{
			const std::string& phase = m_SceneRoundTripArguments.front();
			int exitCode = EXIT_FAILURE;
			if (phase == "save" && m_SceneRoundTripArguments.size() == 3)
			{
				exitCode = SceneRoundTripTest::RunSavePhase(m_SceneRoundTripArguments[1], m_SceneRoundTripArguments[2]);
			}
			else if (phase == "verify" && m_SceneRoundTripArguments.size() == 2)
			{
				exitCode = SceneRoundTripTest::RunVerifyPhase(m_SceneRoundTripArguments[1]);
			}
			else
			{
				NV_CORE_ERROR("[RoundTrip] usage: --scene-roundtrip save <usd stage> <scene name> | --scene-roundtrip verify <scene name>");
			}
			Log::Flush();
			std::exit(exitCode);
		}

		if (!m_UsdSceneTestPath.empty())
		{
			// Same run-once-and-exit shape as --asset-test above, but against
			// UsdSceneImporter and the real m_Scene instead of the single-mesh
			// AssetManager path -- exercises exactly what the viewport's drop
			// handler calls (EditorLayer::ImportUsdSceneFromDrop).
			const UsdSceneImportResult result = UsdSceneImporter::ImportScene(m_UsdSceneTestPath, *m_Scene, Entity());
			if (result.Succeeded)
			{
				NV_CORE_INFO("[--usd-scene-test] '{0}': entities={1} uniqueMeshes={2} standaloneMeshes={3} "
					"instanceBatches={4} totalBatchedInstances={5} directionalLights={6} skyLights={7} "
					"unsupportedLights={8} cameras={9} importSeconds={10}",
					m_UsdSceneTestPath, result.EntityCount, result.UniqueMeshCount, result.StandaloneMeshCount,
					result.InstanceBatchCount, result.TotalBatchedInstanceCount, result.DirectionalLightCount,
					result.SkyLightCount, result.UnsupportedLightCount, result.CameraCount, result.ImportSeconds);
			}
			else
			{
				NV_CORE_ERROR("[--usd-scene-test] '{0}': {1}", m_UsdSceneTestPath, result.FailureReason);
			}
			std::exit(result.Succeeded ? EXIT_SUCCESS : EXIT_FAILURE);
		}

		m_BenchmarkPanel = CreateRef<BenchmarkPanel>();
		m_BenchmarkPanel->SetSceneContext(m_Scene);
		m_BenchmarkPanel->SetActiveSceneRenderer(m_SceneRenderer.get());
		m_BenchmarkPanel->SetLiveCamera(&m_Camera);

		if (m_BenchmarkRunRequested)
		{
			if (!m_Scene)
			{
				NV_CORE_ERROR("[--benchmark] Failed to load scene '{0}'", m_BenchmarkScenePath);
				Application::Get().Close();
			}
			else
			{
				m_BenchmarkPanel->StartRun(m_BenchmarkOutputCSVPath);
				m_BenchmarkRunStarted = m_BenchmarkPanel->IsRunning();
				if (!m_BenchmarkRunStarted)
				{
					NV_CORE_ERROR("[--benchmark] No saved benchmark cameras for '{0}' -- nothing to run", m_BenchmarkScenePath);
					Application::Get().Close();
				}
			}
		}

		AssetEditorManager::SetAssetModifiedCallback([this](const Ref<Asset>& asset)
		{
			if (!m_SceneRenderer || !asset || asset->GetAssetType() != AssetType::Material)
			{
				return;
			}

			m_SceneRenderer->OnMaterialAssetChanged(std::dynamic_pointer_cast<MaterialAsset>(asset));
		});

		scenePropertiesPanel->SetMaterialTableChangedCallback([this](RenderObjectID renderObjectID, const Ref<MaterialTable>& materialTable)
		{
			if (m_SceneRenderer)
			{
				m_SceneRenderer->UpdateMeshMaterials(renderObjectID, materialTable);
			}
		});
		scenePropertiesPanel->SetAssetFocusedCallback([this, contentBrowserPanel](AssetHandle assetHandle)
		{
			auto& panels = m_EditorPanelManager->GetPanels();
			auto contentBrowserIt = panels.find("ContentBrowserPanel");
			if (contentBrowserIt != panels.end())
			{
				contentBrowserIt->second.IsOpen = true;
			}

			contentBrowserPanel->FocusAsset(assetHandle);
		});

		sceneHierarchyPanel->SetSelectionChangedCallback(m_SelectionChangedCallback);
		sceneHierarchyPanel->SetEntityActivatedCallback([this](Entity entity)
		{
			FocusEntity(entity);
		});
		sceneHierarchyPanel->SetAssetDroppedOnEntityCallback([this](AssetHandle assetHandle, Entity target)
		{
			OnAssetDroppedOnEntity(assetHandle, target);
		});
		m_EditorPanelManager = CreateRef<EditorPanelManager>();
		m_EditorPanelManager->AddPanel("ScenePropertiesPanel", { true, scenePropertiesPanel });
		m_EditorPanelManager->AddPanel("SceneHierarchyPanel", { true, sceneHierarchyPanel });
		m_EditorPanelManager->AddPanel("ContentBrowserPanel", { true, contentBrowserPanel });
		m_EditorPanelManager->AddPanel("BenchmarkPanel", { true, m_BenchmarkPanel });

		auto usdInspectorPanel = CreateRef<UsdInspectorPanel>();
		m_EditorPanelManager->AddPanel("UsdInspectorPanel", { false, usdInspectorPanel });

		if (m_Scene && !m_BenchmarkRunRequested)
		{
			if (!m_OpenScenePath.empty())
				BeginGeometryPoolReview();
			else
				MeasureGeometryPool();
		}
	}

	void EditorLayer::OnDetach()
	{
		// Restore benchmark-owned settings while its renderer is still alive.
		if (m_BenchmarkPanel)
		{
			m_BenchmarkPanel->Shutdown();
		}
		// Persist the viewport camera pose with the scene so reopening it lands
		// back on the same vantage point.
		if (m_Scene)
		{
			StoreEditorCameraToScene();
			AssetImporter::Serialize(m_Scene);
		}

		AssetEditorManager::SetAssetModifiedCallback(nullptr);
		if (m_SceneRenderer)
		{
			Renderer::WaitIdleAndDrain();
			m_SceneRenderer.reset();
			Renderer::WaitIdleAndDrain();
		}
		m_EditorPanelManager->Shutdown();
		AssetEditorManager::Shutdown();
	}
	
	void EditorLayer::OnImGuiRender()
	{
		// Read the shortcut directly from ImGui so F11 remains global even when an
		// editor widget currently owns keyboard capture.
		if (ImGui::IsKeyPressed(Key::F11, false))
		{
			m_IsViewportMaximized = !m_IsViewportMaximized;
		}

		if (!m_IsViewportMaximized)
		{
			UI_DockSpace();
		}
		if (!m_GeometryPoolReviewPending)
		{
			Profiler::LogSlowFrame(Renderer::GetMainCommandBuffer(), m_SceneRenderer.get(), Application::Get().GetTimestep().GetMilliSeconds());
			UI_Viewport();
		}
		if (m_GeometryPoolReviewPending)
		{
			UI_GeometryPoolReview();
			return;
		}
		if (m_IsViewportMaximized)
		{
			return;
		}

		UI_EngineSettings();

		if (m_SceneRenderer)
		{
			m_SceneRenderer->OnImGuiRender();
		}
		auto timestep = Application::Get().GetTimestep();
		Profiler::OnImGuiRender(Renderer::GetMainCommandBuffer(), m_SceneRenderer.get(), timestep.GetMilliSeconds());
		m_EditorPanelManager->OnImGuiRender();
		AssetEditorManager::OnImGuiRender();
	}

	void EditorLayer::OnEvent(Event& event)
	{
		if (m_GeometryPoolReviewPending)
			return;
		m_Camera.OnEvent(event);
		EventDispatcher dispatcher(event);
		dispatcher.Dispatch<WindowResizeEvent>(BIND_EVENT_FN(EditorLayer::OnWindowResize));
		dispatcher.Dispatch<KeyPressedEvent>(BIND_EVENT_FN(EditorLayer::OnKeyPress));
	}

	void EditorLayer::OnUpdate(Timestep ts)
	{
		// A scene change requested from the event path waits until the current frame
		// has been presented. Keep showing the previous valid output in the meantime.
		if (m_GeometryPoolReviewPending || m_RendererRecreationRequested || !m_Scene || !m_SceneRenderer)
		{
			return;
		}

		// A benchmark run supplies its own held-still camera and must not let
		// user input move it -- see BenchmarkPanel::BeginFrame()'s comment.
		const FlyingCamera* benchmarkCamera = m_BenchmarkPanel ? m_BenchmarkPanel->BeginFrame() : nullptr;
		if (!benchmarkCamera)
		{
			m_Camera.OnUpdate(ts);
		}
		const FlyingCamera& activeCamera = benchmarkCamera ? *benchmarkCamera : m_Camera;

		SceneRendererCamera sceneRendererCamera;
		sceneRendererCamera.Camera = activeCamera;
		sceneRendererCamera.ViewMatrix = activeCamera.GetViewMatrix();
		sceneRendererCamera.ViewPosition = activeCamera.GetPosition();
		sceneRendererCamera.Target = activeCamera.GetTarget();
		sceneRendererCamera.Near = activeCamera.GetNearPlane();
		sceneRendererCamera.Far = activeCamera.GetFarPlane();
		m_Scene->OnUpdate(*m_SceneRenderer, sceneRendererCamera, ts);

		// Queries for this frame are only recorded once Render() above has
		// run, so the readback has to happen here, after it -- not folded
		// into the BeginFrame() call above.
		if (benchmarkCamera)
		{
			m_BenchmarkPanel->EndFrame(*m_SceneRenderer);
		}

		// --benchmark <scene> <out.csv>: the CSV is written as part of
		// finishing the run (see BenchmarkPanel::FinishRun), so once the run
		// is no longer active there is nothing left for this process to do.
		if (m_BenchmarkRunStarted && m_BenchmarkPanel && !m_BenchmarkPanel->IsRunning())
		{
			m_BenchmarkRunStarted = false;
			Application::Get().Close();
		}
	}

	void EditorLayer::OnFrameEnd()
	{
		// Change the native window only after the current frame has been presented.
		auto window = Application::Get().GetWindow();
		if (window->IsFullscreen() != m_IsViewportMaximized)
		{
			if (!window->SetFullscreen(m_IsViewportMaximized))
			{
				m_IsViewportMaximized = window->IsFullscreen();
			}
		}
		RecreateSceneRenderer();
	}

	void EditorLayer::RequestSceneRenderer(SceneRendererType rendererType)
	{
		// A benchmark run holds a direct SceneRenderer* and expects it to
		// outlive the run; tearing it down mid-run (RecreateSceneRenderer)
		// would leave that pointer dangling.
		if (!m_Scene || (m_BenchmarkPanel && m_BenchmarkPanel->IsRunning()))
		{
			return;
		}

		m_Scene->SetRendererType(rendererType);
		m_PendingRendererType = rendererType;
		m_RendererRecreationRequested = !m_SceneRenderer || rendererType != m_ActiveRendererType;
	}

	void EditorLayer::RecreateSceneRenderer()
	{
		if (m_GeometryPoolReviewPending || !m_RendererRecreationRequested || !m_Scene)
		{
			return;
		}

		// This runs after Present, never inside a queued render command. First wait
		// for all native references to the old renderer. Then release and flush it
		// before constructing the replacement, so inactive resources consume no VRAM.
		if (m_SceneRenderer)
		{
			Renderer::WaitIdleAndDrain();
			m_SceneRenderer.reset();
			Renderer::WaitIdleAndDrain();
		}

		m_Scene->ResetRendererState();

		SceneRendererSpecification specification;
		specification.SwapChainTarget = false;
		specification.GeometryPool = m_GeometryPoolSpecification;
		specification.Visibility = m_VisibilitySpecification;
		specification.Resolution = {
			static_cast<int32_t>(glm::max(m_RendererViewportSize.x, 1u)),
			static_cast<int32_t>(glm::max(m_RendererViewportSize.y, 1u))
		};

		switch (m_PendingRendererType)
		{
		case SceneRendererType::Forward:
			m_SceneRenderer = CreateScope<ForwardSceneRenderer>(m_Scene, specification);
			break;
		case SceneRendererType::PathTracer:
			m_SceneRenderer = CreateScope<PathTracerSceneRenderer>(m_Scene, specification);
			break;
		case SceneRendererType::Hybrid:
			m_SceneRenderer = CreateScope<HybridDeferredSceneRenderer>(m_Scene, specification);
			break;
		}

		m_ActiveRendererType = m_PendingRendererType;
		m_RendererRecreationRequested = false;
		if (m_BenchmarkPanel)
		{
			m_BenchmarkPanel->SetActiveSceneRenderer(m_SceneRenderer.get());
		}
		NV_CORE_INFO("Active SceneRenderer: {0}", std::string(SceneRendererTypeToString(m_ActiveRendererType)));
	}

	void EditorLayer::UI_EngineSettings()
	{
		if (!m_ShowEngineSettings)
			return;

		ImGui::SetNextWindowSize(ImVec2(760.0f, 340.0f), ImGuiCond_FirstUseEver);
		if (ImGui::Begin("Engine Settings", &m_ShowEngineSettings, ImGuiWindowFlags_NoDocking))
		{
			UI_GeometryPoolSettings();
		}
		ImGui::End();
	}

	void EditorLayer::MeasureGeometryPool()
	{
		if (!m_Scene)
			return;

		m_LastGeometryPoolRequirements = m_Scene->MeasureGeometryPoolRequirements();
		const auto& required = m_LastGeometryPoolRequirements;
		const auto& active = m_GeometryPoolSpecification;
		m_GeometryPoolMeasurementStatus = "Measured " + std::to_string(required.MeshSourceCount) + " unique mesh sources.";
		if (required.UnresolvedReferences != 0)
			m_GeometryPoolMeasurementStatus += " Incomplete: unresolved mesh or batch references.";

		constexpr double MiB = 1024.0 * 1024.0;
		const auto logCapacity = [MiB](const char* name, uint64_t bytes, uint32_t capacity)
		{
			NV_CORE_INFO("Geometry pool {}: required={:.2f} MiB, configured={:.2f} MiB",
				name, double(bytes) / MiB, double(capacity) / MiB);
		};
		NV_CORE_INFO("Geometry pool scene requirements: unique mesh sources={}, unresolved references={}",
			required.MeshSourceCount, required.UnresolvedReferences);
		logCapacity("vertices", required.VertexBytes, active.VertexCapacityBytes);
		logCapacity("indices", required.IndexBytes, active.IndexCapacityBytes);
		logCapacity("meshlet metadata", required.MeshletBytes, active.MeshletCapacityBytes);
		logCapacity("vertex references", required.MeshletVertexReferenceBytes, active.MeshletVertexReferenceCapacityBytes);
		logCapacity("local triangles", required.MeshletLocalTriangleBytes, active.MeshletLocalTriangleCapacityBytes);
		const uint64_t requiredBytes = required.VertexBytes + required.IndexBytes + required.MeshletBytes +
			required.MeshletVertexReferenceBytes + required.MeshletLocalTriangleBytes;
		const uint64_t configuredBytes = uint64_t(active.VertexCapacityBytes) + active.IndexCapacityBytes + active.MeshletCapacityBytes +
			active.MeshletVertexReferenceCapacityBytes + active.MeshletLocalTriangleCapacityBytes;
		const GPUMemoryStats memoryStats = ResourceAllocator::GetStats();
		NV_CORE_INFO("Geometry pool totals: required={:.2f} MiB, configured={:.2f} MiB; allocator block used={:.2f} MiB, unused={:.2f} MiB (all heaps, not a VRAM budget)",
			double(requiredBytes) / MiB, double(configuredBytes) / MiB, double(memoryStats.Used) / MiB, double(memoryStats.Free) / MiB);
	}

	void EditorLayer::BeginGeometryPoolReview()
	{
		MeasureGeometryPool();
		if (!m_Scene || m_BenchmarkRunRequested || (m_BenchmarkPanel && m_BenchmarkPanel->IsRunning()))
			return;

		m_PendingGeometryPoolSpecification = m_GeometryPoolSpecification;
		m_PendingVisibilitySpecification = m_VisibilitySpecification;
		m_GeometryPoolReviewPending = true;
	}

	void EditorLayer::UI_GeometryPoolReview()
	{
		if (!ImGui::IsPopupOpen("Scene geometry pool review"))
		{
			ImGui::OpenPopup("Scene geometry pool review");
		}

		const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
		ImGui::SetNextWindowViewport(mainViewport->ID);
		ImGui::SetNextWindowPos(mainViewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowSize(ImVec2(780.0f, 600.0f), ImGuiCond_Appearing);
		if (ImGui::BeginPopupModal("Scene geometry pool review", nullptr))
		{
			ImGui::TextWrapped("Scene rendering is paused. Review geometry requirements and visibility budgets before registering scene geometry on the GPU.");
			ImGui::TextWrapped("Used and active values describe the current renderer, not the new scene's requirements.");
			UI_GeometryPoolSettings(true);
			ImGui::EndPopup();
		}
	}

	void EditorLayer::UI_GeometryPoolSettings(bool reviewBeforeRender)
	{
		constexpr uint32_t MiB = 1024u * 1024u;
		constexpr uint32_t maxMiB = std::numeric_limits<uint32_t>::max() / MiB;
		auto& draft = m_PendingGeometryPoolSpecification;
		const bool canRebuild = m_Scene && (reviewBeforeRender || !m_RendererRecreationRequested) &&
			!(m_BenchmarkPanel && m_BenchmarkPanel->IsRunning());
		const bool hasActivePool = m_SceneRenderer != nullptr;
		const GeometryPool::Stats stats = hasActivePool ? m_SceneRenderer->GetGeometryPoolStats() : GeometryPool::Stats{};

		if (ImGui::CollapsingHeader("Geometry Pool", ImGuiTreeNodeFlags_DefaultOpen))
		{
			if (ImGui::Button("Measure scene") && canRebuild)
				MeasureGeometryPool();

			const bool hasMeasurement = !m_GeometryPoolMeasurementStatus.empty();
			const auto& required = m_LastGeometryPoolRequirements;
			const auto fits = [](uint64_t bytes) { return bytes <= uint64_t(maxMiB) * MiB; };
			const auto roundMiB = [](uint64_t bytes)
			{
				return static_cast<uint32_t>(std::max(uint64_t(1), (bytes + MiB - 1) / MiB) * MiB);
			};
			const bool canFit = hasMeasurement && required.UnresolvedReferences == 0 &&
				fits(required.VertexBytes) && fits(required.IndexBytes) && fits(required.MeshletBytes) &&
				fits(required.MeshletVertexReferenceBytes) && fits(required.MeshletLocalTriangleBytes);
			ImGui::SameLine();
			if (ImGui::Button("Auto fit draft") && canRebuild && canFit)
			{
				draft.VertexCapacityBytes = roundMiB(required.VertexBytes);
				draft.IndexCapacityBytes = roundMiB(required.IndexBytes);
				draft.MeshletCapacityBytes = roundMiB(required.MeshletBytes);
				draft.MeshletVertexReferenceCapacityBytes = roundMiB(required.MeshletVertexReferenceBytes);
				draft.MeshletLocalTriangleCapacityBytes = roundMiB(required.MeshletLocalTriangleBytes);
			}
			if (hasMeasurement)
			{
				ImGui::TextWrapped("%s", m_GeometryPoolMeasurementStatus.c_str());
				if (!canFit)
					ImGui::TextWrapped("Auto fit unavailable: incomplete measurement or capacity exceeds the 32-bit buffer limit.");
			}
			ImGui::TextDisabled("Required = last measured scene snapshot. Measure again after editing the scene.");
			if (hasMeasurement && (required.VertexBytes > draft.VertexCapacityBytes ||
				required.IndexBytes > draft.IndexCapacityBytes || required.MeshletBytes > draft.MeshletCapacityBytes ||
				required.MeshletVertexReferenceBytes > draft.MeshletVertexReferenceCapacityBytes ||
				required.MeshletLocalTriangleBytes > draft.MeshletLocalTriangleCapacityBytes))
			{
				ImGui::TextWrapped("Draft is smaller than the measured geometry payload. Some mesh sources may fail to register.");
			}

			if (ImGui::BeginTable("GeometryPoolCapacities", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
			{
				ImGui::TableSetupColumn("Resource");
				ImGui::TableSetupColumn("Used MiB");
				ImGui::TableSetupColumn("Active MiB");
				ImGui::TableSetupColumn("Required MiB");
				ImGui::TableSetupColumn("Draft MiB");
				ImGui::TableHeadersRow();
				const auto drawBytes = [](uint64_t bytes, bool available)
				{
					if (available)
						ImGui::Text("%.2f", static_cast<double>(bytes) / MiB);
					else
						ImGui::TextUnformatted("--");
				};
				const auto row = [&](const char* label, uint64_t used, uint64_t active, uint64_t needed, uint32_t& bytes)
				{
					ImGui::TableNextRow();
					ImGui::TableNextColumn(); ImGui::TextUnformatted(label);
					ImGui::TableNextColumn(); drawBytes(used, hasActivePool);
					ImGui::TableNextColumn(); drawBytes(active, hasActivePool);
					ImGui::TableNextColumn(); drawBytes(needed, hasMeasurement);
					ImGui::TableNextColumn();
					ImGui::PushID(label);
					ImGui::SetNextItemWidth(-1.0f);
					int value = static_cast<int>(bytes / MiB);
					if (ImGui::InputInt("##capacity", &value, 0, 0))
						bytes = static_cast<uint32_t>(std::clamp(value, 1, static_cast<int>(maxMiB))) * MiB;
					ImGui::PopID();
				};
				row("Vertices", stats.UsedVertexBytes, stats.CapacityVertexBytes, required.VertexBytes, draft.VertexCapacityBytes);
				row("Indices", stats.UsedIndexBytes, stats.CapacityIndexBytes, required.IndexBytes, draft.IndexCapacityBytes);
				row("Meshlet metadata", stats.UsedMeshletBytes, stats.CapacityMeshletBytes, required.MeshletBytes, draft.MeshletCapacityBytes);
				row("Vertex references", stats.UsedMeshletVertexReferenceBytes, stats.CapacityMeshletVertexReferenceBytes, required.MeshletVertexReferenceBytes, draft.MeshletVertexReferenceCapacityBytes);
				row("Local triangles", stats.UsedMeshletLocalTriangleBytes, stats.CapacityMeshletLocalTriangleBytes, required.MeshletLocalTriangleBytes, draft.MeshletLocalTriangleCapacityBytes);
				ImGui::TableNextRow();
				ImGui::TableNextColumn(); ImGui::TextUnformatted("Total");
				ImGui::TableNextColumn(); drawBytes(stats.UsedVertexBytes + stats.UsedIndexBytes + stats.UsedMeshletBytes + stats.UsedMeshletVertexReferenceBytes + stats.UsedMeshletLocalTriangleBytes, hasActivePool);
				ImGui::TableNextColumn(); drawBytes(stats.CapacityVertexBytes + stats.CapacityIndexBytes + stats.CapacityMeshletBytes + stats.CapacityMeshletVertexReferenceBytes + stats.CapacityMeshletLocalTriangleBytes, hasActivePool);
				ImGui::TableNextColumn(); drawBytes(required.VertexBytes + required.IndexBytes + required.MeshletBytes + required.MeshletVertexReferenceBytes + required.MeshletLocalTriangleBytes, hasMeasurement);
				ImGui::TableNextColumn(); drawBytes(uint64_t(draft.VertexCapacityBytes) + draft.IndexCapacityBytes + draft.MeshletCapacityBytes + draft.MeshletVertexReferenceCapacityBytes + draft.MeshletLocalTriangleCapacityBytes, true);
				ImGui::EndTable();
			}
			ImGui::TextWrapped("Geometry only. Excludes instances, textures, acceleration structures and transient buffers. Not a VRAM availability check.");
		}

		if (ImGui::CollapsingHeader("Visibility Pool", ImGuiTreeNodeFlags_DefaultOpen))
		{
			auto& visibility = m_PendingVisibilitySpecification;
			ImGui::Text("Active: %u visible / view | %u retest items", m_VisibilitySpecification.MaxVisibleMeshletsPerView, m_VisibilitySpecification.MaxRetestWorkItems);
			int visible = static_cast<int>(visibility.MaxVisibleMeshletsPerView);
			int retest = static_cast<int>(visibility.MaxRetestWorkItems);
			if (ImGui::InputInt("Max visible meshlets / view", &visible, 65536, 1048576))
			{
				visibility.MaxVisibleMeshletsPerView = static_cast<uint32_t>(std::clamp(visible, 4, static_cast<int>(VisibilityMeshletSlotLimit - 1u)));
			}
			if (ImGui::InputInt("Max retest work items (main view)", &retest, 65536, 1048576))
			{
				visibility.MaxRetestWorkItems = static_cast<uint32_t>(std::clamp(retest, 1, 1024 * 65535));
			}

			if (!m_GeometryPoolMeasurementStatus.empty())
			{
				const auto& required = m_LastGeometryPoolRequirements;
				const uint64_t potential = required.PotentialMeshletSlots;
				constexpr uint64_t formatLimit = VisibilityMeshletSlotLimit - 1u;
				ImGui::Separator();
				ImGui::Text("Submesh instances: %llu", static_cast<unsigned long long>(required.SubmeshInstanceCount));
				ImGui::Text("Potential meshlet slots / view: %llu", static_cast<unsigned long long>(potential));
				ImGui::Text("Visibility ID limit / view: %llu", static_cast<unsigned long long>(formatLimit));
				if (required.UnresolvedReferences != 0)
				{
					ImGui::TextWrapped("Incomplete measurement: unresolved references.");
				}
				if (potential > formatLimit)
				{
					ImGui::TextWrapped("Scene potential exceeds the visibility ID limit. Culling must reduce demand; increasing memory alone cannot cover all potential slots.");
				}

				// Estimate the same five payload buffers as the runtime capacity panel.
				// Bucket caps can reduce the actual plan, so this is not a VRAM guarantee.
				const auto limits = Renderer::GetDeviceLimits();
				const uint64_t maxBufferBytes = std::numeric_limits<uint32_t>::max();
				const uint64_t maxWorkItems = uint64_t(1024u) * limits.maxComputeWorkGroupCount[1];
				const uint64_t retestSlots = std::min({ uint64_t(visibility.MaxRetestWorkItems), potential,
					maxBufferBytes / sizeof(MeshletWorkItem), maxWorkItems });
				const auto showEstimate = [&](const char* label, uint32_t views)
				{
					const uint64_t planned = std::min({ uint64_t(visibility.MaxVisibleMeshletsPerView), potential, formatLimit,
						maxBufferBytes / (uint64_t(views) * sizeof(IndirectDrawCommand)),
						maxBufferBytes / (uint64_t(views) * sizeof(VisibleMeshlet)),
						uint64_t(RasterBucketCount) * limits.maxDrawIndirectCount });
					const uint64_t payload = planned * (uint64_t(views) * (sizeof(IndirectDrawCommand) + sizeof(VisibleMeshlet)) + sizeof(IndirectDrawCommand))
						+ uint64_t(views) * required.InitialMeshletWorkItems * sizeof(MeshletWorkItem)
						+ retestSlots * sizeof(MeshletWorkItem);
					ImGui::Text("%s: %llu slots / view, %.2f MiB (all frame slots)", label,
						static_cast<unsigned long long>(planned), double(payload) * SceneVisibility::FrameCount / MiB);
					if (required.InitialMeshletWorkItems > std::min(maxBufferBytes / (uint64_t(views) * sizeof(MeshletWorkItem)), maxWorkItems))
					{
						ImGui::TextWrapped("Initial work queue exceeds the device/buffer limit for this view count.");
					}
				};
				showEstimate("Draft, camera only", 1u);
				showEstimate("Draft, camera + shadow cascades", 1u + ShadowCascadeCount);
				ImGui::TextWrapped("Estimated upper bound for five visibility payload buffers, excluding other GPU resources. Actual visible demand (Requested) is measured during rendering; potential is not the required budget.");
			}
			ImGui::TextWrapped("Hybrid renderer only. Actual allocations also depend on device limits, scene and view count. P1/P2 share the visible budget. Overflow marks the frame incomplete; geometry may be missing. Not a VRAM availability check.");
		}

		ImGui::TextWrapped("Apply rebuilds the renderer and uploads scene geometry again.");
		if (ImGui::Button("Restore defaults"))
		{
			draft = {};
			m_PendingVisibilitySpecification = {};
		}
		ImGui::SameLine();
		const auto& active = m_GeometryPoolSpecification;
		const bool hasChanges = draft.VertexCapacityBytes != active.VertexCapacityBytes ||
			draft.IndexCapacityBytes != active.IndexCapacityBytes ||
			draft.MeshletCapacityBytes != active.MeshletCapacityBytes ||
			draft.MeshletVertexReferenceCapacityBytes != active.MeshletVertexReferenceCapacityBytes ||
			draft.MeshletLocalTriangleCapacityBytes != active.MeshletLocalTriangleCapacityBytes ||
			m_PendingVisibilitySpecification.MaxVisibleMeshletsPerView != m_VisibilitySpecification.MaxVisibleMeshletsPerView ||
			m_PendingVisibilitySpecification.MaxRetestWorkItems != m_VisibilitySpecification.MaxRetestWorkItems;
		ImGui::BeginDisabled(!canRebuild || !hasChanges);
		if (ImGui::Button(reviewBeforeRender ? "Apply and continue" : "Apply and rebuild renderer"))
		{
			m_GeometryPoolSpecification = draft;
			m_VisibilitySpecification = m_PendingVisibilitySpecification;
			m_RendererRecreationRequested = true;
			if (reviewBeforeRender)
			{
				m_GeometryPoolReviewPending = false;
				ImGui::CloseCurrentPopup();
			}
		}
		ImGui::EndDisabled();
		if (reviewBeforeRender)
		{
			if (ImGui::Button("Continue with current capacities"))
			{
				draft = m_GeometryPoolSpecification;
				m_PendingVisibilitySpecification = m_VisibilitySpecification;
				m_GeometryPoolReviewPending = false;
				ImGui::CloseCurrentPopup();
			}
		}
		if (!canRebuild)
			ImGui::TextDisabled("Measurement and rebuild unavailable during a benchmark or pending renderer recreation.");
	}

	void EditorLayer::SelectEntities(const std::vector<Entity>& entities)
	{
		m_SelectedEntities = entities;
		m_EditorPanelManager->SetSelectionContext(entities);
	}

	void EditorLayer::DuplicateSelectedEntity()
	{
		if (!m_Scene || m_SelectedEntities.empty())
		{
			return;
		}

		std::vector<Entity> duplicates;
		for (Entity entity : m_SelectedEntities)
		{
			Entity duplicateEntity = m_Scene->DuplicateEntity(entity);
			if (duplicateEntity)
			{
				duplicates.push_back(duplicateEntity);
			}
		}
		if (!duplicates.empty())
		{
			SelectEntities(duplicates);
		}
	}

	void EditorLayer::DeleteSelectedEntities()
	{
		if (!m_Scene || m_SelectedEntities.empty())
		{
			return;
		}

		std::vector<Entity> entitiesToDelete = m_SelectedEntities;
		SelectEntities({});
		for (Entity entity : entitiesToDelete)
		{
			m_Scene->DestroyEntity(entity);
		}
	}

	void EditorLayer::FocusEntity(Entity entity)
	{
		if (!entity || !entity.HasComponent<TransformComponent>())
		{
			return;
		}

		auto& transformComponent = entity.GetComponent<TransformComponent>();
		const glm::mat4 entityTransform = transformComponent.GetTransform();
		glm::vec3 boundsMin(std::numeric_limits<float>::max());
		glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
		bool hasBounds = false;

		if (entity.HasComponent<MeshComponent>())
		{
			const auto& meshComponent = entity.GetComponent<MeshComponent>();
			Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshComponent.MeshHandle);
			Ref<MeshSource> meshSource = mesh ? mesh->GetMeshSource() : nullptr;
			if (meshSource)
			{
				const auto& vertices = meshSource->GetVertices();
				const auto& submeshes = meshSource->GetSubmeshes();
				for (const Submesh& submesh : submeshes)
				{
					const size_t firstVertex = submesh.BaseVertex;
					const size_t vertexEnd = std::min(firstVertex + submesh.VertexCount, vertices.size());
					const glm::mat4 worldTransform = entityTransform * submesh.Transform;
					for (size_t vertexIndex = firstVertex; vertexIndex < vertexEnd; ++vertexIndex)
					{
						const glm::vec3 worldPosition = glm::vec3(worldTransform * glm::vec4(vertices[vertexIndex].Position, 1.0f));
						boundsMin = glm::min(boundsMin, worldPosition);
						boundsMax = glm::max(boundsMax, worldPosition);
						hasBounds = true;
					}
				}
			}
		}

		glm::vec3 focusPoint = transformComponent.GetTranslation();
		float focusRadius = 1.0f;
		if (hasBounds)
		{
			focusPoint = (boundsMin + boundsMax) * 0.5f;
			focusRadius = glm::max(glm::length(boundsMax - focusPoint), 0.1f);
		}
		else
		{
			const glm::vec3 scale = glm::abs(transformComponent.GetScale());
			focusRadius = glm::max(glm::max(scale.x, scale.y), glm::max(scale.z, 0.1f));
		}

		m_Camera.SetFocusPoint(focusPoint, focusRadius);
	}

	bool EditorLayer::BuildViewportRay(const ImVec2& viewportPosition, const ImVec2& viewportSize, ViewportRay& ray) const
	{
		if (viewportSize.x <= 0.0f || viewportSize.y <= 0.0f)
		{
			return false;
		}

		const ImVec2 mousePosition = ImGui::GetMousePos();
		const float viewportX = (mousePosition.x - viewportPosition.x) / viewportSize.x;
		const float viewportY = (mousePosition.y - viewportPosition.y) / viewportSize.y;
		if (viewportX < 0.0f || viewportX > 1.0f || viewportY < 0.0f || viewportY > 1.0f)
		{
			return false;
		}

		// GLM is configured for Vulkan's [0, 1] depth range. The viewport image
		// is presented top-to-bottom, so screen Y must be flipped into NDC.
		const glm::vec2 ndc(viewportX * 2.0f - 1.0f, 1.0f - viewportY * 2.0f);
		const glm::mat4 inverseViewProjection = glm::inverse(m_Camera.GetViewProjectionMatrix());
		glm::vec4 farPoint = inverseViewProjection * glm::vec4(ndc, 1.0f, 1.0f);
		if (std::abs(farPoint.w) < 1.0e-8f)
		{
			return false;
		}

		farPoint /= farPoint.w;
		ray.Origin = m_Camera.GetPosition();
		const glm::vec3 direction = glm::vec3(farPoint) - ray.Origin;
		if (glm::dot(direction, direction) < 1.0e-12f)
		{
			return false;
		}

		ray.Direction = glm::normalize(direction);
		return true;
	}

	EditorLayer::MeshBounds EditorLayer::GetMeshBounds(const Ref<MeshSource>& meshSource)
	{
		if (!meshSource)
		{
			return {};
		}

		if (meshSource->Handle)
		{
			auto cachedBounds = m_MeshBoundsCache.find(meshSource->Handle);
			if (cachedBounds != m_MeshBoundsCache.end())
			{
				return cachedBounds->second;
			}
		}

		MeshBounds bounds;
		bounds.Min = glm::vec3(std::numeric_limits<float>::max());
		bounds.Max = glm::vec3(std::numeric_limits<float>::lowest());
		const auto& vertices = meshSource->GetVertices();
		std::vector<MeshBounds> submeshBounds;
		std::vector<MeshBounds> rawSubmeshBounds;
		submeshBounds.reserve(meshSource->GetSubmeshes().size());
		rawSubmeshBounds.reserve(meshSource->GetSubmeshes().size());
		for (const Submesh& submesh : meshSource->GetSubmeshes())
		{
			MeshBounds currentSubmeshBounds;
			currentSubmeshBounds.Min = glm::vec3(std::numeric_limits<float>::max());
			currentSubmeshBounds.Max = glm::vec3(std::numeric_limits<float>::lowest());
			MeshBounds currentRawSubmeshBounds;
			currentRawSubmeshBounds.Min = glm::vec3(std::numeric_limits<float>::max());
			currentRawSubmeshBounds.Max = glm::vec3(std::numeric_limits<float>::lowest());
			const size_t firstVertex = submesh.BaseVertex;
			const size_t vertexEnd = std::min(firstVertex + static_cast<size_t>(submesh.VertexCount), vertices.size());
			for (size_t vertexIndex = firstVertex; vertexIndex < vertexEnd; ++vertexIndex)
			{
				const glm::vec3& rawPosition = vertices[vertexIndex].Position;
				const glm::vec3 position = glm::vec3(submesh.Transform * glm::vec4(rawPosition, 1.0f));
				bounds.Min = glm::min(bounds.Min, position);
				bounds.Max = glm::max(bounds.Max, position);
				bounds.Valid = true;
				currentSubmeshBounds.Min = glm::min(currentSubmeshBounds.Min, position);
				currentSubmeshBounds.Max = glm::max(currentSubmeshBounds.Max, position);
				currentSubmeshBounds.Valid = true;
				currentRawSubmeshBounds.Min = glm::min(currentRawSubmeshBounds.Min, rawPosition);
				currentRawSubmeshBounds.Max = glm::max(currentRawSubmeshBounds.Max, rawPosition);
				currentRawSubmeshBounds.Valid = true;
			}
			submeshBounds.emplace_back(currentSubmeshBounds);
			rawSubmeshBounds.emplace_back(currentRawSubmeshBounds);
		}

		if (meshSource->Handle)
		{
			m_MeshBoundsCache[meshSource->Handle] = bounds;
			m_SubmeshBoundsCache[meshSource->Handle] = std::move(submeshBounds);
			m_RawSubmeshBoundsCache[meshSource->Handle] = std::move(rawSubmeshBounds);
		}
		return bounds;
	}

	glm::vec3 EditorLayer::GetEntityGizmoPivotOffset(Entity entity)
	{
		if (!entity || !entity.HasComponent<MeshComponent>())
		{
			return glm::vec3(0.0f);
		}

		const auto& meshComponent = entity.GetComponent<MeshComponent>();
		Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshComponent.MeshHandle);
		Ref<MeshSource> meshSource = mesh ? mesh->GetMeshSource() : nullptr;
		if (!meshSource)
		{
			return glm::vec3(0.0f);
		}

		// A split entity's own TransformComponent already bakes in its
		// submesh's node Transform (see CreateSplitMeshEntitiesFromDrop), and
		// the renderer does not reapply it -- so the relevant bounds are the
		// *raw* submesh bounds, not the whole mesh's. A normal (unfiltered)
		// entity renders every submesh with its node Transform applied on top
		// of one shared entity transform, so the whole mesh's own bounds
		// (which already include each submesh's Transform) are what its local
		// space actually looks like.
		if (meshComponent.SubmeshIndex >= 0)
		{
			GetMeshBounds(meshSource); // ensures the raw cache below is populated
			const auto rawBoundsIt = m_RawSubmeshBoundsCache.find(meshSource->Handle);
			if (rawBoundsIt == m_RawSubmeshBoundsCache.end() ||
				(size_t)meshComponent.SubmeshIndex >= rawBoundsIt->second.size())
			{
				return glm::vec3(0.0f);
			}

			const MeshBounds& bounds = rawBoundsIt->second[meshComponent.SubmeshIndex];
			return bounds.Valid ? (bounds.Min + bounds.Max) * 0.5f : glm::vec3(0.0f);
		}

		const MeshBounds bounds = GetMeshBounds(meshSource);
		return bounds.Valid ? (bounds.Min + bounds.Max) * 0.5f : glm::vec3(0.0f);
	}

	bool EditorLayer::RaycastScene(const ViewportRay& ray, ViewportHit& closestHit)
	{
		if (!m_Scene)
		{
			return false;
		}

		bool foundHit = false;
		auto group = m_Scene->m_Registry.group<TransformComponent>(entt::get<MeshComponent>);
		for (const entt::entity entityID : group)
		{
			const auto& [transformComponent, meshComponent] = group.get<TransformComponent, MeshComponent>(entityID);
			Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshComponent.MeshHandle);
			Ref<MeshSource> meshSource = mesh ? mesh->GetMeshSource() : nullptr;
			if (!meshSource)
			{
				continue;
			}

			const glm::mat4 entityTransform = transformComponent.GetTransform();
			if (std::abs(glm::determinant(glm::mat3(entityTransform))) < 1.0e-8f)
			{
				continue;
			}

			const glm::mat4 inverseEntityTransform = glm::inverse(entityTransform);
			const glm::vec3 entityRayOrigin = glm::vec3(inverseEntityTransform * glm::vec4(ray.Origin, 1.0f));
			const glm::vec3 entityRayDirection = glm::mat3(inverseEntityTransform) * ray.Direction;
			const MeshBounds bounds = GetMeshBounds(meshSource);
			if (!bounds.Valid || !RayIntersectsBounds(entityRayOrigin, entityRayDirection, bounds.Min, bounds.Max))
			{
				continue;
			}

			const auto& vertices = meshSource->GetVertices();
			const auto& indices = meshSource->GetIndices();
			const auto submeshBoundsIt = m_SubmeshBoundsCache.find(meshSource->Handle);
			const auto& submeshes = meshSource->GetSubmeshes();
			for (size_t submeshIndex = 0; submeshIndex < submeshes.size(); ++submeshIndex)
			{
				const Submesh& submesh = submeshes[submeshIndex];
				if (submeshBoundsIt != m_SubmeshBoundsCache.end() && submeshIndex < submeshBoundsIt->second.size())
				{
					const MeshBounds& submeshBounds = submeshBoundsIt->second[submeshIndex];
					if (!submeshBounds.Valid || !RayIntersectsBounds(
						entityRayOrigin, entityRayDirection, submeshBounds.Min, submeshBounds.Max))
					{
						continue;
					}
				}

				const glm::mat4 submeshWorldTransform = entityTransform * submesh.Transform;
				if (std::abs(glm::determinant(glm::mat3(submeshWorldTransform))) < 1.0e-8f)
				{
					continue;
				}

				const glm::mat4 inverseSubmeshTransform = glm::inverse(submeshWorldTransform);
				const glm::vec3 localRayOrigin = glm::vec3(inverseSubmeshTransform * glm::vec4(ray.Origin, 1.0f));
				const glm::vec3 localRayDirection = glm::mat3(inverseSubmeshTransform) * ray.Direction;
				const size_t firstTriangle = submesh.BaseIndex / 3;
				const size_t triangleEnd = std::min(firstTriangle + static_cast<size_t>(submesh.IndexCount / 3), indices.size());

				for (size_t triangleIndex = firstTriangle; triangleIndex < triangleEnd; ++triangleIndex)
				{
					const MeshSource::Index& triangle = indices[triangleIndex];
					const size_t vertexIndex0 = static_cast<size_t>(submesh.BaseVertex) + triangle.Index0;
					const size_t vertexIndex1 = static_cast<size_t>(submesh.BaseVertex) + triangle.Index1;
					const size_t vertexIndex2 = static_cast<size_t>(submesh.BaseVertex) + triangle.Index2;
					if (vertexIndex0 >= vertices.size() || vertexIndex1 >= vertices.size() || vertexIndex2 >= vertices.size())
					{
						continue;
					}

					float hitDistance = 0.0f;
					if (!RayIntersectsTriangle(localRayOrigin, localRayDirection,
						vertices[vertexIndex0].Position, vertices[vertexIndex1].Position, vertices[vertexIndex2].Position,
						hitDistance) || hitDistance >= closestHit.Distance)
					{
						continue;
					}

					closestHit.HitEntity = Entity(entityID, m_Scene.get());
					closestHit.Distance = hitDistance;
					closestHit.Position = ray.Origin + ray.Direction * hitDistance;
					closestHit.MaterialSlot = submesh.MaterialIndex;
					foundHit = true;
				}
			}
		}

		return foundHit;
	}

	AssetHandle EditorLayer::ResolveDroppedMesh(AssetHandle assetHandle)
	{
		const AssetMetadata& metadata = AssetManager::GetMetadata(assetHandle);
		if (!metadata.IsValid())
		{
			return AssetHandle(0);
		}
		if (metadata.Type == AssetType::Mesh)
		{
			return AssetManager::GetAsset<Mesh>(assetHandle) ? assetHandle : AssetHandle(0);
		}
		if (metadata.Type != AssetType::MeshSource)
		{
			return AssetHandle(0);
		}

		// Raw FBX/GLTF/OBJ assets are sources, while scene components reference
		// reusable .cmesh assets. Create that lightweight wrapper once on demand.
		const std::filesystem::path meshPath = metadata.FilePath.parent_path() / (metadata.FilePath.stem().string() + ".cmesh");
		AssetHandle meshHandle = AssetManager::GetAssetHandleFromFilePath(meshPath);
		if (AssetManager::IsAssetHandleValid(meshHandle))
		{
			return AssetManager::GetAsset<Mesh>(meshHandle) ? meshHandle : AssetHandle(0);
		}

		Ref<MeshSource> meshSource = AssetManager::GetAsset<MeshSource>(assetHandle);
		if (!meshSource)
		{
			return AssetHandle(0);
		}

		Ref<Mesh> mesh = AssetManager::CreateNewAsset<Mesh>(
			meshPath.filename().string(), meshPath.parent_path().string(), meshSource);
		if (!mesh)
		{
			return AssetHandle(0);
		}

		ContentBrowserPanel::Get().Refresh();
		return mesh->Handle;
	}

	glm::vec3 EditorLayer::ComputeDropPlacement(const ViewportRay& ray, const ViewportHit* surfaceHit) const
	{
		if (surfaceHit)
		{
			return surfaceHit->Position;
		}

		const float cameraTargetDistance = glm::distance(m_Camera.GetPosition(), m_Camera.GetTarget());
		const float placementDistance = glm::max(cameraTargetDistance, 5.0f);
		return ray.Origin + ray.Direction * placementDistance;
	}

	Entity EditorLayer::CreateMeshEntityFromDrop(AssetHandle meshHandle, const glm::vec3& placement, Entity parent)
	{
		Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshHandle);
		if (!m_Scene || !mesh)
		{
			return {};
		}

		const AssetMetadata& metadata = AssetManager::GetMetadata(meshHandle);
		const std::string entityName = metadata.IsValid() ? metadata.FilePath.stem().string() : "Mesh";
		Entity entity = m_Scene->CreateEntity(entityName);
		entity.GetComponent<TransformComponent>().SetTranslation(placement);
		entity.AddComponent<MeshComponent>(meshHandle);
		if (parent)
		{
			m_Scene->ParentEntity(entity, parent);
		}
		SelectEntity(entity);
		return entity;
	}

	Entity EditorLayer::CreateSplitMeshEntitiesFromDrop(AssetHandle meshHandle, const glm::vec3& placement, Entity parent)
	{
		Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshHandle);
		Ref<MeshSource> meshSource = mesh ? mesh->GetMeshSource() : nullptr;
		if (!m_Scene || !meshSource)
		{
			return {};
		}

		const AssetMetadata& metadata = AssetManager::GetMetadata(meshHandle);
		const std::string baseName = metadata.IsValid() ? metadata.FilePath.stem().string() : "Mesh";

		// Pure group node: no MeshComponent of its own, carries the drop
		// placement so every child (whose own local transform is the
		// submesh's baked node offset, set below) ends up exactly where the
		// whole mesh would have landed.
		Entity group = m_Scene->CreateEntity(baseName);
		group.GetComponent<TransformComponent>().SetTranslation(placement);
		if (parent)
		{
			m_Scene->ParentEntity(group, parent);
		}

		const auto& submeshes = meshSource->GetSubmeshes();
		for (uint32_t i = 0; i < submeshes.size(); i++)
		{
			const std::string childName = baseName + "_" + (submeshes[i].NodeName.empty()
				? std::to_string(i) : submeshes[i].NodeName);
			Entity child = m_Scene->CreateEntity(childName);
			// Bake the submesh's own node transform (its offset within the
			// imported model's node hierarchy) into the child's local
			// TransformComponent, rather than leaving it identity -- the
			// renderer skips re-applying it for a submesh-filtered instance
			// (RenderScene::RegisterMesh), so the entity's transform must be
			// the whole story or the gizmo desyncs from the rendered mesh.
			glm::vec3 translation, rotation, scale;
			math::DecomposeTransform(submeshes[i].Transform, translation, rotation, scale);
			auto& tc = child.GetComponent<TransformComponent>();
			tc.SetTranslation(translation);
			tc.SetRotation(glm::degrees(rotation));
			tc.SetScale(scale);
			auto& mc = child.AddComponent<MeshComponent>(meshHandle);
			mc.SubmeshIndex = (int32_t)i;
			m_Scene->ParentEntity(child, group);
		}

		SelectEntity(group);
		return group;
	}

	Entity EditorLayer::ImportUsdSceneFromDrop(const std::filesystem::path& usdFilePath, const glm::vec3& placement, Entity parent)
	{
		if (!m_Scene)
		{
			return {};
		}

		UsdSceneImportResult result = UsdSceneImporter::ImportScene(usdFilePath.string(), *m_Scene, parent);
		if (!result.Succeeded || !result.RootEntity)
		{
			NV_CORE_ERROR("Failed to import USD scene '{0}': {1}", usdFilePath.string(), result.FailureReason);
			if (result.RootEntity)
			{
				m_Scene->DestroyEntity(result.RootEntity);
			}
			return {};
		}

		// Offset on top of the stage's own up-axis/unit correction, rather
		// than overwriting it -- ComputeStageCorrectionTransform never
		// authors a translation today, but this stays correct even if it
		// someday did.
		auto& rootTransform = result.RootEntity.GetComponent<TransformComponent>();
		rootTransform.SetTranslation(rootTransform.GetTranslation() + placement);

		m_GeometryPoolMeasurementStatus.clear();
		ContentBrowserPanel::Get().Refresh();
		SelectEntity(result.RootEntity);
		BeginGeometryPoolReview();

		return result.RootEntity;
	}

	void EditorLayer::RenderSubmeshSplitPopup()
	{
		if (ImGui::BeginPopupModal("Split Into Submeshes?", NULL, ImGuiWindowFlags_AlwaysAutoResize))
		{
			if (!m_PendingSplitMeshHandle)
			{
				ImGui::CloseCurrentPopup();
				ImGui::EndPopup();
				return;
			}

			Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(m_PendingSplitMeshHandle);
			Ref<MeshSource> meshSource = mesh ? mesh->GetMeshSource() : nullptr;
			const size_t submeshCount = meshSource ? meshSource->GetSubmeshes().size() : 0;
			ImGui::Text("This mesh has %zu submeshes. Break it into separate entities?", submeshCount);

			const float columnWidth = ImGui::GetContentRegionAvailWidth() / 4;
			ImGui::Columns(4, 0, false);
			ImGui::SetColumnWidth(0, columnWidth);
			ImGui::SetColumnWidth(1, columnWidth);
			ImGui::SetColumnWidth(2, columnWidth);
			ImGui::SetColumnWidth(3, columnWidth);
			ImGui::NextColumn();

			if (ImGui::Button("Yes", ImVec2(columnWidth, 0)))
			{
				CreateSplitMeshEntitiesFromDrop(m_PendingSplitMeshHandle, m_PendingSplitPlacement, m_PendingSplitParent);
				m_PendingSplitMeshHandle = 0;
				m_PendingSplitParent = {};
				ImGui::CloseCurrentPopup();
			}

			ImGui::NextColumn();
			ImGui::SetItemDefaultFocus();
			if (ImGui::Button("No", ImVec2(columnWidth, 0)))
			{
				CreateMeshEntityFromDrop(m_PendingSplitMeshHandle, m_PendingSplitPlacement, m_PendingSplitParent);
				m_PendingSplitMeshHandle = 0;
				m_PendingSplitParent = {};
				ImGui::CloseCurrentPopup();
			}

			ImGui::NextColumn();
			ImGui::EndPopup();
		}
	}

	void EditorLayer::OnAssetDroppedOnEntity(AssetHandle assetHandle, Entity parent)
	{
		const AssetMetadata& metadata = AssetManager::GetMetadata(assetHandle);
		// Only meshes have a defined meaning here -- there's no viewport
		// surface hit to apply a Material to, and no scene-open action makes
		// sense for a hierarchy node.
		if (metadata.Type != AssetType::Mesh && metadata.Type != AssetType::MeshSource)
		{
			return;
		}

		const AssetHandle meshHandle = ResolveDroppedMesh(assetHandle);
		if (!meshHandle)
		{
			return;
		}

		Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshHandle);
		Ref<MeshSource> meshSource = mesh ? mesh->GetMeshSource() : nullptr;
		if (meshSource && meshSource->GetSubmeshes().size() > 1)
		{
			m_PendingSplitMeshHandle = meshHandle;
			m_PendingSplitPlacement = glm::vec3(0.0f);
			m_PendingSplitParent = parent;
			ImGui::OpenPopup("Split Into Submeshes?");
		}
		else
		{
			CreateMeshEntityFromDrop(meshHandle, glm::vec3(0.0f), parent);
		}
	}

	bool EditorLayer::ApplyMaterialFromDrop(AssetHandle materialHandle, const ViewportHit& hit)
	{
		Entity hitEntity = hit.HitEntity;
		if (!hitEntity || !hitEntity.HasComponent<MeshComponent>() ||
			!AssetManager::GetAsset<MaterialAsset>(materialHandle))
		{
			return false;
		}

		auto& meshComponent = hitEntity.GetComponent<MeshComponent>();
		if (!meshComponent.MaterialTable)
		{
			Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshComponent.MeshHandle);
			meshComponent.MaterialTable = mesh
				? CreateRef<MaterialTable>(mesh->GetMaterialTable())
				: CreateRef<MaterialTable>();
		}

		meshComponent.MaterialTable->SetMaterial(hit.MaterialSlot, materialHandle);
		const RenderObjectID renderObjectID{ hitEntity.GetComponent<IDComponent>().ID };
		if (m_SceneRenderer)
		{
			m_SceneRenderer->UpdateMeshMaterials(renderObjectID, meshComponent.MaterialTable);
		}
		SelectEntity(hitEntity);
		return true;
	}

	void EditorLayer::NewScene()
	{
		m_GeometryPoolMeasurementStatus.clear();
		m_Scene = CreateRef<Scene>("New Scene");
		m_PendingRendererType = m_Scene->GetRendererType();
		m_RendererRecreationRequested = true;
		SelectEntities({});
		m_EditorPanelManager->SetSceneContext(m_Scene);
	}

	void EditorLayer::OpenScene()
	{
		std::string filepath = FileDialogs::OpenFile("Cerberus Scene (*.cscene)\0*.cscene\0");
		if (!filepath.empty())
		{
			std::filesystem::path relativePath = FileSystem::GetRelativePathFromAbsolute(filepath);
			m_Scene = AssetManager::GetAsset<Scene>(relativePath);
			if (!m_Scene)
			{
				NV_CORE_ERROR("Failed to open scene: {0}", relativePath.string());
				return;
			}
			m_GeometryPoolMeasurementStatus.clear();
			m_Scene->SetName(relativePath.stem().string());
			m_PendingRendererType = m_Scene->GetRendererType();
			m_RendererRecreationRequested = true;
			SelectEntities({});
			m_EditorPanelManager->SetSceneContext(m_Scene);
			ApplyEditorCameraFromScene();
			BeginGeometryPoolReview();
		}
	}

	void EditorLayer::OpenScene(const Ref<Scene>& scene)
	{
		if (!scene)
		{
			return;
		}

		m_GeometryPoolMeasurementStatus.clear();
		m_Scene = scene;
		m_PendingRendererType = m_Scene->GetRendererType();
		m_RendererRecreationRequested = true;
		SelectEntities({});
		m_EditorPanelManager->SetSceneContext(m_Scene);
		ApplyEditorCameraFromScene();
		BeginGeometryPoolReview();
	}

	void EditorLayer::ApplyEditorCameraFromScene()
	{
		if (m_Scene && m_Scene->HasEditorCameraPose())
		{
			m_Camera.SetPose(m_Scene->GetEditorCameraPosition(),
				m_Scene->GetEditorCameraYaw(), m_Scene->GetEditorCameraPitch());
		}
	}

	void EditorLayer::StoreEditorCameraToScene()
	{
		if (m_Scene)
		{
			m_Scene->SetEditorCameraPose(m_Camera.GetPosition(), m_Camera.GetYaw(), m_Camera.GetPitch());
		}
	}

	void EditorLayer::SaveSceneAs()
	{
		std::string filepath = FileDialogs::SaveFile("Cerberus Scene (*.cscene)\0*.cscene\0");
		if (!filepath.empty())
		{
			StoreEditorCameraToScene();
			const std::filesystem::path relativePath = FileSystem::GetRelativePathFromAbsolute(filepath);

			// An existing scene file keeps its handle; serializing m_Scene under its own handle would
			// overwrite whichever scene was opened instead of the file the user chose.
			const bool saved = AssetManager::StoreAsset(m_Scene, relativePath.filename().string(), relativePath.parent_path().string());
			if (saved)
			{
				ContentBrowserPanel::Get().Refresh();
			}
			else
			{
				NV_CORE_ERROR("Save Scene As: '{0}' was not written", relativePath.string());
			}
		}
	}

	void EditorLayer::SaveScene()
	{
		if (!AssetManager::IsAssetHandleValid(m_Scene->Handle))
		{
			SaveSceneAs();
			return;
		}

		StoreEditorCameraToScene();
		AssetImporter::Serialize(m_Scene);
	}

	bool EditorLayer::OnWindowResize(WindowResizeEvent& event)
	{
		return false;
	}

	bool EditorLayer::OnKeyPress(KeyPressedEvent& event)
	{
		bool control = Input::IsKeyPressed(Key::LeftControl) || Input::IsKeyPressed(Key::RightControl);
		bool shift = Input::IsKeyPressed(Key::LeftShift) || Input::IsKeyPressed(Key::RightShift);

		switch (event.GetKeyCode())
		{
		// Scene keys
		case Key::N:
		{
			if (control)
			{
				NewScene();
			}
			break;
		}
		case Key::O:
		{
			if (control)
			{
				OpenScene();
			}
			break;
		}
		case Key::S:
		{
			if (control)
			{
				if (shift)
				{
					SaveSceneAs();
				}
				else
				{
					SaveScene();
				}
			}
			break;
		}
		case Key::D:
		{
			if (control)
			{
				DuplicateSelectedEntity();
			}
			break;
		}
		case Key::Delete:
			DeleteSelectedEntities();
			break;
		// Gizmos
		case Key::Q:
			m_GizmoType = -1;
			break;
		case Key::W:
			m_GizmoType = ImGuizmo::OPERATION::TRANSLATE;
			break;
		case Key::E:
			m_GizmoType = ImGuizmo::OPERATION::ROTATE;
			break;
		case Key::R:
			m_GizmoType = ImGuizmo::OPERATION::SCALE;
			break;
		}
		return false;
	}

	void EditorLayer::UI_RenderTittleBar()
	{
		if (ImGui::BeginMenuBar())
		{
			if (ImGui::BeginMenu("File"))
			{
				if (ImGui::MenuItem("Exits")) { Application::Get().Close(); }
				ImGui::Separator();
				if (ImGui::MenuItem("New Scene", "Ctrl+N")) { NewScene(); }
				ImGui::Separator();
				if (ImGui::MenuItem("Open Scene...", "Ctrl+O")) { OpenScene(); }
				ImGui::Separator();
				if (ImGui::MenuItem("Save Scene As...", "Ctrl+Shift+S")) { SaveSceneAs(); }
				ImGui::Separator();
				ImGui::EndMenu();
			}

			if (ImGui::BeginMenu("Window"))
			{
				if (ImGui::MenuItem("Fullscreen", "F11"))
				{
					m_IsViewportMaximized = true;
				}
				ImGui::Separator();

				auto& panels = m_EditorPanelManager->GetPanels();
				auto panelToggle = [&panels](const char* label, const char* panelID)
				{
					auto panelIt = panels.find(panelID);
					if (panelIt != panels.end())
					{
						ImGui::MenuItem(label, nullptr, &panelIt->second.IsOpen);
					}
				};

				panelToggle("Scene Properties", "ScenePropertiesPanel");
				panelToggle("Scene Hierarchy", "SceneHierarchyPanel");
				panelToggle("Content Browser", "ContentBrowserPanel");
				panelToggle("Benchmark", "BenchmarkPanel");
				panelToggle("USD Stage Inspector", "UsdInspectorPanel");

				ImGui::EndMenu();
			}

			if (ImGui::BeginMenu("Renderer"))
			{
				const SceneRendererType selectedRenderer = m_RendererRecreationRequested
					? m_PendingRendererType
					: m_ActiveRendererType;
				if (ImGui::MenuItem("Forward", nullptr, selectedRenderer == SceneRendererType::Forward))
				{
					RequestSceneRenderer(SceneRendererType::Forward);
				}
				if (ImGui::MenuItem("Hybrid (GPU-driven)", nullptr, selectedRenderer == SceneRendererType::Hybrid))
				{
					RequestSceneRenderer(SceneRendererType::Hybrid);
				}
				if (ImGui::MenuItem("Path Tracer", nullptr, selectedRenderer == SceneRendererType::PathTracer))
				{
					RequestSceneRenderer(SceneRendererType::PathTracer);
				}
				ImGui::EndMenu();
			}

			if (ImGui::BeginMenu("Camera"))
			{
				// The editor's own far-clip plane -- separate from any
				// scene/gameplay camera. Large scenes (e.g. a city block or an
				// outdoor level) can easily exceed the default far plane, which
				// then frustum-culls geometry that is still well within what the
				// user wants to see. Exposed here rather than hardcoded so it can
				// be raised per-scene without a rebuild.
				float nearClip = m_Camera.GetNearPlane();
				float farClip = m_Camera.GetFarPlane();
				ImGui::PushItemWidth(120.0f);
				if (ImGui::DragFloat("Near Clip", &nearClip, 0.05f, 0.001f, farClip - 0.01f, "%.3f"))
				{
					m_Camera.SetClipPlanes(nearClip, farClip);
				}
				if (ImGui::DragFloat("Far Clip", &farClip, 10.0f, nearClip + 0.01f, 1000000.0f, "%.1f"))
				{
					m_Camera.SetClipPlanes(nearClip, farClip);
				}
				ImGui::PopItemWidth();
				ImGui::EndMenu();
			}
			if (ImGui::BeginMenu("Settings"))
			{
				ImGui::MenuItem("Engine Settings", nullptr, &m_ShowEngineSettings);
				ImGui::EndMenu();
			}
			ImGui::EndMenuBar();
		}
	}
	void EditorLayer::UI_Viewport()
	{
		////////////////////////////////////////////////
		//// Viewport
		////////////////////////////////////////////////
		ImGuiWindowFlags viewportWindowFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
		if (m_IsViewportMaximized)
		{
			const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
			ImGui::SetNextWindowPos(mainViewport->Pos);
			ImGui::SetNextWindowSize(mainViewport->Size);
			ImGui::SetNextWindowViewport(mainViewport->ID);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

			viewportWindowFlags |= ImGuiWindowFlags_NoDocking |
				ImGuiWindowFlags_NoTitleBar |
				ImGuiWindowFlags_NoCollapse |
				ImGuiWindowFlags_NoResize |
				ImGuiWindowFlags_NoMove |
				ImGuiWindowFlags_NoSavedSettings |
				ImGuiWindowFlags_NoNavFocus;
		}

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
		ImGui::Begin(m_IsViewportMaximized ? "Viewport##Maximized" : "Viewport", nullptr, viewportWindowFlags);
		{
			m_ViewportPanelMouseOver = ImGui::IsWindowHovered();
			m_ViewportPanelFocused = ImGui::IsWindowFocused();

			Application::Get().BlockEvents(!(m_ViewportPanelMouseOver));

			ImVec2 viewportSize = ImGui::GetContentRegionAvail();
			const ImVec2 viewportPosition = ImGui::GetCursorScreenPos();
			// A benchmark run already forced its own fixed resolution
			// (BenchmarkPanel::StartRun) and owns it until the run ends; skip
			// the normal per-frame auto-size so it isn't immediately
			// overwritten. Nothing else needs to run to "restore" the panel
			// size afterward -- this same block just resumes once IsRunning()
			// is false again.
			if (!m_BenchmarkPanel || !m_BenchmarkPanel->IsRunning())
			{
				m_RendererViewportSize = {
					static_cast<uint32_t>(glm::max(viewportSize.x, 1.0f)),
					static_cast<uint32_t>(glm::max(viewportSize.y, 1.0f))
				};
				if (m_SceneRenderer)
				{
					m_SceneRenderer->SetViewportSize(m_RendererViewportSize.x, m_RendererViewportSize.y);
				}

				m_Camera.SetViewportSize(viewportSize.x, viewportSize.y);
			}

			// Render viewport image. While a benchmark run is active the
			// renderer is at its own forced resolution (see above), which
			// generally doesn't match this panel's own aspect ratio -- fit it
			// into the panel instead of stretching it to fill, which would
			// otherwise visibly distort the preview (the measurement itself
			// is unaffected either way; this is purely a display concern).
			ImVec2 imageSize = viewportSize;
			if (m_SceneRenderer && m_BenchmarkPanel && m_BenchmarkPanel->IsRunning())
			{
				const glm::uvec2 benchmarkResolution = m_BenchmarkPanel->GetResolution();
				const float benchmarkAspect = static_cast<float>(benchmarkResolution.x) / static_cast<float>(benchmarkResolution.y);
				const float panelAspect = viewportSize.x / glm::max(viewportSize.y, 1.0f);
				imageSize = (panelAspect > benchmarkAspect)
					? ImVec2(viewportSize.y * benchmarkAspect, viewportSize.y)
					: ImVec2(viewportSize.x, viewportSize.x / benchmarkAspect);
				ImGui::SetCursorPos(ImVec2(
					ImGui::GetCursorPos().x + (viewportSize.x - imageSize.x) * 0.5f,
					ImGui::GetCursorPos().y + (viewportSize.y - imageSize.y) * 0.5f));
			}
			if (m_SceneRenderer)
			{
				ui::Image(m_SceneRenderer->GetFinalPassImage(), imageSize, { 0, 1 }, { 1, 0 });
			}
			const bool viewportImageHovered = ImGui::IsItemHovered();
			const bool viewportSelectionRequested = viewportImageHovered &&
				ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::GetDragDropPayload() == nullptr;

			// The payload remains an AssetHandle. Resolve it by metadata here so the
			// Content Browser does not need to know anything about scene editing.
			if (ImGui::BeginDragDropTarget())
			{
				if (const ImGuiPayload* data = ImGui::AcceptDragDropPayload("asset_payload"))
				{
					const AssetHandle assetHandle = *static_cast<const AssetHandle*>(data->Data);
					const AssetMetadata& metadata = AssetManager::GetMetadata(assetHandle);

					if (metadata.IsValid() && metadata.Type == AssetType::Scene)
					{
						Ref<Scene> scene = AssetManager::GetAsset<Scene>(assetHandle);
						if (scene)
						{
							OpenScene(scene);
						}
					}
					else
					{
						ViewportRay ray;
						if (BuildViewportRay(viewportPosition, viewportSize, ray))
						{
							ViewportHit hit;
							const bool hasSurfaceHit = RaycastScene(ray, hit);
							// A dropped USD asset is either a single importable
							// mesh or a complete scene (hierarchy, instancing,
							// materials, lights, cameras) -- decide which before
							// routing, rather than always going through the
							// single-mesh pipeline and only finding out it
							// refuses the file.
							if (metadata.Type == AssetType::MeshSource && IsUsdStageExtension(metadata.FilePath) &&
								UsdGeometryImporterBackend::IsCompleteScene(FileSystem::ResolveAssetPath(metadata.FilePath)))
							{
								const glm::vec3 placement = ComputeDropPlacement(ray, hasSurfaceHit ? &hit : nullptr);
								ImportUsdSceneFromDrop(FileSystem::ResolveAssetPath(metadata.FilePath), placement);
							}
							else if (metadata.Type == AssetType::Mesh || metadata.Type == AssetType::MeshSource)
							{
								const AssetHandle meshHandle = ResolveDroppedMesh(assetHandle);
								if (meshHandle)
								{
									const glm::vec3 placement = ComputeDropPlacement(ray, hasSurfaceHit ? &hit : nullptr);
									Ref<Mesh> droppedMesh = AssetManager::GetAsset<Mesh>(meshHandle);
									Ref<MeshSource> droppedMeshSource = droppedMesh ? droppedMesh->GetMeshSource() : nullptr;
									if (droppedMeshSource && droppedMeshSource->GetSubmeshes().size() > 1)
									{
										m_PendingSplitMeshHandle = meshHandle;
										m_PendingSplitPlacement = placement;
										m_PendingSplitParent = {};
										ImGui::OpenPopup("Split Into Submeshes?");
									}
									else
									{
										CreateMeshEntityFromDrop(meshHandle, placement);
									}
								}
							}
							else if (metadata.Type == AssetType::Material && hasSurfaceHit)
							{
								ApplyMaterialFromDrop(assetHandle, hit);
							}
						}
					}
				}
				ImGui::EndDragDropTarget();
			}

			RenderSubmeshSplitPopup();

			// ImGuizmo
			if (!m_SelectedEntities.empty() && m_GizmoType != -1)
			{
				ImGuizmo::SetOrthographic(false);
				// ImGuizmo works in absolute ImGui screen coordinates. Match the
				// rendered image exactly; the docked window includes tab/title regions
				// that are not part of the SceneRenderer viewport.
				ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
				ImGuizmo::SetRect(viewportPosition.x, viewportPosition.y, viewportSize.x, viewportSize.y);

				// The gizmo is shown/edited in world space (it's drawn against
				// the camera's view/projection) using the last-selected entity
				// as the pivot -- the "active object" convention other editors
				// use for a multi-selection gizmo, avoiding a separate group
				// centroid to compute and maintain. For a single selection this
				// is just that one entity's world transform.
				Entity pivotEntity = m_SelectedEntities.back();
				// Anchor the widget to the mesh's own AABB center rather than
				// the entity's raw transform origin -- an imported mesh's
				// origin is frequently off to one side (or, for a split
				// submesh entity, wherever that submesh's node happened to
				// sit), which otherwise shows the gizmo floating away from
				// the geometry it's meant to manipulate. Offsetting only the
				// pivot's translation (leaving its rotation/scale basis alone)
				// and still applying deltaMatrix to each entity's own actual
				// world transform below means rotate/scale correctly pivot
				// around that AABB center without changing what gets stored.
				const glm::vec3 pivotLocalOffset = GetEntityGizmoPivotOffset(pivotEntity);
				glm::mat4 pivotWorldTransform = m_Scene->GetWorldSpaceTransform(pivotEntity)
					* glm::translate(glm::mat4(1.0f), pivotLocalOffset);

				// Snap value
				glm::vec3 snap = { 0.f, 0.f, 0.f };
				if (Input::IsKeyPressed(Key::LeftControl))
				{
					if (m_GizmoType == ImGuizmo::OPERATION::ROTATE)
					{
						snap = { 45.f, 45.f, 45.f };
					}
					else
					{
						snap = { 0.5f, 0.5f, 0.5f }; // 0.5m for translation and scale
					}
				}

				// deltaMatrix is this frame's incremental WORLD-space transform
				// applied to the pivot -- applying the same delta to every
				// selected entity's own world transform moves/rotates/scales
				// the whole selection together around the pivot.
				glm::mat4 deltaMatrix(1.0f);
				ImGuizmo::Manipulate(glm::value_ptr(m_Camera.GetViewMatrix()),
					glm::value_ptr(m_Camera.GetProjection()),
					(ImGuizmo::OPERATION)m_GizmoType,
					ImGuizmo::LOCAL /* Local space */,
					glm::value_ptr(pivotWorldTransform),
					glm::value_ptr(deltaMatrix),
					glm::value_ptr(snap));

				if (ImGuizmo::IsUsing())
				{
					for (Entity entity : m_SelectedEntities)
					{
						const glm::mat4 newWorldTransform = deltaMatrix * m_Scene->GetWorldSpaceTransform(entity);
						const UUID parentID = entity.GetComponent<RelationshipComponent>().Parent;
						const glm::mat4 parentWorldTransform = parentID
							? m_Scene->GetWorldSpaceTransform(m_Scene->GetEntityByUUID(parentID))
							: glm::mat4(1.0f);
						const glm::mat4 newLocalTransform = glm::inverse(parentWorldTransform) * newWorldTransform;

						auto& tc = entity.GetComponent<TransformComponent>();
						glm::vec3 translation, rotation, scale;
						math::DecomposeTransform(newLocalTransform, translation, rotation, scale);
						tc.SetTranslation(translation);
						tc.SetRotation(glm::degrees(rotation));
						tc.SetScale(scale);
					}
				}
			}

			// Picking stays entirely in the editor. It runs only on a click and does
			// not add an ID attachment, readback or pass to the renderer.
			if (viewportSelectionRequested && !ImGuizmo::IsOver() && !ImGuizmo::IsUsing())
			{
				ViewportRay ray;
				ViewportHit hit;
				if (BuildViewportRay(viewportPosition, viewportSize, ray) && RaycastScene(ray, hit))
				{
					SelectEntity(hit.HitEntity);
				}
				else
				{
					SelectEntities({});
				}
			}
			UI_PerformanceOverlay();
		}

		ImGui::End();
		ImGui::PopStyleVar();

		if (m_IsViewportMaximized)
		{
			ImGui::PopStyleVar(2);
		}
	}
	void EditorLayer::UI_PerformanceOverlay()
	{
		if (ImGui::IsWindowCollapsed())
		{
			return;
		}

		// Keep the expansion state when F11 switches the parent viewport ID.
		static bool gpuExpanded = false;
		static bool cpuExpanded = false;
		static bool rendererExpanded = false;
		static float rendererContentHeight = 0.0f;

		const ImDrawList* drawList = ImGui::GetWindowDrawList();
		const ImVec2 clipMin = drawList->GetClipRectMin();
		const ImVec2 clipMax = drawList->GetClipRectMax();
		constexpr float margin = 12.0f;
		constexpr float padding = 12.0f;
		constexpr float indentWidth = 12.0f;
		const float availableWidth = clipMax.x - clipMin.x - margin * 2.0f;
		const float availableHeight = clipMax.y - clipMin.y - margin * 2.0f;
		if (availableWidth <= 0.0f || availableHeight <= 0.0f)
		{
			return;
		}

		auto timestep = Application::Get().GetTimestep();
		const float frameIntervalMs = timestep.GetMilliSeconds();
		const float instantFPS = frameIntervalMs > 0.0f ? 1000.0f / frameIntervalMs : 0.0f;
		const float averageFPS = ImGui::GetIO().Framerate;
		char frameText[96];
		std::snprintf(frameText, sizeof(frameText), "FPS (instant): %.1f  |  %.3f ms", instantFPS, frameIntervalMs);
		char resolutionText[64];
		std::snprintf(resolutionText, sizeof(resolutionText), "Resolution: %u x %u",
			static_cast<unsigned>(m_RendererViewportSize.x), static_cast<unsigned>(m_RendererViewportSize.y));

		struct TimingRow
		{
			std::string Name;
			float Milliseconds;
			float Indent;
		};

		std::vector<TimingRow> gpuRows;
		std::vector<TimingRow> cpuRows;
		const bool profilingEnabled = Profiler::IsEnabled();
		const InstanceCullWorkload workload = m_SceneRenderer ? m_SceneRenderer->GetMainViewCullWorkload() : InstanceCullWorkload{};
		char cpuTotalText[64] = {};
		char gpuTotalText[64] = {};
		if (profilingEnabled)
		{
			std::snprintf(cpuTotalText, sizeof(cpuTotalText), "CPU total (scopes): %.3f ms", Profiler::GetCPUTotalMilliseconds());
			if (CommandBuffer* commandBuffer = Renderer::GetMainCommandBuffer())
			{
				std::snprintf(gpuTotalText, sizeof(gpuTotalText), "GPU total (scene): %.3f ms", commandBuffer->GetExecutionGPUTime(0));
			}
			else
			{
				std::snprintf(gpuTotalText, sizeof(gpuTotalText), "GPU total (scene): N/A");
			}
		}
		if (profilingEnabled && gpuExpanded && m_SceneRenderer)
		{
			for (const RGPassTiming& timing : m_SceneRenderer->GetLastFramePassTimings())
			{
				gpuRows.push_back({ std::string(timing.Name), timing.GPUTimeMs, 0.0f });
			}
		}
		if (profilingEnabled && cpuExpanded)
		{
			const auto appendCPUEntries = [&](const auto& self, std::span<const CPUProfileEntry> entries, float indent) -> void
			{
				for (const CPUProfileEntry& entry : entries)
				{
					cpuRows.push_back({ entry.Name, entry.Milliseconds, indent });
					self(self, entry.Children, indent + indentWidth);
				}
			};
			appendCPUEntries(appendCPUEntries, Profiler::GetCPUEntries(), 0.0f);
		}

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 4.0f));
		ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(12, 16, 22, 235));
		ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(100, 115, 135, 220));
		ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(245, 245, 245, 255));
		ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(40, 50, 64, 210));
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(60, 75, 92, 240));
		ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(75, 90, 110, 255));

		const ImGuiStyle& style = ImGui::GetStyle();
		const float lineHeight = ImGui::GetTextLineHeightWithSpacing();
		const float headerHeight = ImGui::GetFrameHeightWithSpacing();
		float contentWidth = 300.0f;
		constexpr float timingColumnWidth = 120.0f;

		const auto measureRows = [&](const std::vector<TimingRow>& rows)
			{
				for (const TimingRow& row : rows)
				{
					contentWidth = std::max(
						contentWidth,
						row.Indent +
						ImGui::CalcTextSize(row.Name.c_str()).x +
						style.ItemSpacing.x +
						timingColumnWidth);
				}
			};

		measureRows(gpuRows);
		measureRows(cpuRows);


		if (rendererExpanded)
		{
			contentWidth = std::max(contentWidth, 540.0f);
		}

		const auto sectionRowCount = [](bool expanded, const std::vector<TimingRow>& rows) -> size_t
		{
			return expanded ? std::max(size_t(1), rows.size()) : 0;
		};
		const size_t rowCount = profilingEnabled
			? sectionRowCount(gpuExpanded, gpuRows) + sectionRowCount(cpuExpanded, cpuRows) : 1;
		const float naturalHeight = padding * 2.0f + lineHeight * (3.0f + (profilingEnabled ? 2.0f : 0.0f) + static_cast<float>(rowCount))
			+ (profilingEnabled ? headerHeight * 2.0f : 0.0f)
			+ headerHeight + (rendererExpanded ? std::max(rendererContentHeight, lineHeight) : 0.0f)
			+ (profilingEnabled ? 2.0f * lineHeight : 0.0f);
		const float height = std::min(naturalHeight, availableHeight);
		const float width = std::min(contentWidth + padding * 2.0f + style.ScrollbarSize + 2.0f, availableWidth);

		// A child window remains part of the scene viewport's draw order but
		// provides native ImGui mouse handling and scrolling for long lists.
		const ImVec2 previousCursor = ImGui::GetCursorScreenPos();
		ImGui::SetCursorScreenPos(ImVec2(clipMax.x - margin - width, clipMin.y + margin));
		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNavFocus
			| ImGuiWindowFlags_NoScrollbar;
		if (ImGui::BeginChild("##PerformanceHUD", ImVec2(width, height), true, flags))
		{
			ImGui::TextColored(ImVec4(0.43f, 0.92f, 0.67f, 1.0f), "FPS (average): %.1f", averageFPS);
			ImGui::TextUnformatted(frameText);
			ImGui::TextUnformatted(resolutionText);
			if (profilingEnabled)
			{
				ImGui::TextUnformatted(cpuTotalText);
				ImGui::TextUnformatted(gpuTotalText);
				if (workload.HasReadback)
				{
					ImGui::Text("Frustum instances: %llu / %u", static_cast<unsigned long long>(workload.VisibleInstances), workload.RegisteredInstances);
					ImGui::Text("Frustum triangles*: %llu", static_cast<unsigned long long>(workload.VisibleTriangles));
					if (ImGui::IsItemHovered())
						ImGui::SetTooltip("Delayed instance-cull counts, before meshlet/HZB rejection. 32-bit GPU counters may wrap.");
				}
				else
				{
					ImGui::TextDisabled("Frustum instances: N/A");
					ImGui::TextDisabled("Frustum triangles: N/A");
				}
			}

			const auto drawRows = [&](const std::vector<TimingRow>& rows)
			{
				if (rows.empty())
				{
					ImGui::TextDisabled("No timing data");
					return;
				}
				for (const TimingRow& row : rows)
				{
					char timeText[48];
					std::snprintf(timeText, sizeof(timeText), "%.3f ms", row.Milliseconds);
					const float rowStart = ImGui::GetCursorPosX();
					const float timeX = rowStart + ImGui::GetContentRegionAvail().x
						- ImGui::CalcTextSize(timeText).x;
					ImGui::SetCursorPosX(rowStart + row.Indent);
					ImGui::TextUnformatted(row.Name.c_str());
					ImGui::SameLine();
					ImGui::SetCursorPosX(timeX);
					ImGui::TextUnformatted(timeText);
				}
			};

			if (profilingEnabled)
			{
				const bool wasGPUExpanded = gpuExpanded;
				ImGui::SetNextItemOpen(gpuExpanded, ImGuiCond_Always);
				gpuExpanded = ImGui::CollapsingHeader("GPU Pass Times");
				if (gpuExpanded && wasGPUExpanded)
				{
					drawRows(gpuRows);
				}

				const bool wasCPUExpanded = cpuExpanded;
				ImGui::SetNextItemOpen(cpuExpanded, ImGuiCond_Always);
				cpuExpanded = ImGui::CollapsingHeader("CPU Timings");
				if (cpuExpanded && wasCPUExpanded)
				{
					drawRows(cpuRows);
				}
			}
			else
			{
				ImGui::TextDisabled("Profiling disabled");
			}
			ImGui::SetNextItemOpen(rendererExpanded, ImGuiCond_Always);
			rendererExpanded = ImGui::CollapsingHeader("Renderer Settings");
			if (rendererExpanded)
			{
				const float settingsStartY = ImGui::GetCursorPosY();
				if (m_SceneRenderer)
				{
					ImGui::PushID("HUDRendererSettings");
					ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
					m_SceneRenderer->UI_RendererSettings(true);
					ImGui::PopItemWidth();
					ImGui::PopID();
				}
				else
				{
					ImGui::TextDisabled("No active renderer");
				}
				rendererContentHeight = ImGui::GetCursorPosY() - settingsStartY;
			}
		}
		ImGui::EndChild();
		ImGui::SetCursorScreenPos(previousCursor);
		ImGui::PopStyleColor(6);
		ImGui::PopStyleVar(4);
	}

	void EditorLayer::UI_DockSpace()
	{
		static bool opt_fullscreen_persistant = true;
		static ImGuiDockNodeFlags opt_flags = ImGuiDockNodeFlags_None;
		bool opt_fullscreen = opt_fullscreen_persistant;
		static bool doockSpaceOpen = true;

		ImGuiIO& io = ImGui::GetIO();
		ImGuiStyle& style = ImGui::GetStyle();


		io.ConfigWindowsResizeFromEdges = io.BackendFlags & ImGuiBackendFlags_HasMouseCursors;

		// We are using the ImGuiWindowFlags_NoDocking flag to make the parent window not dockable into,
		// because it would be confusing to have two docking targets within each others.
		ImGuiWindowFlags window_flags = ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking;
		if (opt_fullscreen)
		{
			ImGuiViewport* viewport = ImGui::GetMainViewport();
			ImGui::SetNextWindowPos(viewport->Pos);
			ImGui::SetNextWindowSize(viewport->Size);
			ImGui::SetNextWindowViewport(viewport->ID);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
			window_flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;
			window_flags |= ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
		}

		// When using ImGuiDockNodeFlags_PassthruDockspace, DockSpace() will render our background and handle the pass-thru hole, so we ask Begin() to not render a background.
		//if (opt_flags & ImGuiDockNodeFlags_PassthruDockspace)
		//	window_flags |= ImGuiWindowFlags_NoBackground;
		auto* window = static_cast<GLFWwindow*>(Application::Get().GetWindow()->GetNativeWindow());
		bool isMaximized = (bool)glfwGetWindowAttrib(window, GLFW_MAXIMIZED);

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, isMaximized ? ImVec2(6.0f, 6.0f) : ImVec2(1.0f, 1.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 3.0f);
		ImGui::PushStyleColor(ImGuiCol_MenuBarBg, ImVec4{ 0.0f, 0.0f, 0.0f, 0.0f });
		ImGui::Begin("DockSpace Demo", &doockSpaceOpen, window_flags);
		ImGui::PopStyleColor(); // MenuBarBg
		ImGui::PopStyleVar(2);

		if (opt_fullscreen)
		{
			ImGui::PopStyleVar(2);
		}

		UI_RenderTittleBar();

		//ImGui::SetCursorPosY(titlebarHeight + ImGui::GetCurrentWindow()->WindowPadding.y);

		// Dockspace
		float minWinSizeX = style.WindowMinSize.x;
		style.WindowMinSize.x = 370.0f;
		if (io.ConfigFlags & ImGuiConfigFlags_DockingEnable)
		{
			ImGuiID dockspace_id = ImGui::GetID("MyDockspace");
			ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), opt_flags);
		}

		style.WindowMinSize.x = minWinSizeX;
		ImGui::End();
	}
}
