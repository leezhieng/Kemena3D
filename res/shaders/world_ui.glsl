#version 330 core

// World-space GUI panel (texture rendered by the 2D ImGui GUI runtime).
// The mesh is a unit quad in local XY; object scale positions/sizes the plane.
uniform mat4 viewProjection;
uniform mat4 modelMatrix;

layout(location = 0) in vec3 vertexPosition;

out vec2 v_uv;

void main()
{
    // UI textures are rendered by ImGui into the FBO top-down; framebuffer
    // v=1 is the top edge, which matches local +Y on the panel.
    v_uv = vec2(vertexPosition.x + 0.5, vertexPosition.y + 0.5);
    gl_Position = viewProjection * modelMatrix * vec4(vertexPosition, 1.0);
}

// --- FRAGMENT ---
#version 330 core

uniform sampler2D albedoMap;
uniform vec2 albedoSize;

in vec2 v_uv;
out vec4 fragColor;

void main()
{
    // FBO colour textures default to GL_REPEAT; inset by half a texel so the
    // linear filter never blends the opposite edge into the panel.
    vec2 halfTexel = 0.5 / max(albedoSize, vec2(1.0));
    vec2 uv = clamp(v_uv, halfTexel, 1.0 - halfTexel);
    // The RTT already holds premultiplied GUI colour; the renderer blends it
    // with ONE / ONE_MINUS_SRC_ALPHA.
    fragColor = texture(albedoMap, uv);
}
