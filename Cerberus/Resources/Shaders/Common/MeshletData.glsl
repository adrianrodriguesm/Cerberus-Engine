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

// Matches the CPU ClusterIndexRange layout and shares indexing with MeshletBounds.
struct ClusterIndexRange
{
    uint FirstIndex;    // local to the owning submesh, same convention as Submesh::BaseIndex
    uint TriangleCount;
};

layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer ClusterIndexRangeBuffer
{
    ClusterIndexRange Values[];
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

// Matches the CPU ClusterLocalGeometryRange layout; parallel table to GPUMeshletBounds/
// ClusterIndexRange (same index). VertexReferenceOffset/LocalTriangleByteOffset are
// relative to the owning instance's MeshletVertexReferenceOffset/
// MeshletLocalTriangleByteOffset (GPUSubmeshGeometry), not to the submesh --
// mesh-shader path only.
struct ClusterLocalGeometryRange
{
    uint VertexReferenceOffset;
    uint VertexCount;
    uint LocalTriangleByteOffset;
};

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer ClusterLocalGeometryRangeBuffer
{
    ClusterLocalGeometryRange Values[];
};

// Submesh-local vertex indices, same convention as the indices ClusterIndexRange
// points into -- add GPUSubmeshGeometry::VertexOffset to resolve to the global
// vertex buffer, exactly as LoadSurfaceVertex's caller already does for
// ClusterIndexRange-indexed vertices.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer MeshletVertexReferenceBuffer
{
    uint Values[];
};

// Logically a flat array of one byte per triangle corner (3 bytes per
// triangle), but no 8-bit storage device feature is required: this reads the
// same bytes packed four to a uint word. byteOffset may be unaligned and a
// triangle's three bytes may straddle a word boundary -- ReadMeshletLocalTriangleByte
// resolves one byte at a time, so neither case needs special handling.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer MeshletLocalTriangleBuffer
{
    uint Values[];
};

uint ReadMeshletLocalTriangleByte(MeshletLocalTriangleBuffer localTriangles, uint byteOffset)
{
    uint word = localTriangles.Values[byteOffset >> 2u];
    uint byteInWord = byteOffset & 3u;
    return (word >> (byteInWord * 8u)) & 0xFFu;
}

// Mesh shader output capacity must cover the vertex count of every submitted cluster.
#define MAX_MESHLET_VERTICES 128u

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

// Matches cerberus::MaxMeshletTriangles (Asset/MeshletData.h). VISIBILITY_TRIANGLE_BITS
// must cover it (2^7 = 128 >= 124); update both sides together if the budget changes.
#define MAX_MESHLET_TRIANGLES 124u
#define VISIBILITY_TRIANGLE_BITS 7u
#define InvalidVisibilityId 0xFFFFFFFFu

// Packs the globally-indexed visible-meshlet slot (same slot VisibleMeshletBuffer/
// the accumulated indirect-draw buffer use) and the triangle's index within that
// meshlet (gl_PrimitiveID, 0..123) into one uint. The slot must stay below
// 2^(32 - VISIBILITY_TRIANGLE_BITS) -- checked where the main view's draw-command
// capacity is set (SceneVisibility).
uint PackVisibilityId(uint visibleMeshletSlot, uint triangleInMeshlet)
{
    return (visibleMeshletSlot << VISIBILITY_TRIANGLE_BITS) | (triangleInMeshlet & ((1u << VISIBILITY_TRIANGLE_BITS) - 1u));
}

uint UnpackVisibilityMeshletSlot(uint visibilityId)
{
    return visibilityId >> VISIBILITY_TRIANGLE_BITS;
}

uint UnpackVisibilityTriangleIndex(uint visibilityId)
{
    return visibilityId & ((1u << VISIBILITY_TRIANGLE_BITS) - 1u);
}

#endif // CERBERUS_COMMON_MESHLET_DATA_GLSL
