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

// Same shape as PreDepth.vert's/Shadow.vert's -- see DrawStreamPushConstants
// in GraphicsCommandList.cpp. WorldTransform/MaterialIndex now live in
// GPUInstanceData, read through Instances via gl_InstanceIndex. The cluster
// fields are only valid when UseClusterDraw is set (design point C's
// cluster-instanced draw); every other draw mode pushes them zeroed.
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

layout(location = 0) out vec3 v_WorldPosition;
layout(location = 1) out vec3 v_WorldNormal;
layout(location = 2) out vec3 v_WorldTangent;
layout(location = 3) out vec3 v_WorldBinormal;
layout(location = 4) out vec2 v_TexCoord;
layout(location = 5) flat out uint v_MaterialIndex;
// docs/tasks/T7-meshlets.md Step 2 debug view only (MeshletDebugColor in
// ForwardPBR.glsl) -- not gl_PrimitiveID, which needs the SPIR-V Geometry
// capability (the engine doesn't enable that device feature) when read in a
// fragment shader with no geometry stage in the pipeline. flat + the default
// first-vertex provoking convention means every fragment of one triangle
// reads the same value (that triangle's first vertex's global index), a
// cheap stand-in for "which triangle, approximately" without that capability.
layout(location = 6) flat out uint v_VertexIndex;

// Must match PreDepth.vert's gl_Position expression exactly (same operand
// order too -- floating point is not associative) so PreDepth and Forward
// agree bit-for-bit and early-Z (LessOrEqual) behaves as intended.
invariant gl_Position;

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
            v_WorldPosition = vec3(0.0);
            v_WorldNormal = vec3(0.0);
            v_WorldTangent = vec3(0.0);
            v_WorldBinormal = vec3(0.0);
            v_TexCoord = vec2(0.0);
            v_MaterialIndex = inst.MaterialIndex;
            v_VertexIndex = uint(gl_VertexIndex);
            return;
        }
    }
    else
    {
        inst = Draw.Instances.Values[gl_InstanceIndex];
        vertex = LoadSurfaceVertex(Draw.VertexBuffer, gl_VertexIndex);
    }

    vec4 worldPosition = inst.WorldTransform * vec4(vertex.Position, 1.0);
    mat3 normalMatrix = mat3(inst.NormalTransform);

    v_WorldPosition = worldPosition.xyz;
    v_WorldNormal = normalize(normalMatrix * vertex.Normal);
    v_WorldTangent = normalize(mat3(inst.WorldTransform) * vertex.Tangent);
    v_WorldBinormal = normalize(mat3(inst.WorldTransform) * vertex.Binormal);
    v_TexCoord = vertex.TexCoord;
    v_MaterialIndex = inst.MaterialIndex;
    v_VertexIndex = uint(gl_VertexIndex);
    gl_Position = Camera.ViewProjection * worldPosition;
}