#type compute
#version 450 core
// Physically Based Rendering
// Copyright (c) 2017-2018 Michał Siejak
// Converts equirectangular (lat-long) projection texture into a cubemap

const float PI = 3.141592;

layout(binding = 0, rgba32f) restrict writeonly uniform imageCube o_CubeMap;
layout(binding = 1) uniform sampler2D u_EquirectangularTex;

// Map a cubemap texel to a sampling direction using the OpenGL face convention.
vec3 GetCubeMapDirection()
{
    vec2 textureUV = gl_GlobalInvocationID.xy / vec2(imageSize(o_CubeMap));
    vec2 uv = 2.0 * vec2(textureUV.x, textureUV.y) - vec2(1.0);

    vec3 cubeDirection;
    if (gl_GlobalInvocationID.z == 0)
    {
        cubeDirection = vec3(  1.0, -uv.y, -uv.x); // Right
    }
    else if (gl_GlobalInvocationID.z == 1)
    {
        cubeDirection = vec3( -1.0, -uv.y,  uv.x); // Left
    }
    else if (gl_GlobalInvocationID.z == 2)
    {
        cubeDirection = vec3( uv.x,  1.0, uv.y);   // Top
    }
    else if (gl_GlobalInvocationID.z == 3)
    {
        cubeDirection = vec3( uv.x, -1.0,  -uv.y); // Bottom
    }
    else if (gl_GlobalInvocationID.z == 4)
    {
        cubeDirection = vec3( uv.x, -uv.y,   1.0); // Front
    }
    else if (gl_GlobalInvocationID.z == 5)
    {
        cubeDirection = vec3(-uv.x, -uv.y,  -1.0); // Back
    }
    return normalize(cubeDirection);
}

layout(local_size_x = 32, local_size_y = 32, local_size_z = 1) in;
void main()
{
	vec3 cubeDirection = GetCubeMapDirection();

    // Convert Cartesian direction vector to spherical coordinates.
	// https://en.wikipedia.org/wiki/Spherical_coordinate_system#Cartesian_coordinates
	float phi = atan(cubeDirection.z, cubeDirection.x);
	float theta = acos(cubeDirection.y);
    vec2 uv = vec2(phi / (2.0 * PI) + 0.5, theta / PI);

	vec4 color = texture(u_EquirectangularTex, uv);
	imageStore(o_CubeMap, ivec3(gl_GlobalInvocationID), color);
}
