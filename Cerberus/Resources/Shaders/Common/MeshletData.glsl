#ifndef CERBERUS_COMMON_MESHLET_DATA_GLSL
#define CERBERUS_COMMON_MESHLET_DATA_GLSL

#extension GL_EXT_buffer_reference2 : require

// docs/tasks/T7-meshlets.md Step 2. Mirrors cerberus::GPUMeshlet
// (Asset/MeshletData.h) exactly -- one entry per meshlet, in the owning
// submesh's local space (see GPUMeshlet's own comment). No ConeApex: Step 3's
// cone test is meshopt's apex-free formulation, which doesn't need it.
struct GPUMeshletBounds
{
    vec4 BoundingSphere; // xyz center, w radius
    vec3 ConeAxis;
    float ConeCutoff;
};

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer MeshletBoundsBuffer
{
    GPUMeshletBounds Values[];
};

// Transforms a meshlet's local-space bounding sphere to world space for
// frustum testing. Radius is scaled by the longest transformed basis vector
// (conservative under non-uniform scale), same formula as the per-instance
// WorldBoundingSphere (RenderScene::BuildInstanceBuffer).
vec4 TransformMeshletSphereToWorld(vec4 localSphere, mat4 worldTransform)
{
    vec3 worldCenter = (worldTransform * vec4(localSphere.xyz, 1.0)).xyz;
    mat3 linearPart = mat3(worldTransform);
    float maxAxisScale = sqrt(max(max(
        dot(linearPart[0], linearPart[0]),
        dot(linearPart[1], linearPart[1])),
        dot(linearPart[2], linearPart[2])));
    return vec4(worldCenter, localSphere.w * maxAxisScale);
}

// Mirrors cerberus::MeshletRange (Asset/MeshletData.h) exactly -- a separate
// parallel table from GPUMeshlet/MeshletBoundsBuffer above (see that struct's
// comment for why), same indexing (MeshletRanges.Values[i] describes the same
// meshlet as MeshletBounds.Values[i]).
struct MeshletRange
{
    uint FirstIndex;    // local to the owning submesh, same convention as Submesh::BaseIndex
    uint TriangleCount;
};

layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer MeshletRangeBuffer
{
    MeshletRange Values[];
};

// Mirrors cerberus::VisibleMeshlet (Renderer/Culling/InstanceCulling.h)
// exactly -- one visible meshlet, naming the instance it belongs to and
// which of that instance's meshlets.
struct VisibleMeshlet
{
    uint InstanceIndex;
    uint MeshletIndex;
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer VisibleMeshletBuffer
{
    VisibleMeshlet Values[];
};

// Up to 64 meshlets of one visible instance, appended by InstanceCull.comp
// and consumed by MeshletCull.comp (one workgroup per chunk, one thread per
// meshlet).
struct MeshletWorkItem
{
    uint InstanceIndex;
    uint FirstMeshlet;
    uint MeshletCount; // <= 64
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer MeshletWorkItemBuffer
{
    MeshletWorkItem Values[];
};

#endif // CERBERUS_COMMON_MESHLET_DATA_GLSL
