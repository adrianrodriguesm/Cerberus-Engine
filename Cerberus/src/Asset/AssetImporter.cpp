#include "pch.h"
#include "AssetImporter.h"
#include "Asset/AssetManager.h"
#include "Core/CrashReporter.h"
#include "Utils/SerializationUtils.h"
namespace cerberus
{
	std::unordered_map<AssetType, Scope<AssetSerializer>> AssetImporter::s_Serializers;

	void AssetImporter::Init()
	{
		s_Serializers[AssetType::Mesh] = CreateScope<MeshSerializer>();
		s_Serializers[AssetType::MeshSource] = CreateScope<MeshSourceSerializer>();
		s_Serializers[AssetType::EnvMap] = CreateScope<EnvironmentMapSerializer>();
		s_Serializers[AssetType::Material] = CreateScope<MaterialSerializer>();
		s_Serializers[AssetType::Texture] = CreateScope<TextureSerializer>();
		s_Serializers[AssetType::Scene] = CreateScope<SceneSerializer>();
		s_Serializers[AssetType::InstanceBatch] = CreateScope<InstanceBatchAssetSerializer>();
	}
	void AssetImporter::Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset)
	{
		if (s_Serializers.find(metadata.Type) == s_Serializers.end())
		{
			NV_CORE_WARN("There's currently no importer for assets of type {0}", metadata.FilePath.stem().string());
			return;
		}

		const CrashReporter::ScopedAssetContext crashContext(static_cast<uint64_t>(metadata.Handle), metadata.FilePath.string());
		s_Serializers[asset->GetAssetType()]->Serialize(metadata, asset);

		const std::filesystem::path absolutePath = FileSystem::ResolveAssetPath(metadata.FilePath);
		std::error_code error;
		if (!std::filesystem::exists(absolutePath, error))
		{
			RecordSerializeFailure("'" + metadata.FilePath.string() + "' was not written to disk (path length " + std::to_string(absolutePath.string().size()) + ")");
		}
	}
	void AssetImporter::Serialize(const Ref<Asset>& asset)
	{
		const AssetMetadata& metadata = AssetManager::GetMetadata(asset->Handle);
		Serialize(metadata, asset);
	}
	void AssetImporter::RecordSerializeFailure(const std::string& description)
	{
		++s_SerializeFailureCount;
		if (s_SerializeFailureExamples.size() < 5)
		{
			s_SerializeFailureExamples.push_back(description);
			NV_CORE_ERROR("[AssetImporter] Serialization failed: {0}", description);
		}
	}

	bool AssetImporter::TryLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		if (s_Serializers.find(metadata.Type) == s_Serializers.end())
		{
			NV_CORE_WARN("There's currently no importer for assets of type {0}", metadata.FilePath.stem().string());
			return false;
		}

		const CrashReporter::ScopedAssetContext crashContext(static_cast<uint64_t>(metadata.Handle), metadata.FilePath.string());
		const std::filesystem::path absolutePath = FileSystem::ResolveAssetPath(metadata.FilePath);
		if (!std::filesystem::exists(absolutePath))
		{
			// Repeated requests for the same asset are common; report each missing asset once, with a few
			// detailed examples and a running total instead of a line per request.
			static std::unordered_set<uint64_t> reportedHandles;
			if (reportedHandles.insert(static_cast<uint64_t>(metadata.Handle)).second)
			{
				const size_t reportedCount = reportedHandles.size();
				if (reportedCount <= 3)
				{
					NV_CORE_ERROR("[AssetImporter] Asset {0} '{1}' is registered but its file does not exist: {2}",
						static_cast<uint64_t>(metadata.Handle), metadata.FilePath.string(), absolutePath.string());
				}
				else if (reportedCount == 10 || reportedCount == 100 || reportedCount % 1000 == 0)
				{
					NV_CORE_ERROR("[AssetImporter] {0} registered assets so far could not be loaded because their files are missing (latest: '{1}')",
						reportedCount, metadata.FilePath.string());
				}
			}
			return false;
		}

		// A malformed file must fail this one asset, not take the application down.
		try
		{
			return s_Serializers[metadata.Type]->TryToLoadData(metadata, asset);
		}
		catch (const YAML::Exception& exception)
		{
			NV_CORE_ERROR("[AssetImporter] Asset {0} '{1}' is malformed: {2}",
				static_cast<uint64_t>(metadata.Handle), metadata.FilePath.string(), exception.what());
		}
		catch (const std::exception& exception)
		{
			NV_CORE_ERROR("[AssetImporter] Loading asset {0} '{1}' failed: {2}",
				static_cast<uint64_t>(metadata.Handle), metadata.FilePath.string(), exception.what());
		}
		return false;
	}
}