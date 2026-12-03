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

#endif // CERBERUS_COMMON_MESHLET_DATA_GLSL
