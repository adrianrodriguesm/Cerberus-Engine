#pragma once
#include <unordered_map>
#include "Asset/AssetTypes.h"
namespace cerberus
{
	inline static std::unordered_map<std::string, AssetType> s_AssetExtensionMap =
	{
		// Cerberus types
		{ ".cscene", AssetType::Scene },
		{ ".cmesh", AssetType::Mesh },
		{ ".cmaterial", AssetType::Material },
		{ ".cinstances", AssetType::InstanceBatch },
		// Identity/dedup key for a MeshSource extracted from one prim/
		// prototype subtree of a larger USD scene import (UsdSceneImporter) --
		// not independently reloadable without re-running that import; see
		// UsdSceneImporter.cpp's own header comment.
		{ ".usdmesh", AssetType::MeshSource },
		// Meshes
		{ ".fbx", AssetType::MeshSource },
		{ ".gltf", AssetType::MeshSource },
		{ ".glb", AssetType::MeshSource },
		{ ".obj", AssetType::MeshSource },
		{ ".ply", AssetType::MeshSource },
		// USD -- single-mesh import only; a multi-object/scene stage is
		// refused by UsdGeometryImporterBackend itself, not here.
		{ ".usd", AssetType::MeshSource },
		{ ".usda", AssetType::MeshSource },
		{ ".usdc", AssetType::MeshSource },
		{ ".usdz", AssetType::MeshSource },
		// Textures
		{ ".png", AssetType::Texture },
		{ ".jpg", AssetType::Texture },
		{ ".jpeg", AssetType::Texture },
		{ ".dds", AssetType::Texture },
		// TIFF/EXR source assets (e.g. Jungle Ruins' baseColor/normal/roughness
		// maps) are ordinary material textures, not environment maps -- routed
		// through TextureAsset like PNG/JPG/DDS, not EnvMap like .hdr.
		{ ".tif", AssetType::Texture },
		{ ".tiff", AssetType::Texture },
		{ ".exr", AssetType::Texture },
		{ ".hdr", AssetType::EnvMap },
	};
}
