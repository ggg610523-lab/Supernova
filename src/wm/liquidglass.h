// Per-surface configuration for the liquid glass shader, mirroring the web
// LiquidGlass library's GlassConfig (liquidglass/src/defaults.ts) exactly.
#pragma once

namespace wm {

struct LiquidGlassParams {
    float blurAmount = 0.0f;
    float refraction = 0.69f;
    float chromAberration = 0.05f;
    float edgeHighlight = 0.05f;
    float specular = 0.0f;
    float fresnel = 1.0f;
    float distortion = 0.0f;
    float cornerRadius = 65.0f;
    float zRadius = 40.0f;
    float opacity = 1.0f;
    float saturation = 0.0f;
    float tintStrength = 0.0f;
    float brightness = 0.0f;
    float shadowOpacity = 0.30f;
    float shadowSpread = 10.0f;
    float shadowOffsetY = 1.0f;
    bool floating = false;
    bool button = false;
    float bevelMode = 0.0f;

    // Button-mode interaction state, from the same hover/press rules as the
    // web renderer's LiquidGlass._getConfig().
    bool hovered = false;
    bool pressed = false;
};

// User-tunable subset exposed by Settings. These are the shader parameters
// documented for the web renderer; the per-surface geometry (corner radius,
// floating, button, bevel mode) stays with each call site.
struct GlassSettings {
    float blur = 0.30f;
    float refraction = 0.69f;
    float chromAberration = 0.05f;
    float edgeHighlight = 0.05f;
    float specular = 0.0f;
    float fresnel = 1.0f;
    float zRadius = 40.0f;
    float brightness = 0.0f;
    float saturation = 0.0f;
    float shadowOpacity = 0.0f;
};

}  // namespace wm
