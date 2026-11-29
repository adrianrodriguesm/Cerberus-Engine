#include "pch.h"
#include "ScreenshotCapture.h"

#include "Core/Log.h"
#include "Renderer/RHI/ImageReadback.h"
#include "Renderer/SceneRenderer/SceneRenderer.h"

#include <stb/include/stb_image_write.h>

namespace cerberus
{
	bool CaptureFinalImageToPNG(SceneRenderer& sceneRenderer, const std::filesystem::path& path)
	{
		const Handle<ImageView> finalImage = sceneRenderer.GetFinalPassImage();
		if (!finalImage.IsValid())
		{
			NV_CORE_WARN("[ScreenshotCapture] Renderer has no final image yet, skipping {0}", path.string());
			return false;
		}

		// GetFinalPassImage() is sampled every frame via ui::Image() (the
		// editor viewport), so it is SHADER_READ_ONLY_OPTIMAL by the time a
		// frame has finished submitting -- see ImageReadback.h's comment on
		// why this is passed explicitly instead of trusted from the Image.
		ImageReadbackResult readback = ReadImagePixels(finalImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		if (!readback.Pixels)
		{
			NV_CORE_WARN("[ScreenshotCapture] Failed to read back the final image for {0}", path.string());
			return false;
		}

		if (readback.Format != ImageFormat::RGBA)
		{
			NV_CORE_WARN("[ScreenshotCapture] Final image is not RGBA8 (format {0}), skipping {1}",
				static_cast<int>(readback.Format), path.string());
			readback.Pixels.Release();
			return false;
		}

		std::error_code errorCode;
		std::filesystem::create_directories(path.parent_path(), errorCode);

		const int written = stbi_write_png(path.string().c_str(),
			static_cast<int>(readback.Width), static_cast<int>(readback.Height), 4,
			readback.Pixels.Data, static_cast<int>(readback.Width) * 4);

		readback.Pixels.Release();

		if (written == 0)
		{
			NV_CORE_WARN("[ScreenshotCapture] stbi_write_png failed for {0}", path.string());
			return false;
		}

		return true;
	}
}
