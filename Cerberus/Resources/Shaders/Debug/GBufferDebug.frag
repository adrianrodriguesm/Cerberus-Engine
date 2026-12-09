#version 450

#include "../Common/Octahedral.glsl"

layout(set = 0, binding = 0) uniform sampler2D GBufferAlbedo;
layout(set = 0, binding = 1) uniform sampler2D GBufferNormal;
layout(set = 0, binding = 2) uniform sampler2D GBufferRoughnessMetalness;

// Channel: 0 = Albedo, 1 = Normal, 2 = Roughness/Metalness.
layout(push_constant) uniform u_GBufferDebug
{
    uint Channel;
} Debug;

layout(location = 0) in vec2 v_TexCoord;
layout(location = 0) out vec4 o_Color;

void main()
{
    if (Debug.Channel == 0u)
    {
        o_Color = vec4(texture(GBufferAlbedo, v_TexCoord).rgb, 1.0);
    }
    else if (Debug.Channel == 1u)
    {
        vec3 normal = OctDecode(texture(GBufferNormal, v_TexCoord).rg);
        o_Color = vec4(normal * 0.5 + 0.5, 1.0);
    }
    else
    {
        vec2 roughnessMetalness = texture(GBufferRoughnessMetalness, v_TexCoord).rg;
        o_Color = vec4(roughnessMetalness, 0.0, 1.0);
    }
}
