#version 450

#include "../Common/VertexPulling.glsl"
#include "../Common/InstanceData.glsl"
#include "../Common/MeshletData.glsl"

// Leading block matches ForwardPBR.vert's/PreDepth.vert's shared shape --
// see DrawStreamPushConstants in GraphicsCommandList.cpp. LightViewProjection
// is pushed separately by RenderShadowPass (ShadowPass.cpp) at a fixed
// offset after this block (32, already a 16-byte boundary -- see
// ShadowPass.cpp's LightViewProjectionOffset).
layout(push_constant) uniform u_Renderer
{
    VertexFloatBuffer VertexBuffer;
    InstanceDataBuffer Instances;
    VisibleMeshletBuffer VisibleMeshlets;
    uint UseMeshletGranularity;
    uint _Padding;
    mat4 LightViewProjection;
} Draw;

void main()
{
    uint instanceIndex = gl_InstanceIndex;
    if (Draw.UseMeshletGranularity != 0u)
    {
        instanceIndex = Draw.VisibleMeshlets.Values[gl_InstanceIndex].InstanceIndex;
    }
    GPUInstanceData inst = Draw.Instances.Values[instanceIndex];
    SurfaceVertex vertex = LoadSurfaceVertex(Draw.VertexBuffer, gl_VertexIndex);
    gl_Position = Draw.LightViewProjection * inst.WorldTransform * vec4(vertex.Position, 1.0);
}
