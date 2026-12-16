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

void main()
{
    uint instanceIndex = gl_InstanceIndex;
    if (Draw.UseMeshletGranularity != 0u)
    {
        instanceIndex = Draw.VisibleMeshlets.Values[gl_InstanceIndex].InstanceIndex;
    }
    GPUInstanceData instance = Draw.Instances.Values[instanceIndex];
    vec3 localPosition = LoadVertexPosition(Draw.VertexBuffer, gl_VertexIndex);
    vec4 worldPosition = UnpackWorldTransform(instance.WorldTransformRows) * vec4(localPosition, 1.0);
    gl_Position = Camera.ViewProjection * worldPosition;
}
