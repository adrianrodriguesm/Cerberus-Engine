#ifndef CERBERUS_COMMON_DISPATCH_INDIRECT_COMMAND_GLSL
#define CERBERUS_COMMON_DISPATCH_INDIRECT_COMMAND_GLSL

#extension GL_EXT_buffer_reference2 : require

// Vulkan consumes the first three uints. WorkGroupCount tracks requests; bounded queues clamp it to capacity when read.
struct DispatchIndirectCommand
{
    uint x;
    uint y;
    uint z;
    uint WorkGroupCount;
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer DispatchIndirectCommandBuffer
{
    DispatchIndirectCommand Values[];
};

// The planner checks the queue length against the device's X/Y dispatch limits.
const uint INDIRECT_DISPATCH_WIDTH = 1024u;

uint ReserveIndirectWorkGroups(DispatchIndirectCommandBuffer args, uint view, uint count)
{
    uint first = atomicAdd(args.Values[view].WorkGroupCount, count);
    uint end = first + count;

    // Only reservations that grow X or enter a new row need to update the dispatch.
    if (first < INDIRECT_DISPATCH_WIDTH)
    {
        atomicMax(args.Values[view].x, min(end, INDIRECT_DISPATCH_WIDTH));
    }
    uint row = (end - 1u) / INDIRECT_DISPATCH_WIDTH;
    if (row > 0u && first <= row * INDIRECT_DISPATCH_WIDTH)
    {
        atomicMax(args.Values[view].y, row + 1u);
    }
    return first;
}

// Only admitted requests extend the indirect dispatch. The planner guarantees
// that the request counter cannot wrap, and the consumer clamps its queue length.
uint ReserveBoundedIndirectWorkGroups(DispatchIndirectCommandBuffer args, uint view,
    uint count, uint capacity, out uint admitted)
{
    uint first = atomicAdd(args.Values[view].WorkGroupCount, count);
    admitted = min(count, capacity - min(first, capacity));
    if (admitted == 0u)
    {
        return first;
    }
    uint end = first + admitted;
    if (first < INDIRECT_DISPATCH_WIDTH)
    {
        atomicMax(args.Values[view].x, min(end, INDIRECT_DISPATCH_WIDTH));
    }
    uint row = (end - 1u) / INDIRECT_DISPATCH_WIDTH;
    if (row > 0u && first <= row * INDIRECT_DISPATCH_WIDTH)
    {
        atomicMax(args.Values[view].y, row + 1u);
    }
    return first;
}

#endif // CERBERUS_COMMON_DISPATCH_INDIRECT_COMMAND_GLSL
