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

layout(location = 0) out vec3 v_WorldPosition;
layout(location = 1) out vec3 v_WorldNormal;
layout(location = 2) out vec3 v_WorldTangent;
layout(location = 3) out vec3 v_WorldBinormal;
layout(location = 4) out vec2 v_TexCoord;
layout(location = 5) flat out uint v_MaterialIndex;
// Flat provoking-vertex index approximates meshlet membership without the Geometry capability.
layout(location = 6) flat out uint v_VertexIndex;

// Keep the position expression and operand order identical to PreDepth for invariant depth.
invariant gl_Position;

void main()
{
    uint instanceIndex = gl_InstanceIndex;
    if (Draw.UseMeshletGranularity != 0u)
    {
        instanceIndex = Draw.VisibleMeshlets.Values[gl_InstanceIndex].InstanceIndex;
    }
    GPUInstanceData instance = Draw.Instances.Values[instanceIndex];
    SurfaceVertex vertex = LoadSurfaceVertex(Draw.VertexBuffer, gl_VertexIndex);

    mat4 worldTransform = UnpackWorldTransform(instance.WorldTransformRows);
    vec4 worldPosition = worldTransform * vec4(vertex.Position, 1.0);
    mat3 normalMatrix = mat3(instance.NormalTransform);

    v_WorldPosition = worldPosition.xyz;
    v_WorldNormal = normalize(normalMatrix * vertex.Normal);
    v_WorldTangent = normalize(mat3(worldTransform) * vertex.Tangent);
    v_WorldBinormal = normalize(mat3(worldTransform) * vertex.Binormal);
    v_TexCoord = vertex.TexCoord;
    v_MaterialIndex = instance.MaterialIndex;
    v_VertexIndex = uint(gl_VertexIndex);
    gl_Position = Camera.ViewProjection * worldPosition;
}