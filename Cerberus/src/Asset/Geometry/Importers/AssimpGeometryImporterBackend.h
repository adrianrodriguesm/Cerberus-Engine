#pragma once
#include "Asset/Geometry/GeometryImporterBackend.h"

namespace cerberus
{
	// Today's .fbx/.gltf/.glb/.obj/.ply import path, extracted unchanged
	// from MeshSource's old constructor (T17): reads geometry via Assimp,
	// bakes per-submesh node transforms (including the FBX unit-scale
	// correction), and classifies each aiMaterial into an
	// ImportedMaterialSource. Produces an ImportedMeshGeometry only --
	// never runs meshlet generation (BuildProcessedGeometry's job) and
	// never touches MaterialAsset/AssetManager (MeshImportCommon's job).
	class AssimpGeometryImporterBackend final : public GeometryImporterBackend
	{
	public:
		bool Import(const std::filesystem::path& filepath, bool optimizeMeshes, ImportedMeshGeometry& outGeometry) override;
	};
}
