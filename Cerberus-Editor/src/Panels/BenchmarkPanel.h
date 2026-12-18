#pragma once
#include "EditorPanel.h"
#include "Core/FlyingCamera.h"
#include "Renderer/SceneRenderer/SceneRenderer.h"
#include "Renderer/SceneRenderer/Hybrid/HybridDeferredSceneRenderer.h"

#include <array>
#include <filesystem>
#include <unordered_map>

namespace cerberus
{
	// One saved camera pose for repeatable benchmark captures: position,
	// orientation, FOV, near/far. Stored in a sidecar file next to the scene
	// (<scene>.benchmark.yaml), not inside the .cscene format, so the scene
	// serializer stays untouched -- see docs/tasks/done/T2-benchmark-capture.md.
	struct BenchmarkCamera
	{
		std::string Name;
		glm::vec3 Position{ 0.0f };
		float Yaw = -90.0f;
		float Pitch = 0.0f;
		float FOV = 55.0f;
		float NearClip = 0.1f;
		float FarClip = 10000.0f;
	};

	// Owns benchmark state end-to-end: the saved-camera list (and its sidecar
	// file) for the current scene, a capture run's state machine, and CSV
	// output. Explicitly an editor-level object -- not a SceneRenderer
	// responsibility and not a render pass (see the task file's "Design
	// constraints"). It only ever reads timing data through
	// SceneRenderer::GetLastFramePassTimings(), never by parsing ImGui state.
	//
	// Sampling has to happen inside EditorLayer's per-frame update/render
	// loop (to set the camera before Render() and read timings back after),
	// which the generic EditorPanel interface has no hook for -- that is
	// what BeginFrame()/EndFrame() are for. Everything else (the camera list,
	// Save/Delete/Go to, the Run button and progress) goes through the usual
	// EditorPanel::OnImGuiRender().
	class BenchmarkPanel final : public EditorPanel
	{
	public:
		void Shutdown() override;
		void OnImGuiRender(bool& isOpen) override;
		void SetSceneContext(const Ref<Scene>& context) override;

		bool IsRunning() const { return m_RunState != RunState::Idle; }
		// So EditorLayer can letterbox the viewport image to this aspect
		// ratio while running, instead of stretching it to the panel's own
		// (generally different) shape -- see UI_Viewport()'s comment.
		glm::uvec2 GetResolution() const { return m_Resolution; }

		// EditorLayer passes its current SceneRenderer here whenever it
		// (re)creates one, so the Run button -- which fires from inside
		// OnImGuiRender(), not from EditorLayer's own update -- has something
		// to force the resolution/viewport on at run start.
		void SetActiveSceneRenderer(SceneRenderer* sceneRenderer) { m_ActiveSceneRenderer = sceneRenderer; }

		// The editor's own interactive FlyingCamera -- a stable member on
		// EditorLayer, so this only needs setting once (OnAttach), unlike
		// SetActiveSceneRenderer above. Backs "Save current camera" (reads
		// its live pose/FOV/near/far) and "Go to" (SetPose only, the same
		// restore EditorLayer::ApplyEditorCameraFromScene() already does --
		// FOV/near/far stay the live viewport's own).
		void SetLiveCamera(FlyingCamera* camera) { m_LiveCamera = camera; }

		// Called once per frame from EditorLayer::OnUpdate, before the camera
		// used for this frame is decided. Returns the camera to render with
		// this frame while a run is active (the current benchmark camera), or
		// nullptr when idle, in which case the caller keeps using its own.
		const FlyingCamera* BeginFrame();

		// Called from EditorLayer::OnUpdate right after the frame BeginFrame()
		// returned non-null for has been rendered (i.e. after
		// Scene::OnUpdate()), so sceneRenderer's queries for this frame are
		// already recorded. Reads them back, accumulates, and advances the
		// run's state machine (next camera, or finishes the run and writes
		// the CSV).
		void EndFrame(SceneRenderer& sceneRenderer);

		// Also called directly by EditorLayer for the --benchmark <scene>
		// <out.csv> CLI path, which has no "Run benchmark" button click to
		// fire it from; outputCSVOverride is empty for that button's own
		// call, which gets the usual timestamped path under the repo's
		// Benchmarks directory instead.
		void StartRun(std::filesystem::path outputCSVOverride = {});

	private:
		enum class RunState { Idle, WarmingUp, Sampling };

		// T6 step 4 (docs/tasks/done/T6-gpu-instance-culling.md): Hybrid's
		// own sweep, replacing the Direct/Indirect one below for that
		// renderer -- all three submodes force Indirect submission (GPU
		// culling requires it, and keeping it fixed isolates culling as the
		// only variable; see BenchmarkPanel.cpp's StartRun). Forward is
		// untouched and keeps sweeping Direct/Indirect via m_RunIndirectSubmission.
		enum class HybridCullingSubmode { Off, ZeroInstance, Compact };

		struct PassAccumulator
		{
			RGPassType Type = RGPassType::Graphics;
			std::vector<float> GpuTimesMs;
			double DrawCallSum = 0.0;
			double MaskedDrawCallSum = 0.0;
			// Actual geometry submitted this pass, independent of Direct-vs-
			// Indirect batching -- unlike DrawCallSum above.
			double InstancesSubmittedSum = 0.0;
			double TrianglesSubmittedSum = 0.0;
		};

		struct VisibilityDemandAccumulator
		{
			uint32_t ValidSamples = 0;
			uint32_t OverflowFlags = 0;
			uint64_t PeakFrustumCandidates = 0;
			uint64_t PeakRequested = 0;
			uint64_t MinimumAccepted = 0;
			uint64_t PeakDropped = 0;
			std::array<uint64_t, RasterBucketCount> PeakDroppedByBucket{};
			uint64_t LastCulledByFrustum = 0;
			uint64_t LastCulledByCone = 0;
			uint64_t LastInitiallyOccludedByHZB = 0;

			void Accumulate(const HybridDeferredSceneRenderer::VisibilityDemandSnapshot& demand);
		};

		struct CSVRow
		{
			std::string Camera;
			std::string Mode;
			std::string Pass;
			std::string Type;
			float MeanMs = 0.0f, MedianMs = 0.0f, MinMs = 0.0f, MaxMs = 0.0f, P95Ms = 0.0f;
			uint32_t Samples = 0;
			bool HasDrawCounts = false;
			double DrawCalls = 0.0, DefaultDrawCalls = 0.0, MaskedDrawCalls = 0.0;
			uint32_t SceneInstances = 0;
			uint64_t SceneTriangles = 0;
			// Mean actual geometry submitted per sampled frame for this pass --
			// equals SceneInstances/SceneTriangles when nothing is culled, and
			// (since T6 step 4) the real GPU-culled visible count when this
			// pass ran under GPU culling -- see
			// HybridDeferredSceneRenderer::GetSubmittedGeometry.
			double SubmittedInstances = 0.0, SubmittedTriangles = 0.0;
			VisibilityDemandAccumulator VisibilityDemand;
			bool HasCompleteVisibilityDemand = false;
			HybridDeferredSceneRenderer::EffectiveRenderConfiguration FirstSampleConfiguration{};
			bool ConfigurationChangedDuringSampling = false;
			bool RequestedPathHonored = false;
		};

		std::filesystem::path GetSidecarPath() const;
		void LoadCameras();
		void SaveCameras() const;

		void ApplyCurrentCamera();
		void FlushCurrentCameraStats();
		void FinishRun();
		void RestoreRunSettings();
		const char* CurrentModeName() const;
		const char* CurrentCullingName() const;
		const char* CurrentCompactionName() const;
		void WriteCSV();

	private:
		Ref<Scene> m_Scene;
		std::vector<BenchmarkCamera> m_Cameras;
		int m_SelectedCameraIndex = -1;

		SceneRenderer* m_ActiveSceneRenderer = nullptr; // non-owning, refreshed by EditorLayer
		FlyingCamera* m_LiveCamera = nullptr; // non-owning, see SetLiveCamera

		RunState m_RunState = RunState::Idle;
		uint32_t m_CurrentCameraIndex = 0;
		uint32_t m_FrameCounter = 0; // frames elapsed since the current camera was applied
		bool m_FrameCountsForSampling = false; // set by BeginFrame, read by EndFrame
		uint32_t m_WarmupFrames = 120; // user-editable UI value, never mutated by a run
		uint32_t m_EffectiveWarmupFrames = 0; // m_WarmupFrames clamped for the current run only
		uint32_t m_SampleFrames = 300;
		glm::uvec2 m_Resolution = { 2560u, 1440u };

		// docs/tasks/T7-meshlets.md Step 0: opt-in (default off, so a normal
		// CSV-only sweep gains no surprise disk writes) PNG capture of
		// GetFinalPassImage() per camera/submode, for the Culling Off vs GPU
		// screenshot diff (tools/screenshot-diff/diff.py). Hybrid runs only
		// -- see EndFrame()'s capture call.
		bool m_CaptureScreenshots = false;
		std::filesystem::path m_ScreenshotDirectory; // set by StartRun() when m_CaptureScreenshots

		FlyingCamera m_RunCamera; // built from the active BenchmarkCamera while running

		bool m_PreRunProfilerEnabled = false;
		bool m_PreRunIndirectSubmission = false;
		bool m_RunIndirectSubmission = false;
		// T6 step 4: Hybrid-only sweep state, parallel to m_RunIndirectSubmission
		// above (Forward's own sweep) -- see HybridCullingSubmode's comment.
		HybridCullingSubmode m_HybridCullingSubmode = HybridCullingSubmode::Off;
		bool m_PreRunGPUCulling = false;
		bool m_PreRunCompactMode = false;
		bool m_PreRunFreezeCullingView = false;
		// Non-owning; resolved once in StartRun() and reused for the run's
		// duration instead of re-casting m_ActiveSceneRenderer at every site.
		// Exactly one of these two is non-null for a Forward/Hybrid run (both
		// expose the same Direct/Indirect submission toggle); neither is set
		// for a PathTracer run.
		class ForwardSceneRenderer* m_ActiveForwardRenderer = nullptr;
		HybridDeferredSceneRenderer* m_ActiveHybridRenderer = nullptr;
		HybridDeferredSceneRenderer::RasterPath m_RequestedCompactRasterPath = HybridDeferredSceneRenderer::RasterPath::Invalid;
		bool m_RequestedDeferredShading = false;
		bool m_RequestedConeCulling = false;
		bool m_RequestedHZBOcclusion = false;
		double m_FrameDrawCallSum = 0.0, m_FrameMaskedDrawCallSum = 0.0;
		double m_FrameInstancesSubmittedSum = 0.0, m_FrameTrianglesSubmittedSum = 0.0;
		SceneRendererType m_RunRendererType = SceneRendererType::Forward;
		// Only meaningful when m_RunRendererType is PathTracer -- restored in
		// FinishRun(). See StartRun()'s comment on forcing denoised mode.
		bool m_PreRunDenoiserEnabled = false;

		std::unordered_map<std::string, PassAccumulator> m_PassAccumulators; // current camera only
		std::vector<float> m_FrameTotalMs; // current camera only
		std::vector<float> m_CpuFrameMs; // current camera only
		HybridDeferredSceneRenderer::EffectiveRenderConfiguration m_FirstSampleConfiguration{};
		VisibilityDemandAccumulator m_VisibilityDemand;
		bool m_ConfigurationChangedDuringSampling = false;
		bool m_RequestedPathHonored = true;

		std::vector<CSVRow> m_PendingRows; // across every camera this run, written out at the end
		std::filesystem::path m_LastWrittenCSVPath;
		std::filesystem::path m_OutputCSVOverride; // set for the run's duration by StartRun()'s argument
	};
}
