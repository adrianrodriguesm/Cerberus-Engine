#pragma once
#include "Asset/Asset.h"
namespace cerberus
{
	class AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) = 0;
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) = 0;
	};

	class TextureSerializer : public AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) override;
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) override;
	};

	class MaterialSerializer : public AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) override;
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) override;
	};

	class MeshSourceSerializer : public AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) override;
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) override;
	};

	class MeshSerializer : public AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) override;
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) override;
	};

	class EnvironmentMapSerializer : public AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) override {};
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) override;
	};

	class SceneSerializer : public AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) override;
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) override;
	};

	// Raw binary, not YAML: an instance batch's payload is a flat transform
	// array that can reach hundreds of thousands of entries (foliage/prop
	// scatter), where a text format would be both slow to parse and far
	// larger on disk than the data it holds. Matches the native-binary
	// direction the mesh-geometry cache (T18) is also heading in.
	class InstanceBatchAssetSerializer : public AssetSerializer
	{
	public:
		virtual void Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset) override;
		virtual bool TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset) override;
	};
}