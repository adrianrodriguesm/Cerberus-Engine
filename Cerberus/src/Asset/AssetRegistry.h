#pragma once
#include "Asset/Asset.h"

namespace cerberus
{
	// Entries are owned by AssetHandle, so every serialized reference keeps resolving even when several
	// handles currently point at the same physical file (duplicates that predate path canonicalization).
	// Path lookups go through a canonical identity key and return the primary handle of that file.
	class AssetRegistry
	{
	public:
		struct DuplicateGroup
		{
			std::filesystem::path StoragePath;
			AssetHandle PrimaryHandle = 0;
			std::vector<AssetHandle> Handles; // includes the primary
		};

		AssetRegistry() = default;
		~AssetRegistry();

		// Canonicalizes metadata.FilePath. The handle is kept as given; a second handle for an existing
		// physical file is retained as a duplicate instead of replacing the first.
		AssetMetadata& Add(const AssetMetadata& metadata);
		AssetMetadata* FindByHandle(AssetHandle handle);
		AssetMetadata* FindByPath(const std::filesystem::path& path);
		bool Contains(const std::filesystem::path& path) const;

		// Keeps the handle and re-keys it under the canonical form of newPath.
		bool UpdatePath(AssetHandle handle, const std::filesystem::path& newPath);
		bool Remove(AssetHandle handle);
		void Clear();

		size_t Count() const { return m_ByHandle.size(); }
		size_t DuplicateHandleCount() const;
		std::vector<DuplicateGroup> FindDuplicateGroups() const;

		std::unordered_map<AssetHandle, AssetMetadata>::iterator begin() { return m_ByHandle.begin(); }
		std::unordered_map<AssetHandle, AssetMetadata>::iterator end() { return m_ByHandle.end(); }
		std::unordered_map<AssetHandle, AssetMetadata>::const_iterator begin() const { return m_ByHandle.begin(); }
		std::unordered_map<AssetHandle, AssetMetadata>::const_iterator end() const { return m_ByHandle.end(); }

	private:
		void PromoteNextPrimary(const std::wstring& identityKey);

		std::unordered_map<AssetHandle, AssetMetadata> m_ByHandle;
		std::unordered_map<AssetHandle, std::wstring> m_IdentityKeyByHandle;
		std::unordered_map<std::wstring, AssetHandle> m_PrimaryByIdentityKey;
	};
}
