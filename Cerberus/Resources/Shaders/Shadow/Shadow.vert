#version 450

#include "../Common/VertexPulling.glsl"
#include "../Common/InstanceData.glsl"
#include "../Common/MeshletData.glsl"
#include "../Common/IndexBuffer.glsl"
#include "../Common/ClusterDraw.glsl"

// Leading block matches ForwardPBR.vert's/PreDepth.vert's shared shape --
// see DrawStreamPushConstants in GraphicsCommandList.cpp. The cluster fields
// are only valid when UseClusterDraw is set; every other draw mode pushes
// them zeroed. LightViewProjection is pushed separately by RenderShadowPass
// (ShadowPass.cpp) at a fixed offset after this block (48, already an
// 8-byte boundary).
layout(push_constant) uniform u_Renderer
{
    VertexFloatBuffer VertexBuffer;
    InstanceDataBuffer Instances;
    IndexUIntBuffer IndexBuffer;
    VisibleMeshletBuffer VisibleMeshlets;
    MeshletRangeBuffer MeshletRanges;
    uint UseClusterDraw;
    uint _Padding;
    mat4 LightViewProjection;
} Draw;

void main()
{
    GPUInstanceData inst;
    SurfaceVertex vertex;
    if (Draw.UseClusterDraw != 0u)
    {
        bool discarded;
        LoadClusterVertex(Draw.VisibleMeshlets, Draw.Instances, Draw.MeshletRanges, Draw.IndexBuffer, Draw.VertexBuffer, inst, vertex, discarded);
        if (discarded)
        {
            gl_Position = CLUSTER_DISCARD_POSITION;
            return;
        }
    }
    else
    {
        inst = Draw.Instances.Values[gl_InstanceIndex];
        vertex = LoadSurfaceVertex(Draw.VertexBuffer, gl_VertexIndex);
    }
    gl_Position = Draw.LightViewProjection * inst.WorldTransform * vec4(vertex.Position, 1.0);
}
