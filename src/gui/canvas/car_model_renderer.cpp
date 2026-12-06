#include "car_model_renderer.h"
#include "car_paint_geometry.h"

#include "material_hashes.h"
#include "model_material.h"
#include "paint_database.h"
#include "positional_paint.h"
#include "region_fill.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QHash>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLFunctions>
#include <QScopedValueRollback>
#include <QThread>
#include <QtMath>

#include <clipper2/clipper.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <future>
#include <limits>
#include <optional>
#include <utility>

namespace gui {
namespace {

constexpr double kUnwrapPathScale = 1024.0;
constexpr int kBaseVertexComponents = 8;
constexpr int kMaterialVertexComponents = 30;
using UnwrapCoveragePaths = std::array<Clipper2Lib::Paths64, fls::kLiverySideCount>;

struct UnwrapTimings {
    double projection = 0.0;
    double coverage = 0.0;
    double geometry = 0.0;
    double clipping = 0.0;
    double curves = 0.0;
    double wireframe = 0.0;
};

thread_local UnwrapTimings *unwrapTimings = nullptr;

void configureTextureAnisotropy(QOpenGLContext *context) {
    constexpr GLenum kMaximumAnisotropy = 34047;
    constexpr GLenum kTextureAnisotropy = 34046;
    constexpr float kPreferredAnisotropy = 16.0f;
    auto *functions = context->functions();
    GLfloat maximum = 1.0f;

    if (!context->hasExtension(QByteArrayLiteral("GL_EXT_texture_filter_anisotropic"))) return;
    functions->glGetFloatv(kMaximumAnisotropy, &maximum);
    functions->glTexParameterf(GL_TEXTURE_2D, kTextureAnisotropy, std::min(maximum, kPreferredAnisotropy));
}

class UnwrapStageTimer {
public:
    explicit UnwrapStageTimer(double UnwrapTimings::*field)
        : value_(unwrapTimings != nullptr ? &(unwrapTimings->*field) : nullptr) {
        if (value_ != nullptr) {
            timer_.start();
        }
    }

    ~UnwrapStageTimer() {
        if (value_ != nullptr) {
            *value_ += timer_.nsecsElapsed() / 1000000.0;
        }
    }

private:
    QElapsedTimer timer_;
    double *value_ = nullptr;
};

template<typename BufferSet>
void uploadCarMeshGeometry(BufferSet &buffers, QOpenGLShaderProgram &program,
                           const std::vector<float> &vertices,
                           const std::vector<quint32> &indices, bool materialUv) {
    const int stride = (materialUv ? kMaterialVertexComponents : kBaseVertexComponents) * sizeof(float);

    buffers.vao.create();
    buffers.vao.bind();
    buffers.vbo.create();
    buffers.vbo.bind();
    buffers.vbo.allocate(vertices.data(), static_cast<int>(vertices.size() * sizeof(float)));
    buffers.ibo.create();
    buffers.ibo.bind();
    buffers.ibo.allocate(indices.data(), static_cast<int>(indices.size() * sizeof(quint32)));
    program.enableAttributeArray(0);
    program.setAttributeBuffer(0, GL_FLOAT, 0, 3, stride);
    program.enableAttributeArray(1);
    program.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 3, stride);
    program.enableAttributeArray(2);
    program.setAttributeBuffer(2, GL_FLOAT, 6 * sizeof(float), 2, stride);
    if (materialUv) {
        program.enableAttributeArray(3);
        program.setAttributeBuffer(3, GL_FLOAT, 8 * sizeof(float), 2, stride);
        program.enableAttributeArray(4);
        program.setAttributeBuffer(4, GL_FLOAT, 10 * sizeof(float), 4, stride);
        program.enableAttributeArray(6);
        program.setAttributeBuffer(6, GL_FLOAT, 14 * sizeof(float), 4, stride);
        program.enableAttributeArray(7);
        program.setAttributeBuffer(7, GL_FLOAT, 18 * sizeof(float), 4, stride);
        program.enableAttributeArray(8);
        program.setAttributeBuffer(8, GL_FLOAT, 22 * sizeof(float), 4, stride);
        program.enableAttributeArray(9);
        program.setAttributeBuffer(9, GL_FLOAT, 26 * sizeof(float), 4, stride);
    }
    buffers.vao.release();
    buffers.vbo.release();
    buffers.ibo.release();
}

constexpr char kVertexShader[] = R"(#version 330 core
layout(location = 0) in vec3 in_position;
layout(location = 1) in vec3 in_normal;
layout(location = 2) in vec2 in_uv;
layout(location = 3) in vec2 in_material_uv;
layout(location = 4) in vec4 in_finish_uv;
layout(location = 6) in vec4 in_finish_tangent;
layout(location = 7) in vec4 in_normal_alpha_uv;
layout(location = 8) in vec4 in_emission_uv;
layout(location = 9) in vec4 in_glass_tint_surface_uv;

uniform mat4 mvp;
uniform mat4 model;

out vec3 v_normal;
out vec3 v_world;
out vec2 v_uv;
out vec2 v_material_uv;
out vec4 v_finish_uv;
out vec4 v_finish_tangent;
out vec4 v_normal_alpha_uv;
out vec4 v_emission_uv;
out vec4 v_glass_tint_surface_uv;

void main()
{
    vec4 world = model * vec4(in_position, 1.0);
    gl_Position = mvp * vec4(in_position, 1.0);
    v_normal = mat3(model) * in_normal;
    v_world = world.xyz;
    v_uv = in_uv;
    v_material_uv = in_material_uv;
    v_finish_uv = in_finish_uv;
    v_finish_tangent = vec4(mat3(model) * in_finish_tangent.xyz, in_finish_tangent.w);
    v_normal_alpha_uv = in_normal_alpha_uv;
    v_emission_uv = in_emission_uv;
    v_glass_tint_surface_uv = in_glass_tint_surface_uv;
}
)";

constexpr char kFragmentShader[] = R"(#version 330 core
in vec3 v_normal;
in vec3 v_world;
in vec2 v_uv;
in vec2 v_material_uv;
in vec4 v_finish_uv;
in vec4 v_finish_tangent;
in vec4 v_normal_alpha_uv;
in vec4 v_emission_uv;
in vec4 v_glass_tint_surface_uv;

uniform sampler2D livery_tex;
uniform sampler2DArray side_masks;
uniform vec3 base_paint;
uniform vec3 secondary_paint;
uniform float secondary_mix;
uniform float material_gloss;
uniform float material_metallic;
uniform vec3 material_emissive;
uniform vec3 eye_position;
uniform bool use_livery_projection;
uniform bool has_livery_texture;
uniform int use_direct_uv;
uniform vec2 direct_uv_scale;
uniform int side_count;
uniform vec4 side_axis[11];
uniform vec2 side_emin[11];
uniform vec2 side_emax[11];
uniform vec4 side_region[11];
uniform bool packed_paint_layout;
uniform vec4 side_paint_region[11];
uniform vec3 side_facing[11];
uniform int debug_mode;
uniform int wireframe_overlay;
uniform int allowed_sides;
uniform float material_alpha;
uniform int glass_surface;
uniform vec4 glass_opacity_blend;
uniform sampler2D glass_tint_texture;
uniform int glass_tint_mode;
uniform float glass_tint_multiplier;
uniform float native_normal_intensity;
uniform int tinted_emission;
uniform sampler2D native_diffuse;
uniform sampler2D native_alpha;
uniform sampler2D native_normal;
uniform sampler2D native_surface;
uniform float native_roughness_shift;
uniform sampler2D native_gloss;
uniform vec2 native_gloss_range;
uniform int native_metal_blend_mode;
uniform int native_metal_blend_opacity;
uniform int normal_alpha_cutout;
uniform vec3 native_unmasked_reflectance;
uniform vec3 native_masked_reflectance;
uniform vec4 native_outer_metal_surface;
uniform int native_reflectance_mask;
uniform int native_occlusion_channels;
uniform sampler2D tire_height;
uniform int tire_height_channel;
uniform sampler2D native_emissive;
uniform sampler2D native_emissive_mask;
uniform int has_native_diffuse;
uniform int native_diffuse_alpha;
uniform int native_opacity_mode;
uniform int has_native_alpha;
uniform int has_native_normal;
uniform int has_native_surface;
uniform int has_native_gloss;
uniform int has_native_emissive;
uniform int has_native_emissive_mask;
uniform sampler2D finish_pattern;
uniform sampler2D finish_normal;
uniform sampler2D finish_surface;
uniform int has_finish_pattern;
uniform int has_finish_normal;
uniform int has_finish_surface;
uniform int finish_self_colored;
uniform vec2 finish_pattern_amount;
uniform float finish_roughness_shift;
uniform int finish_metal_mask_mode;
uniform vec2 finish_gloss_range;
uniform vec3 finish_alternate_color;
uniform vec4 finish_specular_reflectance;
uniform int finish_reflectance_from_normal_alpha;
uniform ivec3 finish_uv_channels;
uniform vec4 finish_pattern_uv;
uniform vec4 finish_normal_uv;
uniform vec4 finish_surface_uv;
uniform float finish_anisotropy;
uniform float finish_normal_intensity;
uniform sampler2D weave_mask;
uniform int has_weave_mask;
uniform int native_weave_mode;
uniform vec3 weave_color_tint_a;
uniform vec3 weave_color_tint_b;
uniform float finish_flake;
uniform float clear_coat_roughness;
uniform float clear_coat_intensity;

out vec4 out_color;

const vec3 DEBUG_FRONT_COLOR = vec3(1.0, 0.2, 0.2);
const vec3 DEBUG_BACK_COLOR = vec3(0.2, 1.0, 0.2);
const vec3 DEBUG_TOP_COLOR = vec3(0.3, 0.5, 1.0);
const vec3 DEBUG_LEFT_COLOR = vec3(1.0, 1.0, 0.2);
const vec3 DEBUG_RIGHT_COLOR = vec3(1.0, 0.3, 1.0);
const vec3 DEBUG_SPOILER_COLOR = vec3(0.2, 1.0, 1.0);
const vec3 DEBUG_FRONT_GLASS_COLOR = vec3(1.0, 0.5, 0.2);
const vec3 DEBUG_BACK_GLASS_COLOR = vec3(0.5, 1.0, 0.5);
const vec3 DEBUG_TOP_GLASS_COLOR = vec3(0.5, 0.8, 1.0);
const vec3 DEBUG_LEFT_GLASS_COLOR = vec3(1.0, 0.9, 0.4);
const vec3 DEBUG_RIGHT_GLASS_COLOR = vec3(1.0, 0.5, 1.0);
const vec3 ENVIRONMENT_LOW_COLOR = vec3(0.025, 0.028, 0.035);
const vec3 ENVIRONMENT_HIGH_COLOR = vec3(0.58, 0.64, 0.72);

const float PI = 3.14159265359;

float distributionGGX(vec3 N, vec3 H, float roughness)
{
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH * NdotH;
    float denom = NdotH2 * (a2 - 1.0) + 1.0;
    return a2 / (PI * denom * denom);
}

float geometrySchlickGGX(float NdotV, float roughness)
{
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NdotV / (NdotV * (1.0 - k) + k);
}

float geometrySmith(vec3 N, vec3 V, vec3 L, float roughness)
{
    float NdotV = max(dot(N, V), 0.0);
    float NdotL = max(dot(N, L), 0.0);
    return geometrySchlickGGX(NdotV, roughness) * geometrySchlickGGX(NdotL, roughness);
}

vec2 anisotropicAxes(float roughness, float strength)
{
    float aspect = sqrt(1.0 - 0.9 * strength);
    float alpha = roughness * roughness;
    return max(vec2(alpha / aspect, alpha * aspect), vec2(0.0016));
}

float distributionAnisotropic(vec3 N, vec3 T, vec3 B, vec3 H, vec2 axes)
{
    vec3 projected = vec3(dot(T, H) / axes.x, dot(B, H) / axes.y, max(dot(N, H), 0.0));
    float denominator = dot(projected, projected);
    return 1.0 / max(PI * axes.x * axes.y * denominator * denominator, 0.000001);
}

float anisotropicLambda(vec3 N, vec3 T, vec3 B, vec3 direction, vec2 axes)
{
    vec2 projected = vec2(dot(T, direction), dot(B, direction)) * axes;
    float normal = max(dot(N, direction), 0.0001);
    return (sqrt(1.0 + dot(projected, projected) / (normal * normal)) - 1.0) * 0.5;
}

vec3 fresnelSchlick(float cosTheta, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 fresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness)
{
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 sideColor(int s)
{
    if (s == 0) return DEBUG_FRONT_COLOR;
    if (s == 1) return DEBUG_BACK_COLOR;
    if (s == 2) return DEBUG_TOP_COLOR;
    if (s == 3) return DEBUG_LEFT_COLOR;
    if (s == 4) return DEBUG_RIGHT_COLOR;
    if (s == 5) return DEBUG_SPOILER_COLOR;
    if (s == 6) return DEBUG_FRONT_GLASS_COLOR;
    if (s == 7) return DEBUG_BACK_GLASS_COLOR;
    if (s == 8) return DEBUG_TOP_GLASS_COLOR;
    if (s == 9) return DEBUG_LEFT_GLASS_COLOR;
    return DEBUG_RIGHT_GLASS_COLOR;
}

float axisComponent(vec3 v, float axis)
{
    return axis < 0.5 ? v.x : (axis < 1.5 ? v.y : v.z);
}

vec2 canvasToUv(vec2 c)
{
    return vec2((c.x + 1024.0) / 2048.0, (512.0 - c.y) / 1024.0);
}

vec2 packedPaintUv(int side, vec2 sectionUv)
{
    if (side == 5 || side == 6 || side == 7) {
        sectionUv = sectionUv.yx;
    }
    vec4 region = side_paint_region[side];
    return vec2(mix(region.x, region.y, sectionUv.x), mix(region.z, region.w, sectionUv.y));
}

mat3 materialTangentFrame(vec3 normal, vec3 position, vec2 uv)
{
    vec3 dp1 = dFdx(position);
    vec3 dp2 = dFdy(position);
    vec2 duv1 = dFdx(uv);
    vec2 duv2 = dFdy(uv);
    vec3 dp2perp = cross(dp2, normal);
    vec3 dp1perp = cross(normal, dp1);
    vec3 tangent = dp2perp * duv1.x + dp1perp * duv2.x;
    vec3 bitangent = dp2perp * duv1.y + dp1perp * duv2.y;
    float lengthSquared = max(dot(tangent, tangent), dot(bitangent, bitangent));
    float scale = lengthSquared > 0.0 ? inversesqrt(lengthSquared) : 0.0;
    return mat3(tangent * scale, bitangent * scale, normal);
}

float nativeWeaveLiveryWeight(float opacity)
{
    if (native_weave_mode != 2) return 1.0;
    float mask = has_native_alpha == 1 ? texture(native_alpha, v_normal_alpha_uv.zw).r : 1.0;
    return clamp((opacity * mask - 0.5) * 100.0, 0.0, 1.0);
}

float cutoutOpacity(float coverage)
{
    return clamp((coverage - 0.30) * 2.5, 0.0, 1.0);
}

const int GLOSS_REFLECTANCE_MODE = 4;

vec2 mappedFinishUv(int channel, vec4 mapping, vec2 fallbackUv)
{
    vec2 uv = channel < 0 ? fallbackUv : channel == 0 ? v_finish_uv.xy : v_finish_uv.zw;
    vec2 centered = uv - vec2(mapping.w);
    float cosine = cos(mapping.z);
    float sine = sin(mapping.z);
    vec2 rotated = vec2(cosine * centered.x - sine * centered.y, sine * centered.x + cosine * centered.y);
    return (rotated + vec2(mapping.w)) * mapping.xy;
}

vec3 finishBaseColor(vec2 uv, vec3 paint)
{
    if (native_weave_mode != 0) {
        vec3 color = paint;
        if (has_weave_mask == 1) {
            float weave = texture(weave_mask, v_normal_alpha_uv.xy).r;
            color = mix(weave_color_tint_a, weave_color_tint_b, weave);
        }
        if (has_native_diffuse == 1) {
            vec4 decal = texture(native_diffuse, v_material_uv);
            color = mix(color, decal.rgb, nativeWeaveLiveryWeight(decal.a));
        }
        return color;
    }
    if (has_weave_mask == 1) {
        float weave = texture(weave_mask, mappedFinishUv(finish_uv_channels.x, finish_pattern_uv, uv)).r;
        return mix(weave_color_tint_a, weave_color_tint_b, weave);
    }
    if (has_finish_surface == 1 && (finish_metal_mask_mode & 2) != 0) {
        vec2 maskUv = mappedFinishUv(finish_uv_channels.z, finish_surface_uv, uv);
        paint = mix(paint, finish_alternate_color, texture(finish_surface, maskUv).r);
    }
    if (has_finish_pattern == 0) {
        return paint;
    }
    vec3 pattern = texture(finish_pattern, mappedFinishUv(finish_uv_channels.x, finish_pattern_uv, uv)).rgb
        * finish_pattern_amount.y;
    return mix(paint, finish_self_colored == 1 ? pattern : paint * pattern, finish_pattern_amount.x);
}

mat3 authoredTangentFrame(vec3 normal, vec3 position, vec2 uv, vec4 authored)
{
    vec3 tangent = authored.xyz - normal * dot(normal, authored.xyz);
    if (dot(tangent, tangent) < 0.000001) return materialTangentFrame(normal, position, uv);
    tangent = normalize(tangent);
    vec3 bitangent = normalize(cross(normal, tangent)) * (authored.w < 0.0 ? -1.0 : 1.0);
    return mat3(tangent, bitangent, normal);
}

mat3 finishTangentFrame(vec3 normal, vec2 uv, int channel, float rotation)
{
    return channel == 1 && rotation == 0.0
        ? authoredTangentFrame(normal, v_world, uv, v_finish_tangent)
        : materialTangentFrame(normal, v_world, uv);
}

vec3 mappedNormal(sampler2D normalTexture, vec2 uv, float intensity)
{
    vec3 mapped = texture(normalTexture, uv).xyz * 2.0 - 1.0;
    mapped.xy *= intensity;
    mapped.z = sqrt(max(1.0 - dot(mapped.xy, mapped.xy), 0.0));
    return normalize(mapped);
}

float tireHeight(vec2 uv, vec2 uvDx, vec2 uvDy)
{
    return textureGrad(tire_height, uv, uvDx, uvDy)[tire_height_channel];
}

vec2 tireParallaxRay(vec3 direction)
{
    const float strength = 0.03;
    return strength * direction.xy / max(direction.z, 0.25);
}

vec2 tireReliefUv(vec2 uv, mat3 frame, vec3 viewDir, vec3 lightDir, out float lightVisibility)
{
    const int layers = 16;
    vec2 uvDx = dFdx(uv);
    vec2 uvDy = dFdy(uv);
    vec2 viewRay = tireParallaxRay(transpose(frame) * viewDir);
    vec2 top = uv + 0.5 * viewRay;
    float previousGap = 1.0 - tireHeight(top, uvDx, uvDy);
    float depth = 0.0;
    for (int layer = 1; layer <= layers && previousGap > 0.0; ++layer) {
        depth = float(layer) / float(layers);
        float gap = 1.0 - depth - tireHeight(top - depth * viewRay, uvDx, uvDy);
        if (gap <= 0.0) {
            depth -= (-gap / (previousGap - gap)) / float(layers);
            break;
        }
        previousGap = gap;
    }
    vec2 hit = top - depth * viewRay;
    vec2 lightRay = tireParallaxRay(transpose(frame) * lightDir);
    float obstruction = 0.0;
    const int shadowSteps = 4;
    for (int stepIndex = 1; stepIndex <= shadowSteps; ++stepIndex) {
        float rise = depth * float(stepIndex) / float(shadowSteps);
        float blocker = tireHeight(hit + rise * lightRay, uvDx, uvDy);
        obstruction = max(obstruction, blocker - (1.0 - depth + rise));
    }
    lightVisibility = 1.0 - smoothstep(0.02, 0.25, obstruction);
    return hit;
}

// Procedural metal-flake sparkle: quantise world space into tiny cells, keep only the
// cells dense enough to hold a flake, and light each one when its (randomly offset)
// facing lines up with the highlight so the sparkle twinkles as the view moves.
float finishGlitter(vec3 worldPos, float facing)
{
    if (finish_flake <= 0.0) {
        return 0.0;
    }
    vec3 cell = floor(worldPos * 900.0);
    float rnd = fract(sin(dot(cell, vec3(12.9898, 78.233, 37.719))) * 43758.5453);
    float rnd2 = fract(rnd * 251.7);
    // Sparse: only a fraction of cells hold a flake, and each lights only very close to
    // the highlight so the result reads as occasional sparkle, not salt-and-pepper noise.
    float activeFlake = step(1.0 - 0.3 * finish_flake, rnd);
    float lit = smoothstep(0.92, 1.0, facing + (rnd2 - 0.5) * 0.05);
    return activeFlake * lit;
}
)"
R"(

void main()
{
    // Surfaces drawn double-sided are seen from behind as often as in front — a wheel barrel is
    // only ever viewed from inside — so light the side that is actually facing the eye.
    vec3 n = normalize(v_normal);
    if (!gl_FrontFacing) {
        n = -n;
    }
    vec2 materialUv = v_material_uv;
    vec2 normalUv = v_normal_alpha_uv.xy;
    bool usesModelFinishUv = any(greaterThanEqual(finish_uv_channels, ivec3(0)));
    vec3 viewDir = normalize(eye_position - v_world);
    vec3 l = normalize(vec3(0.4, 0.8, 0.6));
    float lightVisibility = 1.0;
    if (has_native_normal == 1 && !usesModelFinishUv) {
        mat3 frame = materialTangentFrame(n, v_world, normalUv);
        if (tire_height_channel >= 0) {
            normalUv = tireReliefUv(normalUv, frame, viewDir, l, lightVisibility);
            materialUv = normalUv;
        }
        n = normalize(frame * mappedNormal(native_normal, normalUv, native_normal_intensity));
    }
    float edge = pow(1.0 - max(dot(n, viewDir), 0.0), 2.0);
    vec3 surfacePaint = mix(base_paint, secondary_paint, secondary_mix * edge);
    float glassTint = glass_tint_mode != 0 ? texture(glass_tint_texture, v_glass_tint_surface_uv.xy).r : 1.0;
    if ((glass_tint_mode & 1) != 0) {
        surfacePaint *= mix(glass_tint_multiplier, 1.0, glassTint);
    }
    float outputAlpha = material_alpha;
    if (glass_opacity_blend.w == 1.0 && has_native_normal == 1) {
        vec2 lensSlope = abs(texture(native_normal, normalUv).rg * 2.0 - 1.0);
        float weight = max(lensSlope.x, lensSlope.y) * native_normal_intensity;
        float width = max(glass_opacity_blend.z - glass_opacity_blend.y, 0.000001);
        outputAlpha = mix(outputAlpha, glass_opacity_blend.x,
                          clamp((weight - glass_opacity_blend.y) / width, 0.0, 1.0));
    }
    vec4 nativeColor = vec4(1.0);
    if (has_native_diffuse == 1 && native_weave_mode == 0) {
        nativeColor = texture(native_diffuse, materialUv);
        vec3 artwork = nativeColor.rgb;
        if (native_metal_blend_mode != 0) {
            float minimum = native_metal_blend_mode >= 3 ? 0.02 : 0.0;
            artwork = clamp(artwork, vec3(minimum), vec3(0.75));
        }
        surfacePaint *= artwork;
        if (native_diffuse_alpha != 0) {
            outputAlpha *= native_opacity_mode == 0 ? nativeColor.a : cutoutOpacity(nativeColor.a);
        }
    }
    float metalMask = 1.0;
    float outerMetalMask = 1.0;
    if (native_metal_blend_mode == 2 || native_metal_blend_mode == GLOSS_REFLECTANCE_MODE) {
        if (has_native_diffuse == 1) {
            metalMask = nativeColor.a;
        } else if (has_native_gloss == 1) {
            metalMask = texture(native_gloss, v_glass_tint_surface_uv.zw).r;
        }
    } else if (native_metal_blend_mode == 3) {
        if (has_native_alpha == 1) {
            metalMask = texture(native_alpha, v_normal_alpha_uv.zw).r;
        }
        if (has_native_gloss == 1) {
            outerMetalMask = texture(native_gloss, v_glass_tint_surface_uv.zw).r;
        }
    }
    if (native_metal_blend_mode != GLOSS_REFLECTANCE_MODE) {
        surfacePaint *= metalMask * outerMetalMask;
    }
    if (native_metal_blend_opacity != 0 && has_native_normal == 1) {
        float coverage = texture(native_normal, normalUv).a;
        outputAlpha *= native_metal_blend_mode == GLOSS_REFLECTANCE_MODE ? coverage : cutoutOpacity(coverage);
        if (normal_alpha_cutout != 0) {
            if (outputAlpha < 0.5) discard;
            outputAlpha = 1.0;
        }
    }
    if (has_native_alpha == 1 && native_weave_mode == 0 && native_metal_blend_mode < 3) {
        vec4 opacity = texture(native_alpha, v_normal_alpha_uv.zw);
        float nativeAlpha = native_opacity_mode == 2 ? opacity.a : opacity.r;
        if (native_opacity_mode != 0) nativeAlpha = cutoutOpacity(nativeAlpha);
        if ((glass_tint_mode & 2) != 0) nativeAlpha *= glassTint;
        if (glass_opacity_blend.w == 2.0) {
            outputAlpha = mix(outputAlpha, glass_opacity_blend.x, nativeAlpha);
        } else {
            outputAlpha *= nativeAlpha;
        }
    }
    if (glass_surface == 1) {
        outputAlpha = mix(outputAlpha, 1.0, edge * 0.35);
    } else if (outputAlpha < 0.02) {
        discard;
    }
    vec2 finishFallbackUv = materialUv;
    vec3 albedo = finishBaseColor(finishFallbackUv, surfacePaint);
    if (use_livery_projection && side_count > 0) {
        if (use_direct_uv == 1) {
            vec2 atlasUv = v_uv * direct_uv_scale;
            float coverage = 0.0;
            float coveredFacing = -2.0;
            int coveredSide = -1;
            if (atlasUv.x >= 0.0 && atlasUv.x <= 1.0 && atlasUv.y >= 0.0 && atlasUv.y <= 1.0) {
                for (int s = 0; s < side_count; ++s) {
                    if ((allowed_sides & (1 << s)) == 0) {
                        continue;
                    }
                    float candidate = texture(side_masks, vec3(atlasUv, float(s))).r;
                    float facing = dot(side_facing[s], normalize(v_normal));
                    if (candidate > 0.5 && facing > coveredFacing) {
                        coverage = candidate;
                        coveredFacing = facing;
                        coveredSide = s;
                    }
                }
            }
            if (wireframe_overlay == 1) {
                if (coverage <= 0.5 || dot(n, viewDir) <= 0.0) {
                    discard;
                }
                out_color = vec4(1.0);
                return;
            }
            vec2 paintUv = vec2(atlasUv.x, 1.0 - atlasUv.y);
            if (packed_paint_layout && coveredSide >= 0) {
                vec4 sourceRegion = side_region[coveredSide];
                vec2 sourceStart = canvasToUv(vec2(sourceRegion.x, sourceRegion.z));
                vec2 sourceEnd = canvasToUv(vec2(sourceRegion.y, sourceRegion.w));
                vec2 sourceRange = sourceEnd - sourceStart;
                if (abs(sourceRange.x) > 0.000001 && abs(sourceRange.y) > 0.000001) {
                    paintUv = packedPaintUv(coveredSide, (atlasUv - sourceStart) / sourceRange);
                }
            }
            if (debug_mode == 1 && coveredSide >= 0) {
                out_color = vec4(paintUv, 0.0, 1.0);
                return;
            }
            if (debug_mode == 2 && coveredSide >= 0) {
                out_color = vec4(sideColor(coveredSide), 1.0);
                return;
            }
            if (coveredSide >= 0) {
                finishFallbackUv = paintUv;
                if (finish_uv_channels.x < 0 || ((finish_metal_mask_mode & 2) != 0 && finish_uv_channels.z < 0)) {
                    albedo = finishBaseColor(paintUv, surfacePaint);
                }
            }
            if (has_livery_texture && coverage > 0.5) {
                vec4 paint = texture(livery_tex, paintUv);
                albedo = albedo * (1.0 - paint.a) + paint.rgb;
            }
        } else {
        float bestScore = -1.0;
        float bestCoverage = 0.0;
        vec2 bestUv = vec2(0.0);
        int bestSide = -1;
        for (int s = 0; s < side_count; ++s) {
            if ((allowed_sides & (1 << s)) == 0) {
                continue;
            }
            float facing = dot(side_facing[s], n);
            if (facing <= 0.0) {
                continue;
            }
            vec4 ax = side_axis[s];
            vec2 av = vec2(axisComponent(v_world, ax.x) * ax.z,
                           axisComponent(v_world, ax.y) * ax.w);
            vec2 range = side_emax[s] - side_emin[s];
            if (range.x <= 0.0 || range.y <= 0.0) {
                continue;
            }
            vec2 nrm = (av - side_emin[s]) / range;
            vec4 reg = side_region[s];
            vec2 maskCanvas = vec2(mix(reg.x, reg.y, nrm.x), mix(reg.z, reg.w, nrm.y));
            vec2 maskUv = canvasToUv(maskCanvas);
            if (maskUv.x < 0.0 || maskUv.x > 1.0 || maskUv.y < 0.0 || maskUv.y > 1.0) {
                continue;
            }
            float coverage = texture(side_masks, vec3(maskUv, float(s))).r;
            if (coverage <= 0.5) {
                continue;
            }
            vec2 paintUv = packed_paint_layout ? packedPaintUv(s, nrm) : vec2(maskUv.x, 1.0 - maskUv.y);
            if (facing >= bestScore) {
                bestScore = facing;
                bestCoverage = coverage;
                bestUv = paintUv;
                bestSide = s;
            }
        }
        if (wireframe_overlay == 1) {
            if (bestCoverage <= 0.5 || dot(n, viewDir) <= 0.0) {
                discard;
            }
            out_color = vec4(1.0);
            return;
        }
        if (debug_mode == 1 && bestSide >= 0) {
            out_color = vec4(bestUv, 0.0, 1.0);
            return;
        }
        if (debug_mode == 2 && bestSide >= 0) {
            out_color = vec4(sideColor(bestSide), 1.0);
            return;
        }
        if (bestSide >= 0) {
            finishFallbackUv = bestUv;
            if (finish_uv_channels.x < 0 || ((finish_metal_mask_mode & 2) != 0 && finish_uv_channels.z < 0)) {
                albedo = finishBaseColor(bestUv, surfacePaint);
            }
        }
        if (has_livery_texture && bestCoverage > 0.5) {
            vec4 paint = texture(livery_tex, bestUv);
            albedo = albedo * (1.0 - paint.a) + paint.rgb;
        }
        }
    }
)"
R"(
    float surfaceGloss = material_gloss;
    float surfaceMetallic = material_metallic;
    float surfaceAo = 1.0;
    float specularAo = 1.0;
    if (has_native_surface == 1 && native_metal_blend_mode == GLOSS_REFLECTANCE_MODE) {
        float occlusion = texture(native_surface, v_glass_tint_surface_uv.xy).r;
        if ((native_occlusion_channels & 1) != 0) surfaceAo = occlusion;
        if ((native_occlusion_channels & 2) != 0) specularAo = occlusion;
    } else if (has_native_surface == 1 && !usesModelFinishUv) {
        vec2 surfaceUv = tire_height_channel >= 0 && has_native_normal == 1
            ? materialUv : v_glass_tint_surface_uv.zw;
        vec3 packedSurface = texture(native_surface, surfaceUv).rgb;
        float shift = clamp(native_roughness_shift, -1.0, 1.0);
        float weight = 1.0;
        if (native_weave_mode == 2 && has_native_diffuse == 1) {
            weight = nativeWeaveLiveryWeight(texture(native_diffuse, v_material_uv).a);
        }
        float gloss = 1.0 - mix(packedSurface.r, step(0.0, shift), abs(shift));
        surfaceGloss = mix(surfaceGloss, gloss, weight);
        surfaceMetallic = mix(surfaceMetallic, packedSurface.g, weight);
        surfaceAo = mix(surfaceAo, packedSurface.b, weight);
    }
    if (native_metal_blend_mode != 0) {
        surfaceGloss = mix(native_gloss_range.x, native_gloss_range.y, metalMask);
        if (native_metal_blend_mode == 3) {
            surfaceGloss = mix(native_outer_metal_surface.w, surfaceGloss, outerMetalMask);
        }
    } else if (has_native_gloss == 1 && !usesModelFinishUv) {
        float variation = texture(native_gloss, v_glass_tint_surface_uv.zw).r;
        surfaceGloss = mix(native_gloss_range.x, native_gloss_range.y, variation);
    }
    vec3 coatNormal = n;
    float finishReflectanceWeight = 1.0;
    {
        if (has_finish_surface == 1) {
            vec2 uv = mappedFinishUv(finish_uv_channels.z, finish_surface_uv, finishFallbackUv);
            vec3 packedFinish = texture(finish_surface, uv).rgb;
            if (finish_metal_mask_mode == 0) {
                float adjustedRoughness = mix(packedFinish.r, step(0.0, finish_roughness_shift), abs(finish_roughness_shift));
                surfaceGloss = 1.0 - adjustedRoughness;
                surfaceMetallic = packedFinish.g;
                surfaceAo = packedFinish.b;
            } else if ((finish_metal_mask_mode & 1) != 0) {
                surfaceGloss = mix(finish_gloss_range.x, finish_gloss_range.y, packedFinish.r);
            }
        }
        if (has_finish_normal == 1) {
            vec2 uv = mappedFinishUv(finish_uv_channels.y, finish_normal_uv, finishFallbackUv);
            mat3 frame = finishTangentFrame(n, uv, finish_uv_channels.y, finish_normal_uv.z);
            n = normalize(frame * mappedNormal(finish_normal, uv, max(finish_normal_intensity, 0.0)));
            if (finish_reflectance_from_normal_alpha != 0) finishReflectanceWeight = texture(finish_normal, uv).a;
        }
    }
    vec4 nativeEmission = has_native_emissive == 1
        ? texture(native_emissive, v_emission_uv.xy)
        : vec4(1.0);
    vec3 v = viewDir;
    float NdotV = max(dot(n, v), 0.0);
    vec3 F0 = mix(vec3(0.04), albedo, surfaceMetallic);
    F0 = mix(F0, finish_specular_reflectance.rgb, finish_specular_reflectance.a) * finishReflectanceWeight;
    if (native_metal_blend_mode != 0) {
        vec3 reflectance = native_masked_reflectance;
        float reflectanceWeight = metalMask;
        if (native_metal_blend_mode == GLOSS_REFLECTANCE_MODE) {
            if (has_native_alpha == 1) {
                reflectance *= texture(native_alpha, v_normal_alpha_uv.zw).rgb;
            }
            if (native_reflectance_mask == 0) reflectanceWeight = 1.0;
        }
        F0 = mix(native_unmasked_reflectance, reflectance, reflectanceWeight);
        if (native_metal_blend_mode == 3) {
            F0 = mix(native_outer_metal_surface.rgb, F0, outerMetalMask);
        }
    }
    float roughness = 1.0 - surfaceGloss;
    roughness = clamp(roughness, 0.04, 1.0);
    float NdotL = max(dot(n, l), 0.0);
    vec3 H = normalize(l + v);
    float D = distributionGGX(n, H, roughness);
    float G = geometrySmith(n, v, l, roughness);
    vec3 environmentNormal = n;
    if (finish_anisotropy > 0.0 && has_weave_mask == 1) {
        vec2 uv = mappedFinishUv(finish_uv_channels.x, finish_pattern_uv, finishFallbackUv);
        float mask = texture(weave_mask, uv).r;
        mat3 frame = finishTangentFrame(coatNormal, uv, finish_uv_channels.x, finish_pattern_uv.z);
        vec3 tangent = frame[0] * (1.0 - mask) + frame[1] * mask;
        tangent -= n * dot(n, tangent);
        if (dot(tangent, tangent) < 0.000001) {
            tangent = cross(abs(n.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), n);
        }
        tangent = normalize(tangent);
        vec3 bitangent = normalize(cross(n, tangent));
        vec2 axes = anisotropicAxes(roughness, finish_anisotropy);
        D = distributionAnisotropic(n, tangent, bitangent, H, axes);
        G = 1.0 / (1.0 + anisotropicLambda(n, tangent, bitangent, v, axes)
                       + anisotropicLambda(n, tangent, bitangent, l, axes));
        vec3 bentNormal = v - tangent * dot(v, tangent);
        if (dot(bentNormal, bentNormal) > 0.000001) {
            environmentNormal = normalize(mix(n, normalize(bentNormal), finish_anisotropy * (1.0 - roughness)));
        }
    }
    vec3 F = fresnelSchlick(max(dot(H, v), 0.0), F0);
    vec3 kS = F;
    vec3 kD = (vec3(1.0) - kS) * (1.0 - surfaceMetallic);
    vec3 diffuse = kD * albedo / PI;
    vec3 specular = (D * G * F) / max(4.0 * NdotV * NdotL, 0.001);
    vec3 lo = (diffuse + specular) * vec3(3.0) * NdotL * lightVisibility;
    vec3 ambient = vec3(0.25) * albedo * surfaceAo;
    vec3 color = ambient + lo;
    vec3 reflected = reflect(-v, environmentNormal);
    float envUp = reflected.y * 0.5 + 0.5;
    vec3 envColor = mix(ENVIRONMENT_LOW_COLOR, ENVIRONMENT_HIGH_COLOR, clamp(envUp, 0.0, 1.0));
    vec3 Fenv = fresnelSchlickRoughness(NdotV, F0, roughness);
    float reflectionOcclusion = native_metal_blend_mode == GLOSS_REFLECTANCE_MODE ? specularAo : surfaceAo;
    vec3 envSpecular = envColor * Fenv * mix(0.15, 0.95, surfaceGloss) * reflectionOcclusion;
    vec3 envDiffuse = albedo * envColor * 0.15 * (1.0 - surfaceMetallic);
    color += envDiffuse + envSpecular;
    float glitter = finishGlitter(v_world, max(dot(n, H), 0.0));
    color += vec3(glitter * finish_flake * 1.4) * Fenv;
    if (clear_coat_intensity > 0.01) {
        float ccRoughness = clamp(clear_coat_roughness, 0.04, 1.0);
        float ccNdotV = max(dot(coatNormal, v), 0.0);
        float ccNdotL = max(dot(coatNormal, l), 0.0);
        float ccD = distributionGGX(coatNormal, H, ccRoughness);
        float ccG = geometrySmith(coatNormal, v, l, ccRoughness);
        vec3 ccF = fresnelSchlick(max(dot(H, v), 0.0), vec3(0.04));
        vec3 ccSpecular = (ccD * ccG * ccF) / max(4.0 * ccNdotV * ccNdotL, 0.001);
        color += ccSpecular * vec3(3.0) * ccNdotL * clear_coat_intensity;
        vec3 ccReflected = reflect(-v, coatNormal);
        vec3 ccEnvColor = mix(ENVIRONMENT_LOW_COLOR, ENVIRONMENT_HIGH_COLOR, clamp(ccReflected.y * 0.5 + 0.5, 0.0, 1.0));
        vec3 ccEnvF = fresnelSchlickRoughness(ccNdotV, vec3(0.04), ccRoughness);
        color += ccEnvColor * ccEnvF * mix(0.15, 0.95, 1.0 - ccRoughness) * clear_coat_intensity;
        float ccFresnelEdge = pow(1.0 - ccNdotV, 4.0);
        color += vec3(ccFresnelEdge * 0.06 * clear_coat_intensity);
    }
    vec3 emissionMask = has_native_emissive_mask == 1
        ? texture(native_emissive_mask, v_emission_uv.zw).rgb
        : vec3(1.0);
    if (tinted_emission == 1) {
        color += material_emissive * nativeEmission.rgb * nativeEmission.a * emissionMask.r;
    } else {
        color += material_emissive * emissionMask.r;
        if (has_native_emissive == 1) color += nativeEmission.rgb * emissionMask;
    }
    out_color = vec4(color, outputAlpha);
}
)";

constexpr int kMaskTextureScale = 2;
constexpr int kTireHeightUnit = 11;
constexpr int kEmissiveMaskUnit = 12;
constexpr int kGlassTintUnit = 13;
constexpr int kNativeGlossUnit = 14;

bool isBodyPaintMaterial(const QString &material) {
    const QString name = material.toLower();
    if (name.isEmpty() || name.contains(QStringLiteral("caliper")) || name.contains(QStringLiteral("texture"))) {
        return false;
    }
    return name.startsWith(QStringLiteral("carpaint")) || name.startsWith(QStringLiteral("car_paint"));
}

bool usesLegacyMetalBlend(const fls::CarMesh &mesh) {
    return mesh.material && mesh.material->legacySurface && mesh.material->legacySurface->metalBlend;
}

bool isWheelPaintBinding(quint64 hash) {
    using namespace fls::material_hashes::binding;
    using fls::material_hashes::contains;
    return contains(kFrontWheelPaint, hash) || contains(kRearWheelPaint, hash)
        || contains(kWheelPaintGroups, hash);
}

bool isWheelModelMesh(const fls::CarMesh &mesh) {
    QString path = mesh.sourceModelPath;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return path.contains(QStringLiteral("/wheels/"), Qt::CaseInsensitive);
}

bool isBodyPaintMesh(const fls::CarMesh &mesh) {
    return !usesLegacyMetalBlend(mesh) && !usesManufacturerLivery(mesh)
        && !isWheelPaintBinding(mesh.paintMaterialHash) && !isWheelModelMesh(mesh)
        && (isBodyPaintMaterial(mesh.materialName)
        || fls::material_hashes::binding::isFactoryLiveryBinding(mesh.paintMaterialHash)
        || fls::material_hashes::contains(
            fls::material_hashes::binding::kDefaultCarPaintGroups,
            mesh.paintMaterialHash));
}

bool isPrebakedLiveryMesh(const fls::CarMesh &mesh) {
    if (mesh.materialName.section(QLatin1Char('|'), 0, 0).compare(QStringLiteral("livery_sticker"), Qt::CaseInsensitive) == 0) {
        return true;
    }
    if (!mesh.material) {
        return false;
    }
    QString resourcePath = mesh.material->resourcePath;
    resourcePath.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (resourcePath.section(QLatin1Char('/'), -1).compare(QStringLiteral("livery_sticker.materialbin"),
                                                           Qt::CaseInsensitive) == 0) {
        return true;
    }
    if (mesh.paintMaterialHash != fls::material_hashes::binding::kLegacyLiveryOverlay) return false;

    return std::any_of(mesh.material->parameters.cbegin(), mesh.material->parameters.cend(),
        [](const fls::ModelMaterialParameter &parameter) {
            if (parameter.type != fls::ModelMaterialParameterType::Texture2D) return false;
            QString texturePath = parameter.texturePath;
            texturePath.replace(QLatin1Char('\\'), QLatin1Char('/'));

            return texturePath.contains(QStringLiteral("/textures/livery/"), Qt::CaseInsensitive)
                && !texturePath.contains(QStringLiteral("/_library/textures/livery/"), Qt::CaseInsensitive);
        });
}

bool hasDirectLiveryUv(const fls::CarMesh &mesh) {
    const int channel = mesh.liveryUvChannel;

    return channel >= 0 && channel < static_cast<int>(mesh.texCoordTransforms.size())
        && channel < static_cast<int>(mesh.uvChannels.size())
        && mesh.uvChannels[channel].size() == mesh.positions.size();
}

class MeshTextureCoordinates {
public:
    MeshTextureCoordinates(const fls::CarMesh &mesh, const fls::MaterialUvMapping &mapping)
        : tiling_(mapping.tiling), tileBeforeRotation_(mapping.tileBeforeRotation) {
        const int channel = mapping.channel;
        if (channel < 0 || channel >= static_cast<int>(mesh.uvChannels.size())
            || channel >= static_cast<int>(mesh.texCoordTransforms.size())
            || mesh.uvChannels[channel].size() != mesh.positions.size()) return;
        coordinates_ = &mesh.uvChannels[channel];
        transform_ = mesh.texCoordTransforms[channel];
        const float radians = qDegreesToRadians(mapping.rotationDegrees);
        sine_ = std::sin(radians);
        cosine_ = std::cos(radians);
    }

    bool valid() const { return coordinates_ != nullptr; }

    void append(std::vector<float> &vertices, size_t index) const {
        if (!valid()) {
            vertices.insert(vertices.end(), {0.0f, 0.0f});
            return;
        }
        const fls::ModelVec2 &uv = (*coordinates_)[index];
        float u = uv.u * transform_.scaleU + transform_.offsetU;
        float v = uv.v * transform_.scaleV + transform_.offsetV;
        if (tileBeforeRotation_) {
            u *= tiling_[0];
            v *= tiling_[1];
        }
        const float rotatedU = cosine_ * u - sine_ * v;
        const float rotatedV = sine_ * u + cosine_ * v;
        vertices.push_back(tileBeforeRotation_ ? rotatedU : rotatedU * tiling_[0]);
        vertices.push_back(tileBeforeRotation_ ? rotatedV : rotatedV * tiling_[1]);
    }

private:
    const std::vector<fls::ModelVec2> *coordinates_ = nullptr;
    fls::TexCoordTransform transform_;
    std::array<float, 2> tiling_;
    float sine_ = 0.0f;
    float cosine_ = 1.0f;
    bool tileBeforeRotation_ = false;
};

bool isCockpitOnly(const fls::CarMesh &mesh) {
    QString path = mesh.sourceModelPath;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (path.contains(QStringLiteral("/interior/"), Qt::CaseInsensitive)) {
        return true;
    }
    constexpr quint32 kCockpitGroups =
        fls::car_draw_groups::kCockpit | fls::car_draw_groups::kDriverlessCockpit;
    constexpr quint32 kExteriorGroups =
        fls::car_draw_groups::kExterior | fls::car_draw_groups::kHood;

    return mesh.drawGroups != 0
        && (mesh.drawGroups & kCockpitGroups) != 0
        && (mesh.drawGroups & kExteriorGroups) == 0;
}

bool isWindowGlassMaterial(const fls::CarMesh &mesh) {
    if (mesh.material && mesh.material->windowSurface != fls::WindowSurface::None) {
        return mesh.material->windowSurface == fls::WindowSurface::Exterior;
    }
    const QString name = mesh.materialName.toLower();
    if (name.contains(QStringLiteral("screw"))
        || name.contains(QStringLiteral("frame"))
        || name.contains(QStringLiteral("label"))
        || name.contains(QStringLiteral("bulb"))
        || name.contains(QStringLiteral("light"))) {
        return false;
    }
    QString resource;
    if (mesh.material) {
        resource = mesh.material->resourcePath.toLower();
        resource.replace(QLatin1Char('\\'), QLatin1Char('/'));
    }
    const bool glassResource = resource.isEmpty()
        || resource.contains(QStringLiteral("/glass/"));
    const bool windowGlassResource =
        resource.contains(QStringLiteral("/glass/glass_window"))
        || resource.contains(QStringLiteral("/glass/glass_windshield"))
        || resource.contains(QStringLiteral("/glass/glass_limotint"));
    return mesh.paintMaterialHash == fls::material_hashes::binding::kWindowGlass
        || windowGlassResource
        || name.contains(QStringLiteral("window"))
        || name.contains(QStringLiteral("windshield"))
        || name.contains(QStringLiteral("windsheild"))
        || (name.contains(QStringLiteral("blackglass")) && glassResource);
}

bool isInteriorWindowShell(const fls::CarMesh &mesh) {
    if (mesh.material && mesh.material->windowSurface == fls::WindowSurface::Interior) {
        return true;
    }
    QString name = mesh.name.toLower();
    const int pipe = name.indexOf(QLatin1Char('|'));
    if (pipe >= 0) {
        name = name.left(pipe);
    }
    return name.startsWith(QStringLiteral("glass")) && name.contains(QStringLiteral("int"));
}

// The interior ships as detailed parts (dash, seats, roll cage…) plus a single coarse whole-cabin
// stand-in — material InteriorLOD* — that the game only swaps in at distance. That stand-in is
// authored at the base LOD level, so the LOD filter keeps it, and up close it renders as a pale
// low-poly shell overlapping the real interior (the "torpedo" clipping). Drop it so only the
// detailed interior shows.
bool isCoarseInteriorLod(const fls::CarMesh &mesh) {
    return mesh.materialName.startsWith(QStringLiteral("InteriorLOD"), Qt::CaseInsensitive);
}

QString materialIdentity(const fls::CarMesh &mesh) {
    QString identity = mesh.materialName.toLower();
    if (mesh.material) {
        identity += QLatin1Char('|') + mesh.material->name.toLower();
        identity += QLatin1Char('|') + mesh.material->resourcePath.toLower();
    }
    identity.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return identity;
}

QString materialResourceIdentity(const fls::CarMesh &mesh) {
    if (!mesh.material) {
        return {};
    }
    QString resource = mesh.material->resourcePath.toLower();
    resource.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return resource;
}

bool isLampSurface(const fls::CarMesh &mesh) {
    const QString name = mesh.name.toLower();
    const QString material = materialIdentity(mesh);
    const bool lampGlass = name.startsWith(QStringLiteral("glass"))
        && (name.contains(QStringLiteral("hl_"))
            || name.contains(QStringLiteral("tl_"))
            || name.contains(QStringLiteral("chmsl")));
    return name.contains(QStringLiteral("headlight"))
        || name.contains(QStringLiteral("headlamp"))
        || name.contains(QStringLiteral("taillight"))
        || name.contains(QStringLiteral("taillamp"))
        || name.contains(QStringLiteral("sidemarker"))
        || lampGlass
        || material.contains(QStringLiteral("/lamp/"));
}

bool isLampEmitterMaterial(const fls::CarMesh &mesh) {
    const QString material = materialIdentity(mesh);
    return material.contains(QStringLiteral("lights"))
        || material.contains(QStringLiteral("lightbulb"))
        || material.contains(QStringLiteral("emitter"));
}

struct MaterialFallback {
    QVector3D color;
    float gloss = 0.45f;
    float metallic = 0.0f;
    float minimumColor = 0.0f;
};

const QVector3D kMirrorColor(0.42f, 0.48f, 0.56f);
const QVector3D kChromeColor(0.68f, 0.71f, 0.76f);
const QVector3D kGoldColor(0.64f, 0.43f, 0.10f);
const QVector3D kAluminumColor(0.42f, 0.44f, 0.46f);
const QVector3D kTitaniumColor(0.30f, 0.31f, 0.34f);
const QVector3D kGunmetalColor(0.10f, 0.11f, 0.13f);
const QVector3D kSteelColor(0.28f, 0.30f, 0.33f);
const QVector3D kPaintedMetalColor(0.055f, 0.058f, 0.064f);
const QVector3D kCarbonColor(0.085f, 0.092f, 0.10f);
const QVector3D kRubberColor(0.018f, 0.019f, 0.021f);
const QVector3D kTireRubberColor(0.12f, 0.125f, 0.13f);
constexpr float kTireGloss = 0.42f;
const QVector3D kBlackExteriorColor(0.008f, 0.009f, 0.011f);
const QVector3D kPlasticColor(0.025f, 0.027f, 0.030f);
const QVector3D kBadgeColor(0.46f, 0.49f, 0.53f);
const QVector3D kPlateColor(0.78f, 0.79f, 0.75f);
const QVector3D kBlackWheelColor(0.015f, 0.015f, 0.018f);
const QVector3D kRimColor(0.32f, 0.34f, 0.37f);
const QVector3D kInnerRimColor(0.12f, 0.13f, 0.15f);
const QVector3D kLugColor(0.38f, 0.40f, 0.43f);
const QVector3D kDefaultMaterialColor(0.55f, 0.55f, 0.55f);
const QVector3D kTextureMaterialColor(1.0f, 1.0f, 1.0f);
const QVector3D kLampChromeColor(0.72f, 0.74f, 0.78f);
const QVector3D kLampGlassColor(0.78f, 0.82f, 0.88f);
const QVector3D kTailLampEmissionColor(1.0f, 0.025f, 0.012f);
const QVector3D kIndicatorEmissionColor(1.0f, 0.30f, 0.025f);
const QVector3D kHeadLampEmissionColor(1.0f, 0.86f, 0.68f);

float linearToDisplay(float value) {
    const float linear = std::clamp(value, 0.0f, 1.0f);

    return linear <= 0.0031308f
        ? linear * 12.92f
        : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
}

QVector3D displayColor(const std::array<float, 3> &color) {
    return {linearToDisplay(color[0]), linearToDisplay(color[1]), linearToDisplay(color[2])};
}

std::optional<MaterialFallback> exteriorMaterialFallback(const fls::CarMesh &mesh) {
    const QString resource = materialResourceIdentity(mesh);
    const QString material = resource.isEmpty() ? materialIdentity(mesh) : resource;
    if (material.contains(QStringLiteral("mirror_left"))
        || material.contains(QStringLiteral("mirror_right"))) {
        return MaterialFallback{kMirrorColor, 0.98f, 0.82f};
    }
    if (material.contains(QStringLiteral("chrome"))) {
        return MaterialFallback{kChromeColor, 0.96f, 1.0f};
    }
    if (material.contains(QStringLiteral("gold"))) {
        return MaterialFallback{kGoldColor, 0.86f, 0.92f};
    }
    if (material.contains(QStringLiteral("aluminum"))) {
        return MaterialFallback{kAluminumColor, 0.62f, 0.82f};
    }
    if (material.contains(QStringLiteral("titanium"))) {
        return MaterialFallback{kTitaniumColor, 0.68f, 0.88f};
    }
    if (material.contains(QStringLiteral("gunmetal"))
        || material.contains(QStringLiteral("anodizedmetal"))) {
        return MaterialFallback{kGunmetalColor, 0.72f, 0.86f};
    }
    if (material.contains(QStringLiteral("steel"))
        || material.contains(QStringLiteral("metallic"))) {
        return MaterialFallback{kSteelColor, 0.70f, 0.84f};
    }
    if (material.contains(QStringLiteral("paintedmetal"))) {
        return MaterialFallback{kPaintedMetalColor, 0.58f, 0.45f};
    }
    if (material.contains(QStringLiteral("carbon"))) {
        return MaterialFallback{kCarbonColor, 0.78f, 0.0f, 0.08f};
    }
    if (material.contains(QStringLiteral("rubber"))) {
        return MaterialFallback{kRubberColor, 0.18f, 0.0f};
    }
    if (material.contains(QStringLiteral("blackframe"))
        || material.contains(QStringLiteral("blackhole"))
        || material.contains(QStringLiteral("grille"))) {
        return MaterialFallback{kBlackExteriorColor, 0.22f, 0.05f};
    }
    if (material.contains(QStringLiteral("plastic"))) {
        return MaterialFallback{kPlasticColor, 0.30f, 0.0f};
    }
    if (material.contains(QStringLiteral("badge"))) {
        return MaterialFallback{kBadgeColor, 0.86f, 0.78f};
    }
    if (material.contains(QStringLiteral("plate"))) {
        return MaterialFallback{kPlateColor, 0.35f, 0.0f};
    }
    return std::nullopt;
}

} // namespace

QString CarModelRenderer::shaderSelfTest() {
    QOpenGLShaderProgram program;
    if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShader)
        || !program.addShaderFromSourceCode(QOpenGLShader::Fragment, kFragmentShader)
        || !program.link()) {
        return program.log();
    }

    return QString();
}

CarModelRenderer::CarModelRenderer() = default;

CarModelRenderer::~CarModelRenderer() {
    release();
}

void CarModelRenderer::initialize() {
    if (initialized_) {
        return;
    }
    if (!program_.addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShader)
        || !program_.addShaderFromSourceCode(QOpenGLShader::Fragment, kFragmentShader)
        || !program_.link()) {
        qWarning().noquote() << "CarModelRenderer shader failed to build:" << program_.log();
        return;
    }
    mvpLocation_ = program_.uniformLocation("mvp");
    modelLocation_ = program_.uniformLocation("model");
    liveryTexLocation_ = program_.uniformLocation("livery_tex");
    basePaintLocation_ = program_.uniformLocation("base_paint");
    useLiveryProjectionLocation_ = program_.uniformLocation("use_livery_projection");
    hasLiveryTextureLocation_ = program_.uniformLocation("has_livery_texture");
    useDirectUvLocation_ = program_.uniformLocation("use_direct_uv");
    directUvScaleLocation_ = program_.uniformLocation("direct_uv_scale");
    sideMasksLocation_ = program_.uniformLocation("side_masks");
    sideCountLocation_ = program_.uniformLocation("side_count");
    sideAxisLocation_ = program_.uniformLocation("side_axis");
    sideEMinLocation_ = program_.uniformLocation("side_emin");
    sideEMaxLocation_ = program_.uniformLocation("side_emax");
    sideRegionLocation_ = program_.uniformLocation("side_region");
    packedPaintLayoutLocation_ = program_.uniformLocation("packed_paint_layout");
    sidePaintRegionLocation_ = program_.uniformLocation("side_paint_region");
    sideFacingLocation_ = program_.uniformLocation("side_facing");
    debugModeLocation_ = program_.uniformLocation("debug_mode");
    wireframeOverlayLocation_ = program_.uniformLocation("wireframe_overlay");
    allowedSidesLocation_ = program_.uniformLocation("allowed_sides");
    materialAlphaLocation_ = program_.uniformLocation("material_alpha");
    glassSurfaceLocation_ = program_.uniformLocation("glass_surface");
    glassOpacityBlendLocation_ = program_.uniformLocation("glass_opacity_blend");
    glassTintTextureLocation_ = program_.uniformLocation("glass_tint_texture");
    glassTintModeLocation_ = program_.uniformLocation("glass_tint_mode");
    glassTintMultiplierLocation_ = program_.uniformLocation("glass_tint_multiplier");
    nativeNormalIntensityLocation_ = program_.uniformLocation("native_normal_intensity");
    tintedEmissionLocation_ = program_.uniformLocation("tinted_emission");
    secondaryPaintLocation_ = program_.uniformLocation("secondary_paint");
    secondaryMixLocation_ = program_.uniformLocation("secondary_mix");
    glossLocation_ = program_.uniformLocation("material_gloss");
    metallicLocation_ = program_.uniformLocation("material_metallic");
    emissiveLocation_ = program_.uniformLocation("material_emissive");
    eyePositionLocation_ = program_.uniformLocation("eye_position");
    nativeDiffuseLocation_ = program_.uniformLocation("native_diffuse");
    nativeAlphaLocation_ = program_.uniformLocation("native_alpha");
    nativeNormalLocation_ = program_.uniformLocation("native_normal");
    tireHeightLocation_ = program_.uniformLocation("tire_height");
    tireHeightChannelLocation_ = program_.uniformLocation("tire_height_channel");
    nativeSurfaceLocation_ = program_.uniformLocation("native_surface");
    nativeRoughnessShiftLocation_ = program_.uniformLocation("native_roughness_shift");
    nativeGlossLocation_ = program_.uniformLocation("native_gloss");
    nativeGlossRangeLocation_ = program_.uniformLocation("native_gloss_range");
    nativeMetalBlendModeLocation_ = program_.uniformLocation("native_metal_blend_mode");
    nativeMetalBlendOpacityLocation_ = program_.uniformLocation("native_metal_blend_opacity");
    normalAlphaCutoutLocation_ = program_.uniformLocation("normal_alpha_cutout");
    nativeUnmaskedReflectanceLocation_ = program_.uniformLocation("native_unmasked_reflectance");
    nativeMaskedReflectanceLocation_ = program_.uniformLocation("native_masked_reflectance");
    nativeOuterMetalSurfaceLocation_ = program_.uniformLocation("native_outer_metal_surface");
    nativeReflectanceMaskLocation_ = program_.uniformLocation("native_reflectance_mask");
    nativeOcclusionChannelsLocation_ = program_.uniformLocation("native_occlusion_channels");
    nativeEmissiveLocation_ = program_.uniformLocation("native_emissive");
    nativeEmissiveMaskLocation_ = program_.uniformLocation("native_emissive_mask");
    hasNativeDiffuseLocation_ = program_.uniformLocation("has_native_diffuse");
    nativeDiffuseAlphaLocation_ = program_.uniformLocation("native_diffuse_alpha");
    nativeOpacityModeLocation_ = program_.uniformLocation("native_opacity_mode");
    hasNativeAlphaLocation_ = program_.uniformLocation("has_native_alpha");
    hasNativeNormalLocation_ = program_.uniformLocation("has_native_normal");
    hasNativeSurfaceLocation_ = program_.uniformLocation("has_native_surface");
    hasNativeGlossLocation_ = program_.uniformLocation("has_native_gloss");
    hasNativeEmissiveLocation_ = program_.uniformLocation("has_native_emissive");
    hasNativeEmissiveMaskLocation_ = program_.uniformLocation("has_native_emissive_mask");
    finishPatternLocation_ = program_.uniformLocation("finish_pattern");
    finishNormalLocation_ = program_.uniformLocation("finish_normal");
    finishSurfaceLocation_ = program_.uniformLocation("finish_surface");
    hasFinishPatternLocation_ = program_.uniformLocation("has_finish_pattern");
    hasFinishNormalLocation_ = program_.uniformLocation("has_finish_normal");
    hasFinishSurfaceLocation_ = program_.uniformLocation("has_finish_surface");
    finishSelfColoredLocation_ = program_.uniformLocation("finish_self_colored");
    finishPatternAmountLocation_ = program_.uniformLocation("finish_pattern_amount");
    finishRoughnessShiftLocation_ = program_.uniformLocation("finish_roughness_shift");
    finishMetalMaskModeLocation_ = program_.uniformLocation("finish_metal_mask_mode");
    finishGlossRangeLocation_ = program_.uniformLocation("finish_gloss_range");
    finishAlternateColorLocation_ = program_.uniformLocation("finish_alternate_color");
    finishSpecularReflectanceLocation_ = program_.uniformLocation("finish_specular_reflectance");
    finishReflectanceFromNormalAlphaLocation_ = program_.uniformLocation("finish_reflectance_from_normal_alpha");
    finishUvChannelsLocation_ = program_.uniformLocation("finish_uv_channels");
    finishPatternUvLocation_ = program_.uniformLocation("finish_pattern_uv");
    finishNormalUvLocation_ = program_.uniformLocation("finish_normal_uv");
    finishSurfaceUvLocation_ = program_.uniformLocation("finish_surface_uv");
    finishAnisotropyLocation_ = program_.uniformLocation("finish_anisotropy");
    finishNormalIntensityLocation_ = program_.uniformLocation("finish_normal_intensity");
    weaveMaskLocation_ = program_.uniformLocation("weave_mask");
    hasWeaveMaskLocation_ = program_.uniformLocation("has_weave_mask");
    nativeWeaveModeLocation_ = program_.uniformLocation("native_weave_mode");
    weaveColorTintALocation_ = program_.uniformLocation("weave_color_tint_a");
    weaveColorTintBLocation_ = program_.uniformLocation("weave_color_tint_b");
    finishFlakeLocation_ = program_.uniformLocation("finish_flake");
    clearCoatRoughnessLocation_ = program_.uniformLocation("clear_coat_roughness");
    clearCoatIntensityLocation_ = program_.uniformLocation("clear_coat_intensity");
    initialized_ = true;
}

void CarModelRenderer::release() {
    clearModel();
    if (!materialTextureCache_.isEmpty()) {
        if (QOpenGLContext *context = QOpenGLContext::currentContext()) {
            QVector<GLuint> ids;
            ids.reserve(materialTextureCache_.size());
            for (const MaterialTextureCacheEntry &entry : std::as_const(materialTextureCache_)) {
                ids.push_back(entry.id);
            }
            context->functions()->glDeleteTextures(ids.size(), ids.constData());
        }
        materialTextureCache_.clear();
        materialTextureCacheBytes_ = 0;
    }
    clearPaintFinishTextures();
    clearLivery();
    program_.removeAllShaders();
    initialized_ = false;
    mvpLocation_ = -1;
    modelLocation_ = -1;
    liveryTexLocation_ = -1;
    basePaintLocation_ = -1;
    useLiveryProjectionLocation_ = -1;
    hasLiveryTextureLocation_ = -1;
    useDirectUvLocation_ = -1;
    directUvScaleLocation_ = -1;
    sideMasksLocation_ = -1;
    sideCountLocation_ = -1;
    sideAxisLocation_ = -1;
    sideEMinLocation_ = -1;
    sideEMaxLocation_ = -1;
    sideRegionLocation_ = -1;
    packedPaintLayoutLocation_ = -1;
    sidePaintRegionLocation_ = -1;
    sideFacingLocation_ = -1;
    debugModeLocation_ = -1;
    wireframeOverlayLocation_ = -1;
    allowedSidesLocation_ = -1;
    materialAlphaLocation_ = -1;
    glassSurfaceLocation_ = -1;
    glassOpacityBlendLocation_ = -1;
    glassTintTextureLocation_ = -1;
    glassTintModeLocation_ = -1;
    glassTintMultiplierLocation_ = -1;
    nativeNormalIntensityLocation_ = -1;
    tintedEmissionLocation_ = -1;
    secondaryPaintLocation_ = -1;
    secondaryMixLocation_ = -1;
    glossLocation_ = -1;
    metallicLocation_ = -1;
    emissiveLocation_ = -1;
    eyePositionLocation_ = -1;
    nativeDiffuseLocation_ = -1;
    nativeAlphaLocation_ = -1;
    nativeNormalLocation_ = -1;
    tireHeightLocation_ = -1;
    tireHeightChannelLocation_ = -1;
    nativeSurfaceLocation_ = -1;
    nativeRoughnessShiftLocation_ = -1;
    nativeMetalBlendModeLocation_ = -1;
    nativeMetalBlendOpacityLocation_ = -1;
    normalAlphaCutoutLocation_ = -1;
    nativeUnmaskedReflectanceLocation_ = -1;
    nativeMaskedReflectanceLocation_ = -1;
    nativeOuterMetalSurfaceLocation_ = -1;
    nativeReflectanceMaskLocation_ = -1;
    nativeOcclusionChannelsLocation_ = -1;
    nativeEmissiveLocation_ = -1;
    nativeEmissiveMaskLocation_ = -1;
    hasNativeDiffuseLocation_ = -1;
    nativeOpacityModeLocation_ = -1;
    hasNativeAlphaLocation_ = -1;
    hasNativeNormalLocation_ = -1;
    hasNativeSurfaceLocation_ = -1;
    hasNativeEmissiveLocation_ = -1;
    hasNativeEmissiveMaskLocation_ = -1;
    clearCoatRoughnessLocation_ = -1;
    clearCoatIntensityLocation_ = -1;
}

bool CarModelRenderer::isInitialized() const {
    return initialized_;
}

bool CarModelRenderer::hasModel() const {
    return !meshes_.empty();
}

void CarModelRenderer::clearModel() {
    const auto destroyBuffers = [](auto &mesh) {
        if (mesh->vbo.isCreated()) {
            mesh->vbo.destroy();
        }
        if (mesh->ibo.isCreated()) {
            mesh->ibo.destroy();
        }
        if (mesh->vao.isCreated()) {
            mesh->vao.destroy();
        }
    };
    for (auto &mesh : meshes_) {
        destroyBuffers(mesh);
    }
    for (auto &mesh : wireframeMeshes_) {
        destroyBuffers(mesh);
    }
    meshes_.clear();
    wireframeMeshes_.clear();
    manufacturerLiveryTextures_.clear();
}

void CarModelRenderer::clearLivery() {
    if (sideMaskArray_ != 0) {
        QOpenGLContext *context = QOpenGLContext::currentContext();
        if (context != nullptr) {
            context->functions()->glDeleteTextures(1, &sideMaskArray_);
        }
        sideMaskArray_ = 0;
    }
    sideCount_ = 0;
    directUvScale_ = QVector2D(0.5f, 1.0f);
    sideAxis_.clear();
    sideEMin_.clear();
    sideEMax_.clear();
    sideRegion_.clear();
    packedPaintRegions_.clear();
    sideFacing_.clear();
}

namespace {

// Model space uses +X right, +Y up, and +Z front.
const QVector3D kFacing[fls::kLiverySideCount] = {
    QVector3D(0.0f, 0.0f, 1.0f),  // Front (+Z)
    QVector3D(0.0f, 0.0f, -1.0f), // Back  (-Z)
    QVector3D(0.0f, 1.0f, 0.0f),  // Top
    QVector3D(-1.0f, 0.0f, 0.0f), // Left
    QVector3D(1.0f, 0.0f, 0.0f),  // Right
    QVector3D(0.0f, 1.0f, 0.0f),  // Spoiler
    QVector3D(0.0f, 0.0f, 1.0f),  // Front windshield
    QVector3D(0.0f, 0.0f, -1.0f), // Back windshield
    QVector3D(0.0f, 1.0f, 0.0f),  // Top window
    QVector3D(-1.0f, 0.0f, 0.0f), // Left window
    QVector3D(1.0f, 0.0f, 0.0f),  // Right window
};

constexpr int kMaskSlotGeometrySides[fls::kLiverySideCount] = {
    0, 1, 2, 4, 3, 5, 6, 7, 8, 10, 9,
};

fls::ModelVec3 mirroredCarSpace(fls::ModelVec3 value) {
    value.x = -value.x;
    return value;
}

QMatrix4x4 carMeshModelMatrix(const fls::CarMesh &mesh) {
    const auto &matrix = mesh.boneTransform.m;
    const QMatrix4x4 boneModel(
        matrix[0], matrix[4], matrix[8], matrix[12],
        matrix[1], matrix[5], matrix[9], matrix[13],
        matrix[2], matrix[6], matrix[10], matrix[14],
        matrix[3], matrix[7], matrix[11], matrix[15]);
    QMatrix4x4 horizontalMirror;
    horizontalMirror.scale(-1.0f, 1.0f, 1.0f);

    return horizontalMirror * boneModel;
}

float axisOf(const fls::ModelVec3 &v, int axis) {
    return axis == 0 ? v.x : (axis == 1 ? v.y : v.z);
}

float sideAxisScale(const fls::LiverySide &side, bool horizontal) {
    return horizontal
        ? side.xSign * side.xScale
        : side.ySign * side.yScale;
}

bool isSpoilerMesh(const QString &name) {
    if (name.contains(QStringLiteral("mirror"), Qt::CaseInsensitive)) {
        return false;
    }
    return name.contains(QStringLiteral("spoiler"), Qt::CaseInsensitive)
        || name.contains(QStringLiteral("wing"), Qt::CaseInsensitive);
}

bool isTrunkPanelMesh(const QString &name) {
    return name.startsWith(QStringLiteral("trunk"), Qt::CaseInsensitive)
        && !isSpoilerMesh(name);
}

enum SideBit {
    kSideFront = 1 << 0,
    kSideBack = 1 << 1,
    kSideTop = 1 << 2,
    kSideLeft = 1 << 3,
    kSideRight = 1 << 4,
    kSideSpoiler = 1 << 5,
    kSideGlassFront = 1 << 6,
    kSideGlassBack = 1 << 7,
    kSideGlassTop = 1 << 8,
    kSideGlassLeft = 1 << 9,
    kSideGlassRight = 1 << 10,
    kAllBodySides = 0x1F,
    kAllGlassSides = 0x7C0,
};

enum CarPartType {
    kFrontBumperPart = 34,
    kRearBumperPart = 35,
    kHoodPart = 36,
    kSideSkirtsPart = 37,
};

quint64 panelPaintHash(const fls::CarMesh &mesh, const QString &partIdentity, int colorLayer) {
    using namespace fls::material_hashes::binding;
    if (isSpoilerMesh(mesh.name) || isSpoilerMesh(mesh.sourceModelPath)) {
        return kWingPaintGroups[colorLayer];
    }
    if (mesh.carPartType == kHoodPart || partIdentity.contains(QStringLiteral("hood"))) {
        return kHoodPaintGroups[colorLayer];
    }
    if (partIdentity.contains(QStringLiteral("mirror"))) {
        return kMirrorPaintGroups[colorLayer];
    }

    return kBodyPaintGroups[colorLayer];
}

quint64 fallbackPaintHash(const fls::CarMesh &mesh) {
    using namespace fls::material_hashes::binding;
    if (isFactoryLiveryBinding(mesh.paintMaterialHash)) {
        return panelPaintHash(mesh, mesh.name.toLower() + QLatin1Char('|') + mesh.sourceModelPath.toLower(), 0);
    }
    const QString materialIdentity =
        mesh.name.toLower() + QLatin1Char('|') + mesh.materialName.toLower();
    const QString partIdentity =
        materialIdentity + QLatin1Char('|') + mesh.sourceModelPath.toLower();
    if (isWindowGlassMaterial(mesh)) {
        return kWindowGlass;
    }
    if (materialIdentity.contains(QStringLiteral("caliper"))
        || materialIdentity.contains(QStringLiteral("brakepad"))
        || materialIdentity.contains(QStringLiteral("brake_pad"))) {
        return kBrakeCaliper;
    }
    if (isBodyPaintMaterial(mesh.materialName)) {
        const int colorLayer = materialIdentity.contains(QStringLiteral("tertiary"))
            ? 2 : materialIdentity.contains(QStringLiteral("secondary")) ? 1 : 0;
        return panelPaintHash(mesh, partIdentity, colorLayer);
    }
    return 0;
}

bool isBrakeRotorMesh(const fls::CarMesh &mesh) {
    QString identity = mesh.sourceModelPath + QLatin1Char('|')
        + mesh.name + QLatin1Char('|') + mesh.materialName;
    identity.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return identity.contains(QStringLiteral("/rotors/"), Qt::CaseInsensitive)
        || identity.contains(QStringLiteral("rotor"), Qt::CaseInsensitive)
        || identity.contains(QStringLiteral("brakedisc"), Qt::CaseInsensitive)
        || identity.contains(QStringLiteral("brake_disc"), Qt::CaseInsensitive);
}

QString paintMaterialToken(QString value) {
    value.replace(QLatin1Char('\\'), QLatin1Char('/'));
    value = value.mid(value.lastIndexOf(QLatin1Char('/')) + 1).toLower();
    const int separator = value.indexOf(QLatin1Char('|'));
    if (separator >= 0) {
        value.truncate(separator);
    }
    if (value.endsWith(QStringLiteral(".materialbin"))) {
        value.chop(12);
    }
    return value;
}

bool isWheelPaintMesh(const fls::CarMesh &mesh) {
    if (isWheelPaintBinding(mesh.paintMaterialHash)) {
        return true;
    }
    if (!isWheelModelMesh(mesh)) {
        return false;
    }
    const QString material = paintMaterialToken(mesh.materialName);
    return material == QStringLiteral("rim")
        || material == QStringLiteral("rim2")
        || material == QStringLiteral("rim3")
        || material == QStringLiteral("inner_rim")
        || material == QStringLiteral("lip")
        || material == QStringLiteral("hub")
        || material == QStringLiteral("lug")
        || material == QStringLiteral("detail")
        || material == QStringLiteral("detail2");
}

bool isFrontWheelPaintMesh(const fls::CarMesh &mesh) {
    using namespace fls::material_hashes::binding;
    if (fls::material_hashes::contains(kFrontWheelPaint, mesh.paintMaterialHash)) {
        return true;
    }
    if (fls::material_hashes::contains(kRearWheelPaint, mesh.paintMaterialHash)) {
        return false;
    }
    if (mesh.positions.empty()) {
        return false;
    }
    double z = 0.0;
    for (const fls::ModelVec3 &position : mesh.positions) {
        z += mesh.boneTransform.transformPoint(position).z;
    }
    return z / static_cast<double>(mesh.positions.size()) >= 0.0;
}

bool visibleCarPart(int partType, bool stockPart, const std::vector<int> &optionIds,
                    const QHash<int, int> &selections) {
    const auto selected = selections.constFind(partType);
    if (selected == selections.cend() || optionIds.empty()) {
        return stockPart;
    }

    return std::find(optionIds.begin(), optionIds.end(), selected.value()) != optionIds.end();
}

bool meshHasSurfaceArea(const fls::CarMesh &mesh) {
    for (size_t index = 0; index + 2 < mesh.indices.size(); index += 3) {
        const quint32 first = mesh.indices[index];
        const quint32 second = mesh.indices[index + 1];
        const quint32 third = mesh.indices[index + 2];
        if (first >= mesh.positions.size() || second >= mesh.positions.size() || third >= mesh.positions.size()) continue;
        const auto a = mesh.boneTransform.transformPoint(mesh.positions[first]);
        const auto b = mesh.boneTransform.transformPoint(mesh.positions[second]);
        const auto c = mesh.boneTransform.transformPoint(mesh.positions[third]);
        const double ux = static_cast<double>(b.x) - a.x;
        const double uy = static_cast<double>(b.y) - a.y;
        const double uz = static_cast<double>(b.z) - a.z;
        const double vx = static_cast<double>(c.x) - a.x;
        const double vy = static_cast<double>(c.y) - a.y;
        const double vz = static_cast<double>(c.z) - a.z;
        const double x = uy * vz - uz * vy;
        const double y = uz * vx - ux * vz;
        const double z = ux * vy - uy * vx;
        const double squaredArea = x * x + y * y + z * z;
        if (std::isfinite(squaredArea) && squaredArea > 0.0) return true;
    }

    return false;
}

std::vector<quint64> paintMaterialHashes(const fls::CarMesh &mesh, bool cockpitOnly) {
    if (cockpitOnly || usesLegacyMetalBlend(mesh) || isBrakeRotorMesh(mesh) || usesManufacturerLivery(mesh)) {
        return {};
    }
    using namespace fls::material_hashes::binding;
    using fls::material_hashes::contains;
    std::vector<quint64> hashes;
    const auto append = [&hashes](quint64 hash) {
        if (hash != 0 && std::find(hashes.cbegin(), hashes.cend(), hash) == hashes.cend()) {
            hashes.push_back(hash);
        }
    };
    if (!isWheelPaintMesh(mesh)) {
        const quint64 semanticHash = fallbackPaintHash(mesh);
        if (isWheelModelMesh(mesh) && (contains(kDefaultCarPaintGroups, mesh.paintMaterialHash)
            || contains(kDefaultCarPaintGroups, semanticHash))) {
            return {};
        }
        if (mesh.paintMaterialHash != kBodyPaint && contains(kLiveryMaterials, mesh.paintMaterialHash)) {
            append(mesh.paintMaterialHash);
        }
        append(semanticHash != 0 ? semanticHash : mesh.paintMaterialHash);
        return hashes;
    }

    if (mesh.paintMaterialHash != kRims && isWheelPaintBinding(mesh.paintMaterialHash)) {
        append(mesh.paintMaterialHash);
    }
    const QString material = paintMaterialToken(mesh.materialName);
    if (material == QStringLiteral("rim") && hashes.empty()) {
        append(isFrontWheelPaintMesh(mesh) ? kFrontWheelPaint.front() : kRearWheelPaint.front());
    }
    if (material == QStringLiteral("rim2")) append(kRims2);
    if (material == QStringLiteral("rim3")) append(kRims3);
    if (material == QStringLiteral("inner_rim")) append(kRimsInner);
    if (material == QStringLiteral("lip")) append(kRimsLip);
    if (material == QStringLiteral("detail")) append(kWheel1);
    if (material == QStringLiteral("detail2")) append(kWheel2);
    append(kRims);
    return hashes;
}

bool hasSelectedPaint(const fls::LiveryPaintMaterial &paint) {
    return paint.primary.enabled || paint.secondary.enabled
        || paint.manufacturerSelector != 0xffffffffu;
}

const std::array<float, 3> *manufacturerStripeColor(const fls::ManufacturerColorPalette *palette,
                                                     quint32 selector, quint64 binding) {
    const auto *color = palette != nullptr ? palette->find(selector) : nullptr;
    if (color == nullptr) return nullptr;
    const auto stripe = color->stripeColors.constFind(binding);

    return stripe != color->stripeColors.cend() ? &stripe.value() : nullptr;
}

std::optional<fls::LiveryPaintMaterial> resolvePaint(
    const fls::LiveryPaintState *paintState, const std::vector<quint64> &hashes) {
    if (paintState == nullptr) {
        return std::nullopt;
    }
    const fls::LiveryPaintMaterial *fallback = nullptr;
    const fls::LiveryPaintMaterial *colorSource = nullptr;
    const fls::LiveryPaintMaterial *finishSource = nullptr;
    const bool wheelPaint = !hashes.empty() && isWheelPaintBinding(hashes.front());

    for (quint64 hash : hashes) {
        const fls::LiveryPaintMaterial *paint = paintState->find(hash);
        if (paint == nullptr) {
            continue;
        }
        if (fallback == nullptr) {
            fallback = paint;
        }
        const bool hasColor = hasSelectedPaint(*paint);
        if (wheelPaint && (hasColor || paint->finish != 0)) {
            return *paint;
        }
        if (colorSource == nullptr && hasColor) {
            colorSource = paint;
        }
        if (finishSource == nullptr && paint->finish != 0) {
            finishSource = paint;
        }
    }
    if (fallback == nullptr) {
        return std::nullopt;
    }
    fls::LiveryPaintMaterial resolved = colorSource != nullptr
        ? *colorSource : *fallback;
    if (finishSource != nullptr && resolved.manufacturerSelector == 0xffffffffu) {
        resolved.finish = finishSource->finish;
    }
    return resolved;
}

struct WheelMaterialFallback {
    QVector3D color;
    float gloss = 0.45f;
    float metallic = 0.0f;
};

std::optional<WheelMaterialFallback> wheelMaterialFallback(const fls::CarMesh &mesh) {
    if (!mesh.name.startsWith(QStringLiteral("wheel_"), Qt::CaseInsensitive)) {
        return std::nullopt;
    }
    const QString material = mesh.materialName.toLower();
    if (material == QStringLiteral("black")) {
        return WheelMaterialFallback{kBlackWheelColor, 0.25f, 0.0f};
    }
    if (material == QStringLiteral("rim") || material == QStringLiteral("rim2")) {
        return WheelMaterialFallback{kRimColor, 0.78f, 0.85f};
    }
    if (material == QStringLiteral("inner_rim") || material == QStringLiteral("hub")) {
        return WheelMaterialFallback{kInnerRimColor, 0.48f, 0.65f};
    }
    if (material == QStringLiteral("lug")) {
        return WheelMaterialFallback{kLugColor, 0.72f, 0.8f};
    }
    return std::nullopt;
}

int allowedWindowSidesForPart(const QString &rawName) {
    QString n = rawName.toLower();
    const int pipe = n.indexOf(QLatin1Char('|'));
    if (pipe >= 0) {
        n = n.left(pipe);
    }
    if (n.contains(QStringLiteral("int"))) {
        return 0;
    }
    if (n.startsWith(QStringLiteral("glassf_"))) return kSideGlassFront;
    if (n.startsWith(QStringLiteral("glassr_"))) return kSideGlassBack;
    if (n.startsWith(QStringLiteral("glasstop_")) || n.startsWith(QStringLiteral("glassroof_"))) return kSideGlassTop;
    if (n.startsWith(QStringLiteral("glasslf_")) || n.startsWith(QStringLiteral("glasslr_"))) return kSideGlassLeft;
    if (n.startsWith(QStringLiteral("glassrf_")) || n.startsWith(QStringLiteral("glassrr_"))) return kSideGlassRight;
    return 0;
}

int projectionSidesForMesh(const fls::CarMesh &mesh) {
    int sides = 0;
    if (isBodyPaintMesh(mesh)) {
        if (isSpoilerMesh(mesh.name)) {
            sides = kSideSpoiler;
        } else if (isTrunkPanelMesh(mesh.name)) {
            sides = kSideBack | kSideTop;
        } else {
            switch (mesh.carPartType) {
            case kFrontBumperPart:
                sides = kSideFront | kSideLeft | kSideRight;
                break;
            case kRearBumperPart:
                sides = kSideBack | kSideLeft | kSideRight;
                break;
            case kHoodPart:
                sides = kSideTop;
                break;
            case kSideSkirtsPart:
                sides = kSideLeft | kSideRight;
                break;
            default:
                sides = kAllBodySides;
                break;
            }
        }
    }
    if (isWindowGlassMaterial(mesh)) {
        sides |= allowedWindowSidesForPart(mesh.name);
    }
    return sides;
}

int renderedLiverySidesForMesh(const fls::CarMesh &mesh) {
    int sides = 0;
    if (isBodyPaintMesh(mesh)) {
        if (hasDirectLiveryUv(mesh)) {
            sides = kAllBodySides | kSideSpoiler;
        } else if (isSpoilerMesh(mesh.name)) {
            sides = kSideSpoiler;
        } else if (isTrunkPanelMesh(mesh.name)) {
            sides = kSideBack | kSideTop;
        } else {
            sides = kAllBodySides;
        }
    }
    if (isWindowGlassMaterial(mesh)
        && allowedWindowSidesForPart(mesh.name) != 0) {
        sides |= kAllGlassSides;
    }

    return sides;
}

std::optional<fls::ModelVec3> locatorPosition(const fls::CarModel &model, const char *name) {
    for (const fls::CarLocator &locator : model.locators) {
        if (locator.name.compare(QLatin1String(name), Qt::CaseInsensitive) == 0) {
            return locator.position;
        }
    }
    return std::nullopt;
}

std::optional<float> wheelAxleMidpointZ(const fls::CarModel &model) {
    std::vector<float> locatorSamples;
    for (const char *name : {"carLocator_wheelLF", "carLocator_wheelLR",
                             "carLocator_wheelRF", "carLocator_wheelRR"}) {
        if (const std::optional<fls::ModelVec3> position = locatorPosition(model, name)) {
            locatorSamples.push_back(position->z);
        }
    }
    if (locatorSamples.size() >= 2) {
        const float rear = *std::min_element(locatorSamples.begin(), locatorSamples.end());
        const float front = *std::max_element(locatorSamples.begin(), locatorSamples.end());
        if (front - rear >= 0.5f) {
            return 0.5f * (front + rear);
        }
    }

    std::vector<float> samples;
    for (const fls::CarMesh &mesh : model.meshes) {
        if (!mesh.name.startsWith(QStringLiteral("wheel_"), Qt::CaseInsensitive)
            || mesh.positions.empty()) {
            continue;
        }
        double sum = 0.0;
        for (const fls::ModelVec3 &position : mesh.positions) {
            sum += mesh.boneTransform.transformPoint(position).z;
        }
        samples.push_back(static_cast<float>(sum / mesh.positions.size()));
    }
    if (samples.size() < 2) {
        return std::nullopt;
    }

    float rear = *std::min_element(samples.begin(), samples.end());
    float front = *std::max_element(samples.begin(), samples.end());
    for (int iteration = 0; iteration < 8; ++iteration) {
        double rearSum = 0.0;
        double frontSum = 0.0;
        int rearCount = 0;
        int frontCount = 0;
        for (float z : samples) {
            if (std::abs(z - rear) < std::abs(z - front)) {
                rearSum += z;
                ++rearCount;
            } else {
                frontSum += z;
                ++frontCount;
            }
        }
        if (rearCount > 0) {
            rear = static_cast<float>(rearSum / rearCount);
        }
        if (frontCount > 0) {
            front = static_cast<float>(frontSum / frontCount);
        }
    }
    if (front - rear < 0.5f) {
        return std::nullopt;
    }
    return 0.5f * (front + rear);
}

std::optional<std::pair<float, float>> longitudinalLocatorRange(
    const fls::CarModel &model, const fls::LiverySide &side) {
    if (side.xAxis != 2) {
        return std::nullopt;
    }
    const std::optional<fls::ModelVec3> front = locatorPosition(model, "carLocator_bumperF");
    const std::optional<fls::ModelVec3> rear = locatorPosition(model, "carLocator_bumperR");
    if (!front.has_value() || !rear.has_value()) {
        return std::nullopt;
    }
    const float sign = side.xSign * side.xScale;
    const float a = sign * front->z;
    const float b = sign * rear->z;
    if (std::abs(a - b) < 0.5f) {
        return std::nullopt;
    }
    return std::pair<float, float>{std::min(a, b), std::max(a, b)};
}

struct ProjectionAlignment {
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float offsetX = 0.0f;
    float offsetY = 0.0f;
    float pivotX = 0.5f;
    float pivotY = 0.5f;
};

ProjectionAlignment alignProjectionToMask(
    int sideIndex,
    const fls::LiverySide &side,
    const std::vector<fls::CarMesh> &meshes,
    float axlo,
    float axhi,
    float aylo,
    float ayhi,
    const std::optional<float> &longitudinalPivotZ,
    bool lockLongitudinalX) {
    ProjectionAlignment result;
    const int geometrySide = kMaskSlotGeometrySides[sideIndex];

    if (!side.mask.valid() || axhi <= axlo || ayhi <= aylo) {
        return result;
    }

    const float regionWidth = std::abs(side.right - side.left);
    const float regionHeight = std::abs(side.bottom - side.top);
    if (regionWidth < 1.0f || regionHeight < 1.0f) {
        return result;
    }
    constexpr int longEdge = 256;
    const int rasterWidth = regionWidth >= regionHeight
        ? longEdge
        : std::max(32, static_cast<int>(std::lround(longEdge * regionWidth / regionHeight)));
    const int rasterHeight = regionHeight >= regionWidth
        ? longEdge
        : std::max(32, static_cast<int>(std::lround(longEdge * regionHeight / regionWidth)));

    QImage geometry(rasterWidth, rasterHeight, QImage::Format_Grayscale8);
    geometry.fill(0);
    QPainter painter(&geometry);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Qt::white);
    painter.setRenderHint(QPainter::Antialiasing, false);

    const auto signedAxis = [&](const fls::ModelVec3 &point, bool xAxis) {
        const int axis = xAxis ? side.xAxis : side.yAxis;
        const float sign = xAxis ? side.xSign * side.xScale : side.ySign * side.yScale;
        return sign * axisOf(point, axis);
    };
    const float axisWidth = axhi - axlo;
    const float axisHeight = ayhi - aylo;
    const auto projectionPivot = [&](bool horizontal) {
        const int axis = horizontal ? side.xAxis : side.yAxis;
        if (sideIndex < 2 || sideIndex > 4 || axis != 2
            || !longitudinalPivotZ.has_value()) {
            return 0.5f;
        }
        const float sign = horizontal
            ? side.xSign * side.xScale
            : side.ySign * side.yScale;
        const float lo = horizontal ? axlo : aylo;
        const float span = horizontal ? axisWidth : axisHeight;
        return (sign * *longitudinalPivotZ - lo) / span;
    };
    result.pivotX = projectionPivot(true);
    result.pivotY = projectionPivot(false);
    for (size_t mi = 0; mi < meshes.size(); ++mi) {
        const fls::CarMesh &mesh = meshes[mi];
        if ((projectionSidesForMesh(mesh) & (1 << geometrySide)) == 0) {
            continue;
        }
        for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
            QPointF triangle[3];
            bool valid = true;
            bool haveNormals = true;
            float facing = 0.0f;
            for (int corner = 0; corner < 3; ++corner) {
                const quint32 index = mesh.indices[i + corner];
                if (index >= mesh.positions.size()) {
                    valid = false;
                    break;
                }
                const fls::ModelVec3 point =
                    mirroredCarSpace(mesh.boneTransform.transformPoint(mesh.positions[index]));
                const float x = (signedAxis(point, true) - axlo) / axisWidth;
                const float y = (signedAxis(point, false) - aylo) / axisHeight;
                triangle[corner] = QPointF(x * (rasterWidth - 1), y * (rasterHeight - 1));
                if (index < mesh.normals.size()) {
                    const fls::ModelVec3 normal =
                        mirroredCarSpace(mesh.boneTransform.transformVector(mesh.normals[index]));
                    facing += normal.x * kFacing[geometrySide].x()
                        + normal.y * kFacing[geometrySide].y()
                        + normal.z * kFacing[geometrySide].z();
                } else {
                    haveNormals = false;
                }
            }
            if (valid && (!haveNormals || facing > 0.0f)) {
                painter.drawPolygon(triangle, 3);
            }
        }
    }
    painter.end();

    const size_t rasterSize = static_cast<size_t>(rasterWidth) * rasterHeight;
    std::vector<uint8_t> source(rasterSize, 0);
    for (int y = 0; y < rasterHeight; ++y) {
        const uchar *row = geometry.constScanLine(y);
        for (int x = 0; x < rasterWidth; ++x) {
            source[static_cast<size_t>(y) * rasterWidth + x] = row[x] >= 128 ? 1 : 0;
        }
    }

    std::vector<uint8_t> target(rasterSize, 0);
    int targetCount = 0;
    for (int y = 0; y < rasterHeight; ++y) {
        const float v = (static_cast<float>(y) + 0.5f) / rasterHeight;
        const float canvasY = side.top + (side.bottom - side.top) * v;
        const float maskV = (512.0f - canvasY) / 1024.0f;
        const int maskY = std::clamp(
            static_cast<int>(std::lround(maskV * (side.mask.height - 1))), 0, side.mask.height - 1);
        for (int x = 0; x < rasterWidth; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / rasterWidth;
            const float canvasX = side.left + (side.right - side.left) * u;
            const float maskU = (canvasX + 1024.0f) / 2048.0f;
            const int maskX = std::clamp(
                static_cast<int>(std::lround(maskU * (side.mask.width - 1))), 0, side.mask.width - 1);
            const bool covered = side.mask.at(maskX, maskY) >= 128;
            target[static_cast<size_t>(y) * rasterWidth + x] = covered ? 1 : 0;
            targetCount += covered ? 1 : 0;
        }
    }
    if (targetCount == 0) {
        return result;
    }

    const auto boundaryPoints = [&](const std::vector<uint8_t> &image) {
        std::vector<QPoint> points;
        for (int y = 0; y < rasterHeight; ++y) {
            for (int x = 0; x < rasterWidth; ++x) {
                if (image[static_cast<size_t>(y) * rasterWidth + x] == 0) {
                    continue;
                }
                const bool boundary = x == 0 || y == 0 || x + 1 == rasterWidth
                    || y + 1 == rasterHeight
                    || image[static_cast<size_t>(y) * rasterWidth + x - 1] == 0
                    || image[static_cast<size_t>(y) * rasterWidth + x + 1] == 0
                    || image[static_cast<size_t>(y - 1) * rasterWidth + x] == 0
                    || image[static_cast<size_t>(y + 1) * rasterWidth + x] == 0;
                if (boundary) {
                    points.emplace_back(x, y);
                }
            }
        }
        return points;
    };

    const std::vector<QPoint> sourceBoundary = boundaryPoints(source);
    const std::vector<QPoint> targetBoundary = boundaryPoints(target);
    if (sourceBoundary.empty() || targetBoundary.empty()) {
        return result;
    }

    const float distanceLimit = std::max(6.0f, std::min(rasterWidth, rasterHeight) * 0.08f);
    const auto distanceField = [&](const std::vector<QPoint> &points) {
        std::vector<float> distance(rasterSize, distanceLimit);
        for (const QPoint &point : points) {
            distance[static_cast<size_t>(point.y()) * rasterWidth + point.x()] = 0.0f;
        }
        constexpr float diagonal = 1.41421356f;
        const auto relax = [&](int x, int y, int nx, int ny, float step) {
            if (nx < 0 || ny < 0 || nx >= rasterWidth || ny >= rasterHeight) {
                return;
            }
            float &value = distance[static_cast<size_t>(y) * rasterWidth + x];
            value = std::min(value,
                             distance[static_cast<size_t>(ny) * rasterWidth + nx] + step);
        };
        for (int y = 0; y < rasterHeight; ++y) {
            for (int x = 0; x < rasterWidth; ++x) {
                relax(x, y, x - 1, y, 1.0f);
                relax(x, y, x, y - 1, 1.0f);
                relax(x, y, x - 1, y - 1, diagonal);
                relax(x, y, x + 1, y - 1, diagonal);
            }
        }
        for (int y = rasterHeight - 1; y >= 0; --y) {
            for (int x = rasterWidth - 1; x >= 0; --x) {
                relax(x, y, x + 1, y, 1.0f);
                relax(x, y, x, y + 1, 1.0f);
                relax(x, y, x + 1, y + 1, diagonal);
                relax(x, y, x - 1, y + 1, diagonal);
            }
        }
        return distance;
    };
    const std::vector<float> sourceDistance = distanceField(sourceBoundary);
    const std::vector<float> targetDistance = distanceField(targetBoundary);

    const auto matchCost = [&](const ProjectionAlignment &alignment) {
        double sourceCost = 0.0;
        for (const QPoint &point : sourceBoundary) {
            const float x = static_cast<float>(point.x()) / (rasterWidth - 1);
            const float y = static_cast<float>(point.y()) / (rasterHeight - 1);
            const float tx = alignment.pivotX + alignment.offsetX
                + alignment.scaleX * (x - alignment.pivotX);
            const float ty = alignment.pivotY + alignment.offsetY
                + alignment.scaleY * (y - alignment.pivotY);
            if (tx < 0.0f || tx > 1.0f || ty < 0.0f || ty > 1.0f) {
                sourceCost += distanceLimit;
                continue;
            }
            const int px = std::clamp(static_cast<int>(std::lround(tx * (rasterWidth - 1))),
                                      0, rasterWidth - 1);
            const int py = std::clamp(static_cast<int>(std::lround(ty * (rasterHeight - 1))),
                                      0, rasterHeight - 1);
            sourceCost += targetDistance[static_cast<size_t>(py) * rasterWidth + px];
        }

        double targetCost = 0.0;
        for (const QPoint &point : targetBoundary) {
            const float x = static_cast<float>(point.x()) / (rasterWidth - 1);
            const float y = static_cast<float>(point.y()) / (rasterHeight - 1);
            const float sx = alignment.pivotX
                + (x - alignment.pivotX - alignment.offsetX) / alignment.scaleX;
            const float sy = alignment.pivotY
                + (y - alignment.pivotY - alignment.offsetY) / alignment.scaleY;
            if (sx < 0.0f || sx > 1.0f || sy < 0.0f || sy > 1.0f) {
                targetCost += distanceLimit;
                continue;
            }
            const int px = std::clamp(static_cast<int>(std::lround(sx * (rasterWidth - 1))),
                                      0, rasterWidth - 1);
            const int py = std::clamp(static_cast<int>(std::lround(sy * (rasterHeight - 1))),
                                      0, rasterHeight - 1);
            targetCost += sourceDistance[static_cast<size_t>(py) * rasterWidth + px];
        }
        return static_cast<float>(0.65 * sourceCost / sourceBoundary.size()
                                  + 0.35 * targetCost / targetBoundary.size());
    };

    const ProjectionAlignment initialAlignment = result;
    const float initialCost = matchCost(result);
    float bestCost = initialCost;
    float scaleStep = 0.025f;
    float offsetStep = 0.015f;
    for (int iteration = 0; iteration < 7; ++iteration) {
        for (int parameter = 0; parameter < 4; ++parameter) {
            if (lockLongitudinalX && (parameter == 0 || parameter == 2)) {
                continue;
            }
            ProjectionAlignment best = result;
            for (int direction = -2; direction <= 2; ++direction) {
                ProjectionAlignment candidate = result;
                float *value = parameter == 0 ? &candidate.scaleX
                    : parameter == 1 ? &candidate.scaleY
                    : parameter == 2 ? &candidate.offsetX
                                     : &candidate.offsetY;
                *value += direction * (parameter < 2 ? scaleStep : offsetStep);
                if (candidate.scaleX < 0.85f || candidate.scaleX > 1.15f
                    || candidate.scaleY < 0.85f || candidate.scaleY > 1.15f
                    || std::abs(candidate.offsetX) > 0.08f
                    || std::abs(candidate.offsetY) > 0.08f) {
                    continue;
                }
                const float candidateCost = matchCost(candidate);
                if (candidateCost < bestCost) {
                    bestCost = candidateCost;
                    best = candidate;
                }
            }
            result = best;
        }
        scaleStep *= 0.5f;
        offsetStep *= 0.5f;
    }
    if (bestCost > initialCost - 0.05f) {
        return initialAlignment;
    }
    return result;
}

struct LiveryProjectionData {
    std::array<QVector2D, fls::kLiverySideCount> minimum;
    std::array<QVector2D, fls::kLiverySideCount> maximum;
};

LiveryProjectionData buildLiveryProjectionData(
    const fls::CarModel &model, const fls::LiveryMaskSet &masks) {
    const UnwrapStageTimer timer(&UnwrapTimings::projection);
    std::array<float, fls::kLiverySideCount> minimumX;
    std::array<float, fls::kLiverySideCount> maximumX;
    std::array<float, fls::kLiverySideCount> minimumY;
    std::array<float, fls::kLiverySideCount> maximumY;
    minimumX.fill(std::numeric_limits<float>::max());
    minimumY.fill(std::numeric_limits<float>::max());
    maximumX.fill(std::numeric_limits<float>::lowest());
    maximumY.fill(std::numeric_limits<float>::lowest());

    const std::vector<fls::CarMesh> &projectionMeshes =
        model.liveryProjectionMeshes.empty()
        ? model.meshes
        : model.liveryProjectionMeshes;
    for (const fls::CarMesh &mesh : projectionMeshes) {
        if (mesh.positions.empty()) {
            continue;
        }
        const int candidateSides = projectionSidesForMesh(mesh);
        if (candidateSides == 0) {
            continue;
        }
        for (const fls::ModelVec3 &position : mesh.positions) {
            const fls::ModelVec3 world = mirroredCarSpace(
                mesh.boneTransform.transformPoint(position));
            for (int sideIndex = 0;
                 sideIndex < fls::kLiverySideCount;
                 ++sideIndex) {
                if ((candidateSides
                     & (1 << kMaskSlotGeometrySides[sideIndex])) == 0) {
                    continue;
                }
                const fls::LiverySide &side = masks.sides[sideIndex];
                const float x = sideAxisScale(side, true)
                    * axisOf(world, side.xAxis);
                const float y = sideAxisScale(side, false)
                    * axisOf(world, side.yAxis);
                minimumX[sideIndex] = std::min(minimumX[sideIndex], x);
                maximumX[sideIndex] = std::max(maximumX[sideIndex], x);
                minimumY[sideIndex] = std::min(minimumY[sideIndex], y);
                maximumY[sideIndex] = std::max(maximumY[sideIndex], y);
            }
        }
    }

    std::array<bool, fls::kLiverySideCount> locatorAnchored{};
    for (int sideIndex = 2; sideIndex <= 4; ++sideIndex) {
        if (const std::optional<std::pair<float, float>> range =
                longitudinalLocatorRange(model, masks.sides[sideIndex])) {
            minimumX[sideIndex] = range->first;
            maximumX[sideIndex] = range->second;
            locatorAnchored[sideIndex] = true;
        }
    }

    LiveryProjectionData projection;
    const std::optional<float> longitudinalPivotZ = wheelAxleMidpointZ(model);
    for (int sideIndex = 0;
         sideIndex < fls::kLiverySideCount;
         ++sideIndex) {
        const bool haveProjection = maximumX[sideIndex] > minimumX[sideIndex]
            && maximumY[sideIndex] > minimumY[sideIndex];
        if (!haveProjection) {
            projection.minimum[sideIndex] = QVector2D(-1.0f, -1.0f);
            projection.maximum[sideIndex] = QVector2D(1.0f, 1.0f);
            continue;
        }

        const ProjectionAlignment alignment = alignProjectionToMask(
            sideIndex, masks.sides[sideIndex], projectionMeshes,
            minimumX[sideIndex], maximumX[sideIndex],
            minimumY[sideIndex], maximumY[sideIndex],
            longitudinalPivotZ, locatorAnchored[sideIndex]);
        const float width = (maximumX[sideIndex] - minimumX[sideIndex])
            / alignment.scaleX;
        const float height = (maximumY[sideIndex] - minimumY[sideIndex])
            / alignment.scaleY;
        const float startX = alignment.pivotX + alignment.offsetX
            - alignment.scaleX * alignment.pivotX;
        const float startY = alignment.pivotY + alignment.offsetY
            - alignment.scaleY * alignment.pivotY;
        const float alignedMinimumX = minimumX[sideIndex] - startX * width;
        const float alignedMinimumY = minimumY[sideIndex] - startY * height;
        projection.minimum[sideIndex] = QVector2D(
            alignedMinimumX, alignedMinimumY);
        projection.maximum[sideIndex] = QVector2D(
            alignedMinimumX + width, alignedMinimumY + height);
    }

    return projection;
}

QPointF liverySectionPoint(const fls::LiverySide &side,
                           int sideIndex,
                           const QPointF &maskCanvasPoint) {

    return liveryMaskToSectionTransform(side, sideIndex).map(maskCanvasPoint);
}

QPainterPath liveryCoveragePath(const fls::LiverySide &side,
                                 int sideIndex) {
    QPainterPath path;
    path.setFillRule(Qt::WindingFill);
    if (!side.mask.valid()) {
        return path;
    }

    const fls::SwatchMask &mask = side.mask;
    const double pixelWidth = 2.0 * fls::kLiveryCanvasHalfWidth
        / mask.width;
    const double pixelHeight = 2.0 * fls::kLiveryCanvasHalfHeight
        / mask.height;
    for (int y = 0; y < mask.height; ++y) {
        int x = 0;
        while (x < mask.width) {
            while (x < mask.width && mask.at(x, y) < 128) {
                ++x;
            }
            const int runStart = x;
            while (x < mask.width && mask.at(x, y) >= 128) {
                ++x;
            }
            if (runStart == x) {
                continue;
            }

            const double left = runStart * pixelWidth
                - fls::kLiveryCanvasHalfWidth;
            const double right = x * pixelWidth
                - fls::kLiveryCanvasHalfWidth;
            const double top = fls::kLiveryCanvasHalfHeight
                - y * pixelHeight;
            const double bottom = top - pixelHeight;
            QPolygonF run;
            run.reserve(4);
            run.push_back(liverySectionPoint(
                side, sideIndex, QPointF(left, top)));
            run.push_back(liverySectionPoint(
                side, sideIndex, QPointF(right, top)));
            run.push_back(liverySectionPoint(
                side, sideIndex, QPointF(right, bottom)));
            run.push_back(liverySectionPoint(
                side, sideIndex, QPointF(left, bottom)));
            path.addPolygon(run);
            path.closeSubpath();
        }
    }

    return path;
}

QPointF projectedMaskPoint(const fls::CarMesh &mesh,
                           quint32 vertexIndex,
                           const fls::LiverySide &side,
                           int sideIndex,
                           const LiveryProjectionData &projection,
                           bool directUv) {
    if (directUv) {
        const fls::ModelVec2 &uv = mesh.uvChannels[mesh.liveryUvChannel][vertexIndex];
        const fls::TexCoordTransform &transform = mesh.texCoordTransforms[mesh.liveryUvChannel];
        const double width = side.mask.width > 0
            ? side.mask.width : 2.0 * fls::kLiveryCanvasHalfWidth;
        const double height = side.mask.height > 0
            ? side.mask.height : 2.0 * fls::kLiveryCanvasHalfHeight;
        const double u = (uv.u * transform.scaleU + transform.offsetU)
            * fls::kLiveryCanvasHalfWidth / width;
        const double v = (uv.v * transform.scaleV + transform.offsetV)
            * 2.0 * fls::kLiveryCanvasHalfHeight / height;

        return QPointF(
            u * 2.0 * fls::kLiveryCanvasHalfWidth
                - fls::kLiveryCanvasHalfWidth,
            fls::kLiveryCanvasHalfHeight
                - v * 2.0 * fls::kLiveryCanvasHalfHeight);
    }

    const fls::ModelVec3 world = mirroredCarSpace(
        mesh.boneTransform.transformPoint(mesh.positions[vertexIndex]));
    const QVector2D minimum = projection.minimum[sideIndex];
    const QVector2D maximum = projection.maximum[sideIndex];
    const QVector2D range = maximum - minimum;
    const double axisX = sideAxisScale(side, true)
        * axisOf(world, side.xAxis);
    const double axisY = sideAxisScale(side, false)
        * axisOf(world, side.yAxis);
    const double normalizedX = range.x() > 0.0f
        ? (axisX - minimum.x()) / range.x()
        : 0.0;
    const double normalizedY = range.y() > 0.0f
        ? (axisY - minimum.y()) / range.y()
        : 0.0;

    return QPointF(
        side.left + (side.right - side.left) * normalizedX,
        side.top + (side.bottom - side.top) * normalizedY);
}

struct ProjectedLiveryTriangle {
    std::array<QPointF, 3> points;
    std::array<quint32, 3> vertexIndices;
};

std::optional<ProjectedLiveryTriangle> projectLiveryTriangle(
    const fls::CarMesh &mesh, size_t indexOffset, const fls::LiverySide &side,
    int sideIndex, const LiveryProjectionData &projection, bool directUv) {
    ProjectedLiveryTriangle triangle;
    const int geometrySide = kMaskSlotGeometrySides[sideIndex];
    bool haveNormals = true;
    double facing = 0.0;

    for (int corner = 0; corner < 3; ++corner) {
        const quint32 vertexIndex = mesh.indices[indexOffset + corner];
        triangle.vertexIndices[corner] = vertexIndex;
        if (vertexIndex >= mesh.positions.size()) {
            return std::nullopt;
        }
        const QPointF maskPoint = projectedMaskPoint(mesh, vertexIndex, side, sideIndex, projection, directUv);
        triangle.points[corner] = liverySectionPoint(side, sideIndex, maskPoint);
        if (vertexIndex < mesh.normals.size()) {
            const fls::ModelVec3 normal = mirroredCarSpace(
                mesh.boneTransform.transformVector(mesh.normals[vertexIndex]));
            facing += normal.x * kFacing[geometrySide].x()
                + normal.y * kFacing[geometrySide].y()
                + normal.z * kFacing[geometrySide].z();
        } else {
            haveNormals = false;
        }
    }
    if (!directUv && haveNormals && facing <= 0.0) {
        return std::nullopt;
    }

    return triangle;
}

template<typename VisitTriangle>
void forEachProjectedLiveryTriangle(const fls::CarMesh &mesh, const fls::LiveryMaskSet &masks,
                                    const LiveryProjectionData &projection, int sideIndex,
                                    VisitTriangle visitTriangle) {
    if ((renderedLiverySidesForMesh(mesh) & (1 << sideIndex)) == 0
        || mesh.positions.empty() || mesh.indices.empty()) {
        return;
    }
    const fls::LiverySide &side = masks.sides[sideIndex];
    const bool directUv = hasDirectLiveryUv(mesh);

    for (size_t indexOffset = 0; indexOffset + 2 < mesh.indices.size(); indexOffset += 3) {
        const auto triangle = projectLiveryTriangle(mesh, indexOffset, side, sideIndex, projection, directUv);
        if (triangle) {
            visitTriangle(*triangle);
        }
    }
}

QPainterPath projectedLiveryGeometryPath(
    const std::vector<const fls::CarMesh *> &meshes,
    const fls::LiveryMaskSet &masks,
    const LiveryProjectionData &projection,
    int sideIndex) {
    const UnwrapStageTimer timer(&UnwrapTimings::geometry);
    QPainterPath path;
    path.setFillRule(Qt::WindingFill);
    for (const fls::CarMesh *mesh : meshes) {
        forEachProjectedLiveryTriangle(*mesh, masks, projection, sideIndex,
            [&](const ProjectedLiveryTriangle &triangle) {
                QPolygonF polygon;
                polygon.reserve(3);
                for (const QPointF &point : triangle.points) {
                    polygon.push_back(point);
                }
                path.addPolygon(polygon);
                path.closeSubpath();
            });
    }

    return path;
}

quint64 unwrapEdgeKey(quint32 first, quint32 second) {
    const quint32 minimum = std::min(first, second);
    const quint32 maximum = std::max(first, second);

    return (static_cast<quint64>(minimum) << 32) | maximum;
}

QPainterPath projectedLiveryWireframePath(
    const std::vector<const fls::CarMesh *> &meshes,
    const fls::LiveryMaskSet &masks,
    const LiveryProjectionData &projection,
    int sideIndex) {
    const UnwrapStageTimer timer(&UnwrapTimings::wireframe);
    QPainterPath path;
    for (const fls::CarMesh *mesh : meshes) {
        QSet<quint64> edges;
        forEachProjectedLiveryTriangle(*mesh, masks, projection, sideIndex,
            [&](const ProjectedLiveryTriangle &triangle) {
                for (int corner = 0; corner < 3; ++corner) {
                    const int nextCorner = (corner + 1) % 3;
                    const quint64 edge = unwrapEdgeKey(
                        triangle.vertexIndices[corner], triangle.vertexIndices[nextCorner]);
                    if (edges.contains(edge)) {
                        continue;
                    }
                    edges.insert(edge);
                    path.moveTo(triangle.points[corner]);
                    path.lineTo(triangle.points[nextCorner]);
                }
            });
    }

    return path;
}

Clipper2Lib::Paths64 unwrapClipperPaths(const QPainterPath &path) {
    const QList<QPolygonF> polygons = path.toSubpathPolygons();
    Clipper2Lib::Paths64 paths;
    paths.reserve(static_cast<size_t>(polygons.size()));
    for (const QPolygonF &polygon : polygons) {
        Clipper2Lib::Path64 sampled;
        sampled.reserve(static_cast<size_t>(polygon.size()));
        for (const QPointF &point : polygon) {
            sampled.emplace_back(
                std::llround(point.x() * kUnwrapPathScale),
                std::llround(point.y() * kUnwrapPathScale));
        }
        if (sampled.size() >= 3) {
            paths.push_back(std::move(sampled));
        }
    }

    return paths;
}

QPainterPath rdpUnwrapPath(const QPainterPath &geometry,
                           const Clipper2Lib::Paths64 &coverage) {
    const RegionPenLoopConversionOptions options;
    Clipper2Lib::Clipper64 clipper;
    Clipper2Lib::Paths64 clipped;
    if (geometry.isEmpty() || coverage.empty()) {
        return {};
    }
    {
        const UnwrapStageTimer timer(&UnwrapTimings::clipping);
        clipper.AddSubject(unwrapClipperPaths(geometry));
        clipper.AddClip(coverage);
        if (!clipper.Execute(Clipper2Lib::ClipType::Intersection,
                             Clipper2Lib::FillRule::NonZero, clipped)) {
            return {};
        }
    }

    QPainterPath path;
    path.setFillRule(Qt::WindingFill);
    for (const Clipper2Lib::Path64 &sampled : clipped) {
        if (sampled.size() < 3) {
            continue;
        }
        QPolygonF polygon;
        polygon.reserve(static_cast<qsizetype>(sampled.size()));
        for (const Clipper2Lib::Point64 &point : sampled) {
            polygon.push_back(QPointF(
                static_cast<double>(point.x) / kUnwrapPathScale,
                static_cast<double>(point.y) / kUnwrapPathScale));
        }
        const UnwrapStageTimer timer(&UnwrapTimings::curves);
        const QVector<PenPoint> points = fitClosedPolygonCubic(polygon, options.simplifyEpsilon);
        const PenContour contour = buildPenContour(points);
        if (contour.valid()) {
            path.addPath(contour.path);
        } else {
            path.addPolygon(polygon);
            path.closeSubpath();
        }
    }

    return path;
}

std::vector<uint8_t> upsampleCoverageMask(const fls::SwatchMask &mask, int dstW, int dstH) {
    if (!mask.valid() || dstW <= 0 || dstH <= 0) {
        return {};
    }
    if (mask.width == dstW && mask.height == dstH) {
        return mask.coverage;
    }

    std::vector<uint8_t> out(static_cast<size_t>(dstW) * dstH, 0);
    const float scaleX = static_cast<float>(mask.width) / static_cast<float>(dstW);
    const float scaleY = static_cast<float>(mask.height) / static_cast<float>(dstH);
    for (int y = 0; y < dstH; ++y) {
        const float sy = std::clamp((static_cast<float>(y) + 0.5f) * scaleY - 0.5f,
                                    0.0f,
                                    static_cast<float>(mask.height - 1));
        const int y0 = static_cast<int>(std::floor(sy));
        const int y1 = std::min(y0 + 1, mask.height - 1);
        const float fy = sy - static_cast<float>(y0);
        for (int x = 0; x < dstW; ++x) {
            const float sx = std::clamp((static_cast<float>(x) + 0.5f) * scaleX - 0.5f,
                                        0.0f,
                                        static_cast<float>(mask.width - 1));
            const int x0 = static_cast<int>(std::floor(sx));
            const int x1 = std::min(x0 + 1, mask.width - 1);
            const float fx = sx - static_cast<float>(x0);
            const auto at = [&](int ix, int iy) {
                return static_cast<float>(mask.coverage[static_cast<size_t>(iy) * mask.width + ix]);
            };
            const float top = at(x0, y0) * (1.0f - fx) + at(x1, y0) * fx;
            const float bottom = at(x0, y1) * (1.0f - fx) + at(x1, y1) * fx;
            out[static_cast<size_t>(y) * dstW + x] =
                static_cast<uint8_t>(std::clamp(std::lround(top * (1.0f - fy) + bottom * fy), 0L, 255L));
        }
    }
    return out;
}

} // namespace

bool isVisibleCarMesh(const fls::CarMesh &mesh, const QHash<int, int> &selections) {
    return visibleCarPart(mesh.carPartType, mesh.stockPart, mesh.partOptionIds, selections)
        && !isPrebakedLiveryMesh(mesh) && !isInteriorWindowShell(mesh) && !isCoarseInteriorLod(mesh);
}

bool usesManufacturerLivery(const fls::CarMesh &mesh) {
    return mesh.paintMaterialHash == fls::material_hashes::binding::kLegacyLiveryOverlay
        && mesh.material && mesh.material->legacySurface && mesh.material->legacySurface->manufacturerLivery;
}

QSet<quint64> carPaintableBindings(const fls::CarModel &model, int lodIndex,
                                 const QHash<int, int> &partSelections) {
    QSet<quint64> bindings;
    const auto collect = [&](const std::vector<fls::CarMesh> &meshes) {
        for (const auto &mesh : meshes) {
            if (!isVisibleCarMesh(mesh, partSelections)) continue;
            const auto hashes = paintMaterialHashes(mesh, isCockpitOnly(mesh));
            if (!hashes.empty() && meshHasSurfaceArea(mesh)) bindings.insert(hashes.front());
        }
    };
    collect(model.meshesForLod(lodIndex));
    collect(model.variantMeshesForLod(lodIndex));

    return bindings;
}

namespace {

std::vector<const fls::CarMesh *> meshPointers(
    const std::vector<fls::CarMesh> &meshes) {
    std::vector<const fls::CarMesh *> pointers;
    pointers.reserve(meshes.size());
    for (const fls::CarMesh &mesh : meshes) {
        pointers.push_back(&mesh);
    }
    return pointers;
}

CarUnwrapOverlay buildCarUnwrapOverlayForMeshes(
    const std::vector<const fls::CarMesh *> &meshes,
    const fls::LiveryMaskSet &masks,
    const LiveryProjectionData &projection,
    const UnwrapCoveragePaths &coveragePaths) {
    CarUnwrapOverlay overlay;
    for (int sideIndex = 0;
         sideIndex < fls::kLiverySideCount;
         ++sideIndex) {
        const QPainterPath geometry = projectedLiveryGeometryPath(
            meshes, masks, projection, sideIndex);
        overlay.sides[sideIndex].path = rdpUnwrapPath(
            geometry, coveragePaths[sideIndex]);
        overlay.sides[sideIndex].wireframe = projectedLiveryWireframePath(
            meshes, masks, projection, sideIndex);
    }
    return overlay;
}

} // namespace

CarUnwrapOverlay buildCarUnwrapOverlay(const fls::CarModel &model,
                                       const fls::LiveryMaskSet &masks,
                                       int lodIndex) {
    CarUnwrapOverlay overlay;
    if (model.meshes.empty() || !masks.valid()) {
        return overlay;
    }

    const LiveryProjectionData projection =
        buildLiveryProjectionData(model, masks);
    const std::vector<fls::CarMesh> &selectedMeshes =
        model.meshesForLod(lodIndex);
    const std::vector<const fls::CarMesh *> selectedMeshPointers =
        meshPointers(selectedMeshes);
    const std::vector<const fls::CarMesh *> baseMeshPointers =
        lodIndex > 0 ? meshPointers(model.meshes)
                     : std::vector<const fls::CarMesh *>{};
    for (int sideIndex = 0;
         sideIndex < fls::kLiverySideCount;
         ++sideIndex) {
        const QPainterPath coverage = liveryCoveragePath(
            masks.sides[sideIndex], sideIndex);
        QPainterPath geometry = projectedLiveryGeometryPath(
            selectedMeshPointers, masks, projection, sideIndex);
        if (geometry.isEmpty() && lodIndex > 0) {
            geometry = projectedLiveryGeometryPath(
                baseMeshPointers, masks, projection, sideIndex);
        }
        overlay.sides[sideIndex].path = rdpUnwrapPath(
            geometry, unwrapClipperPaths(coverage));
        overlay.sides[sideIndex].wireframe = projectedLiveryWireframePath(
            selectedMeshPointers, masks, projection, sideIndex);
        if (overlay.sides[sideIndex].wireframe.isEmpty()
            && lodIndex > 0) {
            overlay.sides[sideIndex].wireframe = projectedLiveryWireframePath(
                baseMeshPointers, masks, projection, sideIndex);
        }
    }

    return overlay;
}

namespace {

struct UnwrapMeshGroups {
    std::vector<const fls::CarMesh *> baseMeshes;
    QHash<int, std::vector<const fls::CarMesh *>> stockMeshes;
    QHash<int, QHash<int, std::vector<const fls::CarMesh *>>> optionMeshes;
};

UnwrapMeshGroups groupUnwrapMeshes(const fls::CarModel &model,
    const QSet<int> &selectablePartTypes, int lodIndex) {
    UnwrapMeshGroups groups;
    const auto categorize = [&](const std::vector<fls::CarMesh> &meshes) {
        for (const fls::CarMesh &mesh : meshes) {
            const bool selectable = selectablePartTypes.contains(mesh.carPartType)
                && !mesh.partOptionIds.empty();
            if (!selectable) {
                if (mesh.stockPart) {
                    groups.baseMeshes.push_back(&mesh);
                }
                continue;
            }
            if (mesh.stockPart) {
                groups.stockMeshes[mesh.carPartType].push_back(&mesh);
            }
            for (int optionId : mesh.partOptionIds) {
                groups.optionMeshes[mesh.carPartType][optionId].push_back(&mesh);
            }
        }
    };
    categorize(model.meshesForLod(lodIndex));
    categorize(model.variantMeshesForLod(lodIndex));

    return groups;
}

CarUnwrapOverlaySet buildUnwrapOverlaySet(
    const fls::CarModel &model, const fls::LiveryMaskSet &masks,
    const QSet<int> &selectablePartTypes, int lodIndex,
    const LiveryProjectionData &projection, const UnwrapCoveragePaths &coveragePaths) {
    const UnwrapMeshGroups groups = groupUnwrapMeshes(model, selectablePartTypes, lodIndex);
    CarUnwrapOverlaySet overlays;
    overlays.base = buildCarUnwrapOverlayForMeshes(
        groups.baseMeshes, masks, projection, coveragePaths);
    for (int partType : selectablePartTypes) {
        CarUnwrapPartOverlays partOverlays;
        const auto stock = groups.stockMeshes.constFind(partType);
        if (stock != groups.stockMeshes.cend()) {
            partOverlays.stock = buildCarUnwrapOverlayForMeshes(
                stock.value(), masks, projection, coveragePaths);
        }
        const auto options = groups.optionMeshes.constFind(partType);
        if (options != groups.optionMeshes.cend()) {
            for (auto option = options->cbegin(); option != options->cend(); ++option) {
                partOverlays.options.insert(
                    option.key(),
                    buildCarUnwrapOverlayForMeshes(
                        option.value(), masks, projection, coveragePaths));
            }
        }
        if (!partOverlays.stock.empty() || !partOverlays.options.isEmpty()) {
            overlays.parts.insert(partType, std::move(partOverlays));
        }
    }
    return overlays;
}

UnwrapCoveragePaths unwrapCoveragePaths(
    const fls::LiveryMaskSet &masks) {
    const UnwrapStageTimer timer(&UnwrapTimings::coverage);
    UnwrapCoveragePaths paths;
    for (int side = 0; side < fls::kLiverySideCount; ++side) {
        paths[side] = unwrapClipperPaths(liveryCoveragePath(masks.sides[side], side));
    }

    return paths;
}

} // namespace

CarUnwrapOverlaySet buildCarUnwrapOverlaySet(
    const fls::CarModel &model, const fls::LiveryMaskSet &masks,
    const QSet<int> &selectablePartTypes, int lodIndex) {
    if (model.meshes.empty() || !masks.valid()) {
        return {};
    }

    return buildUnwrapOverlaySet(model, masks, selectablePartTypes, lodIndex,
        buildLiveryProjectionData(model, masks), unwrapCoveragePaths(masks));
}

std::vector<CarUnwrapOverlaySet> buildCarUnwrapOverlaySets(
    const fls::CarModel &model, const fls::LiveryMaskSet &masks,
    const QSet<int> &selectablePartTypes, QJsonObject *timings,
    const std::function<bool()> &cancelled) {
    UnwrapTimings measured;
    const QScopedValueRollback<UnwrapTimings *> profiling(unwrapTimings, timings != nullptr ? &measured : nullptr);
    std::vector<CarUnwrapOverlaySet> overlays;
    if (model.meshes.empty() || !masks.valid()) {
        return overlays;
    }
    const LiveryProjectionData projection = buildLiveryProjectionData(model, masks);
    const UnwrapCoveragePaths coverage = unwrapCoveragePaths(masks);
    struct UnwrapGroup {
        std::vector<const fls::CarMesh *> meshes;
        CarUnwrapOverlay *overlay;
    };
    struct UnwrapJob {
        size_t group;
        int side;
    };
    std::vector<UnwrapGroup> groups;
    std::vector<UnwrapJob> jobs;
    overlays.resize(static_cast<size_t>(model.lodCount()));
    for (int lod = 0; lod < model.lodCount(); ++lod) {
        const UnwrapMeshGroups meshes = groupUnwrapMeshes(model, selectablePartTypes, lod);
        CarUnwrapOverlaySet &overlay = overlays[lod];
        for (int partType : selectablePartTypes) {
            CarUnwrapPartOverlays part;
            const auto options = meshes.optionMeshes.constFind(partType);
            if (options != meshes.optionMeshes.cend()) {
                for (auto option = options->cbegin(); option != options->cend(); ++option) {
                    part.options.insert(option.key(), {});
                }
            }
            overlay.parts.insert(partType, std::move(part));
        }
        groups.push_back({meshes.baseMeshes, &overlay.base});
        for (auto part = overlay.parts.begin(); part != overlay.parts.end(); ++part) {
            const auto stock = meshes.stockMeshes.constFind(part.key());
            if (stock != meshes.stockMeshes.cend()) {
                groups.push_back({stock.value(), &part->stock});
            }
            const auto options = meshes.optionMeshes.constFind(part.key());
            if (options != meshes.optionMeshes.cend()) {
                for (auto option = part->options.begin(); option != part->options.end(); ++option) {
                    groups.push_back({options->value(option.key()), &option.value()});
                }
            }
        }
    }
    for (size_t group = 0; group < groups.size(); ++group) {
        for (int side = 0; side < fls::kLiverySideCount; ++side) {
            jobs.push_back({group, side});
        }
    }
    const int workerCount = std::min(static_cast<int>(jobs.size()),
        std::max(1, QThread::idealThreadCount()));
    std::vector<UnwrapTimings> workerTimings(static_cast<size_t>(workerCount));
    std::atomic<size_t> nextJob = 0;
    std::vector<std::future<void>> workers;
    workers.reserve(static_cast<size_t>(workerCount));
    for (int worker = 0; worker < workerCount; ++worker) {
        workers.push_back(std::async(std::launch::async, [&, worker]() {
            const QScopedValueRollback<UnwrapTimings *> profiling(
                unwrapTimings, timings != nullptr ? &workerTimings[worker] : nullptr);
            for (size_t index = nextJob.fetch_add(1); index < jobs.size(); index = nextJob.fetch_add(1)) {
                if (cancelled && cancelled()) {
                    break;
                }
                const UnwrapJob &job = jobs[index];
                const UnwrapGroup &group = groups[job.group];
                CarUnwrapSide &side = group.overlay->sides[job.side];
                const QPainterPath geometry = projectedLiveryGeometryPath(group.meshes, masks, projection, job.side);
                side.path = rdpUnwrapPath(geometry, coverage[job.side]);
                side.wireframe = projectedLiveryWireframePath(group.meshes, masks, projection, job.side);
            }
        }));
    }
    for (std::future<void> &worker : workers) {
        worker.get();
    }
    for (CarUnwrapOverlaySet &overlay : overlays) {
        for (auto part = overlay.parts.begin(); part != overlay.parts.end();) {
            part = part->stock.empty() && part->options.isEmpty() ? overlay.parts.erase(part) : ++part;
        }
    }
    for (const UnwrapTimings &worker : workerTimings) {
        measured.geometry += worker.geometry;
        measured.clipping += worker.clipping;
        measured.curves += worker.curves;
        measured.wireframe += worker.wireframe;
    }
    if (timings != nullptr) {
        *timings = {{QStringLiteral("workers"), workerCount},
                    {QStringLiteral("jobs"), static_cast<qint64>(jobs.size())},
                    {QStringLiteral("projection_ms"), measured.projection},
                    {QStringLiteral("coverage_ms"), measured.coverage},
                    {QStringLiteral("geometry_ms"), measured.geometry},
                    {QStringLiteral("clipping_ms"), measured.clipping},
                    {QStringLiteral("curve_fitting_ms"), measured.curves},
                    {QStringLiteral("wireframe_ms"), measured.wireframe}};
    }

    return overlays;
}

void CarModelRenderer::setLivery(const fls::CarModel &model, const fls::LiveryMaskSet &masks) {
    clearLivery();
    if (!initialized_ || !masks.valid()) {
        return;
    }
    QOpenGLContext *context = QOpenGLContext::currentContext();
    if (context == nullptr) {
        return;
    }

    int sourceW = 0, sourceH = 0;
    for (int s = 0; s < kLiverySideCount; ++s) {
        const fls::SwatchMask &m = masks.sides[s].mask;
        if (m.valid()) {
            sourceW = m.width;
            sourceH = m.height;
            break;
        }
    }
    if (sourceW == 0 || sourceH == 0) {
        return;
    }
    directUvScale_ = QVector2D(
        fls::kLiveryCanvasHalfWidth / static_cast<float>(sourceW),
        2.0f * fls::kLiveryCanvasHalfHeight / static_cast<float>(sourceH));
    const int texW = sourceW * kMaskTextureScale;
    const int texH = sourceH * kMaskTextureScale;
    const LiveryProjectionData projection =
        buildLiveryProjectionData(model, masks);

    QOpenGLExtraFunctions *ext = context->extraFunctions();
    QOpenGLFunctions *fns = context->functions();

    fns->glGenTextures(1, &sideMaskArray_);
    fns->glBindTexture(GL_TEXTURE_2D_ARRAY, sideMaskArray_);
    ext->glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R8, texW, texH, kLiverySideCount,
                      0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
    fns->glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    fns->glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    fns->glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    fns->glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    fns->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    const std::vector<uint8_t> empty(static_cast<size_t>(texW) * texH, 0);
    sideAxis_.reserve(kLiverySideCount);
    sideEMin_.reserve(kLiverySideCount);
    sideEMax_.reserve(kLiverySideCount);
    sideRegion_.reserve(kLiverySideCount);
    sideFacing_.reserve(kLiverySideCount);
    for (int s = 0; s < kLiverySideCount; ++s) {
        const fls::LiverySide &side = masks.sides[s];
        const fls::SwatchMask &m = side.mask;
        const bool haveMask = m.valid() && m.width == sourceW && m.height == sourceH;
        std::vector<uint8_t> upsampled;
        const uint8_t *maskData = empty.data();
        if (haveMask) {
            upsampled = upsampleCoverageMask(m, texW, texH);
            if (!upsampled.empty()) {
                maskData = upsampled.data();
            }
        }
        ext->glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, s, texW, texH, 1,
                             GL_RED, GL_UNSIGNED_BYTE,
                             maskData);

        sideAxis_.append(QVector4D(static_cast<float>(side.xAxis),
                                   static_cast<float>(side.yAxis),
                                   sideAxisScale(side, true),
                                   sideAxisScale(side, false)));
        sideEMin_.append(projection.minimum[s]);
        sideEMax_.append(projection.maximum[s]);

        sideRegion_.append(QVector4D(side.left, side.right, side.top, side.bottom));
        sideFacing_.append(kFacing[kMaskSlotGeometrySides[s]]);
    }
    fns->glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    sideCount_ = kLiverySideCount;
}

void CarModelRenderer::setPackedPaintRegions(const QVector<QVector4D> &regions) {
    packedPaintRegions_ = regions.size() == sideCount_ ? regions : QVector<QVector4D>{};
}

void CarModelRenderer::uploadModel(const fls::CarModel &model, int lodIndex,
                                    const fls::ManufacturerColorPalette *manufacturerColors) {
    if (!initialized_) {
        return;
    }
    clearModel();
    paintDiagnosticsLogged_ = false;
    const std::vector<fls::CarMesh> &stockMeshes = model.meshesForLod(lodIndex);
    const std::vector<fls::CarMesh> &variantMeshes = model.variantMeshesForLod(lodIndex);
    std::vector<const fls::CarMesh *> renderMeshes;
    renderMeshes.reserve(stockMeshes.size() + variantMeshes.size());
    const auto appendRenderableMeshes = [&renderMeshes](const std::vector<fls::CarMesh> &meshes) {
        for (const fls::CarMesh &mesh : meshes) {
            if (!isPrebakedLiveryMesh(mesh)) {
                renderMeshes.push_back(&mesh);
            }
        }
    };
    appendRenderableMeshes(stockMeshes);
    appendRenderableMeshes(variantMeshes);

    const auto textureKey = [](const std::shared_ptr<const fls::ModelMaterialTexture> &texture,
                               bool srgb) {
        return QString::number(reinterpret_cast<quintptr>(texture.get()), 16)
            + (srgb ? QLatin1String("|s") : QLatin1String("|l"));
    };
    QSet<QString> requiredTextureKeys;
    qsizetype missingTextureBytes = 0;
    const auto requireTexture = [&](const std::shared_ptr<const fls::ModelMaterialTexture> &texture,
                                    bool srgb) {
        if (!texture || !texture->image.valid()) {
            return;
        }
        const QString key = textureKey(texture, srgb);
        if (requiredTextureKeys.contains(key)) {
            return;
        }
        requiredTextureKeys.insert(key);
        if (!materialTextureCache_.contains(key)) {
            missingTextureBytes += static_cast<qsizetype>(texture->image.rgba.size());
        }
    };
    for (const fls::CarMesh *meshPtr : renderMeshes) {
        const fls::CarMesh &mesh = *meshPtr;
        if (!mesh.material) {
            continue;
        }
        requireTexture(mesh.material->diffuseTexture, false);
        requireTexture(mesh.material->alphaTexture, false);
        requireTexture(mesh.material->normalTexture, false);
        requireTexture(mesh.material->tireHeightTexture, false);
        requireTexture(mesh.material->surfaceTexture, false);
        requireTexture(mesh.material->glossTexture, false);
        requireTexture(mesh.material->metalBlendMaskTexture, false);
        requireTexture(mesh.material->emissiveTexture, true);
        requireTexture(mesh.material->emissiveMaskTexture, false);
        requireTexture(mesh.material->glassTintTexture, false);
        requireTexture(mesh.material->weaveMaskTexture, false);
    }
    if (manufacturerColors != nullptr) {
        for (const auto &color : manufacturerColors->colors) {
            if (color.liveryMaterial) requireTexture(color.liveryMaterial->diffuseTexture, false);
        }
    }
    constexpr qsizetype textureCacheBudget = 256ll * 1024 * 1024;
    if (materialTextureCacheBytes_ + missingTextureBytes > textureCacheBudget) {
        QOpenGLContext *context = QOpenGLContext::currentContext();
        QOpenGLFunctions *functions = context ? context->functions() : nullptr;
        for (auto it = materialTextureCache_.begin();
             it != materialTextureCache_.end()
             && materialTextureCacheBytes_ + missingTextureBytes > textureCacheBudget;) {
            if (requiredTextureKeys.contains(it.key())) {
                ++it;
                continue;
            }
            if (functions) {
                functions->glDeleteTextures(1, &it->id);
            }
            materialTextureCacheBytes_ -= it->bytes;
            it = materialTextureCache_.erase(it);
        }
    }

    const auto uploadTexture = [&](const std::shared_ptr<const fls::ModelMaterialTexture> &texture,
                                   bool srgb) {
        if (!texture || !texture->image.valid()) {
            return GLuint{0};
        }
        const QString key = textureKey(texture, srgb);
        if (const auto it = materialTextureCache_.constFind(key);
            it != materialTextureCache_.cend()) {
            return it->id;
        }
        QOpenGLContext *context = QOpenGLContext::currentContext();
        if (context == nullptr) {
            return GLuint{0};
        }
        QOpenGLFunctions *functions = context->functions();
        QOpenGLExtraFunctions *extra = context->extraFunctions();
        GLuint id = 0;
        functions->glGenTextures(1, &id);
        functions->glBindTexture(GL_TEXTURE_2D, id);
        functions->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        configureTextureAnisotropy(context);
        functions->glTexImage2D(
            GL_TEXTURE_2D, 0, srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8,
            texture->image.width, texture->image.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
            texture->image.rgba.data());
        extra->glGenerateMipmap(GL_TEXTURE_2D);
        functions->glBindTexture(GL_TEXTURE_2D, 0);
        MaterialTextureCacheEntry entry;
        entry.source = texture;
        entry.id = id;
        entry.bytes = static_cast<qsizetype>(texture->image.rgba.size());
        materialTextureCacheBytes_ += entry.bytes;
        materialTextureCache_.insert(key, std::move(entry));
        return id;
    };

    if (manufacturerColors != nullptr) {
        manufacturerLiveryTextures_.reserve(manufacturerColors->colors.size());
        for (const auto &color : manufacturerColors->colors) {
            manufacturerLiveryTextures_.append(color.liveryMaterial
                ? uploadTexture(color.liveryMaterial->diffuseTexture, false) : 0);
        }
    }

    for (size_t mi = 0; mi < renderMeshes.size(); ++mi) {
        const fls::CarMesh &mesh = *renderMeshes[mi];
        if (mesh.positions.empty() || mesh.indices.empty()) {
            continue;
        }
        if (isInteriorWindowShell(mesh)) {
            continue;
        }
        if (isCoarseInteriorLod(mesh)) {
            continue;
        }

        const bool directLiveryUv = hasDirectLiveryUv(mesh);
        const auto *uv = directLiveryUv ? &mesh.uvChannels[mesh.liveryUvChannel] : nullptr;
        const bool cockpitOnly = isCockpitOnly(mesh);
        const bool brakeRotor = isBrakeRotorMesh(mesh);
        const bool windowGlass = isWindowGlassMaterial(mesh);
        const fls::TexCoordTransform uvTransform = directLiveryUv
            ? mesh.texCoordTransforms[mesh.liveryUvChannel] : fls::TexCoordTransform{};
        const fls::ModelMaterial *materialData = mesh.material.get();
        const bool glassSurface = materialData && materialData->glass;
        const auto *legacySurface = materialData && materialData->legacySurface
            ? &*materialData->legacySurface : nullptr;
        const auto *metalBlend = legacySurface && legacySurface->metalBlend ? &*legacySurface->metalBlend : nullptr;
        const bool glossReflectance = metalBlend && metalBlend->mode == fls::LegacyMetalBlendMode::GlossReflectance;
        const auto *weave = materialData && materialData->weave ? &*materialData->weave : nullptr;
        const fls::MaterialUvMapping materialMapping = materialData
            ? fls::MaterialUvMapping{{materialData->uTiling, materialData->vTiling},
                std::max(materialData->materialUvChannel, 0),
                materialData->uvOrientationDegrees}
            : fls::MaterialUvMapping{};
        const fls::MaterialUvMapping firstChannel;
        const MeshTextureCoordinates materialUv(mesh, materialData
            ? materialData->diffuseUv.value_or(materialMapping) : materialMapping);
        const bool manufacturerLivery = usesManufacturerLivery(mesh);
        if (manufacturerLivery && !materialUv.valid()) continue;
        const MeshTextureCoordinates normalUv(mesh, materialData
            ? materialData->normalUv.value_or(materialMapping) : materialMapping);
        const auto opacityMapping = materialData
            ? materialData->alphaUv.value_or(glassSurface ? firstChannel : materialMapping) : materialMapping;
        const bool usesMetalBlendTexture = glossReflectance
            || (metalBlend && metalBlend->mode == fls::LegacyMetalBlendMode::SeparateMasks);
        const MeshTextureCoordinates alphaUv(mesh, usesMetalBlendTexture
            ? metalBlend->maskUv : opacityMapping);
        const MeshTextureCoordinates emissionUv(mesh, materialData
            ? materialData->emissiveUv.value_or(firstChannel) : firstChannel);
        const MeshTextureCoordinates emissionMaskUv(mesh, materialData
            ? materialData->emissiveMaskUv.value_or(firstChannel) : firstChannel);
        const MeshTextureCoordinates glassTintUv(mesh, materialData
            ? (glossReflectance ? materialData->surfaceUv : materialData->glassTintUv).value_or(firstChannel) : firstChannel);
        const auto surfaceMapping = materialData
            ? materialData->surfaceUv.value_or(materialMapping) : materialMapping;
        const MeshTextureCoordinates surfaceUv(mesh, legacySurface && materialData->glossTexture
            ? legacySurface->glossUv : surfaceMapping);
        const fls::MaterialUvMapping secondChannel{.channel = 1};
        const MeshTextureCoordinates finishFirstUv(mesh, firstChannel);
        const MeshTextureCoordinates finishSecondUv(mesh, secondChannel);
        const auto *finishTangents = mesh.tangentChannels.size() > 1
            && mesh.tangentChannels[1].size() == mesh.positions.size() ? &mesh.tangentChannels[1] : nullptr;

        std::vector<float> interleaved;
        interleaved.reserve(mesh.positions.size() * kMaterialVertexComponents);
        for (size_t i = 0; i < mesh.positions.size(); ++i) {
            const fls::ModelVec3 &p = mesh.positions[i];
            const fls::ModelVec3 &n = i < mesh.normals.size() ? mesh.normals[i] : fls::ModelVec3{0.0f, 1.0f, 0.0f};
            interleaved.push_back(p.x);
            interleaved.push_back(p.y);
            interleaved.push_back(p.z);
            interleaved.push_back(n.x);
            interleaved.push_back(n.y);
            interleaved.push_back(n.z);
            if (uv != nullptr) {
                interleaved.push_back((*uv)[i].u * uvTransform.scaleU + uvTransform.offsetU);
                interleaved.push_back((*uv)[i].v * uvTransform.scaleV + uvTransform.offsetV);
            } else {
                interleaved.push_back(0.0f);
                interleaved.push_back(0.0f);
            }
            materialUv.append(interleaved, i);
            finishFirstUv.append(interleaved, i);
            finishSecondUv.append(interleaved, i);
            const auto tangent = finishTangents != nullptr ? (*finishTangents)[i] : fls::ModelVec4{};
            interleaved.insert(interleaved.end(), {tangent.x, tangent.y, tangent.z, tangent.w});
            normalUv.append(interleaved, i);
            alphaUv.append(interleaved, i);
            emissionUv.append(interleaved, i);
            emissionMaskUv.append(interleaved, i);
            glassTintUv.append(interleaved, i);
            surfaceUv.append(interleaved, i);
        }

        auto buffers = std::make_unique<MeshBuffers>();
        buffers->materialColor = kDefaultMaterialColor;
        buffers->name = mesh.name;
        buffers->materialName = mesh.materialName;
        buffers->carPartType = mesh.carPartType;
        buffers->stockPart = mesh.stockPart;
        buffers->partOptionIds = mesh.partOptionIds;
        buffers->indexCount = static_cast<int>(mesh.indices.size());
        buffers->hasDirectLiveryUv = directLiveryUv;
        buffers->finishUvChannels = (finishFirstUv.valid() ? 1 << firstChannel.channel : 0)
            | (finishSecondUv.valid() ? 1 << secondChannel.channel : 0);
        buffers->bodyPaint = isBodyPaintMesh(mesh)
            && !cockpitOnly && !brakeRotor;
        buffers->windowGlass = windowGlass;
        buffers->allowedSides = cockpitOnly ? 0 : renderedLiverySidesForMesh(mesh);
        buffers->applyLivery = buffers->allowedSides != 0;
        buffers->manufacturerLivery = manufacturerLivery;
        if (buffers->bodyPaint && fls::material_hashes::binding::isFactoryLiveryBinding(mesh.paintMaterialHash)) {
            buffers->stripeBinding = mesh.paintMaterialHash;
        }
        buffers->paintMaterialHashes = paintMaterialHashes(mesh, cockpitOnly);
        if (mesh.material) {
            buffers->hasMaterialColor = mesh.material->hasBaseColor;
            buffers->materialColor = QVector3D(
                linearToDisplay(mesh.material->baseColor[0]),
                linearToDisplay(mesh.material->baseColor[1]),
                linearToDisplay(mesh.material->baseColor[2]));
            buffers->emissiveColor = QVector3D(
                mesh.material->emissiveColor[0], mesh.material->emissiveColor[1], mesh.material->emissiveColor[2]);
            buffers->emissiveIntensity = mesh.material->emissiveIntensity;
            buffers->gloss = mesh.material->gloss;
            if (mesh.material->hasMetallic) {
                buffers->metallic = mesh.material->metallic;
            }
            buffers->alpha = mesh.material->opacity;
            buffers->normalIntensity = legacySurface || materialData->surfaceUv ? mesh.material->normalIntensity
                : std::max(mesh.material->normalIntensity, 0.0f);
            buffers->roughnessShift = mesh.material->roughnessShift;
            buffers->diffuseAlpha = mesh.material->useDiffuseAlpha.value_or(
                legacySurface ? legacySurface->diffuseAlpha : buffers->diffuseAlpha);
            if (legacySurface) {
                buffers->authoredPaintSurface = legacySurface->paintColorTexture
                    || (isWheelPaintMesh(mesh) && mesh.material->resolvedFromResource);
                buffers->paintColorTexture = legacySurface->paintColorTexture;
                buffers->opacityCutout = legacySurface->opacityCutout;
                buffers->opacityFromAlpha = legacySurface->opacityFromAlpha;
                buffers->glossRange = QVector2D(legacySurface->glossRange[0], legacySurface->glossRange[1]);
            }
            if (metalBlend) {
                buffers->nativeMetalBlendMode = static_cast<int>(metalBlend->mode);
                buffers->metalBlendOpacityFromNormal = metalBlend->opacityFromNormalAlpha;
                buffers->usesReflectanceMask = metalBlend->usesReflectanceMask;
                buffers->nativeOcclusionChannels = (metalBlend->usesAmbientOcclusion ? 1 : 0)
                    | (metalBlend->usesSpecularOcclusion ? 2 : 0);
                buffers->unmaskedReflectance = QVector3D(
                    metalBlend->unmaskedReflectance[0], metalBlend->unmaskedReflectance[1], metalBlend->unmaskedReflectance[2]);
                buffers->maskedReflectance = QVector3D(
                    metalBlend->maskedReflectance[0], metalBlend->maskedReflectance[1], metalBlend->maskedReflectance[2]);
                buffers->outerMetalSurface = QVector4D(
                    metalBlend->outerReflectance[0], metalBlend->outerReflectance[1], metalBlend->outerReflectance[2],
                    metalBlend->outerGloss);
            }
            if (weave) {
                buffers->authoredPaintSurface = true;
                buffers->nativeWeaveMode = weave->maskedLivery ? 2 : 1;
                buffers->weaveTintA = displayColor(weave->tintA);
                buffers->weaveTintB = displayColor(weave->tintB);
                if (normalUv.valid()) buffers->weaveMaskTexture = uploadTexture(mesh.material->weaveMaskTexture, false);
            }
            buffers->tintedEmission = mesh.material->usesTintedEmission;
            buffers->glassSurface = glassSurface;
            if (glassSurface) {
                const auto &opacity = mesh.material->glassOpacity;
                buffers->alpha = opacity.primary.value_or(buffers->alpha);
                if (opacity.secondary && (opacity.dualOpacity || opacity.interpolateAlphaTexture)) {
                    buffers->glassOpacityBlend = QVector4D(*opacity.secondary, opacity.maskMin,
                        opacity.maskMax, opacity.interpolateAlphaTexture ? 2.0f : 1.0f);
                }
            }
            if (materialUv.valid()) {
                buffers->diffuseTexture = uploadTexture(mesh.material->diffuseTexture, false);
            }
            if (glossReflectance ? glassTintUv.valid() : surfaceUv.valid()) {
                buffers->surfaceTexture = uploadTexture(mesh.material->surfaceTexture, false);
            }
            if (surfaceUv.valid()) {
                buffers->glossTexture = uploadTexture(mesh.material->glossTexture, false);
            }
            if (normalUv.valid()) {
                buffers->normalTexture = uploadTexture(mesh.material->normalTexture, false);
                buffers->tireHeightTexture = uploadTexture(mesh.material->tireHeightTexture, false);
            }
            if (alphaUv.valid()) {
                buffers->alphaTexture = uploadTexture(mesh.material->alphaTexture, false);
                buffers->metalBlendMaskTexture = uploadTexture(mesh.material->metalBlendMaskTexture, false);
            }
            if (emissionUv.valid() && mesh.material->emissionEnabled.value_or(true)) {
                buffers->emissiveTexture = uploadTexture(mesh.material->emissiveTexture, true);
            }
            if (emissionMaskUv.valid() && mesh.material->emissionEnabled.value_or(true)) {
                buffers->emissiveMaskTexture = uploadTexture(mesh.material->emissiveMaskTexture, false);
            }
            if (glassTintUv.valid()) {
                buffers->glassTintTexture = uploadTexture(mesh.material->glassTintTexture, false);
                if (buffers->glassTintTexture != 0) {
                    buffers->glassTintMode = (mesh.material->useGlassTintMask ? 1 : 0)
                        | (mesh.material->useGlassTintForOpacity ? 2 : 0);
                    buffers->glassTintMultiplier = mesh.material->glassTintMultiplier;
                }
            }
            if (!mesh.material->emissionEnabled.value_or(true)) buffers->emissiveIntensity = 0.0f;
            if (buffers->diffuseTexture != 0 && !buffers->hasMaterialColor) {
                buffers->hasMaterialColor = true;
                buffers->materialColor = kTextureMaterialColor;
            }
        }
        if (buffers->bodyPaint) {
            buffers->hasMaterialColor = false;
        }
        const bool resolvedMaterial = mesh.material && mesh.material->resolvedFromResource;
        const std::optional<WheelMaterialFallback> wheel = wheelMaterialFallback(mesh);
        const std::optional<MaterialFallback> material = exteriorMaterialFallback(mesh);
        QString wheelPath = mesh.sourceModelPath.toLower();
        wheelPath.replace(QLatin1Char('\\'), QLatin1Char('/'));
        const bool tire = mesh.isTire();
        if (tire) {
            if (!buffers->hasMaterialColor) {
                buffers->hasMaterialColor = true;
                buffers->materialColor = kTireRubberColor;
            }
            buffers->gloss = kTireGloss;
            buffers->metallic = 0.0f;
            buffers->alpha = 1.0f;
        } else if (wheel) {
            if (!buffers->hasMaterialColor) {
                buffers->hasMaterialColor = true;
                buffers->materialColor = wheel->color;
            }
            if (!resolvedMaterial) {
                buffers->gloss = wheel->gloss;
                buffers->metallic = wheel->metallic;
            }
        } else if (material) {
            const float brightestColor = std::max({buffers->materialColor.x(),
                                                   buffers->materialColor.y(),
                                                   buffers->materialColor.z()});
            if (!buffers->hasMaterialColor
                || (!legacySurface && !weave && brightestColor < material->minimumColor)) {
                buffers->hasMaterialColor = true;
                buffers->materialColor = material->color;
            }
            if (!resolvedMaterial) {
                buffers->gloss = material->gloss;
                buffers->metallic = material->metallic;
            }
        }
        if (cockpitOnly && !buffers->hasMaterialColor) {
            buffers->hasMaterialColor = true;
            buffers->materialColor = kDefaultMaterialColor;
        }
        if (isLampSurface(mesh)) {
            const QString material = materialIdentity(mesh);
            const QString resource = materialResourceIdentity(mesh);
            const QString materialClass = resource.isEmpty() ? material : resource;
            const QString name = mesh.name.toLower();
            const bool emitter = isLampEmitterMaterial(mesh);
            const bool glass = name.contains(QStringLiteral("glass"))
                || name.contains(QStringLiteral("lens"))
                || material.startsWith(QStringLiteral("gls"))
                || material.contains(QStringLiteral("|gls"))
                || material.contains(QStringLiteral("glass"));
            if (!resolvedMaterial && materialClass.contains(QStringLiteral("chrome"))) {
                buffers->hasMaterialColor = true;
                buffers->materialColor = kLampChromeColor;
                buffers->gloss = 0.94f;
                buffers->metallic = 1.0f;
            }
            const bool authoredGlass = mesh.material && mesh.material->glassOpacity.primary.has_value();
            if (glass) {
                buffers->alpha = fls::lampGlassPreviewOpacity(
                    mesh.material.get(), material.contains(QStringLiteral("colored")));
            }
            if (glass && !authoredGlass) {
                buffers->hasMaterialColor = true;
                if (buffers->materialColor == kDefaultMaterialColor) {
                    buffers->materialColor = kLampGlassColor;
                }
                buffers->gloss = 0.96f;
                buffers->metallic = 0.0f;
            }
            const bool authoredEmission = mesh.material && (mesh.material->usesTintedEmission
                || mesh.material->emissionEnabled.has_value() || buffers->emissiveTexture != 0);
            if (emitter && !authoredEmission) {
                if (buffers->emissiveColor.lengthSquared() < 0.000001f) {
                    if (name.contains(QStringLiteral("tail"))) {
                        buffers->emissiveColor = kTailLampEmissionColor;
                    } else if (name.contains(QStringLiteral("marker"))
                               || name.contains(QStringLiteral("indicator"))) {
                        buffers->emissiveColor = kIndicatorEmissionColor;
                    } else {
                        buffers->emissiveColor = kHeadLampEmissionColor;
                    }
                }
                if (buffers->emissiveIntensity <= 0.0f) {
                    buffers->emissiveIntensity = 1.0f;
                }
                buffers->hasMaterialColor = true;
                buffers->materialColor = buffers->emissiveColor * 0.10f;
                buffers->gloss = 0.84f;
                if (!authoredGlass && material.contains(QStringLiteral("lightbulb"))) {
                    buffers->alpha = 0.52f;
                }
            } else if (!authoredEmission && !glassSurface) {
                buffers->emissiveIntensity = 0.0f;
            }
        }
        if (windowGlass && buffers->alpha >= 0.995f) {
            buffers->alpha = 0.42f;
        }
        buffers->translucent = buffers->alpha < 0.995f || (buffers->stripeBinding != 0 && buffers->alphaTexture != 0)
            || (buffers->opacityCutout && (buffers->alphaTexture != 0
                || (buffers->diffuseAlpha && (buffers->diffuseTexture != 0 || buffers->manufacturerLivery))));
        buffers->normalAlphaCoverage = !buffers->translucent && !buffers->glassSurface
            && buffers->metalBlendOpacityFromNormal && buffers->normalTexture != 0;
        buffers->doubleSided = tire || wheelPath.contains(QStringLiteral("/wheels/"))
            || mesh.name.startsWith(QStringLiteral("wheel"), Qt::CaseInsensitive);

        buffers->model = carMeshModelMatrix(mesh);

        QVector3D center;
        for (const fls::ModelVec3 &p : mesh.positions) {
            const fls::ModelVec3 wp =
                mirroredCarSpace(mesh.boneTransform.transformPoint(p));
            center += QVector3D(wp.x, wp.y, wp.z);
        }
        center /= static_cast<float>(mesh.positions.size());
        buffers->center = center;

        uploadCarMeshGeometry(*buffers, program_, interleaved, mesh.indices, true);

        meshes_.push_back(std::move(buffers));
    }

    const auto uploadWireframeMeshes = [&](const std::vector<fls::CarMesh> &sourceMeshes) {
        const size_t initialCount = wireframeMeshes_.size();
        for (const fls::CarMesh &mesh : sourceMeshes) {
            const int allowedSides = renderedLiverySidesForMesh(mesh);
            if (allowedSides == 0 || mesh.positions.empty() || mesh.indices.empty()) {
                continue;
            }

            QSet<quint64> uniqueEdges;
            std::vector<quint32> edgeIndices;
            uniqueEdges.reserve(static_cast<qsizetype>(mesh.indices.size()));
            edgeIndices.reserve(mesh.indices.size() * 2);
            for (size_t indexOffset = 0;
                 indexOffset + 2 < mesh.indices.size();
                 indexOffset += 3) {
                const std::array<quint32, 3> triangle = {
                    mesh.indices[indexOffset],
                    mesh.indices[indexOffset + 1],
                    mesh.indices[indexOffset + 2],
                };
                if (triangle[0] >= mesh.positions.size()
                    || triangle[1] >= mesh.positions.size()
                    || triangle[2] >= mesh.positions.size()) {
                    continue;
                }
                for (int corner = 0; corner < 3; ++corner) {
                    const quint32 first = triangle[corner];
                    const quint32 second = triangle[(corner + 1) % 3];
                    const quint64 edge = unwrapEdgeKey(first, second);
                    if (first == second || uniqueEdges.contains(edge)) {
                        continue;
                    }
                    uniqueEdges.insert(edge);
                    edgeIndices.push_back(first);
                    edgeIndices.push_back(second);
                }
            }
            if (edgeIndices.empty()) {
                continue;
            }

            const bool directUv = hasDirectLiveryUv(mesh);
            const fls::TexCoordTransform uvTransform = directUv
                ? mesh.texCoordTransforms[mesh.liveryUvChannel] : fls::TexCoordTransform{};
            std::vector<float> interleaved;
            interleaved.reserve(mesh.positions.size() * 8);
            for (size_t vertexIndex = 0;
                 vertexIndex < mesh.positions.size();
                 ++vertexIndex) {
                const fls::ModelVec3 &position = mesh.positions[vertexIndex];
                const fls::ModelVec3 normal = vertexIndex < mesh.normals.size()
                    ? mesh.normals[vertexIndex]
                    : fls::ModelVec3{0.0f, 1.0f, 0.0f};
                const fls::ModelVec2 uv = directUv
                    ? mesh.uvChannels[mesh.liveryUvChannel][vertexIndex]
                    : fls::ModelVec2{};
                interleaved.push_back(position.x);
                interleaved.push_back(position.y);
                interleaved.push_back(position.z);
                interleaved.push_back(normal.x);
                interleaved.push_back(normal.y);
                interleaved.push_back(normal.z);
                interleaved.push_back(uv.u * uvTransform.scaleU + uvTransform.offsetU);
                interleaved.push_back(uv.v * uvTransform.scaleV + uvTransform.offsetV);
            }

            auto buffers = std::make_unique<WireframeBuffers>();
            buffers->indexCount = static_cast<int>(edgeIndices.size());
            buffers->hasDirectLiveryUv = directUv;
            buffers->allowedSides = allowedSides;
            buffers->carPartType = mesh.carPartType;
            buffers->stockPart = mesh.stockPart;
            buffers->partOptionIds = mesh.partOptionIds;
            buffers->model = carMeshModelMatrix(mesh);
            uploadCarMeshGeometry(*buffers, program_, interleaved, edgeIndices, false);
            wireframeMeshes_.push_back(std::move(buffers));
        }

        return wireframeMeshes_.size() - initialCount;
    };

    size_t uploadedWireframes = uploadWireframeMeshes(stockMeshes);
    uploadedWireframes += uploadWireframeMeshes(variantMeshes);
    if (uploadedWireframes == 0 && lodIndex > 0) {
        uploadWireframeMeshes(model.meshes);
    }
}

namespace {

constexpr float kTwoToneSecondaryMix = 0.78f;
constexpr float kFlakeSecondaryMix = 0.6f;
constexpr float kFlakeSecondaryMixMax = 0.45f;
constexpr float kFlakeBaseTint = 0.7f;
constexpr float kFlakeBaseTintMax = 0.9f;
constexpr float kManufacturerFlakeBaseMetallic = 0.45f;
constexpr float kManufacturerFlakeMetallicGain = 0.5f;

// Automotive paint carries a clear lacquer coat over the colour; matte finishes below the
// gloss floor read as bare, and bare metals keep only a faint residual coat.
constexpr float kClearCoatGlossFloor = 0.35f;
constexpr float kClearCoatGlossRange = 0.6f;
constexpr float kClearCoatMetalCoverage = 0.25f;
constexpr float kClearCoatMinRoughness = 0.04f;
constexpr float kClearCoatMaxRoughness = 0.4f;

struct ClearCoat {
    float coverage = 0.0f;
    float roughness = kClearCoatMinRoughness;
};

ClearCoat bodyClearCoat(bool bodyPaint, const fls::PaintFinishRender *finish, float gloss) {
    if (finish != nullptr && finish->valid && finish->clearCoatCoverage >= 0.0f) {
        return {finish->clearCoatCoverage, std::max(finish->clearCoatRoughness, kClearCoatMinRoughness)};
    }
    if (!bodyPaint) {
        return {};
    }
    const bool bareMetal = finish != nullptr && finish->valid
        && finish->category == fls::PaintFinishCategory::Metal;
    ClearCoat coat;
    coat.coverage = std::clamp((gloss - kClearCoatGlossFloor) / kClearCoatGlossRange, 0.0f, 1.0f);
    if (bareMetal) {
        coat.coverage *= kClearCoatMetalCoverage;
    }
    coat.roughness = std::clamp(1.0f - gloss, kClearCoatMinRoughness, kClearCoatMaxRoughness);

    return coat;
}

// Approximates a finish's shading when the painttype material library is unavailable,
// preserving the earlier hardcoded behaviour for the most common finish codes.
void applyLegacyPaintFinish(const fls::LiveryPaintMaterial &paint, float &secondaryMix,
                            float &gloss, float &metallic) {
    switch (paint.finish) {
    case 1:
        gloss = 0.88f;
        break;
    case 2:
        gloss = 0.55f;
        break;
    case 3:
        gloss = 0.12f;
        break;
    case 4:
    case 70:
    case 71:
    case 72:
        gloss = 0.78f;
        metallic = 0.85f;
        secondaryMix = paint.secondary.enabled ? kFlakeSecondaryMixMax : 0.0f;
        break;
    case 50:
        gloss = 0.12f;
        secondaryMix = paint.secondary.enabled ? kTwoToneSecondaryMix : 0.0f;
        break;
    case 51:
        gloss = 0.95f;
        secondaryMix = paint.secondary.enabled ? kTwoToneSecondaryMix : 0.0f;
        break;
    case 52:
        gloss = 0.55f;
        secondaryMix = paint.secondary.enabled ? kTwoToneSecondaryMix : 0.0f;
        break;
    default:
        break;
    }
}

void applyPaintFinish(const fls::LiveryPaintMaterial &paint, const fls::PaintFinishRender *finish,
                      QVector3D &primary, QVector3D &secondary, float &secondaryMix, float &gloss,
                      float &metallic) {
    if (finish == nullptr || !finish->valid) {
        applyLegacyPaintFinish(paint, secondaryMix, gloss, metallic);
        return;
    }
    gloss = finish->gloss;
    metallic = finish->metallic;
    if (finish->usesSecondary && paint.secondary.enabled) {
        secondaryMix = kTwoToneSecondaryMix;
    } else if (finish->flakeAmount > 0.0f && paint.secondary.enabled) {
        // Dense flake finishes (metallic glitter) read as the flake colour, with the darker
        // base coat only peeking through between sparkles.
        const float tint =
            std::clamp(0.45f + finish->flakeAmount * kFlakeBaseTint, 0.0f, kFlakeBaseTintMax);
        primary = primary * (1.0f - tint) + secondary * tint;
        secondaryMix = std::clamp(finish->flakeAmount * kFlakeSecondaryMix, 0.0f, kFlakeSecondaryMixMax);
    }
    if (finish->hasMaterialColor && (finish->selfColored || finish->category == fls::PaintFinishCategory::Metal)) {
        const QVector3D color = displayColor(finish->materialColor);
        const bool tintMetal = !finish->selfColored && paint.primary.enabled;
        primary = tintMetal ? primary * color : color;
        secondary = tintMetal && paint.secondary.enabled ? secondary * color : primary;
    }
}

} // namespace

GLuint CarModelRenderer::uploadSwatchTexture(const fls::SwatchImage &image, const std::vector<fls::SwatchImage> &mips) {
    if (!image.valid()) {
        return 0;
    }
    QOpenGLContext *context = QOpenGLContext::currentContext();
    if (context == nullptr) {
        return 0;
    }
    QOpenGLExtraFunctions *functions = context->extraFunctions();
    GLuint texture = 0;
    functions->glGenTextures(1, &texture);
    functions->glBindTexture(GL_TEXTURE_2D, texture);
    functions->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width, image.height, 0, GL_RGBA,
                            GL_UNSIGNED_BYTE, image.rgba.data());
    int level = 1;
    for (const auto &mip : mips) {
        if (!mip.valid()) break;
        functions->glTexImage2D(GL_TEXTURE_2D, level++, GL_RGBA8, mip.width, mip.height,
                              0, GL_RGBA, GL_UNSIGNED_BYTE, mip.rgba.data());
    }
    if (level == 1) functions->glGenerateMipmap(GL_TEXTURE_2D);
    else functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, level - 1);
    functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    configureTextureAnisotropy(context);
    functions->glBindTexture(GL_TEXTURE_2D, 0);

    return texture;
}

const CarModelRenderer::FinishTextureEntry *CarModelRenderer::ensurePaintFinishTextures(
    int code, const fls::PaintFinishRender &render) {
    const auto existing = finishTextureCache_.constFind(code);
    if (existing != finishTextureCache_.constEnd()) {
        return &existing.value();
    }
    FinishTextureEntry entry;
    entry.pattern = uploadSwatchTexture(render.patternImage, render.patternMips);
    entry.normal = uploadSwatchTexture(render.detailNormalImage, render.detailNormalMips);
    entry.surface = uploadSwatchTexture(render.roughMetalAoImage, render.roughMetalAoMips);
    entry.weaveMask = uploadSwatchTexture(render.weaveMaskImage, render.weaveMaskMips);

    return &*finishTextureCache_.insert(code, entry);
}

void CarModelRenderer::clearPaintFinishTextures() {
    if (!finishTextureCache_.isEmpty()) {
        if (QOpenGLContext *context = QOpenGLContext::currentContext()) {
            QVector<GLuint> ids;
            ids.reserve(finishTextureCache_.size() * 4);
            for (const FinishTextureEntry &entry : std::as_const(finishTextureCache_)) {
                for (GLuint id : {entry.pattern, entry.normal, entry.surface, entry.weaveMask}) {
                    if (id != 0) {
                        ids.push_back(id);
                    }
                }
            }
            if (!ids.isEmpty()) {
                context->functions()->glDeleteTextures(ids.size(), ids.constData());
            }
        }
        finishTextureCache_.clear();
    }
    paintFinishTracked_ = false;
}

void CarModelRenderer::render(
    const QMatrix4x4 &view,
    const QMatrix4x4 &projection,
    GLuint liveryTexture,
    const QColor &basePaint,
    const fls::LiveryPaintState *paintState,
    const fls::ManufacturerColorPalette *manufacturerColors,
    const fls::PaintFinishLibrary *paintFinishes,
    int isolatedPartType) {
    if (!initialized_ || meshes_.empty()) {
        return;
    }
    QOpenGLContext *context = QOpenGLContext::currentContext();
    if (context == nullptr) {
        return;
    }
    QOpenGLFunctions *functions = context->functions();

    GLint sampleBuffers = 0;
    functions->glGetIntegerv(GL_SAMPLE_BUFFERS, &sampleBuffers);
    const bool multisampled = sampleBuffers > 0 && functions->glIsEnabled(GL_MULTISAMPLE);
    const auto partVisible = [this, isolatedPartType](int partType, bool stockPart,
                                    const std::vector<int> &optionIds) {
        return (isolatedPartType < 0 || partType == isolatedPartType)
            && visibleCarPart(partType, stockPart, optionIds, partSelections_);
    };

    functions->glEnable(GL_DEPTH_TEST);
    functions->glDepthFunc(GL_LEQUAL);
    // Every mesh is drawn through an X-mirror (model matrix scale -1 on X), which reverses
    // triangle winding, so front faces are clockwise on screen.
    functions->glFrontFace(GL_CW);

    if (paintFinishes == nullptr && paintFinishTracked_) {
        clearPaintFinishTextures();
    } else if (paintFinishes != nullptr
        && (!paintFinishTracked_ || paintFinishes->generation() != paintFinishGeneration_)) {
        clearPaintFinishTextures();
        paintFinishGeneration_ = paintFinishes->generation();
        paintFinishTracked_ = true;
    }

    program_.bind();
    program_.setUniformValue(wireframeOverlayLocation_, 0);
    const QVector3D fallbackColor(
        static_cast<float>(basePaint.redF()),
        static_cast<float>(basePaint.greenF()),
        static_cast<float>(basePaint.blueF()));

    bool eyeValid = false;
    const QVector3D eye = view.inverted(&eyeValid).map(QVector3D(0.0f, 0.0f, 0.0f));
    program_.setUniformValue(eyePositionLocation_, eyeValid ? eye : QVector3D());

    const bool hasLiveryTexture = liveryTexture != 0;
    const bool useLiveryProjection = sideMaskArray_ != 0 && sideCount_ > 0
        && (hasLiveryTexture || debugMode_ != 0);

    program_.setUniformValue(liveryTexLocation_, 0);
    program_.setUniformValue(sideMasksLocation_, 1);
    program_.setUniformValue(hasLiveryTextureLocation_, hasLiveryTexture);
    if (useLiveryProjection) {
        functions->glActiveTexture(GL_TEXTURE0);
        functions->glBindTexture(GL_TEXTURE_2D, liveryTexture);

        functions->glActiveTexture(GL_TEXTURE1);
        functions->glBindTexture(GL_TEXTURE_2D_ARRAY, sideMaskArray_);

        program_.setUniformValue(sideCountLocation_, sideCount_);
        program_.setUniformValue(debugModeLocation_, debugMode_);
        program_.setUniformValue(directUvScaleLocation_, directUvScale_);
        program_.setUniformValueArray(sideAxisLocation_, sideAxis_.constData(), sideAxis_.size());
        program_.setUniformValueArray(sideEMinLocation_, sideEMin_.constData(), sideEMin_.size());
        program_.setUniformValueArray(sideEMaxLocation_, sideEMax_.constData(), sideEMax_.size());
        program_.setUniformValueArray(sideRegionLocation_, sideRegion_.constData(), sideRegion_.size());
        const bool packedPaintLayout = !packedPaintRegions_.isEmpty();
        program_.setUniformValue(packedPaintLayoutLocation_, packedPaintLayout);
        if (packedPaintLayout) {
            program_.setUniformValueArray(
                sidePaintRegionLocation_, packedPaintRegions_.constData(), packedPaintRegions_.size());
        }
        program_.setUniformValueArray(sideFacingLocation_, sideFacing_.constData(), sideFacing_.size());
        functions->glActiveTexture(GL_TEXTURE0);
    }

    const bool positionalPaint = paintState != nullptr && (paintState->manufacturerGame.isEmpty()
        ? !paintState->positionalSource.isEmpty() || (!paintState->game.isEmpty() && paintState->game != QStringLiteral("FH6"))
        : paintState->manufacturerGame != QStringLiteral("FH6"));
    const QString referenceGame = QStringLiteral("FH6");
    const QString paintGame = paintState != nullptr && !paintState->game.isEmpty() ? paintState->game : referenceGame;
    using namespace fls::material_hashes::binding;
    const auto overlaySelector = paintState != nullptr ? fls::positionalLiveryOverlaySelector(*paintState) : std::nullopt;
    const auto *legacyStripeColor = overlaySelector
        ? manufacturerStripeColor(manufacturerColors, *overlaySelector, kLegacyLiveryOverlay) : nullptr;
    bool liveryCustomPainted = false;
    QVector3D liveryPrimaryColor = fallbackColor;
    struct PaintedPanel {
        QVector3D center;
        QVector3D color;
        float weight;
    };
    std::vector<PaintedPanel> paintedPanels;
    if (paintState != nullptr) {
        QHash<quint32, int> primaryCounts;
        int bestPrimary = 0;
        for (const std::unique_ptr<MeshBuffers> &meshPtr : meshes_) {
            const MeshBuffers &m = *meshPtr;
            if (!m.bodyPaint || m.stripeBinding != 0 || !partVisible(m.carPartType, m.stockPart, m.partOptionIds)) {
                continue;
            }
            const std::optional<fls::LiveryPaintMaterial> resolvedPaint =
                resolvePaint(paintState, m.paintMaterialHashes);
            const fls::LiveryPaintMaterial *paint = resolvedPaint
                ? &*resolvedPaint : nullptr;
            if (paint == nullptr || !paint->primary.enabled
                || (positionalPaint && paint->manufacturerSelector != 0xffffffffu)) {
                continue;
            }
            liveryCustomPainted = true;
            const quint32 key = (quint32(paint->primary.bgra[0]) << 16)
                | (quint32(paint->primary.bgra[1]) << 8) | quint32(paint->primary.bgra[2]);
            const QVector3D color(paint->primary.bgra[2] / 255.0f,
                                  paint->primary.bgra[1] / 255.0f,
                                  paint->primary.bgra[0] / 255.0f);
            const int weight = std::max(1, m.indexCount);
            paintedPanels.push_back({m.center, color, static_cast<float>(weight)});
            primaryCounts[key] += weight;
            if (primaryCounts[key] > bestPrimary) {
                bestPrimary = primaryCounts[key];
                liveryPrimaryColor = color;
            }
        }
    }

    const bool stockPaint = paintState == nullptr || paintState->find(kBodyPaint) == nullptr;
    const quint32 artworkSelector = overlaySelector.value_or(stockPaint ? 0 : 0xffffffffu);
    const GLuint manufacturerLiveryTexture =
        !liveryCustomPainted && artworkSelector < static_cast<quint32>(manufacturerLiveryTextures_.size())
        ? manufacturerLiveryTextures_[artworkSelector] : 0;
    const QMatrix4x4 viewProjection = projection * view;
    const auto drawMesh = [&](MeshBuffers &mesh) {
        if (mesh.manufacturerLivery && manufacturerLiveryTexture == 0) return;
        const GLuint diffuseTexture = mesh.manufacturerLivery ? manufacturerLiveryTexture : mesh.diffuseTexture;
        if (mesh.stripeBinding != 0 && mesh.opacityCutout && mesh.alphaTexture == 0
            && (!mesh.diffuseAlpha || diffuseTexture == 0)) return;

        QVector3D primary = mesh.hasMaterialColor
            ? mesh.materialColor
            : (mesh.bodyPaint ? fallbackColor : kDefaultMaterialColor);
        // A custom-painted body panel with no explicit colour of its own (the livery-canvas layer)
        // takes the colour of the painted panel around it, so it reads as the paint nearby rather
        // than a car-wide guess (grey on the maroon rocker, or maroon on the grey hood). Rank by
        // distance²/panelArea so a big adjacent panel (the grey roof/body skin) wins over a small
        // accent that merely happens to be close (a maroon pillar sliver) — otherwise thin accents
        // bleed across whole canvas regions (e.g. the roof).
        if (mesh.bodyPaint && liveryCustomPainted) {
            primary = liveryPrimaryColor;
            float bestScore = std::numeric_limits<float>::max();
            for (const PaintedPanel &panel : paintedPanels) {
                const float score = (panel.center - mesh.center).lengthSquared() / panel.weight;
                if (score < bestScore) {
                    bestScore = score;
                    primary = panel.color;
                }
            }
        }
        QVector3D secondary = primary;
        float secondaryMix = 0.0f;
        float gloss = mesh.gloss;
        float metallic = mesh.metallic;
        float manufacturerFlake = 0.0f;
        const auto *stripePaint = paintState != nullptr && mesh.stripeBinding != 0
            && mesh.stripeBinding != kLegacyLiveryOverlay ? paintState->find(mesh.stripeBinding) : nullptr;
        const auto *stripeColor = mesh.stripeBinding == kLegacyLiveryOverlay ? legacyStripeColor
            : stripePaint != nullptr && stripePaint->finish == 0
                ? manufacturerStripeColor(manufacturerColors, stripePaint->manufacturerSelector, mesh.stripeBinding)
                : nullptr;
        const bool customStripe = stripePaint != nullptr && stripePaint->primary.enabled;
        const std::optional<fls::LiveryPaintMaterial> resolvedPaint =
            !customStripe && stripeColor == nullptr ? resolvePaint(paintState, mesh.paintMaterialHashes) : std::nullopt;
        const fls::LiveryPaintMaterial *paint = customStripe ? stripePaint : resolvedPaint ? &*resolvedPaint : nullptr;
        const bool replacePaintTexture = mesh.paintColorTexture && (stripeColor != nullptr
            || (mesh.bodyPaint && liveryCustomPainted)
            || (paint != nullptr && (hasSelectedPaint(*paint) || paint->finish != 0)));
        if (mesh.paintColorTexture && mesh.diffuseTexture != 0 && !replacePaintTexture) {
            primary = secondary = mesh.materialColor;
        }
        const fls::ManufacturerColor *manufacturerColor =
            !customStripe && paint != nullptr && manufacturerColors != nullptr
                && (positionalPaint || !paint->primary.enabled)
            ? manufacturerColors->find(paint->manufacturerSelector)
            : nullptr;
        const bool hasSelectedFinish = paint != nullptr && paint->finish != 0;
        const int effectiveFinishCode = mesh.windowGlass || (stripeColor != nullptr && !customStripe)
            || (positionalPaint && paint != nullptr && paint->manufacturerSelector != 0xffffffffu) ? 0
            : hasSelectedFinish
                ? static_cast<int>(paint->finish)
                : !mesh.paintMaterialHashes.empty() && !mesh.authoredPaintSurface ? 1 : 0;
        const int previewFinishCode = effectiveFinishCode > 0 && hasSelectedFinish && paintFinishes != nullptr
            ? paintFinishes->previewCode(effectiveFinishCode, paintGame)
            : effectiveFinishCode;
        const fls::PaintFinishRender *finish = previewFinishCode > 0
            && paintFinishes != nullptr
            ? paintFinishes->find(previewFinishCode)
            : nullptr;
        const auto decodedColor = [](const fls::LiveryPaintColor &color) {
            return QVector3D(color.bgra[2] / 255.0f, color.bgra[1] / 255.0f, color.bgra[0] / 255.0f);
        };
        if (manufacturerColor != nullptr) {
            primary = displayColor(manufacturerColor->primary);
            secondary = manufacturerColor->secondaryEnabled
                ? displayColor(manufacturerColor->secondary)
                : primary;
            if (manufacturerColor->material) {
                gloss = manufacturerColor->material->gloss;
                if (manufacturerColor->material->hasMetallic) {
                    metallic = manufacturerColor->material->metallic;
                }
                manufacturerFlake = manufacturerColor->material->flakeAmount;
                if (manufacturerFlake > 0.0f) {
                    metallic = std::max(
                        metallic,
                        kManufacturerFlakeBaseMetallic
                            + kManufacturerFlakeMetallicGain * manufacturerFlake);
                }
            }
        }
        if (stripeColor != nullptr) {
            primary = secondary = displayColor(*stripeColor);
        }
        if (paint != nullptr && (customStripe || !positionalPaint || paint->manufacturerSelector == 0xffffffffu)) {
            if (paint->primary.enabled) {
                primary = decodedColor(paint->primary);
            }
            if (paint->secondary.enabled) {
                secondary = decodedColor(paint->secondary);
            }
        }
        if (effectiveFinishCode != 0) {
            fls::LiveryPaintMaterial effectivePaint = paint != nullptr
                ? *paint : fls::LiveryPaintMaterial{};
            const int fallbackCode = finish == nullptr && hasSelectedFinish && paintGame != referenceGame
                ? fls::matchingPaintFinish(effectiveFinishCode, paintGame, referenceGame) : effectiveFinishCode;
            effectivePaint.finish = previewFinishCode < 0 ? 0 : static_cast<quint32>(std::max(fallbackCode, 0));
            applyPaintFinish(
                effectivePaint, finish, primary, secondary, secondaryMix, gloss, metallic);
        }
        program_.setUniformValue(basePaintLocation_, primary);
        program_.setUniformValue(secondaryPaintLocation_, secondary);
        program_.setUniformValue(secondaryMixLocation_, secondaryMix);
        program_.setUniformValue(glossLocation_, gloss);
        program_.setUniformValue(metallicLocation_, metallic);
        const ClearCoat clearCoat = bodyClearCoat(mesh.bodyPaint, finish, gloss);
        program_.setUniformValue(clearCoatRoughnessLocation_, clearCoat.roughness);
        program_.setUniformValue(clearCoatIntensityLocation_, clearCoat.coverage);
        // Opt-in trace of the paint/finish each mesh resolves to, for diagnosing mis-shaded parts.
        static const bool paintDiagnostics = qEnvironmentVariableIsSet("FLS_PAINT_DIAG");
        if (paintDiagnostics && !paintDiagnosticsLogged_
            && (paint != nullptr || mesh.diffuseTexture != 0)) {
            qDebug().nospace().noquote()
                << "[paint] " << mesh.name << " mat=" << mesh.materialName
                << " painted=" << (paint != nullptr)
                << " nativeDiffuse=" << (mesh.diffuseTexture != 0)
                << " finish=" << effectiveFinishCode
                << " primary=(" << primary.x() << "," << primary.y() << "," << primary.z() << ")";
        }
        program_.setUniformValue(
            emissiveLocation_, mesh.emissiveColor * std::max(0.0f, mesh.emissiveIntensity));
        program_.setUniformValue(useLiveryProjectionLocation_, useLiveryProjection && mesh.applyLivery);
        program_.setUniformValue(useDirectUvLocation_, mesh.hasDirectLiveryUv ? 1 : 0);
        program_.setUniformValue(allowedSidesLocation_, mesh.allowedSides);
        program_.setUniformValue(materialAlphaLocation_, mesh.alpha);
        program_.setUniformValue(glassSurfaceLocation_, mesh.glassSurface ? 1 : 0);
        program_.setUniformValue(glassOpacityBlendLocation_, mesh.glassOpacityBlend);
        program_.setUniformValue(nativeNormalIntensityLocation_, mesh.normalIntensity);
        program_.setUniformValue(nativeRoughnessShiftLocation_, mesh.roughnessShift);
        program_.setUniformValue(nativeDiffuseAlphaLocation_, mesh.diffuseAlpha ? 1 : 0);
        program_.setUniformValue(nativeOpacityModeLocation_, mesh.opacityCutout ? (mesh.opacityFromAlpha ? 2 : 1) : 0);
        program_.setUniformValue(nativeGlossRangeLocation_, mesh.glossRange);
        const int metalBlendMode = effectiveFinishCode == 0 ? mesh.nativeMetalBlendMode : 0;
        program_.setUniformValue(nativeMetalBlendModeLocation_, metalBlendMode);
        program_.setUniformValue(nativeMetalBlendOpacityLocation_,
                                 metalBlendMode != 0 && mesh.metalBlendOpacityFromNormal ? 1 : 0);
        program_.setUniformValue(normalAlphaCutoutLocation_, mesh.normalAlphaCoverage && !multisampled ? 1 : 0);
        if (metalBlendMode != 0) {
            program_.setUniformValue(nativeUnmaskedReflectanceLocation_, mesh.unmaskedReflectance);
            program_.setUniformValue(nativeMaskedReflectanceLocation_, mesh.maskedReflectance);
            program_.setUniformValue(nativeOuterMetalSurfaceLocation_, mesh.outerMetalSurface);
            program_.setUniformValue(nativeReflectanceMaskLocation_, mesh.usesReflectanceMask ? 1 : 0);
            program_.setUniformValue(nativeOcclusionChannelsLocation_, mesh.nativeOcclusionChannels);
        }
        program_.setUniformValue(tintedEmissionLocation_, mesh.tintedEmission ? 1 : 0);
        const auto bindMaterialTexture = [&](int unit, GLuint texture, int samplerLocation,
                                             int enabledLocation) {
            functions->glActiveTexture(GL_TEXTURE0 + unit);
            functions->glBindTexture(GL_TEXTURE_2D, texture);
            program_.setUniformValue(samplerLocation, unit);
            program_.setUniformValue(enabledLocation, texture != 0 ? 1 : 0);
        };
        bindMaterialTexture(2, replacePaintTexture ? 0 : diffuseTexture, nativeDiffuseLocation_, hasNativeDiffuseLocation_);
        const bool usesMetalBlendTexture = metalBlendMode == static_cast<int>(fls::LegacyMetalBlendMode::SeparateMasks)
            || metalBlendMode == static_cast<int>(fls::LegacyMetalBlendMode::GlossReflectance);
        GLuint alphaTexture = mesh.alphaTexture;
        if (usesMetalBlendTexture) {
            alphaTexture = mesh.metalBlendMaskTexture;
        } else if (replacePaintTexture && mesh.diffuseAlpha) {
            alphaTexture = mesh.diffuseTexture;
        }
        bindMaterialTexture(3, alphaTexture, nativeAlphaLocation_, hasNativeAlphaLocation_);
        bindMaterialTexture(4, mesh.normalTexture, nativeNormalLocation_, hasNativeNormalLocation_);
        bindMaterialTexture(5, mesh.surfaceTexture, nativeSurfaceLocation_, hasNativeSurfaceLocation_);
        bindMaterialTexture(kNativeGlossUnit, effectiveFinishCode == 0 ? mesh.glossTexture : 0,
                            nativeGlossLocation_, hasNativeGlossLocation_);
        bindMaterialTexture(6, mesh.emissiveTexture, nativeEmissiveLocation_, hasNativeEmissiveLocation_);
        bindMaterialTexture(kEmissiveMaskUnit, mesh.emissiveMaskTexture,
                            nativeEmissiveMaskLocation_, hasNativeEmissiveMaskLocation_);
        functions->glActiveTexture(GL_TEXTURE0 + kGlassTintUnit);
        functions->glBindTexture(GL_TEXTURE_2D, mesh.glassTintTexture);
        program_.setUniformValue(glassTintTextureLocation_, kGlassTintUnit);
        program_.setUniformValue(glassTintModeLocation_, mesh.glassTintMode);
        program_.setUniformValue(glassTintMultiplierLocation_, mesh.glassTintMultiplier);
        functions->glActiveTexture(GL_TEXTURE7);
        const FinishTextureEntry *finishTextures =
            (finish != nullptr && finish->valid) ? ensurePaintFinishTextures(previewFinishCode, *finish)
                                                 : nullptr;
        bindMaterialTexture(7, finishTextures != nullptr ? finishTextures->pattern : 0,
                            finishPatternLocation_, hasFinishPatternLocation_);
        bindMaterialTexture(8, finishTextures != nullptr ? finishTextures->normal : 0,
                            finishNormalLocation_, hasFinishNormalLocation_);
        bindMaterialTexture(9, finishTextures != nullptr ? finishTextures->surface : 0,
                            finishSurfaceLocation_, hasFinishSurfaceLocation_);
        const int nativeWeaveMode = effectiveFinishCode == 0 ? mesh.nativeWeaveMode : 0;
        program_.setUniformValue(nativeWeaveModeLocation_, nativeWeaveMode);
        bindMaterialTexture(10, nativeWeaveMode != 0 ? mesh.weaveMaskTexture
                              : finishTextures != nullptr ? finishTextures->weaveMask : 0,
                            weaveMaskLocation_, hasWeaveMaskLocation_);
        functions->glActiveTexture(GL_TEXTURE0 + kTireHeightUnit);
        functions->glBindTexture(GL_TEXTURE_2D, mesh.tireHeightTexture);
        program_.setUniformValue(tireHeightLocation_, kTireHeightUnit);
        const int heightChannel = mesh.tireHeightTexture == mesh.normalTexture ? 3 : 0;
        program_.setUniformValue(tireHeightChannelLocation_, mesh.tireHeightTexture ? heightChannel : -1);
        program_.setUniformValue(weaveColorTintALocation_, nativeWeaveMode != 0 ? mesh.weaveTintA
            : finish != nullptr ? displayColor(finish->weaveColorTintA) : QVector3D());
        program_.setUniformValue(weaveColorTintBLocation_, nativeWeaveMode != 0 ? mesh.weaveTintB
            : finish != nullptr ? displayColor(finish->weaveColorTintB) : QVector3D());
        program_.setUniformValue(finishSelfColoredLocation_,
                                 (finish != nullptr && finish->selfColored) ? 1 : 0);
        program_.setUniformValue(finishPatternAmountLocation_, finish != nullptr
            ? QVector2D(finish->patternCoverage, finish->patternIntensity) : QVector2D(1.0f, 1.0f));
        program_.setUniformValue(finishRoughnessShiftLocation_, finish != nullptr ? finish->roughnessShift : 0.0f);
        const auto *mask = finish != nullptr && finish->metalMask ? &*finish->metalMask : nullptr;
        const int maskMode = mask != nullptr ? (mask->variesGloss ? 1 : 0) | (mask->variesReflectance ? 2 : 0) : 0;
        program_.setUniformValue(finishMetalMaskModeLocation_, maskMode);
        const auto *specular = finish != nullptr && finish->specularReflectance ? &*finish->specularReflectance : nullptr;
        program_.setUniformValue(finishSpecularReflectanceLocation_,
            specular != nullptr ? QVector4D((*specular)[0], (*specular)[1], (*specular)[2], 1.0f) : QVector4D());
        program_.setUniformValue(finishReflectanceFromNormalAlphaLocation_,
            finish != nullptr && finish->reflectanceFromNormalAlpha ? 1 : 0);
        if (mask != nullptr) {
            QVector3D alternateColor = displayColor(mask->alternateColor);
            if (!finish->selfColored && paint != nullptr && paint->primary.enabled) {
                alternateColor *= decodedColor(paint->primary);
            }
            program_.setUniformValue(finishGlossRangeLocation_, QVector2D(mask->glossRange[0], mask->glossRange[1]));
            program_.setUniformValue(finishAlternateColorLocation_, alternateColor);
        }
        if (finish != nullptr) {
            const auto bindFinishUv = [&](int location, const fls::PaintFinishUvMapping &mapping) {
                program_.setUniformValue(location, QVector4D(mapping.tiling[0], mapping.tiling[1],
                    qDegreesToRadians(mapping.rotationDegrees), mapping.rotationPivot));

                return mapping.channel >= 0 && (mesh.finishUvChannels & (1 << mapping.channel)) != 0
                    ? mapping.channel : -1;
            };
            const int patternChannel = bindFinishUv(finishPatternUvLocation_, finish->patternUv);
            const int normalChannel = bindFinishUv(finishNormalUvLocation_, finish->normalUv);
            const int surfaceChannel = bindFinishUv(finishSurfaceUvLocation_, finish->surfaceUv);
            functions->glUniform3i(finishUvChannelsLocation_, patternChannel, normalChannel, surfaceChannel);
        } else {
            functions->glUniform3i(finishUvChannelsLocation_, -1, -1, -1);
        }
        program_.setUniformValue(finishAnisotropyLocation_, finish != nullptr ? finish->anisotropy : 0.0f);
        program_.setUniformValue(finishNormalIntensityLocation_, finish != nullptr ? finish->normalIntensity : 1.0f);
        program_.setUniformValue(
            finishFlakeLocation_,
            finish != nullptr ? finish->flakeAmount : manufacturerFlake);
        functions->glActiveTexture(GL_TEXTURE0);
        program_.setUniformValue(mvpLocation_, viewProjection * mesh.model);
        program_.setUniformValue(modelLocation_, mesh.model);
        mesh.vao.bind();
        functions->glDrawElements(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_INT, nullptr);
        mesh.vao.release();
    };

    functions->glDisable(GL_BLEND);
    functions->glDepthMask(GL_TRUE);
    // Cull back faces on solid geometry so recessed cavities (intakes, grilles) stop
    // z-fighting against their own interior faces.
    functions->glEnable(GL_CULL_FACE);
    functions->glCullFace(GL_BACK);
    for (const auto &mesh : meshes_) {
        if (mesh->translucent
            || !partVisible(mesh->carPartType, mesh->stockPart, mesh->partOptionIds)) {
            continue;
        }
        const bool alphaToCoverage = mesh->normalAlphaCoverage && multisampled;
        if (alphaToCoverage) {
            functions->glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            functions->glEnable(GL_SAMPLE_ALPHA_TO_ONE);
        }
        if (mesh->doubleSided) functions->glDisable(GL_CULL_FACE);
        drawMesh(*mesh);
        if (mesh->doubleSided) functions->glEnable(GL_CULL_FACE);
        if (alphaToCoverage) {
            functions->glDisable(GL_SAMPLE_ALPHA_TO_ONE);
            functions->glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        }
    }
    // Translucent surfaces (glass, lenses) stay double-sided.
    functions->glDisable(GL_CULL_FACE);

    std::vector<MeshBuffers *> translucentMeshes;
    translucentMeshes.reserve(meshes_.size());
    for (const auto &mesh : meshes_) {
        if (mesh->translucent
            && partVisible(mesh->carPartType, mesh->stockPart, mesh->partOptionIds)) {
            translucentMeshes.push_back(mesh.get());
        }
    }
    if (!translucentMeshes.empty()) {
        if (eyeValid) {
            std::sort(translucentMeshes.begin(), translucentMeshes.end(), [&](const MeshBuffers *a, const MeshBuffers *b) {
                return (a->center - eye).lengthSquared() > (b->center - eye).lengthSquared();
            });
        }
        functions->glEnable(GL_BLEND);
        functions->glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        functions->glDepthMask(GL_FALSE);
        for (MeshBuffers *mesh : translucentMeshes) {
            drawMesh(*mesh);
        }
        functions->glDepthMask(GL_TRUE);
        functions->glDisable(GL_BLEND);
    }

    if (useLiveryProjection && hasLiveryTexture && wireframeVisible_ && !wireframeMeshes_.empty()) {
        functions->glDisable(GL_DEPTH_TEST);
        functions->glDisable(GL_CULL_FACE);
        functions->glDepthMask(GL_FALSE);
        functions->glLineWidth(1.0f);
        program_.setUniformValue(wireframeOverlayLocation_, 1);
        program_.setUniformValue(useLiveryProjectionLocation_, true);
        program_.setUniformValue(debugModeLocation_, 0);
        program_.setUniformValue(materialAlphaLocation_, 1.0f);
        program_.setUniformValue(glassSurfaceLocation_, 0);
        program_.setUniformValue(glassOpacityBlendLocation_, QVector4D());
        program_.setUniformValue(glassTintModeLocation_, 0);
        program_.setUniformValue(tintedEmissionLocation_, 0);
        program_.setUniformValue(hasNativeDiffuseLocation_, 0);
        program_.setUniformValue(nativeOpacityModeLocation_, 0);
        program_.setUniformValue(hasNativeAlphaLocation_, 0);
        program_.setUniformValue(hasNativeNormalLocation_, 0);
        program_.setUniformValue(hasNativeSurfaceLocation_, 0);
        program_.setUniformValue(nativeMetalBlendModeLocation_, 0);
        program_.setUniformValue(nativeMetalBlendOpacityLocation_, 0);
        program_.setUniformValue(hasNativeEmissiveLocation_, 0);
        program_.setUniformValue(hasNativeEmissiveMaskLocation_, 0);
        program_.setUniformValue(hasFinishPatternLocation_, 0);
        program_.setUniformValue(hasFinishNormalLocation_, 0);
        program_.setUniformValue(hasFinishSurfaceLocation_, 0);
        program_.setUniformValue(finishMetalMaskModeLocation_, 0);
        functions->glUniform3i(finishUvChannelsLocation_, -1, -1, -1);
        for (const auto &mesh : wireframeMeshes_) {
            if (!partVisible(mesh->carPartType, mesh->stockPart, mesh->partOptionIds)) {
                continue;
            }
            const int allowedSides = wireframeSide_ >= 0
                ? mesh->allowedSides & (1 << wireframeSide_)
                : mesh->allowedSides;
            if (allowedSides == 0) {
                continue;
            }
            program_.setUniformValue(
                useDirectUvLocation_, mesh->hasDirectLiveryUv ? 1 : 0);
            program_.setUniformValue(allowedSidesLocation_, allowedSides);
            program_.setUniformValue(mvpLocation_, viewProjection * mesh->model);
            program_.setUniformValue(modelLocation_, mesh->model);
            mesh->vao.bind();
            functions->glDrawElements(
                GL_LINES, mesh->indexCount, GL_UNSIGNED_INT, nullptr);
            mesh->vao.release();
        }
        program_.setUniformValue(wireframeOverlayLocation_, 0);
        functions->glDepthMask(GL_TRUE);
        functions->glEnable(GL_DEPTH_TEST);
    }

    paintDiagnosticsLogged_ = true;

    if (useLiveryProjection) {
        functions->glActiveTexture(GL_TEXTURE1);
        functions->glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        functions->glActiveTexture(GL_TEXTURE0);
        functions->glBindTexture(GL_TEXTURE_2D, 0);
    }
    for (int unit = 2; unit <= kNativeGlossUnit; ++unit) {
        functions->glActiveTexture(GL_TEXTURE0 + unit);
        functions->glBindTexture(GL_TEXTURE_2D, 0);
    }
    functions->glActiveTexture(GL_TEXTURE0);
    program_.release();
}

} // namespace gui
