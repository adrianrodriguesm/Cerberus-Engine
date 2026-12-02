#include "pch.h"
#include "InstanceCulling.h"

#include "Renderer/Core/RendererResources.h"
#include "Renderer/Core/RenderQueueManager.h"
#include "Renderer/Draw/DrawStreamBuilder.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Renderer/RHI/Command/ComputeCommandList.h"
#include "Renderer/RHI/Pipeline/ComputePipeline.h"
#include "Renderer/RHI/ResourceManager.h"
#include "Renderer/Shader/Shader.h"

namespace cerberus
{
	namespace
	{
		// Mirrors InstanceCull.comp's push_constant block exactly (order and
		// widths): four BDA pointers, three uint32 scalars, then the two
		// per-bucket uint32[4] arrays and the meshlet submission parameters.
		struct InstanceCullPushConstants
		{
			uint64_t InstanceBufferAddress = 0;
			uint64_t CullViewBufferAddress = 0;
			uint64_t ArgsBufferAddress = 0;
			uint64_t CountBufferAddress = 0;
			uint32_t InstanceCount = 0;
			uint32_t ViewCount = 0;
			uint32_t CompactMode = 0;
			uint32_t BucketFirstInstance[RasterBucketCount]{};
			uint32_t BucketCount[RasterBucketCount]{};
			// Explicit, not incidental: the struct's four uint64 members force
			// 8-byte alignment, so the compiler would otherwise pad the (logically
			// 76-byte) end up to 80 anyway -- spelled out here, and matched on
			// the GLSL side, instead of relying on that incidental packing (see
			// Renderer/Culling/InstanceCulling.h's CullView comment for the same
			// reasoning).
			uint32_t Padding = 0;
			uint32_t ArgsPerView = 0;
			uint32_t UseMeshletDraws = 0;
			uint64_t VisibleMeshletBufferAddress = 0;
		};
		static_assert(sizeof(InstanceCullPushConstants) == 96, "InstanceCullPushConstants must match InstanceCull.comp's push_constant block");

		static_assert(offsetof(InstanceCullPushConstants, ArgsPerView) == 80);
		static_assert(offsetof(InstanceCullPushConstants, UseMeshletDraws) == 84);
		static_assert(offsetof(InstanceCullPushConstants, VisibleMeshletBufferAddress) == 88);

		constexpr uint32_t InstanceCullGroupSizeX = 64;

		// Mirrors BuildClusterDrawArgs.comp's push_constant block exactly.
		struct BuildClusterDrawArgsPushConstants
		{
			uint64_t CountBufferAddress = 0;
			uint64_t DrawIndirectBufferAddress = 0;
			uint32_t ViewCount = 0;
			uint32_t MeshletsPerView = 0;
			uint32_t BucketFirstInstance[RasterBucketCount]{};
		};
		static_assert(sizeof(BuildClusterDrawArgsPushConstants) == 40,
			"BuildClusterDrawArgsPushConstants must match BuildClusterDrawArgs.comp's push_constant block");
	}

	CullView BuildCullView(const glm::mat4& viewProjection, uint32_t flags)
	{
		CullView view{};
		view.ViewProjection = viewProjection;
		view.Flags = flags;

		// glm::mat4 is column-major (m[col][row]); "row i" of the mathematical
		// matrix is (m[0][i], m[1][i], m[2][i], m[3][i]).
		const auto row = [&viewProjection](int i)
		{
			return glm::vec4(viewProjection[0][i], viewProjection[1][i], viewProjection[2][i], viewProjection[3][i]);
		};
		const glm::vec4 rowX = row(0);
		const glm::vec4 rowY = row(1);
		const glm::vec4 rowZ = row(2);
		const glm::vec4 rowW = row(3);

		// Left, Right, Bottom, Top, Near, Far -- see BuildCullView's header
		// comment; index 4 (Near) is what CullView_SkipNearPlane refers to.
		// Near uses rowZ, not rowW + rowZ: the engine forces
		// GLM_FORCE_DEPTH_ZERO_TO_ONE (pch.h) with no reverse-Z, so Vulkan clip
		// space has z_c in [0, w_c] -- the near plane is z_c >= 0 (rowZ), unlike
		// the OpenGL z_c in [-w_c, w_c] convention (which would need rowW +
		// rowZ). Far is z_c <= w_c (rowW - rowZ) either way, so it's unaffected.
		glm::vec4 planes[6] = {
			rowW + rowX,
			rowW - rowX,
			rowW + rowY,
			rowW - rowY,
			rowZ,
			rowW - rowZ,
		};

		for (uint32_t planeIndex = 0; planeIndex < 6; ++planeIndex)
		{
			glm::vec4& plane = planes[planeIndex];
			const float length = glm::length(glm::vec3(plane));
			if (length > 0.000001f)
			{
				plane /= length;
			}
			view.FrustumPlanes[planeIndex] = plane;
		}

		return view;
	}

	InstanceCulling::InstanceCulling()
	{
		auto& shaderLibrary = RendererResources::GetShaderLibrary();
		CORE_ASSERT(!shaderLibrary.Contains("InstanceCull"), "InstanceCull compute shader is already owned by another InstanceCulling instance");

		ShaderSpecification shaderSpecification;
		shaderSpecification.Name = "InstanceCull";
		shaderSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/InstanceCull.comp" }
		};
		shaderLibrary.Load(shaderSpecification, true);
		RenderQueueManager::ExecuteRenderQueue();

		m_Pipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("InstanceCull"));
		RenderQueueManager::ExecuteRenderQueue();

		CORE_ASSERT(!shaderLibrary.Contains("BuildClusterDrawArgs"), "BuildClusterDrawArgs compute shader is already owned by another InstanceCulling instance");

		ShaderSpecification buildClusterDrawArgsSpecification;
		buildClusterDrawArgsSpecification.Name = "BuildClusterDrawArgs";
		buildClusterDrawArgsSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/BuildClusterDrawArgs.comp" }
		};
		shaderLibrary.Load(buildClusterDrawArgsSpecification, true);
		RenderQueueManager::ExecuteRenderQueue();

		m_BuildClusterDrawArgsPipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("BuildClusterDrawArgs"));
		RenderQueueManager::ExecuteRenderQueue();
	}

	InstanceCulling::~InstanceCulling()
	{
		if (m_Pipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_Pipeline);
		}
		if (m_BuildClusterDrawArgsPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_BuildClusterDrawArgsPipeline);
		}

		for (Handle<GPUBuffer>& buffer : m_CullViewBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_ArgsBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_CountBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_ReadbackBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_VisibleMeshletBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_DrawIndirectBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		RendererResources::GetShaderLibrary().Unload("InstanceCull");
		RendererResources::GetShaderLibrary().Unload("BuildClusterDrawArgs");
	}

	void InstanceCulling::UploadViews(uint32_t frameIndex, std::span<const CullView> views)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the CullView buffer set");

		const uint32_t viewCount = static_cast<uint32_t>(views.size());
		if (viewCount > m_CullViewCapacity[frameIndex])
		{
			Handle<GPUBuffer>& buffer = m_CullViewBuffers[frameIndex];
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}

			GPUBufferSpecification spec;
			spec.DebugName = "CullViews";
			spec.MemoryUsage = VMA_MEMORY_USAGE_CPU_TO_GPU;
			spec.Size = viewCount * static_cast<uint32_t>(sizeof(CullView));
			spec.Usage = GPUBufferUsage::StorageBufferUsage;
			buffer = ResourceManager::CreateBuffer(spec);
			m_CullViewCapacity[frameIndex] = viewCount;
		}

		if (viewCount == 0)
		{
			return;
		}

		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(m_CullViewBuffers[frameIndex]);
		CORE_ASSERT(gpuBuffer, "Invalid CullView buffer");

		ResourceAllocator allocator("CullViews");
		uint8_t* dest = allocator.MapMemory<uint8_t>(gpuBuffer->Allocation);
		std::memcpy(dest, views.data(), views.size() * sizeof(CullView));
		allocator.UnmapMemory(gpuBuffer->Allocation);
	}

	void InstanceCulling::EnsureArgsCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the InstanceCull args buffer set");

		if (viewCount == 0 || argsPerView == 0)
		{
			return;
		}

		const uint32_t neededSlots = viewCount * argsPerView;
		if (neededSlots <= m_ArgsCapacity[frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_ArgsBuffers[frameIndex];
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = "InstanceCullArgs";
		// Device-local: the compute shader writes it directly through BDA, one
		// buffer per frame-in-flight so reusing frameIndex's buffer every
		// FrameCount frames is already synchronized by the frame-in-flight
		// fence wait (CommandBuffer::SubmitRenderThread) -- avoids cross-frame
		// WAR without further RenderGraph tracking. See docs/tasks/T6-...
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = neededSlots * static_cast<uint32_t>(sizeof(IndirectDrawCommand));
		spec.Usage = GPUBufferUsage::IndirectBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_ArgsCapacity[frameIndex] = neededSlots;
	}

	uint64_t InstanceCulling::GetViewByteOffset(uint32_t view, uint32_t argsPerView)
	{
		return uint64_t(view) * uint64_t(argsPerView) * sizeof(IndirectDrawCommand);
	}

	void InstanceCulling::EnsureCountCapacity(uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the InstanceCull count buffer set");

		if (viewCount == 0 || viewCount <= m_CountCapacity[frameIndex])
		{
			return;
		}

		// Three regions back to back: visible-instance counters (what
		// DrawIndexedIndirectCount's countBuffer reads, see GetCountByteOffset)
		// followed by visible-triangle counters (readback-only, see
		// ReadVisibleCounts) -- same [view * RasterBucketCount + bucket]
		// indexing in each. Meshlet draw counters are in the third region.
		const uint32_t byteSize = viewCount * RasterBucketCount * 3 * static_cast<uint32_t>(sizeof(uint32_t));

		Handle<GPUBuffer>& countBuffer = m_CountBuffers[frameIndex];
		if (countBuffer.IsValid())
		{
			ResourceManager::DestroyBuffer(countBuffer);
		}

		GPUBufferSpecification countSpec;
		countSpec.DebugName = "InstanceCullCount";
		// Device-local, written by atomics and read directly by
		// DrawIndexedIndirectCount; IndirectBufferUsage (not StorageBufferUsage)
		// because vkCmdDrawIndexedIndirectCount's countBuffer requires
		// INDIRECT_BUFFER_BIT. One per frame-in-flight, same WAR reasoning as
		// the args buffer above.
		countSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		countSpec.Size = byteSize;
		countSpec.Usage = GPUBufferUsage::IndirectBufferUsage;
		countBuffer = ResourceManager::CreateBuffer(countSpec);

		Handle<GPUBuffer>& readbackBuffer = m_ReadbackBuffers[frameIndex];
		if (readbackBuffer.IsValid())
		{
			ResourceManager::DestroyBuffer(readbackBuffer);
		}

		GPUBufferSpecification readbackSpec;
		readbackSpec.DebugName = "InstanceCullCountReadback";
		readbackSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_TO_CPU;
		readbackSpec.Size = byteSize;
		readbackSpec.Usage = GPUBufferUsage::ReadbackBufferUsage;
		readbackBuffer = ResourceManager::CreateBuffer(readbackSpec);

		m_CountCapacity[frameIndex] = viewCount;
	}

	uint64_t InstanceCulling::GetCountByteOffset(uint32_t view, uint32_t bucket, uint32_t meshletViewCount)
	{
		return ((2ull * meshletViewCount + view) * RasterBucketCount + bucket) * sizeof(uint32_t);
	}

	void InstanceCulling::EnsureVisibleMeshletCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t meshletsPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the visible-meshlet buffer set");

		if (viewCount == 0 || meshletsPerView == 0)
		{
			return;
		}

		const uint32_t neededSlots = viewCount * meshletsPerView;
		if (neededSlots <= m_VisibleMeshletCapacity[frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_VisibleMeshletBuffers[frameIndex];
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = "VisibleMeshlets";
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = neededSlots * static_cast<uint32_t>(sizeof(VisibleMeshlet));
		spec.Usage = GPUBufferUsage::StorageBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_VisibleMeshletCapacity[frameIndex] = neededSlots;
	}

	uint64_t InstanceCulling::GetVisibleMeshletBufferAddress(uint32_t frameIndex) const
	{
		GPUBuffer* buffer = ResourceManager::GetBuffer(m_VisibleMeshletBuffers[frameIndex]);
		return buffer ? buffer->GetDeviceAddress() : 0;
	}

	uint64_t InstanceCulling::GetVisibleMeshletByteOffset(uint32_t view, uint32_t meshletsPerView)
	{
		return uint64_t(view) * uint64_t(meshletsPerView) * sizeof(VisibleMeshlet);
	}

	void InstanceCulling::EnsureDrawIndirectCapacity(uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the cluster-draw buffer set");

		if (viewCount == 0 || viewCount <= m_DrawIndirectCapacity[frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_DrawIndirectBuffers[frameIndex];
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = "ClusterDrawIndirect";
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = viewCount * RasterBucketCount * static_cast<uint32_t>(sizeof(DrawIndirectCommand));
		spec.Usage = GPUBufferUsage::IndirectBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_DrawIndirectCapacity[frameIndex] = viewCount;
	}

	uint64_t InstanceCulling::GetDrawIndirectByteOffset(uint32_t view, uint32_t bucket)
	{
		return (uint64_t(view) * RasterBucketCount + bucket) * sizeof(DrawIndirectCommand);
	}

	void InstanceCulling::BuildClusterDrawArgs(
		ComputeCommandList& compute,
		uint32_t frameIndex,
		uint32_t viewCount,
		uint32_t meshletsPerView,
		const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges) const
	{
		if (viewCount == 0 || meshletsPerView == 0)
		{
			return;
		}

		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_CountBuffers[frameIndex]);
		GPUBuffer* drawIndirectBuffer = ResourceManager::GetBuffer(m_DrawIndirectBuffers[frameIndex]);
		CORE_ASSERT(countBuffer && drawIndirectBuffer, "InstanceCulling cluster-draw buffers are invalid");

		BuildClusterDrawArgsPushConstants pushConstants;
		pushConstants.CountBufferAddress = countBuffer->GetDeviceAddress();
		pushConstants.DrawIndirectBufferAddress = drawIndirectBuffer->GetDeviceAddress();
		pushConstants.ViewCount = viewCount;
		pushConstants.MeshletsPerView = meshletsPerView;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			pushConstants.BucketFirstInstance[bucket] = bucketRanges[bucket].FirstInstance;
		}

		compute.BindPipeline(m_BuildClusterDrawArgsPipeline);
		compute.SetPushConstants(AsBytes(pushConstants));
		compute.Dispatch(1, viewCount, 1);
	}

	void InstanceCulling::ClearCounts(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const uint32_t byteSize = viewCount * RasterBucketCount * 3 * static_cast<uint32_t>(sizeof(uint32_t));
		compute.FillBuffer(m_CountBuffers[frameIndex], 0, byteSize, 0u);
	}

	void InstanceCulling::Dispatch(
		ComputeCommandList& compute,
		uint32_t frameIndex,
		uint64_t instanceBufferAddress,
		uint32_t instanceCount,
		uint32_t viewCount,
		CullCompactionMode compactionMode,
		const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
		uint32_t argsPerView,
		bool useMeshletDraws) const
	{
		if (instanceCount == 0 || viewCount == 0)
		{
			return;
		}

		GPUBuffer* cullViewBuffer = ResourceManager::GetBuffer(m_CullViewBuffers[frameIndex]);
		GPUBuffer* argsBuffer = ResourceManager::GetBuffer(m_ArgsBuffers[frameIndex]);
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_CountBuffers[frameIndex]);
		CORE_ASSERT(cullViewBuffer && argsBuffer && countBuffer, "InstanceCulling buffers are invalid");

		InstanceCullPushConstants pushConstants;
		pushConstants.InstanceBufferAddress = instanceBufferAddress;
		pushConstants.CullViewBufferAddress = cullViewBuffer->GetDeviceAddress();
		pushConstants.ArgsBufferAddress = argsBuffer->GetDeviceAddress();
		pushConstants.CountBufferAddress = countBuffer->GetDeviceAddress();
		pushConstants.InstanceCount = instanceCount;
		pushConstants.ViewCount = viewCount;
		pushConstants.ArgsPerView = argsPerView;
		pushConstants.UseMeshletDraws = useMeshletDraws ? 1u : 0u;
		if (useMeshletDraws)
		{
			GPUBuffer* visibleMeshletBuffer = ResourceManager::GetBuffer(m_VisibleMeshletBuffers[frameIndex]);
			CORE_ASSERT(visibleMeshletBuffer, "Invalid visible-meshlet buffer");
			pushConstants.VisibleMeshletBufferAddress = visibleMeshletBuffer->GetDeviceAddress();
		}
		pushConstants.CompactMode = compactionMode == CullCompactionMode::Compact ? 1u : 0u;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			pushConstants.BucketFirstInstance[bucket] = bucketRanges[bucket].FirstInstance;
			pushConstants.BucketCount[bucket] = bucketRanges[bucket].Count;
		}

		compute.BindPipeline(m_Pipeline);
		compute.SetPushConstants(AsBytes(pushConstants));

		const uint32_t groupsX = (instanceCount + InstanceCullGroupSizeX - 1) / InstanceCullGroupSizeX;
		compute.Dispatch(groupsX, viewCount, 1);
	}

	void InstanceCulling::CopyCountsToReadback(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const uint32_t byteSize = viewCount * RasterBucketCount * 3 * static_cast<uint32_t>(sizeof(uint32_t));
		compute.CopyBuffer(m_CountBuffers[frameIndex], m_ReadbackBuffers[frameIndex], byteSize);
		m_ReadbackViewCounts[frameIndex] = viewCount;
	}

	std::span<const uint32_t> InstanceCulling::ReadVisibleCounts(uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0 || viewCount != m_ReadbackViewCounts[frameIndex] || !m_ReadbackBuffers[frameIndex].IsValid())
		{
			return {};
		}

		GPUBuffer* readbackBuffer = ResourceManager::GetBuffer(m_ReadbackBuffers[frameIndex]);
		CORE_ASSERT(readbackBuffer, "Invalid InstanceCull readback buffer");

		const uint32_t slotCount = viewCount * RasterBucketCount * 3;
		m_VisibleCountsScratch.resize(slotCount);

		ResourceAllocator allocator("InstanceCullCountReadback");
		uint8_t* source = allocator.MapMemory<uint8_t>(readbackBuffer->Allocation);
		// The GPU_TO_CPU heap this buffer lives in is host-visible but not
		// necessarily host-coherent -- without this, the CPU can read stale
		// (typically all-zero) data here even after CopyCountsToReadback's
		// GPU copy has already completed (see InvalidateMemory's comment).
		allocator.InvalidateMemory(readbackBuffer->Allocation, 0, slotCount * sizeof(uint32_t));
		std::memcpy(m_VisibleCountsScratch.data(), source, slotCount * sizeof(uint32_t));
		allocator.UnmapMemory(readbackBuffer->Allocation);

		return m_VisibleCountsScratch;
	}
}
