#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTexCoord;
out vec2 TexCoord;

void main()
{
    TexCoord = aTexCoord;
    gl_Position = vec4(aPos, 0.0, 1.0);
}

// --- FRAGMENT ---

#version 330 core
in vec2 TexCoord;
out vec4 FragColor;

uniform sampler2D screenTexture;   // resolved scene colour (unit 0)
uniform sampler2D depthTexture;    // resolved scene depth  (unit 1)

uniform mat4  projectionMatrix;
uniform mat4  inverseProjection;
uniform vec3  cameraPosition;
uniform vec2  resolution;
uniform float nearPlane;
uniform float farPlane;

uniform int   enableSSAO;
uniform int   enableSSR;
uniform int   enableSSGI;
uniform float ssaoRadius;
uniform float ssaoIntensity;
uniform float ssrMaxDistance;
uniform int   ssrSteps;
uniform float ssrIntensity;
uniform float ssgiRadius;
uniform float ssgiIntensity;
uniform int   ssgiRays;
uniform int   ssgiSteps;

uniform int   enableHDR;
uniform float exposure;

// Pass selection: 0 = composite, 1 = SSGI, 2 = SSR, 3 = SSAO,
// 4 = bloom bright, 5 = bloom blur H, 6 = bloom blur V, 7 = motion blur,
// 8 = god rays, 9 = TAA resolve, 10 = FXAA, 11 = display (CA + grain).
uniform int   postMode;
uniform sampler2D giTexture;          // SSGI result  (unit 2)
uniform vec2  giResolution;           // SSGI target dimensions
uniform sampler2D ssrTexture;         // SSR result   (unit 3)
uniform vec2  ssrBufferResolution;    // SSR target dimensions
uniform sampler2D aoTexture;          // SSAO result  (unit 4)
uniform vec2  aoBufferResolution;     // SSAO target dimensions
// Per-pixel material reflectivity mask (unit 8). R: reflectivity derived from
// the material's metallic/roughness settings; SSR is multiplied by it so only
// reflective materials receive screen-space reflections.
uniform sampler2D materialMaskTexture;
uniform int       enableMaterialMask;

// Filtering: box-blur radius in target texels (0 = off, 1 = 3x3, 2 = 5x5, 3 = 7x7).
uniform int   ssaoBlur;
uniform int   ssgiBlur;
uniform int   ssrBlur;

// Cinematic fade overlay, applied after tone mapping (display-referred).
uniform float fadeAlpha;
uniform vec3  fadeColor;

uniform int   enableToneMap;
uniform float tmBrightness;
uniform float tmContrast;
uniform float tmSaturation;
uniform float tmHue;      // radians
uniform float tmGamma;
uniform float tmBlack;
uniform float tmWhite;
uniform vec3  tmColor;

// ---------------------------------------------------------------------------
// New screen-space effects
// ---------------------------------------------------------------------------
uniform mat4  viewMatrix;
uniform mat4  inverseView;
uniform mat4  previousViewProjection;
uniform vec3  sunDirection;          // light travel direction (world)
uniform vec3  sunColor;              // diffuse * power
uniform vec3  contactShadowLightDir; // view-space direction towards the sun
uniform float screenTime;

uniform int   enableContactShadows;
uniform float contactShadowDistance;
uniform float contactShadowIntensity;
uniform float contactShadowThickness;
uniform int   contactShadowSteps;

uniform int   enableBloom;
uniform float bloomIntensity;
uniform float bloomThreshold;
uniform float bloomRadius;
uniform vec2  bloomSourceTexel;

uniform int   enableLensFlare;
uniform float lensFlareIntensity;
uniform int   lensFlareGhosts;
uniform float lensFlareSpread;

uniform int   enableLensDirt;
uniform float lensDirtIntensity;
uniform float lensDirtScale;

uniform int   enableWaterDrops;
uniform float waterDropIntensity;
uniform float waterDropDensity;
uniform float waterDropSpeed;
uniform float waterRain;

uniform int   enableDepthOfField;
uniform float dofFocusDistance;
uniform float dofFocusRange;
uniform float dofIntensity;
uniform int   dofSamples;

uniform int   enableFogScattering;
uniform float fogDensity;
uniform float fogStart;
uniform float fogIntensity;
uniform float fogAnisotropy;
uniform float fogSunStrength;
uniform vec3  fogColor;
uniform int   fogVolumetric;
uniform int   fogSteps;
uniform float fogNoiseScale;
uniform float fogNoiseStrength;
uniform float fogNoiseSpeed;
uniform float fogHeightFalloff;
uniform float fogMaxDistance;
uniform float fogLightStrength;
uniform sampler3D fogNoiseTexture;
uniform sampler2DArray localShadowMapArray;
uniform mat4  spotShadowMatrix;
uniform float pointShadowFar;
uniform float localShadowResolution;
uniform int   fogSpotEnabled;
uniform int   fogSpotShadow;
uniform vec3  fogSpotPosition;
uniform vec3  fogSpotDirection;
uniform vec3  fogSpotDiffuse;
uniform float fogSpotPower;
uniform float fogSpotConstant;
uniform float fogSpotLinear;
uniform float fogSpotQuadratic;
uniform float fogSpotCutOff;
uniform float fogSpotOuterCutOff;
uniform float fogSpotDistance;
uniform int   fogPointEnabled;
uniform int   fogPointShadow;
uniform vec3  fogPointPosition;
uniform vec3  fogPointDiffuse;
uniform float fogPointPower;
uniform float fogPointConstant;
uniform float fogPointLinear;
uniform float fogPointQuadratic;
uniform float fogPointDistance;

uniform float motionBlurStrength;
uniform int   motionBlurSamples;

uniform sampler2D bloomTexture; // bloom / lens bright buffer (unit 5)

uniform int   enableRefraction;
uniform float refractionStrength;
uniform float refractionScale;
uniform float refractionSpeed;

uniform int   enableSubsurface;
uniform float sssStrength;
uniform float sssRadius;
uniform int   sssSamples;
uniform vec3  sssColor;

uniform int   enableVignette;
uniform float vignetteStrength;
uniform float vignetteRadius;
uniform float vignetteSoftness;

uniform int   enableFisheye;
uniform float fisheyeStrength;

// ---- Anti-aliasing ----
uniform int   historyValid;
uniform float taaBlend;
uniform sampler2D historyTexture;   // TAA history (unit 6)

// ---- Chromatic aberration / film grain ----
uniform int   enableChromaticAberration;
uniform float chromaticAberrationIntensity;
uniform int   enableFilmGrain;
uniform float filmGrainIntensity;
uniform float filmGrainSize;
uniform float filmGrainSpeed;

// ---- God rays ----
uniform int   enableGodRays;
uniform float godRayIntensity;
uniform vec2  godRaySunUV;
uniform int   godRaySunVisible;
uniform float godRayThreshold;
uniform int   godRaySamples;
uniform float godRayDecay;
uniform sampler2D godRayTexture;    // god-ray buffer (unit 7)

// ---- SSR quality ----
uniform float ssrThickness;
uniform float ssrEdgeFade;

// ---- SSR pseudo planar reflection ----
// When enabled, fragments lying on the camera's reflector plane use a
// plane-reflected ray instead of the surface-normal ray, giving a planar-mirror
// style reflection in screen space.
uniform int   enableSSRPlanar;
uniform vec3  ssrPlanarPoint;
uniform vec3  ssrPlanarNormal;
uniform float ssrPlanarClip;

// ---------------------------------------------------------------------------
// Reconstruction helpers (all math in view space; camera at the origin)
// ---------------------------------------------------------------------------
vec3 viewPosition(vec2 uv, float depth)
{
    vec4 clip = vec4(uv * 2.0 - 1.0, depth * 2.0 - 1.0, 1.0);
    vec4 view = inverseProjection * clip;
    return view.xyz / view.w;
}

vec3 viewNormal(vec3 p)
{
    vec3 n = normalize(cross(dFdx(p), dFdy(p)));
    // Face the camera (view-space camera sits at the origin looking down -Z).
    if (dot(n, -normalize(p)) < 0.0)
        n = -n;
    return n;
}

/** @brief Samples a screen-space effect buffer with an optional box blur.
 *  @p uv is the full-screen position, @p texel the inverse target resolution. */
vec4 sampleBlurred(sampler2D tex, vec2 uv, vec2 texel, int radius)
{
    if (radius <= 0)
        return texture(tex, uv);

    int r = clamp(radius, 0, 3);
    vec4 sum = vec4(0.0);
    float count = 0.0;
    for (int y = -r; y <= r; ++y)
    {
        for (int x = -r; x <= r; ++x)
        {
            vec2 suv = clamp(uv + vec2(float(x), float(y)) * texel, vec2(0.0), vec2(1.0));
            sum += texture(tex, suv);
            count += 1.0;
        }
    }
    return sum / max(count, 1.0);
}

/** @brief Depth-aware bilateral blur of a screen-space effect buffer.
 *
 *  Unlike the plain box blur, samples from a different surface (large
 *  view-space depth difference) are rejected so AO/reflections do not bleed
 *  across edges. The 2r+1 x 2r+1 footprint matches {@c sampleBlurred}. */
vec4 sampleBlurredBilateral(sampler2D tex, vec2 uv, vec2 texel, int radius,
                            vec3 centerViewPos)
{
    if (radius <= 0)
        return texture(tex, uv);

    int r = clamp(radius, 0, 3);
    vec4 sum = vec4(0.0);
    float count = 0.0;
    for (int y = -r; y <= r; ++y)
    {
        for (int x = -r; x <= r; ++x)
        {
            vec2 suv = clamp(uv + vec2(float(x), float(y)) * texel,
                             vec2(0.0), vec2(1.0));
            float d = texture(depthTexture, suv).r;
            if (d >= 1.0)
                continue;
            vec3 sp = viewPosition(suv, d);
            float weight = exp(-abs(sp.z - centerViewPos.z) * 4.0);
            sum += texture(tex, suv) * weight;
            count += weight;
        }
    }
    return count > 0.0001 ? sum / count : texture(tex, uv);
}

// ---------------------------------------------------------------------------
// Screen-space ambient occlusion
// ---------------------------------------------------------------------------
float computeSSAO(vec3 p, vec3 n)
{
    const int SAMPLES = 16;
    vec3 tangent = normalize(abs(n.y) < 0.99 ? cross(n, vec3(0.0, 1.0, 0.0))
                                             : cross(n, vec3(1.0, 0.0, 0.0)));
    vec3 bitangent = cross(n, tangent);

    // Interleaved gradient noise rotates the sample pattern per pixel so the
    // fixed 16-tap hemisphere does not produce structured banding.
    float ign = fract(52.9829189 * fract(0.06711056 * gl_FragCoord.x +
                                         0.00583715 * gl_FragCoord.y));
    float angleOffset = ign * 6.2831853;

    float occlusion = 0.0;
    for (int i = 0; i < SAMPLES; ++i)
    {
        float fi = float(i);
        // Deterministic hemisphere direction with a cosine-ish distribution.
        float angle = fi * 2.39996323 + angleOffset; // golden angle + per-pixel rotation
        float radius = sqrt((fi + 0.5) / float(SAMPLES));
        vec3 dir = normalize(tangent * (cos(angle) * radius)
                             + bitangent * (sin(angle) * radius)
                             + n * (0.35 + 0.65 * sqrt(1.0 - radius * radius)));
        float scale = mix(0.05, 1.0, (fi + 0.5) / float(SAMPLES));
        vec3 samplePos = p + dir * ssaoRadius * scale;

        vec4 clip = projectionMatrix * vec4(samplePos, 1.0);
        if (clip.w <= 0.0)
            continue;
        vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)
            continue;

        float sceneDepth = texture(depthTexture, uv).r;
        if (sceneDepth >= 1.0)
            continue;
        vec3 scenePos = viewPosition(uv, sceneDepth);

        // Occluded when the scene surface sits closer to the camera than the sample.
        float bias = 0.02;
        if (scenePos.z > samplePos.z + bias)
        {
            float range = smoothstep(0.0, 1.0, ssaoRadius / max(abs(p.z - scenePos.z), 0.0001));
            occlusion += range;
        }
    }

    occlusion /= float(SAMPLES);
    return clamp(1.0 - occlusion * ssaoIntensity, 0.0, 1.0);
}

// ---------------------------------------------------------------------------
// Screen-space reflections (view-space ray march against depth)
// ---------------------------------------------------------------------------
// Returns (hit colour, hit weight). The weight is 0 when the ray misses so the
// composite pass never darkens a surface where no reflection was found.
vec4 computeSSRRay(vec3 p, vec3 reflectDir, vec3 offsetDir)
{
    float stepSize = ssrMaxDistance / float(max(ssrSteps, 1));
    vec3 rayPos = p + normalize(offsetDir) * 0.08;
    vec3 hitColor = vec3(0.0);
    float hitWeight = 0.0;

    for (int i = 0; i < ssrSteps; ++i)
    {
        vec3 prevPos = rayPos;
        rayPos += reflectDir * stepSize;
        vec4 clip = projectionMatrix * vec4(rayPos, 1.0);
        if (clip.w <= 0.0)
            break;
        vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)
            break;

        float sceneDepth = texture(depthTexture, uv).r;
        if (sceneDepth >= 1.0)
            continue;
        vec3 scenePos = viewPosition(uv, sceneDepth);
        float delta = scenePos.z - rayPos.z;
        if (delta > 0.0 && delta < max(ssrThickness, 0.02))
        {
            // Refine the crossing by bisection between the previous and the
            // current ray positions; reduces the stair-stepping/noise of the
            // hit without increasing the number of march steps.
            vec3 lo = prevPos;
            vec3 hi = rayPos;
            vec2 hitUv = uv;
            for (int j = 0; j < 4; ++j)
            {
                vec3 mid = (lo + hi) * 0.5;
                vec4 c = projectionMatrix * vec4(mid, 1.0);
                if (c.w <= 0.0)
                    break;
                vec2 muv = c.xy / c.w * 0.5 + 0.5;
                if (muv.x < 0.0 || muv.x > 1.0 || muv.y < 0.0 || muv.y > 1.0)
                    break;
                float md = texture(depthTexture, muv).r;
                if (md >= 1.0)
                {
                    lo = mid;
                    continue;
                }
                vec3 mp = viewPosition(muv, md);
                if (mp.z - mid.z > 0.0)
                {
                    hi = mid;
                    hitUv = muv;
                }
                else
                {
                    lo = mid;
                }
            }
            hitColor = texture(screenTexture, hitUv).rgb;
            hitWeight = 1.0 - float(i) / float(max(ssrSteps, 1));
            break;
        }
    }

    return vec4(hitColor, hitWeight);
}

vec3 computeSSR(vec3 p, vec3 n)
{
    vec3 viewDir = normalize(p);
    vec3 reflectDir = normalize(reflect(viewDir, n));
    vec4 ray = computeSSRRay(p, reflectDir, n);
    return ray.rgb * ray.a;
}

// ---------------------------------------------------------------------------
// Screen-space diffuse global illumination: cosine-weighted hemisphere rays
// marched through the depth buffer, gathering the radiance of first hits.
// ---------------------------------------------------------------------------
vec3 computeSSGI(vec3 p, vec3 n)
{
    int RAY_STEPS = max(ssgiSteps, 1);
    int RAY_COUNT = max(ssgiRays, 1);

    vec3 up = abs(n.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 tangent = normalize(cross(up, n));
    vec3 bitangent = cross(n, tangent);

    vec3 indirect = vec3(0.0);
    float hits = 0.0;
    for (int r = 0; r < RAY_COUNT; ++r)
    {
        // Cosine-weighted hemisphere direction.
        float fr = (float(r) + 0.5) / float(RAY_COUNT);
        float angle = fr * 6.2831853;
        float sinTheta = sqrt(fr);
        float cosTheta = sqrt(max(1.0 - fr, 0.0));
        vec3 dir = normalize(tangent * (cos(angle) * sinTheta)
                             + bitangent * (sin(angle) * sinTheta)
                             + n * cosTheta);

        // March the ray in view space, testing against the depth buffer.
        vec3 rayPos = p + n * max(ssgiRadius * 0.02, 0.02);
        float stepLen = ssgiRadius / float(RAY_STEPS);
        for (int s = 1; s <= RAY_STEPS; ++s)
        {
            rayPos += dir * stepLen;
            vec4 clip = projectionMatrix * vec4(rayPos, 1.0);
            if (clip.w <= 0.0)
                break;
            vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
            if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)
                break;

            float sceneDepth = texture(depthTexture, uv).r;
            if (sceneDepth >= 1.0)
                continue;
            vec3 scenePos = viewPosition(uv, sceneDepth);
            float delta = scenePos.z - rayPos.z; // > 0: surface in front of the ray
            if (delta > 0.0 && delta < max(stepLen * 3.0, 0.15))
            {
                float t = float(s) / float(RAY_STEPS);
                float falloff = 1.0 - t * t;
                // Clamp the bounce so sunlit highlights cannot wash out the receiver.
                indirect += min(texture(screenTexture, uv).rgb, vec3(1.0)) * falloff;
                hits += 1.0;
                break;
            }
        }
    }

    // Mean radiance of the visible first hits. Rays that escape the screen are
    // excluded so open-sky surfaces are not darkened by the missing sky probe.
    return indirect / max(hits, 1.0) * ssgiIntensity;
}

// ---------------------------------------------------------------------------
// Tone mapping / colour grading (applied to the display-referred image).
// ---------------------------------------------------------------------------
vec3 applyToneMap(vec3 c)
{
    // Levels: map [black, white] to [0, 1].
    c = clamp((c - tmBlack) / max(tmWhite - tmBlack, 0.0001), 0.0, 1.0);

    // Midtone gamma.
    c = pow(c, vec3(1.0 / max(tmGamma, 0.05)));

    // Brightness, then contrast around mid-grey.
    c *= tmBrightness;
    c = (c - 0.5) * tmContrast + 0.5;
    c = clamp(c, 0.0, 1.0);

    // Saturation around Rec.709 luma.
    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = mix(vec3(luma), c, tmSaturation);

    // Hue rotation around the grey axis.
    if (abs(tmHue) > 0.0001)
    {
        float cosA = cos(tmHue);
        float sinA = sin(tmHue);
        vec3 k = vec3(0.57735027);
        c = c * cosA + cross(k, c) * sinA + k * dot(k, c) * (1.0 - cosA);
    }

    // Colour tint multiplier.
    c *= tmColor;
    return clamp(c, 0.0, 1.0);
}

// ---------------------------------------------------------------------------
// Hash / noise helpers
// ---------------------------------------------------------------------------
float hash12(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec2 hash22(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.xx + p3.yz) * p3.zy);
}

float valueNoise(vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    float a = hash12(i);
    float b = hash12(i + vec2(1.0, 0.0));
    float c = hash12(i + vec2(0.0, 1.0));
    float d = hash12(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float fbm4(vec2 p)
{
    float sum = 0.0;
    float amp = 0.5;
    for (int i = 0; i < 4; ++i)
    {
        sum += amp * valueNoise(p);
        p = p * 2.03 + vec2(17.1, 9.2);
        amp *= 0.5;
    }
    return sum;
}

// ---------------------------------------------------------------------------
// Screen-space contact shadows
// ---------------------------------------------------------------------------
float computeContactShadow(vec3 p, int steps, float maxDistance)
{
    vec3 L = normalize(contactShadowLightDir);
    int total = clamp(steps, 1, 32);
    float occlusion = 0.0;
    float bias = max(contactShadowThickness * 0.25, 0.005);

    for (int i = 1; i <= 32; ++i)
    {
        if (i > total)
            break;

        float f = float(i) / float(total);
        // More samples close to the receiver where contact detail matters most.
        float t = maxDistance * f * f;
        vec3 q = p + L * t;
        vec4 clip = projectionMatrix * vec4(q, 1.0);
        if (clip.w <= 0.0)
            break;
        vec2 suv = clip.xy / clip.w * 0.5 + 0.5;
        if (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0)
            break;

        float sd = texture(depthTexture, suv).r;
        if (sd >= 1.0)
            continue;

        vec3 sp = viewPosition(suv, sd);
        float diff = sp.z - q.z; // > 0: occluder lies between the receiver and the ray point
        if (diff > bias && diff < contactShadowThickness + t * 0.5)
        {
            float w = 1.0 - f * 0.7;
            occlusion = max(occlusion, w);
        }
    }
    return clamp(occlusion * contactShadowIntensity, 0.0, 1.0);
}

// ---------------------------------------------------------------------------
// Depth of field
// ---------------------------------------------------------------------------
vec3 sampleDepthOfField(vec2 baseUV, float blurPixels)
{
    if (blurPixels <= 0.35)
        return texture(screenTexture, clamp(baseUV, 0.0, 1.0)).rgb;

    int samples = clamp(dofSamples, 1, 32);
    vec3 sum = vec3(0.0);
    float jitter = hash12(baseUV * resolution + vec2(13.7, 5.1)) * 6.2831853;
    vec2 invRes = 1.0 / resolution;

    for (int i = 0; i < 32; ++i)
    {
        if (i >= samples)
            break;
        float fi = float(i) + 0.5;
        float r = sqrt(fi / float(samples));
        float theta = fi * 2.39996323 + jitter;
        vec2 offset = vec2(cos(theta), sin(theta)) * (r * blurPixels);
        sum += texture(screenTexture, clamp(baseUV + offset * invRes, 0.0, 1.0)).rgb;
    }
    return sum / float(samples);
}

// ---------------------------------------------------------------------------
// Water drops / rain on the lens
// ---------------------------------------------------------------------------
vec2 computeWaterDrops(vec2 uv, out vec3 highlight)
{
    highlight = vec3(0.0);
    vec2 offset = vec2(0.0);
    float time = screenTime * max(waterDropSpeed, 0.0);
    float aspect = resolution.x / max(resolution.y, 1.0);

    // Two layers of droplets sliding down the lens.
    for (int layer = 0; layer < 2; ++layer)
    {
        float scale = (layer == 0) ? 6.0 : 12.0;
        vec2 grid = vec2(scale * aspect, scale);
        vec2 p = uv * grid + vec2(17.3 * float(layer), time * (layer == 0 ? 0.28 : 0.55));
        vec2 cell = floor(p);
        vec2 f = fract(p);

        for (int oy = -1; oy <= 1; ++oy)
        {
            for (int ox = -1; ox <= 1; ++ox)
            {
                vec2 cid = cell + vec2(float(ox), float(oy));
                vec2 h = hash22(cid + vec2(3.7, 9.1) * float(layer + 1));
                float presence = step(h.x, clamp(waterDropDensity, 0.0, 1.5) *
                                            (layer == 0 ? 0.55 : 0.35));
                if (presence < 0.5)
                    continue;

                vec2 center = vec2(float(ox), float(oy)) +
                              vec2(0.18 + 0.64 * h.x, 0.18 + 0.64 * h.y);
                vec2 d = f - center;
                float radius = mix(0.10, 0.30, h.y);
                float shape = length(d * vec2(1.0, 0.70));
                if (shape < radius)
                {
                    vec2 dn = d / max(radius, 0.0001);
                    float z = sqrt(max(1.0 - dot(dn, dn), 0.0));
                    offset -= dn * (0.65 + 0.5 * h.x) * (0.055 / scale) * waterDropIntensity;
                    float spec = smoothstep(0.45, 0.95, z) *
                                 (1.0 - smoothstep(0.15, 0.65, length(dn - vec2(-0.25, 0.35))));
                    highlight += vec3(1.0, 0.98, 0.96) * spec * waterDropIntensity * 0.040;
                    float rim = smoothstep(0.55, 1.0, length(dn));
                    highlight -= vec3(0.015, 0.020, 0.030) * rim * waterDropIntensity;
                }
            }
        }
    }

    // Thin rain streaks crossing the lens.
    if (waterRain > 0.001)
    {
        float rx = uv.x * 42.0 * aspect;
        float col = floor(rx);
        float rxh = hash12(vec2(col, 3.17));
        float lx = fract(rx);
        float line = 1.0 - smoothstep(0.012, 0.045,
                                      abs(lx - (0.15 + 0.7 * hash12(vec2(col, 8.41)))));
        float ry = uv.y * 3.5 + time * (1.4 + 1.6 * rxh);
        float seg = fract(ry + rxh * 9.0);
        float streak = smoothstep(0.0, 0.12, seg) * (1.0 - smoothstep(0.55, 1.0, seg));
        float rain = line * streak * clamp(waterRain, 0.0, 1.5);
        offset.x -= (fract(lx * 7.0 + rxh * 13.0) - 0.5) * rain * 0.025 * waterDropIntensity;
        highlight += vec3(0.70, 0.82, 1.0) * rain * 0.02 * waterDropIntensity;
    }

    return clamp(uv + offset, vec2(0.001), vec2(0.999));
}

// ---------------------------------------------------------------------------
// Procedural lens dirt mask
// ---------------------------------------------------------------------------
float lensDirtMask(vec2 uv)
{
    float aspect = resolution.x / max(resolution.y, 1.0);
    vec2 q = (uv - vec2(0.5)) * vec2(aspect, 1.0) * lensDirtScale;
    float n1 = fbm4(q * 5.0 + vec2(1.7, 9.2));
    float n2 = fbm4(q * 19.0 + vec2(4.1, 2.3));
    float mask = smoothstep(0.24, 0.58, n1) * 0.65 + smoothstep(0.32, 0.68, n2) * 0.55;

    vec2 cell = q * 34.0;
    vec2 f = fract(cell) - vec2(0.5);
    float h = hash12(floor(cell) + vec2(3.7, 1.3));
    float speck = (1.0 - smoothstep(0.08, 0.28, length(f))) * smoothstep(0.86, 0.98, h);
    return clamp(mask + speck * 0.8, 0.0, 1.8);
}

// ---------------------------------------------------------------------------
// Screen-space lens flare (ghosts mirrored through the screen centre)
// ---------------------------------------------------------------------------
vec3 computeLensFlare(vec2 uv, vec3 bright)
{
    vec3 flare = vec3(0.0);
    int ghosts = clamp(lensFlareGhosts, 1, 8);
    for (int i = 0; i < 8; ++i)
    {
        if (i >= ghosts)
            break;
        float fi = float(i);
        float t = -0.35 - 0.42 * fi;
        vec2 guv = vec2(0.5) + (uv - vec2(0.5)) * (t * lensFlareSpread);
        vec3 g = texture(bloomTexture, clamp(guv, vec2(0.0), vec2(1.0))).rgb;
        vec3 tint = vec3(1.0) + 0.18 * cos(vec3(0.0, 2.094, 4.188) + fi * 1.9);
        flare += g * tint * (1.0 / (1.0 + 0.45 * fi));
    }
    flare += bright * 0.15;
    return flare * lensFlareIntensity;
}

// ---------------------------------------------------------------------------
// Henyey-Greenstein phase function for fog scattering
// ---------------------------------------------------------------------------
float henyeyGreenstein(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 0.0001);
    return (1.0 - g2) / (4.0 * 3.14159265 * pow(denom, 1.5));
}

// Volumetric light-shaft shadow lookups (single tap: this runs per march step).
float fogSpotShadowFactor(vec3 worldPos)
{
    vec4 lp = spotShadowMatrix * vec4(worldPos, 1.0);
    vec3 p = lp.xyz / max(lp.w, 1e-6);
    p = p * 0.5 + 0.5;
    if (p.z <= 0.0 || p.z >= 1.0 || p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0)
        return 1.0;
    float depth = texture(localShadowMapArray, vec3(p.xy, 0.0)).r;
    return (p.z - 0.0015 > depth) ? 0.0 : 1.0;
}

float fogPointShadowFactor(vec3 worldPos)
{
    vec3 toFrag = worldPos - fogPointPosition;
    float dist = length(toFrag);
    if (dist <= 0.0001)
        return 1.0;
    vec3 d = toFrag / dist;
    float ax = abs(d.x), ay = abs(d.y), az = abs(d.z);
    int face; vec2 uv; float major;
    if (ax >= ay && ax >= az)
    {
        major = ax;
        if (d.x > 0.0) { face = 0; uv = vec2(0.5 + 0.5 * d.z / major, 0.5 + 0.5 * d.y / major); }
        else           { face = 1; uv = vec2(0.5 - 0.5 * d.z / major, 0.5 + 0.5 * d.y / major); }
    }
    else if (ay >= az)
    {
        major = ay;
        if (d.y > 0.0) { face = 2; uv = vec2(0.5 + 0.5 * d.x / major, 0.5 + 0.5 * d.z / major); }
        else           { face = 3; uv = vec2(0.5 + 0.5 * d.x / major, 0.5 - 0.5 * d.z / major); }
    }
    else
    {
        major = az;
        if (d.z > 0.0) { face = 4; uv = vec2(0.5 - 0.5 * d.x / major, 0.5 + 0.5 * d.y / major); }
        else           { face = 5; uv = vec2(0.5 + 0.5 * d.x / major, 0.5 + 0.5 * d.y / major); }
    }
    float axisDist = major * dist;
    if (axisDist >= pointShadowFar)
        return 1.0;
    const float nearZ = 0.05;
    float z = (pointShadowFar + nearZ) / (pointShadowFar - nearZ)
            - (2.0 * pointShadowFar * nearZ) / ((pointShadowFar - nearZ) * axisDist);
    float current = z * 0.5 + 0.5;
    float depth = texture(localShadowMapArray, vec3(uv, float(1 + face))).r;
    return (current - 0.002 > depth) ? 0.0 : 1.0;
}

float fogDensityAt(vec3 p)
{
    float height = exp(-max(fogHeightFalloff, 0.0) * max(p.y, 0.0));
    float noise = 1.0;
    if (fogNoiseStrength > 0.001)
    {
        vec3 np = p * max(fogNoiseScale, 1e-5) + vec3(0.0, -screenTime * max(fogNoiseSpeed, 0.0), 0.0);
        float n = texture(fogNoiseTexture, np).r;
        noise = mix(1.0, 0.25 + 1.5 * n, clamp(fogNoiseStrength, 0.0, 1.0));
    }
    return max(fogDensity, 0.0) * height * noise;
}

// ---------------------------------------------------------------------------
// Fisheye, refraction and subsurface helpers
// ---------------------------------------------------------------------------
vec2 computeFisheyeUV(vec2 uv)
{
    float aspect = resolution.x / max(resolution.y, 1.0);
    vec2 d = (uv - vec2(0.5)) * 2.0;
    vec2 da = d * vec2(aspect, 1.0);
    float r2 = dot(da, da);
    float maxR2 = aspect * aspect + 1.0;
    float k = max(fisheyeStrength, 0.0) * 0.12;
    float s = (1.0 + k * r2) / (1.0 + k * maxR2);
    return vec2(0.5) + d * 0.5 * s;
}

vec2 computeRefractionUV(vec2 uv)
{
    float aspect = resolution.x / max(resolution.y, 1.0);
    vec2 p = vec2(uv.x * aspect, uv.y) * max(refractionScale, 0.001);
    float t = screenTime * refractionSpeed;
    float n1 = fbm4(p + vec2(t * 0.6, -t * 0.4));
    float n2 = fbm4(p * 1.37 + vec2(8.3, 4.1) + vec2(-t * 0.5, t * 0.7));
    vec2 ripple = (vec2(n1, n2) - vec2(0.5)) * 2.0;
    vec2 offset = ripple * 0.035 * refractionStrength;
    return clamp(uv + offset, vec2(0.001), vec2(0.999));
}

vec3 computeSubsurface(vec2 uv, vec3 centerColor, float centerDist)
{
    int samples = clamp(sssSamples, 1, 24);
    float radiusPx = max(sssRadius, 0.0) * (resolution.y / 1080.0);
    vec3 scatter = vec3(0.0);
    float weightSum = 0.0;

    for (int i = 0; i < 24; ++i)
    {
        if (i >= samples)
            break;
        float fi = float(i) + 0.5;
        float r = sqrt(fi / float(samples));
        float theta = fi * 2.39996323;
        vec2 offsetPx = vec2(cos(theta), sin(theta)) * (r * radiusPx);
        vec2 suv = clamp(uv + offsetPx / resolution, vec2(0.001), vec2(0.999));
        float sd = texture(depthTexture, suv).r;
        if (sd >= 1.0)
            continue;

        vec3 sp = viewPosition(suv, sd);
        float depthWeight = exp(-abs(length(sp) - centerDist) * 0.35);
        vec3 c = texture(screenTexture, suv).rgb;
        vec3 excess = max(c - centerColor, vec3(0.0));
        float spatialWeight = 1.0 - r * 0.5;
        float w = depthWeight * spatialWeight;
        scatter += excess * w;
        weightSum += w;
    }
    return scatter / max(weightSum, 1.0) * sssStrength * sssColor;
}

// ---------------------------------------------------------------------------
// Final-pass helpers
// ---------------------------------------------------------------------------

// Compact FXAA (Lottes-style) used as a final edge-smoothing pass. The
// parameters are tuned for a display-referred image; gamma is not baked in.
vec3 applyFXAA(vec2 uv)
{
    vec2 texel = 1.0 / resolution;
    const vec3 luma = vec3(0.299, 0.587, 0.114);

    vec3 rgbM  = texture(screenTexture, uv).rgb;
    vec3 rgbNW = texture(screenTexture, uv + vec2(-1.0, -1.0) * texel).rgb;
    vec3 rgbNE = texture(screenTexture, uv + vec2( 1.0, -1.0) * texel).rgb;
    vec3 rgbSW = texture(screenTexture, uv + vec2(-1.0,  1.0) * texel).rgb;
    vec3 rgbSE = texture(screenTexture, uv + vec2( 1.0,  1.0) * texel).rgb;

    float lumaM  = dot(rgbM, luma);
    float lumaNW = dot(rgbNW, luma);
    float lumaNE = dot(rgbNE, luma);
    float lumaSW = dot(rgbSW, luma);
    float lumaSE = dot(rgbSE, luma);

    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
    if (lumaMax - lumaMin < max(0.0312, lumaMax * 0.125))
        return rgbM;

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * 0.03125, 0.0078125);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-8.0), vec2(8.0)) * texel;

    vec3 rgbA = 0.5 * (
        texture(screenTexture, clamp(uv + dir * (1.0 / 3.0 - 0.5),
                                     vec2(0.0), vec2(1.0))).rgb +
        texture(screenTexture, clamp(uv + dir * (2.0 / 3.0 - 0.5),
                                     vec2(0.0), vec2(1.0))).rgb);
    vec3 rgbB = rgbA * 0.5 + 0.25 * (
        texture(screenTexture, clamp(uv + dir * -0.5,
                                     vec2(0.0), vec2(1.0))).rgb +
        texture(screenTexture, clamp(uv + dir * 0.5,
                                     vec2(0.0), vec2(1.0))).rgb);

    float lumaB = dot(rgbB, luma);
    if (lumaB < lumaMin || lumaB > lumaMax)
        return rgbA;
    return rgbB;
}

void main()
{
    // Derive the UV from the fragment position instead of the interpolated
    // TexCoord varying: the Game renderer's full-screen quad does not feed
    // attribute location 1, which made every sample collapse to one texel.
    vec2 uv = gl_FragCoord.xy / resolution;
    float depth = texture(depthTexture, uv).r;

    // ---- SSGI pass ------------------------------------------------------
    if (postMode == 1)
    {
        if (depth >= 1.0)
        {
            FragColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        vec3 p = viewPosition(uv, depth);
        vec3 n = viewNormal(p);
        FragColor = vec4(computeSSGI(p, n), 1.0);
        return;
    }

    // ---- SSR pass (premultiplied colour + blend weight in alpha) --------
    if (postMode == 2)
    {
        if (depth >= 1.0)
        {
            FragColor = vec4(0.0);
            return;
        }
        vec3 p = viewPosition(uv, depth);
        vec3 n = viewNormal(p);
        vec3 viewDir = normalize(p);
        vec3 reflectDir = normalize(reflect(viewDir, n));

        vec4 normalRay = computeSSRRay(p, reflectDir, n);
        // Premultiply colour by hit weight; a miss (weight 0) contributes
        // nothing and must not darken the surface.
        vec3 reflection = normalRay.rgb * normalRay.a;
        float hitWeight = normalRay.a;

        float fresnel = pow(1.0 - clamp(dot(n, normalize(-p)), 0.0, 1.0), 4.0);
        // The composite pass multiplies SSR by the per-pixel material
        // reflectivity mask (metallic/roughness), so keep a visible base +
        // grazing boost here.
        float blendScale = clamp(ssrIntensity * (0.75 + 1.5 * fresnel), 0.0, 1.0);

        if (enableSSRPlanar == 1)
        {
            // Pseudo planar reflection: surfaces whose normal follows the
            // camera's reflector plane reflect their view ray about the plane
            // normal and march that ray through the screen-space depth buffer.
            vec3 worldPos = (inverseView * vec4(p, 1.0)).xyz;
            vec3 planeN = normalize(ssrPlanarNormal);
            vec3 worldN = normalize(mat3(inverseView) * n);
            float planarMask = smoothstep(0.0, 0.35, dot(worldN, planeN));
            if (planarMask > 0.001)
            {
                vec3 toFrag = normalize(worldPos - cameraPosition);
                vec3 planeReflWorld = reflect(toFrag, planeN);
                vec3 planeReflView = normalize((viewMatrix * vec4(planeReflWorld, 0.0)).xyz);
                vec3 planeOffsetView = normalize((viewMatrix * vec4(planeN, 0.0)).xyz);
                vec4 planeRay = computeSSRRay(p, planeReflView, planeOffsetView);
                reflection = mix(reflection, planeRay.rgb * planeRay.a, planarMask);
                hitWeight = mix(hitWeight, planeRay.a, planarMask);
                // Material reflectivity (metallic/roughness) is applied by the
                // composite's material mask; use full weight here.
                blendScale = mix(blendScale, 1.0, planarMask);
            }
        }

        float blend = clamp(blendScale * hitWeight, 0.0, 1.0);
        FragColor = vec4(reflection * blendScale, blend);
        return;
    }

    // ---- SSAO pass ------------------------------------------------------
    if (postMode == 3)
    {
        float aoOut = 1.0;
        if (depth < 1.0)
        {
            vec3 p = viewPosition(uv, depth);
            vec3 n = viewNormal(p);
            aoOut = computeSSAO(p, n);
        }
        FragColor = vec4(aoOut, aoOut, aoOut, 1.0);
        return;
    }

    // ---- Bloom bright pass ----------------------------------------------
    if (postMode == 4)
    {
        vec2 tx = bloomSourceTexel;
        vec3 c = texture(screenTexture, uv + tx * vec2(-1.0, -1.0)).rgb +
                 texture(screenTexture, uv + tx * vec2( 1.0, -1.0)).rgb +
                 texture(screenTexture, uv + tx * vec2(-1.0,  1.0)).rgb +
                 texture(screenTexture, uv + tx * vec2( 1.0,  1.0)).rgb;
        c *= 0.25;

        float brightness = max(c.r, max(c.g, c.b));
        float knee = max(bloomThreshold * 0.5, 0.001);
        float soft = clamp(brightness - bloomThreshold + knee, 0.0, 2.0 * knee);
        soft = soft * soft / (4.0 * knee + 0.0001);
        float contribution = max(soft, brightness - bloomThreshold) / max(brightness, 0.0001);
        c *= clamp(contribution, 0.0, 1.0);
        FragColor = vec4(c, 1.0);
        return;
    }

    // ---- Bloom separable blur (horizontal / vertical) --------------------
    if (postMode == 5 || postMode == 6)
    {
        vec2 dir = (postMode == 5) ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
        vec2 stepUV = bloomSourceTexel * dir * bloomRadius;

        vec3 sum = texture(screenTexture, uv).rgb * 0.227027;
        sum += (texture(screenTexture, uv + stepUV).rgb +
                texture(screenTexture, uv - stepUV).rgb) * 0.1945946;
        sum += (texture(screenTexture, uv + stepUV * 2.0).rgb +
                texture(screenTexture, uv - stepUV * 2.0).rgb) * 0.1216216;
        sum += (texture(screenTexture, uv + stepUV * 3.0).rgb +
                texture(screenTexture, uv - stepUV * 3.0).rgb) * 0.054054;
        sum += (texture(screenTexture, uv + stepUV * 4.0).rgb +
                texture(screenTexture, uv - stepUV * 4.0).rgb) * 0.016216;
        FragColor = vec4(sum, 1.0);
        return;
    }

    // ---- Camera-motion vector blur --------------------------------------
    if (postMode == 7)
    {
        vec3 col = texture(screenTexture, uv).rgb;
        vec3 pView = viewPosition(uv, depth);
        vec4 world = inverseView * vec4(pView, 1.0);
        vec4 clipPrev = previousViewProjection * world;
        if (clipPrev.w > 0.0001)
        {
            vec2 prevUV = clipPrev.xy / clipPrev.w * 0.5 + 0.5;
            vec2 vel = (uv - prevUV) * motionBlurStrength;
            float len = length(vel);
            if (len > 0.2)
                vel *= 0.2 / len;

            int samples = clamp(motionBlurSamples, 1, 16);
            vec3 sum = vec3(0.0);
            for (int i = 0; i < 16; ++i)
            {
                if (i >= samples)
                    break;
                float f = (samples == 1) ? 0.5 : float(i) / float(samples - 1);
                vec2 suv = clamp(uv + vel * (f - 0.5), vec2(0.001), vec2(0.999));
                sum += texture(screenTexture, suv).rgb;
            }
            col = sum / float(samples);
        }
        FragColor = vec4(col, 1.0);
        return;
    }

    // ---- God rays (radial gather toward the projected sun) --------------
    if (postMode == 8)
    {
        vec3 rays = vec3(0.0);
        if (godRaySunVisible == 1 && godRaySamples > 0)
        {
            int samples = clamp(godRaySamples, 1, 64);
            // If the sun itself is hidden by geometry there are no visible shafts.
            if (texture(depthTexture, godRaySunUV).r >= 0.999)
            {
                vec2 delta = (godRaySunUV - uv) / float(samples);
                vec2 suv = uv;
                vec3 acc = vec3(0.0);
                float weight = 1.0;
                for (int i = 0; i < 64; ++i)
                {
                    if (i >= samples)
                        break;
                    suv += delta;
                    if (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0)
                        break;
                    float d = texture(depthTexture, suv).r;
                    if (d >= 0.999)
                    {
                        vec3 c = texture(screenTexture, suv).rgb;
                        // Synthetic sun source: keeps shafts visible even when
                        // the skybox's bright spot is not aligned with the light.
                        float glow = exp(-length(suv - godRaySunUV) * 18.0);
                        c += sunColor * glow * 2.0;
                        float l = max(c.r, max(c.g, c.b));
                        float m = max(l - godRayThreshold, 0.0) / max(l, 0.0001);
                        acc += c * m * weight;
                    }
                    weight *= godRayDecay;
                }
                rays = acc / float(samples);
            }
        }
        FragColor = vec4(rays, 1.0);
        return;
    }

    // ---- Temporal anti-aliasing resolve ---------------------------------
    if (postMode == 9)
    {
        vec3 current = texture(screenTexture, uv).rgb;
        vec3 resolved = current;
        if (historyValid == 1)
        {
            vec2 tx = 1.0 / resolution;
            vec3 currentMin = current;
            vec3 currentMax = current;
            for (int y = -1; y <= 1; ++y)
            {
                for (int x = -1; x <= 1; ++x)
                {
                    vec3 c = texture(screenTexture,
                                     clamp(uv + vec2(float(x), float(y)) * tx,
                                           vec2(0.0), vec2(1.0))).rgb;
                    currentMin = min(currentMin, c);
                    currentMax = max(currentMax, c);
                }
            }

            // Reproject this pixel through the previous (jittered) camera.
            vec3 viewPos = viewPosition(uv, depth);
            vec4 world = inverseView * vec4(viewPos, 1.0);
            vec4 clipPrev = previousViewProjection * world;
            if (clipPrev.w > 0.0001)
            {
                vec2 prevUV = clipPrev.xy / clipPrev.w * 0.5 + 0.5;
                if (prevUV.x >= 0.0 && prevUV.x <= 1.0 &&
                    prevUV.y >= 0.0 && prevUV.y <= 1.0)
                {
                    float motion = length(prevUV - uv);
                    float historyWeight = taaBlend *
                                          (1.0 - smoothstep(0.05, 0.2, motion));
                    vec3 history = texture(historyTexture, prevUV).rgb;
                    history = clamp(history, currentMin, currentMax);
                    resolved = mix(current, history, clamp(historyWeight, 0.0, 0.95));
                }
            }
        }
        FragColor = vec4(resolved, 1.0);
        return;
    }

    // ---- FXAA ------------------------------------------------------------
    if (postMode == 10)
    {
        FragColor = vec4(applyFXAA(uv), 1.0);
        return;
    }

    // ---- Display pass: chromatic aberration + film grain -----------------
    if (postMode == 11)
    {
        vec2 dir = uv - vec2(0.5);
        float aspect = resolution.x / max(resolution.y, 1.0);
        vec2 da = dir * vec2(aspect, 1.0);
        float r2 = dot(da, da);
        vec3 color;
        if (enableChromaticAberration == 1)
        {
            vec2 shift = dir * r2 * chromaticAberrationIntensity * 0.05;
            color.r = texture(screenTexture,
                              clamp(uv + shift, vec2(0.001), vec2(0.999))).r;
            color.g = texture(screenTexture, uv).g;
            color.b = texture(screenTexture,
                              clamp(uv - shift, vec2(0.001), vec2(0.999))).b;
        }
        else
        {
            color = texture(screenTexture, uv).rgb;
        }

        if (enableFilmGrain == 1)
        {
            float grainTime = floor(screenTime * max(filmGrainSpeed, 0.0) * 24.0);
            vec2 grainUV = floor(uv * resolution / max(filmGrainSize, 0.001));
            float n = hash12(grainUV + vec2(grainTime * 17.0, grainTime * 37.0)) - 0.5;
            float luma = dot(color, vec3(0.2126, 0.7152, 0.0722));
            float grainWeight = 1.0 - luma * 0.7;
            color += vec3(n * filmGrainIntensity * 2.0 * grainWeight);
        }
        FragColor = vec4(clamp(color, 0.0, 1.0), 1.0);
        return;
    }

    // ---- Composite ------------------------------------------------------
    // Lens distortion is applied to everything sampled from the scene, while
    // vignette/fade stay in output space.
    vec2 outUV = uv;
    if (enableFisheye == 1)
    {
        uv = computeFisheyeUV(uv);
        depth = texture(depthTexture, uv).r;
    }

    vec3 viewPos = viewPosition(uv, depth);
    vec3 worldPos = (inverseView * vec4(viewPos, 1.0)).xyz;

    // Water drops / rain refract the base image.
    vec2 baseUV = uv;
    if (enableRefraction == 1)
        baseUV = computeRefractionUV(baseUV);
    vec3 waterHighlight = vec3(0.0);
    if (enableWaterDrops == 1)
        baseUV = computeWaterDrops(baseUV, waterHighlight);
    baseUV = clamp(baseUV, vec2(0.0), vec2(1.0));

    // Scene colour, with optional depth-of-field blur.
    vec3 color;
    if (enableDepthOfField == 1)
    {
        float focusRange = max(dofFocusRange, 0.001);
        float coc = clamp((abs(length(viewPos) - dofFocusDistance) - focusRange) / focusRange,
                          0.0, 1.0);
        coc *= coc;
        float blurPixels = coc * max(dofIntensity, 0.0) * (resolution.y / 1080.0);
        color = sampleDepthOfField(baseUV, blurPixels);
    }
    else
    {
        color = texture(screenTexture, baseUV).rgb;
    }

    vec3 result = color;

    // Geometry-only screen-space effects.
    if (depth < 1.0)
    {
        float ao = 1.0;
        if (enableSSAO == 1)
        {
            vec4 aoSample = sampleBlurredBilateral(
                aoTexture, uv, 1.0 / max(aoBufferResolution, vec2(1.0)),
                ssaoBlur, viewPos);
            ao = clamp(aoSample.r, 0.0, 1.0);
        }
        result = color * ao;

        if (enableSSGI == 1)
        {
            vec3 gi = sampleBlurred(giTexture, uv,
                                    1.0 / max(giResolution, vec2(1.0)),
                                    ssgiBlur).rgb;
            result += gi * ao * 0.25;
        }

        if (enableSSR == 1)
        {
            vec4 ssr = sampleBlurredBilateral(
                ssrTexture, uv, 1.0 / max(ssrBufferResolution, vec2(1.0)),
                ssrBlur, viewPos);
            // Mask SSR by the material's metallic/roughness reflectivity:
            // matte dielectrics and non-reflective materials must not reflect.
            float materialMask = 1.0;
            if (enableMaterialMask == 1)
                materialMask = clamp(texture(materialMaskTexture, uv).r, 0.0, 1.0);
            float blend = clamp(ssr.a, 0.0, 1.0) * materialMask;
            vec3 ssrColor = ssr.rgb * materialMask;
            if (ssrEdgeFade > 0.0001)
            {
                float edgeDist = min(min(uv.x, 1.0 - uv.x),
                                     min(uv.y, 1.0 - uv.y));
                float edgeFade = smoothstep(0.0, ssrEdgeFade, edgeDist);
                blend *= edgeFade;
                ssrColor *= edgeFade;
            }
            result = result * (1.0 - blend) + ssrColor;
        }

        if (enableContactShadows == 1)
        {
            float contact = computeContactShadow(viewPos, contactShadowSteps, contactShadowDistance);
            result *= (1.0 - contact);
        }

        if (enableSubsurface == 1)
        {
            result += computeSubsurface(uv, result, length(viewPos));
        }

        if (enableFogScattering == 1)
        {
            float dist = length(viewPos);
            vec3 viewDirWorld = normalize(worldPos - cameraPosition);
            if (fogVolumetric == 1)
            {
                // Ray-marched fog: 3D noise density, height falloff and
                // in-scattering from the sun plus the first shadowed spot and
                // point light. Scene depth bounds the ray.
                float maxT = min(dist, fogStart + fogMaxDistance);
                float start = min(fogStart, maxT);
                int n = clamp(fogSteps, 8, 128);
                float dt = (maxT - start) / float(n);
                if (dt > 0.0)
                {
                    float trans = 1.0;
                    vec3 scatter = vec3(0.0);
                    float g = clamp(fogAnisotropy, -0.9, 0.9);
                    vec3 sunTo = normalize(-sunDirection);
                    float sunPhase = henyeyGreenstein(dot(viewDirWorld, sunTo), g);
                    vec3 sunScatter = sunColor * sunPhase * fogSunStrength;
                    for (int i = 0; i < 128; ++i)
                    {
                        if (i >= n || trans < 0.002)
                            break;
                        vec3 p = cameraPosition + viewDirWorld * (start + (float(i) + 0.5) * dt);
                        float sigma = fogDensityAt(p);
                        if (sigma <= 0.0)
                            continue;
                        vec3 lighting = sunScatter;
                        if (fogSpotEnabled == 1)
                        {
                            vec3 toL = fogSpotPosition - p;
                            float d = length(toL);
                            vec3 ldir = toL / max(d, 1e-4);
                            vec3 sdir = normalize(fogSpotDirection);
                            float theta = dot(-ldir, sdir);
                            float cone = clamp((theta - fogSpotOuterCutOff) /
                                               max(fogSpotCutOff - fogSpotOuterCutOff, 1e-4),
                                               0.0, 1.0);
                            float range = (fogSpotDistance > 0.0 && d > fogSpotDistance) ? 0.0 : 1.0;
                            float att = max(fogSpotPower, 0.0) * cone * range /
                                        max(fogSpotConstant + fogSpotLinear * d +
                                            fogSpotQuadratic * d * d, 1e-4);
                            float sh = (fogSpotShadow == 1) ? fogSpotShadowFactor(p) : 1.0;
                            float phase = henyeyGreenstein(dot(viewDirWorld, ldir), g);
                            lighting += fogSpotDiffuse * att * sh * phase * fogLightStrength;
                        }
                        if (fogPointEnabled == 1)
                        {
                            vec3 toL = fogPointPosition - p;
                            float d = length(toL);
                            vec3 ldir = toL / max(d, 1e-4);
                            float range = (fogPointDistance > 0.0 && d > fogPointDistance) ? 0.0 : 1.0;
                            float att = max(fogPointPower, 0.0) * range /
                                        max(fogPointConstant + fogPointLinear * d +
                                            fogPointQuadratic * d * d, 1e-4);
                            float sh = (fogPointShadow == 1) ? fogPointShadowFactor(p) : 1.0;
                            float phase = henyeyGreenstein(dot(viewDirWorld, ldir), g);
                            lighting += fogPointDiffuse * att * sh * phase * fogLightStrength;
                        }
                        float a = 1.0 - exp(-sigma * dt * max(fogIntensity, 0.0));
                        scatter += trans * a * (fogColor + lighting);
                        trans *= (1.0 - a);
                    }
                    result = result * trans + scatter;
                }
            }
            else
            {
                float fogAmount = 1.0 - exp(-max(fogDensity, 0.0) * max(dist - fogStart, 0.0));
                fogAmount = clamp(fogAmount * fogIntensity, 0.0, 1.0);
                vec3 toSun = normalize(-sunDirection);
                float cosTheta = dot(viewDirWorld, toSun);
                float phase = henyeyGreenstein(cosTheta, clamp(fogAnisotropy, -0.9, 0.9));
                vec3 scatter = fogColor + sunColor * phase * fogSunStrength;
                result = mix(result, scatter, fogAmount);
            }
        }
    }

    result += waterHighlight;

    if (enableGodRays == 1)
        result += texture(godRayTexture, uv).rgb * godRayIntensity;

    // Bloom / lens flare / lens dirt, added in HDR before tone mapping.
    if (enableBloom == 1 || enableLensFlare == 1 || enableLensDirt == 1)
    {
        vec3 bloom = texture(bloomTexture, uv).rgb;
        if (enableBloom == 1)
            result += bloom * bloomIntensity;
        if (enableLensFlare == 1)
            result += computeLensFlare(uv, bloom);
        if (enableLensDirt == 1)
            result += bloom * lensDirtMask(uv) * lensDirtIntensity;
    }

    if (enableHDR == 1)
    {
        vec3 mapped = result * exposure;
        mapped = (mapped * (2.51 * mapped + 0.03)) /
                 (mapped * (2.43 * mapped + 0.59) + 0.14);
        result = pow(max(mapped, vec3(0.0)), vec3(1.0 / 2.2));
    }

    result = max(result, vec3(0.0));
    if (enableToneMap == 1)
        result = applyToneMap(result);

    if (enableVignette == 1)
    {
        float aspect = resolution.x / max(resolution.y, 1.0);
        float radius = length((outUV - vec2(0.5)) * vec2(aspect, 1.0)) * 2.0;
        float v = smoothstep(vignetteRadius, vignetteRadius + max(vignetteSoftness, 0.001), radius);
        result *= clamp(1.0 - vignetteStrength * v, 0.0, 1.0);
    }

    FragColor = vec4(mix(result, fadeColor, fadeAlpha), 1.0);
}
