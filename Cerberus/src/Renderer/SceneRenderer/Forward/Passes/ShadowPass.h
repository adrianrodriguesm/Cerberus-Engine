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
		// This cascade's own light-space near-to-far extent (world units) --
		// ForwardPBR.glsl's EvaluateShadow divides a fixed world-space bias by
		// this instead of using one normalized-depth bias for every cascade,
		// since each cascade's depth range (and therefore what a fixed
		// normalized bias means in world units) differs a lot by cascade.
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
		// GeometryPool vertex buffer address, for vertex pulling -- see
		// docs/tasks/done/T3-geometry-pool.md.
		uint64_t VertexBufferAddress = 0;
		// GPUInstanceData buffer address, read via Instances[gl_InstanceIndex]
		// -- see docs/tasks/done/T4-instances-indirect.md.
		uint64_t InstanceBufferAddress = 0;
		Handle<GPUBuffer> IndexBuffer;

		bool UseIndirect = false;
		Handle<GPUBuffer> IndirectArgs;
		uint32_t IndirectDrawCount = 0;
		uint64_t IndirectByteOffset = 0;
		uint32_t StreamOffset = 0;

		// T6 GPU-culling Compact mode -- see PreDepthPassParameters' identical
		// fields and GraphicsCommandList::ExecuteDrawIndirectCount.
		bool UseIndirectCount = false;
		Handle<GPUBuffer> IndirectCount;
		uint64_t IndirectCountByteOffset = 0;

		// Cluster-instanced draw (design point C) -- see PreDepthPassParameters'
		// identical fields and GraphicsCommandList::ExecuteClusterDraw.
		bool UseClusterDraw = false;
		Handle<GPUBuffer> ClusterDrawArgs;
		uint64_t ClusterDrawByteOffset = 0;
		uint64_t IndexBufferAddress = 0;
		uint64_t VisibleMeshletBufferAddress = 0;
		uint64_t MeshletRangeBufferAddress = 0;
	};

	// Depth-only pass from one cascade's light-space view, called once per
	// cascade against the same DrawStream PreDepth/Forward use. The cascade's
	// ViewProjection is pushed as a constant rather than read from a uniform
	// buffer: a UBO updated between cascades within one frame would be
	// overwritten by the CPU before the GPU executes each cascade's draws,
	// since all four cascades are recorded (not executed) sequentially.
	void RenderShadowPass(
		GraphicsCommandList& commandList,
		const ShadowPassResources& resources,
		const ShadowPassParameters& parameters,
		const ShadowCascadeData& cascade);
}
