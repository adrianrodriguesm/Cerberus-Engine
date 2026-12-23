#include "pch.h"
#include "EditorLayer.h"
#include "EntryPoint.h"
#include "Asset/USD/UsdStageInspector.h"
#include "Asset/Geometry/GeometryImporterBackend.h"
#include "Asset/Geometry/ImportedMeshGeometry.h"
#include "Asset/Geometry/NativeMeshFile.h"

#include <iostream>

namespace cerberus
{
	class EditorApplication : public Application
	{
	public:
		EditorApplication(const ApplicationSpecification& specification,
			std::string benchmarkScenePath, std::string benchmarkOutputCSVPath, std::string openScenePath, std::string assetTestPath, std::string usdSceneTestPath,
			std::vector<std::string> sceneRoundTripArguments)
			: Application(specification)
		{
			//GetWindow()->Maximize();
			PushLayer(new EditorLayer(std::move(benchmarkScenePath), std::move(benchmarkOutputCSVPath), std::move(openScenePath), std::move(assetTestPath), std::move(usdSceneTestPath), std::move(sceneRoundTripArguments)));
		}
		~EditorApplication() {}

	};

	// --usd-inspect <path>: T16 Step 1b headless validation path, mirroring
	// --benchmark's own CLI-driven pattern below. Runs UsdStageInspector
	// against the given stage and exits before any window/GLFW/Vulkan
	// context is created -- this flag is a temporary dev tool (same status
	// as the ImGui panel at Panels/UsdInspectorPanel.h), not a shipped
	// Editor feature.
	static void RunUsdInspectCommandLineAndExit(const std::string& usdFilePath)
	{
		const UsdInspectionReport report = UsdStageInspector::Inspect(usdFilePath);
		std::cout << report.ToReportString() << std::endl;
		std::exit(report.Succeeded ? EXIT_SUCCESS : EXIT_FAILURE);
	}

	// --usd-test-import <path>: T16 Step 2 / T17 headless validation path,
	// same status and reasoning as --usd-inspect above. Exercises exactly
	// GeometryImporterBackend::Import() (backend selection + the real USD
	// geometry parse) with no AssetManager/MaterialAsset/GPU involvement --
	// a backend-level check, not a full asset-import check -- so it needs
	// no window/engine context either.
	static void RunUsdTestImportCommandLineAndExit(const std::string& usdFilePath)
	{
		// Backend code logs through NV_CORE_*, which needs Log::Init(); normally
		// that runs inside Application's constructor, but this handler
		// intentionally runs before any Application exists (same as
		// --usd-inspect above), so it is initialized explicitly here instead.
		Log::Init();

		const std::filesystem::path filepath = usdFilePath;
		const Scope<GeometryImporterBackend> backend = CreateGeometryImporterBackend(filepath);
		if (!backend)
		{
			std::cout << "No geometry importer backend for file: " << filepath.string() << std::endl;
			std::exit(EXIT_FAILURE);
		}

		ImportedMeshGeometry geometry;
		const bool succeeded = backend->Import(filepath, true, geometry);
		std::cout << "Import " << (succeeded ? "SUCCEEDED" : "FAILED") << ": " << filepath.string() << std::endl;
		std::cout << "  Submeshes: " << geometry.Submeshes.size() << std::endl;
		std::cout << "  Vertices: " << geometry.Vertices.size() << std::endl;
		std::cout << "  Triangles: " << geometry.Indices.size() << std::endl;
		std::cout << "  Material slots: " << geometry.Materials.size() << std::endl;
		for (size_t i = 0; i < geometry.Submeshes.size(); ++i)
		{
			const Submesh& submesh = geometry.Submeshes[i];
			std::cout << "  Submesh " << i << ": '" << submesh.MeshName << "' vertices=" << submesh.VertexCount
				<< " indices=" << submesh.IndexCount << " materialIndex=" << submesh.MaterialIndex << std::endl;
		}
		for (size_t i = 0; i < geometry.Materials.size(); ++i)
		{
			const ImportedMaterialSource& material = geometry.Materials[i];
			std::cout << "  Material " << i << ": '" << material.Name << "' albedoTexture="
				<< (material.AlbedoTexture.Kind == TextureImportReferenceKind::None ? "none" : material.AlbedoTexture.Path.string())
				<< std::endl;
		}
		std::exit(succeeded ? EXIT_SUCCESS : EXIT_FAILURE);
	}

	// Run the production cache path on disposable fixtures without opening the project or initializing Vulkan.
	static bool RunNativeMeshTest(const std::filesystem::path& path, const std::filesystem::path& source)
	{
		Log::Init();
		if (!NativeMeshFile::IsNativeMeshPath(path))
		{
			return false;
		}

		ProcessedMeshGeometry geometry;
		std::string error;
		bool success = false;
		if (source.empty())
		{
			success = NativeMeshFile::Read(path, geometry, error);
		}
		else
		{
			const auto backend = CreateGeometryImporterBackend(source);
			ImportedMeshGeometry imported;
			if (!backend || !backend->Import(source, true, imported))
			{
				return false;
			}
			std::vector<Ref<MaterialAsset>> slots(imported.Materials.size());
			success = NativeMeshFile::Import(path, std::move(imported), std::move(slots), geometry, error);
		}
		if (!success)
		{
			std::cerr << "[NativeMesh] FAILED " << error << std::endl;
			return false;
		}
		return !geometry.IsEmpty() && !geometry.MeshletBounds.empty() &&
			geometry.ClusterHierarchies.size() == geometry.Submeshes.size();
	}

	Application* CreateApplication(int argc, char** argv)
	{
		if ((argc == 3 || argc == 4) && std::string(argv[1]) == "--native-mesh-test")
		{
			std::exit(RunNativeMeshTest(argv[2], argc == 4 ? argv[3] : "") ? EXIT_SUCCESS : EXIT_FAILURE);
		}
		for (int i = 1; i + 1 < argc; ++i)
		{
			if (std::string(argv[i]) == "--usd-inspect")
			{
				RunUsdInspectCommandLineAndExit(argv[i + 1]);
			}
			if (std::string(argv[i]) == "--usd-test-import")
			{
				RunUsdTestImportCommandLineAndExit(argv[i + 1]);
			}
		}

		ApplicationSpecification specification;
		specification.Fullscreen = false;
		specification.LogName = "Cerberus-Editor";
		specification.EngineRoot = "Cerberus";
		specification.ProjectRoot = "Cerberus-Editor";

		// --benchmark <scene> <out.csv>: runs every saved camera for that
		// scene headlessly (no manual Run-benchmark click) and exits once the
		// CSV is written -- see EditorLayer's constructor and OnAttach/OnUpdate.
		std::string benchmarkScenePath, benchmarkOutputCSVPath;
		for (int i = 1; i + 2 < argc; ++i)
		{
			if (std::string(argv[i]) == "--benchmark")
			{
				benchmarkScenePath = argv[i + 1];
				benchmarkOutputCSVPath = argv[i + 2];
				break;
			}
		}

		// --scene <scene>: opens that scene interactively instead of the
		// hardcoded "First Scene.cscene" default. No benchmark run, no
		// auto-close -- just lets a scene other than First Scene be opened
		// from the command line (e.g. for manual screenshotting).
		std::string openScenePath;
		if (benchmarkScenePath.empty())
		{
			for (int i = 1; i + 1 < argc; ++i)
			{
				if (std::string(argv[i]) == "--scene")
				{
					openScenePath = argv[i + 1];
					break;
				}
			}
		}

		// --asset-test <path>: T16/T17 headless validation path, see
		// EditorLayer::OnAttach(). Resolves one asset through the real
		// AssetManager/MeshSourceSerializer path and closes.
		std::string assetTestPath;
		for (int i = 1; i + 1 < argc; ++i)
		{
			if (std::string(argv[i]) == "--asset-test")
			{
				assetTestPath = argv[i + 1];
				break;
			}
		}

		// --usd-scene-test <path>: T16 Step 2 headless validation path, see
		// EditorLayer::OnAttach(). Needs the same real Scene/AssetManager
		// context as --asset-test, so it is handled there too, not here.
		std::string usdSceneTestPath;
		for (int i = 1; i + 1 < argc; ++i)
		{
			if (std::string(argv[i]) == "--usd-scene-test")
			{
				usdSceneTestPath = argv[i + 1];
				break;
			}
		}

		// --scene-roundtrip save <usd stage> <scene name>  /  --scene-roundtrip verify <scene name>:
		// scene persistence regression test, two processes (see SceneRoundTripTest). Handled in
		// EditorLayer::OnAttach because it needs the real AssetManager and Scene context.
		std::vector<std::string> sceneRoundTripArguments;
		for (int i = 1; i + 2 < argc; ++i)
		{
			if (std::string(argv[i]) == "--scene-roundtrip")
			{
				const std::string phase = argv[i + 1];
				sceneRoundTripArguments.push_back(phase);
				const int argumentCount = phase == "save" ? 2 : 1;
				for (int offset = 0; offset < argumentCount && i + 2 + offset < argc; ++offset)
				{
					sceneRoundTripArguments.push_back(argv[i + 2 + offset]);
				}
				break;
			}
		}

		return new EditorApplication(specification,
			std::move(benchmarkScenePath), std::move(benchmarkOutputCSVPath), std::move(openScenePath), std::move(assetTestPath), std::move(usdSceneTestPath),
			std::move(sceneRoundTripArguments));
	}
}

