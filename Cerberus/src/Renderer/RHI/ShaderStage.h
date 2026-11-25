#pragma once

namespace cerberus
{
	// A shader stage, as a Cerberus-level concept rather than a raw Vulkan
	// flag. Two users today:
	//  - RenderGraph.h's RenderGraphBuilder (ReadTexture/ReadWriteStorageImage/
	//    ReadBuffer/WriteBuffer/ReadWriteBuffer): renderer-level pass setup
	//    code declares which stage touches a resource with this instead of a
	//    raw VkPipelineStageFlags -- RenderGraph.cpp is the only place that
	//    resolves it down to the underlying Vulkan pipeline stage, keeping
	//    Vulkan out of call sites above the RHI (CLAUDE.md section 7).
	//  - ShaderCompiler.h's ShaderData::Stage.
	//
	// Named after Vulkan's own stage names (Fragment, not Pixel) to match the
	// rest of Cerberus (VK_SHADER_STAGE_FRAGMENT_BIT, *.frag) rather than
	// introduce a second vocabulary for the same concept.
	enum class ShaderStage
	{
		Vertex,
		Fragment,
		Compute,
		RayTracing,
	};
}
