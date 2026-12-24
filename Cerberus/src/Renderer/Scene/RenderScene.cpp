#include "pch.h"
#include "RenderScene.h"

#include "Core/Profiler.h"
#include "Renderer/Memory/DeferredResourceDeletionQueue.h"
#include "Renderer/Core/RendererContext.h"
#include "Renderer/RHI/ResourceManager.h"
#include "Renderer/Core/RendererResources.h"
#include "Renderer/RHI/Texture.h"
#include "Renderer/Draw/DrawStreamBuilder.h"
#include "Renderer/Scene/ClusterGeometryUpload.h"
#include "Asset/Assets/TextureAsset.h"
#include "Asset/AssetManager.h"
#include "Renderer/Visibility/SceneVisibility.h"

#include <algorithm>
#include <array>
#include <meshoptimizer.h>
#include <cmath>
#include <span>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <stdexcept>

namespace cerberus
{
	RenderScene::RenderScene(const GeometryPoolSpecification& specification)
		: m_GeometryPool(specification)
	{
		m_TextureRegistry.Initialize(RendererResources::GetWhiteTexture());
	}

	RenderScene::~RenderScene()
	{
		Shutdown();
	}

	const MaterialProxy* RenderScene::GetMaterialProxy(uint32_t materialProxyIndex) const
	{
		if (materialProxyIndex == InvalidMaterialProxyIndex || materialProxyIndex >= m_MeshRegister.MaterialProxies.size())
		{
			return nullptr;
		}

		return &m_MeshRegister.MaterialProxies[materialProxyIndex];
	}

	uint64_t RenderScene::GetTotalTriangleCount() const
	{
		return m_MeshRegister.TotalTriangleCount;
	}

	static bool GetDiagnosticGeometry(const MeshSource& source, const Submesh& submesh,
									  std::span<const MeshVertex>& vertices, std::span<const MeshTriangleIndices>& triangles)
	{
		const size_t firstVertex = submesh.BaseVertex;
		const size_t vertexCount = submesh.VertexCount;
		// Submesh offsets count individual indices. The CPU array stores triangles with local indices.
		const size_t firstTriangle = submesh.BaseIndex / 3u;
		const size_t triangleCount = submesh.IndexCount / 3u;
		if (vertexCount == 0 || triangleCount == 0 || submesh.BaseIndex % 3u != 0 || submesh.IndexCount % 3u != 0 ||
			firstVertex + vertexCount > source.GetVertices().size() || firstTriangle + triangleCount > source.GetIndices().size())
		{
			return false;
		}

		vertices = std::span(source.GetVertices()).subspan(firstVertex, vertexCount);
		triangles = std::span(source.GetIndices()).subspan(firstTriangle, triangleCount);
		return true;
	}

	bool GeometryDiagnosticPrototype::CopyGeometry(std::vector<MeshVertex>& vertices, std::vector<MeshTriangleIndices>& triangles) const
	{
		const auto source = Source.lock();
		std::span<const MeshVertex> submeshVertices;
		std::span<const MeshTriangleIndices> submeshTriangles;
		if (!source || SubmeshIndex >= source->GetSubmeshes().size() ||
			!GetDiagnosticGeometry(*source, source->GetSubmeshes()[SubmeshIndex], submeshVertices, submeshTriangles))
		{
			return false;
		}

		vertices.assign(submeshVertices.begin(), submeshVertices.end());
		triangles.assign(submeshTriangles.begin(), submeshTriangles.end());
		return true;
	}

	// Inspect the resident CPU mesh only; comparison builds never replace its indices or meshlets.
	static void AppendMeshletUtilizationReport(std::ostringstream& report, const MeshSource& source, uint32_t submeshIndex,
		uint32_t expectedMeshletCount, uint32_t expectedTriangleCount, bool compareBuilds)
	{
		const auto& submeshes = source.GetSubmeshes();
		if (submeshIndex >= submeshes.size())
		{
			report << "\n  Meshlet utilization: submesh unavailable";
			return;
		}

		const Submesh& submesh = submeshes[submeshIndex];
		const auto& indexRanges = source.GetClusterIndexRanges();
		const auto& localGeometryRanges = source.GetClusterLocalGeometryRanges();
		const size_t firstMeshlet = submesh.MeshletOffset;
		const size_t meshletCount = submesh.MeshletCount;
		const size_t endMeshlet = firstMeshlet + meshletCount;
		if (meshletCount == 0 || meshletCount != expectedMeshletCount || submesh.IndexCount / 3u != expectedTriangleCount ||
			endMeshlet > indexRanges.size() || endMeshlet > localGeometryRanges.size())
		{
			report << "\n  Meshlet utilization: missing or mismatched CPU meshlet data";
			return;
		}

		uint64_t totalVertexReferences = 0;
		uint64_t totalTriangles = 0;
		uint32_t minVertices = MaxMeshletVertices;
		uint32_t maxVertices = 0;
		uint32_t minTriangles = MaxMeshletTriangles;
		uint32_t maxTriangles = 0;
		uint32_t nearVertexLimit = 0;
		uint32_t atTriangleLimit = 0;
		for (size_t meshletIndex = firstMeshlet; meshletIndex < endMeshlet; ++meshletIndex)
		{
			const uint32_t vertexCount = localGeometryRanges[meshletIndex].VertexCount;
			const uint32_t triangleCount = indexRanges[meshletIndex].TriangleCount;
			totalVertexReferences += vertexCount;
			totalTriangles += triangleCount;
			minVertices = std::min(minVertices, vertexCount);
			maxVertices = std::max(maxVertices, vertexCount);
			minTriangles = std::min(minTriangles, triangleCount);
			maxTriangles = std::max(maxTriangles, triangleCount);
			if (vertexCount >= MaxMeshletVertices - 2u)
			{
				++nearVertexLimit;
			}
			if (triangleCount == MaxMeshletTriangles)
			{
				++atTriangleLimit;
			}
		}

		report << "\n  Meshlet utilization (unique geometry): avg vertices " << double(totalVertexReferences) / meshletCount
			<< " / " << MaxMeshletVertices << " (min/max " << minVertices << " / " << maxVertices << ")"
			<< " | avg triangles " << double(totalTriangles) / meshletCount << " / " << MaxMeshletTriangles
			<< " (min/max " << minTriangles << " / " << maxTriangles << ")"
			<< "\n  Meshlets near vertex limit (last 3 counts): " << nearVertexLimit << " / " << meshletCount
			<< " | At triangle limit: " << atTriangleLimit << " / " << meshletCount;
		if (totalTriangles != expectedTriangleCount)
		{
			report << " | WARNING: triangle total mismatch (" << totalTriangles << ")";
			return;
		}
		if (!compareBuilds)
		{
			return;
		}

		std::span<const MeshVertex> submeshVertices;
		std::span<const MeshTriangleIndices> submeshTriangles;
		if (!GetDiagnosticGeometry(source, submesh, submeshVertices, submeshTriangles))
		{
			report << "\n  Comparison builds: invalid CPU geometry ranges";
			return;
		}

		const MeshVertex* vertices = submeshVertices.data();
		const size_t vertexCount = submeshVertices.size();
		std::vector<unsigned int> indices;
		indices.reserve(submeshTriangles.size() * 3u);
		std::vector<bool> referenced(vertexCount, false);
		size_t referencedVertexCount = 0;
		for (const auto& triangle : submeshTriangles)
		{
			for (uint32_t index : { triangle.Index0, triangle.Index1, triangle.Index2 })
			{
				if (index >= vertexCount)
				{
					report << "\n  Comparison builds: out-of-range local vertex index";
					return;
				}
				indices.push_back(index);
				if (!referenced[index])
				{
					referenced[index] = true;
					++referencedVertexCount;
				}
			}
		}

		// Use the same byte-exact remap as the USD reader. A position-only remap is
		// a diagnostic of attribute splits, never a safe replacement for the full vertex.
		std::vector<unsigned int> remap(vertexCount);
		const size_t uniqueFullVertices = meshopt_generateVertexRemap(remap.data(), indices.data(), indices.size(),
			vertices, vertexCount, sizeof(MeshVertex));
		std::vector<std::array<float, 3>> positions(vertexCount);
		for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
		{
			const glm::vec3& position = vertices[vertexIndex].Position;
			positions[vertexIndex] = { position.x, position.y, position.z };
		}
		const size_t uniquePositions = meshopt_generateVertexRemap(remap.data(), indices.data(), indices.size(),
			positions.data(), vertexCount, sizeof(positions[0]));
		report << "\n  Referenced vertices: " << referencedVertexCount << " / " << vertexCount
			<< " | Byte-unique full vertices: " << uniqueFullVertices << " | Byte-unique positions: " << uniquePositions
			<< " | Meshlet vertex references: " << totalVertexReferences;

		// All trials use the same already-reordered CPU index stream. Rebuild the
		// baseline too, so differences in input order do not bias the comparison.
		const auto compareMeshletBuild = [&](uint32_t maxVerticesPerMeshlet, float coneWeight)
		{
			const size_t maxMeshlets = meshopt_buildMeshletsBound(indices.size(), maxVerticesPerMeshlet, MaxMeshletTriangles);
			std::vector<meshopt_Meshlet> meshlets(maxMeshlets);
			std::vector<unsigned int> vertexReferences(maxMeshlets * maxVerticesPerMeshlet);
			std::vector<unsigned char> localTriangles(maxMeshlets * MaxMeshletTriangles * 3u);
			const size_t count = meshopt_buildMeshlets(meshlets.data(), vertexReferences.data(), localTriangles.data(),
				indices.data(), indices.size(), &vertices[0].Position.x, vertexCount, sizeof(MeshVertex),
				maxVerticesPerMeshlet, MaxMeshletTriangles, coneWeight);
			uint64_t vertexSum = 0;
			uint64_t triangleSum = 0;
			for (size_t meshletIndex = 0; meshletIndex < count; ++meshletIndex)
			{
				vertexSum += meshlets[meshletIndex].vertex_count;
				triangleSum += meshlets[meshletIndex].triangle_count;
			}
			report << "\n    " << maxVerticesPerMeshlet << "v/" << MaxMeshletTriangles << "t cone weight " << coneWeight
				<< ": " << count << " meshlets | avg vertices " << (count ? double(vertexSum) / count : 0.0)
				<< " | avg triangles " << (count ? double(triangleSum) / count : 0.0)
				<< " | Triangle total: " << triangleSum;
		};
		report << "\n  Offline meshlet comparison (same geometry):";
		compareMeshletBuild(64u, 0.25f);
		compareMeshletBuild(64u, 0.0f);
		compareMeshletBuild(MaxMeshletVertices, 0.25f);
	}

	GeometryDiagnosticReport RenderScene::BuildGeometryDiagnosticReport(const CullView* mainView) const
	{
		struct GeometryRow
		{
			uint64_t Instances = 0;
			uint64_t FrustumInstances = 0;
			uint64_t InvalidBounds = 0;
			uint64_t NonUniformScale = 0;
			uint32_t TriangleCount = 0;
			uint32_t MeshletCount = 0;
			glm::vec4 LocalSphere{};
			float MinWorldRadius = std::numeric_limits<float>::max();
			float MaxWorldRadius = 0.0f;
			glm::vec3 LargestSphereCenter{};
		};

		// Group by the geometry actually registered and its effective material.
		// Run only on request, never from Render() or the per-frame UI.
		using GeometryKey = std::tuple<uint64_t, uint32_t, uint32_t>;
		std::map<GeometryKey, GeometryRow> rows;
		uint64_t unresolvedInstances = 0;
		for (const auto& entry : m_MeshRegister.RegisteredMeshInstances)
		{
			const auto& registration = entry.second;
			for (const auto instanceHandle : registration.SubmeshInstances)
			{
				const MeshInstanceProxy* instance = ResourceManager::GetMeshInstanceProxy(instanceHandle);
				const MeshSourceProxy* source = instance ? ResourceManager::GetMeshSourceProxy(instance->MeshSource) : nullptr;
				if (!source || instance->SubmeshIndex >= source->Submeshes.size())
				{
					++unresolvedInstances;
					continue;
				}

				const auto& submesh = source->Submeshes[instance->SubmeshIndex];
				const GeometryKey key{ static_cast<uint64_t>(registration.MeshSourceAssetHandle), instance->SubmeshIndex, instance->MaterialProxyIndex };
				GeometryRow& row = rows[key];
				++row.Instances;
				row.TriangleCount = submesh.IndexCount / 3u;
				row.MeshletCount = submesh.MeshletCount;
				row.LocalSphere = submesh.LocalBoundingSphere;

				// Match BuildInstanceBuffer's sphere calculation and report nonuniform scale separately.
				const glm::mat3 linearPart(instance->WorldTransform);
				const float axisLengthSq0 = glm::dot(linearPart[0], linearPart[0]);
				const float axisLengthSq1 = glm::dot(linearPart[1], linearPart[1]);
				const float axisLengthSq2 = glm::dot(linearPart[2], linearPart[2]);
				const float maxAxisLengthSq = glm::max(glm::max(axisLengthSq0, axisLengthSq1), axisLengthSq2);
				const float minAxisLengthSq = glm::min(glm::min(axisLengthSq0, axisLengthSq1), axisLengthSq2);
				const glm::vec3 center(instance->WorldTransform * glm::vec4(glm::vec3(row.LocalSphere), 1.0f));
				const float radius = row.LocalSphere.w * glm::sqrt(maxAxisLengthSq);
				if (!std::isfinite(radius) || radius < 0.0f || !std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z))
				{
					++row.InvalidBounds;
					continue;
				}
				row.MinWorldRadius = std::min(row.MinWorldRadius, radius);
				if (radius >= row.MaxWorldRadius)
				{
					row.MaxWorldRadius = radius;
					row.LargestSphereCenter = center;
				}
				constexpr float nonUniformToleranceSq = 1.02f * 1.02f;
				if (maxAxisLengthSq > minAxisLengthSq * nonUniformToleranceSq)
				{
					++row.NonUniformScale;
				}

				if (mainView)
				{
					bool outsideFrustum = false;
					for (uint32_t planeIndex = 0; planeIndex < 6; ++planeIndex)
					{
						if (planeIndex == 4 && (mainView->Flags & CullView_SkipNearPlane) != 0u)
						{
							continue;
						}
						const glm::vec4& plane = mainView->FrustumPlanes[planeIndex];
						if (glm::dot(glm::vec3(plane), center) + plane.w < -radius)
						{
							outsideFrustum = true;
							break;
						}
					}
					if (!outsideFrustum)
					{
						++row.FrustumInstances;
					}
				}
			}
		}

		const auto potentialSlots = [](const GeometryRow& row)
		{
			return row.Instances * std::max(1u, row.MeshletCount);
		};
		const auto candidateSlots = [](const GeometryRow& row)
		{
			return row.FrustumInstances * std::max(1u, row.MeshletCount);
		};
		std::vector<const std::pair<const GeometryKey, GeometryRow>*> rankedRows;
		rankedRows.reserve(rows.size());
		uint64_t totalPotential = 0, totalCandidates = 0, invalidBounds = 0, twoSidedInstances = 0;
		for (const auto& row : rows)
		{
			rankedRows.push_back(&row);
			totalPotential += potentialSlots(row.second);
			totalCandidates += candidateSlots(row.second);
			invalidBounds += row.second.InvalidBounds;

			const MaterialProxy* rowMaterial = GetMaterialProxy(std::get<2>(row.first));
			if (rowMaterial && rowMaterial->GPUData.AlphaParameters.z > 0.5f)
			{
				twoSidedInstances += row.second.Instances;
			}
		}
		std::sort(rankedRows.begin(), rankedRows.end(), [&](const auto* a, const auto* b)
		{
			return mainView ? candidateSlots(a->second) > candidateSlots(b->second) : potentialSlots(a->second) > potentialSlots(b->second);
		});

		uint64_t residentClusters = 0;
		uint64_t levelZeroClusters = 0;
		for (const auto& entry : m_MeshRegister.MeshSourceRegistered)
		{
			const MeshSourceProxy* source = ResourceManager::GetMeshSourceProxy(entry.second);
			if (!source)
			{
				continue;
			}
			residentClusters += source->Allocation.MeshletCount;
			for (const SubmeshSourceProxy& submesh : source->Submeshes)
			{
				levelZeroClusters += submesh.MeshletCount;
			}
		}

		std::ostringstream report;
		report << "Registered submesh instances: " << GetMeshInstanceCount()
			<< "\nFailed mesh source registrations: " << GetFailedMeshSourceRegistrationCount()
			<< "\nResident clusters across unique sources: " << residentClusters << " | Level 0: " << levelZeroClusters
			<< "\nPotential draw slots: " << totalPotential
			<< "\nInvalid world bounds: " << invalidBounds
			<< " | Unresolved registered instances: " << unresolvedInstances
			<< "\nTwo-sided submesh instances (cone culling off): " << twoSidedInstances << '\n';
		if (mainView)
		{
			report << "CPU frustum candidate slots: " << totalCandidates << '\n';
		}
		else
		{
			report << "No current culling view; ranked by potential draw slots.\n";
		}
		report << "Snapshot of registered geometry, not a GPU readback. Invalid bounds excluded from CPU frustum estimate.\n"
			<< "Top 25 source/submesh/material groups by " << (mainView ? "frustum candidates" : "potential slots")
			<< " (" << rows.size() << " groups total)\n";

		const auto textureStatus = [](uint32_t index)
		{
			return index != InvalidMaterialTextureIndex ? "bound" : "absent";
		};
		GeometryDiagnosticReport result;
		std::set<std::pair<uint64_t, uint32_t>> listedPrototypes;
		for (size_t rank = 0; rank < std::min<size_t>(25, rankedRows.size()); ++rank)
		{
			const auto& [key, row] = *rankedRows[rank];
			const auto& [sourceHandle, submeshIndex, materialIndex] = key;
			const auto& sourceMetadata = AssetManager::GetMetadata(AssetHandle(sourceHandle));
			report << "\n#" << rank + 1 << " " << sourceMetadata.FilePath.string() << " [" << sourceHandle << "]"
				<< "\n  Submesh " << submeshIndex << " | Instances: " << row.Instances
				<< " | Meshlets/instance: " << row.MeshletCount << " | Triangles/instance: " << row.TriangleCount
				<< "\n  Potential slots: " << potentialSlots(row);
			if (mainView)
			{
				report << " | Frustum instances: " << row.FrustumInstances << " | Candidate slots: " << candidateSlots(row);
			}
			report << "\n  Local sphere radius: " << row.LocalSphere.w;
			if (row.InvalidBounds < row.Instances)
			{
				report << " | World radius min/max: " << row.MinWorldRadius << " / " << row.MaxWorldRadius
					<< "\n  Largest sphere center: " << row.LargestSphereCenter.x << ", " << row.LargestSphereCenter.y << ", " << row.LargestSphereCenter.z;
			}
			report << "\n  Invalid bounds: " << row.InvalidBounds << " | Nonuniform scale: " << row.NonUniformScale;
			// Only inspect already-loaded assets. Never trigger a load or reimport from the report.
			if (sourceMetadata.IsDataLoaded)
			{
				const Ref<MeshSource> meshSource = AssetManager::GetAsset<MeshSource>(AssetHandle(sourceHandle));
				if (meshSource)
				{
					// Material overrides share one hierarchy. Keep the highest ranked row for each prototype.
					if (submeshIndex < meshSource->GetSubmeshes().size() && listedPrototypes.emplace(sourceHandle, submeshIndex).second)
					{
						const auto& submesh = meshSource->GetSubmeshes()[submeshIndex];
						std::ostringstream label;
						label << "#" << rank + 1 << " " << sourceMetadata.FilePath.filename().string()
							  << " | " << submesh.MeshName << " | Submesh " << submeshIndex << " | " << row.TriangleCount << " tris";
						result.Prototypes.push_back({ label.str(), submesh.NodeName, meshSource, submeshIndex });
					}
					AppendMeshletUtilizationReport(report, *meshSource, submeshIndex, row.MeshletCount, row.TriangleCount, rank < 5);
				}
				else
				{
					report << "\n  Meshlet utilization: CPU mesh source unavailable";
				}
			}
			else
			{
				report << "\n  Meshlet utilization: CPU mesh source not loaded";
			}
			const MaterialProxy* material = GetMaterialProxy(materialIndex);
			if (material)
			{
				const auto& data = material->GPUData;
				const auto& materialMetadata = AssetManager::GetMetadata(material->SourceMaterialAsset);
				report << "\n  Material: " << materialMetadata.FilePath.string() << " [" << static_cast<uint64_t>(material->SourceMaterialAsset) << "]"
					<< " | " << (data.AlphaParameters.y > 0.5f ? "Masked" : "Opaque")
					<< " | " << (data.AlphaParameters.z > 0.5f ? "Two-sided" : "One-sided")
					<< "\n  Albedo RGB: " << data.AlbedoColor.x << ", " << data.AlbedoColor.y << ", " << data.AlbedoColor.z
					<< " | Albedo: " << textureStatus(data.TextureIndices.x)
					<< " | Normal: " << textureStatus(data.TextureIndices.y)
					<< " | Opacity: " << textureStatus(data.TextureIndices2.y);
			}
			else
			{
				report << "\n  Missing material proxy";
			}
			report << '\n';
		}
		result.Text = report.str();
		return result;
	}

	void RenderScene::MarkInstanceDataDirty()
	{
		++m_InstanceDataVersion;
	}

	void RenderScene::BuildDrawStream(bool buildStream)
	{
		CORE_PROFILE_FUNCTION();
		if (m_DrawStreamBuiltVersion == m_InstanceDataVersion && (m_DrawStreamEncoded || !buildStream))
		{
			return;
		}

		const auto& instances = m_MeshRegister.RasterMeshInstances;
		m_OrderedRasterInstances.resize(instances.size());
		std::vector<uint8_t> rasterBucketIndices(instances.size());
		m_DrawRanges = {};
		// Classify once, then scatter stably into contiguous pipeline ranges.
		// Resolved pointers are cached and scattered alongside the handles
		// below so the draw-stream loop further down doesn't re-resolve them.
		std::vector<MeshInstanceProxy*> resolvedInstances(instances.size());
		for (size_t i = 0; i < instances.size(); ++i)
		{
			MeshInstanceProxy* instance = ResourceManager::GetMeshInstanceProxy(instances[i]);
			CORE_ASSERT(instance, "Invalid MeshInstanceProxy");
			CORE_ASSERT(instance->MaterialProxyIndex < m_MeshRegister.MaterialProxies.size(),
				"MeshInstanceProxy references an invalid raster MaterialProxy");
			resolvedInstances[i] = instance;
			const auto& alpha = m_MeshRegister.MaterialProxies[instance->MaterialProxyIndex].GPUData.AlphaParameters;
			const uint32_t bucket = GetRasterBucketIndex(alpha.y > 0.5f, alpha.z > 0.5f);
			rasterBucketIndices[i] = static_cast<uint8_t>(bucket);
			++m_DrawRanges[bucket].Count;
		}
		std::array<uint32_t, RasterBucketCount> writeOffsets{};
		uint32_t first = 0;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			m_DrawRanges[bucket].FirstInstance = first;
			writeOffsets[bucket] = first;
			first += m_DrawRanges[bucket].Count;
		}
		std::vector<MeshInstanceProxy*> orderedInstancePtrs(instances.size());
		for (size_t i = 0; i < instances.size(); ++i)
		{
			const uint32_t dest = writeOffsets[rasterBucketIndices[i]]++;
			m_OrderedRasterInstances[dest] = instances[i];
			orderedInstancePtrs[dest] = resolvedInstances[i];
		}

		DrawStreamBuilder builder;
		// Bind the shared geometry-pool index buffer; vertex shaders pull vertices through BDA.
		builder.SetIndexBuffer(m_GeometryPool.GetIndexBuffer());

		// Keep firstInstance in the same order as the uploaded GPUInstanceData.
		uint32_t instanceIndex = 0;
		for (auto& range : m_DrawRanges)
		{
			range.StreamOffset = builder.BeginDrawArea();
			for (uint32_t draw = 0; draw < range.Count; ++draw)
			{
				MeshInstanceProxy* meshInstance = orderedInstancePtrs[instanceIndex];

				MeshSourceProxy* meshSource = ResourceManager::GetMeshSourceProxy(meshInstance->MeshSource);
				CORE_ASSERT(meshSource, "MeshInstanceProxy references an invalid MeshSourceProxy");
				CORE_ASSERT(meshSource->Allocation.IsValid(), "MeshSourceProxy has no geometry pool allocation");
				CORE_ASSERT(meshInstance->SubmeshIndex < meshSource->Submeshes.size(), "MeshInstanceProxy references an invalid submesh");

				const SubmeshSourceProxy& submesh = meshSource->Submeshes[meshInstance->SubmeshIndex];

				// Vertex pulling uses gl_VertexIndex, including the indexed draw's vertexOffset.
				// Skip stream encoding when the submission path only consumes draw ranges.
				if (buildStream)
				{
					builder.SetVertexBufferOffset(meshSource->GlobalVertexOffset(submesh));
					builder.SetIndexBufferOffset(meshSource->GlobalFirstIndex(submesh));
					builder.SetIndexBufferCount(submesh.IndexCount);
					builder.SetFirstInstance(instanceIndex);
					builder.Draw();
				}
				range.TriangleCount += submesh.IndexCount / 3;
				// A submesh without meshlet data still needs its original draw.
				const uint32_t meshletCount = std::max(1u, submesh.MeshletCount);
				range.MeshletDrawCapacity += meshletCount;
				range.MeshletChunkCapacity += (meshletCount + 63u) / 64u;
				++instanceIndex;
			}
		}

		const std::span<const uint32_t> stream = builder.GetStream();
		m_DrawStream.assign(stream.begin(), stream.end());
		m_DrawStreamCount = builder.GetDrawCount();

		m_DrawStreamBuiltVersion = m_InstanceDataVersion;
		m_DrawStreamEncoded = buildStream;
	}

	void RenderScene::BuildInstanceBuffer(uint32_t frameIndex)
	{
		CORE_PROFILE_FUNCTION();
		CORE_ASSERT(frameIndex < InstanceBufferFrameCount, "Frame index out of range for the instance buffer set");

		const uint32_t instanceCount = GetInstanceCount();

		if (instanceCount == 0)
		{
			m_LastInstanceDataCPU.clear();
			m_InstanceBufferBuiltVersion[frameIndex] = m_InstanceDataVersion;
			return;
		}

		if (m_InstanceBufferBuiltVersion[frameIndex] == m_InstanceDataVersion)
		{
			// The debug CPU snapshot is not refreshed on a cache hit.
			return;
		}

		std::vector<GPUInstanceData> instances;
		instances.reserve(instanceCount);
		std::vector<GPUSubmeshGeometry> geometry;
		constexpr uint32_t invalidGeometryIndex = std::numeric_limits<uint32_t>::max();
		// Reset only the unique submeshes, not the potentially millions of instances.
		for (const auto& [assetHandle, sourceHandle] : m_MeshRegister.MeshSourceRegistered)
		{
			MeshSourceProxy* source = ResourceManager::GetMeshSourceProxy(sourceHandle);
			CORE_ASSERT(source, "Invalid registered MeshSourceProxy");
			for (SubmeshSourceProxy& submesh : source->Submeshes)
			{
				submesh.RasterGeometryIndex = invalidGeometryIndex;
			}
		}

		const std::span<const Handle<MeshInstanceProxy>> orderedInstances = m_OrderedRasterInstances;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			const RasterDrawRange& range = m_DrawRanges[bucket];
			for (Handle<MeshInstanceProxy> meshInstanceHandle : orderedInstances.subspan(range.FirstInstance, range.Count))
			{
				MeshInstanceProxy* meshInstance = ResourceManager::GetMeshInstanceProxy(meshInstanceHandle);
				CORE_ASSERT(meshInstance, "Invalid MeshInstanceProxy");

				MeshSourceProxy* meshSource = ResourceManager::GetMeshSourceProxy(meshInstance->MeshSource);
				CORE_ASSERT(meshSource, "MeshInstanceProxy references an invalid MeshSourceProxy");
				CORE_ASSERT(meshInstance->SubmeshIndex < meshSource->Submeshes.size(), "MeshInstanceProxy references an invalid submesh");

				SubmeshSourceProxy& submesh = meshSource->Submeshes[meshInstance->SubmeshIndex];
				CORE_ASSERT(meshInstance->MaterialProxyIndex < m_MeshRegister.MaterialProxies.size(), "MeshInstanceProxy references an invalid raster MaterialProxy");
				const MaterialProxy& materialProxy = m_MeshRegister.MaterialProxies[meshInstance->MaterialProxyIndex];

				GPUInstanceData& instance = instances.emplace_back();
				const glm::mat4 worldTransformRows = glm::transpose(meshInstance->WorldTransform);
				// Raster instance transforms are affine, as are the existing TLAS transforms.
				// Allow small numerical errors from matrix composition/inversion, not projective transforms.
				CORE_ASSERT(glm::all(glm::lessThanEqual(
					glm::abs(worldTransformRows[3] - glm::vec4(0.0f, 0.0f, 0.0f, 1.0f)), glm::vec4(1.0e-5f))),
					"GPUInstanceData requires an affine world transform");
				instance.WorldTransformRows = glm::mat3x4(worldTransformRows[0], worldTransformRows[1], worldTransformRows[2]);
				// Compute the inverse-transpose normal transform once per instance for non-uniform scale.
				const glm::mat3 normalTransform = glm::transpose(glm::inverse(glm::mat3(meshInstance->WorldTransform)));
				instance.NormalTransform = glm::mat3x4(
					glm::vec4(normalTransform[0], 0.0f),
					glm::vec4(normalTransform[1], 0.0f),
					glm::vec4(normalTransform[2], 0.0f));

				const glm::vec3 localCenter(submesh.LocalBoundingSphere);
				const glm::vec3 worldCenter = glm::vec3(meshInstance->WorldTransform * glm::vec4(localCenter, 1.0f));
				// Conservative upper bound on scale under non-uniform transforms:
				// the longest transformed basis vector, rather than assuming
				// uniform scale.
				const glm::mat3 linearPart(meshInstance->WorldTransform);
				const float axisLengthSq0 = glm::dot(linearPart[0], linearPart[0]);
				const float axisLengthSq1 = glm::dot(linearPart[1], linearPart[1]);
				const float axisLengthSq2 = glm::dot(linearPart[2], linearPart[2]);
				const float maxAxisLengthSq = glm::max(glm::max(axisLengthSq0, axisLengthSq1), axisLengthSq2);
				instance.WorldBoundingSphere = glm::vec4(worldCenter, submesh.LocalBoundingSphere.w * glm::sqrt(maxAxisLengthSq));

				instance.MaterialIndex = materialProxy.GPUMaterialIndex;
				if (submesh.RasterGeometryIndex == invalidGeometryIndex)
				{
					submesh.RasterGeometryIndex = static_cast<uint32_t>(geometry.size());
					GPUSubmeshGeometry& sharedGeometry = geometry.emplace_back();
					sharedGeometry.VertexOffset = meshSource->GlobalVertexOffset(submesh);
					sharedGeometry.FirstIndex = meshSource->GlobalFirstIndex(submesh);
					sharedGeometry.IndexCount = submesh.IndexCount;
					sharedGeometry.MeshletOffset = meshSource->GlobalFirstMeshlet(submesh);
					sharedGeometry.MeshletCount = submesh.MeshletCount;
					sharedGeometry.MeshletVertexReferenceOffset = meshSource->GlobalMeshletVertexReferenceOffset();
					sharedGeometry.MeshletLocalTriangleByteOffset = meshSource->GlobalMeshletLocalTriangleByteOffset();
				}
				instance.GeometryIndex = submesh.RasterGeometryIndex;
				instance.BucketIndex = bucket;
				// The local-space cone supports nonuniform scale. Skip mirrored transforms
				// (reversed winding) and nearly singular transforms (unstable inverse).
				const float determinant = glm::determinant(linearPart);
				const float determinantTolerance = 1.0e-6f * maxAxisLengthSq * glm::sqrt(maxAxisLengthSq);
				const bool validConeTransform = std::isfinite(determinant) && determinant > determinantTolerance;
				instance.DisableConeCulling = validConeTransform ? 0u : 1u;
			}
		}

		const uint64_t instanceBytes = uint64_t(instances.size()) * sizeof(GPUInstanceData);
		const uint64_t geometryBytes = uint64_t(geometry.size()) * sizeof(GPUSubmeshGeometry);
		const uint64_t geometryOffset = sizeof(GPUInstanceBufferHeader) + instanceBytes;
		const uint64_t requiredBytes = geometryOffset + geometryBytes;
		// GPUBufferSpecification still has a 32-bit byte size; never truncate it.
		if (requiredBytes > std::numeric_limits<uint32_t>::max())
		{
			NV_CORE_ERROR("GPU instance/geometry buffer exceeds the 32-bit buffer size limit: {} bytes", requiredBytes);
			throw std::overflow_error("GPU instance/geometry buffer exceeds the 32-bit buffer size limit");
		}

		Handle<GPUBuffer>& buffer = m_InstanceBuffers[frameIndex];
		if (!buffer.IsValid() || requiredBytes > m_InstanceBufferCapacityBytes[frameIndex])
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
			GPUBufferSpecification spec;
			spec.DebugName = "GPUInstanceData";
			spec.MemoryUsage = VMA_MEMORY_USAGE_CPU_TO_GPU;
			spec.Size = static_cast<uint32_t>(requiredBytes);
			spec.Usage = GPUBufferUsage::InstanceBufferUsage;
			buffer = ResourceManager::CreateBuffer(spec);
			m_InstanceBufferCapacityBytes[frameIndex] = spec.Size;
		}

		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(buffer);
		CORE_ASSERT(gpuBuffer, "Invalid instance buffer");
		GPUInstanceBufferHeader header;
		header.GeometryAddress = gpuBuffer->GetDeviceAddress() + geometryOffset;
		ResourceAllocator allocator("GPUInstanceData");
		uint8_t* dest = allocator.MapMemory<uint8_t>(gpuBuffer->Allocation);
		std::memcpy(dest, &header, sizeof(header));
		std::memcpy(dest + sizeof(header), instances.data(), instanceBytes);
		std::memcpy(dest + geometryOffset, geometry.data(), geometryBytes);
		allocator.UnmapMemory(gpuBuffer->Allocation);

		if (m_CacheInstanceDataForDebug)
		{
			m_LastInstanceDataCPU = std::move(instances);
		}
		else
		{
			m_LastInstanceDataCPU.clear();
		}

		m_InstanceBufferBuiltVersion[frameIndex] = m_InstanceDataVersion;
	}

	uint64_t RenderScene::GetInstanceBufferAddress(uint32_t frameIndex) const
	{
		CORE_ASSERT(frameIndex < InstanceBufferFrameCount, "Frame index out of range for the instance buffer set");
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_InstanceBuffers[frameIndex]);
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	void RenderScene::BuildIndirectArgs(uint32_t frameIndex)
	{
		CORE_PROFILE_FUNCTION();
		CORE_ASSERT(frameIndex < InstanceBufferFrameCount, "Frame index out of range for the indirect args buffer set");

		const uint32_t instanceCount = GetInstanceCount();

		if (instanceCount > m_IndirectArgsCapacity[frameIndex])
		{
			Handle<GPUBuffer>& buffer = m_IndirectArgsBuffers[frameIndex];
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}

			GPUBufferSpecification spec;
			spec.DebugName = "IndirectDrawArgs";
			spec.MemoryUsage = VMA_MEMORY_USAGE_CPU_TO_GPU;
			spec.Size = instanceCount * static_cast<uint32_t>(sizeof(IndirectDrawCommand));
			spec.Usage = GPUBufferUsage::IndirectBufferUsage;
			buffer = ResourceManager::CreateBuffer(spec);
			m_IndirectArgsCapacity[frameIndex] = instanceCount;
		}

		if (instanceCount == 0)
		{
			m_IndirectArgsBuiltVersion[frameIndex] = m_InstanceDataVersion;
			return;
		}

		if (m_IndirectArgsBuiltVersion[frameIndex] == m_InstanceDataVersion)
		{
			return;
		}

		std::vector<IndirectDrawCommand> commands;
		commands.reserve(instanceCount);

		uint32_t instanceIndex = 0;
		for (Handle<MeshInstanceProxy> meshInstanceHandle : m_OrderedRasterInstances)
		{
			MeshInstanceProxy* meshInstance = ResourceManager::GetMeshInstanceProxy(meshInstanceHandle);
			CORE_ASSERT(meshInstance, "Invalid MeshInstanceProxy");

			MeshSourceProxy* meshSource = ResourceManager::GetMeshSourceProxy(meshInstance->MeshSource);
			CORE_ASSERT(meshSource, "MeshInstanceProxy references an invalid MeshSourceProxy");
			CORE_ASSERT(meshInstance->SubmeshIndex < meshSource->Submeshes.size(), "MeshInstanceProxy references an invalid submesh");

			const SubmeshSourceProxy& submesh = meshSource->Submeshes[meshInstance->SubmeshIndex];

			IndirectDrawCommand& command = commands.emplace_back();
			command.IndexCount = submesh.IndexCount;
			command.InstanceCount = 1;
			command.FirstIndex = meshSource->GlobalFirstIndex(submesh);
			command.VertexOffset = static_cast<int32_t>(meshSource->GlobalVertexOffset(submesh));
			command.FirstInstance = instanceIndex;
			++instanceIndex;
		}

		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(m_IndirectArgsBuffers[frameIndex]);
		CORE_ASSERT(gpuBuffer, "Invalid indirect args buffer");

		ResourceAllocator allocator("IndirectDrawArgs");
		uint8_t* dest = allocator.MapMemory<uint8_t>(gpuBuffer->Allocation);
		std::memcpy(dest, commands.data(), commands.size() * sizeof(IndirectDrawCommand));
		allocator.UnmapMemory(gpuBuffer->Allocation);

		m_IndirectArgsBuiltVersion[frameIndex] = m_InstanceDataVersion;
	}

	void RenderScene::SetSkyLight(const Ref<EnvironmentMap>& environment, float intensity, uint32_t sampleLOD)
	{
		const Ref<EnvironmentMap> resolvedEnvironment = environment
			? environment
			: RendererResources::GetEmptyEnvironmentMap();

		m_SkyLight.RadianceMap = resolvedEnvironment && resolvedEnvironment->RadianceMap.IsValid()
			? resolvedEnvironment->RadianceMap
			: RendererResources::GetBlackCubeTexture();
		m_SkyLight.IrradianceMap = resolvedEnvironment && resolvedEnvironment->IrradianceMap.IsValid()
			? resolvedEnvironment->IrradianceMap
			: RendererResources::GetBlackCubeTexture();
		m_SkyLight.Intensity = glm::max(intensity, 0.0f);

		TextureCube* radianceMap = ResourceManager::GetTextureCube(m_SkyLight.RadianceMap);
		const uint32_t maxLOD = radianceMap && radianceMap->GetMipLevelCount() > 0
			? radianceMap->GetMipLevelCount() - 1
			: 0;
		m_SkyLight.SampleLOD = static_cast<float>(glm::min(sampleLOD, maxLOD));
	}

	bool RenderScene::SetDirectionalLights(std::span<const DirectionalLight> directionalLights)
	{
		std::array<DirectionalLightProxy, MaxDirectionalLightCount> resolvedLights{};
		const uint32_t resolvedLightCount = static_cast<uint32_t>(std::min(
			directionalLights.size(),
			static_cast<size_t>(MaxDirectionalLightCount)));

		for (uint32_t lightIndex = 0; lightIndex < resolvedLightCount; ++lightIndex)
		{
			const DirectionalLight& sourceLight = directionalLights[lightIndex];
			DirectionalLightProxy& resolvedLight = resolvedLights[lightIndex];

			const float directionLengthSquared = glm::dot(sourceLight.Direction, sourceLight.Direction);
			resolvedLight.Direction = directionLengthSquared > 0.000001f
				? sourceLight.Direction * glm::inversesqrt(directionLengthSquared)
				: glm::vec3(0.0f, 1.0f, 0.0f);
			resolvedLight.Radiance = glm::max(sourceLight.Radiance, glm::vec3(0.0f));
			resolvedLight.Intensity = glm::max(sourceLight.Multiplier, 0.0f);
		}

		bool changed = m_DirectionalLightCount != resolvedLightCount;
		constexpr float epsilon = 0.000001f;
		for (uint32_t lightIndex = 0; !changed && lightIndex < MaxDirectionalLightCount; ++lightIndex)
		{
			const DirectionalLightProxy& previousLight = m_DirectionalLights[lightIndex];
			const DirectionalLightProxy& resolvedLight = resolvedLights[lightIndex];
			changed =
				glm::any(glm::greaterThan(glm::abs(previousLight.Direction - resolvedLight.Direction), glm::vec3(epsilon))) ||
				glm::any(glm::greaterThan(glm::abs(previousLight.Radiance - resolvedLight.Radiance), glm::vec3(epsilon))) ||
				std::abs(previousLight.Intensity - resolvedLight.Intensity) > epsilon;
		}

		m_DirectionalLights = resolvedLights;
		m_DirectionalLightCount = resolvedLightCount;
		return changed;
	}

	Ref<MaterialAsset> RenderScene::ResolveMaterialAsset(
		const Ref<MeshSource>& meshSource,
		const Ref<MaterialTable>& materialTable,
		uint32_t materialSlot) const
	{
		if (materialTable && materialTable->HasMaterial(materialSlot))
		{
			const AssetHandle materialHandle = materialTable->GetMaterial(materialSlot);
			if (materialHandle != 0)
			{
				Ref<MaterialAsset> overrideMaterial = AssetManager::GetAsset<MaterialAsset>(materialHandle);
				if (overrideMaterial)
				{
					return overrideMaterial;
				}

				NV_CORE_WARN("Mesh material override for slot {0} is invalid; using source/default material", materialSlot);
			}
		}

		if (meshSource)
		{
			const auto& sourceMaterials = meshSource->GetMaterialsAsset();
			if (materialSlot < sourceMaterials.size() && sourceMaterials[materialSlot])
			{
				return sourceMaterials[materialSlot];
			}
		}

		return RendererResources::GetDefaultPBRMaterial();
	}

	uint32_t RenderScene::RegisterMaterialProxy(const Ref<MaterialAsset>& materialAsset)
	{
		Ref<MaterialAsset> resolvedMaterial = materialAsset ? materialAsset : RendererResources::GetDefaultPBRMaterial();
		const Ref<MaterialAsset> defaultMaterial = RendererResources::GetDefaultPBRMaterial();

		// Renderer-owned default resources have no AssetHandle. Keep a dedicated entry
		// so every fallback submesh gets the same stable proxy index.
		if (resolvedMaterial == defaultMaterial || resolvedMaterial->Handle == 0)
		{
			if (m_MeshRegister.DefaultMaterialProxyIndex == InvalidMaterialProxyIndex)
			{
				const uint32_t materialProxyIndex = static_cast<uint32_t>(m_MeshRegister.MaterialProxies.size());

				MaterialProxy proxy{};
				proxy.SourceMaterialAsset = 0;
				proxy.GPUMaterialIndex = materialProxyIndex;
				proxy.GPUData = BuildMaterialGPUData(resolvedMaterial);

				m_MeshRegister.DefaultMaterialProxyIndex = materialProxyIndex;
				m_MeshRegister.MaterialProxies.emplace_back(proxy);
			}

			return m_MeshRegister.DefaultMaterialProxyIndex;
		}

		const AssetHandle materialHandle = resolvedMaterial->Handle;
		if (auto it = m_MeshRegister.MaterialRegistered.find(materialHandle); it != m_MeshRegister.MaterialRegistered.end())
		{
			return it->second;
		}

		const uint32_t materialProxyIndex = static_cast<uint32_t>(m_MeshRegister.MaterialProxies.size());

		MaterialProxy proxy{};
		proxy.SourceMaterialAsset = materialHandle;
		proxy.GPUMaterialIndex = materialProxyIndex;
		proxy.GPUData = BuildMaterialGPUData(resolvedMaterial);

		m_MeshRegister.MaterialProxies.emplace_back(proxy);
		m_MeshRegister.MaterialRegistered[materialHandle] = materialProxyIndex;

		return materialProxyIndex;
	}

	uint32_t RenderScene::RegisterTextureProxy(AssetHandle textureAssetHandle, bool srgb)
	{
		return m_TextureRegistry.RegisterTexture(textureAssetHandle, srgb);
	}

	GPUMaterialData RenderScene::BuildMaterialGPUData(const Ref<MaterialAsset>& materialAsset)
	{
		CORE_ASSERT(materialAsset, "Cannot build GPU data for a null MaterialAsset");

		const uint32_t albedoTextureIndex = RegisterTextureProxy(materialAsset->GetAlbedoMapHandle(), true);
		const uint32_t normalTextureIndex = RegisterTextureProxy(materialAsset->GetNormalMapHandle(), false);
		const uint32_t metalnessTextureIndex = RegisterTextureProxy(materialAsset->GetMetalnessMapHandle(), false);
		const uint32_t roughnessTextureIndex = RegisterTextureProxy(materialAsset->GetRoughnessMapHandle(), false);
		const uint32_t emissiveTextureIndex = RegisterTextureProxy(materialAsset->GetEmissiveMapHandle(), true);
		const uint32_t opacityTextureIndex = RegisterTextureProxy(materialAsset->GetOpacityMapHandle(), false);

		return materialAsset->BuildGPUMaterialData(
			albedoTextureIndex,
			normalTextureIndex,
			metalnessTextureIndex,
			roughnessTextureIndex,
			emissiveTextureIndex, opacityTextureIndex);
	}

	bool RenderScene::UpdateMaterialProxy(const Ref<MaterialAsset>& materialAsset)
	{
		if (!materialAsset)
		{
			return false;
		}

		uint32_t materialProxyIndex = InvalidMaterialProxyIndex;
		const Ref<MaterialAsset> defaultMaterial = RendererResources::GetDefaultPBRMaterial();
		if (materialAsset == defaultMaterial || materialAsset->Handle == 0)
		{
			materialProxyIndex = m_MeshRegister.DefaultMaterialProxyIndex;
		}
		else
		{
			auto materialIt = m_MeshRegister.MaterialRegistered.find(materialAsset->Handle);
			if (materialIt == m_MeshRegister.MaterialRegistered.end())
			{
				return false;
			}

			materialProxyIndex = materialIt->second;
		}

		if (materialProxyIndex == InvalidMaterialProxyIndex || materialProxyIndex >= m_MeshRegister.MaterialProxies.size())
		{
			return false;
		}

		m_MeshRegister.MaterialProxies[materialProxyIndex].GPUData = BuildMaterialGPUData(materialAsset);
		MarkInstanceDataDirty(); // AlphaParameters feed BuildDrawStream's bucket assignment.
		return true;
	}

	void RenderScene::ClearMaterialProxies()
	{
		ClearTextureProxies();
		m_MeshRegister.MaterialRegistered.clear();
		m_MeshRegister.MaterialProxies.clear();
		m_MeshRegister.DefaultMaterialProxyIndex = InvalidMaterialProxyIndex;
	}

	void RenderScene::ClearTextureProxies()
	{
		m_TextureRegistry.Shutdown();
	}

	Handle<MeshSourceProxy> RenderScene::GetOrCreateMeshSourceProxy(const Ref<MeshSource>& meshSource)
	{
		const MeshSourceHandle meshSourceAssetHandle = meshSource->Handle;

		const auto existing = m_MeshRegister.MeshSourceRegistered.find(meshSourceAssetHandle);
		if (existing != m_MeshRegister.MeshSourceRegistered.end())
		{
			return existing->second;
		}

		if (m_MeshRegister.FailedMeshSources.contains(meshSourceAssetHandle))
		{
			return {};
		}

		// Keep the temporary tables alive through synchronous proxy creation. Vertices stay in MeshSource.
		ClusterGeometryUpload upload;
		if (!PrepareClusterGeometryUpload(*meshSource, upload))
		{
			NV_CORE_ERROR("[RenderScene] Failed to prepare cluster geometry for mesh source {}", static_cast<uint64_t>(meshSourceAssetHandle));
			m_MeshRegister.FailedMeshSources.insert(meshSourceAssetHandle);
			return {};
		}

		GeometryUploadData geometryData;
		geometryData.Vertices = meshSource->GetVertices();
		geometryData.Indices = upload.Indices;
		geometryData.MeshletBounds = upload.ClusterBounds;
		geometryData.ClusterIndexRanges = upload.ClusterIndexRanges;
		geometryData.ClusterLocalGeometryRanges = upload.ClusterLocalGeometryRanges;
		geometryData.MeshletVertexReferences = upload.VertexReferences;
		geometryData.MeshletLocalTriangles = upload.LocalTriangles;
		geometryData.ClusterLinks = upload.ClusterLinks;
		geometryData.ClusterGroups = upload.ClusterGroups;
		geometryData.ClusterNodes = upload.ClusterNodes;
		geometryData.Hierarchies = upload.Hierarchies;

		// Count geometry before allocation so failed uploads are included.
		AttemptedGeometryTotals& attempted = m_MeshRegister.GeometryAttempted;
		attempted.VertexCount += geometryData.Vertices.size();
		attempted.IndexCount += geometryData.Indices.size();
		attempted.ClusterCount += geometryData.MeshletBounds.size();
		attempted.LevelZeroClusterCount += meshSource->GetMeshlets().size();
		attempted.ClusterGroupCount += geometryData.ClusterGroups.size();
		attempted.ClusterNodeCount += geometryData.ClusterNodes.size();
		attempted.ClusterHierarchyCount += geometryData.Hierarchies.size();
		attempted.MeshletVertexReferenceCount += geometryData.MeshletVertexReferences.size();
		attempted.MeshletLocalTriangleByteCount += geometryData.MeshletLocalTriangles.size();

		const Handle<MeshSourceProxy> meshProxyHandle = ResourceManager::CreateMeshSourceProxy(
			m_GeometryPool, geometryData, meshSource->GetSubmeshes());
		if (!meshProxyHandle.IsValid())
		{
			NV_CORE_ERROR("[RenderScene] Failed to register cluster geometry for mesh source {}", static_cast<uint64_t>(meshSourceAssetHandle));
			m_MeshRegister.FailedMeshSources.insert(meshSourceAssetHandle);
			return meshProxyHandle;
		}

		m_MeshRegister.MeshSourceRegistered[meshSourceAssetHandle] = meshProxyHandle;
		m_MeshRegister.ASRegisterInfo.BLASToBuild.push_back(meshProxyHandle);
		m_MeshRegister.MeshSourceReferenceCounts[meshSourceAssetHandle] = 0;

		return meshProxyHandle;
	}

	bool RenderScene::RegisterMesh(
		RenderObjectID renderObjectID,
		const Ref<Mesh>& mesh,
		const Ref<MaterialTable>& materialTable,
		const glm::mat4& transform,
		int32_t submeshFilter)
	{
		if (!renderObjectID || !mesh)
		{
			return false;
		}

		// Scene-object identity, rather than MeshHandle, owns instance state. This
		// allows many entities to share one mesh asset and its BLAS.
		if (m_MeshRegister.RegisteredMeshInstances.find(renderObjectID) != m_MeshRegister.RegisteredMeshInstances.end())
		{
			return false;
		}

		Ref<MeshSource> meshSource = mesh->GetMeshSource();
		if (!meshSource)
		{
			return false;
		}

		const MeshSourceHandle meshSourceAssetHandle = meshSource->Handle;
		const Handle<MeshSourceProxy> meshProxyHandle = GetOrCreateMeshSourceProxy(meshSource);
		if (!meshProxyHandle.IsValid())
		{
			return false;
		}

		MeshSourceProxy* meshSourceProxy = ResourceManager::GetMeshSourceProxy(meshProxyHandle);
		CORE_ASSERT(meshSourceProxy, "Invalid MeshSourceProxy");

		const auto& submeshesProxy = meshSourceProxy->Submeshes;
		auto [registeredIt, inserted] = m_MeshRegister.RegisteredMeshInstances.emplace(
			renderObjectID,
			MeshRegister::RegisteredMeshInstance{});
		CORE_ASSERT(inserted, "RenderObjectID was registered more than once");

		MeshRegister::RegisteredMeshInstance& registeredInstance = registeredIt->second;
		registeredInstance.MeshAssetHandle = mesh->Handle;
		registeredInstance.MeshSourceAssetHandle = meshSourceAssetHandle;
		registeredInstance.SubmeshFiltered = submeshFilter >= 0;
		registeredInstance.SubmeshInstances.reserve(submeshesProxy.size());
		m_MeshRegister.MeshSourceReferenceCounts[meshSourceAssetHandle]++;

		m_MeshRegister.ASRegisterInfo.UpdateTLAS = true;
		m_MeshRegister.ASRegisterInfo.TLASNeedsSafeUpdate = true;

		const Ref<MaterialTable> effectiveMaterialTable = materialTable ? materialTable : mesh->GetMaterialTable();

		CORE_ASSERT(submeshFilter < 0 || (uint32_t)submeshFilter < submeshesProxy.size(), "submeshFilter out of range");

		for (uint32_t submeshIndex = 0; submeshIndex < submeshesProxy.size(); submeshIndex++)
		{
			if (submeshFilter >= 0 && submeshIndex != (uint32_t)submeshFilter)
			{
				continue;
			}

			const uint32_t materialSlot = submeshesProxy[submeshIndex].MaterialIndex;
			Ref<MaterialAsset> materialAsset = ResolveMaterialAsset(meshSource, effectiveMaterialTable, materialSlot);
			const uint32_t materialProxyIndex = RegisterMaterialProxy(materialAsset);

			Handle<MeshInstanceProxy> meshInstanceHandle = ResourceManager::CreateMeshInstanceProxy(
				meshProxyHandle,
				submeshIndex,
				materialProxyIndex);
			MeshInstanceProxy* meshInstance = ResourceManager::GetMeshInstanceProxy(meshInstanceHandle);
			CORE_ASSERT(meshInstance, "Invalid MeshInstanceProxy");

			// Filtered submesh entities already include the node transform.
			// Whole-mesh instances still need each submesh's node transform.
			meshInstance->WorldTransform = (submeshFilter >= 0)
				? transform
				: transform * submeshesProxy[submeshIndex].Transform;

			registeredInstance.SubmeshInstances.push_back(meshInstanceHandle);
			m_MeshRegister.RasterMeshInstances.push_back(meshInstanceHandle);
			registeredInstance.TriangleCount += submeshesProxy[submeshIndex].IndexCount / 3;
		}

		m_MeshRegister.TotalTriangleCount += registeredInstance.TriangleCount;
		MarkInstanceDataDirty();
		return true;
	}

	bool RenderScene::RegisterMeshInstances(
		RenderObjectID renderObjectID,
		const Ref<Mesh>& mesh,
		const Ref<MaterialTable>& materialTable,
		const glm::mat4& baseTransform,
		std::span<const InstanceTransform> instanceTransforms)
	{
		if (!renderObjectID || !mesh || instanceTransforms.empty())
		{
			return false;
		}

		// One RenderObjectID owns the entire batch.
		if (m_MeshRegister.RegisteredMeshInstances.find(renderObjectID) != m_MeshRegister.RegisteredMeshInstances.end())
		{
			return false;
		}

		Ref<MeshSource> meshSource = mesh->GetMeshSource();
		if (!meshSource)
		{
			return false;
		}

		const MeshSourceHandle meshSourceAssetHandle = meshSource->Handle;
		const Handle<MeshSourceProxy> meshProxyHandle = GetOrCreateMeshSourceProxy(meshSource);
		if (!meshProxyHandle.IsValid())
		{
			return false;
		}

		MeshSourceProxy* meshSourceProxy = ResourceManager::GetMeshSourceProxy(meshProxyHandle);
		CORE_ASSERT(meshSourceProxy, "Invalid MeshSourceProxy");
		const auto& submeshesProxy = meshSourceProxy->Submeshes;

		auto [registeredIt, inserted] = m_MeshRegister.RegisteredMeshInstances.emplace(
			renderObjectID,
			MeshRegister::RegisteredMeshInstance{});
		CORE_ASSERT(inserted, "RenderObjectID was registered more than once");

		MeshRegister::RegisteredMeshInstance& registeredInstance = registeredIt->second;
		registeredInstance.MeshAssetHandle = mesh->Handle;
		registeredInstance.MeshSourceAssetHandle = meshSourceAssetHandle;
		registeredInstance.SubmeshInstances.reserve(submeshesProxy.size() * instanceTransforms.size());
		m_MeshRegister.MeshSourceReferenceCounts[meshSourceAssetHandle]++;

		m_MeshRegister.ASRegisterInfo.UpdateTLAS = true;
		m_MeshRegister.ASRegisterInfo.TLASNeedsSafeUpdate = true;

		const Ref<MaterialTable> effectiveMaterialTable = materialTable ? materialTable : mesh->GetMaterialTable();

		// Resolve each submesh's material once for the whole batch.
		uint64_t trianglesPerInstance = 0;
		std::vector<uint32_t> materialProxyIndexPerSubmesh(submeshesProxy.size());
		for (uint32_t submeshIndex = 0; submeshIndex < submeshesProxy.size(); submeshIndex++)
		{
			const uint32_t materialSlot = submeshesProxy[submeshIndex].MaterialIndex;
			Ref<MaterialAsset> materialAsset = ResolveMaterialAsset(meshSource, effectiveMaterialTable, materialSlot);
			materialProxyIndexPerSubmesh[submeshIndex] = RegisterMaterialProxy(materialAsset);
			trianglesPerInstance += submeshesProxy[submeshIndex].IndexCount / 3;
		}

		for (const InstanceTransform& localTransform : instanceTransforms)
		{
			const glm::mat4 instanceTransform = baseTransform * localTransform.ToMatrix();
			for (uint32_t submeshIndex = 0; submeshIndex < submeshesProxy.size(); submeshIndex++)
			{
				Handle<MeshInstanceProxy> meshInstanceHandle = ResourceManager::CreateMeshInstanceProxy(
					meshProxyHandle,
					submeshIndex,
					materialProxyIndexPerSubmesh[submeshIndex]);
				MeshInstanceProxy* meshInstance = ResourceManager::GetMeshInstanceProxy(meshInstanceHandle);
				CORE_ASSERT(meshInstance, "Invalid MeshInstanceProxy");

				meshInstance->WorldTransform = instanceTransform * submeshesProxy[submeshIndex].Transform;

				registeredInstance.SubmeshInstances.push_back(meshInstanceHandle);
				m_MeshRegister.RasterMeshInstances.push_back(meshInstanceHandle);
			}
		}

		registeredInstance.TriangleCount = trianglesPerInstance * instanceTransforms.size();
		m_MeshRegister.TotalTriangleCount += registeredInstance.TriangleCount;
		MarkInstanceDataDirty();
		return true;
	}

	bool RenderScene::UpdateMeshMaterials(RenderObjectID renderObjectID, const Ref<MaterialTable>& materialTable)
	{
		if (!renderObjectID)
		{
			return false;
		}

		auto registeredMesh = m_MeshRegister.RegisteredMeshInstances.find(renderObjectID);
		if (registeredMesh == m_MeshRegister.RegisteredMeshInstances.end())
		{
			return false;
		}

		Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(registeredMesh->second.MeshAssetHandle);
		if (!mesh)
		{
			return false;
		}

		const Ref<MeshSource> meshSource = mesh->GetMeshSource();
		if (!meshSource)
		{
			return false;
		}

		const Ref<MaterialTable> effectiveMaterialTable = materialTable ? materialTable : mesh->GetMaterialTable();
		for (Handle<MeshInstanceProxy> meshInstanceHandle : registeredMesh->second.SubmeshInstances)
		{
			MeshInstanceProxy* meshInstance = ResourceManager::GetMeshInstanceProxy(meshInstanceHandle);
			if (!meshInstance)
			{
				continue;
			}

			MeshSourceProxy* meshSourceProxy = ResourceManager::GetMeshSourceProxy(meshInstance->MeshSource);
			if (!meshSourceProxy || meshInstance->SubmeshIndex >= meshSourceProxy->Submeshes.size())
			{
				continue;
			}

			const uint32_t materialSlot = meshSourceProxy->Submeshes[meshInstance->SubmeshIndex].MaterialIndex;
			const Ref<MaterialAsset> materialAsset = ResolveMaterialAsset(meshSource, effectiveMaterialTable, materialSlot);
			const uint32_t materialProxyIndex = RegisterMaterialProxy(materialAsset);
			meshInstance->MaterialProxyIndex = materialProxyIndex;

			if (meshInstance->RayTracingInstanceIndex != InvalidRayTracingInstanceIndex &&
				meshInstance->RayTracingInstanceIndex < m_RayTracingInstances.size())
			{
				const MaterialProxy* materialProxy = GetMaterialProxy(materialProxyIndex);
				CORE_ASSERT(materialProxy, "Updated mesh material has no MaterialProxy");
				m_RayTracingInstances[meshInstance->RayTracingInstanceIndex].MaterialIndex = materialProxy->GPUMaterialIndex;
			}
		}

		MarkInstanceDataDirty();
		return true;
	}

	bool RenderScene::UnregisterMesh(RenderObjectID renderObjectID)
	{
		if (!renderObjectID)
		{
			return false;
		}

		auto registeredIt = m_MeshRegister.RegisteredMeshInstances.find(renderObjectID);
		if (registeredIt == m_MeshRegister.RegisteredMeshInstances.end())
		{
			return false;
		}

		// Each registration appends one contiguous range to the flat raster list.
		const auto& submeshInstances = registeredIt->second.SubmeshInstances;
		auto& rasterInstances = m_MeshRegister.RasterMeshInstances;
		if (!submeshInstances.empty())
		{
			const auto first = std::find(rasterInstances.begin(), rasterInstances.end(), submeshInstances.front());
			const bool validRange = first != rasterInstances.end() &&
				static_cast<size_t>(rasterInstances.end() - first) >= submeshInstances.size() &&
				std::equal(submeshInstances.begin(), submeshInstances.end(), first);
			if (!validRange)
			{
				CORE_ASSERT(false, "Registered instances must form a contiguous raster range");
				return false;
			}
			rasterInstances.erase(first, first + submeshInstances.size());
		}

		m_MeshRegister.ASRegisterInfo.UpdateTLAS = true;
		m_MeshRegister.ASRegisterInfo.TLASNeedsSafeUpdate = true;

		MeshRegister::RegisteredMeshInstance registeredInstance = std::move(registeredIt->second);
		m_MeshRegister.RegisteredMeshInstances.erase(registeredIt);
		CORE_ASSERT(m_MeshRegister.TotalTriangleCount >= registeredInstance.TriangleCount, "Registered triangle count underflow");
		m_MeshRegister.TotalTriangleCount -= registeredInstance.TriangleCount;

		auto meshSourceIt = m_MeshRegister.MeshSourceRegistered.find(registeredInstance.MeshSourceAssetHandle);
		CORE_ASSERT(meshSourceIt != m_MeshRegister.MeshSourceRegistered.end(), "Registered mesh instance has no MeshSourceProxy");
		const Handle<MeshSourceProxy> meshSourceHandle = meshSourceIt->second;

		for (Handle<MeshInstanceProxy> meshInstanceHandle : registeredInstance.SubmeshInstances)
		{
			ResourceManager::DestroyMeshInstanceProxy(meshInstanceHandle);
		}

		auto referenceCountIt = m_MeshRegister.MeshSourceReferenceCounts.find(registeredInstance.MeshSourceAssetHandle);
		CORE_ASSERT(referenceCountIt != m_MeshRegister.MeshSourceReferenceCounts.end(), "Registered mesh source has no reference count");
		CORE_ASSERT(referenceCountIt->second > 0, "MeshSource reference count underflow");
		referenceCountIt->second--;

		if (referenceCountIt->second == 0)
		{
			m_MeshRegister.MeshSourceReferenceCounts.erase(referenceCountIt);
			m_MeshRegister.MeshSourceRegistered.erase(registeredInstance.MeshSourceAssetHandle);

			if (MeshSourceProxy* meshSourceProxy = ResourceManager::GetMeshSourceProxy(meshSourceHandle))
			{
				for (auto& submesh : meshSourceProxy->Submeshes)
				{
					if (submesh.BLAS.IsValid())
					{
						m_MeshRegister.ASRegisterInfo.PendingBLASToDestroy.push_back(submesh.BLAS);
						submesh.BLAS = Handle<AccelerationStructure>{};
					}
				}
			}

			m_MeshRegister.ASRegisterInfo.PendingMeshSourcesToDestroy.push_back(meshSourceHandle);

			// The previous TLAS may still reference the BLAS from this mesh source.
			// The next TLAS rebuild must first safely retire the old TLAS/BLAS.
			m_MeshRegister.ASRegisterInfo.ASNeedsSafeRebuild = true;
		}

		MarkInstanceDataDirty();
		return true;
	}

	void RenderScene::UpdateMeshTransform(RenderObjectID renderObjectID, const glm::mat4& transform)
	{
		auto registeredIt = m_MeshRegister.RegisteredMeshInstances.find(renderObjectID);
		if (registeredIt == m_MeshRegister.RegisteredMeshInstances.end())
		{
			return;
		}

		m_MeshRegister.ASRegisterInfo.UpdateTLAS = true;
		m_MeshRegister.ASRegisterInfo.TLASNeedsSafeUpdate = true;

		const MeshRegister::RegisteredMeshInstance& registeredInstance = registeredIt->second;
		const Handle<MeshSourceProxy> meshSourceHandle = m_MeshRegister.MeshSourceRegistered.at(registeredInstance.MeshSourceAssetHandle);
		MeshSourceProxy* meshSourceProxy = ResourceManager::GetMeshSourceProxy(meshSourceHandle);
		CORE_ASSERT(meshSourceProxy, "Invalid MeshSourceProxy");

		for (Handle<MeshInstanceProxy> meshInstanceHandle : registeredInstance.SubmeshInstances)
		{
			MeshInstanceProxy* meshInstance = ResourceManager::GetMeshInstanceProxy(meshInstanceHandle);
			CORE_ASSERT(meshInstance, "Invalid MeshInstanceProxy");
			CORE_ASSERT(meshInstance->SubmeshIndex < meshSourceProxy->Submeshes.size(), "MeshInstanceProxy references an invalid submesh");

			const SubmeshSourceProxy& submeshProxy = meshSourceProxy->Submeshes[meshInstance->SubmeshIndex];
			meshInstance->WorldTransform = registeredInstance.SubmeshFiltered
				? transform
				: transform * submeshProxy.Transform;
		}

		MarkInstanceDataDirty();
	}

	bool RenderScene::IsRegistered(RenderObjectID renderObjectID) const
	{
		if (!renderObjectID)
		{
			return false;
		}

		return m_MeshRegister.RegisteredMeshInstances.find(renderObjectID) != m_MeshRegister.RegisteredMeshInstances.end();
	}

	bool RenderScene::PrepareRayTracing()
	{
		CORE_PROFILE_FUNCTION();

		BuildPendingBLAS();
		BuildOrUpdateTLAS();
		return HasValidTLAS();
	}

	void RenderScene::BuildPendingBLAS()
	{
		auto& asInfo = m_MeshRegister.ASRegisterInfo;
		if (asInfo.BLASToBuild.empty())
		{
			return;
		}

		NV_CORE_INFO("RT BLASToBuild: {}", asInfo.BLASToBuild.size());

		AccelerationStructureBuilder asBuilder;
		asBuilder.BeginBLASBuild(
			VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR |
			VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
			VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR);

		for (uint32_t i = 0; i < asInfo.BLASToBuild.size(); i++)
		{
			asBuilder.SummitMesh(asInfo.BLASToBuild[i]);
		}

		asBuilder.EndBLASBuild();
		asInfo.BLASToBuild.clear();
	}

	void RenderScene::BuildOrUpdateTLAS()
	{
		auto& asInfo = m_MeshRegister.ASRegisterInfo;

		if (asInfo.TLAS.IsValid() && !asInfo.UpdateTLAS)
		{
			return;
		}

		NV_CORE_INFO("RT MeshInstanceCount: {}", GetInstanceCount());
		NV_CORE_INFO("RT RegisteredMeshInstances: {}", m_MeshRegister.RegisteredMeshInstances.size());
		NV_CORE_INFO("RT TLAS valid before build: {}", asInfo.TLAS.IsValid());
		NV_CORE_INFO("RT UpdateTLAS: {}", asInfo.UpdateTLAS);

		if (asInfo.ASNeedsSafeRebuild)
		{
			FlushPendingRTASDeletes();
		}
		else if (asInfo.TLASNeedsSafeUpdate && asInfo.TLAS.IsValid())
		{
			// Wait for the GPU before replacing the TLAS; frame-local TLAS buffering would avoid this stall.
			vkDeviceWaitIdle(RendererContext::GetCurrentVulkanDevice());
			DeferredResourceDeletionQueue::FlushAll();
		}

		if (GetInstanceCount() == 0)
		{
			m_RayTracingInstances.clear();
			ResetRayTracingDirtyFlags();
			return;
		}

		AccelerationStructureBuilder asBuilder;
		asBuilder.BeginTLASBuild(
			VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
			VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR);

		uint32_t submittedTLASInstances = 0;
		m_RayTracingInstances.clear();
		m_RayTracingInstances.reserve(GetInstanceCount());

		for (const auto& [renderObjectID, registeredInstance] : m_MeshRegister.RegisteredMeshInstances)
		{
			(void)renderObjectID;
			for (Handle<MeshInstanceProxy> meshInstanceHandle : registeredInstance.SubmeshInstances)
			{
				MeshInstanceProxy* meshInstance = ResourceManager::GetMeshInstanceProxy(meshInstanceHandle);
				CORE_ASSERT(meshInstance, "Invalid MeshInstanceProxy while building TLAS instance data");

				const MaterialProxy* materialProxy = GetMaterialProxy(meshInstance->MaterialProxyIndex);
				CORE_ASSERT(materialProxy, "MeshInstanceProxy references an invalid MaterialProxy");
				CORE_ASSERT(materialProxy->GPUMaterialIndex != InvalidMaterialProxyIndex, "MaterialProxy has no GPU material index");

				MeshSourceProxy* meshSourceProxy = ResourceManager::GetMeshSourceProxy(meshInstance->MeshSource);
				CORE_ASSERT(meshSourceProxy, "MeshInstanceProxy references an invalid MeshSourceProxy");
				CORE_ASSERT(meshInstance->SubmeshIndex < meshSourceProxy->Submeshes.size(), "MeshInstanceProxy references an invalid submesh");

				// Same pool for every mesh this scene registered, so this
				// address pair is actually constant across instances; kept
				// per-instance here since RayTracingInstanceData is unchanged
				// and callers already expect one entry per TLAS instance.
				const VkDeviceAddress vertexBufferAddress = meshSourceProxy->Pool->GetVertexBufferAddress();
				const VkDeviceAddress indexBufferAddress = meshSourceProxy->Pool->GetIndexBufferAddress();
				CORE_ASSERT(vertexBufferAddress != 0, "RT vertex buffer has no device address");
				CORE_ASSERT(indexBufferAddress != 0, "RT index buffer has no device address");
				CORE_ASSERT((vertexBufferAddress & 7ull) == 0, "RT vertex buffer address is not 8-byte aligned");
				CORE_ASSERT((indexBufferAddress & 7ull) == 0, "RT index buffer address is not 8-byte aligned");

				const SubmeshSourceProxy& submesh = meshSourceProxy->Submeshes[meshInstance->SubmeshIndex];

				const uint32_t instanceCustomIndex = static_cast<uint32_t>(m_RayTracingInstances.size());
				meshInstance->RayTracingInstanceIndex = instanceCustomIndex;
				RayTracingInstanceData& instanceData = m_RayTracingInstances.emplace_back();
				instanceData.VertexBufferAddress = vertexBufferAddress;
				instanceData.IndexBufferAddress = indexBufferAddress;
				instanceData.MaterialIndex = materialProxy->GPUMaterialIndex;
				instanceData.FirstIndex = meshSourceProxy->GlobalFirstIndex(submesh);
				instanceData.BaseVertex = meshSourceProxy->GlobalVertexOffset(submesh);

				asBuilder.SubmitMeshInstance(meshInstanceHandle, instanceCustomIndex);
				submittedTLASInstances++;
			}
		}

		CORE_ASSERT(m_RayTracingInstances.size() == submittedTLASInstances, "RT instance data is out of sync with TLAS instances");
		NV_CORE_INFO("RT submitted TLAS instances: {}", submittedTLASInstances);

		asBuilder.EndTLASBuild(asInfo.TLAS);
		ResetRayTracingDirtyFlags();
	}

	void RenderScene::FlushPendingRTASDeletes()
	{
		auto& asInfo = m_MeshRegister.ASRegisterInfo;

		if (!asInfo.ASNeedsSafeRebuild &&
			asInfo.PendingBLASToDestroy.empty() &&
			asInfo.PendingMeshSourcesToDestroy.empty())
		{
			return;
		}

		// Wait for GPU references to the old acceleration structures before destroying them.
		vkDeviceWaitIdle(RendererContext::GetCurrentVulkanDevice());
		DeferredResourceDeletionQueue::FlushAll();

		// Destroy the TLAS before removing BLAS that its instances may reference.
		if (asInfo.TLAS.IsValid())
		{
			ResourceManager::DestroyAccelerationStructure(asInfo.TLAS);
			asInfo.TLAS = Handle<AccelerationStructure>{};
		}

		for (auto& blas : asInfo.PendingBLASToDestroy)
		{
			if (blas.IsValid())
			{
				ResourceManager::DestroyAccelerationStructure(blas);
			}
		}

		for (auto& meshSource : asInfo.PendingMeshSourcesToDestroy)
		{
			if (meshSource.IsValid())
			{
				ResourceManager::DestroyMeshSourceProxy(meshSource);
			}
		}

		asInfo.PendingBLASToDestroy.clear();
		asInfo.PendingMeshSourcesToDestroy.clear();
		asInfo.ASNeedsSafeRebuild = false;
	}

	void RenderScene::DestroyAllMeshProxies()
	{
		// Destroy all instance proxies first.
		for (auto& [renderObjectID, registeredInstance] : m_MeshRegister.RegisteredMeshInstances)
		{
			(void)renderObjectID;
			for (Handle<MeshInstanceProxy> meshInstance : registeredInstance.SubmeshInstances)
			{
				if (meshInstance.IsValid())
				{
					ResourceManager::DestroyMeshInstanceProxy(meshInstance);
				}
			}
		}

		// Destroy any BLAS that are still owned by live mesh source proxies.
		for (auto& [meshSourceHandle, meshSourceProxyHandle] : m_MeshRegister.MeshSourceRegistered)
		{
			(void)meshSourceHandle;
			if (MeshSourceProxy* meshSourceProxy = ResourceManager::GetMeshSourceProxy(meshSourceProxyHandle))
			{
				for (auto& submesh : meshSourceProxy->Submeshes)
				{
					if (submesh.BLAS.IsValid())
					{
						ResourceManager::DestroyAccelerationStructure(submesh.BLAS);
						submesh.BLAS = Handle<AccelerationStructure>{};
					}
				}
			}

			if (meshSourceProxyHandle.IsValid())
			{
				ResourceManager::DestroyMeshSourceProxy(meshSourceProxyHandle);
			}
		}

		m_MeshRegister.RegisteredMeshInstances.clear();
		m_MeshRegister.MeshSourceRegistered.clear();
		m_MeshRegister.MeshSourceReferenceCounts.clear();
		ClearMaterialProxies();
		m_RayTracingInstances.clear();
		m_MeshRegister.RasterMeshInstances.clear();
		m_MeshRegister.TotalTriangleCount = 0;
	}

	void RenderScene::ResetRayTracingDirtyFlags()
	{
		auto& asInfo = m_MeshRegister.ASRegisterInfo;
		asInfo.UpdateTLAS = false;
		asInfo.TLASNeedsSafeUpdate = false;
		asInfo.ASNeedsSafeRebuild = false;
	}

	void RenderScene::Shutdown()
	{
		// Destroyed unconditionally (not gated by the early-return below,
		// which only looks at mesh/material/AS state) -- Safe to call more
		// than once since DestroyBuffer on an already-invalid handle is a
		// no-op, and ResourceManager::DestroyBuffer defers via
		// DeferredResourceDeletionQueue regardless of GPU state.
		for (Handle<GPUBuffer>& instanceBuffer : m_InstanceBuffers)
		{
			if (instanceBuffer.IsValid())
			{
				ResourceManager::DestroyBuffer(instanceBuffer);
			}
			instanceBuffer = {};
		}
		for (Handle<GPUBuffer>& indirectArgsBuffer : m_IndirectArgsBuffers)
		{
			if (indirectArgsBuffer.IsValid())
			{
				ResourceManager::DestroyBuffer(indirectArgsBuffer);
			}
			indirectArgsBuffer = {};
		}

		auto& asInfo = m_MeshRegister.ASRegisterInfo;

		// If no renderer resources are registered, this is a no-op.
		if (!asInfo.TLAS.IsValid() &&
			asInfo.BLASToBuild.empty() &&
			asInfo.PendingBLASToDestroy.empty() &&
			asInfo.PendingMeshSourcesToDestroy.empty() &&
			m_MeshRegister.RegisteredMeshInstances.empty() &&
			m_MeshRegister.MeshSourceRegistered.empty() &&
			m_MeshRegister.MaterialProxies.empty() &&
			m_TextureRegistry.GetTextureHandles().size() <= 1 &&
			m_RayTracingInstances.empty())
		{
			return;
		}

		// Debug-safe shutdown: make sure no submitted command buffer still references
		// TLAS/BLAS resources before destroying them.
		vkDeviceWaitIdle(RendererContext::GetCurrentVulkanDevice());
		DeferredResourceDeletionQueue::FlushAll();

		FlushPendingRTASDeletes();

		if (asInfo.TLAS.IsValid())
		{
			ResourceManager::DestroyAccelerationStructure(asInfo.TLAS);
			asInfo.TLAS = Handle<AccelerationStructure>{};
		}

		for (auto& blas : asInfo.PendingBLASToDestroy)
		{
			if (blas.IsValid())
			{
				ResourceManager::DestroyAccelerationStructure(blas);
			}
		}
		asInfo.PendingBLASToDestroy.clear();

		for (auto& meshSource : asInfo.PendingMeshSourcesToDestroy)
		{
			if (meshSource.IsValid())
			{
				ResourceManager::DestroyMeshSourceProxy(meshSource);
			}
		}
		asInfo.PendingMeshSourcesToDestroy.clear();

		DestroyAllMeshProxies();

		// Flush deferred mesh allocation frees before the owning geometry pool is destroyed.
		DeferredResourceDeletionQueue::FlushAll();

		asInfo.BLASToBuild.clear();
		ResetRayTracingDirtyFlags();
	}
}
