#ifndef CERBERUS_RT_MATERIAL_GLSL
#define CERBERUS_RT_MATERIAL_GLSL

struct GPUMaterialData
{
    vec4 AlbedoColor;

    // x = roughness, y = metalness, z = emission, w = use normal map.
    vec4 Parameters;

    // x = albedo, y = normal, z = metalness, w = roughness texture index.
    uvec4 TextureIndices;

    // x = emissive texture index, y = opacity texture index, z/w reserved.
    uvec4 TextureIndices2;

    // x = packed metal-roughness (G = roughness, B = metalness).
    // y = reconstruct normal Z from XY (BC5/two-channel maps).
    vec4 Flags;
    vec4 AlphaParameters;
};

layout(std430, set = 0, binding = 3) readonly buffer MaterialBuffer
{
    GPUMaterialData Materials[];
} MaterialTable;

#endif // CERBERUS_RT_MATERIAL_GLSL
