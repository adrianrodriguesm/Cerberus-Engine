#pragma once
#include "Asset/AssetSerializer.h"
namespace cerberus
{
	class AssetImporter
	{
	public:
		static void Init();
		static void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset);
		static void Serialize(const Ref<Asset>& asset);
		static bool TryLoadData(const AssetMetadata& metadata, Ref<Asset>& asset);

		// Serialize() confirms the asset's file exists afterwards. Failures are counted so batch operations
		// (imports, scene saves) can report an unsuccessful result instead of a silent success.
		static uint32_t GetSerializeFailureCount() { return s_SerializeFailureCount; }
		static const std::vector<std::string>& GetSerializeFailureExamples() { return s_SerializeFailureExamples; }
		static void RecordSerializeFailure(const std::string& description);

	private:
		static std::unordered_map<AssetType, Scope<AssetSerializer>> s_Serializers;
		inline static uint32_t s_SerializeFailureCount = 0;
		inline static std::vector<std::string> s_SerializeFailureExamples;
	};
}