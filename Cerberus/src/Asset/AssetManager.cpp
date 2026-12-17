#include "pch.h"
#include "AssetManager.h"
#include "Utils/FileSystem.h"
#include "Asset/AssetMemoryDiagnostics.h"
#include "Asset/AssetExtension.h"
#include "Utils/StringUtils.h"
#include <yaml-cpp/yaml.h>
#include <fstream>
namespace cerberus
{
	static AssetMetadata s_NullMetadata;

	void AssetManager::Init()
	{
		AssetImporter::Init();
		// Deserialize a the asset registry
		LoadAssetRegistry();
		// Process the assets within the asset directory
		ProcessDirectory(FileSystem::GetProjectConfig().AssetDirectory);
		// Update the asset registry (serialize)
		WriteRegistryToFile();
		AssetMemoryDiagnostics::LogDuplicateIdentities();
	}


	void AssetManager::Shutdown()
	{
		WriteRegistryToFile();

		s_AssetRegistry.Clear();
		s_LoadedAssets.clear();
	}


	const AssetMetadata& AssetManager::GetMetadata(AssetHandle handle)
	{
		return GetMetadataInternal(handle);
	}
	const AssetMetadata& AssetManager::GetMetadata(const std::filesystem::path& filepath)
	{
		if (const AssetMetadata* metadata = s_AssetRegistry.FindByPath(filepath))
		{
			return *metadata;
		}

		return s_NullMetadata;
	}
	AssetHandle AssetManager::ImportAsset(const std::filesystem::path& filepath)
	{
		if (const AssetMetadata* existing = s_AssetRegistry.FindByPath(filepath))
		{
			return existing->Handle;
		}

		AssetType type = GetAssetTypeFromPath(filepath);
		if (type == AssetType::None)
		{
			return 0;
		}

		AssetMetadata metadata;
		metadata.Handle = AssetHandle();
		metadata.FilePath = filepath;
		metadata.Type = type;
		metadata.PathUnresolved = !FileSystem::AssetPathExists(filepath);
		return s_AssetRegistry.Add(metadata).Handle;
	}
	AssetHandle AssetManager::GetAssetHandleFromFilePath(const std::filesystem::path& filepath)
	{
		if (const AssetMetadata* metadata = s_AssetRegistry.FindByPath(filepath))
		{
			return metadata->Handle;
		}

		return 0;
	}
	void AssetManager::ProcessDirectory(const std::filesystem::path& directoryPath)
	{
		std::error_code scanError;
		std::filesystem::directory_iterator iterator(FileSystem::ResolveAssetPath(directoryPath), scanError);
		if (scanError)
		{
			NV_CORE_WARN("[AssetManager] Cannot scan asset directory '{0}': {1}", directoryPath.string(), scanError.message());
			return;
		}

		for (const auto& entry : iterator)
		{
			if (entry.is_directory())
			{
				ProcessDirectory(entry.path());
			}
			else
			{
				ImportAsset(entry.path());
			}
		}
	}

	AssetHandle AssetManager::ImportAsset(const std::filesystem::path& srcAssetFilepath, const std::filesystem::path& dstDirectory)
	{
		const CanonicalAssetPath destination = FileSystem::CanonicalizeAssetPath(dstDirectory);
		if (destination.Kind != AssetPathKind::Internal)
		{
			NV_CORE_WARN("[AssetManager] Cannot import '{0}': '{1}' is outside the project asset root", srcAssetFilepath.string(), dstDirectory.string());
			return 0;
		}

		const std::filesystem::path targetPath = destination.StoragePath / srcAssetFilepath.filename();
		const bool alreadyInPlace = FileSystem::CanonicalizeAssetPath(srcAssetFilepath).IdentityKey
			== FileSystem::CanonicalizeAssetPath(targetPath).IdentityKey;
		if (!alreadyInPlace && !FileSystem::CopyFile(srcAssetFilepath, destination.StoragePath))
		{
			NV_CORE_WARN("[AssetManager] Cannot import '{0}': '{1}' already exists or the copy failed", srcAssetFilepath.string(), targetPath.string());
			return 0;
		}

		return ImportAsset(targetPath);
	}
	AssetMetadata AssetManager::RegisterNewAssetFile(const std::string& filename, const std::string& directoryPath, AssetType type)
	{
		AssetMetadata metadata;
		metadata.Handle = AssetHandle();
		metadata.Type = type;
		metadata.IsDataLoaded = true;
		metadata.FilePath = (directoryPath.empty() || directoryPath == ".")
			? std::filesystem::path(filename)
			: std::filesystem::path(directoryPath + "/" + filename);

		if (FileSystem::AssetPathExists(metadata.FilePath) || s_AssetRegistry.Contains(metadata.FilePath))
		{
			const std::filesystem::path baseName = metadata.FilePath.stem();
			const std::string extension = metadata.FilePath.extension().string();
			const std::filesystem::path directory = metadata.FilePath.parent_path();
			for (int suffix = 1;; ++suffix)
			{
				std::string numbered = " (" + std::string(suffix < 10 ? "0" : "") + std::to_string(suffix) + ")";
				const std::filesystem::path candidate = directory / (baseName.string() + numbered + extension);
				if (!FileSystem::AssetPathExists(candidate) && !s_AssetRegistry.Contains(candidate))
				{
					metadata.FilePath = candidate;
					break;
				}
			}
		}
		else
		{
			std::error_code directoryError;
			std::filesystem::create_directories(FileSystem::ResolveAssetPath(metadata.FilePath).parent_path(), directoryError);
		}

		AssetMetadata registered = s_AssetRegistry.Add(metadata);
		WriteRegistryToFile();
		return registered;
	}

	AssetMetadata& AssetManager::GetMetadataInternal(AssetHandle handle)
	{
		if (AssetMetadata* metadata = s_AssetRegistry.FindByHandle(handle))
		{
			return *metadata;
		}

		return s_NullMetadata;
	}

	void AssetManager::WriteRegistryToFile()
	{
		// Sort assets by UUID to make project managment easier
		struct AssetRegistryEntry
		{
			std::string FilePath;
			AssetType Type;
		};
		// Every handle is written, including entries whose file is currently missing or that duplicate
		// another handle's file: dropping a row would orphan any serialized reference to it.
		std::map<UUID, AssetRegistryEntry> sortedMap;
		for (const auto& [handle, metadata] : s_AssetRegistry)
		{
			std::string pathToSerialize = metadata.FilePath.string();
			std::replace(pathToSerialize.begin(), pathToSerialize.end(), '\\', '/');
			sortedMap[metadata.Handle] = { pathToSerialize, metadata.Type };
		}

		NV_CORE_INFO("[AssetManager] serializing asset registry with {0} entries", sortedMap.size());
		// Serialization
		YAML::Emitter out;
		out << YAML::BeginMap;

		out << YAML::Key << "Assets" << YAML::BeginSeq;
		for (auto& [handle, entry] : sortedMap)
		{
			out << YAML::BeginMap;
			out << YAML::Key << "Handle" << YAML::Value << handle;
			out << YAML::Key << "FilePath" << YAML::Value << entry.FilePath;
			out << YAML::Key << "Type" << YAML::Value << utils::AssetTypeToString(entry.Type);
			out << YAML::EndMap;
		}
		out << YAML::EndSeq;
		out << YAML::EndMap;

		const std::filesystem::path assetRegistryPath = FileSystem::ResolveAssetPath(FileSystem::GetProjectConfig().AssetRegistryPath);
		std::ofstream fout(assetRegistryPath);
		fout << out.c_str();

	}
	AssetManager::RegistryDigest AssetManager::ComputeRegistryDigest()
	{
		RegistryDigest digest;
		for (const auto& [handle, metadata] : s_AssetRegistry)
		{
			uint64_t entryHash = 14695981039346656037ull;
			for (const char character : metadata.FilePath.generic_string())
			{
				entryHash = (entryHash ^ static_cast<uint8_t>(character)) * 1099511628211ull;
			}
			entryHash = (entryHash ^ static_cast<uint64_t>(handle)) * 1099511628211ull;
			digest.Hash += entryHash;
			++digest.Count;
		}
		return digest;
	}

	void AssetManager::LoadAssetRegistry()
	{
		uint32_t unresolvedEntryCount = 0;
		std::vector<std::string> unresolvedExamples;
		NV_CORE_INFO("[AssetManager] Loading Asset Registry");

		const std::filesystem::path assetRegistryPath = FileSystem::ResolveAssetPath(FileSystem::GetProjectConfig().AssetRegistryPath);
		if (!std::filesystem::exists(assetRegistryPath))
		{
			return;
		}

		std::ifstream stream(assetRegistryPath);
		CORE_ASSERT(stream, "Invalid asset registry path");
		std::stringstream strStream;
		strStream << stream.rdbuf();

		YAML::Node data = YAML::Load(strStream.str());
		auto handles = data["Assets"];
		if (!handles)
		{
			NV_CORE_CRITICAL("[AssetManager] Asset Registry appears to be corrupted!");
			return;
		}

		// Iterate over the assets
		for (auto entry : handles)
		{
			// Get AssetMetadata from the AssetRegistry file
			std::string filepath = entry["FilePath"].as<std::string>();
			AssetMetadata metadata;
			metadata.Handle = entry["Handle"].as<uint64_t>();
			metadata.FilePath = filepath;
			metadata.Type = (AssetType)utils::AssetTypeFromString(entry["Type"].as<std::string>());
			// Invalid AssetType
			if (metadata.Type == AssetType::None)
			{
				continue;
			}

			if (metadata.Handle == 0)
			{
				NV_CORE_WARN("[AssetManager] AssetHandle for {0} is 0, this shouldn't happen.", metadata.FilePath);
				continue;
			}

			// A missing file keeps its entry: the handle stays reserved and serialized references to it
			// stay recoverable (offline drive, partial checkout, or a file restored later).
			metadata.PathUnresolved = !FileSystem::AssetPathExists(metadata.FilePath);
			if (metadata.PathUnresolved)
			{
				++unresolvedEntryCount;
				if (unresolvedExamples.size() < 3)
				{
					unresolvedExamples.push_back(metadata.FilePath.generic_string());
				}
			}
			s_AssetRegistry.Add(metadata);
		}
		if (unresolvedEntryCount > 0)
		{
			std::string examples;
			for (const std::string& example : unresolvedExamples)
			{
				examples += (examples.empty() ? " e.g. " : ", ") + example;
			}
			NV_CORE_WARN("[AssetManager] {0} registry entr{1} point at files missing on disk (entries kept so their handles stay reserved){2}",
				unresolvedEntryCount, unresolvedEntryCount == 1 ? "y" : "ies", examples);
		}
		NV_CORE_INFO("[AssetManager] Loaded {0} asset entries ({1} duplicate handles retained until reconciliation)",
			s_AssetRegistry.Count(), s_AssetRegistry.DuplicateHandleCount());
	}

	AssetType AssetManager::GetAssetTypeFromExtension(const std::string& extension)
	{
		std::string ext = utils::ToLower(extension);
		if (s_AssetExtensionMap.find(ext) == s_AssetExtensionMap.end())
		{
			return AssetType::None;
		}

		return s_AssetExtensionMap.at(ext.c_str());
	}
	AssetType AssetManager::GetAssetTypeFromPath(const std::filesystem::path& path)
	{
		return GetAssetTypeFromExtension(path.extension().string());
	}

	void AssetManager::OnAssetRenamed(AssetHandle assetHandle, const std::filesystem::path& newFilePath)
	{
		AssetMetadata metadata = GetMetadata(assetHandle);
		if (!metadata.IsValid())
		{
			return;
		}

		s_AssetRegistry.UpdatePath(assetHandle, newFilePath);
		WriteRegistryToFile();
	}

	void AssetManager::OnAssetMoved(AssetHandle assetHandle, const std::filesystem::path& destinationPath)
	{
		AssetMetadata metadata = GetMetadata(assetHandle);
		if (!metadata.IsValid())
		{
			return;
		}

		s_AssetRegistry.UpdatePath(assetHandle, destinationPath / metadata.FilePath.filename());

		WriteRegistryToFile();
	}

	void AssetManager::OnDirectoryMoved(const std::filesystem::path& oldDirectory, const std::filesystem::path& newDirectory)
	{
		const CanonicalAssetPath oldCanonical = FileSystem::CanonicalizeAssetPath(oldDirectory);
		const std::wstring oldPrefix = oldCanonical.IdentityKey + L"\\";
		const std::filesystem::path& oldAbsolute = oldCanonical.AbsolutePath;

		std::vector<std::pair<AssetHandle, std::filesystem::path>> updates;
		for (const auto& [handle, metadata] : s_AssetRegistry)
		{
			const CanonicalAssetPath assetPath = FileSystem::CanonicalizeAssetPath(metadata.FilePath);
			if (assetPath.IdentityKey.rfind(oldPrefix, 0) != 0)
			{
				continue;
			}

			const std::filesystem::path relativeToDirectory = assetPath.AbsolutePath.lexically_relative(oldAbsolute);
			updates.emplace_back(handle, newDirectory / relativeToDirectory);
		}

		for (const auto& [handle, newPath] : updates)
		{
			s_AssetRegistry.UpdatePath(handle, newPath);
		}
		s_LoadedAssets.clear();
		WriteRegistryToFile();
	}

	void AssetManager::OnAssetDeleted(AssetHandle assetHandle)
	{
		AssetMetadata metadata = GetMetadata(assetHandle);
		if (!metadata.IsValid())
		{
			return;
		}

		s_AssetRegistry.Remove(assetHandle);
		s_LoadedAssets.erase(assetHandle);
		WriteRegistryToFile();
	}
}