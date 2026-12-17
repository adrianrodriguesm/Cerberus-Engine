project "Cerberus-Editor"
	kind "ConsoleApp"
	language "C++"
	cppdialect "C++20"
	staticruntime "off"

	targetdir ("../bin/" .. outputdir .. "/%{prj.name}")
	objdir ("../bin-int/" .. outputdir .. "/%{prj.name}")

	files
	{
		"src/**.h",
		"src/**.cpp",
	}

	includedirs
	{
		"src",
		"../Cerberus/src",
		"../Cerberus/vendor",
		"%{IncludeDir.glm}",
		"%{IncludeDir.GLFW}",
		"%{IncludeDir.spdlog}",
		"%{IncludeDir.VulkanSDK_LocalInclude}",
		"%{IncludeDir.VulkanSDK}",
		"%{IncludeDir.entt}",
		"%{IncludeDir.yaml_cpp}",
	}

	links
	{
		"Cerberus",
		"GLFW",
		"%{Library.Vulkan}",
		"assimp",
		"yaml-cpp",
	}

	filter "system:windows"
		systemversion "latest"

		defines
		{
			"NV_PLATFORM_WINDOWS",
			-- fmt (vendored by spdlog) still uses stdext::checked_array_iterator for
			-- bigint formatting; silence the MSVC STL deprecation warning it triggers.
			"_SILENCE_STDEXT_ARR_ITERS_DEPRECATION_WARNING",
		}

		-- One of assimp's bundled third-party libs pulls in the static CRT; we build
		-- against the dynamic CRT, and the linker already prefers it over LIBCMT(D).
		-- The prebuilt shaderc_util/SPIRV-Cross debug libs also ship without matching
		-- PDBs, which is harmless (no debug info for those objects specifically).
		linkoptions { "/NODEFAULTLIB:LIBCMT", "/NODEFAULTLIB:LIBCMTD", "/ignore:4099" }

	filter "configurations:Debug"
		defines "NV_DEBUG"
		runtime "Debug"
		symbols "On"

		-- Cerberus now statically links OpenUSD/TBB (UsdStageInspector, T16 Step
		-- 1b) -- this executable's import table carries that dependency through.
		-- Re-listing the libs here (as Vulkan already is above) is needed even
		-- though Cerberus's own links{} has them too: usd_ms.lib embeds its own
		-- bare "tbb.lib" default-library directive, and linking "Cerberus" alone
		-- does not propagate the vendor directory Premake adds for an explicit
		-- lib path into this project's own library search path. The same
		-- re-listing is applied below for libtiff/zlib and OpenEXR/Imath/OpenJPH,
		-- for consistency with every other external static lib here, even though
		-- those particular archives are not known to embed a default-library
		-- directive the way usd_ms.lib's DLL import lib does.
		links
		{
			"%{Library.USD_Debug}", "%{Library.USD_TBB_Debug}",
			"%{Library.libtiff_Debug}", "%{Library.libtiff_zlib_Debug}",
			"%{Library.OpenEXR_Debug}", "%{Library.OpenEXRCore_Debug}",
			"%{Library.IlmThread_Debug}", "%{Library.Iex_Debug}",
			"%{Library.Imath_Debug}", "%{Library.OpenJPH_Debug}",
		}
		postbuildcommands
		{
			"{COPYFILE} %[%{wks.location}/Cerberus/vendor/usd/bin/Debug/usd_ms.dll] %[%{cfg.targetdir}]",
			"{COPYFILE} %[%{wks.location}/Cerberus/vendor/usd/bin/Debug/tbb_debug.dll] %[%{cfg.targetdir}]",
			"{COPYDIR} %[%{wks.location}/Cerberus/vendor/usd/resources] %[%{cfg.targetdir}/usdResources]",
		}

	filter "configurations:Release"
		defines "NV_RELEASE"
		runtime "Release"
		optimize "On"

		links
		{
			"%{Library.USD_Release}", "%{Library.USD_TBB_Release}",
			"%{Library.libtiff_Release}", "%{Library.libtiff_zlib_Release}",
			"%{Library.OpenEXR_Release}", "%{Library.OpenEXRCore_Release}",
			"%{Library.IlmThread_Release}", "%{Library.Iex_Release}",
			"%{Library.Imath_Release}", "%{Library.OpenJPH_Release}",
		}
		postbuildcommands
		{
			"{COPYFILE} %[%{wks.location}/Cerberus/vendor/usd/bin/Release/usd_ms.dll] %[%{cfg.targetdir}]",
			"{COPYFILE} %[%{wks.location}/Cerberus/vendor/usd/bin/Release/tbb.dll] %[%{cfg.targetdir}]",
			"{COPYDIR} %[%{wks.location}/Cerberus/vendor/usd/resources] %[%{cfg.targetdir}/usdResources]",
		}