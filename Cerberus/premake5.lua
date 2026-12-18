project "Cerberus"
	kind "StaticLib"
	language "C++"
	cppdialect "C++20"
	staticruntime "off"

	targetdir ("%{wks.location}/bin/" .. outputdir .. "/%{prj.name}")
	objdir ("%{wks.location}/bin-int/" .. outputdir .. "/%{prj.name}")

	pchheader "pch.h"
	pchsource "src/pch.cpp"

	files
	{
		"src/**.h",
		"src/**.cpp",
		"vendor/VulkanMemoryAllocator/**.cpp",
		"vendor/VulkanMemoryAllocator/**.h",
	}

	defines
	{
		"_CRT_SECURE_NO_WARNINGS",
		"GLFW_INCLUDE_NONE"
	}

	includedirs
	{
		"src",
		"vendor",
		"%{IncludeDir.GLFW}",
		"%{IncludeDir.ImGui}",
		"%{IncludeDir.yaml_cpp}",
		"%{IncludeDir.glm}",
		"%{IncludeDir.spdlog}",
		"%{IncludeDir.VulkanSDK}",
		"%{IncludeDir.assimp}",
		"%{IncludeDir.entt}",
		"%{IncludeDir.stb}",
		"%{IncludeDir.shaderc_util}",
		"%{IncludeDir.shaderc}",
		"%{IncludeDir.meshoptimizer}",
		"%{IncludeDir.USD}",
		"%{IncludeDir.libtiff}",
		"%{IncludeDir.openexr}",
		"%{IncludeDir.openexr_OpenEXR}",
		"%{IncludeDir.openexr_Imath}",
	}

filter {}
	links
	{
		"GLFW",
		"ImGui",
		"yaml-cpp",
		"assimp",
		"meshoptimizer",
		"%{Library.Vulkan}",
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

		-- shaderc's import lib and vulkan-1.lib both emit a __NULL_IMPORT_DESCRIPTOR
		-- symbol; harmless duplicate, the linker already keeps the first one.
		linkoptions { "/ignore:4006" }

		-- UsdStageInspector reads process working-set size as a coarse memory
		-- proxy (GetProcessMemoryInfo); Psapi is a plain system import lib, no vendoring needed.
		links { "Psapi", "DbgHelp" }

	filter "configurations:Debug"
		defines "NV_DEBUG"
		runtime "Debug"
		symbols "On"

		links
		{
			"%{Library.ShaderC_Debug}",
			"%{Library.ShaderC_Utils_Debug}",
			"%{Library.SPIRV_Cross_Debug}",
			"%{Library.SPIRV_Cross_GLSL_Debug}",
			"%{Library.SPIRV_Tools_Debug}",
			"%{Library.USD_Debug}",
			"%{Library.USD_TBB_Debug}",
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
		defines "NV_RELEASE"
		runtime "Release"
		optimize "On"

		links
		{
			"%{Library.ShaderC_Release}",
			"%{Library.ShaderC_Utils_Release}",
			"%{Library.SPIRV_Cross_Release}",
			"%{Library.SPIRV_Cross_GLSL_Release}",
			"%{Library.USD_Release}",
			"%{Library.USD_TBB_Release}",
			"%{Library.libtiff_Release}",
			"%{Library.libtiff_zlib_Release}",
			"%{Library.OpenEXR_Release}",
			"%{Library.OpenEXRCore_Release}",
			"%{Library.IlmThread_Release}",
			"%{Library.Iex_Release}",
			"%{Library.Imath_Release}",
			"%{Library.OpenJPH_Release}",
		}
