#include "pch.h"
#include "HybridDeferredSceneRenderer.h"

#include "Asset/ClusterHierarchy/ClusterLodValidation.h"
#include "Core/Profiler.h"
#include "ImGui/ImGuiUI.h"
#include "Renderer/RHI/Command/ComputeCommandList.h"
#include "Renderer/RHI/Command/GraphicsCommandList.h"
#include "Renderer/Core/RenderQueueManager.h"
#include "Renderer/Core/Renderer.h"
#include "Renderer/RHI/Pipeline/ComputePipeline.h"
#include "Renderer/Core/RendererContext.h"
#include "Renderer/Core/RendererResources.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/RHI/ResourceManager.h"
#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <chrono>
#include <limits>
#include <utility>

namespace cerberus
{
	namespace
	{
		struct RasterBucketConfiguration
		{
			const char* PreDepthShader;
			const char* PreDepthMeshShader;
			const char* ShadowShader;
			const char* ForwardShader;
			CullMode Culling;
		};
		constexpr std::array<RasterBucketConfiguration, RasterBucketCount> RasterBuckets{{
			{ "PreDepth", "PreDepthMesh", "Shadow", "ForwardPBR", CullMode::Back },
			{ "PreDepth", "PreDepthMesh", "Shadow", "ForwardPBR", CullMode::None },
			{ "PreDepthMasked", "PreDepthMaskedMesh", "ShadowMasked", "ForwardPBRMasked", CullMode::Back },
			{ "PreDepthMasked", "PreDepthMaskedMesh", "ShadowMasked", "ForwardPBRMasked", CullMode::None }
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
		constexpr uint32_t VisibilityDebugBufferBinding = 0;
		constexpr uint32_t MaterialResolveVisibilityBinding = 3;
		constexpr uint32_t MaterialResolveAlbedoBinding = 4;
		constexpr uint32_t MaterialResolveNormalBinding = 5;
		constexpr uint32_t MaterialResolveRoughnessMetalnessBinding = 6;
		constexpr uint32_t MaterialResolveSceneColorBinding = 7;
		constexpr uint32_t GBufferDebugAlbedoBinding = 0;
		constexpr uint32_t GBufferDebugNormalBinding = 1;
		constexpr uint32_t GBufferDebugRoughnessMetalnessBinding = 2;
		// Lighting/shadow/environment bindings reuse the Hybrid*Binding constants above
		// (Common/Lighting.glsl and Common/Shadow.glsl hardcode those exact slots); these four
		// are local to this pipeline, which has no MaterialTable/MaterialTextures to conflict with.
		constexpr uint32_t DeferredLightingVisibilityBinding = 1;
		constexpr uint32_t DeferredLightingSceneDepthBinding = 2;
		constexpr uint32_t DeferredLightingAlbedoBinding = 8;
		constexpr uint32_t DeferredLightingNormalBinding = 9;
		constexpr uint32_t DeferredLightingRoughnessMetalnessBinding = 10;
		constexpr uint32_t DeferredLightingSceneColorBinding = 11;

		// Matches Common/MeshletData.glsl's InvalidVisibilityId -- the
		// visibility buffer's clear value, read back by the debug view.
		constexpr uint32_t InvalidVisibilityId = 0xFFFFFFFFu;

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
		m_RenderScene = CreateScope<RenderScene>(m_Specification.GeometryPool);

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
			&& !shaderLibrary.Contains("HZBDebug") && !shaderLibrary.Contains("HZBRejectDebug") && !shaderLibrary.Contains("VisibilityDebug")
			&& !shaderLibrary.Contains("MaterialResolve") && !shaderLibrary.Contains("GBufferDebug")
			&& !shaderLibrary.Contains("DeferredLighting"),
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

		// "Debug: visualize visibility buffer" view -- same fullscreen-triangle
		// vertex shader as HZBDebug/Composite, own fragment shader.
		ShaderSpecification visibilityDebugShaderSpecification;
		visibilityDebugShaderSpecification.Name = "VisibilityDebug";
		visibilityDebugShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Composite/Composite.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Debug/VisibilityDebug.frag" }
		};
		shaderLibrary.Load(visibilityDebugShaderSpecification, true);

		// Compute-based Deferred base pass: resolves VisibilityBuffer into the thin GBuffer.
		ShaderSpecification materialResolveShaderSpecification;
		materialResolveShaderSpecification.Name = "MaterialResolve";
		materialResolveShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Deferred/MaterialResolve.comp" }
		};
		shaderLibrary.Load(materialResolveShaderSpecification, true);

		// "Debug: visualize GBuffer" view -- same fullscreen-triangle vertex shader as
		// HZBDebug/VisibilityDebug/Composite, own fragment shader.
		ShaderSpecification gBufferDebugShaderSpecification;
		gBufferDebugShaderSpecification.Name = "GBufferDebug";
		gBufferDebugShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Composite/Composite.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Debug/GBufferDebug.frag" }
		};
		shaderLibrary.Load(gBufferDebugShaderSpecification, true);

		// Deferred lighting: shades the thin GBuffer and adds onto Material Resolve's emission.
		ShaderSpecification deferredLightingShaderSpecification;
		deferredLightingShaderSpecification.Name = "DeferredLighting";
		deferredLightingShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Deferred/DeferredLighting.comp" }
		};
		shaderLibrary.Load(deferredLightingShaderSpecification, true);

		ShaderSpecification shadowShaderSpecification;
		shadowShaderSpecification.Name = "Shadow";
		shadowShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/Shadow/Shadow.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/Shadow/Shadow.frag" }
		};
		shaderLibrary.Load(shadowShaderSpecification, true);

		// Hybrid's own files: PreDepth.vert/.frag/PreDepthMasked.vert are also the
		// frozen ForwardSceneRenderer's PreDepth stages and must stay untouched.
		ShaderSpecification preDepthShaderSpecification;
		preDepthShaderSpecification.Name = "PreDepth";
		preDepthShaderSpecification.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/PreDepth/HybridPreDepth.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/PreDepth/HybridPreDepth.frag" }
		};
		shaderLibrary.Load(preDepthShaderSpecification, true);

		ShaderSpecification maskedPreDepth;
		maskedPreDepth.Name = "PreDepthMasked";
		maskedPreDepth.Stages = {
			{ VK_SHADER_STAGE_VERTEX_BIT, "engine://Shaders/PreDepth/HybridPreDepthMasked.vert" },
			{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/PreDepth/HybridPreDepthMasked.frag" }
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

		// Alternative PreDepth rasterization path, reusing the same
		// HybridPreDepth(Masked).frag unchanged. Only loaded with device
		// support, since VK_SHADER_STAGE_MESH_BIT_EXT shader modules need VK_EXT_mesh_shader enabled.
		const bool supportsMeshShaders = RendererContext::GetCurrentDevice()->SupportsMeshShaders();
		if (supportsMeshShaders)
		{
			ShaderSpecification preDepthMeshShaderSpecification;
			preDepthMeshShaderSpecification.Name = "PreDepthMesh";
			preDepthMeshShaderSpecification.Stages = {
				{ VK_SHADER_STAGE_MESH_BIT_EXT, "engine://Shaders/PreDepth/HybridPreDepth.mesh" },
				{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/PreDepth/HybridPreDepth.frag" }
			};
			shaderLibrary.Load(preDepthMeshShaderSpecification, true);

			ShaderSpecification maskedPreDepthMeshShaderSpecification;
			maskedPreDepthMeshShaderSpecification.Name = "PreDepthMaskedMesh";
			maskedPreDepthMeshShaderSpecification.Stages = {
				{ VK_SHADER_STAGE_MESH_BIT_EXT, "engine://Shaders/PreDepth/HybridPreDepthMasked.mesh" },
				{ VK_SHADER_STAGE_FRAGMENT_BIT, "engine://Shaders/PreDepth/HybridPreDepthMasked.frag" }
			};
			shaderLibrary.Load(maskedPreDepthMeshShaderSpecification, true);
		}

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
		// Material Resolve accumulates emission directly into SceneColor via imageStore.
		colorTarget.Storage = true;
		colorTarget.ClearColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
		m_SceneColor = ResourceManager::CreateRenderTarget(colorTarget);
		RecreateForcedGeneralStorageView(m_SceneColor, m_SceneColorStorageView);

		RenderTargetProperties depthTarget;
		depthTarget.DebugName = "Hybrid Depth";
		depthTarget.Format = ImageFormat::DEPTH32F;
		depthTarget.Width = m_ViewportResolution.x;
		depthTarget.Height = m_ViewportResolution.y;
		depthTarget.Resizable = true;
		// HZBBuilder samples SceneDepth for its mip 0 reduction.
		depthTarget.ShaderResource = true;
		m_SceneDepth = ResourceManager::CreateRenderTarget(depthTarget);

		RenderTargetProperties visibilityBufferTarget;
		visibilityBufferTarget.DebugName = "Hybrid Visibility Buffer";
		visibilityBufferTarget.Format = ImageFormat::R32_UINT;
		visibilityBufferTarget.Width = m_ViewportResolution.x;
		visibilityBufferTarget.Height = m_ViewportResolution.y;
		visibilityBufferTarget.Resizable = true;
		// Sampled by the material resolve pass and the debug view.
		visibilityBufferTarget.ShaderResource = true;
		// BuildColorClearValue reads these bits as uint32 (Image::IsUnsignedIntegerFormat),
		// so InvalidVisibilityId's bit pattern must be stored via bit_cast, not as a float literal.
		visibilityBufferTarget.ClearColor = glm::vec4(std::bit_cast<float>(InvalidVisibilityId), 0.0f, 0.0f, 0.0f);
		m_VisibilityBuffer = ResourceManager::CreateRenderTarget(visibilityBufferTarget);

		RenderTargetProperties compositeTarget;
		compositeTarget.DebugName = "Hybrid Composite";
		compositeTarget.Format = ImageFormat::RGBA;
		compositeTarget.Width = m_ViewportResolution.x;
		compositeTarget.Height = m_ViewportResolution.y;
		compositeTarget.Resizable = true;
		compositeTarget.ShaderResource = true;
		// Enable transfer-source usage for editor screenshot readback.
		compositeTarget.TransferSource = true;
		m_CompositeOutput = ResourceManager::CreateRenderTarget(compositeTarget);

		// Material Resolve's thin GBuffer; each target is written once per pixel via
		// imageStore and never used as a Dynamic Rendering attachment.
		RenderTargetProperties gBufferAlbedoTarget;
		gBufferAlbedoTarget.DebugName = "Hybrid GBuffer Albedo";
		gBufferAlbedoTarget.Format = ImageFormat::RGBA;
		gBufferAlbedoTarget.Width = m_ViewportResolution.x;
		gBufferAlbedoTarget.Height = m_ViewportResolution.y;
		gBufferAlbedoTarget.Resizable = true;
		gBufferAlbedoTarget.ShaderResource = true;
		gBufferAlbedoTarget.Storage = true;
		m_GBufferAlbedo = ResourceManager::CreateRenderTarget(gBufferAlbedoTarget);
		RecreateForcedGeneralStorageView(m_GBufferAlbedo, m_GBufferAlbedoStorageView);

		RenderTargetProperties gBufferNormalTarget = gBufferAlbedoTarget;
		gBufferNormalTarget.DebugName = "Hybrid GBuffer Normal";
		gBufferNormalTarget.Format = ImageFormat::RG16_SNORM;
		m_GBufferNormal = ResourceManager::CreateRenderTarget(gBufferNormalTarget);
		RecreateForcedGeneralStorageView(m_GBufferNormal, m_GBufferNormalStorageView);

		RenderTargetProperties gBufferRoughnessMetalnessTarget = gBufferAlbedoTarget;
		gBufferRoughnessMetalnessTarget.DebugName = "Hybrid GBuffer Roughness/Metalness";
		gBufferRoughnessMetalnessTarget.Format = ImageFormat::RG8;
		m_GBufferRoughnessMetalness = ResourceManager::CreateRenderTarget(gBufferRoughnessMetalnessTarget);
		RecreateForcedGeneralStorageView(m_GBufferRoughnessMetalness, m_GBufferRoughnessMetalnessStorageView);

		// Separate depth targets avoid requiring 2D-array image views.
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
		// BlendEnabled=false, same OneZero-is-never-applied convention as Sky/Geometry/Composite below.
		preDepthPipelineSpecification.ColorAttachments = { { ImageFormat::R32_UINT, BlendMode::OneZero, false } };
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
		// Dynamic rendering requires matching depth formats even when depth testing is disabled.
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

		if (supportsMeshShaders)
		{
			// Same depth/color attachment state as preDepthPipelineSpecification --
			// the mesh path writes the identical SceneDepth/VisibilityBuffer
			// targets, just via a Mesh+Fragment pipeline instead of Vertex+Fragment.
			// No vertex input either way: Pipeline.cpp already handles an empty Layout correctly.
			for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
			{
				const auto& configuration = RasterBuckets[bucket];
				auto preDepthMesh = preDepthPipelineSpecification;
				preDepthMesh.Shader = shaderLibrary.Get(configuration.PreDepthMeshShader);
				preDepthMesh.CullMode = configuration.Culling;
				preDepthMesh.DebugName = "PreDepth mesh bucket " + std::to_string(bucket);
				m_PreDepthMeshBucketPipelines[bucket] = ResourceManager::CreateGraphicsPipeline(preDepthMesh);
			}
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

		PipelineSpecification visibilityDebugPipelineSpecification;
		visibilityDebugPipelineSpecification.DebugName = "Hybrid Visibility Debug";
		visibilityDebugPipelineSpecification.Shader = shaderLibrary.Get("VisibilityDebug");
		visibilityDebugPipelineSpecification.ColorAttachments = { { ImageFormat::RGBA, BlendMode::OneZero, false } };
		visibilityDebugPipelineSpecification.CullMode = CullMode::None;
		visibilityDebugPipelineSpecification.DepthTest = false;
		visibilityDebugPipelineSpecification.DepthWrite = false;
		m_VisibilityDebugPipeline = ResourceManager::CreateGraphicsPipeline(visibilityDebugPipelineSpecification);

		BindGroupLayout::BindGroupLayoutInfo visibilityDebugLayout;
		visibilityDebugLayout.Set = 0;
		visibilityDebugLayout.ImageSamplers = {
			ImageBinding("VisibilityBuffer", VisibilityDebugBufferBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT)
		};
		m_VisibilityDebugBindGroupLayout = ResourceManager::CreateBindGroupLayout(visibilityDebugLayout);
		m_VisibilityDebugBindGroup = ResourceManager::CreateBindGroup({ m_VisibilityDebugBindGroupLayout, DescriptorAllocationLifetime::Persistent });

		PipelineSpecification gBufferDebugPipelineSpecification;
		gBufferDebugPipelineSpecification.DebugName = "Hybrid GBuffer Debug";
		gBufferDebugPipelineSpecification.Shader = shaderLibrary.Get("GBufferDebug");
		gBufferDebugPipelineSpecification.ColorAttachments = { { ImageFormat::RGBA, BlendMode::OneZero, false } };
		gBufferDebugPipelineSpecification.CullMode = CullMode::None;
		gBufferDebugPipelineSpecification.DepthTest = false;
		gBufferDebugPipelineSpecification.DepthWrite = false;
		m_GBufferDebugPipeline = ResourceManager::CreateGraphicsPipeline(gBufferDebugPipelineSpecification);

		BindGroupLayout::BindGroupLayoutInfo gBufferDebugLayout;
		gBufferDebugLayout.Set = 0;
		gBufferDebugLayout.ImageSamplers = {
			ImageBinding("GBufferAlbedo", GBufferDebugAlbedoBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT),
			ImageBinding("GBufferNormal", GBufferDebugNormalBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT),
			ImageBinding("GBufferRoughnessMetalness", GBufferDebugRoughnessMetalnessBinding, 1, VK_SHADER_STAGE_FRAGMENT_BIT)
		};
		m_GBufferDebugBindGroupLayout = ResourceManager::CreateBindGroupLayout(gBufferDebugLayout);
		m_GBufferDebugBindGroup = ResourceManager::CreateBindGroup({ m_GBufferDebugBindGroupLayout, DescriptorAllocationLifetime::Persistent });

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

		// Blend rejected meshlets against scene depth without writing depth or affecting HZB.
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

		// Compute-based Deferred base pass: same CameraData/MaterialTable/MaterialTextures
		// bindings as Geometry above (binding points matching Common/RasterMaterial.glsl),
		// plus VisibilityBuffer and the thin GBuffer/SceneColor storage images.
		BindGroupLayout::BindGroupLayoutInfo materialResolveLayout;
		materialResolveLayout.Set = 0;
		materialResolveLayout.UniformBuffers = {
			BufferBinding("CameraData", HybridCameraBinding, VK_SHADER_STAGE_ALL)
		};
		materialResolveLayout.StorageBuffers = {
			BufferBinding("MaterialTable", HybridMaterialBinding, VK_SHADER_STAGE_ALL)
		};
		materialResolveLayout.ImageSamplers = {
			ImageBinding("MaterialTextures", HybridTextureBinding,
				m_RenderScene->GetTextureRegistry().GetCapacity(), VK_SHADER_STAGE_COMPUTE_BIT, true),
			ImageBinding("VisibilityBuffer", MaterialResolveVisibilityBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT)
		};
		materialResolveLayout.ImageStorages = {
			ImageBinding("GBufferAlbedo", MaterialResolveAlbedoBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("GBufferNormal", MaterialResolveNormalBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("GBufferRoughnessMetalness", MaterialResolveRoughnessMetalnessBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("SceneColor", MaterialResolveSceneColorBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT)
		};
		m_MaterialResolveBindGroupLayout = ResourceManager::CreateBindGroupLayout(materialResolveLayout);
		m_MaterialResolveBindGroup = ResourceManager::CreateBindGroup({ m_MaterialResolveBindGroupLayout, DescriptorAllocationLifetime::Persistent });
		m_MaterialResolvePipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("MaterialResolve"));

		// Compute-based Deferred lighting pass: CameraData plus the lighting/shadow/environment
		// bindings Common/Lighting.glsl and Common/Shadow.glsl hardcode (same slots as Geometry
		// above), plus VisibilityBuffer/SceneDepth/GBuffer reads and a SceneColor read-write.
		BindGroupLayout::BindGroupLayoutInfo deferredLightingLayout;
		deferredLightingLayout.Set = 0;
		deferredLightingLayout.UniformBuffers = {
			BufferBinding("CameraData", HybridCameraBinding, VK_SHADER_STAGE_ALL),
			BufferBinding("ForwardLightingData", HybridLightingBinding, VK_SHADER_STAGE_ALL),
			BufferBinding("ShadowData", HybridShadowDataBinding, VK_SHADER_STAGE_ALL)
		};
		deferredLightingLayout.ImageSamplers = {
			ImageBinding("VisibilityBuffer", DeferredLightingVisibilityBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("SceneDepth", DeferredLightingSceneDepthBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("EnvironmentRadiance", HybridRadianceBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("EnvironmentIrradiance", HybridIrradianceBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("ShadowMaps", HybridShadowMapBinding, ShadowCascadeCount, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("GBufferAlbedo", DeferredLightingAlbedoBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("GBufferNormal", DeferredLightingNormalBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT),
			ImageBinding("GBufferRoughnessMetalness", DeferredLightingRoughnessMetalnessBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT)
		};
		deferredLightingLayout.ImageStorages = {
			ImageBinding("SceneColor", DeferredLightingSceneColorBinding, 1, VK_SHADER_STAGE_COMPUTE_BIT)
		};
		m_DeferredLightingBindGroupLayout = ResourceManager::CreateBindGroupLayout(deferredLightingLayout);
		m_DeferredLightingBindGroup = ResourceManager::CreateBindGroup({ m_DeferredLightingBindGroupLayout, DescriptorAllocationLifetime::Persistent });
		m_DeferredLightingPipeline = ResourceManager::CreateComputePipeline(shaderLibrary.Get("DeferredLighting"));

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

		BindGroup* materialResolveBindGroup = ResourceManager::GetBindGroup(m_MaterialResolveBindGroup);
		CORE_ASSERT(materialResolveBindGroup, "Failed to create Hybrid MaterialResolve bind group");
		materialResolveBindGroup->SetUniformBuffer(m_CameraBufferSet, HybridCameraBinding);
		materialResolveBindGroup->SetStorageBuffer(m_MaterialBufferSet, HybridMaterialBinding);

		BindGroup* deferredLightingBindGroup = ResourceManager::GetBindGroup(m_DeferredLightingBindGroup);
		CORE_ASSERT(deferredLightingBindGroup, "Failed to create Hybrid DeferredLighting bind group");
		deferredLightingBindGroup->SetUniformBuffer(m_CameraBufferSet, HybridCameraBinding);
		deferredLightingBindGroup->SetUniformBuffer(m_LightingBufferSet, HybridLightingBinding);
		deferredLightingBindGroup->SetUniformBuffer(m_ShadowBufferSet, HybridShadowDataBinding);

		UpdateShadowMapBindings(false);
		UpdateTextureTable();
		UpdateEnvironmentBindings();

		// Owns its own compute pipeline + per-frame CullView/args buffers,
		// independent of every other raster resource above.
		m_SceneVisibility = CreateScope<SceneVisibility>();

		// Sized from SceneDepth above, so must be created after it.
		m_HZBBuilder = CreateScope<HZBBuilder>();
		RenderTargetTexture* sceneDepthForHZB = ResourceManager::GetRenderTarget(m_SceneDepth);
		CORE_ASSERT(sceneDepthForHZB, "Invalid Hybrid SceneDepth");
		m_HZBBuilder->Resize(sceneDepthForHZB->GetImageView(), m_ViewportResolution.x, m_ViewportResolution.y);
		m_SceneVisibility->SetHZBView(m_HZBBuilder->GetFullChainSampledView());
	}

	void HybridDeferredSceneRenderer::RecreateForcedGeneralStorageView(Handle<RenderTargetTexture> target, Handle<ImageView>& storageView)
	{
		RenderTargetTexture* texture = ResourceManager::GetRenderTarget(target);
		CORE_ASSERT(texture, "Invalid render target for a forced-GENERAL storage view");

		if (storageView.IsValid())
		{
			ResourceManager::DestroyImageView(storageView);
		}

		ImageViewProperties storageViewProperties;
		storageViewProperties.Image = texture->GetImage();
		storageViewProperties.BaseMip = 0;
		storageViewProperties.MipCount = 1;
		storageViewProperties.BaseLayer = 0;
		storageViewProperties.LayerCount = 1;
		storageViewProperties.ViewType = ImageViewType::Image2D;
		storageViewProperties.SamplerSpec.ShaderResource = false;
		storageViewProperties.ForcedDescriptorLayout = VK_IMAGE_LAYOUT_GENERAL;
		storageView = ResourceManager::CreateImageView(storageViewProperties);
		ImageView* storageViewPtr = ResourceManager::GetImageView(storageView);
		CORE_ASSERT(storageViewPtr, "Failed to create a forced-GENERAL storage view");
		storageViewPtr->Invalidate();
	}

	void HybridDeferredSceneRenderer::DestroyRasterResources()
	{
		m_SceneVisibility.reset();
		m_HZBBuilder.reset();
		m_DebugLineRenderer.reset();

		for (uint32_t bucket = 1; bucket < RasterBucketCount; ++bucket)
		{
			ResourceManager::DestroyGraphicsPipeline(m_PreDepthBucketPipelines[bucket]);
			ResourceManager::DestroyGraphicsPipeline(m_ShadowBucketPipelines[bucket]);
			ResourceManager::DestroyGraphicsPipeline(m_ForwardBucketPipelines[bucket]);
		}
		// All four, unlike the loop above: every mesh bucket pipeline was
		// created independently (no bucket-0 aliasing), and only when
		// Device::SupportsMeshShaders() -- IsValid() guards the other case.
		for (Handle<GraphicsPipeline>& preDepthMeshPipeline : m_PreDepthMeshBucketPipelines)
		{
			if (preDepthMeshPipeline.IsValid())
			{
				ResourceManager::DestroyGraphicsPipeline(preDepthMeshPipeline);
			}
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
		if (m_MaterialResolveBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_MaterialResolveBindGroup);
		}
		if (m_GBufferDebugBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_GBufferDebugBindGroup);
		}
		if (m_DeferredLightingBindGroup.IsValid())
		{
			ResourceManager::DestroyBindGroup(m_DeferredLightingBindGroup);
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
		if (m_MaterialResolveBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_MaterialResolveBindGroupLayout);
		}
		if (m_GBufferDebugBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_GBufferDebugBindGroupLayout);
		}
		if (m_DeferredLightingBindGroupLayout.IsValid())
		{
			ResourceManager::DestroyBindGroupLayout(m_DeferredLightingBindGroupLayout);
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
		if (m_ClusterValidationPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_ClusterValidationPipeline);
			m_ClusterValidationPipeline = {};
		}
		m_ClusterValidationRequested = false;
		m_ClusterValidationReport.clear();
		if (m_MaterialResolvePipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_MaterialResolvePipeline);
		}
		if (m_GBufferDebugPipeline.IsValid())
		{
			ResourceManager::DestroyGraphicsPipeline(m_GBufferDebugPipeline);
		}
		if (m_DeferredLightingPipeline.IsValid())
		{
			ResourceManager::DestroyComputePipeline(m_DeferredLightingPipeline);
		}
		if (m_SceneColorStorageView.IsValid())
		{
			ResourceManager::DestroyImageView(m_SceneColorStorageView);
		}
		if (m_SceneColor.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_SceneColor);
		}
		if (m_SceneDepth.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_SceneDepth);
		}
		if (m_VisibilityBuffer.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_VisibilityBuffer);
		}
		if (m_CompositeOutput.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_CompositeOutput);
		}
		if (m_GBufferAlbedoStorageView.IsValid())
		{
			ResourceManager::DestroyImageView(m_GBufferAlbedoStorageView);
		}
		if (m_GBufferAlbedo.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_GBufferAlbedo);
		}
		if (m_GBufferNormalStorageView.IsValid())
		{
			ResourceManager::DestroyImageView(m_GBufferNormalStorageView);
		}
		if (m_GBufferNormal.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_GBufferNormal);
		}
		if (m_GBufferRoughnessMetalnessStorageView.IsValid())
		{
			ResourceManager::DestroyImageView(m_GBufferRoughnessMetalnessStorageView);
		}
		if (m_GBufferRoughnessMetalness.IsValid())
		{
			ResourceManager::DestroyRenderTarget(m_GBufferRoughnessMetalness);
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
		m_VisibilityDebugBindGroup = {};
		m_MaterialResolveBindGroup = {};
		m_GBufferDebugBindGroup = {};
		m_DeferredLightingBindGroup = {};
		m_GeometryBindGroupLayout = {};
		m_SkyBindGroupLayout = {};
		m_PreDepthBindGroupLayout = {};
		m_CompositeBindGroupLayout = {};
		m_DebugLineBindGroupLayout = {};
		m_HZBDebugBindGroupLayout = {};
		m_VisibilityDebugBindGroupLayout = {};
		m_MaterialResolveBindGroupLayout = {};
		m_GBufferDebugBindGroupLayout = {};
		m_DeferredLightingBindGroupLayout = {};
		m_GeometryPipeline = {};
		m_SkyPipeline = {};
		m_PreDepthPipeline = {};
		m_ShadowPipeline = {};
		m_CompositePipeline = {};
		m_DebugLinePipeline = {};
		m_HZBDebugPipeline = {};
		m_HZBRejectDebugPipeline = {};
		m_VisibilityDebugPipeline = {};
		m_MaterialResolvePipeline = {};
		m_GBufferDebugPipeline = {};
		m_DeferredLightingPipeline = {};
		m_SceneColor = {};
		m_SceneColorStorageView = {};
		m_SceneDepth = {};
		m_VisibilityBuffer = {};
		m_CompositeOutput = {};
		m_GBufferAlbedo = {};
		m_GBufferAlbedoStorageView = {};
		m_GBufferNormal = {};
		m_GBufferNormalStorageView = {};
		m_GBufferRoughnessMetalness = {};
		m_GBufferRoughnessMetalnessStorageView = {};
		m_ShadowMaps.fill(Handle<RenderTargetTexture>{});

		auto& shaderLibrary = RendererResources::GetShaderLibrary();
		shaderLibrary.Unload("ForwardPBR");
		shaderLibrary.Unload("ForwardSky");
		shaderLibrary.Unload("PreDepth");
		// Safe to call unconditionally: Unload() is a no-op when the name was never loaded,
		// e.g. on a device without VK_EXT_mesh_shader support.
		shaderLibrary.Unload("PreDepthMesh");
		shaderLibrary.Unload("PreDepthMaskedMesh");
		shaderLibrary.Unload("Composite");
		shaderLibrary.Unload("HZBDebug");
		shaderLibrary.Unload("HZBRejectDebug");
		shaderLibrary.Unload("VisibilityDebug");
		shaderLibrary.Unload("MaterialResolve");
		shaderLibrary.Unload("ValidateClusterHierarchy");
		shaderLibrary.Unload("GBufferDebug");
		shaderLibrary.Unload("DeferredLighting");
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
		RecreateForcedGeneralStorageView(m_SceneColor, m_SceneColorStorageView);

		RenderTargetTexture* sceneDepth = ResourceManager::GetRenderTarget(m_SceneDepth);
		CORE_ASSERT(sceneDepth, "Hybrid SceneDepth is invalid");
		sceneDepth->Resize(width, height);

		RenderTargetTexture* visibilityBuffer = ResourceManager::GetRenderTarget(m_VisibilityBuffer);
		CORE_ASSERT(visibilityBuffer, "Hybrid VisibilityBuffer is invalid");
		visibilityBuffer->Resize(width, height);

		RenderTargetTexture* compositeOutput = ResourceManager::GetRenderTarget(m_CompositeOutput);
		CORE_ASSERT(compositeOutput, "Hybrid CompositeOutput is invalid");
		compositeOutput->Resize(width, height);

		RenderTargetTexture* gBufferAlbedo = ResourceManager::GetRenderTarget(m_GBufferAlbedo);
		CORE_ASSERT(gBufferAlbedo, "Hybrid GBufferAlbedo is invalid");
		gBufferAlbedo->Resize(width, height);
		RecreateForcedGeneralStorageView(m_GBufferAlbedo, m_GBufferAlbedoStorageView);

		RenderTargetTexture* gBufferNormal = ResourceManager::GetRenderTarget(m_GBufferNormal);
		CORE_ASSERT(gBufferNormal, "Hybrid GBufferNormal is invalid");
		gBufferNormal->Resize(width, height);
		RecreateForcedGeneralStorageView(m_GBufferNormal, m_GBufferNormalStorageView);

		RenderTargetTexture* gBufferRoughnessMetalness = ResourceManager::GetRenderTarget(m_GBufferRoughnessMetalness);
		CORE_ASSERT(gBufferRoughnessMetalness, "Hybrid GBufferRoughnessMetalness is invalid");
		gBufferRoughnessMetalness->Resize(width, height);
		RecreateForcedGeneralStorageView(m_GBufferRoughnessMetalness, m_GBufferRoughnessMetalnessStorageView);

		m_HZBBuilder->Resize(sceneDepth->GetImageView(), width, height);
		m_SceneVisibility->SetHZBView(m_HZBBuilder->GetFullChainSampledView());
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

	bool HybridDeferredSceneRenderer::RegisterMeshInstances(
		RenderObjectID renderObjectID,
		const Ref<Mesh>& mesh,
		const Ref<MaterialTable>& materialTable,
		const glm::mat4& baseTransform,
		std::span<const InstanceTransform> instanceTransforms)
	{
		CORE_ASSERT(m_RenderScene, "RenderScene is not initialized");
		return m_RenderScene->RegisterMeshInstances(renderObjectID, mesh, materialTable, baseTransform, instanceTransforms);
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
		lightingData.DirectionalLightParameters.y = (m_DebugView == DebugView::ShadowCascades) ? 1u : 0u;
		lightingData.DirectionalLightParameters.z = (m_DebugView == DebugView::Meshlets) ? 1u : 0u;
		lightingData.DirectionalLightParameters.w = m_ShadowsEnabled ? 0u : 1u;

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
		for (auto group : { m_MaskedPreDepthBindGroup, m_MaskedShadowBindGroup, m_MaterialResolveBindGroup })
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
		BindGroup* deferredLightingBindGroup = ResourceManager::GetBindGroup(m_DeferredLightingBindGroup);
		CORE_ASSERT(radiance && irradiance && skyBindGroup && geometryBindGroup && deferredLightingBindGroup,
			"Invalid Hybrid environment resources");

		skyBindGroup->SetImageView(radiance->GetImageView(), HybridRadianceBinding);
		geometryBindGroup->SetImageView(radiance->GetImageView(), HybridRadianceBinding);
		geometryBindGroup->SetImageView(irradiance->GetImageView(), HybridIrradianceBinding);
		deferredLightingBindGroup->SetImageView(radiance->GetImageView(), HybridRadianceBinding);
		deferredLightingBindGroup->SetImageView(irradiance->GetImageView(), HybridIrradianceBinding);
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

	void HybridDeferredSceneRenderer::UpdateVisibilityDebugBindings()
	{
		// Same reason as UpdateCompositeBindings: VisibilityBuffer's view is recreated on resize.
		RenderTargetTexture* visibilityBuffer = ResourceManager::GetRenderTarget(m_VisibilityBuffer);
		BindGroup* visibilityDebugBindGroup = ResourceManager::GetBindGroup(m_VisibilityDebugBindGroup);
		CORE_ASSERT(visibilityBuffer && visibilityDebugBindGroup, "Invalid Hybrid visibility debug resources");

		visibilityDebugBindGroup->SetImageView(visibilityBuffer->GetImageView(), VisibilityDebugBufferBinding);
	}

	void HybridDeferredSceneRenderer::UpdateMaterialResolveBindings()
	{
		// Same reason as UpdateCompositeBindings: every view here is recreated on resize.
		RenderTargetTexture* visibilityBuffer = ResourceManager::GetRenderTarget(m_VisibilityBuffer);
		RenderTargetTexture* gBufferAlbedo = ResourceManager::GetRenderTarget(m_GBufferAlbedo);
		RenderTargetTexture* gBufferNormal = ResourceManager::GetRenderTarget(m_GBufferNormal);
		RenderTargetTexture* gBufferRoughnessMetalness = ResourceManager::GetRenderTarget(m_GBufferRoughnessMetalness);
		RenderTargetTexture* sceneColor = ResourceManager::GetRenderTarget(m_SceneColor);
		BindGroup* materialResolveBindGroup = ResourceManager::GetBindGroup(m_MaterialResolveBindGroup);
		CORE_ASSERT(visibilityBuffer && gBufferAlbedo && gBufferNormal && gBufferRoughnessMetalness && sceneColor && materialResolveBindGroup,
			"Invalid Hybrid MaterialResolve resources");

		materialResolveBindGroup->SetImageView(visibilityBuffer->GetImageView(), MaterialResolveVisibilityBinding);
		// Storage-write views, forced to GENERAL -- distinct from DeferredLighting/GBufferDebug's
		// sampled views onto these same images.
		materialResolveBindGroup->SetImageView(m_GBufferAlbedoStorageView, MaterialResolveAlbedoBinding);
		materialResolveBindGroup->SetImageView(m_GBufferNormalStorageView, MaterialResolveNormalBinding);
		materialResolveBindGroup->SetImageView(m_GBufferRoughnessMetalnessStorageView, MaterialResolveRoughnessMetalnessBinding);
		materialResolveBindGroup->SetImageView(m_SceneColorStorageView, MaterialResolveSceneColorBinding);
	}

	void HybridDeferredSceneRenderer::UpdateGBufferDebugBindings()
	{
		// Same reason as UpdateCompositeBindings: every view here is recreated on resize.
		RenderTargetTexture* gBufferAlbedo = ResourceManager::GetRenderTarget(m_GBufferAlbedo);
		RenderTargetTexture* gBufferNormal = ResourceManager::GetRenderTarget(m_GBufferNormal);
		RenderTargetTexture* gBufferRoughnessMetalness = ResourceManager::GetRenderTarget(m_GBufferRoughnessMetalness);
		BindGroup* gBufferDebugBindGroup = ResourceManager::GetBindGroup(m_GBufferDebugBindGroup);
		CORE_ASSERT(gBufferAlbedo && gBufferNormal && gBufferRoughnessMetalness && gBufferDebugBindGroup, "Invalid Hybrid GBuffer debug resources");

		gBufferDebugBindGroup->SetImageView(gBufferAlbedo->GetImageView(), GBufferDebugAlbedoBinding);
		gBufferDebugBindGroup->SetImageView(gBufferNormal->GetImageView(), GBufferDebugNormalBinding);
		gBufferDebugBindGroup->SetImageView(gBufferRoughnessMetalness->GetImageView(), GBufferDebugRoughnessMetalnessBinding);
	}

	void HybridDeferredSceneRenderer::UpdateDeferredLightingBindings()
	{
		// Same reason as UpdateCompositeBindings: every view here is recreated on resize.
		RenderTargetTexture* visibilityBuffer = ResourceManager::GetRenderTarget(m_VisibilityBuffer);
		RenderTargetTexture* sceneDepth = ResourceManager::GetRenderTarget(m_SceneDepth);
		RenderTargetTexture* gBufferAlbedo = ResourceManager::GetRenderTarget(m_GBufferAlbedo);
		RenderTargetTexture* gBufferNormal = ResourceManager::GetRenderTarget(m_GBufferNormal);
		RenderTargetTexture* gBufferRoughnessMetalness = ResourceManager::GetRenderTarget(m_GBufferRoughnessMetalness);
		RenderTargetTexture* sceneColor = ResourceManager::GetRenderTarget(m_SceneColor);
		BindGroup* deferredLightingBindGroup = ResourceManager::GetBindGroup(m_DeferredLightingBindGroup);
		CORE_ASSERT(visibilityBuffer && sceneDepth && gBufferAlbedo && gBufferNormal && gBufferRoughnessMetalness && sceneColor && deferredLightingBindGroup,
			"Invalid Hybrid DeferredLighting resources");

		deferredLightingBindGroup->SetImageView(visibilityBuffer->GetImageView(), DeferredLightingVisibilityBinding);
		deferredLightingBindGroup->SetImageView(sceneDepth->GetImageView(), DeferredLightingSceneDepthBinding);
		deferredLightingBindGroup->SetImageView(gBufferAlbedo->GetImageView(), DeferredLightingAlbedoBinding);
		deferredLightingBindGroup->SetImageView(gBufferNormal->GetImageView(), DeferredLightingNormalBinding);
		deferredLightingBindGroup->SetImageView(gBufferRoughnessMetalness->GetImageView(), DeferredLightingRoughnessMetalnessBinding);
		// Storage-write view, forced to GENERAL -- distinct from Composite's sampled view onto the same image.
		deferredLightingBindGroup->SetImageView(m_SceneColorStorageView, DeferredLightingSceneColorBinding);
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

	HybridDeferredSceneRenderer::GBufferMemoryStats HybridDeferredSceneRenderer::GetGBufferMemoryStats() const
	{
		GBufferMemoryStats stats;
		if (RenderTargetTexture* visibilityBuffer = ResourceManager::GetRenderTarget(m_VisibilityBuffer))
		{
			stats.VisibilityBufferBytes = Image::GetImageMemorySize(
				visibilityBuffer->GetFormat(), visibilityBuffer->GetWidth(), visibilityBuffer->GetHeight());
		}
		if (RenderTargetTexture* gBufferAlbedo = ResourceManager::GetRenderTarget(m_GBufferAlbedo))
		{
			stats.GBufferAlbedoBytes = Image::GetImageMemorySize(
				gBufferAlbedo->GetFormat(), gBufferAlbedo->GetWidth(), gBufferAlbedo->GetHeight());
		}
		if (RenderTargetTexture* gBufferNormal = ResourceManager::GetRenderTarget(m_GBufferNormal))
		{
			stats.GBufferNormalBytes = Image::GetImageMemorySize(
				gBufferNormal->GetFormat(), gBufferNormal->GetWidth(), gBufferNormal->GetHeight());
		}
		if (RenderTargetTexture* gBufferRoughnessMetalness = ResourceManager::GetRenderTarget(m_GBufferRoughnessMetalness))
		{
			stats.GBufferRoughnessMetalnessBytes = Image::GetImageMemorySize(
				gBufferRoughnessMetalness->GetFormat(), gBufferRoughnessMetalness->GetWidth(), gBufferRoughnessMetalness->GetHeight());
		}
		return stats;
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

	void HybridDeferredSceneRenderer::GetMeshletDrawnByPhaseStats(uint32_t& outInitialDraws, uint32_t& outRetestDraws) const
	{
		outInitialDraws = 0;
		outRetestDraws = 0;
		if (!m_UseMeshletDraws)
		{
			return;
		}

		if (!m_CullStatsCache.empty())
		{
			const uint32_t drawBase = m_CullStatsViewCount * RasterBucketCount * 2u;
			for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
			{
				outInitialDraws += m_CullStatsCache[drawBase + bucket];
			}
		}

		if (!m_RetestCullStatsCache.empty())
		{
			const uint32_t drawBase = m_RetestCullStatsViewCount * RasterBucketCount * 2u;
			for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
			{
				outRetestDraws += m_RetestCullStatsCache[drawBase + bucket];
			}
		}
	}

	void HybridDeferredSceneRenderer::GetInstanceOcclusionRetestStats(uint32_t& outDeferred, uint32_t& outDroppedAfterRetest) const
	{
		outDeferred = 0;
		outDroppedAfterRetest = 0;
		if (!m_UseMeshletDraws || m_CullStatsCache.empty())
		{
			return;
		}

		const uint32_t countersPerRegion = m_CullStatsViewCount * RasterBucketCount;
		const uint32_t deferredBase = countersPerRegion * 6u;
		const uint32_t droppedBase = countersPerRegion * 7u;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			outDeferred += m_CullStatsCache[deferredBase + bucket];
			if (m_RetestCullStatsViewCount == m_CullStatsViewCount && m_RetestCullStatsCache.size() > droppedBase + bucket)
			{
				outDroppedAfterRetest += m_RetestCullStatsCache[droppedBase + bucket];
			}
		}
	}

	const HybridDeferredSceneRenderer::EffectiveRenderConfiguration& HybridDeferredSceneRenderer::GetCompletedRenderConfiguration() const
	{
		return m_CompletedRenderConfiguration;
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
		UpdateVisibilityDebugBindings();
		UpdateMaterialResolveBindings();
		UpdateGBufferDebugBindings();
		UpdateDeferredLightingBindings();
	}

	void HybridDeferredSceneRenderer::UpdateShadowMapBindings(bool hasShadowCastingLight)
	{
		// Both lighting paths statically reference the sampler array even when the graph skips shadow passes.
		std::array<Handle<ImageView>, ShadowCascadeCount> views;
		if (hasShadowCastingLight)
		{
			for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
			{
				RenderTargetTexture* shadowMap = ResourceManager::GetRenderTarget(m_ShadowMaps[cascadeIndex]);
				CORE_ASSERT(shadowMap, "Invalid shadow map render target");
				views[cascadeIndex] = shadowMap->GetImageView();
			}
		}
		else
		{
			Texture2D* whiteTexture = ResourceManager::GetTexture2D(RendererResources::GetWhiteTexture());
			CORE_ASSERT(whiteTexture, "Missing fallback texture for inactive shadow maps");
			views.fill(whiteTexture->GetImageView());
		}

		ResourceManager::GetBindGroup(m_GeometryBindGroup)->SetImageViewArray(views, views.front(), HybridShadowMapBinding);
		ResourceManager::GetBindGroup(m_DeferredLightingBindGroup)->SetImageViewArray(views, views.front(), HybridShadowMapBinding);
		m_ShadowMapsBound = hasShadowCastingLight;
	}

	bool HybridDeferredSceneRenderer::UpdateShadowCascadesIfNeeded(const SceneRendererCamera& camera)
	{
		CORE_PROFILE_SCOPE("UpdateShadowCascades");
		const bool hasShadowCastingLight = m_RenderScene->GetDirectionalLightCount() > 0;
		if (hasShadowCastingLight != m_ShadowMapsBound)
		{
			UpdateShadowMapBindings(hasShadowCastingLight);
		}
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
		CORE_PROFILE_SCOPE("UpdateFrameBindGroups");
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
		ResourceManager::GetBindGroup(m_VisibilityDebugBindGroup)->Update(frameIndex);
		ResourceManager::GetBindGroup(m_MaterialResolveBindGroup)->Update(frameIndex);
		ResourceManager::GetBindGroup(m_GBufferDebugBindGroup)->Update(frameIndex);
		ResourceManager::GetBindGroup(m_DeferredLightingBindGroup)->Update(frameIndex);
	}

	HybridDeferredSceneRenderer::CullingSubmissionPlan HybridDeferredSceneRenderer::PrepareCullingAndSubmission(
		uint32_t frameIndex, bool useGPUCulling, bool hasShadowCastingLight, uint32_t instanceCount,
		uint64_t instanceBufferAddress, const std::array<RasterDrawRange, RasterBucketCount>& drawRanges,
		RGTextureHandle hzbRG)
	{
		CORE_PROFILE_SCOPE("PrepareCullingAndSubmission");
		CullingSubmissionPlan plan;
		plan.UseCompactMode = useGPUCulling && m_UseCompactMode;
		plan.CompactionMode = plan.UseCompactMode ? CullCompactionMode::Compact : CullCompactionMode::ZeroInstance;
		const uint32_t cullViewCount = hasShadowCastingLight ? 1u + ShadowCascadeCount : 1u;
		plan.ArgumentRanges = drawRanges;
		plan.DrawCommandCapacityPerView = instanceCount;
		uint64_t clusterIndexRangeBufferAddress = 0;
		uint64_t meshletBoundsBufferAddress = 0;
		uint32_t maxInitialChunksPerView = 0;
		uint32_t maxRetestChunksPerView = 0;
		m_MeshletCapacityDiagnostics = {};
		m_CompletedMeshletCapacityDiagnostics = {};
		const bool meshletCapacityWasSupported = m_MeshletDrawCapacitySupported;
		m_MeshletDrawCapacitySupported = true;
		// Meshlet submission falls back to instance draws when disabled or beyond device limits.
		// Benchmark submission locking must not disable meshlet draws.
		if (plan.UseCompactMode && m_UseMeshletDraws)
		{
			const uint32_t maxDrawCount = Renderer::GetDeviceLimits().maxDrawIndirectCount;
			uint64_t meshletDrawCapacity = 0;
			uint64_t meshletChunkCapacity = 0;
			for (const auto& range : drawRanges)
			{
				meshletDrawCapacity += range.MeshletDrawCapacity;
				meshletChunkCapacity += range.MeshletChunkCapacity;
			}

			const uint64_t maxBufferBytes = std::numeric_limits<uint32_t>::max();
			const uint64_t maxDrawSlotsPerView = maxBufferBytes / (uint64_t(cullViewCount) * sizeof(IndirectDrawCommand));
			const uint64_t maxVisibleSlotsPerView = maxBufferBytes / (uint64_t(cullViewCount) * sizeof(VisibleMeshlet));
			// Initial work still covers all possible chunks. Output and retest have independent budgets.
			const uint64_t maxIndirectWorkItems = uint64_t(1024u) * Renderer::GetDeviceLimits().maxComputeWorkGroupCount[1];
			const uint64_t maxInitialWorkItemsPerView = std::min(maxBufferBytes / (uint64_t(cullViewCount) * sizeof(MeshletWorkItem)), maxIndirectWorkItems);
			const uint64_t maxRetestWorkItems = std::min(maxBufferBytes / sizeof(MeshletWorkItem), maxIndirectWorkItems);
			const uint64_t visibleBudget = std::min({ uint64_t(m_Specification.Visibility.MaxVisibleMeshletsPerView), uint64_t(VisibilityMeshletSlotLimit - 1u),
				maxDrawSlotsPerView, maxVisibleSlotsPerView });
			maxRetestChunksPerView = static_cast<uint32_t>(std::min({ uint64_t(m_Specification.Visibility.MaxRetestWorkItems), meshletDrawCapacity, maxRetestWorkItems }));

			// Each bucket needs its own contiguous range and must fit one indirect submission.
			uint64_t maxBucketSlots = maxDrawCount;
			if (m_UseMeshShaderRasterization && RendererContext::GetCurrentDevice()->SupportsMeshShaders())
			{
				const auto& properties = RendererContext::GetCurrentDevice()->GetMeshShaderProperties();
				const uint64_t width = std::min({ 1024u, properties.maxMeshWorkGroupCount[0], properties.maxMeshWorkGroupTotalCount });
				const uint64_t rows = width != 0 ? std::min(uint64_t(properties.maxMeshWorkGroupCount[1]), uint64_t(properties.maxMeshWorkGroupTotalCount) / width) : 0;
				maxBucketSlots = std::min(maxBucketSlots, width * rows);
			}
			// Each meshlet can request at most one retest item, or belong to one deferred instance chunk.
			// The bounded queue's 32-bit request counter must not wrap even after overflow.
			const bool retestRequestCountSupported = meshletDrawCapacity <= std::numeric_limits<uint32_t>::max();
			std::array<uint64_t, RasterBucketCount> bucketLimits{};
			std::array<uint32_t, RasterBucketCount> bucketSlots{};
			uint64_t totalBucketLimit = 0;
			uint32_t activeBucketCount = 0;
			for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
			{
				bucketLimits[bucket] = std::min(drawRanges[bucket].MeshletDrawCapacity, maxBucketSlots);
				totalBucketLimit += bucketLimits[bucket];
				if (bucketLimits[bucket] != 0)
				{
					++activeBucketCount;
				}
			}

			const uint64_t usableBudget = std::min(visibleBudget, totalBucketLimit);
			uint64_t remaining = usableBudget;
			if (retestRequestCountSupported)
			{
				// Give every active bucket a slot when possible, even if its proportional share rounds to zero.
				if (remaining >= activeBucketCount)
				{
					for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
					{
						if (bucketLimits[bucket] != 0)
						{
							bucketSlots[bucket] = 1u;
							--remaining;
						}
					}
				}

				// Weight by registered meshlet occurrences, not by the number of materials or instances.
				// Redistribute slots from capped buckets and integer rounding among buckets with room.
				while (remaining != 0)
				{
					uint64_t totalWeight = 0;
					for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
					{
						if (bucketSlots[bucket] < bucketLimits[bucket])
						{
							totalWeight += drawRanges[bucket].MeshletDrawCapacity;
						}
					}
					if (totalWeight == 0)
					{
						break;
					}

					uint64_t distributed = 0;
					for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
					{
						const uint64_t available = bucketLimits[bucket] - bucketSlots[bucket];
						if (available == 0)
						{
							continue;
						}

						// The request-count check above bounds the weights to UINT32_MAX.
						const uint64_t proportionalShare = remaining * drawRanges[bucket].MeshletDrawCapacity / totalWeight;
						// Reserve at least one slot for rounding remainders, without exceeding either limit.
						const uint64_t share = std::min({ available, std::max(uint64_t(1), proportionalShare), remaining - distributed });
						bucketSlots[bucket] += static_cast<uint32_t>(share);
						distributed += share;
					}

					remaining -= distributed;
				}
			}
			const uint32_t plannedVisibleSlots = static_cast<uint32_t>(usableBudget - remaining);
			m_MeshletDrawCapacitySupported = meshletChunkCapacity <= maxInitialWorkItemsPerView && plannedVisibleSlots != 0 && maxRetestChunksPerView != 0 && retestRequestCountSupported;

			// Cache the same CPU planner inputs used by the fallback checks, even
			// when no meshlet buffers can be allocated. No GPU readback required.
			auto& diagnostics = m_MeshletCapacityDiagnostics;
			diagnostics.Evaluated = true;
			diagnostics.InstanceCount = instanceCount;
			diagnostics.ViewCount = cullViewCount;
			diagnostics.PotentialDrawSlots = meshletDrawCapacity;
			diagnostics.InitialWorkItems = meshletChunkCapacity;
			for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
			{
				diagnostics.BucketDrawSlots[bucket] = drawRanges[bucket].MeshletDrawCapacity;
			}
			diagnostics.MaxDrawCount = maxDrawCount;
			diagnostics.MaxBucketSlots = maxBucketSlots;
			diagnostics.MaxDrawSlotsPerView = maxDrawSlotsPerView;
			diagnostics.MaxVisibleSlotsPerView = maxVisibleSlotsPerView;
			diagnostics.MaxRetestWorkItems = maxRetestWorkItems;
			diagnostics.MaxInitialWorkItemsPerView = maxInitialWorkItemsPerView;
			diagnostics.PlannedVisibleSlots = plannedVisibleSlots;
			diagnostics.PlannedRetestWorkItems = maxRetestChunksPerView;
			diagnostics.PlannedBucketSlots = bucketSlots;
			if (!m_MeshletDrawCapacitySupported && meshletCapacityWasSupported)
			{
				NV_CORE_WARN("Meshlet capacity fallback (initial queue, retest request counter or no valid budget): instances={}, views={}, potential draw slots per view={}, initial work-item chunks per view={}",
					instanceCount, cullViewCount, meshletDrawCapacity, meshletChunkCapacity);
				if (!retestRequestCountSupported)
				{
					NV_CORE_WARN("Retest request count exceeds the 32-bit counter limit: {} / {}", meshletDrawCapacity, std::numeric_limits<uint32_t>::max());
				}
				NV_CORE_WARN("Meshlet capacity per bucket: opaque={}, opaque two-sided={}, masked={}, masked two-sided={} (maxDrawIndirectCount={})",
					drawRanges[0].MeshletDrawCapacity, drawRanges[1].MeshletDrawCapacity,
					drawRanges[2].MeshletDrawCapacity, drawRanges[3].MeshletDrawCapacity, maxDrawCount);
				NV_CORE_WARN("Meshlet capacity limits (required / allowed): visibility ID slots={}/{}, initial draw slots={}/{}, visible meshlet slots={}/{}, retest work items={}/{}, initial work items={}/{}",
					meshletDrawCapacity, VisibilityMeshletSlotLimit - 1u,
					meshletDrawCapacity, maxDrawSlotsPerView,
					meshletDrawCapacity, maxVisibleSlotsPerView,
					meshletDrawCapacity, maxRetestWorkItems,
					meshletChunkCapacity, maxInitialWorkItemsPerView);
			}
			if (m_MeshletDrawCapacitySupported)
			{
				clusterIndexRangeBufferAddress = m_RenderScene->GetGeometryPool().GetClusterIndexRangeBufferAddress();
				meshletBoundsBufferAddress = m_RenderScene->GetGeometryPool().GetMeshletBoundsBufferAddress();
				plan.DrawCommandCapacityPerView = 0;
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					auto& range = plan.ArgumentRanges[bucket];
					range.FirstInstance = plan.DrawCommandCapacityPerView;
					range.Count = bucketSlots[bucket];
					plan.DrawCommandCapacityPerView += range.Count;
				}
				maxInitialChunksPerView = static_cast<uint32_t>(meshletChunkCapacity);
			}
		}
		plan.MeshletCountViewOffset = clusterIndexRangeBufferAddress != 0 ? cullViewCount : 0u;
		const bool useMeshletGranularity = clusterIndexRangeBufferAddress != 0;
		// Mesh-task args need actual VK_EXT_mesh_shader support -- otherwise
		// maxMeshWorkGroupCount[0] is 0 and BuildMeshTaskArgs.comp would divide
		// by it. The indexed path still finalizes counts but emits no mesh args.
		plan.UseMeshShaderArgs = useMeshletGranularity && m_UseMeshShaderRasterization && RendererContext::GetCurrentDevice()->SupportsMeshShaders();
		plan.ClusterIndexRangeBufferAddress = clusterIndexRangeBufferAddress;
		plan.MeshletBoundsBufferAddress = meshletBoundsBufferAddress;
		if (plan.UseMeshShaderArgs)
		{
			GeometryPool& geometryPool = m_RenderScene->GetGeometryPool();
			plan.ClusterLocalGeometryRangeBufferAddress = geometryPool.GetClusterLocalGeometryRangeBufferAddress();
			plan.MeshletVertexReferenceBufferAddress = geometryPool.GetMeshletVertexReferencesBufferAddress();
			plan.MeshletLocalTriangleBufferAddress = geometryPool.GetMeshletLocalTrianglesBufferAddress();
		}
		plan.MaxInitialChunksPerView = maxInitialChunksPerView;
		plan.MaxRetestChunksPerView = maxRetestChunksPerView;
		m_MeshletCapacityDiagnostics.MeshletPathActive = useMeshletGranularity;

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
				// Orthographic cone tests use the light-ray direction, opposite DirectionalLight::Direction.
				const glm::vec3 lightViewDirection = -glm::normalize(m_RenderScene->GetDirectionalLights()[0].Direction);
				for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
				{
					const uint32_t flags = (m_DebugDisableNearPlaneSkip ? CullView_None : CullView_SkipNearPlane) | CullView_Orthographic;
					cullViews[1 + cascadeIndex] = BuildCullView(m_ShadowCascades[cascadeIndex].ViewProjection, lightViewDirection, flags);
				}
			}

			m_LastFrameCullViews.assign(cullViews.begin(), cullViews.begin() + cullViewCount);

			// Read completed counters before reusing this frame-in-flight slot.
			const std::span<const uint32_t> cullStats = m_SceneVisibility->ReadVisibleCounts(CullPhase::Initial, frameIndex, cullViewCount);
			m_CullStatsCache.assign(cullStats.begin(), cullStats.end());
			m_CullStatsViewCount = cullViewCount;

			const std::span<const uint32_t> retestCullStats = m_SceneVisibility->ReadVisibleCounts(CullPhase::OcclusionRetest, frameIndex, cullViewCount);
			m_RetestCullStatsCache.assign(retestCullStats.begin(), retestCullStats.end());
			m_RetestCullStatsViewCount = cullViewCount;
			const auto& completedPlan = m_FrameMeshletCapacityDiagnostics[frameIndex];
			if (completedPlan.MeshletPathActive && completedPlan.ViewCount == cullViewCount && !m_CullStatsCache.empty() && !m_RetestCullStatsCache.empty())
			{
				m_CompletedMeshletCapacityDiagnostics = completedPlan;
				m_CompletedVisibilityAllocations = m_SceneVisibility->GetAllocationStats(frameIndex);
				const uint32_t stride = completedPlan.ViewCount * RasterBucketCount;
				const uint32_t requestedBase = SceneVisibility::RequestedVisibleCountRegion * stride;
				uint64_t totalRequested = 0;
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					const uint64_t requested = uint64_t(m_CullStatsCache[requestedBase + bucket]) + m_RetestCullStatsCache[requestedBase + bucket];
					m_PeakVisibleRequests[bucket] = std::max(m_PeakVisibleRequests[bucket], requested);
					totalRequested += requested;
				}
				m_PeakTotalVisibleRequests = std::max(m_PeakTotalVisibleRequests, totalRequested);
				m_PeakRetestRequests = std::max(m_PeakRetestRequests, m_RetestCullStatsCache[SceneVisibility::RequestedRetestCountRegion * stride]);
			}
			if (!useMeshletGranularity)
			{
				m_CompletedMeshletCapacityDiagnostics = {};
				m_RetestCullStatsCache.clear();
				m_SceneVisibility->InvalidateReadback(CullPhase::OcclusionRetest, frameIndex);
			}

			m_SceneVisibility->EnsureIndirectDrawArgsCapacity(CullPhase::Initial, frameIndex, cullViewCount, plan.DrawCommandCapacityPerView);
			m_SceneVisibility->EnsureCountCapacity(CullPhase::Initial, frameIndex, cullViewCount);
			m_SceneVisibility->UploadViews(frameIndex, std::span<const CullView>(cullViews.data(), cullViewCount));

			// Save history validity before uploading the current camera for the next frame.
			const bool initialHZBHistoryValid = m_HZBHistoryValid;
			if (useMeshletGranularity)
			{
				m_SceneVisibility->UploadHZBTestView(CullPhase::Initial, frameIndex, m_PreviousMainHZBTestView);
				const HZBTestView currentMainHZBTestView = BuildHZBTestView(m_FrozenMainView, m_FrozenMainProjection);
				m_SceneVisibility->UploadHZBTestView(CullPhase::OcclusionRetest, frameIndex, currentMainHZBTestView);
				m_PreviousMainHZBTestView = currentMainHZBTestView;
				m_HZBHistoryValid = true;

				// Retest is main-view only; count regions retain the full view stride.
				m_SceneVisibility->EnsureIndirectDrawArgsCapacity(CullPhase::OcclusionRetest, frameIndex, 1u, plan.DrawCommandCapacityPerView);
				m_SceneVisibility->EnsureCountCapacity(CullPhase::OcclusionRetest, frameIndex, cullViewCount);
				m_SceneVisibility->EnsureInstanceRetestCapacity(frameIndex, instanceCount);
				m_SceneVisibility->EnsureWorkItemCapacity(CullPhase::Initial, frameIndex, cullViewCount, maxInitialChunksPerView);
				// Retest is independently budgeted and only used by the main view.
				m_SceneVisibility->EnsureWorkItemCapacity(CullPhase::OcclusionRetest, frameIndex, 1u, maxRetestChunksPerView);
				m_SceneVisibility->EnsureIndirectDispatchArgsCapacity(CullPhase::Initial, frameIndex, cullViewCount);
				m_SceneVisibility->EnsureIndirectDispatchArgsCapacity(CullPhase::OcclusionRetest, frameIndex, 1u);
				if (plan.UseMeshShaderArgs)
				{
					m_SceneVisibility->EnsureMeshTaskArgsCapacity(CullPhase::Initial, frameIndex, cullViewCount);
					m_SceneVisibility->EnsureMeshTaskArgsCapacity(CullPhase::OcclusionRetest, frameIndex, 1u);
					plan.MeshTaskArgsBuffer = m_SceneVisibility->GetMeshTaskArgsBuffer(CullPhase::Initial, frameIndex);
					plan.RetestMeshTaskArgsBuffer = m_SceneVisibility->GetMeshTaskArgsBuffer(CullPhase::OcclusionRetest, frameIndex);
					plan.MeshTaskArgsBufferAddress = ResourceManager::GetBuffer(plan.MeshTaskArgsBuffer)->GetDeviceAddress();
					plan.RetestMeshTaskArgsBufferAddress = ResourceManager::GetBuffer(plan.RetestMeshTaskArgsBuffer)->GetDeviceAddress();
				}
				// No separate retest-local VisibleMeshlet buffer: both phases share this one.
				m_SceneVisibility->EnsureVisibleMeshletCapacity(CullPhase::Initial, frameIndex, cullViewCount, plan.DrawCommandCapacityPerView);
				GPUBuffer* visibleMeshletBuffer = ResourceManager::GetBuffer(m_SceneVisibility->GetVisibleMeshletBuffer(CullPhase::Initial, frameIndex));
				CORE_ASSERT(visibleMeshletBuffer, "Invalid VisibleMeshlet buffer");
				plan.VisibleMeshletBufferAddress = visibleMeshletBuffer->GetDeviceAddress();

				// Reject capture is main-view only.
				if (m_DebugView == DebugView::HZBRejects && m_UseHZBOcclusion)
				{
					m_SceneVisibility->EnsureDebugHZBRejectCapacity(frameIndex, std::min(plan.DrawCommandCapacityPerView, Renderer::GetDeviceLimits().maxDrawIndirectCount));
					GPUBuffer* debugVisibleMeshletBuffer = ResourceManager::GetBuffer(m_SceneVisibility->GetDebugHZBRejectVisibleMeshletBuffer(frameIndex));
					CORE_ASSERT(debugVisibleMeshletBuffer, "Invalid debug HZB-reject VisibleMeshlet buffer");
					plan.DebugHZBRejectVisibleMeshletBufferAddress = debugVisibleMeshletBuffer->GetDeviceAddress();
				}
			}

			const Handle<GPUBuffer> cullArgsBuffer = m_SceneVisibility->GetIndirectDrawArgsBuffer(CullPhase::Initial, frameIndex);
			plan.CullArgsRG = m_RenderGraph.ImportBuffer(cullArgsBuffer, "InstanceCullArgs", RGAccessState{});
			const Handle<GPUBuffer> cullCountBuffer = m_SceneVisibility->GetCountBuffer(CullPhase::Initial, frameIndex);
			plan.CullCountRG = m_RenderGraph.ImportBuffer(cullCountBuffer, "InstanceCullCount", RGAccessState{});

			RGBufferHandle cullArgsRG = plan.CullArgsRG;
			RGBufferHandle cullCountRG = plan.CullCountRG;
			RGBufferHandle workItemRG{};
			RGBufferHandle dispatchArgsRG{};
			RGBufferHandle visibleMeshletRG{};
			RGBufferHandle retestIndirectDrawArgsRG{};
			RGBufferHandle retestCountRG{};
			RGBufferHandle retestWorkItemRG{};
			RGBufferHandle retestIndirectDispatchArgsRG{};
			if (useMeshletGranularity)
			{
				workItemRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetWorkItemBuffer(CullPhase::Initial, frameIndex), "MeshletCullWorkItems", RGAccessState{});
				dispatchArgsRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetIndirectDispatchArgsBuffer(CullPhase::Initial, frameIndex), "MeshletCullDispatchArgs", RGAccessState{});
				visibleMeshletRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetVisibleMeshletBuffer(CullPhase::Initial, frameIndex), "VisibleMeshlets", RGAccessState{});
				// Reuse the same graph buffer handle for compute writes and raster reads to preserve the barrier.
				plan.VisibleMeshletRG = visibleMeshletRG;

				const Handle<GPUBuffer> retestArgsBuffer = m_SceneVisibility->GetIndirectDrawArgsBuffer(CullPhase::OcclusionRetest, frameIndex);
				retestIndirectDrawArgsRG = m_RenderGraph.ImportBuffer(retestArgsBuffer, "RetestIndirectDrawArgs", RGAccessState{});
				const Handle<GPUBuffer> retestCountBuffer = m_SceneVisibility->GetCountBuffer(CullPhase::OcclusionRetest, frameIndex);
				retestCountRG = m_RenderGraph.ImportBuffer(retestCountBuffer, "RetestCount", RGAccessState{});
				retestWorkItemRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetWorkItemBuffer(CullPhase::OcclusionRetest, frameIndex), "RetestMeshletWorkItems", RGAccessState{});
				retestIndirectDispatchArgsRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetIndirectDispatchArgsBuffer(CullPhase::OcclusionRetest, frameIndex), "RetestIndirectDispatchArgs", RGAccessState{});
				plan.RetestIndirectDrawArgsRG = retestIndirectDrawArgsRG;
				plan.RetestCountRG = retestCountRG;
				plan.RetestWorkItemRG = retestWorkItemRG;
				plan.RetestIndirectDispatchArgsRG = retestIndirectDispatchArgsRG;

				if (plan.UseMeshShaderArgs)
				{
					plan.MeshTaskArgsRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetMeshTaskArgsBuffer(CullPhase::Initial, frameIndex), "MeshTaskArgs", RGAccessState{});
					plan.RetestMeshTaskArgsRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetMeshTaskArgsBuffer(CullPhase::OcclusionRetest, frameIndex), "RetestMeshTaskArgs", RGAccessState{});
				}

				plan.InstanceRetestRG = m_RenderGraph.ImportBuffer(
					m_SceneVisibility->GetInstanceRetestBuffer(frameIndex), "InstanceOcclusionRetestList", RGAccessState{});
				plan.InstanceRetestDispatchArgsRG = m_RenderGraph.ImportBuffer(
					m_SceneVisibility->GetInstanceRetestIndirectDispatchArgsBuffer(frameIndex), "InstanceOcclusionRetestDispatchArgs", RGAccessState{});

				// Import reject-capture buffers only when the writer and overlay reader are both enabled.
				if (m_DebugView == DebugView::HZBRejects && m_UseHZBOcclusion)
				{
					plan.DebugHZBRejectArgsBuffer = m_SceneVisibility->GetDebugHZBRejectArgsBuffer(frameIndex);
					plan.DebugHZBRejectCountBuffer = m_SceneVisibility->GetDebugHZBRejectCountBuffer(frameIndex);
					plan.DebugHZBRejectArgsRG = m_RenderGraph.ImportBuffer(plan.DebugHZBRejectArgsBuffer, "DebugHZBRejectArgs", RGAccessState{});
					plan.DebugHZBRejectCountRG = m_RenderGraph.ImportBuffer(plan.DebugHZBRejectCountBuffer, "DebugHZBRejectCount", RGAccessState{});
					plan.DebugHZBRejectVisibleMeshletRG = m_RenderGraph.ImportBuffer(m_SceneVisibility->GetDebugHZBRejectVisibleMeshletBuffer(frameIndex), "DebugHZBRejectVisibleMeshlets", RGAccessState{});
				}
			}
			const RGBufferHandle debugHZBRejectCountRG = plan.DebugHZBRejectCountRG;
			const RGBufferHandle instanceRetestDispatchArgsRG = plan.InstanceRetestDispatchArgsRG;
			m_RenderGraph.AddComputePass(
				"CullClear",
				[cullCountRG, dispatchArgsRG, retestCountRG, retestIndirectDispatchArgsRG, debugHZBRejectCountRG, instanceRetestDispatchArgsRG, useMeshletGranularity](RenderGraphBuilder& builder)
				{
					builder.WriteTransfer(cullCountRG);
					if (useMeshletGranularity)
					{
						builder.WriteTransfer(dispatchArgsRG);
						builder.WriteTransfer(retestCountRG);
						builder.WriteTransfer(retestIndirectDispatchArgsRG);
						builder.WriteTransfer(instanceRetestDispatchArgsRG);
						if (debugHZBRejectCountRG.IsValid())
						{
							builder.WriteTransfer(debugHZBRejectCountRG);
						}
					}
				},
				[this, frameIndex, cullViewCount, useMeshletGranularity](ComputeCommandList& compute)
				{
					m_SceneVisibility->ClearCounts(compute, CullPhase::Initial, frameIndex, cullViewCount);
					if (useMeshletGranularity)
					{
						m_SceneVisibility->ClearIndirectDispatchArgs(compute, CullPhase::Initial, frameIndex, cullViewCount);
						// Clear both phase counters to prevent stale indirect work after toggling debug routing.
						m_SceneVisibility->ClearCounts(compute, CullPhase::OcclusionRetest, frameIndex, cullViewCount);
						m_SceneVisibility->ClearIndirectDispatchArgs(compute, CullPhase::OcclusionRetest, frameIndex, 1u);
						m_SceneVisibility->ClearInstanceRetestIndirectDispatchArgs(compute, frameIndex);
						// "Debug: visualize dropped-by-HZB meshlets" -- only
						// when its RG buffer was imported this frame (see
						// ClearDebugHZBRejectCount's comment).
						if (m_DebugView == DebugView::HZBRejects && m_UseHZBOcclusion)
						{
							m_SceneVisibility->ClearDebugHZBRejectCount(compute, frameIndex);
						}
					}
				});

			RGBufferHandle clusterIndexRangeRG{};
			RGBufferHandle meshletBoundsRG{};
			if (clusterIndexRangeBufferAddress != 0)
			{
				clusterIndexRangeRG = m_RenderGraph.ImportBuffer(m_RenderScene->GetGeometryPool().GetClusterIndexRangeBuffer(),
					"ClusterIndexRanges", RGAccessState{ VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT });
				meshletBoundsRG = m_RenderGraph.ImportBuffer(m_RenderScene->GetGeometryPool().GetMeshletBoundsBuffer(),
					"MeshletBounds", RGAccessState{ VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT });
				plan.ClusterIndexRangeRG = clusterIndexRangeRG;
				plan.MeshletBoundsRG = meshletBoundsRG;
			}
			const uint32_t drawCommandCapacityPerView = plan.DrawCommandCapacityPerView;
			const CullCompactionMode compactionMode = plan.CompactionMode;
			const std::array<RasterDrawRange, RasterBucketCount> argumentRanges = plan.ArgumentRanges;
			const RGBufferHandle instanceRetestRG = plan.InstanceRetestRG;
			// Only the main camera may route directly to retest; shadow cascades use the initial buffers.
			m_RenderGraph.AddComputePass(
				"InstanceCull",
				[cullArgsRG, cullCountRG, workItemRG, dispatchArgsRG, retestWorkItemRG, retestIndirectDispatchArgsRG, instanceRetestRG, instanceRetestDispatchArgsRG, hzbRG, useMeshletGranularity](RenderGraphBuilder& builder)
				{
					builder.ReadWriteBuffer(cullCountRG, ShaderStage::Compute);
					if (useMeshletGranularity)
					{
						builder.WriteBuffer(workItemRG, ShaderStage::Compute);
						builder.ReadWriteBuffer(dispatchArgsRG, ShaderStage::Compute);
						builder.WriteBuffer(retestWorkItemRG, ShaderStage::Compute);
						builder.ReadWriteBuffer(retestIndirectDispatchArgsRG, ShaderStage::Compute);
						builder.WriteBuffer(instanceRetestRG, ShaderStage::Compute);
						builder.ReadWriteBuffer(instanceRetestDispatchArgsRG, ShaderStage::Compute);
						builder.ReadTexture(hzbRG, ShaderStage::Compute);
					}
					else
					{
						builder.WriteBuffer(cullArgsRG, ShaderStage::Compute);
					}
				},
				[this, frameIndex, instanceBufferAddress, instanceCount, cullViewCount, compactionMode, argumentRanges, drawCommandCapacityPerView, useMeshletGranularity, maxInitialChunksPerView, maxRetestChunksPerView, initialHZBHistoryValid](ComputeCommandList& compute)
				{
					InstanceCullHZBParams hzbParams;
					hzbParams.Enabled = m_UseHZBOcclusion && initialHZBHistoryValid;
					hzbParams.TestViewBufferAddress = m_SceneVisibility->GetHZBTestViewBufferAddress(CullPhase::Initial, frameIndex);
					hzbParams.UseMinmaxSampler = m_HZBBuilder->UsesMinmaxSampler();
					hzbParams.Mip0Size = glm::vec2(static_cast<float>(m_HZBBuilder->GetMipWidth(0)), static_cast<float>(m_HZBBuilder->GetMipHeight(0)));
					hzbParams.MipCount = m_HZBBuilder->GetMipCount();
					m_SceneVisibility->DispatchInstanceCulling(compute, frameIndex, instanceBufferAddress, instanceCount, cullViewCount, compactionMode, argumentRanges, drawCommandCapacityPerView, useMeshletGranularity, maxInitialChunksPerView, maxRetestChunksPerView, m_DebugForceMainViewToRetest, hzbParams);
				});

			if (useMeshletGranularity)
			{
				m_RenderGraph.AddComputePass(
					"MeshletCull",
					[cullArgsRG, cullCountRG, workItemRG, dispatchArgsRG, visibleMeshletRG, clusterIndexRangeRG, meshletBoundsRG, retestWorkItemRG, retestIndirectDispatchArgsRG, hzbRG](RenderGraphBuilder& builder)
					{
						builder.ReadIndirectArgs(dispatchArgsRG, ShaderStage::Compute);
						builder.ReadBuffer(workItemRG, ShaderStage::Compute);
						builder.ReadBuffer(clusterIndexRangeRG, ShaderStage::Compute);
						builder.ReadBuffer(meshletBoundsRG, ShaderStage::Compute);
						builder.WriteBuffer(cullArgsRG, ShaderStage::Compute);
						builder.WriteBuffer(visibleMeshletRG, ShaderStage::Compute);
						builder.ReadWriteBuffer(cullCountRG, ShaderStage::Compute);
						builder.WriteBuffer(retestWorkItemRG, ShaderStage::Compute);
						builder.ReadWriteBuffer(retestIndirectDispatchArgsRG, ShaderStage::Compute);
						builder.ReadTexture(hzbRG, ShaderStage::Compute);
					},
					[this, frameIndex, instanceBufferAddress, clusterIndexRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, drawCommandCapacityPerView, maxInitialChunksPerView, maxRetestChunksPerView, argumentRanges, initialHZBHistoryValid](ComputeCommandList& compute)
					{
						MeshletCullHZBParams hzbParams;
						hzbParams.Enabled = m_UseHZBOcclusion && initialHZBHistoryValid;
						hzbParams.TestViewBufferAddress = m_SceneVisibility->GetHZBTestViewBufferAddress(CullPhase::Initial, frameIndex);
						hzbParams.UseMinmaxSampler = m_HZBBuilder->UsesMinmaxSampler();
						hzbParams.Mip0Size = glm::vec2(static_cast<float>(m_HZBBuilder->GetMipWidth(0)), static_cast<float>(m_HZBBuilder->GetMipHeight(0)));
						hzbParams.MipCount = m_HZBBuilder->GetMipCount();
						hzbParams.QueueOccludedMeshletsForRetest = true;
						hzbParams.MaxRetestChunksPerView = maxRetestChunksPerView;
						m_SceneVisibility->DispatchMeshletCulling(compute, CullPhase::Initial, frameIndex, instanceBufferAddress, clusterIndexRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, drawCommandCapacityPerView, maxInitialChunksPerView, argumentRanges, m_UseSubgroupCompaction, m_UseConeCulling, hzbParams);
					});
			}

			if (useMeshletGranularity)
			{
				// P1's requested slots may exceed a bucket's capacity. Finalize the
				// counts before indirect rasterization, readback and P2 accumulation.
				const RGBufferHandle meshTaskArgsRG = plan.MeshTaskArgsRG;
				const bool writeMeshTaskArgs = plan.UseMeshShaderArgs;
				m_RenderGraph.AddComputePass(
					writeMeshTaskArgs ? "BuildMeshTaskArgs" : "FinalizeMeshletCounts",
					[cullCountRG, meshTaskArgsRG, writeMeshTaskArgs](RenderGraphBuilder& builder)
					{
						builder.ReadWriteBuffer(cullCountRG, ShaderStage::Compute);
						if (writeMeshTaskArgs)
						{
							builder.WriteBuffer(meshTaskArgsRG, ShaderStage::Compute);
						}
					},
					[this, frameIndex, cullViewCount, argumentRanges, writeMeshTaskArgs](ComputeCommandList& compute)
					{
						const auto& properties = RendererContext::GetCurrentDevice()->GetMeshShaderProperties();
						m_SceneVisibility->DispatchFinalizeMeshletCounts(compute, CullPhase::Initial, frameIndex, cullViewCount, cullViewCount,
							argumentRanges, writeMeshTaskArgs, false, properties.maxMeshWorkGroupCount[0], properties.maxMeshWorkGroupCount[1], properties.maxMeshWorkGroupTotalCount);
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
					m_SceneVisibility->CopyCountsToReadback(compute, CullPhase::Initial, frameIndex, cullViewCount);
				});
		}
		else
		{
			m_LastFrameCullViews.clear();
		}

		plan.IndirectBufferArgs = useGPUCulling
			? m_SceneVisibility->GetIndirectDrawArgsBuffer(CullPhase::Initial, frameIndex)
			: m_RenderScene->GetIndirectArgsBuffer(frameIndex);
		plan.CullCountBuffer = useGPUCulling ? m_SceneVisibility->GetCountBuffer(CullPhase::Initial, frameIndex) : Handle<GPUBuffer>{};
		if (useGPUCulling && useMeshletGranularity)
		{
			plan.RetestIndirectDrawArgsBuffer = m_SceneVisibility->GetIndirectDrawArgsBuffer(CullPhase::OcclusionRetest, frameIndex);
			plan.RetestCountBuffer = m_SceneVisibility->GetCountBuffer(CullPhase::OcclusionRetest, frameIndex);
		}
		// Main camera is always view 0 in SceneVisibility's per-view args
		// layout (see cullViews above); PreDepth and Forward both use it.
		plan.MainViewByteBase = useGPUCulling ? SceneVisibility::GetIndirectDrawArgsViewByteOffset(0, plan.DrawCommandCapacityPerView) : 0;

		m_FrameMeshletCapacityDiagnostics[frameIndex] = m_MeshletCapacityDiagnostics;
		return plan;
	}

	void HybridDeferredSceneRenderer::AddInstanceOcclusionRetestPass(
		const CullingSubmissionPlan& plan, uint32_t frameIndex, uint32_t cullViewCount, uint64_t instanceBufferAddress, RGTextureHandle hzbRG)
	{
		if (plan.MeshletCountViewOffset == 0)
		{
			return;
		}

		const RGBufferHandle instanceRetestRG = plan.InstanceRetestRG;
		const RGBufferHandle instanceRetestDispatchArgsRG = plan.InstanceRetestDispatchArgsRG;
		const RGBufferHandle retestWorkItemRG = plan.RetestWorkItemRG;
		const RGBufferHandle retestIndirectDispatchArgsRG = plan.RetestIndirectDispatchArgsRG;
		const RGBufferHandle retestCountRG = plan.RetestCountRG;
		const uint32_t maxRetestChunksPerView = plan.MaxRetestChunksPerView;

		// Recovered instances append meshlet work items the occlusion retest's MeshletCull pass (below) drains.
		m_RenderGraph.AddComputePass(
			"InstanceOcclusionRetest",
			[instanceRetestRG, instanceRetestDispatchArgsRG, retestWorkItemRG, retestIndirectDispatchArgsRG, retestCountRG, hzbRG](RenderGraphBuilder& builder)
			{
				builder.ReadIndirectArgs(instanceRetestDispatchArgsRG, ShaderStage::Compute);
				builder.ReadBuffer(instanceRetestRG, ShaderStage::Compute);
				builder.WriteBuffer(retestWorkItemRG, ShaderStage::Compute);
				builder.ReadWriteBuffer(retestIndirectDispatchArgsRG, ShaderStage::Compute);
				builder.ReadWriteBuffer(retestCountRG, ShaderStage::Compute);
				builder.ReadTexture(hzbRG, ShaderStage::Compute);
			},
			[this, frameIndex, instanceBufferAddress, cullViewCount, maxRetestChunksPerView](ComputeCommandList& compute)
			{
				InstanceCullHZBParams hzbParams;
				hzbParams.TestViewBufferAddress = m_SceneVisibility->GetHZBTestViewBufferAddress(CullPhase::OcclusionRetest, frameIndex);
				hzbParams.UseMinmaxSampler = m_HZBBuilder->UsesMinmaxSampler();
				hzbParams.Mip0Size = glm::vec2(static_cast<float>(m_HZBBuilder->GetMipWidth(0)), static_cast<float>(m_HZBBuilder->GetMipHeight(0)));
				hzbParams.MipCount = m_HZBBuilder->GetMipCount();
				m_SceneVisibility->DispatchInstanceOcclusionRetest(compute, frameIndex, instanceBufferAddress, cullViewCount, maxRetestChunksPerView, hzbParams);
			});
	}

	void HybridDeferredSceneRenderer::AddMeshletOcclusionRetestPass(
		const CullingSubmissionPlan& plan, uint32_t frameIndex, uint32_t cullViewCount, uint64_t instanceBufferAddress, RGTextureHandle hzbRG)
	{
		if (plan.MeshletCountViewOffset == 0)
		{
			return;
		}

		const RGBufferHandle retestIndirectDrawArgsRG = plan.RetestIndirectDrawArgsRG;
		const RGBufferHandle retestCountRG = plan.RetestCountRG;
		const RGBufferHandle retestWorkItemRG = plan.RetestWorkItemRG;
		const RGBufferHandle retestIndirectDispatchArgsRG = plan.RetestIndirectDispatchArgsRG;
		const RGBufferHandle clusterIndexRangeRG = plan.ClusterIndexRangeRG;
		const RGBufferHandle meshletBoundsRG = plan.MeshletBoundsRG;
		const uint64_t clusterIndexRangeBufferAddress = plan.ClusterIndexRangeBufferAddress;
		const uint64_t meshletBoundsBufferAddress = plan.MeshletBoundsBufferAddress;
		const uint32_t drawCommandCapacityPerView = plan.DrawCommandCapacityPerView;
		const uint32_t maxRetestChunksPerView = plan.MaxRetestChunksPerView;
		const std::array<RasterDrawRange, RasterBucketCount> argumentRanges = plan.ArgumentRanges;
		const RGBufferHandle debugHZBRejectArgsRG = plan.DebugHZBRejectArgsRG;
		const RGBufferHandle debugHZBRejectCountRG = plan.DebugHZBRejectCountRG;
		const RGBufferHandle debugHZBRejectVisibleMeshletRG = plan.DebugHZBRejectVisibleMeshletRG;
		// Accepted meshlets also append to Initial's own buffers here (inline
		// dual-write, MeshletCull.comp's FLAG_ACCUMULATE_ACCEPTED), so this
		// pass writes these accumulated resources alongside its own retest-only ones.
		const RGBufferHandle accumulatedDrawArgsRG = plan.CullArgsRG;
		const RGBufferHandle accumulatedVisibleMeshletRG = plan.VisibleMeshletRG;
		const RGBufferHandle accumulatedCountRG = plan.CullCountRG;

		// Retest initial HZB rejects against depth built in this frame.
		m_RenderGraph.AddComputePass(
			"MeshletCullRetest",
			[retestIndirectDrawArgsRG, retestCountRG, retestWorkItemRG, retestIndirectDispatchArgsRG, clusterIndexRangeRG, meshletBoundsRG, hzbRG,
				debugHZBRejectArgsRG, debugHZBRejectCountRG, debugHZBRejectVisibleMeshletRG,
				accumulatedDrawArgsRG, accumulatedVisibleMeshletRG, accumulatedCountRG](RenderGraphBuilder& builder)
			{
				builder.ReadIndirectArgs(retestIndirectDispatchArgsRG, ShaderStage::Compute);
				builder.ReadBuffer(retestWorkItemRG, ShaderStage::Compute);
				builder.ReadBuffer(clusterIndexRangeRG, ShaderStage::Compute);
				builder.ReadBuffer(meshletBoundsRG, ShaderStage::Compute);
				builder.WriteBuffer(retestIndirectDrawArgsRG, ShaderStage::Compute);
				builder.ReadWriteBuffer(retestCountRG, ShaderStage::Compute);
				builder.WriteBuffer(accumulatedDrawArgsRG, ShaderStage::Compute);
				builder.WriteBuffer(accumulatedVisibleMeshletRG, ShaderStage::Compute);
				builder.ReadWriteBuffer(accumulatedCountRG, ShaderStage::Compute);
				builder.ReadTexture(hzbRG, ShaderStage::Compute);
				if (debugHZBRejectArgsRG.IsValid())
				{
					builder.WriteBuffer(debugHZBRejectArgsRG, ShaderStage::Compute);
					builder.WriteBuffer(debugHZBRejectVisibleMeshletRG, ShaderStage::Compute);
					builder.ReadWriteBuffer(debugHZBRejectCountRG, ShaderStage::Compute);
				}
			},
			[this, frameIndex, instanceBufferAddress, clusterIndexRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, drawCommandCapacityPerView, maxRetestChunksPerView, argumentRanges](ComputeCommandList& compute)
			{
				MeshletCullHZBParams hzbParams;
				hzbParams.Enabled = m_UseHZBOcclusion;
				hzbParams.TestViewBufferAddress = m_SceneVisibility->GetHZBTestViewBufferAddress(CullPhase::OcclusionRetest, frameIndex);
				hzbParams.UseMinmaxSampler = m_HZBBuilder->UsesMinmaxSampler();
				hzbParams.Mip0Size = glm::vec2(static_cast<float>(m_HZBBuilder->GetMipWidth(0)), static_cast<float>(m_HZBBuilder->GetMipHeight(0)));
				hzbParams.MipCount = m_HZBBuilder->GetMipCount();
				hzbParams.QueueOccludedMeshletsForRetest = false;
				hzbParams.DebugCaptureRejects = (m_DebugView == DebugView::HZBRejects) && m_UseHZBOcclusion;
				// Use the same independent queue capacity as the retest producers.
				m_SceneVisibility->DispatchMeshletCulling(compute, CullPhase::OcclusionRetest, frameIndex, instanceBufferAddress, clusterIndexRangeBufferAddress, meshletBoundsBufferAddress, cullViewCount, drawCommandCapacityPerView, maxRetestChunksPerView, argumentRanges, m_UseSubgroupCompaction, m_UseConeCulling, hzbParams);
			});

		// Finalize P2's accumulated count (and the optional debug count) even
		// when using indexed rendering; mesh args reuse this same dispatch.
		const RGBufferHandle retestMeshTaskArgsRG = plan.RetestMeshTaskArgsRG;
		const bool writeMeshTaskArgs = plan.UseMeshShaderArgs;
		const bool clampDebugCount = debugHZBRejectCountRG.IsValid();
		m_RenderGraph.AddComputePass(
			writeMeshTaskArgs ? "BuildRetestMeshTaskArgs" : "FinalizeRetestMeshletCounts",
			[retestCountRG, accumulatedCountRG, retestMeshTaskArgsRG, debugHZBRejectCountRG, retestIndirectDispatchArgsRG, writeMeshTaskArgs, clampDebugCount](RenderGraphBuilder& builder)
			{
				builder.ReadWriteBuffer(retestCountRG, ShaderStage::Compute);
				builder.ReadWriteBuffer(accumulatedCountRG, ShaderStage::Compute);
				builder.ReadBuffer(retestIndirectDispatchArgsRG, ShaderStage::Compute);
				if (writeMeshTaskArgs)
				{
					builder.WriteBuffer(retestMeshTaskArgsRG, ShaderStage::Compute);
				}
				if (clampDebugCount)
				{
					builder.ReadWriteBuffer(debugHZBRejectCountRG, ShaderStage::Compute);
				}
			},
			[this, frameIndex, cullViewCount, argumentRanges, writeMeshTaskArgs, clampDebugCount](ComputeCommandList& compute)
			{
				const auto& properties = RendererContext::GetCurrentDevice()->GetMeshShaderProperties();
				m_SceneVisibility->DispatchFinalizeMeshletCounts(compute, CullPhase::OcclusionRetest, frameIndex, 1u, cullViewCount,
					argumentRanges, writeMeshTaskArgs, clampDebugCount, properties.maxMeshWorkGroupCount[0], properties.maxMeshWorkGroupCount[1], properties.maxMeshWorkGroupTotalCount);
			});

		m_RenderGraph.AddComputePass(
			"MeshletCullRetestReadback",
			[retestCountRG](RenderGraphBuilder& builder)
			{
				builder.ReadTransfer(retestCountRG);
			},
			[this, frameIndex, cullViewCount](ComputeCommandList& compute)
			{
				m_SceneVisibility->CopyCountsToReadback(compute, CullPhase::OcclusionRetest, frameIndex, cullViewCount);
			});
	}

	void HybridDeferredSceneRenderer::RenderMeshPreDepthBucket(
		GraphicsCommandList& graphics, const FrameRasterResources& resources,
		const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings,
		Handle<GPUBuffer> meshTaskArgs, uint64_t meshTaskArgsBufferAddress, uint32_t bucket)
	{
		MeshDrawArea drawArea;
		drawArea.GraphicsPipeline = m_PreDepthMeshBucketPipelines[bucket];
		drawArea.BindGroup0 = preDepthBindings[bucket];
		drawArea.VertexBufferAddress = resources.VertexBufferAddress;
		drawArea.InstanceBufferAddress = resources.InstanceBufferAddress;
		drawArea.VisibleMeshletBufferAddress = resources.VisibleMeshletBufferAddress;
		drawArea.ClusterIndexRangeBufferAddress = resources.ClusterIndexRangeBufferAddress;
		drawArea.ClusterLocalGeometryRangeBufferAddress = resources.ClusterLocalGeometryRangeBufferAddress;
		drawArea.MeshletVertexReferenceBufferAddress = resources.MeshletVertexReferenceBufferAddress;
		drawArea.MeshletLocalTriangleBufferAddress = resources.MeshletLocalTriangleBufferAddress;
		drawArea.MeshTaskArgsBufferAddress = meshTaskArgsBufferAddress;

		// One command per (view, bucket) region -- RegionBase is the same
		// VisibleMeshlet slot base the indexed path's firstInstance already uses.
		const uint64_t byteOffset = SceneVisibility::GetMeshTaskArgsByteOffset(0, bucket);
		graphics.ExecuteMeshTasksIndirect(drawArea, meshTaskArgs, byteOffset, 1u,
			resources.ArgumentRanges[bucket].FirstInstance, sizeof(MeshTaskIndirectCommand));
	}

	void HybridDeferredSceneRenderer::AddPreDepthPass(
		const FrameRasterResources& resources, RGTextureHandle sceneDepthRG, RGTextureHandle visibilityBufferRG,
		const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings)
	{
		const bool useGPUCulling = resources.UseGPUCulling;
		const bool useCompactMode = resources.UseCompactMode;
		const bool useMeshShaderPath = resources.UseMeshShaderPath;
		const RGBufferHandle cullArgsRG = resources.CullArgsRG;
		const RGBufferHandle cullCountRG = resources.CullCountRG;
		const RGBufferHandle visibleMeshletRG = resources.VisibleMeshletRG;
		const RGBufferHandle meshTaskArgsRG = resources.MeshTaskArgsRG;
		m_RenderGraph.AddGraphicsPass(
			"PreDepth",
			[sceneDepthRG, visibilityBufferRG, cullArgsRG, cullCountRG, visibleMeshletRG, meshTaskArgsRG, useGPUCulling, useCompactMode, useMeshShaderPath](RenderGraphBuilder& builder)
			{
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::CLEAR, STORE_OP::STORE);
				builder.WriteColorAttachment(visibilityBufferRG, LOAD_OP::CLEAR, STORE_OP::STORE);
				if (useGPUCulling)
				{
					if (useMeshShaderPath)
					{
						// BuildMeshTaskArgs's write -> mesh-task-indirect-read barrier,
						// same convention as the indexed path's ReadIndirectArgs below.
						builder.ReadIndirectArgs(meshTaskArgsRG, ShaderStage::Mesh);
						if (visibleMeshletRG.IsValid())
						{
							builder.ReadBuffer(visibleMeshletRG, ShaderStage::Mesh);
						}
					}
					else
					{
						builder.ReadIndirectArgs(cullArgsRG);
						if (useCompactMode)
						{
							builder.ReadIndirectArgs(cullCountRG);
							if (visibleMeshletRG.IsValid())
							{
								// Declare the vertex-stage BDA read explicitly so the graph barriers the meshlet compute write.
								builder.ReadBuffer(visibleMeshletRG, ShaderStage::Vertex);
							}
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

					if (resources.UseMeshShaderPath)
					{
						RenderMeshPreDepthBucket(graphics, resources, preDepthBindings,
							resources.MeshTaskArgsBuffer, resources.MeshTaskArgsBufferAddress, bucket);
						continue;
					}

					RenderPreDepthPass(graphics,
						PreDepthPassResources{ m_PreDepthBucketPipelines[bucket], preDepthBindings[bucket] },
						PreDepthPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
							resources.VisibleMeshletBufferAddress,
							resources.IndexBuffer, resources.UseIndirect, resources.IndirectBufferArgs, resources.ArgumentRanges[bucket].Count,
							resources.MainViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							resources.UseCompactMode, resources.CullCountBuffer,
							SceneVisibility::GetCountByteOffset(0, bucket, resources.MeshletCountViewOffset) });
				}
			});
	}

	void HybridDeferredSceneRenderer::AddRetestPreDepthPass(
		const FrameRasterResources& resources, RGTextureHandle sceneDepthRG, RGTextureHandle visibilityBufferRG,
		const std::array<Handle<BindGroup>, RasterBucketCount>& preDepthBindings)
	{
		const RGBufferHandle retestIndirectDrawArgsRG = resources.RetestIndirectDrawArgsRG;
		const RGBufferHandle retestCountRG = resources.RetestCountRG;
		// Resolves geometry via the same accumulated VisibleMeshletBuffer as AddPreDepthPass/Forward.
		const RGBufferHandle visibleMeshletRG = resources.VisibleMeshletRG;
		const bool useMeshShaderPath = resources.UseMeshShaderPath;
		const RGBufferHandle retestMeshTaskArgsRG = resources.RetestMeshTaskArgsRG;
		if (!retestIndirectDrawArgsRG.IsValid())
		{
			return;
		}
		m_RenderGraph.AddGraphicsPass(
			"PreDepthRetest",
			[sceneDepthRG, visibilityBufferRG, retestIndirectDrawArgsRG, retestCountRG, visibleMeshletRG, retestMeshTaskArgsRG, useMeshShaderPath](RenderGraphBuilder& builder)
			{
				builder.WriteDepthAttachment(sceneDepthRG, LOAD_OP::LOAD, STORE_OP::STORE);
				// Loaded, not cleared: P1 already wrote other slots of this same buffer.
				builder.WriteColorAttachment(visibilityBufferRG, LOAD_OP::LOAD, STORE_OP::STORE);
				if (useMeshShaderPath)
				{
					builder.ReadIndirectArgs(retestMeshTaskArgsRG, ShaderStage::Mesh);
					builder.ReadBuffer(visibleMeshletRG, ShaderStage::Mesh);
				}
				else
				{
					builder.ReadIndirectArgs(retestIndirectDrawArgsRG);
					builder.ReadIndirectArgs(retestCountRG);
					builder.ReadBuffer(visibleMeshletRG, ShaderStage::Vertex);
				}
			},
			[this, resources, preDepthBindings](GraphicsCommandList& graphics)
			{
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					const auto& range = resources.DrawRanges[bucket];

					if (resources.UseMeshShaderPath)
					{
						RenderMeshPreDepthBucket(graphics, resources, preDepthBindings,
							resources.RetestMeshTaskArgsBuffer, resources.RetestMeshTaskArgsBufferAddress, bucket);
						continue;
					}

					RenderPreDepthPass(graphics,
						PreDepthPassResources{ m_PreDepthBucketPipelines[bucket], preDepthBindings[bucket] },
						PreDepthPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
							resources.VisibleMeshletBufferAddress,
							resources.IndexBuffer, resources.UseIndirect, resources.RetestIndirectDrawArgsBuffer, resources.ArgumentRanges[bucket].Count,
							resources.MainViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							true, resources.RetestCountBuffer,
							SceneVisibility::GetCountByteOffset(0, bucket, resources.MeshletCountViewOffset) });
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
				? SceneVisibility::GetIndirectDrawArgsViewByteOffset(1 + cascadeIndex, resources.DrawCommandCapacityPerView) : 0;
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
								SceneVisibility::GetCountByteOffset(1 + cascadeIndex, bucket, resources.MeshletCountViewOffset) }, cascade);
					}
				});
		}
	}

	void HybridDeferredSceneRenderer::AddMaterialResolvePass(
		const FrameRasterResources& resources, RGTextureHandle visibilityBufferRG, RGTextureHandle sceneColorRG,
		RGTextureHandle gBufferAlbedoRG, RGTextureHandle gBufferNormalRG, RGTextureHandle gBufferRoughnessMetalnessRG)
	{
		// Visibility IDs resolve to a meshlet slot + triangle index only in Meshlet
		// granularity -- VisibilityBuffer is otherwise unused (see HybridPreDepth.vert).
		if (!resources.VisibleMeshletRG.IsValid())
		{
			return;
		}

		const RGBufferHandle visibleMeshletRG = resources.VisibleMeshletRG;
		const uint64_t visibleMeshletBufferAddress = resources.VisibleMeshletBufferAddress;
		const uint64_t instanceBufferAddress = resources.InstanceBufferAddress;
		const uint64_t vertexBufferAddress = resources.VertexBufferAddress;
		const uint64_t clusterIndexRangeBufferAddress = m_RenderScene->GetGeometryPool().GetClusterIndexRangeBufferAddress();
		const uint64_t indexBufferAddress = ResourceManager::GetBuffer(resources.IndexBuffer)->GetDeviceAddress();
		const uint32_t width = m_ViewportResolution.x;
		const uint32_t height = m_ViewportResolution.y;

		// Runs after Sky (so this pass's emission write at foreground pixels isn't wiped by
		// Sky's unconditional clear) and before Forward/DeferredLighting, regardless of Shading
		// mode. In Forward mode the write is superseded anyway: ForwardGeometry unconditionally
		// overwrites every foreground pixel afterward. In Deferred mode, AddDeferredLightingPass
		// below adds onto it, so it does reach the final image there.
		m_RenderGraph.AddComputePass(
			"MaterialResolve",
			[visibilityBufferRG, sceneColorRG, gBufferAlbedoRG, gBufferNormalRG, gBufferRoughnessMetalnessRG, visibleMeshletRG](RenderGraphBuilder& builder)
			{
				builder.ReadTexture(visibilityBufferRG, ShaderStage::Compute);
				builder.ReadBuffer(visibleMeshletRG, ShaderStage::Compute);
				builder.ReadWriteStorageImage(gBufferAlbedoRG, ShaderStage::Compute);
				builder.ReadWriteStorageImage(gBufferNormalRG, ShaderStage::Compute);
				builder.ReadWriteStorageImage(gBufferRoughnessMetalnessRG, ShaderStage::Compute);
				builder.ReadWriteStorageImage(sceneColorRG, ShaderStage::Compute);
			},
			[this, visibleMeshletBufferAddress, instanceBufferAddress, clusterIndexRangeBufferAddress, vertexBufferAddress, indexBufferAddress, width, height](
				ComputeCommandList& compute)
			{
				struct MaterialResolvePushConstants
				{
					uint64_t VisibleMeshlets = 0;
					uint64_t Instances = 0;
					uint64_t ClusterIndexRanges = 0;
					uint64_t VertexBuffer = 0;
					uint64_t IndexBuffer = 0;
					uint32_t Width = 0;
					uint32_t Height = 0;
				} pushConstants{
					visibleMeshletBufferAddress, instanceBufferAddress, clusterIndexRangeBufferAddress, vertexBufferAddress, indexBufferAddress, width, height };

				compute.BindPipeline(m_MaterialResolvePipeline);
				compute.BindDescriptorSets(m_MaterialResolveBindGroup, 0);
				compute.SetPushConstants(AsBytes(pushConstants));
				compute.Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
			});
	}

	void HybridDeferredSceneRenderer::AddDeferredLightingPass(
		const FrameRasterResources& resources, RGTextureHandle visibilityBufferRG, RGTextureHandle sceneDepthRG, RGTextureHandle sceneColorRG,
		RGTextureHandle gBufferAlbedoRG, RGTextureHandle gBufferNormalRG, RGTextureHandle gBufferRoughnessMetalnessRG,
		bool hasShadowCastingLight, const std::array<RGTextureHandle, ShadowCascadeCount>& shadowMapRG)
	{
		// Same reason as Material Resolve: a valid visibility ID only exists in Meshlet granularity.
		if (!resources.VisibleMeshletRG.IsValid())
		{
			return;
		}

		const uint32_t width = m_ViewportResolution.x;
		const uint32_t height = m_ViewportResolution.y;

		m_RenderGraph.AddComputePass(
			"DeferredLighting",
			[visibilityBufferRG, sceneDepthRG, sceneColorRG, gBufferAlbedoRG, gBufferNormalRG, gBufferRoughnessMetalnessRG,
				shadowMapRG, hasShadowCastingLight](RenderGraphBuilder& builder)
			{
				builder.ReadTexture(visibilityBufferRG, ShaderStage::Compute);
				builder.ReadTexture(sceneDepthRG, ShaderStage::Compute);
				builder.ReadTexture(gBufferAlbedoRG, ShaderStage::Compute);
				builder.ReadTexture(gBufferNormalRG, ShaderStage::Compute);
				builder.ReadTexture(gBufferRoughnessMetalnessRG, ShaderStage::Compute);
				builder.ReadWriteStorageImage(sceneColorRG, ShaderStage::Compute);
				if (hasShadowCastingLight)
				{
					for (RGTextureHandle shadowMap : shadowMapRG)
					{
						builder.ReadTexture(shadowMap, ShaderStage::Compute);
					}
				}
			},
			[this, width, height](ComputeCommandList& compute)
			{
				struct DeferredLightingPushConstants
				{
					uint32_t Width = 0;
					uint32_t Height = 0;
				} pushConstants{ width, height };

				compute.BindPipeline(m_DeferredLightingPipeline);
				compute.BindDescriptorSets(m_DeferredLightingBindGroup, 0);
				compute.SetPushConstants(AsBytes(pushConstants));
				compute.Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
			});
	}

	uint32_t HybridDeferredSceneRenderer::UpdateDebugCullingLines(uint32_t frameIndex, bool useGPUCulling)
	{
		// Only meaningful alongside GPU culling: needs this frame's
		// m_LastFrameCullViews/cached instance data, both populated only when
		// useGPUCulling (see PrepareCullingAndSubmission).
		if (m_DebugView != DebugView::Culling || !useGPUCulling)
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
			// Color bounds against the uploaded main-view frustum only.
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
				// Sky has no depth test (DepthTest=false): it fills every pixel unconditionally.
				// The pass after it (ForwardGeometry or DeferredLighting) must overwrite/add onto
				// foreground pixels itself; Sky never limits itself to the background on its own.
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
		m_RenderGraph.AddGraphicsPass(
			"ForwardGeometry",
			[sceneColorRG, sceneDepthRG, shadowMapRG, hasShadowCastingLight, cullArgsRG, cullCountRG, visibleMeshletRG,
				useGPUCulling, useCompactMode](RenderGraphBuilder& builder)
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
					// Already the frame's full accumulated count: retest-accepted
					// meshlets are appended into this same buffer in
					// AddMeshletOcclusionRetestPass (inline dual-write).
					GetSubmittedGeometry(resources.UseGPUCulling, 0, bucket, range, visibleInstances, visibleTriangles);
					graphics.RecordSubmittedGeometry(visibleInstances, visibleTriangles);
					RenderForwardPass(graphics,
						ForwardPassResources{ m_ForwardBucketPipelines[bucket], m_GeometryBindGroup },
						ForwardPassParameters{ resources.DrawStream, range.Count, resources.VertexBufferAddress, resources.InstanceBufferAddress,
							resources.VisibleMeshletBufferAddress,
							resources.IndexBuffer, resources.UseIndirect, resources.IndirectBufferArgs, resources.ArgumentRanges[bucket].Count,
							resources.MainViewByteBase + uint64_t(resources.ArgumentRanges[bucket].FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
							resources.UseCompactMode, resources.CullCountBuffer,
							SceneVisibility::GetCountByteOffset(0, bucket, resources.MeshletCountViewOffset) });
				}
			});
	}

	void HybridDeferredSceneRenderer::AddDebugLinePass(
		RGTextureHandle sceneColorRG, RGTextureHandle sceneDepthRG, uint32_t frameIndex,
		uint32_t debugLineVertexCount, bool useGPUCulling)
	{
		if (m_DebugView != DebugView::Culling || !useGPUCulling)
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
		if (m_DebugView != DebugView::HZBRejects || !m_UseHZBOcclusion || !resources.DebugHZBRejectArgsRG.IsValid())
		{
			return;
		}

		const RGBufferHandle debugArgsRG = resources.DebugHZBRejectArgsRG;
		const RGBufferHandle debugCountRG = resources.DebugHZBRejectCountRG;
		const RGBufferHandle debugVisibleMeshletRG = resources.DebugHZBRejectVisibleMeshletRG;
		const uint32_t capacity = m_SceneVisibility->GetDebugHZBRejectCapacity(frameIndex);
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

	void HybridDeferredSceneRenderer::AddVisibilityDebugPass(RGTextureHandle visibilityBufferRG, RGTextureHandle compositeOutputRG, const FrameRasterResources& resources)
	{
		const RGBufferHandle visibleMeshletRG = resources.VisibleMeshletRG;
		const uint64_t visibleMeshletBufferAddress = resources.VisibleMeshletBufferAddress;
		m_RenderGraph.AddGraphicsPass(
			"VisibilityDebugView",
			[visibilityBufferRG, compositeOutputRG, visibleMeshletRG](RenderGraphBuilder& builder)
			{
				builder.ReadTexture(visibilityBufferRG, ShaderStage::Fragment);
				if (visibleMeshletRG.IsValid())
				{
					builder.ReadBuffer(visibleMeshletRG, ShaderStage::Fragment);
				}
				builder.WriteColorAttachment(compositeOutputRG, LOAD_OP::DONT_CARE, STORE_OP::STORE);
			},
			[this, visibleMeshletBufferAddress](GraphicsCommandList& graphics)
			{
				struct VisibilityDebugPushConstants
				{
					uint64_t VisibleMeshletBufferAddress = 0;
				} pushConstants{ visibleMeshletBufferAddress };

				graphics.BindGraphicsPipeline(m_VisibilityDebugPipeline);
				graphics.BindDescriptorSets(m_VisibilityDebugBindGroup, 0);
				graphics.PushConstants(VK_SHADER_STAGE_FRAGMENT_BIT, AsBytes(pushConstants));
				graphics.Draw(3);
			});
	}

	void HybridDeferredSceneRenderer::AddGBufferDebugPass(
		RGTextureHandle gBufferAlbedoRG, RGTextureHandle gBufferNormalRG, RGTextureHandle gBufferRoughnessMetalnessRG,
		RGTextureHandle compositeOutputRG)
	{
		const uint32_t channel = (uint32_t)glm::clamp(m_DebugGBufferChannel, 0, 2);
		m_RenderGraph.AddGraphicsPass(
			"GBufferDebugView",
			[gBufferAlbedoRG, gBufferNormalRG, gBufferRoughnessMetalnessRG, compositeOutputRG](RenderGraphBuilder& builder)
			{
				builder.ReadTexture(gBufferAlbedoRG, ShaderStage::Fragment);
				builder.ReadTexture(gBufferNormalRG, ShaderStage::Fragment);
				builder.ReadTexture(gBufferRoughnessMetalnessRG, ShaderStage::Fragment);
				builder.WriteColorAttachment(compositeOutputRG, LOAD_OP::DONT_CARE, STORE_OP::STORE);
			},
			[this, channel](GraphicsCommandList& graphics)
			{
				struct GBufferDebugPushConstants
				{
					uint32_t Channel = 0;
				} pushConstants{ channel };

				graphics.BindGraphicsPipeline(m_GBufferDebugPipeline);
				graphics.BindDescriptorSets(m_GBufferDebugBindGroup, 0);
				graphics.PushConstants(VK_SHADER_STAGE_FRAGMENT_BIT, AsBytes(pushConstants));
				graphics.Draw(3);
			});
	}

	void HybridDeferredSceneRenderer::CompileAndSubmitFrame(uint32_t frameIndex, bool usesMeshShaderPath)
	{
		m_RenderGraph.Compile();

		CommandBuffer* commandBuffer = Renderer::GetMainCommandBuffer(m_Specification.SwapChainTarget);
		CORE_ASSERT(commandBuffer, "Invalid Hybrid main command buffer");
		{
			CORE_PROFILE_SCOPE("GraphExecute");
			// The legacy pipeline-statistics query is incompatible with a mesh-shader draw
			// (VUID-vkCmdDrawMeshTasksIndirectEXT-pipelineStatistics-07076); every other pass this
			// frame still rasterizes indexed, but PreDepth alone can switch, so the whole recording
			// is excluded rather than trying to pause/resume the query around just that pass.
			const bool enablePipelineStatistics = !usesMeshShaderPath;
			commandBuffer->BeginRenderThread(enablePipelineStatistics);
			m_RenderGraph.Execute(*commandBuffer, frameIndex, &Renderer::GetFrameStatistics());
			commandBuffer->EndRenderThread(enablePipelineStatistics);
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

		// Save previous configuration
		m_CompletedRenderConfiguration = m_FrameRenderConfigurations[frameIndex];

		UpdateBuffersAndBindings();
		m_RenderScene->SetCacheInstanceDataForDebug(m_ShowSphereSanityStats || (m_DebugView == DebugView::Culling));

		// GPU culling needs indirect submission: only GPU-written draw args can
		// skip individual instances, a DrawStream replay can't.
		const uint32_t instanceCount = m_RenderScene->GetInstanceCount();
		// instanceCount > 0 guards EnsureIndirectDrawArgsCapacity/ImportBuffer below: an
		// empty scene never gets an InstanceCull args buffer at all, so GPU
		// culling has nothing valid to import or read as indirect args.
		const bool useGPUCulling = m_UseGPUCulling && instanceCount > 0;
		const bool useIndirect = useGPUCulling || m_UseIndirectSubmission;
		if (!useGPUCulling)
		{
			m_CullStatsCache.clear();
			m_CullStatsViewCount = 0;
			m_RetestCullStatsCache.clear();
			m_SceneVisibility->InvalidateReadback(CullPhase::Initial, frameIndex);
			m_SceneVisibility->InvalidateReadback(CullPhase::OcclusionRetest, frameIndex);
		}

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
		const RGTextureHandle visibilityBufferRG = m_RenderGraph.ImportRenderTarget(m_VisibilityBuffer, "VisibilityBuffer");
		const RGTextureHandle compositeOutputRG = m_RenderGraph.ImportRenderTarget(m_CompositeOutput, "CompositeOutput");
		const RGTextureHandle gBufferAlbedoRG = m_RenderGraph.ImportRenderTarget(m_GBufferAlbedo, "GBufferAlbedo");
		const RGTextureHandle gBufferNormalRG = m_RenderGraph.ImportRenderTarget(m_GBufferNormal, "GBufferNormal");
		const RGTextureHandle gBufferRoughnessMetalnessRG = m_RenderGraph.ImportRenderTarget(m_GBufferRoughnessMetalness, "GBufferRoughnessMetalness");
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
		
		const bool initialHZBHistoryValid = m_HZBHistoryValid;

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
		resources.DrawCommandCapacityPerView = plan.DrawCommandCapacityPerView;
		resources.MeshletCountViewOffset = plan.MeshletCountViewOffset;
		resources.MainViewByteBase = plan.MainViewByteBase;
		resources.VisibleMeshletBufferAddress = plan.VisibleMeshletBufferAddress;
		resources.VisibleMeshletRG = plan.VisibleMeshletRG;
		resources.RetestIndirectDrawArgsRG = plan.RetestIndirectDrawArgsRG;
		resources.RetestCountRG = plan.RetestCountRG;
		resources.RetestIndirectDrawArgsBuffer = plan.RetestIndirectDrawArgsBuffer;
		resources.RetestCountBuffer = plan.RetestCountBuffer;
		resources.UseMeshShaderPath = plan.UseMeshShaderArgs;
		resources.MeshTaskArgsRG = plan.MeshTaskArgsRG;
		resources.RetestMeshTaskArgsRG = plan.RetestMeshTaskArgsRG;
		resources.MeshTaskArgsBuffer = plan.MeshTaskArgsBuffer;
		resources.RetestMeshTaskArgsBuffer = plan.RetestMeshTaskArgsBuffer;
		resources.MeshTaskArgsBufferAddress = plan.MeshTaskArgsBufferAddress;
		resources.RetestMeshTaskArgsBufferAddress = plan.RetestMeshTaskArgsBufferAddress;
		resources.ClusterIndexRangeBufferAddress = plan.ClusterIndexRangeBufferAddress;
		resources.ClusterLocalGeometryRangeBufferAddress = plan.ClusterLocalGeometryRangeBufferAddress;
		resources.MeshletVertexReferenceBufferAddress = plan.MeshletVertexReferenceBufferAddress;
		resources.MeshletLocalTriangleBufferAddress = plan.MeshletLocalTriangleBufferAddress;
		resources.DebugHZBRejectArgsRG = plan.DebugHZBRejectArgsRG;
		resources.DebugHZBRejectCountRG = plan.DebugHZBRejectCountRG;
		resources.DebugHZBRejectVisibleMeshletRG = plan.DebugHZBRejectVisibleMeshletRG;
		resources.DebugHZBRejectArgsBuffer = plan.DebugHZBRejectArgsBuffer;
		resources.DebugHZBRejectCountBuffer = plan.DebugHZBRejectCountBuffer;
		resources.DebugHZBRejectVisibleMeshletBufferAddress = plan.DebugHZBRejectVisibleMeshletBufferAddress;
		
		const bool meshletPathActive = resources.MeshletCountViewOffset != 0;

		EffectiveRenderConfiguration renderConfiguration{};
		renderConfiguration.GPUCullingEnabled = resources.UseGPUCulling;
		renderConfiguration.CompactModeEnabled = resources.UseCompactMode;
		renderConfiguration.ConeCullingEnabled = meshletPathActive && m_UseConeCulling;
		renderConfiguration.HZBOcclusionEnabled = meshletPathActive && m_UseHZBOcclusion && initialHZBHistoryValid;

		if (meshletPathActive)
		{
			renderConfiguration.Rasterization = resources.UseMeshShaderPath
				? RasterPath::MeshletMeshShader
				: RasterPath::MeshletIndexed;
		}
		else
		{
			renderConfiguration.Rasterization = RasterPath::Instance;
		}

		const uint32_t cullViewCount = hasShadowCastingLight ? 1u + ShadowCascadeCount : 1u;

		AddPreDepthPass(resources, sceneDepthRG, visibilityBufferRG, preDepthBindings);
		AddHZBBuildPass(sceneDepthRG, hzbRG, "HZBBuildPhase1");
		AddInstanceOcclusionRetestPass(plan, frameIndex, cullViewCount, instanceBufferAddress, hzbRG);
		AddMeshletOcclusionRetestPass(plan, frameIndex, cullViewCount, instanceBufferAddress, hzbRG);
		AddRetestPreDepthPass(resources, sceneDepthRG, visibilityBufferRG, preDepthBindings);
		AddHZBBuildPass(sceneDepthRG, hzbRG, "HZBBuildFinal");
		AddShadowPasses(resources, hasShadowCastingLight, shadowMapRG, shadowBindings);

		// Sky has no depth test and fills every pixel unconditionally (see AddSkyPass), so it
		// must run before every pass that paints the foreground -- those are what actually keep
		// the background visible, by only touching pixels that have real geometry.
		AddSkyPass(sceneColorRG, sceneDepthRG);

		const uint32_t debugLineVertexCount = UpdateDebugCullingLines(frameIndex, useGPUCulling);

		if (m_UseDeferredShading && m_MeshletDrawCapacitySupported)
		{
			// GBufferPass
			AddMaterialResolvePass(resources, visibilityBufferRG, sceneColorRG, gBufferAlbedoRG, gBufferNormalRG, gBufferRoughnessMetalnessRG);
			// Adds onto Material Resolve's emission; skips background pixels (InvalidVisibilityId),
			// leaving Sky's own output there untouched.
			AddDeferredLightingPass(resources, visibilityBufferRG, sceneDepthRG, sceneColorRG,
				gBufferAlbedoRG, gBufferNormalRG, gBufferRoughnessMetalnessRG, hasShadowCastingLight, shadowMapRG);
				
			if (resources.VisibleMeshletRG.IsValid())
			{
				renderConfiguration.Shading = GeometryShadingPath::Deferred;
			}
		}
		else
		{
			AddForwardGeometryPass(resources, sceneColorRG, sceneDepthRG, hasShadowCastingLight, shadowMapRG);
			renderConfiguration.Shading = GeometryShadingPath::Forward;
		}
		AddDebugLinePass(sceneColorRG, sceneDepthRG, frameIndex, debugLineVertexCount, useGPUCulling);
		AddHZBRejectDebugPass(sceneColorRG, sceneDepthRG, frameIndex, resources);

		if (m_DebugView == DebugView::HZB)
		{
			AddHZBDebugPass(hzbRG, compositeOutputRG, frameIndex);
		}
		else if (m_DebugView == DebugView::VisibilityBuffer && m_MeshletDrawCapacitySupported)
		{
			AddVisibilityDebugPass(visibilityBufferRG, compositeOutputRG, resources);
		}
		else if (m_DebugView == DebugView::GBuffer && m_MeshletDrawCapacitySupported)
		{
			AddGBufferDebugPass(gBufferAlbedoRG, gBufferNormalRG, gBufferRoughnessMetalnessRG, compositeOutputRG);
		}
		else
		{
			AddCompositePass(sceneColorRG, compositeOutputRG);
		}

		m_FrameRenderConfigurations[frameIndex] = renderConfiguration;

		CompileAndSubmitFrame(frameIndex, resources.UseMeshShaderPath);
	}

	void HybridDeferredSceneRenderer::StartClusterLodDiagnostic(const GeometryDiagnosticPrototype& prototype, ClusterLodExperiment experiment)
	{
		if (m_ClusterLodJob.valid())
		{
			return;
		}

		m_ClusterLodReport = "Prototype " + prototype.Label + "\n";
		if (!prototype.NodeName.empty())
		{
			m_ClusterLodReport += "Node: " + prototype.NodeName + "\n";
		}

		std::vector<MeshVertex> vertices;
		std::vector<MeshTriangleIndices> triangles;
		if (!prototype.CopyGeometry(vertices, triangles))
		{
			m_ClusterLodReport += "CPU geometry unavailable or invalid. Inspect the scene again.\n";
			NV_CORE_ERROR("{}", m_ClusterLodReport);
			return;
		}

		// The worker owns the snapshot so the scene and its assets can be released independently.
		m_ClusterLodJob = std::async(std::launch::async, [experiment, vertices = std::move(vertices), triangles = std::move(triangles)]()
		{
			return BuildClusterLodPrototypeReport(vertices, triangles, experiment);
		});
	}

	void HybridDeferredSceneRenderer::UI_GeometryDiagnostics()
	{
		if (m_ClusterLodJob.valid() && m_ClusterLodJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			m_ClusterLodReport += m_ClusterLodJob.get();
			NV_CORE_INFO("{}", m_ClusterLodReport);
		}

		// Shader and pipeline creation run on the render queue after the requesting UI frame.
		if (m_ClusterValidationRequested)
		{
			m_ClusterValidationRequested = false;
			const ComputePipeline* pipeline = ResourceManager::GetComputePipeline(m_ClusterValidationPipeline);
			if (m_SubmissionLockedForBenchmark || !m_RenderScene || !pipeline || !pipeline->GetHandle())
			{
				m_ClusterValidationReport = "GPU validation INCOMPLETE: benchmark active or scene/pipeline unavailable.\n";
			}
			else
			{
				m_ClusterValidationReport = m_RenderScene->ValidateResidentClusters(m_ClusterValidationPipeline);
			}
			NV_CORE_INFO("{}", m_ClusterValidationReport);
		}

		if (!m_ShowGeometryDiagnosticReport)
		{
			return;
		}

		ImGui::SetNextWindowSize(ImVec2(900.0f, 550.0f), ImGuiCond_FirstUseEver);
		if (ImGui::Begin("Geometry and material diagnostics", &m_ShowGeometryDiagnosticReport, ImGuiWindowFlags_HorizontalScrollbar))
		{
			ImGui::BeginDisabled(m_ClusterLodJob.valid() || m_SubmissionLockedForBenchmark || !m_RenderScene);
			if (ImGui::Button("Validate GPU hierarchies"))
			{
				if (!m_ClusterValidationPipeline.IsValid())
				{
					auto& shaders = RendererResources::GetShaderLibrary();
					ShaderSpecification spec{};
					spec.Name = "ValidateClusterHierarchy";
					spec.Stages = { { VK_SHADER_STAGE_COMPUTE_BIT, "engine://Shaders/Culling/ValidateClusterHierarchy.comp" } };
					shaders.Load(spec, true);
					m_ClusterValidationPipeline = ResourceManager::CreateComputePipeline(shaders.Get(spec.Name));
				}
				m_ClusterValidationRequested = true;
				m_ClusterValidationReport = "Validating all registered hierarchies...\n";
			}
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::TextDisabled("All registered sources. Waits for the GPU.");
			const auto& prototypes = m_GeometryDiagnosticReport.Prototypes;
			if (!prototypes.empty())
			{
				ImGui::BeginDisabled(m_ClusterLodJob.valid() || m_SubmissionLockedForBenchmark);
				ImGui::SetNextItemWidth(480.0f);
				if (ImGui::BeginCombo("Prototype", prototypes[m_SelectedPrototype].Label.c_str()))
				{
					for (size_t i = 0; i < prototypes.size(); ++i)
					{
						if (ImGui::Selectable(prototypes[i].Label.c_str(), i == m_SelectedPrototype) && i != m_SelectedPrototype)
						{
							m_SelectedPrototype = i;
							m_ClusterLodReport.clear();
						}
						if (ImGui::IsItemHovered() && !prototypes[i].NodeName.empty())
						{
							ImGui::SetTooltip("%s", prototypes[i].NodeName.c_str());
						}
					}
					ImGui::EndCombo();
				}
				if (ImGui::Button("Compare simplification (128v/124t)"))
				{
					StartClusterLodDiagnostic(prototypes[m_SelectedPrototype], ClusterLodExperiment::Simplification);
				}
				ImGui::SameLine();
				if (ImGui::Button("Compare cluster sizes (64v vs 128v)"))
				{
					StartClusterLodDiagnostic(prototypes[m_SelectedPrototype], ClusterLodExperiment::ClusterSize);
				}
				ImGui::EndDisabled();
				ImGui::SameLine();
			}
			else
			{
				ImGui::TextDisabled("No loaded prototypes in the ranked geometry.");
			}
			ImGui::BeginDisabled(m_ClusterLodJob.valid());
			if (ImGui::Button("Copy report"))
			{
				const std::string report = m_ClusterValidationReport + m_ClusterLodReport + m_GeometryDiagnosticReport.Text;
				ImGui::SetClipboardText(report.c_str());
			}
			ImGui::EndDisabled();
			if (m_ClusterLodJob.valid())
			{
				ImGui::SameLine();
				ImGui::TextDisabled("Building and validating cluster hierarchies...");
			}
			ImGui::TextDisabled("Snapshot: click Inspect again after moving the camera or changing the scene.");
			if (!m_ClusterValidationReport.empty())
			{
				ImGui::TextUnformatted(m_ClusterValidationReport.c_str());
				ImGui::Separator();
			}
			if (!m_ClusterLodReport.empty())
			{
				ImGui::TextUnformatted(m_ClusterLodReport.c_str());
				ImGui::Separator();
			}
			ImGui::TextUnformatted(m_GeometryDiagnosticReport.Text.c_str());
		}
		ImGui::End();
	}

	void HybridDeferredSceneRenderer::OnImGuiRender()
	{
		if (ImGui::Begin("Renderer"))
		{
			ImGui::BeginDisabled(m_ClusterLodJob.valid() || m_SubmissionLockedForBenchmark);
			if (ImGui::Button("Inspect geometry and materials") && m_RenderScene)
			{
				const CullView* mainView = m_LastFrameCullViews.empty() ? nullptr : &m_LastFrameCullViews.front();
				m_GeometryDiagnosticReport = m_RenderScene->BuildGeometryDiagnosticReport(mainView);
				m_SelectedPrototype = 0;
				m_ClusterValidationReport.clear();
				m_ClusterLodReport.clear();
				m_ShowGeometryDiagnosticReport = true;
			}
			ImGui::EndDisabled();
			if (!m_ShowGeometryDiagnosticReport && !m_GeometryDiagnosticReport.Text.empty())
			{
				ImGui::SameLine();
				if (ImGui::Button("Show report"))
				{
					m_ShowGeometryDiagnosticReport = true;
				}
			}
			UI_RendererSettings(false);
		}
		ImGui::End();
		UI_GeometryDiagnostics();
	}

	HybridDeferredSceneRenderer::VisibilityMemoryStats HybridDeferredSceneRenderer::GetVisibilityMemoryStats() const
	{
		const auto& plan = m_CompletedMeshletCapacityDiagnostics;
		if (!plan.MeshletPathActive)
		{
			return {};
		}

		VisibilityMemoryStats stats;
		stats.Valid = true;
		stats.PayloadBytes = m_CompletedVisibilityAllocations.GetPayloadBytes();
		stats.PlannedVisibleSlots = plan.PlannedVisibleSlots;
		stats.PlannedRetestWorkItems = plan.PlannedRetestWorkItems;
		stats.PlannedBucketSlots = plan.PlannedBucketSlots;
		return stats;
	}

	HybridDeferredSceneRenderer::VisibilityDemandSnapshot HybridDeferredSceneRenderer::GetVisibilityDemandSnapshot() const
	{
		VisibilityDemandSnapshot demand{};
		const auto& sample = m_CompletedMeshletCapacityDiagnostics;
		if (!sample.MeshletPathActive || sample.ViewCount == 0 || sample.ViewCount != m_CullStatsViewCount ||
			sample.ViewCount != m_RetestCullStatsViewCount)
		{
			return demand;
		}

		const uint32_t stride = sample.ViewCount * RasterBucketCount;
		const uint32_t requestedBase = SceneVisibility::RequestedVisibleCountRegion * stride;
		const uint32_t retestBase = SceneVisibility::RequestedRetestCountRegion * stride;
		if (m_CullStatsCache.size() < requestedBase + stride || m_RetestCullStatsCache.size() < retestBase + stride)
		{
			return demand;
		}

		for (uint32_t i = 0; i < stride; ++i)
		{
			demand.OverflowFlags |= m_CullStatsCache[9u * stride + i] | m_RetestCullStatsCache[9u * stride + i];
		}

		// The initial readback precedes the retest append to the shared visible list.
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			auto& counts = demand.MainViewBuckets[bucket];
			counts.FrustumCandidates = (uint64_t(m_CullStatsCache[10u * stride + bucket]) << 32u) | m_CullStatsCache[8u * stride + bucket];
			counts.InitialRequested = m_CullStatsCache[requestedBase + bucket];
			counts.RetestRequested = m_RetestCullStatsCache[requestedBase + bucket];
			counts.InitialAccepted = m_CullStatsCache[2u * stride + bucket];
			counts.RetestAccepted = m_RetestCullStatsCache[2u * stride + bucket];
			counts.Capacity = sample.PlannedBucketSlots[bucket];

			demand.FrustumCandidates += counts.FrustumCandidates;
			demand.TotalRequested += counts.Requested();
			demand.TotalAccepted += counts.Accepted();
			demand.TotalDropped += counts.Dropped();
			demand.TotalUnused += counts.Unused();
			demand.RetestWorkItemsQueued += uint64_t(m_CullStatsCache[11u * stride + bucket]) + m_RetestCullStatsCache[11u * stride + bucket];
			demand.CulledByFrustum += m_CullStatsCache[3u * stride + bucket];
			demand.CulledByCone += m_CullStatsCache[4u * stride + bucket];
			demand.InitiallyOccludedByHZB += m_CullStatsCache[5u * stride + bucket];
		}
		demand.RetestWorkItemsRequested = m_RetestCullStatsCache[retestBase];
		demand.Valid = true;
		return demand;
	}

	void HybridDeferredSceneRenderer::UI_VisibilityDemand()
	{
		const auto demand = GetVisibilityDemandSnapshot();
		if (!demand.Valid)
		{
			ImGui::TextDisabled("Waiting for a completed meshlet frame.");
			return;
		}

		const auto& sample = m_CompletedMeshletCapacityDiagnostics;
		const uint32_t overflowFlags = demand.OverflowFlags;
		if (overflowFlags != 0u)
		{
			ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "INCOMPLETE FRAME (delayed):%s%s",
				(overflowFlags & 1u) ? " retest overflow" : "", (overflowFlags & 2u) ? " visible overflow" : "");
		}
		ImGui::TextUnformatted("Main view demand (same completed frame):");
		static const char* bucketNames[] = { "Opaque", "Opaque two-sided", "Masked", "Masked two-sided" };
		// Use a compact per-bucket tree rather than a wide table in the renderer panel.
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			const auto& counts = demand.MainViewBuckets[bucket];
			const uint64_t dropped = counts.Dropped();
			ImGui::PushID(static_cast<int>(bucket));
			if (dropped != 0)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.3f, 1.0f));
			}
			const bool expanded = ImGui::TreeNode("Demand", "%s: %llu / %llu accepted%s", bucketNames[bucket],
				static_cast<unsigned long long>(counts.Accepted()), static_cast<unsigned long long>(counts.Requested()), dropped != 0 ? " (overflow)" : "");
			if (dropped != 0)
			{
				ImGui::PopStyleColor();
			}
			if (expanded)
			{
				ImGui::Text("Potential: %llu | Frustum candidates: %llu", static_cast<unsigned long long>(sample.BucketDrawSlots[bucket]), static_cast<unsigned long long>(counts.FrustumCandidates));
				ImGui::Text("P1 requested / accepted: %llu / %llu", static_cast<unsigned long long>(counts.InitialRequested), static_cast<unsigned long long>(counts.InitialAccepted));
				ImGui::Text("P2 requested / accepted: %llu / %llu", static_cast<unsigned long long>(counts.RetestRequested), static_cast<unsigned long long>(counts.RetestAccepted));
				ImGui::Text("Capacity: %llu | Unused: %llu", static_cast<unsigned long long>(counts.Capacity), static_cast<unsigned long long>(counts.Unused()));
				ImGui::Text("Dropped: %llu | Peak requested: %llu", static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(m_PeakVisibleRequests[bucket]));
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
		ImGui::Text("Frustum candidate slots: %llu", static_cast<unsigned long long>(demand.FrustumCandidates));
		ImGui::Text("Requested: %llu | Accepted: %llu", static_cast<unsigned long long>(demand.TotalRequested), static_cast<unsigned long long>(demand.TotalAccepted));
		ImGui::Text("Dropped: %llu | Unused capacity: %llu", static_cast<unsigned long long>(demand.TotalDropped), static_cast<unsigned long long>(demand.TotalUnused));
		const uint64_t extraSlots = demand.TotalRequested > sample.PlannedVisibleSlots ? demand.TotalRequested - sample.PlannedVisibleSlots : 0;
		ImGui::Text("Total demand above planned capacity: %llu", static_cast<unsigned long long>(extraSlots));
		ImGui::Text("Peak total requested: %llu", static_cast<unsigned long long>(m_PeakTotalVisibleRequests));
		const uint64_t retestRequested = demand.RetestWorkItemsRequested;
		const uint64_t queuedRetest = demand.RetestWorkItemsQueued;
		ImGui::Text("Retest requested / queued / capacity: %llu / %llu / %u", static_cast<unsigned long long>(retestRequested), static_cast<unsigned long long>(queuedRetest), sample.PlannedRetestWorkItems);
		ImGui::Text("Retest dropped: %llu | Peak requested: %u", static_cast<unsigned long long>(retestRequested > queuedRetest ? retestRequested - queuedRetest : 0), m_PeakRetestRequests);
		if ((overflowFlags & 1u) != 0u)
		{
			ImGui::TextWrapped("Retest overflow: visible demand excludes work that never reached P2.");
		}
		ImGui::TextDisabled("Peaks of sampled frames since renderer creation. Demand can change when more occluders fit.");
		if (ImGui::TreeNode("Allocated slots (completed frame, all views)"))
		{
			const auto& allocation = m_CompletedVisibilityAllocations;
			ImGui::Text("Initial draw args: %u", allocation.InitialDrawSlots);
			ImGui::Text("Retest draw args: %u", allocation.RetestDrawSlots);
			ImGui::Text("Visible meshlets: %u", allocation.VisibleSlots);
			ImGui::Text("Initial work items: %u", allocation.InitialWorkItems);
			ImGui::Text("Retest work items: %u", allocation.RetestWorkItems);
			ImGui::Text("Payload: %.2f MiB", double(allocation.GetPayloadBytes()) / (1024.0 * 1024.0));
			ImGui::TreePop();
		}
	}

	void HybridDeferredSceneRenderer::UI_RendererSettings(bool embedded)
	{
		{
			// Deferred needs Meshlet granularity for a valid VisibilityBuffer (see
			// m_UseMeshletDraws below); Forward stays the validated default until its
			// image is confirmed against Deferred's.
			ImGui::Checkbox("Shading: Deferred (visibility buffer)###Shading: Deferred", &m_UseDeferredShading);
			if (m_UseDeferredShading && !m_UseMeshletDraws)
			{
				ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.2f, 1.0f), "Unlit: enable \"Draw by meshlet\" too (Deferred is meshlet-granularity only).");
			}

			// GPU culling forces indirect submission, so the Direct/Indirect
			// combo below only matters when it's off. Disabled rather than
			// hidden during a benchmark run (SetGPUCulling/SetCompactMode) so
			// its last-applied value stays visible instead of looking stale.
			ImGui::BeginDisabled(m_SubmissionLockedForBenchmark);
			ImGui::Checkbox("GPU Culling", &m_UseGPUCulling);
			if (m_UseGPUCulling)
			{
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
						ImGui::TextUnformatted("Initial work queue or device limits unsupported. Using instance draws and forward shading.");
					}
					if (m_UseMeshletDraws)
					{
						ImGui::Checkbox("Subgroup compaction", &m_UseSubgroupCompaction);
						ImGui::Checkbox("Cone culling", &m_UseConeCulling);
						ImGui::Checkbox("Occlusion culling (HZB)", &m_UseHZBOcclusion);
						if (RendererContext::GetCurrentDevice()->SupportsMeshShaders())
						{
							// A/B alternative to the indexed PreDepth path below -- never the Deferred default.
							ImGui::Checkbox("PreDepth rasterization: Mesh shaders", &m_UseMeshShaderRasterization);
						}
						else
						{
							m_UseMeshShaderRasterization = false;
						}
					}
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

			static const char* debugViews[] = {
				"Lit", "Culling", "Shadow cascades", "Meshlets", "HZB",
				"Visibility buffer", "GBuffer", "HZB rejects"
			};
			int debugView = static_cast<int>(m_DebugView);
			if (ImGui::Combo("Debug view", &debugView, debugViews, IM_ARRAYSIZE(debugViews)))
			{
				m_DebugView = static_cast<DebugView>(debugView);
			}

			if (m_DebugView == DebugView::HZB)
			{
				const int32_t maxMip = std::max(0, static_cast<int32_t>(m_HZBBuilder->GetMipCount()) - 1);
				ImGui::SliderInt("HZB mip", &m_DebugHZBMip, 0, maxMip);
			}
			if (m_DebugView == DebugView::GBuffer)
			{
				static const char* gBufferChannels[] = { "Albedo", "Normal", "Roughness/Metalness" };
				ImGui::Combo("GBuffer channel", &m_DebugGBufferChannel, gBufferChannels, IM_ARRAYSIZE(gBufferChannels));
			}
			if (m_DebugView == DebugView::Culling && !m_UseGPUCulling)
			{
				ImGui::TextDisabled("Requires GPU culling.");
			}
			if ((m_DebugView == DebugView::VisibilityBuffer || m_DebugView == DebugView::GBuffer ||
				m_DebugView == DebugView::HZBRejects) &&
				(!m_UseGPUCulling || !m_UseCompactMode || !m_UseMeshletDraws || !m_MeshletDrawCapacitySupported))
			{
				ImGui::TextDisabled("Requires active meshlet culling.");
			}
			if (m_DebugView == DebugView::GBuffer && !m_UseDeferredShading)
			{
				ImGui::TextDisabled("Requires deferred shading.");
			}
			if (m_DebugView == DebugView::HZBRejects && !m_UseHZBOcclusion)
			{
				ImGui::TextDisabled("Requires HZB occlusion culling.");
			}

			ImGui::Checkbox("Enable shadows", &m_ShadowsEnabled);

			if (ImGui::TreeNode("Debug options"))
			{
				ImGui::BeginDisabled(m_SubmissionLockedForBenchmark || !m_UseGPUCulling);
				ImGui::Checkbox("Freeze culling view", &m_FreezeCullingView);
				ImGui::Checkbox("Debug: disable shadow near-plane skip", &m_DebugDisableNearPlaneSkip);
				ImGui::EndDisabled();
				ImGui::Checkbox("Debug: force main view to occlusion retest###Debug: force all to phase 2", &m_DebugForceMainViewToRetest);
				ImGui::Text("HZB mip reduction: %s", m_HZBBuilder->UsesMinmaxSampler() ? "VK_SAMPLER_REDUCTION_MODE_MAX" : "4 texel fetches (fallback)");
				if (m_ShadowMapsBound && ImGui::TreeNode("Shadow maps"))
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
				ImGui::TreePop();
			}

			if (!embedded && ImGui::TreeNodeEx("Meshlet capacity", ImGuiTreeNodeFlags_DefaultOpen))
			{
				const auto& diagnostics = m_MeshletCapacityDiagnostics;
				ImGui::TextWrapped("Configured budgets: %u visible / view, %u retest items (main view).", m_Specification.Visibility.MaxVisibleMeshletsPerView, m_Specification.Visibility.MaxRetestWorkItems);
				ImGui::TextDisabled("Edit in Engine Settings > Visibility Pool.");
				if (!diagnostics.Evaluated)
				{
					ImGui::TextWrapped("No meshlet capacity check in the last frame. Requires GPU culling, compact mode and Draw by meshlet.");
				}
				else
				{
					if (m_MeshletDrawCapacitySupported)
					{
						ImGui::TextUnformatted("Meshlet path enabled (bounded outputs).");
					}
					else
					{
						ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "Fallback: instance draws");
					}
					ImGui::Text("Instances: %u | Views: %u", diagnostics.InstanceCount, diagnostics.ViewCount);
					ImGui::TextWrapped("Potential meshlet slots per view: %llu", static_cast<unsigned long long>(diagnostics.PotentialDrawSlots));
					ImGui::TextWrapped("Planned slots per view: %u | Retest work items: %u", diagnostics.PlannedVisibleSlots, diagnostics.PlannedRetestWorkItems);
					const uint64_t plannedPayload = uint64_t(diagnostics.PlannedVisibleSlots) * (uint64_t(diagnostics.ViewCount) * (sizeof(IndirectDrawCommand) + sizeof(VisibleMeshlet)) + sizeof(IndirectDrawCommand))
						+ uint64_t(diagnostics.ViewCount) * diagnostics.InitialWorkItems * sizeof(MeshletWorkItem)
						+ uint64_t(diagnostics.PlannedRetestWorkItems) * sizeof(MeshletWorkItem);
					ImGui::Text("Planned payload: %.2f MiB / frame slot", double(plannedPayload) / (1024.0 * 1024.0));
					const uint64_t hardVisibleLimit = std::min({ uint64_t(VisibilityMeshletSlotLimit - 1u), diagnostics.MaxDrawSlotsPerView,
						diagnostics.MaxVisibleSlotsPerView, uint64_t(RasterBucketCount) * diagnostics.MaxBucketSlots });
					ImGui::Text("Hard visible limit / view (all buckets): %llu | Per bucket: %llu",
						static_cast<unsigned long long>(hardVisibleLimit), static_cast<unsigned long long>(diagnostics.MaxBucketSlots));
					uint64_t sceneBucketLimit = 0;
					for (uint64_t potentialSlots : diagnostics.BucketDrawSlots)
					{
						sceneBucketLimit += std::min(potentialSlots, diagnostics.MaxBucketSlots);
					}
					const uint64_t sceneVisibleLimit = std::min(hardVisibleLimit, sceneBucketLimit);
					ImGui::Text("Scene visible limit / view: %llu", static_cast<unsigned long long>(sceneVisibleLimit));
					ImGui::TextDisabled("Format/device limits only, not a VRAM availability check.");
					ImGui::Text("Budget not planned: %u slots / view", m_Specification.Visibility.MaxVisibleMeshletsPerView - diagnostics.PlannedVisibleSlots);
					ImGui::TextDisabled("Bucket allocation weighted by registered meshlet occurrences.");
					uint64_t allocatedPayload = 0;
					for (uint32_t slot = 0; slot < SceneVisibility::FrameCount; ++slot)
					{
						allocatedPayload += m_SceneVisibility->GetAllocationStats(slot).GetPayloadBytes();
					}
					ImGui::Text("Allocated payload (all frame slots): %.2f MiB", double(allocatedPayload) / (1024.0 * 1024.0));
					ImGui::TextDisabled("Five draw/visible/work buffers only; retained allocations may exceed the current plan.");
					if (ImGui::TreeNode("Device-local memory budget"))
					{
						const auto physicalDevice = RendererContext::GetCurrentDevice()->GetPhysicalDevice();
						const bool hasMemoryBudget = physicalDevice->IsExtensionSupported(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
						VkPhysicalDeviceMemoryBudgetPropertiesEXT memoryBudget{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
						VkPhysicalDeviceMemoryProperties2 memoryProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2 };
						memoryProperties.pNext = hasMemoryBudget ? &memoryBudget : nullptr;
						vkGetPhysicalDeviceMemoryProperties2(physicalDevice->GetVulkanPhysicalDevice(), &memoryProperties);
						constexpr double bytesPerMiB = 1024.0 * 1024.0;
						for (uint32_t heap = 0; heap < memoryProperties.memoryProperties.memoryHeapCount; ++heap)
						{
							const auto& properties = memoryProperties.memoryProperties.memoryHeaps[heap];
							if ((properties.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0)
							{
								continue;
							}
							ImGui::Text("Heap %u physical capacity: %.2f MiB", heap, double(properties.size) / bytesPerMiB);
							if (hasMemoryBudget)
							{
								const uint64_t budget = memoryBudget.heapBudget[heap];
								const uint64_t usage = memoryBudget.heapUsage[heap];
								const uint64_t headroom = budget > usage ? budget - usage : 0;
								ImGui::Text("  Process usage / budget: %.2f / %.2f MiB", double(usage) / bytesPerMiB, double(budget) / bytesPerMiB);
								ImGui::Text("  Estimated headroom: %.2f MiB", double(headroom) / bytesPerMiB);
							}
						}
						if (hasMemoryBudget)
						{
							ImGui::TextWrapped("Driver estimates, not guaranteed allocatable memory. No allocations are changed here.");
						}
						else
						{
							ImGui::TextDisabled("VK_EXT_memory_budget unavailable; heap capacity is not free memory.");
						}
						ImGui::TreePop();
					}
					UI_VisibilityDemand();
					ImGui::TextWrapped("Planned requirements / device limits:");
					const auto showLimit = [](const char* label, uint64_t required, uint64_t limit)
					{
						const bool exceeded = required > limit;
						if (exceeded)
						{
							ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.3f, 1.0f));
						}
						ImGui::TextWrapped("%s: %llu / %llu%s", label,
							static_cast<unsigned long long>(required), static_cast<unsigned long long>(limit),
							exceeded ? " (exceeded)" : "");
						if (exceeded)
						{
							ImGui::PopStyleColor();
						}
					};
					const uint64_t drawSlots = diagnostics.PotentialDrawSlots;
					showLimit("Visibility ID slots", diagnostics.PlannedVisibleSlots, VisibilityMeshletSlotLimit - 1u);
					showLimit("Initial draw slots / view", diagnostics.PlannedVisibleSlots, diagnostics.MaxDrawSlotsPerView);
					showLimit("Visible meshlet slots / view", diagnostics.PlannedVisibleSlots, diagnostics.MaxVisibleSlotsPerView);
					showLimit("Retest work items (main view)", diagnostics.PlannedRetestWorkItems, diagnostics.MaxRetestWorkItems);
					showLimit("Initial work items / view", diagnostics.InitialWorkItems, diagnostics.MaxInitialWorkItemsPerView);

					if (ImGui::TreeNode("Draw capacity per bucket"))
					{
						static const char* bucketNames[] = { "Opaque", "Opaque two-sided", "Masked", "Masked two-sided" };
						for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
						{
							const uint64_t bucketLimit = std::min(diagnostics.BucketDrawSlots[bucket], diagnostics.MaxBucketSlots);
							showLimit(bucketNames[bucket], diagnostics.PlannedBucketSlots[bucket], bucketLimit);
							ImGui::Text("  Potential: %llu", static_cast<unsigned long long>(diagnostics.BucketDrawSlots[bucket]));
						}
						ImGui::TreePop();
					}

					// Preserve the original unbounded planner diagnostics separately from the active budget checks.
					if (ImGui::TreeNode("Unbounded requirements / device limits"))
					{
						ImGui::TextWrapped("Hypothetical worst case before culling. Exceeded limits here do not imply an active fallback or overflow.");
						showLimit("Visibility ID slots", drawSlots, VisibilityMeshletSlotLimit - 1u);
						showLimit("Initial draw slots / view", drawSlots, diagnostics.MaxDrawSlotsPerView);
						showLimit("Visible meshlet slots / view", drawSlots, diagnostics.MaxVisibleSlotsPerView);
						showLimit("Retest work items (main view)", drawSlots, diagnostics.MaxRetestWorkItems);
						showLimit("Initial work items / view", diagnostics.InitialWorkItems, diagnostics.MaxInitialWorkItemsPerView);
						static const char* bucketNames[] = { "Opaque", "Opaque two-sided", "Masked", "Masked two-sided" };
						for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
						{
							showLimit(bucketNames[bucket], diagnostics.BucketDrawSlots[bucket], diagnostics.MaxDrawCount);
						}
						ImGui::TreePop();
					}

					if (ImGui::TreeNode("Worst-case payload without budgets / frame slot"))
					{
						const uint64_t views = diagnostics.ViewCount;
						const uint64_t initialDrawBytes = views * drawSlots * sizeof(IndirectDrawCommand);
						const uint64_t retestDrawBytes = drawSlots * sizeof(IndirectDrawCommand);
						const uint64_t visibleBytes = views * drawSlots * sizeof(VisibleMeshlet);
						const uint64_t initialWorkBytes = views * diagnostics.InitialWorkItems * sizeof(MeshletWorkItem);
						const uint64_t retestWorkBytes = drawSlots * sizeof(MeshletWorkItem);
						const auto showMiB = [](const char* label, uint64_t bytes)
						{
							ImGui::TextWrapped("%s: %.2f MiB", label, double(bytes) / (1024.0 * 1024.0));
						};
						showMiB("Initial draw args", initialDrawBytes);
						showMiB("Retest draw args", retestDrawBytes);
						showMiB("Visible meshlets", visibleBytes);
						showMiB("Initial work items", initialWorkBytes);
						showMiB("Retest work items", retestWorkBytes);
						showMiB("Total", initialDrawBytes + retestDrawBytes + visibleBytes + initialWorkBytes + retestWorkBytes);
						ImGui::TextWrapped("Worst-case payload only; not allocated VRAM. Excludes other buffers and allocation overhead.");
						ImGui::TreePop();
					}
				}
				ImGui::TreePop();
			}

			// Visible instance/triangle counts from SceneVisibility::
			// ReadVisibleCounts (see Render()). Both compaction modes track
			// these the same way. Shown whenever GPU culling has produced a
			// readback, even mid-benchmark.
			if (m_UseGPUCulling && !m_CullStatsCache.empty())
			{
				const uint32_t totalInstances = m_RenderScene ? m_RenderScene->GetInstanceCount() : 0u;
				const uint64_t totalTriangles = m_RenderScene ? m_RenderScene->GetTotalTriangleCount() : 0u;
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
						emittedDraws += m_UseCompactMode && m_UseMeshletDraws && m_MeshletDrawCapacitySupported
							? drawCount : m_CullStatsCache[bucket];
					}
					ImGui::Text("Indirect draw commands (initial pass, estimated): %u", emittedDraws);
					if (m_UseMeshletDraws)
					{
						uint32_t meshletsCulledByFrustum = 0, meshletsCulledByCone = 0, meshletsOccludedByHZB = 0;
						GetMeshletCullStats(meshletsCulledByFrustum, meshletsCulledByCone, meshletsOccludedByHZB);
						ImGui::Text("Frustum-culled meshlets (main view): %u", meshletsCulledByFrustum);
						if (m_UseConeCulling)
						{
							ImGui::Text("Cone-culled meshlets (main view): %u", meshletsCulledByCone);
						}
						ImGui::Text("Initially HZB-occluded meshlets (main view): %u", meshletsOccludedByHZB);
						if (m_UseHZBOcclusion)
						{
							uint32_t initiallyVisibleMeshlets = 0, retestAcceptedMeshlets = 0;
							GetMeshletDrawnByPhaseStats(initiallyVisibleMeshlets, retestAcceptedMeshlets);
							ImGui::Text("Initially visible meshlets (main view): %u", initiallyVisibleMeshlets);
							ImGui::Text("Meshlets accepted after retest (main view): %u", retestAcceptedMeshlets);

							uint32_t instancesDeferredToRetest = 0, instancesDroppedAfterRetest = 0;
							GetInstanceOcclusionRetestStats(instancesDeferredToRetest, instancesDroppedAfterRetest);
							ImGui::Text("Instances deferred to retest by HZB (main view): %u", instancesDeferredToRetest);
							ImGui::Text("Instances dropped after retest (main view): %u", instancesDroppedAfterRetest);
						}
					}
				}
				ImGui::Text("Visible instance triangles (main view): %u / %llu", mainVisibleTriangles, static_cast<unsigned long long>(totalTriangles));
				if (totalTriangles > std::numeric_limits<uint32_t>::max())
				{
					ImGui::TextDisabled("32-bit visible triangle counters may overflow in this scene.");
				}
				for (uint32_t view = 1; view < m_CullStatsViewCount; ++view)
				{
					const uint32_t base = view * RasterBucketCount;
					const uint32_t visible = m_CullStatsCache[base] + m_CullStatsCache[base + 1]
						+ m_CullStatsCache[base + 2] + m_CullStatsCache[base + 3];
					const uint32_t visibleTriangles = m_CullStatsCache[triangleBase + base] + m_CullStatsCache[triangleBase + base + 1]
						+ m_CullStatsCache[triangleBase + base + 2] + m_CullStatsCache[triangleBase + base + 3];
					ImGui::Text("Visible instances (cascade %u): %u / %u", view - 1, visible, totalInstances);
					ImGui::Text("Visible triangles (cascade %u): %u / %llu", view - 1, visibleTriangles, static_cast<unsigned long long>(totalTriangles));
				}
			}

			// Inspect CPU-cached world-space sphere radii for invalid bounds.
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
		if (ui::PropertyGridHeader("Statistics", !embedded))
		{
			ImGui::TextUnformatted("Active renderer: Hybrid");
			ImGui::Text("Mesh instances: %zu",
				m_RenderScene ? m_RenderScene->GetRasterMeshInstances().size() : size_t{ 0 });
			ImGui::Text("Scene triangles: %llu",
				static_cast<unsigned long long>(m_RenderScene ? m_RenderScene->GetTotalTriangleCount() : 0u));
			if (m_RenderScene)
			{
				const GeometryPool::Stats poolStats = m_RenderScene->GetGeometryPool().GetStats();
				ImGui::Text("Geometry pool vertices: %s / %s",
					utils::BytesToString(poolStats.UsedVertexBytes).c_str(),
					utils::BytesToString(poolStats.CapacityVertexBytes).c_str());
				ImGui::Text("Geometry pool indices: %s / %s",
					utils::BytesToString(poolStats.UsedIndexBytes).c_str(),
					utils::BytesToString(poolStats.CapacityIndexBytes).c_str());
				ImGui::Text("Geometry pool cluster metadata (all LODs): %s / %s",
					utils::BytesToString(poolStats.UsedMeshletBytes).c_str(),
					utils::BytesToString(poolStats.CapacityMeshletBytes).c_str());
				ImGui::Text("Geometry pool mesh-shader vertex references: %s / %s",
					utils::BytesToString(poolStats.UsedMeshletVertexReferenceBytes).c_str(),
					utils::BytesToString(poolStats.CapacityMeshletVertexReferenceBytes).c_str());
				ImGui::Text("Geometry pool mesh-shader local triangles: %s / %s",
					utils::BytesToString(poolStats.UsedMeshletLocalTriangleBytes).c_str(),
					utils::BytesToString(poolStats.CapacityMeshletLocalTriangleBytes).c_str());
				ImGui::Text("Geometry pool cluster groups: %s / %s",
					utils::BytesToString(poolStats.UsedClusterGroupBytes).c_str(),
					utils::BytesToString(poolStats.CapacityClusterGroupBytes).c_str());
				ImGui::Text("Geometry pool BVH nodes: %s / %s",
					utils::BytesToString(poolStats.UsedClusterNodeBytes).c_str(),
					utils::BytesToString(poolStats.CapacityClusterNodeBytes).c_str());
				ImGui::Text("Geometry pool hierarchy descriptors: %s / %s",
					utils::BytesToString(poolStats.UsedClusterHierarchyBytes).c_str(),
					utils::BytesToString(poolStats.CapacityClusterHierarchyBytes).c_str());

				if (ImGui::TreeNode("Geometry registration attempts (cumulative)"))
				{
					const AttemptedGeometryTotals& attempted = m_RenderScene->GetAttemptedGeometryTotals();
					ImGui::Text("Attempted vertices: %s (%llu)",
						utils::BytesToString(attempted.VertexCount * GeometryPool::VertexStrideBytes).c_str(),
						static_cast<unsigned long long>(attempted.VertexCount));
					ImGui::Text("Attempted indices: %s (%llu)",
						utils::BytesToString(attempted.IndexCount * sizeof(uint32_t)).c_str(),
						static_cast<unsigned long long>(attempted.IndexCount));
					ImGui::Text("Attempted cluster metadata: %s (%llu clusters, %llu at level zero)",
						utils::BytesToString(attempted.ClusterCount * GeometryPool::MeshletBytesPerElement).c_str(),
						static_cast<unsigned long long>(attempted.ClusterCount),
						static_cast<unsigned long long>(attempted.LevelZeroClusterCount));
					ImGui::Text("Attempted groups: %llu | BVH nodes: %llu | Descriptors: %llu",
						static_cast<unsigned long long>(attempted.ClusterGroupCount),
						static_cast<unsigned long long>(attempted.ClusterNodeCount),
						static_cast<unsigned long long>(attempted.ClusterHierarchyCount));
					ImGui::Text("Attempted meshlet vertex references: %s (%llu)",
						utils::BytesToString(attempted.MeshletVertexReferenceCount * sizeof(uint32_t)).c_str(),
						static_cast<unsigned long long>(attempted.MeshletVertexReferenceCount));
					ImGui::Text("Attempted meshlet local triangles: %s",
						utils::BytesToString(attempted.MeshletLocalTriangleByteCount).c_str());
					ImGui::TreePop();
				}

				const uint32_t failedSourceCount = m_RenderScene->GetFailedMeshSourceRegistrationCount();
				if (failedSourceCount > 0)
				{
					ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
						"Failed mesh source registrations: %u (see log)", failedSourceCount);
				}
			}
			ImGui::Text("Application average %.3f ms/frame (%.1f FPS)",
				1000.0f / ImGui::GetIO().Framerate,
				ImGui::GetIO().Framerate);

			const GPUMemoryStats memoryStats = ResourceAllocator::GetStats();
			const std::string used = utils::BytesToString(memoryStats.Used);
			const std::string free = utils::BytesToString(memoryStats.Free);
			ImGui::Text("Allocator used VRAM: %s", used.c_str());
			ImGui::Text("Allocator free VRAM: %s", free.c_str());
			ui::EndTreeNode();
		}

		if (CommandBuffer* commandBuffer = embedded ? nullptr : Renderer::GetMainCommandBuffer(m_Specification.SwapChainTarget))
		{
			m_RenderGraph.OnImGuiRender(*commandBuffer);
		}

	}

	InstanceCullWorkload HybridDeferredSceneRenderer::GetMainViewCullWorkload() const
	{
		InstanceCullWorkload workload;
		workload.RegisteredInstances = m_RenderScene ? m_RenderScene->GetInstanceCount() : 0u;
		const size_t triangleBase = size_t(m_CullStatsViewCount) * RasterBucketCount;
		if (!m_UseGPUCulling || workload.RegisteredInstances == 0 || m_CullStatsViewCount == 0 ||
			m_CullStatsCache.size() < triangleBase + RasterBucketCount)
		{
			return workload;
		}

		workload.HasReadback = true;
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			workload.VisibleInstances += m_CullStatsCache[bucket];
			workload.VisibleTriangles += m_CullStatsCache[triangleBase + bucket];
		}
		return workload;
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
