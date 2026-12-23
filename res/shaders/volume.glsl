#version 330 core

layout(location = 0) in vec3 vertexPosition;

uniform mat4 modelMatrix;
uniform mat4 viewMatrix;
uniform mat4 projectionMatrix;

out vec3 vObjPos;

void main()
{
    vObjPos = vertexPosition;
    gl_Position = projectionMatrix * viewMatrix * modelMatrix * vec4(vertexPosition, 1.0);
}

// --- FRAGMENT ---
#version 330 core

in vec3 vObjPos;
out vec4 fragColor;

uniform vec3 viewPos;
uniform mat4 inverseModelMatrix;
uniform vec3 volumeBoundsMin;
uniform vec3 volumeBoundsMax;

// @var sampler3D volumeData        MRI Volume
// @var float     density           Density
// @var int       steps             Ray Steps
// @var float     threshold         Threshold
// @var float     windowMin         Window Min
// @var float     windowMax         Window Max
// @var float     brightness        Brightness
// @var vec3      tint              Tint
uniform sampler3D volumeData;
uniform float density;
uniform int   steps;
uniform float threshold;
uniform float windowMin;
uniform float windowMax;
uniform float brightness;
uniform vec3  tint;

// Ray/box intersection in object space. This shader is applied to a mesh
// (normally a cube) that bounds the MRI volume; the mesh's local AABB defines
// the sampling box, so scale/rotate the object to place the scan.
void main()
{
    vec3 ro = (inverseModelMatrix * vec4(viewPos, 1.0)).xyz;
    vec3 rd = normalize(vObjPos - ro);

    vec3 invRd = 1.0 / (rd + vec3(1e-6));
    vec3 t0 = (volumeBoundsMin - ro) * invRd;
    vec3 t1 = (volumeBoundsMax - ro) * invRd;
    vec3 tSmall = min(t0, t1);
    vec3 tBig = max(t0, t1);
    float tNear = max(max(tSmall.x, tSmall.y), tSmall.z);
    float tFar = min(min(tBig.x, tBig.y), tBig.z);
    tNear = max(tNear, 0.0);
    if (tFar <= tNear)
        discard;

    int n = clamp(steps, 16, 256);
    if (steps <= 0)
        n = 128;
    float dt = (tFar - tNear) / float(n);
    vec3 size = max(volumeBoundsMax - volumeBoundsMin, vec3(1e-5));
    float invDensity = 1.0 / max(windowMax - windowMin, 1e-4);

    vec4 acc = vec4(0.0);
    for (int i = 0; i < 256; ++i)
    {
        if (i >= n)
            break;
        vec3 p = ro + rd * (tNear + (float(i) + 0.5) * dt);
        vec3 tc = (p - volumeBoundsMin) / size;
        float v = texture(volumeData, tc).r; // 8-bit NIfTI window is 0..1
        float w = clamp((v - windowMin) * invDensity, 0.0, 1.0);
        w = max(w - threshold, 0.0) / max(1.0 - threshold, 1e-3);
        if (w <= 0.0)
            continue;

        float a = 1.0 - exp(-max(density, 0.0) * w * max(dt, 0.0));
        a = clamp(a, 0.0, 0.95);
        vec3 c = tint * (w * max(brightness, 0.0));
        acc.rgb += (1.0 - acc.a) * c * a;
        acc.a   += (1.0 - acc.a) * a;
        if (acc.a > 0.995)
            break;
    }

    if (acc.a <= 0.0001)
        discard;
    // Straight-alpha output because the renderer uses SRC_ALPHA/ONE_MINUS_SRC_ALPHA.
    fragColor = vec4(acc.rgb / acc.a, acc.a);
}
