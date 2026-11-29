#version 450

#extension GL_EXT_buffer_reference2 : require

// Mirrors cerberus::DebugLineVertex (Renderer/Debug/DebugLineRenderer.h)
// exactly, including the explicit padding.
struct DebugLineVertex
{
    vec3 Position;
    float Padding0;
    vec4 Color;
};

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer DebugLineVertexBuffer
{
    DebugLineVertex Values[];
};

layout(std140, set = 0, binding = 0) uniform CameraData
{
    mat4 ViewProjection;
    mat4 InverseViewProjection;
    vec4 CameraPosition;
    vec4 Presentation;
} Camera;

layout(push_constant) uniform u_DebugLine
{
    DebugLineVertexBuffer Vertices;
} DebugLine;

layout(location = 0) out vec4 v_Color;

void main()
{
    DebugLineVertex vertex = DebugLine.Vertices.Values[gl_VertexIndex];
    v_Color = vertex.Color;
    gl_Position = Camera.ViewProjection * vec4(vertex.Position, 1.0);
}
