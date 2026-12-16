#ifndef CERBERUS_COMMON_INSTANCE_DATA_GLSL
#define CERBERUS_COMMON_INSTANCE_DATA_GLSL

#extension GL_EXT_buffer_reference2 : require

// Matches the CPU GPUSubmeshGeometry layout (std430 stride: 28 bytes).
struct GPUSubmeshGeometry
{
    uint VertexOffset;
    uint FirstIndex;
    uint IndexCount;
    uint MeshletOffset;
    uint MeshletCount;
    uint MeshletVertexReferenceOffset;
    uint MeshletLocalTriangleByteOffset;
};

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer SubmeshGeometryBuffer
{
    GPUSubmeshGeometry Values[];
};

// Matches the CPU GPUInstanceData layout (std430 stride: 128 bytes).
struct GPUInstanceData
{
    mat3x4 WorldTransformRows;
    mat3x4 NormalTransform;
    vec4 WorldBoundingSphere;
    uint MaterialIndex;
    uint GeometryIndex;
    uint BucketIndex;
    uint DisableConeCulling;
};

// Restore the affine last row without changing the existing column-vector math.
mat4 UnpackWorldTransform(mat3x4 worldTransformRows)
{
    return transpose(mat4(worldTransformRows[0], worldTransformRows[1], worldTransformRows[2],
        vec4(0.0, 0.0, 0.0, 1.0)));
}

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer InstanceDataBuffer
{
    // 16-byte header; the address points to the shared table in this frame's allocation.
    SubmeshGeometryBuffer Geometry;
    uvec2 Padding;
    GPUInstanceData Values[];
};

// Flat list of indices into InstanceDataBuffer.
layout(buffer_reference, std430, buffer_reference_align = 4) buffer InstanceIndexBuffer
{
    uint Values[];
};

#endif // CERBERUS_COMMON_INSTANCE_DATA_GLSL
