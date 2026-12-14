#pragma once
#include "Asset/Geometry/ImportedMaterialSource.h"
#include "Asset/Geometry/ImportedMeshGeometry.h"

#include <filesystem>
#include <string>
#include <unordered_map>

namespace cerberus
{
	// Lowercased-filename -> path index of every regular file under
	// directory (recursive). Backend-agnostic fallback for a texture
	// reference whose own path does not resolve (relative to the wrong
	// folder, moved on disk, ...) -- mirrors MeshAsset.cpp's old
	// textureFilesByName scan, built once per import and reused across every
	// material slot's texture references.
	std::unordered_map<std::string, std::filesystem::path> BuildTextureFilenameIndex(const std::filesystem::path& directory);

	// Deterministic asset path for one imported material slot:
	// Materials/Defaults/<meshSourceName>/<meshSourceName>_<sourceMaterialName or materialIndex>.cmaterial
	std::filesystem::path GetImportedMaterialAssetPath(
		const std::string& meshSourceName, uint32_t materialIndex, const std::string& sourceMaterialName);

	// Applies an ImportedMaterialSource's scalar/texture data onto an
	// existing MaterialAsset, filling in whatever the asset does not already
	// have (never overwrites a user's existing edit) -- mirrors
	// MeshAsset.cpp's old importSourceMaterialTextures, generalized to read
	// ImportedMaterialSource/TextureImportReference instead of calling
	// aiMaterial/aiTextureType directly. textureFilenameIndex and
	// sourceFileDirectory are only used to resolve TextureImportReference::
	// FilePath entries (relative-path resolution, then the by-filename
	// fallback). Returns true if anything changed (caller re-serializes).
	bool ApplyImportedMaterial(
		const Ref<MaterialAsset>& materialAsset,
		const ImportedMaterialSource& source,
		const std::filesystem::path& sourceFileDirectory,
		const std::unordered_map<std::string, std::filesystem::path>& textureFilenameIndex);

	// Loads the existing deterministic MaterialAsset for this slot if one is
	// already registered (importing its registry entry first if needed),
	// applying the backend's data onto it; or creates a brand-new one,
	// seeded entirely from `source`. Either way returns a valid
	// MaterialAsset (never null) with an up-to-date registry entry.
	Ref<MaterialAsset> LoadOrCreateImportedMaterial(
		const ImportedMaterialSource& source,
		uint32_t materialIndex,
		const std::string& meshSourceName,
		const std::filesystem::path& sourceFileDirectory,
		const std::unordered_map<std::string, std::filesystem::path>& textureFilenameIndex);

	// One LoadOrCreateImportedMaterial call per material slot `imported`
	// needs (padding the slot count up to the highest Submesh::MaterialIndex
	// first, same as the per-file import path) -- the simplified version of
	// that path's own per-slot loop, without MeshSourceProperties' per-mesh
	// material-slot/submesh override support (a USD scene importer has no
	// such property file to read overrides from). Used by UsdSceneImporter,
	// one call per extracted mesh/prototype, since that orchestration is not
	// itself exposed by MeshAsset.cpp.
	std::vector<Ref<MaterialAsset>> ResolveImportedMeshMaterials(
		const std::string& meshSourceName,
		const std::filesystem::path& sourceFileDirectory,
		ImportedMeshGeometry& imported);
}
