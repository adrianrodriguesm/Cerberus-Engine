#type compute
#version 450 core

// Variance-guided 5x5 a-trous filtering (Schied et al. 2017) of demodulated illumination.
// Iteration 0 feeds next-frame history; RGBA32F moments retain squared luminance.

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

layout(binding = 0, rgba16f) readonly  uniform image2D u_InColor;         // .rgb illumination, .a variance
layout(binding = 1, rgba32f) readonly  uniform image2D u_NormalDepth;     // .xyz world normal, .w linear view depth
layout(binding = 2, rgba32f) readonly  uniform image2D u_PositionMeshID;  // .w uintBitsToFloat(meshID)
layout(binding = 3, rgba32f) readonly  uniform image2D u_Moments;         // .x E[l] .y E[l^2] .z history length .w applied alpha
layout(binding = 4, rgba16f) writeonly uniform image2D u_OutColor;
layout(binding = 5, rg16f)   readonly  uniform image2D u_Material;        // .x roughness, .y metalness
layout(binding = 6, rg16f)   readonly  uniform image2D u_HitDistance;    // .x camera->hit, .y hit->specular bounce hit

layout(push_constant) uniform Push
{
    int   StepSize;
    float SigmaLuma;
    float SigmaDepth;
    uint  FirstIteration;
    uint  FrameIndex;   // unused here (no tap-grid jitter -- see main); kept for ABI
    uint  Channel;      // 0 diffuse, 1 specular
} u_Push;

const uint  CERBERUS_SKY_MESH_ID  = 0xFFFFFFFFu;
const float CERBERUS_SIGMA_NORMAL = 128.0;
const float CERBERUS_SPATIAL_HISTORY_THRESHOLD = 4.0;
const float CERBERUS_MAX_HISTORY = 512.0;     // must match SVGFTemporalSplit
const float CERBERUS_VARIANCE_MAX = 60000.0; // keep the 16F .a channel finite
// Keep a small specular variance floor after temporal convergence.
const float CERBERUS_SPEC_VARIANCE_FLOOR = 0.006;
// Shorten filter reach for near-contact mirror reflections.
const float CERBERUS_SPEC_MIN_STEP_SCALE = 0.25;
// Cap the luminance edge-stop denominator relative to the center luminance.
const float CERBERUS_LUMA_STOP_MAX_FRAC = 0.4;
// Use history length, not blend alpha, to boost filtering only on fresh pixels.
const float CERBERUS_DISTRUST_HISTORY   = 6.0;
// Luma-sigma multiplier at full distrust (fresh pixel only).
const float CERBERUS_DISTRUST_LUMA_BOOST = 3.0;

const float CERBERUS_KERNEL[5] = float[5](1.0 / 16.0, 1.0 / 4.0, 3.0 / 8.0, 1.0 / 4.0, 1.0 / 16.0);

float Luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Accumulated-mean variance = (E[l^2] - E[l]^2) * alpha / (2 - alpha).
// Read unchanged temporal moments on every iteration to preserve converged edges.
float MeanVarianceFromMoments(ivec2 pixel, ivec2 size)
{
    const float weights[3] = float[3](1.0 / 4.0, 1.0 / 8.0, 1.0 / 16.0);
    float sum = 0.0;
    float weightSum = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            ivec2 q = clamp(pixel + ivec2(dx, dy), ivec2(0), size - ivec2(1));
            vec4  m = imageLoad(u_Moments, q);
            float perSampleVar = max(m.y - m.x * m.x, 0.0);
            float alphaEff = clamp(m.w, 1.0 / CERBERUS_MAX_HISTORY, 1.0);
            float w = weights[abs(dx) + abs(dy)];
            sum += w * perSampleVar * alphaEff / (2.0 - alphaEff);
            weightSum += w;
        }
    }
    return sum / weightSum;
}

float SpatialLumaVariance(ivec2 pixel, ivec2 size, vec3 centerNormal, float centerDepth,
    uint centerMesh, float depthGradient)
{
    float weightSum = 0.0;
    float lumaSum = 0.0;
    float lumaSqSum = 0.0;

    for (int dy = -3; dy <= 3; ++dy)
    {
        for (int dx = -3; dx <= 3; ++dx)
        {
            ivec2 tap = pixel + ivec2(dx, dy);
            if (tap.x < 0 || tap.y < 0 || tap.x >= size.x || tap.y >= size.y)
            {
                continue;
            }

            vec4 tapND = imageLoad(u_NormalDepth, tap);
            if (floatBitsToUint(imageLoad(u_PositionMeshID, tap).w) != centerMesh)
            {
                continue;
            }

            float normalWeight = pow(max(dot(centerNormal, tapND.xyz), 0.0), CERBERUS_SIGMA_NORMAL);
            float depthWeight = exp(-abs(centerDepth - tapND.w) /
                (depthGradient * length(vec2(dx, dy)) + 1e-4));
            float spatialWeight = exp(-0.5 * float(dx * dx + dy * dy) / 4.0);
            float w = normalWeight * depthWeight * spatialWeight;

            float luma = Luminance(imageLoad(u_InColor, tap).rgb);
            lumaSum   += w * luma;
            lumaSqSum += w * luma * luma;
            weightSum += w;
        }
    }

    if (weightSum < 1e-6)
    {
        return 0.0;
    }

    float mean = lumaSum / weightSum;
    return clamp(lumaSqSum / weightSum - mean * mean, 0.0, CERBERUS_VARIANCE_MAX);
}

void main()
{
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = imageSize(u_InColor);
    if (pixel.x >= size.x || pixel.y >= size.y)
    {
        return;
    }

    vec4  centerColor  = imageLoad(u_InColor, pixel);
    vec3  centerIllum  = centerColor.rgb;
    vec4  centerND     = imageLoad(u_NormalDepth, pixel);
    vec3  centerNormal = centerND.xyz;
    float centerDepth  = centerND.w;
    uint  centerMesh   = floatBitsToUint(imageLoad(u_PositionMeshID, pixel).w);

    if (centerMesh == CERBERUS_SKY_MESH_ID)
    {
        imageStore(u_OutColor, pixel, centerColor);
        return;
    }

    float depthGradient = 1e-3;
    if (pixel.x + 1 < size.x)
    {
        depthGradient = max(depthGradient, abs(centerDepth - imageLoad(u_NormalDepth, pixel + ivec2(1, 0)).w));
    }
    if (pixel.x - 1 >= 0)
    {
        depthGradient = max(depthGradient, abs(centerDepth - imageLoad(u_NormalDepth, pixel - ivec2(1, 0)).w));
    }
    if (pixel.y + 1 < size.y)
    {
        depthGradient = max(depthGradient, abs(centerDepth - imageLoad(u_NormalDepth, pixel + ivec2(0, 1)).w));
    }
    if (pixel.y - 1 >= 0)
    {
        depthGradient = max(depthGradient, abs(centerDepth - imageLoad(u_NormalDepth, pixel - ivec2(0, 1)).w));
    }

    vec4  centerMoments = imageLoad(u_Moments, pixel);
    bool  isYoung = centerMoments.z < CERBERUS_SPATIAL_HISTORY_THRESHOLD;
    bool  useSpatialVariance = u_Push.FirstIteration != 0u && isYoung;

    float guideVariance;
    if (useSpatialVariance)
    {
        // Bootstrap zero single-sample moment variance from the 7x7 spatial neighborhood.
        guideVariance = SpatialLumaVariance(pixel, size, centerNormal, centerDepth,
            centerMesh, depthGradient);
    }
    else
    {
        guideVariance = MeanVarianceFromMoments(pixel, size);
        // Young pixels propagate spatial variance through the color alpha channel.
        // Converged pixels remain guided by temporal mean variance.
        if (isYoung)
        {
            guideVariance = max(guideVariance, centerColor.a);
        }
    }

    vec2  material = imageLoad(u_Material, pixel).xy;
    float specularTightness = (u_Push.Channel == 1u)
        ? clamp((1.0 - material.x) * (0.3 + 0.7 * material.y), 0.0, 1.0)
        : 0.0;

    float historyDistrust = (u_Push.Channel == 1u)
        ? 1.0 - clamp(centerMoments.z / CERBERUS_DISTRUST_HISTORY, 0.0, 1.0)
        : 0.0;

    // Filter glossy specular luminance more strongly than diffuse without erasing reflection detail.
    float sigmaLuma   = mix(u_Push.SigmaLuma, u_Push.SigmaLuma * 1.5, specularTightness);
    sigmaLuma = mix(sigmaLuma, sigmaLuma * CERBERUS_DISTRUST_LUMA_BOOST, historyDistrust);
    // Relax the normal edge stop on glossy metal while preserving curved-surface boundaries.
    float sigmaNormal = mix(CERBERUS_SIGMA_NORMAL, 64.0, specularTightness);
    sigmaNormal = mix(sigmaNormal, 24.0, historyDistrust);

    guideVariance = max(guideVariance, specularTightness * CERBERUS_SPEC_VARIANCE_FLOOR);

    // Scale mirror-like filter reach by virtualDist / (primaryDist + virtualDist).
    float effectiveStep = float(u_Push.StepSize);
    if (u_Push.Channel == 1u && specularTightness > 0.0)
    {
        vec2  hitDist = imageLoad(u_HitDistance, pixel).xy;
        float pathFraction = hitDist.y / max(hitDist.x + hitDist.y, 1e-3);
        float tightScale = mix(CERBERUS_SPEC_MIN_STEP_SCALE, 1.0, clamp(pathFraction, 0.0, 1.0));
        effectiveStep *= mix(1.0, tightScale, specularTightness);
    }
    // Increase reach for short histories to cover larger noise regions.
    effectiveStep *= mix(1.0, 2.0, historyDistrust);

    float centerLuma = Luminance(centerIllum);
    // Cap the luminance edge-stop denominator to prevent bleeding across strong lighting edges.
    float lumaDenom = min(sigmaLuma * sqrt(max(guideVariance, 0.0)),
                          CERBERUS_LUMA_STOP_MAX_FRAC * centerLuma) + 1e-6;

    // Keep the tap grid deterministic: later iterations have no temporal averaging to hide jitter.
    vec2 tapJitter = vec2(0.0);

    float centerKernel = CERBERUS_KERNEL[2] * CERBERUS_KERNEL[2];
    vec3  sumColor    = centerIllum * centerKernel;
    float sumVariance = centerColor.a * centerKernel * centerKernel;
    float sumWeight   = centerKernel;

    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            if (dx == 0 && dy == 0)
            {
                continue;
            }

            ivec2 tap = pixel + ivec2(round((vec2(dx, dy) + tapJitter) * effectiveStep));
            if (tap.x < 0 || tap.y < 0 || tap.x >= size.x || tap.y >= size.y)
            {
                continue;
            }

            vec4 tapND  = imageLoad(u_NormalDepth, tap);
            uint tapMesh = floatBitsToUint(imageLoad(u_PositionMeshID, tap).w);
            if (tapMesh != centerMesh)
            {
                continue;
            }

            vec4  tapColor = imageLoad(u_InColor, tap);

            float kernelWeight = CERBERUS_KERNEL[dx + 2] * CERBERUS_KERNEL[dy + 2];
            float normalWeight = pow(max(dot(centerNormal, tapND.xyz), 0.0), sigmaNormal);

            float tapDistance = length(vec2(dx, dy) * effectiveStep);
            float depthWeight = exp(-abs(centerDepth - tapND.w) /
                (u_Push.SigmaDepth * depthGradient * tapDistance + 1e-4));

            float lumaWeight = exp(-abs(centerLuma - Luminance(tapColor.rgb)) / lumaDenom);

            float weight = kernelWeight * normalWeight * depthWeight * lumaWeight;

            sumColor    += weight * tapColor.rgb;
            sumVariance += weight * weight * tapColor.a;
            sumWeight   += weight;
        }
    }

    vec3  filteredColor    = sumWeight > 0.0 ? sumColor / sumWeight : centerIllum;
    float filteredVariance = sumWeight > 0.0 ? sumVariance / (sumWeight * sumWeight) : centerColor.a;
    if (useSpatialVariance)
    {
        filteredVariance = max(filteredVariance, guideVariance);
    }
    filteredVariance = min(filteredVariance, CERBERUS_VARIANCE_MAX);

    imageStore(u_OutColor, pixel, vec4(filteredColor, filteredVariance));
}
