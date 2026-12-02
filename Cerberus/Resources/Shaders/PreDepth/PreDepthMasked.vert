#version 450

#include "../Common/VertexPulling.glsl"
#include "../Common/InstanceData.glsl"
#include "../Common/MeshletData.glsl"
#include "../Common/IndexBuffer.glsl"
#include "../Common/ClusterDraw.glsl"

layout(std140, set = 0, binding = 0) uniform CameraData
{
    mat4 ViewProjection;
    mat4 InverseViewProjection;
    vec4 CameraPosition;
    vec4 Presentation;
} Camera;

// Same shape as ForwardPBR.vert's/Shadow.vert's push_constant block -- see
// DrawStreamPushConstants in GraphicsCommandList.cpp. The cluster fields are
// only valid when UseClusterDraw is set; every other draw mode pushes them
// zeroed.
layout(push_constant) uniform u_Renderer
{
    VertexFloatBuffer VertexBuffer;
    InstanceDataBuffer Instances;
    IndexUIntBuffer IndexBuffer;
    VisibleMeshletBuffer VisibleMeshlets;
    MeshletRangeBuffer MeshletRanges;
    uint UseClusterDraw;
    uint _Padding;
} Draw;

// Must match ForwardPBR.vert's gl_Position expression exactly (same operand
// order too -- floating point is not associative) so PreDepth and Forward
// agree bit-for-bit and early-Z (LessOrEqual) behaves as intended.
invariant gl_Position;

layout(location = 0) out vec2 v_TexCoord;
layout(location = 1) flat out uint v_MaterialIndex;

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
            v_TexCoord = vec2(0.0);
            v_MaterialIndex = inst.MaterialIndex;
            return;
        }
    }
    else
    {
        inst = Draw.Instances.Values[gl_InstanceIndex];
        vertex = LoadSurfaceVertex(Draw.VertexBuffer, gl_VertexIndex);
    }
    v_TexCoord = vertex.TexCoord;
    v_MaterialIndex = inst.MaterialIndex;
    vec4 worldPosition = inst.WorldTransform * vec4(vertex.Position, 1.0);
    gl_Position = Camera.ViewProjection * worldPosition;
}
