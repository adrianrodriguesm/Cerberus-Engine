#pragma once
#include "Asset/Geometry/ImportedMeshGeometry.h"
#include "Asset/Geometry/ProcessedMeshGeometry.h"

namespace cerberus
{
	// The only place meshlet generation (BuildMeshletsForSubmesh) is invoked
	// from the import path, and the only producer of a freshly-built
	// ProcessedMeshGeometry. Always runs it, for every submesh,
	// unconditionally -- callers never need to check "did this already
	// happen", because this is the one place it does. Materials are already
	// resolved engine assets by the time this runs (MeshImportCommon's job,
	// a separate concern from geometry processing).
	ProcessedMeshGeometry BuildProcessedGeometry(ImportedMeshGeometry&& imported, std::vector<Ref<MaterialAsset>>&& resolvedMaterials);
}
