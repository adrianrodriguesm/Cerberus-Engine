#version 450

#extension GL_EXT_buffer_reference2 : require

#include "../Common/MeshletData.glsl"

layout(set = 0, binding = 0) uniform usampler2D VisibilityBuffer;

layout(push_constant) uniform u_VisibilityDebug
{
    VisibleMeshletBuffer VisibleMeshlets;
} Debug;

layout(location = 0) in vec2 v_TexCoord;
layout(location = 0) out vec4 o_Color;

// Cheap integer hash so different meshlets get visually distinct colors.
vec3 HashColor(uint value)
{
    uint hashed = value * 2654435761u;
    return vec3(
        float((hashed >> 0u) & 0xFFu),
        float((hashed >> 8u) & 0xFFu),
        float((hashed >> 16u) & 0xFFu)) / 255.0;
}

void main()
{
    uint visibilityId = texture(VisibilityBuffer, v_TexCoord).r;
    if (visibilityId == InvalidVisibilityId)
    {
        o_Color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    uint meshletSlot = UnpackVisibilityMeshletSlot(visibilityId);
    uint triangleIndex = UnpackVisibilityTriangleIndex(visibilityId);
    // Hash (InstanceIndex, MeshletIndex) instead of the slot, which flickers across frames.
    VisibleMeshlet visibleMeshlet = Debug.VisibleMeshlets.Values[meshletSlot];
    uint meshletIdentity = visibleMeshlet.InstanceIndex * 2246822519u + visibleMeshlet.MeshletIndex;
    float triangleShade = 0.6 + 0.4 * (float(triangleIndex) / float(MAX_MESHLET_TRIANGLES));
    o_Color = vec4(HashColor(meshletIdentity) * triangleShade, 1.0);
}
