#pragma once

#include "kemena/kemena.h"

#include <filesystem>
#include <string>
#include <vector>

using namespace kemena;

/**
 * @brief User-visible static-lighting bake settings (owned by Manager).
 */
struct LightingBakeSettings
{
    int lightmapResolution = 128;   ///< Per-mesh lightmap edge length in pixels.
    int lightmapSamples = 8;        ///< Indirect hemisphere samples per lightmap texel.
    int lightBounces = 2;           ///< 1 = direct only; 2+ = one or more indirect bounces.

    bool bakeLightmaps = true;
    bool bakeLightProbes = true;
    bool bakeReflectionProbes = true;

    float lightProbeSpacing = 2.0f;       ///< Auto-placement spacing for light probes.
    int lightProbeSamples = 16;           ///< Rays per light probe.
    float reflectionProbeSpacing = 4.0f;  ///< Auto-placement spacing for reflection probes.
    int reflectionProbeSamples = 4;       ///< Samples per cubemap texel.
    int reflectionProbeResolution = 32;   ///< Cubemap face resolution.
};

struct BakedLightmapInfo
{
    kMesh *mesh = nullptr;
    kString key;          ///< Stable root-instance + hierarchy-path key.
    kString relativeFile; ///< Project-relative PNG path.
    int width = 0;
    int height = 0;
    float scale = 1.0f;
};

struct BakedLightProbeInfo
{
    kLightProbe *probe = nullptr;
    kVec3 irradiance = kVec3(0.0f);
};

struct BakedReflectionProbeInfo
{
    kReflectionProbe *probe = nullptr;
    kString relativeBase; ///< Project-relative face path without suffix.
    int resolution = 0;
};

struct LightingBakeResult
{
    bool success = false;
    std::vector<BakedLightmapInfo> lightmaps;
    std::vector<BakedLightProbeInfo> lightProbes;
    std::vector<BakedReflectionProbeInfo> reflectionProbes;
    std::vector<std::string> warnings;
    int skippedMeshes = 0;
};

/**
 * @brief Assign stable lightmap cache keys to every mesh in a scene.
 *
 * The key is the top-level serialized object's UUID plus the hierarchy path
 * below it. This survives imported sub-mesh UUID regeneration across loads.
 */
void assignLightingCacheKeys(kScene *scene);

/**
 * @brief Bake lightmaps, light probes, and reflection probes for a scene.
 *
 * Runs on the calling thread. Lightmap PNGs and reflection-probe cube faces are
 * written under <project>/Library/Lighting; the caller applies the returned
 * references to the objects and writes the cache manifest.
 */
LightingBakeResult bakeStaticLighting(kScene *scene,
                                      const std::filesystem::path &projectPath,
                                      const LightingBakeSettings &settings);
