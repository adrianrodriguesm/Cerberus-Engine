#ifndef CERBERUS_LIGHTING_GLSL
#define CERBERUS_LIGHTING_GLSL
#include "Shadow.glsl"

const float PI = 3.14159265358979323846;

struct DirectionalLight
{
    // xyz = direction from the surface toward the light, w = intensity.
    vec4 DirectionAndIntensity;
    vec4 Radiance;
};

layout(set = 0, binding = 3) uniform samplerCube EnvironmentRadiance;
layout(set = 0, binding = 4) uniform samplerCube EnvironmentIrradiance;

layout(std140, set = 0, binding = 5) uniform ForwardLightingData
{
    // x = SkyLight intensity, y = radiance display LOD.
    vec4 SkyLightParameters;
    // x = light count; y = cascade debug tint; z = approximate meshlet debug tint; w = 1 skips shadows.
    uvec4 DirectionalLightParameters;
    DirectionalLight DirectionalLights[4];
} Lighting;

vec3 FresnelSchlick(float cosine, vec3 reflectanceAtNormalIncidence)
{
    return reflectanceAtNormalIncidence +
        (vec3(1.0) - reflectanceAtNormalIncidence) * pow(1.0 - clamp(cosine, 0.0, 1.0), 5.0);
}

float GGXDistribution(float normalDotHalf, float alpha)
{
    float alphaSquared = alpha * alpha;
    float denominator = normalDotHalf * normalDotHalf * (alphaSquared - 1.0) + 1.0;
    return alphaSquared / max(PI * denominator * denominator, 1.0e-6);
}

float SmithGGXMasking(float normalDotDirection, float alpha)
{
    float alphaSquared = alpha * alpha;
    float directionSquared = normalDotDirection * normalDotDirection;
    float denominator = normalDotDirection + sqrt(max(
        alphaSquared + (1.0 - alphaSquared) * directionSquared,
        0.0));
    return (2.0 * normalDotDirection) / max(denominator, 1.0e-6);
}

vec3 EvaluatePBR(
    vec3 viewDirection,
    vec3 lightDirection,
    vec3 normal,
    vec3 albedo,
    float roughness,
    float metalness)
{
    float normalDotView = max(dot(normal, viewDirection), 0.0);
    float normalDotLight = max(dot(normal, lightDirection), 0.0);
    if (normalDotView <= 0.0 || normalDotLight <= 0.0)
    {
        return vec3(0.0);
    }

    vec3 halfVector = normalize(viewDirection + lightDirection);
    float normalDotHalf = max(dot(normal, halfVector), 0.0);
    float viewDotHalf = max(dot(viewDirection, halfVector), 0.0);
    float alpha = roughness * roughness;

    float distribution = GGXDistribution(normalDotHalf, alpha);
    float geometry =
        SmithGGXMasking(normalDotView, alpha) *
        SmithGGXMasking(normalDotLight, alpha);
    vec3 reflectanceAtNormalIncidence = mix(vec3(0.04), albedo, metalness);
    vec3 fresnel = FresnelSchlick(viewDotHalf, reflectanceAtNormalIncidence);

    vec3 specular = distribution * geometry * fresnel /
        max(4.0 * normalDotView * normalDotLight, 1.0e-6);
    vec3 diffuse = (vec3(1.0) - fresnel) *
        (1.0 - metalness) * albedo / PI;
    return diffuse + specular;
}

struct PBRSurface
{
    vec3 Albedo;
    vec3 Normal;
    float Roughness;
    float Metalness;
};

vec3 EvaluateDirectionalLight(DirectionalLight light, vec3 viewDirection, PBRSurface surface, float shadowFactor)
{
    vec3 lightDirection = normalize(light.DirectionAndIntensity.xyz);
    float normalDotLight = max(dot(surface.Normal, lightDirection), 0.0);
    return EvaluatePBR(viewDirection, lightDirection, surface.Normal, surface.Albedo,
        surface.Roughness, surface.Metalness) * normalDotLight *
        light.Radiance.rgb * light.DirectionAndIntensity.w * shadowFactor;
}

vec3 EvaluateDirectionalLighting(vec3 viewDirection, PBRSurface surface, vec3 worldPosition, vec3 cameraPosition, out uint debugCascade)
{
    vec3 radiance = vec3(0.0);
    uint lightCount = min(Lighting.DirectionalLightParameters.x, 4u);
    // Only the primary light casts shadows; resolve its visibility before the loop.
    float shadowFactor = 1.0;
    debugCascade = 4u;
    if (lightCount > 0u)
    {
        DirectionalLight primaryLight = Lighting.DirectionalLights[0];
        vec3 lightDirection = normalize(primaryLight.DirectionAndIntensity.xyz);
        float distanceFromCamera = length(worldPosition - cameraPosition);
        if (Lighting.DirectionalLightParameters.w == 0u)
        {
            shadowFactor = EvaluateShadow(worldPosition, surface.Normal, lightDirection, distanceFromCamera, debugCascade);
        }
    }
    for (uint lightIndex = 0u; lightIndex < lightCount; ++lightIndex)
    {
        radiance += EvaluateDirectionalLight(Lighting.DirectionalLights[lightIndex], viewDirection, surface, shadowFactor);
        shadowFactor = 1.0;
    }
    return radiance;
}

vec3 EvaluateImageBasedLighting(vec3 viewDirection, PBRSurface surface)
{
    float skyIntensity = Lighting.SkyLightParameters.x;
    vec3 reflectanceAtNormalIncidence = mix(vec3(0.04), surface.Albedo, surface.Metalness);
    float normalDotView = max(dot(surface.Normal, viewDirection), 0.0);
    vec3 fresnel = FresnelSchlick(normalDotView, reflectanceAtNormalIncidence);
    vec3 diffuseIBL = texture(EnvironmentIrradiance, surface.Normal).rgb *
        surface.Albedo * (1.0 - surface.Metalness) * (vec3(1.0) - fresnel);
    vec3 reflectionDirection = reflect(-viewDirection, surface.Normal);
    float radianceMipCount = float(textureQueryLevels(EnvironmentRadiance));
    vec3 specularIBL = textureLod(
        EnvironmentRadiance,
        reflectionDirection,
        surface.Roughness * max(radianceMipCount - 1.0, 0.0)).rgb * fresnel;
    return (diffuseIBL + specularIBL) * skyIntensity;
}
#endif
