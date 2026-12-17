# Texture Import

How `TextureAsset` (`Cerberus/src/Asset/Assets/TextureAsset.cpp`) decodes source texture
files into CPU pixel data, and exactly which source variants are supported. An
unsupported variant is refused with an `NV_CORE_ERROR` naming the actual values found,
never silently reinterpreted or downgraded.

## Format dispatch

| Extension | Path |
|---|---|
| `.dds` | `dds::readFile` (block-compressed, full mip chain) |
| `.tif`, `.tiff` | `DecodeTiff` |
| `.exr` | `DecodeExr` |
| anything else | `stb_image` (`stbi_load`/`stbi_loadf`) |

## TIFF (`DecodeTiff`)

Uses libtiff's low-level scanline API (`TIFFReadScanline`), not `TIFFReadRGBAImage`,
so source channel semantics and bit depth are preserved rather than forced through
`TIFFReadRGBAImage`'s lossy 8-bit-RGBA conversion. Opened via `TIFFOpenW` for correct
Windows Unicode path handling.

### Supported

| Tag | Supported values |
|---|---|
| `BitsPerSample` | 8, 16 (unsigned) |
| `SampleFormat` | `SAMPLEFORMAT_UINT` only |
| `PlanarConfig` | `PLANARCONFIG_CONTIG` only |
| Tiling | not tiled (`TIFFIsTiled` must be false) |
| `Photometric` | `MINISBLACK` (grayscale), `RGB` |
| `SamplesPerPixel` | base channel count (1 grayscale / 3 RGB), or base + 1 (one extra sample, see `ExtraSamples` below) |
| `Orientation` | 1 (top-left, pass-through), 2 (top-right, horizontal flip), 3 (bottom-right, 180°), 4 (bottom-left, vertical flip) |

### Extra sample (`ExtraSamples`)

| `EXTRASAMPLES` | Result |
|---|---|
| tag absent | accepted as straight alpha (legacy convention for files that never declared it) |
| 2 `EXTRASAMPLE_UNASSALPHA` | accepted, straight alpha |
| 0 `EXTRASAMPLE_UNSPECIFIED` | accepted; all four channels copied verbatim, RGB untouched even under A = 0; `NV_CORE_INFO` notes it. Its meaning comes from the material binding, not the decoder (Jungle Ruins' Photoshop albedos use this) |
| 1 `EXTRASAMPLE_ASSOCALPHA` | **rejected**; the error names the value. Un-premultiplying is not implemented |
| count ≠ 1, or any other value | rejected; the error names the count and first value |

Output is always expanded to 4 channels: grayscale broadcasts to `R=G=B` with opaque
alpha; RGB gets opaque alpha; an accepted extra sample becomes real alpha. 8-bit output
maps to `ImageFormat::RGBA`/`SRGBA` (per `TextureMetadata::SRGB`); 16-bit maps to
`ImageFormat::RGBA16_UNORM`, preserving full source precision with no half-float
conversion.

### Rejected (fails the whole import, not a partial/best-effort decode)

- `SampleFormat` = signed int or float (float TIFF is rare; EXR already covers that case)
- `PlanarConfig` = `PLANARCONFIG_SEPARATE`
- Tiled TIFFs (scanline API cannot read them)
- `Photometric` = `MINISWHITE` (inverted grayscale), `PALETTE` (indexed, needs a colormap lookup), or anything else
- `Orientation` 5-8 (require a width/height transpose)
- **`EXTRASAMPLE_ASSOCALPHA` (premultiplied alpha) is explicitly rejected.** Cerberus's
  texture pipeline does not un-premultiply on import yet; treating it as straight alpha
  would silently corrupt color at every partially-transparent pixel.
- An `EXTRASAMPLES` count other than 1, or a value outside 0/1/2.

## EXR (`DecodeExr`)

Uses `Imf::InputFile` (not `RgbaInputFile`, which is hardcoded to 16-bit-half RGBA and
would discard channel semantics and precision).

### Supported channel layouts

- Named `R`, `G`, `B`, optional `A` — ordinary color (+ alpha) image.
- Exactly one channel, any name — a grayscale/data texture (mask, roughness, height,
  etc.), broadcast to `R=G=B` with synthesized opaque alpha (data textures carry no
  alpha of their own).

Precision is picked as the highest actually present: `ImageFormat::RGBA32F` if any
channel in use is `FLOAT`, otherwise `ImageFormat::RGBA16F` (`HALF`). OpenEXR's own
`readPixels` performs the stored-to-requested type conversion (UINT/HALF/FLOAT, any
combination) internally — verified against `ImfMisc.cpp`'s `copyIntoFrameBuffer`, not
assumed. When the file has no `A` channel, the `Slice::fillValue` mechanism (same
source) synthesizes fully opaque alpha automatically; no manual post-fill step is
needed.

### Rejected

- Any channel set other than R/G/B(/A) or a single channel (e.g. a non-RGB multi-channel
  AOV-style file) — logs the actual channel names found.
- Chroma-subsampled channels (`xSampling`/`ySampling` != 1 on any channel in use).
- `PixelType::UINT` channel data (integer EXR channels are out of scope).

### Error handling

The whole decode runs inside `try { ... } catch (const std::exception&)`
(`Iex::BaseExc` derives from `std::exception`, confirmed from the vendored header, so
every OpenEXR-thrown error is caught). Both the main output `Buffer` and the grayscale
path's temporary single-channel `Buffer` are explicitly `.Release()`d on every failure
path — `Buffer` has no destructor, so this is not automatic.

## Alpha-content detection

All three source paths (TIFF, EXR, the generic stb_image fallback for PNG/JPG/HDR)
scan the *decoded* alpha channel for any value other than fully opaque (255 / 65535 /
1.0, as appropriate) to set `TextureAsset::HasAlphaContent()` — not just "does an alpha
channel exist". A single-channel EXR data texture is the one case with no alpha scan at
all: it has no alpha channel to scan, and is defined as always opaque.

`HasAlphaContent()` describes texture content only. It never sets or implies a
material's `AlphaMode`; opacity semantics come from the material binding.
