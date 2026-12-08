#version 450

#include "../Common/MeshletData.glsl"

layout(location = 0) flat in uint v_VisibleMeshletSlot;

layout(location = 0) out uint o_VisibilityId;

void main()
{
    o_VisibilityId = PackVisibilityId(v_VisibleMeshletSlot, uint(gl_PrimitiveID));
}
