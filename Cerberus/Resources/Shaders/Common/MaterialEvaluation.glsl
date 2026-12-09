#ifndef CERBERUS_MATERIAL_EVALUATION_GLSL
#define CERBERUS_MATERIAL_EVALUATION_GLSL
#include "RasterMaterial.glsl"

vec2 SampleRoughnessMetalness(GPUMaterialData material, vec2 uv)
{
    bool usesPackedMetalRoughness = material.Flags.x > 0.5;
    // Neutral samples preserve scalar-only materials and independently missing maps.
    vec4 roughnessSample = vec4(1.0);
    if (IsValidTextureIndex(material.TextureIndices.w))
    {
        roughnessSample = SampleMaterialTexture(material.TextureIndices.w, uv);
    }

    vec4 metalnessSample = vec4(1.0);
    if (usesPackedMetalRoughness && material.TextureIndices.z == material.TextureIndices.w)
    {
        metalnessSample = roughnessSample;
    }
    else if (IsValidTextureIndex(material.TextureIndices.z))
    {
        metalnessSample = SampleMaterialTexture(material.TextureIndices.z, uv);
    }

    vec2 textureFactors = usesPackedMetalRoughness
        ? vec2(roughnessSample.g, metalnessSample.b)
        : vec2(roughnessSample.r, metalnessSample.r);
    vec2 materialFactors = clamp(material.Parameters.xy, vec2(0.045, 0.0), vec2(1.0));
    return clamp(materialFactors * textureFactors, vec2(0.045, 0.0), vec2(1.0));
}

vec3 EvaluateMaterialNormal(GPUMaterialData material, vec2 uv, vec3 worldNormal, vec3 worldTangent, vec3 worldBinormal, bool frontFacing)
{
    vec3 normal = normalize(worldNormal);
    if (material.Parameters.w > 0.5 && IsValidTextureIndex(material.TextureIndices.y))
    {
        vec3 tangent = normalize(worldTangent - normal * dot(worldTangent, normal));
        vec3 referenceBinormal = normalize(worldBinormal);
        float tangentSign = dot(cross(normal, tangent), referenceBinormal) < 0.0 ? -1.0 : 1.0;
        vec3 binormal = tangentSign * normalize(cross(normal, tangent));
        vec4 normalSample = SampleMaterialTexture(material.TextureIndices.y, uv);
        vec2 tangentNormalXY = normalSample.xy * 2.0 - 1.0;
        float tangentNormalZ = material.Flags.y > 0.5
            ? sqrt(clamp(1.0 - dot(tangentNormalXY, tangentNormalXY), 0.0, 1.0))
            : normalSample.z * 2.0 - 1.0;
        vec3 tangentNormal = vec3(tangentNormalXY, tangentNormalZ);
        normal = normalize(mat3(tangent, binormal, normal) * tangentNormal);
    }

    return normal * ((material.AlphaParameters.z > 0.5 && !frontFacing) ? -1.0 : 1.0);
}

vec3 EvaluateMaterialEmission(GPUMaterialData material, vec2 uv, vec3 albedo)
{
    vec3 emissiveColor = albedo;
    if (IsValidTextureIndex(material.TextureIndices2.x))
    {
        emissiveColor = SampleMaterialTexture(material.TextureIndices2.x, uv).rgb;
    }
    return emissiveColor * max(material.Parameters.z, 0.0);
}

// Compute-shader counterparts of the three functions above: a compute invocation has no
// fragment quad to derive implicit texture LOD from, so every sample here takes explicit
// screen-space UV derivatives (SampleMaterialTextureGrad) instead of SampleMaterialTexture.
vec2 SampleRoughnessMetalnessGrad(GPUMaterialData material, vec2 uv, vec2 uvDx, vec2 uvDy)
{
    bool usesPackedMetalRoughness = material.Flags.x > 0.5;
    vec4 roughnessSample = vec4(1.0);
    if (IsValidTextureIndex(material.TextureIndices.w))
    {
        roughnessSample = SampleMaterialTextureGrad(material.TextureIndices.w, uv, uvDx, uvDy);
    }

    vec4 metalnessSample = vec4(1.0);
    if (usesPackedMetalRoughness && material.TextureIndices.z == material.TextureIndices.w)
    {
        metalnessSample = roughnessSample;
    }
    else if (IsValidTextureIndex(material.TextureIndices.z))
    {
        metalnessSample = SampleMaterialTextureGrad(material.TextureIndices.z, uv, uvDx, uvDy);
    }

    vec2 textureFactors = usesPackedMetalRoughness
        ? vec2(roughnessSample.g, metalnessSample.b)
        : vec2(roughnessSample.r, metalnessSample.r);
    vec2 materialFactors = clamp(material.Parameters.xy, vec2(0.045, 0.0), vec2(1.0));
    return clamp(materialFactors * textureFactors, vec2(0.045, 0.0), vec2(1.0));
}

vec3 EvaluateMaterialNormalGrad(
    GPUMaterialData material, vec2 uv, vec2 uvDx, vec2 uvDy,
    vec3 worldNormal, vec3 worldTangent, vec3 worldBinormal, bool frontFacing)
{
    vec3 normal = normalize(worldNormal);
    if (material.Parameters.w > 0.5 && IsValidTextureIndex(material.TextureIndices.y))
    {
        vec3 tangent = normalize(worldTangent - normal * dot(worldTangent, normal));
        vec3 referenceBinormal = normalize(worldBinormal);
        float tangentSign = dot(cross(normal, tangent), referenceBinormal) < 0.0 ? -1.0 : 1.0;
        vec3 binormal = tangentSign * normalize(cross(normal, tangent));
        vec4 normalSample = SampleMaterialTextureGrad(material.TextureIndices.y, uv, uvDx, uvDy);
        vec2 tangentNormalXY = normalSample.xy * 2.0 - 1.0;
        float tangentNormalZ = material.Flags.y > 0.5
            ? sqrt(clamp(1.0 - dot(tangentNormalXY, tangentNormalXY), 0.0, 1.0))
            : normalSample.z * 2.0 - 1.0;
        vec3 tangentNormal = vec3(tangentNormalXY, tangentNormalZ);
        normal = normalize(mat3(tangent, binormal, normal) * tangentNormal);
    }

    return normal * ((material.AlphaParameters.z > 0.5 && !frontFacing) ? -1.0 : 1.0);
}

vec3 EvaluateMaterialEmissionGrad(GPUMaterialData material, vec2 uv, vec2 uvDx, vec2 uvDy, vec3 albedo)
{
    vec3 emissiveColor = albedo;
    if (IsValidTextureIndex(material.TextureIndices2.x))
    {
        emissiveColor = SampleMaterialTextureGrad(material.TextureIndices2.x, uv, uvDx, uvDy).rgb;
    }
    return emissiveColor * max(material.Parameters.z, 0.0);
}
#endif
