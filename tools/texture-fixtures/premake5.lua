-- Standalone fixture generator for TextureAsset's TIFF/EXR decoders (T16 Stage 1).
-- Links the already-vendored libtiff/OpenEXR static libraries directly; does not
-- depend on the Cerberus engine project at all. See README.md to build and run it.
project "Cerberus-TextureFixtureGen"
	kind "ConsoleApp"
	language "C++"
	cppdialect "C++20"
	staticruntime "off"

	targetdir ("%{wks.location}/bin/" .. outputdir .. "/%{prj.name}")
	objdir ("%{wks.location}/bin-int/" .. outputdir .. "/%{prj.name}")

	files
	{
		"src/**.h",
		"src/**.cpp",
	}

	includedirs
	{
		"%{IncludeDir.libtiff}",
		"%{IncludeDir.openexr}",
		"%{IncludeDir.openexr_OpenEXR}",
		"%{IncludeDir.openexr_Imath}",
	}

	filter "system:windows"
		systemversion "latest"
		defines { "NV_PLATFORM_WINDOWS" }

	filter "configurations:Debug"
		runtime "Debug"
		symbols "On"

		links
		{
			"%{Library.libtiff_Debug}",
			"%{Library.libtiff_zlib_Debug}",
			"%{Library.OpenEXR_Debug}",
			"%{Library.OpenEXRCore_Debug}",
			"%{Library.IlmThread_Debug}",
			"%{Library.Iex_Debug}",
			"%{Library.Imath_Debug}",
			"%{Library.OpenJPH_Debug}",
		}

	filter "configurations:Release"
		runtime "Release"
		optimize "On"

		links
		{
			"%{Library.libtiff_Release}",
			"%{Library.libtiff_zlib_Release}",
			"%{Library.OpenEXR_Release}",
			"%{Library.OpenEXRCore_Release}",
			"%{Library.IlmThread_Release}",
			"%{Library.Iex_Release}",
			"%{Library.Imath_Release}",
			"%{Library.OpenJPH_Release}",
		}
