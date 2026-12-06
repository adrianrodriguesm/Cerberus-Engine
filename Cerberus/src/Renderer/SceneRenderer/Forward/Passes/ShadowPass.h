#pragma once

#include "Core/Handle.h"

#include <array>
#include <cstdint>
#include <glm/glm.hpp>
#include <span>

namespace cerberus
{
	struct GPUBuffer;
	class GraphicsCommandList;
	class GraphicsPipeline;
	class BindGroup;

	constexpr uint32_t ShadowCascadeCount = 4;

	struct ShadowCascadeData
	{
		glm::mat4 ViewProjection = glm::mat4(1.0f);
		float SplitDepth = 0.0f;
		// Light-space depth extent in world units; normalizes shadow bias per cascade.
		float DepthRange = 0.0f;
	};

	// Fits ShadowCascadeCount light-space orthographic frustums to slices of the
	// camera frustum (practical split scheme, GPU Gems 3 ch.10), with texel
	// snapping so cascade bounds don't shimmer as the camera moves.
	std::array<ShadowCascadeData, ShadowCascadeCount> ComputeShadowCascades(
		float cameraNear,
		float cameraFar,
		const glm::mat4& inverseViewProjection,
		const glm::vec3& lightDirection,
		float cascadeSplitLambda = 0.93f,
		float nearPlaneOffset = -15.0f,
		float farPlaneOffset = 0.0f);

	struct ShadowPassResources
	{
		Handle<GraphicsPipeline> Pipeline;
		Handle<BindGroup> BindGroup;
	};

	struct ShadowPassParameters
	{
		std::span<const uint32_t> DrawStream;
		uint32_t DrawCount = 0;
		// Vertex pulling uses the shared geometry buffer.
		uint64_t VertexBufferAddress = 0;
		// Instance data addressed by the vertex shader.
		uint64_t InstanceBufferAddress = 0;
		// Zero for whole-instance draws.
		uint64_t VisibleMeshletBufferAddress = 0;
		Handle<GPUBuffer> IndexBuffer;

		bool UseIndirect = false;
		Handle<GPUBuffer> IndirectArgs;
		uint32_t IndirectDrawCount = 0;
		uint64_t IndirectByteOffset = 0;
		uint32_t StreamOffset = 0;

		// IndirectDrawCount is the maximum; the actual count is read from the GPU buffer.
		bool UseIndirectCount = false;
		Handle<GPUBuffer> IndirectCount;
		uint64_t IndirectCountByteOffset = 0;
	};

	// Record each cascade with its own light-space matrix in push constants.
	// A shared CPU-updated UBO would overwrite earlier recorded cascade draws.
	void RenderShadowPass(
		GraphicsCommandList& commandList,
		const ShadowPassResources& resources,
		const ShadowPassParameters& parameters,
		const ShadowCascadeData& cascade);
}
