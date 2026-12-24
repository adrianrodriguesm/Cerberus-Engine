#include "pch.h"
#include "GeometryPool.h"

#include "Renderer/Core/Renderer.h"
#include "Renderer/Memory/DeferredResourceDeletionQueue.h"
#include "Renderer/RHI/Command/TransferCommandList.h"
#include "Renderer/RHI/Command/TransientCommandBuffer.h"
#include "Renderer/RHI/ResourceManager.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <glm/gtc/packing.hpp>

namespace cerberus
{
	namespace
	{
		uint32_t PackOctahedralDirection(const glm::vec3& direction)
		{
			const float absoluteSum = glm::abs(direction.x) + glm::abs(direction.y) + glm::abs(direction.z);
			// packSnorm2x16 emits [-32767, 32767], leaving -32768 reserved.
			// Preserve missing basis vectors (e.g. imported meshes without tangents).
			constexpr uint32_t invalidDirection = 0x80008000u;
			if (!std::isfinite(absoluteSum) || absoluteSum <= 0.0f)
				return invalidDirection;

			const glm::vec3 projected = direction / absoluteSum;
			glm::vec2 oct(projected.x, projected.y);
			if (projected.z < 0.0f)
			{
				const glm::vec2 sign(oct.x >= 0.0f ? 1.0f : -1.0f,
					oct.y >= 0.0f ? 1.0f : -1.0f);
				oct = (glm::vec2(1.0f) - glm::abs(glm::vec2(oct.y, oct.x))) * sign;
			}
			return glm::packSnorm2x16(oct);
		}

		struct UploadRegion
		{
			const GPUBuffer* Destination;
			uint64_t DestinationByteOffset;
			uint64_t ByteCount;
			const void* Source;
			uint64_t StagingByteOffset = 0;
		};

		template<typename T>
		UploadRegion MakeUploadRegion(Handle<GPUBuffer> target, uint32_t firstElement, std::span<const T> source)
		{
			return { ResourceManager::GetBuffer(target), uint64_t(firstElement) * sizeof(T), source.size_bytes(), source.data() };
		}

		bool ValidateHierarchyRanges(const GeometryAllocation& allocation, std::span<const GPUClusterHierarchy> hierarchies)
		{
			uint64_t clusters = 0;
			uint64_t groups = 0;
			uint64_t nodes = 0;
			for (const GPUClusterHierarchy& descriptor : hierarchies)
			{
				if (descriptor.ClusterOffset != clusters || descriptor.GroupOffset != groups || descriptor.NodeOffset != nodes ||
					descriptor.LevelZeroClusterCount > descriptor.ClusterCount || descriptor.RootCount > descriptor.NodeCount)
				{
					return false;
				}

				if (descriptor.ClusterCount == 0)
				{
					if (descriptor.GroupCount != 0 || descriptor.NodeCount != 0)
					{
						return false;
					}
					continue;
				}
				if (descriptor.GroupCount == 0 || descriptor.RootCount == 0 || descriptor.LevelZeroClusterCount == 0)
				{
					return false;
				}

				clusters += descriptor.ClusterCount;
				groups += descriptor.GroupCount;
				nodes += descriptor.NodeCount;
			}
			return clusters == allocation.MeshletCount && groups == allocation.ClusterGroupCount && nodes == allocation.ClusterNodeCount;
		}

		void WritePackedVertices(uint8_t* destination, std::span<const MeshVertex> vertices)
		{
			for (const MeshVertex& source : vertices)
			{
				const GPUMeshVertex vertex{
					{ source.Position.x, source.Position.y, source.Position.z },
					PackOctahedralDirection(source.Normal),
					PackOctahedralDirection(source.Tangent),
					PackOctahedralDirection(source.Binormal),
					{ source.Texcoord.x, source.Texcoord.y }
				};
				std::memcpy(destination, &vertex, sizeof(vertex));
				destination += sizeof(vertex);
			}
		}

		void WriteHierarchyDescriptors(uint8_t* destination, std::span<const GPUClusterHierarchy> hierarchies,
									   const GeometryAllocation& allocation)
		{
			// Validated ranges fit the pool allocation. Only the descriptor bases become pool-relative.
			for (GPUClusterHierarchy descriptor : hierarchies)
			{
				descriptor.ClusterOffset += allocation.MeshletOffset;
				descriptor.GroupOffset += allocation.ClusterGroupOffset;
				descriptor.NodeOffset += allocation.ClusterNodeOffset;
				std::memcpy(destination, &descriptor, sizeof(descriptor));
				destination += sizeof(descriptor);
			}
		}
	}

	void GeometryPool::FreeList::Init(uint32_t capacity)
	{
		Capacity = capacity;
		Regions = { { 0u, capacity } };
		UsedElements = 0;
	}

	bool GeometryPool::FreeList::Allocate(uint32_t count, uint32_t& outOffset)
	{
		if (count == 0)
		{
			outOffset = 0;
			return true;
		}

		for (size_t i = 0; i < Regions.size(); ++i)
		{
			if (Regions[i].Count < count)
			{
				continue;
			}

			outOffset = Regions[i].Offset;
			if (Regions[i].Count == count)
			{
				Regions.erase(Regions.begin() + i);
			}
			else
			{
				Regions[i].Offset += count;
				Regions[i].Count -= count;
			}

			UsedElements += count;
			return true;
		}

		return false;
	}

	void GeometryPool::FreeList::Free(uint32_t offset, uint32_t count)
	{
		if (count == 0)
		{
			return;
		}

		CORE_ASSERT(UsedElements >= count, "GeometryPool free list underflow");
		UsedElements -= count;

		// Sorted regions allow coalescing with adjacent neighbors only.
		const auto insertAt = std::lower_bound(Regions.begin(), Regions.end(), offset,
			[](const FreeRegion& region, uint32_t value) { return region.Offset < value; });

		auto inserted = Regions.insert(insertAt, FreeRegion{ offset, count });

		if (inserted != Regions.end() - 1)
		{
			auto next = inserted + 1;
			if (inserted->Offset + inserted->Count == next->Offset)
			{
				inserted->Count += next->Count;
				Regions.erase(next);
			}
		}
		if (inserted != Regions.begin())
		{
			auto prev = inserted - 1;
			if (prev->Offset + prev->Count == inserted->Offset)
			{
				prev->Count += inserted->Count;
				Regions.erase(inserted);
			}
		}
	}

	GeometryPool::GeometryPool(const GeometryPoolSpecification& spec)
	{
		m_VertexFreeList.Init(spec.VertexCapacityBytes / VertexStrideBytes);
		m_IndexFreeList.Init(spec.IndexCapacityBytes / sizeof(uint32_t));
		m_MeshletFreeList.Init(spec.MeshletCapacityBytes / MeshletBytesPerElement);
		m_MeshletVertexReferenceFreeList.Init(spec.MeshletVertexReferenceCapacityBytes / sizeof(uint32_t));
		m_MeshletLocalTriangleFreeList.Init(spec.MeshletLocalTriangleCapacityBytes);
		m_ClusterGroupFreeList.Init(spec.ClusterGroupCapacityBytes / sizeof(GPUClusterGroup));
		m_ClusterNodeFreeList.Init(spec.ClusterNodeCapacityBytes / sizeof(GPUClusterBVHNode));
		m_ClusterHierarchyFreeList.Init(spec.ClusterHierarchyCapacityBytes / sizeof(GPUClusterHierarchy));

		const auto createBuffer = [](const char* name, const FreeList& regions, uint32_t stride,
									 GPUBufferUsage usage = GPUBufferUsage::StorageBufferUsage)
		{
			GPUBufferSpecification buffer;
			buffer.DebugName = name;
			buffer.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
			buffer.Size = regions.Capacity * stride;
			buffer.Usage = usage;
			return ResourceManager::CreateBuffer(buffer);
		};

		m_VertexBuffer = createBuffer("GeometryPool Vertices", m_VertexFreeList, VertexStrideBytes, GPUBufferUsage::VertexBufferUsage);
		m_IndexBuffer = createBuffer("GeometryPool Indices", m_IndexFreeList, sizeof(uint32_t), GPUBufferUsage::IndexBufferUsage);
		m_MeshletBoundsBuffer = createBuffer("GeometryPool Meshlet Bounds", m_MeshletFreeList, sizeof(GPUMeshletBounds));
		m_ClusterIndexRangeBuffer = createBuffer("GeometryPool Cluster Index Ranges", m_MeshletFreeList, sizeof(ClusterIndexRange));
		m_ClusterLocalGeometryRangeBuffer = createBuffer("GeometryPool Cluster Local Geometry Ranges",
			m_MeshletFreeList, sizeof(ClusterLocalGeometryRange));
		m_ClusterLinkBuffer = createBuffer("GeometryPool Cluster Links", m_MeshletFreeList, sizeof(GPUClusterLink));
		m_MeshletVertexReferencesBuffer = createBuffer("GeometryPool Meshlet Vertex References",
			m_MeshletVertexReferenceFreeList, sizeof(uint32_t));
		m_MeshletLocalTrianglesBuffer = createBuffer("GeometryPool Meshlet Local Triangles",
			m_MeshletLocalTriangleFreeList, sizeof(uint8_t));
		m_ClusterGroupBuffer = createBuffer("GeometryPool Cluster Groups", m_ClusterGroupFreeList, sizeof(GPUClusterGroup));
		m_ClusterNodeBuffer = createBuffer("GeometryPool Cluster BVH Nodes", m_ClusterNodeFreeList, sizeof(GPUClusterBVHNode));
		m_ClusterHierarchyBuffer = createBuffer("GeometryPool Cluster Hierarchies", m_ClusterHierarchyFreeList, sizeof(GPUClusterHierarchy));
	}

	GeometryPool::~GeometryPool()
	{
		ResourceManager::DestroyBuffer(m_VertexBuffer);
		ResourceManager::DestroyBuffer(m_IndexBuffer);
		ResourceManager::DestroyBuffer(m_MeshletBoundsBuffer);
		ResourceManager::DestroyBuffer(m_ClusterIndexRangeBuffer);
		ResourceManager::DestroyBuffer(m_ClusterLocalGeometryRangeBuffer);
		ResourceManager::DestroyBuffer(m_MeshletVertexReferencesBuffer);
		ResourceManager::DestroyBuffer(m_MeshletLocalTrianglesBuffer);
		ResourceManager::DestroyBuffer(m_ClusterLinkBuffer);
		ResourceManager::DestroyBuffer(m_ClusterGroupBuffer);
		ResourceManager::DestroyBuffer(m_ClusterNodeBuffer);
		ResourceManager::DestroyBuffer(m_ClusterHierarchyBuffer);
	}

	GeometryAllocation GeometryPool::Allocate(const GeometryUploadData& data)
	{
		const size_t clusters = data.MeshletBounds.size();
		const bool flatOnly = data.Hierarchies.empty() && data.ClusterLinks.empty() && data.ClusterGroups.empty() && data.ClusterNodes.empty();
		const bool completeHierarchy = !data.Hierarchies.empty() && !data.ClusterGroups.empty() && !data.ClusterNodes.empty() &&
			clusters > 0 && data.ClusterLinks.size() == clusters;
		if (data.Vertices.empty() || data.ClusterIndexRanges.size() != clusters || data.ClusterLocalGeometryRanges.size() != clusters ||
			(!flatOnly && !completeHierarchy))
		{
			NV_CORE_ERROR("[GeometryPool] Inconsistent geometry or cluster upload tables");
			return {};
		}

		// Record a count only after successful allocation so rollback never frees an unowned range.
		const auto reserve = [](FreeList& regions, size_t requested, uint32_t& offset, uint32_t& count, const char* name)
		{
			if (requested > regions.Capacity || !regions.Allocate(static_cast<uint32_t>(requested), offset))
			{
				NV_CORE_ERROR("[GeometryPool] Out of {} space: requested {}, {}/{} used",
					name, requested, regions.UsedElements, regions.Capacity);
				return false;
			}
			count = static_cast<uint32_t>(requested);
			return true;
		};

		GeometryAllocation allocation{};
		if (!reserve(m_VertexFreeList, data.Vertices.size(), allocation.VertexOffset, allocation.VertexCount, "vertices") ||
			!reserve(m_IndexFreeList, data.Indices.size(), allocation.IndexOffset, allocation.IndexCount, "indices") ||
			!reserve(m_MeshletFreeList, clusters, allocation.MeshletOffset, allocation.MeshletCount, "cluster slots") ||
			!reserve(m_MeshletVertexReferenceFreeList, data.MeshletVertexReferences.size(),
				allocation.MeshletVertexReferenceOffset, allocation.MeshletVertexReferenceCount, "vertex references") ||
			!reserve(m_MeshletLocalTriangleFreeList, data.MeshletLocalTriangles.size(),
				allocation.MeshletLocalTriangleByteOffset, allocation.MeshletLocalTriangleByteCount, "local triangle bytes") ||
			!reserve(m_ClusterGroupFreeList, data.ClusterGroups.size(),
				allocation.ClusterGroupOffset, allocation.ClusterGroupCount, "cluster groups") ||
			!reserve(m_ClusterNodeFreeList, data.ClusterNodes.size(),
				allocation.ClusterNodeOffset, allocation.ClusterNodeCount, "cluster BVH nodes") ||
			!reserve(m_ClusterHierarchyFreeList, data.Hierarchies.size(),
				allocation.ClusterHierarchyOffset, allocation.ClusterHierarchyCount, "cluster hierarchies"))
		{
			ReleaseRegions(allocation);
			return {};
		}
		return allocation;
	}

	GeometryAllocation GeometryPool::AllocateAndUpload(const GeometryUploadData& data)
	{
		const GeometryAllocation allocation = Allocate(data);
		if (!allocation.IsValid())
		{
			return {};
		}
		if (!Upload(allocation, data))
		{
			// Upload can reject a source only before submitting its copies.
			ReleaseRegions(allocation);
			return {};
		}
		return allocation;
	}

	bool GeometryPool::Upload(const GeometryAllocation& allocation, const GeometryUploadData& data)
	{
		if (!data.Hierarchies.empty() && !ValidateHierarchyRanges(allocation, data.Hierarchies))
		{
			NV_CORE_ERROR("[GeometryPool] Hierarchy descriptors do not cover the allocated cluster, group and node ranges");
			return false;
		}

		const GPUBuffer* vertexBuffer = ResourceManager::GetBuffer(m_VertexBuffer);
		const GPUBuffer* hierarchyBuffer = ResourceManager::GetBuffer(m_ClusterHierarchyBuffer);
		// Keep the variable-length byte stream last. Other streams start on four-byte boundaries.
		UploadRegion regions[] = {
			{ vertexBuffer, uint64_t(allocation.VertexOffset) * VertexStrideBytes,
				uint64_t(allocation.VertexCount) * VertexStrideBytes, nullptr },
			MakeUploadRegion(m_IndexBuffer, allocation.IndexOffset, data.Indices),
			MakeUploadRegion(m_MeshletBoundsBuffer, allocation.MeshletOffset, data.MeshletBounds),
			MakeUploadRegion(m_ClusterIndexRangeBuffer, allocation.MeshletOffset, data.ClusterIndexRanges),
			MakeUploadRegion(m_ClusterLocalGeometryRangeBuffer, allocation.MeshletOffset, data.ClusterLocalGeometryRanges),
			MakeUploadRegion(m_MeshletVertexReferencesBuffer, allocation.MeshletVertexReferenceOffset, data.MeshletVertexReferences),
			MakeUploadRegion(m_ClusterLinkBuffer, allocation.MeshletOffset, data.ClusterLinks),
			MakeUploadRegion(m_ClusterGroupBuffer, allocation.ClusterGroupOffset, data.ClusterGroups),
			MakeUploadRegion(m_ClusterNodeBuffer, allocation.ClusterNodeOffset, data.ClusterNodes),
			MakeUploadRegion(m_ClusterHierarchyBuffer, allocation.ClusterHierarchyOffset, data.Hierarchies),
			MakeUploadRegion(m_MeshletLocalTrianglesBuffer, allocation.MeshletLocalTriangleByteOffset, data.MeshletLocalTriangles)
		};

		uint64_t stagingBytes = 0;
		for (UploadRegion& region : regions)
		{
			if (region.ByteCount == 0)
			{
				continue;
			}
			const GPUBuffer* target = region.Destination;
			if (!target || !target->Buffer || region.DestinationByteOffset + region.ByteCount > target->Size)
			{
				NV_CORE_ERROR("[GeometryPool] Invalid upload destination at byte {} for {} bytes",
					region.DestinationByteOffset, region.ByteCount);
				return false;
			}
			region.StagingByteOffset = stagingBytes;
			stagingBytes += region.ByteCount;
		}
		if (stagingBytes > std::numeric_limits<uint32_t>::max())
		{
			NV_CORE_ERROR("[GeometryPool] Staging size exceeds the 32-bit buffer limit: {} bytes", stagingBytes);
			return false;
		}

		GPUBufferSpecification stagingSpec;
		stagingSpec.DebugName = "GeometryPool Staging";
		stagingSpec.MemoryUsage = VMA_MEMORY_USAGE_CPU_TO_GPU;
		stagingSpec.Size = static_cast<uint32_t>(stagingBytes);
		stagingSpec.Usage = GPUBufferUsage::StagingUsage;
		const Handle<GPUBuffer> stagingHandle = ResourceManager::CreateBuffer(stagingSpec);
		const GPUBuffer* staging = ResourceManager::GetBuffer(stagingHandle);
		if (!staging || !staging->Buffer || !staging->Allocation)
		{
			NV_CORE_ERROR("[GeometryPool] Cannot allocate {} staging bytes", stagingBytes);
			ResourceManager::DestroyBuffer(stagingHandle);
			return false;
		}

		ResourceAllocator allocator("GeometryPool Staging");
		uint8_t* mapped = allocator.MapMemory<uint8_t>(staging->Allocation);
		if (!mapped)
		{
			NV_CORE_ERROR("[GeometryPool] Cannot map {} staging bytes", stagingBytes);
			ResourceManager::DestroyBuffer(stagingHandle);
			return false;
		}

		for (const UploadRegion& region : regions)
		{
			if (region.ByteCount == 0)
			{
				continue;
			}
			uint8_t* destination = mapped + region.StagingByteOffset;
			if (region.Destination == vertexBuffer)
			{
				WritePackedVertices(destination, data.Vertices);
			}
			else if (region.Destination == hierarchyBuffer)
			{
				WriteHierarchyDescriptors(destination, data.Hierarchies, allocation);
			}
			else
			{
				std::memcpy(destination, region.Source, region.ByteCount);
			}
		}

		const bool flushed = allocator.FlushMemory(staging->Allocation);
		allocator.UnmapMemory(staging->Allocation);
		if (!flushed)
		{
			NV_CORE_ERROR("[GeometryPool] Failed to flush {} staging bytes", stagingBytes);
			ResourceManager::DestroyBuffer(stagingHandle);
			return false;
		}

		TransientCommandBuffer copyCmd = Renderer::GetTransientCommandExecutor().BeginGraphics();
		TransferCommandList transfer(copyCmd.GetRecordingView());
		for (const UploadRegion& region : regions)
		{
			if (region.ByteCount > 0)
			{
				transfer.CopyBuffer(staging->Buffer, region.Destination->Buffer, region.ByteCount,
					region.StagingByteOffset, region.DestinationByteOffset);
			}
		}
		copyCmd.SubmitAndWait();
		ResourceManager::DestroyBuffer(stagingHandle);
		return true;
	}

	void GeometryPool::Free(const GeometryAllocation& allocation)
	{
		if (!allocation.IsValid())
		{
			return;
		}

		DeferredResourceDeletionQueue::SubmitCurrentFrame([this, allocation]()
		{
			ReleaseRegions(allocation);
		});
	}

	void GeometryPool::ReleaseRegions(const GeometryAllocation& allocation)
	{
		m_VertexFreeList.Free(allocation.VertexOffset, allocation.VertexCount);
		m_IndexFreeList.Free(allocation.IndexOffset, allocation.IndexCount);
		m_MeshletFreeList.Free(allocation.MeshletOffset, allocation.MeshletCount);
		m_MeshletVertexReferenceFreeList.Free(allocation.MeshletVertexReferenceOffset, allocation.MeshletVertexReferenceCount);
		m_MeshletLocalTriangleFreeList.Free(allocation.MeshletLocalTriangleByteOffset, allocation.MeshletLocalTriangleByteCount);
		m_ClusterGroupFreeList.Free(allocation.ClusterGroupOffset, allocation.ClusterGroupCount);
		m_ClusterNodeFreeList.Free(allocation.ClusterNodeOffset, allocation.ClusterNodeCount);
		m_ClusterHierarchyFreeList.Free(allocation.ClusterHierarchyOffset, allocation.ClusterHierarchyCount);
	}

	uint64_t GeometryPool::GetVertexBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_VertexBuffer);
		CORE_ASSERT(buffer, "GeometryPool vertex buffer is invalid");
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	uint64_t GeometryPool::GetIndexBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_IndexBuffer);
		CORE_ASSERT(buffer, "GeometryPool index buffer is invalid");
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	uint64_t GeometryPool::GetMeshletBoundsBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_MeshletBoundsBuffer);
		CORE_ASSERT(buffer, "GeometryPool meshlet bounds buffer is invalid");
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	uint64_t GeometryPool::GetClusterIndexRangeBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_ClusterIndexRangeBuffer);
		CORE_ASSERT(buffer, "GeometryPool cluster index range buffer is invalid");
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	uint64_t GeometryPool::GetMeshletVertexReferencesBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_MeshletVertexReferencesBuffer);
		CORE_ASSERT(buffer, "GeometryPool meshlet vertex-reference buffer is invalid");
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	uint64_t GeometryPool::GetMeshletLocalTrianglesBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_MeshletLocalTrianglesBuffer);
		CORE_ASSERT(buffer, "GeometryPool meshlet local-triangle buffer is invalid");
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	uint64_t GeometryPool::GetClusterLocalGeometryRangeBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_ClusterLocalGeometryRangeBuffer);
		CORE_ASSERT(buffer, "GeometryPool cluster local geometry range buffer is invalid");
		return buffer ? static_cast<uint64_t>(buffer->GetDeviceAddress()) : 0;
	}

	GeometryPool::Stats GeometryPool::GetStats() const
	{
		Stats stats;
		stats.UsedVertexBytes = static_cast<uint64_t>(m_VertexFreeList.UsedElements) * VertexStrideBytes;
		stats.CapacityVertexBytes = static_cast<uint64_t>(m_VertexFreeList.Capacity) * VertexStrideBytes;
		stats.UsedIndexBytes = static_cast<uint64_t>(m_IndexFreeList.UsedElements) * sizeof(uint32_t);
		stats.CapacityIndexBytes = static_cast<uint64_t>(m_IndexFreeList.Capacity) * sizeof(uint32_t);
		stats.UsedMeshletBytes = static_cast<uint64_t>(m_MeshletFreeList.UsedElements) * MeshletBytesPerElement;
		stats.CapacityMeshletBytes = static_cast<uint64_t>(m_MeshletFreeList.Capacity) * MeshletBytesPerElement;
		stats.UsedMeshletVertexReferenceBytes = static_cast<uint64_t>(m_MeshletVertexReferenceFreeList.UsedElements) * sizeof(uint32_t);
		stats.CapacityMeshletVertexReferenceBytes = static_cast<uint64_t>(m_MeshletVertexReferenceFreeList.Capacity) * sizeof(uint32_t);
		stats.UsedMeshletLocalTriangleBytes = static_cast<uint64_t>(m_MeshletLocalTriangleFreeList.UsedElements);
		stats.CapacityMeshletLocalTriangleBytes = static_cast<uint64_t>(m_MeshletLocalTriangleFreeList.Capacity);
		stats.UsedClusterGroupBytes = uint64_t(m_ClusterGroupFreeList.UsedElements) * sizeof(GPUClusterGroup);
		stats.CapacityClusterGroupBytes = uint64_t(m_ClusterGroupFreeList.Capacity) * sizeof(GPUClusterGroup);
		stats.UsedClusterNodeBytes = uint64_t(m_ClusterNodeFreeList.UsedElements) * sizeof(GPUClusterBVHNode);
		stats.CapacityClusterNodeBytes = uint64_t(m_ClusterNodeFreeList.Capacity) * sizeof(GPUClusterBVHNode);
		stats.UsedClusterHierarchyBytes = uint64_t(m_ClusterHierarchyFreeList.UsedElements) * sizeof(GPUClusterHierarchy);
		stats.CapacityClusterHierarchyBytes = uint64_t(m_ClusterHierarchyFreeList.Capacity) * sizeof(GPUClusterHierarchy);
		return stats;
	}
}
