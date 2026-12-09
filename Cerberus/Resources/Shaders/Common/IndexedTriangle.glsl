#ifndef CERBERUS_COMMON_INDEXED_TRIANGLE_GLSL
#define CERBERUS_COMMON_INDEXED_TRIANGLE_GLSL

#extension GL_EXT_buffer_reference2 : require

layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer IndexUIntBuffer
{
    uint Values[];
};

// firstIndex/primitiveIndex are submesh-local (Submesh::BaseIndex convention); baseVertex
// is the instance's global VertexOffset, added so the result indexes the global vertex buffer.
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

#endif // CERBERUS_COMMON_INDEXED_TRIANGLE_GLSL
