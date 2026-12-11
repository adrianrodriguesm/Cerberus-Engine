#ifndef CERBERUS_COMMON_VERTEX_PULLING_GLSL
#define CERBERUS_COMMON_VERTEX_PULLING_GLSL

#extension GL_EXT_buffer_reference2 : require

// Matches the packed 14-float MeshSource::Vertex layout shared by raster and ray tracing.
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer VertexFloatBuffer
{
    float Values[];
};

struct SurfaceVertex
{
    vec3 Position;
    vec3 Normal;
    vec3 Tangent;
    vec3 Binormal;
    vec2 TexCoord;
};

const uint CERBERUS_VERTEX_STRIDE_FLOATS = 14u;

SurfaceVertex LoadSurfaceVertex(VertexFloatBuffer vertexBuffer, uint vertexIndex)
{
    uint base = vertexIndex * CERBERUS_VERTEX_STRIDE_FLOATS;

    SurfaceVertex vertex;
    vertex.Position = vec3(
        vertexBuffer.Values[base + 0u],
        vertexBuffer.Values[base + 1u],
        vertexBuffer.Values[base + 2u]);
    vertex.Normal = vec3(
        vertexBuffer.Values[base + 3u],
        vertexBuffer.Values[base + 4u],
        vertexBuffer.Values[base + 5u]);
    vertex.Tangent = vec3(
        vertexBuffer.Values[base + 6u],
        vertexBuffer.Values[base + 7u],
        vertexBuffer.Values[base + 8u]);
    vertex.Binormal = vec3(
        vertexBuffer.Values[base + 9u],
        vertexBuffer.Values[base + 10u],
        vertexBuffer.Values[base + 11u]);
    vertex.TexCoord = vec2(
        vertexBuffer.Values[base + 12u],
        vertexBuffer.Values[base + 13u]);
    return vertex;
}

// Shared by the vertex and mesh shader PreDepth paths so clip-space position
// derives from the identical expression and operand order in both -- required
// for the two paths' depth output to be bit-for-bit invariant.
vec4 ComputeClipPosition(mat4 viewProjection, mat4 worldTransform, vec3 localPosition)
{
    vec4 worldPosition = worldTransform * vec4(localPosition, 1.0);
    return viewProjection * worldPosition;
}

#endif // CERBERUS_COMMON_VERTEX_PULLING_GLSL
