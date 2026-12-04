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
		// Mirrors InstanceCull.comp's push_constant block exactly (order and widths).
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
			uint64_t WorkItemBufferAddress = 0;
			uint64_t DispatchArgsBufferAddress = 0;
			uint32_t ArgsPerView = 0;
			uint32_t MaxChunksPerView = 0;
			uint32_t UseMeshletGranularity = 0;
			// Same reasoning as Padding above: the struct's uint64 members force
			// 8-byte alignment, so the compiler would otherwise pad the
			// (logically 108-byte) end up to 112 anyway -- spelled out here to
			// match the GLSL side exactly.
			uint32_t TailPadding = 0;
		};
		static_assert(sizeof(InstanceCullPushConstants) == 112, "InstanceCullPushConstants must match InstanceCull.comp's push_constant block");

		static_assert(offsetof(InstanceCullPushConstants, WorkItemBufferAddress) == 80);
		static_assert(offsetof(InstanceCullPushConstants, DispatchArgsBufferAddress) == 88);
		static_assert(offsetof(InstanceCullPushConstants, ArgsPerView) == 96);
		static_assert(offsetof(InstanceCullPushConstants, MaxChunksPerView) == 100);
		static_assert(offsetof(InstanceCullPushConstants, UseMeshletGranularity) == 104);

		// Mirrors MeshletCull.comp's push_constant block exactly.
		struct MeshletCullPushConstants
		{
			uint64_t InstanceBufferAddress = 0;
			uint64_t WorkItemBufferAddress = 0;
			uint64_t MeshletRangeBufferAddress = 0;
			uint64_t MeshletBoundsBufferAddress = 0;
			uint64_t ArgsBufferAddress = 0;
			uint64_t VisibleMeshletBufferAddress = 0;
			uint64_t CountBufferAddress = 0;
			uint64_t CullViewBufferAddress = 0;
			uint32_t ViewIndex = 0;
			uint32_t ViewCount = 0;
			uint32_t ArgsPerView = 0;
			uint32_t WorkItemChunkBase = 0;
			uint32_t BucketFirstInstance[RasterBucketCount]{};
			uint32_t UseSubgroupCompaction = 0;
			// Only read when the instance's bucket isn't two-sided and its
			// scale isn't flagged non-uniform (GPUInstanceData::DisableConeCulling)
			// -- see MeshletCull.comp. Lands exactly on the 8-byte boundary the
			// struct's uint64 members already force (96 + 4 + 4 = 104), so no
			// further padding is needed.
			uint32_t UseConeCulling = 0;
		};
		static_assert(sizeof(MeshletCullPushConstants) == 104, "MeshletCullPushConstants must match MeshletCull.comp's push_constant block");

		constexpr uint32_t InstanceCullGroupSizeX = 64;
		// Visible-instance, visible-triangle, meshlet-draw, meshlet-frustum-
		// culled, meshlet-cone-culled -- see EnsureCountCapacity's comment.
		constexpr uint32_t CountRegionCount = 5;
	}

	CullView BuildCullView(const glm::mat4& viewProjection, const glm::vec3& coneTestReference, uint32_t flags)
	{
		CullView view{};
		view.ViewProjection = viewProjection;
		view.ConeTestReference = glm::vec4(coneTestReference, 0.0f);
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
		CORE_ASSERT(!shaderLibrary.Contains("MeshletCull"), "MeshletCull compute shader is already owned by another InstanceCulling instance");

		ShaderSpecification shaderSpecification;
		shaderSpecification.Name = "InstanceCull";
		shaderSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/InstanceCull.comp" }
		};
		shaderLibrary.Load(shaderSpecification, true);

		ShaderSpecification meshletCullSpecification;
		meshletCullSpecification.Name = "MeshletCull";
		meshletCullSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/MeshletCull.comp" }
		};
		shaderLibrary.Load(meshletCullSpecification, true);
		RenderQueueManager::ExecuteRenderQueue();

		m_Pipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("InstanceCull"));
		m_MeshletCullPipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("MeshletCull"));
		RenderQueueManager::ExecuteRenderQueue();
	}

	InstanceCulling::~InstanceCulling()
	{
		if (m_Pipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_Pipeline);
		}
		if (m_MeshletCullPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_MeshletCullPipeline);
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
		for (Handle<GPUBuffer>& buffer : m_WorkItemBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_DispatchArgsBuffers)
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
		RendererResources::GetShaderLibrary().Unload("InstanceCull");
		RendererResources::GetShaderLibrary().Unload("MeshletCull");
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

	void InstanceCulling::EnsureWorkItemCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t maxChunksPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull work-item buffer set");

		if (viewCount == 0 || maxChunksPerView == 0)
		{
			return;
		}

		if (maxChunksPerView <= m_WorkItemCapacity[frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_WorkItemBuffers[frameIndex];
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = "MeshletCullWorkItems";
		// Device-local, written through BDA by InstanceCull and consumed the
		// same frame by MeshletCull -- same per-frame-in-flight WAR reasoning
		// as the args buffer (EnsureArgsCapacity).
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = viewCount * maxChunksPerView * static_cast<uint32_t>(sizeof(MeshletWorkItem));
		spec.Usage = GPUBufferUsage::StorageBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_WorkItemCapacity[frameIndex] = maxChunksPerView;
	}

	uint64_t InstanceCulling::GetWorkItemViewByteOffset(uint32_t view, uint32_t maxChunksPerView)
	{
		return uint64_t(view) * uint64_t(maxChunksPerView) * sizeof(MeshletWorkItem);
	}

	void InstanceCulling::EnsureDispatchArgsCapacity(uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull dispatch-args buffer set");

		if (viewCount == 0 || viewCount <= m_DispatchArgsCapacity[frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_DispatchArgsBuffers[frameIndex];
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = "MeshletCullDispatchArgs";
		// Device-local; IndirectBufferUsage so vkCmdDispatchIndirect can read
		// it directly (same reasoning as the args/count buffers' Indirect
		// usage above).
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = viewCount * static_cast<uint32_t>(sizeof(DispatchIndirectCommand));
		spec.Usage = GPUBufferUsage::IndirectBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_DispatchArgsCapacity[frameIndex] = viewCount;
	}

	uint64_t InstanceCulling::GetDispatchArgsByteOffset(uint32_t view)
	{
		return uint64_t(view) * sizeof(DispatchIndirectCommand);
	}

	void InstanceCulling::ClearDispatchArgs(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const Handle<GPUBuffer> buffer = m_DispatchArgsBuffers[frameIndex];
		for (uint32_t view = 0; view < viewCount; ++view)
		{
			const uint64_t base = GetDispatchArgsByteOffset(view);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, X), sizeof(uint32_t), 0u);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, Y), sizeof(uint32_t), 1u);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, Z), sizeof(uint32_t), 1u);
		}
	}

	void InstanceCulling::EnsureVisibleMeshletCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull visible-meshlet buffer set");

		if (viewCount == 0 || argsPerView == 0)
		{
			return;
		}

		const uint32_t neededSlots = viewCount * argsPerView;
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

	void InstanceCulling::EnsureCountCapacity(uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the InstanceCull count buffer set");

		if (viewCount == 0 || viewCount <= m_CountCapacity[frameIndex])
		{
			return;
		}

		// Five regions back to back: visible-instance counters (what
		// DrawIndexedIndirectCount's countBuffer reads, see GetCountByteOffset),
		// visible-triangle counters, meshlet-draw counters, meshlet-
		// frustum-culled counters, and meshlet-cone-culled counters -- all
		// readback-only except the first, and all using the same
		// [view * RasterBucketCount + bucket] indexing.
		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));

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

	void InstanceCulling::ClearCounts(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));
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
		bool useMeshletGranularity,
		uint32_t maxChunksPerView) const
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
		pushConstants.UseMeshletGranularity = useMeshletGranularity ? 1u : 0u;
		pushConstants.CompactMode = compactionMode == CullCompactionMode::Compact ? 1u : 0u;
		if (useMeshletGranularity)
		{
			GPUBuffer* workItemBuffer = ResourceManager::GetBuffer(m_WorkItemBuffers[frameIndex]);
			GPUBuffer* dispatchArgsBuffer = ResourceManager::GetBuffer(m_DispatchArgsBuffers[frameIndex]);
			CORE_ASSERT(workItemBuffer && dispatchArgsBuffer, "InstanceCulling meshlet work-item buffers are invalid");
			pushConstants.WorkItemBufferAddress = workItemBuffer->GetDeviceAddress();
			pushConstants.DispatchArgsBufferAddress = dispatchArgsBuffer->GetDeviceAddress();
			pushConstants.MaxChunksPerView = maxChunksPerView;
		}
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

	void InstanceCulling::DispatchMeshletCull(
		ComputeCommandList& compute,
		uint32_t frameIndex,
		uint64_t instanceBufferAddress,
		uint64_t meshletRangeBufferAddress,
		uint64_t meshletBoundsBufferAddress,
		uint32_t viewCount,
		uint32_t argsPerView,
		uint32_t maxChunksPerView,
		const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
		bool useSubgroupCompaction,
		bool useConeCulling) const
	{
		if (viewCount == 0 || argsPerView == 0)
		{
			return;
		}

		GPUBuffer* workItemBuffer = ResourceManager::GetBuffer(m_WorkItemBuffers[frameIndex]);
		GPUBuffer* argsBuffer = ResourceManager::GetBuffer(m_ArgsBuffers[frameIndex]);
		GPUBuffer* visibleMeshletBuffer = ResourceManager::GetBuffer(m_VisibleMeshletBuffers[frameIndex]);
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_CountBuffers[frameIndex]);
		GPUBuffer* dispatchArgsBuffer = ResourceManager::GetBuffer(m_DispatchArgsBuffers[frameIndex]);
		GPUBuffer* cullViewBuffer = ResourceManager::GetBuffer(m_CullViewBuffers[frameIndex]);
		CORE_ASSERT(workItemBuffer && argsBuffer && visibleMeshletBuffer && countBuffer && dispatchArgsBuffer && cullViewBuffer,
			"InstanceCulling MeshletCull buffers are invalid");

		MeshletCullPushConstants pushConstants;
		pushConstants.InstanceBufferAddress = instanceBufferAddress;
		pushConstants.WorkItemBufferAddress = workItemBuffer->GetDeviceAddress();
		pushConstants.MeshletRangeBufferAddress = meshletRangeBufferAddress;
		pushConstants.MeshletBoundsBufferAddress = meshletBoundsBufferAddress;
		pushConstants.ArgsBufferAddress = argsBuffer->GetDeviceAddress();
		pushConstants.VisibleMeshletBufferAddress = visibleMeshletBuffer->GetDeviceAddress();
		pushConstants.CountBufferAddress = countBuffer->GetDeviceAddress();
		pushConstants.CullViewBufferAddress = cullViewBuffer->GetDeviceAddress();
		pushConstants.ViewCount = viewCount;
		pushConstants.ArgsPerView = argsPerView;
		pushConstants.UseSubgroupCompaction = useSubgroupCompaction ? 1u : 0u;
		pushConstants.UseConeCulling = useConeCulling ? 1u : 0u;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			pushConstants.BucketFirstInstance[bucket] = bucketRanges[bucket].FirstInstance;
		}

		compute.BindPipeline(m_MeshletCullPipeline);

		// One indirect dispatch per view: each view's chunk count (written by
		// InstanceCull's Dispatch above) differs, and vkCmdDispatchIndirect
		// has no per-dimension "rows" the way Dispatch's groupCountY trick
		// does.
		for (uint32_t view = 0; view < viewCount; ++view)
		{
			pushConstants.ViewIndex = view;
			pushConstants.WorkItemChunkBase = view * maxChunksPerView;
			compute.SetPushConstants(AsBytes(pushConstants));
			compute.DispatchIndirect(m_DispatchArgsBuffers[frameIndex], GetDispatchArgsByteOffset(view));
		}
	}

	void InstanceCulling::CopyCountsToReadback(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));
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

		const uint32_t slotCount = viewCount * RasterBucketCount * CountRegionCount;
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
