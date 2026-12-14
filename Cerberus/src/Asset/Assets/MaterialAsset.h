#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <utility>

#include <glm/glm.hpp>

#include "Core/Base.h"
#include "Asset/Asset.h"

namespace cerberus
{
	struct GPUMaterialData;
	enum class AlphaMode : uint8_t { Opaque, Masked };

	static constexpr uint32_t InvalidMaterialTextureIndex = 0xFFFFFFFFu;

	struct MaterialTextureAssetSlots
	{
		AssetHandle AlbedoMap = 0;
		AssetHandle NormalMap = 0;
		AssetHandle MetalnessMap = 0;
		AssetHandle RoughnessMap = 0;
		AssetHandle EmissiveMap = 0;
		AssetHandle OpacityMap = 0;

		bool HasAlbedoMap() const { return AlbedoMap != 0; }
		bool HasNormalMap() const { return NormalMap != 0; }
		bool HasMetalnessMap() const { return MetalnessMap != 0; }
		bool HasRoughnessMap() const { return RoughnessMap != 0; }
		bool HasEmissiveMap() const { return EmissiveMap != 0; }
	};

	// CPU/high-level material data. This is renderer-agnostic and serializable.
	// RenderScene translates it into MaterialProxy / GPUMaterialData.
	struct MaterialData
	{
		glm::vec3 AlbedoColor = glm::vec3(0.8f);
		float Metalness = 0.0f;
		float Roughness = 0.4f;
		float Emission = 0.0f;
		// Separate from Emission (intensity, pre-existing): a shading
		// model's own emissiveColor input, e.g. USD UsdPreviewSurface or
		// glTF KHR_materials_emissive_strength's base color. GPUMaterialData
		// still only consumes Emission*AlbedoColor today -- this is preserved
		// CPU-side source data pending renderer support for a distinct tint.
		glm::vec3 EmissiveColor = glm::vec3(0.0f);
		bool UseNormalMap = false;
		AlphaMode Alpha = AlphaMode::Opaque;
		float AlphaCutoff = 0.5f;
		bool TwoSided = false;
		// Allows the importer to upgrade old materials once without overriding edits.
		bool AlphaPropertiesImported = false;
		// MetalnessMap/RoughnessMap point at the same combined texture (e.g. a
		// Lumberyard-style "_Specular" map) and should be read as G=roughness,
		// B=metalness rather than each map's own R channel.
		bool PackedSpecularGB = false;
		// NormalMap is BC5/2-channel; reconstruct Z from XY instead of sampling
		// a stored (nonexistent) Z.
		bool ReconstructNormalZ = false;

		MaterialTextureAssetSlots Textures;
	};

	// High-level material asset. Stores CPU-side scalar data and texture asset handles.
	// It intentionally has no Shader/BindGroup state: RenderScene translates it to
	// GPUMaterialData and each concrete SceneRenderer owns its shader implementation.
	class MaterialAsset : public Asset
	{
	public:
		explicit MaterialAsset(std::string name = "Material");
		~MaterialAsset();

		const std::string& GetName() const { return m_Name; }
		void SetName(std::string name) { m_Name = std::move(name); }

		const MaterialData& GetMaterialData() const { return m_Data; }
		GPUMaterialData BuildGPUMaterialData(
			uint32_t albedoTextureIndex = InvalidMaterialTextureIndex,
			uint32_t normalTextureIndex = InvalidMaterialTextureIndex,
			uint32_t metalnessTextureIndex = InvalidMaterialTextureIndex,
			uint32_t roughnessTextureIndex = InvalidMaterialTextureIndex,
			uint32_t emissiveTextureIndex = InvalidMaterialTextureIndex,
			uint32_t opacityTextureIndex = InvalidMaterialTextureIndex) const;

		AlphaMode GetAlphaMode() const { return m_Data.Alpha; }
		void SetAlphaMode(AlphaMode value) { m_Data.Alpha = value; }
		float GetAlphaCutoff() const { return m_Data.AlphaCutoff; }
		void SetAlphaCutoff(float value) { m_Data.AlphaCutoff = glm::clamp(value, 0.0f, 1.0f); }
		bool IsTwoSided() const { return m_Data.TwoSided; }
		void SetTwoSided(bool value) { m_Data.TwoSided = value; }
		bool HasImportedAlphaProperties() const { return m_Data.AlphaPropertiesImported; }
		void SetAlphaPropertiesImported(bool value) { m_Data.AlphaPropertiesImported = value; }
		AssetHandle GetOpacityMapHandle() const { return m_Data.Textures.OpacityMap; }
		void SetOpacityMap(AssetHandle value) { m_Data.Textures.OpacityMap = value; }

		glm::vec3& GetAlbedoColor();
		void SetAlbedoColor(const glm::vec3& color);

		float& GetMetalness();
		void SetMetalness(float value);

		float& GetRoughness();
		void SetRoughness(float value);

		float& GetEmission();
		void SetEmission(float value);

		glm::vec3& GetEmissiveColor();
		void SetEmissiveColor(const glm::vec3& color);

		bool IsPackedSpecularGB() const;
		void SetPackedSpecularGB(bool value);

		bool ShouldReconstructNormalZ() const;
		void SetReconstructNormalZ(bool value);

		// Texture asset handles. The renderer later resolves these to GPU texture handles
		// and bindless texture indices through MaterialProxy/RenderScene.
		AssetHandle GetAlbedoMapHandle() const;
		void SetAlbedoMap(AssetHandle textureAsset);
		bool IsUsingAlbedoMap() const;
		void ClearAlbedoMap();

		AssetHandle GetNormalMapHandle() const;
		void SetNormalMap(AssetHandle textureAsset);
		bool IsUsingNormalMap() const;
		void SetUseNormalMap(bool value);
		void ClearNormalMap();

		AssetHandle GetMetalnessMapHandle() const;
		void SetMetalnessMap(AssetHandle textureAsset);
		bool IsUsingMetalnessMap() const;
		void ClearMetalnessMap();

		AssetHandle GetRoughnessMapHandle() const;
		void SetRoughnessMap(AssetHandle textureAsset);
		bool IsUsingRoughnessMap() const;
		void ClearRoughnessMap();

		AssetHandle GetEmissiveMapHandle() const;
		void SetEmissiveMap(AssetHandle textureAsset);
		bool IsUsingEmissiveMap() const;
		void ClearEmissiveMap();

		static AssetType GetStaticType() { return AssetType::Material; }
		virtual AssetType GetAssetType() const override { return GetStaticType(); }

	private:
		std::string m_Name;
		MaterialData m_Data;
	};
	class MaterialTable
	{
	public:
		MaterialTable(uint32_t materialCount = 1);
		MaterialTable(Ref<MaterialTable> other);
		~MaterialTable();

		bool HasMaterial(uint32_t materialIndex) const { return m_Materials.find(materialIndex) != m_Materials.end(); }
		void SetMaterial(uint32_t index, AssetHandle material);
		void ClearMaterial(uint32_t index);

		AssetHandle GetMaterial(uint32_t materialIndex) const
		{
			CORE_ASSERT(HasMaterial(materialIndex), "Material index does not exits!");
			return m_Materials.at(materialIndex);
		}
		std::map<uint32_t, AssetHandle>& GetMaterials() { return m_Materials; }
		const std::map<uint32_t, AssetHandle>& GetMaterials() const { return m_Materials; }

		uint32_t GetMaterialCount() const { return m_MaterialCount; }
		void SetMaterialCount(uint32_t materialCount);

		void Clear();
	private:
		std::map<uint32_t, AssetHandle> m_Materials;
		uint32_t m_MaterialCount;

	};
}
