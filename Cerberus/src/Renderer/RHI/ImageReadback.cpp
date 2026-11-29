#include "pch.h"
#include "ImageReadback.h"

#include "Renderer/Core/Renderer.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/RHI/Command/TransferCommandList.h"
#include "Renderer/RHI/Command/TransientCommandExecutor.h"
#include "Renderer/RHI/Image.h"
#include "Renderer/RHI/ResourceManager.h"

namespace cerberus
{
	ImageReadbackResult ReadImagePixels(Handle<ImageView> imageViewHandle, VkImageLayout currentLayout)
	{
		ImageView* imageView = ResourceManager::GetImageView(imageViewHandle);
		CORE_ASSERT(imageView, "ReadImagePixels requires a valid ImageView");
		if (!imageView)
		{
			return {};
		}

		Image* image = ResourceManager::GetImage(imageView->GetImageHandle());
		CORE_ASSERT(image, "ReadImagePixels requires a valid Image");
		if (!image)
		{
			return {};
		}

		const ImageSpecification& spec = image->GetSpecification();
		const uint32_t byteSize = Image::GetImageMemorySize(spec.Format, spec.Width, spec.Height);

		ResourceAllocator allocator("ImageReadback");
		VkBuffer readbackBuffer = VK_NULL_HANDLE;
		VkBufferCreateInfo bufferCreateInfo{};
		bufferCreateInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bufferCreateInfo.size = byteSize;
		bufferCreateInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bufferCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocation readbackAllocation = allocator.AllocateBuffer(bufferCreateInfo, VMA_MEMORY_USAGE_GPU_TO_CPU, readbackBuffer);

		VkImageSubresourceRange range{};
		range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		range.baseMipLevel = 0;
		range.levelCount = 1;
		range.baseArrayLayer = 0;
		range.layerCount = 1;

		TransientCommandBuffer commandBuffer = Renderer::GetTransientCommandExecutor().BeginGraphics();
		TransferCommandList transfer(commandBuffer.GetRecordingView());

		// Explicit ImageBarrier calls (not Image::SetLayout) -- see this
		// function's header comment on why Image::GetImageLayout() can't be
		// trusted for a RenderGraph-owned image, and why currentLayout is an
		// explicit parameter instead.
		transfer.ImageBarrier(image->GetHandle(),
			VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
			currentLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			range);

		VkBufferImageCopy region{};
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.layerCount = 1;
		region.imageExtent = { spec.Width, spec.Height, 1 };
		transfer.CopyImageToBuffer(image->GetHandle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer,
			std::span<const VkBufferImageCopy>(&region, 1));

		transfer.ImageBarrier(image->GetHandle(),
			VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, currentLayout,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			range);

		commandBuffer.SubmitAndWait();

		Buffer pixels;
		pixels.Allocate(byteSize);
		uint8_t* source = allocator.MapMemory<uint8_t>(readbackAllocation);
		allocator.InvalidateMemory(readbackAllocation, 0, byteSize);
		std::memcpy(pixels.Data, source, byteSize);
		allocator.UnmapMemory(readbackAllocation);

		allocator.DestroyBuffer(readbackBuffer, readbackAllocation);

		ImageReadbackResult result;
		result.Pixels = pixels;
		result.Width = spec.Width;
		result.Height = spec.Height;
		result.Format = spec.Format;
		return result;
	}
}
