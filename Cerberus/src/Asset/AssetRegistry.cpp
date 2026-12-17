#include "pch.h"
#include "AssetRegistry.h"
#include "Utils/FileSystem.h"
#include <algorithm>
#include <map>

namespace cerberus
{
	AssetRegistry::~AssetRegistry()
	{
		Clear();
	}

	AssetMetadata& AssetRegistry::Add(const AssetMetadata& metadata)
	{
		CORE_ASSERT(!metadata.FilePath.empty(), "Invalid path!");
		CORE_ASSERT(metadata.Handle != 0, "Cannot register an asset with a null handle");

		const CanonicalAssetPath canonical = FileSystem::CanonicalizeAssetPath(metadata.FilePath);

		// Re-adding a handle (e.g. after a rename) replaces its previous path association.
		if (m_ByHandle.find(metadata.Handle) != m_ByHandle.end())
		{
			Remove(metadata.Handle);
		}

		AssetMetadata& stored = m_ByHandle[metadata.Handle];
		stored = metadata;
		stored.FilePath = canonical.StoragePath;

		m_IdentityKeyByHandle[metadata.Handle] = canonical.IdentityKey;
		m_PrimaryByIdentityKey.try_emplace(canonical.IdentityKey, metadata.Handle);
		return stored;
	}

	AssetMetadata* AssetRegistry::FindByHandle(AssetHandle handle)
	{
		auto found = m_ByHandle.find(handle);
		return found == m_ByHandle.end() ? nullptr : &found->second;
	}

	AssetMetadata* AssetRegistry::FindByPath(const std::filesystem::path& path)
	{
		if (path.empty())
		{
			return nullptr;
		}

		auto primary = m_PrimaryByIdentityKey.find(FileSystem::CanonicalizeAssetPath(path).IdentityKey);
		return primary == m_PrimaryByIdentityKey.end() ? nullptr : FindByHandle(primary->second);
	}

	bool AssetRegistry::Contains(const std::filesystem::path& path) const
	{
		return !path.empty() &&
			m_PrimaryByIdentityKey.find(FileSystem::CanonicalizeAssetPath(path).IdentityKey) != m_PrimaryByIdentityKey.end();
	}

	bool AssetRegistry::UpdatePath(AssetHandle handle, const std::filesystem::path& newPath)
	{
		AssetMetadata* existing = FindByHandle(handle);
		if (!existing)
		{
			return false;
		}

		AssetMetadata updated = *existing;
		updated.FilePath = newPath;
		Add(updated);
		return true;
	}

	bool AssetRegistry::Remove(AssetHandle handle)
	{
		auto keyEntry = m_IdentityKeyByHandle.find(handle);
		if (keyEntry == m_IdentityKeyByHandle.end())
		{
			return false;
		}

		const std::wstring identityKey = keyEntry->second;
		m_IdentityKeyByHandle.erase(keyEntry);
		m_ByHandle.erase(handle);

		auto primary = m_PrimaryByIdentityKey.find(identityKey);
		if (primary != m_PrimaryByIdentityKey.end() && primary->second == handle)
		{
			m_PrimaryByIdentityKey.erase(primary);
			PromoteNextPrimary(identityKey);
		}
		return true;
	}

	void AssetRegistry::PromoteNextPrimary(const std::wstring& identityKey)
	{
		// Lowest numeric handle keeps the choice deterministic across runs.
		bool found = false;
		AssetHandle best = 0;
		for (const auto& [handle, key] : m_IdentityKeyByHandle)
		{
			if (key == identityKey && (!found || static_cast<uint64_t>(handle) < static_cast<uint64_t>(best)))
			{
				best = handle;
				found = true;
			}
		}
		if (found)
		{
			m_PrimaryByIdentityKey[identityKey] = best;
		}
	}

	void AssetRegistry::Clear()
	{
		m_ByHandle.clear();
		m_IdentityKeyByHandle.clear();
		m_PrimaryByIdentityKey.clear();
	}

	std::vector<AssetRegistry::DuplicateGroup> AssetRegistry::FindDuplicateGroups() const
	{
		std::unordered_map<std::wstring, std::vector<AssetHandle>> handlesByKey;
		for (const auto& [handle, key] : m_IdentityKeyByHandle)
		{
			handlesByKey[key].push_back(handle);
		}

		std::vector<DuplicateGroup> groups;
		for (auto& [key, handles] : handlesByKey)
		{
			if (handles.size() < 2)
			{
				continue;
			}

			std::sort(handles.begin(), handles.end(),
				[](AssetHandle a, AssetHandle b) { return static_cast<uint64_t>(a) < static_cast<uint64_t>(b); });

			DuplicateGroup group;
			group.PrimaryHandle = m_PrimaryByIdentityKey.at(key);
			group.Handles = handles;
			group.StoragePath = m_ByHandle.at(group.PrimaryHandle).FilePath;
			groups.push_back(std::move(group));
		}

		std::sort(groups.begin(), groups.end(),
			[](const DuplicateGroup& a, const DuplicateGroup& b) { return a.StoragePath < b.StoragePath; });
		return groups;
	}

	size_t AssetRegistry::DuplicateHandleCount() const
	{
		return m_ByHandle.size() - m_PrimaryByIdentityKey.size();
	}
}
