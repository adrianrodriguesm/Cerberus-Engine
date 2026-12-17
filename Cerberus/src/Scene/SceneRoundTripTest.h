#pragma once
#include <cstdint>
#include <string>

namespace cerberus
{
	class Scene;

	// Headless regression test for scene persistence. It runs in two separate processes so the second one
	// has no state from the import:
	//
	//   save   : import the USD stage, re-import it and require identical handles and content, save the
	//            native scene and write a fingerprint of everything the scene depends on.
	//   verify : load the saved scene from disk only, resolve every mesh, mesh source, material and
	//            instance batch, and compare against the fingerprint.
	class SceneRoundTripTest
	{
	public:
		struct Fingerprint
		{
			uint32_t MeshComponents = 0;
			uint32_t InstancedComponents = 0;
			uint64_t TotalInstances = 0;
			uint32_t UniqueMeshes = 0;
			uint32_t UniqueMeshSources = 0;
			uint32_t UniqueMaterials = 0;
			uint32_t UnresolvedReferences = 0;
			uint64_t Vertices = 0;
			uint64_t Triangles = 0;
			uint64_t Submeshes = 0;
			uint64_t Meshlets = 0;
			uint64_t HandleHash = 0;   // scene -> mesh/batch handle references
			uint64_t GeometryHash = 0; // geometry sizes per mesh source
			uint64_t MaterialHash = 0; // material handles and scalar parameters
			uint64_t InstanceHash = 0; // every instance transform
		};

		// Returns a process exit code: 0 on success.
		static int RunSavePhase(const std::string& usdStagePath, const std::string& sceneName);
		static int RunVerifyPhase(const std::string& sceneName);

	private:
		static Fingerprint Capture(Scene& scene);
		static std::string FingerprintPath(const std::string& sceneName);
		static bool WriteFingerprint(const std::string& path, const Fingerprint& fingerprint);
		static bool ReadFingerprint(const std::string& path, Fingerprint& fingerprint);
		static bool Compare(const char* label, const Fingerprint& expected, const Fingerprint& actual);
	};
}
