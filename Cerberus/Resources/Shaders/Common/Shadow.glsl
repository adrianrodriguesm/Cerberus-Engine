#ifndef CERBERUS_SHADOW_GLSL
#define CERBERUS_SHADOW_GLSL
#extension GL_EXT_nonuniform_qualifier : require

// Cascaded shadow map for DirectionalLights[0] only (the primary/first light).
layout(std140, set = 0, binding = 6) uniform ShadowData
{
    mat4 CascadeViewProjection[4];
    // One component per cascade; distance-from-camera thresholds.
    vec4 CascadeSplitDepths;
    // Per-cascade light-space depth extent in world units.
    vec4 CascadeDepthRange;
} Shadow;
layout(set = 0, binding = 7) uniform sampler2D ShadowMaps[4];

// Fixed-radius 16-tap PCF for orthographic directional-light cascades.
const vec2 PoissonDisk[16] = vec2[](
    vec2(-0.884081, 0.124488), vec2(-0.714377, 0.027940), vec2(-0.747945, 0.227922),
    vec2(-0.939609, 0.243634), vec2(-0.985465, 0.045534), vec2(-0.861367, -0.136222),
    vec2(-0.466938, 0.014526), vec2(-0.558207, 0.212662), vec2(-0.578447, -0.095822),
    vec2(-0.319776, -0.312166), vec2(-0.243704, -0.186378), vec2(-0.100006, -0.229116),
    vec2(0.071650, -0.384284), vec2(0.163314, -0.217231), vec2(0.132993, 0.085170),
    vec2(0.183621, -0.713242)
);

float SampleShadowCascade(uint cascadeIndex, vec2 uv, float compareDepth, float bias)
{
    vec2 texelSize = 1.0 / vec2(textureSize(ShadowMaps[nonuniformEXT(cascadeIndex)], 0));
    float litSampleCount = 0.0;
    for (int sampleIndex = 0; sampleIndex < 16; ++sampleIndex)
    {
        vec2 offset = PoissonDisk[sampleIndex] * texelSize * 2.0;
        float closestDepth = texture(ShadowMaps[nonuniformEXT(cascadeIndex)], uv + offset).r;
        litSampleCount += (compareDepth - bias) <= closestDepth ? 1.0 : 0.0;
    }
    return litSampleCount / 16.0;
}

// Cascade selection uses radial camera distance rather than view-space Z.
float EvaluateShadow(vec3 worldPosition, vec3 normal, vec3 lightDirection, float distanceFromCamera, out uint usedCascade)
{
    uvec3 crossedSplits = uvec3(greaterThanEqual(vec3(distanceFromCamera), Shadow.CascadeSplitDepths.xyz));
    uint firstCascade = crossedSplits.x + crossedSplits.y + crossedSplits.z;

    // Fall back to wider cascades when the selected cascade does not cover the point.
    for (uint cascadeIndex = firstCascade; cascadeIndex < 4u; ++cascadeIndex)
    {
        vec4 shadowClip = Shadow.CascadeViewProjection[cascadeIndex] * vec4(worldPosition, 1.0);
        vec3 shadowCoords = shadowClip.xyz / shadowClip.w;
        vec2 shadowUV = shadowCoords.xy * 0.5 + 0.5;
        vec3 shadowUVDepth = vec3(shadowUV, shadowCoords.z);
        if (any(lessThan(shadowUVDepth, vec3(0.0))) ||
            any(greaterThan(shadowUVDepth, vec3(1.0))))
        {
            continue;
        }

        // Normalize world-space slope bias by each cascade's depth range to avoid split discontinuities.
        const float minimumWorldBias = 0.15;
        float minimumBias = minimumWorldBias / max(Shadow.CascadeDepthRange[cascadeIndex], 1.0e-4);
        float bias = max(minimumBias * (1.0 - dot(normal, lightDirection)), minimumBias * 0.25);
        usedCascade = cascadeIndex;
        return SampleShadowCascade(cascadeIndex, shadowUV, shadowCoords.z, bias);
    }
    // Uncovered points default to lit.
    usedCascade = 4u;
    return 1.0;
}

// Debug index 4 indicates that no cascade covers the point.
vec3 CascadeDebugColor(uint cascadeIndex)
{
    vec3 colors[5] = vec3[](
        vec3(0.85, 0.2, 0.2),
        vec3(0.2, 0.85, 0.2),
        vec3(0.25, 0.4, 0.95),
        vec3(0.9, 0.85, 0.2),
        vec3(0.2, 0.9, 0.9));
    return colors[cascadeIndex];
}
#endif
