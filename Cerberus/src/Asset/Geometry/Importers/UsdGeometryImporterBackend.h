#pragma once
#include "Asset/Geometry/GeometryImporterBackend.h"

namespace cerberus
{
	// Imports non-instanced USD stages as MeshSource geometry, baking stage units and up-axis.
	// Instanced stages must use UsdSceneImporter.
	class UsdGeometryImporterBackend final : public GeometryImporterBackend
	{
	public:
		bool Import(const std::filesystem::path& filepath, bool optimizeMeshes, ImportedMeshGeometry& outGeometry) override;

		// Returns true for native instancing or PointInstancers; false if the stage cannot open.
		static bool IsCompleteScene(const std::filesystem::path& filepath);
	};
}
