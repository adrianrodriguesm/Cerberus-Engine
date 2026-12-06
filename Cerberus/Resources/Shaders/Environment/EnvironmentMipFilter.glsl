#type compute
#version 450 core
// Physically Based Rendering
// Copyright (c) 2017-2018 Michał Siejak
// Pre-filters environment cube map using GGX NDF importance sampling.
// Part of specular IBL split-sum approximation.

const float PI = 3.141592;
const float TwoPI = 2 * PI;
const float Epsilon = 0.00001;

const uint NumSamples = 1024;
const float InvNumSamples = 1.0 / float(NumSamples);

const int NumMipLevels = 1;
layout(binding = 0, rgba32f) restrict writeonly uniform imageCube outputTexture;
layout(binding = 1) uniform samplerCube inputTexture;

layout (push_constant) uniform Uniforms
{
	float Roughness;
} u_Uniforms;

#define PARAM_ROUGHNESS u_Uniforms.Roughness

// Compute Van der Corput radical inverse
// See: http://holger.dammertz.org/stuff/notes_HammersleyOnHemisphere.html
float RadicalInverse_VdC(uint bits)
{
	bits = (bits << 16u) | (bits >> 16u);
	bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
	bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
	bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
	bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
	return float(bits) * 2.3283064365386963e-10; // / 0x100000000
}

// Sample i-th point from Hammersley point set of NumSamples points total.
vec2 SampleHammersley(uint i)
{
	return vec2(i * InvNumSamples, RadicalInverse_VdC(i));
}

// Sample the GGX half-vector; see Tobias Franke, Notes on Importance Sampling.
vec3 SampleGGX(float u1, float u2, float roughness)
{
	float alpha = roughness * roughness;

	float cosTheta = sqrt((1.0 - u2) / (1.0 + (alpha*alpha - 1.0) * u2));
	float sinTheta = sqrt(1.0 - cosTheta*cosTheta); // Trig. identity
	float phi = TwoPI * u1;

	// Convert to Cartesian upon return.
	return vec3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
}

// GGX/Towbridge-Reitz normal distribution function.
// Uses Disney's reparametrization of alpha = roughness^2.
float NdfGGX(float cosLh, float roughness)
{
	float alpha   = roughness * roughness;
	float alphaSq = alpha * alpha;

	float denom = (cosLh * cosLh) * (alphaSq - 1.0) + 1.0;
	return alphaSq / (PI * denom * denom);
}

vec3 GetCubeMapDirection()
{
    vec2 textureUV = gl_GlobalInvocationID.xy / vec2(imageSize(outputTexture));
    vec2 uv = 2.0 * vec2(textureUV.x, 1.0 - textureUV.y) - vec2(1.0);

    vec3 cubeDirection;
    if (gl_GlobalInvocationID.z == 0)
    {
        cubeDirection = vec3(  1.0, uv.y, -uv.x);
    }
    else if (gl_GlobalInvocationID.z == 1)
    {
        cubeDirection = vec3( -1.0, uv.y,  uv.x);
    }
    else if (gl_GlobalInvocationID.z == 2)
    {
        cubeDirection = vec3( uv.x,  1.0, -uv.y);
    }
    else if (gl_GlobalInvocationID.z == 3)
    {
        cubeDirection = vec3( uv.x, -1.0,  uv.y);
    }
    else if (gl_GlobalInvocationID.z == 4)
    {
        cubeDirection = vec3( uv.x, uv.y,   1.0);
    }
    else if (gl_GlobalInvocationID.z == 5)
    {
        cubeDirection = vec3(-uv.x, uv.y,  -1.0);
    }
    return normalize(cubeDirection);
}

void ComputeBasisVectors(const vec3 N, out vec3 S, out vec3 T)
{
	// Branchless select non-degenerate T.
	T = cross(N, vec3(0.0, 1.0, 0.0));
	T = mix(cross(N, vec3(1.0, 0.0, 0.0)), T, step(Epsilon, dot(T, T)));

	T = normalize(T);
	S = normalize(cross(N, T));
}

vec3 TangentToWorld(const vec3 v, const vec3 N, const vec3 S, const vec3 T)
{
	return S * v.x + T * v.y + N * v.z;
}

layout(local_size_x=32, local_size_y=32, local_size_z=1) in;
void main(void)
{
	ivec2 outputSize = imageSize(outputTexture);
	if (gl_GlobalInvocationID.x >= outputSize.x || gl_GlobalInvocationID.y >= outputSize.y)
	{
		return;
	}


	vec2 inputSize = vec2(textureSize(inputTexture, 0));
	float texelSolidAngle = 4.0 * PI / (6 * inputSize.x * inputSize.y);

	// Approximation: Assume zero viewing angle (isotropic reflections).
	vec3 N = GetCubeMapDirection();
	vec3 Lo = N;

	vec3 S, T;
	ComputeBasisVectors(N, S, T);

	vec3 color = vec3(0);
	float weight = 0;

	// GGX importance sampling weighted by the incident cosine.
	for (uint i = 0; i < NumSamples; i++)
	{
		vec2 u = SampleHammersley(i);
		vec3 Lh = TangentToWorld(SampleGGX(u.x, u.y, PARAM_ROUGHNESS), N, S, T);

		vec3 Li = 2.0 * dot(Lo, Lh) * Lh - Lo;

		float cosLi = dot(N, Li);
		if (cosLi > 0.0)
		{
			// Use Mipmap Filtered Importance Sampling to improve convergence.
			// See: https://developer.nvidia.com/gpugems/GPUGems3/gpugems3_ch20.html, section 20.4

			float cosLh = max(dot(N, Lh), 0.0);

			// The half-vector to incident-direction PDF contributes a factor of 1/4 when N = V.
			float pdf = NdfGGX(cosLh, PARAM_ROUGHNESS) * 0.25;

			float sampleSolidAngle = 1.0 / (NumSamples * pdf);

			float mipLevel = max(0.5 * log2(sampleSolidAngle / texelSolidAngle) + 1.0, 0.0);

			color  += textureLod(inputTexture, Li, mipLevel).rgb * cosLi;
			weight += cosLi;
		}
	}
	color /= weight;

	imageStore(outputTexture, ivec3(gl_GlobalInvocationID), vec4(color, 1.0));
}
