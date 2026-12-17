include "./vendor/premake/premake_customization/solution_items.lua"

workspace "Cerberus"
	architecture "x86_64"
	startproject "Cerberus-Editor"

	configurations
	{
		"Debug",
		"Release",
	}

	solution_items
	{
		".editorconfig"
	}

	flags
	{
		"MultiProcessorCompile"
	}

outputdir = "%{cfg.buildcfg}-%{cfg.system}-%{cfg.architecture}"

VULKAN_SDK = os.getenv("VULKAN_SDK")

-- Include directories relative to root folder (solution directory)
IncludeDir = {}
IncludeDir["Cerberus"] = "%{wks.location}/Cerberus"
IncludeDir["GLFW"] = "%{wks.location}/Cerberus/vendor/GLFW/include"
IncludeDir["ImGui"] = "%{wks.location}/Cerberus/vendor/ImGui"
IncludeDir["yaml_cpp"] = "%{wks.location}/Cerberus/vendor/yaml-cpp/include"
IncludeDir["glm"] = "%{wks.location}/Cerberus/vendor/glm"
IncludeDir["spdlog"] = "%{wks.location}/Cerberus/vendor/spdlog/include"
IncludeDir["VulkanSDK"] = "%{VULKAN_SDK}/Include"
IncludeDir["assimp"] = "%{wks.location}/Cerberus/vendor/assimp/include"
IncludeDir["entt"] = "%{wks.location}/Cerberus/vendor/entt/include"
IncludeDir["stb"] = "%{wks.location}/Cerberus/vendor/stb/include"
IncludeDir["shaderc_util"] = "%{wks.location}/Cerberus/vendor/shaderc/libshaderc_util/include"
IncludeDir["shaderc"] = "%{wks.location}/Cerberus/vendor/shaderc/include"
IncludeDir["meshoptimizer"] = "%{wks.location}/Cerberus/vendor/meshoptimizer/src"
-- Vendored via tools/usd-build/setup_usd.py (see Cerberus/vendor/usd/README.md), not built
-- from source by Premake -- same precedent as SPIRV-Cross below. Covers both pxr/ and the
-- TBB headers USD's own headers pull in; both live under this one include root.
IncludeDir["USD"] = "%{wks.location}/Cerberus/vendor/usd/include"

-- Vendored via tools/libtiff-build/setup_libtiff.py (see Cerberus/vendor/libtiff/README.md).
IncludeDir["libtiff"] = "%{wks.location}/Cerberus/vendor/libtiff/include"
-- Vendored via tools/openexr-build/setup_openexr.py (see Cerberus/vendor/openexr/README.md).
-- Covers OpenEXR/Imf, Iex, IlmThread and Imath headers -- all installed under this one
-- include root (OpenEXR/, Imath/ subfolders). The transitive OpenJPH headers also land
-- here but Cerberus source never includes them directly, only links its .lib.
IncludeDir["openexr"] = "%{wks.location}/Cerberus/vendor/openexr/include"
-- OpenEXR's own installed CMake package (OpenEXRTargets.cmake) declares both "include"
-- and "include/OpenEXR" (likewise Imath declares "include" and "include/Imath") as
-- interface include directories for its "*Config" targets -- openexr_config.h itself
-- includes "<IlmThreadConfig.h>" and "<ImathConfig.h>" with angle brackets (no OpenEXR/
-- or Imath/ prefix), which only resolves against an explicit include directory, never
-- the including file's own folder. Mirrored here rather than guessed, after a real
-- Debug build failed with "Cannot open include file: 'IlmThreadConfig.h'".
IncludeDir["openexr_OpenEXR"] = "%{wks.location}/Cerberus/vendor/openexr/include/OpenEXR"
IncludeDir["openexr_Imath"] = "%{wks.location}/Cerberus/vendor/openexr/include/Imath"

LibraryDir = {}

LibraryDir["VulkanSDK"] = "%{VULKAN_SDK}/Lib"

Library = {}

Library["Vulkan"] = "%{LibraryDir.VulkanSDK}/vulkan-1.lib"

Library["ShaderC_Debug"] = "%{LibraryDir.VulkanSDK}/shaderc_sharedd.lib"
Library["ShaderC_Utils_Debug"] = "%{LibraryDir.VulkanSDK}/shaderc_utild.lib"
Library["SPIRV_Cross_Debug"] = "%{LibraryDir.VulkanSDK}/spirv-cross-cored.lib"
Library["SPIRV_Cross_GLSL_Debug"] = "%{LibraryDir.VulkanSDK}/spirv-cross-glsld.lib"
Library["SPIRV_Tools_Debug"] = "%{LibraryDir.VulkanSDK}/SPIRV-Toolsd.lib"

Library["ShaderC_Release"] = "%{LibraryDir.VulkanSDK}/shaderc_shared.lib"
Library["ShaderC_Utils_Release"] = "%{LibraryDir.VulkanSDK}/shaderc_util.lib"
Library["SPIRV_Cross_Release"] = "%{LibraryDir.VulkanSDK}/spirv-cross-core.lib"
Library["SPIRV_Cross_GLSL_Release"] = "%{LibraryDir.VulkanSDK}/spirv-cross-glsl.lib"

-- Temporarily use our own SPIRV-Cross binaries
-- Vulkan SDK 1.3.204.1 shipped with a critical bug for us (see https://github.com/KhronosGroup/SPIRV-Cross/issues/1879).
-- Kept pinned after the 1.4.357.0 upgrade (T10) until someone confirms the bug is fixed upstream.
Library["SPIRV_Cross_Debug"] = "%{wks.location}/Cerberus/vendor/SPIRV-Cross/lib/spirv-cross-cored.lib"
Library["SPIRV_Cross_Release"] = "%{wks.location}/Cerberus/vendor/SPIRV-Cross/lib/spirv-cross-core.lib"
Library["SPIRV_Cross_GLSL_Debug"] = "%{wks.location}/Cerberus/vendor/SPIRV-Cross/lib/spirv-cross-glsld.lib"
Library["SPIRV_Cross_GLSL_Release"] = "%{wks.location}/Cerberus/vendor/SPIRV-Cross/lib/spirv-cross-glsl.lib"

-- usd_ms is OpenUSD's monolithic import lib (--build-monolithic, see setup_usd.py); its own
-- DLL depends only on tbb[/_debug].dll at runtime (confirmed with `dumpbin /dependents`), not
-- the other TBB libraries setup_usd.py vendors (tbbmalloc, tbbmalloc_proxy, tbbbind, tbbproxy,
-- tbb_preview) -- those exist on disk because TBB's own build produces them, but USD doesn't
-- use them, so they are deliberately not linked or copied here.
Library["USD_Debug"] = "%{wks.location}/Cerberus/vendor/usd/lib/Debug/usd_ms.lib"
Library["USD_Release"] = "%{wks.location}/Cerberus/vendor/usd/lib/Release/usd_ms.lib"
Library["USD_TBB_Debug"] = "%{wks.location}/Cerberus/vendor/usd/lib/Debug/tbb_debug.lib"
Library["USD_TBB_Release"] = "%{wks.location}/Cerberus/vendor/usd/lib/Release/tbb.lib"

-- libtiff's own static lib plus its private zlib (see tools/libtiff-build/README.md --
-- a static library does not pull in its own dependencies the way a DLL does, so both
-- must be linked explicitly). Exact names confirmed against a real build: libtiff
-- v4.7.1 itself outputs "tiff[d].lib"; zlib v1.4's static output is "libzs[d].lib", not
-- "zlibstatic[d].lib" as zlib's docs suggest for other versions.
Library["libtiff_Debug"] = "%{wks.location}/Cerberus/vendor/libtiff/lib/Debug/tiffd.lib"
Library["libtiff_zlib_Debug"] = "%{wks.location}/Cerberus/vendor/libtiff/lib/Debug/libzsd.lib"
Library["libtiff_Release"] = "%{wks.location}/Cerberus/vendor/libtiff/lib/Release/tiff.lib"
Library["libtiff_zlib_Release"] = "%{wks.location}/Cerberus/vendor/libtiff/lib/Release/libzs.lib"

-- OpenEXR's own static libs, split across several named libraries rather than one
-- monolithic archive; OpenEXRUtil is deliberately not linked -- nothing in Cerberus
-- calls into it yet. OpenJPH is OpenEXR v3.4.4's own transitive dependency (HTJ2K
-- codec support, unconditional in this version -- see Cerberus/vendor/openexr/README.md)
-- and must be linked too: OpenEXR's static lib references its symbols regardless of
-- whether any given file actually uses HTJ2K compression. Version suffixes in these
-- filenames track the pinned release (openexr_build_config.py) and move if it is bumped.
Library["OpenEXR_Debug"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Debug/OpenEXR-3_4_d.lib"
Library["OpenEXRCore_Debug"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Debug/OpenEXRCore-3_4_d.lib"
Library["IlmThread_Debug"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Debug/IlmThread-3_4_d.lib"
Library["Iex_Debug"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Debug/Iex-3_4_d.lib"
Library["Imath_Debug"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Debug/Imath-3_2_d.lib"
Library["OpenJPH_Debug"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Debug/openjph.0.24_d.lib"

Library["OpenEXR_Release"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Release/OpenEXR-3_4.lib"
Library["OpenEXRCore_Release"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Release/OpenEXRCore-3_4.lib"
Library["IlmThread_Release"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Release/IlmThread-3_4.lib"
Library["Iex_Release"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Release/Iex-3_4.lib"
Library["Imath_Release"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Release/Imath-3_2.lib"
Library["OpenJPH_Release"] = "%{wks.location}/Cerberus/vendor/openexr/lib/Release/openjph.0.24.lib"

group "Dependencies"
	include "vendor/premake"
	include "Cerberus/vendor/GLFW"
	include "Cerberus/vendor/ImGui"
	include "Cerberus/vendor/yaml-cpp"
	include "Cerberus/vendor/assimp"
	include "Cerberus/vendor/meshoptimizer"
group ""

include "Cerberus"
include "Cerberus-Editor"
include "Cerberus-Runtime"

group "Tools"
	-- Standalone, throwaway: generates TIFF/EXR test fixtures for T16 Stage 1, not
	-- part of the shipped engine. See tools/texture-fixtures/README.md.
	include "tools/texture-fixtures"
	-- Offline duplicate-asset-identity reconciliation. See tools/asset-identity-migrate/README.md.
	include "tools/asset-identity-migrate"
group ""
