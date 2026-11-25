#ifndef CERBERUS_COMMON_CULL_VIEW_GLSL
#define CERBERUS_COMMON_CULL_VIEW_GLSL

#extension GL_EXT_buffer_reference2 : require

// Mirrors cerberus::CullView (Renderer/Culling/InstanceCulling.h) exactly --
// one entry per culled view (main camera + one per shadow cascade). See
// docs/tasks/T6-hybrid-gpu-instance-culling.md.
struct CullView
{
    mat4 ViewProjection; // debug-only here; InstanceCull.comp only reads the rest
    vec4 FrustumPlanes[6]; // Left, Right, Bottom, Top, Near, Far; xyz = unit normal, w = distance
    uint Flags;
    uint _Padding0;
    uint _Padding1;
    uint _Padding2;
};

const uint CULL_VIEW_SKIP_NEAR_PLANE = 1u;
// Index of the Near plane in FrustumPlanes, matching BuildCullView's order.
const uint CULL_VIEW_NEAR_PLANE_INDEX = 4u;

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer CullViewBuffer
{
    CullView Values[];
};

// True when sphere (xyz center, w radius) is fully outside at least one of
// view's frustum planes (CullView_SkipNearPlane skips the Near plane, for
// shadow cascades -- casters between the light and the cascade's near slice
// must still cast a shadow).
bool IsSphereOutsideFrustum(vec4 sphere, CullView view)
{
    for (uint planeIndex = 0; planeIndex < 6; ++planeIndex)
    {
        if (planeIndex == CULL_VIEW_NEAR_PLANE_INDEX && (view.Flags & CULL_VIEW_SKIP_NEAR_PLANE) != 0u)
            continue;

        vec4 plane = view.FrustumPlanes[planeIndex];
        float distance = dot(plane.xyz, sphere.xyz) + plane.w;
        if (distance < -sphere.w)
            return true;
    }
    return false;
}

#endif // CERBERUS_COMMON_CULL_VIEW_GLSL
