#include "pch.h"
#include "UsdStageInspector.h"
#include "UsdPluginRegistration.h"

#include <Psapi.h>

#include <pxr/pxr.h>
#include <pxr/base/tf/errorMark.h>
#include <pxr/base/vt/array.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/valueTypeName.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/relationship.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/xformable.h>
#include <pxr/usd/usdGeom/scope.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/shader.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdShade/input.h>
#include <pxr/usd/usdShade/output.h>
#include <pxr/usd/usdShade/tokens.h>
#include <pxr/usd/usdLux/lightAPI.h>

#include "Renderer/Scene/GeometryPool.h"
#include "Renderer/Scene/RenderScene.h"
#include "Asset/MeshletData.h"

#include <chrono>
#include <filesystem>
#include <sstream>
#include <unordered_set>

namespace cerberus
{
	namespace
	{
		// RenderScene::InstanceBufferFrameCount (RenderScene.h) is private --
		// this mirrors its value (confirmed by reading RenderScene.h directly,
		// not assumed) rather than exposing it, since CLAUDE.md keeps this
		// task's scope out of the renderer/RenderScene itself.
		constexpr uint32_t kInstanceBufferFrameCountForReporting = 3u;

		// One mesh's own, non-propagated geometry (read once per unique mesh path).
		struct MeshStats
		{
			uint64_t VertexCount = 0;
			uint64_t PolygonCount = 0;
			uint64_t TriangleCountEstimate = 0;
		};

		// One occurrence's propagated contribution: a plain mesh contributes
		// itself with multiplicity 1; a native-instance occurrence or
		// PointInstancer occurrence contributes its resolved prototype's own
		// SubtreeStats, scaled by however many times that prototype occurs.
		// MeshOccurrenceCount is the quantity GPUInstanceData scales with --
		// never the vertex/triangle counts, which only size vertex/index
		// buffers.
		struct SubtreeStats
		{
			uint64_t VertexCount = 0;
			uint64_t TriangleCountEstimate = 0;
			uint64_t MeshOccurrenceCount = 0;
		};

		// Bookkeeping shared across the whole inspection: the global unique-
		// mesh dedup set (fed straight into the report), the per-prototype
		// memo map (docs/tasks/done/T16-usd-import.md Step 1b's algorithm, step 2
		// -- every distinct prototype subtree walked exactly once regardless
		// of how many places reference it), and the material-binding caches
		// UsdShadeMaterialBindingAPI::ComputeBoundMaterial's own docs
		// recommend when resolving bindings for many prims.
		struct InspectionState
		{
			pxr::UsdStageRefPtr Stage;
			UsdInspectionReport* Report = nullptr;

			std::unordered_set<pxr::SdfPath, pxr::SdfPath::Hash> UniqueMeshPaths;
			std::unordered_map<pxr::SdfPath, SubtreeStats, pxr::SdfPath::Hash> PrototypeMemo;
			std::unordered_set<pxr::SdfPath, pxr::SdfPath::Hash> UniquePrototypePaths;

			pxr::UsdShadeMaterialBindingAPI::BindingsCache BindingsCache;
			pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache CollectionCache;
			std::unordered_set<pxr::SdfPath, pxr::SdfPath::Hash> MaterialsSeen;
			std::unordered_set<std::string> TextureReferencesSeen;
		};

		MeshStats MeasureMeshOnce(const pxr::UsdGeomMesh& mesh)
		{
			pxr::VtArray<pxr::GfVec3f> points;
			mesh.GetPointsAttr().Get(&points);

			pxr::VtArray<int> faceVertexCounts;
			mesh.GetFaceVertexCountsAttr().Get(&faceVertexCounts);

			MeshStats stats;
			stats.VertexCount = static_cast<uint64_t>(points.size());
			stats.PolygonCount = static_cast<uint64_t>(faceVertexCounts.size());
			for (int faceVertexCount : faceVertexCounts)
			{
				if (faceVertexCount > 2)
				{
					stats.TriangleCountEstimate += static_cast<uint64_t>(faceVertexCount - 2);
				}
			}
			return stats;
		}

		void RecordUnsupportedSchema(InspectionState& state, const pxr::UsdPrim& prim)
		{
			std::string typeName = prim.GetTypeName().GetString();
			if (typeName.empty())
			{
				typeName = "<untyped>";
			}
			state.Report->UnsupportedSchemaOccurrences[typeName]++;
		}

		// True for a schema this importer already plans to handle, or for a
		// purely structural grouping prim (Scope/Xformable) that carries no
		// payload of its own -- i.e. NOT a candidate for the unsupported-
		// schema histogram, independent of what else the walk does with it.
		bool IsRecognizedSchema(const pxr::UsdPrim& prim)
		{
			return prim.IsA<pxr::UsdGeomMesh>()
				|| prim.IsA<pxr::UsdGeomPointInstancer>()
				|| prim.IsA<pxr::UsdShadeMaterial>()
				|| prim.IsA<pxr::UsdShadeShader>()
				|| prim.IsA<pxr::UsdGeomCamera>()
				|| prim.IsA<pxr::UsdGeomScope>()
				|| prim.IsA<pxr::UsdGeomXformable>()
				|| prim.HasAPI<pxr::UsdLuxLightAPI>();
		}

		// outputs:surface -> "universal"; outputs:<context>:surface -> <context>.
		// Matches UsdShadeMaterial::CreateSurfaceOutput's own naming (material.h):
		// "The returned output will always have the requested renderContext."
		std::string ParseRenderContextFromOutputName(const pxr::TfToken& fullName)
		{
			static const std::string kOutputsPrefix = "outputs:";
			static const std::string kSurfaceSuffix = ":surface";

			std::string name = fullName.GetString();
			if (name.rfind(kOutputsPrefix, 0) == 0)
			{
				name = name.substr(kOutputsPrefix.size());
			}

			if (name == "surface")
			{
				return "universal";
			}
			if (name.size() > kSurfaceSuffix.size() &&
				name.compare(name.size() - kSurfaceSuffix.size(), kSurfaceSuffix.size(), kSurfaceSuffix) == 0)
			{
				return name.substr(0, name.size() - kSurfaceSuffix.size());
			}
			return "universal";
		}

		void RecordTextureReference(InspectionState& state, const pxr::SdfAssetPath& assetPath)
		{
			std::string resolved = assetPath.GetResolvedPath();
			const bool failedToResolve = resolved.empty() && !assetPath.GetAssetPath().empty();
			if (resolved.empty())
			{
				resolved = assetPath.GetAssetPath();
			}
			if (resolved.empty())
			{
				return;
			}

			if (state.TextureReferencesSeen.insert(resolved).second)
			{
				state.Report->Materials.UniqueTextureReferenceCount++;
			}
			if (failedToResolve)
			{
				state.Report->UnresolvedReferenceMessages.push_back(
					"Shader texture input asset path did not resolve: " + assetPath.GetAssetPath());
			}
		}

		// Every UsdShadeShader anywhere under materialPrim's own subtree --
		// in practice a material's whole shading network lives there -- and
		// every one of its Asset/AssetArray-typed inputs. Simpler than
		// walking the connection graph from the resolved surface shader, and
		// still faithful to the brief's "all UsdShadeShader ... inputs".
		void CollectTextureReferences(InspectionState& state, const pxr::UsdPrim& materialPrim)
		{
			for (const pxr::UsdPrim& descendant : pxr::UsdPrimRange(materialPrim))
			{
				if (!descendant.IsA<pxr::UsdShadeShader>())
				{
					continue;
				}

				const pxr::UsdShadeShader shader(descendant);
				for (const pxr::UsdShadeInput& input : shader.GetInputs())
				{
					const pxr::SdfValueTypeName typeName = input.GetTypeName();
					if (typeName == pxr::SdfValueTypeNames->Asset)
					{
						pxr::SdfAssetPath assetPath;
						if (input.Get(&assetPath))
						{
							RecordTextureReference(state, assetPath);
						}
					}
					else if (typeName == pxr::SdfValueTypeNames->AssetArray)
					{
						pxr::VtArray<pxr::SdfAssetPath> assetPaths;
						if (input.Get(&assetPaths))
						{
							for (const pxr::SdfAssetPath& assetPath : assetPaths)
							{
								RecordTextureReference(state, assetPath);
							}
						}
					}
				}
			}
		}

		// Resolves meshPrim's bound material (if any) and, the first time
		// that specific material prim is seen anywhere in the inspection,
		// records its shader-id/render-context histograms and texture
		// references. A binding authored once on a prototype applies to
		// every occurrence, so this must only run per unique mesh, never
		// per occurrence -- the caller (WalkRange) already guarantees that.
		void InspectMaterialBindingOnce(InspectionState& state, const pxr::UsdPrim& meshPrim)
		{
			const pxr::UsdShadeMaterial boundMaterial = pxr::UsdShadeMaterialBindingAPI(meshPrim)
				.ComputeBoundMaterial(&state.BindingsCache, &state.CollectionCache);
			if (!boundMaterial)
			{
				return;
			}

			if (!state.MaterialsSeen.insert(boundMaterial.GetPrim().GetPath()).second)
			{
				return;
			}

			state.Report->Materials.UniqueMaterialCount++;
			CollectTextureReferences(state, boundMaterial.GetPrim());

			bool foundAnySurfaceSource = false;
			for (const pxr::UsdShadeOutput& surfaceOutput : boundMaterial.GetSurfaceOutputs())
			{
				const std::string contextLabel = ParseRenderContextFromOutputName(surfaceOutput.GetFullName());
				const pxr::TfToken contextToken = (contextLabel == "universal")
					? pxr::UsdShadeTokens->universalRenderContext
					: pxr::TfToken(contextLabel);

				const pxr::UsdShadeShader surfaceShader = boundMaterial.ComputeSurfaceSource({ contextToken });
				if (!surfaceShader)
				{
					continue;
				}

				foundAnySurfaceSource = true;
				state.Report->Materials.RenderContextOccurrences[contextLabel]++;

				pxr::TfToken shaderId;
				surfaceShader.GetIdAttr().Get(&shaderId);
				state.Report->Materials.ShaderIdOccurrences[shaderId.IsEmpty() ? std::string("<unknown>") : shaderId.GetString()]++;
			}

			if (!foundAnySurfaceSource)
			{
				state.Report->UnresolvedReferenceMessages.push_back(
					"Material " + boundMaterial.GetPrim().GetPath().GetString() +
					" has no resolvable surface output for any authored render context.");
			}
		}

		SubtreeStats WalkRange(InspectionState& state, pxr::UsdPrimRange range);

		// Memoized per prototype path (docs/tasks/done/T16-usd-import.md Step 1b
		// algorithm, step 2): a prototype referenced from several places
		// (two PointInstancers, or both natively and via a PointInstancer)
		// is only ever walked once.
		SubtreeStats ResolvePrototypeStats(InspectionState& state, const pxr::UsdPrim& prototypeRoot)
		{
			const pxr::SdfPath path = prototypeRoot.GetPath();
			const auto existing = state.PrototypeMemo.find(path);
			if (existing != state.PrototypeMemo.end())
			{
				return existing->second;
			}

			// USD's instancing model forbids a prototype containing itself,
			// directly or indirectly, so this placeholder is defensive only
			// -- it stops a hypothetical cycle from recursing forever
			// instead of relying solely on that guarantee.
			state.PrototypeMemo[path] = SubtreeStats{};
			// UsdPrimDefaultPredicate minus its "not abstract" term: a
			// prototype's root can itself be abstract ("class" is the standard
			// way to author a prototype source that should never appear as
			// ordinary scene content on its own) -- confirmed empirically: the
			// full default predicate excludes an abstract prim even as a
			// range's own start, which silently produced all-zero stats for a
			// class-rooted prototype before this fix. Still respects
			// active/defined/loaded, unlike UsdPrimAllPrimsPredicate, which
			// would also pull in inactive or "over" prims the main walk
			// already (correctly) skips. The main stage walk keeps the
			// unmodified default predicate -- only a prototype's own subtree
			// must always be inspected in full regardless of abstract-ness.
			const SubtreeStats stats = WalkRange(state, pxr::UsdPrimRange(prototypeRoot,
				pxr::UsdPrimIsActive && pxr::UsdPrimIsDefined && pxr::UsdPrimIsLoaded));
			state.PrototypeMemo[path] = stats;
			return stats;
		}

		// Shared by the main stage walk (root range = stage->Traverse()) and
		// every per-prototype walk (root range = UsdPrimRange(prototypeRoot)):
		// visits every prim in range once, folding in every nested native-
		// instance occurrence's and PointInstancer's propagated stats, and
		// feeding newly discovered unique meshes into the global dedup
		// set/report totals. Returns the range's own stats for ONE
		// occurrence of it -- the caller multiplies by however many times
		// that occurrence itself recurs.
		SubtreeStats WalkRange(InspectionState& state, pxr::UsdPrimRange range)
		{
			SubtreeStats ownStats;

			for (auto it = range.begin(); it != range.end(); ++it)
			{
				const pxr::UsdPrim prim = *it;

				if (prim.IsA<pxr::UsdGeomMesh>())
				{
					const MeshStats meshStats = MeasureMeshOnce(pxr::UsdGeomMesh(prim));
					ownStats.VertexCount += meshStats.VertexCount;
					ownStats.TriangleCountEstimate += meshStats.TriangleCountEstimate;
					ownStats.MeshOccurrenceCount += 1;

					if (state.UniqueMeshPaths.insert(prim.GetPath()).second)
					{
						state.Report->UniqueMeshCount++;
						state.Report->UniqueVertexCount += meshStats.VertexCount;
						state.Report->UniquePolygonCount += meshStats.PolygonCount;
						state.Report->UniqueTriangleCountEstimate += meshStats.TriangleCountEstimate;
						// Meshlets are built per mesh, never shared across meshes, so
						// this has to accumulate ceil(perMeshTriangles / MaxMeshletTriangles)
						// here, not ceil(aggregateTriangles / MaxMeshletTriangles) once at
						// the end -- the latter silently undercounts whenever the scene
						// has more than one small unique mesh (confirmed empirically
						// against tools/usd-build/test-scenes/point_instancer.usda: 3
						// meshes of 1-2 triangles each need 3 meshlets, not
						// ceil(5 / 124) = 1).
						state.Report->MeshletCountTriangleCapacityLowerBound +=
							(meshStats.TriangleCountEstimate + MaxMeshletTriangles - 1) / MaxMeshletTriangles;
						InspectMaterialBindingOnce(state, prim);
					}
					continue;
				}

				if (prim.IsInstance())
				{
					state.Report->NativeInstanceOccurrenceCount++;
					if (const pxr::UsdPrim prototype = prim.GetPrototype())
					{
						const SubtreeStats protoStats = ResolvePrototypeStats(state, prototype);
						ownStats.VertexCount += protoStats.VertexCount;
						ownStats.TriangleCountEstimate += protoStats.TriangleCountEstimate;
						ownStats.MeshOccurrenceCount += protoStats.MeshOccurrenceCount;
					}
					it.PruneChildren(); // default predicate already stops here; explicit for clarity
					continue;
				}

				if (prim.IsA<pxr::UsdGeomPointInstancer>())
				{
					state.Report->PointInstancerCount++;
					const pxr::UsdGeomPointInstancer instancer(prim);

					const pxr::UsdAttribute protoIndicesAttr = instancer.GetProtoIndicesAttr();
					pxr::VtArray<int> protoIndices;
					protoIndicesAttr.Get(&protoIndices);
					if (protoIndicesAttr.ValueMightBeTimeVarying())
					{
						state.Report->AnyInstancerAttributeTimeVarying = true;
					}
					state.Report->PointInstancerTotalOccurrenceCount += static_cast<uint64_t>(protoIndices.size());

					// Histogram of target index -> occurrence count, per
					// Step 1b's algorithm step 3 -- never a flat multiply,
					// since different prototypes can occur different
					// numbers of times within the same instancer.
					std::unordered_map<int, uint64_t> occurrencesByIndex;
					for (int index : protoIndices)
					{
						occurrencesByIndex[index]++;
					}

					pxr::SdfPathVector prototypeTargets;
					instancer.GetPrototypesRel().GetTargets(&prototypeTargets);
					for (const pxr::SdfPath& targetPath : prototypeTargets)
					{
						state.UniquePrototypePaths.insert(targetPath);
					}

					for (const auto& [index, occurrenceCount] : occurrencesByIndex)
					{
						if (index < 0 || static_cast<size_t>(index) >= prototypeTargets.size())
						{
							state.Report->UnresolvedReferenceMessages.push_back(
								"PointInstancer " + prim.GetPath().GetString() + " has a protoIndices value (" +
								std::to_string(index) + ") out of range for its prototypes relationship.");
							continue;
						}

						const pxr::UsdPrim prototypePrim =
							state.Stage->GetPrimAtPath(prototypeTargets[static_cast<size_t>(index)]);
						if (!prototypePrim)
						{
							state.Report->UnresolvedReferenceMessages.push_back(
								"PointInstancer " + prim.GetPath().GetString() + " targets prototype path " +
								prototypeTargets[static_cast<size_t>(index)].GetString() + ", which does not resolve to a prim.");
							continue;
						}

						const SubtreeStats protoStats = ResolvePrototypeStats(state, prototypePrim);
						ownStats.VertexCount += protoStats.VertexCount * occurrenceCount;
						ownStats.TriangleCountEstimate += protoStats.TriangleCountEstimate * occurrenceCount;
						ownStats.MeshOccurrenceCount += protoStats.MeshOccurrenceCount * occurrenceCount;
					}

					it.PruneChildren(); // prototype subtrees are only walked via ResolvePrototypeStats, never directly here
					continue;
				}

				if (!IsRecognizedSchema(prim))
				{
					RecordUnsupportedSchema(state, prim);
				}
			}

			return ownStats;
		}

		int64_t ReadProcessWorkingSetBytes()
		{
			PROCESS_MEMORY_COUNTERS counters{};
			counters.cb = sizeof(counters);
			if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
			{
				return 0;
			}
			return static_cast<int64_t>(counters.WorkingSetSize);
		}

	}

	std::string UsdInspectionReport::ToReportString() const
	{
		std::ostringstream out;

		if (!Succeeded)
		{
			out << "USD stage inspection FAILED: " << FailureReason << "\n";
			if (!UnresolvedReferenceMessages.empty())
			{
				out << "Composition errors:\n";
				for (const std::string& message : UnresolvedReferenceMessages)
				{
					out << "  - " << message << "\n";
				}
			}
			return out.str();
		}

		out << "Geometry (unique, for GeometryPool sizing):\n";
		out << "  Unique meshes: " << UniqueMeshCount << "\n";
		out << "  Unique vertices: " << UniqueVertexCount << "\n";
		out << "  Polygons (as-authored): " << UniquePolygonCount << "\n";
		out << "  Estimated triangles (unique): " << UniqueTriangleCountEstimate << "\n";

		out << "Geometry (total instanced, for GPUInstanceData/draw-count sizing):\n";
		out << "  Total instanced vertices: " << TotalInstancedVertexCount << "\n";
		out << "  Estimated total instanced triangles: " << TotalInstancedTriangleCountEstimate << "\n";
		out << "  Total instanced mesh occurrences (GPU instance count): " << TotalInstancedMeshOccurrenceCount << "\n";

		out << "Instancing:\n";
		out << "  Native instance occurrences: " << NativeInstanceOccurrenceCount << "\n";
		out << "  Unique native prototypes (GetPrototypes(), NOT an instance count): " << UniqueNativePrototypeCount << "\n";
		out << "  PointInstancer prims: " << PointInstancerCount << "\n";
		out << "  PointInstancer total occurrences (protoIndices length sum): " << PointInstancerTotalOccurrenceCount << "\n";
		out << "  Unique prototypes, global (native + PointInstancer targets): " << UniquePrototypeCountGlobal << "\n";
		out << "  Any instancer attribute time-varying: " << (AnyInstancerAttributeTimeVarying ? "yes" : "no") << "\n";

		out << "Estimated engine footprint (estimate, not a measurement):\n";
		out << "  Vertex buffer bytes (unique): " << EstimatedVertexBufferBytes << "\n";
		out << "  Index buffer bytes (unique): " << EstimatedIndexBufferBytes << "\n";
		out << "  GPUInstanceData bytes (total instanced x " << kInstanceBufferFrameCountForReporting << " frame slots): "
			<< EstimatedGpuInstanceDataBytes << "\n";
		out << "  Meshlet count, triangle-capacity lower bound (unique; real count may be higher once the vertex cap binds): "
			<< MeshletCountTriangleCapacityLowerBound << "\n";
		out << "  Meshlet storage bytes, derived from that lower bound (unique; real usage may be higher): "
			<< MeshletStorageBytesTriangleCapacityLowerBound << "\n";

		out << "Materials/textures:\n";
		out << "  Unique materials: " << Materials.UniqueMaterialCount << "\n";
		out << "  Unique texture references: " << Materials.UniqueTextureReferenceCount << "\n";
		out << "  Shader ids:\n";
		for (const auto& [shaderId, count] : Materials.ShaderIdOccurrences)
		{
			out << "    " << shaderId << ": " << count << "\n";
		}
		out << "  Render contexts:\n";
		for (const auto& [context, count] : Materials.RenderContextOccurrences)
		{
			out << "    " << context << ": " << count << "\n";
		}

		out << "Integrity:\n";
		out << "  Unsupported schemas:\n";
		for (const auto& [typeName, count] : UnsupportedSchemaOccurrences)
		{
			out << "    " << typeName << ": " << count << "\n";
		}
		out << "  Unresolved references / composition issues: " << UnresolvedReferenceMessages.size() << "\n";
		for (const std::string& message : UnresolvedReferenceMessages)
		{
			out << "    - " << message << "\n";
		}

		out << "Cost of inspection:\n";
		out << "  Stage composition time: " << StageOpenSeconds << " s\n";
		out << "  Traversal time: " << TraversalSeconds << " s\n";
		out << "  Process working-set delta: " << (ProcessWorkingSetDeltaBytes / (1024.0 * 1024.0)) << " MiB (coarse proxy, not USD-only)\n";

		return out.str();
	}

	UsdInspectionReport UsdStageInspector::Inspect(const std::string& usdFilePath)
	{
		UsdInspectionReport report;

		if (!RegisterUsdPluginsOnce())
		{
			report.Succeeded = false;
			report.FailureReason = "USD plugin registration failed -- no plugins were registered from "
				"usdResources next to the running executable; check that its post-build resource copy ran.";
			return report;
		}

		const int64_t workingSetBeforeBytes = ReadProcessWorkingSetBytes();

		pxr::TfErrorMark errorMark;
		const auto openStart = std::chrono::steady_clock::now();
		const pxr::UsdStageRefPtr stage = pxr::UsdStage::Open(usdFilePath);
		report.StageOpenSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - openStart).count();

		for (const pxr::TfError& error : errorMark)
		{
			report.UnresolvedReferenceMessages.push_back(error.GetCommentary());
		}
		errorMark.Clear();

		if (!stage)
		{
			report.Succeeded = false;
			report.FailureReason = "pxr::UsdStage::Open returned a null stage for \"" + usdFilePath +
				"\" -- see UnresolvedReferenceMessages for composition errors, if any were raised.";
			return report;
		}

		InspectionState state;
		state.Stage = stage;
		state.Report = &report;

		const std::vector<pxr::UsdPrim> nativePrototypes = stage->GetPrototypes();
		report.UniqueNativePrototypeCount = static_cast<uint64_t>(nativePrototypes.size());
		for (const pxr::UsdPrim& prototype : nativePrototypes)
		{
			state.UniquePrototypePaths.insert(prototype.GetPath());
		}

		const auto traversalStart = std::chrono::steady_clock::now();
		const SubtreeStats totalInstancedStats = WalkRange(state, stage->Traverse());
		report.TraversalSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - traversalStart).count();

		report.TotalInstancedVertexCount = totalInstancedStats.VertexCount;
		report.TotalInstancedTriangleCountEstimate = totalInstancedStats.TriangleCountEstimate;
		report.TotalInstancedMeshOccurrenceCount = totalInstancedStats.MeshOccurrenceCount;
		report.UniquePrototypeCountGlobal = static_cast<uint64_t>(state.UniquePrototypePaths.size());

		// Estimated engine footprint -- constants confirmed against the
		// actual vendored engine headers (not assumed), per
		// docs/tasks/done/T16-usd-import.md Step 1b's table.
		report.EstimatedVertexBufferBytes = report.UniqueVertexCount * GeometryPool::VertexStrideBytes;
		report.EstimatedIndexBufferBytes = report.UniqueTriangleCountEstimate * 3ull * sizeof(uint32_t);
		report.EstimatedGpuInstanceDataBytes =
			report.TotalInstancedMeshOccurrenceCount * sizeof(GPUInstanceData) * kInstanceBufferFrameCountForReporting;
		// MeshletCountTriangleCapacityLowerBound itself was already accumulated
		// per unique mesh above, in WalkRange's dedup branch.
		report.MeshletStorageBytesTriangleCapacityLowerBound =
			report.MeshletCountTriangleCapacityLowerBound * (sizeof(GPUMeshletBounds) + sizeof(ClusterIndexRange) + sizeof(ClusterLocalGeometryRange))
			+ report.MeshletCountTriangleCapacityLowerBound * MaxMeshletVertices * sizeof(uint32_t)
			+ report.MeshletCountTriangleCapacityLowerBound * MaxMeshletTriangles * 3ull;

		const int64_t workingSetAfterBytes = ReadProcessWorkingSetBytes();
		report.ProcessWorkingSetDeltaBytes = workingSetAfterBytes - workingSetBeforeBytes;

		report.Succeeded = true;
		return report;
	}
}
