#include "pch.h"
#include "HZBBuilder.h"

#include "Core/Profiler.h"
#include "Renderer/Core/Renderer.h"
#include "Renderer/Core/RendererContext.h"
#include "Renderer/Core/RendererResources.h"
#include "Renderer/Core/RenderQueueManager.h"
#include "Renderer/Descriptor/BindGroup.h"
#include "Renderer/RHI/Command/ComputeCommandList.h"
#include "Renderer/RHI/Command/TransferCommandList.h"
#include "Renderer/RHI/Pipeline/ComputePipeline.h"
#include "Renderer/RHI/ResourceManager.h"
#include "Renderer/Shader/Shader.h"

#include <glm/glm.hpp>

namespace cerberus
{
	namespace
	{
		constexpr uint32_t HZBBuildSrcBinding = 0;
		constexpr uint32_t HZBBuildDstBinding = 1;

		// Mirrors HZBBuild.comp's push_constant block exactly.
		struct HZBBuildPushConstants
		{
			uint32_t SrcWidth = 0;
			uint32_t SrcHeight = 0;
			uint32_t DstWidth = 0;
			uint32_t DstHeight = 0;
			// Mip 0 reduces SceneDepth at an arbitrary ratio; later mips reduce exactly 2x.
			uint32_t IsFirstMip = 0;
			// Only read when IsFirstMip == 0.
			uint32_t UseMinmaxSampler = 0;
		};

		// Largest power of two <= value (1 if value is 0 or 1).
		uint32_t PreviousPowerOfTwo(uint32_t value)
		{
			if (value <= 1u)
			{
				return 1u;
			}
			uint32_t result = 1u;
			while ((result * 2u) <= value)
			{
				result *= 2u;
			}
			return result;
		}
	}

	HZBBuilder::HZBBuilder()
	{
		auto& shaderLibrary = RendererResources::GetShaderLibrary();
		CORE_ASSERT(!shaderLibrary.Contains("HZBBuild"), "HZBBuild compute shader is already owned by another HZBBuilder instance");

		ShaderSpecification shaderSpecification;
		shaderSpecification.Name = "HZBBuild";
		shaderSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/HZBBuild.comp" }
		};
		shaderLibrary.Load(shaderSpecification, true);
		RenderQueueManager::ExecuteRenderQueue();

		m_Pipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("HZBBuild"));
		RenderQueueManager::ExecuteRenderQueue();

		BindGroupLayout::BindGroupLayoutInfo layoutInfo;
		layoutInfo.Set = 0;
		layoutInfo.ImageSamplers = {
			BindGroupLayout::ImageBinding{ "Src", HZBBuildSrcBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT, false }
		};
		layoutInfo.ImageStorages = {
			BindGroupLayout::ImageBinding{ "Dst", HZBBuildDstBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT, false }
		};
		m_BindGroupLayout = ResourceManager::CreateBindGroupLayout(layoutInfo);

		// R32_SFLOAT must support min/max filtering in addition to the device feature.
		Ref<Device> device = RendererContext::GetCurrentDevice();
		VkFormatProperties hzbFormatProperties{};
		vkGetPhysicalDeviceFormatProperties(
			device->GetVulkanPhysicalDevice(),
			utils::VulkanImageFormat(ImageFormat::RED32F),
			&hzbFormatProperties);
		m_UseMinmaxSampler = device->SupportsSamplerFilterMinmax()
			&& (hzbFormatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT) != 0;
		NV_CORE_INFO("HZBBuilder: mip reduction uses {0}", m_UseMinmaxSampler ? "a VK_SAMPLER_REDUCTION_MODE_MAX sampler" : "4 explicit texel fetches (fallback)");
	}

	HZBBuilder::~HZBBuilder()
	{
		Destroy();
		if (m_BindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_BindGroupLayout);
		}
		if (m_Pipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_Pipeline);
		}
		RendererResources::GetShaderLibrary().Unload("HZBBuild");
	}

	void HZBBuilder::Destroy()
	{
		for (Handle<BindGroup>& bindGroup : m_BindGroups)
		{
			if (bindGroup.IsValid())
			{
				ResourceManager::DestroyBindGroup(bindGroup);
			}
		}
		m_BindGroups.clear();

		if (m_FullChainSampledView.IsValid())
		{
			ResourceManager::DestroyImageView(m_FullChainSampledView);
			m_FullChainSampledView = {};
		}

		for (Handle<ImageView>& view : m_MipSampledViews)
		{
			if (view.IsValid())
			{
				ResourceManager::DestroyImageView(view);
			}
		}
		m_MipSampledViews.clear();

		for (Handle<ImageView>& view : m_MipStorageViews)
		{
			if (view.IsValid())
			{
				ResourceManager::DestroyImageView(view);
			}
		}
		m_MipStorageViews.clear();

		if (m_Image.IsValid())
		{
			ResourceManager::DestroyImage(m_Image);
			m_Image = {};
		}
	}

	void HZBBuilder::Resize(Handle<ImageView> sceneDepthView, uint32_t sceneDepthWidth, uint32_t sceneDepthHeight)
	{
		CORE_ASSERT(sceneDepthWidth > 0 && sceneDepthHeight > 0, "Invalid SceneDepth size for HZB");

		Destroy();

		m_SceneDepthWidth = sceneDepthWidth;
		m_SceneDepthHeight = sceneDepthHeight;
		m_Width = PreviousPowerOfTwo(sceneDepthWidth);
		m_Height = PreviousPowerOfTwo(sceneDepthHeight);
		m_MipCount = Image::CalculateMipCount(m_Width, m_Height);

		ImageSpecification hzbSpecification;
		hzbSpecification.DebugName = "HZB";
		hzbSpecification.Format = ImageFormat::RED32F;
		hzbSpecification.Usage = ImageUsage::Storage;
		hzbSpecification.Flags = SAMPLE_COMPATIBLE;
		hzbSpecification.Width = m_Width;
		hzbSpecification.Height = m_Height;
		hzbSpecification.Mips = m_MipCount;
		hzbSpecification.Layers = 1;

		m_Image = ResourceManager::CreateImage(hzbSpecification);
		Image* image = ResourceManager::GetImage(m_Image);
		CORE_ASSERT(image, "Failed to create HZB image");
		image->Invalidate();

		// All mips remain in GENERAL after this initial transition.
		VkImageSubresourceRange fullMipRange{};
		fullMipRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		fullMipRange.baseMipLevel = 0;
		fullMipRange.levelCount = m_MipCount;
		fullMipRange.baseArrayLayer = 0;
		fullMipRange.layerCount = 1;
		{
			TransientCommandBuffer cmdBuffer = Renderer::GetTransientCommandExecutor().BeginGraphics();
			TransferCommandList transfer(cmdBuffer.GetRecordingView());
			image->SetLayout(
				transfer,
				VK_IMAGE_LAYOUT_GENERAL,
				VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				fullMipRange);
			cmdBuffer.SubmitAndWait();
		}

		m_MipStorageViews.reserve(m_MipCount);
		m_MipSampledViews.reserve(m_MipCount);
		m_BindGroups.reserve(m_MipCount);

		for (uint32_t mip = 0; mip < m_MipCount; ++mip)
		{
			ImageViewProperties storageViewProperties;
			storageViewProperties.Image = m_Image;
			storageViewProperties.BaseMip = mip;
			storageViewProperties.MipCount = 1;
			storageViewProperties.BaseLayer = 0;
			storageViewProperties.LayerCount = 1;
			storageViewProperties.ViewType = ImageViewType::Image2D;
			storageViewProperties.SamplerSpec.ShaderResource = false;

			Handle<ImageView> storageView = ResourceManager::CreateImageView(storageViewProperties);
			ImageView* storageViewPtr = ResourceManager::GetImageView(storageView);
			CORE_ASSERT(storageViewPtr, "Failed to create HZB mip storage view");
			storageViewPtr->Invalidate();
			storageViewPtr->UpdateDescriptor();
			m_MipStorageViews.push_back(storageView);

			ImageViewProperties sampledViewProperties = storageViewProperties;
			sampledViewProperties.SamplerSpec.ShaderResource = true;
			sampledViewProperties.SamplerSpec.SamplerWrap = SamplerWrap::Clamp;
			sampledViewProperties.SamplerSpec.SamplerFilter = SamplerFilter::Linear;
			sampledViewProperties.SamplerSpec.ReductionMode = m_UseMinmaxSampler ? SamplerReductionMode::Max : SamplerReductionMode::WeightedAverage;
			sampledViewProperties.SamplerSpec.MinLOD = 0.0f;
			sampledViewProperties.SamplerSpec.MaxLOD = 0.0f;

			Handle<ImageView> sampledView = ResourceManager::CreateImageView(sampledViewProperties);
			ImageView* sampledViewPtr = ResourceManager::GetImageView(sampledView);
			CORE_ASSERT(sampledViewPtr, "Failed to create HZB mip sampled view");
			sampledViewPtr->Invalidate();
			m_MipSampledViews.push_back(sampledView);
		}

		{
			ImageViewProperties fullChainProperties;
			fullChainProperties.Image = m_Image;
			fullChainProperties.BaseMip = 0;
			fullChainProperties.MipCount = m_MipCount;
			fullChainProperties.BaseLayer = 0;
			fullChainProperties.LayerCount = 1;
			fullChainProperties.ViewType = ImageViewType::Image2D;
			fullChainProperties.SamplerSpec.ShaderResource = true;
			fullChainProperties.SamplerSpec.SamplerWrap = SamplerWrap::Clamp;
			fullChainProperties.SamplerSpec.SamplerFilter = SamplerFilter::Linear;
			fullChainProperties.SamplerSpec.ReductionMode = m_UseMinmaxSampler ? SamplerReductionMode::Max : SamplerReductionMode::WeightedAverage;
			fullChainProperties.SamplerSpec.MinLOD = 0.0f;
			fullChainProperties.SamplerSpec.MaxLOD = static_cast<float>(m_MipCount - 1);
			// The RenderGraph transitions the HZB image to SHADER_READ_ONLY_OPTIMAL for this view's
			// reads (InstanceCull/MeshletCull), distinct from the GENERAL layout RecordBuild's own
			// per-mip barriers keep it in during the build pass.
			fullChainProperties.ForcedDescriptorLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

			m_FullChainSampledView = ResourceManager::CreateImageView(fullChainProperties);
			ImageView* fullChainViewPtr = ResourceManager::GetImageView(m_FullChainSampledView);
			CORE_ASSERT(fullChainViewPtr, "Failed to create HZB full-chain sampled view");
			fullChainViewPtr->Invalidate();
		}

		for (uint32_t mip = 0; mip < m_MipCount; ++mip)
		{
			Handle<BindGroup> bindGroup = ResourceManager::CreateBindGroup({ m_BindGroupLayout, DescriptorAllocationLifetime::Persistent });
			BindGroup* bindGroupPtr = ResourceManager::GetBindGroup(bindGroup);
			CORE_ASSERT(bindGroupPtr, "Failed to create HZB build bind group");

			const Handle<ImageView> sourceDepthView = (mip == 0) ? sceneDepthView : m_MipSampledViews[mip - 1];
			bindGroupPtr->SetImageView(sourceDepthView, HZBBuildSrcBinding);
			bindGroupPtr->SetImageView(m_MipStorageViews[mip], HZBBuildDstBinding);
			bindGroupPtr->Update();

			m_BindGroups.push_back(bindGroup);
		}
	}

	uint32_t HZBBuilder::GetMipWidth(uint32_t mip) const
	{
		return glm::max(1u, m_Width >> mip);
	}

	uint32_t HZBBuilder::GetMipHeight(uint32_t mip) const
	{
		return glm::max(1u, m_Height >> mip);
	}

	void HZBBuilder::RecordBuild(ComputeCommandList& compute) const
	{
		CORE_PROFILE_FUNCTION();
		CORE_ASSERT(m_MipCount > 0, "HZBBuilder::RecordBuild called before Resize()");

		Image* image = ResourceManager::GetImage(m_Image);
		CORE_ASSERT(image, "Invalid HZB image");

		compute.BindPipeline(m_Pipeline);

		for (uint32_t mip = 0; mip < m_MipCount; ++mip)
		{
			compute.BindDescriptorSets(m_BindGroups[mip], 0);

			HZBBuildPushConstants pushConstants;
			pushConstants.DstWidth = GetMipWidth(mip);
			pushConstants.DstHeight = GetMipHeight(mip);
			if (mip == 0)
			{
				pushConstants.SrcWidth = m_SceneDepthWidth;
				pushConstants.SrcHeight = m_SceneDepthHeight;
				pushConstants.IsFirstMip = 1u;
				pushConstants.UseMinmaxSampler = 0u;
			}
			else
			{
				pushConstants.SrcWidth = GetMipWidth(mip - 1);
				pushConstants.SrcHeight = GetMipHeight(mip - 1);
				pushConstants.IsFirstMip = 0u;
				pushConstants.UseMinmaxSampler = m_UseMinmaxSampler ? 1u : 0u;
			}
			compute.SetPushConstants(AsBytes(pushConstants));

			const uint32_t groupsX = (pushConstants.DstWidth + 7u) / 8u;
			const uint32_t groupsY = (pushConstants.DstHeight + 7u) / 8u;
			compute.Dispatch(groupsX, groupsY, 1u);

			// Make this mip's storage writes visible to the next dispatch.
			if (mip + 1 < m_MipCount)
			{
				VkImageSubresourceRange mipRange{};
				mipRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				mipRange.baseMipLevel = mip;
				mipRange.levelCount = 1;
				mipRange.baseArrayLayer = 0;
				mipRange.layerCount = 1;
				image->InsertImageMemoryBarrier(
					compute,
					VK_ACCESS_SHADER_WRITE_BIT,
					VK_ACCESS_SHADER_READ_BIT,
					VK_IMAGE_LAYOUT_GENERAL,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					mipRange);
			}
		}
	}
}
