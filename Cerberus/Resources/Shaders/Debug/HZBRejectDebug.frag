#version 450

layout(location = 0) out vec4 o_Color;

// Depth-tested overlay highlights rejected geometry still visible against final SceneDepth; it does not write depth.
void main()
{
    o_Color = vec4(1.0, 0.0, 0.0, 0.5);
}
