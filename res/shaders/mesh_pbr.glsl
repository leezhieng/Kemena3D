#version 330 core

const int MAX_BONES         = 128;
const int MAX_BONE_INFLUENCE = 4;

uniform mat4 modelMatrix;
uniform mat4 viewMatrix;
uniform mat4 projectionMatrix;
uniform mat4 normalMatrix;
uniform mat4 lightSpaceMatrix;
uniform mat4 finalBonesMatrices[MAX_BONES];

// Hardware instancing toggle. 0 = use the per-object modelMatrix uniform,
// 1 = use the per-instance matrix stream below.
uniform int  useInstancing;

layout(location = 0) in vec3  vertexPosition;
layout(location = 1) in vec3  vertexColor;
layout(location = 2) in vec2  vertexTexCoord;
layout(location = 3) in vec3  vertexNormal;
layout(location = 4) in vec3  vertexTangent;
layout(location = 5) in vec3  vertexBitangent;
layout(location = 6) in ivec4 boneIDs;
layout(location = 7) in vec4  weights;
// Second UV set (TEXCOORD_1) for baked lightmaps. Slots 8..11 are the
// per-instance model matrix and 12..15 are reserved for morph target streams;
// the main lit shaders do not consume morph streams, so 12 is used here.
layout(location = 12) in vec2 vertexLightmapUV;
// Per-instance model matrix. Location 8 (..11) — NOT 16: OpenGL only guarantees
// 16 attribute slots (0..15), so enabling location 16 fails on drivers that
// report exactly 16 and every instanced mesh collapses to the generic attribute
// default (i.e. disappears). The mesh shaders use 0..7, so 8..11 is free here.
layout(location = 8) in mat4 instanceModelMatrix;

out vec3 v_worldPos;
out vec3 v_color;
out vec2 v_texCoord;
out vec2 v_lightmapUV;
out vec4 v_lightSpacePos;
out vec3 v_T;
out vec3 v_B;
out vec3 v_N;

void main()
{
    vec4  totalPos       = vec4(0.0);
    vec3  totalNormal    = vec3(0.0);
    vec3  totalTangent   = vec3(0.0);
    vec3  totalBitangent = vec3(0.0);
    float totalWeight    = 0.0;

    for (int i = 0; i < MAX_BONE_INFLUENCE; i++)
    {
        int   boneID = boneIDs[i];
        float weight = weights[i];
        if (boneID < 0 || weight <= 0.0) continue;
        if (boneID >= MAX_BONES)
        {
            totalPos       = vec4(0.0);
            totalNormal    = vec3(0.0);
            totalTangent   = vec3(0.0);
            totalBitangent = vec3(0.0);
            break;
        }
        totalPos       += finalBonesMatrices[boneID] * vec4(vertexPosition, 1.0) * weight;
        mat3 nm         = transpose(inverse(mat3(finalBonesMatrices[boneID])));
        totalNormal    += nm * vertexNormal    * weight;
        totalTangent   += nm * vertexTangent   * weight;
        totalBitangent += nm * vertexBitangent * weight;
        totalWeight    += weight;
    }
    if (totalWeight == 0.0)
    {
        totalPos       = vec4(vertexPosition, 1.0);
        totalNormal    = vertexNormal;
        totalTangent   = vertexTangent;
        totalBitangent = vertexBitangent;
    }

    bool anim    = totalWeight > 0.0;
    vec3 useN    = anim ? totalNormal    : vertexNormal;
    vec3 useT    = anim ? totalTangent   : vertexTangent;
    vec3 useB    = anim ? totalBitangent : vertexBitangent;

    mat4 model    = (useInstancing != 0) ? instanceModelMatrix : modelMatrix;
    mat3 nm3      = (useInstancing != 0) ? transpose(inverse(mat3(model)))
                                         : mat3(normalMatrix);
    vec3 worldPos = vec3(model * totalPos);

    v_worldPos      = worldPos;
    v_color         = vertexColor;
    v_texCoord      = vertexTexCoord;
    v_lightmapUV    = vertexLightmapUV;
    v_lightSpacePos = lightSpaceMatrix * vec4(worldPos, 1.0);
    v_T             = nm3 * useT;
    v_B             = nm3 * useB;
    v_N             = nm3 * useN;
    gl_Position     = projectionMatrix * viewMatrix * vec4(worldPos, 1.0);
}

// --- FRAGMENT ---

#version 330 core

struct Material {
    vec2  tiling;
    vec3  ambient;
    vec3  diffuse;
    vec3  specular;
    float shininess;
    float metallic;
    float roughness;
    vec3  emissive;
    float emissivePower;
};

struct SunLight {
    float power;
    vec3  direction;
    vec3  diffuse;
};

struct PointLight {
    float power;
    vec3  position;
    float constant;
    float linear;
    float quadratic;
    vec3  diffuse;
};

struct SpotLight {
    float power;
    vec3  position;
    vec3  direction;
    float cutOff;
    float outerCutOff;
    float distance;
    float constant;
    float linear;
    float quadratic;
    vec3  diffuse;
};

// Material parameters exposed to the editor's material inspector.
// @var vec3      material.diffuse     Base Color
// @var vec3      material.ambient     Ambient
// @var vec3      material.emissive    Emissive Color
// @var float     material.emissivePower Emissive Power
// @var float     material.metallic    Metallic
// @var float     material.roughness   Roughness
// @var vec2      material.tiling      UV Tiling
// @var sampler2D albedoMap            Albedo
// @var sampler2D normalMap            Normal
// @var sampler2D metalRoughAOMap      Metal/Rough/AO
// @var sampler2D emissiveMap          Emissive
uniform Material  material;
uniform vec3      viewPos;

// Decal projection-depth fade (set per decal by the renderer; off by default).
// The generated decal geometry stores the fade factor in the vertex colour.
uniform bool      decalFadeEnabled;

uniform sampler2D albedoMap;
uniform sampler2D normalMap;
uniform sampler2D metalRoughAOMap;
uniform sampler2D emissiveMap;
uniform bool      has_albedoMap;
uniform bool      has_normalMap;
uniform bool      has_metalRoughAOMap;
uniform bool      has_emissiveMap;

// Baked lightmap binding (second UV channel or fallback primary UVs).
uniform bool        hasLightmap;
uniform sampler2D   lightmap;
uniform float       lightmapScale;
uniform vec2        lightmapUVScale;
uniform vec2        lightmapUVOffset;
uniform bool        lightmapUsePrimaryUV;

uniform vec3        sceneAmbient;
uniform samplerCube skyboxMap;
uniform bool        skyboxAmbientEnabled;
uniform float       skyboxAmbientStrength;

uniform int       sunLightNum;
uniform SunLight  sunLights[32];
uniform int       pointLightNum;
uniform PointLight pointLights[32];
uniform int       spotLightNum;
uniform SpotLight spotLights[32];

// Projected light textures ("cookies"/gobos). Each active cookie light gets a
// compact descriptor so adding the feature does not grow the big light arrays
// (the fragment stage is close to the OpenGL constant-register limit).
//   cookieLightInfo : x = type (0 sun, 1 point, 2 spot), y = light array index,
//                     z = mode (0 = luminance shadow mask, 1 = coloured light),
//                     w = UV scale multiplier
//   cookieLightRight/Up : xyz = projection axes, w = scroll velocity (UV/sec)
#define K_MAX_COOKIE_LIGHTS 3
uniform int       cookieLightCount;
uniform vec4      cookieLightInfo[K_MAX_COOKIE_LIGHTS];
uniform vec4      cookieLightPos[K_MAX_COOKIE_LIGHTS];
uniform vec4      cookieLightRight[K_MAX_COOKIE_LIGHTS];
uniform vec4      cookieLightUp[K_MAX_COOKIE_LIGHTS];
uniform float     cookieTime;
uniform sampler2D cookieMap0;
uniform sampler2D cookieMap1;
uniform sampler2D cookieMap2;

// Local drop shadows. One depth array: layer 0 = spot light, layers 1..6 =
// the cube faces of the point light (directions +X,-X,+Y,-Y,+Z,-Z).
uniform sampler2DArray localShadowMapArray;
uniform mat4  spotShadowMatrix;
uniform int   spotShadowLightIndex;
uniform int   pointShadowLightIndex;
uniform float pointShadowFar;
uniform float localShadowResolution;

uniform sampler2DArray shadowMapArray;
uniform mat4  lightSpaceMatrices[4];
// The fragment is its own compilation unit (the loader splits on the
// "// --- FRAGMENT ---" marker), so the view matrix must be declared here even
// though the vertex shader also declares it. It is needed to pick the cascade,
// because the splits are camera near/far-plane distances.
uniform mat4  viewMatrix;
uniform vec4  cascadeSplits;
uniform int   cascadeCount;
uniform float shadowResolution;
uniform bool  enableShadow;
uniform bool  receiveShadow;
uniform int   shadowDebug;
uniform float shadowBias;
uniform float shadowNormalBias;
uniform float shadowNormalOffset; // normal-offset distance in shadow-map texels
uniform float shadowSoftness;     // PCF tap spacing in texels (default 1.0)

// Dynamic-caster-only shadow map used by baked/lightmapped static receivers.
uniform sampler2DArray dynamicShadowMapArray;
uniform bool  dynamicShadowEnabled;
uniform float dynamicShadowResolution;

// Nearby light probes for non-lightmapped (dynamic) meshes.
#define K_MAX_LIGHT_PROBES 24
uniform int   lightProbeCount;
uniform float lightProbePosX[K_MAX_LIGHT_PROBES];
uniform float lightProbePosY[K_MAX_LIGHT_PROBES];
uniform float lightProbePosZ[K_MAX_LIGHT_PROBES];
uniform float lightProbeColorR[K_MAX_LIGHT_PROBES];
uniform float lightProbeColorG[K_MAX_LIGHT_PROBES];
uniform float lightProbeColorB[K_MAX_LIGHT_PROBES];
uniform float lightProbeRadius[K_MAX_LIGHT_PROBES];

// Nearest baked reflection probes. Their cubemaps are blended per fragment
// (distance-weighted) and sampled at a roughness-driven mip level so PBR
// materials interpolate a coherent environment reflection across probe volumes.
#define K_MAX_REFLECTION_PROBES 4
uniform int   reflectionProbeCount;
uniform float reflectionProbePosX[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbePosY[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbePosZ[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeRadius[K_MAX_REFLECTION_PROBES];
// Optional world-space AABB volume per probe used for box-projected parallax
// correction (the probe group's volume, or an influence-radius cube). A box
// keeps straight edges straight on flat surfaces instead of sphere warping.
uniform float reflectionProbeBoxMinX[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeBoxMinY[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeBoxMinZ[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeBoxMaxX[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeBoxMaxY[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeBoxMaxZ[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeBoxValid[K_MAX_REFLECTION_PROBES];
uniform samplerCube reflectionProbe0;
uniform samplerCube reflectionProbe1;
uniform samplerCube reflectionProbe2;
uniform samplerCube reflectionProbe3;

// Real-time planar reflection rendered by a hidden mirror camera. Sampled
// projectively on surfaces lying on the reflector plane.
uniform bool      planarReflectionEnabled;
uniform sampler2D planarReflectionMap;
uniform mat4      planarReflectionViewProjection;
uniform vec3      planarReflectionPlanePoint;
uniform vec3      planarReflectionPlaneNormal;
uniform float     planarReflectionClip;

in vec3 v_worldPos;
in vec3 v_color;
in vec2 v_texCoord;
in vec2 v_lightmapUV;
in vec4 v_lightSpacePos;
in vec3 v_T;
in vec3 v_B;
in vec3 v_N;

out vec4 fragColor;

// World-space size of one shadow-map texel in a cascade. Box-fitted cascades
// can have different X/Y scales; use the larger footprint for normal offset.
float csmTexelWorld(int cascade)
{
    float res = max(shadowResolution, 1.0);
    float mx = abs(lightSpaceMatrices[cascade][0][0]);
    float my = abs(lightSpaceMatrices[cascade][1][1]);
    float tx = (mx > 0.0) ? 2.0 / (mx * res) : 0.0;
    float ty = (my > 0.0) ? 2.0 / (my * res) : 0.0;
    return max(tx, ty);
}

// Constant + slope-scaled receiver bias. tan(acos(N·L)) grows without bound at
// grazing angles, so it is clamped (Microsoft, "Common Techniques to Improve
// Shadow Depth Maps").
float csmBias(vec3 norm, vec3 sunDir)
{
    float ndl   = max(dot(norm, normalize(-sunDir)), 0.0);
    float slope = tan(acos(max(ndl, 1e-3)));
    return shadowBias + shadowNormalBias * min(slope, 8.0);
}

// Project a world position into a cascade's [0,1] shadow-map space.
bool csmProject(int cascade, vec3 worldPos, out vec3 proj)
{
    vec4 lsp = lightSpaceMatrices[cascade] * vec4(worldPos, 1.0);
    proj     = lsp.xyz / lsp.w;
    proj     = proj * 0.5 + 0.5;
    return proj.z <= 1.0 && proj.x >= 0.0 && proj.x <= 1.0 &&
           proj.y >= 0.0 && proj.y <= 1.0;
}

// 5x5 PCF whose tap spacing is driven by shadowSoftness texels.
float csmPCF(int cascade, vec3 proj, float bias, vec2 texel)
{
    float shadow = 0.0;
    for (int x = -2; x <= 2; ++x)
    for (int y = -2; y <= 2; ++y)
    {
        float d = texture(shadowMapArray,
                          vec3(proj.xy + vec2(x, y) * texel, float(cascade))).r;
        shadow += (proj.z - bias > d) ? 1.0 : 0.0;
    }
    return shadow / 25.0;
}

float calcShadow(vec3 worldPos, vec3 norm, vec3 sunDir)
{
    // cascadeCount<=0 means the caller (e.g. kOffscreenRenderer) never set up
    // the shadow uniforms — bail rather than sample garbage and return 1.
    if (!enableShadow || !receiveShadow || cascadeCount <= 0) return 0.0;

    // Cascade by view-space depth: cascadeSplits are camera near/far-plane
    // distances, so euclidean distance from the eye would pick too coarse a
    // cascade (and waste shadow-map resolution).
    float viewDepth = abs((viewMatrix * vec4(worldPos, 1.0)).z);
    int cascade = cascadeCount - 1;
    for (int i = 0; i < cascadeCount; ++i)
    {
        if (viewDepth < cascadeSplits[i]) { cascade = i; break; }
    }

    // Normal-offset: push the receiver along its normal by a fraction of a
    // texel, so contact shadows need almost no depth bias and don't peter-pan.
    vec3 samplePos = worldPos + normalize(norm) * (csmTexelWorld(cascade) * shadowNormalOffset);
    float bias = csmBias(norm, sunDir);

    vec3 proj;
    if (!csmProject(cascade, samplePos, proj))
        return 0.0;

    vec2 texel = vec2(1.0 / max(shadowResolution, 1.0)) * max(shadowSoftness, 0.5);
    float shadow = csmPCF(cascade, proj, bias, texel);

    // Smoothly blend into the next cascade near the split to hide the seam
    // ("Cascaded Shadow Maps").
    float split = cascadeSplits[cascade];
    float band  = split * 0.1;
    if (cascade + 1 < cascadeCount && viewDepth > split - band)
    {
        vec3 proj2;
        if (csmProject(cascade + 1, samplePos, proj2))
        {
            float s2 = csmPCF(cascade + 1, proj2, bias, texel);
            float t  = clamp((viewDepth - (split - band)) / max(band, 1e-4), 0.0, 1.0);
            shadow   = mix(shadow, s2, t);
        }
    }
    return shadow;
}

float csmTexelWorldDynamic(int cascade)
{
    float res = max(dynamicShadowResolution, 1.0);
    float mx = abs(lightSpaceMatrices[cascade][0][0]);
    float my = abs(lightSpaceMatrices[cascade][1][1]);
    float tx = (mx > 0.0) ? 2.0 / (mx * res) : 0.0;
    float ty = (my > 0.0) ? 2.0 / (my * res) : 0.0;
    return max(tx, ty);
}

float csmPCFDynamic(int cascade, vec3 proj, float bias, vec2 texel)
{
    float shadow = 0.0;
    for (int x = -2; x <= 2; ++x)
    for (int y = -2; y <= 2; ++y)
    {
        float d = texture(dynamicShadowMapArray,
                          vec3(proj.xy + vec2(x, y) * texel, float(cascade))).r;
        shadow += (proj.z - bias > d) ? 1.0 : 0.0;
    }
    return shadow / 25.0;
}

// Shadow factor (0 = lit, 1 = shadowed) cast by non-static objects only.
float calcDynamicShadow(vec3 worldPos, vec3 norm, vec3 sunDir)
{
    if (!dynamicShadowEnabled || !enableShadow || !receiveShadow || cascadeCount <= 0)
        return 0.0;

    float viewDepth = abs((viewMatrix * vec4(worldPos, 1.0)).z);
    int cascade = cascadeCount - 1;
    for (int i = 0; i < cascadeCount; ++i)
    {
        if (viewDepth < cascadeSplits[i]) { cascade = i; break; }
    }

    vec3 samplePos = worldPos + normalize(norm) * (csmTexelWorldDynamic(cascade) * shadowNormalOffset);
    float bias = csmBias(norm, sunDir);

    vec3 proj;
    if (!csmProject(cascade, samplePos, proj))
        return 0.0;

    vec2 texel = vec2(1.0 / max(dynamicShadowResolution, 1.0)) * max(shadowSoftness, 0.5);
    float shadow = csmPCFDynamic(cascade, proj, bias, texel);

    float split = cascadeSplits[cascade];
    float band  = split * 0.1;
    if (cascade + 1 < cascadeCount && viewDepth > split - band)
    {
        vec3 proj2;
        if (csmProject(cascade + 1, samplePos, proj2))
        {
            float s2 = csmPCFDynamic(cascade + 1, proj2, bias, texel);
            float t  = clamp((viewDepth - (split - band)) / max(band, 1e-4), 0.0, 1.0);
            shadow   = mix(shadow, s2, t);
        }
    }
    return shadow;
}

// Sample one of the four reflection probe cubemaps (uniforms cannot be indexed
// dynamically, hence the if/else chain).
vec3 sampleProbeCube(int i, vec3 dir, float lod)
{
    if (i == 0)      return textureLod(reflectionProbe0, dir, lod).rgb;
    else if (i == 1) return textureLod(reflectionProbe1, dir, lod).rgb;
    else if (i == 2) return textureLod(reflectionProbe2, dir, lod).rgb;
    return textureLod(reflectionProbe3, dir, lod).rgb;
}

// Distance-based blend weight for a reflection probe.
float reflectionProbeWeight(vec3 worldPos, vec3 probePos, float radius)
{
    vec3  toProbe = probePos - worldPos;
    float distSq  = dot(toProbe, toProbe);
    float smoothing = (radius > 0.0) ? radius * 0.85 : 1.0;
    return 1.0 / (1.0 + distSq / max(smoothing * smoothing, 1e-4));
}

// Box-projected parallax direction. The reflected ray from the fragment is
// intersected with the probe's surrounding box and the cubemap is sampled from
// the probe centre towards that hit point. A box projection maps the captured
// environment onto flat walls and keeps straight edges straight; a sphere
// projection bends them, giving the "rounded corners" look on flat surfaces.
vec3 boxCorrectedDir(vec3 worldPos, vec3 probePos, vec3 bmin, vec3 bmax, vec3 dir)
{
    vec3 d = vec3(
        abs(dir.x) < 1e-6 ? (dir.x >= 0.0 ? 1e-6 : -1e-6) : dir.x,
        abs(dir.y) < 1e-6 ? (dir.y >= 0.0 ? 1e-6 : -1e-6) : dir.y,
        abs(dir.z) < 1e-6 ? (dir.z >= 0.0 ? 1e-6 : -1e-6) : dir.z);
    vec3 invD = 1.0 / d;
    vec3 t0 = (bmin - worldPos) * invD;
    vec3 t1 = (bmax - worldPos) * invD;
    vec3 tsm = min(t0, t1);
    vec3 tbg = max(t0, t1);
    float tEnter = max(max(tsm.x, tsm.y), tsm.z);
    float tExit  = min(min(tbg.x, tbg.y), tbg.z);

    bool inside = worldPos.x >= bmin.x && worldPos.x <= bmax.x &&
                  worldPos.y >= bmin.y && worldPos.y <= bmax.y &&
                  worldPos.z >= bmin.z && worldPos.z <= bmax.z;
    if (inside)
    {
        if (tExit <= 1e-5)
            return dir;
    }
    else if (tExit < max(tEnter, 0.0) || tExit <= 1e-5)
    {
        return dir; // Ray misses the box: keep the ray direction.
    }

    vec3 hit = worldPos + dir * tExit;
    vec3 outDir = hit - probePos;
    if (dot(outDir, outDir) <= 1e-8)
        return dir;
    return normalize(outDir);
}

// Parallax-corrected cubemap direction for one probe. Uses the box volume when
// available (correct on flat surfaces), otherwise falls back to a sphere.
vec3 parallaxCorrectedDir(vec3 worldPos, vec3 probePos, float radius,
                          vec3 bmin, vec3 bmax, float hasBox, vec3 dir)
{
    if (hasBox > 0.5)
        return boxCorrectedDir(worldPos, probePos, bmin, bmax, dir);

    vec3  oc = worldPos - probePos;
    float d  = length(oc);
    float rEff = (radius > 0.0) ? max(radius, d * 1.05) : d * 1.05;
    if (rEff <= 1e-4)
        return dir;
    float b    = dot(oc, dir);
    float c    = dot(oc, oc) - rEff * rEff;
    float disc = max(b * b - c, 0.0);
    float t    = max(-b + sqrt(disc), 0.0);
    vec3  hit  = oc + dir * t;
    if (dot(hit, hit) <= 1e-8)
        return dir;
    return normalize(hit);
}

// Distance-weighted blend of the nearest reflection probe cubemaps. Falls back
// to the scene skybox cubemap when no probe covers this mesh.
vec3 sampleReflectionProbes(vec3 worldPos, vec3 dir, float lod, bool parallax)
{
    if (reflectionProbeCount <= 0)
        return textureLod(skyboxMap, dir, lod).rgb;

    vec3 dirN = normalize(dir);

    // Pass 1: derive ONE coherent sample direction for all probe cubemaps.
    // Correcting each probe separately and then blending the colour samples
    // projects the environment onto several differently-sized spheres, which
    // shows a second (wrong-scale) reflection for every blended probe. Here
    // the per-probe corrected directions are blended with the same weights
    // used for the cubemaps, so the result is a single reflection that still
    // moves smoothly between probe volumes.
    vec3  dirAccum  = vec3(0.0);
    float weightSum = 0.0;
    for (int i = 0; i < K_MAX_REFLECTION_PROBES; ++i)
    {
        if (i >= reflectionProbeCount)
            break;
        vec3 probePos = vec3(reflectionProbePosX[i], reflectionProbePosY[i],
                             reflectionProbePosZ[i]);
        float radius = reflectionProbeRadius[i];
        vec3 bmin = vec3(reflectionProbeBoxMinX[i], reflectionProbeBoxMinY[i],
                         reflectionProbeBoxMinZ[i]);
        vec3 bmax = vec3(reflectionProbeBoxMaxX[i], reflectionProbeBoxMaxY[i],
                         reflectionProbeBoxMaxZ[i]);
        float hasBox = reflectionProbeBoxValid[i];
        float w = reflectionProbeWeight(worldPos, probePos, radius);
        vec3 probeDir = parallax
            ? parallaxCorrectedDir(worldPos, probePos, radius, bmin, bmax, hasBox, dirN)
            : dirN;
        dirAccum += probeDir * w;
        weightSum += w;
    }
    if (weightSum <= 0.0)
        return textureLod(skyboxMap, dir, lod).rgb;

    vec3 sampleDir = dirAccum / weightSum;
    if (dot(sampleDir, sampleDir) <= 1e-8)
        sampleDir = dirN;
    sampleDir = normalize(sampleDir);

    // Pass 2: blend the probe cubemaps along that single direction.
    vec3  accum = vec3(0.0);
    float wsum  = 0.0;
    for (int i = 0; i < K_MAX_REFLECTION_PROBES; ++i)
    {
        if (i >= reflectionProbeCount)
            break;
        vec3 probePos = vec3(reflectionProbePosX[i], reflectionProbePosY[i],
                             reflectionProbePosZ[i]);
        float radius = reflectionProbeRadius[i];
        float w = reflectionProbeWeight(worldPos, probePos, radius);
        accum += sampleProbeCube(i, sampleDir, lod) * w;
        wsum  += w;
    }
    if (wsum <= 0.0)
        return textureLod(skyboxMap, dir, lod).rgb;
    return accum / wsum;
}

// Per-fragment light-probe interpolation. Purely spatial, smooth rational
// inverse-distance kernel: every bound probe contributes and the normalized
// weighted sum is continuous across probe cells, with no normal-dependent
// bias or Voronoi creases.
vec3 evaluateLightProbes(vec3 worldPos, vec3 norm)
{
    if (lightProbeCount <= 0)
        return vec3(0.0);

    vec3 accum = vec3(0.0);
    float weightSum = 0.0;
    for (int i = 0; i < K_MAX_LIGHT_PROBES; ++i)
    {
        if (i >= lightProbeCount)
            break;
        vec3 probePos = vec3(lightProbePosX[i], lightProbePosY[i], lightProbePosZ[i]);
        float dist = length(probePos - worldPos);
        float radius = lightProbeRadius[i];
        float smoothing = (radius > 0.0) ? radius * 0.85 : 1.0;
        float s = dist / smoothing;
        float w = 1.0 / (1.0 + s * s);

        vec3 intensity = vec3(lightProbeColorR[i], lightProbeColorG[i],
                              lightProbeColorB[i]);
        accum += intensity * w;
        weightSum += w;
    }

    if (weightSum <= 0.0)
        return vec3(0.0);
    // Normalize by the weight sum so the interpolated field keeps the probe's
    // intensity across the whole mesh instead of dimming between probes.
    return accum / weightSum;
}

const float PI = 3.14159265359;

float distGGX(float NdotH, float roughness)
{
    float a  = roughness * roughness;
    float a2 = a * a;
    float d  = NdotH * NdotH * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d);
}

float geoSchlick(float ndotv, float roughness)
{
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return ndotv / (ndotv * (1.0 - k) + k);
}

float geoSmith(float NdotV, float NdotL, float roughness)
{
    return geoSchlick(NdotV, roughness) * geoSchlick(NdotL, roughness);
}

vec3 fresnelSchlick(float cosTheta, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Fresnel with a roughness-aware ceiling. Keeps rough dielectrics from getting
// a mirror-bright grazing response, matching the split-sum IBL model.
vec3 fresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness)
{
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) *
           pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Analytic split-sum specular BRDF approximation (Karis, "Real Shading in
// Unreal Engine 4"). Stands in for a precomputed BRDF LUT so the skybox can be
// integrated with the material's Fresnel response without an extra texture.
vec3 envBRDFApprox(vec3 specularColor, float roughness, float NoV)
{
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572,  0.022);
    const vec4 c1 = vec4( 1.0,  0.0425,  1.04,  -0.04);
    vec4  r    = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    vec2  AB   = vec2(-1.04, 1.04) * a004 + r.zw;
    return specularColor * AB.x + AB.y;
}

// Samples the camera's planar-reflection target (rendered by the hidden mirror
// camera). Returns the raw reflected scene colour + blend mask. The mask uses
// the same metallic/roughness reflectivity formula as the SSR material mask
// (4% dielectric -> 100% metallic, scaled by smoothness), so the planar
// reflection layers over any probe/skybox reflection and is clearly visible on
// smooth metallic surfaces.
vec4 samplePlanarReflection(vec3 worldPos, float metallic, float roughness)
{
    if (!planarReflectionEnabled)
        return vec4(0.0);

    float reflectivity = clamp(mix(0.04, 1.0, metallic) * (1.0 - roughness), 0.0, 1.0);
    if (reflectivity <= 0.0001)
        return vec4(0.0);

    vec4 clipPos = planarReflectionViewProjection * vec4(worldPos, 1.0);
    if (clipPos.w <= 0.0001)
        return vec4(0.0);
    // Clamp rather than reject so screen-edge / off-plane fragments still get a
    // stable sample instead of silently losing the planar reflection.
    vec2 uv = clamp(clipPos.xy / clipPos.w * 0.5 + 0.5,
                    vec2(0.001), vec2(0.999));

    // Cheap roughness-driven cross blur; the planar target has no mip chain.
    vec2 blur = vec2(0.006) * roughness;
    vec3 col = texture(planarReflectionMap, uv).rgb * 0.4;
    col += texture(planarReflectionMap, clamp(uv + vec2(blur.x, 0.0), vec2(0.0), vec2(1.0))).rgb * 0.15;
    col += texture(planarReflectionMap, clamp(uv - vec2(blur.x, 0.0), vec2(0.0), vec2(1.0))).rgb * 0.15;
    col += texture(planarReflectionMap, clamp(uv + vec2(0.0, blur.y), vec2(0.0), vec2(1.0))).rgb * 0.15;
    col += texture(planarReflectionMap, clamp(uv - vec2(0.0, blur.y), vec2(0.0), vec2(1.0))).rgb * 0.15;

    return vec4(col, reflectivity);
}

vec3 calcPBR(vec3 albedo, float metallic, float roughness, vec3 F0,
             vec3 n, vec3 v, vec3 l, vec3 radiance)
{
    vec3  h     = normalize(v + l);
    float NdotH = max(dot(n, h),   0.0);
    float NdotV = max(dot(n, v),   0.0);
    float NdotL = max(dot(n, l),   0.0);
    float NDF   = distGGX(NdotH, roughness);
    float G     = geoSmith(NdotV, NdotL, roughness);
    vec3  F     = fresnelSchlick(max(dot(h, v), 0.0), F0);
    vec3  kD    = (1.0 - F) * (1.0 - metallic);
    vec3  spec  = NDF * G * F / (4.0 * NdotV * NdotL + 0.0001);
    return (kD * albedo / PI + spec) * radiance * NdotL;
}

vec4 sampleLightCookie(int slot, vec2 uv)
{
    if (slot == 0) return texture(cookieMap0, uv);
    if (slot == 1) return texture(cookieMap1, uv);
    return texture(cookieMap2, uv);
}

// Multiplier contributed by a light's projected texture. Returns 1 when the
// light has no cookie, so the call is a no-op for ordinary lights.
vec3 lightCookieFactor(int type, int index, vec3 worldPos, vec3 lightDir, float outerCos)
{
    if (cookieLightCount <= 0)
        return vec3(1.0);
    for (int c = 0; c < K_MAX_COOKIE_LIGHTS; ++c)
    {
        if (c >= cookieLightCount)
            break;
        vec4 info = cookieLightInfo[c];
        if (int(info.x + 0.5) != type || int(info.y + 0.5) != index)
            continue;

        vec3 pos   = cookieLightPos[c].xyz;
        vec3 right = cookieLightRight[c].xyz;
        vec3 up    = cookieLightUp[c].xyz;
        float scale = max(info.w, 0.001);
        vec2 scroll = vec2(cookieLightRight[c].w, cookieLightUp[c].w) * cookieTime;
        vec2 uv;
        if (type == 0)
        {
            // Directional light: planar projection in the light's X/Z plane.
            vec3 rel = worldPos - pos;
            uv = vec2(dot(rel, right), dot(rel, up)) * (scale / 20.0);
        }
        else if (type == 1)
        {
            // Point light: equirectangular wrap around the light.
            vec3 d = normalize(worldPos - pos);
            uv = vec2(atan(d.z, d.x) / (2.0 * PI) + 0.5,
                      acos(clamp(d.y, -1.0, 1.0)) / PI) * scale;
        }
        else
        {
            // Spot light: projective mapping filling the outer cone at scale 1.
            vec3 rel = worldPos - pos;
            float depth = max(dot(rel, normalize(lightDir)), 1e-4);
            float tanHalf = sqrt(max(1.0 - outerCos * outerCos, 0.0)) / max(outerCos, 1e-4);
            uv = vec2(dot(rel, right), dot(rel, up)) /
                 (depth * 2.0 * tanHalf) * scale + 0.5;
        }
        uv += scroll;
        vec4 tex = sampleLightCookie(c, uv);
        if (info.z > 0.5)
            return tex.rgb * tex.a;
        float luma = dot(tex.rgb, vec3(0.2126, 0.7152, 0.0722));
        return vec3(luma * tex.a);
    }
    return vec3(1.0);
}

// 1 = fully lit, 0 = fully shadowed. Returns 1 when the light has no local map.
float localSpotShadow(int lightIndex, vec3 worldPos, vec3 norm)
{
    if (!enableShadow || !receiveShadow || spotShadowLightIndex != lightIndex)
        return 1.0;
    vec3 samplePos = worldPos + normalize(norm) * 0.015;
    vec4 lp = spotShadowMatrix * vec4(samplePos, 1.0);
    vec3 p = lp.xyz / lp.w;
    p = p * 0.5 + 0.5;
    if (p.z > 1.0 || p.z < 0.0 || p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0)
        return 1.0;
    float bias = shadowBias + 0.0008;
    vec2 texel = vec2(1.0 / max(localShadowResolution, 1.0));
    float lit = 0.0;
    for (int x = -1; x <= 1; ++x)
    for (int y = -1; y <= 1; ++y)
    {
        float depth = texture(localShadowMapArray,
                              vec3(p.xy + vec2(x, y) * texel, 0.0)).r;
        lit += (p.z - bias > depth) ? 0.0 : 1.0;
    }
    return lit / 9.0;
}

float localPointShadow(int lightIndex, vec3 lightPos, vec3 worldPos, vec3 norm)
{
    if (!enableShadow || !receiveShadow || pointShadowLightIndex != lightIndex)
        return 1.0;
    vec3 samplePos = worldPos + normalize(norm) * 0.015;
    vec3 toFrag = samplePos - lightPos;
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
    // Cube-map depth is stored along the face's forward axis (the dominant
    // component), not along the radial direction. Using length(toFrag) here
    // makes off-axis fragments look farther than they are and self-shadows
    // large areas of the scene.
    float axisDist = major * dist;
    if (axisDist <= 0.0001 || axisDist >= pointShadowFar)
        return 1.0;
    const float nearZ = 0.05;
    float z = (pointShadowFar + nearZ) / (pointShadowFar - nearZ)
            - (2.0 * pointShadowFar * nearZ) / ((pointShadowFar - nearZ) * axisDist);
    float current = z * 0.5 + 0.5;
    float bias = shadowBias + 0.001;
    vec2 texel = vec2(1.0 / max(localShadowResolution, 1.0));
    float lit = 0.0;
    for (int x = -1; x <= 1; ++x)
    for (int y = -1; y <= 1; ++y)
    {
        float depth = texture(localShadowMapArray,
                              vec3(uv + vec2(x, y) * texel, float(1 + face))).r;
        lit += (current - bias > depth) ? 0.0 : 1.0;
    }
    return lit / 9.0;
}

void main()
{
    vec2 uv = v_texCoord * material.tiling;
    vec2 lmUV = (lightmapUsePrimaryUV ? v_texCoord : v_lightmapUV) *
                lightmapUVScale + lightmapUVOffset;

    vec4  albedoSample = has_albedoMap ? texture(albedoMap, uv) : vec4(1.0);
    vec3  albedo       = material.diffuse * albedoSample.rgb;
    float metallic     = material.metallic;
    float roughness    = material.roughness;
    float ao           = 1.0;

    if (has_metalRoughAOMap)
    {
        // Packed metal/rough/AO map: R = AO, G = roughness, B = metallic.
        // The packed map is authoritative: it carries the per-pixel values, so
        // the scalar factors are not multiplied in (their defaults, e.g.
        // metallic = 0, would otherwise null out the map's metallic channel).
        vec3 mra = texture(metalRoughAOMap, uv).rgb;
        ao        = mra.r;
        roughness = mra.g;
        metallic  = mra.b;
    }
    // Without the packed map the scalar Metallic / Roughness factors are the
    // surface response. (The old Metallic/Roughness Color swatches are gone:
    // a material saved with their default white turned metallic into 1.0,
    // making every surface a sky-coloured mirror with no diffuse shading.)
    // Metallic and roughness are physical factors: clamp so authored values
    // like metallic=10 behave as fully metallic instead of producing invalid
    // (possibly negative) Fresnel F0 values.
    metallic  = clamp(metallic, 0.0, 1.0);
    roughness = clamp(roughness, 0.04, 1.0);

    vec3 Nn   = normalize(v_N);
    vec3 norm = Nn;
    // Screen-space derivative tangent frame — independent of the mesh's vertex
    // tangents (often missing/degenerate on imported sub-meshes); works on any
    // sub-mesh with UVs.
    if (has_normalMap)
    {
        vec3 mapN = texture(normalMap, uv).rgb;
        mapN.g = 1.0 - mapN.g;
        mapN   = mapN * 2.0 - 1.0;

        vec3 dp1  = dFdx(v_worldPos);
        vec3 dp2  = dFdy(v_worldPos);
        vec2 duv1 = dFdx(uv);
        vec2 duv2 = dFdy(uv);
        vec3 dp2perp = cross(dp2, Nn);
        vec3 dp1perp = cross(Nn, dp1);
        vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
        vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
        float invmax = inversesqrt(max(max(dot(T, T), dot(B, B)), 1e-8));
        norm = normalize(mat3(T * invmax, B * invmax, Nn) * mapN);
    }

    vec3 F0 = mix(vec3(0.04), albedo, metallic);
    vec3 v  = normalize(viewPos - v_worldPos);
    vec3 result = vec3(0.0);

    if (!hasLightmap)
    {
    for (int i = 0; i < sunLightNum; i++)
    {
        vec3 l        = normalize(-sunLights[i].direction);
        vec3 radiance = sunLights[i].diffuse * sunLights[i].power;
        vec3 contrib  = calcPBR(albedo, metallic, roughness, F0, norm, v, l, radiance);
        contrib *= lightCookieFactor(0, i, v_worldPos, sunLights[i].direction, 0.0);
        if (i == 0) // Renderer only casts shadow from the first active sun light.
            contrib *= 1.0 - calcShadow(v_worldPos, norm, sunLights[i].direction);
        result += contrib;
    }
    for (int i = 0; i < pointLightNum; i++)
    {
        vec3  l    = normalize(pointLights[i].position - v_worldPos);
        float dist = length(pointLights[i].position - v_worldPos);
        float att  = pointLights[i].power /
                     (pointLights[i].constant + pointLights[i].linear * dist
                      + pointLights[i].quadratic * dist * dist);
        vec3 contrib = calcPBR(albedo, metallic, roughness, F0, norm, v, l,
                               pointLights[i].diffuse * att);
        contrib *= lightCookieFactor(1, i, v_worldPos, vec3(0.0), 0.0);
        contrib *= localPointShadow(i, pointLights[i].position, v_worldPos, norm);
        result += contrib;
    }
    for (int i = 0; i < spotLightNum; i++)
    {
        vec3  l      = normalize(spotLights[i].position - v_worldPos);
        float theta  = dot(l, normalize(-spotLights[i].direction));
        float eps    = spotLights[i].cutOff - spotLights[i].outerCutOff;
        float intens = clamp((theta - spotLights[i].outerCutOff) / eps, 0.0, 1.0);
        float dist   = length(spotLights[i].position - v_worldPos);
        float rangeAtt = 1.0;
        if (spotLights[i].distance > 0.0)
        {
            float x = clamp(1.0 - dist / spotLights[i].distance, 0.0, 1.0);
            rangeAtt = x * x;
        }
        float att    = spotLights[i].power * intens * rangeAtt /
                       (spotLights[i].constant + spotLights[i].linear * dist
                        + spotLights[i].quadratic * dist * dist);
        vec3 contrib = calcPBR(albedo, metallic, roughness, F0, norm, v, l,
                               spotLights[i].diffuse * att);
        contrib *= lightCookieFactor(2, i, v_worldPos, spotLights[i].direction,
                                     spotLights[i].outerCutOff);
        contrib *= localSpotShadow(i, v_worldPos, norm);
        result += contrib;
    }
    }

    vec4  emissive = has_emissiveMap ? texture(emissiveMap, uv) : vec4(0.0);
    vec3  totalEmissive = (emissive.rgb + material.emissive) * max(material.emissivePower, 0.0);

    bool useLightProbes = !hasLightmap && lightProbeCount > 0;
    vec3 ambient = useLightProbes
        ? evaluateLightProbes(v_worldPos, norm) * material.ambient * albedo
        : sceneAmbient * material.ambient * albedo;
    vec3 envSpec = vec3(0.0);
    if (skyboxAmbientEnabled)
    {
        // Physically-based skybox ambient (split-sum IBL approximation).
        //   Diffuse  — irradiance from a heavily blurred sample along N,
        //              energy-weighted by kD so it scales with (1 - metallic)
        //              and the albedo, exactly like direct lighting.
        //   Specular — sampled along the reflection vector at a mip level
        //              driven by roughness; the cubemap's mip chain acts as a
        //              cheap pre-filtered environment map.
        // The material's metallic/roughness/normal-mapped normal therefore
        // shape the result instead of the sky simply being overlaid.
        float NdotV      = max(dot(norm, v), 0.0);
        vec3  R          = reflect(-v, norm);
        // Diffuse irradiance blends over the hemisphere (no parallax); the
        // specular reflection is parallax-corrected towards the probe volume.
        vec3  irradiance = sampleReflectionProbes(v_worldPos, norm, 8.0, false);
        vec3  prefiltered = sampleReflectionProbes(v_worldPos, R, roughness * 6.0, true);

        vec3  F_amb = fresnelSchlickRoughness(NdotV, F0, roughness);
        vec3  kD    = (1.0 - F_amb) * (1.0 - metallic);

        // When light probes cover this mesh they already carry the diffuse
        // sky/ambient field, so only keep the live specular IBL term.
        if (!useLightProbes)
            ambient += kD * albedo * irradiance * skyboxAmbientStrength * material.ambient;
        vec3 envStrength = skyboxAmbientStrength * material.ambient;
        envSpec = prefiltered * envBRDFApprox(F0, roughness, NdotV) * envStrength;
    }

    // Planar reflection (camera mirror pass) layered on top of any probe /
    // skybox reflection. Computed even when skybox ambient is disabled so the
    // planar target still contributes on the reflector surface.
    {
        vec3 planarStrength = skyboxAmbientStrength * material.ambient;
        if (skyboxAmbientStrength <= 0.001)
            planarStrength = material.ambient;
        if (max(planarStrength.x, max(planarStrength.y, planarStrength.z)) <= 0.001)
            planarStrength = vec3(1.0);
        vec4 planar = samplePlanarReflection(v_worldPos, metallic, roughness);
        if (planar.a > 0.0)
            // Add on top of the existing probe/skybox reflection so the planar
            // target never darkens the material.
            envSpec += planar.rgb * planarStrength * planar.a;
    }

    vec3 bakedLight = vec3(0.0);
    if (hasLightmap)
    {
        // Baked lightmaps carry the full diffuse irradiance: direct lights,
        // sky/environment with visibility (baked ambient occlusion) and
        // multi-bounce global illumination. Replace the flat diffuse ambient
        // with the baked result so it is not double counted, but keep the
        // live specular environment reflection from the skybox.
        bakedLight = texture(lightmap, lmUV).rgb * lightmapScale;
        // Non-static objects still cast drop shadows onto lightmapped static
        // surfaces. Subtract the live direct sun irradiance where the
        // dynamic-only shadow map is occluded, leaving the baked GI intact.
        if (sunLightNum > 0)
        {
            vec3 sunDir = normalize(sunLights[0].direction);
            float ndl = max(dot(norm, -sunDir), 0.0);
            float dynShadow = calcDynamicShadow(v_worldPos, norm, sunDir);
            vec3 directIrr = sunLights[0].diffuse * sunLights[0].power * ndl / PI;
            bakedLight = max(bakedLight - directIrr * dynShadow, vec3(0.0));
        }
        result = envSpec * ao + bakedLight * albedo + totalEmissive;
    }
    else
    {
        // Include the specular environment reflection for non-lightmapped
        // meshes too (previously envSpec was only applied on the lightmap
        // branch, so live PBR materials showed no reflection at all).
        result = (ambient + envSpec) * ao + result + totalEmissive;
    }
    float fade = decalFadeEnabled ? clamp(v_color.r, 0.0, 1.0) : 1.0;
    fragColor = vec4(result, albedoSample.a * fade);
}
