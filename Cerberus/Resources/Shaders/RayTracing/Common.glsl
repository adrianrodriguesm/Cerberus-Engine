#ifndef CERBERUS_RT_COMMON_GLSL
#define CERBERUS_RT_COMMON_GLSL

#extension GL_EXT_ray_tracing : require
#extension GL_EXT_nonuniform_qualifier : enable

layout(set = 0, binding = 1) uniform accelerationStructureEXT TLAS;

// Raw linear radiance shared by reference accumulation and the denoiser.
layout(rgba32f, set = 0, binding = 14) writeonly uniform image2D RTRadiance;

// NormalDepth: xyz = world-space geometric normal, w = linear view-space depth.
// PositionMeshID: xyz = world position, w = uintBitsToFloat(instanceCustomIndex); miss ID = 0xFFFFFFFF.
layout(rgba32f, set = 0, binding = 10) writeonly uniform image2D RTGBufferNormalDepth;
layout(rgba32f, set = 0, binding = 11) writeonly uniform image2D RTGBufferPositionMeshID;

// Primary-hit motion = previous UV - current UV; camera motion only, zero on a miss.
layout(rg16f, set = 0, binding = 12) writeonly uniform image2D RTMotionVector;

// Primary albedo for diffuse demodulation and recombination.
layout(rgba16f, set = 0, binding = 13) writeonly uniform image2D RTGBufferAlbedo;

// Primary material: x = roughness, y = metalness, zw = octahedral world shading normal (debug view only).
layout(rgba16f, set = 0, binding = 15) writeonly uniform image2D RTGBufferMaterial;

// Demodulated diffuse/specular illumination and unfiltered emissive radiance (A-SVGF/NRD).
// Recombine as diffuse * diffuseAlbedo + specular * envBRDF + emissive.
layout(rgba32f, set = 0, binding = 16) writeonly uniform image2D RTRadianceDiffuse;
layout(rgba32f, set = 0, binding = 17) writeonly uniform image2D RTRadianceSpecular;
layout(rgba32f, set = 0, binding = 18) writeonly uniform image2D RTRadianceEmissive;

// Store the exact clamped environment BRDF used for specular demodulation.
layout(rgba16f, set = 0, binding = 19) writeonly uniform image2D RTGBufferSpecularAlbedo;

// x = primary hit distance; y = first specular bounce distance (zero for non-specular).
// Escaped reflections use CERBERUS_HITDIST_MAX; both values must fit RG16F.
layout(rg16f, set = 0, binding = 20) writeonly uniform image2D RTGBufferHitDistance;

// Virtual specular motion blends reflection and surface reprojection by roughness.
// Reflection history: x = virtual view-space Z, y = reflected-ray hit distance.
layout(rg16f, set = 0, binding = 21) writeonly uniform image2D RTMotionVectorSpecular;
layout(rg16f, set = 0, binding = 22) writeonly uniform image2D RTSpecReflHistory;

// Primary direct luminance before indirect bounces, used for the A-SVGF temporal gradient.
layout(r32f, set = 0, binding = 23) writeonly uniform image2D RTDirectLuma;

const float CERBERUS_RAY_T_MIN = 0.001;
const float CERBERUS_RAY_T_MAX = 100000.0;
const float CERBERUS_HITDIST_MAX = 60000.0;

#endif // CERBERUS_RT_COMMON_GLSL
