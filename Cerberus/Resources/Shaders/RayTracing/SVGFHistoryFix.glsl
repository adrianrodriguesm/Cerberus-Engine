#type compute
#version 450 core

// NRD ReLAX-style history repair: fill short histories from accumulated neighbors.
// Read the interim history copy and write temporal color to avoid read/write hazards.

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

layout(binding = 0, rgba16f) writeonly uniform image2D u_OutTemporalColorDiff; // .rgb illum, .a variance
layout(binding = 1, rgba16f) writeonly uniform image2D u_OutTemporalColorSpec;
layout(binding = 2, rgba16f) readonly  uniform image2D u_InColorDiff;          // temporal result snapshot
layout(binding = 3, rgba16f) readonly  uniform image2D u_InColorSpec;
layout(binding = 4, rgba32f) readonly  uniform image2D u_MomentsDiff;          // .z history length
layout(binding = 5, rgba32f) readonly  uniform image2D u_MomentsSpec;
layout(binding = 6, rgba32f) readonly  uniform image2D u_NormalDepth;          // .xyz world normal, .w linear view Z
layout(binding = 7, rgba32f) readonly  uniform image2D u_PositionMeshID;       // .w uintBitsToFloat(meshID)

const uint  CERBERUS_SKY_MESH_ID = 0xFFFFFFFFu;
// History length at/above which the pass is a passthrough. Below it, the spatial
// fill ramps in (fully at historyLength = 1).
const float CERBERUS_HISTORY_FIX_THRESHOLD = 16.0;
// The gather uses approximately 9x9 taps with stride increasing with radius.
const float CERBERUS_HISTORY_FIX_MAX_RADIUS = 16.0;
const float CERBERUS_HISTORY_FIX_SIGMA_NORMAL = 32.0;

float HFLuminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Fill one channel. channel: 0 diffuse, 1 specular.
void FixChannel(int channel, ivec2 pixel, ivec2 size, vec3 normal, float linearDepth,
    uint meshID, float depthGradient, out vec4 result)
{
    vec4  center  = channel == 0 ? imageLoad(u_InColorDiff, pixel)
                                 : imageLoad(u_InColorSpec, pixel);
    float historyLength = (channel == 0 ? imageLoad(u_MomentsDiff, pixel)
                                  : imageLoad(u_MomentsSpec, pixel)).z;

    if (historyLength >= CERBERUS_HISTORY_FIX_THRESHOLD)
    {
        result = center;
        return;
    }

    float youth  = 1.0 - clamp(historyLength / CERBERUS_HISTORY_FIX_THRESHOLD, 0.0, 1.0);
    float radius  = mix(2.0, CERBERUS_HISTORY_FIX_MAX_RADIUS, youth);
    int   stride  = max(1, int(radius) / 4);
    float invS2   = 1.0 / (2.0 * radius * radius);

    // Use converged neighbor luminance to stop bleeding across lighting edges.
    float centerLuma = HFLuminance(center.rgb);

    vec3  sumColor = vec3(0.0);
    float sumVar   = 0.0;
    float weightSum = 0.0;

    for (int sy = -4; sy <= 4; ++sy)
    {
        for (int sx = -4; sx <= 4; ++sx)
        {
            ivec2 off = ivec2(sx, sy) * stride;
            ivec2 t   = pixel + off;
            if (t.x < 0 || t.y < 0 || t.x >= size.x || t.y >= size.y)
            {
                continue;
            }
            if (floatBitsToUint(imageLoad(u_PositionMeshID, t).w) != meshID)
            {
                continue;
            }

            vec4  tND = imageLoad(u_NormalDepth, t);
            float nw  = pow(max(dot(normal, tND.xyz), 0.0), CERBERUS_HISTORY_FIX_SIGMA_NORMAL);
            float dw  = exp(-abs(linearDepth - tND.w) /
                (depthGradient * length(vec2(off)) + 1e-3));
            float sw  = exp(-dot(vec2(off), vec2(off)) * invS2);

            vec4  tc    = channel == 0 ? imageLoad(u_InColorDiff, t)
                                       : imageLoad(u_InColorSpec, t);
            float tHist = (channel == 0 ? imageLoad(u_MomentsDiff, t)
                                        : imageLoad(u_MomentsSpec, t)).z;
            float hw = clamp(tHist / CERBERUS_HISTORY_FIX_THRESHOLD, 0.03, 1.0);
            float lw = exp(-abs(centerLuma - HFLuminance(tc.rgb)) /
                (0.6 * max(centerLuma, HFLuminance(tc.rgb)) + 0.05));

            float w = nw * dw * sw * hw * lw;
            sumColor += w * tc.rgb;
            sumVar   += w * tc.a;
            weightSum += w;
        }
    }

    if (weightSum < 1e-5)
    {
        result = center;
        return;
    }

    vec3  spatial    = sumColor / weightSum;
    float spatialVar = sumVar   / weightSum;
    // Raise variance for short histories so a-trous filtering treats them as uncertain.
    result.rgb = mix(center.rgb, spatial, youth);
    result.a   = max(center.a, spatialVar);
}

void main()
{
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size  = imageSize(u_NormalDepth);
    if (pixel.x >= size.x || pixel.y >= size.y)
    {
        return;
    }

    vec4  nd     = imageLoad(u_NormalDepth, pixel);
    vec3  normal = nd.xyz;
    float linearDepth = nd.w;
    uint  meshID = floatBitsToUint(imageLoad(u_PositionMeshID, pixel).w);

    // Sky is already written by the temporal pass; no history repair is needed.
    if (meshID == CERBERUS_SKY_MESH_ID)
    {
        return;
    }

    float depthGradient = 1e-3;
    if (pixel.x + 1 < size.x)
    {
        depthGradient = max(depthGradient, abs(linearDepth - imageLoad(u_NormalDepth, pixel + ivec2(1, 0)).w));
    }
    if (pixel.x - 1 >= 0)
    {
        depthGradient = max(depthGradient, abs(linearDepth - imageLoad(u_NormalDepth, pixel - ivec2(1, 0)).w));
    }
    if (pixel.y + 1 < size.y)
    {
        depthGradient = max(depthGradient, abs(linearDepth - imageLoad(u_NormalDepth, pixel + ivec2(0, 1)).w));
    }
    if (pixel.y - 1 >= 0)
    {
        depthGradient = max(depthGradient, abs(linearDepth - imageLoad(u_NormalDepth, pixel - ivec2(0, 1)).w));
    }

    vec4 outD, outS;
    FixChannel(0, pixel, size, normal, linearDepth, meshID, depthGradient, outD);
    FixChannel(1, pixel, size, normal, linearDepth, meshID, depthGradient, outS);

    imageStore(u_OutTemporalColorDiff, pixel, outD);
    imageStore(u_OutTemporalColorSpec, pixel, outS);
}
