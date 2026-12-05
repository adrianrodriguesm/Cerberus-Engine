#include "pch.h"
#include "InstanceCulling.h"

#include "Renderer/Core/RendererResources.h"
#include "Renderer/Core/RenderQueueManager.h"
#include "Renderer/Descriptor/BindGroup.h"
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
			// T8 step 3 bugfix: this single dispatch covers every view (main
			// + cascades) at once, so "Debug: force all to phase 2" can't
			// just swap WorkItemBufferAddress/DispatchArgsBufferAddress
			// wholesale -- that silently moved cascades' chunks into a
			// buffer Shadow never reads (cascades stay Phase1-only by
			// design), emptying every shadow map. Phase2's buffers are now
			// always additionally bound; the shader picks per-view
			// (viewIndex == 0 only) whether to use them, via
			// DebugForceMainViewToPhase2.
			uint64_t Phase2WorkItemBufferAddress = 0;
			uint64_t Phase2DispatchArgsBufferAddress = 0;
			uint32_t ArgsPerView = 0;
			uint32_t MaxChunksPerView = 0;
			uint32_t Phase2MaxChunksPerView = 0;
			uint32_t UseMeshletGranularity = 0;
			uint32_t DebugForceMainViewToPhase2 = 0;
			// Same reasoning as Padding above: the struct's uint64 members force
			// 8-byte alignment, so the compiler would otherwise pad the
			// (logically 132-byte) end up to 136 anyway -- spelled out here to
			// match the GLSL side exactly.
			uint32_t TailPadding = 0;
		};
		static_assert(sizeof(InstanceCullPushConstants) == 136, "InstanceCullPushConstants must match InstanceCull.comp's push_constant block");

		static_assert(offsetof(InstanceCullPushConstants, WorkItemBufferAddress) == 80);
		static_assert(offsetof(InstanceCullPushConstants, Phase2WorkItemBufferAddress) == 96);
		static_assert(offsetof(InstanceCullPushConstants, ArgsPerView) == 112);
		static_assert(offsetof(InstanceCullPushConstants, MaxChunksPerView) == 116);
		static_assert(offsetof(InstanceCullPushConstants, Phase2MaxChunksPerView) == 120);
		static_assert(offsetof(InstanceCullPushConstants, UseMeshletGranularity) == 124);
		static_assert(offsetof(InstanceCullPushConstants, DebugForceMainViewToPhase2) == 128);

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
			// -- see MeshletCull.comp.
			uint32_t UseConeCulling = 0;
			// T8 step 3: HZB occlusion test. HZBTestViewBufferAddress is last
			// frame's main view for phase 1, this frame's for phase 2 (see
			// InstanceCulling.h's HZBTestView comment); Phase2WorkItem/
			// DispatchArgsBufferAddress are only valid (non-zero) when
			// ForwardRejectsToPhase2 (Flags bit 2) is set.
			uint64_t HZBTestViewBufferAddress = 0;
			uint64_t Phase2WorkItemBufferAddress = 0;
			uint64_t Phase2DispatchArgsBufferAddress = 0;
			// Only valid (non-zero) when DebugCaptureRejects is set -- see
			// MeshletCullHZBParams::DebugCaptureRejects's comment.
			uint64_t DebugArgsBufferAddress = 0;
			uint64_t DebugVisibleMeshletBufferAddress = 0;
			uint64_t DebugCountBufferAddress = 0;
			float HZBMip0Width = 0.0f;
			float HZBMip0Height = 0.0f;
			uint32_t HZBMipCount = 0;
			uint32_t Phase2WorkItemChunkBase = 0;
			// bit0 HZBTestEnabled, bit1 UseMinmaxSampler, bit2 ForwardRejectsToPhase2,
			// bit3 DebugCaptureHZBRejects.
			uint32_t Flags = 0;
			// Only valid (meaningful) when DebugCaptureHZBRejects is set --
			// the debug buffers' real capacity (EnsureDebugHZBRejectCapacity's
			// argument), so MeshletCull.comp can bounds-check its write
			// instead of trusting every view's worth of drops to fit. Was
			// unused trailing padding (the struct's uint64 members force
			// 8-byte alignment, rounding its size up to 176 regardless) --
			// repurposed instead of growing the struct.
			uint32_t DebugCapacity = 0;
		};
		static_assert(sizeof(MeshletCullPushConstants) == 176, "MeshletCullPushConstants must match MeshletCull.comp's push_constant block");
		static_assert(offsetof(MeshletCullPushConstants, HZBTestViewBufferAddress) == 104);
		static_assert(offsetof(MeshletCullPushConstants, DebugArgsBufferAddress) == 128);
		static_assert(offsetof(MeshletCullPushConstants, HZBMip0Width) == 152);
		static_assert(offsetof(MeshletCullPushConstants, Flags) == 168);

		constexpr uint32_t MeshletCullFlagHZBTestEnabled = 1u;
		constexpr uint32_t MeshletCullFlagUseMinmaxSampler = 2u;
		constexpr uint32_t MeshletCullFlagForwardRejectsToPhase2 = 4u;
		constexpr uint32_t MeshletCullFlagDebugCaptureHZBRejects = 8u;

		constexpr uint32_t InstanceCullGroupSizeX = 64;
		constexpr uint32_t HZBBindingSetIndex = 0;
		constexpr uint32_t HZBSamplerBinding = 0;
		// Visible-instance, visible-triangle, meshlet-draw, meshlet-frustum-
		// culled, meshlet-cone-culled, meshlet-occluded-by-HZB -- see
		// EnsureCountCapacity's comment.
		constexpr uint32_t CountRegionCount = 6;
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

	HZBTestView BuildHZBTestView(const glm::mat4& view, const glm::mat4& projection)
	{
		HZBTestView result{};
		result.View = view;
		result.P00 = projection[0][0];
		result.P11 = projection[1][1];
		result.Proj22 = projection[2][2];
		result.Proj32 = projection[3][2];
		// GLM_FORCE_DEPTH_ZERO_TO_ONE, right-handed perspective: solving
		// clip.z = Proj22*view.z + Proj32 and clip.w = -view.z at the near
		// plane (view.z = -zNear) gives zNear = Proj32 / Proj22, avoiding a
		// second parameter just to carry the camera's raw near-clip value.
		result.ZNear = projection[3][2] / projection[2][2];
		return result;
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

		BindGroupLayout::BindGroupLayoutInfo hzbLayoutInfo;
		hzbLayoutInfo.Set = HZBBindingSetIndex;
		hzbLayoutInfo.ImageSamplers = {
			BindGroupLayout::ImageBinding{ "HZB", HZBSamplerBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT, false }
		};
		m_HZBBindGroupLayout = ResourceManager::CreateBindGroupLayout(hzbLayoutInfo);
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
		if (m_HZBBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_HZBBindGroup);
		}
		if (m_HZBBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_HZBBindGroupLayout);
		}

		for (Handle<GPUBuffer>& buffer : m_CullViewBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (auto& perPhase : m_HZBTestViewBuffers)
		{
			for (Handle<GPUBuffer>& buffer : perPhase)
			{
				if (buffer.IsValid())
				{
					ResourceManager::DestroyBuffer(buffer);
				}
			}
		}
		for (auto& perPhase : m_ArgsBuffers)
		{
			for (Handle<GPUBuffer>& buffer : perPhase)
			{
				if (buffer.IsValid())
				{
					ResourceManager::DestroyBuffer(buffer);
				}
			}
		}
		for (auto& perPhase : m_CountBuffers)
		{
			for (Handle<GPUBuffer>& buffer : perPhase)
			{
				if (buffer.IsValid())
				{
					ResourceManager::DestroyBuffer(buffer);
				}
			}
		}
		for (auto& perPhase : m_ReadbackBuffers)
		{
			for (Handle<GPUBuffer>& buffer : perPhase)
			{
				if (buffer.IsValid())
				{
					ResourceManager::DestroyBuffer(buffer);
				}
			}
		}
		for (auto& perPhase : m_WorkItemBuffers)
		{
			for (Handle<GPUBuffer>& buffer : perPhase)
			{
				if (buffer.IsValid())
				{
					ResourceManager::DestroyBuffer(buffer);
				}
			}
		}
		for (auto& perPhase : m_DispatchArgsBuffers)
		{
			for (Handle<GPUBuffer>& buffer : perPhase)
			{
				if (buffer.IsValid())
				{
					ResourceManager::DestroyBuffer(buffer);
				}
			}
		}
		for (auto& perPhase : m_VisibleMeshletBuffers)
		{
			for (Handle<GPUBuffer>& buffer : perPhase)
			{
				if (buffer.IsValid())
				{
					ResourceManager::DestroyBuffer(buffer);
				}
			}
		}
		for (Handle<GPUBuffer>& buffer : m_DebugHZBRejectArgsBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_DebugHZBRejectVisibleMeshletBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
		for (Handle<GPUBuffer>& buffer : m_DebugHZBRejectCountBuffers)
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

	void InstanceCulling::UploadHZBTestView(CullPhase phase, uint32_t frameIndex, const HZBTestView& view)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the HZBTestView buffer set");

		Handle<GPUBuffer>& buffer = m_HZBTestViewBuffers[(size_t)phase][frameIndex];
		if (!buffer.IsValid())
		{
			GPUBufferSpecification spec;
			spec.DebugName = "HZBTestView";
			spec.MemoryUsage = VMA_MEMORY_USAGE_CPU_TO_GPU;
			spec.Size = static_cast<uint32_t>(sizeof(HZBTestView));
			spec.Usage = GPUBufferUsage::StorageBufferUsage;
			buffer = ResourceManager::CreateBuffer(spec);
		}

		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(buffer);
		CORE_ASSERT(gpuBuffer, "Invalid HZBTestView buffer");

		ResourceAllocator allocator("HZBTestView");
		uint8_t* dest = allocator.MapMemory<uint8_t>(gpuBuffer->Allocation);
		std::memcpy(dest, &view, sizeof(HZBTestView));
		allocator.UnmapMemory(gpuBuffer->Allocation);
	}

	uint64_t InstanceCulling::GetHZBTestViewBufferAddress(CullPhase phase, uint32_t frameIndex) const
	{
		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(m_HZBTestViewBuffers[(size_t)phase][frameIndex]);
		return gpuBuffer ? gpuBuffer->GetDeviceAddress() : 0;
	}

	void InstanceCulling::SetHZBView(Handle<ImageView> hzbFullChainSampledView)
	{
		if (!m_HZBBindGroup.IsValid())
		{
			m_HZBBindGroup = ResourceManager::CreateBindGroup({ m_HZBBindGroupLayout, DescriptorAllocationLifetime::Persistent });
		}

		BindGroup* bindGroup = ResourceManager::GetBindGroup(m_HZBBindGroup);
		CORE_ASSERT(bindGroup, "Failed to create MeshletCull HZB bind group");
		bindGroup->SetImageView(hzbFullChainSampledView, HZBSamplerBinding);
		bindGroup->Update();
	}

	void InstanceCulling::EnsureArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the InstanceCull args buffer set");

		if (viewCount == 0 || argsPerView == 0)
		{
			return;
		}

		const uint32_t neededSlots = viewCount * argsPerView;
		const size_t phaseIndex = (size_t)phase;
		if (neededSlots <= m_ArgsCapacity[phaseIndex][frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_ArgsBuffers[phaseIndex][frameIndex];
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
		// WAR without further RenderGraph tracking.
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = neededSlots * static_cast<uint32_t>(sizeof(IndirectDrawCommand));
		spec.Usage = GPUBufferUsage::IndirectBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_ArgsCapacity[phaseIndex][frameIndex] = neededSlots;
	}

	uint64_t InstanceCulling::GetViewByteOffset(uint32_t view, uint32_t argsPerView)
	{
		return uint64_t(view) * uint64_t(argsPerView) * sizeof(IndirectDrawCommand);
	}

	void InstanceCulling::EnsureWorkItemCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t maxChunksPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull work-item buffer set");

		if (viewCount == 0 || maxChunksPerView == 0)
		{
			return;
		}

		const size_t phaseIndex = (size_t)phase;
		if (maxChunksPerView <= m_WorkItemCapacity[phaseIndex][frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_WorkItemBuffers[phaseIndex][frameIndex];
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
		m_WorkItemCapacity[phaseIndex][frameIndex] = maxChunksPerView;
	}

	uint64_t InstanceCulling::GetWorkItemViewByteOffset(uint32_t view, uint32_t maxChunksPerView)
	{
		return uint64_t(view) * uint64_t(maxChunksPerView) * sizeof(MeshletWorkItem);
	}

	void InstanceCulling::EnsureDispatchArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull dispatch-args buffer set");

		const size_t phaseIndex = (size_t)phase;
		if (viewCount == 0 || viewCount <= m_DispatchArgsCapacity[phaseIndex][frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_DispatchArgsBuffers[phaseIndex][frameIndex];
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
		m_DispatchArgsCapacity[phaseIndex][frameIndex] = viewCount;
	}

	uint64_t InstanceCulling::GetDispatchArgsByteOffset(uint32_t view)
	{
		return uint64_t(view) * sizeof(DispatchIndirectCommand);
	}

	void InstanceCulling::ClearDispatchArgs(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const Handle<GPUBuffer> buffer = m_DispatchArgsBuffers[(size_t)phase][frameIndex];
		for (uint32_t view = 0; view < viewCount; ++view)
		{
			const uint64_t base = GetDispatchArgsByteOffset(view);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, X), sizeof(uint32_t), 0u);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, Y), sizeof(uint32_t), 1u);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, Z), sizeof(uint32_t), 1u);
		}
	}

	void InstanceCulling::EnsureVisibleMeshletCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t argsPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull visible-meshlet buffer set");

		if (viewCount == 0 || argsPerView == 0)
		{
			return;
		}

		const uint32_t neededSlots = viewCount * argsPerView;
		const size_t phaseIndex = (size_t)phase;
		if (neededSlots <= m_VisibleMeshletCapacity[phaseIndex][frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_VisibleMeshletBuffers[phaseIndex][frameIndex];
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
		m_VisibleMeshletCapacity[phaseIndex][frameIndex] = neededSlots;
	}

	void InstanceCulling::EnsureCountCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the InstanceCull count buffer set");

		const size_t phaseIndex = (size_t)phase;
		if (viewCount == 0 || viewCount <= m_CountCapacity[phaseIndex][frameIndex])
		{
			return;
		}

		// Six regions back to back: visible-instance counters (what
		// DrawIndexedIndirectCount's countBuffer reads, see GetCountByteOffset),
		// visible-triangle counters, meshlet-draw counters, meshlet-
		// frustum-culled counters, meshlet-cone-culled counters, and meshlet-
		// occluded-by-HZB counters -- all readback-only except the first, and
		// all using the same [view * RasterBucketCount + bucket] indexing.
		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));

		Handle<GPUBuffer>& countBuffer = m_CountBuffers[phaseIndex][frameIndex];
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

		Handle<GPUBuffer>& readbackBuffer = m_ReadbackBuffers[phaseIndex][frameIndex];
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

		m_CountCapacity[phaseIndex][frameIndex] = viewCount;
	}

	uint64_t InstanceCulling::GetCountByteOffset(uint32_t view, uint32_t bucket, uint32_t meshletViewCount)
	{
		return ((2ull * meshletViewCount + view) * RasterBucketCount + bucket) * sizeof(uint32_t);
	}

	void InstanceCulling::ClearCounts(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));
		compute.FillBuffer(m_CountBuffers[(size_t)phase][frameIndex], 0, byteSize, 0u);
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
		uint32_t maxChunksPerView,
		uint32_t phase2MaxChunksPerView,
		bool debugForceMainViewToPhase2) const
	{
		if (instanceCount == 0 || viewCount == 0)
		{
			return;
		}

		GPUBuffer* cullViewBuffer = ResourceManager::GetBuffer(m_CullViewBuffers[frameIndex]);
		GPUBuffer* argsBuffer = ResourceManager::GetBuffer(m_ArgsBuffers[(size_t)CullPhase::Phase1][frameIndex]);
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_CountBuffers[(size_t)CullPhase::Phase1][frameIndex]);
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
			GPUBuffer* workItemBuffer = ResourceManager::GetBuffer(m_WorkItemBuffers[(size_t)CullPhase::Phase1][frameIndex]);
			GPUBuffer* dispatchArgsBuffer = ResourceManager::GetBuffer(m_DispatchArgsBuffers[(size_t)CullPhase::Phase1][frameIndex]);
			GPUBuffer* phase2WorkItemBuffer = ResourceManager::GetBuffer(m_WorkItemBuffers[(size_t)CullPhase::Phase2][frameIndex]);
			GPUBuffer* phase2DispatchArgsBuffer = ResourceManager::GetBuffer(m_DispatchArgsBuffers[(size_t)CullPhase::Phase2][frameIndex]);
			CORE_ASSERT(workItemBuffer && dispatchArgsBuffer && phase2WorkItemBuffer && phase2DispatchArgsBuffer,
				"InstanceCulling meshlet work-item buffers are invalid");
			pushConstants.WorkItemBufferAddress = workItemBuffer->GetDeviceAddress();
			pushConstants.DispatchArgsBufferAddress = dispatchArgsBuffer->GetDeviceAddress();
			pushConstants.Phase2WorkItemBufferAddress = phase2WorkItemBuffer->GetDeviceAddress();
			pushConstants.Phase2DispatchArgsBufferAddress = phase2DispatchArgsBuffer->GetDeviceAddress();
			pushConstants.MaxChunksPerView = maxChunksPerView;
			pushConstants.Phase2MaxChunksPerView = phase2MaxChunksPerView;
			pushConstants.DebugForceMainViewToPhase2 = debugForceMainViewToPhase2 ? 1u : 0u;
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
		CullPhase phase,
		uint32_t frameIndex,
		uint64_t instanceBufferAddress,
		uint64_t meshletRangeBufferAddress,
		uint64_t meshletBoundsBufferAddress,
		uint32_t viewCount,
		uint32_t argsPerView,
		uint32_t maxChunksPerView,
		const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
		bool useSubgroupCompaction,
		bool useConeCulling,
		const MeshletCullHZBParams& hzbParams) const
	{
		if (viewCount == 0 || argsPerView == 0)
		{
			return;
		}

		const size_t phaseIndex = (size_t)phase;
		GPUBuffer* workItemBuffer = ResourceManager::GetBuffer(m_WorkItemBuffers[phaseIndex][frameIndex]);
		GPUBuffer* argsBuffer = ResourceManager::GetBuffer(m_ArgsBuffers[phaseIndex][frameIndex]);
		GPUBuffer* visibleMeshletBuffer = ResourceManager::GetBuffer(m_VisibleMeshletBuffers[phaseIndex][frameIndex]);
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_CountBuffers[phaseIndex][frameIndex]);
		GPUBuffer* dispatchArgsBuffer = ResourceManager::GetBuffer(m_DispatchArgsBuffers[phaseIndex][frameIndex]);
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

		pushConstants.HZBTestViewBufferAddress = hzbParams.TestViewBufferAddress;
		pushConstants.HZBMip0Width = hzbParams.Mip0Size.x;
		pushConstants.HZBMip0Height = hzbParams.Mip0Size.y;
		pushConstants.HZBMipCount = hzbParams.MipCount;
		uint32_t flags = 0;
		if (hzbParams.Enabled)
		{
			flags |= MeshletCullFlagHZBTestEnabled;
		}
		if (hzbParams.UseMinmaxSampler)
		{
			flags |= MeshletCullFlagUseMinmaxSampler;
		}
		if (hzbParams.ForwardRejectsToPhase2)
		{
			GPUBuffer* phase2WorkItemBuffer = ResourceManager::GetBuffer(m_WorkItemBuffers[(size_t)CullPhase::Phase2][frameIndex]);
			GPUBuffer* phase2DispatchArgsBuffer = ResourceManager::GetBuffer(m_DispatchArgsBuffers[(size_t)CullPhase::Phase2][frameIndex]);
			CORE_ASSERT(phase2WorkItemBuffer && phase2DispatchArgsBuffer, "InstanceCulling Phase2 work-item buffers are invalid");
			pushConstants.Phase2WorkItemBufferAddress = phase2WorkItemBuffer->GetDeviceAddress();
			pushConstants.Phase2DispatchArgsBufferAddress = phase2DispatchArgsBuffer->GetDeviceAddress();
			flags |= MeshletCullFlagForwardRejectsToPhase2;
		}
		if (hzbParams.DebugCaptureRejects)
		{
			GPUBuffer* debugArgsBuffer = ResourceManager::GetBuffer(m_DebugHZBRejectArgsBuffers[frameIndex]);
			GPUBuffer* debugVisibleMeshletBuffer = ResourceManager::GetBuffer(m_DebugHZBRejectVisibleMeshletBuffers[frameIndex]);
			GPUBuffer* debugCountBuffer = ResourceManager::GetBuffer(m_DebugHZBRejectCountBuffers[frameIndex]);
			CORE_ASSERT(debugArgsBuffer && debugVisibleMeshletBuffer && debugCountBuffer, "InstanceCulling debug-reject buffers are invalid");
			pushConstants.DebugArgsBufferAddress = debugArgsBuffer->GetDeviceAddress();
			pushConstants.DebugVisibleMeshletBufferAddress = debugVisibleMeshletBuffer->GetDeviceAddress();
			pushConstants.DebugCountBufferAddress = debugCountBuffer->GetDeviceAddress();
			pushConstants.DebugCapacity = m_DebugHZBRejectCapacity[frameIndex];
			flags |= MeshletCullFlagDebugCaptureHZBRejects;
		}
		pushConstants.Flags = flags;

		compute.BindPipeline(m_MeshletCullPipeline);
		compute.BindDescriptorSets(m_HZBBindGroup, HZBBindingSetIndex);

		// One indirect dispatch per view: each view's chunk count (written by
		// InstanceCull's Dispatch above) differs, and vkCmdDispatchIndirect
		// has no per-dimension "rows" the way Dispatch's groupCountY trick
		// does.
		for (uint32_t view = 0; view < viewCount; ++view)
		{
			pushConstants.ViewIndex = view;
			pushConstants.WorkItemChunkBase = view * maxChunksPerView;
			pushConstants.Phase2WorkItemChunkBase = view * hzbParams.Phase2MaxChunksPerView;
			compute.SetPushConstants(AsBytes(pushConstants));
			compute.DispatchIndirect(m_DispatchArgsBuffers[phaseIndex][frameIndex], GetDispatchArgsByteOffset(view));
		}
	}

	void InstanceCulling::CopyCountsToReadback(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const size_t phaseIndex = (size_t)phase;
		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));
		compute.CopyBuffer(m_CountBuffers[phaseIndex][frameIndex], m_ReadbackBuffers[phaseIndex][frameIndex], byteSize);
		m_ReadbackViewCounts[phaseIndex][frameIndex] = viewCount;
	}

	std::span<const uint32_t> InstanceCulling::ReadVisibleCounts(CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		const size_t phaseIndex = (size_t)phase;
		if (viewCount == 0 || viewCount != m_ReadbackViewCounts[phaseIndex][frameIndex] || !m_ReadbackBuffers[phaseIndex][frameIndex].IsValid())
		{
			return {};
		}

		GPUBuffer* readbackBuffer = ResourceManager::GetBuffer(m_ReadbackBuffers[phaseIndex][frameIndex]);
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

	void InstanceCulling::EnsureDebugHZBRejectCapacity(uint32_t frameIndex, uint32_t capacity)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the debug HZB-reject buffer set");

		if (capacity == 0 || capacity <= m_DebugHZBRejectCapacity[frameIndex])
		{
			return;
		}

		Handle<GPUBuffer>& argsBuffer = m_DebugHZBRejectArgsBuffers[frameIndex];
		if (argsBuffer.IsValid())
		{
			ResourceManager::DestroyBuffer(argsBuffer);
		}
		GPUBufferSpecification argsSpec;
		argsSpec.DebugName = "DebugHZBRejectArgs";
		argsSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		argsSpec.Size = capacity * static_cast<uint32_t>(sizeof(IndirectDrawCommand));
		argsSpec.Usage = GPUBufferUsage::IndirectBufferUsage;
		argsBuffer = ResourceManager::CreateBuffer(argsSpec);

		Handle<GPUBuffer>& visibleMeshletBuffer = m_DebugHZBRejectVisibleMeshletBuffers[frameIndex];
		if (visibleMeshletBuffer.IsValid())
		{
			ResourceManager::DestroyBuffer(visibleMeshletBuffer);
		}
		GPUBufferSpecification visibleMeshletSpec;
		visibleMeshletSpec.DebugName = "DebugHZBRejectVisibleMeshlets";
		visibleMeshletSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		visibleMeshletSpec.Size = capacity * static_cast<uint32_t>(sizeof(VisibleMeshlet));
		visibleMeshletSpec.Usage = GPUBufferUsage::StorageBufferUsage;
		visibleMeshletBuffer = ResourceManager::CreateBuffer(visibleMeshletSpec);

		Handle<GPUBuffer>& countBuffer = m_DebugHZBRejectCountBuffers[frameIndex];
		if (countBuffer.IsValid())
		{
			ResourceManager::DestroyBuffer(countBuffer);
		}
		GPUBufferSpecification countSpec;
		countSpec.DebugName = "DebugHZBRejectCount";
		// Single uint32: DrawIndexedIndirectCount's countBuffer, same
		// IndirectBufferUsage reasoning as EnsureCountCapacity's.
		countSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		countSpec.Size = static_cast<uint32_t>(sizeof(uint32_t));
		countSpec.Usage = GPUBufferUsage::IndirectBufferUsage;
		countBuffer = ResourceManager::CreateBuffer(countSpec);

		m_DebugHZBRejectCapacity[frameIndex] = capacity;
	}

	void InstanceCulling::ClearDebugHZBRejectCount(ComputeCommandList& compute, uint32_t frameIndex) const
	{
		const Handle<GPUBuffer> countBuffer = m_DebugHZBRejectCountBuffers[frameIndex];
		if (!countBuffer.IsValid())
		{
			return;
		}
		compute.FillBuffer(countBuffer, 0, sizeof(uint32_t), 0u);
	}
}
