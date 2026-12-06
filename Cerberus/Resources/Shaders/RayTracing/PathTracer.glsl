#ifndef CERBERUS_RT_PATH_TRACER_GLSL
#define CERBERUS_RT_PATH_TRACER_GLSL

layout(std140, set = 0, binding = 8) uniform PathTracerData
{
    // x = accumulated samples, y = max bounces, z = denoiser frame index, w = SVGF enabled.
    uvec4 Parameters;

    // x = exposure, y = firefly luminance limit (nonpositive disables); z/w unused.
    vec4 Presentation;
} PathTracer;

#endif // CERBERUS_RT_PATH_TRACER_GLSL
