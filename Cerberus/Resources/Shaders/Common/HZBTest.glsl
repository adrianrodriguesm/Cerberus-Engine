#ifndef CERBERUS_COMMON_HZB_TEST_GLSL
#define CERBERUS_COMMON_HZB_TEST_GLSL

#extension GL_EXT_buffer_reference2 : require

// Mirrors cerberus::HZBTestView (Renderer/Culling/InstanceCulling.h) exactly
// -- the view+projection data an HZB occlusion test needs for whichever
// frame built the HZB it's testing against (last frame's for phase 1, this
// frame's own phase-1 build for phase 2).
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

// Mara & McGuire, "2D Polyhedral Bounds of a Clipped, Perspective-Projected
// 3D Sphere" (JCGT 2013), as used by zeux/niagara's projectSphere -- the
// exact screen-space (uv-space here, not clip-space) AABB of a view-space
// sphere's silhouette. viewPos must already have forward-positive Z
// (Cerberus's view space looks down -Z, so callers pass -viewPos.z).
// Returns false when the sphere crosses or is in front of the near plane;
// callers must then skip the HZB test and treat the sphere as visible.
bool ProjectSphereToHZBUV(vec3 viewPos, float radius, float zNear, float P00, float P11, out vec4 uvAABB)
{
    vec3 c = vec3(viewPos.x, viewPos.y, -viewPos.z);
    if (c.z < radius + zNear)
    {
        return false;
    }

    vec3 cr = c * radius;
    float czr2 = c.z * c.z - radius * radius;

    float vx = sqrt(c.x * c.x + czr2);
    float minx = (vx * c.x - cr.z) / (vx * c.z + cr.x);
    float maxx = (vx * c.x + cr.z) / (vx * c.z - cr.x);

    float vy = sqrt(c.y * c.y + czr2);
    float miny = (vy * c.y - cr.z) / (vy * c.z + cr.y);
    float maxy = (vy * c.y + cr.z) / (vy * c.z - cr.y);

    vec4 clipAABB = vec4(minx * P00, miny * P11, maxx * P00, maxy * P11);
    // Clip space [-1, 1] -> uv space [0, 1]; y flips (Vulkan NDC y is down).
    uvAABB = clipAABB.xwzy * vec4(0.5, -0.5, 0.5, -0.5) + vec4(0.5);
    return true;
}

// Samples the HZB (a single far-wins max reduction over its footprint) at
// uv/mip, using one bilinear fetch (hardware VK_SAMPLER_REDUCTION_MODE_MAX)
// or 4 explicit texelFetch + max otherwise -- same two paths HZBBuild.comp
// uses to build each mip, needed here too since a plain bilinear fetch
// without the reduction sampler could average in a nearer depth and make
// something seem occluded when it isn't.
float SampleHZBMax(sampler2D hzb, vec2 uv, int mip, vec2 mipSize, bool useMinmaxSampler)
{
    if (useMinmaxSampler)
    {
        return textureLod(hzb, uv, float(mip)).r;
    }

    vec2 texCoord = uv * mipSize - 0.5;
    ivec2 maxCoord = ivec2(mipSize) - ivec2(1);
    ivec2 i0 = clamp(ivec2(floor(texCoord)), ivec2(0), maxCoord);
    ivec2 i1 = clamp(i0 + ivec2(1), ivec2(0), maxCoord);
    return max(
        max(texelFetch(hzb, ivec2(i0.x, i0.y), mip).r, texelFetch(hzb, ivec2(i1.x, i0.y), mip).r),
        max(texelFetch(hzb, ivec2(i0.x, i1.y), mip).r, texelFetch(hzb, ivec2(i1.x, i1.y), mip).r));
}

// True when worldSphere is fully hidden behind geometry already in the HZB.
// testView/hzb describe whichever frame's HZB build is being tested against.
// Never occluded (returns false) when the sphere crosses the near plane --
// any doubt there must resolve towards visible.
bool IsOccludedByHZB(vec4 worldSphere, HZBTestView testView, sampler2D hzb, vec2 hzbMip0Size, uint hzbMipCount, bool useMinmaxSampler)
{
    vec3 viewPos = (testView.View * vec4(worldSphere.xyz, 1.0)).xyz;

    vec4 uvAABB;
    if (!ProjectSphereToHZBUV(viewPos, worldSphere.w, testView.ZNear, testView.P00, testView.P11, uvAABB))
    {
        return false;
    }

    vec2 uvSize = max(uvAABB.zw - uvAABB.xy, vec2(0.0));
    float texelSize = max(uvSize.x * hzbMip0Size.x, uvSize.y * hzbMip0Size.y);
    int mip = int(clamp(ceil(log2(max(texelSize, 1.0))), 0.0, float(hzbMipCount - 1u)));
    vec2 mipSize = max(hzbMip0Size / float(1u << mip), vec2(1.0));
    vec2 uvCenter = (uvAABB.xy + uvAABB.zw) * 0.5;

    float hzbDepth = SampleHZBMax(hzb, uvCenter, mip, mipSize, useMinmaxSampler);

    // Nearest point of the sphere along the view axis, converted to the same
    // clip-space depth convention SceneDepth (and so the HZB) stores.
    float nearestViewZ = viewPos.z + worldSphere.w;
    float nearestDepth = (testView.Proj22 * nearestViewZ + testView.Proj32) / max(-nearestViewZ, 1e-4);

    return nearestDepth > hzbDepth;
}

#endif // CERBERUS_COMMON_HZB_TEST_GLSL
