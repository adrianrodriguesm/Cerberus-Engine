#include "pch.h"
#include "UsdPluginRegistration.h"

#include <Windows.h>

#include <pxr/base/plug/registry.h>

#include <filesystem>
#include <mutex>
#include <vector>

namespace cerberus
{
	bool RegisterUsdPluginsOnce()
	{
		static std::once_flag registrationFlag;
		static bool succeeded = false;
		std::call_once(registrationFlag, []()
		{
			wchar_t executablePath[MAX_PATH];
			const DWORD length = GetModuleFileNameW(nullptr, executablePath, MAX_PATH);
			if (length == 0 || length == MAX_PATH)
			{
				return;
			}

			const std::filesystem::path resourcesDirectory =
				std::filesystem::path(executablePath).parent_path() / "usdResources";
			const std::vector<std::string> pluginRegistryPaths =
			{
				(resourcesDirectory / "lib" / "usd" / "plugInfo.json").string(),
				(resourcesDirectory / "plugin" / "usd" / "plugInfo.json").string(),
			};
			succeeded = !pxr::PlugRegistry::GetInstance().RegisterPlugins(pluginRegistryPaths).empty();
		});
		return succeeded;
	}
}
