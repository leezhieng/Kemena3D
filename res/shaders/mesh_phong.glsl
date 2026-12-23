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
// Second UV set (TEXCOORD_1) for baked lightmaps. Location 12 is free in the
// main lit shaders (8..11 are used by hardware instancing).
layout(location = 12) in vec2 vertexLightmapUV;
// Per-instance model matrix at location 8 (..11). GL only guarantees 16 attribute
// slots (0..15), so location 16 was invalid on some drivers and hid every
// instanced mesh. See mesh_pbr.glsl.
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

    bool  anim      = totalWeight > 0.0;
    vec3  useNormal = anim ? totalNormal    : vertexNormal;
    vec3  useTan    = anim ? totalTangent   : vertexTangent;
    vec3  useBitan  = anim ? totalBitangent : vertexBitangent;

    mat4  model     = (useInstancing != 0) ? instanceModelMatrix : modelMatrix;
    mat3  nm3       = (useInstancing != 0) ? transpose(inverse(mat3(model)))
                                           : mat3(normalMatrix);
    vec3  worldPos  = vec3(model * totalPos);

    v_worldPos      = worldPos;
    v_color         = vertexColor;
    v_texCoord      = vertexTexCoord;
    v_lightmapUV    = vertexLightmapUV;
    v_lightSpacePos = lightSpaceMatrix * vec4(worldPos, 1.0);
    v_T             = nm3 * useTan;
    v_B             = nm3 * useBitan;
    v_N             = nm3 * useNormal;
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
    float glossiness;
    vec3  emissive;
    float emissivePower;
};

struct SunLight {
    float power;
    vec3  direction;
    vec3  diffuse;
    vec3  specular;
};

struct PointLight {
    float power;
    vec3  position;
    float constant;
    float linear;
    float quadratic;
    vec3  diffuse;
    vec3  specular;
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
    vec3  specular;
};

// Material parameters exposed to the editor's material inspector.
// @var vec3      material.diffuse    Diffuse
// @var vec3      material.ambient    Ambient
// @var vec3      material.specular   Specular
// @var vec3      material.emissive   Emissive Color
// @var float     material.emissivePower Emissive Power
// @var float     material.shininess  Shininess
// @var float     material.metallic   Metallic
// @var float     material.glossiness Glossiness
// @var vec2      material.tiling     UV Tiling
// @var sampler2D albedoMap           Albedo
// @var sampler2D normalMap           Normal
// @var sampler2D specularMap         Specular Map
// @var sampler2D glossinessMap       Glossiness Map
// @var sampler2D emissiveMap         Emissive
uniform Material  material;
uniform vec3      viewPos;

// Decal projection-depth fade (set per decal by the renderer; off by default).
// The generated decal geometry stores the fade factor in the vertex colour.
uniform bool      decalFadeEnabled;

uniform sampler2D albedoMap;
uniform sampler2D normalMap;
uniform sampler2D specularMap;
uniform sampler2D glossinessMap;
uniform sampler2D emissiveMap;
uniform bool      has_albedoMap;
uniform bool      has_normalMap;
uniform bool      has_specularMap;
uniform bool      has_glossinessMap;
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

// Projected light textures (cookies/gobos); see mesh_pbr.glsl for the layout.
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

// Local drop shadows (see mesh_pbr.glsl): layer 0 = spot, 1..6 = point cube.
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

// Nearest baked reflection probes (distance-weighted blend, roughness mip).
#define K_MAX_REFLECTION_PROBES 4
uniform int   reflectionProbeCount;
uniform float reflectionProbePosX[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbePosY[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbePosZ[K_MAX_REFLECTION_PROBES];
uniform float reflectionProbeRadius[K_MAX_REFLECTION_PROBES];
// Optional world-space AABB volume per probe for box-projected parallax
// correction (group volume, or influence-radius cube).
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

// Real-time planar reflection rendered by a hidden mirror camera.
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

// Box-projected parallax direction (see mesh_pbr.glsl): intersects the
// reflected ray with the probe's surrounding box so flat surfaces and straight
// edges stay straight.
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
        return dir;
    }

    vec3 hit = worldPos + dir * tExit;
    vec3 outDir = hit - probePos;
    if (dot(outDir, outDir) <= 1e-8)
        return dir;
    return normalize(outDir);
}

// Parallax-corrected cubemap direction for one probe (see mesh_pbr.glsl).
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

    // Single coherent sample direction for all probes (see mesh_pbr.glsl):
    // per-probe parallax correction + per-probe colour sampling would project
    // the environment onto several differently-sized spheres and show a second
    // wrong-scale reflection for every blended probe.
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
// weighted sum is continuous across probe cells.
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

vec3 calcSunLight(SunLight light, vec3 norm, vec3 vdir, vec3 specTex, float shininess)
{
    vec3  ldir  = normalize(-light.direction);
    float diff  = max(dot(norm, ldir), 0.0);
    float shine = max(shininess, 1.0);
    float spec  = pow(max(dot(vdir, reflect(-ldir, norm)), 0.001), shine);
    return (light.diffuse * material.diffuse * diff +
            light.specular * material.specular * spec * specTex) * light.power;
}

vec3 calcPointLight(PointLight light, vec3 norm, vec3 fragPos, vec3 vdir, vec3 specTex, float shininess)
{
    vec3  ldir  = normalize(light.position - fragPos);
    float diff  = max(dot(norm, ldir), 0.0);
    float shine = max(shininess, 1.0);
    float spec  = pow(max(dot(vdir, reflect(-ldir, norm)), 0.001), shine);
    float dist  = length(light.position - fragPos);
    float att   = light.power / (light.constant + light.linear * dist + light.quadratic * dist * dist);
    return (light.diffuse * material.diffuse * diff +
            light.specular * material.specular * spec * specTex) * att;
}

vec3 calcSpotLight(SpotLight light, vec3 norm, vec3 fragPos, vec3 vdir, vec3 specTex, float shininess)
{
    vec3  ldir    = normalize(light.position - fragPos);
    float diff    = max(dot(norm, ldir), 0.0);
    float shine   = max(shininess, 1.0);
    float spec    = pow(max(dot(vdir, reflect(-ldir, norm)), 0.001), shine);
    float theta   = dot(ldir, normalize(-light.direction));
    float eps     = light.cutOff - light.outerCutOff;
    float intens  = clamp((theta - light.outerCutOff) / eps, 0.0, 1.0);
    float dist    = length(light.position - fragPos);
    float rangeAtt = 1.0;
    if (light.distance > 0.0)
    {
        float x = clamp(1.0 - dist / light.distance, 0.0, 1.0);
        rangeAtt = x * x;
    }
    float att     = rangeAtt / (light.constant + light.linear * dist + light.quadratic * dist * dist);
    return (light.diffuse * material.diffuse * diff +
            light.specular * material.specular * spec * specTex) * light.power * intens * att;
}

// Fresnel with a roughness-aware ceiling (see mesh_pbr.glsl).
vec3 fresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness)
{
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) *
           pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Analytic split-sum specular BRDF approximation (Karis, UE4).
vec3 envBRDFApprox(vec3 specularColor, float roughness, float NoV)
{
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572,  0.022);
    const vec4 c1 = vec4( 1.0,  0.0425,  1.04,  -0.04);
    vec4  r    = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    vec2  AB   = vec2(-1.04, 1.04) * a004 + r.zw;
    return specularColor * AB.x + AB.y;
}

// Planar reflection sampling (see mesh_pbr.glsl): raw reflected scene colour
// + metallic/roughness reflectivity mask shared with the SSR material mask.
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
    vec2 uv = clamp(clipPos.xy / clipPos.w * 0.5 + 0.5,
                    vec2(0.001), vec2(0.999));

    vec2 blur = vec2(0.006) * roughness;
    vec3 col = texture(planarReflectionMap, uv).rgb * 0.4;
    col += texture(planarReflectionMap, clamp(uv + vec2(blur.x, 0.0), vec2(0.0), vec2(1.0))).rgb * 0.15;
    col += texture(planarReflectionMap, clamp(uv - vec2(blur.x, 0.0), vec2(0.0), vec2(1.0))).rgb * 0.15;
    col += texture(planarReflectionMap, clamp(uv + vec2(0.0, blur.y), vec2(0.0), vec2(1.0))).rgb * 0.15;
    col += texture(planarReflectionMap, clamp(uv - vec2(0.0, blur.y), vec2(0.0), vec2(1.0))).rgb * 0.15;

    return vec4(col, reflectivity);
}

vec4 sampleLightCookie(int slot, vec2 uv)
{
    if (slot == 0) return texture(cookieMap0, uv);
    if (slot == 1) return texture(cookieMap1, uv);
    return texture(cookieMap2, uv);
}

// Returns the multiplier contributed by a light's projected texture (1 when
// the light has no cookie).
vec3 lightCookieFactor(int type, int index, vec3 worldPos, vec3 lightDir, float outerCos)
{
    const float COOKIE_PI = 3.14159265359;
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
            vec3 rel = worldPos - pos;
            uv = vec2(dot(rel, right), dot(rel, up)) * (scale / 20.0);
        }
        else if (type == 1)
        {
            vec3 d = normalize(worldPos - pos);
            uv = vec2(atan(d.z, d.x) / (2.0 * COOKIE_PI) + 0.5,
                      acos(clamp(d.y, -1.0, 1.0)) / COOKIE_PI) * scale;
        }
        else
        {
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

    vec4 diffuseTex  = has_albedoMap   ? texture(albedoMap,   uv) : vec4(1.0);
    vec4 normalTex   = has_normalMap   ? texture(normalMap,   uv) : vec4(0.5, 0.5, 1.0, 1.0);
    vec4 specularTex = has_specularMap ? texture(specularMap, uv) : vec4(1.0);
    vec4 emissiveTex = has_emissiveMap ? texture(emissiveMap, uv) : vec4(0.0);

    // Glossiness scales the specular power (highlight sharpness). The optional
    // map modulates it per-pixel via its red channel.
    float gloss     = material.glossiness * (has_glossinessMap ? texture(glossinessMap, uv).r : 1.0);
    float shininess = material.shininess * gloss;

    vec3 Nn   = normalize(v_N);
    vec3 norm = Nn;
    // Tangent-space normal mapping using a screen-space derivative frame. This
    // does NOT use the mesh's vertex tangents (which are frequently missing or
    // degenerate on imported sub-meshes) — it derives T/B from the world-position
    // and UV gradients, so it works on any sub-mesh that has UVs.
    if (has_normalMap)
    {
        vec3 mapN = normalTex.rgb;
        mapN.g = 1.0 - mapN.g;            // DirectX -> OpenGL green convention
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

    bool useLightProbes = !hasLightmap && lightProbeCount > 0;
    vec3 vdir    = normalize(viewPos - v_worldPos);
    vec3 result  = hasLightmap ? vec3(0.0)
                  : (useLightProbes ? evaluateLightProbes(v_worldPos, norm) * material.ambient
                                    : sceneAmbient * material.ambient);
    vec3 iblSpec = vec3(0.0);

    if (skyboxAmbientEnabled)
    {
        // Material-aware skybox ambient (split-sum IBL). Roughness is derived
        // from the Phong shininess (glossiness-modulated) so matte surfaces get
        // a blurred ambient and glossy surfaces a sharper reflection; the
        // reflection follows the normal-mapped normal. The specular colour sets
        // the dielectric reflectivity, while the metallic factor tints the
        // reflection toward the base colour and suppresses the diffuse term.
        // The specular term is added after the albedo multiply below so it is
        // not tinted by the diffuse map.
        float roughness = clamp(1.0 - shininess / (shininess + 1.0), 0.04, 1.0);
        float NdotV     = max(dot(norm, vdir), 0.0);
        vec3  R         = reflect(-vdir, norm);
        vec3  irradiance  = sampleReflectionProbes(v_worldPos, norm, 8.0, false);
        vec3  prefiltered = sampleReflectionProbes(v_worldPos, R, roughness * 6.0, true);

        // Fresnel F0: 4% dielectric, blended toward the base colour for metals.
        vec3 F0    = mix(vec3(0.04), material.diffuse, material.metallic);
        vec3 F_amb = fresnelSchlickRoughness(NdotV, F0, roughness);
        vec3 kD    = (vec3(1.0) - F_amb) * (1.0 - material.metallic);
        // Reflected tint: the specular colour for dielectrics, the base colour
        // for metals (metals have no diffuse response).
        vec3 specTint = mix(material.specular, material.diffuse, material.metallic);

        // Diffuse sky ambient is part of the baked lightmap/light probes;
        // only the specular reflection stays live.
        if (!hasLightmap && !useLightProbes)
            result += kD * material.diffuse * irradiance * skyboxAmbientStrength * material.ambient;
        iblSpec = prefiltered * specTint * envBRDFApprox(vec3(1.0), roughness, NdotV)
                  * skyboxAmbientStrength;
    }

    // Planar reflection (mirror-camera target) layered over the probe/skybox
    // reflection; independent of the skybox ambient toggle.
    {
        float planarRoughness = clamp(1.0 - shininess / (shininess + 1.0), 0.04, 1.0);
        float planarStrength = skyboxAmbientStrength;
        if (planarStrength <= 0.001)
            planarStrength = 1.0;
        vec4 planar = samplePlanarReflection(v_worldPos, material.metallic, planarRoughness);
        if (planar.a > 0.0)
            // Add on top of the existing probe/skybox reflection so the planar
            // target never darkens the material.
            iblSpec += planar.rgb * planarStrength * planar.a;
    }

    if (!hasLightmap)
    {
    for (int i = 0; i < sunLightNum; i++)
    {
        vec3 contrib = calcSunLight(sunLights[i], norm, vdir, specularTex.xyz, shininess);
        contrib *= lightCookieFactor(0, i, v_worldPos, sunLights[i].direction, 0.0);
        if (i == 0) // Renderer only casts shadow from the first active sun light.
            contrib *= 1.0 - calcShadow(v_worldPos, norm, sunLights[i].direction);
        result += contrib;
    }
    for (int i = 0; i < pointLightNum; i++)
    {
        vec3 contrib = calcPointLight(pointLights[i], norm, v_worldPos, vdir,
                                      specularTex.xyz, shininess);
        contrib *= lightCookieFactor(1, i, v_worldPos, vec3(0.0), 0.0);
        contrib *= localPointShadow(i, pointLights[i].position, v_worldPos, norm);
        result += contrib;
    }
    for (int i = 0; i < spotLightNum; i++)
    {
        vec3 contrib = calcSpotLight(spotLights[i], norm, v_worldPos, vdir,
                                     specularTex.xyz, shininess);
        contrib *= lightCookieFactor(2, i, v_worldPos, spotLights[i].direction,
                                     spotLights[i].outerCutOff);
        contrib *= localSpotShadow(i, v_worldPos, norm);
        result += contrib;
    }
    }

    // Lightmaps carry the full diffuse irradiance (direct lights, sky with
    // visibility and multi-bounce GI). The Phong shading model below is not
    // PI-normalised, so scale up and tint with material.diffuse; the final
    // multiply by diffuseTex happens on the last line.
    if (hasLightmap)
    {
        vec3 bakedLight = texture(lightmap, lmUV).rgb * lightmapScale;
        // Non-static objects still cast drop shadows onto lightmapped static
        // surfaces. Subtract the live direct sun irradiance where the
        // dynamic-only shadow map is occluded, leaving the baked GI intact.
        if (sunLightNum > 0)
        {
            vec3 sunDir = normalize(sunLights[0].direction);
            float ndl = max(dot(norm, -sunDir), 0.0);
            float dynShadow = calcDynamicShadow(v_worldPos, norm, sunDir);
            vec3 directIrr = sunLights[0].diffuse * sunLights[0].power * ndl / 3.14159265;
            bakedLight = max(bakedLight - directIrr * dynShadow, vec3(0.0));
        }
        result = bakedLight * material.diffuse * 3.14159265;
    }

    fragColor = vec4(clamp(result, 0.0, 1.0), 1.0) * diffuseTex +
                (emissiveTex + vec4(material.emissive, 0.0)) * max(material.emissivePower, 0.0) +
                vec4(iblSpec, 0.0);
    if (decalFadeEnabled)
        fragColor.a *= clamp(v_color.r, 0.0, 1.0);
}
