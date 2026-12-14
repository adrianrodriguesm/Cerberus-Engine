#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Read-only USD stage statistics. Does not create assets or GPU resources.
namespace cerberus
{
	// Material statistics are deduplicated by bound material.
	struct UsdMaterialStats
	{
		uint64_t UniqueMaterialCount = 0;
		uint64_t UniqueTextureReferenceCount = 0;

		// Counts resolved surface shader IDs per bound material.
		std::unordered_map<std::string, uint64_t> ShaderIdOccurrences;

		// UsdShadeMaterial::ComputeSurfaceSource's render-context argument that
		// actually resolved (default/mtlx/karma/...) -> occurrence count.
		std::unordered_map<std::string, uint64_t> RenderContextOccurrences;
	};

	struct UsdInspectionReport
	{
		bool Succeeded = false;
		std::string FailureReason; // only meaningful when Succeeded is false

		// Unique geometry, deduplicated by mesh prim path across prototype walks.
		uint64_t UniqueMeshCount = 0;
		uint64_t UniqueVertexCount = 0;
		uint64_t UniquePolygonCount = 0; // as-authored face count, before triangulation
		uint64_t UniqueTriangleCountEstimate = 0; // sum of max(0, faceVertexCount - 2) per face

		// Geometry counts expanded across all instance occurrences.
		uint64_t TotalInstancedVertexCount = 0;
		uint64_t TotalInstancedTriangleCountEstimate = 0;
		// Number of mesh occurrences, not unique allocations.
		uint64_t TotalInstancedMeshOccurrenceCount = 0;

		uint64_t NativeInstanceOccurrenceCount = 0;
		uint64_t UniqueNativePrototypeCount = 0; // UsdStage::GetPrototypes().size() -- unique prototypes, NOT an instance count
		uint64_t PointInstancerCount = 0;
		uint64_t PointInstancerTotalOccurrenceCount = 0; // sum of every instancer's protoIndices array length -- this one IS a valid occurrence count
		uint64_t UniquePrototypeCountGlobal = 0; // union of GetPrototypes() and every PointInstancer's prototype targets
		bool AnyInstancerAttributeTimeVarying = false;

		// Estimated engine footprint, not measured allocations.
		uint64_t EstimatedVertexBufferBytes = 0; // from the unique totals
		uint64_t EstimatedIndexBufferBytes = 0; // from the unique totals
		uint64_t EstimatedGpuInstanceDataBytes = 0; // from the total instanced count
		// Triangle-capacity lower bound; the meshlet vertex limit can require more.
		uint64_t MeshletCountTriangleCapacityLowerBound = 0;
		uint64_t MeshletStorageBytesTriangleCapacityLowerBound = 0; // derived from the lower bound above

		UsdMaterialStats Materials;

		// Composition errors/warnings raised during UsdStage::Open, plus any
		// shader texture-input asset path that failed to resolve.
		std::vector<std::string> UnresolvedReferenceMessages;

		// Occurrence counts by unsupported schema type.
		std::unordered_map<std::string, uint64_t> UnsupportedSchemaOccurrences;

		// Cost of the inspection itself, not of anything it would import.
		double StageOpenSeconds = 0.0;
		double TraversalSeconds = 0.0;
		// Process working-set delta across the whole inspection, as a coarse,
		// honestly-labeled proxy -- not an exact USD-only allocation count.
		int64_t ProcessWorkingSetDeltaBytes = 0;

		std::string ToReportString() const;
	};

	class UsdStageInspector
	{
	public:
		// Opens a USD stage read-only; does not import geometry or allocate GPU resources.
		static UsdInspectionReport Inspect(const std::string& usdFilePath);
	};
}
