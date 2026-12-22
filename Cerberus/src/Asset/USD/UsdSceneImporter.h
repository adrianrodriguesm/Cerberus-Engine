#pragma once

#include <cstdint>
#include <string>

#include "Scene/Entity.h"

// Imports USD scene hierarchy, geometry, instance batches, materials and supported lights.
namespace cerberus
{

	// Import output counts, not rendering statistics.
	struct UsdSceneImportResult
	{
		bool Succeeded = false;
		std::string FailureReason; // only meaningful when Succeeded is false

		// On a late failure the caller can destroy this root to remove the partial scene.
		Entity RootEntity;

		uint32_t EntityCount = 0;       // every Entity created by this call (hierarchy nodes, batch entities, light entities).
		uint32_t UniqueMeshCount = 0;   // distinct Mesh/MeshSource assets created (standalone meshes + prototypes), never per-occurrence.
		uint32_t StandaloneMeshCount = 0; // MeshComponent entities (non-instanced occurrences).
		uint32_t InstanceBatchCount = 0;  // InstancedMeshComponent entities (one per native-instance prototype or PointInstancer/prototype bucket).
		uint32_t TotalBatchedInstanceCount = 0; // sum of every InstanceBatchAsset's instance count.
		uint32_t DirectionalLightCount = 0;
		uint32_t SkyLightCount = 0;

		// Source-to-import counters for comparing against UsdStageInspector.
		uint32_t PointInstancerCount = 0; // PointInstancer prims visited by the main hierarchy walk.
		uint64_t PointInstancerSourceOccurrenceCount = 0; // sum of protoIndices.size() across those, before masking.
		uint64_t MaskedOutInstanceCount = 0; // mask[i] == false (invisibleIds) -- honored, not a failure.
		uint64_t InvalidProtoIndexInstanceCount = 0; // protoIndices value out of range for its prototypes relationship.
		uint32_t UnresolvedPrototypePrimCount = 0; // prototype path did not resolve to a prim (PointInstancer + native, combined).
		uint32_t PrototypesImportedCount = 0; // distinct prototypes that produced at least one Mesh (== UniqueMeshCount's instanced share).
		uint32_t PrototypesFailedNoGeometryCount = 0; // distinct prototypes whose subtree had no Mesh prim at all -- every occurrence of these is dropped.
		uint64_t NativeInstanceSourceOccurrenceCount = 0; // prim.IsInstance() occurrences found on the stage, before prototype resolution.

		// Unsupported lights and cameras are counted but not imported.
		uint32_t UnsupportedLightCount = 0;
		uint32_t CameraCount = 0;

		double ImportSeconds = 0.0;
	};

	class UsdSceneImporter
	{
	public:
		// Imports a composed stage under parentEntity, or at the scene root if invalid.
		// Geometry is shared per prototype; batches group native instances or PointInstancer/prototype pairs.
		static UsdSceneImportResult ImportScene(const std::string& usdFilePath, Scene& targetScene, Entity parentEntity);
	};
}
