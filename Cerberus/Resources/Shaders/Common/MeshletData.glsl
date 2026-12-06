#ifndef CERBERUS_COMMON_MESHLET_DATA_GLSL
#define CERBERUS_COMMON_MESHLET_DATA_GLSL

#extension GL_EXT_buffer_reference2 : require

// Matches the CPU GPUMeshletBounds layout; bounds and cone are in submesh-local space.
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

// Scale the radius by the longest transformed basis vector, matching the CPU instance bounds.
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

// Matches the CPU MeshletRange layout and shares indexing with MeshletBounds.
struct MeshletRange
{
    uint FirstIndex;    // local to the owning submesh, same convention as Submesh::BaseIndex
    uint TriangleCount;
};

layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer MeshletRangeBuffer
{
    MeshletRange Values[];
};

// Matches the CPU VisibleMeshlet layout.
struct VisibleMeshlet
{
    uint InstanceIndex;
    uint MeshletIndex;
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer VisibleMeshletBuffer
{
    VisibleMeshlet Values[];
};

// One work item covers up to 64 meshlets of a single instance.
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
