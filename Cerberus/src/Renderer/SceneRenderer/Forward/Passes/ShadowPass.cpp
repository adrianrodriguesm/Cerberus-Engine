#include "pch.h"
#include "Renderer/SceneRenderer/Forward/Passes/ShadowPass.h"

#include "Renderer/RHI/Command/GraphicsCommandList.h"
#include "Renderer/Core/Renderer.h"
#include "Math/Matrix.h"

#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstring>

namespace cerberus
{
	namespace
	{
		// Offset of Shadow.vert's LightViewProjection push-constant member.
		// ExecuteDrawStream/ExecuteClusterDraw push the shared
		// DrawStreamPushConstants block (48 bytes, see GraphicsCommandList.cpp)
		// at offset 0; that already ends on an 8-byte boundary, so mat4's
		// alignment needs no further gap.
		constexpr uint32_t LightViewProjectionOffset = 48;
	}

	std::array<ShadowCascadeData, ShadowCascadeCount> ComputeShadowCascades(
		float cameraNear,
		float cameraFar,
		const glm::mat4& inverseViewProjection,
		const glm::vec3& lightDirection,
		float cascadeSplitLambda,
		float nearPlaneOffset,
		float farPlaneOffset)
	{
		std::array<ShadowCascadeData, ShadowCascadeCount> cascades{};

		const float rangeZ = cameraFar - cameraNear;
		const float ratio = cameraFar / cameraNear;

		// Practical split scheme: blend logarithmic (good perspective sampling
		// density near the camera) and uniform (good far-plane density) splits.
		// https://developer.nvidia.com/gpugems/GPUGems3/gpugems3_ch10.html
		std::array<float, ShadowCascadeCount> cascadeSplits{};
		for (uint32_t i = 0; i < ShadowCascadeCount; ++i)
		{
			const float portion = (i + 1) / float(ShadowCascadeCount);
			const float logSplit = cameraNear * std::pow(ratio, portion);
			const float uniformSplit = cameraNear + rangeZ * portion;
			const float splitDistance = cascadeSplitLambda * logSplit + (1.0f - cascadeSplitLambda) * uniformSplit;
			cascadeSplits[i] = (splitDistance - cameraNear) / rangeZ;
		}

		glm::vec3 frustumCorners[8] = {
			// GLM_FORCE_DEPTH_ZERO_TO_ONE matches Vulkan's [0, 1] NDC depth.
			// Near (zero Z in clip space)
			glm::vec3(-1.0f,  1.0f,  0.0f), glm::vec3(1.0f,  1.0f,  0.0f),
			glm::vec3(1.0f, -1.0f,  0.0f), glm::vec3(-1.0f, -1.0f,  0.0f),
			// Far (one Z in clip space)
			glm::vec3(-1.0f,  1.0f,  1.0f), glm::vec3(1.0f,  1.0f,  1.0f),
			glm::vec3(1.0f, -1.0f,  1.0f), glm::vec3(-1.0f, -1.0f,  1.0f),
		};
		for (glm::vec3& corner : frustumCorners)
		{
			const glm::vec4 worldCorner = inverseViewProjection * glm::vec4(corner, 1.0f);
			corner = glm::vec3(worldCorner) / worldCorner.w;
		}

		float lastSplitDistance = 0.0f;
		for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
		{
			const float splitDistance = cascadeSplits[cascadeIndex];

			glm::vec3 cascadeCorners[8];
			std::memcpy(cascadeCorners, frustumCorners, sizeof(cascadeCorners));
			for (uint32_t i = 0; i < 4; ++i)
			{
				const glm::vec3 cornerDistance = cascadeCorners[i + 4] - cascadeCorners[i];
				cascadeCorners[i + 4] = cascadeCorners[i] + cornerDistance * splitDistance;
				cascadeCorners[i] = cascadeCorners[i] + cornerDistance * lastSplitDistance;
			}

			glm::vec3 frustumCenter(0.0f);
			for (const glm::vec3& corner : cascadeCorners)
			{
				frustumCenter += corner;
			}
			frustumCenter /= 8.0f;

			float radius = 0.0f;
			for (const glm::vec3& corner : cascadeCorners)
			{
				radius = glm::max(radius, glm::length(corner - frustumCenter));
			}

			// Quantize so tiny frame-to-frame float differences (camera
			// micro-movement, matrix-math noise) don't change the ortho scale.
			// Without this, the world-space size of one shadow-map texel shifts
			// every frame even though the texel-origin snapping below assumes a
			// fixed scale, which is what produces visible shimmering/flicker.
			radius = std::ceil(radius * 16.0f) / 16.0f;

			const glm::vec3 maxExtents(radius);
			const glm::vec3 minExtents = -maxExtents;

			const glm::vec3 eye = frustumCenter + lightDirection * radius;
			const glm::mat4 lightView = glm::lookAt(eye, frustumCenter, glm::vec3(0.0f, 1.0f, 0.0f));
			// nearPlaneOffset/farPlaneOffset alone are a fixed margin in world
			// units; a caster taller than that margin above/below the cascade's
			// own fitted box still gets clipped by this projection's near/far
			// planes during the actual shadow draw -- a separate, real clip
			// distinct from CullView_SkipNearPlane (which only affects the GPU
			// culling test, never this matrix). A margin of just this cascade's
			// own radius (tried first) still clips tall geometry once the light
			// comes in at a grazing angle, where the light-space depth a caster
			// needs grows well past its own world-space height. This is an
			// orthographic projection, so a generous near/far range costs
			// nothing but depth precision (plenty to spare in DEPTH32F) --
			// using the camera's own full view range instead of this one
			// cascade's radius covers any caster relevant to this shadow system
			// at all, regardless of light angle.
			const float nearZ = nearPlaneOffset - rangeZ;
			const float farZ = maxExtents.z - minExtents.z + farPlaneOffset + rangeZ;
			glm::mat4 lightProjection = math::MatFactory::CreateOrthographicProjectionMatrix(
				minExtents.x, maxExtents.x,
				minExtents.y, maxExtents.y,
				nearZ, farZ);

			// Snap the light-space origin to texel-sized increments so the cascade
			// doesn't shimmer as the frustum-fitted bounds move with the camera.
			// https://stackoverflow.com/questions/33499053/cascaded-shadow-map-shimmering
			const float shadowMapResolution = float(Renderer::GetRendererConfig().ShadowMapResolution);
			const glm::mat4 shadowMatrix = lightProjection * lightView;
			glm::vec4 shadowOrigin = shadowMatrix * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f) * shadowMapResolution * 0.5f;
			const glm::vec4 roundedOrigin = glm::round(shadowOrigin);
			glm::vec4 roundOffset = (roundedOrigin - shadowOrigin) * 2.0f / shadowMapResolution;
			roundOffset.z = 0.0f;
			roundOffset.w = 0.0f;
			lightProjection[3] += roundOffset;

			cascades[cascadeIndex].ViewProjection = lightProjection * lightView;
			// Positive distance from the camera, not view-space Z -- see
			// ShadowCascadeData/ShadowData's comments and ForwardPBR.glsl's
			// EvaluateShadow, which compares this directly against
			// length(worldPosition - cameraPosition).
			cascades[cascadeIndex].SplitDepth = cameraNear + splitDistance * rangeZ;
			cascades[cascadeIndex].DepthRange = farZ - nearZ;

			lastSplitDistance = cascadeSplits[cascadeIndex];
		}

		return cascades;
	}

	void RenderShadowPass(
		GraphicsCommandList& commandList,
		const ShadowPassResources& resources,
		const ShadowPassParameters& parameters,
		const ShadowCascadeData& cascade)
	{
		// Bind explicitly (rather than relying on ExecuteDrawStream/
		// ExecuteDrawIndirect/ExecuteClusterDraw's internal bind) so the
		// cascade's light matrix can be pushed once, before the shared
		// VertexBufferAddress/InstanceBufferAddress push each of those does
		// internally.
		commandList.BindGraphicsPipeline(resources.Pipeline);
		commandList.PushConstants(
			VK_SHADER_STAGE_VERTEX_BIT,
			AsBytes(cascade.ViewProjection),
			LightViewProjectionOffset);

		if (parameters.UseClusterDraw)
		{
			DrawArea clusterDrawArea;
			clusterDrawArea.GraphicsPipeline = resources.Pipeline;
			clusterDrawArea.BindGroup0 = resources.BindGroup;
			clusterDrawArea.VertexBufferAddress = parameters.VertexBufferAddress;
			clusterDrawArea.InstanceBufferAddress = parameters.InstanceBufferAddress;
			commandList.ExecuteClusterDraw(clusterDrawArea, parameters.ClusterDrawArgs, parameters.ClusterDrawByteOffset,
				parameters.IndexBufferAddress, parameters.VisibleMeshletBufferAddress, parameters.MeshletRangeBufferAddress);
			return;
		}

		if ((parameters.UseIndirect ? parameters.IndirectDrawCount : parameters.DrawCount) == 0)
		{
			return;
		}

		DrawArea drawArea;
		drawArea.GraphicsPipeline = resources.Pipeline;
		drawArea.BindGroup0 = resources.BindGroup;
		drawArea.DrawCount = parameters.DrawCount;
		drawArea.DrawOffset = parameters.StreamOffset;
		drawArea.VertexBufferAddress = parameters.VertexBufferAddress;
		drawArea.InstanceBufferAddress = parameters.InstanceBufferAddress;
		drawArea.IndexBuffer = parameters.IndexBuffer;

		if (parameters.UseIndirect)
		{
			if (parameters.UseIndirectCount)
			{
				commandList.ExecuteDrawIndirectCount(drawArea, parameters.IndirectArgs, parameters.IndirectByteOffset,
					parameters.IndirectCount, parameters.IndirectCountByteOffset, parameters.IndirectDrawCount);
			}
			else
			{
				commandList.ExecuteDrawIndirect(drawArea, parameters.IndirectArgs, parameters.IndirectDrawCount, parameters.IndirectByteOffset);
			}
		}
		else
		{
			commandList.ExecuteDrawStream(drawArea, parameters.DrawStream);
		}
	}
}
