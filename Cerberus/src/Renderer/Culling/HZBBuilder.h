#pragma once

#include "Core/Handle.h"

#include <cstdint>
#include <vector>

namespace cerberus
{
	class BindGroup;
	class BindGroupLayout;
	class ComputeCommandList;
	class ComputePipeline;
	class Image;
	class ImageView;

	// Hierarchical Z-Buffer: single-channel float image with a full mip
	// chain, built from SceneDepth via max reduction (no reverse-Z, farther
	// wins). Mip 0 is the previous power of two of SceneDepth's size; every
	// later mip is an exact 2x reduction of the previous one, using a
	// VK_SAMPLER_REDUCTION_MODE_MAX sampler when supported, else 4 texel
	// fetches.
	class HZBBuilder
	{
	public:
		HZBBuilder();
		~HZBBuilder();

		HZBBuilder(const HZBBuilder&) = delete;
		HZBBuilder& operator=(const HZBBuilder&) = delete;

		// (Re)creates the HZB image, its mip chain and the per-mip bind groups
		// for sceneDepthWidth x sceneDepthHeight.
		void Resize(Handle<ImageView> sceneDepthView, uint32_t sceneDepthWidth, uint32_t sceneDepthHeight);

		// Records one compute dispatch per mip: mip 0 reduces SceneDepth,
		// every later mip reduces the previous HZB mip.
		void RecordBuild(ComputeCommandList& compute) const;

		Handle<Image> GetImage() const { return m_Image; }
		uint32_t GetMipCount() const { return m_MipCount; }
		uint32_t GetMipWidth(uint32_t mip) const;
		uint32_t GetMipHeight(uint32_t mip) const;

		// Raw (no sampler) single-mip view, written by RecordBuild.
		Handle<ImageView> GetMipStorageView(uint32_t mip) const { return m_MipStorageViews[mip]; }

		// Sampled view over the whole mip chain (MinLOD/MaxLOD span every
		// mip), for callers that pick their own mip via textureLod -- unlike
		// GetMipStorageView/the per-mip sampled views RecordBuild uses
		// internally, which are each pinned to one mip.
		Handle<ImageView> GetFullChainSampledView() const { return m_FullChainSampledView; }

		bool UsesMinmaxSampler() const { return m_UseMinmaxSampler; }

	private:
		void Destroy();

		Handle<Image> m_Image;
		// Index = mip. Sampled views feed the next mip's dispatch, so the
		// last mip's sampled view is created but never bound.
		std::vector<Handle<ImageView>> m_MipStorageViews;
		std::vector<Handle<ImageView>> m_MipSampledViews;
		Handle<ImageView> m_FullChainSampledView;
		std::vector<Handle<BindGroup>> m_BindGroups;
		Handle<BindGroupLayout> m_BindGroupLayout;
		Handle<ComputePipeline> m_Pipeline;

		uint32_t m_Width = 0;
		uint32_t m_Height = 0;
		uint32_t m_MipCount = 0;
		uint32_t m_SceneDepthWidth = 0;
		uint32_t m_SceneDepthHeight = 0;
		bool m_UseMinmaxSampler = false;
	};
}
