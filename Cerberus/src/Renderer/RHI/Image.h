#pragma once
#include "Core/Base.h"
#include "Core/Buffer.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Core/Handle.h"
#include <optional>
namespace cerberus
{
	class CommandListBase;
	class TransferCommandList;

	enum ImageFlags : uint8_t
	{
		NONE = 0,
		CUBE_COMPATIBLE = BIT(1),
		SAMPLE_COMPATIBLE = BIT(2),
		// Opt in to transfer-source usage for attachment images that require readback.
		TRANSFER_SOURCE_COMPATIBLE = BIT(3),
		// Orthogonal to Usage: lets an Attachment image also be imageStore'd/imageLoad'd from compute.
		STORAGE_COMPATIBLE = BIT(4)
	};
	enum class ImageUsage : uint8_t
	{
		None = 0,
		Sampler,
		Attachment,
		Storage
	};

	enum class ImageFormat : uint8_t
	{
		None = 0,
		RED32F,
		RGB,
		RGBA,
		RGBA16F,
		RGBA32F,
		// Full 16-bit-per-channel precision without the half-float exponent/mantissa
		// tradeoff -- for data textures (heightmaps, displacement, masks) where an
		// 8-bit UNORM source would lose precision but a float encoding isn't needed.
		RGBA16_UNORM,
		RG16F,
		RG32F,
		RG16_SNORM,
		RG8,
		R32_UINT,
		SRGBA,
		BC1_RGBA,
		BC1_SRGBA,
		BC2_RGBA,
		BC2_SRGBA,
		BC3_RGBA,
		BC3_SRGBA,
		BC4_UNORM,
		BC4_SNORM,
		BC5_UNORM,
		BC5_SNORM,
		BC6H_UFLOAT,
		BC6H_SFLOAT,
		BC7_RGBA,
		BC7_SRGBA,

		DEPTH32F,
		DEPTH24STENCIL8,
		// TODO: Fix!
		DEPTH32STENCIL8 = DEPTH24STENCIL8,

		// Defaults
		DEPTH = DEPTH24STENCIL8,
	};

	namespace utils
	{
		// Canonical conversion from ImageFormat to VkFormat.
		VkFormat VulkanImageFormat(ImageFormat format);
		// Queries the selected GPU's actual format properties rather than assuming
		// every format supports blit-based mip generation with linear filtering.
		bool SupportsLinearBlitMipGeneration(ImageFormat format);
	}

	struct ImageSpecification
	{
		ImageFormat Format = ImageFormat::RGBA;
		ImageUsage Usage = ImageUsage::Sampler;

		uint32_t Width = 1;
		uint32_t Height = 1;
		uint32_t Mips = 1;
		uint32_t Layers = 1;
		uint32_t Flags = 0;
		std::string DebugName;
	};

	class Image final
	{
	public:
		Image(const ImageSpecification& specification);
		Image(Image&& other) noexcept;
		Image(const Image&) = delete;
		Image& operator=(const Image&) = delete;
		Image& operator=(Image&&) = delete;
		~Image();

		void Invalidate();
		void Release();

		uint32_t GetWidth() const { return m_Specification.Width; }
		uint32_t GetHeight() const { return m_Specification.Height; }
		float GetAspectRatio() const { return (float)m_Specification.Width / (float)m_Specification.Height; }


		ImageSpecification& GetSpecification() { return m_Specification; }
		const ImageSpecification& GetSpecification() const { return m_Specification; }
		
		const VkImageLayout GetImageLayout() const { return m_CurrentImgLayout; }

		void InsertImageMemoryBarrier(const CommandListBase& commandList,
			VkAccessFlags srcAccessMask,
			VkAccessFlags dstAccessMask,
			VkImageLayout newImageLayout,
			VkPipelineStageFlags srcStageMask,
			VkPipelineStageFlags dstStageMask,
			VkImageSubresourceRange subresourceRange);
		void InsertImageMemoryBarrier(const CommandListBase& commandList,
			VkAccessFlags srcAccessMask,
			VkAccessFlags dstAccessMask,
			VkImageLayout oldImageLayout,
			VkImageLayout newImageLayout,
			VkPipelineStageFlags srcStageMask,
			VkPipelineStageFlags dstStageMask,
			VkImageSubresourceRange subresourceRange);

		void SetLayout(const TransferCommandList& commandList, VkImageLayout newImageLayout, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask);
		void SetLayout(const TransferCommandList& commandList, VkImageLayout newImageLayout, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, VkImageSubresourceRange subresourceRange);
		void SetLayout(VkImageLayout newImageLayout, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask);
		VkImage GetHandle() const { return m_Image; }
		uint64_t GetHash() const { return (uint64_t)(void*)m_Image; }

		static inline uint32_t GetImageFormatBPP(ImageFormat format)
		{
			switch (format)
			{
			case ImageFormat::RED32F:	return 4;
			case ImageFormat::R32_UINT:	return 4;
			case ImageFormat::RGB:		return 3;
			case ImageFormat::RGBA:		return 4;
			case ImageFormat::SRGBA:    return 4;
			case ImageFormat::RGBA16F:	return 2 * 4;
			case ImageFormat::RGBA32F:	return 4 * 4;
			case ImageFormat::RGBA16_UNORM: return 2 * 4;
			case ImageFormat::RG16F:		return 2 * 2;
			case ImageFormat::RG32F:		return 2 * 4;
			case ImageFormat::RG16_SNORM:	return 2 * 2;
			case ImageFormat::RG8:		return 2 * 1;
			case ImageFormat::DEPTH32F:		return 4;
			case ImageFormat::DEPTH24STENCIL8: return 4;
			case ImageFormat::BC1_RGBA:
			case ImageFormat::BC1_SRGBA:
			case ImageFormat::BC4_UNORM:
			case ImageFormat::BC4_SNORM: return 4;
			case ImageFormat::BC2_RGBA:
			case ImageFormat::BC2_SRGBA:
			case ImageFormat::BC3_RGBA:
			case ImageFormat::BC3_SRGBA:
			case ImageFormat::BC5_UNORM:
			case ImageFormat::BC5_SNORM:
			case ImageFormat::BC6H_UFLOAT:
			case ImageFormat::BC6H_SFLOAT:
			case ImageFormat::BC7_RGBA:
			case ImageFormat::BC7_SRGBA: return 8;
			}
			CORE_ASSERT(false, "Image Format does not exits!");
			return 0;
		}

		static inline uint32_t CalculateMipCount(uint32_t width, uint32_t height)
		{
			// Include the base level when counting mips from the largest dimension.
			return (uint32_t)std::floor(std::log2(glm::max(width, height))) + 1;
		}

		static inline uint32_t GetImageMemorySize(ImageFormat format, uint32_t width, uint32_t height)
		{
			if (IsBlockCompressedFormat(format))
			{
				const uint32_t blockBytes =
					(format == ImageFormat::BC1_RGBA || format == ImageFormat::BC1_SRGBA ||
					 format == ImageFormat::BC4_UNORM || format == ImageFormat::BC4_SNORM) ? 8u : 16u;
				return glm::max(1u, (width + 3u) / 4u) * glm::max(1u, (height + 3u) / 4u) * blockBytes;
			}
			return width * height * GetImageFormatBPP(format);
		}

		static inline bool IsBlockCompressedFormat(ImageFormat format)
		{
			return format >= ImageFormat::BC1_RGBA && format <= ImageFormat::BC7_SRGBA;
		}

		static inline bool IsDepthFormat(ImageFormat format)
		{
			if (format == ImageFormat::DEPTH24STENCIL8 || format == ImageFormat::DEPTH32F)
			{
				return true;
			}

			return false;
		}

		// Clearing/attachment paths need to know when a VkClearValue must
		// populate the union's uint32 member instead of float32 (see
		// GraphicsCommandList's BuildColorAttachmentInfo/BeginRendering).
		static inline bool IsUnsignedIntegerFormat(ImageFormat format)
		{
			return format == ImageFormat::R32_UINT;
		}
	private:
		bool HasFlags(ImageFlags flags) const { return (m_Specification.Flags & flags) == flags; }
		bool HasAnyFlags(ImageFlags flags) const { return (m_Specification.Flags & flags) != 0; }
	private:
		ImageSpecification m_Specification;
		VkImage m_Image = VK_NULL_HANDLE;
		VmaAllocation m_MemoryAlloc = nullptr;
		VkImageLayout m_CurrentImgLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	};

	enum class SamplerWrap
	{
		None = 0,
		Clamp,
		Repeat
	};

	enum class SamplerFilter
	{
		None = 0,
		Linear,
		Nearest
	};

	// Requires the samplerFilterMinmax device feature. Only meaningful with
	// SamplerFilter::Linear: replaces the sampler's weighted blend with a
	// min/max of the same texels.
	enum class SamplerReductionMode
	{
		WeightedAverage = 0,
		Min,
		Max
	};

	struct SamplerSpecification
	{
		SamplerWrap SamplerWrap = SamplerWrap::Repeat;
		SamplerFilter SamplerFilter = SamplerFilter::Linear;
		SamplerReductionMode ReductionMode = SamplerReductionMode::WeightedAverage;
		bool Anisotropy = false;
		bool ShaderResource = true;
		// Each LOD represent a mip level
		float MaxLOD /* max mip level */, MinLOD = 0;
	};

	enum class ImageViewType : uint8_t
	{
		Image2D,
		ImageCube
	};

	struct ImageViewProperties
	{
		Handle<Image> Image;
		uint32_t BaseMip, MipCount;
		uint32_t BaseLayer, LayerCount;
		ImageViewType ViewType = ImageViewType::Image2D;
		SamplerSpecification SamplerSpec;
		// Overrides UpdateDescriptor()'s Usage/format-based layout inference. Needed when a view onto a
		// storage-usage image is read in a different layout than the image's other views at the same time
		// (e.g. the HZB full-chain sampled view, read as SHADER_READ_ONLY_OPTIMAL by the RenderGraph while
		// HZBBuilder's own per-mip views keep the image in GENERAL during the build pass).
		std::optional<VkImageLayout> ForcedDescriptorLayout;
	};

	class ImageView final
	{
	public:
		ImageView(const ImageViewProperties& imgViewProp);
		ImageView(ImageView&& other) noexcept;
		ImageView(const ImageView&) = delete;
		ImageView& operator=(const ImageView&) = delete;
		ImageView& operator=(ImageView&&) = delete;
		~ImageView();

		void Release();
		void Invalidate();
		void UpdateDescriptor();

		ImageViewProperties& GetProperties() { return m_Properties; }
		const VkDescriptorImageInfo& GetImageDescriptorInfo() { return m_DescriptorImageInfo; }
		uint64_t GetHash() const { return (uint64_t)m_ImageView; }

		Handle<Image> GetImageHandle() const { return m_Properties.Image; }

		VkImageView GetHandle() const { return m_ImageView; }

	private:
		ImageViewProperties m_Properties;

		VkImageView m_ImageView = VK_NULL_HANDLE;
		VkSampler m_Sampler = VK_NULL_HANDLE;
		VkDescriptorImageInfo m_DescriptorImageInfo = {};
	};

	namespace utils
	{
		inline SamplerWrap SamplerWrapFromString(const std::string& samplerWrap)
		{
			if (samplerWrap == "Clamp")
			{
				return SamplerWrap::Clamp;
			}
			if (samplerWrap == "Repeat")
			{
				return SamplerWrap::Repeat;
			}

			CORE_ASSERT(false, "Unknown Sampler Wrap Type");
			return SamplerWrap::None;
		}

		inline const char* SamplerWrapToString(SamplerWrap samplerWrap)
		{
			switch (samplerWrap)
			{
			case SamplerWrap::Clamp:       return "Clamp";
			case SamplerWrap::Repeat:       return "Repeat";
			}

			CORE_ASSERT(false, "Unknown Sampler Wrap Type");
			return "None";
		}

		inline SamplerFilter SamplerFilterFromString(const std::string& samplerFilter)
		{
			if (samplerFilter == "Linear")
			{
				return SamplerFilter::Linear;
			}
			if (samplerFilter == "Nearest")
			{
				return SamplerFilter::Nearest;
			}

			CORE_ASSERT(false, "Unknown Sampler Filter Type");
			return SamplerFilter::None;
		}

		inline const char* SamplerFilterToString(SamplerFilter samplerFilter)
		{
			switch (samplerFilter)
			{
			case SamplerFilter::Linear:       return "Linear";
			case SamplerFilter::Nearest:      return "Nearest";
			}

			CORE_ASSERT(false, "Unknown Sampler Filter Type");
			return "None";
		}
	}
}
