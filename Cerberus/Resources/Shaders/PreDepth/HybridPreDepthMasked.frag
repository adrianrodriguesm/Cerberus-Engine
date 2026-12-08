#version 450

#include "../Common/RasterMaterial.glsl"
#include "../Common/MeshletData.glsl"

layout(location = 0) in vec2 v_TexCoord;
layout(location = 1) flat in uint v_MaterialIndex;
layout(location = 2) flat in uint v_VisibleMeshletSlot;

layout(location = 0) out uint o_VisibilityId;

// A dedicated copy of Common/MaskedDepth.frag's alpha test: that file is also
// ShadowMasked's fragment stage (both renderers), which must not gain a
// visibility-buffer output.
void main()
{
    AlphaTest(MaterialBuffer.Materials[v_MaterialIndex], v_TexCoord);
    o_VisibilityId = PackVisibilityId(v_VisibleMeshletSlot, uint(gl_PrimitiveID));
}
