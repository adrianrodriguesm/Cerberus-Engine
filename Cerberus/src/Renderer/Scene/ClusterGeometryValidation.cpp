#include "pch.h"
#include "Renderer/Scene/RenderScene.h"

#include "Asset/AssetManager.h"
#include "Renderer/Core/Renderer.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/RHI/Command/ComputeCommandList.h"
#include "Renderer/RHI/Command/TransientCommandBuffer.h"
#include "Renderer/RHI/Pipeline/ComputePipeline.h"
#include "Renderer/RHI/ResourceManager.h"
#include "Renderer/Scene/ClusterGeometryUpload.h"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>

namespace cerberus
{
	namespace
	{
		// One workgroup per descriptor. CPU ranges bound every GPU access independently of the uploaded descriptor.
		struct ValidationJob
		{
			GPUClusterHierarchy Expected;
			uint32_t DescriptorIndex;
			uint32_t VertexCount;
			uint32_t ReferenceBase;
			uint32_t ReferenceOffset;
			uint32_t ReferenceCount;
			uint32_t TriangleBase;
			uint32_t TriangleOffset;
			uint32_t TriangleByteCount;
			uint32_t FirstIndex;
			uint32_t FirstCoarseIndex;
			uint32_t LevelZeroIndexCount;
			uint32_t Result = UINT32_MAX;
		};
		static_assert(sizeof(ValidationJob) == 80 && offsetof(ValidationJob, Result) == 76);

		struct ValidationConstants
		{
			uint64_t Jobs;
			uint64_t Hierarchies;
			uint64_t Groups;
			uint64_t Nodes;
			uint64_t Links;
			uint64_t Bounds;
			uint64_t IndexRanges;
			uint64_t LocalRanges;
			uint64_t References;
			uint64_t Triangles;
			uint64_t Indices;
			uint32_t FirstJob;
			uint32_t Padding;
		};
		static_assert(sizeof(ValidationConstants) == 96 && offsetof(ValidationConstants, FirstJob) == 88);

		struct MemoryComparison
		{
			struct Row
			{
				const char* Name;
				uint64_t LevelZero = 0;
				uint64_t Resident = 0;
			};

			Row Vertices{ "Vertices" };
			Row Indices{ "Indices" };
			Row References{ "Vertex references" };
			Row Triangles{ "Local triangles" };
			Row Metadata{ "Cluster metadata" };
			Row DAG{ "DAG" };
			Row BVH{ "BVH8" };

			void Add(const MeshSource& source, const GeometryAllocation& allocation)
			{
				constexpr uint64_t flatStride = GeometryPool::MeshletBytesPerElement - sizeof(GPUClusterLink);
				Vertices.LevelZero += source.GetVertices().size() * GeometryPool::VertexStrideBytes;
				Vertices.Resident += uint64_t(allocation.VertexCount) * GeometryPool::VertexStrideBytes;
				Indices.LevelZero += source.GetIndices().size() * 3 * sizeof(uint32_t);
				Indices.Resident += uint64_t(allocation.IndexCount) * sizeof(uint32_t);
				References.LevelZero += source.GetMeshletVertexReferences().size() * sizeof(uint32_t);
				References.Resident += uint64_t(allocation.MeshletVertexReferenceCount) * sizeof(uint32_t);
				Triangles.LevelZero += source.GetMeshletLocalTriangles().size();
				Triangles.Resident += allocation.MeshletLocalTriangleByteCount;
				Metadata.LevelZero += source.GetMeshlets().size() * flatStride;
				Metadata.Resident += allocation.MeshletCount * flatStride + allocation.ClusterHierarchyCount * sizeof(GPUClusterHierarchy);
				DAG.Resident += allocation.MeshletCount * sizeof(GPUClusterLink) + allocation.ClusterGroupCount * sizeof(GPUClusterGroup);
				BVH.Resident += allocation.ClusterNodeCount * sizeof(GPUClusterBVHNode);
			}

			void Print(std::ostringstream& report) const
			{
				report << "Registered sources, bytes (excludes unused capacity, staging and RT)\n"
					<< "Metadata includes descriptors. DAG includes links and groups.\n"
					<< std::left << std::setw(22) << "Category" << std::right << std::setw(16) << "Flat LOD 0"
					<< std::setw(16) << "All LODs" << std::setw(10) << "Ratio" << '\n';
				const auto printRow = [&](const Row& row)
				{
					report << std::left << std::setw(22) << row.Name << std::right << std::setw(16) << row.LevelZero
						<< std::setw(16) << row.Resident;
					if (row.LevelZero != 0)
					{
						report << std::fixed << std::setprecision(3) << std::setw(9) << double(row.Resident) / double(row.LevelZero) << 'x';
					}
					else
					{
						report << std::setw(10) << "--";
					}
					report << '\n';
				};
				Row total{ "Total" };
				for (const Row& row : { Vertices, Indices, References, Triangles, Metadata, DAG, BVH })
				{
					printRow(row);
					total.LevelZero += row.LevelZero;
					total.Resident += row.Resident;
				}
				printRow(total);
				report << "Experimental 2x target: " << (total.Resident <= 2 * total.LevelZero ? "within" : "above") << "\n";
			}
		};

		bool AppendJobs(const MeshSource& source, const MeshSourceProxy& proxy, std::vector<ValidationJob>& jobs)
		{
			const GeometryAllocation& allocation = proxy.Allocation;
			ClusterGeometryCounts counts;
			if (!MeasureClusterGeometry(source, counts) || source.GetVertices().size() != allocation.VertexCount ||
				source.GetSubmeshes().size() != allocation.ClusterHierarchyCount || proxy.Submeshes.size() != allocation.ClusterHierarchyCount ||
				counts.Clusters != allocation.MeshletCount || counts.Groups != allocation.ClusterGroupCount ||
				counts.Nodes != allocation.ClusterNodeCount || counts.Indices != allocation.IndexCount ||
				counts.VertexReferences != allocation.MeshletVertexReferenceCount || counts.LocalTriangleBytes != allocation.MeshletLocalTriangleByteCount)
			{
				return false;
			}

			uint32_t clusterOffset = 0, groupOffset = 0, nodeOffset = 0;
			uint32_t referenceOffset = 0, triangleByteOffset = 0;
			uint32_t coarseIndex = allocation.IndexOffset + static_cast<uint32_t>(source.GetIndices().size() * 3);
			for (uint32_t i = 0; i < allocation.ClusterHierarchyCount; ++i)
			{
				const auto& hierarchy = source.GetClusterHierarchies()[i];
				const Submesh& submesh = source.GetSubmeshes()[i];
				const auto& raster = proxy.Submeshes[i];
				if (raster.MeshletOffset != clusterOffset || raster.MeshletCount != submesh.MeshletCount ||
					raster.BaseIndex != submesh.BaseIndex || raster.IndexCount != submesh.IndexCount || raster.BaseVertex != submesh.BaseVertex)
				{
					return false;
				}

				ValidationJob job{};
				job.Expected = { allocation.MeshletOffset + clusterOffset, static_cast<uint32_t>(hierarchy.Clusters.size()),
					allocation.ClusterGroupOffset + groupOffset, static_cast<uint32_t>(hierarchy.Groups.size()),
					allocation.ClusterNodeOffset + nodeOffset, static_cast<uint32_t>(hierarchy.Nodes.size()), hierarchy.RootCount, submesh.MeshletCount };
				job.DescriptorIndex = allocation.ClusterHierarchyOffset + i;
				job.VertexCount = submesh.VertexCount;
				job.ReferenceBase = allocation.MeshletVertexReferenceOffset;
				job.ReferenceOffset = referenceOffset;
				job.ReferenceCount = static_cast<uint32_t>(hierarchy.VertexReferences.size());
				job.TriangleBase = allocation.MeshletLocalTriangleByteOffset;
				job.TriangleOffset = triangleByteOffset;
				job.TriangleByteCount = static_cast<uint32_t>(hierarchy.LocalTriangles.size());
				job.FirstIndex = allocation.IndexOffset + submesh.BaseIndex;
				job.FirstCoarseIndex = coarseIndex;
				job.LevelZeroIndexCount = submesh.IndexCount;
				jobs.push_back(job);

				clusterOffset += job.Expected.ClusterCount;
				groupOffset += job.Expected.GroupCount;
				nodeOffset += job.Expected.NodeCount;
				referenceOffset += job.ReferenceCount;
				triangleByteOffset += job.TriangleByteCount;
				coarseIndex += job.TriangleByteCount - submesh.IndexCount;
			}
			return true;
		}

		bool DispatchValidation(const GeometryPool& pool, Handle<ComputePipeline> pipeline, Handle<GPUBuffer> scratch,
								std::span<ValidationJob> jobs)
		{
			GPUBuffer* buffer = ResourceManager::GetBuffer(scratch);
			if (!buffer || !buffer->Buffer || !buffer->Allocation)
			{
				return false;
			}

			const auto address = [](Handle<GPUBuffer> handle) -> uint64_t
			{
				const GPUBuffer* target = ResourceManager::GetBuffer(handle);
				return target && target->Buffer ? target->GetDeviceAddress() : 0;
			};
			ValidationConstants constants{};
			constants.Jobs = buffer->GetDeviceAddress();
			constants.Hierarchies = address(pool.GetClusterHierarchyBuffer());
			constants.Groups = address(pool.GetClusterGroupBuffer());
			constants.Nodes = address(pool.GetClusterNodeBuffer());
			constants.Links = address(pool.GetClusterLinkBuffer());
			constants.Bounds = address(pool.GetMeshletBoundsBuffer());
			constants.IndexRanges = address(pool.GetClusterIndexRangeBuffer());
			constants.LocalRanges = address(pool.GetClusterLocalGeometryRangeBuffer());
			constants.References = address(pool.GetMeshletVertexReferencesBuffer());
			constants.Triangles = address(pool.GetMeshletLocalTrianglesBuffer());
			constants.Indices = address(pool.GetIndexBuffer());
			const uint32_t maxGroups = Renderer::GetDeviceLimits().maxComputeWorkGroupCount[0];
			if (!constants.Jobs || !constants.Hierarchies || !constants.Groups || !constants.Nodes || !constants.Links ||
				!constants.Bounds || !constants.IndexRanges || !constants.LocalRanges || !constants.References ||
				!constants.Triangles || !constants.Indices || maxGroups == 0)
			{
				return false;
			}

			ResourceAllocator allocator("Cluster validation");
			uint8_t* mapped = allocator.MapMemory<uint8_t>(buffer->Allocation);
			if (!mapped)
			{
				return false;
			}
			std::memcpy(mapped, jobs.data(), jobs.size_bytes());
			if (!allocator.FlushMemory(buffer->Allocation))
			{
				allocator.UnmapMemory(buffer->Allocation);
				return false;
			}

			TransientCommandBuffer command = Renderer::GetTransientCommandExecutor().BeginGraphics();
			ComputeCommandList compute(command.GetRecordingView());
			for (auto input : { pool.GetClusterHierarchyBuffer(), pool.GetClusterGroupBuffer(), pool.GetClusterNodeBuffer(),
				pool.GetClusterLinkBuffer(), pool.GetMeshletBoundsBuffer(), pool.GetClusterIndexRangeBuffer(),
				pool.GetClusterLocalGeometryRangeBuffer(), pool.GetMeshletVertexReferencesBuffer(),
				pool.GetMeshletLocalTrianglesBuffer(), pool.GetIndexBuffer() })
			{
				compute.InsertBufferBarrier(input, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
					VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
			}
			compute.BindPipeline(pipeline);
			const uint32_t count = static_cast<uint32_t>(jobs.size());
			while (constants.FirstJob < count)
			{
				const uint32_t batch = std::min(maxGroups, count - constants.FirstJob);
				compute.SetPushConstants(AsBytes(constants));
				compute.Dispatch(batch, 1, 1);
				constants.FirstJob += batch;
			}
			compute.InsertBufferBarrier(scratch, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT);
			command.SubmitAndWait();

			const bool readable = allocator.InvalidateMemory(buffer->Allocation);
			if (readable)
			{
				for (size_t i = 0; i < jobs.size(); ++i)
				{
					std::memcpy(&jobs[i].Result, mapped + i * sizeof(ValidationJob) + offsetof(ValidationJob, Result), sizeof(uint32_t));
				}
			}
			allocator.UnmapMemory(buffer->Allocation);
			return readable;
		}
	}

	std::string RenderScene::ValidateResidentClusters(Handle<ComputePipeline> pipeline) const
	{
		std::ostringstream report;
		report << "[Cluster validation] ";
		if (GetFailedMeshSourceRegistrationCount() != 0 || m_MeshRegister.MeshSourceRegistered.empty())
		{
			report << "INCOMPLETE: " << GetFailedMeshSourceRegistrationCount() << " failed sources, "
				<< m_MeshRegister.MeshSourceRegistered.size() << " registered. Check pool capacity and rebuild.\n";
			return report.str();
		}

		MemoryComparison memory;
		std::vector<ValidationJob> jobs;
		uint64_t clusters = 0, groups = 0, nodes = 0, levelZero = 0;
		for (const auto& [handle, proxyHandle] : m_MeshRegister.MeshSourceRegistered)
		{
			const auto* proxy = ResourceManager::GetMeshSourceProxy(proxyHandle);
			const auto& metadata = AssetManager::GetMetadata(handle);
			const auto source = metadata.IsDataLoaded ? AssetManager::GetAsset<MeshSource>(handle) : nullptr;
			if (!source || !proxy || proxy->Pool != &m_GeometryPool || !AppendJobs(*source, *proxy, jobs))
			{
				report << "INCOMPLETE: missing CPU data or inconsistent allocation for source " << uint64_t(handle) << "\n";
				return report.str();
			}
			memory.Add(*source, proxy->Allocation);
			clusters += proxy->Allocation.MeshletCount;
			groups += proxy->Allocation.ClusterGroupCount;
			nodes += proxy->Allocation.ClusterNodeCount;
			levelZero += source->GetMeshlets().size();
		}

		report << jobs.size() << " descriptors, " << clusters << " clusters (" << levelZero << " at level zero), "
			<< groups << " groups, " << nodes << " BVH nodes\n";
		memory.Print(report);
		if (jobs.empty() || jobs.size() > std::numeric_limits<uint32_t>::max() / sizeof(ValidationJob))
		{
			report << "GPU validation INCOMPLETE: invalid job buffer size.\n";
			return report.str();
		}

		GPUBufferSpecification spec{};
		spec.DebugName = "Cluster validation jobs";
		spec.Usage = GPUBufferUsage::StorageBufferUsage;
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_TO_CPU;
		spec.Size = static_cast<uint32_t>(jobs.size() * sizeof(ValidationJob));
		const Handle<GPUBuffer> scratch = ResourceManager::CreateBuffer(spec);
		const bool completed = DispatchValidation(m_GeometryPool, pipeline, scratch, jobs);
		ResourceManager::DestroyBuffer(scratch);
		if (!completed)
		{
			report << "GPU validation INCOMPLETE: dispatch or mapped buffer access failed.\n";
			return report.str();
		}

		constexpr const char* errors[] = { "descriptor", "group", "DAG link", "BVH node", "geometry range",
			"vertex reference", "triangle index", "index mismatch", "bounds" };
		size_t failures = 0;
		for (const ValidationJob& job : jobs)
		{
			if (job.Result == 0)
			{
				continue;
			}
			++failures;
			if (failures <= 8)
			{
				report << "Descriptor " << job.DescriptorIndex << ":";
				if (job.Result == UINT32_MAX)
				{
					report << " missing GPU result";
				}
				else
				{
					for (size_t bit = 0; bit < std::size(errors); ++bit)
					{
						if (job.Result & (1u << bit))
						{
							report << " [" << errors[bit] << "]";
						}
					}
				}
				report << '\n';
			}
		}
		report << "GPU validation " << (failures == 0 ? "PASS" : "FAIL") << ": " << failures << " / " << jobs.size()
			<< " descriptors failed.\n";
		return report.str();
	}
}
