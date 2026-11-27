#include "pch.h"
#include "HybridDeferredSceneRenderer.h"

#include "Core/Profiler.h"
#include "ImGui/ImGuiUI.h"
#include "Renderer/RHI/Command/ComputeCommandList.h"
#include "Renderer/RHI/Command/GraphicsCommandList.h"
#include "Renderer/Core/RenderQueueManager.h"
#include "Renderer/Core/Renderer.h"
#include "Renderer/Core/RendererResources.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/RHI/ResourceManager.h"
#include "Utils/StringUtils.h"

#include <algorithm>

namespace cerberus
{
	namespace
	{
		struct RasterBucketConfiguration
		{
			const char* PreDepthShader;
			const char* ShadowShader;
			const char* ForwardShader;
			CullMode Culling;
		};
		constexpr std::array<RasterBucketConfiguration, RasterBucketCount> RasterBuckets{{
			{ "PreDepth", "Shadow", "ForwardPBR", CullMode::Back },
			{ "PreDepth", "Shadow", "ForwardPBR", CullMode::None },
			{ "PreDepthMasked", "ShadowMasked", "ForwardPBRMasked", CullMode::Back },
			{ "PreDepthMasked", "ShadowMasked", "ForwardPBRMasked", CullMode::None }
		}};

		constexpr uint32_t HybridCameraBinding = 0;
		constexpr uint32_t HybridMaterialBinding = 1;
		constexpr uint32_t HybridTextureBinding = 2;
		constexpr uint32_t HybridRadianceBinding = 3;
		constexpr uint32_t HybridIrradianceBinding = 4;
		constexpr uint32_t HybridLightingBinding = 5;
		constexpr uint32_t HybridShadowDataBinding = 6;
		constexpr uint32_t HybridShadowMapBinding = 7;
		constexpr uint32_t CompositeSceneColorBinding = 0;

		BindGroupLayout::BufferBinding BufferBinding(
			const char* name,
			uint32_t binding,
			VkShaderStageFlagBits stages)
		{
			BindGroupLayout::BufferBinding result;
			result.Name = name;
			result.BindingPoint = binding;
			result.ShaderStage = stages;
			result.UsageType = BufferUsageType::Static;
			return result;
		}

		BindGroupLayout::ImageBinding ImageBinding(
			const char* name,
			uint32_t binding,
			uint32_t arraySize,
			VkShaderStageFlagBits stages,
			bool bindless = false)
		{
			BindGroupLayout::ImageBinding result;
			result.Name = name;
			result.BindingPoint = binding;
			result.ArraySize = arraySize;
			result.ShaderStage = stages;
			result.Bindless = bindless;
			return result;
		}
	}

	HybridDeferredSceneRenderer::HybridDeferredSceneRenderer(
		Ref<Scene> scene,
		const SceneRendererSpecification& specification)
		: m_Specification(specification), m_Scene(std::move(scene))
	{
		m_ViewportResolution.x = specification.Resolution.x > 0
			? static_cast<uint32_t>(specification.Resolution.x)
			: 1920u;
		m_ViewportResolution.y = specification.Resolution.y > 0
			? static_cast<uint32_t>(specification.Resolution.y)
			: 1080u;
		m_RenderScene = CreateScope<RenderScene>();

		CreateRasterResources();
	}

	HybridDeferredSceneRenderer::~HybridDeferredSceneRenderer()
	{
		// Descriptor/pipeline state references RenderScene textures and material
		// buffers, so release the consumer side before the producer-side proxies.
		DestroyRasterResources();

		if (m_RenderScene)
		{
			m_RenderScene->Shutdown();
			m_RenderScene.reset();
		}
	}

	void HybridDeferredSceneRenderer::CreateRasterResources()
	{
		auto& shaderLibrary = RendererResources::GetShaderLibrary();
		CORE_ASSERT(!shaderLibrary.Contains("ForwardPBR") && !shaderLibrary.Contains("ForwardSky")
			&& !shaderLibrary.Contains("PreDepth") && !shaderLibrary.Contains("Shadow") && !shaderLibrary.Contains("Composite"),
			"Forward/Hybrid shaders are already owned by another renderer");

		// Reuses the Forward shader programs verbatim: Hybrid starts as a
		// functional copy of Forward's frame (docs/tasks/T6-...), and Forward and
		// Hybrid are never alive at the same time (EditorLayer::RecreateSceneRenderer
		// fully tears down the inactive renderer first), so there is no name clash.
		ShaderSpecification compositeShaderSpecification;
		compositeShaderSpecification.Name = "Composite";
		compositeShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Composite/Composite.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Composite/Composite.frag" }
		};
		shaderLibrary.Load(compositeShaderSpecification, true);

		ShaderSpecification shadowShaderSpecification;
		shadowShaderSpecification.Name = "Shadow";
		shadowShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Shadow/Shadow.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Shadow/Shadow.frag" }
		};
		shaderLibrary.Load(shadowShaderSpecification, true);

		ShaderSpecification preDepthShaderSpecification;
		preDepthShaderSpecification.Name = "PreDepth";
		preDepthShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/PreDepth/PreDepth.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/PreDepth/PreDepth.frag" }
		};
		shaderLibrary.Load(preDepthShaderSpecification, true);

		ShaderSpecification maskedPreDepth;
		maskedPreDepth.Name = "PreDepthMasked";
		maskedPreDepth.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/PreDepth/PreDepthMasked.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Common/MaskedDepth.frag" }
		};

		ShaderSpecification geometryShaderSpecification;
		geometryShaderSpecification.Name = "ForwardPBR";
		geometryShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Forward/ForwardPBR.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Forward/ForwardPBR.frag" }
		};
		shaderLibrary.Load(geometryShaderSpecification, true);

		ShaderSpecification maskedForward = geometryShaderSpecification;
		maskedForward.Name = "ForwardPBRMasked";
		maskedForward.Stages[1].FilePath = "engine://Shaders/Forward/ForwardPBRMasked.frag";
		shaderLibrary.Load(maskedForward, true);

		shaderLibrary.Load(maskedPreDepth, true);
		ShaderSpecification maskedShadow;
		maskedShadow.Name = "ShadowMasked";
		maskedShadow.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Shadow/ShadowMasked.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Common/MaskedDepth.frag" }
		};
		shaderLibrary.Load(maskedShadow, true);


		ShaderSpecification skyShaderSpecification;
		skyShaderSpecification.Name = "ForwardSky";
		skyShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Forward/ForwardSky.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Forward/ForwardSky.frag" }
		};
		shaderLibrary.Load(skyShaderSpecification, true);

		RenderQueueManager::ExecuteRenderQueue();

		// Dynamic Rendering has no framebuffer/render-pass object: SceneColor and
		// SceneDepth are owned directly by the renderer through ResourceManager,
		// so a future pass (e.g. PreDepth) can reference the same SceneDepth target.
		RenderTargetProperties colorTarget;
		colorTarget.DebugName = "Hybrid Color";
		colorTarget.Format = ImageFormat::RGBA16F;
		colorTarget.Width = m_ViewportResolution.x;
		colorTarget.Height = m_ViewportResolution.y;
		colorTarget.Resizable = true;
		colorTarget.ShaderResource = true;
		colorTarget.ClearColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
		m_SceneColor = ResourceManager::CreateRenderTarget(colorTarget);

		RenderTargetProperties depthTarget;
		depthTarget.DebugName = "Hybrid Depth";
		depthTarget.Format = ImageFormat::DEPTH32F;
		depthTarget.Width = m_ViewportResolution.x;
		depthTarget.Height = m_ViewportResolution.y;
		depthTarget.Resizable = true;
		depthTarget.ShaderResource = false;
		m_SceneDepth = ResourceManager::CreateRenderTarget(depthTarget);

		RenderTargetProperties compositeTarget;
		compositeTarget.DebugName = "Hybrid Composite";
		compositeTarget.Format = ImageFormat::RGBA;
		compositeTarget.Width = m_ViewportResolution.x;
		compositeTarget.Height = m_ViewportResolution.y;
		compositeTarget.Resizable = true;
		compositeTarget.ShaderResource = true;
		m_CompositeOutput = ResourceManager::CreateRenderTarget(compositeTarget);

		// Four independent depth targets rather than one layered/array image:
		// Image/ImageView/ResourceManager have no 2D-array view type today, and
		// four separate RenderTargetTexture handles reach the same shader-side
		// result (a fixed-size sampler array) without adding one.
		RenderTargetProperties shadowMapTarget;
		shadowMapTarget.Format = ImageFormat::DEPTH32F;
		shadowMapTarget.Width = Renderer::GetRendererConfig().ShadowMapResolution;
		shadowMapTarget.Height = Renderer::GetRendererConfig().ShadowMapResolution;
		shadowMapTarget.Resizable = false;
		shadowMapTarget.ShaderResource = true;
		for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
		{
			shadowMapTarget.DebugName = "Shadow Cascade " + std::to_string(cascadeIndex);
			m_ShadowMaps[cascadeIndex] = ResourceManager::CreateRenderTarget(shadowMapTarget);
		}

		PipelineSpecification shadowPipelineSpecification;
		shadowPipelineSpecification.DebugName = "Shadow";
		shadowPipelineSpecification.Shader = shaderLibrary.Get("Shadow");
		shadowPipelineSpecification.DepthAttachmentFormat = ImageFormat::DEPTH32F;
		shadowPipelineSpecification.CullMode = CullMode::Back;
		shadowPipelineSpecification.DepthTest = true;
		shadowPipelineSpecification.DepthWrite = true;
		shadowPipelineSpecification.DepthOperator = DepthCompareOperator::Less;
		// No vertex input -- Shadow.vert pulls vertices through BDA from the
		// scene's GeometryPool instead (see docs/tasks/T3-geometry-pool.md).
		// Pipeline.cpp already handles an empty Layout correctly.
		m_ShadowPipeline = ResourceManager::CreateGraphicsPipeline(shadowPipelineSpecification);

		PipelineSpecification preDepthPipelineSpecification;
		preDepthPipelineSpecification.DebugName = "PreDepth";
		preDepthPipelineSpecification.Shader = shaderLibrary.Get("PreDepth");
		preDepthPipelineSpecification.DepthAttachmentFormat = ImageFormat::DEPTH32F;
		preDepthPipelineSpecification.CullMode = CullMode::Back;
		preDepthPipelineSpecification.DepthTest = true;
		preDepthPipelineSpecification.DepthWrite = true;
		preDepthPipelineSpecification.DepthOperator = DepthCompareOperator::Less;
		// No vertex input -- PreDepth.vert pulls vertices through BDA from the
		// scene's GeometryPool instead (see docs/tasks/T3-geometry-pool.md).
		// Pipeline.cpp already handles an empty Layout correctly.
		m_PreDepthPipeline = ResourceManager::CreateGraphicsPipeline(preDepthPipelineSpecification);

		PipelineSpecification skyPipelineSpecification;
		skyPipelineSpecification.DebugName = "Hybrid Sky";
		skyPipelineSpecification.Shader = shaderLibrary.Get("ForwardSky");
		skyPipelineSpecification.ColorAttachments = { { ImageFormat::RGBA16F, BlendMode::OneZero, false } };
		// Dynamic Rendering requires every pipeline drawn inside a rendering scope
		// to declare the same depth format as the scope's bound depth attachment
		// (VUID-vkCmdDraw-pDepthAttachment-06181), even when that pipeline itself
		// has depth test/write disabled and never touches the depth buffer.
		skyPipelineSpecification.DepthAttachmentFormat = ImageFormat::DEPTH32F;
		skyPipelineSpecification.CullMode = CullMode::None;
		skyPipelineSpecification.DepthTest = false;
		skyPipelineSpecification.DepthWrite = false;
		m_SkyPipeline = ResourceManager::CreateGraphicsPipeline(skyPipelineSpecification);

		PipelineSpecification geometryPipelineSpecification;
		geometryPipelineSpecification.DebugName = "Hybrid Geometry";
		geometryPipelineSpecification.Shader = shaderLibrary.Get("ForwardPBR");
		geometryPipelineSpecification.ColorAttachments = { { ImageFormat::RGBA16F, BlendMode::OneZero, false } };
		geometryPipelineSpecification.DepthAttachmentFormat = ImageFormat::DEPTH32F;
		geometryPipelineSpecification.CullMode = CullMode::Back;
		// PreDepth already wrote exact depth for this frame; Forward re-tests
		// (LessOrEqual, robust against float non-associativity between the two
		// pipelines' vertex shaders) without writing again.
		geometryPipelineSpecification.DepthOperator = DepthCompareOperator::LessOrEqual;
		geometryPipelineSpecification.DepthTest = true;
		geometryPipelineSpecification.DepthWrite = false;
		// No vertex input -- ForwardPBR.vert pulls vertices through BDA from
		// the scene's GeometryPool instead (see docs/tasks/T3-geometry-pool.md).
		// Pipeline.cpp already handles an empty Layout correctly.
		m_GeometryPipeline = ResourceManager::CreateGraphicsPipeline(geometryPipelineSpecification);
		m_PreDepthBucketPipelines[0] = m_PreDepthPipeline;
		m_ShadowBucketPipelines[0] = m_ShadowPipeline;
		m_ForwardBucketPipelines[0] = m_GeometryPipeline;
		for (uint32_t bucket = 1; bucket < RasterBucketCount; ++bucket)
		{
			const auto& configuration = RasterBuckets[bucket];
			auto preDepth = preDepthPipelineSpecification;
			preDepth.Shader = shaderLibrary.Get(configuration.PreDepthShader);
			preDepth.CullMode = configuration.Culling;
			preDepth.DebugName = "PreDepth bucket " + std::to_string(bucket);
			m_PreDepthBucketPipelines[bucket] = ResourceManager::CreateGraphicsPipeline(preDepth);
			auto shadow = shadowPipelineSpecification;
			shadow.Shader = shaderLibrary.Get(configuration.ShadowShader);
			shadow.CullMode = configuration.Culling;
			shadow.DebugName = "Shadow bucket " + std::to_string(bucket);
			m_ShadowBucketPipelines[bucket] = ResourceManager::CreateGraphicsPipeline(shadow);
			auto forward = geometryPipelineSpecification;
			forward.Shader = shaderLibrary.Get(configuration.ForwardShader);
			forward.CullMode = configuration.Culling;
			forward.DebugName = "Hybrid Geometry bucket " + std::to_string(bucket);
			m_ForwardBucketPipelines[bucket] = ResourceManager::CreateGraphicsPipeline(forward);
		}

		PipelineSpecification compositePipelineSpecification;
		compositePipelineSpecification.DebugName = "Hybrid Composite";
		compositePipelineSpecification.Shader = shaderLibrary.Get("Composite");
		// BlendEnabled=false means the blend factors below are never applied, but
		// Pipeline.cpp's switch still requires one of the three concrete modes
		// (matches the OneZero-with-BlendEnabled=false convention Forward/Sky use).
		compositePipelineSpecification.ColorAttachments = { { ImageFormat::RGBA, BlendMode::OneZero, false } };
		compositePipelineSpecification.CullMode = CullMode::None;
		compositePipelineSpecification.DepthTest = false;
		compositePipelineSpecification.DepthWrite = false;
		m_CompositePipeline = ResourceManager::CreateGraphicsPipeline(compositePipelineSpecification);

		BindGroupLayout::BindGroupLayoutInfo compositeLayout;
		compositeLayout.Set = 0;
		compositeLayout.ImageSamplers = {
			ImageBinding("SceneColor", CompositeSceneColorBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT)
		};
		m_CompositeBindGroupLayout = ResourceManager::CreateBindGroupLayout(compositeLayout);
		m_CompositeBindGroup = ResourceManager::CreateBindGroup({ m_CompositeBindGroupLayout, DescriptorAllocationLifetime::Persistent });

		UniformBufferSetSpecification cameraBufferSpecification;
		cameraBufferSpecification.Frames = ResourceManager::GetFramesInFlight();
		cameraBufferSpecification.Size = sizeof(CameraUB);
		cameraBufferSpecification.BindingPoint = HybridCameraBinding;
		m_CameraBufferSet = CreateRef<UniformBufferSet>(cameraBufferSpecification);

		UniformBufferSetSpecification lightingBufferSpecification;
		lightingBufferSpecification.Frames = ResourceManager::GetFramesInFlight();
		lightingBufferSpecification.Size = sizeof(HybridLightingUB);
		lightingBufferSpecification.BindingPoint = HybridLightingBinding;
		m_LightingBufferSet = CreateRef<UniformBufferSet>(lightingBufferSpecification);

		UniformBufferSetSpecification shadowBufferSpecification;
		shadowBufferSpecification.Frames = ResourceManager::GetFramesInFlight();
		shadowBufferSpecification.Size = sizeof(ShadowUB);
		shadowBufferSpecification.BindingPoint = HybridShadowDataBinding;
		m_ShadowBufferSet = CreateRef<UniformBufferSet>(shadowBufferSpecification);

		StorageBufferSetSpecification materialBufferSpecification;
		materialBufferSpecification.Frames = ResourceManager::GetFramesInFlight();
		materialBufferSpecification.Size = sizeof(GPUMaterialData);
		materialBufferSpecification.BindingPoint = HybridMaterialBinding;
		materialBufferSpecification.BufferUsage = BufferUsageType::Static;
		m_MaterialBufferSet = CreateRef<StorageBufferSet>(materialBufferSpecification);

		GPUMaterialData fallbackMaterial{};
		for (uint32_t frameIndex = 0; frameIndex < ResourceManager::GetFramesInFlight(); ++frameIndex)
		{
			m_MaterialBufferSet->Get(frameIndex)->SetData(&fallbackMaterial, sizeof(fallbackMaterial), 0);
		}

		BindGroupLayout::BindGroupLayoutInfo preDepthLayout;
		preDepthLayout.Set = 0;
		preDepthLayout.UniformBuffers = {
			BufferBinding("CameraData", HybridCameraBinding, VK_SHADER_STAGE_ALL)
		};
		m_PreDepthBindGroupLayout = ResourceManager::CreateBindGroupLayout(preDepthLayout);
		m_PreDepthBindGroup = ResourceManager::CreateBindGroup({ m_PreDepthBindGroupLayout, DescriptorAllocationLifetime::Persistent });

		BindGroupLayout::BindGroupLayoutInfo skyLayout;
		skyLayout.Set = 0;
		skyLayout.UniformBuffers = {
			BufferBinding("CameraData", HybridCameraBinding, VK_SHADER_STAGE_ALL),
			BufferBinding("ForwardLightingData", HybridLightingBinding, VK_SHADER_STAGE_ALL)
		};
		skyLayout.ImageSamplers = {
			ImageBinding("EnvironmentRadiance", HybridRadianceBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT)
		};
		m_SkyBindGroupLayout = ResourceManager::CreateBindGroupLayout(skyLayout);
		m_SkyBindGroup = ResourceManager::CreateBindGroup({ m_SkyBindGroupLayout, DescriptorAllocationLifetime::Persistent });

		BindGroupLayout::BindGroupLayoutInfo geometryLayout;
		geometryLayout.Set = 0;
		geometryLayout.UniformBuffers = {
			BufferBinding("CameraData", HybridCameraBinding, VK_SHADER_STAGE_ALL),
			BufferBinding("ForwardLightingData", HybridLightingBinding, VK_SHADER_STAGE_ALL),
			BufferBinding("ShadowData", HybridShadowDataBinding, VK_SHADER_STAGE_ALL)
		};
		geometryLayout.StorageBuffers = {
			BufferBinding("MaterialTable", HybridMaterialBinding, VK_SHADER_STAGE_ALL)
		};
		geometryLayout.ImageSamplers = {
			ImageBinding("MaterialTextures", HybridTextureBinding,
				m_RenderScene->GetTextureRegistry().GetCapacity(), VK_SHADER_STAGE_FRAGMENT_BIT, true),
			ImageBinding("EnvironmentRadiance", HybridRadianceBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT),
			ImageBinding("EnvironmentIrradiance", HybridIrradianceBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT),
			ImageBinding("ShadowMaps", HybridShadowMapBinding, ShadowCascadeCount, VK_SHADER_STAGE_FRAGMENT_BIT)
		};
		m_GeometryBindGroupLayout = ResourceManager::CreateBindGroupLayout(geometryLayout);
		m_GeometryBindGroup = ResourceManager::CreateBindGroup({ m_GeometryBindGroupLayout, DescriptorAllocationLifetime::Persistent });

		BindGroup* preDepthBindGroup = ResourceManager::GetBindGroup(m_PreDepthBindGroup);
		BindGroup* skyBindGroup = ResourceManager::GetBindGroup(m_SkyBindGroup);
		BindGroup* geometryBindGroup = ResourceManager::GetBindGroup(m_GeometryBindGroup);
		CORE_ASSERT(preDepthBindGroup && skyBindGroup && geometryBindGroup, "Failed to create Hybrid bind groups");
		preDepthBindGroup->SetUniformBuffer(m_CameraBufferSet, HybridCameraBinding);
		BindGroupLayout::BindGroupLayoutInfo maskedLayout;
		maskedLayout.Set = 0;
		maskedLayout.StorageBuffers = { BufferBinding("MaterialTable", HybridMaterialBinding, VK_SHADER_STAGE_ALL) };
		maskedLayout.ImageSamplers = { ImageBinding("MaterialTextures", HybridTextureBinding,
			m_RenderScene->GetTextureRegistry().GetCapacity(), VK_SHADER_STAGE_FRAGMENT_BIT, true) };
		m_MaskedShadowLayout = ResourceManager::CreateBindGroupLayout(maskedLayout);
		m_MaskedShadowBindGroup = ResourceManager::CreateBindGroup({ m_MaskedShadowLayout, DescriptorAllocationLifetime::Persistent });
		maskedLayout.UniformBuffers = { BufferBinding("CameraData", HybridCameraBinding, VK_SHADER_STAGE_ALL) };
		m_MaskedPreDepthLayout = ResourceManager::CreateBindGroupLayout(maskedLayout);
		m_MaskedPreDepthBindGroup = ResourceManager::CreateBindGroup({ m_MaskedPreDepthLayout, DescriptorAllocationLifetime::Persistent });
		ResourceManager::GetBindGroup(m_MaskedPreDepthBindGroup)->SetUniformBuffer(m_CameraBufferSet, HybridCameraBinding);
		ResourceManager::GetBindGroup(m_MaskedPreDepthBindGroup)->SetStorageBuffer(m_MaterialBufferSet, HybridMaterialBinding);
		ResourceManager::GetBindGroup(m_MaskedShadowBindGroup)->SetStorageBuffer(m_MaterialBufferSet, HybridMaterialBinding);
		skyBindGroup->SetUniformBuffer(m_CameraBufferSet, HybridCameraBinding);
		skyBindGroup->SetUniformBuffer(m_LightingBufferSet, HybridLightingBinding);
		geometryBindGroup->SetUniformBuffer(m_CameraBufferSet, HybridCameraBinding);
		geometryBindGroup->SetUniformBuffer(m_LightingBufferSet, HybridLightingBinding);
		geometryBindGroup->SetUniformBuffer(m_ShadowBufferSet, HybridShadowDataBinding);
		geometryBindGroup->SetStorageBuffer(m_MaterialBufferSet, HybridMaterialBinding);

		// Shadow map handles are fixed for the renderer's lifetime (unlike
		// material textures), so the binding is set once here rather than
		// refreshed every frame.
		std::vector<Handle<ImageView>> shadowMapViews;
		shadowMapViews.reserve(ShadowCascadeCount);
		for (Handle<RenderTargetTexture> shadowMap : m_ShadowMaps)
		{
			RenderTargetTexture* shadowMapTexture = ResourceManager::GetRenderTarget(shadowMap);
			CORE_ASSERT(shadowMapTexture, "Invalid shadow map render target");
			shadowMapViews.push_back(shadowMapTexture->GetImageView());
		}
		geometryBindGroup->SetImageViewArray(
			shadowMapViews,
			shadowMapViews.front(),
			HybridShadowMapBinding);

		UpdateTextureTable();
		UpdateEnvironmentBindings();

		// T6 step 2: owns its own compute pipeline + per-frame CullView/args
		// buffers, independent of every other raster resource above.
		m_InstanceCulling = CreateScope<InstanceCulling>();
	}

	void HybridDeferredSceneRenderer::DestroyRasterResources()
	{
		m_InstanceCulling.reset();

		for (uint32_t bucket = 1; bucket < RasterBucketCount; ++bucket)
		{
			ResourceManager::DestroyGraphicsPipeline(m_PreDepthBucketPipelines[bucket]);
			ResourceManager::DestroyGraphicsPipeline(m_ShadowBucketPipelines[bucket]);
			ResourceManager::DestroyGraphicsPipeline(m_ForwardBucketPipelines[bucket]);
		}
		ResourceManager::DestroyBindGroup(m_MaskedPreDepthBindGroup);
		ResourceManager::DestroyBindGroup(m_MaskedShadowBindGroup);
		ResourceManager::DestroyBindGroupLayout(m_MaskedPreDepthLayout);
		ResourceManager::DestroyBindGroupLayout(m_MaskedShadowLayout);
		if (m_GeometryBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_GeometryBindGroup);
		}
		if (m_SkyBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_SkyBindGroup);
		}
		if (m_PreDepthBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_PreDepthBindGroup);
		}
		if (m_CompositeBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_CompositeBindGroup);
		}
		if (m_GeometryBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_GeometryBindGroupLayout);
		}
		if (m_SkyBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_SkyBindGroupLayout);
		}
		if (m_PreDepthBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_PreDepthBindGroupLayout);
		}
		if (m_CompositeBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_CompositeBindGroupLayout);
		}

		if (m_GeometryPipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_GeometryPipeline);
		}
		if (m_SkyPipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_SkyPipeline);
		}
		if (m_PreDepthPipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_PreDepthPipeline);
		}
		if (m_ShadowPipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_ShadowPipeline);
		}
		if (m_CompositePipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_CompositePipeline);
		}
		if (m_SceneColor.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_SceneColor);
		}
		if (m_SceneDepth.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_SceneDepth);
		}
		if (m_CompositeOutput.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_CompositeOutput);
		}
		for (Handle<RenderTargetTexture> shadowMap : m_ShadowMaps)
		{
			if (shadowMap.IsValid())
			{
				ResourceManager::DestroyRenderTarget(shadowMap);
			}
		}

		m_CameraBufferSet.reset();
		m_LightingBufferSet.reset();
		m_ShadowBufferSet.reset();
		m_MaterialBufferSet.reset();

		m_GeometryBindGroup = {};
		m_SkyBindGroup = {};
		m_PreDepthBindGroup = {};
		m_CompositeBindGroup = {};
		m_GeometryBindGroupLayout = {};
		m_SkyBindGroupLayout = {};
		m_PreDepthBindGroupLayout = {};
		m_CompositeBindGroupLayout = {};
		m_GeometryPipeline = {};
		m_SkyPipeline = {};
		m_PreDepthPipeline = {};
		m_ShadowPipeline = {};
		m_CompositePipeline = {};
		m_SceneColor = {};
		m_SceneDepth = {};
		m_CompositeOutput = {};
		m_ShadowMaps.fill(Handle<RenderTargetTexture>{});

		auto& shaderLibrary = RendererResources::GetShaderLibrary();
		shaderLibrary.Unload("ForwardPBR");
		shaderLibrary.Unload("ForwardSky");
		shaderLibrary.Unload("PreDepth");
		shaderLibrary.Unload("Composite");
		shaderLibrary.Unload("Shadow");
		shaderLibrary.Unload("PreDepthMasked");
		shaderLibrary.Unload("ShadowMasked");
		shaderLibrary.Unload("ForwardPBRMasked");
	}

	void HybridDeferredSceneRenderer::SetViewportSize(uint32_t width, uint32_t height)
	{
		if (width == 0 || height == 0 || m_ViewportResolution == glm::uvec2(width, height))
		{
			return;
		}

		m_ViewportResolution = { width, height };

		RenderTargetTexture* sceneColor = ResourceManager::GetRenderTarget(m_SceneColor);
		CORE_ASSERT(sceneColor, "Hybrid SceneColor is invalid");
		sceneColor->Resize(width, height);

		RenderTargetTexture* sceneDepth = ResourceManager::GetRenderTarget(m_SceneDepth);
		CORE_ASSERT(sceneDepth, "Hybrid SceneDepth is invalid");
		sceneDepth->Resize(width, height);

		RenderTargetTexture* compositeOutput = ResourceManager::GetRenderTarget(m_CompositeOutput);
		CORE_ASSERT(compositeOutput, "Hybrid CompositeOutput is invalid");
		compositeOutput->Resize(width, height);
	}

	bool HybridDeferredSceneRenderer::IsRegistered(RenderObjectID renderObjectID)
	{
		return m_RenderScene && m_RenderScene->IsRegistered(renderObjectID);
	}

	bool HybridDeferredSceneRenderer::RegisterMesh(
		RenderObjectID renderObjectID,
		const Ref<Mesh>& mesh,
		const Ref<MaterialTable>& materialTable,
		const glm::mat4& transform,
		int32_t submeshIndex)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		return m_RenderScene->RegisterMesh(renderObjectID, mesh, materialTable, transform, submeshIndex);
	}

	bool HybridDeferredSceneRenderer::UnregisterMesh(RenderObjectID renderObjectID)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		return m_RenderScene->UnregisterMesh(renderObjectID);
	}

	void HybridDeferredSceneRenderer::UpdateMeshTransform(RenderObjectID renderObjectID, const glm::mat4& transform)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		m_RenderScene->UpdateMeshTransform(renderObjectID, transform);
	}

	bool HybridDeferredSceneRenderer::UpdateMeshMaterials(RenderObjectID renderObjectID, const Ref<MaterialTable>& materialTable)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		return m_RenderScene->UpdateMeshMaterials(renderObjectID, materialTable);
	}

	void HybridDeferredSceneRenderer::OnMaterialAssetChanged(const Ref<MaterialAsset>& materialAsset)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		m_RenderScene->UpdateMaterialProxy(materialAsset);
	}

	void HybridDeferredSceneRenderer::SetSkyLight(
		const Ref<EnvironmentMap>& environment,
		float intensity,
		uint32_t sampleLOD)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		m_RenderScene->SetSkyLight(environment, intensity, sampleLOD);
	}

	void HybridDeferredSceneRenderer::SetDirectionalLights(std::span<const DirectionalLight> directionalLights)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		m_RenderScene->SetDirectionalLights(directionalLights);
	}

	void HybridDeferredSceneRenderer::UpdateCameraBuffer()
	{
		CameraUB cameraData;
		cameraData.ViewProjection =
			m_SceneRendererCamera.Camera.GetProjection() * m_SceneRendererCamera.ViewMatrix;
		cameraData.InverseViewProjection = glm::inverse(cameraData.ViewProjection);
		cameraData.CameraPosition = glm::vec4(m_SceneRendererCamera.ViewPosition, 1.0f);
		cameraData.Presentation.x = m_SceneRendererCamera.Camera.GetExposure();

		const uint32_t frameIndex = Renderer::GetCurrentFrameIndex();
		m_CameraBufferSet->Get(frameIndex)->SetData(&cameraData, sizeof(cameraData), 0);
	}

	void HybridDeferredSceneRenderer::UpdateLightingBuffer()
	{
		HybridLightingUB lightingData;
		const SkyLightProxy& skyLight = m_RenderScene->GetSkyLight();
		lightingData.SkyLightParameters = glm::vec4(skyLight.Intensity, skyLight.SampleLOD, 0.0f, 0.0f);
		lightingData.DirectionalLightParameters.x = m_RenderScene->GetDirectionalLightCount();
		lightingData.DirectionalLightParameters.y = m_DebugVisualizeCascades ? 1u : 0u;

		const auto& directionalLights = m_RenderScene->GetDirectionalLights();
		for (uint32_t lightIndex = 0; lightIndex < m_RenderScene->GetDirectionalLightCount(); ++lightIndex)
		{
			const DirectionalLightProxy& light = directionalLights[lightIndex];
			lightingData.DirectionalLights[lightIndex].DirectionAndIntensity =
				glm::vec4(light.Direction, light.Intensity);
			lightingData.DirectionalLights[lightIndex].Radiance = glm::vec4(light.Radiance, 0.0f);
		}

		const uint32_t frameIndex = Renderer::GetCurrentFrameIndex();
		m_LightingBufferSet->Get(frameIndex)->SetData(&lightingData, sizeof(lightingData), 0);
	}

	void HybridDeferredSceneRenderer::UpdateShadowBuffer()
	{
		ShadowUB shadowData;
		for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
		{
			shadowData.CascadeViewProjection[cascadeIndex] = m_ShadowCascades[cascadeIndex].ViewProjection;
			shadowData.CascadeSplitDepths[cascadeIndex] = m_ShadowCascades[cascadeIndex].SplitDepth;
			shadowData.CascadeDepthRange[cascadeIndex] = m_ShadowCascades[cascadeIndex].DepthRange;
		}

		const uint32_t frameIndex = Renderer::GetCurrentFrameIndex();
		m_ShadowBufferSet->Get(frameIndex)->SetData(&shadowData, sizeof(shadowData), 0);
	}

	void HybridDeferredSceneRenderer::UpdateMaterialBuffer()
	{
		const std::vector<MaterialProxy>& materialProxies = m_RenderScene->GetMaterialProxies();
		std::vector<GPUMaterialData> materialData;
		materialData.reserve(std::max(materialProxies.size(), size_t{ 1 }));
		for (const MaterialProxy& materialProxy : materialProxies)
		{
			materialData.push_back(materialProxy.GPUData);
		}
		if (materialData.empty())
		{
			materialData.emplace_back();
		}

		const uint32_t uploadSize = static_cast<uint32_t>(materialData.size() * sizeof(GPUMaterialData));
		for (uint32_t frameIndex = 0; frameIndex < ResourceManager::GetFramesInFlight(); ++frameIndex)
		{
			m_MaterialBufferSet->Get(frameIndex)->SetData(materialData.data(), uploadSize, 0);
		}
	}

	void HybridDeferredSceneRenderer::UpdateTextureTable()
	{
		const GlobalTextureRegistry& textureRegistry = m_RenderScene->GetTextureRegistry();
		if (m_TextureRegistryRevision == textureRegistry.GetRevision())
		{
			return;
		}

		std::vector<Handle<ImageView>> imageViews;
		const std::span<const Handle<Texture2D>> textures = textureRegistry.GetTextureHandles();
		imageViews.reserve(textures.size());
		for (Handle<Texture2D> textureHandle : textures)
		{
			Texture2D* texture = ResourceManager::GetTexture2D(textureHandle);
			CORE_ASSERT(texture, "Hybrid material texture table contains an invalid Texture2D");
			imageViews.push_back(texture->GetImageView());
		}

		Texture2D* fallbackTexture = ResourceManager::GetTexture2D(RendererResources::GetWhiteTexture());
		BindGroup* geometryBindGroup = ResourceManager::GetBindGroup(m_GeometryBindGroup);
		CORE_ASSERT(fallbackTexture && geometryBindGroup, "Invalid Hybrid material fallback resources");
		geometryBindGroup->SetImageViewArray(
			imageViews,
			fallbackTexture->GetImageView(),
			HybridTextureBinding);
		for (auto group : { m_MaskedPreDepthBindGroup, m_MaskedShadowBindGroup })
		{
			ResourceManager::GetBindGroup(group)->SetImageViewArray(imageViews, fallbackTexture->GetImageView(), HybridTextureBinding);
		}
		m_TextureRegistryRevision = textureRegistry.GetRevision();
	}

	void HybridDeferredSceneRenderer::UpdateEnvironmentBindings()
	{
		const SkyLightProxy& skyLight = m_RenderScene->GetSkyLight();
		const Handle<TextureCube> radianceHandle = skyLight.RadianceMap.IsValid()
			? skyLight.RadianceMap
			: RendererResources::GetBlackCubeTexture();
		const Handle<TextureCube> irradianceHandle = skyLight.IrradianceMap.IsValid()
			? skyLight.IrradianceMap
			: RendererResources::GetBlackCubeTexture();

		TextureCube* radiance = ResourceManager::GetTextureCube(radianceHandle);
		TextureCube* irradiance = ResourceManager::GetTextureCube(irradianceHandle);
		BindGroup* skyBindGroup = ResourceManager::GetBindGroup(m_SkyBindGroup);
		BindGroup* geometryBindGroup = ResourceManager::GetBindGroup(m_GeometryBindGroup);
		CORE_ASSERT(radiance && irradiance && skyBindGroup && geometryBindGroup,
			"Invalid Hybrid environment resources");

		skyBindGroup->SetImageView(radiance->GetImageView(), HybridRadianceBinding);
		geometryBindGroup->SetImageView(radiance->GetImageView(), HybridRadianceBinding);
		geometryBindGroup->SetImageView(irradiance->GetImageView(), HybridIrradianceBinding);
	}

	void HybridDeferredSceneRenderer::UpdateCompositeBindings()
	{
		// SceneColor's underlying image view is recreated on resize (RenderTargetTexture::Resize
		// -> Invalidate), so this binding is refreshed every frame rather than once at creation.
		RenderTargetTexture* sceneColor = ResourceManager::GetRenderTarget(m_SceneColor);
		BindGroup* compositeBindGroup = ResourceManager::GetBindGroup(m_CompositeBindGroup);
		CORE_ASSERT(sceneColor && compositeBindGroup, "Invalid Hybrid composite resources");

		compositeBindGroup->SetImageView(sceneColor->GetImageView(), CompositeSceneColorBinding);
	}

	void HybridDeferredSceneRenderer::GetSubmittedGeometry(
		bool useGPUCulling, uint32_t view, uint32_t bucket, const RasterDrawRange& range,
		uint32_t& outInstances, uint32_t& outTriangles) const
	{
		if (useGPUCulling && !m_CullStatsCache.empty())
		{
			const uint32_t instanceIndex = view * RasterBucketCount + bucket;
			const uint32_t triangleIndex = m_CullStatsViewCount * RasterBucketCount + instanceIndex;
			outInstances = m_CullStatsCache[instanceIndex];
			outTriangles = m_CullStatsCache[triangleIndex];
			return;
		}
		outInstances = range.Count;
		outTriangles = range.TriangleCount;
	}

	void HybridDeferredSceneRenderer::Render(const SceneRendererCamera& sceneRendererCamera)
	{
		CORE_PROFILE_FUNCTION();

		m_SceneRendererCamera = sceneRendererCamera;
		{
			CORE_PROFILE_SCOPE("UpdateBuffersAndBindings");
			UpdateCameraBuffer();
			UpdateLightingBuffer();
			UpdateMaterialBuffer();
			UpdateTextureTable();
			UpdateEnvironmentBindings();
			UpdateCompositeBindings();
		}
		const uint32_t frameIndex = Renderer::GetCurrentFrameIndex();
		m_RenderScene->BuildDrawStream();
		m_RenderScene->BuildInstanceBuffer(frameIndex);
		m_RenderScene->BuildIndirectArgs(frameIndex);

		// Primary-light-only shadows for now: cascades are a pure function of the
		// current camera and light direction, so they're recomputed every frame
		// rather than cached on a proxy.
		const bool hasShadowCastingLight = m_RenderScene->GetDirectionalLightCount() > 0;
		if (hasShadowCastingLight)
		{
			const glm::mat4 viewProjection = m_SceneRendererCamera.Camera.GetProjection() * m_SceneRendererCamera.ViewMatrix;
			const glm::mat4 inverseViewProjection = glm::inverse(viewProjection);
			m_ShadowCascades = ComputeShadowCascades(
				m_SceneRendererCamera.Near,
				m_SceneRendererCamera.Far,
				inverseViewProjection,
				m_RenderScene->GetDirectionalLights()[0].Direction);
			UpdateShadowBuffer();
		}

		BindGroup* preDepthBindGroup = ResourceManager::GetBindGroup(m_PreDepthBindGroup);
		BindGroup* skyBindGroup = ResourceManager::GetBindGroup(m_SkyBindGroup);
		BindGroup* geometryBindGroup = ResourceManager::GetBindGroup(m_GeometryBindGroup);
		BindGroup* compositeBindGroup = ResourceManager::GetBindGroup(m_CompositeBindGroup);
		CORE_ASSERT(preDepthBindGroup && skyBindGroup && geometryBindGroup && compositeBindGroup, "Invalid Hybrid bind groups");
		preDepthBindGroup->Update(frameIndex);
		ResourceManager::GetBindGroup(m_MaskedPreDepthBindGroup)->Update(frameIndex);
		ResourceManager::GetBindGroup(m_MaskedShadowBindGroup)->Update(frameIndex);
		skyBindGroup->Update(frameIndex);
		geometryBindGroup->Update(frameIndex);
		compositeBindGroup->Update(frameIndex);

		m_RenderGraph.Reset();
		const RGTextureHandle sceneColorRG = m_RenderGraph.ImportRenderTarget(m_SceneColor, "SceneColor");
		const RGTextureHandle sceneDepthRG = m_RenderGraph.ImportRenderTarget(m_SceneDepth, "SceneDepth");
		const RGTextureHandle compositeOutputRG = m_RenderGraph.ImportRenderTarget(m_CompositeOutput, "CompositeOutput");
		std::array<RGTextureHandle, ShadowCascadeCount> shadowMapRG{};
		if (hasShadowCastingLight)
		{
			for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
			{
				shadowMapRG[cascadeIndex] = m_RenderGraph.ImportRenderTarget(m_ShadowMaps[cascadeIndex], "ShadowMap");
			}
		}

		const std::span<const uint32_t> drawStream = m_RenderScene->GetDrawStream();
		const uint64_t vertexBufferAddress = m_RenderScene->GetGeometryPool().GetVertexBufferAddress();
		const uint64_t instanceBufferAddress = m_RenderScene->GetInstanceBufferAddress(frameIndex);
		const Handle<GPUBuffer> indexBuffer = m_RenderScene->GetGeometryPool().GetIndexBuffer();
		const auto drawRanges = m_RenderScene->GetDrawRanges();
		const std::array<Handle<BindGroup>, RasterBucketCount> preDepthBindings{
			m_PreDepthBindGroup, m_PreDepthBindGroup, m_MaskedPreDepthBindGroup, m_MaskedPreDepthBindGroup };
		const std::array<Handle<BindGroup>, RasterBucketCount> shadowBindings{
			Handle<BindGroup>{}, Handle<BindGroup>{}, m_MaskedShadowBindGroup, m_MaskedShadowBindGroup };

		// T6 step 2 (docs/tasks/T6-hybrid-gpu-instance-culling.md): GPU culling
		// replaces T4's CPU args with InstanceCulling's per-view ZeroInstance
		// args and forces indirect submission -- only the GPU-written args can
		// skip individual instances; a DrawStream replay can't.
		const uint32_t instanceCount = m_RenderScene->GetInstanceCount();
		// instanceCount > 0 guards EnsureArgsCapacity/ImportBuffer below: an
		// empty scene never gets an InstanceCull args buffer at all, so GPU
		// culling has nothing valid to import or read as indirect args.
		const bool useGPUCulling = m_UseGPUCulling && instanceCount > 0;
		const bool useIndirect = useGPUCulling || m_UseIndirectSubmission;
		const bool useCompactMode = useGPUCulling && m_UseCompactMode;
		const CullCompactionMode compactionMode = useCompactMode ? CullCompactionMode::Compact : CullCompactionMode::ZeroInstance;
		RGBufferHandle cullArgsRG{};
		RGBufferHandle cullCountRG{};

		if (useGPUCulling)
		{
			std::array<CullView, 1 + ShadowCascadeCount> cullViews{};
			uint32_t cullViewCount = 0;

			const glm::mat4 mainViewProjection = m_SceneRendererCamera.Camera.GetProjection() * m_SceneRendererCamera.ViewMatrix;
			if (!m_FreezeCullingView)
			{
				m_FrozenMainCullView = BuildCullView(mainViewProjection);
			}
			cullViews[cullViewCount++] = m_FrozenMainCullView;

			if (hasShadowCastingLight)
			{
				for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
				{
					cullViews[cullViewCount++] = BuildCullView(m_ShadowCascades[cascadeIndex].ViewProjection,
						m_DebugDisableNearPlaneSkip ? CullView_None : CullView_SkipNearPlane);
				}
			}

			// Stats InstanceCullReadback copied out FrameCount frames ago for
			// this exact frameIndex -- read before EnsureCountCapacity/
			// ClearCounts/Dispatch/CopyCountsToReadback below touch that slot
			// again this frame (see ReadVisibleCounts' contract). Both
			// compaction modes track these the same way, so they're directly
			// comparable -- the "visible counts consistent" acceptance check.
			const std::span<const uint32_t> cullStats = m_InstanceCulling->ReadVisibleCounts(frameIndex, cullViewCount);
			m_CullStatsCache.assign(cullStats.begin(), cullStats.end());
			m_CullStatsViewCount = cullViewCount;

			m_InstanceCulling->EnsureArgsCapacity(frameIndex, cullViewCount, instanceCount);
			m_InstanceCulling->EnsureCountCapacity(frameIndex, cullViewCount);
			m_InstanceCulling->UploadViews(frameIndex, std::span<const CullView>(cullViews.data(), cullViewCount));

			const Handle<GPUBuffer> cullArgsBuffer = m_InstanceCulling->GetArgsBuffer(frameIndex);
			cullArgsRG = m_RenderGraph.ImportBuffer(cullArgsBuffer, "InstanceCullArgs", RGAccessState{});
			const Handle<GPUBuffer> cullCountBuffer = m_InstanceCulling->GetCountBuffer(frameIndex);
			cullCountRG = m_RenderGraph.ImportBuffer(cullCountBuffer, "InstanceCullCount", RGAccessState{});

			m_RenderGraph.AddComputePass(
				"CullClear",
				[cullCountRG](RenderGraphBuilder& builder)
				{
					builder.WriteTransfer(cullCountRG);
				},
				[this, frameIndex, cullViewCount](ComputeCommandList& compute)
				{
					m_InstanceCulling->ClearCounts(compute, frameIndex, cullViewCount);
				});

			m_RenderGraph.AddComputePass(
				"InstanceCull",
				[cullArgsRG, cullCountRG](RenderGraphBuilder& builder)
				{
					builder.WriteBuffer(cullArgsRG, ShaderStage::Compute);
					builder.ReadWriteBuffer(cullCountRG, ShaderStage::Compute);
				},
				[this, frameIndex, instanceBufferAddress, instanceCount, cullViewCount, compactionMode, drawRanges](ComputeCommandList& compute)
				{
					m_InstanceCulling->Dispatch(compute, frameIndex, instanceBufferAddress, instanceCount, cullViewCount, compactionMode, drawRanges);
				});

			m_RenderGraph.AddComputePass(
				"InstanceCullReadback",
				[cullCountRG](RenderGraphBuilder& builder)
				{
					builder.ReadTransfer(cullCountRG);
				},
				[this, frameIndex, cullViewCount](ComputeCommandList& compute)
				{
					m_InstanceCulling->CopyCountsToReadback(compute, frameIndex, cullViewCount);
				});
		}

		const Handle<GPUBuffer> indirectBufferArgs = useGPUCulling
			? m_InstanceCulling->GetArgsBuffer(frameIndex)
			: m_RenderScene->GetIndirectArgsBuffer(frameIndex);
		const Handle<GPUBuffer> cullCountBuffer = useGPUCulling ? m_InstanceCulling->GetCountBuffer(frameIndex) : Handle<GPUBuffer>{};
		// Main camera is always view 0 in InstanceCulling's per-view args
		// layout (see cullViews above); PreDepth and Forward both use it.
		const uint64_t mainViewByteBase = useGPUCulling ? InstanceCulling::GetViewByteOffset(0, instanceCount) : 0;

		m_RenderGraph.AddGraphicsPass(
			"PreDepth",
			[sceneDepthRG, cullArgsRG, cullCountRG, useGPUCulling, useCompactMode](RenderGraphBuilder& builder)
			{
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::CLEAR, STORE_OP::STORE);
				if (useGPUCulling)
				{
					builder.ReadIndirectArgs(cullArgsRG);
					if (useCompactMode)
					{
						builder.ReadIndirectArgs(cullCountRG);
					}
				}
			},
			[this, drawStream, vertexBufferAddress, instanceBufferAddress, indexBuffer, useIndirect, indirectBufferArgs, drawRanges, preDepthBindings, mainViewByteBase, useCompactMode, cullCountBuffer, useGPUCulling](GraphicsCommandList& graphics)
			{
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					const auto& range = drawRanges[bucket];
					graphics.SetMaskedDrawStatistics(bucket >= GetRasterBucketIndex(true, false));
					uint32_t visibleInstances, visibleTriangles;
					GetSubmittedGeometry(useGPUCulling, 0, bucket, range, visibleInstances, visibleTriangles);
					graphics.RecordSubmittedGeometry(visibleInstances, visibleTriangles);
					RenderPreDepthPass(graphics,
						PreDepthPassResources{ m_PreDepthBucketPipelines[bucket], preDepthBindings[bucket] },
						PreDepthPassParameters{ drawStream, range.Count, vertexBufferAddress, instanceBufferAddress,
							indexBuffer, useIndirect, indirectBufferArgs, range.Count,
							mainViewByteBase + uint64_t(range.FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							useCompactMode, cullCountBuffer, InstanceCulling::GetCountByteOffset(0, bucket) });
				}
			});

		// Each cascade targets a different RenderTargetTexture, so (unlike Sky and
		// Forward) they cannot share one Dynamic Rendering scope; each is its own
		// graph pass. They don't depend on each other, so Compile() keeps them in
		// this registration order without needing an explicit ordering hint.
		if (hasShadowCastingLight)
		{
			for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
			{
				const RGTextureHandle shadowMap = shadowMapRG[cascadeIndex];
				const ShadowCascadeData cascade = m_ShadowCascades[cascadeIndex];
				// Cascade cullViewIndex: index 0 is the main camera (see
				// cullViews above), so cascade N is view 1+N.
				const uint64_t cascadeViewByteBase = useGPUCulling ? InstanceCulling::GetViewByteOffset(1 + cascadeIndex, instanceCount) : 0;
				// Indexed so each cascade is a distinguishable pass identity (by name)
				// instead of every cascade colliding under the literal name "Shadow".
				const std::string passName = fmt::format("Shadow[{}]", cascadeIndex);
				m_RenderGraph.AddGraphicsPass(
					passName.c_str(),
					[shadowMap, cullArgsRG, cullCountRG, useGPUCulling, useCompactMode](RenderGraphBuilder& builder)
					{
						builder.WriteDepthAttachment(shadowMap, LOAD_OP::CLEAR, STORE_OP::STORE);
						if (useGPUCulling)
						{
							builder.ReadIndirectArgs(cullArgsRG);
							if (useCompactMode)
							{
								builder.ReadIndirectArgs(cullCountRG);
							}
						}
					},
					[this, drawStream, vertexBufferAddress, instanceBufferAddress, indexBuffer, useIndirect, indirectBufferArgs, drawRanges, cascade, shadowBindings, cascadeViewByteBase, cascadeIndex, useCompactMode, cullCountBuffer, useGPUCulling](GraphicsCommandList& graphics)
					{
						for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
						{
							const auto& range = drawRanges[bucket];
							graphics.SetMaskedDrawStatistics(bucket >= GetRasterBucketIndex(true, false));
							uint32_t visibleInstances, visibleTriangles;
							GetSubmittedGeometry(useGPUCulling, 1 + cascadeIndex, bucket, range, visibleInstances, visibleTriangles);
							graphics.RecordSubmittedGeometry(visibleInstances, visibleTriangles);
							RenderShadowPass(graphics,
								ShadowPassResources{ m_ShadowBucketPipelines[bucket], shadowBindings[bucket] },
								ShadowPassParameters{ drawStream, range.Count, vertexBufferAddress, instanceBufferAddress,
									indexBuffer, useIndirect, indirectBufferArgs, range.Count,
									cascadeViewByteBase + uint64_t(range.FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
									useCompactMode, cullCountBuffer, InstanceCulling::GetCountByteOffset(1 + cascadeIndex, bucket) }, cascade);
						}
					});
			}
		}

		// Sky and Forward are separate logical passes, registered as separate
		// graph passes here -- they declare the same SceneColor/SceneDepth
		// attachment set, so RenderGraph::Compile() detects that consecutive,
		// identical-attachment run and Execute() folds them into one Dynamic
		// Rendering scope automatically (see RenderGraph.md). There is no
		// dependency between them that requires a scope boundary.
		m_RenderGraph.AddGraphicsPass(
			"Sky",
			[sceneColorRG, sceneDepthRG](RenderGraphBuilder& builder)
			{
				builder.WriteColorAttachment(sceneColorRG, LOAD_OP::CLEAR, STORE_OP::STORE);
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::LOAD, STORE_OP::STORE);
			},
			[this](GraphicsCommandList& graphics)
			{
				RenderSkyPass(graphics, SkyPassResources{ m_SkyPipeline, m_SkyBindGroup });
			});

		m_RenderGraph.AddGraphicsPass(
			"ForwardGeometry",
			[sceneColorRG, sceneDepthRG, shadowMapRG, hasShadowCastingLight, cullArgsRG, cullCountRG, useGPUCulling, useCompactMode](RenderGraphBuilder& builder)
			{
				builder.WriteColorAttachment(sceneColorRG, LOAD_OP::LOAD, STORE_OP::STORE);
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::LOAD, STORE_OP::STORE);
				if (hasShadowCastingLight)
				{
					for (RGTextureHandle shadowMap : shadowMapRG)
					{
						builder.ReadTexture(shadowMap, ShaderStage::Fragment);
					}
				}
				if (useGPUCulling)
				{
					builder.ReadIndirectArgs(cullArgsRG);
					if (useCompactMode)
					{
						builder.ReadIndirectArgs(cullCountRG);
					}
				}
			},
			[this, drawStream, vertexBufferAddress, instanceBufferAddress, indexBuffer, useIndirect, indirectBufferArgs, drawRanges, mainViewByteBase, useCompactMode, cullCountBuffer, useGPUCulling](GraphicsCommandList& graphics)
			{
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					const auto& range = drawRanges[bucket];
					graphics.SetMaskedDrawStatistics(bucket >= GetRasterBucketIndex(true, false));
					uint32_t visibleInstances, visibleTriangles;
					GetSubmittedGeometry(useGPUCulling, 0, bucket, range, visibleInstances, visibleTriangles);
					graphics.RecordSubmittedGeometry(visibleInstances, visibleTriangles);
					RenderForwardPass(graphics,
						ForwardPassResources{ m_ForwardBucketPipelines[bucket], m_GeometryBindGroup },
						ForwardPassParameters{ drawStream, range.Count, vertexBufferAddress, instanceBufferAddress,
							indexBuffer, useIndirect, indirectBufferArgs, range.Count,
							mainViewByteBase + uint64_t(range.FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							useCompactMode, cullCountBuffer, InstanceCulling::GetCountByteOffset(0, bucket) });
				}
			});

		// Reads SceneColor and writes the LDR CompositeOutput that
		// GetFinalPassImage() exposes.
		m_RenderGraph.AddGraphicsPass(
			"Composite",
			[sceneColorRG, compositeOutputRG](RenderGraphBuilder& builder)
			{
				builder.ReadTexture(sceneColorRG, ShaderStage::Fragment);
				builder.WriteColorAttachment(compositeOutputRG, LOAD_OP::DONT_CARE, STORE_OP::STORE);
			},
			[this](GraphicsCommandList& graphics)
			{
				RenderCompositePass(
					graphics,
					CompositePassResources{ m_CompositePipeline, m_CompositeBindGroup },
					CompositePassParameters{ m_SceneRendererCamera.Camera.GetExposure() });
			});

		m_RenderGraph.Compile();

		CommandBuffer* commandBuffer = Renderer::GetMainCommandBuffer(m_Specification.SwapChainTarget);
		CORE_ASSERT(commandBuffer, "Invalid Hybrid main command buffer");
		{
			CORE_PROFILE_SCOPE("GraphExecute");
			commandBuffer->BeginRenderThread();
			m_RenderGraph.Execute(*commandBuffer, frameIndex, &Renderer::GetFrameStatistics());
			commandBuffer->EndRenderThread();
		}
		{
			// SubmitRenderThread's vkWaitForFences blocks here until the GPU
			// finishes this frame-in-flight slot's previous use -- isolated in
			// its own scope specifically to confirm whether that wait is what
			// dominates Render()'s total time.
			CORE_PROFILE_SCOPE("SubmitRenderThread");
			commandBuffer->SubmitRenderThread();
		}
	}

	void HybridDeferredSceneRenderer::OnImGuiRender()
	{
		ImGui::Begin("Renderer");
		{
			// T6 step 2: GPU culling forces indirect submission (see Render()),
			// so the Direct/Indirect combo below only matters when it's off.
			// T6 step 4: the benchmark sweeps this (and Compaction/Freeze)
			// itself, through SetGPUCulling/SetCompactMode -- disabled rather
			// than hidden during a run so its own last-applied value stays
			// visible instead of looking stale.
			ImGui::BeginDisabled(m_SubmissionLockedForBenchmark);
			ImGui::Checkbox("GPU Culling", &m_UseGPUCulling);
			if (m_UseGPUCulling)
			{
				ImGui::Checkbox("Freeze culling view", &m_FreezeCullingView);
				// Debug-only acceptance check for the "holes in shadows without
				// the near-plane fix" known risk -- see m_DebugDisableNearPlaneSkip.
				// Expect visible shadow holes near the camera while this is on.
				ImGui::Checkbox("Debug: disable shadow near-plane skip", &m_DebugDisableNearPlaneSkip);
				// T6 step 3: Compact allocates slots atomically (consumed via
				// DrawIndexedIndirectCount) instead of every instance writing
				// a fixed slot -- see docs/tasks/T6-..., "Known risks" on the
				// draw-order flicker this can introduce; ZeroInstance is the
				// deterministic reference to compare against.
				static const char* compactionModes[] = { "ZeroInstance", "Compact" };
				int compactionMode = m_UseCompactMode ? 1 : 0;
				if (ImGui::Combo("Compaction", &compactionMode, compactionModes, 2))
				{
					m_UseCompactMode = (compactionMode == 1);
				}
				ImGui::Text("Submission: Indirect (GPU culling)");
			}
			else
			{
				static const char* submissionModes[] = { "Direct (DrawStream)", "Indirect" };
				int submissionMode = m_UseIndirectSubmission ? 1 : 0;
				if (m_SubmissionLockedForBenchmark)
				{
					ImGui::Text("Submission: %s (benchmark)", submissionModes[submissionMode]);
				}
				else if (ImGui::Combo("Submission", &submissionMode, submissionModes, 2))
				{
					m_UseIndirectSubmission = (submissionMode == 1);
				}
			}
			ImGui::EndDisabled();

			// Debug-only: colors the final image by which shadow cascade
			// EvaluateShadow actually sampled (see CascadeDebugColor in
			// ForwardPBR.glsl) -- independent of GPU culling, so left outside
			// the BeginDisabled/if(m_UseGPUCulling) block above.
			ImGui::Checkbox("Debug: visualize shadow cascades", &m_DebugVisualizeCascades);
			if (ImGui::TreeNode("Shadow cascades (debug view)"))
			{
				for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
				{
					RenderTargetTexture* shadowMap = ResourceManager::GetRenderTarget(m_ShadowMaps[cascadeIndex]);
					ImTextureID textureID = shadowMap ? ui::GetTextureID(shadowMap->GetImageView()) : nullptr;
					if (textureID)
					{
						ImGui::Text("Cascade %u", cascadeIndex);
						ImGui::Image(textureID, ImVec2(160.0f, 160.0f));
						ImGui::SameLine();
					}
				}
				ImGui::NewLine();
				ImGui::TreePop();
			}

			// Visible instance/triangle counts from InstanceCulling::
			// ReadVisibleCounts (see Render()) -- both compaction modes track
			// these the same way, so switching the combo above and comparing
			// these numbers is the "visible counts consistent" acceptance
			// check. Shown whenever GPU culling has produced a readback, even
			// mid-benchmark, since that's exactly what the T6 step 4 write-up
			// (docs/benchmarks/week2-instance-culling.md) reads off this panel.
			if (m_UseGPUCulling && !m_CullStatsCache.empty())
			{
				const uint32_t totalInstances = m_RenderScene ? m_RenderScene->GetInstanceCount() : 0u;
				const uint32_t totalTriangles = m_RenderScene ? m_RenderScene->GetTotalTriangleCount() : 0u;
				const uint32_t triangleBase = m_CullStatsViewCount * RasterBucketCount;
				const uint32_t mainVisible = m_CullStatsCache[0] + m_CullStatsCache[1] + m_CullStatsCache[2] + m_CullStatsCache[3];
				const uint32_t mainVisibleTriangles = m_CullStatsCache[triangleBase] + m_CullStatsCache[triangleBase + 1]
					+ m_CullStatsCache[triangleBase + 2] + m_CullStatsCache[triangleBase + 3];
				ImGui::Text("Visible instances (main view): %u / %u", mainVisible, totalInstances);
				ImGui::Text("Visible triangles (main view): %u / %u", mainVisibleTriangles, totalTriangles);
				for (uint32_t view = 1; view < m_CullStatsViewCount; ++view)
				{
					const uint32_t base = view * RasterBucketCount;
					const uint32_t visible = m_CullStatsCache[base] + m_CullStatsCache[base + 1]
						+ m_CullStatsCache[base + 2] + m_CullStatsCache[base + 3];
					const uint32_t visibleTriangles = m_CullStatsCache[triangleBase + base] + m_CullStatsCache[triangleBase + base + 1]
						+ m_CullStatsCache[triangleBase + base + 2] + m_CullStatsCache[triangleBase + base + 3];
					ImGui::Text("Visible instances (cascade %u): %u / %u", view - 1, visible, totalInstances);
					ImGui::Text("Visible triangles (cascade %u): %u / %u", view - 1, visibleTriangles, totalTriangles);
				}
			}
		}
		if (ui::PropertyGridHeader("Statistics", true))
		{
			ImGui::TextUnformatted("Active renderer: Hybrid");
			ImGui::Text("Mesh instances: %zu",
				m_RenderScene ? m_RenderScene->GetRasterMeshInstances().size() : size_t{ 0 });
			ImGui::Text("Triangles: %u",
				m_RenderScene ? m_RenderScene->GetTotalTriangleCount() : 0u);
			if (m_RenderScene)
			{
				const GeometryPool::Stats poolStats = m_RenderScene->GetGeometryPool().GetStats();
				ImGui::Text("Geometry pool vertices: %s / %s",
					utils::BytesToString(poolStats.UsedVertexBytes).c_str(),
					utils::BytesToString(poolStats.CapacityVertexBytes).c_str());
				ImGui::Text("Geometry pool indices: %s / %s",
					utils::BytesToString(poolStats.UsedIndexBytes).c_str(),
					utils::BytesToString(poolStats.CapacityIndexBytes).c_str());
			}
			ImGui::Text("Application average %.3f ms/frame (%.1f FPS)",
				1000.0f / ImGui::GetIO().Framerate,
				ImGui::GetIO().Framerate);

			const GPUMemoryStats memoryStats = ResourceAllocator::GetStats();
			const std::string used = utils::BytesToString(memoryStats.Used);
			const std::string free = utils::BytesToString(memoryStats.Free);
			ImGui::Text("Used VRAM: %s", used.c_str());
			ImGui::Text("Free VRAM: %s", free.c_str());
			ui::EndTreeNode();
		}

		if (CommandBuffer* commandBuffer = Renderer::GetMainCommandBuffer(m_Specification.SwapChainTarget))
		{
			m_RenderGraph.OnImGuiRender(*commandBuffer);
		}

		ImGui::End();
	}

	std::span<const RGPassTiming> HybridDeferredSceneRenderer::GetLastFramePassTimings() const
	{
		CommandBuffer* commandBuffer = Renderer::GetMainCommandBuffer(m_Specification.SwapChainTarget);
		return commandBuffer ? m_RenderGraph.GetPassTimings(*commandBuffer) : std::span<const RGPassTiming>{};
	}

	Handle<ImageView> HybridDeferredSceneRenderer::GetFinalPassImage() const
	{
		RenderTargetTexture* compositeOutput = ResourceManager::GetRenderTarget(m_CompositeOutput);
		return compositeOutput ? compositeOutput->GetImageView() : Handle<ImageView>{};
	}
}
