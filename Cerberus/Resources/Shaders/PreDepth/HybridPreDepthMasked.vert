#version 450

#include "../Common/VertexPulling.glsl"
#include "../Common/InstanceData.glsl"
#include "../Common/MeshletData.glsl"

layout(std140, set = 0, binding = 0) uniform CameraData
{
    mat4 ViewProjection;
    mat4 InverseViewProjection;
    vec4 CameraPosition;
    vec4 Presentation;
} Camera;

// Matches DrawStreamPushConstants in GraphicsCommandList.cpp.
layout(push_constant) uniform u_Renderer
{
    VertexFloatBuffer VertexBuffer;
    InstanceDataBuffer Instances;
    VisibleMeshletBuffer VisibleMeshlets;
    uint UseMeshletGranularity;
    uint _Padding;
} Draw;

// Keep the position expression and operand order identical to Forward for invariant depth.
invariant gl_Position;

layout(location = 0) out vec2 v_TexCoord;
layout(location = 1) flat out uint v_MaterialIndex;
// See HybridPreDepth.vert's identical output for the full comment. A
// dedicated copy of PreDepthMasked.vert: that file is also the frozen
// ForwardSceneRenderer's own PreDepthMasked vertex stage.
layout(location = 2) flat out uint v_VisibleMeshletSlot;

void main()
{
    uint instanceIndex = Draw.UseMeshletGranularity != 0u ? 
                         Draw.VisibleMeshlets.Values[gl_InstanceIndex].InstanceIndex : 
                         gl_InstanceIndex;

    GPUInstanceData instance = Draw.Instances.Values[instanceIndex];
    SurfaceVertex vertex = LoadSurfaceVertex(Draw.VertexBuffer, gl_VertexIndex);
    v_TexCoord = vertex.TexCoord;
    v_MaterialIndex = instance.MaterialIndex;
    v_VisibleMeshletSlot = gl_InstanceIndex;
    vec4 worldPosition = instance.WorldTransform * vec4(vertex.Position, 1.0);
    gl_Position = Camera.ViewProjection * worldPosition;
}
