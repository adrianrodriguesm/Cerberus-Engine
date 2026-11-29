#pragma once

#include <filesystem>

namespace cerberus
{
	class SceneRenderer;

	// docs/tasks/T7-meshlets.md Step 0: captures SceneRenderer::GetFinalPassImage()
	// to a PNG on disk, for the Culling Off vs GPU screenshot diff (see
	// tools/screenshot-diff/diff.py). One-shot, blocking GPU readback (see
	// Renderer/RHI/ImageReadback.h) -- never called every frame. Creates
	// path's parent directories if needed.
	//
	// Returns true on success; false (and logs a warning) if the renderer
	// has no final image yet, or that image isn't the plain RGBA8 format
	// GetFinalPassImage() is documented to return.
	bool CaptureFinalImageToPNG(SceneRenderer& sceneRenderer, const std::filesystem::path& path);
}
