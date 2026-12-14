#pragma once

namespace cerberus
{
	// UsdStage::Open can't recognize any schema correctly until USD's plugins
	// are registered -- shared by UsdStageInspector and UsdGeometryImporterBackend
	// so every USD entry point gets this for free instead of each needing its
	// own startup wiring. Resolved relative to the running executable: Editor/
	// Runtime/UsdSmokeTest all get usdResources/ copied next to themselves
	// identically (see each project's postbuildcommands).
	bool RegisterUsdPluginsOnce();
}
