#ifndef CERBERUS_COMMON_CULL_VIEW_GLSL
#define CERBERUS_COMMON_CULL_VIEW_GLSL

#extension GL_EXT_buffer_reference2 : require

// Matches the CPU CullView layout; one entry per camera or shadow cascade.
struct CullView
{
    mat4 ViewProjection; // debug-only here; InstanceCull.comp only reads the rest
    vec4 FrustumPlanes[6]; // Left, Right, Bottom, Top, Near, Far; xyz = unit normal, w = distance
    // xyz = camera position (perspective) or unit view direction (orthographic); w unused.
    vec4 ConeTestReference;
    uint Flags;
    uint _Padding0;
    uint _Padding1;
    uint _Padding2;
};

const uint CULL_VIEW_SKIP_NEAR_PLANE = 1u;
const uint CULL_VIEW_ORTHOGRAPHIC = 2u;
// Matches the CPU frustum plane order.
const uint CULL_VIEW_NEAR_PLANE_INDEX = 4u;

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer CullViewBuffer
{
    CullView Values[];
};

// Shadow cascades skip the near plane to retain casters outside the cascade slice.
bool IsSphereOutsideFrustum(vec4 sphere, CullView view)
{
    for (uint planeIndex = 0; planeIndex < 6; ++planeIndex)
    {
        if (planeIndex == CULL_VIEW_NEAR_PLANE_INDEX && (view.Flags & CULL_VIEW_SKIP_NEAR_PLANE) != 0u)
        {
            continue;
        }

        vec4 plane = view.FrustumPlanes[planeIndex];
        float signedPlaneDistance = dot(plane.xyz, sphere.xyz) + plane.w;
        if (signedPlaneDistance < -sphere.w)
        {
            return true;
        }
    }
    return false;
}

// Apex-free meshoptimizer cone test; worldConeAxis must be normalized.
bool IsMeshletBackfaceCulled(vec4 worldSphere, vec3 worldConeAxis, float coneCutoff, CullView view)
{
    if ((view.Flags & CULL_VIEW_ORTHOGRAPHIC) != 0u)
    {
        return dot(view.ConeTestReference.xyz, worldConeAxis) >= coneCutoff;
    }
    vec3 cameraToSphereCenter = worldSphere.xyz - view.ConeTestReference.xyz;
    float centerDistance = length(cameraToSphereCenter);
    return dot(cameraToSphereCenter, worldConeAxis) >= coneCutoff * centerDistance + worldSphere.w;
}

#endif // CERBERUS_COMMON_CULL_VIEW_GLSL
