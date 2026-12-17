#pragma once
#include "Asset/Asset.h"
#include "AssetRegistry.h"
#include "Asset/AssetImporter.h"
#include "Utils/FileSystem.h"
namespace cerberus
{
	class AssetManager
	{
	public:
		static void Init();
		static void Shutdown();

		static const AssetMetadata& GetMetadata(AssetHandle handle);
		static const AssetMetadata& GetMetadata(const std::filesystem::path& filepath);
		static const AssetMetadata& GetMetadata(const Ref<Asset>& asset) { return GetMetadata(asset->Handle); }
		
		static AssetHandle ImportAsset(const std::filesystem::path& filepath);
		// Copies an external file into dstAssetDirectory (must be inside the project asset root) and registers it.
		static AssetHandle ImportAsset(const std::filesystem::path& srcAssetFilepath, const std::filesystem::path& dstAssetDirectory);
		static void ProcessDirectory(const std::filesystem::path& directoryPath);

		static AssetHandle GetAssetHandleFromFilePath(const std::filesystem::path& filepath);
		static bool IsAssetHandleValid(AssetHandle assetHandle) { return GetMetadata(assetHandle).IsValid(); }

		static AssetType GetAssetTypeFromExtension(const std::string& extension);
		static AssetType GetAssetTypeFromPath(const std::filesystem::path& path);

		static void OnAssetRenamed(AssetHandle assetHandle, const std::filesystem::path& newFilePath);
		static void OnAssetMoved(AssetHandle assetHandle, const std::filesystem::path& destinationPath);
		// Re-points every registered asset under oldDirectory after the directory itself was renamed or moved on disk.
		static void OnDirectoryMoved(const std::filesystem::path& oldDirectory, const std::filesystem::path& newDirectory);
		static void OnAssetDeleted(AssetHandle assetHandle);

		static std::filesystem::path GetAssetPath() { static std::filesystem::path assetPath = "Resources"; return assetPath; }

		template<typename T, typename... Args>
		static Ref<T> OverrideAsset(const AssetHandle& assetHandle, Args&&... args)
		{
			static_assert(std::is_base_of<Asset, T>::value, "OverrideAsset only works for types derived from Asset");

			auto& metadata = GetMetadataInternal(assetHandle);
			if (!metadata.IsValid())
			{
				return nullptr;
			}

			std::error_code directoryError;
			std::filesystem::create_directories(FileSystem::ResolveAssetPath(metadata.FilePath).parent_path(), directoryError);

			Ref<T> asset = CreateRef<T>(std::forward<Args>(args)...);
			asset->Handle = metadata.Handle;
			s_LoadedAssets[asset->Handle] = asset;
			metadata.IsDataLoaded = true;
			// Serialize Asset
			AssetImporter::Serialize(metadata, asset);
			metadata.PathUnresolved = !FileSystem::AssetPathExists(metadata.FilePath);

			return asset;
		}

		// Re-importing keeps an asset's handle when its file is already registered, so scenes and other
		// assets that reference it stay valid. Registers a new asset otherwise.
		template<typename T, typename... Args>
		static Ref<T> CreateOrReplaceAsset(const std::string& filename, const std::string& directoryPath, Args&&... args)
		{
			const std::filesystem::path assetPath = (directoryPath.empty() || directoryPath == ".")
				? std::filesystem::path(filename)
				: std::filesystem::path(directoryPath + "/" + filename);
			const AssetMetadata& existing = GetMetadata(assetPath);
			if (existing.IsValid() && existing.Type == T::GetStaticType())
			{
				return OverrideAsset<T>(existing.Handle, std::forward<Args>(args)...);
			}

			return CreateNewAsset<T>(filename, directoryPath, std::forward<Args>(args)...);
		}

		template<typename T, typename... Args>
		static Ref<T> CreateNewAsset(const std::string& filename, const std::string& directoryPath, Args&&... args)
		{
			static_assert(std::is_base_of<Asset, T>::value, "CreateNewAsset only works for types derived from Asset");

			AssetMetadata metadata = RegisterNewAssetFile(filename, directoryPath, T::GetStaticType());

			Ref<T> asset = CreateRef<T>(std::forward<Args>(args)...);
			asset->Handle = metadata.Handle;
			s_LoadedAssets[asset->Handle] = asset;
			// Serialize Asset
			AssetImporter::Serialize(metadata, asset);

			return asset;
		}


		template<typename T>
		static Ref<T> GetAsset(AssetHandle assetHandle)
		{
			auto& metadata = GetMetadataInternal(assetHandle);
			if (!metadata.IsValid())
			{
				return nullptr;
			}

			Ref<Asset> asset = nullptr;
			if (!metadata.IsDataLoaded)
			{
				// If the asset is no loaded try to load the data
				metadata.IsDataLoaded = AssetImporter::TryLoadData(metadata, asset);
				if (!metadata.IsDataLoaded)
				{
					return nullptr;
				}

				s_LoadedAssets[assetHandle] = asset;
			}
			else
			{
				asset = s_LoadedAssets[assetHandle];
			}

			return std::dynamic_pointer_cast<T>(asset);
		}

		template<typename T>
		static Ref<T> GetAsset(const std::filesystem::path& filepath)
		{
			return GetAsset<T>(GetAssetHandleFromFilePath(filepath));
		}

		// Saves an in-memory asset to a fixed path. An asset already registered at that path keeps its handle
		// (so references to it stay valid); otherwise a new file is registered.
		template<typename T>
		static bool StoreAsset(const Ref<T>& asset, const std::string& filename, const std::string& directoryPath)
		{
			const std::filesystem::path assetPath = (directoryPath.empty() || directoryPath == ".")
				? std::filesystem::path(filename)
				: std::filesystem::path(directoryPath + "/" + filename);
			const AssetMetadata& existing = GetMetadata(assetPath);
			if (!existing.IsValid() || existing.Type != T::GetStaticType())
			{
				return LoadMemoryAsset(asset, filename, directoryPath);
			}

			AssetMetadata& metadata = GetMetadataInternal(existing.Handle);
			std::error_code directoryError;
			std::filesystem::create_directories(FileSystem::ResolveAssetPath(metadata.FilePath).parent_path(), directoryError);
			asset->Handle = metadata.Handle;
			s_LoadedAssets[asset->Handle] = asset;
			metadata.IsDataLoaded = true;
			AssetImporter::Serialize(metadata, asset);
			metadata.PathUnresolved = !FileSystem::AssetPathExists(metadata.FilePath);
			return !metadata.PathUnresolved;
		}

		template<typename T>
		static bool LoadMemoryAsset(const Ref<T> asset, const std::string& filename, const std::string& directoryPath)
		{
			static_assert(std::is_base_of<Asset, T>::value, "CreateNewAsset only works for types derived from Asset");

			AssetMetadata metadata = RegisterNewAssetFile(filename, directoryPath, T::GetStaticType());

			asset->Handle = metadata.Handle;
			s_LoadedAssets[asset->Handle] = asset;
			// Serialize Asset
			AssetImporter::Serialize(metadata, asset);

			return true;
		}

	private: 
		static AssetMetadata& GetMetadataInternal(AssetHandle handle);
		// Picks a free "name (01)" style file name inside directoryPath, creates the directory, registers
		// the new file under a fresh handle and persists the registry. Returns the registered metadata.
		static AssetMetadata RegisterNewAssetFile(const std::string& filename, const std::string& directoryPath, AssetType type);
		// Serialize Asset Registry
		static void WriteRegistryToFile();
		// Deserialize Asset Registry
		static void LoadAssetRegistry();
	public:
		// Duplicate handles that still share one physical file (reported, never auto-merged).
		static std::vector<AssetRegistry::DuplicateGroup> FindDuplicateAssetIdentities() { return s_AssetRegistry.FindDuplicateGroups(); }
		static size_t GetRegisteredAssetCount() { return s_AssetRegistry.Count(); }

		// Order-independent summary of every (handle, path) pair; equal digests mean no handle was added,
		// removed or re-pathed in between.
		struct RegistryDigest
		{
			size_t Count = 0;
			uint64_t Hash = 0;
			bool operator==(const RegistryDigest& other) const { return Count == other.Count && Hash == other.Hash; }
		};
		static RegistryDigest ComputeRegistryDigest();
	private:
		// The main diference between the loaded and memory assets is that the Loaded assets are de/serialize
		inline static std::unordered_map<AssetHandle, Ref<Asset>> s_LoadedAssets;
	
		inline static AssetRegistry s_AssetRegistry;
	};
}