#version 450

layout(location = 0) out vec4 o_Color;

// "Debug: visualize dropped-by-HZB meshlets" (T8 step 3). Paired with
// PreDepth.vert unchanged -- same vertex pulling/meshlet resolution, no
// material needed. Depth-tested (LessOrEqual) against the real final
// SceneDepth but never writes it, so this never affects the real HZB/shadow
// pipeline: a visible patch of this tint means the meshlet it was drawn for
// is NOT actually behind anything in the real depth buffer, despite being
// dropped as HZB-occluded -- a false-positive occlusion.
void main()
{
    o_Color = vec4(1.0, 0.0, 0.0, 0.5);
}
