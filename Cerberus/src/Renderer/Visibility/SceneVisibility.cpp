#include "pch.h"
#include "SceneVisibility.h"

#include "Renderer/Core/Renderer.h"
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
#include <algorithm>

namespace cerberus
{
	namespace
	{
		// Mirrors InstanceCull.comp's push_constant block exactly (order and widths).
		struct InstanceCullPushConstants
		{
			uint64_t InstanceBufferAddress = 0;
			uint64_t CullViewBufferAddress = 0;
			uint64_t OutputDrawCommandBufferAddress = 0;
			uint64_t OutputCountBufferAddress = 0;
			uint32_t InstanceCount = 0;
			uint32_t ViewCount = 0;
			uint32_t CompactMode = 0;
			uint32_t BucketFirstDrawCommand[RasterBucketCount]{};
			uint32_t BucketCount[RasterBucketCount]{};
			// Explicit padding matches the GLSL push constant layout's 8-byte alignment.
			uint32_t Padding = 0;
			uint64_t InitialWorkItemBufferAddress = 0;
			uint64_t InitialDispatchArgsBufferAddress = 0;
			// Only the main camera may route directly to retest; shadow cascades use the initial buffers.
			uint64_t RetestWorkItemBufferAddress = 0;
			uint64_t RetestDispatchArgsBufferAddress = 0;
			uint32_t DrawCommandCapacityPerView = 0;
			uint32_t MaxInitialChunksPerView = 0;
			uint32_t MaxRetestChunksPerView = 0;
			uint32_t UseMeshletGranularity = 0;
			uint32_t DebugForceMainViewToRetest = 0;
			// Whole-instance HZB pretest; mirrors InstanceCullHZBParams.
			uint32_t UseHZBOcclusion = 0;
			uint32_t UseMinmaxSampler = 0;
			uint32_t HZBMipCount = 0;
			float HZBMip0Width = 0.0f;
			float HZBMip0Height = 0.0f;
			uint64_t HZBTestViewBufferAddress = 0;
			uint64_t InstanceRetestListBufferAddress = 0;
			uint64_t InstanceRetestDispatchArgsBufferAddress = 0;
		};
		static_assert(sizeof(InstanceCullPushConstants) == 176, "InstanceCullPushConstants must match InstanceCull.comp's push_constant block");

		static_assert(offsetof(InstanceCullPushConstants, InitialWorkItemBufferAddress) == 80);
		static_assert(offsetof(InstanceCullPushConstants, RetestWorkItemBufferAddress) == 96);
		static_assert(offsetof(InstanceCullPushConstants, DrawCommandCapacityPerView) == 112);
		static_assert(offsetof(InstanceCullPushConstants, MaxInitialChunksPerView) == 116);
		static_assert(offsetof(InstanceCullPushConstants, MaxRetestChunksPerView) == 120);
		static_assert(offsetof(InstanceCullPushConstants, UseMeshletGranularity) == 124);
		static_assert(offsetof(InstanceCullPushConstants, DebugForceMainViewToRetest) == 128);
		static_assert(offsetof(InstanceCullPushConstants, UseHZBOcclusion) == 132);
		static_assert(offsetof(InstanceCullPushConstants, HZBTestViewBufferAddress) == 152);
		static_assert(offsetof(InstanceCullPushConstants, InstanceRetestListBufferAddress) == 160);

		// Mirrors MeshletCull.comp's push_constant block exactly.
		struct MeshletCullPushConstants
		{
			uint64_t InstanceBufferAddress = 0;
			uint64_t WorkItemBufferAddress = 0;
			uint64_t ClusterIndexRangeBufferAddress = 0;
			uint64_t MeshletBoundsBufferAddress = 0;
			uint64_t OutputDrawCommandBufferAddress = 0;
			uint64_t VisibleMeshletBufferAddress = 0;
			uint64_t OutputCountBufferAddress = 0;
			uint64_t CullViewBufferAddress = 0;
			uint32_t ViewIndex = 0;
			uint32_t ViewCount = 0;
			uint32_t DrawCommandCapacityPerView = 0;
			uint32_t WorkItemChunkBase = 0;
			uint32_t BucketFirstDrawCommand[RasterBucketCount]{};
			uint32_t UseSubgroupCompaction = 0;
			// Only used for one-sided instances with a safe positive-determinant transform.
			// See GPUInstanceData::DisableConeCulling and MeshletCull.comp.
			uint32_t UseConeCulling = 0;
			// The HZB camera must match the frame that generated its depth.
			uint64_t HZBTestViewBufferAddress = 0;
			uint64_t RetestWorkItemBufferAddress = 0;
			uint64_t RetestDispatchArgsBufferAddress = 0;
			// Only valid (non-zero) when DebugCaptureRejects is set -- see
			// MeshletCullHZBParams::DebugCaptureRejects's comment.
			uint64_t DebugDrawCommandBufferAddress = 0;
			uint64_t DebugVisibleMeshletBufferAddress = 0;
			uint64_t DebugOutputCountBufferAddress = 0;
			float HZBMip0Width = 0.0f;
			float HZBMip0Height = 0.0f;
			uint32_t HZBMipCount = 0;
			uint32_t MaxRetestChunksPerView = 0;
			// bit0 HZBTestEnabled, bit1 UseMinmaxSampler, bit2 QueueOccludedMeshletsForRetest,
			// bit3 DebugCaptureHZBRejects, bit4 AccumulateAccepted.
			uint32_t Flags = 0;
			// Debug output capacity bounds shader writes when reject capture is enabled.
			uint32_t DebugCapacity = 0;
			// Only valid (non-zero) when phase == OcclusionRetest -- Initial's own
			// output, appended to; see CullPhase's comment.
			uint64_t AccumulatedDrawCommandBufferAddress = 0;
			uint64_t AccumulatedVisibleMeshletBufferAddress = 0;
			uint64_t AccumulatedCountBufferAddress = 0;
			uint64_t InputDispatchArgsBufferAddress = 0;
		};
		static_assert(sizeof(MeshletCullPushConstants) == 208, "MeshletCullPushConstants must match MeshletCull.comp's push_constant block");
		static_assert(offsetof(MeshletCullPushConstants, HZBTestViewBufferAddress) == 104);
		static_assert(offsetof(MeshletCullPushConstants, DebugDrawCommandBufferAddress) == 128);
		static_assert(offsetof(MeshletCullPushConstants, HZBMip0Width) == 152);
		static_assert(offsetof(MeshletCullPushConstants, MaxRetestChunksPerView) == 164);
		static_assert(offsetof(MeshletCullPushConstants, Flags) == 168);
		static_assert(offsetof(MeshletCullPushConstants, AccumulatedDrawCommandBufferAddress) == 176);
		static_assert(offsetof(MeshletCullPushConstants, InputDispatchArgsBufferAddress) == 200);

		// Mirrors InstanceCullOcclusionRetest.comp's push_constant block exactly.
		struct InstanceOcclusionRetestPushConstants
		{
			uint64_t InstanceBufferAddress = 0;
			uint64_t RetestInstanceBufferAddress = 0;
			uint64_t HZBTestViewBufferAddress = 0;
			uint64_t RetestWorkItemBufferAddress = 0;
			uint64_t RetestDispatchArgsBufferAddress = 0;
			uint64_t OutputCountBufferAddress = 0;
			float HZBMip0Width = 0.0f;
			float HZBMip0Height = 0.0f;
			uint32_t HZBMipCount = 0;
			uint32_t UseMinmaxSampler = 0;
			uint32_t ViewCount = 0;
			uint32_t MaxRetestChunksPerView = 0;
			uint64_t InputDispatchArgsBufferAddress = 0;
		};
		static_assert(sizeof(InstanceOcclusionRetestPushConstants) == 80,
			"InstanceOcclusionRetestPushConstants must match InstanceCullOcclusionRetest.comp's push_constant block");
		static_assert(offsetof(InstanceOcclusionRetestPushConstants, MaxRetestChunksPerView) == 68);
		static_assert(offsetof(InstanceOcclusionRetestPushConstants, InputDispatchArgsBufferAddress) == 72);

		// Mirrors BuildMeshTaskArgs.comp's push_constant block exactly.
		struct BuildMeshTaskArgsPushConstants
		{
			uint64_t CountBufferAddress = 0;
			uint64_t MeshTaskArgsBufferAddress = 0;
			uint32_t ViewCount = 0;
			uint32_t MeshletCountViewOffset = 0;
			uint32_t MaxMeshWorkGroupCountX = 0;
			uint32_t MaxMeshWorkGroupCountY = 0;
			uint32_t MaxMeshWorkGroupTotalCount = 0;
			uint32_t IsRetest = 0;
			uint64_t AccumulatedCountBufferAddress = 0;
			uint32_t BucketCapacity[RasterBucketCount]{};
			uint64_t DebugCountBufferAddress = 0;
			uint32_t DebugCapacity = 0;
			uint32_t WriteMeshTaskArgs = 0;
			uint64_t RetestDispatchArgsBufferAddress = 0;
		};
		static_assert(sizeof(BuildMeshTaskArgsPushConstants) == 88,
			"BuildMeshTaskArgsPushConstants must match BuildMeshTaskArgs.comp's push_constant block");
		static_assert(offsetof(BuildMeshTaskArgsPushConstants, AccumulatedCountBufferAddress) == 40);
		static_assert(offsetof(BuildMeshTaskArgsPushConstants, BucketCapacity) == 48);
		static_assert(offsetof(BuildMeshTaskArgsPushConstants, DebugCountBufferAddress) == 64);
		static_assert(offsetof(BuildMeshTaskArgsPushConstants, WriteMeshTaskArgs) == 76);
		static_assert(offsetof(BuildMeshTaskArgsPushConstants, RetestDispatchArgsBufferAddress) == 80);

		constexpr uint32_t MeshletCullFlagHZBTestEnabled = 1u;
		constexpr uint32_t MeshletCullFlagUseMinmaxSampler = 2u;
		constexpr uint32_t MeshletCullFlagQueueOccludedForRetest = 4u;
		constexpr uint32_t MeshletCullFlagDebugCaptureHZBRejects = 8u;
		constexpr uint32_t MeshletCullFlagAccumulateAccepted = 16u;

		constexpr uint32_t InstanceCullGroupSizeX = 64;
		constexpr uint32_t HZBBindingSetIndex = 0;
		constexpr uint32_t HZBSamplerBinding = 0;
		// 0-7: existing instance/triangle/draw/rejection counters.
		// 8,10: frustum candidate slots (low/high words), 9: overflow flags
		// (bit 0 retest queue, bit 1 visible output), 11: admitted retest chunks.
		// 12: requested visible slots per phase, 13: global retest requests (P2, view 0/bucket 0).
		constexpr uint32_t CountRegionCount = SceneVisibility::RequestedRetestCountRegion + 1u;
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

		// Plane order: Left, Right, Bottom, Top, Near, Far.
		// Vulkan standard-Z clip space uses rowZ for the near plane and rowW - rowZ for far.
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

	SceneVisibility::SceneVisibility()
	{
		auto& shaderLibrary = RendererResources::GetShaderLibrary();
		CORE_ASSERT(!shaderLibrary.Contains("InstanceCull"), "InstanceCull compute shader is already owned by another SceneVisibility instance");
		CORE_ASSERT(!shaderLibrary.Contains("MeshletCull"), "MeshletCull compute shader is already owned by another SceneVisibility instance");
		CORE_ASSERT(!shaderLibrary.Contains("InstanceCullOcclusionRetest"), "InstanceCullOcclusionRetest compute shader is already owned by another SceneVisibility instance");
		CORE_ASSERT(!shaderLibrary.Contains("BuildMeshTaskArgs"), "BuildMeshTaskArgs compute shader is already owned by another SceneVisibility instance");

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

		ShaderSpecification instanceOcclusionRetestSpecification;
		instanceOcclusionRetestSpecification.Name = "InstanceCullOcclusionRetest";
		instanceOcclusionRetestSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/InstanceCullOcclusionRetest.comp" }
		};
		shaderLibrary.Load(instanceOcclusionRetestSpecification, true);

		ShaderSpecification buildMeshTaskArgsSpecification;
		buildMeshTaskArgsSpecification.Name = "BuildMeshTaskArgs";
		buildMeshTaskArgsSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/BuildMeshTaskArgs.comp" }
		};
		shaderLibrary.Load(buildMeshTaskArgsSpecification, true);
		RenderQueueManager::ExecuteRenderQueue();

		m_InstanceCullPipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("InstanceCull"));
		m_MeshletCullPipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("MeshletCull"));
		m_InstanceOcclusionRetestPipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("InstanceCullOcclusionRetest"));
		m_BuildMeshTaskArgsPipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("BuildMeshTaskArgs"));
		RenderQueueManager::ExecuteRenderQueue();

		BindGroupLayout::BindGroupLayoutInfo hzbLayoutInfo;
		hzbLayoutInfo.Set = HZBBindingSetIndex;
		hzbLayoutInfo.ImageSamplers = {
			BindGroupLayout::ImageBinding{ "HZB", HZBSamplerBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT, false }
		};
		m_HZBBindGroupLayout = ResourceManager::CreateBindGroupLayout(hzbLayoutInfo);
	}

	SceneVisibility::~SceneVisibility()
	{
		if (m_InstanceCullPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_InstanceCullPipeline);
		}
		if (m_MeshletCullPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_MeshletCullPipeline);
		}
		if (m_InstanceOcclusionRetestPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_InstanceOcclusionRetestPipeline);
		}
		if (m_BuildMeshTaskArgsPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_BuildMeshTaskArgsPipeline);
		}
		if (m_HZBBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_HZBBindGroup);
		}
		if (m_HZBBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_HZBBindGroupLayout);
		}

		const auto destroyBuffer = [](Handle<GPUBuffer> buffer)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		};

		for (VisibilityFrameResources& frame : m_FrameResources)
		{
			destroyBuffer(frame.CullViews.Buffer);
			for (VisibilityPhaseResources& phase : frame.Phases)
			{
				destroyBuffer(phase.HZBTestViewBuffer);
				destroyBuffer(phase.IndirectDrawArgs.Buffer);
				destroyBuffer(phase.Counts.Buffer);
				destroyBuffer(phase.ReadbackBuffer);
				destroyBuffer(phase.MeshletWorkItems.Buffer);
				destroyBuffer(phase.IndirectDispatchArgs.Buffer);
				destroyBuffer(phase.VisibleMeshlets.Buffer);
				destroyBuffer(phase.MeshTaskArgs.Buffer);
			}
			destroyBuffer(frame.DebugHZBRejects.IndirectDrawArgsBuffer);
			destroyBuffer(frame.DebugHZBRejects.VisibleMeshletBuffer);
			destroyBuffer(frame.DebugHZBRejects.CountBuffer);
			destroyBuffer(frame.InstanceRetest.Instances.Buffer);
			destroyBuffer(frame.InstanceRetest.IndirectDispatchArgsBuffer);
		}
		RendererResources::GetShaderLibrary().Unload("InstanceCull");
		RendererResources::GetShaderLibrary().Unload("MeshletCull");
		RendererResources::GetShaderLibrary().Unload("InstanceCullOcclusionRetest");
		RendererResources::GetShaderLibrary().Unload("BuildMeshTaskArgs");
	}

	void SceneVisibility::UploadViews(uint32_t frameIndex, std::span<const CullView> views)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the CullView buffer set");

		const uint32_t viewCount = static_cast<uint32_t>(views.size());
		if (viewCount > m_FrameResources[frameIndex].CullViews.Capacity)
		{
			Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].CullViews.Buffer;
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
			m_FrameResources[frameIndex].CullViews.Capacity = viewCount;
		}

		if (viewCount == 0)
		{
			return;
		}

		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].CullViews.Buffer);
		CORE_ASSERT(gpuBuffer, "Invalid CullView buffer");

		ResourceAllocator allocator("CullViews");
		uint8_t* mappedDestination = allocator.MapMemory<uint8_t>(gpuBuffer->Allocation);
		std::memcpy(mappedDestination, views.data(), views.size() * sizeof(CullView));
		allocator.UnmapMemory(gpuBuffer->Allocation);
	}

	void SceneVisibility::UploadHZBTestView(CullPhase phase, uint32_t frameIndex, const HZBTestView& view)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the HZBTestView buffer set");

		Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].Phases[(size_t)phase].HZBTestViewBuffer;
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
		uint8_t* mappedDestination = allocator.MapMemory<uint8_t>(gpuBuffer->Allocation);
		std::memcpy(mappedDestination, &view, sizeof(HZBTestView));
		allocator.UnmapMemory(gpuBuffer->Allocation);
	}

	uint64_t SceneVisibility::GetHZBTestViewBufferAddress(CullPhase phase, uint32_t frameIndex) const
	{
		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)phase].HZBTestViewBuffer);
		return gpuBuffer ? gpuBuffer->GetDeviceAddress() : 0;
	}

	void SceneVisibility::SetHZBView(Handle<ImageView> hzbFullChainSampledView)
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

	SceneVisibility::AllocationStats SceneVisibility::GetAllocationStats(uint32_t frameIndex) const
	{
		const auto& initial = m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial];
		const auto& retest = m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest];
		return { initial.IndirectDrawArgs.Capacity, retest.IndirectDrawArgs.Capacity,
			initial.VisibleMeshlets.Capacity, initial.MeshletWorkItems.Capacity, retest.MeshletWorkItems.Capacity };
	}

	void SceneVisibility::EnsureIndirectDrawArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t drawCommandCapacityPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the InstanceCull args buffer set");

		if (viewCount == 0 || drawCommandCapacityPerView == 0)
		{
			return;
		}

		const uint32_t requiredSlotCount = viewCount * drawCommandCapacityPerView;
		const size_t phaseIndex = (size_t)phase;
		if (requiredSlotCount <= m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDrawArgs.Capacity)
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDrawArgs.Buffer;
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		// Initial's buffer becomes the frame's accumulated result once
		// DispatchMeshletCulling(OcclusionRetest, ...) appends to it; OcclusionRetest's
		// own buffer stays pending/temporary, read only by the second PreDepth pass.
		spec.DebugName = phase == CullPhase::Initial ? "AccumulatedIndirectDrawArgs" : "RetestIndirectDrawArgs";
		// Per-frame device-local buffers are protected from reuse by the frame fence.
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = requiredSlotCount * static_cast<uint32_t>(sizeof(IndirectDrawCommand));
		spec.Usage = GPUBufferUsage::IndirectBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDrawArgs.Capacity = requiredSlotCount;
	}

	uint64_t SceneVisibility::GetIndirectDrawArgsViewByteOffset(uint32_t view, uint32_t drawCommandCapacityPerView)
	{
		return uint64_t(view) * uint64_t(drawCommandCapacityPerView) * sizeof(IndirectDrawCommand);
	}

	void SceneVisibility::EnsureWorkItemCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t maxChunksPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull work-item buffer set");

		if (viewCount == 0 || maxChunksPerView == 0)
		{
			return;
		}

		const size_t phaseIndex = (size_t)phase;
		const uint32_t requiredSlotCount = static_cast<uint32_t>(uint64_t(viewCount) * maxChunksPerView);
		if (requiredSlotCount <= m_FrameResources[frameIndex].Phases[phaseIndex].MeshletWorkItems.Capacity)
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].Phases[phaseIndex].MeshletWorkItems.Buffer;
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		// Pending work only: InputWorkItems is fully drained by MeshletCull's own dispatch.
		spec.DebugName = phase == CullPhase::Initial ? "InitialMeshletWorkItems" : "RetestMeshletWorkItems";
		// Device-local, written through BDA by InstanceCull and consumed the
		// same frame by MeshletCull -- same per-frame-in-flight WAR reasoning
		// as the args buffer (EnsureIndirectDrawArgsCapacity).
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = static_cast<uint32_t>(uint64_t(requiredSlotCount) * sizeof(MeshletWorkItem));
		spec.Usage = GPUBufferUsage::StorageBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_FrameResources[frameIndex].Phases[phaseIndex].MeshletWorkItems.Capacity = requiredSlotCount;
	}

	uint64_t SceneVisibility::GetWorkItemViewByteOffset(uint32_t view, uint32_t maxChunksPerView)
	{
		return uint64_t(view) * uint64_t(maxChunksPerView) * sizeof(MeshletWorkItem);
	}

	void SceneVisibility::EnsureIndirectDispatchArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull dispatch-args buffer set");

		const size_t phaseIndex = (size_t)phase;
		if (viewCount == 0 || viewCount <= m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDispatchArgs.Capacity)
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDispatchArgs.Buffer;
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = phase == CullPhase::Initial ? "InitialMeshletIndirectDispatchArgs" : "RetestMeshletIndirectDispatchArgs";
		// Device-local; IndirectBufferUsage so vkCmdDispatchIndirect can read
		// it directly (same reasoning as the args/count buffers' Indirect
		// usage above).
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = viewCount * static_cast<uint32_t>(sizeof(DispatchIndirectCommand));
		spec.Usage = GPUBufferUsage::IndirectBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDispatchArgs.Capacity = viewCount;
	}

	uint64_t SceneVisibility::GetIndirectDispatchArgsByteOffset(uint32_t view)
	{
		return uint64_t(view) * sizeof(DispatchIndirectCommand);
	}

	void SceneVisibility::ClearIndirectDispatchArgs(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const Handle<GPUBuffer> buffer = m_FrameResources[frameIndex].Phases[(size_t)phase].IndirectDispatchArgs.Buffer;
		for (uint32_t view = 0; view < viewCount; ++view)
		{
			const uint64_t base = GetIndirectDispatchArgsByteOffset(view);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, X), sizeof(uint32_t), 0u);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, Y), sizeof(uint32_t), 1u);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, Z), sizeof(uint32_t), 1u);
			compute.FillBuffer(buffer, base + offsetof(DispatchIndirectCommand, WorkGroupCount), sizeof(uint32_t), 0u);
		}
	}

	void SceneVisibility::EnsureVisibleMeshletCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t drawCommandCapacityPerView)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the MeshletCull visible-meshlet buffer set");

		// Packed into PackVisibilityId's upper 25 bits -- see Common/MeshletData.glsl.
		CORE_ASSERT(drawCommandCapacityPerView < VisibilityMeshletSlotLimit,
			"Draw-command capacity per view exceeds the visibility buffer's 25-bit meshlet-slot budget");

		if (viewCount == 0 || drawCommandCapacityPerView == 0)
		{
			return;
		}

		const uint32_t requiredSlotCount = viewCount * drawCommandCapacityPerView;
		const size_t phaseIndex = (size_t)phase;
		if (requiredSlotCount <= m_FrameResources[frameIndex].Phases[phaseIndex].VisibleMeshlets.Capacity)
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].Phases[phaseIndex].VisibleMeshlets.Buffer;
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = phase == CullPhase::Initial ? "AccumulatedVisibleMeshlets" : "RetestVisibleMeshlets";
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = requiredSlotCount * static_cast<uint32_t>(sizeof(VisibleMeshlet));
		spec.Usage = GPUBufferUsage::StorageBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_FrameResources[frameIndex].Phases[phaseIndex].VisibleMeshlets.Capacity = requiredSlotCount;
	}

	void SceneVisibility::EnsureCountCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the InstanceCull count buffer set");

		const size_t phaseIndex = (size_t)phase;
		if (viewCount == 0 || viewCount <= m_FrameResources[frameIndex].Phases[phaseIndex].Counts.Capacity)
		{
			return;
		}

		// All regions share view/bucket indexing; instance and meshlet draw counts also feed indirect draws.
		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));

		Handle<GPUBuffer>& countBuffer = m_FrameResources[frameIndex].Phases[phaseIndex].Counts.Buffer;
		if (countBuffer.IsValid())
		{
			ResourceManager::DestroyBuffer(countBuffer);
		}

		GPUBufferSpecification countSpec;
		countSpec.DebugName = phase == CullPhase::Initial ? "AccumulatedCount" : "RetestCount";
		// Indirect usage is required for GPU-written counters consumed by DrawIndexedIndirectCount.
		countSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		countSpec.Size = byteSize;
		countSpec.Usage = GPUBufferUsage::IndirectBufferUsage;
		countBuffer = ResourceManager::CreateBuffer(countSpec);

		Handle<GPUBuffer>& readbackBuffer = m_FrameResources[frameIndex].Phases[phaseIndex].ReadbackBuffer;
		if (readbackBuffer.IsValid())
		{
			ResourceManager::DestroyBuffer(readbackBuffer);
		}

		GPUBufferSpecification readbackSpec;
		readbackSpec.DebugName = phase == CullPhase::Initial ? "AccumulatedCountReadback" : "RetestCountReadback";
		readbackSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_TO_CPU;
		readbackSpec.Size = byteSize;
		readbackSpec.Usage = GPUBufferUsage::ReadbackBufferUsage;
		readbackBuffer = ResourceManager::CreateBuffer(readbackSpec);

		m_FrameResources[frameIndex].Phases[phaseIndex].Counts.Capacity = viewCount;
	}

	uint64_t SceneVisibility::GetCountByteOffset(uint32_t view, uint32_t bucket, uint32_t meshletViewCount)
	{
		return ((2ull * meshletViewCount + view) * RasterBucketCount + bucket) * sizeof(uint32_t);
	}

	void SceneVisibility::EnsureMeshTaskArgsCapacity(CullPhase phase, uint32_t frameIndex, uint32_t viewCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the mesh-task indirect-args buffer set");

		const size_t phaseIndex = (size_t)phase;
		if (viewCount == 0 || viewCount <= m_FrameResources[frameIndex].Phases[phaseIndex].MeshTaskArgs.Capacity)
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].Phases[phaseIndex].MeshTaskArgs.Buffer;
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = phase == CullPhase::Initial ? "MeshTaskArgs" : "RetestMeshTaskArgs";
		// Indirect usage: GraphicsCommandList::DrawMeshTasksIndirect will read this directly.
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = viewCount * RasterBucketCount * static_cast<uint32_t>(sizeof(MeshTaskIndirectCommand));
		spec.Usage = GPUBufferUsage::IndirectBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_FrameResources[frameIndex].Phases[phaseIndex].MeshTaskArgs.Capacity = viewCount;
	}

	uint64_t SceneVisibility::GetMeshTaskArgsByteOffset(uint32_t view, uint32_t bucket)
	{
		return (uint64_t(view) * RasterBucketCount + bucket) * sizeof(MeshTaskIndirectCommand);
	}

	void SceneVisibility::DispatchFinalizeMeshletCounts(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount, uint32_t meshletCountViewOffset,
		const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges, bool writeMeshTaskArgs, bool clampDebugCount,
		uint32_t maxMeshWorkGroupCountX, uint32_t maxMeshWorkGroupCountY, uint32_t maxMeshWorkGroupTotalCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const size_t phaseIndex = (size_t)phase;
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].Counts.Buffer);
		CORE_ASSERT(countBuffer, "SceneVisibility meshlet count buffer is invalid");

		BuildMeshTaskArgsPushConstants pushConstants;
		pushConstants.CountBufferAddress = countBuffer->GetDeviceAddress();
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			pushConstants.BucketCapacity[bucket] = bucketRanges[bucket].Count;
		}
		if (writeMeshTaskArgs)
		{
			GPUBuffer* meshTaskArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].MeshTaskArgs.Buffer);
			CORE_ASSERT(meshTaskArgsBuffer, "SceneVisibility mesh-task-args buffer is invalid");
			pushConstants.MeshTaskArgsBufferAddress = meshTaskArgsBuffer->GetDeviceAddress();
			pushConstants.WriteMeshTaskArgs = 1u;
		}
		pushConstants.ViewCount = viewCount;
		pushConstants.MeshletCountViewOffset = meshletCountViewOffset;
		pushConstants.MaxMeshWorkGroupCountX = maxMeshWorkGroupCountX;
		pushConstants.MaxMeshWorkGroupCountY = maxMeshWorkGroupCountY;
		pushConstants.MaxMeshWorkGroupTotalCount = maxMeshWorkGroupTotalCount;
		if (phase == CullPhase::OcclusionRetest)
		{
			pushConstants.IsRetest = 1u;
			pushConstants.RetestDispatchArgsBufferAddress = ResourceManager::GetBuffer(
				m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDispatchArgs.Buffer)->GetDeviceAddress();
			pushConstants.AccumulatedCountBufferAddress = ResourceManager::GetBuffer(
				m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].Counts.Buffer)->GetDeviceAddress();
			if (clampDebugCount)
			{
				const auto& debug = m_FrameResources[frameIndex].DebugHZBRejects;
				GPUBuffer* debugCountBuffer = ResourceManager::GetBuffer(debug.CountBuffer);
				CORE_ASSERT(debugCountBuffer, "SceneVisibility debug-reject count buffer is invalid");
				pushConstants.DebugCountBufferAddress = debugCountBuffer->GetDeviceAddress();
				pushConstants.DebugCapacity = debug.Capacity;
			}
		}

		compute.BindPipeline(m_BuildMeshTaskArgsPipeline);
		compute.SetPushConstants(AsBytes(pushConstants));
		compute.Dispatch(1, viewCount, 1);
	}

	void SceneVisibility::ClearCounts(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));
		compute.FillBuffer(m_FrameResources[frameIndex].Phases[(size_t)phase].Counts.Buffer, 0, byteSize, 0u);
	}

	void SceneVisibility::DispatchInstanceCulling(
		ComputeCommandList& compute,
		uint32_t frameIndex,
		uint64_t instanceBufferAddress,
		uint32_t instanceCount,
		uint32_t viewCount,
		CullCompactionMode compactionMode,
		const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
		uint32_t drawCommandCapacityPerView,
		bool useMeshletGranularity,
		uint32_t maxChunksPerView,
		uint32_t maxRetestChunksPerView,
		bool debugForceMainViewToRetest,
		const InstanceCullHZBParams& hzbParams) const
	{
		if (instanceCount == 0 || viewCount == 0)
		{
			return;
		}

		GPUBuffer* cullViewBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].CullViews.Buffer);
		GPUBuffer* argsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].IndirectDrawArgs.Buffer);
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].Counts.Buffer);
		CORE_ASSERT(cullViewBuffer && argsBuffer && countBuffer, "SceneVisibility buffers are invalid");

		InstanceCullPushConstants pushConstants;
		pushConstants.InstanceBufferAddress = instanceBufferAddress;
		pushConstants.CullViewBufferAddress = cullViewBuffer->GetDeviceAddress();
		pushConstants.OutputDrawCommandBufferAddress = argsBuffer->GetDeviceAddress();
		pushConstants.OutputCountBufferAddress = countBuffer->GetDeviceAddress();
		pushConstants.InstanceCount = instanceCount;
		pushConstants.ViewCount = viewCount;
		pushConstants.DrawCommandCapacityPerView = drawCommandCapacityPerView;
		pushConstants.UseMeshletGranularity = useMeshletGranularity ? 1u : 0u;
		pushConstants.CompactMode = compactionMode == CullCompactionMode::Compact ? 1u : 0u;
		if (useMeshletGranularity)
		{
			GPUBuffer* workItemBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].MeshletWorkItems.Buffer);
			GPUBuffer* dispatchArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].IndirectDispatchArgs.Buffer);
			GPUBuffer* retestWorkItemBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest].MeshletWorkItems.Buffer);
			GPUBuffer* retestDispatchArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest].IndirectDispatchArgs.Buffer);
			CORE_ASSERT(workItemBuffer && dispatchArgsBuffer && retestWorkItemBuffer && retestDispatchArgsBuffer,
				"SceneVisibility meshlet work-item buffers are invalid");
			pushConstants.InitialWorkItemBufferAddress = workItemBuffer->GetDeviceAddress();
			pushConstants.InitialDispatchArgsBufferAddress = dispatchArgsBuffer->GetDeviceAddress();
			pushConstants.RetestWorkItemBufferAddress = retestWorkItemBuffer->GetDeviceAddress();
			pushConstants.RetestDispatchArgsBufferAddress = retestDispatchArgsBuffer->GetDeviceAddress();
			pushConstants.MaxInitialChunksPerView = maxChunksPerView;
			pushConstants.MaxRetestChunksPerView = maxRetestChunksPerView;
			pushConstants.DebugForceMainViewToRetest = debugForceMainViewToRetest ? 1u : 0u;

			pushConstants.UseHZBOcclusion = hzbParams.Enabled ? 1u : 0u;
			if (hzbParams.Enabled)
			{
				GPUBuffer* instanceRetestBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].InstanceRetest.Instances.Buffer);
				GPUBuffer* instanceRetestDispatchArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].InstanceRetest.IndirectDispatchArgsBuffer);
				CORE_ASSERT(instanceRetestBuffer && instanceRetestDispatchArgsBuffer, "SceneVisibility instance-retest buffers are invalid");
				pushConstants.HZBTestViewBufferAddress = hzbParams.TestViewBufferAddress;
				pushConstants.InstanceRetestListBufferAddress = instanceRetestBuffer->GetDeviceAddress();
				pushConstants.InstanceRetestDispatchArgsBufferAddress = instanceRetestDispatchArgsBuffer->GetDeviceAddress();
				pushConstants.UseMinmaxSampler = hzbParams.UseMinmaxSampler ? 1u : 0u;
				pushConstants.HZBMip0Width = hzbParams.Mip0Size.x;
				pushConstants.HZBMip0Height = hzbParams.Mip0Size.y;
				pushConstants.HZBMipCount = hzbParams.MipCount;
			}
		}
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			pushConstants.BucketFirstDrawCommand[bucket] = bucketRanges[bucket].FirstInstance;
			pushConstants.BucketCount[bucket] = bucketRanges[bucket].Count;
		}

		compute.BindPipeline(m_InstanceCullPipeline);
		compute.BindDescriptorSets(m_HZBBindGroup, HZBBindingSetIndex);
		compute.SetPushConstants(AsBytes(pushConstants));

		const VkPhysicalDeviceLimits limits = Renderer::GetDeviceLimits();
		const uint32_t instanceGroupCount = 1u + (instanceCount - 1u) / InstanceCullGroupSizeX;
		const uint32_t groupsZ = 1u + (instanceGroupCount - 1u) / limits.maxComputeWorkGroupCount[0];
		const uint32_t groupsX = 1u + (instanceGroupCount - 1u) / groupsZ;
		CORE_ASSERT(viewCount <= limits.maxComputeWorkGroupCount[1] && groupsZ <= limits.maxComputeWorkGroupCount[2],
			"Instance cull dispatch exceeds device limits");
		compute.Dispatch(groupsX, viewCount, groupsZ);
	}

	void SceneVisibility::DispatchMeshletCulling(
		ComputeCommandList& compute,
		CullPhase phase,
		uint32_t frameIndex,
		uint64_t instanceBufferAddress,
		uint64_t clusterIndexRangeBufferAddress,
		uint64_t meshletBoundsBufferAddress,
		uint32_t viewCount,
		uint32_t drawCommandCapacityPerView,
		uint32_t maxChunksPerView,
		const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges,
		bool useSubgroupCompaction,
		bool useConeCulling,
		const MeshletCullHZBParams& hzbParams) const
	{
		if (viewCount == 0 || drawCommandCapacityPerView == 0)
		{
			return;
		}

		const size_t phaseIndex = (size_t)phase;
		GPUBuffer* workItemBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].MeshletWorkItems.Buffer);
		GPUBuffer* argsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDrawArgs.Buffer);
		// Both phases share Initial's VisibleMeshlets buffer (see CullPhase's comment).
		GPUBuffer* visibleMeshletBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].VisibleMeshlets.Buffer);
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].Counts.Buffer);
		GPUBuffer* dispatchArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDispatchArgs.Buffer);
		GPUBuffer* cullViewBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].CullViews.Buffer);
		CORE_ASSERT(workItemBuffer && argsBuffer && visibleMeshletBuffer && countBuffer && dispatchArgsBuffer && cullViewBuffer,
			"SceneVisibility MeshletCull buffers are invalid");

		MeshletCullPushConstants pushConstants;
		pushConstants.InputDispatchArgsBufferAddress = dispatchArgsBuffer->GetDeviceAddress();
		pushConstants.InstanceBufferAddress = instanceBufferAddress;
		pushConstants.WorkItemBufferAddress = workItemBuffer->GetDeviceAddress();
		pushConstants.ClusterIndexRangeBufferAddress = clusterIndexRangeBufferAddress;
		pushConstants.MeshletBoundsBufferAddress = meshletBoundsBufferAddress;
		pushConstants.OutputDrawCommandBufferAddress = argsBuffer->GetDeviceAddress();
		pushConstants.VisibleMeshletBufferAddress = visibleMeshletBuffer->GetDeviceAddress();
		pushConstants.OutputCountBufferAddress = countBuffer->GetDeviceAddress();
		pushConstants.CullViewBufferAddress = cullViewBuffer->GetDeviceAddress();
		pushConstants.ViewCount = viewCount;
		pushConstants.DrawCommandCapacityPerView = drawCommandCapacityPerView;
		pushConstants.UseSubgroupCompaction = useSubgroupCompaction ? 1u : 0u;
		pushConstants.UseConeCulling = useConeCulling ? 1u : 0u;
		pushConstants.MaxRetestChunksPerView = phase == CullPhase::OcclusionRetest ? maxChunksPerView : hzbParams.MaxRetestChunksPerView;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			pushConstants.BucketFirstDrawCommand[bucket] = bucketRanges[bucket].FirstInstance;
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
		if (hzbParams.QueueOccludedMeshletsForRetest)
		{
			GPUBuffer* retestWorkItemBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest].MeshletWorkItems.Buffer);
			GPUBuffer* retestDispatchArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest].IndirectDispatchArgs.Buffer);
			CORE_ASSERT(retestWorkItemBuffer && retestDispatchArgsBuffer, "SceneVisibility retest work-item buffers are invalid");
			pushConstants.RetestWorkItemBufferAddress = retestWorkItemBuffer->GetDeviceAddress();
			pushConstants.RetestDispatchArgsBufferAddress = retestDispatchArgsBuffer->GetDeviceAddress();
			flags |= MeshletCullFlagQueueOccludedForRetest;
		}
		if (hzbParams.DebugCaptureRejects)
		{
			GPUBuffer* debugArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].DebugHZBRejects.IndirectDrawArgsBuffer);
			GPUBuffer* debugVisibleMeshletBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].DebugHZBRejects.VisibleMeshletBuffer);
			GPUBuffer* debugCountBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].DebugHZBRejects.CountBuffer);
			CORE_ASSERT(debugArgsBuffer && debugVisibleMeshletBuffer && debugCountBuffer, "SceneVisibility debug-reject buffers are invalid");
			pushConstants.DebugDrawCommandBufferAddress = debugArgsBuffer->GetDeviceAddress();
			pushConstants.DebugVisibleMeshletBufferAddress = debugVisibleMeshletBuffer->GetDeviceAddress();
			pushConstants.DebugOutputCountBufferAddress = debugCountBuffer->GetDeviceAddress();
			pushConstants.DebugCapacity = std::min(m_FrameResources[frameIndex].DebugHZBRejects.Capacity, drawCommandCapacityPerView);
			flags |= MeshletCullFlagDebugCaptureHZBRejects;
		}
		if (phase == CullPhase::OcclusionRetest)
		{
			// Every meshlet this dispatch accepts also lands in Initial's own
			// output, which is what makes it the frame's accumulated result --
			// see CullPhase's comment. Both phases share the main-view bucket
			// layout, so bucketBase/slot arithmetic is reused in MeshletCull.comp.
			GPUBuffer* accumulatedArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].IndirectDrawArgs.Buffer);
			GPUBuffer* accumulatedVisibleMeshletBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].VisibleMeshlets.Buffer);
			GPUBuffer* accumulatedCountBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::Initial].Counts.Buffer);
			CORE_ASSERT(accumulatedArgsBuffer && accumulatedVisibleMeshletBuffer && accumulatedCountBuffer,
				"SceneVisibility accumulated (Initial) buffers are invalid");
			pushConstants.AccumulatedDrawCommandBufferAddress = accumulatedArgsBuffer->GetDeviceAddress();
			pushConstants.AccumulatedVisibleMeshletBufferAddress = accumulatedVisibleMeshletBuffer->GetDeviceAddress();
			pushConstants.AccumulatedCountBufferAddress = accumulatedCountBuffer->GetDeviceAddress();
			flags |= MeshletCullFlagAccumulateAccepted;
		}
		pushConstants.Flags = flags;

		compute.BindPipeline(m_MeshletCullPipeline);
		compute.BindDescriptorSets(m_HZBBindGroup, HZBBindingSetIndex);

		// Initial culling covers every view; HZB retest only covers the main view.
		const uint32_t dispatchViewCount = phase == CullPhase::OcclusionRetest ? 1u : viewCount;
		for (uint32_t view = 0; view < dispatchViewCount; ++view)
		{
			pushConstants.ViewIndex = view;
			pushConstants.WorkItemChunkBase = view * maxChunksPerView;
			compute.SetPushConstants(AsBytes(pushConstants));
			compute.DispatchIndirect(m_FrameResources[frameIndex].Phases[phaseIndex].IndirectDispatchArgs.Buffer, GetIndirectDispatchArgsByteOffset(view));
		}
	}

	void SceneVisibility::CopyCountsToReadback(ComputeCommandList& compute, CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		if (viewCount == 0)
		{
			return;
		}

		const size_t phaseIndex = (size_t)phase;
		const uint32_t byteSize = viewCount * RasterBucketCount * CountRegionCount * static_cast<uint32_t>(sizeof(uint32_t));
		compute.CopyBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].Counts.Buffer, m_FrameResources[frameIndex].Phases[phaseIndex].ReadbackBuffer, byteSize);
		m_FrameResources[frameIndex].Phases[phaseIndex].ReadbackViewCount = viewCount;
	}

	std::span<const uint32_t> SceneVisibility::ReadVisibleCounts(CullPhase phase, uint32_t frameIndex, uint32_t viewCount) const
	{
		const size_t phaseIndex = (size_t)phase;
		if (viewCount == 0 || viewCount != m_FrameResources[frameIndex].Phases[phaseIndex].ReadbackViewCount || !m_FrameResources[frameIndex].Phases[phaseIndex].ReadbackBuffer.IsValid())
		{
			return {};
		}

		GPUBuffer* readbackBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[phaseIndex].ReadbackBuffer);
		CORE_ASSERT(readbackBuffer, "Invalid InstanceCull readback buffer");

		const uint32_t slotCount = viewCount * RasterBucketCount * CountRegionCount;
		m_VisibleCountsScratch.resize(slotCount);

		ResourceAllocator allocator("InstanceCullCountReadback");
		uint8_t* source = allocator.MapMemory<uint8_t>(readbackBuffer->Allocation);
		// Invalidate non-coherent readback memory before reading completed GPU writes.
		allocator.InvalidateMemory(readbackBuffer->Allocation, 0, slotCount * sizeof(uint32_t));
		std::memcpy(m_VisibleCountsScratch.data(), source, slotCount * sizeof(uint32_t));
		allocator.UnmapMemory(readbackBuffer->Allocation);

		return m_VisibleCountsScratch;
	}

	void SceneVisibility::EnsureDebugHZBRejectCapacity(uint32_t frameIndex, uint32_t capacity)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the debug HZB-reject buffer set");

		if (capacity == 0 || capacity <= m_FrameResources[frameIndex].DebugHZBRejects.Capacity)
		{
			return;
		}

		Handle<GPUBuffer>& argsBuffer = m_FrameResources[frameIndex].DebugHZBRejects.IndirectDrawArgsBuffer;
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

		Handle<GPUBuffer>& visibleMeshletBuffer = m_FrameResources[frameIndex].DebugHZBRejects.VisibleMeshletBuffer;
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

		Handle<GPUBuffer>& countBuffer = m_FrameResources[frameIndex].DebugHZBRejects.CountBuffer;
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

		m_FrameResources[frameIndex].DebugHZBRejects.Capacity = capacity;
	}

	void SceneVisibility::ClearDebugHZBRejectCount(ComputeCommandList& compute, uint32_t frameIndex) const
	{
		const Handle<GPUBuffer> countBuffer = m_FrameResources[frameIndex].DebugHZBRejects.CountBuffer;
		if (!countBuffer.IsValid())
		{
			return;
		}
		compute.FillBuffer(countBuffer, 0, sizeof(uint32_t), 0u);
	}

	void SceneVisibility::EnsureInstanceRetestCapacity(uint32_t frameIndex, uint32_t instanceCount)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the instance-retest buffer set");

		if (!m_FrameResources[frameIndex].InstanceRetest.IndirectDispatchArgsBuffer.IsValid())
		{
			GPUBufferSpecification argsSpec;
			argsSpec.DebugName = "InstanceOcclusionRetestDispatchArgs";
			argsSpec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
			argsSpec.Size = static_cast<uint32_t>(sizeof(DispatchIndirectCommand));
			argsSpec.Usage = GPUBufferUsage::IndirectBufferUsage;
			m_FrameResources[frameIndex].InstanceRetest.IndirectDispatchArgsBuffer = ResourceManager::CreateBuffer(argsSpec);
		}

		if (instanceCount == 0 || instanceCount <= m_FrameResources[frameIndex].InstanceRetest.Instances.Capacity)
		{
			return;
		}

		Handle<GPUBuffer>& buffer = m_FrameResources[frameIndex].InstanceRetest.Instances.Buffer;
		if (buffer.IsValid())
		{
			ResourceManager::DestroyBuffer(buffer);
		}

		GPUBufferSpecification spec;
		spec.DebugName = "InstanceOcclusionRetestList";
		spec.MemoryUsage = VMA_MEMORY_USAGE_GPU_ONLY;
		spec.Size = instanceCount * static_cast<uint32_t>(sizeof(uint32_t));
		spec.Usage = GPUBufferUsage::StorageBufferUsage;
		buffer = ResourceManager::CreateBuffer(spec);
		m_FrameResources[frameIndex].InstanceRetest.Instances.Capacity = instanceCount;
	}

	void SceneVisibility::ClearInstanceRetestIndirectDispatchArgs(ComputeCommandList& compute, uint32_t frameIndex) const
	{
		const Handle<GPUBuffer> buffer = m_FrameResources[frameIndex].InstanceRetest.IndirectDispatchArgsBuffer;
		if (!buffer.IsValid())
		{
			return;
		}
		compute.FillBuffer(buffer, offsetof(DispatchIndirectCommand, X), sizeof(uint32_t), 0u);
		compute.FillBuffer(buffer, offsetof(DispatchIndirectCommand, Y), sizeof(uint32_t), 1u);
		compute.FillBuffer(buffer, offsetof(DispatchIndirectCommand, Z), sizeof(uint32_t), 1u);
		compute.FillBuffer(buffer, offsetof(DispatchIndirectCommand, WorkGroupCount), sizeof(uint32_t), 0u);
	}

	void SceneVisibility::DispatchInstanceOcclusionRetest(
		ComputeCommandList& compute,
		uint32_t frameIndex,
		uint64_t instanceBufferAddress,
		uint32_t viewCount,
		uint32_t maxRetestChunksPerView,
		const InstanceCullHZBParams& hzbParams) const
	{
		GPUBuffer* retestInstanceBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].InstanceRetest.Instances.Buffer);
		GPUBuffer* retestDispatchArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].InstanceRetest.IndirectDispatchArgsBuffer);
		GPUBuffer* meshletWorkItemBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest].MeshletWorkItems.Buffer);
		GPUBuffer* meshletDispatchArgsBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest].IndirectDispatchArgs.Buffer);
		GPUBuffer* countBuffer = ResourceManager::GetBuffer(m_FrameResources[frameIndex].Phases[(size_t)CullPhase::OcclusionRetest].Counts.Buffer);
		CORE_ASSERT(retestInstanceBuffer && retestDispatchArgsBuffer && meshletWorkItemBuffer && meshletDispatchArgsBuffer && countBuffer,
			"SceneVisibility instance-retest buffers are invalid");

		InstanceOcclusionRetestPushConstants pushConstants;
		pushConstants.InputDispatchArgsBufferAddress = retestDispatchArgsBuffer->GetDeviceAddress();
		pushConstants.InstanceBufferAddress = instanceBufferAddress;
		pushConstants.RetestInstanceBufferAddress = retestInstanceBuffer->GetDeviceAddress();
		pushConstants.HZBTestViewBufferAddress = hzbParams.TestViewBufferAddress;
		pushConstants.RetestWorkItemBufferAddress = meshletWorkItemBuffer->GetDeviceAddress();
		pushConstants.RetestDispatchArgsBufferAddress = meshletDispatchArgsBuffer->GetDeviceAddress();
		pushConstants.OutputCountBufferAddress = countBuffer->GetDeviceAddress();
		pushConstants.HZBMip0Width = hzbParams.Mip0Size.x;
		pushConstants.HZBMip0Height = hzbParams.Mip0Size.y;
		pushConstants.HZBMipCount = hzbParams.MipCount;
		pushConstants.UseMinmaxSampler = hzbParams.UseMinmaxSampler ? 1u : 0u;
		pushConstants.ViewCount = viewCount;
		pushConstants.MaxRetestChunksPerView = maxRetestChunksPerView;

		compute.BindPipeline(m_InstanceOcclusionRetestPipeline);
		compute.BindDescriptorSets(m_HZBBindGroup, HZBBindingSetIndex);
		compute.SetPushConstants(AsBytes(pushConstants));
		compute.DispatchIndirect(m_FrameResources[frameIndex].InstanceRetest.IndirectDispatchArgsBuffer, 0);
	}
}
