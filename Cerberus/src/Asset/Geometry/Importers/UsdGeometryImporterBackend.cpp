#include "pch.h"
#include "UsdGeometryImporterBackend.h"
#include "UsdGeometryReader.h"
#include "Asset/USD/UsdPluginRegistration.h"

#include <pxr/pxr.h>
#include <pxr/base/tf/errorMark.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>

#include <unordered_map>

namespace cerberus
{
	namespace
	{
		struct StageContentSurvey
		{
			std::vector<pxr::UsdPrim> MeshPrims;
			// Only instancing disqualifies a stage: MeshSource has no concept
			// of it, so flattening a PointInstancer/native instance into
			// plain geometry would silently throw away what the stage
			// actually describes. A Camera or Light alongside the mesh does
			// NOT disqualify it -- a DCC-exported single asset routinely
			// ships a turntable camera/light with it, and the existing
			// Assimp path already imports FBX/glTF files with cameras/lights
			// in them by simply ignoring that content, never refusing the
			// import; USD gets the same treatment for consistency.
			bool HasSceneLevelContent = false;
			std::string SceneLevelContentReason;
		};

		StageContentSurvey SurveyStageContent(const pxr::UsdStageRefPtr& stage)
		{
			StageContentSurvey survey;
			for (pxr::UsdPrim prim : stage->Traverse())
			{
				if (prim.IsA<pxr::UsdGeomMesh>())
				{
					survey.MeshPrims.push_back(prim);
					continue;
				}
				if (prim.IsA<pxr::UsdGeomPointInstancer>())
				{
					survey.HasSceneLevelContent = true;
					survey.SceneLevelContentReason = "a PointInstancer (" + prim.GetPath().GetString() + ")";
				}
				else if (prim.IsInstance())
				{
					survey.HasSceneLevelContent = true;
					survey.SceneLevelContentReason = "a native-instanced prim (" + prim.GetPath().GetString() + ")";
				}
			}
			return survey;
		}
	}

	bool UsdGeometryImporterBackend::Import(const std::filesystem::path& filepath, bool optimizeMeshes, ImportedMeshGeometry& outGeometry)
	{
		(void)optimizeMeshes; // No multi-mesh merge concept for USD import; every Mesh prim is its own submesh, matching aiProcess_OptimizeMeshes off.

		if (!RegisterUsdPluginsOnce())
		{
			NV_CORE_ERROR("Failed to register OpenUSD plugins; cannot import '{0}'", filepath.string());
			return false;
		}

		pxr::TfErrorMark errorMark;
		const pxr::UsdStageRefPtr stage = pxr::UsdStage::Open(filepath.string());
		if (!stage)
		{
			std::string reason = "failed to open stage";
			for (const pxr::TfError& error : errorMark)
			{
				reason += ": " + error.GetCommentary();
			}
			errorMark.Clear();
			NV_CORE_ERROR("Failed to load USD file: {0} ({1})", filepath.string(), reason);
			return false;
		}
		errorMark.Clear();

		const StageContentSurvey survey = SurveyStageContent(stage);
		if (survey.HasSceneLevelContent)
		{
			NV_CORE_ERROR("'{0}' is a complete USD scene, not a single importable mesh (contains {1}) -- "
				"use the USD Stage Inspector to see what it contains, or import it as a full scene instead.",
				filepath.string(), survey.SceneLevelContentReason);
			return false;
		}
		if (survey.MeshPrims.empty())
		{
			NV_CORE_ERROR("'{0}' contains no Mesh prims", filepath.string());
			return false;
		}

		const glm::mat4 correctionTransform = ComputeStageCorrectionTransform(stage);
		pxr::UsdGeomXformCache xformCache;

		pxr::UsdShadeMaterialBindingAPI::BindingsCache bindingsCache;
		pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache collectionCache;
		std::unordered_map<std::string, uint32_t> materialSlotByPath;
		// Slot 0 always exists, matching AssimpGeometryImporterBackend's own
		// "at least one material slot" guarantee -- used by any mesh with no
		// bound material.
		outGeometry.Materials.emplace_back();
		materialSlotByPath[""] = 0;

		for (const pxr::UsdPrim& meshPrim : survey.MeshPrims)
		{
			const glm::mat4 worldTransform = correctionTransform * Mat4FromGfMatrix4d(xformCache.GetLocalToWorldTransform(meshPrim));

			uint32_t materialIndex = 0;
			if (const pxr::UsdPrim boundMaterialPrim = pxr::UsdShadeMaterialBindingAPI(meshPrim).ComputeBoundMaterial(&bindingsCache, &collectionCache).GetPrim())
			{
				const std::string materialPath = boundMaterialPrim.GetPath().GetString();
				const auto existingSlot = materialSlotByPath.find(materialPath);
				if (existingSlot != materialSlotByPath.end())
				{
					materialIndex = existingSlot->second;
				}
				else
				{
					materialIndex = static_cast<uint32_t>(outGeometry.Materials.size());
					materialSlotByPath[materialPath] = materialIndex;
					outGeometry.Materials.push_back(ReadUsdPreviewSurfaceMaterial(pxr::UsdShadeMaterial(boundMaterialPrim)));
				}
			}

			ImportMeshPrim(meshPrim, worldTransform, outGeometry, materialIndex);
		}

		if (outGeometry.Submeshes.empty())
		{
			NV_CORE_ERROR("'{0}' has Mesh prims but none produced any geometry (missing points/faceVertexCounts?)", filepath.string());
			return false;
		}

		NV_CORE_TRACE("{0}: submeshes={1} vertices={2} indices={3}",
			filepath.string(), outGeometry.Submeshes.size(), outGeometry.Vertices.size(), outGeometry.Indices.size());
		return true;
	}

	bool UsdGeometryImporterBackend::IsCompleteScene(const std::filesystem::path& filepath)
	{
		if (!RegisterUsdPluginsOnce())
		{
			return false;
		}

		pxr::TfErrorMark errorMark;
		const pxr::UsdStageRefPtr stage = pxr::UsdStage::Open(filepath.string());
		errorMark.Clear();
		if (!stage)
		{
			return false;
		}

		return SurveyStageContent(stage).HasSceneLevelContent;
	}
}
