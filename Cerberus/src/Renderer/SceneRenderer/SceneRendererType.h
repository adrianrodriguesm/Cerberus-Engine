#pragma once

#include <cstdint>
#include <string_view>

namespace cerberus
{
	enum class SceneRendererType : uint8_t
	{
		Forward = 0,
		PathTracer,
		// GPU-driven renderer; see docs/tasks/T6-hybrid-gpu-instance-culling.md.
		// Forward stays frozen as the CPU-args baseline -- all GPU-driven work
		// (instance culling and onward) goes into Hybrid instead.
		Hybrid
	};

	inline constexpr std::string_view SceneRendererTypeToString(SceneRendererType type)
	{
		switch (type)
		{
		case SceneRendererType::Forward:    return "Forward";
		case SceneRendererType::PathTracer: return "PathTracer";
		case SceneRendererType::Hybrid:     return "Hybrid";
		}

		return "PathTracer";
	}

	inline constexpr SceneRendererType SceneRendererTypeFromString(std::string_view type)
	{
		if (type == "Forward")
		{
			return SceneRendererType::Forward;
		}
		if (type == "Hybrid")
		{
			return SceneRendererType::Hybrid;
		}
		return SceneRendererType::PathTracer;
	}
}
