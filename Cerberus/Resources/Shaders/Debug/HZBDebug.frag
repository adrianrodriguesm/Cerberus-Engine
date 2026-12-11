#version 450

// Read the selected HZB mip as a storage image in GENERAL layout.

layout(r32f, set = 0, binding = 0) uniform readonly image2D HZB;

layout(push_constant) uniform u_HZBDebug
{
    float Near;
    float Far;
} HZBDebug;

layout(location = 0) in vec2 v_TexCoord;
layout(location = 0) out vec4 o_Color;

float LinearizeDepth(float depth, float near, float far)
{
    return (near * far) / (far - depth * (far - near));
}

void main()
{
    ivec2 size = imageSize(HZB);
    ivec2 coord = clamp(ivec2(v_TexCoord * vec2(size)), ivec2(0), size - ivec2(1));
    float depth = imageLoad(HZB, coord).r;

    float linearDepth = LinearizeDepth(depth, HZBDebug.Near, HZBDebug.Far);
    float normalized = clamp(linearDepth / HZBDebug.Far, 0.0, 1.0);

    o_Color = vec4(vec3(normalized), 1.0);
}
