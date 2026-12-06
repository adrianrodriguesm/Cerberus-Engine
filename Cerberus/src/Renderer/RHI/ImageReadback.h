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

	// Blocking mip-0/layer-0 readback for tooling. The caller supplies the actual Vulkan layout;
	// Image::GetImageLayout() may be stale after graph barriers.
	// Returns native-format tightly packed rows; the caller releases result.Pixels.
	ImageReadbackResult ReadImagePixels(Handle<ImageView> imageViewHandle, VkImageLayout currentLayout);
}
