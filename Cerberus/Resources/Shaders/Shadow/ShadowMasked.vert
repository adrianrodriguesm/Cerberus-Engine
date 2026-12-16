#version 450

#include "../Common/VertexPulling.glsl"
#include "../Common/InstanceData.glsl"
#include "../Common/MeshletData.glsl"

// DrawStreamPushConstants occupies the first 32 bytes; LightViewProjection follows.
layout(push_constant) uniform u_Renderer
{
    PackedVertexBuffer VertexBuffer;
    InstanceDataBuffer Instances;
    VisibleMeshletBuffer VisibleMeshlets;
    uint UseMeshletGranularity;
    uint _Padding;
    mat4 LightViewProjection;
} Draw;

layout(location = 0) out vec2 v_TexCoord;
layout(location = 1) flat out uint v_MaterialIndex;

void main()
{
    uint instanceIndex = gl_InstanceIndex;
    if (Draw.UseMeshletGranularity != 0u)
    {
        instanceIndex = Draw.VisibleMeshlets.Values[gl_InstanceIndex].InstanceIndex;
    }
    GPUInstanceData instance = Draw.Instances.Values[instanceIndex];
    vec3 localPosition = LoadVertexPosition(Draw.VertexBuffer, gl_VertexIndex);
    v_TexCoord = LoadVertexTexCoord(Draw.VertexBuffer, gl_VertexIndex);
    v_MaterialIndex = instance.MaterialIndex;
    gl_Position = Draw.LightViewProjection * UnpackWorldTransform(instance.WorldTransformRows) * vec4(localPosition, 1.0);
}
