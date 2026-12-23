#pragma once
#include "Asset/Geometry/ImportedMeshGeometry.h"
#include "Asset/Geometry/ProcessedMeshGeometry.h"

namespace cerberus
{
	struct ClusterHierarchyBuildSettings;

	// Consumes base geometry and one decoded hierarchy per submesh. Flat meshlet tables must be empty.
	// Returns an empty result on failure without rebuilding or publishing partial geometry.
	[[nodiscard]] ProcessedMeshGeometry PrepareGeometryFromHierarchies(ProcessedMeshGeometry&& decoded,
																	 const ClusterHierarchyBuildSettings& settings);

	// Returns an empty result if any nonempty submesh fails. Never publish partial geometry.
	// Native writers can retain the original triangle order until serialization completes.
	[[nodiscard]] ProcessedMeshGeometry BuildProcessedGeometry(ImportedMeshGeometry&& imported, std::vector<Ref<MaterialAsset>>&& resolvedMaterials,
															 std::vector<MeshTriangleIndices>* sourceTriangles = nullptr);
}
