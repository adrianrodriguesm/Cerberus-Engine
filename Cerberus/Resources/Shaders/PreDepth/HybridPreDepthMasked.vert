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
    PackedVertexBuffer VertexBuffer;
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
    vec3 localPosition = LoadVertexPosition(Draw.VertexBuffer, gl_VertexIndex);
    v_TexCoord = LoadVertexTexCoord(Draw.VertexBuffer, gl_VertexIndex);
    v_MaterialIndex = instance.MaterialIndex;
    v_VisibleMeshletSlot = gl_InstanceIndex;
    gl_Position = ComputeClipPosition(Camera.ViewProjection, UnpackWorldTransform(instance.WorldTransformRows), localPosition);
}
