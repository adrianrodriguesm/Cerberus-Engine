#pragma once

namespace cerberus
{
	// Engine shader stages; RenderGraph and shader compilation resolve these to Vulkan flags.
	enum class ShaderStage
	{
		Vertex,
		Fragment,
		Compute,
		RayTracing,
		Mesh,
	};
}
