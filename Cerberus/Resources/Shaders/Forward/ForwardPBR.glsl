#extension GL_EXT_nonuniform_qualifier : require

#include "../Common/MaterialEvaluation.glsl"
#include "../Common/AlphaTest.glsl"
#include "../Common/Lighting.glsl"

layout(std140, set = 0, binding = 0) uniform CameraData
{
    mat4 ViewProjection;
    mat4 InverseViewProjection;
    vec4 CameraPosition;
    vec4 Presentation;
} Camera;

layout(location = 0) in vec3 v_WorldPosition;
layout(location = 1) in vec3 v_WorldNormal;
layout(location = 2) in vec3 v_WorldTangent;
layout(location = 3) in vec3 v_WorldBinormal;
layout(location = 4) in vec2 v_TexCoord;
layout(location = 5) flat in uint v_MaterialIndex;
layout(location = 6) flat in uint v_VertexIndex; // see ForwardPBR.vert's comment

layout(location = 0) out vec4 o_Color;

// Vertex-index groups approximate meshlet membership; they are not actual meshlet IDs.
// Knuth multiplicative hash, cheap and well-distributed for an unbounded index.
vec3 MeshletDebugColor(uint meshletIndex)
{
    uint hashed = meshletIndex * 2654435761u;
    return vec3(float((hashed >> 16u) & 255u), float((hashed >> 8u) & 255u), float(hashed & 255u)) / 255.0;
}

void main()
{
    GPUMaterialData material = MaterialBuffer.Materials[v_MaterialIndex];
    vec4 baseColor = SampleMaterialAlbedo(material, v_TexCoord);
#ifdef CERBERUS_MASKED
    AlphaTest(material, v_TexCoord, baseColor.a);
#endif
    vec2 roughnessMetalness = SampleRoughnessMetalness(material, v_TexCoord);
    PBRSurface surface;
    surface.Albedo = baseColor.rgb;
    surface.Normal = EvaluateMaterialNormal(material, v_TexCoord, v_WorldNormal, v_WorldTangent, v_WorldBinormal, gl_FrontFacing);
    surface.Roughness = roughnessMetalness.x;
    surface.Metalness = roughnessMetalness.y;

    vec3 viewDirection = normalize(Camera.CameraPosition.xyz - v_WorldPosition);
    uint debugCascade;
    vec3 radiance = EvaluateDirectionalLighting(viewDirection, surface, v_WorldPosition, Camera.CameraPosition.xyz, debugCascade);
    radiance += EvaluateImageBasedLighting(viewDirection, surface);
    radiance += EvaluateMaterialEmission(material, v_TexCoord, surface.Albedo);

    if (Lighting.DirectionalLightParameters.y != 0u)
    {
        o_Color = vec4(CascadeDebugColor(debugCascade), 1.0);
        return;
    }

    if (Lighting.DirectionalLightParameters.z != 0u)
    {
        o_Color = vec4(MeshletDebugColor(v_VertexIndex / 64u), 1.0);
        return;
    }

    // Composite handles exposure, tone mapping and gamma.
    o_Color = vec4(radiance, 1.0);
}
