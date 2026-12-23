#include "pch.h"
#include "UsdSceneImporter.h"
#include "UsdPluginRegistration.h"

#include "Asset/Geometry/Importers/UsdGeometryReader.h"
#include "Asset/AssetNaming.h"
#include "Asset/Geometry/MeshImportCommon.h"
#include "Asset/Geometry/NativeMeshFile.h"
#include "Utils/FileSystem.h"
#include "Asset/Assets/MeshAsset.h"
#include "Asset/Assets/InstanceBatchAsset.h"
#include "Asset/AssetManager.h"
#include "Asset/AssetImporter.h"
#include "Math/Matrix.h"
#include "Scene/Scene.h"
#include "Scene/Entity.h"

#include <pxr/pxr.h>
#include <pxr/base/tf/errorMark.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/quath.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdLux/distantLight.h>
#include <pxr/usd/usdLux/domeLight.h>
#include <pxr/usd/usdLux/boundableLightBase.h>
#include <pxr/usd/usdLux/nonboundableLightBase.h>

#include <chrono>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace cerberus
{
	namespace
	{
		constexpr size_t MaxGeneratedAssetNameLength = 100;

		// Sanitizes a USD prim path into a filesystem- and asset-name-safe
		// string, e.g. "/World/Props/Tree_01" -> "World_Props_Tree_01".
		std::string SanitizePrimPathName(const pxr::SdfPath& path)
		{
			std::string name = path.GetString();
			for (char& c : name)
			{
				if (c == '/' || c == '\\' || c == ':' || c == '.')
				{
					c = '_';
				}
			}
			if (!name.empty() && name.front() == '_')
			{
				name.erase(name.begin());
			}
			return name.empty() ? "Prim" : name;
		}

		void SetLocalTransform(Entity entity, const glm::mat4& localTransform)
		{
			glm::vec3 translation, rotationRadians, scale;
			math::DecomposeTransform(localTransform, translation, rotationRadians, scale);
			auto& transformComponent = entity.GetComponent<TransformComponent>();
			// DecomposeTransform returns radians; TransformComponent::SetRotation
			// expects degrees -- same conversion Scene.cpp's own reparenting
			// helpers already apply.
			transformComponent.SetTranslation(translation);
			transformComponent.SetRotation(glm::degrees(rotationRadians));
			transformComponent.SetScale(scale);
		}

		// Walks subtreeRoot's own descendants (subtreeRoot included) and
		// imports every Mesh prim found into one combined ImportedMeshGeometry.
		// includeSubtreeRootTransform selects which USD local space the
		// result is baked relative to:
		//  - false (standalone mesh entities): relative to subtreeRoot's own
		//    world transform, excluding it -- correct because the caller
		//    already gives subtreeRoot its own ECS TransformComponent, so
		//    baking the same transform into the vertex data too would apply
		//    it twice.
		//  - true (instance/PointInstancer prototypes): relative to
		//    subtreeRoot's PARENT, including subtreeRoot's own authored
		//    transform. A prototype has no ECS entity/TransformComponent of
		//    its own -- only the per-instance position/orientation/scale is
		//    ever applied to it -- so the prototype root's own transform has
		//    to be baked into the geometry or it is silently lost. This
		//    matches USD's own documented default for PointInstancer
		//    (UsdGeomPointInstancer::IncludeProtoXform) and is the correct
		//    behavior for native instancing's prototype prims too.
		bool ImportMeshSubtree(const pxr::UsdPrim& subtreeRoot, pxr::UsdGeomXformCache& xformCache,
			pxr::UsdShadeMaterialBindingAPI::BindingsCache& bindingsCache,
			pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache& collectionCache,
			ImportedMeshGeometry& outGeometry, bool includeSubtreeRootTransform)
		{
			UsdMaterialSlotMap materialSlotByKey;
			outGeometry.Materials.emplace_back();
			materialSlotByKey[""] = 0;

			const glm::mat4 rootWorldInverse = glm::inverse(Mat4FromGfMatrix4d(includeSubtreeRootTransform
				? xformCache.GetParentToWorldTransform(subtreeRoot)
				: xformCache.GetLocalToWorldTransform(subtreeRoot)));

			for (pxr::UsdPrim prim : pxr::UsdPrimRange(subtreeRoot))
			{
				if (!prim.IsA<pxr::UsdGeomMesh>())
				{
					continue;
				}

				const glm::mat4 localToSubtreeRoot = rootWorldInverse * Mat4FromGfMatrix4d(xformCache.GetLocalToWorldTransform(prim));

				const pxr::UsdPrim boundMaterialPrim = pxr::UsdShadeMaterialBindingAPI(prim).ComputeBoundMaterial(&bindingsCache, &collectionCache).GetPrim();
				const uint32_t materialIndex = ResolveMeshMaterialSlot(prim, boundMaterialPrim, materialSlotByKey, outGeometry);

				ImportMeshPrim(prim, localToSubtreeRoot, outGeometry, materialIndex);
			}

			return !outGeometry.Submeshes.empty();
		}

		// Builds a Mesh/MeshSource pair for one already-imported geometry unit, registered under
		// Meshes/Imported/<sceneStem>/<entryName>.*. The path is the identity: re-importing the same
		// stage replaces the asset under its existing handle, and the MeshSource persists its processed
		// geometry as a native .usdmesh file, so a saved scene reloads without the USD stage.
		Ref<Mesh> CreateMeshAsset(const std::string& sceneStem, const std::string& entryName,
			const std::filesystem::path& sourceFileDirectory, ImportedMeshGeometry&& imported)
		{
			const std::string meshSourceName = MakeBoundedAssetName(sceneStem + "_" + entryName, MaxGeneratedAssetNameLength);
			const std::string directory = (AssetManager::GetAssetPath() / "Meshes/Imported" / sceneStem).string();

			std::vector<Ref<MaterialAsset>> resolvedMaterials = ResolveImportedMeshMaterials(meshSourceName, sourceFileDirectory, imported);
			const auto path = std::filesystem::path(directory) / (meshSourceName + ".usdmesh");
			const AssetMetadata& existing = AssetManager::GetMetadata(path);
			if (existing.IsValid() && existing.Type != AssetType::MeshSource)
			{
				NV_CORE_ERROR("UsdSceneImporter: incompatible asset at '{}'", path.string());
				return nullptr;
			}

			ProcessedMeshGeometry processed;
			std::string errorMessage;
			if (!NativeMeshFile::Import(FileSystem::ResolveAssetPath(path), std::move(imported), std::move(resolvedMaterials),
										processed, errorMessage))
			{
				AssetImporter::RecordSerializeFailure(path.string() + ": " + errorMessage);
				return nullptr;
			}

			// The binary now exists. Register that exact path rather than allocating a numbered filename.
			const AssetHandle handle = AssetManager::ImportAsset(path);
			Ref<MeshSource> meshSource = AssetManager::OverrideAsset<MeshSource>(handle, std::move(processed));
			if (!meshSource)
			{
				return nullptr;
			}
			Ref<Mesh> mesh = AssetManager::CreateOrReplaceAsset<Mesh>(meshSourceName + ".cmesh", directory, meshSource);
			return mesh;
		}

		struct LightImportCounts
		{
			uint32_t DirectionalLights = 0;
			uint32_t SkyLights = 0;
			uint32_t UnsupportedLights = 0;
			uint32_t Cameras = 0;
		};

		// UsdPreviewSurface-style exposure convention: displayed intensity is
		// intensity * 2^exposure.
		float ReadEffectiveIntensity(const pxr::UsdLuxLightAPI& lightAPI)
		{
			float intensity = 1.0f;
			lightAPI.GetIntensityAttr().Get(&intensity);
			float exposure = 0.0f;
			lightAPI.GetExposureAttr().Get(&exposure);
			return intensity * std::exp2(exposure);
		}

		void ImportDistantLight(const pxr::UsdPrim& prim, Entity entity, LightImportCounts& counts)
		{
			const pxr::UsdLuxDistantLight light(prim);
			glm::vec3 color(1.0f);
			if (pxr::GfVec3f usdColor; light.GetColorAttr().Get(&usdColor))
			{
				color = { usdColor[0], usdColor[1], usdColor[2] };
			}

			auto& directionalLight = entity.AddComponent<DirectionalLightComponent>();
			directionalLight.Radiance = color;
			directionalLight.Intensity = ReadEffectiveIntensity(pxr::UsdLuxLightAPI(prim));
			counts.DirectionalLights++;
		}

		void ImportDomeLight(const pxr::UsdPrim& prim, Entity entity, LightImportCounts& counts)
		{
			const pxr::UsdLuxDomeLight light(prim);
			pxr::SdfAssetPath texturePath;
			if (!light.GetTextureFileAttr().Get(&texturePath) || texturePath.GetAssetPath().empty())
			{
				// A dome light with no texture (flat/procedural sky color) has
				// no EnvMap to import yet -- counted, not silently dropped.
				counts.UnsupportedLights++;
				return;
			}

			const std::string resolvedPath = texturePath.GetResolvedPath();
			const std::filesystem::path finalPath = resolvedPath.empty() ? texturePath.GetAssetPath() : resolvedPath;
			const AssetHandle environmentHandle = AssetManager::ImportAsset(finalPath);
			if (!environmentHandle)
			{
				NV_CORE_WARN("UsdSceneImporter: dome light '{0}' texture '{1}' failed to import", prim.GetPath().GetString(), finalPath.string());
				counts.UnsupportedLights++;
				return;
			}

			auto& skyLight = entity.AddComponent<SkyLightComponent>();
			skyLight.EnvironmentHandle = environmentHandle;
			skyLight.Intensity = ReadEffectiveIntensity(pxr::UsdLuxLightAPI(prim));
			counts.SkyLights++;
		}

		// Any other UsdLux light type (point/sphere/spot/rect/disk/geometry)
		// -- no native scene representation exists yet (see
		// docs/tasks/done/T16-usd-import.md: the preserved-light component is a
		// pending design, not implemented in this pass). Counted so the
		// caller can report it rather than silently losing the content.
		bool IsOtherLightPrim(const pxr::UsdPrim& prim)
		{
			const bool isAnyLight = prim.IsA<pxr::UsdLuxBoundableLightBase>() || prim.IsA<pxr::UsdLuxNonboundableLightBase>();
			return isAnyLight && !prim.IsA<pxr::UsdLuxDistantLight>() && !prim.IsA<pxr::UsdLuxDomeLight>();
		}
	}

	UsdSceneImportResult UsdSceneImporter::ImportScene(const std::string& usdFilePath, Scene& targetScene, Entity parentEntity)
	{
		const auto importStartTime = std::chrono::steady_clock::now();
		const uint32_t serializeFailuresBefore = AssetImporter::GetSerializeFailureCount();
		UsdSceneImportResult result;

		if (!RegisterUsdPluginsOnce())
		{
			result.FailureReason = "Failed to register OpenUSD plugins";
			NV_CORE_ERROR("UsdSceneImporter: {0}", result.FailureReason);
			return result;
		}

		pxr::TfErrorMark errorMark;
		const pxr::UsdStageRefPtr stage = pxr::UsdStage::Open(usdFilePath);
		if (!stage)
		{
			std::string reason = "failed to open stage";
			for (const pxr::TfError& error : errorMark)
			{
				reason += ": " + error.GetCommentary();
			}
			errorMark.Clear();
			result.FailureReason = reason;
			NV_CORE_ERROR("UsdSceneImporter: failed to load '{0}' ({1})", usdFilePath, reason);
			return result;
		}
		errorMark.Clear();

		const std::filesystem::path stagePath = usdFilePath;
		const std::string sceneStem = stagePath.stem().string();
		const std::filesystem::path sourceFileDirectory = stagePath.parent_path();

		const glm::mat4 correctionTransform = ComputeStageCorrectionTransform(stage);

		Entity stageRootEntity = targetScene.CreateEntity(sceneStem);
		result.EntityCount++;
		result.RootEntity = stageRootEntity;
		if (parentEntity)
		{
			targetScene.ParentEntity(stageRootEntity, parentEntity);
		}
		SetLocalTransform(stageRootEntity, correctionTransform);

		pxr::UsdGeomXformCache xformCache;
		pxr::UsdShadeMaterialBindingAPI::BindingsCache bindingsCache;
		pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache collectionCache;

		// Prototype path -> already-created Mesh asset, shared between native
		// instances and every PointInstancer bucket that targets it -- the
		// one place geometry reuse/dedup for instanced content happens.
		std::unordered_map<std::string, Ref<Mesh>> meshByPrototypePath;
		auto getOrImportPrototypeMesh = [&](const pxr::UsdPrim& prototypePrim) -> Ref<Mesh>
		{
			const std::string prototypePath = prototypePrim.GetPath().GetString();
			const auto existing = meshByPrototypePath.find(prototypePath);
			if (existing != meshByPrototypePath.end())
			{
				return existing->second;
			}

			ImportedMeshGeometry imported;
			if (!ImportMeshSubtree(prototypePrim, xformCache, bindingsCache, collectionCache, imported, /*includeSubtreeRootTransform*/ true))
			{
				NV_CORE_WARN("UsdSceneImporter: prototype '{0}' produced no geometry", prototypePath);
				meshByPrototypePath[prototypePath] = nullptr;
				return nullptr;
			}

			Ref<Mesh> mesh = CreateMeshAsset(sceneStem, SanitizePrimPathName(prototypePrim.GetPath()), sourceFileDirectory, std::move(imported));
			if (!mesh)
			{
				result.FailureReason = "Failed to process USD prototype '" + prototypePath + "'";
				return nullptr;
			}

			result.UniqueMeshCount++;
			meshByPrototypePath[prototypePath] = mesh;
			return mesh;
		};

		// Pre-pass: collect every prim targeted by a PointInstancer's
		// prototypes relationship, across the whole stage -- skipped during
		// the main walk below so a prototype authored as an ordinary
		// (active) sibling prim is not also imported as a second, redundant
		// standalone mesh entity outside its instancer.
		std::unordered_set<std::string> pointInstancerPrototypePaths;
		for (const pxr::UsdPrim& prim : stage->Traverse())
		{
			if (!prim.IsA<pxr::UsdGeomPointInstancer>())
			{
				continue;
			}
			std::vector<pxr::SdfPath> targets;
			pxr::UsdGeomPointInstancer(prim).GetPrototypesRel().GetTargets(&targets);
			for (const pxr::SdfPath& target : targets)
			{
				pointInstancerPrototypePaths.insert(target.GetString());
			}
		}

		// Pre-pass: group native-instance occurrences by shared prototype,
		// across the whole stage -- combined into one InstanceBatchAsset per
		// prototype after the main walk, regardless of where in the original
		// hierarchy each occurrence lived (see this file's own design note:
		// CPU-scalability means batching takes priority over preserving each
		// occurrence's individual hierarchy position).
		std::unordered_map<std::string, std::vector<pxr::UsdPrim>> nativeInstancesByPrototypePath;
		for (const pxr::UsdPrim& prim : stage->Traverse())
		{
			if (!prim.IsInstance())
			{
				continue;
			}
			result.NativeInstanceSourceOccurrenceCount++;
			const pxr::UsdPrim prototype = prim.GetPrototype();
			if (!prototype)
			{
				result.UnresolvedPrototypePrimCount++;
				continue;
			}
			nativeInstancesByPrototypePath[prototype.GetPath().GetString()].push_back(prim);
		}

		LightImportCounts lightCounts;

		// Main hierarchy walk: one Entity per authored Xform/Mesh/Light/
		// Camera prim, preserving USD's own parent/child structure and local
		// transforms. Native-instance prims are skipped here (their children
		// are already hidden by the default traversal predicate; their
		// combined batch is materialized separately below, parented at the
		// stage root). PointInstancer prototype targets are skipped here too
		// (imported once per prototype when the instancer itself is visited).
		std::function<bool(const pxr::UsdPrim&, Entity)> walkPrim = [&](const pxr::UsdPrim& prim, Entity parent)
		{
			for (const pxr::UsdPrim& child : prim.GetChildren())
			{
				if (child.IsInstance())
				{
					continue;
				}
				if (pointInstancerPrototypePaths.find(child.GetPath().GetString()) != pointInstancerPrototypePaths.end())
				{
					continue;
				}

				Entity childEntity = targetScene.CreateEntity(child.GetName().GetString());
				result.EntityCount++;
				targetScene.ParentEntity(childEntity, parent);

				bool resetsXformStack = false;
				const glm::mat4 authoredLocal = Mat4FromGfMatrix4d(xformCache.GetLocalTransformation(child, &resetsXformStack));
				if (resetsXformStack)
				{
					// !resetXformStack! means USD ignores every ancestor's
					// transform when computing this prim's world matrix, as if
					// it were parented directly under the stage root. The
					// engine always composes childWorld = parentWorld * local,
					// so the ECS-local transform has to be solved backwards
					// from that intended world transform instead of being the
					// authored matrix as-is.
					const glm::mat4 desiredWorld = correctionTransform * authoredLocal;
					SetLocalTransform(childEntity, glm::inverse(targetScene.GetWorldSpaceTransform(parent)) * desiredWorld);
				}
				else
				{
					SetLocalTransform(childEntity, authoredLocal);
				}

				if (child.IsA<pxr::UsdGeomPointInstancer>())
				{
					const pxr::UsdGeomPointInstancer instancer(child);
					result.PointInstancerCount++;

					std::vector<pxr::SdfPath> prototypePaths;
					instancer.GetPrototypesRel().GetTargets(&prototypePaths);

					pxr::VtArray<int> protoIndices;
					instancer.GetProtoIndicesAttr().Get(&protoIndices);
					pxr::VtArray<pxr::GfVec3f> positions;
					instancer.GetPositionsAttr().Get(&positions);
					pxr::VtArray<pxr::GfQuath> orientations;
					instancer.GetOrientationsAttr().Get(&orientations);
					pxr::VtArray<pxr::GfVec3f> scales;
					instancer.GetScalesAttr().Get(&scales);
					const std::vector<bool> mask = instancer.ComputeMaskAtTime(pxr::UsdTimeCode::Default());

					result.PointInstancerSourceOccurrenceCount += protoIndices.size();

					std::unordered_map<int, std::vector<InstanceTransform>> transformsByPrototypeIndex;
					for (size_t i = 0; i < protoIndices.size(); i++)
					{
						if (i < mask.size() && !mask[i])
						{
							result.MaskedOutInstanceCount++;
							continue; // invisibleIds/ids-masked instance -- honored, not drawn.
						}
						const int protoIndex = protoIndices[i];
						if (protoIndex < 0 || static_cast<size_t>(protoIndex) >= prototypePaths.size())
						{
							result.InvalidProtoIndexInstanceCount++;
							continue;
						}

						InstanceTransform instanceTransform;
						if (i < positions.size())
						{
							instanceTransform.Position = { positions[i][0], positions[i][1], positions[i][2] };
						}
						if (i < orientations.size())
						{
							const pxr::GfQuath& q = orientations[i];
							instanceTransform.Rotation = glm::quat(static_cast<float>(q.GetReal()),
								static_cast<float>(q.GetImaginary()[0]), static_cast<float>(q.GetImaginary()[1]), static_cast<float>(q.GetImaginary()[2]));
						}
						if (i < scales.size())
						{
							instanceTransform.Scale = { scales[i][0], scales[i][1], scales[i][2] };
						}
						transformsByPrototypeIndex[protoIndex].push_back(instanceTransform);
					}

					for (const auto& [protoIndex, instanceTransforms] : transformsByPrototypeIndex)
					{
						const pxr::UsdPrim prototypePrim = stage->GetPrimAtPath(prototypePaths[protoIndex]);
						if (!prototypePrim)
						{
							result.UnresolvedPrototypePrimCount++;
							continue;
						}
						Ref<Mesh> prototypeMesh = getOrImportPrototypeMesh(prototypePrim);
						if (!result.FailureReason.empty())
						{
							return false;
						}
						if (!prototypeMesh)
						{
							continue;
						}

						const std::string batchName = MakeBoundedAssetName(
							sceneStem + "_" + SanitizePrimPathName(child.GetPath()) + "_" + SanitizePrimPathName(prototypePrim.GetPath()), MaxGeneratedAssetNameLength);
						const std::string batchDirectory = (AssetManager::GetAssetPath() / "InstanceBatches" / sceneStem).string();
						Ref<InstanceBatchAsset> registeredBatch = AssetManager::CreateOrReplaceAsset<InstanceBatchAsset>(
							batchName + ".cinstances", batchDirectory, prototypeMesh->Handle, instanceTransforms);

						Entity batchEntity = targetScene.CreateEntity(batchName);
						result.EntityCount++;
						targetScene.ParentEntity(batchEntity, childEntity);
						batchEntity.AddComponent<InstancedMeshComponent>(registeredBatch->Handle);

						result.InstanceBatchCount++;
						result.TotalBatchedInstanceCount += static_cast<uint32_t>(instanceTransforms.size());
					}
					// PointInstancer prims have no further ordinary children
					// worth walking (prototypes are addressed via the
					// relationship above, and are excluded from this walk).
					continue;
				}

				if (child.IsA<pxr::UsdGeomMesh>())
				{
					ImportedMeshGeometry imported;
					if (ImportMeshSubtree(child, xformCache, bindingsCache, collectionCache, imported, /*includeSubtreeRootTransform*/ false))
					{
						Ref<Mesh> mesh = CreateMeshAsset(sceneStem, SanitizePrimPathName(child.GetPath()), sourceFileDirectory, std::move(imported));
						if (!mesh)
						{
							result.FailureReason = "Failed to process USD mesh '" + child.GetPath().GetString() + "'";
							return false;
						}

						result.UniqueMeshCount++;
						childEntity.AddComponent<MeshComponent>(mesh->Handle);
						result.StandaloneMeshCount++;
					}
				}
				else if (child.IsA<pxr::UsdLuxDistantLight>())
				{
					ImportDistantLight(child, childEntity, lightCounts);
				}
				else if (child.IsA<pxr::UsdLuxDomeLight>())
				{
					ImportDomeLight(child, childEntity, lightCounts);
				}
				else if (child.IsA<pxr::UsdGeomCamera>())
				{
					lightCounts.Cameras++;
				}
				else if (IsOtherLightPrim(child))
				{
					lightCounts.UnsupportedLights++;
				}

				if (!walkPrim(child, childEntity))
				{
					return false;
				}
			}
			return true;
		};
		if (!walkPrim(stage->GetPseudoRoot(), stageRootEntity))
		{
			return result;
		}

		// Native-instance batches, combined per prototype across the whole
		// stage (see the pre-pass comment above), parented directly at the
		// stage root with each instance's raw stage-relative transform --
		// the stage-root entity's own transform already carries the one
		// correction (metersPerUnit/up-axis) every instance needs.
		for (const auto& [prototypePath, instancePrims] : nativeInstancesByPrototypePath)
		{
			const pxr::UsdPrim prototypePrim = instancePrims.front().GetPrototype();
			Ref<Mesh> prototypeMesh = getOrImportPrototypeMesh(prototypePrim);
			if (!result.FailureReason.empty())
			{
				return result;
			}
			if (!prototypeMesh)
			{
				continue;
			}

			std::vector<InstanceTransform> instanceTransforms;
			instanceTransforms.reserve(instancePrims.size());
			for (const pxr::UsdPrim& instancePrim : instancePrims)
			{
				const glm::mat4 instanceTransform = Mat4FromGfMatrix4d(xformCache.GetLocalToWorldTransform(instancePrim));
				glm::vec3 translation, rotationRadians, scale;
				math::DecomposeTransform(instanceTransform, translation, rotationRadians, scale);

				InstanceTransform entry;
				entry.Position = translation;
				entry.Rotation = glm::quat(rotationRadians);
				entry.Scale = scale;
				instanceTransforms.push_back(entry);
			}

			const std::string batchName = MakeBoundedAssetName(
				sceneStem + "_NativeInstances_" + SanitizePrimPathName(pxr::SdfPath(prototypePath)), MaxGeneratedAssetNameLength);
			const std::string batchDirectory = (AssetManager::GetAssetPath() / "InstanceBatches" / sceneStem).string();
			Ref<InstanceBatchAsset> registeredBatch = AssetManager::CreateOrReplaceAsset<InstanceBatchAsset>(
				batchName + ".cinstances", batchDirectory, prototypeMesh->Handle, instanceTransforms);

			Entity batchEntity = targetScene.CreateEntity(batchName);
			result.EntityCount++;
			targetScene.ParentEntity(batchEntity, stageRootEntity);
			batchEntity.AddComponent<InstancedMeshComponent>(registeredBatch->Handle);

			result.InstanceBatchCount++;
			result.TotalBatchedInstanceCount += static_cast<uint32_t>(instanceTransforms.size());
		}

		result.DirectionalLightCount = lightCounts.DirectionalLights;
		result.SkyLightCount = lightCounts.SkyLights;
		result.UnsupportedLightCount = lightCounts.UnsupportedLights;
		result.CameraCount = lightCounts.Cameras;
		result.Succeeded = true;
		result.ImportSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - importStartTime).count();

		// meshByPrototypePath holds every distinct prototype path this import
		// ever tried to resolve (native + PointInstancer targets, pre-pass-wide),
		// memoized to a null Mesh exactly when ImportMeshSubtree found no Mesh
		// prim in that prototype's subtree -- the one place "this prototype's
		// every occurrence was dropped" is known, so it is counted here instead
		// of only being visible as a scattered per-prototype warning.
		for (const auto& [prototypePath, mesh] : meshByPrototypePath)
		{
			if (mesh)
			{
				result.PrototypesImportedCount++;
			}
			else
			{
				result.PrototypesFailedNoGeometryCount++;
			}
		}

		NV_CORE_INFO("UsdSceneImporter: '{0}' entities={1} uniqueMeshes={2} standaloneMeshes={3} instanceBatches={4} totalBatchedInstances={5} "
			"directionalLights={6} skyLights={7} unsupportedLights={8} cameras={9} ({10:.3f}s)",
			usdFilePath, result.EntityCount, result.UniqueMeshCount, result.StandaloneMeshCount, result.InstanceBatchCount,
			result.TotalBatchedInstanceCount, result.DirectionalLightCount, result.SkyLightCount, result.UnsupportedLightCount,
			result.CameraCount, result.ImportSeconds);

		// Aggregated pipeline trace (source -> imported), one block instead of
		// a per-occurrence log -- lets a silently-partial import be diagnosed
		// by comparing these counts against the USD Stage Inspector's own
		// source-side counts for the same stage.
		NV_CORE_INFO("UsdSceneImporter: '{0}' pipeline trace: "
			"pointInstancers={1} pointInstancerSourceOccurrences={2} maskedOut={3} invalidProtoIndex={4} "
			"nativeInstanceSourceOccurrences={5} unresolvedPrototypePrims={6} prototypesImported={7} prototypesFailedNoGeometry={8}",
			usdFilePath, result.PointInstancerCount, result.PointInstancerSourceOccurrenceCount, result.MaskedOutInstanceCount,
			result.InvalidProtoIndexInstanceCount, result.NativeInstanceSourceOccurrenceCount, result.UnresolvedPrototypePrimCount,
			result.PrototypesImportedCount, result.PrototypesFailedNoGeometryCount);

		const uint32_t serializeFailures = AssetImporter::GetSerializeFailureCount() - serializeFailuresBefore;
		if (serializeFailures > 0)
		{
			std::string examples;
			for (const std::string& example : AssetImporter::GetSerializeFailureExamples())
			{
				examples += (examples.empty() ? " e.g. " : "; ") + example;
			}
			result.Succeeded = false;
			result.FailureReason = std::to_string(serializeFailures) + " generated asset file(s) could not be written to disk" + examples;
			NV_CORE_ERROR("UsdSceneImporter: '{0}' import incomplete: {1}", usdFilePath, result.FailureReason);
		}

		return result;
	}
}
