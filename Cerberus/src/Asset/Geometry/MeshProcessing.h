#pragma once
#include "Asset/Geometry/ImportedMeshGeometry.h"
#include "Asset/Geometry/ProcessedMeshGeometry.h"

namespace cerberus
{
	// Returns an empty result if any nonempty submesh fails. Never publish partial geometry.
	[[nodiscard]] ProcessedMeshGeometry BuildProcessedGeometry(ImportedMeshGeometry&& imported, std::vector<Ref<MaterialAsset>>&& resolvedMaterials);
}
