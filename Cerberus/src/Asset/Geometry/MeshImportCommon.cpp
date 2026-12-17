#include "pch.h"
#include "MeshImportCommon.h"

#include "Asset/AssetManager.h"
#include "Asset/AssetNaming.h"
#include "Asset/Assets/TextureAsset.h"
#include "Utils/FileSystem.h"

#include <algorithm>
#include <cctype>

namespace cerberus
{
	// A material texture slot needs (re)resolving when it is empty or points at a handle the registry no
	// longer knows or whose file is missing -- a stale reference left behind by an earlier failed import.
	static bool TextureSlotNeedsResolution(AssetHandle handle)
	{
		if (handle == 0)
		{
			return true;
		}
		const AssetMetadata& metadata = AssetManager::GetMetadata(handle);
		return !metadata.IsValid() || metadata.PathUnresolved;
	}

	static std::string ToLowerAscii(std::string value)
	{
		std::transform(value.begin(), value.end(), value.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return value;
	}

	std::unordered_map<std::string, std::filesystem::path> BuildTextureFilenameIndex(const std::filesystem::path& directory)
	{
		std::unordered_map<std::string, std::filesystem::path> index;
		std::error_code scanError;
		for (std::filesystem::recursive_directory_iterator it(directory,
			std::filesystem::directory_options::skip_permission_denied, scanError), end;
			it != end && !scanError; it.increment(scanError))
		{
			if (!it->is_regular_file())
			{
				continue;
			}
			index.try_emplace(ToLowerAscii(it->path().filename().string()), it->path());
		}
		return index;
	}

	namespace
	{
		constexpr size_t MaxMaterialDirectoryNameLength = 64;
		constexpr size_t MaxMaterialFileNameLength = 80;
	}

	std::filesystem::path GetImportedMaterialAssetPath(
		const std::string& meshSourceName, uint32_t materialIndex, const std::string& sourceMaterialName)
	{
		const std::string materialName = meshSourceName + "_"
			+ (sourceMaterialName.empty() ? std::to_string(materialIndex) : sourceMaterialName);
		return AssetManager::GetAssetPath() / "Materials/Defaults" / MakeBoundedAssetName(meshSourceName, MaxMaterialDirectoryNameLength)
			/ (MakeBoundedAssetName(materialName, MaxMaterialFileNameLength) + ".cmaterial");
	}

	// Resolves one texture reference to an importable asset handle, or 0 if
	// it cannot be resolved (embedded, missing, or empty). Mirrors
	// MeshAsset.cpp's old importMaterialTexture, minus the backend-specific
	// aiMaterial/aiTextureType lookup -- the backend already did that and
	// handed back a TextureImportReference.
	static AssetHandle ResolveTextureReference(
		const TextureImportReference& reference,
		const std::filesystem::path& sourceFileDirectory,
		const std::unordered_map<std::string, std::filesystem::path>& textureFilenameIndex)
	{
		if (reference.Kind == TextureImportReferenceKind::None)
		{
			return 0;
		}

		if (reference.Kind == TextureImportReferenceKind::Embedded)
		{
			// TextureAsset is currently file-backed, so do not register an
			// unloadable handle -- same explicit refusal as today's Assimp
			// *N-embedded-texture behavior, generalized to any backend.
			NV_CORE_WARN("Embedded mesh texture {0} is not supported yet", reference.Path.string());
			return 0;
		}

		std::filesystem::path texturePath = reference.Path;
		if (texturePath.empty())
		{
			return 0;
		}

		const std::filesystem::path originalPath = texturePath;
		if (texturePath.is_relative())
		{
			texturePath = (sourceFileDirectory / texturePath).lexically_normal();
		}

		if (!FileSystem::AssetPathExists(texturePath))
		{
			const std::string filename = ToLowerAscii(originalPath.filename().string());
			const auto foundTexture = textureFilenameIndex.find(filename);
			if (foundTexture == textureFilenameIndex.end())
			{
				NV_CORE_WARN("Mesh texture does not exist: {0} (material reference: {1})",
					texturePath.string(), originalPath.string());
				return 0;
			}
			texturePath = foundTexture->second;
		}

		return AssetManager::ImportAsset(texturePath);
	}

	bool ApplyImportedMaterial(
		const Ref<MaterialAsset>& materialAsset,
		const ImportedMaterialSource& source,
		const std::filesystem::path& sourceFileDirectory,
		const std::unordered_map<std::string, std::filesystem::path>& textureFilenameIndex)
	{
		if (!materialAsset)
		{
			return false;
		}

		auto resolve = [&](const TextureImportReference& reference)
		{
			return ResolveTextureReference(reference, sourceFileDirectory, textureFilenameIndex);
		};

		bool changed = false;
		if (!materialAsset->HasImportedAlphaProperties())
		{
			materialAsset->SetTwoSided(source.TwoSided);
			const AssetHandle opacityMap = resolve(source.OpacityTexture);
			if (opacityMap)
			{
				materialAsset->SetOpacityMap(opacityMap);
			}
			materialAsset->SetAlphaCutoff(source.AlphaCutoff);
			if (source.AlphaHint == AlphaModeHint::Masked)
			{
				materialAsset->SetAlphaMode(AlphaMode::Masked);
			}
			else if (source.AlphaHint == AlphaModeHint::Opaque)
			{
				materialAsset->SetAlphaMode(AlphaMode::Opaque);
			}
			// AlphaModeHint::InferFromAlbedoAlpha is resolved below, once the
			// albedo texture (if any) has actually been imported.
			changed = true;
		}

		if (materialAsset->GetOpacityMapHandle() != 0 && TextureSlotNeedsResolution(materialAsset->GetOpacityMapHandle()))
		{
			const AssetHandle opacityMap = resolve(source.OpacityTexture);
			if (opacityMap)
			{
				materialAsset->SetOpacityMap(opacityMap);
				changed = true;
			}
		}

		if (TextureSlotNeedsResolution(materialAsset->GetAlbedoMapHandle()))
		{
			const AssetHandle albedoMap = resolve(source.AlbedoTexture);
			if (albedoMap)
			{
				materialAsset->SetAlbedoMap(albedoMap);
				changed = true;
			}
		}

		if (TextureSlotNeedsResolution(materialAsset->GetNormalMapHandle()))
		{
			const AssetHandle normalMap = resolve(source.NormalTexture);
			if (normalMap)
			{
				materialAsset->SetNormalMap(normalMap);
				changed = true;
			}
		}

		if (TextureSlotNeedsResolution(materialAsset->GetMetalnessMapHandle()))
		{
			const AssetHandle metalnessMap = resolve(source.MetalnessTexture);
			if (metalnessMap)
			{
				materialAsset->SetMetalnessMap(metalnessMap);
				materialAsset->SetPackedSpecularGB(source.PackedSpecularGB);
				changed = true;
			}
		}

		if (TextureSlotNeedsResolution(materialAsset->GetRoughnessMapHandle()))
		{
			const AssetHandle roughnessMap = resolve(source.RoughnessTexture);
			if (roughnessMap)
			{
				materialAsset->SetRoughnessMap(roughnessMap);
				materialAsset->SetPackedSpecularGB(source.PackedSpecularGB);
				changed = true;
			}
		}

		if (TextureSlotNeedsResolution(materialAsset->GetEmissiveMapHandle()))
		{
			const AssetHandle emissiveMap = resolve(source.EmissiveTexture);
			if (emissiveMap)
			{
				materialAsset->SetEmissiveMap(emissiveMap);
				changed = true;
			}
		}

		if (materialAsset->GetNormalMapHandle() != 0)
		{
			// BC5/ATI2 normal maps store only XY -- the shader must
			// reconstruct Z from them instead of sampling a nonexistent
			// stored one. Detected from the already-imported texture's real
			// GPU format rather than assumed from the source file extension.
			Ref<TextureAsset> normalMapTexture = AssetManager::GetAsset<TextureAsset>(materialAsset->GetNormalMapHandle());
			if (normalMapTexture &&
				(normalMapTexture->GetFormat() == ImageFormat::BC5_UNORM || normalMapTexture->GetFormat() == ImageFormat::BC5_SNORM))
			{
				if (!materialAsset->ShouldReconstructNormalZ())
				{
					materialAsset->SetReconstructNormalZ(true);
					changed = true;
				}
			}
		}

		if (!materialAsset->HasImportedAlphaProperties())
		{
			if (source.AlphaHint == AlphaModeHint::InferFromAlbedoAlpha && materialAsset->GetAlbedoMapHandle())
			{
				const auto albedo = AssetManager::GetAsset<TextureAsset>(materialAsset->GetAlbedoMapHandle());
				if (albedo && albedo->HasAlphaContent())
				{
					materialAsset->SetAlphaMode(AlphaMode::Masked);
				}
			}
			materialAsset->SetAlphaPropertiesImported(true);
			changed = true;
		}

		return changed;
	}

	Ref<MaterialAsset> LoadOrCreateImportedMaterial(
		const ImportedMaterialSource& source,
		uint32_t materialIndex,
		const std::string& meshSourceName,
		const std::filesystem::path& sourceFileDirectory,
		const std::unordered_map<std::string, std::filesystem::path>& textureFilenameIndex)
	{
		const std::filesystem::path materialPath = GetImportedMaterialAssetPath(meshSourceName, materialIndex, source.Name);

		// The deterministic material file may predate its registry entry.
		// Import it instead of calling CreateNewAsset, which would generate
		// "(01)", "(02)", ...
		AssetHandle materialHandle = AssetManager::GetAssetHandleFromFilePath(materialPath);
		if (!materialHandle && FileSystem::AssetPathExists(materialPath))
		{
			materialHandle = AssetManager::ImportAsset(materialPath);
		}

		if (materialHandle)
		{
			Ref<MaterialAsset> materialAsset = AssetManager::GetAsset<MaterialAsset>(materialHandle);
			if (materialAsset)
			{
				if (ApplyImportedMaterial(materialAsset, source, sourceFileDirectory, textureFilenameIndex))
				{
					AssetImporter::Serialize(materialAsset);
				}
				return materialAsset;
			}
			NV_CORE_WARN("Material {0} could not be loaded; regenerating it from the source under its existing handle", materialPath.string());
		}

		const std::string filename = materialPath.filename().string();
		const std::string materialDirectory = materialPath.parent_path().string();
		const std::string materialName = materialPath.stem().string();

		Ref<MaterialAsset> materialAsset = materialHandle
			? AssetManager::OverrideAsset<MaterialAsset>(materialHandle, materialName)
			: AssetManager::CreateNewAsset<MaterialAsset>(filename, materialDirectory, materialName);
		if (!materialAsset)
		{
			NV_CORE_ERROR("Cannot create material asset for {0}", materialPath.string());
			return nullptr;
		}
		materialAsset->SetAlbedoColor(source.AlbedoColor);
		materialAsset->SetUseNormalMap(false);
		materialAsset->SetMetalness(source.Metalness);
		materialAsset->SetRoughness(source.Roughness);
		materialAsset->SetEmissiveColor(source.EmissiveColor);

		ApplyImportedMaterial(materialAsset, source, sourceFileDirectory, textureFilenameIndex);
		AssetImporter::Serialize(materialAsset);
		return materialAsset;
	}

	std::vector<Ref<MaterialAsset>> ResolveImportedMeshMaterials(
		const std::string& meshSourceName,
		const std::filesystem::path& sourceFileDirectory,
		ImportedMeshGeometry& imported)
	{
		uint32_t materialSlotCount = static_cast<uint32_t>(imported.Materials.size());
		for (const Submesh& submesh : imported.Submeshes)
		{
			materialSlotCount = std::max(materialSlotCount, submesh.MaterialIndex + 1);
		}
		materialSlotCount = std::max(materialSlotCount, 1u);
		imported.Materials.resize(materialSlotCount);

		const auto textureFilenameIndex = BuildTextureFilenameIndex(sourceFileDirectory);

		std::vector<Ref<MaterialAsset>> resolvedMaterials(materialSlotCount);
		for (uint32_t materialIndex = 0; materialIndex < materialSlotCount; materialIndex++)
		{
			resolvedMaterials[materialIndex] = LoadOrCreateImportedMaterial(
				imported.Materials[materialIndex], materialIndex, meshSourceName, sourceFileDirectory, textureFilenameIndex);
		}

		for (Submesh& submesh : imported.Submeshes)
		{
			if (submesh.MaterialIndex >= resolvedMaterials.size() || !resolvedMaterials[submesh.MaterialIndex])
			{
				NV_CORE_WARN("Submesh {0} has invalid material index {1}; falling back to slot 0", submesh.MeshName, submesh.MaterialIndex);
				submesh.MaterialIndex = 0;
			}
		}

		return resolvedMaterials;
	}
}
