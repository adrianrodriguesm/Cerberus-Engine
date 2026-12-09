#ifndef CERBERUS_COMMON_ALPHA_TEST_GLSL
#define CERBERUS_COMMON_ALPHA_TEST_GLSL

#include "RasterMaterial.glsl"

// Fragment-only: relies on discard, so this must stay out of RasterMaterial.glsl,
// which Material Resolve (a compute shader) also includes for GPUMaterialData/sampling.
void AlphaTest(GPUMaterialData material, vec2 uv, float alpha)
{
    if (IsValidTextureIndex(material.TextureIndices2.y))
    {
        alpha *= SampleMaterialTexture(material.TextureIndices2.y, uv).r;
    }
    if (alpha < material.AlphaParameters.x)
    {
        discard;
    }
}

void AlphaTest(GPUMaterialData material, vec2 uv)
{
    AlphaTest(material, uv, SampleMaterialAlbedo(material, uv).a);
}

#endif // CERBERUS_COMMON_ALPHA_TEST_GLSL
