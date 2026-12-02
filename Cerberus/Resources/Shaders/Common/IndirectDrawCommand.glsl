#ifndef CERBERUS_COMMON_INDIRECT_DRAW_COMMAND_GLSL
#define CERBERUS_COMMON_INDIRECT_DRAW_COMMAND_GLSL

#extension GL_EXT_buffer_reference2 : require

// Mirrors cerberus::IndirectDrawCommand (Renderer/Draw/DrawStreamBuilder.h)
// exactly, which itself mirrors VkDrawIndexedIndirectCommand's layout. Written
// by InstanceCull.comp instead of RenderScene::BuildIndirectArgs on the CPU --
// see docs/tasks/done/T6-gpu-instance-culling.md.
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

// Mirrors cerberus::DrawIndirectCommand (Renderer/Draw/DrawStreamBuilder.h)
// exactly -- the non-indexed counterpart of IndirectDrawCommand above, for
// vkCmdDrawIndirect.
struct DrawIndirectCommand
{
    uint VertexCount;
    uint InstanceCount;
    uint FirstVertex;
    uint FirstInstance;
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer DrawIndirectCommandBuffer
{
    DrawIndirectCommand Values[];
};

#endif // CERBERUS_COMMON_INDIRECT_DRAW_COMMAND_GLSL
