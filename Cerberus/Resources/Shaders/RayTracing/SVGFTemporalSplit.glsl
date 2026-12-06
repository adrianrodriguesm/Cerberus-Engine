#type compute
#version 450 core

// Accumulate demodulated diffuse and specular illumination (A-SVGF/NRD).
// Validate virtual reflection history, fall back to surface motion, and adapt history to lighting changes.

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

layout(binding = 0,  rgba32f) readonly  uniform image2D u_RadianceDiffuse;     // demodulated diffuse illumination, 1 spp
layout(binding = 1,  rgba32f) readonly  uniform image2D u_RadianceSpecular;    // demodulated specular illumination, 1 spp
layout(binding = 2,  rgba32f) readonly  uniform image2D u_CurrNormalDepth;     // .xyz world normal, .w linear view depth
layout(binding = 3,  rgba32f) readonly  uniform image2D u_CurrPositionMeshID;  // .w uintBitsToFloat(meshID)
layout(binding = 4,  rg16f)   readonly  uniform image2D u_MotionVector;         // .xy = prevUV - currUV (surface)
layout(binding = 5,  rg16f)   readonly  uniform image2D u_MotionVectorSpecular; // .xy = prevUV - currUV (virtual reflection point, roughness-blended)
layout(binding = 6,  rgba16f) readonly  uniform image2D u_PrevColorHistoryDiff;// .rgb once-filtered illumination
layout(binding = 7,  rgba32f) readonly  uniform image2D u_PrevMomentsDiff;     // .x E[l], .y E[l^2], .z history length (32F: E[l^2] range)
layout(binding = 8,  rgba16f) readonly  uniform image2D u_PrevColorHistorySpec;
layout(binding = 9,  rgba32f) readonly  uniform image2D u_PrevMomentsSpec;
layout(binding = 10, rgba32f) readonly  uniform image2D u_PrevHistoryGBuffer;  // .xy octNormal, .z linZ, .w meshID (shared)
layout(binding = 11, rgba16f) writeonly uniform image2D u_OutTemporalColorDiff;// .rgb illumination EMA, .a variance
layout(binding = 12, rgba32f) writeonly uniform image2D u_OutMomentsDiff;      // .x E[l], .y E[l^2], .z history length, .w applied alpha
layout(binding = 13, rgba16f) writeonly uniform image2D u_OutTemporalColorSpec;
layout(binding = 14, rgba32f) writeonly uniform image2D u_OutMomentsSpec;
layout(binding = 15, rgba32f) writeonly uniform image2D u_OutHistoryGBuffer;   // shared
// Seed next-frame history with the raw EMA; the first a-trous iteration overwrites it.
layout(binding = 16, rgba16f) writeonly uniform image2D u_OutColorHistoryDiff;
layout(binding = 17, rgba16f) writeonly uniform image2D u_OutColorHistorySpec;
layout(binding = 18, rg16f)   readonly  uniform image2D u_Material;         // .x roughness, .y metalness
layout(binding = 19, rg16f)   readonly  uniform image2D u_SpecReflCurr;     // this frame: .x virtual view Z, .y reflected-ray hit dist
layout(binding = 20, rg16f)   readonly  uniform image2D u_SpecReflPrev;     // previous frame (ping-pong), same layout
layout(binding = 21, rg16f)   writeonly uniform image2D u_OutSpecReflHistory;// -> ping-pong curr, = u_SpecReflCurr passthrough
layout(binding = 22, r32f)    readonly  uniform image2D u_DirectLumaCurr;   // this frame's raw 1-spp primary-hit direct-lighting luma
layout(binding = 23, r32f)    readonly  uniform image2D u_PrevDirectLuma;   // previous frame (ping-pong): temporally accumulated direct-luma mean
layout(binding = 24, r32f)    writeonly uniform image2D u_OutDirectLuma;    // -> ping-pong curr: accumulated direct-luma mean

layout(push_constant) uniform Push
{
    // 0 => no valid history this frame (resize / structural scene edit).
    uint  FrameIndex;
    // A-SVGF antilag sensitivity. 0 disables. 1 reacts from ~4 sigma.
    float AntilagStrength;
    // Blend alpha = max(AlphaMin, 1/historyLength, antilag); zero floor permits a progressive mean.
    float AlphaMin;
    // 0 = surface-only specular reprojection, without reflection-geometry validation.
    uint  SpecVirtualReproj;
} u_Push;

const uint  CERBERUS_SKY_MESH_ID = 0xFFFFFFFFu;
// Progressive mean up to the history cap, then EMA unless AlphaMin raises the blend floor.
const float CERBERUS_MAX_HISTORY = 512.0;
const float CERBERUS_NORMAL_MIN_DOT = 0.9;
// Allow differing surface normals in virtual reprojection; reflection geometry supplies validation.
const float CERBERUS_NORMAL_MIN_DOT_VIRTUAL = 0.5;
// Measure plane tolerance in world-space pixel widths so camera translation does not invalidate history.
const float CERBERUS_PLANE_TOLERANCE = 4.0;
// Validate virtual history against previous virtual view-Z and reflected-ray hit distance.
const float CERBERUS_VIRTUAL_Z_REL_TOL    = 0.10;
const float CERBERUS_VIRTUAL_DIST_REL_TOL = 0.30;
// Above this roughness, use surface reprojection instead of reflection validation.
const float CERBERUS_SPEC_VIRTUAL_ROUGHNESS_MAX = 0.45;
// Compare direct luminance against its accumulated mean using a spatial noise band.
// Spatial variance avoids reset feedback; the search-window minimum rejects uncorrelated noise.
const float CERBERUS_GRAD_SIGMA = 2.0;  // noise-band multiplier (spatial sigma)
const float CERBERUS_GRAD_GAIN  = 2.5;  // ramp from threshold (rel=1) to full
// Relative floor on the noise band, so it does not collapse on a uniform surface.
const float CERBERUS_GRAD_EPS = 0.02;
// Search nearby previous pixels for valid history before declaring a disocclusion.
const int CERBERUS_REPROJ_SEARCH = 2;
// When the temporal gradient fires, clamp stale history to mean +/- gamma * stddev.
const float CERBERUS_CLIP_GAMMA_FRESH = 2.5;

float Luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Octahedral normal encode/decode (Cigolle et al. 2014).
vec2 OctEncode(vec3 n)
{
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    vec2 e = n.xy;
    if (n.z < 0.0)
    {
        e = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);
    }
    return e;
}

vec3 OctDecode(vec2 e)
{
    vec3 n = vec3(e.xy, 1.0 - abs(e.x) - abs(e.y));
    float t = max(-n.z, 0.0);
    n.x += n.x >= 0.0 ? -t : t;
    n.y += n.y >= 0.0 ? -t : t;
    return normalize(n);
}

vec4 PackHistoryGBuffer(vec3 normal, float linearDepth, uint meshID)
{
    return vec4(OctEncode(normal), linearDepth, uintBitsToFloat(meshID));
}

// Same-surface 3x3 ring statistics, excluding the center; channel 0 = diffuse, 1 = specular.
void RingLuma(int channel, ivec2 pixel, ivec2 size, uint meshID,
    out float meanLuma, out float maxLuma, out float varLuma, out float count)
{
    float sum = 0.0, sumSq = 0.0;
    count = 0.0;
    maxLuma = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            if (dx == 0 && dy == 0)
            {
                continue;
            }
            ivec2 t = pixel + ivec2(dx, dy);
            if (t.x < 0 || t.y < 0 || t.x >= size.x || t.y >= size.y)
            {
                continue;
            }
            if (floatBitsToUint(imageLoad(u_CurrPositionMeshID, t).w) != meshID)
            {
                continue;
            }
            vec3 c = channel == 0
                ? imageLoad(u_RadianceDiffuse, t).rgb
                : imageLoad(u_RadianceSpecular, t).rgb;
            float l = Luminance(c);
            sum += l;
            sumSq += l * l;
            count += 1.0;
            maxLuma = max(maxLuma, l);
        }
    }
    if (count > 0.0)
    {
        meanLuma = sum / count;
        varLuma  = max(0.0, sumSq / count - meanLuma * meanLuma);
    }
    else
    {
        meanLuma = -1.0;
        varLuma  = 0.0;
    }
}

// Same-surface 5x5 color mean and standard deviation for the neighborhood variance clip.
void NeighborhoodStats(int channel, ivec2 pixel, ivec2 size, uint meshID,
    out vec3 mean, out vec3 stddev)
{
    vec3  sum = vec3(0.0), sumSq = vec3(0.0);
    float count = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            ivec2 t = pixel + ivec2(dx, dy);
            if (t.x < 0 || t.y < 0 || t.x >= size.x || t.y >= size.y)
            {
                continue;
            }
            if (floatBitsToUint(imageLoad(u_CurrPositionMeshID, t).w) != meshID)
            {
                continue;
            }
            vec3 c = clamp(channel == 0 ? imageLoad(u_RadianceDiffuse, t).rgb
                                        : imageLoad(u_RadianceSpecular, t).rgb,
                           vec3(0.0), vec3(65504.0));
            sum   += c;
            sumSq += c * c;
            count += 1.0;
        }
    }
    mean = count > 0.0 ? sum / count
        : clamp(channel == 0 ? imageLoad(u_RadianceDiffuse, pixel).rgb
                             : imageLoad(u_RadianceSpecular, pixel).rgb,
                vec3(0.0), vec3(65504.0));
    stddev = count > 0.0 ? sqrt(max(sumSq / count - mean * mean, vec3(0.0))) : vec3(0.0);
}

// Estimate current direct-luminance noise from a 5x5 same-mesh neighborhood.
float SpatialDirectLumaStdDev(ivec2 pixel, ivec2 size, uint meshID)
{
    float sum = 0.0, sumSq = 0.0, count = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            ivec2 t = pixel + ivec2(dx, dy);
            if (t.x < 0 || t.y < 0 || t.x >= size.x || t.y >= size.y)
            {
                continue;
            }
            if (floatBitsToUint(imageLoad(u_CurrPositionMeshID, t).w) != meshID)
            {
                continue;
            }
            float l = imageLoad(u_DirectLumaCurr, t).x;
            sum += l; sumSq += l * l; count += 1.0;
        }
    }
    if (count < 1.0)
    {
        return 0.0;
    }
    float mean = sum / count;
    return sqrt(max(sumSq / count - mean * mean, 0.0));
}

// Shared geometry validation for bilinear taps, fallback search and virtual reflection history.
bool ConsistentTap(ivec2 tap, ivec2 pixel, ivec2 size, vec3 normal, vec3 currWorldPos,
    uint meshID, float posGradient, float nMin, float planeTol,
    bool reflCheck, float refZ, float refDist)
{
    if (tap.x < 0 || tap.y < 0 || tap.x >= size.x || tap.y >= size.y)
    {
        return false;
    }
    vec4 prevG = imageLoad(u_PrevHistoryGBuffer, tap);
    if (floatBitsToUint(prevG.w) != meshID)
    {
        return false;
    }
    if (dot(normal, OctDecode(prevG.xy)) < nMin)
    {
        return false;
    }
    vec3 tapWP = imageLoad(u_CurrPositionMeshID, tap).xyz;
    // Scale plane tolerance by tap distance to accept valid reprojection on curved surfaces.
    float offsetPx = clamp(length(vec2(tap - pixel)), 1.0, 32.0);
    if (abs(dot(tapWP - currWorldPos, normal)) > planeTol * posGradient * offsetPx)
    {
        return false;
    }
    if (reflCheck)
    {
        vec2 pr = imageLoad(u_SpecReflPrev, tap).xy; // prev virtual view-Z, hit dist
        if (pr.y < 1e-4)
        {
            return false;
        }
        if (abs(refZ    - pr.x) > CERBERUS_VIRTUAL_Z_REL_TOL    * max(abs(refZ), 1.0))
        {
            return false;
        }
        if (abs(refDist - pr.y) > CERBERUS_VIRTUAL_DIST_REL_TOL * max(refDist, 1.0))
        {
            return false;
        }
    }
    return true;
}

// Gather bilinear history, falling back to the nearest consistent sample.
// Virtual reprojection additionally validates reflection depth and hit distance; false means disoccluded.
bool GatherHistory(int channel, vec2 motion, ivec2 pixel, ivec2 size,
    vec3 normal, vec3 currWorldPos, uint meshID, float posGradient, float complexity,
    float normalMinDot, bool reflCheck, float refZ, float refDist,
    out vec3 histColor, out vec2 histMoments, out float histLength)
{
    histColor = vec3(0.0); histMoments = vec2(0.0); histLength = 0.0;

    // Relax geometry tolerances on complex surfaces to reduce false disocclusions.
    float nMin     = normalMinDot - 0.35 * complexity;
    float planeTol = CERBERUS_PLANE_TOLERANCE * mix(1.0, 5.0, complexity);

    vec2  prevPix    = (vec2(pixel) + 0.5) + motion * vec2(size);
    vec2  weightFrac = fract(prevPix - 0.5);
    ivec2 baseTap    = ivec2(floor(prevPix - 0.5));
    float bilinear[4] = float[4](
        (1.0 - weightFrac.x) * (1.0 - weightFrac.y),
        weightFrac.x         * (1.0 - weightFrac.y),
        (1.0 - weightFrac.x) * weightFrac.y,
        weightFrac.x         * weightFrac.y);
    ivec2 tapOffset[4] = ivec2[4](ivec2(0, 0), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1));

    float weightSum = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        ivec2 tap = baseTap + tapOffset[i];
        if (!ConsistentTap(tap, pixel, size, normal, currWorldPos, meshID, posGradient,
                nMin, planeTol, reflCheck, refZ, refDist))
        {
            continue;
        }

        float w = bilinear[i];
        vec3  c = channel == 0 ? imageLoad(u_PrevColorHistoryDiff, tap).rgb
                               : imageLoad(u_PrevColorHistorySpec, tap).rgb;
        vec4  m = channel == 0 ? imageLoad(u_PrevMomentsDiff, tap)
                               : imageLoad(u_PrevMomentsSpec, tap);
        histColor   += w * c;
        histMoments += w * m.xy;
        histLength  += w * m.z;
        weightSum   += w;
    }

    if (weightSum < 1e-4)
    {
        // Find the nearest geometry-consistent sample when the bilinear footprint misses.
        ivec2 centerTap  = ivec2(round(prevPix - 0.5));
        float bestDist2  = 1e9;
        ivec2 bestTap    = centerTap;
        for (int sy = -CERBERUS_REPROJ_SEARCH; sy <= CERBERUS_REPROJ_SEARCH; ++sy)
        {
            for (int sx = -CERBERUS_REPROJ_SEARCH; sx <= CERBERUS_REPROJ_SEARCH; ++sx)
            {
                ivec2 t = centerTap + ivec2(sx, sy);
                if (!ConsistentTap(t, pixel, size, normal, currWorldPos, meshID, posGradient,
                        nMin, planeTol, reflCheck, refZ, refDist))
                {
                    continue;
                }
                float d2 = float(sx * sx + sy * sy);
                if (d2 < bestDist2)
                {
                    bestDist2 = d2;
                    bestTap = t;
                }
            }
        }
        if (bestDist2 < 1e9)
        {
            histColor   = channel == 0 ? imageLoad(u_PrevColorHistoryDiff, bestTap).rgb
                                       : imageLoad(u_PrevColorHistorySpec, bestTap).rgb;
            vec4 m = channel == 0 ? imageLoad(u_PrevMomentsDiff, bestTap)
                                  : imageLoad(u_PrevMomentsSpec, bestTap);
            histMoments = m.xy; histLength = m.z;
            weightSum = 1.0;
        }
    }

    if (weightSum < 1e-4)
    {
        return false;
    }

    float inv = 1.0 / weightSum;
    histColor *= inv; histMoments *= inv; histLength *= inv;
    return true;
}

struct ChannelOut
{
    vec3  illum;
    vec2  moments;
    float historyLength;
    float variance;
    float appliedAlpha;  // diagnostic + read by SVGFAtrousSplit
};

// Clamp incoming fireflies and stale history, then blend with adaptive A-SVGF alpha.
ChannelOut ProcessChannel(
    bool reset,
    vec3 currIllum, float currLuma,
    vec3 histColor, vec2 histMoments, float histLength,
    vec3 neighMean, vec3 neighStdDev, float ringMax,
    float alphaMin, float gradient)
{
    ChannelOut o;

    o.appliedAlpha = 1.0;

    if (reset)
    {
        o.illum    = currIllum;
        o.moments  = vec2(currLuma, currLuma * currLuma);
        o.historyLength   = 1.0;
        o.variance = 0.0;
        return o;
    }

    // Clamp fireflies using current spatial neighbors only, avoiding bias from shrinking temporal variance.
    if (ringMax > 0.0)
    {
        float maxLuma = 4.0 * ringMax + 0.3;
        if (currLuma > maxLuma)
        {
            currIllum *= maxLuma / currLuma;
            currLuma = maxLuma;
        }
    }

    // A full gradient reset must reset history length as well as blend alpha.
    histLength = mix(histLength, 0.0, gradient);
    o.historyLength = min(histLength + 1.0, CERBERUS_MAX_HISTORY);

    // Clip history only when the lighting-change gradient fires, not merely when history is short.
    vec3 histClamped = histColor;
    if (gradient > 0.0)
    {
        histClamped = clamp(histColor,
            neighMean - CERBERUS_CLIP_GAMMA_FRESH * neighStdDev,
            neighMean + CERBERUS_CLIP_GAMMA_FRESH * neighStdDev);
    }

    float alpha = max(max(alphaMin, 1.0 / o.historyLength), gradient);
    o.appliedAlpha = alpha;
    o.illum    = mix(histClamped, currIllum, alpha);
    o.moments  = mix(histMoments, vec2(currLuma, currLuma * currLuma), alpha);
    o.variance = max(0.0, o.moments.y - o.moments.x * o.moments.x);
    return o;
}

void main()
{
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = imageSize(u_CurrNormalDepth);
    if (pixel.x >= size.x || pixel.y >= size.y)
    {
        return;
    }

    vec4  currND       = imageLoad(u_CurrNormalDepth, pixel);
    vec3  normal       = currND.xyz;
    float linearDepth  = currND.w;
    vec4  currPos      = imageLoad(u_CurrPositionMeshID, pixel);
    vec3  currWorldPos = currPos.xyz;
    uint  meshID       = floatBitsToUint(currPos.w);

    vec3  diffIllum = imageLoad(u_RadianceDiffuse, pixel).rgb;
    vec3  specIllum = imageLoad(u_RadianceSpecular, pixel).rgb;
    // Prevent nonfinite values from entering history and cap luminance to keep squared moments finite.
    if (any(isnan(diffIllum)) || any(isinf(diffIllum)))
    {
        diffIllum = vec3(0.0);
    }
    if (any(isnan(specIllum)) || any(isinf(specIllum)))
    {
        specIllum = vec3(0.0);
    }
    diffIllum = min(diffIllum, vec3(65504.0));
    specIllum = min(specIllum, vec3(65504.0));
    float diffLuma  = Luminance(diffIllum);
    float specLuma  = Luminance(specIllum);

    // Sky: nothing to reproject; pass both channels through with zero variance.
    if (meshID == CERBERUS_SKY_MESH_ID)
    {
        imageStore(u_OutTemporalColorDiff, pixel, vec4(diffIllum, 0.0));
        imageStore(u_OutMomentsDiff, pixel, vec4(diffLuma, diffLuma * diffLuma, 0.0, 0.0));
        imageStore(u_OutTemporalColorSpec, pixel, vec4(specIllum, 0.0));
        imageStore(u_OutMomentsSpec, pixel, vec4(specLuma, specLuma * specLuma, 0.0, 0.0));
        imageStore(u_OutHistoryGBuffer, pixel, PackHistoryGBuffer(normal, linearDepth, meshID));
        imageStore(u_OutSpecReflHistory, pixel, vec4(0.0));
        imageStore(u_OutDirectLuma, pixel, vec4(0.0));
        // Keep the sky history copy current to avoid stale reads during reprojection.
        imageStore(u_OutColorHistoryDiff, pixel, vec4(diffIllum, 0.0));
        imageStore(u_OutColorHistorySpec, pixel, vec4(specIllum, 0.0));
        return;
    }

    // Estimate world-space pixel size and local normal spread to scale geometry tolerances.
    float posGradient = 1e-4;
    vec3  nSum   = normal;
    float nCount = 1.0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            if (dx == 0 && dy == 0)
            {
                continue;
            }
            ivec2 t = pixel + ivec2(dx, dy);
            if (t.x < 0 || t.y < 0 || t.x >= size.x || t.y >= size.y)
            {
                continue;
            }
            vec4 tp = imageLoad(u_CurrPositionMeshID, t);
            if (floatBitsToUint(tp.w) != meshID)
            {
                continue;
            }
            posGradient = max(posGradient, length(currWorldPos - tp.xyz) / max(float(abs(dx) + abs(dy)), 1.0));
            nSum   += imageLoad(u_CurrNormalDepth, t).xyz;
            nCount += 1.0;
        }
    }
    float complexity = clamp((1.0 - length(nSum / nCount)) * 12.0, 0.0, 1.0);

    vec2  surfaceMotion = imageLoad(u_MotionVector, pixel).xy;
    vec2  specMotion    = imageLoad(u_MotionVectorSpecular, pixel).xy;
    float roughness     = imageLoad(u_Material, pixel).x;
    vec2  specRef       = imageLoad(u_SpecReflCurr, pixel).xy; // virtual view-Z, hit dist

    bool frameReset = (u_Push.FrameIndex == 0u);

    // Compare direct lighting at the same world point against its accumulated mean.
    // Use spatial noise statistics and a search-window minimum to distinguish change from noise.
    float gradient = 0.0;
    if (!frameReset && u_Push.AntilagStrength > 0.0)
    {
        float dl   = imageLoad(u_DirectLumaCurr, pixel).x; // raw 1-spp direct luma
        float band = CERBERUS_GRAD_SIGMA * SpatialDirectLumaStdDev(pixel, size, meshID);
        vec2  srcF = (vec2(pixel) + 0.5) + surfaceMotion * vec2(size) - 0.5;
        ivec2 srcCenter = ivec2(round(srcF));
        float bestRel = -1.0;
        for (int dy = -CERBERUS_REPROJ_SEARCH; dy <= CERBERUS_REPROJ_SEARCH; ++dy)
        {
            for (int dx = -CERBERUS_REPROJ_SEARCH; dx <= CERBERUS_REPROJ_SEARCH; ++dx)
            {
                ivec2 s = srcCenter + ivec2(dx, dy);
                if (s.x < 0 || s.y < 0 || s.x >= size.x || s.y >= size.y)
                {
                    continue;
                }
                float pm = imageLoad(u_PrevDirectLuma, s).x; // accumulated direct-luma mean
                if (pm <= 0.0)
                {
                    continue; // no accumulated history here
                }
                float denom = band + CERBERUS_GRAD_EPS * max(dl, pm) + 1e-4;
                float rel   = abs(dl - pm) / denom;
                bestRel = (bestRel < 0.0) ? rel : min(bestRel, rel);
            }
        }
        // Keep the gradient in [0,1] to prevent extrapolation during temporal blending.
        if (bestRel >= 0.0)
        {
            gradient = clamp((bestRel - 1.0) * CERBERUS_GRAD_GAIN * u_Push.AntilagStrength, 0.0, 1.0);
        }
    }

    // Diffuse: surface reprojection.
    vec3  histColorD; vec2 histMomD; float histLenD;
    bool  validD = GatherHistory(0, surfaceMotion, pixel, size, normal, currWorldPos,
        meshID, posGradient, complexity, CERBERUS_NORMAL_MIN_DOT, false, 0.0, 0.0,
        histColorD, histMomD, histLenD);
    bool  resetD = frameReset || !validD;

    // Try validated virtual reflection history first, then fall back to surface reprojection.
    vec3  histColorS; vec2 histMomS; float histLenS;
    bool  useReflCheck = u_Push.SpecVirtualReproj != 0u &&
        specRef.y > 1e-4 && roughness < CERBERUS_SPEC_VIRTUAL_ROUGHNESS_MAX;
    bool  validS = false;
    if (useReflCheck)
    {
        validS = GatherHistory(1, specMotion, pixel, size, normal, currWorldPos,
            meshID, posGradient, complexity, CERBERUS_NORMAL_MIN_DOT_VIRTUAL, true, specRef.x, specRef.y,
            histColorS, histMomS, histLenS);
    }
    if (!validS)
    {
        validS = GatherHistory(1, surfaceMotion, pixel, size, normal, currWorldPos,
            meshID, posGradient, complexity, CERBERUS_NORMAL_MIN_DOT, false, 0.0, 0.0,
            histColorS, histMomS, histLenS);
    }
    bool  resetS = frameReset || !validS;

    // Brightest same-surface neighbour per channel (firefly clamp).
    float rmD, rxD, rvD, rcD;
    float rmS, rxS, rvS, rcS;
    RingLuma(0, pixel, size, meshID, rmD, rxD, rvD, rcD);
    RingLuma(1, pixel, size, meshID, rmS, rxS, rvS, rcS);

    // Current-frame 5x5 colour stats per channel (neighbourhood variance clip).
    vec3 meanD, stdD, meanS, stdS;
    NeighborhoodStats(0, pixel, size, meshID, meanD, stdD);
    NeighborhoodStats(1, pixel, size, meshID, meanS, stdS);

    ChannelOut od = ProcessChannel(resetD, diffIllum, diffLuma,
        histColorD, histMomD, histLenD, meanD, stdD, rxD,
        u_Push.AlphaMin, gradient);

    // Direct-light gradients affect diffuse history only; reflection geometry validates specular history.
    const float gradientSpec = 0.0;
    ChannelOut os = ProcessChannel(resetS, specIllum, specLuma,
        histColorS, histMomS, histLenS, meanS, stdS, rxS,
        u_Push.AlphaMin, gradientSpec);

    // Clamp variance to fit RGBA16F color; retain unclamped squared moments in RGBA32F.
    vec4 outDiff = vec4(od.illum, min(od.variance, 60000.0));
    vec4 outSpec = vec4(os.illum, min(os.variance, 60000.0));
    imageStore(u_OutTemporalColorDiff, pixel, outDiff);
    // Store blend alpha in w for accumulated-mean variance and spatial filter guidance.
    imageStore(u_OutMomentsDiff, pixel, vec4(od.moments, od.historyLength, od.appliedAlpha));
    imageStore(u_OutTemporalColorSpec, pixel, outSpec);
    imageStore(u_OutMomentsSpec, pixel, vec4(os.moments, os.historyLength, os.appliedAlpha));
    imageStore(u_OutHistoryGBuffer, pixel, PackHistoryGBuffer(normal, linearDepth, meshID));
    imageStore(u_OutSpecReflHistory, pixel, vec4(specRef, 0.0, 0.0));
    // Accumulate direct luminance at the diffuse blend rate; spatial noise statistics avoid reset feedback.
    {
        float dlRaw  = imageLoad(u_DirectLumaCurr, pixel).x;
        float prevDl = 0.0;
        if (!resetD)
        {
            ivec2 sc = clamp(ivec2(round((vec2(pixel) + 0.5) + surfaceMotion * vec2(size) - 0.5)),
                             ivec2(0), size - ivec2(1));
            prevDl = imageLoad(u_PrevDirectLuma, sc).x;
        }
        float outDl = (prevDl > 0.0) ? mix(prevDl, dlRaw, od.appliedAlpha) : dlRaw;
        imageStore(u_OutDirectLuma, pixel, vec4(outDl, 0.0, 0.0, 0.0));
    }
    // Reprojection source for next frame (until the split a-trous takes over).
    imageStore(u_OutColorHistoryDiff, pixel, outDiff);
    imageStore(u_OutColorHistorySpec, pixel, outSpec);
}
