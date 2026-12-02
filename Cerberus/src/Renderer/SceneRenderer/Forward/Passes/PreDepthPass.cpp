#include "pch.h"
#include "Renderer/SceneRenderer/Forward/Passes/PreDepthPass.h"

#include "Renderer/RHI/Command/GraphicsCommandList.h"

namespace cerberus
{
	void RenderPreDepthPass(
		GraphicsCommandList& commandList,
		const PreDepthPassResources& resources,
		const PreDepthPassParameters& parameters)
	{
		if (parameters.UseClusterDraw)
		{
			DrawArea clusterDrawArea;
			clusterDrawArea.GraphicsPipeline = resources.Pipeline;
			clusterDrawArea.BindGroup0 = resources.BindGroup;
			clusterDrawArea.VertexBufferAddress = parameters.VertexBufferAddress;
			clusterDrawArea.InstanceBufferAddress = parameters.InstanceBufferAddress;
			commandList.ExecuteClusterDraw(clusterDrawArea, parameters.ClusterDrawArgs, parameters.ClusterDrawByteOffset,
				parameters.IndexBufferAddress, parameters.VisibleMeshletBufferAddress, parameters.MeshletRangeBufferAddress);
			return;
		}

		if ((parameters.UseIndirect ? parameters.IndirectDrawCount : parameters.DrawCount) == 0)
		{
			return;
		}

		DrawArea drawArea;
		drawArea.GraphicsPipeline = resources.Pipeline;
		drawArea.BindGroup0 = resources.BindGroup;
		drawArea.DrawCount = parameters.DrawCount;
		drawArea.DrawOffset = parameters.StreamOffset;
		drawArea.VertexBufferAddress = parameters.VertexBufferAddress;
		drawArea.InstanceBufferAddress = parameters.InstanceBufferAddress;
		drawArea.IndexBuffer = parameters.IndexBuffer;

		if (parameters.UseIndirect)
		{
			if (parameters.UseIndirectCount)
			{
				commandList.ExecuteDrawIndirectCount(drawArea, parameters.IndirectArgs, parameters.IndirectByteOffset,
					parameters.IndirectCount, parameters.IndirectCountByteOffset, parameters.IndirectDrawCount);
			}
			else
			{
				commandList.ExecuteDrawIndirect(drawArea, parameters.IndirectArgs, parameters.IndirectDrawCount, parameters.IndirectByteOffset);
			}
		}
		else
		{
			commandList.ExecuteDrawStream(drawArea, parameters.DrawStream);
		}
	}
}
