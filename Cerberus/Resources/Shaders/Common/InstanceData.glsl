#ifndef CERBERUS_COMMON_INSTANCE_DATA_GLSL
#define CERBERUS_COMMON_INSTANCE_DATA_GLSL

#extension GL_EXT_buffer_reference2 : require

// Matches the CPU GPUInstanceData layout.
struct GPUInstanceData
{
    mat4 WorldTransform;
    mat4 NormalTransform; // inverse-transpose, computed on the CPU -- no per-vertex inverse()
    vec4 WorldBoundingSphere; // xyz center, w radius; for GPU culling (T5), unused here
    uint MaterialIndex;
    uint VertexOffset; // global, from GeometryPool
    uint FirstIndex;   // global
    uint IndexCount;
    // Meshlet ranges use GeometryPool indices. Non-uniform scale disables cone culling.
    uint MeshletOffset;
    uint MeshletCount;
    uint BucketIndex;
    uint DisableConeCulling;
};

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer InstanceDataBuffer
{
    GPUInstanceData Values[];
};

#endif // CERBERUS_COMMON_INSTANCE_DATA_GLSL
