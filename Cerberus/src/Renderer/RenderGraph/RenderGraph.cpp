#include "pch.h"
#include "RenderGraph.h"

#include "Core/Profiler.h"
#include "ImGui/ImGuiUI.h"
#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Renderer/RHI/Command/CommandBuffer.h"
#include "Renderer/RHI/Command/ComputeCommandList.h"
#include "Renderer/RHI/Command/GraphicsCommandList.h"
#include "Renderer/RHI/Command/RayTracingCommandList.h"
#include "Renderer/RHI/Image.h"
#include "Renderer/RHI/ResourceManager.h"
#include "Renderer/RHI/Texture.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace cerberus
{
	namespace
	{
		// What one access resolves to on the GPU: the barrier's destination side
		// for this access, plus what it leaves visible for whichever access
		// (this frame) comes next.
		struct ResolvedAccess
		{
			VkAccessFlags DstAccess = 0;
			VkPipelineStageFlags DstStage = 0;
			VkImageLayout NewLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			RGAccessState Produced{};
		};

		ResolvedAccess ResolveAccess(const RGResourceAccess& access, bool isDepthFormat)
		{
			ResolvedAccess resolved;
			switch (access.Kind)
			{
			case RGAccessKind::ReadTexture:
				resolved.DstAccess = VK_ACCESS_SHADER_READ_BIT;
				resolved.DstStage = access.Stages;
				resolved.NewLayout = isDepthFormat
					? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
					: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				resolved.Produced = { VK_ACCESS_SHADER_READ_BIT, access.Stages };
				break;

			case RGAccessKind::WriteColorAttachment:
				resolved.DstAccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				resolved.DstStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				resolved.NewLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
				resolved.Produced = { VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT };
				break;

			case RGAccessKind::WriteDepthAttachment:
				resolved.DstAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
				resolved.DstStage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
				resolved.NewLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
				// A depth write/test retires at LATE_FRAGMENT_TESTS regardless of
				// the EARLY_FRAGMENT_TESTS stage a barrier into it waits at.
				resolved.Produced = { VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT };
				break;

			case RGAccessKind::ReadWriteStorageImage:
				resolved.DstAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
				resolved.DstStage = access.Stages;
				resolved.NewLayout = VK_IMAGE_LAYOUT_GENERAL;
				resolved.Produced = { VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, access.Stages };
				break;
			}
			return resolved;
		}

		// The only place a cerberus::ShaderStage becomes a Vulkan pipeline
		// stage -- see Renderer/RHI/ShaderStage.h.
		VkPipelineStageFlags ToVkPipelineStage(ShaderStage stage)
		{
			switch (stage)
			{
			case ShaderStage::Vertex:     return VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
			case ShaderStage::Fragment:   return VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			case ShaderStage::Compute:    return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
			case ShaderStage::RayTracing: return VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
			}
			CORE_ASSERT(false, "Unknown ShaderStage");
			return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
		}

		bool IsBufferAccessKind(RGAccessKind kind)
		{
			switch (kind)
			{
			case RGAccessKind::ReadBuffer:
			case RGAccessKind::WriteBuffer:
			case RGAccessKind::ReadWriteBuffer:
			case RGAccessKind::ReadIndirectArgs:
			case RGAccessKind::WriteTransfer:
			case RGAccessKind::ReadTransfer:
				return true;
			default:
				return false;
			}
		}

		// Mirrors how texture accesses classify a write for RAW/WAW/WAR
		// dependency tracking (RGAccessKind::ReadTexture is the only non-write
		// texture kind) -- ReadBuffer/ReadIndirectArgs are the only non-write
		// buffer kinds.
		bool IsBufferWriteAccess(RGAccessKind kind)
		{
			return kind == RGAccessKind::WriteBuffer
				|| kind == RGAccessKind::ReadWriteBuffer
				|| kind == RGAccessKind::WriteTransfer;
		}

		// What one buffer access resolves to -- no image layout, unlike
		// ResolvedAccess above.
		struct ResolvedBufferAccess
		{
			VkAccessFlags DstAccess = 0;
			VkPipelineStageFlags DstStage = 0;
			RGAccessState Produced{};
		};

		ResolvedBufferAccess ResolveBufferAccess(const RGResourceAccess& access)
		{
			ResolvedBufferAccess resolved;
			switch (access.Kind)
			{
			case RGAccessKind::ReadBuffer:
				resolved.DstAccess = VK_ACCESS_SHADER_READ_BIT;
				resolved.DstStage = access.Stages;
				break;

			case RGAccessKind::WriteBuffer:
				resolved.DstAccess = VK_ACCESS_SHADER_WRITE_BIT;
				resolved.DstStage = access.Stages;
				break;

			case RGAccessKind::ReadWriteBuffer:
				resolved.DstAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
				resolved.DstStage = access.Stages;
				break;

			case RGAccessKind::ReadIndirectArgs:
				resolved.DstAccess = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
				resolved.DstStage = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
				break;

			case RGAccessKind::WriteTransfer:
				resolved.DstAccess = VK_ACCESS_TRANSFER_WRITE_BIT;
				resolved.DstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
				break;

			case RGAccessKind::ReadTransfer:
				resolved.DstAccess = VK_ACCESS_TRANSFER_READ_BIT;
				resolved.DstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
				break;

			default:
				CORE_ASSERT(false, "ResolveBufferAccess received a non-buffer access kind");
				break;
			}
			resolved.Produced = { resolved.DstAccess, resolved.DstStage };
			return resolved;
		}

		void InsertBufferBarrier(
			const RenderGraph::BufferResource& resource,
			const RGResourceAccess& access,
			const CommandListBase& commandList)
		{
			const ResolvedBufferAccess resolved = ResolveBufferAccess(access);
			commandList.InsertBufferBarrier(
				resource.Buffer,
				access.Before.Access,
				resolved.DstAccess,
				access.Before.Stage,
				resolved.DstStage);
		}

		Image* ResolveBackingImage(const RenderGraph::Resource& resource)
		{
			if (resource.IsImage)
			{
				return ResourceManager::GetImage(resource.ImageHandle);
			}

			RenderTargetTexture* target = ResourceManager::GetRenderTarget(resource.RenderTarget);
			CORE_ASSERT(target, "RenderGraph resource references an invalid render target");
			return ResourceManager::GetImage(target->GetImage());
		}

		// mipCount is the backing image's actual mip count, since an imported
		// Image can have more than one mip.
		VkImageSubresourceRange SubresourceRangeFor(bool isDepthFormat, uint32_t mipCount)
		{
			VkImageSubresourceRange range{};
			range.aspectMask = isDepthFormat ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
			range.baseMipLevel = 0;
			range.levelCount = mipCount;
			range.baseArrayLayer = 0;
			range.layerCount = 1;
			return range;
		}

		void InsertBarrier(
			const RenderGraph::Resource& resource,
			const RGResourceAccess& access,
			const CommandListBase& commandList)
		{
			const ResolvedAccess resolved = ResolveAccess(access, resource.IsDepthFormat);
			Image* image = ResolveBackingImage(resource);
			CORE_ASSERT(image, "RenderGraph resource has no backing image");

			image->InsertImageMemoryBarrier(
				commandList,
				access.Before.Access,
				resolved.DstAccess,
				resolved.NewLayout,
				access.Before.Stage,
				resolved.DstStage,
				SubresourceRangeFor(resource.IsDepthFormat, image->GetSpecification().Mips));
		}

		const char* AccessKindName(RGAccessKind kind)
		{
			switch (kind)
			{
			case RGAccessKind::ReadTexture:            return "Read";
			case RGAccessKind::WriteColorAttachment:   return "WriteColor";
			case RGAccessKind::WriteDepthAttachment:   return "WriteDepth";
			case RGAccessKind::ReadWriteStorageImage:  return "ReadWriteStorage";
			case RGAccessKind::ReadBuffer:             return "ReadBuffer";
			case RGAccessKind::WriteBuffer:            return "WriteBuffer";
			case RGAccessKind::ReadWriteBuffer:        return "ReadWriteBuffer";
			case RGAccessKind::ReadIndirectArgs:       return "ReadIndirectArgs";
			case RGAccessKind::WriteTransfer:          return "WriteTransfer";
			case RGAccessKind::ReadTransfer:           return "ReadTransfer";
			}
			return "Unknown";
		}

		// Renders a Vk*Flags bitmask as the names of the bits RenderGraph.cpp
		// actually produces (see ResolveAccess/ImportRenderTarget/ImportImage),
		// falling back to raw hex for anything else so an unrecognized bit is
		// still visible rather than silently dropped.
		template<typename FlagsType>
		std::string DescribeFlags(FlagsType flags, std::span<const std::pair<FlagsType, const char*>> known)
		{
			if (flags == 0)
			{
				return "None";
			}

			std::string result;
			for (const auto& [bit, name] : known)
			{
				if (flags & bit)
				{
					if (!result.empty())
					{
						result += "|";
					}
					result += name;
					flags &= ~bit;
				}
			}
			if (flags != 0)
			{
				char buffer[24];
				snprintf(buffer, sizeof(buffer), "0x%x", static_cast<unsigned int>(flags));
				if (!result.empty())
				{
					result += "|";
				}
				result += buffer;
			}
			return result;
		}

		std::string DescribeAccessFlags(VkAccessFlags flags)
		{
			static constexpr std::pair<VkAccessFlags, const char*> known[] = {
				{ VK_ACCESS_SHADER_READ_BIT, "ShaderRead" },
				{ VK_ACCESS_SHADER_WRITE_BIT, "ShaderWrite" },
				{ VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, "ColorAttachmentWrite" },
				{ VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, "DepthStencilAttachmentWrite" },
				{ VK_ACCESS_INDIRECT_COMMAND_READ_BIT, "IndirectCommandRead" },
				{ VK_ACCESS_TRANSFER_WRITE_BIT, "TransferWrite" },
			};
			return DescribeFlags<VkAccessFlags>(flags, known);
		}

		std::string DescribeStageFlags(VkPipelineStageFlags flags)
		{
			static constexpr std::pair<VkPipelineStageFlags, const char*> known[] = {
				{ VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, "TopOfPipe" },
				{ VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, "FragmentShader" },
				{ VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, "ColorAttachmentOutput" },
				{ VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, "EarlyFragmentTests" },
				{ VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, "LateFragmentTests" },
				{ VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, "RayTracingShader" },
				{ VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, "ComputeShader" },
				{ VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, "DrawIndirect" },
				{ VK_PIPELINE_STAGE_TRANSFER_BIT, "Transfer" },
			};
			return DescribeFlags<VkPipelineStageFlags>(flags, known);
		}
	}

	void RenderGraphBuilder::ReadTexture(RGTextureHandle handle, ShaderStage stage)
	{
		RGResourceAccess access;
		access.Resource = handle;
		access.Kind = RGAccessKind::ReadTexture;
		access.Stages = ToVkPipelineStage(stage);
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::WriteColorAttachment(RGTextureHandle handle, LOAD_OP loadOp, STORE_OP storeOp)
	{
		RGResourceAccess access;
		access.Resource = handle;
		access.Kind = RGAccessKind::WriteColorAttachment;
		access.Stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		access.LoadOp = loadOp;
		access.StoreOp = storeOp;
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::WriteDepthAttachment(RGTextureHandle handle, LOAD_OP loadOp, STORE_OP storeOp)
	{
		RGResourceAccess access;
		access.Resource = handle;
		access.Kind = RGAccessKind::WriteDepthAttachment;
		access.Stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		access.LoadOp = loadOp;
		access.StoreOp = storeOp;
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::ReadWriteStorageImage(RGTextureHandle handle, ShaderStage stage)
	{
		RGResourceAccess access;
		access.Resource = handle;
		access.Kind = RGAccessKind::ReadWriteStorageImage;
		access.Stages = ToVkPipelineStage(stage);
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::ReadBuffer(RGBufferHandle handle, ShaderStage stage)
	{
		RGResourceAccess access;
		access.BufferResource = handle;
		access.Kind = RGAccessKind::ReadBuffer;
		access.Stages = ToVkPipelineStage(stage);
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::WriteBuffer(RGBufferHandle handle, ShaderStage stage)
	{
		RGResourceAccess access;
		access.BufferResource = handle;
		access.Kind = RGAccessKind::WriteBuffer;
		access.Stages = ToVkPipelineStage(stage);
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::ReadWriteBuffer(RGBufferHandle handle, ShaderStage stage)
	{
		RGResourceAccess access;
		access.BufferResource = handle;
		access.Kind = RGAccessKind::ReadWriteBuffer;
		access.Stages = ToVkPipelineStage(stage);
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::ReadIndirectArgs(RGBufferHandle handle)
	{
		RGResourceAccess access;
		access.BufferResource = handle;
		access.Kind = RGAccessKind::ReadIndirectArgs;
		access.Stages = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::WriteTransfer(RGBufferHandle handle)
	{
		RGResourceAccess access;
		access.BufferResource = handle;
		access.Kind = RGAccessKind::WriteTransfer;
		access.Stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	void RenderGraphBuilder::ReadTransfer(RGBufferHandle handle)
	{
		RGResourceAccess access;
		access.BufferResource = handle;
		access.Kind = RGAccessKind::ReadTransfer;
		access.Stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
		m_Graph.RecordAccess(m_PassIndex, access);
	}

	RGTextureHandle RenderGraph::ImportRenderTarget(Handle<RenderTargetTexture> target, const char* name)
	{
		RenderTargetTexture* renderTarget = ResourceManager::GetRenderTarget(target);
		CORE_ASSERT(renderTarget, "RenderGraph::ImportRenderTarget received an invalid render target");

		Resource resource;
		resource.IsImage = false;
		resource.RenderTarget = target;
		resource.Name = name;
		resource.IsDepthFormat = renderTarget->IsDepthTarget();
		resource.IsShaderResource = renderTarget->IsShaderResource();
		// Matches the dual-purpose conservative barrier GraphicsCommandList::
		// BeginRendering used to hard-code for every call: the resource may
		// currently hold a previous frame's shader-read state, or -- before any
		// graph resource-history exists this frame -- another pass's attachment
		// write it is reused from via LOAD_OP::LOAD. Every access after the
		// first gets a barrier resolved from real per-frame history instead.
		resource.InitialState = resource.IsDepthFormat
			? RGAccessState{ VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
				VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT }
			: RGAccessState{ VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT };

		RGTextureHandle handle{ static_cast<uint32_t>(m_Resources.size()) };
		m_Resources.push_back(std::move(resource));
		return handle;
	}

	RGTextureHandle RenderGraph::ImportImage(Handle<Image> image, const char* name, RGAccessState initialAccess)
	{
		CORE_ASSERT(ResourceManager::GetImage(image), "RenderGraph::ImportImage received an invalid image");

		Resource resource;
		resource.IsImage = true;
		resource.ImageHandle = image;
		resource.Name = name;
		resource.InitialState = initialAccess;

		RGTextureHandle handle{ static_cast<uint32_t>(m_Resources.size()) };
		m_Resources.push_back(std::move(resource));
		return handle;
	}

	RGBufferHandle RenderGraph::ImportBuffer(Handle<GPUBuffer> buffer, const char* name, RGAccessState initialAccess)
	{
		CORE_ASSERT(ResourceManager::GetBuffer(buffer), "RenderGraph::ImportBuffer received an invalid buffer");

		BufferResource resource;
		resource.Buffer = buffer;
		resource.Name = name;
		resource.InitialState = initialAccess;

		RGBufferHandle handle{ static_cast<uint32_t>(m_BufferResources.size()) };
		m_BufferResources.push_back(std::move(resource));
		return handle;
	}

	void RenderGraph::RecordAccess(uint32_t passIndex, RGResourceAccess access)
	{
		if (IsBufferAccessKind(access.Kind))
		{
			CORE_ASSERT(access.BufferResource.IsValid() && access.BufferResource.Index < m_BufferResources.size(),
				"RenderGraph pass declared a buffer access on an invalid/foreign resource handle");
		}
		else
		{
			CORE_ASSERT(access.Resource.IsValid() && access.Resource.Index < m_Resources.size(),
				"RenderGraph pass declared an access on an invalid/foreign resource handle");
		}
		m_Passes[passIndex].Accesses.push_back(access);
	}

	void RenderGraph::AddGraphicsPass(const char* name, RGSetupFn setup, RGGraphicsExecuteFn execute)
	{
		CORE_ASSERT(!m_Compiled, "RenderGraph passes must be added before Compile()");
		Pass pass;
		pass.Name = name;
		pass.Type = Pass::Type::Graphics;
		pass.GraphicsExecute = std::move(execute);
		const uint32_t passIndex = static_cast<uint32_t>(m_Passes.size());
		m_Passes.push_back(std::move(pass));

		RenderGraphBuilder builder(*this, passIndex);
		setup(builder);
	}

	void RenderGraph::AddComputePass(const char* name, RGSetupFn setup, RGComputeExecuteFn execute)
	{
		CORE_ASSERT(!m_Compiled, "RenderGraph passes must be added before Compile()");
		Pass pass;
		pass.Name = name;
		pass.Type = Pass::Type::Compute;
		pass.ComputeExecute = std::move(execute);
		const uint32_t passIndex = static_cast<uint32_t>(m_Passes.size());
		m_Passes.push_back(std::move(pass));

		RenderGraphBuilder builder(*this, passIndex);
		setup(builder);
	}

	void RenderGraph::AddRayTracingPass(const char* name, RGSetupFn setup, RGRayTracingExecuteFn execute)
	{
		CORE_ASSERT(!m_Compiled, "RenderGraph passes must be added before Compile()");
		Pass pass;
		pass.Name = name;
		pass.Type = Pass::Type::RayTracing;
		pass.RayTracingExecute = std::move(execute);
		const uint32_t passIndex = static_cast<uint32_t>(m_Passes.size());
		m_Passes.push_back(std::move(pass));

		RenderGraphBuilder builder(*this, passIndex);
		setup(builder);
	}

	void RenderGraph::Compile()
	{
		CORE_ASSERT(!m_Compiled, "RenderGraph::Compile called twice without Reset()");

		const uint32_t passCount = static_cast<uint32_t>(m_Passes.size());

		// A pass depends on every earlier pass that wrote a resource it reads or
		// writes (RAW/WAW), and on every earlier reader of a resource it writes
		// (WAR). Cerberus's frame graph is small, so this straightforward scan
		// is fine; there is no need for a resource-indexed interval structure.
		std::vector<std::vector<uint32_t>> resourceWriters(m_Resources.size());
		std::vector<std::vector<uint32_t>> resourceReaders(m_Resources.size());
		std::vector<std::vector<uint32_t>> bufferWriters(m_BufferResources.size());
		std::vector<std::vector<uint32_t>> bufferReaders(m_BufferResources.size());

		for (uint32_t passIndex = 0; passIndex < passCount; ++passIndex)
		{
			Pass& pass = m_Passes[passIndex];
			for (const RGResourceAccess& access : pass.Accesses)
			{
				if (IsBufferAccessKind(access.Kind))
				{
					const uint32_t resourceIndex = access.BufferResource.Index;
					const bool isWrite = IsBufferWriteAccess(access.Kind);

					for (uint32_t writer : bufferWriters[resourceIndex])
					{
						if (writer != passIndex)
						{
							pass.DependsOnPasses.push_back(writer);
						}
					}
					if (isWrite)
					{
						for (uint32_t reader : bufferReaders[resourceIndex])
						{
							if (reader != passIndex)
							{
								pass.DependsOnPasses.push_back(reader);
							}
						}
					}

					if (isWrite)
					{
						bufferWriters[resourceIndex].push_back(passIndex);
					}
					else
					{
						bufferReaders[resourceIndex].push_back(passIndex);
					}
					continue;
				}

				const uint32_t resourceIndex = access.Resource.Index;
				const bool isWrite = access.Kind != RGAccessKind::ReadTexture;

				for (uint32_t writer : resourceWriters[resourceIndex])
				{
					if (writer != passIndex)
					{
						pass.DependsOnPasses.push_back(writer);
					}
				}
				if (isWrite)
				{
					for (uint32_t reader : resourceReaders[resourceIndex])
					{
						if (reader != passIndex)
						{
							pass.DependsOnPasses.push_back(reader);
						}
					}
				}

				if (isWrite)
				{
					resourceWriters[resourceIndex].push_back(passIndex);
				}
				else
				{
					resourceReaders[resourceIndex].push_back(passIndex);
				}
			}
		}

		// A pass is a root -- always kept, never subject to the reachability
		// trim below -- if either:
		//  - it writes anything, which today always means writing an
		//    imported (externally-owned) resource, since increment 1 has no
		//    graph-created transient resource a write could target instead
		//    (a future transient resource would need its own case here); or
		//  - it has NO write access at all. Nothing can ever "depend on" a
		//    pure reader (DependsOnPasses only runs from a pass to its own
		//    prerequisites, never the other way), so the backward walk below
		//    could never reach one -- it would always be wrongly culled
		//    otherwise. Its only reason to exist is an external side effect
		//    the graph doesn't track (e.g. InstanceCullReadback's GPU->CPU
		//    copy, see Culling/InstanceCulling.h, into a host buffer that is
		//    never itself an imported resource); if it truly produced
		//    nothing anyone needed, it would not have been registered.
		// Both cases hold for every pass today, so nothing is actually culled
		// yet -- expected, per the first bullet, until a transient resource
		// exists for a write to legitimately target instead.
		std::vector<bool> kept(passCount, m_PassCullingEnabled ? false : true);
		if (m_PassCullingEnabled)
		{
			std::vector<uint32_t> toVisit;
			for (uint32_t passIndex = 0; passIndex < passCount; ++passIndex)
			{
				kept[passIndex] = true;
				toVisit.push_back(passIndex);
			}

			// Reachability: DependsOnPasses already points from a pass to what
			// it needs, so a forward walk from the roots through that edge set
			// gives exactly the closure of passes required to produce every
			// root's output. Anything not reached is unreachable from anything
			// the graph is actually required to produce this frame, and gets
			// culled.
			while (!toVisit.empty())
			{
				const uint32_t passIndex = toVisit.back();
				toVisit.pop_back();
				for (uint32_t dependency : m_Passes[passIndex].DependsOnPasses)
				{
					if (!kept[dependency])
					{
						kept[dependency] = true;
						toVisit.push_back(dependency);
					}
				}
			}
		}

		for (uint32_t passIndex = 0; passIndex < passCount; ++passIndex)
		{
			m_Passes[passIndex].Culled = !kept[passIndex];
		}

		// Kahn's algorithm over the surviving (non-culled) passes, ties broken
		// by registration order so passes with no cross-dependency (e.g. the
		// shadow cascades, each writing a different target) keep the order the
		// SceneRenderer registered them in. The kept set is dependency-closed
		// by construction, so a kept pass's dependencies are never culled --
		// no extra filtering needed on the edges themselves.
		std::vector<uint32_t> inDegree(passCount, 0);
		std::vector<std::vector<uint32_t>> dependents(passCount);
		for (uint32_t passIndex = 0; passIndex < passCount; ++passIndex)
		{
			if (m_Passes[passIndex].Culled)
			{
				continue;
			}

			std::vector<uint32_t>& deps = m_Passes[passIndex].DependsOnPasses;
			std::sort(deps.begin(), deps.end());
			deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
			inDegree[passIndex] = static_cast<uint32_t>(deps.size());
			for (uint32_t dependency : deps)
			{
				dependents[dependency].push_back(passIndex);
			}
		}

		std::vector<uint32_t> ready;
		for (uint32_t passIndex = 0; passIndex < passCount; ++passIndex)
		{
			if (!m_Passes[passIndex].Culled && inDegree[passIndex] == 0)
			{
				ready.push_back(passIndex);
			}
		}

		m_ExecutionOrder.clear();
		m_ExecutionOrder.reserve(passCount);
		while (!ready.empty())
		{
			std::sort(ready.begin(), ready.end());
			const uint32_t passIndex = ready.front();
			ready.erase(ready.begin());
			m_ExecutionOrder.push_back(passIndex);

			for (uint32_t dependent : dependents[passIndex])
			{
				if (--inDegree[dependent] == 0)
				{
					ready.push_back(dependent);
				}
			}
		}

		const uint32_t keptCount = static_cast<uint32_t>(std::count(kept.begin(), kept.end(), true));
		CORE_ASSERT(m_ExecutionOrder.size() == keptCount,
			"RenderGraph::Compile found a resource-dependency cycle");

		// Mark consecutive graphics passes that share their full attachment
		// set (same color + depth resources) as mergeable, so Execute() folds
		// the whole run into one Dynamic Rendering scope instead of one per
		// pass. A pass with no attachments (or a non-graphics pass) never
		// merges. Equality of attachment signatures is transitive, so a run
		// longer than two passes merges correctly from these pairwise checks
		// alone. Skipped entirely when the debug panel's "Enable scope
		// merging" toggle is off -- every Pass::MergesWithPrevious stays at
		// its default false, so Execute() opens one scope per pass.
		if (m_ScopeMergingEnabled)
		{
			auto attachmentSignature = [this](uint32_t passIndex)
			{
				std::vector<uint32_t> signature;
				for (const RGResourceAccess& access : m_Passes[passIndex].Accesses)
				{
					if (access.Kind == RGAccessKind::WriteColorAttachment || access.Kind == RGAccessKind::WriteDepthAttachment)
					{
						signature.push_back(access.Resource.Index);
					}
				}
				std::sort(signature.begin(), signature.end());
				return signature;
			};

			for (uint32_t orderIndex = 1; orderIndex < m_ExecutionOrder.size(); ++orderIndex)
			{
				const uint32_t passIndex = m_ExecutionOrder[orderIndex];
				const uint32_t previousPassIndex = m_ExecutionOrder[orderIndex - 1];
				if (m_Passes[passIndex].Type != Pass::Type::Graphics || m_Passes[previousPassIndex].Type != Pass::Type::Graphics)
				{
					continue;
				}

				const std::vector<uint32_t> signature = attachmentSignature(passIndex);
				if (!signature.empty() && signature == attachmentSignature(previousPassIndex))
				{
					m_Passes[passIndex].MergesWithPrevious = true;
				}
			}
		}

		// Walk resources in compiled order to resolve each access's exact
		// Before/After synchronization scope from real history, instead of a
		// per-call-site guess.
		struct ResourceCompileState
		{
			RGAccessState Access;
			bool IsShaderReadable = false;
			bool WasAccessed = false;
		};
		std::vector<ResourceCompileState> state(m_Resources.size());
		for (uint32_t resourceIndex = 0; resourceIndex < m_Resources.size(); ++resourceIndex)
		{
			state[resourceIndex].Access = m_Resources[resourceIndex].InitialState;
		}

		std::vector<RGAccessState> bufferState(m_BufferResources.size());
		for (uint32_t bufferIndex = 0; bufferIndex < m_BufferResources.size(); ++bufferIndex)
		{
			bufferState[bufferIndex] = m_BufferResources[bufferIndex].InitialState;
		}

		for (uint32_t passIndex : m_ExecutionOrder)
		{
			for (RGResourceAccess& access : m_Passes[passIndex].Accesses)
			{
				if (IsBufferAccessKind(access.Kind))
				{
					const uint32_t resourceIndex = access.BufferResource.Index;
					const ResolvedBufferAccess resolved = ResolveBufferAccess(access);

					access.Before = bufferState[resourceIndex];
					access.After = resolved.Produced;

					bufferState[resourceIndex] = resolved.Produced;
					continue;
				}

				const uint32_t resourceIndex = access.Resource.Index;
				const ResolvedAccess resolved = ResolveAccess(access, m_Resources[resourceIndex].IsDepthFormat);

				access.Before = state[resourceIndex].Access;
				access.After = resolved.Produced;

				state[resourceIndex].Access = resolved.Produced;
				state[resourceIndex].IsShaderReadable = (access.Kind == RGAccessKind::ReadTexture);
				state[resourceIndex].WasAccessed = true;
			}
		}

		// A shader-resource render target nothing in the graph reads back (the
		// frame's final composite output, sampled later by the editor outside
		// this graph) still needs one closing transition to a shader-read
		// layout, mirroring what EndRendering used to do unconditionally for
		// every shader-resource attachment when its scope closed.
		for (uint32_t resourceIndex = 0; resourceIndex < m_Resources.size(); ++resourceIndex)
		{
			Resource& resource = m_Resources[resourceIndex];
			if (resource.IsImage || !resource.IsShaderResource || !state[resourceIndex].WasAccessed)
			{
				continue;
			}
			if (state[resourceIndex].IsShaderReadable)
			{
				continue;
			}

			resource.NeedsExportTransition = true;
			resource.FinalState = state[resourceIndex].Access;
		}

		m_Compiled = true;
	}

	void RenderGraph::Execute(CommandBuffer& commandBuffer, uint32_t frameIndex, RendererFrameStatistics* statistics)
	{
		CORE_ASSERT(m_Compiled, "RenderGraph::Execute called before Compile()");

		// When off, every Pass::GPUTimeQueryID stays at its default
		// InvalidQueryID -- skipped here, not just hidden by the debug panel,
		// since GPU timestamp queries have real cost even when unused (see
		// Core/Profiler.h).
		const bool profilingEnabled = Profiler::IsEnabled();

		RendererFrameStatistics localStatistics{};
		if (!statistics)
		{
			statistics = &localStatistics;
		}
		for (Pass& pass : m_Passes)
		{
			pass.DrawCallCount = 0;
			pass.MaskedDrawCallCount = 0;
			pass.InstancesSubmitted = 0;
			pass.TrianglesSubmitted = 0;
		}

		GraphicsCommandList graphics(commandBuffer.GetRecordingView(frameIndex), statistics);
		RayTracingCommandList rayTracing(commandBuffer.GetRecordingView(frameIndex), statistics);
		ComputeCommandList compute(commandBuffer.GetRecordingView(frameIndex), statistics);

		// A group is one pass, or a run of consecutive graphics passes sharing
		// one Dynamic Rendering scope (Pass::MergesWithPrevious, set by
		// Compile()). A barrier cannot legally target an image that is
		// currently bound as an active Dynamic Rendering attachment, so every
		// group member's barriers are recorded up front, before the group's
		// (possibly shared) scope opens.
		for (uint32_t orderIndex = 0; orderIndex < m_ExecutionOrder.size(); )
		{
			uint32_t groupEnd = orderIndex + 1;
			while (groupEnd < m_ExecutionOrder.size() && m_Passes[m_ExecutionOrder[groupEnd]].MergesWithPrevious)
			{
				++groupEnd;
			}

			for (uint32_t member = orderIndex; member < groupEnd; ++member)
			{
				for (const RGResourceAccess& access : m_Passes[m_ExecutionOrder[member]].Accesses)
				{
					if (IsBufferAccessKind(access.Kind))
					{
						InsertBufferBarrier(m_BufferResources[access.BufferResource.Index], access, graphics);
					}
					else
					{
						InsertBarrier(m_Resources[access.Resource.Index], access, graphics);
					}
				}
			}

			if (m_Passes[m_ExecutionOrder[orderIndex]].Type == Pass::Type::Graphics)
			{
				// Build one RenderingInfo for the whole group: a resource
				// shared by several members (Sky and Forward both target
				// SceneColor/SceneDepth) appears once, taking its LoadOp from
				// the first member that declared it and its StoreOp from the
				// last -- exactly what "several logical passes, one scope"
				// means for a Dynamic Rendering attachment.
				RenderingInfo renderingInfo;
				for (uint32_t member = orderIndex; member < groupEnd; ++member)
				{
					for (const RGResourceAccess& access : m_Passes[m_ExecutionOrder[member]].Accesses)
					{
						// Only the two attachment-write kinds index into
						// m_Resources here; a buffer access in this group
						// (e.g. a pass reading another's output as indirect
						// args) never sets access.Resource and must be
						// skipped, not just left unhandled by the ifs below --
						// access.Resource.Index would otherwise be
						// RGTextureHandle::InvalidIndex.
						if (access.Kind == RGAccessKind::WriteColorAttachment)
						{
							const Resource& resource = m_Resources[access.Resource.Index];
							auto existing = std::find_if(renderingInfo.ColorAttachments.begin(), renderingInfo.ColorAttachments.end(),
								[&](const RenderingAttachmentInfo& info) { return info.Target == resource.RenderTarget; });
							if (existing == renderingInfo.ColorAttachments.end())
							{
								renderingInfo.ColorAttachments.push_back({ resource.RenderTarget, access.LoadOp, access.StoreOp });
							}
							else
							{
								existing->StoreOp = access.StoreOp;
							}
						}
						else if (access.Kind == RGAccessKind::WriteDepthAttachment)
						{
							const Resource& resource = m_Resources[access.Resource.Index];
							if (!renderingInfo.DepthAttachment.has_value())
							{
								renderingInfo.DepthAttachment = RenderingAttachmentInfo{ resource.RenderTarget, access.LoadOp, access.StoreOp };
							}
							else
							{
								renderingInfo.DepthAttachment->StoreOp = access.StoreOp;
							}
						}
					}
				}

				const bool hasAttachments = !renderingInfo.ColorAttachments.empty() || renderingInfo.DepthAttachment.has_value();
				if (hasAttachments)
				{
					const Handle<RenderTargetTexture> sizeSource = !renderingInfo.ColorAttachments.empty()
						? renderingInfo.ColorAttachments.front().Target
						: renderingInfo.DepthAttachment->Target;
					RenderTargetTexture* sizeTarget = ResourceManager::GetRenderTarget(sizeSource);
					CORE_ASSERT(sizeTarget, "RenderGraph graphics pass references an invalid render target");
					renderingInfo.Width = sizeTarget->GetWidth();
					renderingInfo.Height = sizeTarget->GetHeight();

					graphics.BeginRenderingAttachments(renderingInfo);
					for (uint32_t member = orderIndex; member < groupEnd; ++member)
					{
						Pass& pass = m_Passes[m_ExecutionOrder[member]];
						if (profilingEnabled)
						{
							pass.GPUTimeQueryID = commandBuffer.BeginTimestampQueryRenderThread();
						}
						const uint32_t drawsBefore = statistics->DrawCallCount;
						const uint32_t maskedDrawsBefore = statistics->MaskedDrawCallCount;
						const uint32_t instancesBefore = statistics->InstancesSubmitted;
						const uint32_t trianglesBefore = statistics->TrianglesSubmitted;
						graphics.SetMaskedDrawStatistics(false);
						pass.GraphicsExecute(graphics);
						pass.DrawCallCount = statistics->DrawCallCount - drawsBefore;
						pass.MaskedDrawCallCount = statistics->MaskedDrawCallCount - maskedDrawsBefore;
						pass.InstancesSubmitted = statistics->InstancesSubmitted - instancesBefore;
						pass.TrianglesSubmitted = statistics->TrianglesSubmitted - trianglesBefore;
						if (profilingEnabled)
						{
							commandBuffer.EndTimestampQueryRenderThread(pass.GPUTimeQueryID);
						}
					}
					graphics.EndRenderingAttachments();
				}
				else
				{
					for (uint32_t member = orderIndex; member < groupEnd; ++member)
					{
						Pass& pass = m_Passes[m_ExecutionOrder[member]];
						if (profilingEnabled)
						{
							pass.GPUTimeQueryID = commandBuffer.BeginTimestampQueryRenderThread();
						}
						const uint32_t drawsBefore = statistics->DrawCallCount;
						const uint32_t maskedDrawsBefore = statistics->MaskedDrawCallCount;
						const uint32_t instancesBefore = statistics->InstancesSubmitted;
						const uint32_t trianglesBefore = statistics->TrianglesSubmitted;
						graphics.SetMaskedDrawStatistics(false);
						pass.GraphicsExecute(graphics);
						pass.DrawCallCount = statistics->DrawCallCount - drawsBefore;
						pass.MaskedDrawCallCount = statistics->MaskedDrawCallCount - maskedDrawsBefore;
						pass.InstancesSubmitted = statistics->InstancesSubmitted - instancesBefore;
						pass.TrianglesSubmitted = statistics->TrianglesSubmitted - trianglesBefore;
						if (profilingEnabled)
						{
							commandBuffer.EndTimestampQueryRenderThread(pass.GPUTimeQueryID);
						}
					}
				}
			}
			else
			{
				// Compute/RayTracing passes never merge (see Compile()), so
				// this group always has exactly one member.
				Pass& pass = m_Passes[m_ExecutionOrder[orderIndex]];
				if (profilingEnabled)
				{
					pass.GPUTimeQueryID = commandBuffer.BeginTimestampQueryRenderThread();
				}
				if (pass.Type == Pass::Type::Compute)
				{
					pass.ComputeExecute(compute);
				}
				else
				{
					pass.RayTracingExecute(rayTracing);
				}
				if (profilingEnabled)
				{
					commandBuffer.EndTimestampQueryRenderThread(pass.GPUTimeQueryID);
				}
			}

			orderIndex = groupEnd;
		}

		for (const Resource& resource : m_Resources)
		{
			if (!resource.NeedsExportTransition)
			{
				continue;
			}

			Image* image = ResolveBackingImage(resource);
			CORE_ASSERT(image, "RenderGraph export resource has no backing image");

			const VkImageLayout newLayout = resource.IsDepthFormat
				? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
				: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

			image->InsertImageMemoryBarrier(
				graphics,
				resource.FinalState.Access,
				VK_ACCESS_SHADER_READ_BIT,
				newLayout,
				resource.FinalState.Stage,
				VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				SubresourceRangeFor(resource.IsDepthFormat, image->GetSpecification().Mips));
		}
	}

	void RenderGraph::Reset()
	{
		m_Resources.clear();
		m_BufferResources.clear();
		m_Passes.clear();
		m_ExecutionOrder.clear();
		m_Compiled = false;
	}

	std::span<const RGPassTiming> RenderGraph::GetPassTimings(const CommandBuffer& commandBuffer) const
	{
		m_PassTimingsCache.clear();
		for (uint32_t passIndex : m_ExecutionOrder)
		{
			const Pass& pass = m_Passes[passIndex];
			const RGPassType type = pass.Type == Pass::Type::Graphics ? RGPassType::Graphics
				: pass.Type == Pass::Type::Compute ? RGPassType::Compute : RGPassType::RayTracing;
			const float gpuTimeMs = pass.GPUTimeQueryID != InvalidQueryID
				? commandBuffer.GetExecutionGPUTime(pass.GPUTimeQueryID)
				: 0.0f;
			m_PassTimingsCache.push_back(RGPassTiming{ pass.Name, type, gpuTimeMs,
				pass.DrawCallCount, pass.MaskedDrawCallCount,
				pass.InstancesSubmitted, pass.TrianglesSubmitted });
		}
		return m_PassTimingsCache;
	}

	void RenderGraph::OnImGuiRender(CommandBuffer& commandBuffer)
	{
		if (!ui::PropertyGridHeader("RenderGraph", true))
		{
			return;
		}

		// Takes effect on the next Compile() (this frame's pass list below is
		// still the one compiled with whatever these were set to last frame).
		// There is no equivalent toggle for pass ordering/barrier computation
		// itself -- increment 1 replaced the old hand-sequenced path rather
		// than keeping it as a fallback, so these two are the parts of the
		// graph that are genuinely optional to compare with/without live.
		ImGui::Checkbox("Enable scope merging", &m_ScopeMergingEnabled);
		ImGui::Checkbox("Enable pass culling", &m_PassCullingEnabled);
		ImGui::Spacing();

		const uint32_t culledCount = static_cast<uint32_t>(
			std::count_if(m_Passes.begin(), m_Passes.end(), [](const Pass& pass) { return pass.Culled; }));
		ImGui::Text("%zu passes compiled, %u culled", m_ExecutionOrder.size(), culledCount);

		const std::span<const RGPassTiming> passTimings = GetPassTimings(commandBuffer);
		ImGui::TextDisabled("Draw calls (?)");
		if (ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("CPU draw submissions from the latest graph execution.\nAn indirect call can contain multiple draws.");
		}

		if (ImGui::BeginTable("RenderGraphPasses", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
		{
			ImGui::TableSetupColumn("Pass");
			ImGui::TableSetupColumn("Type");
			ImGui::TableSetupColumn("Scope");
			ImGui::TableSetupColumn("Draw calls");
			ImGui::TableSetupColumn("Default");
			ImGui::TableSetupColumn("Programmable (masked)");
			ImGui::TableSetupColumn("GPU Time");
			ImGui::TableHeadersRow();

			for (uint32_t i = 0; i < m_ExecutionOrder.size(); ++i)
			{
				const Pass& pass = m_Passes[m_ExecutionOrder[i]];
				const RGPassTiming& timing = passTimings[i];
				const char* typeName = timing.Type == RGPassType::Graphics ? "Graphics"
					: timing.Type == RGPassType::Compute ? "Compute" : "RayTracing";

				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(pass.Name.c_str());
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(typeName);
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(pass.MergesWithPrevious ? "merged" : "-");
				ImGui::TableNextColumn();
				ImGui::Text("%u", pass.DrawCallCount);
				ImGui::TableNextColumn();
				ImGui::Text("%u", pass.DrawCallCount - pass.MaskedDrawCallCount);
				ImGui::TableNextColumn();
				ImGui::Text("%u", pass.MaskedDrawCallCount);
				ImGui::TableNextColumn();
				if (pass.GPUTimeQueryID != InvalidQueryID)
				{
					ImGui::Text("%.3f ms", timing.GPUTimeMs);
				}
				else
				{
					ImGui::TextUnformatted("-");
				}
			}
			ImGui::EndTable();
		}

		// Per-pass declared accesses and the barrier Compile() resolved for
		// each -- useful for inspecting exactly what synchronization a pass
		// (e.g. one of the shadow cascades) actually got.
		ImGui::Spacing();
		ImGui::TextUnformatted("Pass details:");
		for (uint32_t passIndex : m_ExecutionOrder)
		{
			const Pass& pass = m_Passes[passIndex];
			if (!ImGui::TreeNode(reinterpret_cast<void*>(static_cast<intptr_t>(passIndex)), "%s", pass.Name.c_str()))
			{
				continue;
			}

			for (const RGResourceAccess& access : pass.Accesses)
			{
				const char* resourceName = IsBufferAccessKind(access.Kind)
					? m_BufferResources[access.BufferResource.Index].Name.c_str()
					: m_Resources[access.Resource.Index].Name.c_str();
				ImGui::BulletText("%s [%s]", resourceName, AccessKindName(access.Kind));
				ImGui::Indent();
				ImGui::TextDisabled("before: %s @ %s", DescribeAccessFlags(access.Before.Access).c_str(), DescribeStageFlags(access.Before.Stage).c_str());
				ImGui::TextDisabled(" after: %s @ %s", DescribeAccessFlags(access.After.Access).c_str(), DescribeStageFlags(access.After.Stage).c_str());
				ImGui::Unindent();
			}
			ImGui::TreePop();
		}

		if (culledCount > 0)
		{
			ImGui::Spacing();
			ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.2f, 1.0f),
				"Culled (unreachable from any pass that writes an imported resource):");
			for (const Pass& pass : m_Passes)
			{
				if (pass.Culled)
				{
					ImGui::BulletText("%s", pass.Name.c_str());
				}
			}
		}

		ui::EndTreeNode();
	}
}
