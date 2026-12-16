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

// Keep the meshoptimizer cone and sphere in local space: an affine transform
// can change the cone aperture, but preserves facing for positive determinants.
bool IsMeshletBackfaceCulled(vec4 localSphere, vec3 localConeAxis, float coneCutoff,
    CullView view, mat3 worldToLocal, vec3 worldTranslation)
{
    // Meshoptimizer uses a cutoff of 1 for cones that cannot reject safely.
    if (coneCutoff >= 1.0)
    {
        return false;
    }

    if ((view.Flags & CULL_VIEW_ORTHOGRAPHIC) != 0u)
    {
        vec3 localViewDirection = worldToLocal * view.ConeTestReference.xyz;
        float directionLength = length(localViewDirection);
        return directionLength > 0.0 && dot(localViewDirection, localConeAxis) >= coneCutoff * directionLength;
    }

    vec3 localCameraPosition = worldToLocal * (view.ConeTestReference.xyz - worldTranslation);
    vec3 cameraToSphereCenter = localSphere.xyz - localCameraPosition;
    float centerDistance = length(cameraToSphereCenter);
    return dot(cameraToSphereCenter, localConeAxis) >= coneCutoff * centerDistance + localSphere.w;
}

#endif // CERBERUS_COMMON_CULL_VIEW_GLSL
