#pragma once

#include "Core/Handle.h"
#include "Renderer/RHI/Command/CommandList.h"
#include "Renderer/RHI/RenderingInfo.h"
#include "Renderer/RHI/ShaderStage.h"

#include <functional>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cerberus
{
	class CommandBuffer;
	class ComputeCommandList;
	class GraphicsCommandList;
	class Image;
	class RayTracingCommandList;
	class RenderTargetTexture;
	struct GPUBuffer;

	// Graph-local texture handle, valid only for the graph and frame that created it.
	struct RGTextureHandle
	{
		static constexpr uint32_t InvalidIndex = std::numeric_limits<uint32_t>::max();
		uint32_t Index = InvalidIndex;
		bool IsValid() const { return Index != InvalidIndex; }
	};

	// Graph-local buffer handle; buffer and texture indices occupy separate namespaces.
	struct RGBufferHandle
	{
		static constexpr uint32_t InvalidIndex = std::numeric_limits<uint32_t>::max();
		uint32_t Index = InvalidIndex;
		bool IsValid() const { return Index != InvalidIndex; }
	};

	// Synchronization scope produced by an access: what memory became visible,
	// from which pipeline stage(s). Image layout is not tracked here -- it is
	// tracked by Image itself (see Image::InsertImageMemoryBarrier), the same
	// way non-graph code already relies on it.
	struct RGAccessState
	{
		VkAccessFlags Access = 0;
		VkPipelineStageFlags Stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	};

	enum class RGAccessKind : uint8_t
	{
		ReadTexture,
		WriteColorAttachment,
		WriteDepthAttachment,
		ReadWriteStorageImage,

		// Buffer accesses. A texture access above always carries image-layout
		// information (resolved through Image::InsertImageMemoryBarrier); a
		// buffer has no layout, so these resolve through
		// CommandListBase::InsertBufferBarrier instead -- see
		// RenderGraph.cpp's IsBufferAccessKind.
		ReadBuffer,
		WriteBuffer,
		ReadWriteBuffer,
		// vkCmdDrawIndexedIndirect(Count)'s args/count buffer: stage
		// DRAW_INDIRECT, access INDIRECT_COMMAND_READ.
		ReadIndirectArgs,
		// vkCmdFillBuffer's destination: stage TRANSFER, access TRANSFER_WRITE.
		WriteTransfer,
		// vkCmdCopyBuffer's source: stage TRANSFER, access TRANSFER_READ -- the
		// T6 Count buffer being copied out to a host-visible readback buffer.
		ReadTransfer
	};

	// Mirrors RenderGraph::Pass::Type, which stays private to the graph -- this
	// is the only part of a pass's identity GetPassTimings() exposes.
	enum class RGPassType : uint8_t { Graphics, Compute, RayTracing };

	// One surviving pass's resolved GPU time from the most recently Execute()'d
	// frame, as read back through CommandBuffer::GetExecutionGPUTime -- see
	// RenderGraph::GetPassTimings(). Name points into the Pass it was read from;
	// valid until the next Compile() or GetPassTimings() call.
	struct RGPassTiming
	{
		std::string_view Name;
		RGPassType Type = RGPassType::Graphics;
		float GPUTimeMs = 0.0f;
		// CPU submissions from the latest Execute(); indirect batches count once.
		uint32_t DrawCallCount = 0;
		uint32_t MaskedDrawCallCount = 0;
		// Actual geometry submitted, independent of Direct-vs-Indirect batching.
		uint32_t InstancesSubmitted = 0;
		uint32_t TrianglesSubmitted = 0;
	};

	// One pass's declared use of one imported resource. LoadOp/StoreOp only
	// apply to the two WriteXAttachment kinds; Compile() fills Before/After once
	// the pass execution order and per-resource access history are known.
	struct RGResourceAccess
	{
		RGTextureHandle Resource; // valid for a texture-kind access
		RGBufferHandle BufferResource; // valid for a buffer-kind access
		RGAccessKind Kind = RGAccessKind::ReadTexture;
		VkPipelineStageFlags Stages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		LOAD_OP LoadOp = LOAD_OP::DONT_CARE;
		STORE_OP StoreOp = STORE_OP::DONT_CARE;

		RGAccessState Before{};
		RGAccessState After{};
	};

	class RenderGraph;

	// Declare accesses to derive dependencies and barriers.
	// Import each underlying resource once per frame and reuse its handle across passes.
	class RenderGraphBuilder
	{
	public:
		void ReadTexture(RGTextureHandle handle, ShaderStage stage);
		void WriteColorAttachment(RGTextureHandle handle, LOAD_OP loadOp, STORE_OP storeOp);
		void WriteDepthAttachment(RGTextureHandle handle, LOAD_OP loadOp, STORE_OP storeOp);
		void ReadWriteStorageImage(RGTextureHandle handle, ShaderStage stage);

		// Buffers -- see RGAccessKind's buffer entries above for the exact
		// access/stage each resolves to.
		void ReadBuffer(RGBufferHandle handle, ShaderStage stage);
		void WriteBuffer(RGBufferHandle handle, ShaderStage stage);
		void ReadWriteBuffer(RGBufferHandle handle, ShaderStage stage);
		void ReadIndirectArgs(RGBufferHandle handle);
		void WriteTransfer(RGBufferHandle handle);
		void ReadTransfer(RGBufferHandle handle);

	private:
		friend class RenderGraph;
		RenderGraphBuilder(RenderGraph& graph, uint32_t passIndex)
			: m_Graph(graph), m_PassIndex(passIndex)
		{
		}

		RenderGraph& m_Graph;
		uint32_t m_PassIndex;
	};

	using RGSetupFn = std::function<void(RenderGraphBuilder&)>;
	using RGGraphicsExecuteFn = std::function<void(GraphicsCommandList&)>;
	using RGComputeExecuteFn = std::function<void(ComputeCommandList&)>;
	using RGRayTracingExecuteFn = std::function<void(RayTracingCommandList&)>;

	// Compiles dependencies and barriers for externally owned resources; reset once per frame.
	class RenderGraph
	{
	public:
		// Registers an externally-owned resource with this frame's graph. Call
		// once per resource per frame, before adding any pass that reads/writes
		// it; every pass that touches the same underlying resource must use the
		// same returned handle (see the RenderGraphBuilder comment above).
		RGTextureHandle ImportRenderTarget(Handle<RenderTargetTexture> target, const char* name);
		// initialAccess describes what the resource is assumed to already be in
		// when this frame's graph first touches it (e.g. a persistent storage
		// image left mid-read/write by the previous frame's dispatch). Render
		// targets infer this from their attachment kind instead -- see
		// ImportRenderTarget.
		RGTextureHandle ImportImage(Handle<Image> image, const char* name, RGAccessState initialAccess);
		// Same idea as ImportImage, for a Handle<GPUBuffer>: a buffer has no
		// attachment kind to infer state from, so the caller always supplies
		// initialAccess explicitly (e.g. {} for a buffer this frame's graph
		// is about to overwrite with no prior content worth preserving).
		RGBufferHandle ImportBuffer(Handle<GPUBuffer> buffer, const char* name, RGAccessState initialAccess);

		void AddGraphicsPass(const char* name, RGSetupFn setup, RGGraphicsExecuteFn execute);
		void AddComputePass(const char* name, RGSetupFn setup, RGComputeExecuteFn execute);
		void AddRayTracingPass(const char* name, RGSetupFn setup, RGRayTracingExecuteFn execute);

		// Resolve dependencies, cull unreachable passes and topologically sort with registration-order ties.
		// Compute barriers and mark consecutive compatible graphics passes for scope merging.
		void Compile();

		// Record barriers and callbacks in compiled order, with optional GPU timestamps.
		// Merged scopes record barriers first; shader-readable exports receive final layout transitions.
		void Execute(CommandBuffer& commandBuffer, uint32_t frameIndex, RendererFrameStatistics* statistics);

		// Clears the pass/resource lists so the graph can be rebuilt next frame.
		// Debug toggles (below) are a standing preference, not per-frame
		// compiled state, and survive Reset().
		void Reset();

		// Snapshot of every surviving pass's resolved GPU time from the last
		// Execute(), in execution order -- the exact values OnImGuiRender()
		// below displays, so there is one source of truth for both the live
		// table and anything else sampling these numbers (e.g. a benchmark
		// capture). commandBuffer must be the same one Execute() was last
		// called with; see Execute()'s comment on the one-submission-cycle lag.
		// Backed by an internal vector reused across calls (cleared, not
		// freed, so no per-call heap churn once warmed up); the returned span
		// is invalidated by the next Compile() or GetPassTimings() call.
		std::span<const RGPassTiming> GetPassTimings(const CommandBuffer& commandBuffer) const;

		// Draws an ImGui table over the last Compile()'d pass list: name, type,
		// whether it was merged into the previous pass's Dynamic Rendering scope
		// or culled (unreachable from any pass that writes an imported
		// resource), and its GPU time from the timestamp query Execute()
		// recorded for it. commandBuffer must be the same one Execute() was
		// last called with -- GPU-timestamp results lag the frame that recorded
		// them by about one submission cycle, the same as CommandBuffer's
		// existing (otherwise unused) timestamp-query API always has.
		//
		// Also exposes two checkboxes (both default on) that gate scope merging
		// and pass culling for the *next* Compile() -- there is no equivalent
		// switch for pass ordering/barrier computation itself, since increment 1
		// replaced the old hand-sequenced BeginRendering/EndRendering path
		// rather than keeping it as a fallback; these two are the parts of the
		// graph that are genuinely optional to compare with/without live.
		void OnImGuiRender(CommandBuffer& commandBuffer);

		// Public so RenderGraph.cpp's barrier-resolution helpers (free functions,
		// not members) can read it; not meant to be constructed outside RenderGraph.
		struct Resource
		{
			bool IsImage = false; // false = RenderTargetTexture, true = plain Image
			Handle<RenderTargetTexture> RenderTarget;
			Handle<Image> ImageHandle;
			std::string Name;
			bool IsDepthFormat = false;
			bool IsShaderResource = false;
			RGAccessState InitialState{};
			bool NeedsExportTransition = false;
			RGAccessState FinalState{};
		};

		// Same role as Resource, for an imported Handle<GPUBuffer>. No layout,
		// no shader-resource export transition -- a buffer's access history is
		// fully described by RGAccessState alone (see InsertBufferBarrier).
		struct BufferResource
		{
			Handle<GPUBuffer> Buffer;
			std::string Name;
			RGAccessState InitialState{};
		};

	private:
		friend class RenderGraphBuilder;

		static constexpr uint32_t InvalidQueryID = std::numeric_limits<uint32_t>::max();

		struct Pass
		{
			std::string Name;
			enum class Type : uint8_t { Graphics, Compute, RayTracing } Type = Type::Graphics;
			std::vector<RGResourceAccess> Accesses;
			RGGraphicsExecuteFn GraphicsExecute;
			RGComputeExecuteFn ComputeExecute;
			RGRayTracingExecuteFn RayTracingExecute;
			std::vector<uint32_t> DependsOnPasses;

			// Unreachable passes are excluded from execution; currently all passes are roots.
			bool Culled = false;
			// Set by Compile(). True when this pass shares its full attachment
			// set (same color + depth resources) with the immediately
			// preceding pass in execution order, so Execute() folds it into
			// that pass's Dynamic Rendering scope instead of opening a new one.
			bool MergesWithPrevious = false;
			// Set by Execute(); the timestamp-query pair id OnImGuiRender()
			// reads this pass's GPU time back from.
			uint32_t GPUTimeQueryID = InvalidQueryID;
			// CPU draw submissions recorded by the most recent Execute().
			uint32_t DrawCallCount = 0;
			uint32_t MaskedDrawCallCount = 0;
			uint32_t InstancesSubmitted = 0;
			uint32_t TrianglesSubmitted = 0;
		};

		void BuildPassDependencies(uint32_t passCount);
		uint32_t CullUnreachablePasses(uint32_t passCount);
		void BuildExecutionOrder(uint32_t passCount, uint32_t retainedPassCount);
		void MarkMergedRenderingScopes();
		void ResolveResourceAccesses();

		void RecordAccess(uint32_t passIndex, RGResourceAccess access);

		std::vector<Resource> m_Resources;
		std::vector<BufferResource> m_BufferResources;
		std::vector<Pass> m_Passes;
		std::vector<uint32_t> m_ExecutionOrder;
		bool m_Compiled = false;

		// GetPassTimings()'s return buffer; reused across calls (see its comment).
		mutable std::vector<RGPassTiming> m_PassTimingsCache;

		// Debug-panel toggles read by Compile(); see OnImGuiRender()'s comment.
		bool m_ScopeMergingEnabled = true;
		bool m_PassCullingEnabled = true;
	};
}
