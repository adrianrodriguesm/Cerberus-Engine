#ifndef CERBERUS_COMMON_VERTEX_PULLING_GLSL
#define CERBERUS_COMMON_VERTEX_PULLING_GLSL

#extension GL_EXT_buffer_reference2 : require

#include "Octahedral.glsl"

// std430 mirror of GPUMeshVertex: 32-byte array stride, FP32 position and UV.
struct GPUMeshVertex
{
    float PositionX;
    float PositionY;
    float PositionZ;
    uint NormalOct;
    uint TangentOct;
    uint BinormalOct;
    vec2 TexCoord;
};

layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer PackedVertexBuffer
{
    GPUMeshVertex Values[];
};

struct SurfaceVertex
{
    vec3 Position;
    vec3 Normal;
    vec3 Tangent;
    vec3 Binormal;
    vec2 TexCoord;
};

vec3 LoadVertexPosition(PackedVertexBuffer vertexBuffer, uint vertexIndex)
{
    return vec3(vertexBuffer.Values[vertexIndex].PositionX,
                vertexBuffer.Values[vertexIndex].PositionY,
                vertexBuffer.Values[vertexIndex].PositionZ);
}

vec2 LoadVertexTexCoord(PackedVertexBuffer vertexBuffer, uint vertexIndex)
{
    return vertexBuffer.Values[vertexIndex].TexCoord;
}

vec3 UnpackOctahedralDirection(uint packedDirection)
{
    // Matches the reserved invalid direction in GeometryPool.cpp.
    if (packedDirection == 0x80008000u)
        return vec3(0.0);
    return OctDecode(unpackSnorm2x16(packedDirection));
}

SurfaceVertex LoadSurfaceVertex(PackedVertexBuffer vertexBuffer, uint vertexIndex)
{
    GPUMeshVertex encodedVertex = vertexBuffer.Values[vertexIndex];
    SurfaceVertex vertex;
    vertex.Position = vec3(encodedVertex.PositionX, encodedVertex.PositionY, encodedVertex.PositionZ);
    vertex.Normal = UnpackOctahedralDirection(encodedVertex.NormalOct);
    vertex.Tangent = UnpackOctahedralDirection(encodedVertex.TangentOct);
    vertex.Binormal = UnpackOctahedralDirection(encodedVertex.BinormalOct);
    vertex.TexCoord = encodedVertex.TexCoord;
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
