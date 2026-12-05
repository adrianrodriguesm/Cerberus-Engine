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
#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <cfloat>
#include <limits>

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

		// CPU-side copy of Common/CullView.glsl's IsSphereOutsideFrustum, used
		// only to color the "Debug: visualize culling" AABBs; not a
		// correctness check against the GPU's own output.
		bool IsSphereOutsideFrustum(const glm::vec4& sphere, const CullView& view)
		{
			for (uint32_t planeIndex = 0; planeIndex < 6; ++planeIndex)
			{
				if (planeIndex == 4 && (view.Flags & CullView_SkipNearPlane) != 0u)
				{
					continue;
				}

				const glm::vec4& plane = view.FrustumPlanes[planeIndex];
				const float distance = glm::dot(glm::vec3(plane), glm::vec3(sphere)) + plane.w;
				if (distance < -sphere.w)
				{
					return true;
				}
			}
			return false;
		}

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
			&& !shaderLibrary.Contains("PreDepth") && !shaderLibrary.Contains("Shadow") && !shaderLibrary.Contains("Composite")
			&& !shaderLibrary.Contains("HZBDebug") && !shaderLibrary.Contains("HZBRejectDebug"),
			"Forward/Hybrid shaders are already owned by another renderer");

		// Reuses the Forward shader programs verbatim. Forward and Hybrid are
		// never alive at the same time (EditorLayer::RecreateSceneRenderer
		// fully tears down the inactive renderer first), so there is no name clash.
		ShaderSpecification compositeShaderSpecification;
		compositeShaderSpecification.Name = "Composite";
		compositeShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Composite/Composite.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Composite/Composite.frag" }
		};
		shaderLibrary.Load(compositeShaderSpecification, true);

		// "Debug: HZB" view (AddHZBDebugPass) -- reuses Composite's fullscreen
		// triangle vertex shader (no uniforms), own fragment shader.
		ShaderSpecification hzbDebugShaderSpecification;
		hzbDebugShaderSpecification.Name = "HZBDebug";
		hzbDebugShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Composite/Composite.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Debug/HZBDebug.frag" }
		};
		shaderLibrary.Load(hzbDebugShaderSpecification, true);

		// "Debug: visualize dropped-by-HZB meshlets" overlay -- reuses
		// PreDepth's vertex shader unchanged (same vertex pulling/meshlet
		// resolution), own fragment shader.
		ShaderSpecification hzbRejectDebugShaderSpecification;
		hzbRejectDebugShaderSpecification.Name = "HZBRejectDebug";
		hzbRejectDebugShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/PreDepth/PreDepth.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Debug/HZBRejectDebug.frag" }
		};
		shaderLibrary.Load(hzbRejectDebugShaderSpecification, true);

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

		// For the "Debug: visualize culling" line draw.
		ShaderSpecification debugLineShaderSpecification;
		debugLineShaderSpecification.Name = "DebugLine";
		debugLineShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Debug/DebugLine.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Debug/DebugLine.frag" }
		};
		shaderLibrary.Load(debugLineShaderSpecification, true);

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
		// HZBBuilder samples SceneDepth for its mip 0 reduction.
		depthTarget.ShaderResource = true;
		m_SceneDepth = ResourceManager::CreateRenderTarget(depthTarget);

		RenderTargetProperties compositeTarget;
		compositeTarget.DebugName = "Hybrid Composite";
		compositeTarget.Format = ImageFormat::RGBA;
		compositeTarget.Width = m_ViewportResolution.x;
		compositeTarget.Height = m_ViewportResolution.y;
		compositeTarget.Resizable = true;
		compositeTarget.ShaderResource = true;
		// Lets the editor's screenshot capture (ScreenshotCapture.cpp) read
		// this image back via Renderer/RHI/ImageReadback.h --
		// ImageUsage::Attachment doesn't add VK_IMAGE_USAGE_TRANSFER_SRC_BIT
		// by default (see ImageFlags::TRANSFER_SOURCE_COMPATIBLE).
		compositeTarget.TransferSource = true;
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
		// scene's GeometryPool instead. Pipeline.cpp already handles an empty
		// Layout correctly.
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
		// scene's GeometryPool instead. Pipeline.cpp already handles an empty
		// Layout correctly.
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
		// the scene's GeometryPool instead. Pipeline.cpp already handles an
		// empty Layout correctly.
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

		PipelineSpecification hzbDebugPipelineSpecification;
		hzbDebugPipelineSpecification.DebugName = "Hybrid HZB Debug";
		hzbDebugPipelineSpecification.Shader = shaderLibrary.Get("HZBDebug");
		hzbDebugPipelineSpecification.ColorAttachments = { { ImageFormat::RGBA, BlendMode::OneZero, false } };
		hzbDebugPipelineSpecification.CullMode = CullMode::None;
		hzbDebugPipelineSpecification.DepthTest = false;
		hzbDebugPipelineSpecification.DepthWrite = false;
		m_HZBDebugPipeline = ResourceManager::CreateGraphicsPipeline(hzbDebugPipelineSpecification);

		BindGroupLayout::BindGroupLayoutInfo hzbDebugLayout;
		hzbDebugLayout.Set = 0;
		hzbDebugLayout.ImageStorages = { ImageBinding("HZB", 0, 1, VK_SHADER_STAGE_FRAGMENT_BIT) };
		m_HZBDebugBindGroupLayout = ResourceManager::CreateBindGroupLayout(hzbDebugLayout);
		m_HZBDebugBindGroup = ResourceManager::CreateBindGroup({ m_HZBDebugBindGroupLayout, DescriptorAllocationLifetime::Persistent });

		// For the "Debug: visualize culling" line draw. Drawn into the same
		// Dynamic Rendering scope as Sky/ForwardGeometry (writes SceneColor
		// with LOAD_OP::LOAD, see Render()'s "DebugLines" pass), hence the
		// same attachment formats/depth test as Geometry -- lines respect
		// existing depth instead of drawing through geometry.
		PipelineSpecification debugLinePipelineSpecification;
		debugLinePipelineSpecification.DebugName = "Hybrid Debug Lines";
		debugLinePipelineSpecification.Shader = shaderLibrary.Get("DebugLine");
		debugLinePipelineSpecification.ColorAttachments = { { ImageFormat::RGBA16F, BlendMode::OneZero, false } };
		debugLinePipelineSpecification.DepthAttachmentFormat = ImageFormat::DEPTH32F;
		debugLinePipelineSpecification.Topology = PrimitiveTopology::Lines;
		debugLinePipelineSpecification.CullMode = CullMode::None;
		debugLinePipelineSpecification.DepthTest = true;
		debugLinePipelineSpecification.DepthWrite = false;
		debugLinePipelineSpecification.DepthOperator = DepthCompareOperator::LessOrEqual;
		m_DebugLinePipeline = ResourceManager::CreateGraphicsPipeline(debugLinePipelineSpecification);

		// "Debug: visualize dropped-by-HZB meshlets" overlay (T8 step 3) --
		// drawn into the same scope as Sky/ForwardGeometry/DebugLines
		// (writes SceneColor with LOAD_OP::LOAD, see Render()'s
		// "HZBRejectDebugOverlay" pass). Depth-tested LessOrEqual against
		// the real SceneDepth but never writes it, and blends translucently
		// instead of replacing color, so it can never affect the real
		// culling/HZB/shadow pipeline or occlude real geometry drawn after
		// it -- see HZBRejectDebug.frag's comment.
		PipelineSpecification hzbRejectDebugPipelineSpecification;
		hzbRejectDebugPipelineSpecification.DebugName = "Hybrid HZB Reject Debug";
		hzbRejectDebugPipelineSpecification.Shader = shaderLibrary.Get("HZBRejectDebug");
		hzbRejectDebugPipelineSpecification.ColorAttachments = { { ImageFormat::RGBA16F, BlendMode::SrcAlphaOneMinusSrcAlpha, true } };
		hzbRejectDebugPipelineSpecification.DepthAttachmentFormat = ImageFormat::DEPTH32F;
		hzbRejectDebugPipelineSpecification.CullMode = CullMode::Back;
		hzbRejectDebugPipelineSpecification.DepthTest = true;
		hzbRejectDebugPipelineSpecification.DepthWrite = false;
		hzbRejectDebugPipelineSpecification.DepthOperator = DepthCompareOperator::LessOrEqual;
		m_HZBRejectDebugPipeline = ResourceManager::CreateGraphicsPipeline(hzbRejectDebugPipelineSpecification);

		BindGroupLayout::BindGroupLayoutInfo debugLineLayout;
		debugLineLayout.Set = 0;
		debugLineLayout.UniformBuffers = {
			BufferBinding("CameraData", HybridCameraBinding, VK_SHADER_STAGE_ALL)
		};
		m_DebugLineBindGroupLayout = ResourceManager::CreateBindGroupLayout(debugLineLayout);
		m_DebugLineBindGroup = ResourceManager::CreateBindGroup({ m_DebugLineBindGroupLayout, DescriptorAllocationLifetime::Persistent });
		// SetUniformBuffer(m_CameraBufferSet, ...) happens below, once
		// m_CameraBufferSet actually exists -- same reason preDepthBindGroup's
		// own SetUniformBuffer call is down there instead of up here.

		m_DebugLineRenderer = CreateScope<DebugLineRenderer>();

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
		ResourceManager::GetBindGroup(m_DebugLineBindGroup)->SetUniformBuffer(m_CameraBufferSet, HybridCameraBinding);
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

		// Owns its own compute pipeline + per-frame CullView/args buffers,
		// independent of every other raster resource above.
		m_InstanceCulling = CreateScope<InstanceCulling>();

		// Sized from SceneDepth above, so must be created after it.
		m_HZBBuilder = CreateScope<HZBBuilder>();
		RenderTargetTexture* sceneDepthForHZB = ResourceManager::GetRenderTarget(m_SceneDepth);
		CORE_ASSERT(sceneDepthForHZB, "Invalid Hybrid SceneDepth");
		m_HZBBuilder->Resize(sceneDepthForHZB->GetImageView(), m_ViewportResolution.x, m_ViewportResolution.y);
		m_InstanceCulling->SetHZBView(m_HZBBuilder->GetFullChainSampledView());
	}

	void HybridDeferredSceneRenderer::DestroyRasterResources()
	{
		m_InstanceCulling.reset();
		m_HZBBuilder.reset();
		m_DebugLineRenderer.reset();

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
		if (m_DebugLineBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_DebugLineBindGroup);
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
		if (m_DebugLineBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_DebugLineBindGroupLayout);
		}
		if (m_HZBDebugBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_HZBDebugBindGroupLayout);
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
		if (m_DebugLinePipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_DebugLinePipeline);
		}
		if (m_HZBDebugPipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_HZBDebugPipeline);
		}
		if (m_HZBRejectDebugPipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_HZBRejectDebugPipeline);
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
		m_DebugLineBindGroup = {};
		m_HZBDebugBindGroup = {};
		m_GeometryBindGroupLayout = {};
		m_SkyBindGroupLayout = {};
		m_PreDepthBindGroupLayout = {};
		m_CompositeBindGroupLayout = {};
		m_DebugLineBindGroupLayout = {};
		m_HZBDebugBindGroupLayout = {};
		m_GeometryPipeline = {};
		m_SkyPipeline = {};
		m_PreDepthPipeline = {};
		m_ShadowPipeline = {};
		m_CompositePipeline = {};
		m_DebugLinePipeline = {};
		m_HZBDebugPipeline = {};
		m_HZBRejectDebugPipeline = {};
		m_SceneColor = {};
		m_SceneDepth = {};
		m_CompositeOutput = {};
		m_ShadowMaps.fill(Handle<RenderTargetTexture>{});

		auto& shaderLibrary = RendererResources::GetShaderLibrary();
		shaderLibrary.Unload("ForwardPBR");
		shaderLibrary.Unload("ForwardSky");
		shaderLibrary.Unload("PreDepth");
		shaderLibrary.Unload("Composite");
		shaderLibrary.Unload("HZBDebug");
		shaderLibrary.Unload("HZBRejectDebug");
		shaderLibrary.Unload("Shadow");
		shaderLibrary.Unload("PreDepthMasked");
		shaderLibrary.Unload("ShadowMasked");
		shaderLibrary.Unload("ForwardPBRMasked");
		shaderLibrary.Unload("DebugLine");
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

		m_HZBBuilder->Resize(sceneDepth->GetImageView(), width, height);
		m_InstanceCulling->SetHZBView(m_HZBBuilder->GetFullChainSampledView());
		// The rebuilt HZB has no meaningful contents yet -- skip phase 1's
		// occlusion test for one frame rather than test against it.
		m_HZBHistoryValid = false;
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
		lightingData.DirectionalLightParameters.z = m_DebugVisualizeMeshlets ? 1u : 0u;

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

	void HybridDeferredSceneRenderer::GetMeshletCullStats(
		uint32_t& outCulledByFrustum, uint32_t& outCulledByCone, uint32_t& outOccludedByHZB) const
	{
		outCulledByFrustum = 0;
		outCulledByCone = 0;
		outOccludedByHZB = 0;
		if (!m_UseMeshletDraws || m_CullStatsCache.empty())
		{
			return;
		}

		const uint32_t countersPerRegion = m_CullStatsViewCount * RasterBucketCount;
		const uint32_t frustumCulledBase = countersPerRegion * 3u;
		const uint32_t coneCulledBase = countersPerRegion * 4u;
		const uint32_t hzbOccludedBase = countersPerRegion * 5u;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			outCulledByFrustum += m_CullStatsCache[frustumCulledBase + bucket];
			outCulledByCone += m_CullStatsCache[coneCulledBase + bucket];
			outOccludedByHZB += m_CullStatsCache[hzbOccludedBase + bucket];
		}
	}

	void HybridDeferredSceneRenderer::GetMeshletDrawnByPhaseStats(uint32_t& outPhase1Drawn, uint32_t& outPhase2Drawn) const
	{
		outPhase1Drawn = 0;
		outPhase2Drawn = 0;
		if (!m_UseMeshletDraws)
		{
			return;
		}

		if (!m_CullStatsCache.empty())
		{
			const uint32_t drawBase = m_CullStatsViewCount * RasterBucketCount * 2u;
			for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
			{
				outPhase1Drawn += m_CullStatsCache[drawBase + bucket];
			}
		}

		// Phase2's main view is always slot 0 regardless of cullViewCount --
		// only the main view ever routes to Phase2 (see InstanceCull.comp's
		// DebugForceMainViewToPhase2).
		if (!m_CullStatsCachePhase2.empty())
		{
			const uint32_t drawBase = m_CullStatsViewCountPhase2 * RasterBucketCount * 2u;
			for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
			{
				outPhase2Drawn += m_CullStatsCachePhase2[drawBase + bucket];
			}
		}
	}

	void HybridDeferredSceneRenderer::UpdateBuffersAndBindings()
	{
		CORE_PROFILE_SCOPE("UpdateBuffersAndBindings");
		UpdateCameraBuffer();
		UpdateLightingBuffer();
		UpdateMaterialBuffer();
		UpdateTextureTable();
		UpdateEnvironmentBindings();
		UpdateCompositeBindings();
	}

	bool HybridDeferredSceneRenderer::UpdateShadowCascadesIfNeeded(const SceneRendererCamera& camera)
	{
		const bool hasShadowCastingLight = m_RenderScene->GetDirectionalLightCount() > 0;
		if (hasShadowCastingLight)
		{
			const glm::mat4 viewProjection = camera.Camera.GetProjection() * camera.ViewMatrix;
			const glm::mat4 inverseViewProjection = glm::inverse(viewProjection);
			m_ShadowCascades = ComputeShadowCascades(
				camera.Near,
				camera.Far,
				inverseViewProjection,
				m_RenderScene->GetDirectionalLights()[0].Direction);
			UpdateShadowBuffer();
		}
		return hasShadowCastingLight;
	}

	void HybridDeferredSceneRenderer::UpdateFrameBindGroups(uint32_t frameIndex)
	{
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
		ResourceManager::GetBindGroup(m_DebugLineBindGroup)->Update(frameIndex);
	}

	HybridDeferredSceneRenderer::CullingSubmissionPlan HybridDeferredSceneRenderer::PrepareCullingAndSubmission(
		uint32_t frameIndex, bool useGPUCulling, bool hasShadowCastingLight, uint32_t instanceCount,
		uint64_t instanceBufferAddress, const std::array<RasterDrawRange, RasterBucketCount>& drawRanges,
		RGTextureHandle hzbRG)
	{
		CullingSubmissionPlan plan;
		plan.UseCompactMode = useGPUCulling && m_UseCompactMode;
		plan.CompactionMode = plan.UseCompactMode ? CullCompactionMode::Compact : CullCompactionMode::ZeroInstance;
		const uint32_t cullViewCount = hasShadowCastingLight ? 1u + ShadowCascadeCount : 1u;
		plan.ArgumentRanges = drawRanges;
		plan.ArgsPerView = instanceCount;
		uint64_t meshletRangeBufferAddress = 0;
		uint64_t meshletBoundsBufferAddress = 0;
		uint32_t maxChunksPerView = 0;
		m_MeshletDrawCapacitySupported = true;
		// Compact mode culls at meshlet granularity when enabled, falling
		// back to whole-instance draws if disabled or if the meshlet draw
		// count exceeds device limits. m_SubmissionLockedForBenchmark only
		// pins Direct/Indirect submission (see its own comment) and must not
		// gate this -- it stays locked for an entire benchmark run, which
		// would otherwise silently disable meshlet draws for the whole run
		// regardless of the "Draw by meshlet" toggle.
		if (plan.UseCompactMode && m_UseMeshletDraws)
		{
			const uint32_t maxDrawCount = Renderer::GetDeviceLimits().maxDrawIndirectCount;
			uint64_t meshletDrawCapacity = 0;
			for (const auto& range : drawRanges)
			{
				meshletDrawCapacity += range.MeshletDrawCapacity;
				m_MeshletDrawCapacitySupported &= range.MeshletDrawCapacity <= maxDrawCount;
			}
			m_MeshletDrawCapacitySupported &= meshletDrawCapacity <=
				std::numeric_limits<uint32_t>::max() / (cullViewCount * sizeof(IndirectDrawCommand));
			if (m_MeshletDrawCapacitySupported)
			{
				meshletRangeBufferAddress = m_RenderScene->GetGeometryPool().GetMeshletRangeBufferAddress();
				meshletBoundsBufferAddress = m_RenderScene->GetGeometryPool().GetMeshletBoundsBufferAddress();
				plan.ArgsPerView = 0;
				for (auto& range : plan.ArgumentRanges)
				{
					range.FirstInstance = plan.ArgsPerView;
					range.Count = static_cast<uint32_t>(range.MeshletDrawCapacity);
					plan.ArgsPerView += range.Count;
					maxChunksPerView += static_cast<uint32_t>(range.MeshletChunkCapacity);
				}
			}
		}
		plan.MeshletCountViewOffset = meshletRangeBufferAddress != 0 ? cullViewCount : 0u;
		const bool useMeshletGranularity = meshletRangeBufferAddress != 0;
		plan.MeshletRangeBufferAddress = meshletRangeBufferAddress;
		plan.MeshletBoundsBufferAddress = meshletBoundsBufferAddress;
		plan.MaxChunksPerView = maxChunksPerView;

		if (useGPUCulling)
		{
			std::array<CullView, 1 + ShadowCascadeCount> cullViews{};

			const glm::mat4 mainViewProjection = m_SceneRendererCamera.Camera.GetProjection() * m_SceneRendererCamera.ViewMatrix;
			if (!m_FreezeCullingView)
			{
				m_FrozenMainCullView = BuildCullView(mainViewProjection, m_SceneRendererCamera.ViewPosition);
				m_FrozenMainView = m_SceneRendererCamera.ViewMatrix;
				m_FrozenMainProjection = m_SceneRendererCamera.Camera.GetProjection();
			}
			cullViews[0] = m_FrozenMainCullView;

			if (hasShadowCastingLight)
			{
				// Shadow cascades are orthographic: the cone test needs the
				// light's fixed view direction instead of a camera position
				// (CullView_Orthographic) -- the light rays travel opposite
				// DirectionalLight::Direction (which points toward the light,
				// same convention ComputeShadowCascades' eye = center +
				// lightDirection * radius already relies on).
				const glm::vec3 lightViewDirection = -glm::normalize(m_RenderScene->GetDirectionalLights()[0].Direction);
				for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
				{
					const uint32_t flags = (m_DebugDisableNearPlaneSkip ? CullView_None : CullView_SkipNearPlane) | CullView_Orthographic;
					cullViews[1 + cascadeIndex] = BuildCullView(m_ShadowCascades[cascadeIndex].ViewProjection, lightViewDirection, flags);
				}
			}

			m_LastFrameCullViews.assign(cullViews.begin(), cullViews.begin() + cullViewCount);

			// Stats InstanceCullReadback copied out FrameCount frames ago for
			// this exact frameIndex -- read before EnsureCountCapacity/
			// ClearCounts/Dispatch/CopyCountsToReadback below touch that slot
			// again this frame (see ReadVisibleCounts' contract). Both
			// compaction modes track these the same way, so they're directly
			// comparable -- the "visible counts consistent" acceptance check.
			const std::span<const uint32_t> cullStats = m_InstanceCulling->ReadVisibleCounts(CullPhase::Phase1, frameIndex, cullViewCount);
			m_CullStatsCache.assign(cullStats.begin(), cullStats.end());
			m_CullStatsViewCount = cullViewCount;

			// Phase2's readback was sized/copied the same way, keyed off the
			// same frameIndex -- see MeshletCullPhase2Readback in
			// AddMeshletCullPhase2Pass.
			const std::span<const uint32_t> cullStatsPhase2 = m_InstanceCulling->ReadVisibleCounts(CullPhase::Phase2, frameIndex, cullViewCount);
			m_CullStatsCachePhase2.assign(cullStatsPhase2.begin(), cullStatsPhase2.end());
			m_CullStatsViewCountPhase2 = cullViewCount;

			m_InstanceCulling->EnsureArgsCapacity(CullPhase::Phase1, frameIndex, cullViewCount, plan.ArgsPerView);
			m_InstanceCulling->EnsureCountCapacity(CullPhase::Phase1, frameIndex, cullViewCount);
			m_InstanceCulling->UploadViews(frameIndex, std::span<const CullView>(cullViews.data(), cullViewCount));

			// Phase1's test reads whatever was uploaded to its slot *before*
			// this overwrite -- last frame's view, matching the HZB image's
			// own contents at this point (last frame's final build; this
			// frame's builds haven't run yet). hzbHistoryValidForPhase1
			// captures m_HZBHistoryValid before it flips true below, since
			// that's this frame's answer, not next frame's.
			const bool hzbHistoryValidForPhase1 = m_HZBHistoryValid;
			if (useMeshletGranularity)
			{
				m_InstanceCulling->UploadHZBTestView(CullPhase::Phase1, frameIndex, m_PreviousMainHZBTestView);
				const HZBTestView currentMainHZBTestView = BuildHZBTestView(m_FrozenMainView, m_FrozenMainProjection);
				m_InstanceCulling->UploadHZBTestView(CullPhase::Phase2, frameIndex, currentMainHZBTestView);
				m_PreviousMainHZBTestView = currentMainHZBTestView;
				m_HZBHistoryValid = true;

				// Both phases are sized every frame regardless of which one
				// "Debug: force all to phase 2" targets this frame, so a
				// toggle flip never races a stale capacity.
				m_InstanceCulling->EnsureArgsCapacity(CullPhase::Phase2, frameIndex, cullViewCount, plan.ArgsPerView);
				m_InstanceCulling->EnsureCountCapacity(CullPhase::Phase2, frameIndex, cullViewCount);
				m_InstanceCulling->EnsureWorkItemCapacity(CullPhase::Phase1, frameIndex, cullViewCount, maxChunksPerView);
				// Phase2's work-item buffer holds singleton (1 meshlet each)
				// chunks forwarded by MeshletCull P1's HZB reject path, not
				// Phase1's 64-meshlets-per-chunk ones -- worst case is every
				// meshlet in the view individually rejected, so its per-view
				// stride must be plan.ArgsPerView (one slot per meshlet), not
				// maxChunksPerView (one slot per up-to-64). A too-small stride
				// here previously let the HZB-reject forwarding below overrun
				// into the next view's region once enough meshlets were
				// occluded at once.
				m_InstanceCulling->EnsureWorkItemCapacity(CullPhase::Phase2, frameIndex, cullViewCount, plan.ArgsPerView);
				m_InstanceCulling->EnsureDispatchArgsCapacity(CullPhase::Phase1, frameIndex, cullViewCount);
				m_InstanceCulling->EnsureDispatchArgsCapacity(CullPhase::Phase2, frameIndex, cullViewCount);
				m_InstanceCulling->EnsureVisibleMeshletCapacity(CullPhase::Phase1, frameIndex, cullViewCount, plan.ArgsPerView);
				m_InstanceCulling->EnsureVisibleMeshletCapacity(CullPhase::Phase2, frameIndex, cullViewCount, plan.ArgsPerView);
				GPUBuffer* visibleMeshletBuffer = ResourceManager::GetBuffer(m_InstanceCulling->GetVisibleMeshletBuffer(CullPhase::Phase1, frameIndex));
				GPUBuffer* visibleMeshletBuffer2 = ResourceManager::GetBuffer(m_InstanceCulling->GetVisibleMeshletBuffer(CullPhase::Phase2, frameIndex));
				CORE_ASSERT(visibleMeshletBuffer && visibleMeshletBuffer2, "Invalid VisibleMeshlet buffer");
				plan.VisibleMeshletBufferAddress = visibleMeshletBuffer->GetDeviceAddress();
				plan.Phase2VisibleMeshletBufferAddress = visibleMeshletBuffer2->GetDeviceAddress();

				// "Debug: visualize dropped-by-HZB meshlets" -- sized every
				// frame the toggle is on, mirroring Phase1/Phase2's capacity
				// calls above. cullViewCount * argsPerView, not just
				// argsPerView -- the debug write isn't segregated by view
				// (see EnsureDebugHZBRejectCapacity's comment); sizing this
				// for one view's worth while MeshletCull.comp writes from
				// every view (main + shadow cascades) at once previously
				// overran the buffer and triggered VK_ERROR_DEVICE_LOST.
				if (m_DebugVisualizeHZBRejects && m_UseHZBOcclusion)
				{
					m_InstanceCulling->EnsureDebugHZBRejectCapacity(frameIndex, cullViewCount * plan.ArgsPerView);
					GPUBuffer* debugVisibleMeshletBuffer = ResourceManager::GetBuffer(m_InstanceCulling->GetDebugHZBRejectVisibleMeshletBuffer(frameIndex));
					CORE_ASSERT(debugVisibleMeshletBuffer, "Invalid debug HZB-reject VisibleMeshlet buffer");
					plan.DebugHZBRejectVisibleMeshletBufferAddress = debugVisibleMeshletBuffer->GetDeviceAddress();
				}
			}

			const Handle<GPUBuffer> cullArgsBuffer = m_InstanceCulling->GetArgsBuffer(CullPhase::Phase1, frameIndex);
			plan.CullArgsRG = m_RenderGraph.ImportBuffer(cullArgsBuffer, "InstanceCullArgs", RGAccessState{});
			const Handle<GPUBuffer> cullCountBuffer = m_InstanceCulling->GetCountBuffer(CullPhase::Phase1, frameIndex);
			plan.CullCountRG = m_RenderGraph.ImportBuffer(cullCountBuffer, "InstanceCullCount", RGAccessState{});

			RGBufferHandle cullArgsRG = plan.CullArgsRG;
			RGBufferHandle cullCountRG = plan.CullCountRG;
			RGBufferHandle workItemRG{};
			RGBufferHandle dispatchArgsRG{};
			RGBufferHandle visibleMeshletRG{};
			RGBufferHandle phase2CullArgsRG{};
			RGBufferHandle phase2CullCountRG{};
			RGBufferHandle phase2WorkItemRG{};
			RGBufferHandle phase2DispatchArgsRG{};
			RGBufferHandle phase2VisibleMeshletRG{};
			if (useMeshletGranularity)
			{
				workItemRG = m_RenderGraph.ImportBuffer(m_InstanceCulling->GetWorkItemBuffer(CullPhase::Phase1, frameIndex), "MeshletCullWorkItems", RGAccessState{});
				dispatchArgsRG = m_RenderGraph.ImportBuffer(m_InstanceCulling->GetDispatchArgsBuffer(CullPhase::Phase1, frameIndex), "MeshletCullDispatchArgs", RGAccessState{});
				visibleMeshletRG = m_RenderGraph.ImportBuffer(m_InstanceCulling->GetVisibleMeshletBuffer(CullPhase::Phase1, frameIndex), "VisibleMeshlets", RGAccessState{});
				// Single import reused both for MeshletCull's WriteBuffer
				// declaration below and for the raster passes' ReadBuffer
				// declaration (resources.VisibleMeshletRG) -- two separate
				// ImportBuffer calls for the same GPUBuffer would register two
				// independent RenderGraph resources with independent access
				// history, breaking the barrier between them.
				plan.VisibleMeshletRG = visibleMeshletRG;

				const Handle<GPUBuffer> phase2ArgsBuffer = m_InstanceCulling->GetArgsBuffer(CullPhase::Phase2, frameIndex);
				phase2CullArgsRG = m_RenderGraph.ImportBuffer(phase2ArgsBuffer, "Phase2CullArgs", RGAccessState{});
				const Handle<GPUBuffer> phase2CountBuffer = m_InstanceCulling->GetCountBuffer(CullPhase::Phase2, frameIndex);
				phase2CullCountRG = m_RenderGraph.ImportBuffer(phase2CountBuffer, "Phase2CullCount", RGAccessState{});
				phase2WorkItemRG = m_RenderGraph.ImportBuffer(m_InstanceCulling->GetWorkItemBuffer(CullPhase::Phase2, frameIndex), "Phase2MeshletCullWorkItems", RGAccessState{});
				phase2DispatchArgsRG = m_RenderGraph.ImportBuffer(m_InstanceCulling->GetDispatchArgsBuffer(CullPhase::Phase2, frameIndex), "Phase2MeshletCullDispatchArgs", RGAccessState{});
				phase2VisibleMeshletRG = m_RenderGraph.ImportBuffer(m_InstanceCulling->GetVisibleMeshletBuffer(CullPhase::Phase2, frameIndex), "Phase2VisibleMeshlets", RGAccessState{});
				plan.Phase2CullArgsRG = phase2CullArgsRG;
				plan.Phase2CullCountRG = phase2CullCountRG;
				plan.Phase2VisibleMeshletRG = phase2VisibleMeshletRG;
				plan.Phase2WorkItemRG = phase2WorkItemRG;
				plan.Phase2DispatchArgsRG = phase2DispatchArgsRG;

				// "Debug: visualize dropped-by-HZB meshlets" -- imported only
				// when the toggle and HZB occlusion are both on, matching
				// EnsureDebugHZBRejectCapacity's gating above. Phase-
				// independent (see InstanceCulling.h's comment), so no
				// CullPhase parameter.
				if (m_DebugVisualizeHZBRejects && m_UseHZBOcclusion)
				{
					plan.DebugHZBRejectArgsBuffer = m_InstanceCulling->GetDebugHZBRejectArgsBuffer(frameIndex);
					plan.DebugHZBRejectCountBuffer = m_InstanceCulling->GetDebugHZBRejectCountBuffer(frameIndex);
					plan.DebugHZBRejectArgsRG = m_RenderGraph.ImportBuffer(plan.DebugHZBRejectArgsBuffer, "DebugHZBRejectArgs", RGAccessState{});
					plan.DebugHZBRejectCountRG = m_RenderGraph.ImportBuffer(plan.DebugHZBRejectCountBuffer, "DebugHZBRejectCount", RGAccessState{});
					plan.DebugHZBRejectVisibleMeshletRG = m_RenderGraph.ImportBuffer(m_InstanceCulling->GetDebugHZBRejectVisibleMeshletBuffer(frameIndex), "DebugHZBRejectVisibleMeshlets", RGAccessState{});
				}
			}
			const RGBufferHandle debugHZBRejectCountRG = plan.DebugHZBRejectCountRG;
			m_RenderGraph.AddComputePass(
				"CullClear",
				[cullCountRG, dispatchArgsRG, phase2CullCountRG, phase2DispatchArgsRG, debugHZBRejectCountRG, useMeshletGranularity](RenderGraphBuilder& builder)
				{
					builder.WriteTransfer(cullCountRG);
					if (useMeshletGranularity)
					{
						builder.WriteTransfer(dispatchArgsRG);
						builder.WriteTransfer(phase2CullCountRG);
						builder.WriteTransfer(phase2DispatchArgsRG);
						if (debugHZBRejectCountRG.IsValid())
						{
							builder.WriteTransfer(debugHZBRejectCountRG);
						}
					}
				},
				[this, frameIndex, cullViewCount, useMeshletGranularity](ComputeCommandList& compute)
				{
					m_InstanceCulling->ClearCounts(compute, CullPhase::Phase1, frameIndex, cullViewCount);
					if (useMeshletGranularity)
					{
						m_InstanceCulling->ClearDispatchArgs(compute, CullPhase::Phase1, frameIndex, cullViewCount);
						// Phase2 is cleared every frame too, even when the
						// debug toggle is off, so a flip never leaves stale
						// counts/dispatch args from a previous "on" frame.
						m_InstanceCulling->ClearCounts(compute, CullPhase::Phase2, frameIndex, cullViewCount);
						m_InstanceCulling->ClearDispatchArgs(compute, CullPhase::Phase2, frameIndex, cullViewCount);
						// "Debug: visualize dropped-by-HZB meshlets" -- only
						// when its RG buffer was imported this frame (see
						// ClearDebugHZBRejectCount's comment).
						if (m_DebugVisualizeHZBRejects && m_UseHZBOcclusion)
						{
							m_InstanceCulling->ClearDebugHZBRejectCount(compute, frameIndex);
						}
					}
				});

			RGBufferHandle meshletRangeRG{};
			RGBufferHandle meshletBoundsRG{};
			if (meshletRangeBufferAddress != 0)
			{
				meshletRangeRG = m_RenderGraph.ImportBuffer(m_RenderScene->GetGeometryPool().GetMeshletRangeBuffer(),
					"MeshletRanges", RGAccessState{ VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT });
				meshletBoundsRG = m_RenderGraph.ImportBuffer(m_RenderScene->GetGeometryPool().GetMeshletBoundsBuffer(),
					"MeshletBounds", RGAccessState{ VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT });
				plan.MeshletRangeRG = meshletRangeRG;
				plan.MeshletBoundsRG = meshletBoundsRG;
			}
			const uint32_t argsPerView = plan.ArgsPerView;
			const CullCompactionMode compactionMode = plan.CompactionMode;
			const std::array<RasterDrawRange, RasterBucketCount> argumentRanges = plan.ArgumentRanges;
			// InstanceCull always targets Phase1's buffers for every view now
			// (bugfix: routing the whole dispatch's destination phase at
			// once previously sent shadow cascades' chunks to Phase2 too
			// whenever "Debug: force all to phase 2" was on, but Shadow
			// never reads Phase2 -- every shadow map went empty). The
			// main view alone (viewIndex 0) is redirected to Phase2 inside
			// the shader when the debug toggle is on; cascades always stay
			// on Phase1. Phase2's work-item buffer is strided by argsPerView
			// (see EnsureWorkItemCapacity's comment above), not
			// maxChunksPerView -- same reasoning as MeshletCull P1's HZB-
			// reject forwarding below.
			m_RenderGraph.AddComputePass(
				"InstanceCull",
				[cullArgsRG, cullCountRG, workItemRG, dispatchArgsRG, phase2WorkItemRG, phase2DispatchArgsRG, useMeshletGranularity](RenderGraphBuilder& builder)
				{
					builder.ReadWriteBuffer(cullCountRG, ShaderStage::Compute);
					if (useMeshletGranularity)
					{
						builder.WriteBuffer(workItemRG, ShaderStage::Compute);
						builder.WriteBuffer(dispatchArgsRG, ShaderStage::Compute);
						builder.WriteBuffer(phase2WorkItemRG, ShaderStage::Compute);
						builder.WriteBuffer(phase2DispatchArgsRG, ShaderStage::Compute);
					}
					else
					{
						builder.WriteBuffer(cullArgsRG, ShaderStage::Compute);
					}
				},
				[this, frameIndex, instanceBufferAddress, instanceCount, cullViewCount, compactionMode, argumentRanges, argsPerView, useMeshletGranularity, maxChunksPerView](ComputeCommandList& compute)
				{
					m_InstanceCulling->Dispatch(compute, frameIndex, instanceBufferAddress, instanceCount, cullViewCount, compactionMode, argumentRanges, argsPerView, useMeshletGranularity, maxChunksPerView, argsPerView, m_DebugForceAllToPhase2);
				});

			if (useMeshletGranularity)
			{
				m_RenderGraph.AddComputePass(
					"MeshletCull",
					[cullArgsRG, cullCountRG, workItemRG, dispatchArgsRG, visibleMeshletRG, meshletRangeRG, meshletBoundsRG, phase2WorkItemRG, phase2DispatchArgsRG, hzbRG](RenderGraphBuilder& builder)
					{
						builder.ReadIndirectArgs(dispatchArgsRG);
						builder.ReadBuffer(workItemRG, ShaderStage::Compute);
						builder.ReadBuffer(meshletRangeRG, ShaderStage::Compute);
						builder.ReadBuffer(meshletBoundsRG, ShaderStage::Compute);
						builder.WriteBuffer(cullArgsRG, ShaderStage::Compute);
						builder.WriteBuffer(visibleMeshletRG, ShaderStage::Compute);
						builder.ReadWriteBuffer(cullCountRG, ShaderStage::Compute);
						// Rejects a meshlet occluded here into Phase2's
						// work-item/dispatch-args buffers (see
						// MeshletCullHZBParams::ForwardRejectsToPhase2).
						builder.WriteBuffer(phase2WorkItemRG, ShaderStage::Compute);
						builder.WriteBuffer(phase2DispatchArgsRG, ShaderStage::Compute);
						// Last frame's final HZB -- this frame's own builds
						// haven't run yet (see hzbHistoryValidForPhase1's comment).
						builder.ReadTexture(hzbRG, ShaderStage::Compute);
					},
					[this, frameIndex, instanceBufferAddress, meshletRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, argsPerView, maxChunksPerView, argumentRanges, hzbHistoryValidForPhase1](ComputeCommandList& compute)
					{
						MeshletCullHZBParams hzbParams;
						hzbParams.Enabled = m_UseHZBOcclusion && hzbHistoryValidForPhase1;
						hzbParams.TestViewBufferAddress = m_InstanceCulling->GetHZBTestViewBufferAddress(CullPhase::Phase1, frameIndex);
						hzbParams.UseMinmaxSampler = m_HZBBuilder->UsesMinmaxSampler();
						hzbParams.Mip0Size = glm::vec2(static_cast<float>(m_HZBBuilder->GetMipWidth(0)), static_cast<float>(m_HZBBuilder->GetMipHeight(0)));
						hzbParams.MipCount = m_HZBBuilder->GetMipCount();
						hzbParams.ForwardRejectsToPhase2 = true;
						// Phase2's buffer is strided by argsPerView, not
						// maxChunksPerView -- see EnsureWorkItemCapacity's
						// comment above.
						hzbParams.Phase2MaxChunksPerView = argsPerView;
						m_InstanceCulling->DispatchMeshletCull(compute, CullPhase::Phase1, frameIndex, instanceBufferAddress, meshletRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, argsPerView, maxChunksPerView, argumentRanges, m_UseSubgroupCompaction, m_UseConeCulling, hzbParams);
					});
			}

			m_RenderGraph.AddComputePass(
				"InstanceCullReadback",
				[cullCountRG](RenderGraphBuilder& builder)
				{
					builder.ReadTransfer(cullCountRG);
				},
				[this, frameIndex, cullViewCount](ComputeCommandList& compute)
				{
					m_InstanceCulling->CopyCountsToReadback(compute, CullPhase::Phase1, frameIndex, cullViewCount);
				});
		}
		else
		{
			m_LastFrameCullViews.clear();
		}

		plan.IndirectBufferArgs = useGPUCulling
			? m_InstanceCulling->GetArgsBuffer(CullPhase::Phase1, frameIndex)
			: m_RenderScene->GetIndirectArgsBuffer(frameIndex);
		plan.CullCountBuffer = useGPUCulling ? m_InstanceCulling->GetCountBuffer(CullPhase::Phase1, frameIndex) : Handle<GPUBuffer>{};
		if (useGPUCulling && useMeshletGranularity)
		{
			plan.Phase2IndirectBufferArgs = m_InstanceCulling->GetArgsBuffer(CullPhase::Phase2, frameIndex);
			plan.Phase2CullCountBuffer = m_InstanceCulling->GetCountBuffer(CullPhase::Phase2, frameIndex);
		}
		// Main camera is always view 0 in InstanceCulling's per-view args
		// layout (see cullViews above); PreDepth and Forward both use it.
		plan.MainViewByteBase = useGPUCulling ? InstanceCulling::GetViewByteOffset(0, plan.ArgsPerView) : 0;

		return plan;
	}

	void HybridDeferredSceneRenderer::AddMeshletCullPhase2Pass(
		const CullingSubmissionPlan& plan, uint32_t frameIndex, uint32_t cullViewCount, uint64_t instanceBufferAddress, RGTextureHandle hzbRG)
	{
		if (plan.MeshletCountViewOffset == 0)
		{
			return;
		}

		const RGBufferHandle phase2CullArgsRG = plan.Phase2CullArgsRG;
		const RGBufferHandle phase2CullCountRG = plan.Phase2CullCountRG;
		const RGBufferHandle phase2WorkItemRG = plan.Phase2WorkItemRG;
		const RGBufferHandle phase2DispatchArgsRG = plan.Phase2DispatchArgsRG;
		const RGBufferHandle phase2VisibleMeshletRG = plan.Phase2VisibleMeshletRG;
		const RGBufferHandle meshletRangeRG = plan.MeshletRangeRG;
		const RGBufferHandle meshletBoundsRG = plan.MeshletBoundsRG;
		const uint64_t meshletRangeBufferAddress = plan.MeshletRangeBufferAddress;
		const uint64_t meshletBoundsBufferAddress = plan.MeshletBoundsBufferAddress;
		const uint32_t argsPerView = plan.ArgsPerView;
		const std::array<RasterDrawRange, RasterBucketCount> argumentRanges = plan.ArgumentRanges;
		const RGBufferHandle debugHZBRejectArgsRG = plan.DebugHZBRejectArgsRG;
		const RGBufferHandle debugHZBRejectCountRG = plan.DebugHZBRejectCountRG;
		const RGBufferHandle debugHZBRejectVisibleMeshletRG = plan.DebugHZBRejectVisibleMeshletRG;

		// Re-tests the meshlets Phase1's HZB test rejected (now singleton
		// chunks in phase2WorkItemRG) against hzbRG as it stands after the
		// Phase1-depth build -- a true no-op (indirect dispatch count 0)
		// whenever nothing was rejected.
		m_RenderGraph.AddComputePass(
			"MeshletCullPhase2",
			[phase2CullArgsRG, phase2CullCountRG, phase2WorkItemRG, phase2DispatchArgsRG, phase2VisibleMeshletRG, meshletRangeRG, meshletBoundsRG, hzbRG,
				debugHZBRejectArgsRG, debugHZBRejectCountRG, debugHZBRejectVisibleMeshletRG](RenderGraphBuilder& builder)
			{
				builder.ReadIndirectArgs(phase2DispatchArgsRG);
				builder.ReadBuffer(phase2WorkItemRG, ShaderStage::Compute);
				builder.ReadBuffer(meshletRangeRG, ShaderStage::Compute);
				builder.ReadBuffer(meshletBoundsRG, ShaderStage::Compute);
				builder.WriteBuffer(phase2CullArgsRG, ShaderStage::Compute);
				builder.WriteBuffer(phase2VisibleMeshletRG, ShaderStage::Compute);
				builder.ReadWriteBuffer(phase2CullCountRG, ShaderStage::Compute);
				builder.ReadTexture(hzbRG, ShaderStage::Compute);
				if (debugHZBRejectArgsRG.IsValid())
				{
					builder.WriteBuffer(debugHZBRejectArgsRG, ShaderStage::Compute);
					builder.WriteBuffer(debugHZBRejectVisibleMeshletRG, ShaderStage::Compute);
					builder.ReadWriteBuffer(debugHZBRejectCountRG, ShaderStage::Compute);
				}
			},
			[this, frameIndex, instanceBufferAddress, meshletRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, argsPerView, argumentRanges](ComputeCommandList& compute)
			{
				MeshletCullHZBParams hzbParams;
				hzbParams.Enabled = m_UseHZBOcclusion;
				hzbParams.TestViewBufferAddress = m_InstanceCulling->GetHZBTestViewBufferAddress(CullPhase::Phase2, frameIndex);
				hzbParams.UseMinmaxSampler = m_HZBBuilder->UsesMinmaxSampler();
				hzbParams.Mip0Size = glm::vec2(static_cast<float>(m_HZBBuilder->GetMipWidth(0)), static_cast<float>(m_HZBBuilder->GetMipHeight(0)));
				hzbParams.MipCount = m_HZBBuilder->GetMipCount();
				hzbParams.ForwardRejectsToPhase2 = false;
				hzbParams.DebugCaptureRejects = m_DebugVisualizeHZBRejects && m_UseHZBOcclusion;
				// Phase2's WorkItemChunkBase stride must match whichever
				// stride actually wrote this frame's data -- debug-forced
				// InstanceCull writes and MeshletCull P1's HZB-reject
				// forwarding both now use argsPerView (see
				// EnsureWorkItemCapacity's comment in PrepareCullingAndSubmission),
				// never plan.MaxChunksPerView (that's Phase1's own stride).
				m_InstanceCulling->DispatchMeshletCull(compute, CullPhase::Phase2, frameIndex, instanceBufferAddress, meshletRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, argsPerView, argsPerView, argumentRanges, m_UseSubgroupCompaction, m_UseConeCulling, hzbParams);
			});

		// Copies out Phase2's CountBuffer the same way Phase1's
		// InstanceCullReadback does, so GetMeshletDrawnByPhaseStats can read
		// it back FrameCount frames from now (see Render()'s ReadVisibleCounts
		// call).
		m_RenderGraph.AddComputePass(
			"MeshletCullPhase2Readback",
			[phase2CullCountRG](RenderGraphBuilder& builder)
			{
				builder.ReadTransfer(phase2CullCountRG);
			},
			[this, frameIndex, cullViewCount](ComputeCommandList& compute)
			{
				m_InstanceCulling->CopyCountsToReadback(compute, CullPhase::Phase2, frameIndex, cullViewCount);
			});
	}

	void HybridDeferredSceneRenderer::AddPreDepthPass(
		const FrameRasterResources& resources, RGTextureHandle sceneDepthRG,
		const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings)
	{
		const bool useGPUCulling = resources.UseGPUCulling;
		const bool useCompactMode = resources.UseCompactMode;
		const RGBufferHandle cullArgsRG = resources.CullArgsRG;
		const RGBufferHandle cullCountRG = resources.CullCountRG;
		const RGBufferHandle visibleMeshletRG = resources.VisibleMeshletRG;
		m_RenderGraph.AddGraphicsPass(
			"PreDepth",
			[sceneDepthRG, cullArgsRG, cullCountRG, visibleMeshletRG, useGPUCulling, useCompactMode](RenderGraphBuilder& builder)
			{
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::CLEAR, STORE_OP::STORE);
				if (useGPUCulling)
				{
					builder.ReadIndirectArgs(cullArgsRG);
					if (useCompactMode)
					{
						builder.ReadIndirectArgs(cullCountRG);
						if (visibleMeshletRG.IsValid())
						{
							// MeshletCull wrote this; the vertex shader reads it
							// through raw BDA (VisibleMeshletBufferAddress), not a
							// bound descriptor, so this declared access is the
							// only thing that gets the right barrier -- see
							// FrameRasterResources::VisibleMeshletRG's comment.
							builder.ReadBuffer(visibleMeshletRG, ShaderStage::Vertex);
						}
					}
				}
			},
			[this, resources, preDepthBindings](GraphicsCommandList& graphics)
			{
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					const auto& range = resources.DrawRanges[bucket];
					graphics.SetMaskedDrawStatistics(bucket >= GetRasterBucketIndex(true, false));
					uint32_t visibleInstances, visibleTriangles;
					GetSubmittedGeometry(resources.UseGPUCulling, 0, bucket, range, visibleInstances, visibleTriangles);
					graphics.RecordSubmittedGeometry(visibleInstances, visibleTriangles);
					RenderPreDepthPass(graphics,
						PreDepthPassResources{ m_PreDepthBucketPipelines[bucket], preDepthBindings[bucket] },
						PreDepthPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
							resources.VisibleMeshletBufferAddress,
							resources.IndexBuffer, resources.UseIndirect, resources.IndirectBufferArgs, resources.ArgumentRanges[bucket].Count,
							resources.MainViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							resources.UseCompactMode, resources.CullCountBuffer,
							InstanceCulling::GetCountByteOffset(0, bucket, resources.MeshletCountViewOffset) });
				}
			});
	}

	void HybridDeferredSceneRenderer::AddPreDepthPhase2Pass(
		const FrameRasterResources& resources, RGTextureHandle sceneDepthRG,
		const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings)
	{
		const RGBufferHandle cullArgsRG = resources.Phase2CullArgsRG;
		const RGBufferHandle cullCountRG = resources.Phase2CullCountRG;
		const RGBufferHandle visibleMeshletRG = resources.Phase2VisibleMeshletRG;
		if (!visibleMeshletRG.IsValid())
		{
			return;
		}
		m_RenderGraph.AddGraphicsPass(
			"PreDepthPhase2",
			[sceneDepthRG, cullArgsRG, cullCountRG, visibleMeshletRG](RenderGraphBuilder& builder)
			{
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::LOAD, STORE_OP::STORE);
				builder.ReadIndirectArgs(cullArgsRG);
				builder.ReadIndirectArgs(cullCountRG);
				builder.ReadBuffer(visibleMeshletRG, ShaderStage::Vertex);
			},
			[this, resources, preDepthBindings](GraphicsCommandList& graphics)
			{
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					const auto& range = resources.DrawRanges[bucket];
					RenderPreDepthPass(graphics,
						PreDepthPassResources{ m_PreDepthBucketPipelines[bucket], preDepthBindings[bucket] },
						PreDepthPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
							resources.Phase2VisibleMeshletBufferAddress,
							resources.IndexBuffer, resources.UseIndirect, resources.Phase2IndirectBufferArgs, resources.ArgumentRanges[bucket].Count,
							resources.MainViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							true, resources.Phase2CullCountBuffer,
							InstanceCulling::GetCountByteOffset(0, bucket, resources.MeshletCountViewOffset) });
				}
			});
	}

	void HybridDeferredSceneRenderer::AddShadowPasses(
		const FrameRasterResources& resources, bool hasShadowCastingLight,
		const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG,
		const std::array<Handle<BindGroup>, RasterBucketCount>& shadowBindings)
	{
		if (!hasShadowCastingLight)
		{
			return;
		}

		const bool useGPUCulling = resources.UseGPUCulling;
		const bool useCompactMode = resources.UseCompactMode;
		const RGBufferHandle cullArgsRG = resources.CullArgsRG;
		const RGBufferHandle cullCountRG = resources.CullCountRG;
		const RGBufferHandle visibleMeshletRG = resources.VisibleMeshletRG;
		for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
		{
			const RGTextureHandle shadowMap = shadowMapRG[cascadeIndex];
			const ShadowCascadeData cascade = m_ShadowCascades[cascadeIndex];
			// Cascade cullViewIndex: index 0 is the main camera, so cascade N is
			// view 1+N (see PrepareCullingAndSubmission's cullViews).
			const uint64_t cascadeViewByteBase = useGPUCulling
				? InstanceCulling::GetViewByteOffset(1 + cascadeIndex, resources.ArgsPerView) : 0;
			// Indexed so each cascade is a distinguishable pass identity (by name)
			// instead of every cascade colliding under the literal name "Shadow".
			const std::string passName = fmt::format("Shadow[{}]", cascadeIndex);
			m_RenderGraph.AddGraphicsPass(
				passName.c_str(),
				[shadowMap, cullArgsRG, cullCountRG, visibleMeshletRG, useGPUCulling, useCompactMode](RenderGraphBuilder& builder)
				{
					builder.WriteDepthAttachment(shadowMap, LOAD_OP::CLEAR, STORE_OP::STORE);
					if (useGPUCulling)
					{
						builder.ReadIndirectArgs(cullArgsRG);
						if (useCompactMode)
						{
							builder.ReadIndirectArgs(cullCountRG);
							if (visibleMeshletRG.IsValid())
							{
								builder.ReadBuffer(visibleMeshletRG, ShaderStage::Vertex);
							}
						}
					}
				},
				[this, resources, cascade, shadowBindings, cascadeViewByteBase, cascadeIndex](GraphicsCommandList& graphics)
				{
					for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
					{
						const auto& range = resources.DrawRanges[bucket];
						graphics.SetMaskedDrawStatistics(bucket >= GetRasterBucketIndex(true, false));
						uint32_t visibleInstances, visibleTriangles;
						GetSubmittedGeometry(resources.UseGPUCulling, 1 + cascadeIndex, bucket, range, visibleInstances, visibleTriangles);
						graphics.RecordSubmittedGeometry(visibleInstances, visibleTriangles);
						RenderShadowPass(graphics,
							ShadowPassResources{ m_ShadowBucketPipelines[bucket], shadowBindings[bucket] },
							ShadowPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
								resources.VisibleMeshletBufferAddress,
								resources.IndexBuffer, resources.UseIndirect, resources.IndirectBufferArgs, resources.ArgumentRanges[bucket].Count,
								cascadeViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
								resources.UseCompactMode, resources.CullCountBuffer,
								InstanceCulling::GetCountByteOffset(1 + cascadeIndex, bucket, resources.MeshletCountViewOffset) }, cascade);
					}
				});
		}
	}

	uint32_t HybridDeferredSceneRenderer::UpdateDebugCullingLines(uint32_t frameIndex, bool useGPUCulling)
	{
		// Only meaningful alongside GPU culling: needs this frame's
		// m_LastFrameCullViews/cached instance data, both populated only when
		// useGPUCulling (see PrepareCullingAndSubmission).
		if (!m_DebugVisualizeCulling || !useGPUCulling)
		{
			return 0;
		}

		m_DebugLineRenderer->BeginFrame();

		const glm::vec4 frustumColor(1.0f, 1.0f, 0.0f, 1.0f);
		for (const CullView& view : m_LastFrameCullViews)
		{
			m_DebugLineRenderer->AddFrustum(view.ViewProjection, frustumColor);
		}

		if (!m_LastFrameCullViews.empty())
		{
			// Colored against the main camera view (index 0) only --
			// per-cascade visibility would need a separate AABB set per view,
			// which is more than this acceptance check needs (it's about "does
			// cascade 0's frustum actually reach nearby geometry", visible from
			// the frustum wireframe alone).
			const CullView& mainView = m_LastFrameCullViews[0];
			const glm::vec4 visibleColor(0.2f, 0.9f, 0.2f, 1.0f);
			const glm::vec4 culledColor(0.9f, 0.2f, 0.2f, 1.0f);
			for (const GPUInstanceData& instance : m_RenderScene->GetLastInstanceDataCPU())
			{
				const glm::vec3 center(instance.WorldBoundingSphere);
				const float radius = instance.WorldBoundingSphere.w;
				const bool culled = IsSphereOutsideFrustum(instance.WorldBoundingSphere, mainView);
				m_DebugLineRenderer->AddAABB(center - radius, center + radius, culled ? culledColor : visibleColor);
			}
		}

		return m_DebugLineRenderer->Flush(frameIndex);
	}

	void HybridDeferredSceneRenderer::AddSkyPass(RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG)
	{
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
	}

	void HybridDeferredSceneRenderer::AddForwardGeometryPass(
		const FrameRasterResources& resources, RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG,
		bool hasShadowCastingLight, const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG)
	{
		const bool useGPUCulling = resources.UseGPUCulling;
		const bool useCompactMode = resources.UseCompactMode;
		const RGBufferHandle cullArgsRG = resources.CullArgsRG;
		const RGBufferHandle cullCountRG = resources.CullCountRG;
		const RGBufferHandle visibleMeshletRG = resources.VisibleMeshletRG;
		const RGBufferHandle phase2CullArgsRG = resources.Phase2CullArgsRG;
		const RGBufferHandle phase2CullCountRG = resources.Phase2CullCountRG;
		const RGBufferHandle phase2VisibleMeshletRG = resources.Phase2VisibleMeshletRG;
		m_RenderGraph.AddGraphicsPass(
			"ForwardGeometry",
			[sceneColorRG, sceneDepthRG, shadowMapRG, hasShadowCastingLight, cullArgsRG, cullCountRG, visibleMeshletRG,
				phase2CullArgsRG, phase2CullCountRG, phase2VisibleMeshletRG, useGPUCulling, useCompactMode](RenderGraphBuilder& builder)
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
						if (visibleMeshletRG.IsValid())
						{
							builder.ReadBuffer(visibleMeshletRG, ShaderStage::Vertex);
							builder.ReadIndirectArgs(phase2CullArgsRG);
							builder.ReadIndirectArgs(phase2CullCountRG);
							builder.ReadBuffer(phase2VisibleMeshletRG, ShaderStage::Vertex);
						}
					}
				}
			},
			[this, resources](GraphicsCommandList& graphics)
			{
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					const auto& range = resources.DrawRanges[bucket];
					graphics.SetMaskedDrawStatistics(bucket >= GetRasterBucketIndex(true, false));
					uint32_t visibleInstances, visibleTriangles;
					GetSubmittedGeometry(resources.UseGPUCulling, 0, bucket, range, visibleInstances, visibleTriangles);
					graphics.RecordSubmittedGeometry(visibleInstances, visibleTriangles);
					RenderForwardPass(graphics,
						ForwardPassResources{ m_ForwardBucketPipelines[bucket], m_GeometryBindGroup },
						ForwardPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
							resources.VisibleMeshletBufferAddress,
							resources.IndexBuffer, resources.UseIndirect, resources.IndirectBufferArgs, resources.ArgumentRanges[bucket].Count,
							resources.MainViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							resources.UseCompactMode, resources.CullCountBuffer,
							InstanceCulling::GetCountByteOffset(0, bucket, resources.MeshletCountViewOffset) });

					// Phase2's range: a no-op draw (indirect count 0) unless
					// "Debug: force all to phase 2" or the HZB occlusion
					// test routed work here. Stats aren't tracked for this
					// range yet (deferred to the benchmark step).
					if (resources.Phase2VisibleMeshletRG.IsValid())
					{
						RenderForwardPass(graphics,
							ForwardPassResources{ m_ForwardBucketPipelines[bucket], m_GeometryBindGroup },
							ForwardPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
								resources.Phase2VisibleMeshletBufferAddress,
								resources.IndexBuffer, resources.UseIndirect, resources.Phase2IndirectBufferArgs, resources.ArgumentRanges[bucket].Count,
								resources.MainViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
								true, resources.Phase2CullCountBuffer,
								InstanceCulling::GetCountByteOffset(0, bucket, resources.MeshletCountViewOffset) });
					}
				}
			});
	}

	void HybridDeferredSceneRenderer::AddDebugLinePass(
		RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG, uint32_t frameIndex,
		uint32_t debugLineVertexCount, bool useGPUCulling)
	{
		if (!m_DebugVisualizeCulling || !useGPUCulling)
		{
			return;
		}

		m_RenderGraph.AddGraphicsPass(
			"DebugLines",
			[sceneColorRG, sceneDepthRG](RenderGraphBuilder& builder)
			{
				builder.WriteColorAttachment(sceneColorRG, LOAD_OP::LOAD, STORE_OP::STORE);
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::LOAD, STORE_OP::STORE);
			},
			[this, frameIndex, debugLineVertexCount](GraphicsCommandList& graphics)
			{
				RenderDebugLinePass(graphics,
					DebugLinePassResources{ m_DebugLinePipeline, m_DebugLineBindGroup },
					DebugLinePassParameters{ m_DebugLineRenderer->GetVertexBufferAddress(frameIndex), debugLineVertexCount });
			});
	}

	void HybridDeferredSceneRenderer::AddHZBRejectDebugPass(
		RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG, uint32_t frameIndex,
		const FrameRasterResources& resources)
	{
		if (!m_DebugVisualizeHZBRejects || !m_UseHZBOcclusion || !resources.DebugHZBRejectArgsRG.IsValid())
		{
			return;
		}

		const RGBufferHandle debugArgsRG = resources.DebugHZBRejectArgsRG;
		const RGBufferHandle debugCountRG = resources.DebugHZBRejectCountRG;
		const RGBufferHandle debugVisibleMeshletRG = resources.DebugHZBRejectVisibleMeshletRG;
		const uint32_t capacity = m_InstanceCulling->GetDebugHZBRejectCapacity(frameIndex);
		m_RenderGraph.AddGraphicsPass(
			"HZBRejectDebugOverlay",
			[sceneColorRG, sceneDepthRG, debugArgsRG, debugCountRG, debugVisibleMeshletRG](RenderGraphBuilder& builder)
			{
				builder.WriteColorAttachment(sceneColorRG, LOAD_OP::LOAD, STORE_OP::STORE);
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::LOAD, STORE_OP::STORE);
				builder.ReadIndirectArgs(debugArgsRG);
				builder.ReadIndirectArgs(debugCountRG);
				builder.ReadBuffer(debugVisibleMeshletRG, ShaderStage::Vertex);
			},
			[this, resources, capacity](GraphicsCommandList& graphics)
			{
				RenderPreDepthPass(graphics,
					PreDepthPassResources{ m_HZBRejectDebugPipeline, m_PreDepthBindGroup },
					PreDepthPassParameters{ {}, 0, resources.VertexBufferAddress, resources.InstanceBufferAddress,
						resources.DebugHZBRejectVisibleMeshletBufferAddress,
						resources.IndexBuffer, true, resources.DebugHZBRejectArgsBuffer, capacity, 0, 0,
						true, resources.DebugHZBRejectCountBuffer, 0 });
			});
	}

	void HybridDeferredSceneRenderer::AddCompositePass(RGTextureHandle sceneColorRG, RGTextureHandle compositeOutputRG)
	{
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
	}

	RGTextureHandle HybridDeferredSceneRenderer::ImportHZB()
	{
		return m_RenderGraph.ImportImage(
			m_HZBBuilder->GetImage(), "HZB",
			RGAccessState{ VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT });
	}

	void HybridDeferredSceneRenderer::AddHZBBuildPass(RGTextureHandle sceneDepthRG, RGTextureHandle hzbRG, const char* passName)
	{
		m_RenderGraph.AddComputePass(
			passName,
			[sceneDepthRG, hzbRG](RenderGraphBuilder& builder)
			{
				builder.ReadTexture(sceneDepthRG, ShaderStage::Compute);
				builder.ReadWriteStorageImage(hzbRG, ShaderStage::Compute);
			},
			[this](ComputeCommandList& compute)
			{
				m_HZBBuilder->RecordBuild(compute);
			});
	}

	void HybridDeferredSceneRenderer::AddHZBDebugPass(RGTextureHandle hzbRG, RGTextureHandle compositeOutputRG, uint32_t frameIndex)
	{
		const int32_t mipCount = (int32_t)m_HZBBuilder->GetMipCount();
		const uint32_t mip = (uint32_t)glm::clamp(m_DebugHZBMip, 0, mipCount - 1);

		// Update(frameIndex), not the no-arg Update(): the mip can change
		// every frame, and the no-arg form would touch every frame-in-flight
		// slot at once.
		BindGroup* debugBindGroup = ResourceManager::GetBindGroup(m_HZBDebugBindGroup);
		CORE_ASSERT(debugBindGroup, "Invalid HZB debug bind group");
		debugBindGroup->SetImageView(m_HZBBuilder->GetMipStorageView(mip), 0);
		debugBindGroup->Update(frameIndex);

		const float cameraNear = m_SceneRendererCamera.Near;
		const float cameraFar = m_SceneRendererCamera.Far;

		m_RenderGraph.AddGraphicsPass(
			"HZBDebugView",
			[hzbRG, compositeOutputRG](RenderGraphBuilder& builder)
			{
				builder.ReadWriteStorageImage(hzbRG, ShaderStage::Fragment);
				builder.WriteColorAttachment(compositeOutputRG, LOAD_OP::DONT_CARE, STORE_OP::STORE);
			},
			[this, cameraNear, cameraFar](GraphicsCommandList& graphics)
			{
				struct HZBDebugPushConstants
				{
					float Near = 0.1f;
					float Far = 1000.0f;
				} pushConstants{ cameraNear, cameraFar };

				graphics.BindGraphicsPipeline(m_HZBDebugPipeline);
				graphics.BindDescriptorSets(m_HZBDebugBindGroup, 0);
				graphics.PushConstants(VK_SHADER_STAGE_FRAGMENT_BIT, AsBytes(pushConstants));
				graphics.Draw(3);
			});
	}

	void HybridDeferredSceneRenderer::CompileAndSubmitFrame(uint32_t frameIndex)
	{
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

	void HybridDeferredSceneRenderer::Render(const SceneRendererCamera& sceneRendererCamera)
	{
		CORE_PROFILE_FUNCTION();

		m_SceneRendererCamera = sceneRendererCamera;
		const uint32_t frameIndex = Renderer::GetCurrentFrameIndex();

		UpdateBuffersAndBindings();
		m_RenderScene->SetCacheInstanceDataForDebug(m_ShowSphereSanityStats || m_DebugVisualizeCulling);

		// GPU culling needs indirect submission: only GPU-written draw args can
		// skip individual instances, a DrawStream replay can't.
		const uint32_t instanceCount = m_RenderScene->GetInstanceCount();
		// instanceCount > 0 guards EnsureArgsCapacity/ImportBuffer below: an
		// empty scene never gets an InstanceCull args buffer at all, so GPU
		// culling has nothing valid to import or read as indirect args.
		const bool useGPUCulling = m_UseGPUCulling && instanceCount > 0;
		const bool useIndirect = useGPUCulling || m_UseIndirectSubmission;

		// Skip DrawStream/BuildIndirectArgs CPU work when GPU culling will
		// provide the draw args instead; their output wouldn't be read.
		m_RenderScene->BuildDrawStream(!useIndirect);
		m_RenderScene->BuildInstanceBuffer(frameIndex);
		if (!useGPUCulling && m_UseIndirectSubmission)
		{
			m_RenderScene->BuildIndirectArgs(frameIndex);
		}

		const bool hasShadowCastingLight = UpdateShadowCascadesIfNeeded(m_SceneRendererCamera);
		UpdateFrameBindGroups(frameIndex);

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

		const RGTextureHandle hzbRG = ImportHZB();

		const CullingSubmissionPlan plan = PrepareCullingAndSubmission(
			frameIndex, useGPUCulling, hasShadowCastingLight, instanceCount, instanceBufferAddress, drawRanges, hzbRG);

		FrameRasterResources resources;
		resources.DrawStream = drawStream;
		resources.VertexBufferAddress = vertexBufferAddress;
		resources.InstanceBufferAddress = instanceBufferAddress;
		resources.IndexBuffer = indexBuffer;
		resources.DrawRanges = drawRanges;
		resources.UseIndirect = useIndirect;
		resources.UseGPUCulling = useGPUCulling;
		resources.UseCompactMode = plan.UseCompactMode;
		resources.IndirectBufferArgs = plan.IndirectBufferArgs;
		resources.CullCountBuffer = plan.CullCountBuffer;
		resources.CullArgsRG = plan.CullArgsRG;
		resources.CullCountRG = plan.CullCountRG;
		resources.ArgumentRanges = plan.ArgumentRanges;
		resources.ArgsPerView = plan.ArgsPerView;
		resources.MeshletCountViewOffset = plan.MeshletCountViewOffset;
		resources.MainViewByteBase = plan.MainViewByteBase;
		resources.VisibleMeshletBufferAddress = plan.VisibleMeshletBufferAddress;
		resources.VisibleMeshletRG = plan.VisibleMeshletRG;
		resources.Phase2CullArgsRG = plan.Phase2CullArgsRG;
		resources.Phase2CullCountRG = plan.Phase2CullCountRG;
		resources.Phase2VisibleMeshletRG = plan.Phase2VisibleMeshletRG;
		resources.Phase2IndirectBufferArgs = plan.Phase2IndirectBufferArgs;
		resources.Phase2CullCountBuffer = plan.Phase2CullCountBuffer;
		resources.Phase2VisibleMeshletBufferAddress = plan.Phase2VisibleMeshletBufferAddress;
		resources.DebugHZBRejectArgsRG = plan.DebugHZBRejectArgsRG;
		resources.DebugHZBRejectCountRG = plan.DebugHZBRejectCountRG;
		resources.DebugHZBRejectVisibleMeshletRG = plan.DebugHZBRejectVisibleMeshletRG;
		resources.DebugHZBRejectArgsBuffer = plan.DebugHZBRejectArgsBuffer;
		resources.DebugHZBRejectCountBuffer = plan.DebugHZBRejectCountBuffer;
		resources.DebugHZBRejectVisibleMeshletBufferAddress = plan.DebugHZBRejectVisibleMeshletBufferAddress;

		const uint32_t cullViewCount = hasShadowCastingLight ? 1u + ShadowCascadeCount : 1u;

		AddPreDepthPass(resources, sceneDepthRG, preDepthBindings);
		AddHZBBuildPass(sceneDepthRG, hzbRG, "HZBBuildPhase1");
		AddMeshletCullPhase2Pass(plan, frameIndex, cullViewCount, instanceBufferAddress, hzbRG);
		AddPreDepthPhase2Pass(resources, sceneDepthRG, preDepthBindings);
		AddHZBBuildPass(sceneDepthRG, hzbRG, "HZBBuildFinal");
		AddShadowPasses(resources, hasShadowCastingLight, shadowMapRG, shadowBindings);

		const uint32_t debugLineVertexCount = UpdateDebugCullingLines(frameIndex, useGPUCulling);

		// Sky and ForwardGeometry declare the same SceneColor/SceneDepth
		// attachment set as each other and as DebugLines below, so
		// RenderGraph::Compile() folds this consecutive, identical-attachment
		// run into one Dynamic Rendering scope automatically (see
		// RenderGraph.md) -- registration order matters here, not just which
		// methods get called.
		AddSkyPass(sceneColorRG, sceneDepthRG);
		AddForwardGeometryPass(resources, sceneColorRG, sceneDepthRG, hasShadowCastingLight, shadowMapRG);
		AddDebugLinePass(sceneColorRG, sceneDepthRG, frameIndex, debugLineVertexCount, useGPUCulling);
		AddHZBRejectDebugPass(sceneColorRG, sceneDepthRG, frameIndex, resources);

		if (m_DebugVisualizeHZB)
		{
			AddHZBDebugPass(hzbRG, compositeOutputRG, frameIndex);
		}
		else
		{
			AddCompositePass(sceneColorRG, compositeOutputRG);
		}

		CompileAndSubmitFrame(frameIndex);
	}

	void HybridDeferredSceneRenderer::OnImGuiRender()
	{
		ImGui::Begin("Renderer");
		{
			// GPU culling forces indirect submission, so the Direct/Indirect
			// combo below only matters when it's off. Disabled rather than
			// hidden during a benchmark run (SetGPUCulling/SetCompactMode) so
			// its last-applied value stays visible instead of looking stale.
			ImGui::BeginDisabled(m_SubmissionLockedForBenchmark);
			ImGui::Checkbox("GPU Culling", &m_UseGPUCulling);
			if (m_UseGPUCulling)
			{
				ImGui::Checkbox("Freeze culling view", &m_FreezeCullingView);
				// Debug-only acceptance check for the "holes in shadows without
				// the near-plane fix" known risk -- see m_DebugDisableNearPlaneSkip.
				// Expect visible shadow holes near the camera while this is on.
				ImGui::Checkbox("Debug: disable shadow near-plane skip", &m_DebugDisableNearPlaneSkip);
				// Compact allocates slots atomically (consumed via
				// DrawIndexedIndirectCount) instead of every instance writing
				// a fixed slot, which can flicker draw order; ZeroInstance is
				// the deterministic reference to compare against.
				static const char* compactionModes[] = { "ZeroInstance", "Compact" };
				int compactionMode = m_UseCompactMode ? 1 : 0;
				if (ImGui::Combo("Compaction", &compactionMode, compactionModes, 2))
				{
					m_UseCompactMode = (compactionMode == 1);
				}
				if (m_UseCompactMode)
				{
					ImGui::Checkbox("Draw by meshlet", &m_UseMeshletDraws);
					if (m_UseMeshletDraws && !m_MeshletDrawCapacitySupported)
					{
						ImGui::TextUnformatted("Meshlet draw capacity exceeded. Drawing by instance.");
					}
					if (m_UseMeshletDraws)
					{
						ImGui::Checkbox("Subgroup compaction", &m_UseSubgroupCompaction);
						ImGui::Checkbox("Cone culling", &m_UseConeCulling);
						ImGui::Checkbox("Occlusion culling (HZB)", &m_UseHZBOcclusion);
					}
				}
				ImGui::Text("Submission: Indirect (GPU culling)");

				// Draws the main view's and each cascade's frustum, plus an
				// AABB per instance colored by the CPU cull test (green
				// visible, red culled).
				ImGui::Checkbox("Debug: visualize culling", &m_DebugVisualizeCulling);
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
			// Approximate meshlet partition coloring (gl_PrimitiveID/124, see
			// MeshletDebugColor).
			ImGui::Checkbox("Debug: visualize meshlets", &m_DebugVisualizeMeshlets);
			ImGui::Checkbox("Debug: HZB", &m_DebugVisualizeHZB);
			if (m_DebugVisualizeHZB)
			{
				const int32_t maxMip = (int32_t)m_HZBBuilder->GetMipCount() - 1;
				ImGui::SliderInt("HZB mip", &m_DebugHZBMip, 0, maxMip);
			}
			ImGui::Text("HZB mip reduction: %s", m_HZBBuilder->UsesMinmaxSampler() ? "VK_SAMPLER_REDUCTION_MODE_MAX" : "4 texel fetches (fallback)");
			// Routes the main view's meshlet work into Phase2 so its draws/
			// HZB build are exercised with the real image unchanged.
			// Cascades always stay on Phase1 (Shadow never reads Phase2).
			ImGui::Checkbox("Debug: force all to phase 2", &m_DebugForceAllToPhase2);
			// Draws every meshlet Phase2's dispatch finally drops as HZB-
			// occluded with a translucent red overlay (AddHZBRejectDebugPass),
			// depth-tested against the real SceneDepth but never writing it --
			// a visible patch with nothing really in front of it is a
			// false-positive occlusion. Only meaningful alongside "Occlusion
			// culling (HZB)" above.
			ImGui::Checkbox("Debug: visualize HZB rejects", &m_DebugVisualizeHZBRejects);
			if (m_DebugVisualizeHZBRejects && !m_UseHZBOcclusion)
			{
				ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.2f, 1.0f), "No effect: enable \"Occlusion culling (HZB)\" too.");
			}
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
			// ReadVisibleCounts (see Render()). Both compaction modes track
			// these the same way. Shown whenever GPU culling has produced a
			// readback, even mid-benchmark.
			if (m_UseGPUCulling && !m_CullStatsCache.empty())
			{
				const uint32_t totalInstances = m_RenderScene ? m_RenderScene->GetInstanceCount() : 0u;
				const uint32_t totalTriangles = m_RenderScene ? m_RenderScene->GetTotalTriangleCount() : 0u;
				const uint32_t triangleBase = m_CullStatsViewCount * RasterBucketCount;
				const uint32_t mainVisible = m_CullStatsCache[0] + m_CullStatsCache[1] + m_CullStatsCache[2] + m_CullStatsCache[3];
				const uint32_t mainVisibleTriangles = m_CullStatsCache[triangleBase] + m_CullStatsCache[triangleBase + 1]
					+ m_CullStatsCache[triangleBase + 2] + m_CullStatsCache[triangleBase + 3];
				ImGui::Text("Visible instances (main view): %u / %u", mainVisible, totalInstances);
				if (m_UseCompactMode)
				{
					const uint32_t drawBase = triangleBase * 2u;
					uint32_t emittedDraws = 0;
					for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
					{
						const uint32_t drawCount = m_CullStatsCache[drawBase + bucket];
						emittedDraws += drawCount != 0 ? drawCount : m_CullStatsCache[bucket];
					}
					ImGui::Text("Indirect commands (main view): %u", emittedDraws);
					if (m_UseMeshletDraws)
					{
						uint32_t meshletsCulledByFrustum = 0, meshletsCulledByCone = 0, meshletsOccludedByHZB = 0;
						GetMeshletCullStats(meshletsCulledByFrustum, meshletsCulledByCone, meshletsOccludedByHZB);
						ImGui::Text("Meshlets culled by frustum (main view): %u", meshletsCulledByFrustum);
						if (m_UseConeCulling)
						{
							ImGui::Text("Meshlets culled by cone (main view): %u", meshletsCulledByCone);
						}
						ImGui::Text("Meshlets occluded by HZB (main view): %u", meshletsOccludedByHZB);
						if (m_UseHZBOcclusion)
						{
							uint32_t meshletsDrawnPhase1 = 0, meshletsDrawnPhase2 = 0;
							GetMeshletDrawnByPhaseStats(meshletsDrawnPhase1, meshletsDrawnPhase2);
							ImGui::Text("Meshlets drawn via Phase1 (main view): %u", meshletsDrawnPhase1);
							ImGui::Text("Meshlets drawn via Phase2 (main view): %u", meshletsDrawnPhase2);
						}
					}
				}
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

			// Sanity-checks WorldBoundingSphere radii before trusting them for
			// meshlet/frustum culling -- an absurd outlier here (e.g. a sphere
			// built from the wrong space) would otherwise show up only as
			// confusing culling behaviour later. Reads RenderScene's cached
			// CPU instance array (see SetCacheInstanceDataForDebug in Render()),
			// not GPU state.
			ImGui::Checkbox("Debug: sphere sanity stats", &m_ShowSphereSanityStats);
			if (m_ShowSphereSanityStats)
			{
				const std::span<const GPUInstanceData> instances = m_RenderScene
					? m_RenderScene->GetLastInstanceDataCPU()
					: std::span<const GPUInstanceData>{};
				if (instances.empty())
				{
					ImGui::TextDisabled("(no cached instance data yet -- wait a frame)");
				}
				else
				{
					// Scene bounds is a transient fold over this frame's
					// instance world spheres purely for the outlier check
					// below -- not a persistent scene-bounds system.
					glm::vec3 sceneMin(std::numeric_limits<float>::max());
					glm::vec3 sceneMax(std::numeric_limits<float>::lowest());
					std::vector<float> radii;
					radii.reserve(instances.size());
					for (const GPUInstanceData& instance : instances)
					{
						const glm::vec3 center(instance.WorldBoundingSphere);
						const float radius = instance.WorldBoundingSphere.w;
						radii.push_back(radius);
						sceneMin = glm::min(sceneMin, center - radius);
						sceneMax = glm::max(sceneMax, center + radius);
					}
					const float sceneDiagonal = glm::length(sceneMax - sceneMin);

					std::vector<float> sortedRadii = radii;
					std::sort(sortedRadii.begin(), sortedRadii.end());
					const float minRadius = sortedRadii.front();
					const float maxRadius = sortedRadii.back();
					const float medianRadius = sortedRadii[sortedRadii.size() / 2];

					uint32_t outlierCount = 0;
					for (float radius : radii)
					{
						if (radius > sceneDiagonal)
						{
							++outlierCount;
						}
					}

					ImGui::Text("Bounding sphere radius: min %.3f, median %.3f, max %.3f", minRadius, medianRadius, maxRadius);
					ImGui::Text("Scene diagonal (instance world spheres): %.3f", sceneDiagonal);
					ImGui::Text("Outliers (radius > scene diagonal): %u / %zu", outlierCount, radii.size());

					constexpr int histogramBucketCount = 32;
					float histogram[histogramBucketCount] = {};
					const float range = (maxRadius - minRadius) > 0.0001f ? (maxRadius - minRadius) : 1.0f;
					for (float radius : radii)
					{
						const int bucket = std::clamp(
							static_cast<int>((radius - minRadius) / range * (histogramBucketCount - 1)), 0, histogramBucketCount - 1);
						histogram[bucket] += 1.0f;
					}
					ImGui::PlotHistogram("Radius histogram", histogram, histogramBucketCount, 0, nullptr, 0.0f, FLT_MAX, ImVec2(0.0f, 80.0f));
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
				ImGui::Text("Geometry pool meshlets: %s / %s",
					utils::BytesToString(poolStats.UsedMeshletBytes).c_str(),
					utils::BytesToString(poolStats.CapacityMeshletBytes).c_str());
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
