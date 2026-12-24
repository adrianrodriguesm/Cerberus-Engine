#include "pch.h"
#include "SceneRoundTripTest.h"

#include "Asset/AssetImporter.h"
#include "Asset/AssetManager.h"
#include "Asset/Assets/InstanceBatchAsset.h"
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/Assets/MeshAsset.h"
#include "Asset/USD/UsdSceneImporter.h"
#include "Scene/Entity.h"
#include "Scene/Scene.h"
#include "Utils/FileSystem.h"

#include <fstream>
#include <set>
#include <sstream>

namespace cerberus
{
	namespace
	{
		constexpr const char* ScenesDirectory = "Resources/Scenes";

		uint64_t HashBytes(uint64_t seed, const void* data, size_t size)
		{
			const auto* bytes = static_cast<const uint8_t*>(data);
			uint64_t hash = seed;
			for (size_t index = 0; index < size; ++index)
			{
				hash = (hash ^ bytes[index]) * 1099511628211ull;
			}
			return hash;
		}

		template<typename T>
		uint64_t HashValue(uint64_t seed, const T& value)
		{
			return HashBytes(seed, &value, sizeof(T));
		}

		constexpr uint64_t HashSeed = 14695981039346656037ull;

		void HashMaterial(SceneRoundTripTest::Fingerprint& fingerprint, uint64_t& hashAccumulator, Ref<MaterialAsset> material)
		{
			uint64_t hash = HashValue(HashSeed, static_cast<uint64_t>(material->Handle));
			hash = HashValue(hash, material->GetAlbedoColor());
			hash = HashValue(hash, material->GetRoughness());
			hash = HashValue(hash, material->GetMetalness());
			hash = HashValue(hash, static_cast<uint64_t>(material->GetAlbedoMapHandle()));
			hash = HashValue(hash, static_cast<uint64_t>(material->GetNormalMapHandle()));
			hash = HashValue(hash, static_cast<uint64_t>(material->GetMetalnessMapHandle()));
			hash = HashValue(hash, static_cast<uint64_t>(material->GetRoughnessMapHandle()));
			hash = HashValue(hash, static_cast<uint64_t>(material->GetEmissiveMapHandle()));
			hashAccumulator += hash;
			(void)fingerprint;
		}
	}

	SceneRoundTripTest::Fingerprint SceneRoundTripTest::Capture(Scene& scene)
	{
		Fingerprint fingerprint;
		std::set<uint64_t> meshHandles;
		std::set<uint64_t> meshSourceHandles;
		std::set<uint64_t> materialHandles;

		auto captureMesh = [&](AssetHandle meshHandle) -> bool
		{
			Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(meshHandle);
			Ref<MeshSource> meshSource = mesh ? mesh->GetMeshSource() : nullptr;
			if (!mesh || !meshSource || meshSource->GetIndices().empty())
			{
				++fingerprint.UnresolvedReferences;
				return false;
			}

			if (!meshHandles.insert(static_cast<uint64_t>(meshHandle)).second)
			{
				return true;
			}

			meshSourceHandles.insert(static_cast<uint64_t>(meshSource->Handle));
			fingerprint.Vertices += meshSource->GetVertices().size();
			fingerprint.Triangles += meshSource->GetIndices().size();
			fingerprint.Submeshes += meshSource->GetSubmeshes().size();
			fingerprint.Meshlets += meshSource->GetClusterIndexRanges().size();

			uint64_t geometryHash = HashValue(HashSeed, static_cast<uint64_t>(meshHandle));
			geometryHash = HashValue(geometryHash, static_cast<uint64_t>(meshSource->Handle));
			geometryHash = HashValue(geometryHash, meshSource->GetVertices().size());
			geometryHash = HashValue(geometryHash, meshSource->GetIndices().size());
			geometryHash = HashValue(geometryHash, meshSource->GetSubmeshes().size());
			geometryHash = HashValue(geometryHash, meshSource->GetClusterIndexRanges().size());
			geometryHash = HashValue(geometryHash, meshSource->GetMeshletLocalTriangles().size());
			fingerprint.GeometryHash += geometryHash;

			for (const Ref<MaterialAsset>& material : meshSource->GetMaterialsAsset())
			{
				if (material && materialHandles.insert(static_cast<uint64_t>(material->Handle)).second)
				{
					HashMaterial(fingerprint, fingerprint.MaterialHash, material);
				}
			}
			return true;
		};

		scene.m_Registry.view<MeshComponent>().each([&](MeshComponent& component)
		{
			++fingerprint.MeshComponents;
			fingerprint.HandleHash += HashValue(HashSeed, static_cast<uint64_t>(component.MeshHandle));
			captureMesh(component.MeshHandle);
		});

		scene.m_Registry.view<InstancedMeshComponent>().each([&](InstancedMeshComponent& component)
		{
			++fingerprint.InstancedComponents;
			Ref<InstanceBatchAsset> batch = AssetManager::GetAsset<InstanceBatchAsset>(component.InstanceBatchHandle);
			if (!batch)
			{
				++fingerprint.UnresolvedReferences;
				return;
			}

			const auto& transforms = batch->GetTransforms();
			fingerprint.TotalInstances += transforms.size();
			uint64_t handleHash = HashValue(HashSeed, static_cast<uint64_t>(component.InstanceBatchHandle));
			handleHash = HashValue(handleHash, static_cast<uint64_t>(batch->GetMeshHandle()));
			fingerprint.HandleHash += handleHash;

			uint64_t instanceHash = HashValue(HashSeed, static_cast<uint64_t>(component.InstanceBatchHandle));
			for (const InstanceTransform& transform : transforms)
			{
				instanceHash = HashValue(instanceHash, transform);
			}
			fingerprint.InstanceHash += instanceHash;
			captureMesh(batch->GetMeshHandle());
		});

		fingerprint.UniqueMeshes = static_cast<uint32_t>(meshHandles.size());
		fingerprint.UniqueMeshSources = static_cast<uint32_t>(meshSourceHandles.size());
		fingerprint.UniqueMaterials = static_cast<uint32_t>(materialHandles.size());
		return fingerprint;
	}

	std::string SceneRoundTripTest::FingerprintPath(const std::string& sceneName)
	{
		return (FileSystem::GetProjectRoot() / "Logs" / ("roundtrip-" + sceneName + ".fingerprint")).string();
	}

	bool SceneRoundTripTest::WriteFingerprint(const std::string& path, const Fingerprint& f)
	{
		std::ofstream out(path, std::ios::trunc);
		if (!out)
		{
			return false;
		}
		out << "MeshComponents=" << f.MeshComponents << "\n"
			<< "InstancedComponents=" << f.InstancedComponents << "\n"
			<< "TotalInstances=" << f.TotalInstances << "\n"
			<< "UniqueMeshes=" << f.UniqueMeshes << "\n"
			<< "UniqueMeshSources=" << f.UniqueMeshSources << "\n"
			<< "UniqueMaterials=" << f.UniqueMaterials << "\n"
			<< "Vertices=" << f.Vertices << "\n"
			<< "Triangles=" << f.Triangles << "\n"
			<< "Submeshes=" << f.Submeshes << "\n"
			<< "Meshlets=" << f.Meshlets << "\n"
			<< "HandleHash=" << f.HandleHash << "\n"
			<< "GeometryHash=" << f.GeometryHash << "\n"
			<< "MaterialHash=" << f.MaterialHash << "\n"
			<< "InstanceHash=" << f.InstanceHash << "\n";
		out.flush();
		return out.good();
	}

	bool SceneRoundTripTest::ReadFingerprint(const std::string& path, Fingerprint& f)
	{
		std::ifstream in(path);
		if (!in)
		{
			return false;
		}

		std::string line;
		uint32_t fieldsRead = 0;
		while (std::getline(in, line))
		{
			const size_t separator = line.find('=');
			if (separator == std::string::npos)
			{
				continue;
			}

			const std::string key = line.substr(0, separator);
			const uint64_t value = std::stoull(line.substr(separator + 1));
			++fieldsRead;
			if (key == "MeshComponents") { f.MeshComponents = static_cast<uint32_t>(value); }
			else if (key == "InstancedComponents") { f.InstancedComponents = static_cast<uint32_t>(value); }
			else if (key == "TotalInstances") { f.TotalInstances = value; }
			else if (key == "UniqueMeshes") { f.UniqueMeshes = static_cast<uint32_t>(value); }
			else if (key == "UniqueMeshSources") { f.UniqueMeshSources = static_cast<uint32_t>(value); }
			else if (key == "UniqueMaterials") { f.UniqueMaterials = static_cast<uint32_t>(value); }
			else if (key == "Vertices") { f.Vertices = value; }
			else if (key == "Triangles") { f.Triangles = value; }
			else if (key == "Submeshes") { f.Submeshes = value; }
			else if (key == "Meshlets") { f.Meshlets = value; }
			else if (key == "HandleHash") { f.HandleHash = value; }
			else if (key == "GeometryHash") { f.GeometryHash = value; }
			else if (key == "MaterialHash") { f.MaterialHash = value; }
			else if (key == "InstanceHash") { f.InstanceHash = value; }
			else { --fieldsRead; }
		}
		return fieldsRead == 14;
	}

	bool SceneRoundTripTest::Compare(const char* label, const Fingerprint& expected, const Fingerprint& actual)
	{
		bool equal = true;
		auto check = [&](const char* field, uint64_t expectedValue, uint64_t actualValue)
		{
			if (expectedValue != actualValue)
			{
				NV_CORE_ERROR("[RoundTrip] {0}: {1} differs (expected {2}, got {3})", label, field, expectedValue, actualValue);
				equal = false;
			}
		};
		check("MeshComponents", expected.MeshComponents, actual.MeshComponents);
		check("InstancedComponents", expected.InstancedComponents, actual.InstancedComponents);
		check("TotalInstances", expected.TotalInstances, actual.TotalInstances);
		check("UniqueMeshes", expected.UniqueMeshes, actual.UniqueMeshes);
		check("UniqueMeshSources", expected.UniqueMeshSources, actual.UniqueMeshSources);
		check("UniqueMaterials", expected.UniqueMaterials, actual.UniqueMaterials);
		check("Vertices", expected.Vertices, actual.Vertices);
		check("Triangles", expected.Triangles, actual.Triangles);
		check("Submeshes", expected.Submeshes, actual.Submeshes);
		check("Meshlets", expected.Meshlets, actual.Meshlets);
		check("HandleHash", expected.HandleHash, actual.HandleHash);
		check("GeometryHash", expected.GeometryHash, actual.GeometryHash);
		check("MaterialHash", expected.MaterialHash, actual.MaterialHash);
		check("InstanceHash", expected.InstanceHash, actual.InstanceHash);
		check("UnresolvedReferences", 0, actual.UnresolvedReferences);
		return equal;
	}

	int SceneRoundTripTest::RunSavePhase(const std::string& usdStagePath, const std::string& sceneName)
	{
		const uint32_t failuresBefore = AssetImporter::GetSerializeFailureCount();

		Ref<Scene> scene = CreateRef<Scene>(sceneName);
		const UsdSceneImportResult firstImport = UsdSceneImporter::ImportScene(usdStagePath, *scene, Entity());
		if (!firstImport.Succeeded)
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: import failed: {0}", firstImport.FailureReason);
			return EXIT_FAILURE;
		}

		const AssetManager::RegistryDigest registryAfterFirstImport = AssetManager::ComputeRegistryDigest();
		const Fingerprint firstFingerprint = Capture(*scene);

		// A second import must reuse every asset and handle the first one created.
		Ref<Scene> reimportedScene = CreateRef<Scene>(sceneName);
		const UsdSceneImportResult secondImport = UsdSceneImporter::ImportScene(usdStagePath, *reimportedScene, Entity());
		if (!secondImport.Succeeded)
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: re-import failed: {0}", secondImport.FailureReason);
			return EXIT_FAILURE;
		}

		bool passed = true;
		if (!(AssetManager::ComputeRegistryDigest() == registryAfterFirstImport))
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: re-import changed the asset registry (new, removed or re-pathed handles)");
			passed = false;
		}

		const Fingerprint secondFingerprint = Capture(*reimportedScene);
		// Component handles are shared; the scenes must be equivalent in content and references.
		passed &= Compare("re-import", firstFingerprint, secondFingerprint);

		const std::string sceneFile = sceneName + ".cscene";
		if (!AssetManager::StoreAsset(scene, sceneFile, ScenesDirectory))
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: scene '{0}' was not written to disk", sceneFile);
			passed = false;
		}

		if (AssetImporter::GetSerializeFailureCount() != failuresBefore)
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: {0} asset file(s) were not written", AssetImporter::GetSerializeFailureCount() - failuresBefore);
			passed = false;
		}

		if (firstFingerprint.UnresolvedReferences != 0)
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: {0} reference(s) did not resolve right after import", firstFingerprint.UnresolvedReferences);
			passed = false;
		}

		if (!WriteFingerprint(FingerprintPath(sceneName), firstFingerprint))
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: cannot write fingerprint '{0}'", FingerprintPath(sceneName));
			passed = false;
		}

		NV_CORE_INFO("[RoundTrip] save phase {0}: {1} mesh components, {2} instanced components ({3} instances), {4} meshes, {5} materials",
			passed ? "PASSED" : "FAILED", firstFingerprint.MeshComponents, firstFingerprint.InstancedComponents,
			firstFingerprint.TotalInstances, firstFingerprint.UniqueMeshes, firstFingerprint.UniqueMaterials);
		return passed ? EXIT_SUCCESS : EXIT_FAILURE;
	}

	int SceneRoundTripTest::RunVerifyPhase(const std::string& sceneName)
	{
		Fingerprint expected;
		if (!ReadFingerprint(FingerprintPath(sceneName), expected))
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: fingerprint '{0}' is missing or incomplete; run the save phase first", FingerprintPath(sceneName));
			return EXIT_FAILURE;
		}

		const std::string scenePath = std::string(ScenesDirectory) + "/" + sceneName + ".cscene";
		Ref<Scene> scene = AssetManager::GetAsset<Scene>(scenePath);
		if (!scene)
		{
			NV_CORE_ERROR("[RoundTrip] FAIL: scene '{0}' could not be loaded", scenePath);
			return EXIT_FAILURE;
		}

		const Fingerprint actual = Capture(*scene);
		const bool passed = Compare("restart", expected, actual);
		NV_CORE_INFO("[RoundTrip] verify phase {0}: {1} mesh components, {2} instanced components ({3} instances), {4} meshes, {5} materials",
			passed ? "PASSED" : "FAILED", actual.MeshComponents, actual.InstancedComponents, actual.TotalInstances,
			actual.UniqueMeshes, actual.UniqueMaterials);
		return passed ? EXIT_SUCCESS : EXIT_FAILURE;
	}
}
