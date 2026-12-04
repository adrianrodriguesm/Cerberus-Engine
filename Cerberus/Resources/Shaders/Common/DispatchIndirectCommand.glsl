#ifndef CERBERUS_COMMON_DISPATCH_INDIRECT_COMMAND_GLSL
#define CERBERUS_COMMON_DISPATCH_INDIRECT_COMMAND_GLSL

#extension GL_EXT_buffer_reference2 : require

// Mirrors VkDispatchIndirectCommand's layout exactly.
struct DispatchIndirectCommand
{
    uint x;
    uint y;
    uint z;
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer DispatchIndirectCommandBuffer
{
    DispatchIndirectCommand Values[];
};

#endif // CERBERUS_COMMON_DISPATCH_INDIRECT_COMMAND_GLSL
