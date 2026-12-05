#ifndef CERBERUS_COMMON_INDIRECT_DRAW_COMMAND_GLSL
#define CERBERUS_COMMON_INDIRECT_DRAW_COMMAND_GLSL

#extension GL_EXT_buffer_reference2 : require

// Matches cerberus::IndirectDrawCommand and VkDrawIndexedIndirectCommand.
struct IndirectDrawCommand
{
    uint IndexCount;
    uint InstanceCount;
    uint FirstIndex;
    int VertexOffset;
    uint FirstInstance;
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer IndirectDrawCommandBuffer
{
    IndirectDrawCommand Values[];
};

#endif // CERBERUS_COMMON_INDIRECT_DRAW_COMMAND_GLSL
