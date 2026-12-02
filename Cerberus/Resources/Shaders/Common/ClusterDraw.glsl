#ifndef CERBERUS_COMMON_CLUSTER_DRAW_GLSL
#define CERBERUS_COMMON_CLUSTER_DRAW_GLSL

// No #include here: the engine's include resolver only tracks the original,
// unresolved #include string when chasing a nested include, so a relative
// include from inside an already-relatively-included file like this one
// resolves against the wrong base directory. Every caller (the raster
// vertex shaders) must include VertexPulling.glsl, InstanceData.glsl,
// MeshletData.glsl and IndexBuffer.glsl itself before this file, same as
// every other Common/*.glsl header's convention.

// Same clip-space position for all 3 vertices of a discarded (padding)
// triangle: zero area and outside every clip plane, so the rasterizer
// produces no fragments regardless of winding or viewport -- simpler and
// more portable than relying on NaN propagation through clipping, which
// IEEE leaves implementation-defined.
const vec4 CLUSTER_DISCARD_POSITION = vec4(2.0, 2.0, 2.0, 1.0);

// Resolves gl_InstanceIndex/gl_VertexIndex for the cluster-instanced draw
// (design point C): gl_InstanceIndex selects a VisibleMeshlet slot instead of
// an instance directly, and gl_VertexIndex selects one of a meshlet's fixed
// MAX_MESHLET_TRIANGLES * 3 vertex slots, most of which are unused padding
// for any meshlet with fewer triangles. outInstance is always valid (needed
// for transform/material either way); outDiscarded means this vertex is
// padding -- the caller writes CLUSTER_DISCARD_POSITION for gl_Position and
// skips everything else that would otherwise read outVertex.
void LoadClusterVertex(
    VisibleMeshletBuffer visibleMeshlets,
    InstanceDataBuffer instances,
    MeshletRangeBuffer meshletRanges,
    IndexUIntBuffer indexBuffer,
    VertexFloatBuffer vertexBuffer,
    out GPUInstanceData outInstance,
    out SurfaceVertex outVertex,
    out bool outDiscarded)
{
    VisibleMeshlet visible = visibleMeshlets.Values[gl_InstanceIndex];
    outInstance = instances.Values[visible.InstanceIndex];
    MeshletRange range = meshletRanges.Values[outInstance.MeshletOffset + visible.MeshletIndex];

    uint triangle = uint(gl_VertexIndex) / 3u;
    outDiscarded = triangle >= range.TriangleCount;
    if (outDiscarded)
    {
        outVertex.Position = vec3(0.0);
        outVertex.Normal = vec3(0.0);
        outVertex.Tangent = vec3(0.0);
        outVertex.Binormal = vec3(0.0);
        outVertex.TexCoord = vec2(0.0);
        return;
    }

    uvec3 indices = LoadTriangleIndices(indexBuffer, outInstance.FirstIndex + range.FirstIndex, outInstance.VertexOffset, triangle);
    uint vertexIndex = indices[uint(gl_VertexIndex) % 3u];
    outVertex = LoadSurfaceVertex(vertexBuffer, vertexIndex);
}

#endif // CERBERUS_COMMON_CLUSTER_DRAW_GLSL
