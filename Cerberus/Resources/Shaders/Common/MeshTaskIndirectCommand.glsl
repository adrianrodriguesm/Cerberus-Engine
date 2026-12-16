#ifndef CERBERUS_COMMON_MESH_TASK_INDIRECT_COMMAND_GLSL
#define CERBERUS_COMMON_MESH_TASK_INDIRECT_COMMAND_GLSL

#extension GL_EXT_buffer_reference2 : require

// Matches cerberus::MeshTaskIndirectCommand; see its comment for why
// VisibleMeshletCount trails the three Vulkan-mirrored fields.
struct MeshTaskIndirectCommand
{
    uint GroupCountX;
    uint GroupCountY;
    uint GroupCountZ;
    uint VisibleMeshletCount;
    uint FirstVisibleMeshlet;
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer MeshTaskIndirectCommandBuffer
{
    MeshTaskIndirectCommand Values[];
};

#endif // CERBERUS_COMMON_MESH_TASK_INDIRECT_COMMAND_GLSL
