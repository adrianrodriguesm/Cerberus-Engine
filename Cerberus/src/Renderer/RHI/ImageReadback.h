#pragma once

#include "Core/Buffer.h"
#include "Core/Handle.h"
#include "Renderer/RHI/Image.h" // ImageFormat

namespace cerberus
{
	class ImageView;

	struct ImageReadbackResult
	{
		Buffer Pixels; // caller owns, see ReadImagePixels; empty (Data == nullptr) on failure
		uint32_t Width = 0;
		uint32_t Height = 0;
		ImageFormat Format = ImageFormat::None;
	};

	// One-shot GPU->CPU read of an ImageView's full image (mip 0, layer 0),
	// via Renderer::GetTransientCommandExecutor() -- blocks until the GPU
	// copy completes, so this is for debug/tooling use (first user: the
	// editor's screenshot capture, docs/tasks/T7-meshlets.md Step 0's
	// screenshot-diff tooling), never a per-frame rendering operation.
	//
	// currentLayout must be the image's actual current Vulkan layout. This
	// deliberately does not read/trust Image::GetImageLayout(): that field
	// is only kept in sync by call sites that go through Image::SetLayout
	// (uploads, mip generation, ...), not by RenderGraph's own barrier
	// tracking -- so for a RenderGraph-owned image like
	// SceneRenderer::GetFinalPassImage()'s composite output,
	// GetImageLayout() can be stale. The caller is expected to know the
	// layout from how that image is otherwise used (GetFinalPassImage()'s
	// result is sampled every frame via ui::Image(), so it is
	// VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL by the time a frame has
	// finished submitting).
	//
	// Returns tightly-packed rows, top-to-bottom, in the image's own native
	// format with no conversion (RGBA8 for GetFinalPassImage()'s composite
	// output, the only format this is used with today). Caller owns
	// result.Pixels and must call its Release() when done.
	ImageReadbackResult ReadImagePixels(Handle<ImageView> imageViewHandle, VkImageLayout currentLayout);
}
