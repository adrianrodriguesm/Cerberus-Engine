#ifndef CERBERUS_COMMON_INDEX_BUFFER_GLSL
#define CERBERUS_COMMON_INDEX_BUFFER_GLSL

#extension GL_EXT_buffer_reference2 : require

// The scene's GeometryPool index buffer, read through BDA instead of bound
// as a hardware index buffer -- for any draw where the index lookup itself
// needs to run in the vertex shader (ray tracing's LoadTriangleIndices, and
// the cluster-instanced draw's manual index fetch in Common/ClusterDraw.glsl).
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer IndexUIntBuffer
{
    uint Values[];
};

uvec3 LoadTriangleIndices(
    IndexUIntBuffer indexBuffer,
    uint firstIndex,
    uint baseVertex,
    uint primitiveIndex)
{
    uint triangleFirstIndex = firstIndex + primitiveIndex * 3u;
    return uvec3(
        indexBuffer.Values[triangleFirstIndex + 0u],
        indexBuffer.Values[triangleFirstIndex + 1u],
        indexBuffer.Values[triangleFirstIndex + 2u]) + uvec3(baseVertex);
}

#endif // CERBERUS_COMMON_INDEX_BUFFER_GLSL
