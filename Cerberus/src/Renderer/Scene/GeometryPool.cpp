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

	GeometryPool::GeometryPool(uint32_t vertexCapacityBytes, uint32_t indexCapacityBytes, uint32_t meshletCapacityBytes,
		uint32_t meshletVertexReferenceCapacityBytes, uint32_t meshletLocalTriangleCapacityBytes)
	{
		const uint32_t vertexCapacityCount = vertexCapacityBytes / VertexStrideBytes;
		const uint32_t indexCapacityCount = indexCapacityBytes / sizeof(uint32_t);
		// Bounds, range and local-range buffers share this one count/FreeList.
		const uint32_t meshletCapacityCount = meshletCapacityBytes / MeshletBytesPerElement;
		m_VertexFreeList.Init(vertexCapacityCount);
		m_IndexFreeList.Init(indexCapacityCount);
		m_MeshletFreeList.Init(meshletCapacityCount);

		const uint32_t meshletVertexReferenceCapacityCount = meshletVertexReferenceCapacityBytes / static_cast<uint32_t>(sizeof(uint32_t));
		m_MeshletVertexReferenceFreeList.Init(meshletVertexReferenceCapacityCount);
		m_MeshletLocalTriangleFreeList.Init(meshletLocalTriangleCapacityBytes);

		GPUBufferSpecification vertexSpec;
		vertexSpec.DebugName = "GeometryPool Vertices";
		vertexSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		vertexSpec.Size = vertexCapacityCount * VertexStrideBytes;
		vertexSpec.Usage = GPUBufferUsage::VertexBufferUsage;
		m_VertexBuffer = ResourceManager::CreateBuffer(vertexSpec);

		GPUBufferSpecification indexSpec;
		indexSpec.DebugName = "GeometryPool Indices";
		indexSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		indexSpec.Size = indexCapacityCount * static_cast<uint32_t>(sizeof(uint32_t));
		indexSpec.Usage = GPUBufferUsage::IndexBufferUsage;
		m_IndexBuffer = ResourceManager::CreateBuffer(indexSpec);

		GPUBufferSpecification meshletBoundsSpec;
		meshletBoundsSpec.DebugName = "GeometryPool Meshlet Bounds";
		meshletBoundsSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		meshletBoundsSpec.Size = meshletCapacityCount * static_cast<uint32_t>(sizeof(GPUMeshletBounds));
		meshletBoundsSpec.Usage = GPUBufferUsage::StorageBufferUsage;
		m_MeshletBoundsBuffer = ResourceManager::CreateBuffer(meshletBoundsSpec);

		GPUBufferSpecification meshletRangeSpec;
		meshletRangeSpec.DebugName = "GeometryPool Meshlet Ranges";
		meshletRangeSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		meshletRangeSpec.Size = meshletCapacityCount * static_cast<uint32_t>(sizeof(MeshletRange));
		meshletRangeSpec.Usage = GPUBufferUsage::StorageBufferUsage;
		m_MeshletRangeBuffer = ResourceManager::CreateBuffer(meshletRangeSpec);

		GPUBufferSpecification meshletLocalRangeSpec;
		meshletLocalRangeSpec.DebugName = "GeometryPool Meshlet Local Ranges";
		meshletLocalRangeSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		meshletLocalRangeSpec.Size = meshletCapacityCount * static_cast<uint32_t>(sizeof(MeshletLocalRange));
		meshletLocalRangeSpec.Usage = GPUBufferUsage::StorageBufferUsage;
		m_MeshletLocalRangeBuffer = ResourceManager::CreateBuffer(meshletLocalRangeSpec);

		GPUBufferSpecification meshletVertexReferencesSpec;
		meshletVertexReferencesSpec.DebugName = "GeometryPool Meshlet Vertex References";
		meshletVertexReferencesSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		meshletVertexReferencesSpec.Size = meshletVertexReferenceCapacityCount * static_cast<uint32_t>(sizeof(uint32_t));
		meshletVertexReferencesSpec.Usage = GPUBufferUsage::StorageBufferUsage;
		m_MeshletVertexReferencesBuffer = ResourceManager::CreateBuffer(meshletVertexReferencesSpec);

		GPUBufferSpecification meshletLocalTrianglesSpec;
		meshletLocalTrianglesSpec.DebugName = "GeometryPool Meshlet Local Triangles";
		meshletLocalTrianglesSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		meshletLocalTrianglesSpec.Size = meshletLocalTriangleCapacityBytes;
		meshletLocalTrianglesSpec.Usage = GPUBufferUsage::StorageBufferUsage;
		m_MeshletLocalTrianglesBuffer = ResourceManager::CreateBuffer(meshletLocalTrianglesSpec);
	}

	GeometryPool::~GeometryPool()
	{
		ResourceManager::DestroyBuffer(m_VertexBuffer);
		ResourceManager::DestroyBuffer(m_IndexBuffer);
		ResourceManager::DestroyBuffer(m_MeshletBoundsBuffer);
		ResourceManager::DestroyBuffer(m_MeshletRangeBuffer);
		ResourceManager::DestroyBuffer(m_MeshletLocalRangeBuffer);
		ResourceManager::DestroyBuffer(m_MeshletVertexReferencesBuffer);
		ResourceManager::DestroyBuffer(m_MeshletLocalTrianglesBuffer);
	}

	GeometryAllocation GeometryPool::Allocate(const GeometryUploadData& data)
	{
		if (data.Vertices.size() > std::numeric_limits<uint32_t>::max())
		{
			NV_CORE_ERROR("[GeometryPool] Vertex count exceeds the 32-bit allocation range");
			return {};
		}
		const uint32_t vertexCount = static_cast<uint32_t>(data.Vertices.size());
		const uint32_t indexCount = static_cast<uint32_t>(data.Indices.size());
		const uint32_t meshletCount = static_cast<uint32_t>(data.MeshletBounds.size());
		const uint32_t meshletVertexReferenceCount = static_cast<uint32_t>(data.MeshletVertexReferences.size());
		const uint32_t meshletLocalTriangleByteCount = static_cast<uint32_t>(data.MeshletLocalTriangles.size());

		GeometryAllocation allocation;
		allocation.VertexCount = vertexCount;
		allocation.IndexCount = indexCount;
		allocation.MeshletCount = meshletCount;
		allocation.MeshletVertexReferenceCount = meshletVertexReferenceCount;
		allocation.MeshletLocalTriangleByteCount = meshletLocalTriangleByteCount;

		// Capacity exhaustion is a runtime/content limit; roll back partial allocations and return empty.
		const bool vertexOk = m_VertexFreeList.Allocate(vertexCount, allocation.VertexOffset);
		if (!vertexOk)
		{
			NV_CORE_ERROR("[GeometryPool] Out of vertex space: requested {0} vertices, {1}/{2} used",
				vertexCount, m_VertexFreeList.UsedElements, m_VertexFreeList.Capacity);
			return {};
		}

		const bool indexOk = m_IndexFreeList.Allocate(indexCount, allocation.IndexOffset);
		if (!indexOk)
		{
			NV_CORE_ERROR("[GeometryPool] Out of index space: requested {0} indices, {1}/{2} used",
				indexCount, m_IndexFreeList.UsedElements, m_IndexFreeList.Capacity);
			m_VertexFreeList.Free(allocation.VertexOffset, vertexCount);
			return {};
		}

		const bool meshletOk = m_MeshletFreeList.Allocate(meshletCount, allocation.MeshletOffset);
		if (!meshletOk)
		{
			NV_CORE_ERROR("[GeometryPool] Out of meshlet space: requested {0} meshlets, {1}/{2} used",
				meshletCount, m_MeshletFreeList.UsedElements, m_MeshletFreeList.Capacity);
			m_VertexFreeList.Free(allocation.VertexOffset, vertexCount);
			m_IndexFreeList.Free(allocation.IndexOffset, indexCount);
			return {};
		}

		const bool vertexReferenceOk = m_MeshletVertexReferenceFreeList.Allocate(meshletVertexReferenceCount, allocation.MeshletVertexReferenceOffset);
		if (!vertexReferenceOk)
		{
			NV_CORE_ERROR("[GeometryPool] Out of meshlet vertex-reference space: requested {0}, {1}/{2} used",
				meshletVertexReferenceCount, m_MeshletVertexReferenceFreeList.UsedElements, m_MeshletVertexReferenceFreeList.Capacity);
			m_VertexFreeList.Free(allocation.VertexOffset, vertexCount);
			m_IndexFreeList.Free(allocation.IndexOffset, indexCount);
			m_MeshletFreeList.Free(allocation.MeshletOffset, meshletCount);
			return {};
		}

		const bool localTriangleOk = m_MeshletLocalTriangleFreeList.Allocate(meshletLocalTriangleByteCount, allocation.MeshletLocalTriangleByteOffset);
		if (!localTriangleOk)
		{
			NV_CORE_ERROR("[GeometryPool] Out of meshlet local-triangle space: requested {0} bytes, {1}/{2} used",
				meshletLocalTriangleByteCount, m_MeshletLocalTriangleFreeList.UsedElements, m_MeshletLocalTriangleFreeList.Capacity);
			m_VertexFreeList.Free(allocation.VertexOffset, vertexCount);
			m_IndexFreeList.Free(allocation.IndexOffset, indexCount);
			m_MeshletFreeList.Free(allocation.MeshletOffset, meshletCount);
			m_MeshletVertexReferenceFreeList.Free(allocation.MeshletVertexReferenceOffset, meshletVertexReferenceCount);
			return {};
		}

		return allocation;
	}

	void GeometryPool::Upload(const GeometryAllocation& allocation, const GeometryUploadData& data)
	{
		// Kept in uint64_t until stagingSize64 is validated below: narrowing any
		// one of these before summing would let it wrap silently on its own.
		const uint64_t vertexDataSize64 = uint64_t(data.Vertices.size()) * VertexStrideBytes;
		const uint64_t indexDataSize64 = data.Indices.size_bytes();
		const uint64_t meshletBoundsDataSize64 = data.MeshletBounds.size_bytes();
		const uint64_t meshletRangeDataSize64 = data.MeshletRanges.size_bytes();
		const uint64_t meshletLocalRangeDataSize64 = data.MeshletLocalRanges.size_bytes();
		const uint64_t meshletVertexReferenceDataSize64 = data.MeshletVertexReferences.size_bytes();
		const uint64_t meshletLocalTriangleDataSize64 = data.MeshletLocalTriangles.size();

		const uint64_t stagingSize64 = vertexDataSize64 + indexDataSize64 + meshletBoundsDataSize64 + meshletRangeDataSize64
			+ meshletVertexReferenceDataSize64 + meshletLocalTriangleDataSize64 + meshletLocalRangeDataSize64;
		CORE_ASSERT(stagingSize64 <= std::numeric_limits<uint32_t>::max(), "GeometryPool::Upload staging size exceeds GPUBufferSpecification::Size's 32-bit range");

		// Each term is <= the validated sum, so narrowing here is lossless.
		const uint32_t vertexDataSize = static_cast<uint32_t>(vertexDataSize64);
		const uint32_t indexDataSize = static_cast<uint32_t>(indexDataSize64);
		const uint32_t meshletBoundsDataSize = static_cast<uint32_t>(meshletBoundsDataSize64);
		const uint32_t meshletRangeDataSize = static_cast<uint32_t>(meshletRangeDataSize64);
		const uint32_t meshletLocalRangeDataSize = static_cast<uint32_t>(meshletLocalRangeDataSize64);
		const uint32_t meshletVertexReferenceDataSize = static_cast<uint32_t>(meshletVertexReferenceDataSize64);
		const uint32_t meshletLocalTriangleDataSize = static_cast<uint32_t>(meshletLocalTriangleDataSize64);
		const uint32_t stagingSize = static_cast<uint32_t>(stagingSize64);

		CORE_ASSERT(vertexDataSize == allocation.VertexCount * VertexStrideBytes, "GeometryPool::Upload vertex size mismatch");
		CORE_ASSERT(indexDataSize == allocation.IndexCount * static_cast<uint32_t>(sizeof(uint32_t)), "GeometryPool::Upload index size mismatch");
		CORE_ASSERT(meshletBoundsDataSize == allocation.MeshletCount * sizeof(GPUMeshletBounds), "GeometryPool::Upload meshlet bounds size mismatch");
		CORE_ASSERT(meshletRangeDataSize == allocation.MeshletCount * sizeof(MeshletRange), "GeometryPool::Upload meshlet range size mismatch");
		CORE_ASSERT(meshletLocalRangeDataSize == allocation.MeshletCount * sizeof(MeshletLocalRange), "GeometryPool::Upload meshlet local range size mismatch");
		CORE_ASSERT(meshletVertexReferenceDataSize == allocation.MeshletVertexReferenceCount * sizeof(uint32_t), "GeometryPool::Upload meshlet vertex reference size mismatch");
		CORE_ASSERT(meshletLocalTriangleDataSize == allocation.MeshletLocalTriangleByteCount, "GeometryPool::Upload meshlet local triangle size mismatch");

		GPUBuffer* vertexBuffer = ResourceManager::GetBuffer(m_VertexBuffer);
		GPUBuffer* indexBuffer = ResourceManager::GetBuffer(m_IndexBuffer);
		CORE_ASSERT(vertexBuffer && indexBuffer, "GeometryPool buffers are invalid");

		GPUBufferSpecification stagingSpec;
		stagingSpec.DebugName = "GeometryPool Staging";
		stagingSpec.MemoryUsage = VMA_MEMORY_USAGE_CPU_TO_GPU;
		stagingSpec.Size = stagingSize;
		stagingSpec.Usage = GPUBufferUsage::StagingUsage;
		Handle<GPUBuffer> stagingHandle = ResourceManager::CreateBuffer(stagingSpec);
		GPUBuffer* staging = ResourceManager::GetBuffer(stagingHandle);

		ResourceAllocator allocator("GeometryPool Staging");
		uint8_t* dest = allocator.MapMemory<uint8_t>(staging->Allocation);
		// Pack directly into staging memory, without a second mesh-sized CPU array.
		for (size_t i = 0; i < data.Vertices.size(); ++i)
		{
			const MeshVertex& source = data.Vertices[i];
			const GPUMeshVertex vertex{
				{ source.Position.x, source.Position.y, source.Position.z },
				PackOctahedralDirection(source.Normal),
				PackOctahedralDirection(source.Tangent),
				PackOctahedralDirection(source.Binormal),
				{ source.Texcoord.x, source.Texcoord.y }
			};
			std::memcpy(dest + i * VertexStrideBytes, &vertex, sizeof(vertex));
		}
		std::memcpy(dest + vertexDataSize, data.Indices.data(), indexDataSize);
		uint32_t stagingWriteOffset = vertexDataSize + indexDataSize;
		if (meshletBoundsDataSize > 0)
		{
			std::memcpy(dest + stagingWriteOffset, data.MeshletBounds.data(), meshletBoundsDataSize);
			std::memcpy(dest + stagingWriteOffset + meshletBoundsDataSize, data.MeshletRanges.data(), meshletRangeDataSize);
			std::memcpy(dest + stagingWriteOffset + meshletBoundsDataSize + meshletRangeDataSize, data.MeshletLocalRanges.data(), meshletLocalRangeDataSize);
		}
		stagingWriteOffset += meshletBoundsDataSize + meshletRangeDataSize + meshletLocalRangeDataSize;
		if (meshletVertexReferenceDataSize > 0)
		{
			std::memcpy(dest + stagingWriteOffset, data.MeshletVertexReferences.data(), meshletVertexReferenceDataSize);
		}
		stagingWriteOffset += meshletVertexReferenceDataSize;
		if (meshletLocalTriangleDataSize > 0)
		{
			std::memcpy(dest + stagingWriteOffset, data.MeshletLocalTriangles.data(), meshletLocalTriangleDataSize);
		}
		allocator.UnmapMemory(staging->Allocation);

		TransientCommandBuffer copyCmd = Renderer::GetTransientCommandExecutor().BeginGraphics();
		TransferCommandList transfer(copyCmd.GetRecordingView());
		transfer.CopyBuffer(staging->Buffer, vertexBuffer->Buffer, vertexDataSize, 0,
			static_cast<VkDeviceSize>(allocation.VertexOffset) * VertexStrideBytes);
		transfer.CopyBuffer(staging->Buffer, indexBuffer->Buffer, indexDataSize, vertexDataSize,
			static_cast<VkDeviceSize>(allocation.IndexOffset) * sizeof(uint32_t));
		uint32_t stagingReadOffset = vertexDataSize + indexDataSize;
		if (meshletBoundsDataSize > 0)
		{
			GPUBuffer* meshletBoundsBuffer = ResourceManager::GetBuffer(m_MeshletBoundsBuffer);
			GPUBuffer* meshletRangeBuffer = ResourceManager::GetBuffer(m_MeshletRangeBuffer);
			GPUBuffer* meshletLocalRangeBuffer = ResourceManager::GetBuffer(m_MeshletLocalRangeBuffer);
			CORE_ASSERT(meshletBoundsBuffer && meshletRangeBuffer && meshletLocalRangeBuffer, "GeometryPool meshlet buffers are invalid");
			transfer.CopyBuffer(staging->Buffer, meshletBoundsBuffer->Buffer, meshletBoundsDataSize, stagingReadOffset,
				static_cast<VkDeviceSize>(allocation.MeshletOffset) * sizeof(GPUMeshletBounds));
			transfer.CopyBuffer(staging->Buffer, meshletRangeBuffer->Buffer, meshletRangeDataSize, stagingReadOffset + meshletBoundsDataSize,
				static_cast<VkDeviceSize>(allocation.MeshletOffset) * sizeof(MeshletRange));
			transfer.CopyBuffer(staging->Buffer, meshletLocalRangeBuffer->Buffer, meshletLocalRangeDataSize, stagingReadOffset + meshletBoundsDataSize + meshletRangeDataSize,
				static_cast<VkDeviceSize>(allocation.MeshletOffset) * sizeof(MeshletLocalRange));
		}
		stagingReadOffset += meshletBoundsDataSize + meshletRangeDataSize + meshletLocalRangeDataSize;
		if (meshletVertexReferenceDataSize > 0)
		{
			GPUBuffer* meshletVertexReferencesBuffer = ResourceManager::GetBuffer(m_MeshletVertexReferencesBuffer);
			CORE_ASSERT(meshletVertexReferencesBuffer, "GeometryPool meshlet vertex-reference buffer is invalid");
			transfer.CopyBuffer(staging->Buffer, meshletVertexReferencesBuffer->Buffer, meshletVertexReferenceDataSize, stagingReadOffset,
				static_cast<VkDeviceSize>(allocation.MeshletVertexReferenceOffset) * sizeof(uint32_t));
		}
		stagingReadOffset += meshletVertexReferenceDataSize;
		if (meshletLocalTriangleDataSize > 0)
		{
			GPUBuffer* meshletLocalTrianglesBuffer = ResourceManager::GetBuffer(m_MeshletLocalTrianglesBuffer);
			CORE_ASSERT(meshletLocalTrianglesBuffer, "GeometryPool meshlet local-triangle buffer is invalid");
			transfer.CopyBuffer(staging->Buffer, meshletLocalTrianglesBuffer->Buffer, meshletLocalTriangleDataSize, stagingReadOffset,
				static_cast<VkDeviceSize>(allocation.MeshletLocalTriangleByteOffset));
		}
		// SubmitAndWait completes the upload before subsequent GPU work.
		copyCmd.SubmitAndWait();

		ResourceManager::DestroyBuffer(stagingHandle);
	}

	void GeometryPool::Free(const GeometryAllocation& allocation)
	{
		if (!allocation.IsValid())
		{
			return;
		}

		DeferredResourceDeletionQueue::SubmitCurrentFrame([this, allocation]()
		{
			m_VertexFreeList.Free(allocation.VertexOffset, allocation.VertexCount);
			m_IndexFreeList.Free(allocation.IndexOffset, allocation.IndexCount);
			m_MeshletFreeList.Free(allocation.MeshletOffset, allocation.MeshletCount);
			m_MeshletVertexReferenceFreeList.Free(allocation.MeshletVertexReferenceOffset, allocation.MeshletVertexReferenceCount);
			m_MeshletLocalTriangleFreeList.Free(allocation.MeshletLocalTriangleByteOffset, allocation.MeshletLocalTriangleByteCount);
		});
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

	uint64_t GeometryPool::GetMeshletRangeBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_MeshletRangeBuffer);
		CORE_ASSERT(buffer, "GeometryPool meshlet range buffer is invalid");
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

	uint64_t GeometryPool::GetMeshletLocalRangeBufferAddress() const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_MeshletLocalRangeBuffer);
		CORE_ASSERT(buffer, "GeometryPool meshlet local range buffer is invalid");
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
		return stats;
	}
}
