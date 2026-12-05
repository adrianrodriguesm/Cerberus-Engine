#ifndef CERBERUS_COMMON_HZB_TEST_GLSL
#define CERBERUS_COMMON_HZB_TEST_GLSL

#extension GL_EXT_buffer_reference2 : require

// Camera data must match the frame that generated the sampled HZB.
struct HZBTestView
{
    mat4 View; // world -> view space
    float P00; // projection[0][0]
    float P11; // projection[1][1]
    float Proj22; // projection[2][2]
    float Proj32; // projection[3][2]
    float ZNear;
    float _Padding0;
    float _Padding1;
    float _Padding2;
};

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer HZBTestViewBuffer
{
    HZBTestView Values[];
};

// Projected sphere bounds (Mara & McGuire, 2013); skip spheres crossing the near plane.
bool ProjectSphereToHZBUV(vec3 viewSpaceCenter, float radius, float zNear, float P00, float P11, out vec4 screenBoundsUV)
{
    vec3 forwardPositiveCenter = vec3(viewSpaceCenter.x, viewSpaceCenter.y, -viewSpaceCenter.z);
    if (forwardPositiveCenter.z < radius + zNear)
    {
        return false;
    }

    vec3 centerTimesRadius = forwardPositiveCenter * radius;
    float depthSquaredMinusRadiusSquared = forwardPositiveCenter.z * forwardPositiveCenter.z - radius * radius;

    float vx = sqrt(forwardPositiveCenter.x * forwardPositiveCenter.x + depthSquaredMinusRadiusSquared);
    float minx = (vx * forwardPositiveCenter.x - centerTimesRadius.z) / (vx * forwardPositiveCenter.z + centerTimesRadius.x);
    float maxx = (vx * forwardPositiveCenter.x + centerTimesRadius.z) / (vx * forwardPositiveCenter.z - centerTimesRadius.x);

    float vy = sqrt(forwardPositiveCenter.y * forwardPositiveCenter.y + depthSquaredMinusRadiusSquared);
    float miny = (vy * forwardPositiveCenter.y - centerTimesRadius.z) / (vy * forwardPositiveCenter.z + centerTimesRadius.y);
    float maxy = (vy * forwardPositiveCenter.y + centerTimesRadius.z) / (vy * forwardPositiveCenter.z - centerTimesRadius.y);

    vec4 projectedBounds = vec4(minx * P00, miny * P11, maxx * P00, maxy * P11);
    // Convert projected bounds to UVs using the existing Y convention.
    screenBoundsUV = projectedBounds.xwzy * vec4(0.5, -0.5, 0.5, -0.5) + vec4(0.5);
    return true;
}

// Use maximum depth, never an interpolated average, for conservative occlusion.
float SampleHZBMax(sampler2D hzb, vec2 uv, int selectedMip, vec2 selectedMipSize, bool useMinmaxSampler)
{
    if (useMinmaxSampler)
    {
        return textureLod(hzb, uv, float(selectedMip)).r;
    }

    vec2 texCoord = uv * selectedMipSize - 0.5;
    ivec2 maxCoord = ivec2(selectedMipSize) - ivec2(1);
    ivec2 i0 = clamp(ivec2(floor(texCoord)), ivec2(0), maxCoord);
    ivec2 i1 = clamp(i0 + ivec2(1), ivec2(0), maxCoord);
    return max(
        max(texelFetch(hzb, ivec2(i0.x, i0.y), selectedMip).r, texelFetch(hzb, ivec2(i1.x, i0.y), selectedMip).r),
        max(texelFetch(hzb, ivec2(i0.x, i1.y), selectedMip).r, texelFetch(hzb, ivec2(i1.x, i1.y), selectedMip).r));
}

bool IsOccludedByHZB(vec4 worldSphere, HZBTestView testView, sampler2D hzb, vec2 hzbMip0Size, uint hzbMipCount, bool useMinmaxSampler)
{
    vec3 viewSpaceCenter = (testView.View * vec4(worldSphere.xyz, 1.0)).xyz;

    vec4 screenBoundsUV;
    bool hasValidScreenBounds = ProjectSphereToHZBUV(viewSpaceCenter, worldSphere.w, testView.ZNear, testView.P00, testView.P11, screenBoundsUV);
    if (!hasValidScreenBounds)
    {
        return false;
    }

    vec2 screenExtentUV = max(screenBoundsUV.zw - screenBoundsUV.xy, vec2(0.0));
    float projectedExtentInTexels = max(screenExtentUV.x * hzbMip0Size.x, screenExtentUV.y * hzbMip0Size.y);
    int selectedMip = int(clamp(ceil(log2(max(projectedExtentInTexels, 1.0))), 0.0, float(hzbMipCount - 1u)));
    vec2 selectedMipSize = max(hzbMip0Size / float(1u << selectedMip), vec2(1.0));
    vec2 screenCenterUV = (screenBoundsUV.xy + screenBoundsUV.zw) * 0.5;

    float farthestOccluderDepth = SampleHZBMax(hzb, screenCenterUV, selectedMip, selectedMipSize, useMinmaxSampler);

    // Convert the nearest sphere depth to the same projected depth convention as SceneDepth.
    float nearestSphereViewZ = viewSpaceCenter.z + worldSphere.w;
    float nearestSphereDepth = (testView.Proj22 * nearestSphereViewZ + testView.Proj32) / max(-nearestSphereViewZ, 1e-4);

    return nearestSphereDepth > farthestOccluderDepth;
}

#endif // CERBERUS_COMMON_HZB_TEST_GLSL
