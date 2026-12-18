#include "pch.h"
#include "BenchmarkPanel.h"

#include "Asset/AssetManager.h"
#include "Asset/AssetMemoryDiagnostics.h"
#include "Core/Application.h"
#include "Core/Profiler.h"
#include "Renderer/Core/Renderer.h"
#include "ImGui/ImGuiUI.h"
#include "Renderer/Core/RendererContext.h"
#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/RHI/Device.h"
#include "Renderer/RHI/Swapchain.h"
#include "Renderer/SceneRenderer/PathTracer/PathTracerSceneRenderer.h"
#include "Renderer/SceneRenderer/Forward/ForwardSceneRenderer.h"
#include "Renderer/SceneRenderer/Hybrid/HybridDeferredSceneRenderer.h"
#include "Renderer/SceneRenderer/SceneRendererType.h"
#include "ScreenshotCapture.h"
#include "Utils/FileSystem.h"
#include "Utils/SerializationUtils.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <imgui/imgui.h>
#include <yaml-cpp/yaml.h>

namespace cerberus
{
	namespace
	{
		using RasterPath = HybridDeferredSceneRenderer::RasterPath;
		using GeometryShadingPath = HybridDeferredSceneRenderer::GeometryShadingPath;

		const char* RasterPathName(RasterPath path)
		{
			switch (path)
			{
			case RasterPath::Instance: return "Instance";
			case RasterPath::MeshletIndexed: return "MeshletIndexed";
			case RasterPath::MeshletMeshShader: return "MeshletMeshShader";
			default: return "";
			}
		}

		const char* ShadingPathName(GeometryShadingPath path)
		{
			switch (path)
			{
			case GeometryShadingPath::Forward: return "Forward";
			case GeometryShadingPath::Deferred: return "Deferred";
			default: return "None";
			}
		}

		std::string CSVText(const std::string& value)
		{
			std::string escaped = "\"";
			for (char ch : value)
			{
				if (ch == '"')
				{
					escaped += '"';
				}
				escaped += ch;
			}
			return escaped + '"';
		}

		const char* PresentModeToString(VkPresentModeKHR mode)
		{
			switch (mode)
			{
			case VK_PRESENT_MODE_IMMEDIATE_KHR: return "Immediate";
			case VK_PRESENT_MODE_MAILBOX_KHR: return "Mailbox";
			case VK_PRESENT_MODE_FIFO_KHR: return "Fifo";
			case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FifoRelaxed";
			default: return "Unknown";
			}
		}

		// Sums the named root-level CPU profiler scopes from the last fully
		// completed frame (same one-frame lag as GetLastFramePassTimings()).
		// LayerUpdate covers command-buffer recording (Scene/SceneRenderer
		// update+Render); FrameSubmit is the vkQueueSubmit call -- together,
		// "CPU record + submit" without the ImGui-build or Present/vsync-wait
		// time Timestep's whole-frame delta would also include.
		float SumCPUProfileScopes(std::span<const char* const> names)
		{
			float totalMs = 0.0f;
			for (const CPUProfileEntry& entry : Profiler::GetCPUEntries())
			{
				for (const char* name : names)
				{
					if (entry.Name == name)
					{
						totalMs += entry.Milliseconds;
						break;
					}
				}
			}
			return totalMs;
		}

		const char* PassTypeToString(RGPassType type)
		{
			switch (type)
			{
			case RGPassType::Graphics: return "Graphics";
			case RGPassType::Compute: return "Compute";
			case RGPassType::RayTracing: return "RayTracing";
			default: return "Unknown";
			}
		}

		// Sorts a copy of samples to derive mean/median/min/max/p95; empty input
		// yields all zeros rather than asserting, since a pass that was culled
		// for part of a run (e.g. no shadow-casting light from some camera) is
		// expected to have no samples for that camera.
		void ComputeStats(std::vector<float> samples, float& mean, float& median, float& minMs, float& maxMs, float& p95)
		{
			if (samples.empty())
			{
				mean = median = minMs = maxMs = p95 = 0.0f;
				return;
			}

			std::sort(samples.begin(), samples.end());
			minMs = samples.front();
			maxMs = samples.back();

			double sum = 0.0;
			for (float value : samples)
			{
				sum += value;
			}
			mean = static_cast<float>(sum / static_cast<double>(samples.size()));

			const size_t mid = samples.size() / 2;
			median = (samples.size() % 2 == 0)
				? (samples[mid - 1] + samples[mid]) * 0.5f
				: samples[mid];

			const size_t p95Index = std::min(samples.size() - 1,
				static_cast<size_t>(std::ceil(0.95 * static_cast<double>(samples.size()))) - 1);
			p95 = samples[p95Index];
		}

		// Walks up from the working directory looking for the repo root (the
		// folder containing .git), the same way FileSystem locates the engine
		// and project roots -- cheap (a handful of exists() checks), and only
		// called once per run, not per frame.
		std::filesystem::path FindRepoRoot()
		{
			std::filesystem::path search = FileSystem::GetProjectRoot().parent_path();
			for (uint32_t i = 0; i < 8; ++i)
			{
				if (std::filesystem::exists(search / ".git"))
				{
					return search;
				}
				if (!search.has_parent_path() || search.parent_path() == search)
				{
					break;
				}
				search = search.parent_path();
			}
			return FileSystem::GetProjectRoot().parent_path();
		}

		std::string ReadGitCommitHash(const std::filesystem::path& repoRoot)
		{
			std::ifstream headFile(repoRoot / ".git" / "HEAD");
			if (!headFile)
			{
				return "unknown";
			}

			std::string headContents;
			std::getline(headFile, headContents);

			const std::string refPrefix = "ref: ";
			if (headContents.rfind(refPrefix, 0) != 0)
			{
				return headContents.empty() ? "unknown" : headContents; // detached HEAD: already a hash
			}

			std::ifstream refFile(repoRoot / ".git" / headContents.substr(refPrefix.size()));
			if (!refFile)
			{
				return "unknown";
			}

			std::string hash;
			std::getline(refFile, hash);
			return hash.empty() ? "unknown" : hash;
		}
	}

	std::filesystem::path BenchmarkPanel::GetSidecarPath() const
	{
		if (!m_Scene)
		{
			return {};
		}

		const AssetMetadata& metadata = AssetManager::GetMetadata(m_Scene);
		const std::filesystem::path scenePath = FileSystem::ResolvePath(metadata.FilePath.string());
		std::filesystem::path sidecar = scenePath;
		sidecar.replace_extension(".benchmark.yaml");
		return sidecar;
	}

	void BenchmarkPanel::LoadCameras()
	{
		m_Cameras.clear();
		m_SelectedCameraIndex = -1;

		const std::filesystem::path sidecar = GetSidecarPath();
		if (sidecar.empty() || !std::filesystem::exists(sidecar))
		{
			return;
		}

		YAML::Node root;
		try
		{
			root = YAML::LoadFile(sidecar.string());
		}
		catch (const YAML::Exception& exception)
		{
			NV_CORE_ERROR("[BenchmarkPanel] Failed to parse {0}: {1}", sidecar.string(), exception.what());
			return;
		}

		const YAML::Node cameras = root["Cameras"];
		if (!cameras || !cameras.IsSequence())
		{
			return;
		}

		for (const YAML::Node& node : cameras)
		{
			BenchmarkCamera camera;
			camera.Name = node["Name"].as<std::string>("Camera");
			camera.Position = node["Position"].as<glm::vec3>(glm::vec3(0.0f));
			camera.Yaw = node["Yaw"].as<float>(-90.0f);
			camera.Pitch = node["Pitch"].as<float>(0.0f);
			camera.FOV = node["FOV"].as<float>(55.0f);
			camera.NearClip = node["Near"].as<float>(0.1f);
			camera.FarClip = node["Far"].as<float>(10000.0f);
			m_Cameras.push_back(camera);
		}
	}

	void BenchmarkPanel::SaveCameras() const
	{
		const std::filesystem::path sidecar = GetSidecarPath();
		if (sidecar.empty())
		{
			return;
		}

		YAML::Emitter out;
		out << YAML::BeginMap;
		out << YAML::Key << "Cameras" << YAML::Value << YAML::BeginSeq;
		for (const BenchmarkCamera& camera : m_Cameras)
		{
			out << YAML::BeginMap;
			out << YAML::Key << "Name" << YAML::Value << camera.Name;
			out << YAML::Key << "Position" << YAML::Value << camera.Position;
			out << YAML::Key << "Yaw" << YAML::Value << camera.Yaw;
			out << YAML::Key << "Pitch" << YAML::Value << camera.Pitch;
			out << YAML::Key << "FOV" << YAML::Value << camera.FOV;
			out << YAML::Key << "Near" << YAML::Value << camera.NearClip;
			out << YAML::Key << "Far" << YAML::Value << camera.FarClip;
			out << YAML::EndMap;
		}
		out << YAML::EndSeq;
		out << YAML::EndMap;

		std::ofstream fout(sidecar);
		fout << out.c_str();
	}

	void BenchmarkPanel::SetSceneContext(const Ref<Scene>& context)
	{
		Shutdown();
		m_Scene = context;
		LoadCameras();
	}

	void BenchmarkPanel::StartRun(std::filesystem::path outputCSVOverride)
	{
		if (!m_Scene || !m_ActiveSceneRenderer || m_Cameras.empty() || IsRunning())
		{
			return;
		}

		m_OutputCSVOverride = std::move(outputCSVOverride);
		m_RunRendererType = m_Scene->GetRendererType();
		// Timestamp results lag recording by a frame-in-flight slot. Drain old
		// camera/mode results during every warm-up, even with a tiny UI value.
		// Clamped into a run-scoped copy -- m_WarmupFrames is the user's own
		// UI value and must not be silently rewritten by this floor.
		m_EffectiveWarmupFrames = std::max(m_WarmupFrames, Renderer::GetRendererConfig().FramesInFlight + 1u);
		m_SampleFrames = std::max(m_SampleFrames, 1u);
		m_RunIndirectSubmission = false;
		m_HybridCullingSubmode = HybridCullingSubmode::Off;
		m_ActiveForwardRenderer = dynamic_cast<ForwardSceneRenderer*>(m_ActiveSceneRenderer);
		m_ActiveHybridRenderer = dynamic_cast<HybridDeferredSceneRenderer*>(m_ActiveSceneRenderer);
		if (m_ActiveForwardRenderer)
		{
			m_PreRunIndirectSubmission = m_ActiveForwardRenderer->UsesIndirectSubmission();
			m_ActiveForwardRenderer->SetIndirectSubmission(false);
			m_ActiveForwardRenderer->LockSubmissionForBenchmark(true);
		}
		else if (m_ActiveHybridRenderer)
		{
			m_PreRunIndirectSubmission = m_ActiveHybridRenderer->UsesIndirectSubmission();
			m_PreRunGPUCulling = m_ActiveHybridRenderer->UsesGPUCulling();
			m_PreRunCompactMode = m_ActiveHybridRenderer->UsesCompactMode();
			m_PreRunFreezeCullingView = m_ActiveHybridRenderer->IsCullingViewFrozen();
			m_RequestedDeferredShading = m_ActiveHybridRenderer->UsesDeferredShading();
			m_RequestedConeCulling = m_ActiveHybridRenderer->UsesConeCulling();
			m_RequestedHZBOcclusion = m_ActiveHybridRenderer->UsesHZBOcclusion();
			m_RequestedCompactRasterPath = RasterPath::Instance;
			if (m_ActiveHybridRenderer->UsesMeshletDraws())
			{
				m_RequestedCompactRasterPath = m_ActiveHybridRenderer->UsesMeshShaderRasterization()
					? RasterPath::MeshletMeshShader
					: RasterPath::MeshletIndexed;
			}

			m_ActiveHybridRenderer->SetIndirectSubmission(true);
			m_ActiveHybridRenderer->SetGPUCulling(false);
			m_ActiveHybridRenderer->SetCompactMode(false);
			// A frozen view left on from manual testing would cull every
			// benchmark camera against a stale frustum -- see
			// IsCullingViewFrozen's comment.
			m_ActiveHybridRenderer->SetFreezeCullingView(false);
			m_ActiveHybridRenderer->LockSubmissionForBenchmark(true);
			// CurrentModeName()'s "mode" column stays "Indirect" for every
			// Hybrid submode (see above); "culling"/"compaction" carry the
			// submode itself.
			m_RunIndirectSubmission = true;
		}

		// Force the fixed benchmark resolution now; EditorLayer's per-frame
		// viewport auto-size is gated off by IsRunning() for the duration, so
		// nothing overwrites this until the run ends and the gate reopens.
		m_ActiveSceneRenderer->SetViewportSize(m_Resolution.x, m_Resolution.y);

		m_PreRunProfilerEnabled = Profiler::IsEnabled();
		Profiler::SetEnabled(true);

		// Reference accumulation only converges on a still camera; a benchmark
		// run holds the camera still for its whole warm-up+sample window, so
		// without this a PathTracer run would silently measure an
		// ever-cheaper, not-yet-converged image rather than steady-state
		// denoised cost.
		if (m_RunRendererType == SceneRendererType::PathTracer)
		{
			if (auto* pathTracer = dynamic_cast<PathTracerSceneRenderer*>(m_ActiveSceneRenderer))
			{
				m_PreRunDenoiserEnabled = pathTracer->IsDenoiserEnabled();
				pathTracer->SetDenoiserEnabled(true);
			}
		}

		Swapchain::SetUncappedPresentModeOverride(true);
		if (const Ref<Swapchain> swapchain = Application::Get().GetWindow()->GetSwapchain())
		{
			swapchain->RecreateSwapchain();
		}

		// docs/tasks/T7-meshlets.md Step 0: one directory for every
		// screenshot this run captures, decided now (not per-capture) so
		// they land together regardless of how long the run takes.
		m_ScreenshotDirectory.clear();
		if (m_CaptureScreenshots && m_RunRendererType == SceneRendererType::Hybrid)
		{
			const std::time_t now = std::time(nullptr);
			std::tm localTime{};
			localtime_s(&localTime, &now);
			char timestamp[32];
			std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%d_%H%M%S", &localTime);
			const std::string sceneName = m_Scene
				? AssetManager::GetMetadata(m_Scene).FilePath.stem().string()
				: "UnknownScene";
			m_ScreenshotDirectory = FindRepoRoot() / "Benchmarks"
				/ (std::string(timestamp) + "_" + sceneName + "_screenshots");
		}

		m_PendingRows.clear();
		m_CurrentCameraIndex = 0;
		ApplyCurrentCamera();
		m_RunState = RunState::WarmingUp;
		m_FrameCounter = 0;
	}

	void BenchmarkPanel::ApplyCurrentCamera()
	{
		const BenchmarkCamera& saved = m_Cameras[m_CurrentCameraIndex];
		const float aspect = static_cast<float>(m_Resolution.x) / static_cast<float>(m_Resolution.y);
		m_RunCamera = FlyingCamera(saved.FOV, aspect, saved.NearClip, saved.FarClip);
		m_RunCamera.SetPose(saved.Position, saved.Yaw, saved.Pitch);

		m_PassAccumulators.clear();
		m_FrameTotalMs.clear();
		m_CpuFrameMs.clear();
		m_FrameDrawCallSum = m_FrameMaskedDrawCallSum = 0.0;
		m_FrameInstancesSubmittedSum = m_FrameTrianglesSubmittedSum = 0.0;

		m_FirstSampleConfiguration = {};
		m_VisibilityDemand = {};
		m_ConfigurationChangedDuringSampling = false;
		m_RequestedPathHonored = true;
	}

	const char* BenchmarkPanel::CurrentModeName() const
	{
		return (m_RunRendererType == SceneRendererType::Forward || m_RunRendererType == SceneRendererType::Hybrid)
			? (m_RunIndirectSubmission ? "Indirect" : "Direct") : "PathTracer";
	}

	const char* BenchmarkPanel::CurrentCullingName() const
	{
		if (m_RunRendererType != SceneRendererType::Hybrid)
		{
			return "";
		}
		return m_HybridCullingSubmode == HybridCullingSubmode::Off ? "Off" : "GPU";
	}

	const char* BenchmarkPanel::CurrentCompactionName() const
	{
		if (m_RunRendererType != SceneRendererType::Hybrid)
		{
			return "";
		}
		switch (m_HybridCullingSubmode)
		{
		case HybridCullingSubmode::ZeroInstance: return "ZeroInstance";
		case HybridCullingSubmode::Compact: return "Compact";
		default: return "";
		}
	}

	const FlyingCamera* BenchmarkPanel::BeginFrame()
	{
		if (m_RunState == RunState::Idle)
		{
			return nullptr;
		}

		m_FrameCountsForSampling = false;
		if (m_RunState == RunState::WarmingUp)
		{
			++m_FrameCounter;
			if (m_FrameCounter >= m_EffectiveWarmupFrames)
			{
				m_RunState = RunState::Sampling;
				m_FrameCounter = 0;
			}
		}
		else
		{
			m_FrameCountsForSampling = true;
		}

		return &m_RunCamera;
	}

	void BenchmarkPanel::VisibilityDemandAccumulator::Accumulate(const HybridDeferredSceneRenderer::VisibilityDemandSnapshot& demand)
	{
		if (!demand.Valid)
		{
			return;
		}

		OverflowFlags |= demand.OverflowFlags;
		PeakFrustumCandidates = std::max(PeakFrustumCandidates, demand.FrustumCandidates);
		PeakRequested = std::max(PeakRequested, demand.TotalRequested);
		MinimumAccepted = ValidSamples == 0 ? demand.TotalAccepted : std::min(MinimumAccepted, demand.TotalAccepted);
		// Bucket peaks can occur on different frames.
		PeakDropped = std::max(PeakDropped, demand.TotalDropped);
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			PeakDroppedByBucket[bucket] = std::max(PeakDroppedByBucket[bucket], demand.MainViewBuckets[bucket].Dropped());
		}

		LastCulledByFrustum = demand.CulledByFrustum;
		LastCulledByCone = demand.CulledByCone;
		LastInitiallyOccludedByHZB = demand.InitiallyOccludedByHZB;
		++ValidSamples;
	}

	void BenchmarkPanel::EndFrame(SceneRenderer& sceneRenderer)
	{
		if (!m_FrameCountsForSampling)
		{
			return;
		}

		if (m_ActiveHybridRenderer)
		{
			const auto& configuration = m_ActiveHybridRenderer->GetCompletedRenderConfiguration();

			if (configuration.Rasterization == HybridDeferredSceneRenderer::RasterPath::Invalid)
			{
				return;
			}

			if (m_FirstSampleConfiguration.Rasterization == HybridDeferredSceneRenderer::RasterPath::Invalid)
			{
				m_FirstSampleConfiguration = configuration;
			}
			else if (configuration != m_FirstSampleConfiguration)
			{
				m_ConfigurationChangedDuringSampling = true;
			}

			const auto requestedRasterPath = m_HybridCullingSubmode == HybridCullingSubmode::Compact
				? m_RequestedCompactRasterPath
				: HybridDeferredSceneRenderer::RasterPath::Instance;
			if (configuration.Rasterization != requestedRasterPath)
			{
				m_RequestedPathHonored = false;
			}

			if (configuration.Rasterization == RasterPath::MeshletIndexed || configuration.Rasterization == RasterPath::MeshletMeshShader)
			{
				m_VisibilityDemand.Accumulate(m_ActiveHybridRenderer->GetVisibilityDemandSnapshot());
			}
		}

		// FrameTotal is derived as the sum of this frame's named passes rather
		// than a second, separate CommandBuffer query -- it is exactly the
		// total the per-pass breakdown below already accounts for, and keeps
		// this panel's only timing dependency GetLastFramePassTimings(). One
		// call, reused for both, since a second call would clear and rebuild
		// the graph's shared timing cache for no benefit.
		float frameTotalMs = 0.0f;
		for (const RGPassTiming& timing : sceneRenderer.GetLastFramePassTimings())
		{
			// Reserve on first sight of a pass name only -- not a per-frame
			// allocation; every later frame for this camera just push_backs
			// into an already-sized vector.
			const std::string passName(timing.Name);
			auto [it, inserted] = m_PassAccumulators.try_emplace(passName);
			if (inserted)
			{
				it->second.Type = timing.Type;
				it->second.GpuTimesMs.reserve(m_SampleFrames);
			}
			it->second.GpuTimesMs.push_back(timing.GPUTimeMs);
			it->second.DrawCallSum += timing.DrawCallCount;
			it->second.MaskedDrawCallSum += timing.MaskedDrawCallCount;
			it->second.InstancesSubmittedSum += timing.InstancesSubmitted;
			it->second.TrianglesSubmittedSum += timing.TrianglesSubmitted;
			m_FrameDrawCallSum += timing.DrawCallCount;
			m_FrameMaskedDrawCallSum += timing.MaskedDrawCallCount;
			m_FrameInstancesSubmittedSum += timing.InstancesSubmitted;
			m_FrameTrianglesSubmittedSum += timing.TrianglesSubmitted;
			frameTotalMs += timing.GPUTimeMs;
		}

		if (m_FrameTotalMs.capacity() == 0)
		{
			m_FrameTotalMs.reserve(m_SampleFrames);
		}
		m_FrameTotalMs.push_back(frameTotalMs);

		if (m_CpuFrameMs.capacity() == 0)
		{
			m_CpuFrameMs.reserve(m_SampleFrames);
		}
		static constexpr const char* kCpuRecordSubmitScopes[] = { "LayerUpdate", "FrameSubmit" };
		m_CpuFrameMs.push_back(SumCPUProfileScopes(kCpuRecordSubmitScopes));

		++m_FrameCounter;
		if (m_FrameCounter < m_SampleFrames)
		{
			return;
		}

		FlushCurrentCameraStats();

		// docs/tasks/T7-meshlets.md Step 0: capture this camera/submode's
		// final image now, before the mode switch below changes what
		// sceneRenderer will render next frame -- see m_ScreenshotDirectory's
		// comment in StartRun().
		if (!m_ScreenshotDirectory.empty() && m_RunRendererType == SceneRendererType::Hybrid)
		{
			const std::string fileName = m_Cameras[m_CurrentCameraIndex].Name + "_" + CurrentCullingName()
				+ (m_HybridCullingSubmode == HybridCullingSubmode::Off ? "" : std::string("-") + CurrentCompactionName()) + ".png";
			CaptureFinalImageToPNG(sceneRenderer, m_ScreenshotDirectory / fileName);
		}

		if (m_RunRendererType == SceneRendererType::Forward)
		{
			if (!m_RunIndirectSubmission)
			{
				m_RunIndirectSubmission = true;
			}
			else
			{
				m_RunIndirectSubmission = false;
				++m_CurrentCameraIndex;
			}
		}
		else if (m_RunRendererType == SceneRendererType::Hybrid)
		{
			// T6 step 4: Off -> GPU-ZeroInstance -> GPU-Compact, then the next
			// camera (see HybridCullingSubmode's comment; m_RunIndirectSubmission
			// stays true throughout, set once in StartRun).
			if (m_HybridCullingSubmode == HybridCullingSubmode::Off)
			{
				m_HybridCullingSubmode = HybridCullingSubmode::ZeroInstance;
			}
			else if (m_HybridCullingSubmode == HybridCullingSubmode::ZeroInstance)
			{
				m_HybridCullingSubmode = HybridCullingSubmode::Compact;
			}
			else
			{
				m_HybridCullingSubmode = HybridCullingSubmode::Off;
				++m_CurrentCameraIndex;
			}
		}
		else
		{
			++m_CurrentCameraIndex;
		}
		if (m_CurrentCameraIndex >= m_Cameras.size())
		{
			FinishRun();
			return;
		}

		if (m_ActiveForwardRenderer)
		{
			m_ActiveForwardRenderer->SetIndirectSubmission(m_RunIndirectSubmission);
		}
		else if (m_ActiveHybridRenderer)
		{
			m_ActiveHybridRenderer->SetGPUCulling(m_HybridCullingSubmode != HybridCullingSubmode::Off);
			m_ActiveHybridRenderer->SetCompactMode(m_HybridCullingSubmode == HybridCullingSubmode::Compact);
		}
		ApplyCurrentCamera();
		m_RunState = RunState::WarmingUp;
		m_FrameCounter = 0;
	}

	void BenchmarkPanel::FlushCurrentCameraStats()
	{
		const std::string& cameraName = m_Cameras[m_CurrentCameraIndex].Name;

		auto appendRow = [&](const std::string& passName, const char* typeName, std::vector<float> samples,
			bool hasDrawCounts, double draws, double maskedDraws, double instancesSubmitted, double trianglesSubmitted)
		{
			CSVRow row;
			row.Camera = cameraName;
			row.Mode = CurrentModeName();
			if (m_ActiveHybridRenderer)
			{
				row.FirstSampleConfiguration = m_FirstSampleConfiguration;
				row.ConfigurationChangedDuringSampling = m_ConfigurationChangedDuringSampling;
				row.RequestedPathHonored = m_RequestedPathHonored;
				row.VisibilityDemand = m_VisibilityDemand;
				row.HasCompleteVisibilityDemand = m_VisibilityDemand.ValidSamples > 0 && m_VisibilityDemand.ValidSamples == m_FrameCounter;
			}
			row.Pass = passName;
			row.Type = typeName;
			row.Samples = static_cast<uint32_t>(samples.size());
			row.SceneInstances = m_ActiveSceneRenderer->GetMeshInstanceCount();
			row.SceneTriangles = m_ActiveSceneRenderer->GetTotalTriangleCount();
			row.HasDrawCounts = hasDrawCounts;
			if (hasDrawCounts && row.Samples > 0)
			{
				row.DrawCalls = draws / row.Samples;
				row.MaskedDrawCalls = maskedDraws / row.Samples;
				row.DefaultDrawCalls = row.DrawCalls - row.MaskedDrawCalls;
				row.SubmittedInstances = instancesSubmitted / row.Samples;
				row.SubmittedTriangles = trianglesSubmitted / row.Samples;
			}
			ComputeStats(std::move(samples), row.MeanMs, row.MedianMs, row.MinMs, row.MaxMs, row.P95Ms);
			m_PendingRows.push_back(std::move(row));
		};

		for (auto& [passName, accumulator] : m_PassAccumulators)
		{
			appendRow(passName, PassTypeToString(accumulator.Type), accumulator.GpuTimesMs,
				true, accumulator.DrawCallSum, accumulator.MaskedDrawCallSum,
				accumulator.InstancesSubmittedSum, accumulator.TrianglesSubmittedSum);
		}

		appendRow("FrameTotal", "Frame", m_FrameTotalMs, true, m_FrameDrawCallSum, m_FrameMaskedDrawCallSum,
			m_FrameInstancesSubmittedSum, m_FrameTrianglesSubmittedSum);
		appendRow("CPUFrameTime", "CPU", m_CpuFrameMs, false, 0.0, 0.0, 0.0, 0.0);
	}

	void BenchmarkPanel::RestoreRunSettings()
	{
		Profiler::SetEnabled(m_PreRunProfilerEnabled);
		if (m_ActiveForwardRenderer)
		{
			m_ActiveForwardRenderer->SetIndirectSubmission(m_PreRunIndirectSubmission);
			m_ActiveForwardRenderer->LockSubmissionForBenchmark(false);
		}
		else if (m_ActiveHybridRenderer)
		{
			m_ActiveHybridRenderer->SetIndirectSubmission(m_PreRunIndirectSubmission);
			m_ActiveHybridRenderer->SetGPUCulling(m_PreRunGPUCulling);
			m_ActiveHybridRenderer->SetCompactMode(m_PreRunCompactMode);
			m_ActiveHybridRenderer->SetFreezeCullingView(m_PreRunFreezeCullingView);
			m_ActiveHybridRenderer->LockSubmissionForBenchmark(false);
		}
		m_ActiveForwardRenderer = nullptr;
		m_ActiveHybridRenderer = nullptr;

		if (m_RunRendererType == SceneRendererType::PathTracer)
		{
			if (auto* pathTracer = dynamic_cast<PathTracerSceneRenderer*>(m_ActiveSceneRenderer))
			{
				pathTracer->SetDenoiserEnabled(m_PreRunDenoiserEnabled);
			}
		}

		Swapchain::SetUncappedPresentModeOverride(false);
		if (const Ref<Swapchain> swapchain = Application::Get().GetWindow()->GetSwapchain())
		{
			swapchain->RecreateSwapchain();
		}

		m_RunState = RunState::Idle;
		m_FrameCounter = 0;
		m_FrameCountsForSampling = false;
		m_OutputCSVOverride.clear();
	}

	void BenchmarkPanel::Shutdown()
	{
		if (IsRunning())
		{
			RestoreRunSettings();
		}
	}

	void BenchmarkPanel::FinishRun()
	{
		// Metadata must describe the capture, before restoring presentation/mode.
		WriteCSV();
		RestoreRunSettings();
	}

	void BenchmarkPanel::WriteCSV()
	{
		const std::filesystem::path repoRoot = FindRepoRoot();

		const std::time_t now = std::time(nullptr);
		std::tm localTime{};
		localtime_s(&localTime, &now);
		char timestamp[32];
		std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%d_%H%M%S", &localTime);
		char isoDate[32];
		std::strftime(isoDate, sizeof(isoDate), "%Y-%m-%d %H:%M:%S", &localTime);

		const std::string sceneName = m_Scene
			? AssetManager::GetMetadata(m_Scene).FilePath.stem().string()
			: "UnknownScene";
		const std::string rendererName = std::string(SceneRendererTypeToString(m_RunRendererType));

		// --benchmark <scene> <out.csv> supplies an explicit destination; the
		// in-editor "Run benchmark" button leaves it empty and gets the usual
		// timestamped path under the repo's Benchmarks directory instead.
		std::filesystem::path csvPath = m_OutputCSVOverride;
		if (csvPath.empty())
		{
			const std::filesystem::path benchmarksDir = repoRoot / "Benchmarks";
			FileSystem::CreateDirectory(benchmarksDir);
			csvPath = benchmarksDir / (std::string(timestamp) + "_" + sceneName + "_" + rendererName + ".csv");
		}
		else if (csvPath.has_parent_path())
		{
			FileSystem::CreateDirectory(csvPath.parent_path());
		}

		std::ofstream out(csvPath, std::ios::out | std::ios::trunc);
		if (!out)
		{
			NV_CORE_ERROR("[BenchmarkPanel] Failed to open {0} for writing", csvPath.string());
			return;
		}

		VkPhysicalDeviceProperties deviceProperties{};
		vkGetPhysicalDeviceProperties(RendererContext::GetCurrentDevice()->GetVulkanPhysicalDevice(), &deviceProperties);

		// Read fresh rather than cached: this runs before RestoreRunSettings()
		// reverts presentation, but a run-start snapshot could still go stale
		// if the swapchain is recreated again mid-run (resize, monitor change).
		const Ref<Swapchain> swapchain = Application::Get().GetWindow()->GetSwapchain();
		const VkPresentModeKHR presentMode = swapchain ? swapchain->GetPresentMode() : VK_PRESENT_MODE_FIFO_KHR;

		uint64_t totalTriangleCount = 0;
		uint32_t meshInstanceCount = 0;
		if (m_ActiveSceneRenderer)
		{
			totalTriangleCount = m_ActiveSceneRenderer->GetTotalTriangleCount();
			meshInstanceCount = m_ActiveSceneRenderer->GetMeshInstanceCount();
		}

		out << "# date: " << isoDate << "\n";
		out << "# scene: " << sceneName << "\n";
		out << "# renderer: " << rendererName << "\n";
		if (m_RunRendererType == SceneRendererType::PathTracer)
		{
			out << "# path_tracer_mode: denoised\n";
		}
		out << "# resolution: " << m_Resolution.x << "x" << m_Resolution.y << "\n";
		out << "# total_triangle_count: " << totalTriangleCount << "\n";
		const bool triangleCountersWrapPossible = totalTriangleCount > std::numeric_limits<uint32_t>::max();
		out << "# triangle_counters_wrap_possible: " << (triangleCountersWrapPossible ? "true" : "false") << "\n";
		out << "# mesh_instance_count: " << meshInstanceCount << "\n";
		out << "# gpu: " << deviceProperties.deviceName << "\n";
		out << "# vulkan_api_version: "
			<< VK_API_VERSION_MAJOR(deviceProperties.apiVersion) << "."
			<< VK_API_VERSION_MINOR(deviceProperties.apiVersion) << "."
			<< VK_API_VERSION_PATCH(deviceProperties.apiVersion) << "\n";
		out << "# gpu_driver_version_raw: " << deviceProperties.driverVersion << "\n";
		out << "# present_mode: " << PresentModeToString(presentMode) << "\n";
#if defined(NV_DEBUG)
		out << "# build_configuration: Debug\n";
#else
		out << "# build_configuration: Release\n";
#endif
		out << "# git_commit: " << ReadGitCommitHash(repoRoot) << "\n";
		out << "# warmup_frames: " << m_EffectiveWarmupFrames << "\n";
		out << "# sample_frames: " << m_SampleFrames << "\n";

		// Memory section: VMA-wide allocator totals plus this scene's
		// GeometryPool/texture-registry occupancy, all read right before
		// RestoreRunSettings() starts tearing the run's state back down.
		const GPUMemoryStats vmaStats = ResourceAllocator::GetStats();
		out << "# vma_used_bytes: " << vmaStats.Used << "\n";
		out << "# vma_free_bytes: " << vmaStats.Free << "\n";
		if (m_ActiveSceneRenderer)
		{
			const GeometryPool::Stats poolStats = m_ActiveSceneRenderer->GetGeometryPoolStats();
			out << "# geometry_pool_vertex_used_bytes: " << poolStats.UsedVertexBytes << "\n";
			out << "# geometry_pool_vertex_capacity_bytes: " << poolStats.CapacityVertexBytes << "\n";
			out << "# geometry_pool_index_used_bytes: " << poolStats.UsedIndexBytes << "\n";
			out << "# geometry_pool_index_capacity_bytes: " << poolStats.CapacityIndexBytes << "\n";
			out << "# geometry_pool_meshlet_used_bytes: " << poolStats.UsedMeshletBytes << "\n";
			out << "# geometry_pool_meshlet_capacity_bytes: " << poolStats.CapacityMeshletBytes << "\n";
			if (m_ActiveHybridRenderer)
			{
				out << "# geometry_pool_meshlet_vertex_reference_used_bytes: " << poolStats.UsedMeshletVertexReferenceBytes << "\n";
				out << "# geometry_pool_meshlet_vertex_reference_capacity_bytes: " << poolStats.CapacityMeshletVertexReferenceBytes << "\n";
				out << "# geometry_pool_meshlet_local_triangle_used_bytes: " << poolStats.UsedMeshletLocalTriangleBytes << "\n";
				out << "# geometry_pool_meshlet_local_triangle_capacity_bytes: " << poolStats.CapacityMeshletLocalTriangleBytes << "\n";
			}
			out << "# texture_registry_used: " << m_ActiveSceneRenderer->GetTextureRegistryUsedCount() << "\n";
			out << "# texture_registry_capacity: " << m_ActiveSceneRenderer->GetTextureRegistryCapacity() << "\n";
			const GlobalTextureRegistry::Diagnostics textureDiagnostics = m_ActiveSceneRenderer->GetTextureRegistryDiagnostics();
			AssetMemoryDiagnostics::WriteBenchmarkHeader(out, &textureDiagnostics);
		}
		else
		{
			AssetMemoryDiagnostics::WriteBenchmarkHeader(out, nullptr);
		}
		if (m_ActiveHybridRenderer)
		{
			const bool configurationChanged = std::any_of(m_PendingRows.begin(), m_PendingRows.end(),
				[](const CSVRow& row) { return row.ConfigurationChangedDuringSampling; });
			out << "# requested_compact_raster_path: " << RasterPathName(m_RequestedCompactRasterPath) << "\n";
			out << "# requested_shading: " << (m_RequestedDeferredShading ? "Deferred" : "Forward") << "\n";
			out << "# requested_cone_culling: " << (m_RequestedConeCulling ? "On" : "Off") << "\n";
			out << "# requested_hzb_occlusion: " << (m_RequestedHZBOcclusion ? "On" : "Off") << "\n";
			out << "# path_changed_during_sampling: " << configurationChanged << "\n";

			const auto device = RendererContext::GetCurrentDevice();
			const uint32_t maxMeshWorkGroups = device->SupportsMeshShaders() ? device->GetMeshShaderProperties().maxMeshWorkGroupTotalCount : 0u;
			out << "# max_mesh_work_group_total_count: " << maxMeshWorkGroups << "\n";

			const auto visibility = m_ActiveHybridRenderer->GetVisibilityMemoryStats();
			if (visibility.Valid)
			{
				out << "# visibility_payload_bytes: " << visibility.PayloadBytes << "\n";
				out << "# planned_visible_slots: " << visibility.PlannedVisibleSlots << "\n";
				out << "# planned_retest_work_items: " << visibility.PlannedRetestWorkItems << "\n";
				for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
				{
					out << "# planned_bucket_slots_b" << bucket << ": " << visibility.PlannedBucketSlots[bucket] << "\n";
				}
			}

			const HybridDeferredSceneRenderer::GBufferMemoryStats gBufferStats = m_ActiveHybridRenderer->GetGBufferMemoryStats();
			out << "# visibility_buffer_bytes: " << gBufferStats.VisibilityBufferBytes << "\n";
			out << "# gbuffer_albedo_bytes: " << gBufferStats.GBufferAlbedoBytes << "\n";
			out << "# gbuffer_normal_bytes: " << gBufferStats.GBufferNormalBytes << "\n";
			out << "# gbuffer_roughness_metalness_bytes: " << gBufferStats.GBufferRoughnessMetalnessBytes << "\n";
		}

		out << "# schema_version: 8\n";
		out << "# schema_8_changes: effective Hybrid configuration, raster path, HZB, window flags, visibility demand, overflow, pool memory, budgets and triangle counter wrap risk\n";
		out << "# visibility_memory_semantics: last completed meshlet slot at run end. Payload covers allocated draw args, visible meshlets and work items across views. Planned slots are per view, retest is main view only. Missing values are unavailable\n";
		out << "# visibility_demand_semantics: repeated per camera/submode. Empty for instance rendering, mixed configurations or incomplete readbacks. Empty means unavailable\n";
		out << "# overflow_flags_semantics: bitwise OR across all samples, views and phases. Bit 0 = retest overflow, bit 1 = visible overflow. Retest overflow can hide demand\n";
		out << "# meshlet_demand_semantics: main view, initial plus retest. Requested peak, accepted minimum and dropped peak are independent extrema of per-frame totals\n";
		out << "# meshlets_dropped_peak_semantics: maximum per-frame requested minus accepted. Independent bucket peaks in opaque, opaque two-sided, masked, masked two-sided order\n";
		out << "# frustum_candidates_peak_semantics: maximum main-view candidate meshlets after instance frustum culling\n";
		out << "# meshlets_culled_by_hzb_semantics: initial main-view HZB rejects in the last sample, including meshlets later accepted by retest\n";
		out << "# requested_path_honored_semantics: 1 if every sample used the requested raster path (Instance for Off and ZeroInstance, requested_compact_raster_path for Compact)\n";
		out << "# path_changed_during_sampling_semantics: 1 if any effective setting changed within the window. Exclude mixed windows from comparisons. Header covers all windows\n";
		out << "# hzb_occlusion_semantics: initial meshlet path occlusion with valid history, empty for instance rendering\n";
		out << "# draw_calls_semantics: mean CPU API submissions per sampled frame; indirect batches count once\n";
		out << "# scene_counts_semantics: scene instances and triangles, not per-pass submitted totals\n";
		out << "# submitted_semantics: mean recorded geometry counts per pass. With Hybrid GPU culling, submitted_triangles counts whole instances passing InstanceCull before meshlet rejection and capacity limits. FrameTotal sums passes and can count geometry repeatedly\n";
		out << "# triangle_counters_wrap_semantics: true when the scene total exceeds UINT32_MAX. Per-view instance triangle counts may wrap. This flag is independent of visibility overflow and does not detect actual wrap\n";
		out << "# cpu_frame_semantics: CPU time recording and submitting command buffers (Profiler's LayerUpdate+FrameSubmit scopes), excludes ImGui build and Present/vsync wait\n";
		out << "# culling_semantics: Off (T4 CPU args) or GPU (InstanceCull frustum culling); empty for Forward/PathTracer rows\n";
		out << "# compaction_semantics: ZeroInstance or Compact when GPU culling is active\n";
		out << "# granularity_semantics: Instance or Meshlet for every Hybrid submode\n";
		out << "# cone_culling_semantics: only meaningful when granularity=Meshlet -- On or Off; empty otherwise\n";
		out << "# meshlets_culled_by_frustum/_cone_semantics: last main-view readback summed over buckets for stable meshlet windows, empty for mixed windows\n";
		out << "# shading_semantics: Forward, Deferred or None for Hybrid geometry, empty for other renderers\n";
		out.imbue(std::locale::classic());
		out << std::setprecision(9);
		out << "camera,pass,type,mean_ms,median_ms,min_ms,max_ms,p95_ms,samples,mode,draw_calls,default_draw_calls,masked_draw_calls,scene_instances,scene_triangles,submitted_instances,submitted_triangles,culling,compaction,granularity,cone_culling,meshlets_culled_by_frustum,meshlets_culled_by_cone,shading"
			<< ",raster_path,hzb_occlusion,requested_path_honored,path_changed_during_sampling"
			<< ",overflow_flags,meshlets_requested_peak,meshlets_accepted_min,meshlets_dropped_peak";
		for (uint32_t bucket = 0; bucket < RasterBucketCount; ++bucket)
		{
			out << ",meshlets_dropped_peak_b" << bucket;
		}
		out << ",frustum_candidates_peak,meshlets_culled_by_hzb\n";

		for (const CSVRow& row : m_PendingRows)
		{
			out << CSVText(row.Camera) << "," << CSVText(row.Pass) << "," << row.Type << ","
				<< row.MeanMs << "," << row.MedianMs << "," << row.MinMs << ","
				<< row.MaxMs << "," << row.P95Ms << "," << row.Samples << "," << row.Mode << ",";
			if (row.HasDrawCounts)
			{
				out << row.DrawCalls << "," << row.DefaultDrawCalls << "," << row.MaskedDrawCalls;
			}
			else
			{
				out << ",,";
			}
			out << "," << row.SceneInstances << "," << row.SceneTriangles << ",";
			if (row.HasDrawCounts)
			{
				out << row.SubmittedInstances << "," << row.SubmittedTriangles;
			}
			else
			{
				out << ",";
			}

			const auto& configuration = row.FirstSampleConfiguration;
			const bool hybrid = configuration.Rasterization != RasterPath::Invalid;
			const bool meshlets = hybrid && configuration.Rasterization != RasterPath::Instance;
			const char* culling = "";
			const char* compaction = "";
			const char* granularity = "";
			if (hybrid)
			{
				culling = configuration.GPUCullingEnabled ? "GPU" : "Off";
				granularity = meshlets ? "Meshlet" : "Instance";
				if (configuration.GPUCullingEnabled)
				{
					compaction = configuration.CompactModeEnabled ? "Compact" : "ZeroInstance";
				}
			}
			out << "," << culling << "," << compaction << "," << granularity << ",";
			if (meshlets)
			{
				out << (configuration.ConeCullingEnabled ? "On" : "Off");
			}
			if (row.ConfigurationChangedDuringSampling || (meshlets && !row.HasCompleteVisibilityDemand))
			{
				out << ",,";
			}
			else
			{
				out << "," << row.VisibilityDemand.LastCulledByFrustum << "," << row.VisibilityDemand.LastCulledByCone;
			}
			out << "," << (hybrid ? ShadingPathName(configuration.Shading) : "")
				<< "," << RasterPathName(configuration.Rasterization) << ",";
			if (meshlets)
			{
				out << (configuration.HZBOcclusionEnabled ? "On" : "Off");
			}
			if (hybrid)
			{
				out << "," << row.RequestedPathHonored << "," << row.ConfigurationChangedDuringSampling;
			}
			else
			{
				out << ",,";
			}
			const bool hasDemand = meshlets && row.HasCompleteVisibilityDemand && !row.ConfigurationChangedDuringSampling;
			const auto writeDemandField = [&out, hasDemand](uint64_t value)
			{
				out << ",";
				if (hasDemand)
				{
					out << value;
				}
			};
			const auto& demand = row.VisibilityDemand;
			writeDemandField(demand.OverflowFlags);
			writeDemandField(demand.PeakRequested);
			writeDemandField(demand.MinimumAccepted);
			writeDemandField(demand.PeakDropped);
			for (uint64_t dropped : demand.PeakDroppedByBucket)
			{
				writeDemandField(dropped);
			}
			writeDemandField(demand.PeakFrustumCandidates);
			writeDemandField(demand.LastInitiallyOccludedByHZB);
			out << "\n";
		}

		NV_CORE_INFO("[BenchmarkPanel] Wrote {0}", csvPath.string());
		m_LastWrittenCSVPath = csvPath;
	}

	void BenchmarkPanel::OnImGuiRender(bool& isOpen)
	{
		if (!ImGui::Begin("Benchmark", &isOpen))
		{
			ImGui::End();
			return;
		}

		if (!m_Scene)
		{
			ImGui::TextUnformatted("No scene loaded.");
			ImGui::End();
			return;
		}

		if (IsRunning())
		{
			const char* stateName = m_RunState == RunState::WarmingUp ? "Warming up" : "Sampling";
			const uint32_t total = m_RunState == RunState::WarmingUp ? m_EffectiveWarmupFrames : m_SampleFrames;
			ImGui::Text("Running: camera %u/%zu (%s %u/%u)",
				m_CurrentCameraIndex + 1, m_Cameras.size(), stateName, m_FrameCounter, total);
			ImGui::Text("Mode: %s", CurrentModeName());
			if (m_RunRendererType == SceneRendererType::Hybrid)
			{
				ImGui::Text("Culling: %s %s", CurrentCullingName(), CurrentCompactionName());
			}
			ImGui::TextDisabled("Resolution forced to %ux%u; viewport resumes when the run ends.",
				m_Resolution.x, m_Resolution.y);
			if (ImGui::Button("Cancel benchmark"))
			{
				Shutdown();
			}
			ImGui::End();
			return;
		}

		if (!m_LastWrittenCSVPath.empty())
		{
			ImGui::TextWrapped("Last run: %s", m_LastWrittenCSVPath.string().c_str());
		}

		ImGui::Separator();
		ImGui::TextUnformatted("Benchmark cameras");

		for (int i = 0; i < static_cast<int>(m_Cameras.size()); ++i)
		{
			ImGui::PushID(i);
			const bool selected = (m_SelectedCameraIndex == i);
			if (ImGui::Selectable(m_Cameras[i].Name.c_str(), selected))
			{
				m_SelectedCameraIndex = i;
			}
			// Selectable defaults to filling the rest of the row, which would
			// otherwise sit on top of (and swallow clicks meant for) the Go
			// to/Delete buttons placed on the same line below -- this imgui
			// version (1.84) has no AllowOverlap Selectable flag, so the
			// explicit call is required instead.
			ImGui::SetItemAllowOverlap();

			ImGui::SameLine(ImGui::GetWindowWidth() - 110.0f);
			if (ImGui::SmallButton("Go to") && m_LiveCamera)
			{
				m_LiveCamera->SetPose(m_Cameras[i].Position, m_Cameras[i].Yaw, m_Cameras[i].Pitch);
			}
			ImGui::SameLine();
			if (ImGui::SmallButton("Delete"))
			{
				m_Cameras.erase(m_Cameras.begin() + i);
				if (m_SelectedCameraIndex == i)
				{
					m_SelectedCameraIndex = -1;
				}
				SaveCameras();
				ImGui::PopID();
				break;
			}
			ImGui::PopID();
		}

		if (ImGui::Button("Save current camera as benchmark camera") && m_LiveCamera)
		{
			BenchmarkCamera camera;
			camera.Name = "Camera " + std::to_string(m_Cameras.size() + 1);
			camera.Position = m_LiveCamera->GetPosition();
			camera.Yaw = m_LiveCamera->GetYaw();
			camera.Pitch = m_LiveCamera->GetPitch();
			camera.FOV = m_LiveCamera->GetFOV();
			camera.NearClip = m_LiveCamera->GetNearPlane();
			camera.FarClip = m_LiveCamera->GetFarPlane();
			m_Cameras.push_back(camera);
			SaveCameras();
		}

		ImGui::Separator();
		ImGui::TextUnformatted("Render resolution (reference only -- independent of the editor viewport)");
		{
			static const char* presetLabels[] = { "1080p", "1440p", "4K", "Custom" };
			static const glm::uvec2 presetResolutions[] = { { 1920u, 1080u }, { 2560u, 1440u }, { 3840u, 2160u } };
			int presetIndex = 3;
			for (int p = 0; p < 3; ++p)
			{
				if (m_Resolution == presetResolutions[p])
				{
					presetIndex = p;
					break;
				}
			}
			if (ImGui::Combo("Preset", &presetIndex, presetLabels, 4) && presetIndex < 3)
			{
				m_Resolution = presetResolutions[presetIndex];
			}
		}
		ImGui::InputScalar("Width", ImGuiDataType_U32, &m_Resolution.x);
		ImGui::InputScalar("Height", ImGuiDataType_U32, &m_Resolution.y);
		m_Resolution.x = glm::max(m_Resolution.x, 1u);
		m_Resolution.y = glm::max(m_Resolution.y, 1u);

		ImGui::Separator();
		ImGui::InputScalar("Warm-up frames", ImGuiDataType_U32, &m_WarmupFrames);
		ImGui::InputScalar("Sample frames", ImGuiDataType_U32, &m_SampleFrames);
		m_SampleFrames = std::max(m_SampleFrames, 1u);
		if (m_Scene->GetRendererType() == SceneRendererType::Forward)
		{
			ImGui::TextUnformatted("Each camera: Direct, then Indirect (separate warm-up for each).");
		}
		else if (m_Scene->GetRendererType() == SceneRendererType::Hybrid)
		{
			ImGui::TextUnformatted("Each camera: Off, GPU-ZeroInstance, then GPU-Compact (separate warm-up for each).");
		}

		if (m_Scene->GetRendererType() == SceneRendererType::Hybrid)
		{
			// docs/tasks/T7-meshlets.md Step 0: PNG per camera/submode under
			// Benchmarks/<...>_screenshots/, for the Culling Off vs GPU
			// screenshot diff (tools/screenshot-diff/diff.py). Off by
			// default -- see m_CaptureScreenshots's comment.
			ImGui::Checkbox("Capture screenshots (Off vs GPU)", &m_CaptureScreenshots);
		}

		ImGui::Separator();
		if (ImGui::Button("Run benchmark") && !m_Cameras.empty() && m_ActiveSceneRenderer)
		{
			StartRun();
		}
		if (m_Cameras.empty())
		{
			ImGui::TextDisabled("Save at least one camera first.");
		}

		ImGui::End();
	}
}
