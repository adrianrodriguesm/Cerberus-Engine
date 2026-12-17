#include "pch.h"
#include "TextureAsset.h"
#include "stb_image.h"
#include <dds_image/include/dds.hpp>
#include <limits>
#include <optional>
#include <vector>
#include <tiffio.h>
#include <OpenEXR/ImfInputFile.h>
#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfFrameBuffer.h>
#include <Imath/half.h>
namespace cerberus
{
	namespace
	{
		// Inspect top-level BC alpha selectors, rather than treating every RGBA
		// container as masked (many ordinary albedos contain only alpha=255).
		template<typename Pixels>
		bool HasBCAlpha(const Pixels& pixels, ImageFormat format)
		{
			const bool bc1 = format == ImageFormat::BC1_RGBA || format == ImageFormat::BC1_SRGBA;
			const bool bc2 = format == ImageFormat::BC2_RGBA || format == ImageFormat::BC2_SRGBA;
			const bool bc3 = format == ImageFormat::BC3_RGBA || format == ImageFormat::BC3_SRGBA;
			if (!bc1 && !bc2 && !bc3)
			{
				return false;
			}
			const size_t stride = bc1 ? 8 : 16;
			for (size_t offset = 0; offset + stride <= pixels.size(); offset += stride)
			{
				const auto* block = pixels.data() + offset;
				if (bc1)
				{
					const uint16_t c0 = uint16_t(block[0]) | (uint16_t(block[1]) << 8);
					const uint16_t c1 = uint16_t(block[2]) | (uint16_t(block[3]) << 8);
					if (c0 <= c1)
					{
						for (uint32_t i = 0; i < 16; ++i)
						{
							if (((block[4 + i / 4] >> (2 * (i % 4))) & 3) == 3)
							{
								return true;
							}
						}
					}
				}
				else if (bc2)
				{
					for (uint32_t i = 0; i < 8; ++i)
					{
						if (block[i] != 255)
						{
							return true;
						}
					}
				}
				else
				{
					uint64_t selectors = 0;
					for (uint32_t i = 0; i < 6; ++i)
					{
						selectors |= uint64_t(block[2 + i]) << (8 * i);
					}
					for (uint32_t i = 0; i < 16; ++i)
					{
						const uint32_t selector = (selectors >> (3 * i)) & 7;
						const bool opaque = selector == 0 ? block[0] == 255
							: selector == 1 ? block[1] == 255
							: (block[0] <= block[1] && selector == 7)
								|| (block[0] == 255 && block[1] == 255 && selector <= 5);
						if (!opaque)
						{
							return true;
						}
					}
				}
			}
			return false;
		}

		ImageFormat ImageFormatFromDDS(const dds::Image& image)
		{
			switch (dds::getVulkanFormat(image.format, image.supportsAlpha))
			{
			case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
			case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return ImageFormat::BC1_RGBA;
			case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
			case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:  return ImageFormat::BC1_SRGBA;
			case VK_FORMAT_BC2_UNORM_BLOCK:      return ImageFormat::BC2_RGBA;
			case VK_FORMAT_BC2_SRGB_BLOCK:       return ImageFormat::BC2_SRGBA;
			case VK_FORMAT_BC3_UNORM_BLOCK:      return ImageFormat::BC3_RGBA;
			case VK_FORMAT_BC3_SRGB_BLOCK:       return ImageFormat::BC3_SRGBA;
			case VK_FORMAT_BC4_UNORM_BLOCK:      return ImageFormat::BC4_UNORM;
			case VK_FORMAT_BC4_SNORM_BLOCK:      return ImageFormat::BC4_SNORM;
			case VK_FORMAT_BC5_UNORM_BLOCK:      return ImageFormat::BC5_UNORM;
			case VK_FORMAT_BC5_SNORM_BLOCK:      return ImageFormat::BC5_SNORM;
			case VK_FORMAT_BC6H_UFLOAT_BLOCK:    return ImageFormat::BC6H_UFLOAT;
			case VK_FORMAT_BC6H_SFLOAT_BLOCK:    return ImageFormat::BC6H_SFLOAT;
			case VK_FORMAT_BC7_UNORM_BLOCK:      return ImageFormat::BC7_RGBA;
			case VK_FORMAT_BC7_SRGB_BLOCK:       return ImageFormat::BC7_SRGBA;
			default:                              return ImageFormat::None;
			}
		}

		enum class TiffExtraSample { None, StraightAlpha, PremultipliedAlpha, Unspecified, Unsupported };

		// Reads EXTRASAMPLES literally; a missing tag keeps the legacy straight-alpha convention.
		TiffExtraSample ClassifyTiffExtraSample(TIFF* tif, bool hasExtraSample, uint16_t& outCount, uint16_t& outType)
		{
			outCount = 0;
			outType = 0;
			if (!hasExtraSample)
			{
				return TiffExtraSample::None;
			}
			const uint16_t* types = nullptr;
			if (!TIFFGetField(tif, TIFFTAG_EXTRASAMPLES, &outCount, &types))
			{
				return TiffExtraSample::StraightAlpha;
			}
			if (outCount != 1 || types == nullptr)
			{
				return TiffExtraSample::Unsupported;
			}
			outType = types[0];
			switch (outType)
			{
			case EXTRASAMPLE_UNASSALPHA:  return TiffExtraSample::StraightAlpha;
			case EXTRASAMPLE_ASSOCALPHA:  return TiffExtraSample::PremultipliedAlpha;
			case EXTRASAMPLE_UNSPECIFIED: return TiffExtraSample::Unspecified;
			default:                      return TiffExtraSample::Unsupported;
			}
		}

		// Supported TIFF variant list: 8- or 16-bit unsigned integer samples, a single
		// image plane (no PLANARCONFIG_SEPARATE), grayscale (MINISBLACK) or RGB
		// photometric with at most one extra sample (straight alpha or unspecified), and an orientation
		// that is a plain flip (no 90/270 transpose). Anything else is refused with a
		// clear log naming the actual tag values, not guessed at or silently coerced.
		bool DecodeTiff(const std::filesystem::path& path, bool srgb,
			Buffer& outData, uint32_t& outWidth, uint32_t& outHeight,
			ImageFormat& outFormat, bool& outHasAlpha)
		{
			TIFF* tif = TIFFOpenW(path.wstring().c_str(), "r");
			if (!tif)
			{
				NV_CORE_ERROR("Failed to open TIFF texture: {0}", path.string());
				return false;
			}

			uint32_t width = 0, height = 0;
			uint16_t bitsPerSample = 0, samplesPerPixel = 0, photometric = 0, planarConfig = 0;
			uint16_t sampleFormat = SAMPLEFORMAT_UINT, orientation = ORIENTATION_TOPLEFT;
			TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &width);
			TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &height);
			TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bitsPerSample);
			TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &samplesPerPixel);
			TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLEFORMAT, &sampleFormat);
			TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planarConfig);
			TIFFGetFieldDefaulted(tif, TIFFTAG_ORIENTATION, &orientation);
			const bool hasPhotometric = TIFFGetField(tif, TIFFTAG_PHOTOMETRIC, &photometric) != 0;

			const uint16_t baseChannels = (hasPhotometric && photometric == PHOTOMETRIC_RGB) ? 3 : 1;
			const bool supported = width > 0 && height > 0 && !TIFFIsTiled(tif) &&
				(bitsPerSample == 8 || bitsPerSample == 16) &&
				sampleFormat == SAMPLEFORMAT_UINT &&
				planarConfig == PLANARCONFIG_CONTIG &&
				hasPhotometric && (photometric == PHOTOMETRIC_MINISBLACK || photometric == PHOTOMETRIC_RGB) &&
				(samplesPerPixel == baseChannels || samplesPerPixel == baseChannels + 1) &&
				orientation >= ORIENTATION_TOPLEFT && orientation <= ORIENTATION_BOTLEFT;

			if (!supported)
			{
				NV_CORE_ERROR("Unsupported TIFF layout in {0}: {1}x{2}, tiled {3}, {4} bits/sample, "
					"{5} samples/pixel, sampleFormat {6}, photometric {7}, planarConfig {8}, orientation {9}",
					path.string(), width, height, TIFFIsTiled(tif) != 0, bitsPerSample, samplesPerPixel,
					sampleFormat, photometric, planarConfig, orientation);
				TIFFClose(tif);
				return false;
			}

			const bool hasExtraSample = samplesPerPixel == baseChannels + 1;
			uint16_t extraCount = 0;
			uint16_t extraType = 0;
			const TiffExtraSample extraKind = ClassifyTiffExtraSample(tif, hasExtraSample, extraCount, extraType);
			if (extraKind == TiffExtraSample::PremultipliedAlpha)
			{
				NV_CORE_ERROR("TIFF {0}: EXTRASAMPLES = {1} (associated/premultiplied alpha); "
					"un-premultiplying on import is not supported", path.string(), extraType);
				TIFFClose(tif);
				return false;
			}
			if (extraKind == TiffExtraSample::Unsupported)
			{
				NV_CORE_ERROR("TIFF {0}: EXTRASAMPLES count {1}, first value {2}; "
					"expected exactly one sample of type 0, 1 or 2", path.string(), extraCount, extraType);
				TIFFClose(tif);
				return false;
			}
			if (extraKind == TiffExtraSample::Unspecified)
			{
				NV_CORE_INFO("TIFF {0}: EXTRASAMPLES = 0 (unspecified); fourth channel stored verbatim, "
					"its meaning comes from the material binding", path.string());
			}

			const bool is16Bit = bitsPerSample == 16;
			const size_t sampleBytes = is16Bit ? 2 : 1;
			const uint64_t scanlineBytes = TIFFScanlineSize64(tif);
			if (scanlineBytes < uint64_t(width) * samplesPerPixel * sampleBytes)
			{
				NV_CORE_ERROR("Unexpected TIFF scanline size in {0}", path.string());
				TIFFClose(tif);
				return false;
			}

			const uint64_t decodedSize = uint64_t(width) * height * 4 * sampleBytes;
			if (decodedSize > std::numeric_limits<uint32_t>::max())
			{
				NV_CORE_ERROR("TIFF texture exceeds Buffer size capacity: {0}", path.string());
				TIFFClose(tif);
				return false;
			}

			outData.Allocate(static_cast<uint32_t>(decodedSize));
			std::vector<uint8_t> scanline(scanlineBytes);

			const bool flipVertical = orientation == ORIENTATION_BOTRIGHT || orientation == ORIENTATION_BOTLEFT;
			const bool flipHorizontal = orientation == ORIENTATION_TOPRIGHT || orientation == ORIENTATION_BOTRIGHT;
			const uint16_t maxOpaque = is16Bit ? 0xFFFFu : 0xFFu;
			bool hasAlpha = false;

			for (uint32_t row = 0; row < height; ++row)
			{
				if (TIFFReadScanline(tif, scanline.data(), row, 0) < 0)
				{
					NV_CORE_ERROR("Failed to read TIFF scanline {0} in {1}", row, path.string());
					TIFFClose(tif);
					outData.Release();
					return false;
				}

				const uint32_t outRow = flipVertical ? (height - 1 - row) : row;
				for (uint32_t col = 0; col < width; ++col)
				{
					const uint32_t srcCol = flipHorizontal ? (width - 1 - col) : col;
					const size_t srcOffset = size_t(srcCol) * samplesPerPixel * sampleBytes;
					const size_t dstOffset = (size_t(outRow) * width + col) * 4 * sampleBytes;

					uint16_t r, g, b, a = maxOpaque;
					if (is16Bit)
					{
						const uint16_t* src = reinterpret_cast<const uint16_t*>(scanline.data() + srcOffset);
						if (baseChannels == 3) { r = src[0]; g = src[1]; b = src[2]; }
						else { r = g = b = src[0]; }
						if (hasExtraSample) { a = src[baseChannels]; }
					}
					else
					{
						const uint8_t* src = scanline.data() + srcOffset;
						if (baseChannels == 3) { r = src[0]; g = src[1]; b = src[2]; }
						else { r = g = b = src[0]; }
						if (hasExtraSample) { a = src[baseChannels]; }
					}
					hasAlpha |= a != maxOpaque;

					if (is16Bit)
					{
						uint16_t* dst = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(outData.Data) + dstOffset);
						dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = a;
					}
					else
					{
						uint8_t* dst = static_cast<uint8_t*>(outData.Data) + dstOffset;
						dst[0] = uint8_t(r); dst[1] = uint8_t(g); dst[2] = uint8_t(b); dst[3] = uint8_t(a);
					}
				}
			}

			TIFFClose(tif);
			outWidth = width;
			outHeight = height;
			outFormat = is16Bit ? ImageFormat::RGBA16_UNORM : (srgb ? ImageFormat::SRGBA : ImageFormat::RGBA);
			outHasAlpha = hasAlpha;
			return true;
		}

		// An EXR channel layout this importer supports: named R/G/B(/A), or exactly one
		// channel (a data texture -- mask, roughness, etc. -- broadcast to RGB with
		// opaque alpha). Any other channel set, chroma-subsampled channels, or integer
		// (UINT) channel data is refused by the caller, not guessed at.
		struct ExrChannelLayout
		{
			bool IsGrayscale = false;
			std::string SoleChannelName;
			bool HasAlpha = false;
			// false = HALF, true = FLOAT -- the highest precision actually required
			// across the channels in use, per the approved Stage 1 precision rule.
			bool UseFloat = false;
		};

		std::optional<ExrChannelLayout> ResolveExrChannelLayout(const Imf::ChannelList& channels, const std::filesystem::path& path)
		{
			auto subsampled = [](const Imf::Channel* c) { return c && (c->xSampling != 1 || c->ySampling != 1); };

			const Imf::Channel* r = channels.findChannel("R");
			const Imf::Channel* g = channels.findChannel("G");
			const Imf::Channel* b = channels.findChannel("B");
			const Imf::Channel* a = channels.findChannel("A");

			if (r && g && b)
			{
				if (subsampled(r) || subsampled(g) || subsampled(b) || subsampled(a))
				{
					NV_CORE_ERROR("EXR texture uses chroma-subsampled channels, not supported: {0}", path.string());
					return std::nullopt;
				}
				if (r->type == Imf::UINT || g->type == Imf::UINT || b->type == Imf::UINT || (a && a->type == Imf::UINT))
				{
					NV_CORE_ERROR("EXR texture uses unsupported integer channel data: {0}", path.string());
					return std::nullopt;
				}
				ExrChannelLayout layout;
				layout.HasAlpha = a != nullptr;
				layout.UseFloat = r->type == Imf::FLOAT || g->type == Imf::FLOAT || b->type == Imf::FLOAT ||
					(a && a->type == Imf::FLOAT);
				return layout;
			}

			auto it = channels.begin();
			if (it != channels.end())
			{
				const std::string name = it.name();
				const Imf::Channel* sole = &it.channel();
				++it;
				if (it == channels.end() && !subsampled(sole) && sole->type != Imf::UINT)
				{
					ExrChannelLayout layout;
					layout.IsGrayscale = true;
					layout.SoleChannelName = name;
					layout.UseFloat = sole->type == Imf::FLOAT;
					return layout;
				}
			}

			NV_CORE_ERROR("Unsupported EXR channel layout (expected R/G/B[/A] or a single channel): {0}", path.string());
			return std::nullopt;
		}

		// Imf::Slice::Make(type, ptr, dataWindow, ...) takes `ptr` as the address of the
		// pixel at dataWindow.min (i.e. our tightly-packed output buffer's first pixel,
		// not an offset into a canvas sized for the full display window) and internally
		// computes the slice's real base as `ptr - origin.x*xStride - origin.y*yStride`
		// using int64_t/intptr_t arithmetic throughout (verified against the real
		// OpenEXR 3.4.4 source, ImfFrameBuffer.cpp) -- so a non-zero or large dataWindow
		// origin cannot overflow or address outside our buffer. Every `ptr` we pass below
		// is `basePtr + k*componentSize` for k in [0,3], always within the buffer we just
		// allocated; only the library's own verified-safe arithmetic depends on the origin.
		bool DecodeExr(const std::filesystem::path& path,
			Buffer& outData, uint32_t& outWidth, uint32_t& outHeight,
			ImageFormat& outFormat, bool& outHasAlpha)
		{
			Buffer grayBuffer;
			try
			{
				Imf::InputFile file(path.string().c_str());
				const Imf::Header& header = file.header();
				const Imath::Box2i& dataWindow = header.dataWindow();
				const int64_t width = int64_t(dataWindow.max.x) - dataWindow.min.x + 1;
				const int64_t height = int64_t(dataWindow.max.y) - dataWindow.min.y + 1;
				if (width <= 0 || height <= 0)
				{
					NV_CORE_ERROR("Invalid EXR data window in {0}", path.string());
					return false;
				}

				std::optional<ExrChannelLayout> layout = ResolveExrChannelLayout(header.channels(), path);
				if (!layout)
				{
					return false; // already logged
				}

				const Imf::PixelType type = layout->UseFloat ? Imf::FLOAT : Imf::HALF;
				const size_t componentSize = layout->UseFloat ? sizeof(float) : sizeof(half);
				const uint64_t pixelCount = uint64_t(width) * uint64_t(height);
				const uint64_t decodedSize = pixelCount * 4 * componentSize;
				if (decodedSize > std::numeric_limits<uint32_t>::max())
				{
					NV_CORE_ERROR("EXR texture exceeds Buffer size capacity: {0}", path.string());
					return false;
				}

				outData.Allocate(static_cast<uint32_t>(decodedSize));
				char* basePtr = static_cast<char*>(outData.Data);
				const size_t pixelStride = 4 * componentSize;
				const size_t rowStride = pixelStride * size_t(width);
				bool hasAlpha = false;

				if (layout->IsGrayscale)
				{
					grayBuffer.Allocate(static_cast<uint32_t>(pixelCount * componentSize));

					Imf::FrameBuffer frameBuffer;
					frameBuffer.insert(layout->SoleChannelName.c_str(),
						Imf::Slice::Make(type, grayBuffer.Data, dataWindow, componentSize, size_t(width) * componentSize));
					file.setFrameBuffer(frameBuffer);
					file.readPixels(dataWindow.min.y, dataWindow.max.y);

					if (layout->UseFloat)
					{
						const float* src = static_cast<const float*>(grayBuffer.Data);
						float* dst = reinterpret_cast<float*>(basePtr);
						for (uint64_t i = 0; i < pixelCount; ++i)
						{
							dst[i * 4 + 0] = dst[i * 4 + 1] = dst[i * 4 + 2] = src[i];
							dst[i * 4 + 3] = 1.0f;
						}
					}
					else
					{
						const half* src = static_cast<const half*>(grayBuffer.Data);
						half* dst = reinterpret_cast<half*>(basePtr);
						for (uint64_t i = 0; i < pixelCount; ++i)
						{
							dst[i * 4 + 0] = dst[i * 4 + 1] = dst[i * 4 + 2] = src[i];
							dst[i * 4 + 3] = half(1.0f);
						}
					}
					grayBuffer.Release();
					// A single-channel data texture (mask/roughness/etc.) has no alpha of its own.
				}
				else
				{
					Imf::FrameBuffer frameBuffer;
					frameBuffer.insert("R", Imf::Slice::Make(type, basePtr + 0 * componentSize, dataWindow, pixelStride, rowStride));
					frameBuffer.insert("G", Imf::Slice::Make(type, basePtr + 1 * componentSize, dataWindow, pixelStride, rowStride));
					frameBuffer.insert("B", Imf::Slice::Make(type, basePtr + 2 * componentSize, dataWindow, pixelStride, rowStride));
					Imf::Slice alphaSlice = Imf::Slice::Make(type, basePtr + 3 * componentSize, dataWindow, pixelStride, rowStride);
					alphaSlice.fillValue = 1.0; // only takes effect if the file truly has no A channel
					frameBuffer.insert("A", alphaSlice);

					file.setFrameBuffer(frameBuffer);
					file.readPixels(dataWindow.min.y, dataWindow.max.y);

					if (layout->HasAlpha)
					{
						if (layout->UseFloat)
						{
							const float* pixels = reinterpret_cast<const float*>(basePtr);
							for (uint64_t i = 0; i < pixelCount && !hasAlpha; ++i)
							{
								hasAlpha = pixels[i * 4 + 3] != 1.0f;
							}
						}
						else
						{
							const half* pixels = reinterpret_cast<const half*>(basePtr);
							for (uint64_t i = 0; i < pixelCount && !hasAlpha; ++i)
							{
								hasAlpha = pixels[i * 4 + 3] != half(1.0f);
							}
						}
					}
				}

				outWidth = static_cast<uint32_t>(width);
				outHeight = static_cast<uint32_t>(height);
				outFormat = layout->UseFloat ? ImageFormat::RGBA32F : ImageFormat::RGBA16F;
				outHasAlpha = hasAlpha;
				return true;
			}
			catch (const std::exception& exception)
			{
				NV_CORE_ERROR("Failed to load EXR texture {0}: {1}", path.string(), exception.what());
				outData.Release();
				grayBuffer.Release();
				return false;
			}
		}
	}

	bool TextureAsset::DecodeFile()
	{
		if (m_Metadata.FilePath.extension() == ".dds" || m_Metadata.FilePath.extension() == ".DDS")
		{
			dds::Image ddsImage;
			const dds::ReadResult result = dds::readFile(m_Metadata.FilePath.string(), &ddsImage);
			if (result != dds::ReadResult::Success)
			{
				NV_CORE_ERROR("Failed to load DDS texture {0} (result {1})", m_Metadata.FilePath.string(), static_cast<int>(result));
				return false;
			}
			if (ddsImage.dimension != dds::Texture2D || ddsImage.arraySize != 1 || ddsImage.depth != 1)
			{
				NV_CORE_ERROR("Only 2D, single-layer DDS material textures are supported: {0}", m_Metadata.FilePath.string());
				return false;
			}
			m_Format = ImageFormatFromDDS(ddsImage);
			if (m_Format == ImageFormat::None || ddsImage.mipmaps.empty())
			{
				NV_CORE_ERROR("Unsupported DDS texture format: {0}", m_Metadata.FilePath.string());
				return false;
			}

			uint64_t totalSize = 0;
			for (const auto& mip : ddsImage.mipmaps)
			{
				totalSize += mip.size();
			}
			if (totalSize > std::numeric_limits<uint32_t>::max())
			{
				NV_CORE_ERROR("DDS texture exceeds Buffer capacity: {0}", m_Metadata.FilePath.string());
				return false;
			}

			m_ImageData.Allocate(static_cast<uint32_t>(totalSize));
			uint32_t offset = 0;
			uint32_t mipWidth = ddsImage.width;
			uint32_t mipHeight = ddsImage.height;
			for (const auto& mip : ddsImage.mipmaps)
			{
				const uint32_t mipSize = static_cast<uint32_t>(mip.size());
				m_ImageData.Write(mip.data(), mipSize, offset);
				m_MipData.push_back({ offset, mipSize, mipWidth, mipHeight });
				offset += mipSize;
				mipWidth = glm::max(1u, mipWidth / 2u);
				mipHeight = glm::max(1u, mipHeight / 2u);
			}

			m_Width = ddsImage.width;
			m_Height = ddsImage.height;
			m_HasAlphaContent = HasBCAlpha(ddsImage.mipmaps.front(), m_Format);
			// BC1 RGB uses selector 3 as black, while BC1 RGBA uses it as
			// transparent. The DDS alpha flag distinguishes authoring intent.
			if ((m_Format == ImageFormat::BC1_RGBA || m_Format == ImageFormat::BC1_SRGBA) && !ddsImage.supportsAlpha)
			{
				m_HasAlphaContent = false;
			}
			// BC7 alpha intent is supplied by the DDS header; no BC7 CPU decoder.
			if (m_Format == ImageFormat::BC7_RGBA || m_Format == ImageFormat::BC7_SRGBA)
			{
				m_HasAlphaContent = ddsImage.supportsAlpha;
			}
			NV_CORE_INFO("Loaded DDS {0}: {1}x{2}, {3} mips, VkFormat {4}",
				m_Metadata.FilePath.string(), m_Width, m_Height, m_MipData.size(),
				static_cast<int>(utils::VulkanImageFormat(m_Format)));
			return true;
		}

		const std::filesystem::path extension = m_Metadata.FilePath.extension();
		if (extension == ".tif" || extension == ".TIF" || extension == ".tiff" || extension == ".TIFF")
		{
			if (!DecodeTiff(m_Metadata.FilePath, m_Metadata.SRGB, m_ImageData, m_Width, m_Height, m_Format, m_HasAlphaContent))
			{
				return false;
			}
			NV_CORE_INFO("Loaded TIFF {0}: {1}x{2}, VkFormat {3}",
				m_Metadata.FilePath.string(), m_Width, m_Height,
				static_cast<int>(utils::VulkanImageFormat(m_Format)));
			return true;
		}
		if (extension == ".exr" || extension == ".EXR")
		{
			if (!DecodeExr(m_Metadata.FilePath, m_ImageData, m_Width, m_Height, m_Format, m_HasAlphaContent))
			{
				return false;
			}
			NV_CORE_INFO("Loaded EXR {0}: {1}x{2}, VkFormat {3}",
				m_Metadata.FilePath.string(), m_Width, m_Height,
				static_cast<int>(utils::VulkanImageFormat(m_Format)));
			return true;
		}

		int width = 0;
		int height = 0;
		int channels = 0;
		std::string strFilePath = m_Metadata.FilePath.string();
		const auto& filePath = strFilePath.c_str();
		void* decodedPixels = nullptr;
		uint32_t bytesPerPixel = 0;

		const bool isHDR = stbi_is_hdr(filePath) != 0;
		if (isHDR)
		{
			decodedPixels = stbi_loadf(filePath, &width, &height, &channels, 4);
			bytesPerPixel = 4 * sizeof(float);
			m_Format = ImageFormat::RGBA32F;
		}
		else
		{
			decodedPixels = stbi_load(filePath, &width, &height, &channels, 4);
			bytesPerPixel = 4;
			m_Format = m_Metadata.SRGB ? ImageFormat::SRGBA : ImageFormat::RGBA;
		}

		if (!decodedPixels)
		{
			NV_CORE_ERROR("Failed to load texture image: {0}", m_Metadata.FilePath.string());
			return false;
		}

		const uint64_t decodedSize = static_cast<uint64_t>(width) * height * bytesPerPixel;
		if (decodedSize > std::numeric_limits<uint32_t>::max())
		{
			stbi_image_free(decodedPixels);
			NV_CORE_ERROR("Texture exceeds Buffer size capacity: {0}", m_Metadata.FilePath.string());
			return false;
		}

		if (isHDR)
		{
			const auto* pixels = static_cast<const float*>(decodedPixels);
			for (uint64_t i = 3; i < static_cast<uint64_t>(width) * height * 4; i += 4)
			{
				if (pixels[i] != 1.0f)
				{
					m_HasAlphaContent = true;
					break;
				}
			}
		}
		else
		{
			const auto* pixels = static_cast<const uint8_t*>(decodedPixels);
			for (uint64_t i = 3; i < decodedSize; i += 4)
			{
				if (pixels[i] != 255)
				{
					m_HasAlphaContent = true;
					break;
				}
			}
		}
		// Adopt stb_image's allocation instead of copying it; FreePixelBuffer releases it with stbi_image_free.
		m_ImageData = Buffer(decodedPixels, static_cast<uint32_t>(decodedSize));
		m_PixelsOwnedByStb = true;

		m_Width = width;
		m_Height = height;
		return true;
	}

	bool TextureAsset::DecodePixels()
	{
		FreePixelBuffer();
		m_MipData.clear();
		const bool decoded = DecodeFile();

		// Count whatever was allocated first so FreePixelBuffer's bookkeeping stays symmetric on failure.
		if (m_ImageData.Data)
		{
			s_TotalResidentPixelBytes += m_ImageData.Size;
			++s_ResidentTextureCount;
		}

		if (!decoded || !m_ImageData.Data || m_Width == 0 || m_Height == 0 || m_Format == ImageFormat::None)
		{
			FreePixelBuffer();
			return false;
		}
		return true;
	}

	void TextureAsset::FreePixelBuffer()
	{
		if (!m_ImageData.Data)
		{
			return;
		}

		s_TotalResidentPixelBytes -= m_ImageData.Size;
		--s_ResidentTextureCount;
		if (m_PixelsOwnedByStb)
		{
			stbi_image_free(m_ImageData.Data);
			m_ImageData = Buffer{};
			m_PixelsOwnedByStb = false;
		}
		else
		{
			m_ImageData.Release();
		}
	}

	TextureAsset::TextureAsset(const TextureMetadata& metadata)
		: m_Metadata(metadata)
	{
		m_Decoded = DecodePixels();
	}

	TextureAsset::PixelLease TextureAsset::AcquirePixels()
	{
		if (!m_Decoded)
		{
			return {};
		}

		if (!m_ImageData.Data)
		{
			const uint32_t previousWidth = m_Width;
			const uint32_t previousHeight = m_Height;
			const ImageFormat previousFormat = m_Format;
			if (!DecodePixels())
			{
				NV_CORE_ERROR("Cannot reload pixels for texture {0}", m_Metadata.FilePath.string());
				return {};
			}
			if (m_Width != previousWidth || m_Height != previousHeight || m_Format != previousFormat)
			{
				NV_CORE_WARN("Texture {0} changed on disk since it was first loaded ({1}x{2} -> {3}x{4})",
					m_Metadata.FilePath.string(), previousWidth, previousHeight, m_Width, m_Height);
			}
			++m_ReloadCount;
			++s_TotalPixelReloads;
		}

		++m_LeaseCount;
		return PixelLease(this);
	}

	void TextureAsset::ReleasePixels()
	{
		if (m_LeaseCount == 0)
		{
			FreePixelBuffer();
		}
	}

	void TextureAsset::PixelLease::Reset()
	{
		if (!m_Asset)
		{
			return;
		}

		TextureAsset* asset = m_Asset;
		m_Asset = nullptr;
		--asset->m_LeaseCount;
		if (asset->m_LeaseCount == 0 && asset->m_Residency == CpuPixelResidency::ReleaseAfterUse)
		{
			asset->FreePixelBuffer();
		}
	}

	TextureAsset::PixelLease& TextureAsset::PixelLease::operator=(PixelLease&& other) noexcept
	{
		if (this != &other)
		{
			Reset();
			m_Asset = other.m_Asset;
			other.m_Asset = nullptr;
		}
		return *this;
	}
	TextureAsset::~TextureAsset()
	{
		FreePixelBuffer();
	}
}
