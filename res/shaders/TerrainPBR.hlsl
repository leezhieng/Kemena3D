// =============================================================================
// TerrainPBR.hlsl — DirectX 11 counterpart of TerrainPBR.glsl
// =============================================================================
//
// PBR terrain shader with 4-channel texture splatting (GGX + Smith + Schlick
// Fresnel, CSM shadows, optional skybox ambient).  Compiled as HLSL vs_5_0 /
// ps_5_0 with the entry points VSMain / PSMain.
//
// The engine does not translate shader source: this is the D3D11 variant of
// TerrainPBR.glsl, selected at load time when the active renderer is
// RENDERER_D3D11 (see kAssetManager::loadGlslFromResource()).
//
// -----------------------------------------------------------------------------
// Material parameters (identical to the GLSL @var block — the studio's material
// inspector parses these comments, so keep them in sync with TerrainPBR.glsl)
// -----------------------------------------------------------------------------
// @var sampler2D u_SplatMap       Splat Map
// @var sampler2D u_AlbedoMap[0]   Albedo Layer 0
// @var sampler2D u_AlbedoMap[1]   Albedo Layer 1
// @var sampler2D u_AlbedoMap[2]   Albedo Layer 2
// @var sampler2D u_AlbedoMap[3]   Albedo Layer 3
// @var float     u_BlendSharpness Blend Sharpness
// @var float     u_Tiling[0]      Tiling Layer 0
// @var float     u_Tiling[1]      Tiling Layer 1
// @var float     u_Tiling[2]      Tiling Layer 2
// @var float     u_Tiling[3]      Tiling Layer 3
// @var float     u_TileWorldSize  Tile World Size
// @var float     u_Triplanar        Triplanar (enable)
// @var float     u_TriplanarStrength Triplanar Cliffs
// @var float     u_TriplanarSharpness Triplanar Sharpness
// @var float     u_NoiseVariegation Noise Variegation
// @var float     u_NoiseScale      Noise Scale
// @var float     u_MaskedBlend     Masked Weight Blending
// @var float     u_ShaderType      Terrain Shader Type (0 Flat, 1 Phong, 2 PBR)
//
// -----------------------------------------------------------------------------
// Original GLSL inputs, kept as a reference for the editor / authoring tools
// -----------------------------------------------------------------------------
// --- Vertex ---
//   layout(location = 0) in vec3 vertexPosition;
//   layout(location = 1) in vec3 vertexColor;
//   layout(location = 2) in vec2 texCoord;
//   layout(location = 3) in vec3 vertexNormal;
//   uniform mat4 modelMatrix;
//   uniform mat4 viewMatrix;
//   uniform mat4 projectionMatrix;
//   uniform mat4 normalMatrix;
//   out vec3 v_worldPos; out vec3 v_color; out vec2 v_texCoord;
// --- Fragment ---
//   uniform Material material;                 (see struct Material below)
//   uniform samplerCube skyboxMap;
//   uniform bool  skyboxAmbientEnabled;  uniform float skyboxAmbientStrength;
//   uniform vec3  sceneAmbient;
//   uniform int   sunLightNum;    uniform SunLight   sunLights[32];
//   uniform int   pointLightNum;  uniform PointLight pointLights[32];
//   uniform int   spotLightNum;   uniform SpotLight  spotLights[32];
//   uniform mat4  viewMatrix;
//   uniform sampler2DArray shadowMapArray;
//   uniform mat4  lightSpaceMatrices[4]; uniform vec4 cascadeSplits;
//   uniform int   cascadeCount; uniform bool enableShadow; uniform bool receiveShadow;
//   uniform sampler2D u_SplatMap, u_NormalMap[4], u_RoughnessMap[4], u_MetalnessMap[4], u_AOMap[4];
//   uniform float u_Tiling[4], u_BlendSharpness;
//
// Attribute semantics follow kDX11Driver::attribSemantic():
//   location 0 = POSITION, 1 = COLOR, 2 = TEXCOORD, 3 = NORMAL
//
// Texture registers: the D3D11 backend binds material textures to the units the
// renderer assigns, and the shadow array / skybox cube to the engine's fixed
// units 8 / 9 (see kRenderer).  Only the maps the inspector exposes through
// @var are bound there, so:
//   t0      = u_SplatMap        (unit 0)
//   t1..t4  = u_AlbedoMap[0..3] (units 1..4)
//   t8      = shadowMapArray    (unit 8, comparison sampler)
//   t9      = skyboxMap         (unit 9)
// The remaining layer maps (u_NormalMap / u_RoughnessMap / u_MetalnessMap /
// u_AOMap) have no @var entries and therefore no bound unit on either backend.
// The GLSL version samples them from whatever unit a sampler defaults to (unit
// 0 = the splat map); to keep the D3D11 output identical those lookups read the
// splat map as well, and the comment on each use marks it as such.  Add @var
// entries plus free registers to give those layers real textures.
// =============================================================================

// =============================================================================
// VERTEX SHADER
// =============================================================================

#define MAX_CASCADES 4
#define MAX_LIGHTS   32

cbuffer PerObject : register(b0)
{
    float4x4 modelMatrix;
    float4x4 viewMatrix;
    float4x4 projectionMatrix;
    float4x4 normalMatrix;
    float4x4 lightSpaceMatrices[MAX_CASCADES];
    float4   cascadeSplits;
    int      cascadeCount;
    int      enableShadow;
    int      receiveShadow;
    float    shadowResolution;
    float    shadowBias;
    float    shadowNormalBias;
    float    shadowNormalOffset;
    float    shadowSoftness;
    float3   _objPad0;
};

struct VSInput
{
    float3 position : POSITION;
    float3 color    : COLOR;
    float2 texCoord : TEXCOORD0;
    float3 normal   : NORMAL;
};

struct VSOutput
{
    float4 position  : SV_Position;
    float3 v_worldPos: TEXCOORD0;
    float3 v_color   : TEXCOORD1;
    float2 v_texCoord: TEXCOORD2;
    float3 v_normal  : TEXCOORD3;
};

VSOutput VSMain(VSInput input)
{
    float4 worldPos = mul(modelMatrix, float4(input.position, 1.0));

    VSOutput o;
    o.v_worldPos = worldPos.xyz;
    o.v_color    = input.color;
    o.v_texCoord = input.texCoord;
    // Smooth per-vertex normal for lighting (derivative normals are faceted).
    o.v_normal   = normalize(mul((float3x3)normalMatrix, input.normal));
    o.position   = mul(projectionMatrix, mul(viewMatrix, worldPos));
    return o;
}

// =============================================================================
// PIXEL SHADER
// =============================================================================

struct Material
{
    float3 diffuse;
    float3 ambient;
    float3 specular;
    float  shininess;
    float  metallic;
    float  roughness;
    float  _pad0;
    float  _pad1;
};

struct SunLight
{
    float  power;
    float3 direction;
    float3 diffuse;
    float  _pad0;
    float3 specular;
    float  _pad1;
};

struct PointLight
{
    float  power;
    float3 position;
    float  constant;
    float  linear;
    float  quadratic;
    float  _pad0;
    float3 diffuse;
    float  _pad1;
    float3 specular;
    float  _pad2;
};

struct SpotLight
{
    float  power;
    float3 position;
    float3 direction;
    float  cutOff;
    float  outerCutOff;
    float  constant;
    float  linear;
    float  quadratic;
    float3 diffuse;
    float  distance;
    float3 specular;
    float  _pad1;
};

cbuffer PerMaterial : register(b1)
{
    float    u_Tiling[4];
    float    u_MaskChannel[4]; // Per-layer splat-mask channel (0..3 = R/G/B/A)
    float    u_BlendSharpness;
    // Stochastic / triplanar controls (mirror of TerrainPBR.glsl).
    float    u_TileWorldSize;
    float    u_TriplanarStrength;
    float    u_TriplanarSharpness;
    float    u_NoiseVariegation;
    float    u_NoiseScale;
    float    u_MaskedBlend;
    // Terrain shading model: 0 = Flat (unlit), 1 = Phong, 2 = PBR. The terrain
    // sampling above is shared, so all three modes keep every terrain feature.
    float    u_ShaderType;
    // Engine-derived world-space distance between terrain height samples, used
    // to scale the PCF footprint with the tile's size (mirror of the GLSL
    // uniform). It reuses the old padding slot, so the CB layout is unchanged.
    float    u_TerrainSampleSpacing;
    // Terrain directional (self) shading controls (mirror of TerrainPBR.glsl).
    // They shape the sun's N·L response; CSM uses the scene's shadow settings.
    float    u_TerrainShadowStrength;
    float    u_TerrainShadowSoftness;
    // Triplanar enable flag. Reuses the old padding slot so the CB layout (and
    // the offsets of everything below it) stays identical.
    float    u_Triplanar;
    // Per-layer UV transform (tiling is u_Tiling[layer]; offset and rotation
    // are stored per material layer as well).
    float    u_RotateUV[16];
    float    u_UVRotation[16];
    float    u_UVOffsetX[16];
    float    u_UVOffsetY[16];
    // Per-layer anti-tiling / projection controls (mirror of TerrainPBR.glsl).
    // The D3D11 path only renders four layers, so four slots suffice here.
    float    u_LayerStochastic[4];
    float    u_LayerTriplanar[4];
    float    u_LayerTriplanarStrength[4];
    float    u_LayerTriplanarSharpness[4];
    float    u_CellBombing[4];
    float    u_CellBombingScale[4];
    float    u_VoronoiStrength[4];
    float    u_VoronoiScale[4];
    float    u_ParallaxStrength[4];
    float    u_ParallaxScale[4];
    Material material;
};

cbuffer PerScene : register(b2)
{
    float3 viewPos;
    float  _scenePad0;
    float3 sceneAmbient;
    float  _scenePad1;
    uint   skyboxAmbientEnabled;
    float  skyboxAmbientStrength;
    float2 _scenePad2;
    int    sunLightNum;
    int    pointLightNum;
    int    spotLightNum;
    int    _scenePad3;
    SunLight   sunLights[MAX_LIGHTS];
    PointLight pointLights[MAX_LIGHTS];
    SpotLight  spotLights[MAX_LIGHTS];
};

Texture2D            u_SplatMap        : register(t0);
Texture2D            u_AlbedoMap[4]    : register(t1);
Texture2DArray       shadowMapArray    : register(t8);
TextureCube          skyboxMap        : register(t9);
SamplerState         u_Sampler         : register(s0);
SamplerComparisonState shadowSampler   : register(s8);
SamplerState         skyboxSampler     : register(s9);

static const float PI = 3.14159265359;

// --- CSM shadow helpers ------------------------------------------------------
//
// Follows the Microsoft DX tech articles: normal-offset sampling, constant +
// slope-scaled receiver bias, softness-driven PCF, and a smooth blend across
// the cascade boundary.

float csmSplit(int i)
{
    if (i == 0) return cascadeSplits.x;
    if (i == 1) return cascadeSplits.y;
    if (i == 2) return cascadeSplits.z;
    return cascadeSplits.w;
}

// World-space size of one shadow-map texel for a cascade. Box-fitted cascades
// can have different X/Y scales; use the larger footprint for offset/softness.
float csmTexelWorld(int layer)
{
    float res = max(shadowResolution, 1.0);
    float mx = abs(lightSpaceMatrices[layer][0][0]);
    float my = abs(lightSpaceMatrices[layer][1][1]);
    float tx = (mx > 0.0) ? 2.0 / (mx * res) : 0.0;
    float ty = (my > 0.0) ? 2.0 / (my * res) : 0.0;
    return max(tx, ty);
}

// Constant + slope-scaled receiver bias (clamped tan(acos(N·L))).
float csmBias(float3 n, float3 l)
{
    float ndl = max(dot(normalize(n), normalize(l)), 0.0);
    return shadowBias + shadowNormalBias * min(tan(acos(max(ndl, 1e-3))), 8.0);
}

bool csmProject(int layer, float3 wp, out float3 p)
{
    float4 ls = mul(lightSpaceMatrices[layer], float4(wp, 1.0));
    p = ls.xyz / ls.w;
    p = p * 0.5 + 0.5;
    return p.z <= 1.0 && p.x >= 0.0 && p.x <= 1.0 && p.y >= 0.0 && p.y <= 1.0;
}

// World-space size of one terrain height sample (mirror of the GLSL helper).
float terrainSampleWorld()
{
    float cell = u_TerrainSampleSpacing;
    if (cell <= 0.0001)
    {
        float tileWorld = (u_TileWorldSize > 0.001) ? u_TileWorldSize : 256.0;
        cell = tileWorld / 255.0;
    }
    return cell;
}

// Terrain-derived PCF step, in shadow-map texels (mirror of the GLSL helper).
// One tap spans half a terrain height sample, so the 5x5 kernel covers roughly
// one sample. Both the sample spacing and the shadow-map resolution scale with
// the tile's world size, making this follow the terrain independently of the
// scene's shadowSoftness.
float terrainShadowStep(int layer)
{
    float texelWorld = csmTexelWorld(layer);
    float stepWorld  = terrainSampleWorld() * 0.5;
    return (texelWorld > 0.0) ? clamp(stepWorld / texelWorld, 0.5, 16.0) : 1.0;
}

float csmPCF(int layer, float3 p, float bias)
{
    // Same texel size the GLSL derives with textureSize().
    uint sw, sh, se;
    shadowMapArray.GetDimensions(sw, sh, se);

    // 5x5 kernel — same tap layout as the lit mesh shaders. The base step is
    // terrain-derived, then scaled by the scene's softness setting (normalised
    // to the 1.5 default so the historical look is preserved).
    float softScale = clamp(shadowSoftness / 1.5, 0.1, 4.0);
    float2 ts = (1.0 / float2(sw, sh)) * terrainShadowStep(layer) * softScale;

    float s = 0.0;
    for (int x = -2; x <= 2; x++)
    {
        for (int y = -2; y <= 2; y++)
        {
            // The engine exposes the cascade array through a comparison sampler,
            // so the depth test happens in the sampler: SampleCmp returns 1 for
            // "lit".  The GLSL counts shadowed taps, hence the inversion.
            float lit = shadowMapArray.SampleCmpLevelZero(
                shadowSampler, float3(p.xy + float2(x, y) * ts, (float)layer), p.z - bias);
            s += 1.0 - lit;
        }
    }
    return s / 25.0;
}

float csmShadow(float3 wp, float3 n, float3 lightDir)
{
    if (!enableShadow || !receiveShadow || cascadeCount <= 0) return 0.0;
    float3 l = normalize(-lightDir);
    float fd = abs(mul(viewMatrix, float4(wp, 1.0)).z);

    // Select the cascade from the camera-distance split, then validate the
    // actual light-space bounds. Testing every cascade box first silently pinned
    // a large terrain to cascade 0, so the farther ranges never used their own
    // shadow layers.
    int layer = cascadeCount - 1;
    for (int i = 0; i < cascadeCount; i++)
        if (fd < csmSplit(i)) { layer = i; break; }

    float3 samplePos = wp + normalize(n) * (csmTexelWorld(layer) * shadowNormalOffset);
    float3 p;
    if (!csmProject(layer, samplePos, p))
    {
        bool found = false;
        for (int i = 0; i < cascadeCount; i++)
        {
            if (i == layer) continue;
            float3 candidate = wp + normalize(n) * (csmTexelWorld(i) * shadowNormalOffset);
            if (csmProject(i, candidate, p))
            {
                layer = i;
                samplePos = candidate;
                found = true;
                break;
            }
        }
        if (!found) return 0.0;
    }

    // Constant + slope-scaled receiver bias from the scene, plus a term derived
    // from this cascade's texel footprint. The automatic term uses the
    // terrain-driven shadow-map resolution (via csmTexelWorld), so terrain
    // self-shadow acne scales with the terrain rather than a screen-space fudge.
    float bias = csmBias(n, l);
    {
        float ndl = max(dot(normalize(n), l), 0.0);
        float slope = min(sqrt(max(1.0 - ndl * ndl, 0.0)) / max(ndl, 0.05), 8.0);
        float depthPerWorld = 0.5 * abs(lightSpaceMatrices[layer][2][2]);
        bias += csmTexelWorld(layer) * slope * depthPerWorld * 2.0;
    }
    float sh = csmPCF(layer, p, bias);
    float sf = csmSplit(layer);
    float band = sf * 0.1;
    if (layer + 1 < cascadeCount && sf > 0.0 && fd > sf - band)
    {
        float3 p2;
        if (csmProject(layer + 1, samplePos, p2))
        {
            float t = saturate((fd - (sf - band)) / max(band, 1e-4));
            sh = lerp(sh, csmPCF(layer + 1, p2, bias), t);
        }
    }
    return sh;
}

// --- PBR lighting (GGX + Smith + Schlick Fresnel) ---------------------------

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

float3 fresnelSchlick(float cosTheta, float3 F0)
{
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Terrain directional (self) shading curve applied to the sun's N·L term.
// (0, 0) reproduces plain N·L. Softness wraps the terminator; strength adds
// contrast on slopes turning away from the sun. Independent of CSM.
float terrainDirectNdotL(float3 n, float3 l)
{
    float ndl  = dot(n, l);
    float wrap = clamp(u_TerrainShadowSoftness, 0.0, 0.95);
    float softened = clamp((ndl + wrap) / (1.0 + wrap), 0.0, 1.0);
    // Strength is authored 0..2 (1.0 = historical 2.5 contrast). Mirror of GLSL.
    float contrast = 1.0 + clamp(u_TerrainShadowStrength, 0.0, 2.0) * 1.5;
    return pow(softened, contrast);
}

float3 calcPBR(float3 albedo, float metallic, float roughness, float3 F0,
               float3 n, float3 v, float3 l, float3 radiance)
{
    float3 h     = normalize(v + l);
    float NdotH = max(dot(n, h), 0.0);
    float NdotV = max(dot(n, v), 0.0);
    float NdotL = max(dot(n, l), 0.0);
    float  NDF   = distGGX(NdotH, roughness);
    float  G     = geoSmith(NdotV, NdotL, roughness);
    float3 F    = fresnelSchlick(max(dot(h, v), 0.0), F0);
    float3 kD   = (1.0 - F) * (1.0 - metallic);
    float3 spec = NDF * G * F / (4.0 * NdotV * NdotL + 0.0001);
    return (kD * albedo / PI + spec) * radiance * terrainDirectNdotL(n, l);
}

// Classic Blinn-Phong term used by the Phong terrain shading model.
float3 calcPhong(float3 albedo, float shininess, float3 n, float3 v,
                 float3 l, float3 radiance)
{
    float NdotL = max(dot(n, l), 0.0);
    float3 h    = normalize(v + l);
    float spec  = (NdotL > 0.0)
                      ? pow(max(dot(n, h), 0.0), max(shininess, 1.0))
                      : 0.0;
    return (albedo * terrainDirectNdotL(n, l) + material.specular * spec) * radiance;
}

// Fresnel with a roughness-aware ceiling (see mesh_pbr.hlsl).
float3 fresnelSchlickRoughness(float cosTheta, float3 F0, float roughness)
{
    return F0 + (max((float3)(1.0 - roughness), F0) - F0) *
           pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Analytic split-sum specular BRDF approximation (Karis, UE4).
float3 envBRDFApprox(float3 specularColor, float roughness, float NoV)
{
    const float4 c0 = float4(-1.0, -0.0275, -0.572,  0.022);
    const float4 c1 = float4( 1.0,  0.0425,  1.04,  -0.04);
    float4 r    = roughness * c0 + c1;
    float  a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    float2 AB   = float2(-1.04, 1.04) * a004 + r.zw;
    return specularColor * AB.x + AB.y;
}

// --- Helpers ----------------------------------------------------------------

float heightBlend(float weight, float height, float sharpness)
{
    return clamp(weight * sharpness - (sharpness - 1.0) * 0.5, 0.0, 1.0);
}

// Normal from world position via screen-space derivatives — robust for terrain,
// independent of vertex normal / tangent quality.
float3 computeDisplacedNormal(float3 worldPos)
{
    float3 dx = ddx(worldPos);
    float3 dy = ddy(worldPos);
    float3 n = normalize(cross(dx, dy));
    // Heightfield normals always point up (no overhangs); the derivative cross
    // product's handedness flipped the relief shading, so force the +Y hemisphere.
    if (n.y < 0.0)
        n = -n;
    return n;
}

// --- Stochastic (anti-tiling) + triplanar helpers ---------------------------
// Mirror of the GLSL helpers: per-repeat random rotation (faded back to the
// plain projection at the repeat border so no seams appear), world-space UVs so
// the pattern stitches across neighbouring tiles, triplanar cliffs, and noise
// variegation. See TerrainPBR.glsl for the full commentary.
float hash21(float2 p)
{
    p = frac(p * float2(123.34, 345.45));
    p += dot(p, p + 34.345);
    return frac(p.x * p.y);
}

float2 hash22(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.xx + p3.yz) * p3.zy);
}

float valueNoise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + float2(1.0, 0.0));
    float c = hash21(i + float2(0.0, 1.0));
    float d = hash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float cellEdgeMask(float2 uv)
{
    float2 f = abs(frac(uv) - 0.5) * 2.0;
    return 1.0 - max(f.x, f.y);
}

float2 stochasticRotate(float2 uv, float seed)
{
    float2 cell = floor(uv);
    float  a = hash21(cell + seed) * 6.28318530718;
    float  c = cos(a);
    float  s = sin(a);
    float2 d = frac(uv) - 0.5;
    return cell + 0.5 + float2(c * d.x - s * d.y, s * d.x + c * d.y);
}

// Rotate each texture repeat cell around its own centre. The tiling grid stays
// in place; only the texture inside every repeat is rotated. Both the enable
// flag and the angle are per material layer.
float2 rotateUVTiles(float2 uv, int i)
{
    if (u_RotateUV[i] <= 0.5)
        return uv;
    float2 cell = floor(uv);
    float2 d    = frac(uv) - 0.5;
    float  c    = cos(u_UVRotation[i]);
    float  s    = sin(u_UVRotation[i]);
    return cell + 0.5 + float2(c * d.x - s * d.y, s * d.x + c * d.y);
}

float2 layerUVOffset(int i)
{
    return float2(u_UVOffsetX[i], u_UVOffsetY[i]);
}

// Shifts the content of each texture repeat cell by the layer's UV offset,
// mirroring TerrainPBR.glsl (the offset must not move the tiling grid itself).
float2 offsetUVTiles(float2 uv, int i)
{
    float2 off = frac(layerUVOffset(i));
    float2 cell = floor(uv);
    return cell + frac(frac(uv) + off);
}

// Voronoi UV warp (mirror of the GLSL helper): moves each sample toward the
// nearest Voronoi feature point to break straight tiling repetition.
float2 voronoiDistort(float2 uv, int i)
{
    float amount = clamp(u_VoronoiStrength[i], 0.0, 1.0);
    if (amount <= 0.001)
        return uv;

    float scale = max(u_VoronoiScale[i], 0.0001);
    float2 p = uv * scale;
    float2 n = floor(p);
    float2 f = frac(p);
    float2 nearest = float2(0.0, 0.0);
    float best = 8.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            float2 g = float2((float)x, (float)y);
            float2 r = g + hash22(n + g + (float)i * 19.3) - f;
            float d = dot(r, r);
            if (d < best)
            {
                best = d;
                nearest = r;
            }
        }
    return uv + nearest * amount / scale;
}

// Cell bombing (mirror of the GLSL helper): per-cell jitter/zoom, faded to zero
// at the cell borders so the result stays seam-free.
float2 cellBombUV(float2 uv, int i)
{
    float amount = clamp(u_CellBombing[i], 0.0, 1.0);
    if (amount <= 0.001)
        return uv;

    float scale = max(u_CellBombingScale[i], 0.01);
    float2 p = uv / scale;
    float2 cell = floor(p);
    float2 f = frac(p) - 0.5;

    float2 h = hash22(cell + (float)i * 13.7);
    float mask = cellEdgeMask(p) * amount;

    float2 jitter = (h - 0.5) * 0.6;
    float zoom = lerp(1.0, lerp(0.7, 1.3, h.y), mask);
    float2 local = f * zoom + jitter * mask;

    return (cell + 0.5 + local) * scale;
}

float2 layerUV(float2 planePos, int i)
{
    float tile = (u_TileWorldSize > 0.001) ? u_TileWorldSize : 256.0;
    float2 uv = (planePos / tile) * u_Tiling[i];
    uv = voronoiDistort(uv, i);
    uv = cellBombUV(uv, i);
    uv = offsetUVTiles(uv, i);
    return rotateUVTiles(uv, i);
}

// Steep parallax occlusion mapping (mirror of the GLSL helper). The albedo
// luminance acts as the height field because terrain layer textures carry no
// dedicated height map.
float2 parallaxUV(float2 uv, int i, float3 viewDir)
{
    float strength = clamp(u_ParallaxStrength[i], 0.0, 1.0);
    float scale = max(u_ParallaxScale[i], 0.0) * strength;
    if (strength <= 0.001 || scale <= 0.0001)
        return uv;

    float2 viewUV = float2(viewDir.x, viewDir.z) / max(abs(viewDir.y), 0.15);

    const int kSteps = 8;
    float stepHeight = 1.0 / (float)kSteps;
    float2 stepUV = -viewUV * (scale / (float)kSteps);

    float2 cur = uv;
    float layer = 1.0;
    for (int s = 0; s < kSteps; ++s)
    {
        float h = dot(u_AlbedoMap[i].Sample(u_Sampler, cur).rgb,
                      float3(0.299, 0.587, 0.114));
        if (h >= layer)
            break;
        layer -= stepHeight;
        cur += stepUV;
    }
    return cur;
}

// @param uvTop Top-projection UV, already parallax-shifted by the caller.
float4 sampleLayerAlbedo(int i, float3 wp, float3 N, float triW, float2 uvTop)
{
    float4 top = u_AlbedoMap[i].Sample(u_Sampler, uvTop);
    float stochastic = clamp(u_LayerStochastic[i], 0.0, 1.0);
    if (stochastic > 0.001)
    {
        float2 ruv = stochasticRotate(uvTop, (float)i * 31.7);
        top = lerp(top, u_AlbedoMap[i].Sample(u_Sampler, ruv),
                   cellEdgeMask(uvTop) * stochastic);
    }

    if (triW <= 0.001)
        return top;

    float2 uvX = layerUV(wp.zy, i);
    float2 uvZ = layerUV(wp.xy, i);
    float4 side = u_AlbedoMap[i].Sample(u_Sampler, uvX) * abs(N.x) +
                  u_AlbedoMap[i].Sample(u_Sampler, uvZ) * abs(N.z);
    side /= max(abs(N.x) + abs(N.z), 1e-4);

    return lerp(top, side, clamp(triW, 0.0, 1.0));
}

float4 PSMain(VSOutput input) : SV_Target
{
    // ----- Terrain normal ----------------------------------------------------
    // Interpolate the smooth per-vertex normal. A derivative normal is constant
    // per triangle, which produced faceted ("pixelated") self-shading on slopes.
    float3 N = input.v_normal;
    float nLen = length(N);
    N = (nLen > 1e-5) ? N / nLen : computeDisplacedNormal(input.v_worldPos);

    // Surface slope, used by the per-layer triplanar weight below. Each material
    // layer owns its own triplanar enable/strength/sharpness (mirror of GLSL).
    float slope = clamp(1.0 - abs(N.y), 0.0, 1.0);

    // Camera position from the view matrix; the parallax ray needs the real view
    // direction (the terrain cbuffer does not carry viewPos).
    float3 cameraPos = -mul(transpose((float3x3)viewMatrix), viewMatrix[3].xyz);
    float3 toCamera = normalize(cameraPos - input.v_worldPos);

    // ----- Sample splat map -------------------------------------------------
    float4 splat = u_SplatMap.Sample(u_Sampler, input.v_texCoord);

    // ----- Accumulate blended PBR inputs ------------------------------------
    float3 albedo    = float3(0.0, 0.0, 0.0);
    float3 normal    = float3(0.0, 0.0, 1.0);
    float  roughness = 0.0;
    float  metallic  = 0.0;
    float  ao        = 0.0;
    float  totalWeight = 0.0;

    // ----- Per-layer sampling -----------------------------------------------
    for (int i = 0; i < 4; i++)
    {
        int mc = (int)clamp(u_MaskChannel[i], 0.0, 3.0);
        float weight = splat[mc];
        if (weight <= 0.001)
            continue;

        // Per-layer triplanar weight (each layer owns its projection settings).
        float triW = 0.0;
        if (u_LayerTriplanar[i] > 0.5)
        {
            float sharp = clamp(u_LayerTriplanarSharpness[i], 0.25, 16.0);
            triW = smoothstep(0.0, 1.0, clamp(slope * sharp, 0.0, 1.0)) *
                   clamp(u_LayerTriplanarStrength[i], 0.0, 1.0);
        }

        // World-space detail UV (shared by the non-albedo maps below), shifted by
        // the per-layer parallax ray before sampling.
        float2 uv = parallaxUV(layerUV(input.v_worldPos.xz, i), i, toCamera);

        // Albedo — world-space tiling, stochastic anti-tiling and triplanar
        // projection on steep slopes (see sampleLayerAlbedo()).
        float4 a = sampleLayerAlbedo(i, input.v_worldPos, N, triW, uv);

        // Blend height / mask. The albedo luminance acts as a proxy height while
        // the albedo alpha acts as an optional per-layer blend mask (Cartographer
        // "masked weight blending"); u_MaskedBlend cross-fades between the two.
        float h  = dot(a.rgb, float3(0.299, 0.587, 0.114));
        float hm = lerp(h, a.a, clamp(u_MaskedBlend, 0.0, 1.0));
        float aWeight = heightBlend(weight, hm, max(u_BlendSharpness, 0.001));

        // Sample albedo
        albedo += a.rgb * aWeight;

        // Normal / roughness / metallic / AO maps have no bound unit (see the
        // header note); sample the splat map to keep the look identical until
        // they get @var entries and registers.
        float3 normSample = u_SplatMap.Sample(u_Sampler, uv).rgb;
        normal    += normSample * aWeight;
        roughness += u_SplatMap.Sample(u_Sampler, uv).r * aWeight;
        metallic  += u_SplatMap.Sample(u_Sampler, uv).r * aWeight;
        ao        += u_SplatMap.Sample(u_Sampler, uv).r * aWeight;

        totalWeight += aWeight;
    }

    // ----- Normalize blended results ----------------------------------------
    if (totalWeight > 0.001)
    {
        albedo    /= totalWeight;
        normal    /= totalWeight;
        roughness /= totalWeight;
        metallic  /= totalWeight;
        ao        /= totalWeight;
    }
    else
    {
        albedo    = float3(0.5, 0.5, 0.5);
        normal    = float3(0.5, 0.5, 1.0);
        roughness = 0.5;
        metallic  = 0.0;
        ao        = 1.0;
    }

    // ----- Procedural noise variegation -------------------------------------
    if (u_NoiseVariegation > 0.0)
    {
        float n = valueNoise(input.v_worldPos.xz * max(u_NoiseScale, 0.0001));
        albedo *= lerp(float3(1.0, 1.0, 1.0), float3(0.82, 0.86, 0.78), n * u_NoiseVariegation);
    }

    // Colour overlay: the material's diffuse colour tints the blended albedo.
    albedo *= material.diffuse;

    // ----- Lighting (Flat / Phong / PBR) ------------------------------------
    // The splat/array sampling above is shared by every model, so switching the
    // shading model never loses the height field, layer masks or textures.
    float3 v  = normalize(float3(0.0, 0.0, 0.0) - input.v_worldPos);
    float3 F0 = lerp(float3(0.04, 0.04, 0.04), albedo, metallic);
    float3 color;

    int shadeModel = (int)(u_ShaderType + 0.5);

    if (shadeModel <= 0)
    {
        // Flat: unlit albedo (already tinted by the colour overlay above).
        color = albedo;
    }
    else if (shadeModel == 1)
    {
        // Phong: ambient + Blinn-Phong diffuse/specular with CSM shadows.
        float3 ambient = sceneAmbient * albedo * ao;
        if (skyboxAmbientEnabled)
        {
            float3 irradiance = skyboxMap.SampleLevel(skyboxSampler, N, 8.0).rgb;
            ambient += albedo * irradiance * skyboxAmbientStrength * ao;
        }

        float3 Lo = float3(0.0, 0.0, 0.0);
        float shadow = csmShadow(input.v_worldPos, N,
                                 sunLightNum > 0 ? sunLights[0].direction
                                                 : float3(0.0, -1.0, 0.0));
        for (int si = 0; si < sunLightNum; si++)
        {
            float3 l        = normalize(-sunLights[si].direction);
            float3 radiance = sunLights[si].diffuse * sunLights[si].power;
            Lo += calcPhong(albedo, material.shininess, N, v, l, radiance) *
                  (1.0 - shadow);
        }

        for (int pi = 0; pi < pointLightNum; pi++)
        {
            float3 l    = normalize(pointLights[pi].position - input.v_worldPos);
            float  dist = length(pointLights[pi].position - input.v_worldPos);
            float  att  = 1.0 / (pointLights[pi].constant + pointLights[pi].linear * dist +
                                 pointLights[pi].quadratic * dist * dist);
            Lo += calcPhong(albedo, material.shininess, N, v, l,
                            pointLights[pi].diffuse * att);
        }

        for (int li = 0; li < spotLightNum; li++)
        {
            float3 l      = normalize(spotLights[li].position - input.v_worldPos);
            float  theta  = dot(l, normalize(-spotLights[li].direction));
            float  eps    = spotLights[li].cutOff - spotLights[li].outerCutOff;
            float  intens = clamp((theta - spotLights[li].outerCutOff) / eps, 0.0, 1.0);
            float  dist   = length(spotLights[li].position - input.v_worldPos);
            float  rangeAtt = 1.0;
            if (spotLights[li].distance > 0.0)
            {
                float x = clamp(1.0 - dist / spotLights[li].distance, 0.0, 1.0);
                rangeAtt = x * x;
            }
            float  att    = rangeAtt / (spotLights[li].constant + spotLights[li].linear * dist +
                                   spotLights[li].quadratic * dist * dist);
            Lo += calcPhong(albedo, material.shininess, N, v, l,
                            spotLights[li].diffuse * att * intens);
        }

        color = ambient + Lo;
    }
    else
    {
        // ----- PBR lighting -------------------------------------------------
        float3 Lo = float3(0.0, 0.0, 0.0);

        // Sun lights (directional)
        float shadow = csmShadow(input.v_worldPos, N,
                                 sunLightNum > 0 ? sunLights[0].direction
                                                 : float3(0.0, -1.0, 0.0));
        for (int si = 0; si < sunLightNum; si++)
        {
            float3 l        = normalize(-sunLights[si].direction);
            float3 radiance = sunLights[si].diffuse * sunLights[si].power;
            Lo += calcPBR(albedo, metallic, roughness, F0, N, v, l, radiance) *
                  (1.0 - shadow);
        }

        // Point lights
        for (int pi = 0; pi < pointLightNum; pi++)
        {
            float3 l    = normalize(pointLights[pi].position - input.v_worldPos);
            float  dist = length(pointLights[pi].position - input.v_worldPos);
            float  att  = 1.0 / (pointLights[pi].constant + pointLights[pi].linear * dist +
                                 pointLights[pi].quadratic * dist * dist);
            Lo += calcPBR(albedo, metallic, roughness, F0, N, v, l,
                          pointLights[pi].diffuse * att);
        }

        // Spot lights
        for (int li = 0; li < spotLightNum; li++)
        {
            float3 l      = normalize(spotLights[li].position - input.v_worldPos);
            float  theta  = dot(l, normalize(-spotLights[li].direction));
            float  eps    = spotLights[li].cutOff - spotLights[li].outerCutOff;
            float  intens = clamp((theta - spotLights[li].outerCutOff) / eps, 0.0, 1.0);
            float  dist   = length(spotLights[li].position - input.v_worldPos);
            float  rangeAtt = 1.0;
            if (spotLights[li].distance > 0.0)
            {
                float x = clamp(1.0 - dist / spotLights[li].distance, 0.0, 1.0);
                rangeAtt = x * x;
            }
            float  att    = rangeAtt / (spotLights[li].constant + spotLights[li].linear * dist +
                                   spotLights[li].quadratic * dist * dist);
            Lo += calcPBR(albedo, metallic, roughness, F0, N, v, l,
                          spotLights[li].diffuse * att * intens);
        }

        // ----- Ambient ------------------------------------------------------
        float3 ambient = sceneAmbient * albedo * ao;

        // Skybox ambient — physically-based (split-sum IBL) so the terrain's
        // metallic / roughness / normal (and per-layer AO) shape the result
        // instead of the sky simply being overlaid.
        if (skyboxAmbientEnabled)
        {
            float  NdotV      = max(dot(N, v), 0.0);
            float3 R          = reflect(-v, N);
            float3 irradiance = skyboxMap.SampleLevel(skyboxSampler, N, 8.0).rgb;
            float3 prefiltered = skyboxMap.SampleLevel(skyboxSampler, R, roughness * 6.0).rgb;

            float3 F_amb = fresnelSchlickRoughness(NdotV, F0, roughness);
            float3 kD    = (1.0 - F_amb) * (1.0 - metallic);

            ambient += (kD * albedo * irradiance +
                        prefiltered * envBRDFApprox(F0, roughness, NdotV)) *
                       skyboxAmbientStrength * ao;
        }

        color = ambient + Lo;
    }

    // ----- Final color ------------------------------------------------------
    return float4(color, 1.0);
}
