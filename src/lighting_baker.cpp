#include "lighting_baker.h"

#include <kemena/klight.h>
#include <kemena/klightingprobe.h>
#include <kemena/kmaterial.h>
#include <kemena/kmesh.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <stb/stb_image_write.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kRayBias = 0.0015f;

    // ------------------------------------------------------------------
    // Helpers
    // ------------------------------------------------------------------
    float srgbEncode(float c)
    {
        c = std::clamp(c, 0.0f, 1.0f);
        return (c <= 0.0031308f) ? (12.92f * c)
                                 : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
    }

    uint64_t fnv1a64(const std::string &text)
    {
        uint64_t hash = 1469598103934665603ull;
        for (unsigned char c : text)
        {
            hash ^= (uint64_t)c;
            hash *= 1099511628211ull;
        }
        return hash;
    }

    std::string hashToHex(uint64_t value)
    {
        std::ostringstream ss;
        ss << std::hex << std::setfill('0') << std::setw(16) << value;
        return ss.str();
    }

    struct BakeRng
    {
        uint32_t state;

        explicit BakeRng(uint32_t seed) : state(seed ? seed : 0x9e3779b9u) {}

        uint32_t nextU32()
        {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        }

        float next()
        {
            return (float)(nextU32() & 0x00FFFFFFu) / 16777216.0f;
        }
    };

    void tangentBasis(const kVec3 &normal, kVec3 &tangent, kVec3 &bitangent)
    {
        const kVec3 up = (std::fabs(normal.y) < 0.99f) ? kVec3(0.0f, 1.0f, 0.0f)
                                                        : kVec3(1.0f, 0.0f, 0.0f);
        tangent = glm::normalize(glm::cross(up, normal));
        bitangent = glm::cross(normal, tangent);
    }

    kVec3 uniformSphere(BakeRng &rng)
    {
        const float z = 2.0f * rng.next() - 1.0f;
        const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
        const float phi = 2.0f * kPi * rng.next();
        return kVec3(r * std::cos(phi), z, r * std::sin(phi));
    }

    kVec3 cosineHemisphere(const kVec3 &normal, BakeRng &rng)
    {
        const float u1 = rng.next();
        const float u2 = rng.next();
        const float r = std::sqrt(u1);
        const float phi = 2.0f * kPi * u2;
        kVec3 tangent;
        kVec3 bitangent;
        tangentBasis(normal, tangent, bitangent);
        return glm::normalize(tangent * (r * std::cos(phi)) +
                              bitangent * (r * std::sin(phi)) +
                              normal * std::sqrt(std::max(0.0f, 1.0f - u1)));
    }

    uint32_t hashSeed(uint32_t a, uint32_t b, uint32_t c = 0)
    {
        uint32_t h = a * 73856093u ^ b * 19349663u ^ c * 83492791u ^ 0x9e3779b9u;
        h ^= h >> 16;
        h *= 0x7feb352du;
        h ^= h >> 15;
        h *= 0x846ca68bu;
        h ^= h >> 16;
        return h ? h : 0x9e3779b9u;
    }

    // ------------------------------------------------------------------
    // BVH
    // ------------------------------------------------------------------
    struct BakeTriangle
    {
        kVec3 p[3];
        kVec3 n[3];
        kVec3 albedo;
    };

    struct RayHit
    {
        float t = 0.0f;
        int tri = -1;
        float u = 0.0f;
        float v = 0.0f;
    };

    struct BVHNode
    {
        kVec3 bmin;
        kVec3 bmax;
        int left = -1;
        int right = -1;
        int start = 0;
        int count = 0;
    };

    class BakeBVH
    {
    public:
        std::vector<BakeTriangle> triangles;
        std::vector<BVHNode> nodes;
        std::vector<int> order;

        void build()
        {
            nodes.clear();
            order.clear();
            if (triangles.empty())
                return;

            order.resize(triangles.size());
            for (int i = 0; i < (int)triangles.size(); ++i)
                order[i] = i;
            nodes.reserve(triangles.size() * 2);
            buildNode(0, (int)triangles.size());
        }

        bool closestHit(const kVec3 &origin, const kVec3 &direction,
                        float tMin, float tMax, RayHit &hit) const
        {
            if (nodes.empty())
                return false;

            hit.tri = -1;
            hit.t = tMax;

            const kVec3 invDir(
                std::fabs(direction.x) > 1e-12f ? 1.0f / direction.x : 1e30f,
                std::fabs(direction.y) > 1e-12f ? 1.0f / direction.y : 1e30f,
                std::fabs(direction.z) > 1e-12f ? 1.0f / direction.z : 1e30f);

            int stack[96];
            int stackSize = 0;
            stack[stackSize++] = 0;
            bool found = false;
            while (stackSize > 0)
            {
                const BVHNode &node = nodes[stack[--stackSize]];
                if (!rayAABB(node.bmin, node.bmax, origin, invDir, tMin, hit.t))
                    continue;

                if (node.count > 0)
                {
                    for (int i = 0; i < node.count; ++i)
                    {
                        const BakeTriangle &tri = triangles[order[node.start + i]];
                        float t, u, v;
                        if (rayTriangle(origin, direction, tri, tMin, hit.t, t, u, v))
                        {
                            hit.t = t;
                            hit.tri = order[node.start + i];
                            hit.u = u;
                            hit.v = v;
                            found = true;
                        }
                    }
                }
                else
                {
                    if (node.right >= 0)
                        stack[stackSize++] = node.right;
                    if (node.left >= 0)
                        stack[stackSize++] = node.left;
                }
            }
            return found;
        }

        bool anyHit(const kVec3 &origin, const kVec3 &direction,
                    float tMin, float tMax) const
        {
            if (nodes.empty())
                return false;

            const kVec3 invDir(
                std::fabs(direction.x) > 1e-12f ? 1.0f / direction.x : 1e30f,
                std::fabs(direction.y) > 1e-12f ? 1.0f / direction.y : 1e30f,
                std::fabs(direction.z) > 1e-12f ? 1.0f / direction.z : 1e30f);

            int stack[96];
            int stackSize = 0;
            stack[stackSize++] = 0;
            while (stackSize > 0)
            {
                const BVHNode &node = nodes[stack[--stackSize]];
                if (!rayAABB(node.bmin, node.bmax, origin, invDir, tMin, tMax))
                    continue;

                if (node.count > 0)
                {
                    for (int i = 0; i < node.count; ++i)
                    {
                        const BakeTriangle &tri = triangles[order[node.start + i]];
                        float t, u, v;
                        if (rayTriangle(origin, direction, tri, tMin, tMax, t, u, v))
                            return true;
                    }
                }
                else
                {
                    if (node.right >= 0)
                        stack[stackSize++] = node.right;
                    if (node.left >= 0)
                        stack[stackSize++] = node.left;
                }
            }
            return false;
        }

    private:
        static bool rayAABB(const kVec3 &bmin, const kVec3 &bmax,
                            const kVec3 &origin, const kVec3 &invDir,
                            float tMin, float tMax)
        {
            float t0 = tMin;
            float t1 = tMax;
            for (int axis = 0; axis < 3; ++axis)
            {
                const float originAxis = origin[axis];
                const float inv = invDir[axis];
                if (std::fabs(inv) > 1e20f)
                {
                    if (originAxis < bmin[axis] || originAxis > bmax[axis])
                        return false;
                    continue;
                }
                float a = (bmin[axis] - originAxis) * inv;
                float b = (bmax[axis] - originAxis) * inv;
                if (a > b)
                    std::swap(a, b);
                t0 = std::max(t0, a);
                t1 = std::min(t1, b);
                if (t0 > t1)
                    return false;
            }
            return true;
        }

        static bool rayTriangle(const kVec3 &origin, const kVec3 &direction,
                                const BakeTriangle &tri, float tMin, float tMax,
                                float &t, float &u, float &v)
        {
            const kVec3 e1 = tri.p[1] - tri.p[0];
            const kVec3 e2 = tri.p[2] - tri.p[0];
            const kVec3 pvec = glm::cross(direction, e2);
            const float det = glm::dot(e1, pvec);
            if (std::fabs(det) < 1e-9f)
                return false;

            const float invDet = 1.0f / det;
            const kVec3 tvec = origin - tri.p[0];
            u = glm::dot(tvec, pvec) * invDet;
            if (u < -0.0001f || u > 1.0001f)
                return false;

            const kVec3 qvec = glm::cross(tvec, e1);
            v = glm::dot(direction, qvec) * invDet;
            if (v < -0.0001f || u + v > 1.0001f)
                return false;

            t = glm::dot(e2, qvec) * invDet;
            return t >= tMin && t <= tMax;
        }

        int buildNode(int start, int count)
        {
            const int index = (int)nodes.size();
            nodes.emplace_back();

            kVec3 bmin(1e30f);
            kVec3 bmax(-1e30f);
            for (int i = start; i < start + count; ++i)
            {
                const BakeTriangle &tri = triangles[order[i]];
                for (int k = 0; k < 3; ++k)
                {
                    bmin = glm::min(bmin, tri.p[k]);
                    bmax = glm::max(bmax, tri.p[k]);
                }
            }
            nodes[index].bmin = bmin;
            nodes[index].bmax = bmax;

            if (count <= 4)
            {
                nodes[index].start = start;
                nodes[index].count = count;
                return index;
            }

            const kVec3 extent = bmax - bmin;
            int axis = 0;
            if (extent.y > extent.x)
                axis = 1;
            if (extent.z > extent[axis])
                axis = 2;

            const int mid = start + count / 2;
            std::nth_element(order.begin() + start, order.begin() + mid,
                             order.begin() + start + count,
                             [&](int a, int b)
                             {
                                 const BakeTriangle &ta = triangles[a];
                                 const BakeTriangle &tb = triangles[b];
                                 const float ca = (ta.p[0][axis] + ta.p[1][axis] + ta.p[2][axis]);
                                 const float cb = (tb.p[0][axis] + tb.p[1][axis] + tb.p[2][axis]);
                                 return ca < cb;
                             });

            const int left = buildNode(start, mid - start);
            const int right = buildNode(mid, start + count - mid);
            nodes[index].left = left;
            nodes[index].right = right;
            nodes[index].start = 0;
            nodes[index].count = 0;
            return index;
        }
    };

    // ------------------------------------------------------------------
    // Scene data
    // ------------------------------------------------------------------
    struct BakeLight
    {
        int type = 0; // 0 sun, 1 point, 2 spot
        kVec3 diffuse = kVec3(1.0f);
        float power = 1.0f;
        kVec3 position = kVec3(0.0f);
        kVec3 direction = kVec3(0.0f, -1.0f, 0.0f);
        float cutOff = -2.0f;
        float outerCutOff = -2.0f;
        float constant = 1.0f;
        float linear = 0.0f;
        float quadratic = 0.0f;
    };

    struct SceneBakeData
    {
        std::vector<kMesh *> receivers;
        std::vector<kLightProbe *> lightProbes;
        std::vector<kReflectionProbe *> reflectionProbes;
        std::vector<BakeLight> lights;
        BakeBVH bvh;
    };

    kVec3 normalAtHit(const BakeTriangle &tri, const RayHit &hit)
    {
        const float w = std::max(0.0f, 1.0f - hit.u - hit.v);
        return glm::normalize(tri.n[0] * w + tri.n[1] * hit.u + tri.n[2] * hit.v);
    }

    kVec3 directLighting(const SceneBakeData &data, const kVec3 &pos,
                         const kVec3 &normal)
    {
        kVec3 sum(0.0f);
        for (const BakeLight &light : data.lights)
        {
            if (light.power <= 0.0f)
                continue;

            kVec3 toLight;
            float radiancePower = 0.0f;
            float maxDistance = 1e30f;
            bool isSun = (light.type == 0);
            if (isSun)
            {
                toLight = glm::normalize(-light.direction);
                radiancePower = light.power;
            }
            else
            {
                const kVec3 delta = light.position - pos;
                const float dist = glm::length(delta);
                if (dist < 1e-5f)
                    continue;
                toLight = delta / dist;
                const float denom = light.constant + light.linear * dist +
                                    light.quadratic * dist * dist;
                float att = (denom > 1e-8f) ? (light.power / denom) : 0.0f;
                if (light.type == 2)
                {
                    const float theta = glm::dot(toLight, glm::normalize(-light.direction));
                    const float eps = light.cutOff - light.outerCutOff;
                    float spot = (std::fabs(eps) > 1e-8f)
                                     ? std::clamp((theta - light.outerCutOff) / eps, 0.0f, 1.0f)
                                     : ((theta >= light.cutOff) ? 1.0f : 0.0f);
                    att *= spot;
                }
                radiancePower = att;
                maxDistance = dist - 0.01f;
            }

            const float nDotL = glm::dot(normal, toLight);
            if (nDotL <= 0.0f)
                continue;

            const kVec3 origin = pos + normal * kRayBias;
            if (maxDistance > 0.0f &&
                data.bvh.anyHit(origin, toLight, 0.0005f, maxDistance))
                continue;

            sum += light.diffuse * radiancePower * (nDotL / kPi);
        }
        return sum;
    }

    kVec3 traceRadiancePath(const SceneBakeData &data, const kVec3 &origin,
                            const kVec3 &direction, int hits, bool includeSky,
                            const kVec3 &skyColor, BakeRng &rng)
    {
        kVec3 radiance(0.0f);
        kVec3 throughput(1.0f);
        kVec3 rayOrigin = origin;
        kVec3 rayDirection = direction;

        for (int bounce = 0; bounce < hits; ++bounce)
        {
            RayHit hit;
            if (!data.bvh.closestHit(rayOrigin, rayDirection, 0.0005f, 1e30f, hit))
            {
                if (includeSky)
                    radiance += throughput * skyColor;
                break;
            }

            const BakeTriangle &tri = data.bvh.triangles[hit.tri];
            if (hit.t < 0.0f || hit.tri < 0)
                break;

            const kVec3 hitPos = rayOrigin + rayDirection * hit.t;
            kVec3 hitNormal = normalAtHit(tri, hit);
            // Treat both faces as diffuse reflectors for the bake.
            if (glm::dot(hitNormal, rayDirection) > 0.0f)
                hitNormal = -hitNormal;

            const kVec3 direct = directLighting(data, hitPos, hitNormal);
            radiance += throughput * tri.albedo * direct;
            throughput *= tri.albedo;

            if (bounce + 1 < hits)
            {
                rayOrigin = hitPos + hitNormal * kRayBias;
                rayDirection = cosineHemisphere(hitNormal, rng);
            }
        }
        return radiance;
    }

    kVec3 cubeDirection(int face, float u, float v)
    {
        switch (face)
        {
        case 0: return glm::normalize(kVec3(1.0f, -v, -u));   // +X
        case 1: return glm::normalize(kVec3(-1.0f, -v, u));   // -X
        case 2: return glm::normalize(kVec3(u, 1.0f, v));     // +Y
        case 3: return glm::normalize(kVec3(u, -1.0f, -v));   // -Y
        case 4: return glm::normalize(kVec3(u, -v, 1.0f));    // +Z
        case 5: return glm::normalize(kVec3(-u, -v, -1.0f));  // -Z
        default: return kVec3(0.0f, 0.0f, 1.0f);
        }
    }

    const char *kFaceSuffix[6] = {"_px", "_nx", "_py", "_ny", "_pz", "_nz"};

    void addMeshToBakeGeometry(SceneBakeData &data, kMesh *mesh)
    {
        kMaterial *mat = mesh->getMaterial();
        if (mat == nullptr)
            return;
        if (mat->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
            return;

        const std::vector<kVec3> &verts = mesh->getVerticesRef();
        const std::vector<kVec3> &normals = mesh->getNormalsRef();
        const std::vector<uint32_t> indices = mesh->getIndices();
        if (verts.empty() || indices.size() < 3)
            return;

        const kMat4 model = mesh->getModelMatrixWorld();
        const kMat3 normalMat = glm::transpose(glm::inverse(glm::mat3(model)));
        const kVec3 albedo = mat->getDiffuseColor();

        auto toWorld = [&](const kVec3 &p)
        {
            const kVec4 tp = model * kVec4(p, 1.0f);
            return kVec3(tp.x, tp.y, tp.z);
        };
        auto toWorldNormal = [&](const kVec3 &n)
        {
            return glm::normalize(normalMat * n);
        };

        for (size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            const uint32_t i0 = indices[i];
            const uint32_t i1 = indices[i + 1];
            const uint32_t i2 = indices[i + 2];
            if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size())
                continue;

            BakeTriangle tri;
            tri.p[0] = toWorld(verts[i0]);
            tri.p[1] = toWorld(verts[i1]);
            tri.p[2] = toWorld(verts[i2]);

            const kVec3 geo = glm::cross(tri.p[1] - tri.p[0], tri.p[2] - tri.p[0]);
            if (glm::dot(geo, geo) < 1e-16f)
                continue;
            const kVec3 geoN = glm::normalize(geo);

            for (int k = 0; k < 3; ++k)
            {
                const uint32_t vi = indices[i + (size_t)k];
                if (vi < normals.size() && glm::dot(normals[vi], normals[vi]) > 1e-10f)
                {
                    kVec3 n = toWorldNormal(normals[vi]);
                    if (glm::dot(n, n) < 1e-10f)
                        n = geoN;
                    tri.n[k] = n;
                }
                else
                    tri.n[k] = geoN;
            }
            tri.albedo = albedo;
            data.bvh.triangles.push_back(tri);
        }
    }

    void collectSceneBakeData(kObject *node, bool ancestorActive, bool ancestorStatic,
                              SceneBakeData &data)
    {
        if (node == nullptr)
            return;

        const bool active = ancestorActive && node->getActive();
        if (!active)
            return;

        node->calculateModelMatrix();
        const bool effectiveStatic = ancestorStatic || node->getStatic();

        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
        {
            if (mesh->getLoaded() && mesh->getVisible() && mesh->getMaterial() != nullptr)
            {
                // Static geometry is what the bake sees. Dynamic objects stay
                // out of the lightmap and probe rays: they may move after the
                // bake, and baking them in would leave stale shadows behind.
                if (effectiveStatic)
                {
                    addMeshToBakeGeometry(data, mesh);

                    // Terrain tiles can occlude light but do not use the
                    // lightmap path, so they are not receivers for now.
                    if (mesh->getSerializeType() == "terrain")
                    {
                    }
                    else
                        data.receivers.push_back(mesh);
                }
            }
        }
        else if (kLight *light = dynamic_cast<kLight *>(node))
        {
            if (light->getActive())
            {
                BakeLight bl;
                bl.diffuse = light->getDiffuseColor();
                bl.power = light->getPower();
                switch (light->getLightType())
                {
                case LIGHT_TYPE_SUN:
                    bl.type = 0;
                    bl.direction = glm::normalize(light->getGlobalRotation() *
                                                  kVec3(0.0f, -1.0f, 0.0f));
                    break;
                case LIGHT_TYPE_POINT:
                    bl.type = 1;
                    bl.position = light->getGlobalPosition();
                    bl.constant = light->getConstant();
                    bl.linear = light->getLinear();
                    bl.quadratic = light->getQuadratic();
                    break;
                case LIGHT_TYPE_SPOT:
                    bl.type = 2;
                    bl.position = light->getGlobalPosition();
                    bl.direction = glm::normalize(light->getGlobalRotation() *
                                                  kVec3(0.0f, -1.0f, 0.0f));
                    bl.cutOff = light->getCutOff();
                    bl.outerCutOff = light->getOuterCutOff();
                    bl.constant = light->getConstant();
                    bl.linear = light->getLinear();
                    bl.quadratic = light->getQuadratic();
                    break;
                }
                data.lights.push_back(bl);
            }
        }
        else if (kLightProbe *probe = dynamic_cast<kLightProbe *>(node))
        {
            data.lightProbes.push_back(probe);
        }
        else if (kReflectionProbe *probe = dynamic_cast<kReflectionProbe *>(node))
        {
            data.reflectionProbes.push_back(probe);
        }

        for (kObject *child : node->getChildren())
            collectSceneBakeData(child, active, effectiveStatic, data);
    }

    void assignKeysRecursive(kObject *node, const kString &rootUuid,
                             const kString &path)
    {
        if (node == nullptr)
            return;

        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
        {
            const kString key = path.empty() ? rootUuid : (rootUuid + "/" + path);
            mesh->setLightmapCacheKey(key);
        }

        const std::vector<kObject *> children = node->getChildren();
        for (size_t i = 0; i < children.size(); ++i)
        {
            const kString childPath = path.empty() ? std::to_string(i)
                                                    : (path + "/" + std::to_string(i));
            assignKeysRecursive(children[i], rootUuid, childPath);
        }
    }

    void markBakeGeometry(kObject *node)
    {
        if (node == nullptr)
            return;
        node->calculateModelMatrix();
        const std::vector<kObject *> children = node->getChildren();
        for (kObject *child : children)
            markBakeGeometry(child);
    }

    struct ReceiverData
    {
        kMesh *mesh = nullptr;
        kString key;
        bool usePrimaryUV = false;
        kString name;
        std::vector<kVec3> worldPositions;
        std::vector<kVec3> worldNormals;
        std::vector<kVec2> targetUVs;
        std::vector<uint32_t> indices;
        kVec2 uvScale = kVec2(1.0f);
        kVec2 uvOffset = kVec2(0.0f);
    };

    bool prepareReceiver(kMesh *mesh, int resolution, ReceiverData &out,
                         std::vector<std::string> &warnings)
    {
        out.mesh = mesh;
        out.key = mesh->getLightmapCacheKey();
        out.name = mesh->getName();

        if (out.key.empty())
        {
            warnings.push_back("Mesh '" + mesh->getName() +
                               "' has no lighting cache key; skipped for lightmapping.");
            return false;
        }

        const bool hasSecond = mesh->hasLightmapUVs();
        std::vector<kVec2> sourceUVs = hasSecond ? mesh->getLightmapUVs() : mesh->getUVs();
        if (sourceUVs.empty())
        {
            warnings.push_back("Mesh '" + mesh->getName() +
                               "' has no UVs; skipped for lightmapping.");
            return false;
        }
        if (!hasSecond)
        {
            warnings.push_back("Mesh '" + mesh->getName() +
                               "' has no second UV channel for lightmaps; using its primary UVs.");
        }

        const std::vector<kVec3> &verts = mesh->getVerticesRef();
        const std::vector<kVec3> &normals = mesh->getNormalsRef();
        const std::vector<uint32_t> indices = mesh->getIndices();
        if (verts.empty() || indices.size() < 3 || sourceUVs.size() != verts.size())
        {
            warnings.push_back("Mesh '" + mesh->getName() +
                               "' has inconsistent geometry/UV data; skipped for lightmapping.");
            return false;
        }

        float minU = 1e30f, minV = 1e30f, maxU = -1e30f, maxV = -1e30f;
        for (const kVec2 &uv : sourceUVs)
        {
            minU = std::min(minU, uv.x);
            maxU = std::max(maxU, uv.x);
            minV = std::min(minV, uv.y);
            maxV = std::max(maxV, uv.y);
        }
        if (maxU - minU < 1e-6f || maxV - minV < 1e-6f)
        {
            warnings.push_back("Mesh '" + mesh->getName() +
                               "' has degenerate lightmap UVs; skipped for lightmapping.");
            return false;
        }

        const float margin = std::max(2.0f / (float)resolution, 0.002f);
        out.uvScale = kVec2((1.0f - 2.0f * margin) / (maxU - minU),
                            (1.0f - 2.0f * margin) / (maxV - minV));
        out.uvOffset = kVec2(margin - minU * out.uvScale.x,
                             margin - minV * out.uvScale.y);
        out.usePrimaryUV = !hasSecond;

        const kMat4 model = mesh->getModelMatrixWorld();
        const kMat3 normalMat = glm::transpose(glm::inverse(glm::mat3(model)));
        out.worldPositions.resize(verts.size());
        out.worldNormals.resize(verts.size());
        for (size_t i = 0; i < verts.size(); ++i)
        {
            out.worldPositions[i] = kVec3(model * kVec4(verts[i], 1.0f));
            if (i < normals.size() && glm::dot(normals[i], normals[i]) > 1e-10f)
                out.worldNormals[i] = glm::normalize(normalMat * normals[i]);
            else
                out.worldNormals[i] = kVec3(0.0f);
        }
        out.indices = indices;
        out.targetUVs.resize(sourceUVs.size());
        for (size_t i = 0; i < sourceUVs.size(); ++i)
            out.targetUVs[i] = kVec2(sourceUVs[i].x * out.uvScale.x + out.uvOffset.x,
                                     sourceUVs[i].y * out.uvScale.y + out.uvOffset.y);
        return true;
    }

    bool bakeLightmap(const SceneBakeData &data, const LightingBakeSettings &settings,
                      kMesh *mesh, int meshIndex, const fs::path &projectPath,
                      BakedLightmapInfo &info, std::vector<std::string> &warnings)
    {
        const int resolution = std::clamp(settings.lightmapResolution, 16, 2048);
        ReceiverData rec;
        if (!prepareReceiver(mesh, resolution, rec, warnings))
            return false;

        const int w = resolution;
        const int h = resolution;
        std::vector<int> texelTri((size_t)w * h, -1);
        std::vector<float> texelU((size_t)w * h, 0.0f);
        std::vector<float> texelV((size_t)w * h, 0.0f);
        bool anyCovered = false;

        for (size_t t = 0; t + 2 < rec.indices.size(); t += 3)
        {
            const uint32_t i0 = rec.indices[t];
            const uint32_t i1 = rec.indices[t + 1];
            const uint32_t i2 = rec.indices[t + 2];
            if (i0 >= rec.worldPositions.size() || i1 >= rec.worldPositions.size() ||
                i2 >= rec.worldPositions.size())
                continue;

            const kVec2 uv0 = rec.targetUVs[i0];
            const kVec2 uv1 = rec.targetUVs[i1];
            const kVec2 uv2 = rec.targetUVs[i2];

            const float area = (uv1.x - uv0.x) * (uv2.y - uv0.y) -
                               (uv1.y - uv0.y) * (uv2.x - uv0.x);
            if (std::fabs(area) < 1e-12f)
                continue;

            // Barycentric weights for P in (u,v):
            // w0 = ((v1-v2)x(P-v2) + (u2-u1)(P.y-v2.y)) / area
            const float invArea = 1.0f / area;
            const float minX = std::min({uv0.x, uv1.x, uv2.x});
            const float maxX = std::max({uv0.x, uv1.x, uv2.x});
            const float minY = std::min({uv0.y, uv1.y, uv2.y});
            const float maxY = std::max({uv0.y, uv1.y, uv2.y});
            int x0 = std::max(0, (int)std::floor(minX * w) - 1);
            int x1 = std::min(w - 1, (int)std::ceil(maxX * w) + 1);
            int y0 = std::max(0, (int)std::floor(minY * h) - 1);
            int y1 = std::min(h - 1, (int)std::ceil(maxY * h) + 1);
            if (x0 > x1 || y0 > y1)
                continue;

            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const float pu = ((float)x + 0.5f) / (float)w;
                    const float pv = ((float)y + 0.5f) / (float)h;
                    const float w0 = ((uv1.y - uv2.y) * (pu - uv2.x) +
                                      (uv2.x - uv1.x) * (pv - uv2.y)) * invArea;
                    const float w1 = ((uv2.y - uv0.y) * (pu - uv2.x) +
                                      (uv0.x - uv2.x) * (pv - uv2.y)) * invArea;
                    const float w2 = 1.0f - w0 - w1;
                    if (w0 < -0.0001f || w1 < -0.0001f || w2 < -0.0001f)
                        continue;

                    const size_t idx = (size_t)y * w + x;
                    const float sum = w0 + w1 + w2;
                    texelTri[idx] = (int)t;
                    texelU[idx] = w1 / std::max(sum, 1e-8f);
                    texelV[idx] = w2 / std::max(sum, 1e-8f);
                    anyCovered = true;
                }
            }
        }

        if (!anyCovered)
        {
            warnings.push_back("Mesh '" + mesh->getName() +
                               "': lightmap UVs did not cover any texels; skipped.");
            return false;
        }

        std::vector<kVec3> directValues((size_t)w * h, kVec3(0.0f));
        std::vector<kVec3> indirectValues((size_t)w * h, kVec3(0.0f));
        const int indirectHits = std::max(0, settings.lightBounces - 1);
        const int samples = std::max(1, settings.lightmapSamples);

        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                const size_t idx = (size_t)y * w + x;
                const int triStart = texelTri[idx];
                if (triStart < 0)
                    continue;

                const uint32_t i0 = rec.indices[triStart];
                const uint32_t i1 = rec.indices[triStart + 1];
                const uint32_t i2 = rec.indices[triStart + 2];
                const float b1 = texelU[idx];
                const float b2 = texelV[idx];
                const float b0 = 1.0f - b1 - b2;
                const kVec3 position = rec.worldPositions[i0] * b0 +
                                       rec.worldPositions[i1] * b1 +
                                       rec.worldPositions[i2] * b2;
                kVec3 normal = rec.worldNormals[i0] * b0 +
                               rec.worldNormals[i1] * b1 +
                               rec.worldNormals[i2] * b2;
                if (glm::dot(normal, normal) < 1e-10f)
                {
                    normal = glm::normalize(glm::cross(rec.worldPositions[i1] - rec.worldPositions[i0],
                                                       rec.worldPositions[i2] - rec.worldPositions[i0]));
                }
                else
                    normal = glm::normalize(normal);

                directValues[idx] = directLighting(data, position, normal);
                if (indirectHits > 0)
                {
                    BakeRng rng(hashSeed((uint32_t)meshIndex, (uint32_t)x,
                                         (uint32_t)y));
                    kVec3 indirect(0.0f);
                    for (int s = 0; s < samples; ++s)
                    {
                        const kVec3 dir = cosineHemisphere(normal, rng);
                        indirect += traceRadiancePath(data, position + normal * kRayBias,
                                                      dir, indirectHits, false,
                                                      kVec3(0.0f), rng);
                    }
                    indirectValues[idx] = indirect / (float)samples;
                }
            }
        }

        // Dilate covered texels into the margin so bilinear filtering doesn't
        // pull black into the UV islands. Direct and indirect follow the same
        // coverage schedule.
        std::vector<uint8_t> filled((size_t)w * h, 0);
        for (size_t i = 0; i < texelTri.size(); ++i)
            filled[i] = (texelTri[i] >= 0) ? 1 : 0;
        for (int pass = 0; pass < 4; ++pass)
        {
            std::vector<uint8_t> next = filled;
            for (int y = 1; y < h - 1; ++y)
            {
                for (int x = 1; x < w - 1; ++x)
                {
                    const size_t idx = (size_t)y * w + x;
                    if (filled[idx])
                        continue;
                    kVec3 directSum(0.0f);
                    kVec3 indirectSum(0.0f);
                    int count = 0;
                    for (int oy = -1; oy <= 1; ++oy)
                    {
                        for (int ox = -1; ox <= 1; ++ox)
                        {
                            if (ox == 0 && oy == 0)
                                continue;
                            const size_t n = (size_t)(y + oy) * w + (x + ox);
                            if (filled[n])
                            {
                                directSum += directValues[n];
                                indirectSum += indirectValues[n];
                                ++count;
                            }
                        }
                    }
                    if (count > 0)
                    {
                        directValues[idx] = directSum / (float)count;
                        indirectValues[idx] = indirectSum / (float)count;
                        next[idx] = 1;
                    }
                }
            }
            filled.swap(next);
        }

        // Indirect light is low-frequency and noisy with a handful of paths.
        // Blur only that component (preserving the deterministic direct light)
        // and ignore unfilled texels so UV islands do not bleed into each other.
        for (int pass = 0; pass < 3; ++pass)
        {
            std::vector<kVec3> blurred = indirectValues;
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                {
                    const size_t idx = (size_t)y * w + x;
                    if (!filled[idx])
                        continue;
                    kVec3 sum(0.0f);
                    float weightSum = 0.0f;
                    for (int oy = -1; oy <= 1; ++oy)
                    {
                        for (int ox = -1; ox <= 1; ++ox)
                        {
                            const int nx = x + ox;
                            const int ny = y + oy;
                            if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                                continue;
                            const size_t n = (size_t)ny * w + nx;
                            if (!filled[n])
                                continue;
                            const float weight = (ox == 0 && oy == 0) ? 4.0f
                                               : ((ox == 0 || oy == 0) ? 2.0f : 1.0f);
                            sum += indirectValues[n] * weight;
                            weightSum += weight;
                        }
                    }
                    if (weightSum > 0.0f)
                        blurred[idx] = sum / weightSum;
                }
            }
            indirectValues.swap(blurred);
        }

        std::vector<kVec3> light((size_t)w * h, kVec3(0.0f));
        float maxChannel = 0.0f;
        for (size_t i = 0; i < light.size(); ++i)
        {
            light[i] = directValues[i] + indirectValues[i];
            maxChannel = std::max(maxChannel, std::max(light[i].r,
                                  std::max(light[i].g, light[i].b)));
        }

        const float scale = (maxChannel > 1e-6f) ? maxChannel : 1.0f;
        std::vector<uint8_t> pixels((size_t)w * h * 4);
        for (size_t i = 0; i < light.size(); ++i)
        {
            const kVec3 c = light[i] / scale;
            pixels[i * 4 + 0] = (uint8_t)std::lround(srgbEncode(c.r) * 255.0f);
            pixels[i * 4 + 1] = (uint8_t)std::lround(srgbEncode(c.g) * 255.0f);
            pixels[i * 4 + 2] = (uint8_t)std::lround(srgbEncode(c.b) * 255.0f);
            pixels[i * 4 + 3] = 255;
        }

        const fs::path dir = projectPath / "Library" / "Lighting" / "Lightmaps";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const kString file = "Library/Lighting/Lightmaps/" +
                             hashToHex(fnv1a64(rec.key)) + ".png";
        const fs::path absFile = projectPath / fs::path(file);
        if (!stbi_write_png(absFile.string().c_str(), w, h, 4,
                            pixels.data(), w * 4))
        {
            warnings.push_back("Failed to write lightmap '" + absFile.string() + "'.");
            return false;
        }

        mesh->setLightmapFile(file);
        mesh->setLightmapScale(scale);
        mesh->setLightmapUVTransform(rec.uvScale, rec.uvOffset);
        mesh->setLightmapUsePrimaryUV(rec.usePrimaryUV);

        info.mesh = mesh;
        info.key = rec.key;
        info.relativeFile = file;
        info.width = w;
        info.height = h;
        info.scale = scale;
        return true;
    }

    void bakeLightProbes(const SceneBakeData &data, const LightingBakeSettings &settings,
                         const kVec3 &skyColor,
                         bool includeSkyInProbes, LightingBakeResult &result)
    {
        const int samples = std::max(1, settings.lightProbeSamples);
        const int bounces = std::max(0, settings.lightBounces - 1);
        for (size_t pi = 0; pi < data.lightProbes.size(); ++pi)
        {
            kLightProbe *probe = data.lightProbes[pi];
            const kVec3 pos = probe->getGlobalPosition();
            BakeRng rng(hashSeed(0x4c50524fu, (uint32_t)pi, 0));
            kVec3 total(0.0f);
            for (int s = 0; s < samples; ++s)
            {
                const kVec3 dir = uniformSphere(rng);
                total += traceRadiancePath(data, pos, dir, bounces,
                                           includeSkyInProbes, skyColor, rng);
            }
            const kVec3 irradiance = total / (float)samples;
            probe->setBakedIrradiance(irradiance);
            probe->setBaked(true);
            result.lightProbes.push_back({probe, irradiance});
        }
    }

    void bakeReflectionProbes(const SceneBakeData &data, const LightingBakeSettings &settings,
                              const fs::path &projectPath, const kVec3 &skyColor,
                              LightingBakeResult &result)
    {
        const int size = std::clamp(settings.reflectionProbeResolution, 8, 256);
        const int samples = std::max(1, settings.reflectionProbeSamples);
        const int bounces = std::max(1, settings.lightBounces);
        const fs::path dir = projectPath / "Library" / "Lighting" / "Probes";
        std::error_code ec;
        fs::create_directories(dir, ec);

        for (size_t pi = 0; pi < data.reflectionProbes.size(); ++pi)
        {
            kReflectionProbe *probe = data.reflectionProbes[pi];
            const kVec3 pos = probe->getGlobalPosition();
            const kString base = "Library/Lighting/Probes/" +
                                 (probe->getUuid().empty() ? ("probe_" + std::to_string(pi))
                                                           : probe->getUuid());
            for (int face = 0; face < 6; ++face)
            {
                std::vector<uint8_t> pixels((size_t)size * size * 3);
                for (int y = 0; y < size; ++y)
                {
                    for (int x = 0; x < size; ++x)
                    {
                        BakeRng rng(hashSeed(0x5245464cu + (uint32_t)face,
                                             (uint32_t)(x + y * size), (uint32_t)pi));
                        kVec3 total(0.0f);
                        for (int s = 0; s < samples; ++s)
                        {
                            const float u = 2.0f * (((float)x + rng.next()) / (float)size) - 1.0f;
                            const float v = 1.0f - 2.0f * (((float)y + rng.next()) / (float)size);
                            const kVec3 dir = cubeDirection(face, u, v);
                            total += traceRadiancePath(data, pos, dir, bounces,
                                                       true, skyColor, rng);
                        }
                        const kVec3 c = total / (float)samples;
                        const size_t o = ((size_t)y * size + x) * 3;
                        pixels[o + 0] = (uint8_t)std::lround(srgbEncode(c.r) * 255.0f);
                        pixels[o + 1] = (uint8_t)std::lround(srgbEncode(c.g) * 255.0f);
                        pixels[o + 2] = (uint8_t)std::lround(srgbEncode(c.b) * 255.0f);
                    }
                }

                const std::string faceFile = base + kFaceSuffix[face] + ".png";
                const fs::path absFile = projectPath / fs::path(faceFile);
                if (!stbi_write_png(absFile.string().c_str(), size, size, 3,
                                    pixels.data(), size * 3))
                {
                    result.warnings.push_back("Failed to write reflection probe face '" +
                                              absFile.string() + "'.");
                }
            }
            probe->setCubemapBasePath(base);
            result.reflectionProbes.push_back({probe, base, size});
        }
    }
}

void assignLightingCacheKeys(kScene *scene)
{
    if (scene == nullptr || scene->getRootNode() == nullptr)
        return;

    const std::vector<kObject *> roots = scene->getRootNode()->getChildren();
    for (kObject *root : roots)
    {
        if (root == nullptr)
            continue;
        kString rootUuid = root->getUuid();
        if (rootUuid.empty())
            rootUuid = root->getName();
        assignKeysRecursive(root, rootUuid, "");
    }
}

LightingBakeResult bakeStaticLighting(kScene *scene,
                                      const std::filesystem::path &projectPath,
                                      const LightingBakeSettings &settings)
{
    LightingBakeResult result;
    if (scene == nullptr || scene->getRootNode() == nullptr)
    {
        result.warnings.push_back("No active scene to bake.");
        return result;
    }

    assignLightingCacheKeys(scene);

    SceneBakeData data;
    collectSceneBakeData(scene->getRootNode(), true, false, data);
    markBakeGeometry(scene->getRootNode());
    data.bvh.build();

    // A bright sky approximation for reflection probes (and light probes when
    // the scene has no skybox IBL). The engine's runtime skybox IBL is kept
    // independently for regular shading.
    kVec3 skyColor = scene->getAmbientLightColor() * 2.0f + kVec3(0.25f, 0.30f, 0.38f);
    if (scene->getSkyboxMaterial() == nullptr)
        skyColor = scene->getAmbientLightColor();
    const bool includeSkyInProbes = !scene->getSkyboxAmbientEnabled();

    if (settings.bakeLightmaps)
    {
        for (size_t i = 0; i < data.receivers.size(); ++i)
        {
            kMesh *mesh = data.receivers[i];
            BakedLightmapInfo info;
            if (bakeLightmap(data, settings, mesh, (int)i, projectPath, info, result.warnings))
                result.lightmaps.push_back(std::move(info));
            else
                ++result.skippedMeshes;
        }
    }

    if (settings.bakeLightProbes)
        bakeLightProbes(data, settings, skyColor, includeSkyInProbes, result);
    if (settings.bakeReflectionProbes)
        bakeReflectionProbes(data, settings, projectPath, skyColor, result);

    result.success = true;
    return result;
}
