// Standalone fixture generator for TextureAsset's TIFF/EXR decoders (T16 Stage 1).
// Not part of the engine: links the already-vendored libtiff/OpenEXR libraries
// directly and writes small, deterministic image files for manual and future
// automated regression testing. Run once from the repository root; see README.md.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include <tiffio.h>
#include <OpenEXR/ImfOutputFile.h>
#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfFrameBuffer.h>
#include <OpenEXR/ImfHeader.h>
#include <Imath/half.h>

namespace
{
	constexpr int kSize = 4;
	constexpr int kPixelCount = kSize * kSize;

	// Deterministic per-pixel pattern shared by every fixture: pixel i gets a
	// distinct, reproducible value so a decode bug (wrong row, wrong channel,
	// wrong stride) shows up as a specific wrong pixel rather than a uniform
	// color that could hide an error.
	uint8_t Pattern8(int i, int channelOffset) { return static_cast<uint8_t>((i * 16 + channelOffset * 5) % 256); }
	uint16_t Pattern16(int i, int channelOffset) { return static_cast<uint16_t>((i * 4096 + channelOffset * 1000) % 65536); }
	float PatternFloat(int i, int channelOffset) { return static_cast<float>(i) / (kPixelCount - 1) + channelOffset * 0.01f; }

	// Every 4th pixel is partially transparent; the rest are fully opaque --
	// enough to exercise both "has real alpha" and "mostly opaque" in one image.
	bool IsTransparentPixel(int i) { return i % 4 == 0; }

	// Fourth-channel pattern with zero, partial and opaque values; RGB stays non-zero under zero.
	uint8_t FourthChannelPattern(int i)
	{
		constexpr uint8_t kValues[4] = { 0, 77, 200, 255 };
		return kValues[i % 4];
	}

	void CheckTiff(TIFF* tif, const std::filesystem::path& path)
	{
		if (!tif)
		{
			std::fprintf(stderr, "Failed to open %ls for writing\n", path.c_str());
			std::exit(1);
		}
	}

	// 8-bit RGB + straight alpha, some pixels partially transparent.
	// Expected TextureAsset result: accepted, ImageFormat::RGBA, HasAlphaContent() == true.
	void WriteTiff8BitRgba(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 4);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
		uint16_t extraType = EXTRASAMPLE_UNASSALPHA;
		TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, 1, &extraType);
		TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, kSize);

		for (int row = 0; row < kSize; ++row)
		{
			uint8_t scanline[kSize * 4];
			for (int col = 0; col < kSize; ++col)
			{
				const int i = row * kSize + col;
				scanline[col * 4 + 0] = Pattern8(i, 0);
				scanline[col * 4 + 1] = Pattern8(i, 1);
				scanline[col * 4 + 2] = Pattern8(i, 2);
				scanline[col * 4 + 3] = IsTransparentPixel(i) ? uint8_t(128) : uint8_t(255);
			}
			TIFFWriteScanline(tif, scanline, row, 0);
		}
		TIFFClose(tif);
	}

	// 8-bit RGB + EXTRASAMPLE_UNSPECIFIED, as Photoshop writes the Jungle Ruins albedos.
	// Expected: accepted, ImageFormat::RGBA, all four channels byte-identical to the source.
	void WriteTiffUnspecifiedExtraSample(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 4);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
		uint16_t extraType = EXTRASAMPLE_UNSPECIFIED;
		TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, 1, &extraType);
		TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, kSize);

		for (int row = 0; row < kSize; ++row)
		{
			uint8_t scanline[kSize * 4];
			for (int col = 0; col < kSize; ++col)
			{
				const int i = row * kSize + col;
				scanline[col * 4 + 0] = Pattern8(i, 0);
				scanline[col * 4 + 1] = Pattern8(i, 1);
				scanline[col * 4 + 2] = Pattern8(i, 2);
				scanline[col * 4 + 3] = FourthChannelPattern(i);
			}
			TIFFWriteScanline(tif, scanline, row, 0);
		}
		TIFFClose(tif);
	}

	// 8-bit RGB, no extra sample at all.
	// Expected: accepted, ImageFormat::RGBA, HasAlphaContent() == false.
	void WriteTiff8BitRgbOpaque(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, kSize);

		for (int row = 0; row < kSize; ++row)
		{
			uint8_t scanline[kSize * 3];
			for (int col = 0; col < kSize; ++col)
			{
				const int i = row * kSize + col;
				scanline[col * 3 + 0] = Pattern8(i, 0);
				scanline[col * 3 + 1] = Pattern8(i, 1);
				scanline[col * 3 + 2] = Pattern8(i, 2);
			}
			TIFFWriteScanline(tif, scanline, row, 0);
		}
		TIFFClose(tif);
	}

	// 8-bit single-channel grayscale.
	// Expected: accepted, ImageFormat::RGBA with R=G=B broadcast, HasAlphaContent() == false.
	void WriteTiff8BitGrayscale(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 1);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, kSize);

		for (int row = 0; row < kSize; ++row)
		{
			uint8_t scanline[kSize];
			for (int col = 0; col < kSize; ++col)
			{
				scanline[col] = Pattern8(row * kSize + col, 0);
			}
			TIFFWriteScanline(tif, scanline, row, 0);
		}
		TIFFClose(tif);
	}

	// 16-bit RGB + straight alpha, full-precision values (not round 8-bit-scaled
	// numbers) to make a half-float conversion bug visible as a wrong pixel.
	// Expected: accepted, ImageFormat::RGBA16_UNORM, HasAlphaContent() == true.
	void WriteTiff16BitRgba(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 16);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 4);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		uint16_t extraType = EXTRASAMPLE_UNASSALPHA;
		TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, 1, &extraType);
		TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, kSize);

		for (int row = 0; row < kSize; ++row)
		{
			uint16_t scanline[kSize * 4];
			for (int col = 0; col < kSize; ++col)
			{
				const int i = row * kSize + col;
				scanline[col * 4 + 0] = Pattern16(i, 0);
				scanline[col * 4 + 1] = Pattern16(i, 1);
				scanline[col * 4 + 2] = Pattern16(i, 2);
				scanline[col * 4 + 3] = IsTransparentPixel(i) ? uint16_t(32768) : uint16_t(65535);
			}
			TIFFWriteScanline(tif, scanline, row, 0);
		}
		TIFFClose(tif);
	}

	// 8-bit RGBA with EXTRASAMPLE_ASSOCALPHA (premultiplied alpha).
	// Expected: rejected -- DecodeTiff must refuse this (EXTRASAMPLES = 1), not treat it as straight alpha.
	void WriteTiffPremultipliedAlpha(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 4);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		uint16_t extraType = EXTRASAMPLE_ASSOCALPHA;
		TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, 1, &extraType);
		TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, kSize);

		for (int row = 0; row < kSize; ++row)
		{
			uint8_t scanline[kSize * 4];
			for (int col = 0; col < kSize; ++col)
			{
				const int i = row * kSize + col;
				scanline[col * 4 + 0] = Pattern8(i, 0);
				scanline[col * 4 + 1] = Pattern8(i, 1);
				scanline[col * 4 + 2] = Pattern8(i, 2);
				scanline[col * 4 + 3] = 128;
			}
			TIFFWriteScanline(tif, scanline, row, 0);
		}
		TIFFClose(tif);
	}

	// 8-bit RGB, tiled rather than strip-organized.
	// Expected: rejected -- DecodeTiff's scanline API cannot read tiled images.
	void WriteTiffTiled(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		// Minimum valid tile size (must be a multiple of 16); larger than our 4x4
		// image, so the whole image is one tile -- still exercises the tiled path.
		TIFFSetField(tif, TIFFTAG_TILEWIDTH, 16);
		TIFFSetField(tif, TIFFTAG_TILELENGTH, 16);

		std::vector<uint8_t> tile(static_cast<size_t>(TIFFTileSize64(tif)), 0);
		for (int row = 0; row < kSize; ++row)
		{
			for (int col = 0; col < kSize; ++col)
			{
				const int i = row * kSize + col;
				const size_t offset = (static_cast<size_t>(row) * 16 + col) * 3;
				tile[offset + 0] = Pattern8(i, 0);
				tile[offset + 1] = Pattern8(i, 1);
				tile[offset + 2] = Pattern8(i, 2);
			}
		}
		TIFFWriteEncodedTile(tif, 0, tile.data(), tile.size());
		TIFFClose(tif);
	}

	// 8-bit palette (indexed color).
	// Expected: rejected -- DecodeTiff only supports MINISBLACK/RGB photometric.
	void WriteTiffPalette(const std::filesystem::path& path)
	{
		TIFF* tif = TIFFOpenW(path.wstring().c_str(), "w");
		CheckTiff(tif, path);
		TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, kSize);
		TIFFSetField(tif, TIFFTAG_IMAGELENGTH, kSize);
		TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
		TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 1);
		TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_PALETTE);
		TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
		TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
		TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
		TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, kSize);

		// Colormap entries are always 16-bit regardless of BitsPerSample; a flat
		// grayscale ramp is enough since the point is the rejection, not the colors.
		uint16_t redMap[256], greenMap[256], blueMap[256];
		for (int i = 0; i < 256; ++i)
		{
			redMap[i] = greenMap[i] = blueMap[i] = static_cast<uint16_t>(i * 257);
		}
		TIFFSetField(tif, TIFFTAG_COLORMAP, redMap, greenMap, blueMap);

		for (int row = 0; row < kSize; ++row)
		{
			uint8_t scanline[kSize];
			for (int col = 0; col < kSize; ++col)
			{
				scanline[col] = static_cast<uint8_t>(row * kSize + col);
			}
			TIFFWriteScanline(tif, scanline, row, 0);
		}
		TIFFClose(tif);
	}

	// Writes an RGB(+A) EXR with the given pixel type and data window origin.
	// Shared by the HALF/FLOAT/non-zero-origin fixtures below -- only the pixel
	// type and origin actually differ between them.
	void WriteExrRgba(const std::filesystem::path& path, Imf::PixelType type, bool includeAlpha, Imath::V2i origin)
	{
		const Imath::Box2i dataWindow(origin, Imath::V2i(origin.x + kSize - 1, origin.y + kSize - 1));
		Imf::Header header(dataWindow, dataWindow);
		header.channels().insert("R", Imf::Channel(type));
		header.channels().insert("G", Imf::Channel(type));
		header.channels().insert("B", Imf::Channel(type));
		if (includeAlpha)
		{
			header.channels().insert("A", Imf::Channel(type));
		}

		const size_t componentSize = type == Imf::FLOAT ? sizeof(float) : sizeof(half);
		const size_t pixelStride = 4 * componentSize;
		const size_t rowStride = pixelStride * kSize;
		std::vector<uint8_t> pixels(rowStride * kSize, 0);
		// Tightly packed from local (0,0), exactly like DecodeExr's own output buffer.
		// Slice::Make (passed the plain buffer start below) subtracts dataWindow.min
		// internally, so absolute file coordinates map back to these local offsets --
		// no origin pre-adjustment belongs here; doing it twice would be the bug.
		uint8_t* basePtr = pixels.data();

		for (int row = 0; row < kSize; ++row)
		{
			for (int col = 0; col < kSize; ++col)
			{
				const int i = row * kSize + col;
				const size_t offset = static_cast<size_t>(row) * rowStride + static_cast<size_t>(col) * pixelStride;
				const float r = PatternFloat(i, 0);
				const float g = PatternFloat(i, 1);
				const float b = PatternFloat(i, 2);
				const float a = IsTransparentPixel(i) ? 0.5f : 1.0f;
				if (type == Imf::FLOAT)
				{
					float* dst = reinterpret_cast<float*>(pixels.data() + offset);
					dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = a;
				}
				else
				{
					half* dst = reinterpret_cast<half*>(pixels.data() + offset);
					dst[0] = half(r); dst[1] = half(g); dst[2] = half(b); dst[3] = half(a);
				}
			}
		}

		Imf::FrameBuffer frameBuffer;
		frameBuffer.insert("R", Imf::Slice::Make(type, basePtr + 0 * componentSize, dataWindow, pixelStride, rowStride));
		frameBuffer.insert("G", Imf::Slice::Make(type, basePtr + 1 * componentSize, dataWindow, pixelStride, rowStride));
		frameBuffer.insert("B", Imf::Slice::Make(type, basePtr + 2 * componentSize, dataWindow, pixelStride, rowStride));
		if (includeAlpha)
		{
			frameBuffer.insert("A", Imf::Slice::Make(type, basePtr + 3 * componentSize, dataWindow, pixelStride, rowStride));
		}

		Imf::OutputFile file(path.string().c_str(), header);
		file.setFrameBuffer(frameBuffer);
		file.writePixels(kSize);
	}

	// Single HALF channel named "Y" (a data texture, e.g. a mask or height map).
	// Expected: accepted, ImageFormat::RGBA16F with R=G=B broadcast, HasAlphaContent() == false.
	void WriteExrHalfGrayscale(const std::filesystem::path& path)
	{
		const Imath::Box2i dataWindow(Imath::V2i(0, 0), Imath::V2i(kSize - 1, kSize - 1));
		Imf::Header header(dataWindow, dataWindow);
		header.channels().insert("Y", Imf::Channel(Imf::HALF));

		std::vector<half> pixels(kPixelCount);
		for (int i = 0; i < kPixelCount; ++i)
		{
			pixels[i] = half(PatternFloat(i, 0));
		}

		Imf::FrameBuffer frameBuffer;
		frameBuffer.insert("Y", Imf::Slice::Make(Imf::HALF, pixels.data(), dataWindow, sizeof(half), sizeof(half) * kSize));

		Imf::OutputFile file(path.string().c_str(), header);
		file.setFrameBuffer(frameBuffer);
		file.writePixels(kSize);
	}

	// Three channels named X/Y/Z -- not R/G/B, not a single channel either.
	// Expected: rejected -- ResolveExrChannelLayout must not guess that X/Y/Z means RGB.
	void WriteExrUnsupportedChannels(const std::filesystem::path& path)
	{
		const Imath::Box2i dataWindow(Imath::V2i(0, 0), Imath::V2i(kSize - 1, kSize - 1));
		Imf::Header header(dataWindow, dataWindow);
		header.channels().insert("X", Imf::Channel(Imf::HALF));
		header.channels().insert("Y", Imf::Channel(Imf::HALF));
		header.channels().insert("Z", Imf::Channel(Imf::HALF));

		std::vector<half> pixels(static_cast<size_t>(kPixelCount) * 3);
		for (int i = 0; i < kPixelCount; ++i)
		{
			pixels[i * 3 + 0] = half(PatternFloat(i, 0));
			pixels[i * 3 + 1] = half(PatternFloat(i, 1));
			pixels[i * 3 + 2] = half(PatternFloat(i, 2));
		}

		Imf::FrameBuffer frameBuffer;
		const size_t stride = sizeof(half) * 3;
		frameBuffer.insert("X", Imf::Slice::Make(Imf::HALF, reinterpret_cast<uint8_t*>(pixels.data()) + 0 * sizeof(half), dataWindow, stride, stride * kSize));
		frameBuffer.insert("Y", Imf::Slice::Make(Imf::HALF, reinterpret_cast<uint8_t*>(pixels.data()) + 1 * sizeof(half), dataWindow, stride, stride * kSize));
		frameBuffer.insert("Z", Imf::Slice::Make(Imf::HALF, reinterpret_cast<uint8_t*>(pixels.data()) + 2 * sizeof(half), dataWindow, stride, stride * kSize));

		Imf::OutputFile file(path.string().c_str(), header);
		file.setFrameBuffer(frameBuffer);
		file.writePixels(kSize);
	}

	// Exactly two channels, R and G -- neither the full RGB(+A) set nor a single channel.
	// Expected: rejected.
	void WriteExrTwoChannels(const std::filesystem::path& path)
	{
		const Imath::Box2i dataWindow(Imath::V2i(0, 0), Imath::V2i(kSize - 1, kSize - 1));
		Imf::Header header(dataWindow, dataWindow);
		header.channels().insert("R", Imf::Channel(Imf::HALF));
		header.channels().insert("G", Imf::Channel(Imf::HALF));

		std::vector<half> pixels(static_cast<size_t>(kPixelCount) * 2);
		for (int i = 0; i < kPixelCount; ++i)
		{
			pixels[i * 2 + 0] = half(PatternFloat(i, 0));
			pixels[i * 2 + 1] = half(PatternFloat(i, 1));
		}

		Imf::FrameBuffer frameBuffer;
		const size_t stride = sizeof(half) * 2;
		frameBuffer.insert("R", Imf::Slice::Make(Imf::HALF, reinterpret_cast<uint8_t*>(pixels.data()) + 0 * sizeof(half), dataWindow, stride, stride * kSize));
		frameBuffer.insert("G", Imf::Slice::Make(Imf::HALF, reinterpret_cast<uint8_t*>(pixels.data()) + 1 * sizeof(half), dataWindow, stride, stride * kSize));

		Imf::OutputFile file(path.string().c_str(), header);
		file.setFrameBuffer(frameBuffer);
		file.writePixels(kSize);
	}
}

int main(int argc, char** argv)
{
	const std::filesystem::path outDir = argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::path("Cerberus/Resources/Tests/TextureImport");
	std::filesystem::create_directories(outDir);

	WriteTiff8BitRgba(outDir / "tiff_8bit_rgba.tif");
	WriteTiff8BitRgbOpaque(outDir / "tiff_8bit_rgb_opaque.tif");
	WriteTiff8BitGrayscale(outDir / "tiff_8bit_grayscale.tif");
	WriteTiff16BitRgba(outDir / "tiff_16bit_rgba.tif");
	WriteTiffUnspecifiedExtraSample(outDir / "tiff_8bit_rgba_unspecified_extrasample.tif");
	WriteTiffPremultipliedAlpha(outDir / "tiff_rejected_premultiplied_alpha.tif");
	WriteTiffTiled(outDir / "tiff_rejected_tiled.tif");
	WriteTiffPalette(outDir / "tiff_rejected_palette.tif");

	WriteExrRgba(outDir / "exr_half_rgba.exr", Imf::HALF, true, Imath::V2i(0, 0));
	WriteExrRgba(outDir / "exr_float_rgba.exr", Imf::FLOAT, true, Imath::V2i(0, 0));
	WriteExrRgba(outDir / "exr_half_rgb_noalpha.exr", Imf::HALF, false, Imath::V2i(0, 0));
	WriteExrRgba(outDir / "exr_half_nonzero_origin.exr", Imf::HALF, true, Imath::V2i(1000, 2000));
	WriteExrHalfGrayscale(outDir / "exr_half_grayscale.exr");
	WriteExrUnsupportedChannels(outDir / "exr_rejected_unsupported_channels.exr");
	WriteExrTwoChannels(outDir / "exr_rejected_two_channels.exr");

	std::printf("Wrote 15 texture import fixtures to %s\n", outDir.string().c_str());
	return 0;
}
