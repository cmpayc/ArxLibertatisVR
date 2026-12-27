/*
 * Copyright 2026 Arx Libertatis VR contributors <kazakov.s.fl@gmail.com>
 *
 * This file is part of Arx Libertatis.
 *
 * Arx Libertatis is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Arx Libertatis is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Arx Libertatis.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef ARX_GRAPHICS_D3D11_D3D11SHADERS_H
#define ARX_GRAPHICS_D3D11_D3D11SHADERS_H

/*
 * HLSL emulation of the OpenGL fixed-function state used by the OpenGL backend:
 *  - pre-transformed (TL) and model-view-projection transformed vertices
 *  - up to three GL_COMBINE texture stages (replace / modulate 1x 2x 4x)
 *  - linear fog based on the eye-plane distance
 *  - alpha test
 *
 * Clip-space z is remapped from the OpenGL [-w, w] range to the Direct3D [0, w]
 * range so that clipping and depth values are identical to the OpenGL backend.
 */
static const char d3d11ShaderSource[] = R"HLSL(

#ifdef __spirv__
#define half_t min16float
#define half2_t min16float2
#define half3_t min16float3
#define half4_t min16float4
#else
#define half_t float
#define half2_t float2
#define half3_t float3
#define half4_t float4
#endif

#ifdef MULTIVIEW
struct VSViewConstants {
	float4x4 transform;
	float4 camera; // World position of the camera
	float4x4 modelToWorld; // From pre-transformed model vertices to world space, for per-pixel highlights
	#ifdef MODEL_TESSELLATION
	float4x4 worldToClip; // From world space to clip space in the 3D scene, for tessellated models
	#endif
};

[[vk::binding(0, 0)]] cbuffer VSConstants : register(b0) {
	VSViewConstants vsViews[2];
};
#else
#ifdef __spirv__
[[vk::binding(0, 0)]] // Also for the domain shader
#endif
cbuffer VSConstants : register(b0) {
	float4x4 transform;
	#ifndef __spirv__
	float4 jitter; // xy = sub-pixel offset in normalized device coordinates
	#endif
	float4 camera; // World position of the camera
	float4x4 modelToWorld; // From pre-transformed model vertices to world space, for per-pixel highlights
	#if !defined(__spirv__) || defined(MODEL_TESSELLATION)
	float4x4 worldToClip; // From world space to clip space in the 3D scene, for tessellated models
	#endif
	#ifndef __spirv__
	float4x4 prevTransform; // Like transform for the positions of the previous frame (differs for VR eyes)
	#endif
};
#endif

cbuffer PSConstants : register(b0) {
	int4 stages[3]; // x = color op, y = alpha op, z = has texture
	float4 fogColor;
	float4 fogParams; // x = start, y = end, z = enabled, w = alpha reference (< 0: no test)
	// x = normal map slope scale, y = parallax depth relative to the texture size, z = cavity darkening of models,
	// w = log2 of the relief map size (only set by Vulkan)
	float4 reliefParams;
	float4 specularParams; // x = highlight strength, y = exponent, z = metallic, w = highlight setting
	float4 surfaceParams; // x = reflectivity, y = 1 for blended draws, z = 1 for water surfaces, w = 1 for models
	float4 effectParams; // x = time in seconds (repeating), y = lava glow
	float4 materialParams; // x = brightness of the steel parts of armor (0: no armor), y = leather sheen
};

cbuffer ClearConstants : register(b1) {
	float4 clearColor;
	float4 clearDepth;
};

// Lights for per-pixel lighting of world geometry, see ApplyTileLights()
cbuffer LightConstants : register(b6) {
	int4 lightCount; // x = dynamic lights, y = debug view, z = all lights including the ones only for highlights
	float4 lights[256]; // Per light: position + fall end, color * intensity + 1 / (fall end - fall start)
};

#if defined(__spirv__) && defined(SCENE_SET1)
[[vk::binding(0, 1)]] Texture2D texture0 : register(t0);
[[vk::binding(1, 1)]] Texture2D texture1 : register(t1);
[[vk::binding(2, 1)]] Texture2D texture2 : register(t2);
[[vk::binding(3, 1)]] Texture2D reliefMap : register(t3); // Slope and height of the stage 0 texture, see psNormalMap
[[vk::binding(4, 1)]] SamplerState sampler0 : register(s0);
[[vk::binding(5, 1)]] SamplerState sampler1 : register(s1);
[[vk::binding(6, 1)]] SamplerState sampler2 : register(s2);
#else
Texture2D texture0 : register(t0);
Texture2D texture1 : register(t1);
Texture2D texture2 : register(t2);
Texture2D reliefMap : register(t3); // Slope and height of the stage 0 texture, see psNormalMap
SamplerState sampler0 : register(s0);
SamplerState sampler1 : register(s1);
SamplerState sampler2 : register(s2);
#endif

#ifdef SAMPLE_SHADING
#define INTERPOLATION sample
#else
#define INTERPOLATION
#endif

struct VSOutput {
	float4 position : SV_Position;
	half4_t color : COLOR0;
	float2 uv0 : TEXCOORD0;
	#if !defined(SIMPLE_SHADER) && !defined(WORLD_RELIEF_SHADER)
	float2 uv1 : TEXCOORD1;
	float2 uv2 : TEXCOORD2;
	#endif
	float fog : TEXCOORD3;
	#ifndef SIMPLE_SHADER
	#ifndef __spirv__
	float4 clip : TEXCOORD4;     // Clip position without jitter
	float4 prevClip : TEXCOORD5; // Clip position in the previous frame, w <= 0 if unknown
	#endif
	float3 world : TEXCOORD6;    // World position for per-pixel lighting
	float3 normal : TEXCOORD7;   // World normal for per-pixel lighting, zero if not lit
	float3 view : TEXCOORD8;     // From the world position to the camera
	#endif
};

struct PSInput {
	float4 position : SV_Position;
	half4_t color : COLOR0;
	INTERPOLATION float2 uv0 : TEXCOORD0;
	#if !defined(SIMPLE_SHADER) && !defined(WORLD_RELIEF_SHADER)
	INTERPOLATION float2 uv1 : TEXCOORD1;
	INTERPOLATION float2 uv2 : TEXCOORD2;
	#endif
	float fog : TEXCOORD3;
	#ifndef SIMPLE_SHADER
	#ifndef __spirv__
	float4 clip : TEXCOORD4;
	float4 prevClip : TEXCOORD5;
	#endif
	INTERPOLATION float3 world : TEXCOORD6;
	INTERPOLATION float3 normal : TEXCOORD7;
	float3 view : TEXCOORD8;
	#endif
};

struct PSOutput {
	half4_t color : SV_Target0;
	#ifndef __spirv__
	float4 motion : SV_Target1; // xy = previous - current position in NDC, w = 1 if valid
	float4 surface : SV_Target2; // xy = encoded normal, z = reflectivity, w = 1 to replace the old value
	float4 shading : SV_Target3; // x = brightness of the light at the surface, y = 1 if shadows can darken it, w = 1 to replace
	#elif defined(SURFACE_OUTPUT)
	// Like SV_Target2 and SV_Target3 of Direct3D 11, only while the reflections or the shadows are enabled
	float4 surface : SV_Target1;
	float4 shading : SV_Target2;
	#endif
};

#if defined(__spirv__) && defined(SCENE_SET1)
// Opaque draws clear the bloom mask in the scene alpha, see PipelineState::clearAlpha
[[vk::constant_id(0)]] const bool clearAlpha = false;
#define OUTPUT_COLOR(c) half4_t((c).rgb, clearAlpha ? half_t(0) : half_t((c).a))
#else
#define OUTPUT_COLOR(c) half4_t(c)
#endif

#ifdef MULTIVIEW
#define VS_VIEW_PARAM , uint viewIndex : SV_ViewID
#define VS_TRANSFORM vsViews[viewIndex].transform
#define VS_CAMERA vsViews[viewIndex].camera
#define VS_MODEL_TO_WORLD vsViews[viewIndex].modelToWorld
#define VS_WORLD_TO_CLIP vsViews[viewIndex].worldToClip
#else
#define VS_VIEW_PARAM
#define VS_TRANSFORM transform
#define VS_CAMERA camera
#define VS_MODEL_TO_WORLD modelToWorld
#define VS_WORLD_TO_CLIP worldToClip
#endif

#ifdef SIMPLE_SHADER
VSOutput makeSimpleOutput(float4 clip, half4_t color, float2 uv0) {
	VSOutput o;
	o.position = float4(clip.xy, (clip.z + clip.w) * 0.5, clip.w);
	o.color = color;
	o.uv0 = uv0;
	// The eye-plane distance - both the TL and the projection matrices put view.z into w
	o.fog = clip.w;
	return o;
}

VSOutput vsTL(float4 position : POSITION, half4_t color : COLOR, float2 uv : TEXCOORD0 VS_VIEW_PARAM) {
	return makeSimpleOutput(mul(VS_TRANSFORM, position), color, uv);
}

VSOutput vsWorld(float3 position : POSITION, half4_t color : COLOR, float2 uv : TEXCOORD0 VS_VIEW_PARAM) {
	return makeSimpleOutput(mul(VS_TRANSFORM, float4(position, 1)), color, uv);
}
#elif defined(WORLD_RELIEF_SHADER)
VSOutput vsWorld(float3 position : POSITION, half4_t color : COLOR, float2 uv : TEXCOORD0,
                 float3 normal : NORMAL VS_VIEW_PARAM) {
	float4 clip = mul(VS_TRANSFORM, float4(position, 1));
	VSOutput o;
	o.position = float4(clip.xy, (clip.z + clip.w) * 0.5, clip.w);
	o.color = color;
	o.uv0 = uv;
	o.fog = clip.w;
	o.world = position;
	o.normal = normal;
	o.view = VS_CAMERA.xyz - position;
	return o;
}
#else
VSOutput makeOutput(float4 clip, float4 prevClip, half4_t color, float2 uv0, float2 uv1, float2 uv2) {
	VSOutput o;
	#ifndef __spirv__
	o.position = float4(clip.xy + jitter.xy * clip.w, (clip.z + clip.w) * 0.5, clip.w);
	#else
	o.position = float4(clip.xy, (clip.z + clip.w) * 0.5, clip.w);
	#endif
	o.color = color;
	o.uv0 = uv0;
	o.uv1 = uv1;
	o.uv2 = uv2;
	// The eye-plane distance - both the TL and the projection matrices put view.z into w
	o.fog = clip.w;
	#ifndef __spirv__
	o.clip = clip;
	o.prevClip = prevClip;
	#endif
	o.world = float3(0, 0, 0);
	o.normal = float3(0, 0, 0);
	o.view = float3(0, 0, 0);
	return o;
}

VSOutput vsTL(float4 position : POSITION, half4_t color : COLOR, float2 uv : TEXCOORD0,
              #ifndef __spirv__
              float4 prevPosition : PREVPOSITION,
              #endif
              float3 normal : NORMAL VS_VIEW_PARAM) {
	#ifndef __spirv__
	float4 prevClip = prevPosition.w > 0 ? mul(prevTransform, prevPosition) : float4(0, 0, 0, 0);
	#else
	float4 prevClip = float4(0, 0, 0, 0);
	#endif
	VSOutput o = makeOutput(mul(VS_TRANSFORM, position), prevClip, color, uv, float2(0, 0), float2(0, 0));
	// Models provide a world space normal for per-pixel highlights
	if(dot(normal, normal) > 0) {
		float4 world = mul(VS_MODEL_TO_WORLD, position);
		o.world = world.xyz / world.w;
		o.normal = normal;
		o.view = VS_CAMERA.xyz - o.world;
	}
	return o;
}

VSOutput vsWorld(float3 position : POSITION, half4_t color : COLOR, float2 uv : TEXCOORD0,
                 float3 normal : NORMAL VS_VIEW_PARAM) {
	VSOutput o = makeOutput(mul(VS_TRANSFORM, float4(position, 1)), float4(0, 0, 0, 0), color, uv, float2(0, 0),
	                        float2(0, 0));
	o.world = position;
	o.normal = normal;
	o.view = VS_CAMERA.xyz - position;
	return o;
}

VSOutput vsWorld3(float3 position : POSITION, half4_t color : COLOR, float2 uv0 : TEXCOORD0,
                  float2 uv1 : TEXCOORD1, float2 uv2 : TEXCOORD2 VS_VIEW_PARAM) {
	VSOutput o = makeOutput(mul(VS_TRANSFORM, float4(position, 1)), float4(0, 0, 0, 0), color, uv0, uv1, uv2);
	o.world = position;
	o.view = VS_CAMERA.xyz - position;
	return o;
}
#endif

// Distance range where the parallax mapping fades out, and raymarch iteration counts
#ifdef MOBILE_RELIEF
static const float ParallaxFadeStart = 450;
static const float ParallaxFadeEnd = 900;
static const float PomMaxSteps = 6;
#else
static const float ParallaxFadeStart = 1200;
static const float ParallaxFadeEnd = 2000;
static const float PomLinearMax = 16;
static const float PomLinearMin = 6;
static const int PomBinarySteps = 4;
#endif

// Broad, weak highlights of leather, relative to the highlight setting
static const float LeatherExponent = 12;
static const float LeatherHighlight = 0.3;

// Diffuse light of the first diffuseCount lights and Blinn-Phong highlights of all lights if the exponent is not
// zero, with the same falloff as ApplyTileLights(). The normal and the view direction must be normalized.
void pixelLighting(float3 position, float3 normal, float3 view, int diffuseCount, int count, float exponent,
                   out half3_t diffuse, out half3_t specular) {
	diffuse = half3_t(0, 0, 0);
	specular = half3_t(0, 0, 0);
	float normalView = 0;
	// Highlights are below 1/4096 past this squared cosine, which is the case for most lights
	float minCosHalf2 = 0;
	[branch] if(exponent > 0) {
		normalView = dot(normal, view);
		minCosHalf2 = exp2(-24 / max(exponent, 1));
	}
	[loop] for(int i = 0; i < count; i++) {
		float4 a = lights[i * 2];
		float3 toLight = a.xyz - position;
		float distance2 = dot(toLight, toLight);
		float normalLight = dot(normal, toLight);
		if(distance2 >= a.w * a.w || normalLight <= 0) {
			continue;
		}
		float4 b = lights[i * 2 + 1];
		float invDist = rsqrt(max(distance2, 1e-8));
		float cosAngle = normalLight * invDist;
		half3_t lightColor = half3_t(b.rgb) * half_t(saturate((a.w - distance2 * invDist) * b.w));
		if(i < diffuseCount) {
			diffuse += lightColor * half_t(cosAngle);
		}
		if(exponent > 0) {
			// The half vector is the sum of two unit vectors, so its products follow from those of the vectors.
			// Full precision for the highlight shape: in FP16 the steps of the cosine near 1 raised to exponents up
			// to 128 (glass, water, crystal) show up as bands
			float normalHalf = cosAngle + normalView;
			float halfLength2 = 2 + 2 * dot(toLight, view) * invDist;
			// There is no half vector if the light is opposite to the viewer, only rounding errors
			if(normalHalf > 0 && halfLength2 > 1e-6 && normalHalf * normalHalf > minCosHalf2 * halfLength2) {
				float cosHalf2 = saturate(normalHalf * normalHalf / halfLength2);
				specular += lightColor * half_t(pow(cosHalf2, exponent * 0.5));
			}
		}
	}
	// Sharper highlights are brighter so that they keep about the same energy
	specular *= half_t((exponent + 8) / 32);
}

half3_t combineColor(int op, half3_t previous, half3_t texel) {
	if(op == 1) {
		return texel;
	} else if(op == 2) {
		return texel * previous;
	} else if(op == 3) {
		return texel * previous * half_t(2);
	} else if(op == 4) {
		return texel * previous * half_t(4);
	}
	return previous;
}

half_t combineAlpha(int op, half_t previous, half_t texel) {
	if(op == 1) {
		return texel;
	} else if(op == 2) {
		return texel * previous;
	} else if(op == 3) {
		return texel * previous * half_t(2);
	} else if(op == 4) {
		return texel * previous * half_t(4);
	}
	return previous;
}

half4_t combine(int4 stage, half4_t previous, half4_t texel) {
	return saturate(half4_t(combineColor(stage.x, previous.rgb, texel.rgb),
	                        combineAlpha(stage.y, previous.a, texel.a)));
}

)HLSL"
R"HLSL(
// How much light the flat and the bumped surface of a model get from the lights, for adjusting its vertex lighting
void modelReliefLighting(float3 position, float3 normal, float3 bumped, int count,
                         out float flatLight, out float bumpedLight) {
	flatLight = 0;
	bumpedLight = 0;
	[loop] for(int i = 0; i < count; i++) {
		float4 a = lights[i * 2];
		float3 toLight = a.xyz - position;
		float distance2 = dot(toLight, toLight);
		if(distance2 >= a.w * a.w) {
			continue;
		}
		float4 b = lights[i * 2 + 1];
		float distance = sqrt(distance2);
		float3 direction = toLight / max(distance, 0.0001);
		float intensity = dot(b.rgb, float3(0.333, 0.333, 0.333)) * saturate((a.w - distance) * b.w);
		flatLight += intensity * saturate(dot(normal, direction));
		bumpedLight += intensity * saturate(dot(bumped, direction));
	}
}

#ifdef MOBILE_RELIEF
float2 parallaxMobile(float2 uv0, float2 offset, float2 dx0, float2 dy0); // In vulkanShaderSource
#endif

// Lava churns: its texture is slowly pushed around by overlapping waves over the surface (frequencies of the time are
// multiples of 0.1, see LavaTimePeriod)
float2 lavaFlow(float3 world, float time) {
	float2 p = world.xz * 0.01;
	float2 flow;
	flow.x = sin(p.y * 1.3 + time * 0.6) + 0.5 * sin(p.x * 2.1 - p.y * 0.7 + time * 0.9);
	flow.y = cos(p.x * 1.1 - time * 0.5) + 0.5 * cos(p.y * 1.9 + p.x * 0.8 - time * 0.7);
	return flow * 0.02;
}

// How hot the lava is at a point, pulsing slowly in large patches
float lavaPulse(float3 world, float time) {
	float2 p = world.xz * 0.006;
	return 0.65 + 0.35 * sin(p.x * 1.7 + p.y * 1.3 + time * 1.2) * sin(p.y * 2.3 - p.x * 0.9 - time * 0.8);
}

#if !defined(__spirv__) || defined(SURFACE_OUTPUT)
// Octahedral encoding of a unit vector into [0, 1]^2
float2 encodeNormal(float3 n) {
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	float2 e = n.xy;
	if(n.z < 0) {
		e = (1 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1, n.y >= 0 ? 1 : -1);
	}
	return e * 0.5 + 0.5;
}
#endif

float3 decodeNormal(float2 e) {
	e = e * 2 - 1;
	float3 n = float3(e, 1 - abs(e.x) - abs(e.y));
	float t = saturate(-n.z);
	n.xy += float2(n.x >= 0 ? -t : t, n.y >= 0 ? -t : t);
	return normalize(n);
}

)HLSL"
R"HLSL(
#if !defined(SIMPLE_SHADER) && !defined(WORLD_RELIEF_SHADER)
PSOutput psMain(PSInput input
#ifdef SAMPLE_SHADING
                , uint sampleIndex : SV_SampleIndex
#endif
                ) {
	
	float4 color = input.color;
	
	// Gradients must be computed outside of flow control
	float2 dx0 = ddx(input.uv0), dy0 = ddy(input.uv0);
	float2 dx1 = ddx(input.uv1), dy1 = ddy(input.uv1);
	float2 dx2 = ddx(input.uv2), dy2 = ddy(input.uv2);
	float3 worldDx = ddx(input.world), worldDy = ddy(input.world);
	
	// The vertex color holds the static lighting
	float normalLength = dot(input.normal, input.normal);
	float3 normal = input.normal * rsqrt(max(normalLength, 1e-20));
	// Water surfaces face up, with ripples from the two animated layers of the water texture
	bool water = surfaceParams.z != 0;
	[branch] if(water) {
		float2 ripple = texture0.SampleGrad(sampler0, input.uv0, dx0, dy0).rg
		                - texture1.SampleGrad(sampler1, input.uv1, dx1, dy1).rg;
		normal = normalize(float3(ripple.x * 0.3, -1, ripple.y * 0.3));
		normalLength = 1;
	}
	bool relief = normalLength > 0.01 && stages[0].w != 0;
	
	// Tangent frame from the screen-space derivatives (Christian Schüler, "Normal Mapping Without Precomputed
	// Tangents"): the world-space gradients of the texture coordinates, multiplied by det
	float3 dp2perp = cross(worldDy, normal);
	float3 dp1perp = cross(normal, worldDx);
	float3 gradU = dp2perp * dx0.x + dp1perp * dy0.x;
	float3 gradV = dp2perp * dx0.y + dp1perp * dy0.y;
	
	float2 uv0 = input.uv0;
	bool lava = effectParams.y > 0;
	[branch] if(lava) {
		uv0 += lavaFlow(input.world, effectParams.x);
	}

	// Parallax occlusion mapping: march the view ray through the height field below the surface, with the
	// average height at the surface
	bool hasReliefSample = false;
	float4 cachedRelief = float4(0.5, 0.5, 0.5, 1);
	[branch] if(relief && reliefParams.y > 0) {
		float det = dot(worldDx, dp2perp);
		float viewDistance = length(input.view);
		float3 view = input.view / max(viewDistance, 0.0001);
		float cosView = dot(view, normal);
		float fade = saturate((ParallaxFadeEnd - viewDistance) / (ParallaxFadeEnd - ParallaxFadeStart));
		float uvPerWorld = sqrt(length(gradU) * length(gradV)) / max(abs(det), 1e-20);
		[branch] if(cosView > 0.05 && fade > 0 && abs(det) > 1e-20 && uvPerWorld > 0) {
			// Texture coordinate change from the surface to the full depth along the view ray
			float depth = reliefParams.y * fade / uvPerWorld;
			float2 offset = -float2(dot(gradU, view), dot(gradV, view)) / det * (depth / max(cosView, 0.2));
			#ifdef MOBILE_RELIEF
			uv0 = parallaxMobile(uv0, offset, dx0, dy0);
			#else
			int steps = int(lerp(PomLinearMax, PomLinearMin, saturate(cosView)));
			float stepSize = 1.0 / steps;
			float2 uv = uv0 - offset * 0.5;
			float2 delta = offset * stepSize;
			float layer = 0;
			float4 reliefSample = reliefMap.SampleGrad(sampler0, uv, dx0, dy0);
			float surface = 1 - reliefSample.b;
			float2 previousUV = uv;
			[loop] for(int i = 0; i < steps && layer < surface; i++) {
				previousUV = uv;
				uv += delta;
				layer += stepSize;
				reliefSample = reliefMap.SampleGrad(sampler0, uv, dx0, dy0);
				surface = 1 - reliefSample.b;
			}
			// Refine the intersection between the last two steps with a binary search
			float2 startUV = previousUV;
			float startLayer = layer - stepSize;
			float2 endUV = uv;
			float endLayer = layer;
			[unroll] for(int j = 0; j < PomBinarySteps; j++) {
				float2 middleUV = (startUV + endUV) * 0.5;
				float middleLayer = (startLayer + endLayer) * 0.5;
				reliefSample = reliefMap.SampleGrad(sampler0, middleUV, dx0, dy0);
				if(middleLayer < 1 - reliefSample.b) {
					startUV = middleUV;
					startLayer = middleLayer;
				} else {
					endUV = middleUV;
					endLayer = middleLayer;
				}
			}
			uv0 = (startUV + endUV) * 0.5;
			cachedRelief = reliefSample;
			hasReliefSample = true;
			#endif
		}
	}
	
	float3 flatNormal = normal;
	// Bumped normal for the lighting and the reflections
	[branch] if(relief && reliefParams.x > 0) {
		float scale = rsqrt(max(max(dot(gradU, gradU), dot(gradV, gradV)), 1e-20));
		// Height grows with the brightness, the surface normal leans against the slope
		[branch] if(!hasReliefSample) {
			cachedRelief = reliefMap.SampleGrad(sampler0, uv0, dx0, dy0);
		}
		float2 slope = (cachedRelief.rg * 2 - 1) * reliefParams.x;
		float3 bumped = normalize(normal - (gradU * slope.x + gradV * slope.y) * scale);
		if(all(isfinite(bumped))) {
			normal = bumped;
		}
	}
	
	// Armor: the grey parts of its texture are steel and the yellow ones brass, they get the highlights and reflect,
	// the rest (straps, cloth, flesh) has the broad sheen of leather
	bool armor = materialParams.x > 0 && stages[0].z != 0;
	float metal = 1;
	float sheen = 0;
	float exponent = specularParams.y;
	[branch] if(armor) {
		float3 base = texture0.SampleGrad(sampler0, uv0, dx0, dy0).rgb;
		float brightest = max(base.r, max(base.g, base.b));
		float saturation = (brightest - min(base.r, min(base.g, base.b))) / max(brightest, 0.001);
		float steel = (1 - smoothstep(0.12, 0.3, saturation)) * smoothstep(materialParams.x, materialParams.x + 0.2, brightest);
		// Brass is yellow: much less blue than red, unlike brown leather or red flesh
		float yellow = smoothstep(0.4, 0.25, base.b / max(base.r, 0.001)) * smoothstep(0.45, 0.6, base.g / max(base.r, 0.001));
		float brass = yellow * smoothstep(0.3, 0.5, saturation) * smoothstep(0.35, 0.6, brightest);
		metal = saturate(steel + brass);
		// Dark leather shines, bright skin hardly
		sheen = (1 - metal) * materialParams.y * (1 - smoothstep(0.45, 0.75, brightest));
		exponent = lerp(LeatherExponent, specularParams.y, metal);
	}

	// Add the dynamic lights
	half3_t dynamicLight = half3_t(0, 0, 0);
	half3_t specular = half3_t(0, 0, 0);
	bool shiny = specularParams.x > 0 && lightCount.z > 0;
	[branch] if((lightCount.x > 0 || shiny) && normalLength > 0.01) {
		// Water is drawn on top of the lit ground and models are already lit, they only get the highlights
		int diffuseCount = (water || surfaceParams.w != 0) ? 0 : lightCount.x;
		pixelLighting(input.world, normal, normalize(input.view), diffuseCount, shiny ? lightCount.z : diffuseCount,
		              shiny ? exponent : 0, dynamicLight, specular);
		specular *= half_t(armor ? specularParams.x * metal + specularParams.w * LeatherHighlight * sheen : specularParams.x);
		color.rgb = saturate(color.rgb + float3(dynamicLight));
	}
	
	// Models are lit per vertex: the relief changes that lighting by how much more or less light the bumped
	// surface gets than the flat one, and the hollows are darker
	[branch] if(relief && surfaceParams.w != 0 && reliefParams.x > 0) {
		float flatLight;
		float bumpedLight;
		modelReliefLighting(input.world, flatNormal, normal, lightCount.z, flatLight, bumpedLight);
		const float ambient = 0.15;
		color.rgb *= clamp((bumpedLight + ambient) / (flatLight + ambient), 0.6, 1.6);
		float height = cachedRelief.b;
		color.rgb *= 1 - saturate((0.5 - height) * 2) * 0.5 * reliefParams.z;
	}
	// The light that reaches the surface, which the dynamic shadows take away from
	float3 surfaceLight = saturate(color.rgb);
	#if !defined(__spirv__) || defined(SURFACE_OUTPUT)
	float incidentLight = dot(surfaceLight, float3(0.299, 0.587, 0.114));
	#endif
	float4 texel0 = float4(1, 1, 1, 1);
	[branch] if(stages[0].z != 0) {
		texel0 = texture0.SampleGrad(sampler0, uv0, dx0, dy0);
		color = combine(stages[0], half4_t(color), half4_t(texel0));
	}
	[branch] if(stages[1].z != 0) {
		color = combine(stages[1], half4_t(color), half4_t(texture1.SampleGrad(sampler1, input.uv1, dx1, dy1)));
	}
	[branch] if(stages[2].z != 0) {
		color = combine(stages[2], half4_t(color), half4_t(texture2.SampleGrad(sampler2, input.uv2, dx2, dy2)));
	}

	// Polished metal of armor reflects its surroundings. Without environment maps they are a room lit from above with
	// a bright horizon, as bright as the light at the surface: the metal gets contrast that moves with the view, but
	// is about as bright as before on average. Leather brightens a little at grazing angles.
	[branch] if(armor && normalLength > 0.01) {
		float3 view = input.view / max(length(input.view), 0.0001);
		float cosView = saturate(dot(view, normal));
		float strength = saturate(specularParams.w);
		[branch] if(metal > 0) {
			float3 reflected = reflect(-view, normal);
			float up = -reflected.y; // The y axis points down
			float environment = 0.3 + 0.8 * smoothstep(-0.3, 0.9, up) + 0.7 * exp(-abs(up + 0.05) * 10)
			                    + 0.2 * sin(reflected.x * 7) * sin(reflected.z * 5);
			// Metal reflects more and less tinted at grazing angles
			float fresnel = pow(1 - cosView, 5);
			float3 tint = lerp(texel0.rgb, saturate(texel0.rgb * 1.5 + 0.2), fresnel);
			float3 polished = color.rgb * 0.5 + surfaceLight * tint * (environment * 0.6);
			color.rgb = lerp(color.rgb, saturate(polished), metal * strength);
		}
		color.rgb = saturate(color.rgb + surfaceLight * texel0.rgb * (pow(1 - cosView, 3) * 0.6 * sheen * strength));
	}

	// Ice: its icy (bluish, not brown earth) parts look deep and cold, with cold light at grazing angles and twinkling
	// frost, and reflect the scene (see the surface output)
	float iceMask = 0;
	// Crystals and gems get the same look on the whole texture, clear instead of blue
	bool crystal = effectParams.w > 0;
	[branch] if((effectParams.z > 0 || crystal) && stages[0].z != 0) {
		iceMask = crystal ? effectParams.w : smoothstep(-0.08, 0.02, texel0.b - texel0.r) * effectParams.z;
		float3 view = input.view / max(length(input.view), 0.0001);
		float cosView = saturate(dot(view, flatNormal));
		// How much light the surface gets, from its color and its texture
		float3 luma = float3(0.299, 0.587, 0.114);
		float lighting = clamp(dot(color.rgb, luma) / max(dot(texel0.rgb, luma), 0.05), 0, 2);
		// A deeper layer of the ice seen through the surface, shifted with the view like the parallax mapping
		float det = dot(worldDx, dp2perp);
		float uvPerWorld = sqrt(length(gradU) * length(gradV)) / max(abs(det), 1e-20);
		[branch] if(abs(det) > 1e-20 && uvPerWorld > 0 && iceMask > 0) {
			float depth = 0.08 / uvPerWorld;
			float2 offset = -float2(dot(gradU, view), dot(gradV, view)) / det * (depth / max(cosView, 0.25));
			float3 inner = texture0.SampleGrad(sampler0, uv0 + offset, dx0, dy0).rgb;
			float3 deep = inner * (crystal ? float3(0.7, 0.75, 0.8) : float3(0.35, 0.52, 0.7)) * min(lighting, 1);
			color.rgb = lerp(color.rgb, deep, 0.4 * iceMask);
		}
		// Cold tint
		color.rgb = lerp(color.rgb, color.rgb * float3(0.75, 0.88, 1), (crystal ? 0.15 : 0.6) * iceMask);
		// Cold light at grazing angles, where ice reflects most
		float fresnel = pow(1 - cosView, 4);
		color.rgb += float3(0.35, 0.5, 0.65) * (fresnel * 0.08 * iceMask * saturate(lighting));
		// Frost twinkles as the view moves, close by only
		float3 cell = floor(input.world * 0.5 + view * 6);
		float hash = frac(sin(dot(cell, float3(12.9898, 78.233, 37.719))) * 43758.5453);
		float fade = saturate(1 - length(input.view) / 800);
		color.rgb += step(0.997, hash) * (0.25 * iceMask * fade * saturate(lighting * 2));
		color.rgb = saturate(color.rgb);
		// The earth between the ice is not shiny
		specular *= half_t(lerp(0.3, 1, iceMask));
	}

	// Metals tint the highlights with their color, darker parts of other surfaces are less shiny
	[branch] if(any(specular > 0)) {
		float luminance = dot(texel0.rgb, float3(0.299, 0.587, 0.114));
		float3 tint = lerp(saturate(luminance * 2).xxx, texel0.rgb * 1.5, specularParams.z * metal);
		color.rgb = saturate(color.rgb + specular * tint);
	}

	// Lava glows on its own: not darkened by the lighting, the bright cracks are hot and pulse, the dark crust cools
	float3 lavaGlow = float3(0, 0, 0);
	[branch] if(lava) {
		float heat = smoothstep(0.3, 0.85, dot(texel0.rgb, float3(0.299, 0.587, 0.114)));
		float3 lit = lerp(color.rgb, texel0.rgb, 0.7 * effectParams.y);
		color.rgb = lit * lerp(0.7, 1, heat);
		lavaGlow = float3(1, 0.45, 0.08) * (heat * heat * lavaPulse(input.world, effectParams.x) * 0.7
		                                    * effectParams.y);
	}

	if(fogParams.z != 0) {
		float f = saturate((fogParams.y - input.fog) / max(fogParams.y - fogParams.x, 0.0001));
		color.rgb = lerp(fogColor.rgb, color.rgb, f);
	}

	// The glow shines through the fog
	color.rgb = saturate(color.rgb + lavaGlow);
	
	if(color.a <= fogParams.w) {
		discard;
	}
	
	// Debug view: only the dynamic light of world geometry lit per pixel
	if(lightCount.y == 1 && normalLength > 0.01) {
		color.rgb = saturate(dynamicLight);
	}
	// Debug view: only the highlights of models
	if(lightCount.y == 2) {
		color.rgb = (surfaceParams.w != 0) ? saturate(specular * 4) : float3(0, 0, 0);
	}
	
	PSOutput o;
	o.color = OUTPUT_COLOR(color);
	#ifndef __spirv__
	// Per-object motion, only written for opaque geometry while the motion target is bound
	o.motion = float4(0, 0, 0, 0);
	if(input.prevClip.w > 0 && input.clip.w > 0) {
		o.motion = float4(input.prevClip.xy / input.prevClip.w - input.clip.xy / input.clip.w, 0, 1);
	}
	#endif
	#if !defined(__spirv__) || defined(SURFACE_OUTPUT)
	// Normal and reflectivity for the screen-space reflections: opaque draws always replace them, blended draws
	// only for reflective surfaces like water
	float reflectivity = (normalLength > 0.01) ? surfaceParams.x : 0;
	// Only the icy parts of ice textures reflect
	if(effectParams.z > 0 || effectParams.w > 0) {
		reflectivity *= iceMask;
	}
	// (surfaces without a normal get any valid one)
	float3 surfaceNormal = (normalLength > 0.01) ? normal : float3(0, -1, 0);
	o.surface = float4(encodeNormal(surfaceNormal), reflectivity, (surfaceParams.y == 0 || reflectivity > 0) ? 1 : 0);
	// Lit opaque world surfaces receive shadows, but not water, which has no normal of its own, or glowing lava.
	// Models do not: their shadow map depth is too coarse for their curved surfaces, which flickered.
	bool receiver = normalLength > 0.01 && !water && !lava && surfaceParams.w == 0;
	o.shading = float4(incidentLight, receiver ? 1 : 0, 0, (surfaceParams.y == 0) ? 1 : 0);
	#endif
	return o;
}
#endif

float4 vsClear(uint id : SV_VertexID) : SV_Position {
	float2 p = float2((id << 1) & 2, id & 2);
	return float4(p * float2(2, -2) + float2(-1, 1), clearDepth.x, 1);
}

float4 psClear() : SV_Target {
	return clearColor;
}

struct BlitOutput {
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

cbuffer BlitConstants : register(b8) {
	float4 blitRect; // The part of the source textures covered by the viewport: xy = offset, zw = size
};

BlitOutput vsBlit(uint id : SV_VertexID) {
	BlitOutput o;
	float2 p = float2((id << 1) & 2, id & 2);
	o.position = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
	o.uv = blitRect.xy + p * blitRect.zw;
	return o;
}

// Textured triangles with clip space positions, for the VR desktop view
BlitOutput vsOverlay(float4 position : POSITION, float2 uv : TEXCOORD0) {
	BlitOutput o;
	o.position = position;
	o.uv = uv;
	return o;
}

half4_t psBlit(BlitOutput input) : SV_Target {
	return half4_t(texture0.Sample(sampler0, input.uv));
}

cbuffer MotionConstants : register(b2) {
	float4x4 reprojection; // current clip space to previous clip space
	float4 targetSize; // xy = size, zw = 1 / size
	float4 motionRegion; // The view in the target (one eye in VR): xy = first pixel, zw = size
};

#ifdef MSAA_DEPTH
Texture2DMS<float> sceneDepth : register(t1);
#else
Texture2D<float> sceneDepth : register(t1);
#endif

)HLSL"
R"HLSL(
/*
 * The stencil of the scene: 1 where it gets no bloom, ambient occlusion or dynamic shadows (the book held in VR, see
 * setSceneEffectsExcluded), none bound reads 0
 */
#ifdef MSAA_DEPTH
Texture2DMS<uint2> sceneMask : register(t4);
#else
Texture2D<uint2> sceneMask : register(t4);
#endif

uint sceneMasked(int2 pixel) {
	#ifdef __spirv__
	/*
	 * Vulkan: a stencil view returns the stencil in the first component, and loads outside of the image are undefined
	 * (Direct3D 11 returns 0)
	 */
	uint width, height;
	#ifdef MSAA_DEPTH
	uint samples;
	sceneMask.GetDimensions(width, height, samples);
	#else
	sceneMask.GetDimensions(width, height);
	#endif
	pixel = clamp(pixel, int2(0, 0), int2(width, height) - 1);
	#define SCENE_MASK_CHANNEL r
	#else
	#define SCENE_MASK_CHANNEL g
	#endif
	#ifdef MSAA_DEPTH
	return sceneMask.Load(pixel, 0).SCENE_MASK_CHANNEL;
	#else
	return sceneMask.Load(int3(pixel, 0)).SCENE_MASK_CHANNEL;
	#endif
	#undef SCENE_MASK_CHANNEL
}
Texture2D<float4> objectMotion : register(t2);

struct MotionOutput {
	float2 motion : SV_Target0;
	float depth : SV_Target1;
};

/*
 * Camera motion vectors reconstructed from the depth buffer.
 * Depth values are in the OpenGL window range, which maps the projection's [0, 1] depth to [0.5, 1].
 */
MotionOutput psMotion(float4 position : SV_Position) {
	
	int2 pixel = int2(position.xy);
	#ifdef MSAA_DEPTH
	float depth = sceneDepth.Load(pixel, 0);
	#else
	float depth = sceneDepth.Load(int3(pixel, 0));
	#endif
	
	float z = depth * 2 - 1;
	float2 uv = (position.xy - motionRegion.xy) / motionRegion.zw;
	float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
	
	float4 previous = mul(reprojection, float4(ndc, z, 1));
	float2 previousNdc = previous.xy / previous.w;
	float2 previousUV = float2(previousNdc.x * 0.5 + 0.5, 0.5 - previousNdc.y * 0.5);
	
	MotionOutput o;
	o.motion = (previousUV - uv) * motionRegion.zw;
	o.depth = saturate(z);

	// Moving objects (characters, items) provide their own motion
	float4 object = objectMotion.Load(int3(pixel, 0));
	if(object.w > 0) {
		o.motion = object.xy * float2(0.5, -0.5) * motionRegion.zw;
	}
	
	return o;
}

float4 psDebugDepth(BlitOutput input) : SV_Target {
	// Approximate view distance for a projection with the near plane at 1
	float z = texture0.Sample(sampler0, input.uv).r;
	float distance = 1 / max(1 - z, 0.000001);
	return float4((1 - saturate(distance / 3000)).xxx, 1);
}

float4 psDebugMotion(BlitOutput input) : SV_Target {
	float2 motion = texture0.Sample(sampler0, input.uv).rg;
	// Full red / green at one pixel of horizontal / vertical motion per frame, blue at ten pixels
	return float4(saturate(abs(motion)), saturate(length(motion) * 0.1), 1);
}

float4 psDebugObjectMotion(BlitOutput input) : SV_Target {
	// Green where objects provide their own motion, red for the amount (in normalized device coordinates)
	float4 motion = texture0.Sample(sampler0, input.uv);
	return float4(saturate(length(motion.xy) * 300), motion.w * 0.5, 0, 1);
}

)HLSL" // MSVC limits the length of a single string literal
R"HLSL(

/*
 * Screen-space ambient occlusion, based on Scalable Ambient Obscurance (McGuire et al. 2012).
 * Positions and normals are reconstructed from the scene depth written by psMotion.
 */

/*
 * Direct3D 11 effects read the linear depth target written by psMotion. Vulkan binds the scene depth itself, which is
 * in the OpenGL window range: the [0, 1] depth of the projection is mapped to [0.5, 1].
 */
#ifdef __spirv__
#define PROJECTION_DEPTH(depth) saturate((depth) * 2 - 1)
#else
#define PROJECTION_DEPTH(depth) (depth)
#endif

cbuffer AmbientOcclusionConstants : register(b3) {
	float4 aoTarget;     // xy = size, zw = 1 / size
	float4 aoProjection; // x = 1 / projection[0][0], y = 1 / projection[1][1], z = near, w = far
	float4 aoParams;     // x = radius in world units, y = strength, z = bias, w = projected radius scale
	float4 aoRegion;     // The view in the target (one eye in VR): xy = first pixel, zw = size
	float4 aoCenter;     // xy = projection[2][0], projection[2][1]: the center of off-center projections (VR)
};

Texture2D<float> aoDepth : register(t0);
Texture2D<float> aoInput : register(t1);

// The ambient occlusion is computed at half the scene size from every second depth pixel
static const int AoScale = 2;

// The first and the last half size pixel of the view
int2 aoHalfMin() {
	return int2(uint2(aoRegion.xy) / AoScale);
}

int2 aoHalfMax() {
	return int2((uint2(aoRegion.xy + aoRegion.zw) + AoScale - 1) / AoScale) - 1;
}

float aoViewDistance(float depth) {
	return aoProjection.z * aoProjection.w / (aoProjection.w - depth * (aoProjection.w - aoProjection.z));
}

float3 aoViewPosition(int2 pixel) {
	pixel = clamp(pixel, int2(aoRegion.xy), int2(aoRegion.xy + aoRegion.zw) - 1);
	float distance = aoViewDistance(PROJECTION_DEPTH(aoDepth.Load(int3(pixel, 0))));
	float2 ndc = (float2(pixel) - aoRegion.xy + 0.5) / aoRegion.zw * float2(2, -2) + float2(-1, 1);
	return float3((ndc - aoCenter.xy) * aoProjection.xy * distance, distance);
}

float psAmbientOcclusion(float4 position : SV_Position) : SV_Target {
	
	int2 pixel = int2(position.xy) * AoScale;
	float depth = PROJECTION_DEPTH(aoDepth.Load(int3(pixel, 0)));
	if(depth >= 0.99999) {
		return 1; // Sky or nothing rendered
	}
	
	float3 center = aoViewPosition(pixel);
	
	// Normal from the neighbors with the smaller depth difference to avoid artifacts at edges
	float3 left = center - aoViewPosition(pixel - int2(1, 0));
	float3 right = aoViewPosition(pixel + int2(1, 0)) - center;
	float3 up = center - aoViewPosition(pixel - int2(0, 1));
	float3 down = aoViewPosition(pixel + int2(0, 1)) - center;
	float3 dx = (abs(left.z) < abs(right.z)) ? left : right;
	float3 dy = (abs(up.z) < abs(down.z)) ? up : down;
	float3 normal = normalize(cross(dy, dx));
	if(dot(normal, center) > 0) {
		normal = -normal;
	}
	
	// Interleaved gradient noise rotates the sample spiral per pixel, the blur removes the pattern
	float noise = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
	float angle = noise * 6.28318531;
	
	float radius = aoParams.x;
	float screenRadius = aoParams.w * radius / center.z;
	if(screenRadius < 1) {
		return 1;
	}
	screenRadius = min(screenRadius, 256);
	
	const int samples = 16;
	const float turns = 7;
	float radius2 = radius * radius;
	float sum = 0;
	[unroll] for(int i = 0; i < samples; i++) {
		float alpha = (float(i) + 0.5) / float(samples);
		float a = alpha * turns * 6.28318531 + angle;
		int2 offset = int2(float2(cos(a), sin(a)) * alpha * screenRadius);
		float3 v = aoViewPosition(pixel + offset) - center;
		float vv = dot(v, v);
		float vn = dot(v, normal);
		float f = max(radius2 - vv, 0);
		sum += f * f * f * max((vn - aoParams.z * center.z * 0.01) / (vv + 0.01 * radius2), 0);
	}
	
	// Scaled by the radius so that the result does not depend on the world units
	float occlusion = sum * 5 * radius / (radius2 * radius2 * radius2 * float(samples));
	return saturate(1 - occlusion);
}

// Depth-aware blur, horizontal or vertical
float psAmbientOcclusionBlur(float4 position : SV_Position) : SV_Target {
	
	int2 pixel = int2(position.xy);
	#ifdef BLUR_VERTICAL
	int2 axis = int2(0, 1);
	#else
	int2 axis = int2(1, 0);
	#endif
	
	float centerDistance = aoViewDistance(PROJECTION_DEPTH(aoDepth.Load(int3(pixel * AoScale, 0))));
	float sum = 0;
	float weights = 0;
	[unroll] for(int i = -4; i <= 4; i++) {
		int2 p = clamp(pixel + axis * i, aoHalfMin(), aoHalfMax());
		float distance = aoViewDistance(PROJECTION_DEPTH(aoDepth.Load(int3(p * AoScale, 0))));
		float weight = exp(-float(i * i) / 12) * exp(-abs(distance - centerDistance) / (centerDistance * 0.02 + 1));
		sum += aoInput.Load(int3(p, 0)) * weight;
		weights += weight;
	}
	
	return sum / weights;
}

// Upsampled from the four nearest half size values with similar depth, multiplied into the scene color by the
// blend state
float4 psApplyAmbientOcclusion(float4 position : SV_Position) : SV_Target {
	int2 pixel = int2(position.xy);
	if(sceneMasked(pixel)) {
		return float4(1, 1, 1, 1); // The hand above the book darkened it (user)
	}
	float centerDistance = aoViewDistance(PROJECTION_DEPTH(aoDepth.Load(int3(pixel, 0))));
	float2 halfPosition = (float2(pixel) + 0.5) / AoScale - 0.5;
	int2 base = int2(floor(halfPosition));
	float2 f = halfPosition - float2(base);
	float sum = 0;
	float weights = 0;
	[unroll] for(int i = 0; i < 4; i++) {
		int2 offset = int2(i & 1, i >> 1);
		int2 p = clamp(base + offset, aoHalfMin(), aoHalfMax());
		float2 bilinear = lerp(1 - f, f, float2(offset));
		float distance = aoViewDistance(PROJECTION_DEPTH(aoDepth.Load(int3(p * AoScale, 0))));
		float weight = bilinear.x * bilinear.y * exp(-abs(distance - centerDistance) / (centerDistance * 0.02 + 1)) + 1e-4;
		sum += aoInput.Load(int3(p, 0)) * weight;
		weights += weight;
	}
	float ao = lerp(1, sum / weights, aoParams.y);
	return float4(ao.xxx, 1);
}

float4 psDebugAmbientOcclusion(BlitOutput input) : SV_Target {
	return float4(texture0.Sample(sampler0, input.uv).rrr, 1);
}

)HLSL"
R"HLSL(
/*
 * Screen-space reflections: the reflected view ray of reflective pixels is marched through the scene depth and the
 * scene color where it hits is blended in, blurrier for rougher surfaces. Positions are reconstructed like for the
 * ambient occlusion.
 */

cbuffer ReflectionConstants : register(b7) {
	float4 ssrTarget;     // xy = size, zw = 1 / size
	float4 ssrProjection; // x = 1 / projection[0][0], y = 1 / projection[1][1], z = near, w = far
	float4 ssrView[3];    // Rows of the rotation from world space to the reconstructed view space
	float4 ssrParams;     // x = strength, y = maximum ray length, z = mip levels of the scene copy, w = debug view
	float4 ssrRegion;     // The view in the target (one eye in VR): xy = first pixel, zw = size
	float4 ssrCenter;     // xy = projection[2][0], projection[2][1]: the center of off-center projections (VR)
};

Texture2D<float> ssrDepth : register(t0);
Texture2D<float4> ssrSurface : register(t1);
Texture2D<float4> ssrColor : register(t2);

float ssrViewDistance(int2 pixel) {
	pixel = clamp(pixel, int2(ssrRegion.xy), int2(ssrRegion.xy + ssrRegion.zw) - 1);
	float depth = PROJECTION_DEPTH(ssrDepth.Load(int3(pixel, 0)));
	return ssrProjection.z * ssrProjection.w / (ssrProjection.w - depth * (ssrProjection.w - ssrProjection.z));
}

// Texture coordinates in the view, from 0 to 1 over the region
float2 ssrProject(float3 position) {
	float2 ndc = position.xy / (position.z * ssrProjection.xy) + ssrCenter.xy;
	return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

int2 ssrPixel(float2 uv) {
	return int2(ssrRegion.xy + uv * ssrRegion.zw);
}

// How far behind the depth buffer a ray may be and still count as a hit
float ssrThickness(float rayLength, float distance) {
	return 20 + rayLength * 0.1 + distance * 0.01;
}

float4 psReflection(float4 position : SV_Position) : SV_Target {
	
	int2 pixel = int2(position.xy);
	float4 surface = ssrSurface.Load(int3(pixel, 0));
	float reflectivity = surface.z;
	if(reflectivity <= 0.004 || PROJECTION_DEPTH(ssrDepth.Load(int3(pixel, 0))) >= 0.99999) {
		discard;
	}
	
	float distance = ssrViewDistance(pixel);
	float2 ndc = (float2(pixel) - ssrRegion.xy + 0.5) / ssrRegion.zw * float2(2, -2) + float2(-1, 1);
	float3 origin = float3((ndc - ssrCenter.xy) * ssrProjection.xy * distance, distance);
	float3 view = normalize(origin);
	
	float3 worldNormal = decodeNormal(surface.xy);
	float3 normal = normalize(float3(dot(ssrView[0].xyz, worldNormal), dot(ssrView[1].xyz, worldNormal),
	                                 dot(ssrView[2].xyz, worldNormal)));
	float cosView = -dot(view, normal);
	if(cosView <= 0) {
		discard;
	}
	float3 direction = reflect(view, normal);
	
	// Start slightly above the surface and stop in front of the near plane
	origin += normal * (1 + distance * 0.002);
	float maxLength = ssrParams.y;
	if(direction.z < 0) {
		maxLength = min(maxLength, (origin.z - ssrProjection.z * 2) / -direction.z);
	}
	if(maxLength <= 0) {
		discard;
	}
	
	// The steps grow with the distance, interleaved gradient noise hides the banding
	const int steps = 32;
	float noise = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
	float previousLength = 0;
	float hitLength = -1;
	[loop] for(int i = 1; i <= steps; i++) {
		float f = (float(i) - noise) / float(steps);
		float rayLength = f * f * maxLength;
		float3 p = origin + direction * rayLength;
		float2 uv = ssrProject(p);
		if(any(uv < 0) || any(uv > 1)) {
			break;
		}
		float behind = p.z - ssrViewDistance(ssrPixel(uv));
		if(behind > 0 && behind < ssrThickness(rayLength, p.z)) {
			hitLength = rayLength;
			break;
		}
		previousLength = rayLength;
	}
	if(hitLength < 0) {
		discard;
	}
	
	// Refine the hit between the last two steps
	float low = previousLength;
	float high = hitLength;
	[unroll] for(int j = 0; j < 5; j++) {
		float middle = (low + high) * 0.5;
		float3 p = origin + direction * middle;
		if(p.z > ssrViewDistance(ssrPixel(ssrProject(p)))) {
			high = middle;
		} else {
			low = middle;
		}
	}
	float2 hit = ssrProject(origin + direction * high);
	
	// Fade out near the screen edges, at the end of the ray and for rays coming back to the camera, which
	// often hit something that is hidden in the depth buffer
	float2 edge = min(hit, 1 - hit);
	float fade = saturate(min(edge.x, edge.y) * 10);
	fade *= 1 - saturate(high / ssrParams.y) * saturate(high / ssrParams.y);
	fade *= saturate(direction.z * 4 + 1);
	
	// Rough surfaces get blurry reflections, more so the further the reflected object is
	float roughness = 1 - reflectivity;
	float level = min(roughness * roughness * 2 * saturate(high / 400), ssrParams.z - 1);
	float3 color = ssrColor.SampleLevel(sampler0, (ssrRegion.xy + hit * ssrRegion.zw) * ssrTarget.zw, level).rgb;
	
	// More reflection at grazing angles (Schlick's approximation of the Fresnel factor)
	float fresnel = pow(1 - cosView, 5);
	float alpha = saturate(reflectivity * ssrParams.x * 3 * lerp(0.4, 1, fresnel)) * fade;
	
	// The reflection replaces only half as much of the surface color as it adds, so that reflections of darker
	// surroundings do not make wet surfaces darker
	return float4(color * alpha, (ssrParams.w != 0) ? 1 : alpha * 0.5);
}

/*
 * Bloom: bright parts of the scene are extracted, blurred through a chain of downsampled textures and
 * added back to the scene (similar to the Call of Duty: Advanced Warfare bloom).
 */

cbuffer BloomConstants : register(b4) {
	float4 bloomParams; // x = threshold, y = soft knee, z = intensity
	float4 bloomSource; // xy = 1 / source size, zw = source size
	float4 bloomClamp;  // The source texture coordinates of the view (one eye in VR): xy = minimum, zw = maximum
	float4 bloomFade;   // x = distance where the bloom starts to fade (0 = no fade), y = fade length, z = near, w = far
};

/*
 * Bright pixels further away give off less bloom (user: a light looked as bright from far away). Direct3D 11 only:
 * the Vulkan prefilter has no scene depth bound.
 */
float bloomDistanceFade(float2 uv) {
	float result = 1;
	#ifndef __spirv__
	if(bloomFade.x > 0) {
		int2 pixel = int2(clamp(uv, bloomClamp.xy, bloomClamp.zw) * bloomSource.zw);
		#ifdef MSAA_DEPTH
		float depth = sceneDepth.Load(pixel, 0);
		#else
		float depth = sceneDepth.Load(int3(pixel, 0));
		#endif
		// The OpenGL window range [0.5, 1], see psMotion
		float z = saturate(depth * 2 - 1);
		float distance = bloomFade.z * bloomFade.w / (bloomFade.w - z * (bloomFade.w - bloomFade.z));
		float fade = max(distance - bloomFade.x, 0) / bloomFade.y;
		result = 1 / (1 + fade * fade);
	}
	#endif
	return result;
}

half3_t bloomSample(float2 uv) {
	return half3_t(texture0.Sample(sampler0, clamp(uv, bloomClamp.xy, bloomClamp.zw)).rgb);
}

// A sample of the scene, none if any of the four pixels it filters gives off no bloom
half3_t bloomSampleScene(float2 uv) {
	int2 pixel = int2(floor(clamp(uv, bloomClamp.xy, bloomClamp.zw) * bloomSource.zw - 0.5));
	uint masked = sceneMasked(pixel) | sceneMasked(pixel + int2(1, 0)) | sceneMasked(pixel + int2(0, 1))
	              | sceneMasked(pixel + int2(1, 1));
	return masked ? half3_t(0, 0, 0) : bloomSample(uv) * half_t(bloomDistanceFade(uv));
}

half3_t bloomThreshold(half3_t color) {
	half_t brightness = max(color.r, max(color.g, color.b));
	half_t knee = half_t(bloomParams.y);
	half_t soft = clamp(brightness - half_t(bloomParams.x) + knee, half_t(0), half_t(2) * knee);
	soft = soft * soft / (half_t(4) * knee + half_t(0.0001));
	half_t contribution = max(soft, brightness - half_t(bloomParams.x)) / max(brightness, half_t(0.0001));
	return color * contribution;
}

half_t bloomKarisWeight(half3_t color) {
	// Averaging by luma weight avoids flickering from single bright pixels
	return half_t(1) / (half_t(1) + dot(color, half3_t(0.2126, 0.7152, 0.0722)));
}

// First downsample from the scene with the threshold
half4_t psBloomPrefilter(BlitOutput input) : SV_Target {
	float2 t = bloomSource.xy;
	half3_t a = bloomThreshold(bloomSampleScene(input.uv + t * float2(-1, -1)));
	half3_t b = bloomThreshold(bloomSampleScene(input.uv + t * float2(1, -1)));
	half3_t c = bloomThreshold(bloomSampleScene(input.uv + t * float2(-1, 1)));
	half3_t d = bloomThreshold(bloomSampleScene(input.uv + t * float2(1, 1)));
	half_t wa = bloomKarisWeight(a), wb = bloomKarisWeight(b), wc = bloomKarisWeight(c), wd = bloomKarisWeight(d);
	return half4_t((a * wa + b * wb + c * wc + d * wd) / (wa + wb + wc + wd), half_t(1));
}

half4_t psBloomDownsample(BlitOutput input) : SV_Target {
	float2 t = bloomSource.xy;
	half3_t sum = bloomSample(input.uv + t * float2(-1, -1)) + bloomSample(input.uv + t * float2(1, -1))
	            + bloomSample(input.uv + t * float2(-1, 1)) + bloomSample(input.uv + t * float2(1, 1));
	return half4_t(sum * half_t(0.25), half_t(1));
}

// 3x3 tent filter, added to the next larger level by the blend state
half4_t psBloomUpsample(BlitOutput input) : SV_Target {
	float2 t = bloomSource.xy;
	half3_t sum = bloomSample(input.uv) * half_t(4);
	sum += (bloomSample(input.uv + t * float2(-1, 0)) + bloomSample(input.uv + t * float2(1, 0))
	        + bloomSample(input.uv + t * float2(0, -1)) + bloomSample(input.uv + t * float2(0, 1))) * half_t(2);
	sum += bloomSample(input.uv + t * float2(-1, -1)) + bloomSample(input.uv + t * float2(1, -1))
	       + bloomSample(input.uv + t * float2(-1, 1)) + bloomSample(input.uv + t * float2(1, 1));
	return half4_t(sum / half_t(16), half_t(1));
}

/*
 * Added to the scene by the blend state. The glows of lights close to each other overlapped and added up to twice as
 * bright (user: a mess): the bloom saturates softly towards a limit instead, a weak glow stays about the same.
 */
half4_t psBloomComposite(BlitOutput input) : SV_Target {
	const half_t limit = half_t(0.5);
	half3_t bloom = psBloomUpsample(input).rgb * half_t(bloomParams.z);
	return half4_t(limit * (half_t(1) - exp(-bloom / limit)), half_t(1));
}

/*
 * Color grading, applied while copying the scene to the window.
 */

cbuffer GradingConstants : register(b5) {
	float4 gradeParams;    // x = contrast, y = saturation, z = vignette strength, w = window aspect ratio
	float4 gradeTint;      // rgb = color multiplier
	float4 gradeShadows;   // rgb = color offset in dark areas
	float4 gradeHighlights; // rgb = color offset in bright areas
	float4 gradeTone;      // x = exposure, y = gamma (< 1 brightens dark areas), z = contrast pivot
};

half4_t applyColorGrading(half3_t color, float2 uv) {

	color *= half3_t(gradeTint.rgb) * half_t(gradeTone.x);

	// Arx scenes are dark, lift the shadows and mid tones without changing white
	color = pow(max(color, half_t(0)), half_t(gradeTone.y));

	// Contrast around a dark pivot so that most of the image does not get darker
	color = (color - half_t(gradeTone.z)) * half_t(gradeParams.x) + half_t(gradeTone.z);
	
	half_t luma = dot(saturate(color), half3_t(0.2126, 0.7152, 0.0722));
	color = lerp(luma.xxx, color, half_t(gradeParams.y));
	
	// Split toning: separate tints for shadows and highlights
	color += half3_t(gradeShadows.rgb) * (half_t(1) - smoothstep(half_t(0), half_t(0.5), luma));
	color += half3_t(gradeHighlights.rgb) * smoothstep(half_t(0.4), half_t(1), luma);
	
	// Darken towards the corners
	float2 offset = (uv - 0.5) * float2(gradeParams.w, 1);
	half_t vignette = half_t(smoothstep(0.35, 1.1, length(offset) * 1.4));
	color *= half_t(1) - half_t(gradeParams.z) * vignette;
	
	return half4_t(saturate(color), half_t(1));
}

half4_t psColorGrading(BlitOutput input) : SV_Target {
	return applyColorGrading(half3_t(texture0.Sample(sampler0, input.uv).rgb), input.uv);
}

// Brightness of a texture mip level with bilinear filtering and clamping at the edges
float coarseBrightness(float2 uv, int level) {
	uint width, height, levels;
	texture0.GetDimensions(level, width, height, levels);
	float2 p = uv * float2(width, height) - 0.5;
	int2 base = int2(floor(p));
	float2 f = p - base;
	int2 last = int2(width, height) - 1;
	float h[2][2];
	[unroll] for(int y = 0; y < 2; y++) {
		[unroll] for(int x = 0; x < 2; x++) {
			int2 texel = clamp(base + int2(x, y), 0, last);
			h[y][x] = dot(texture0.Load(int3(texel, level)).rgb, float3(0.2126, 0.7152, 0.0722));
		}
	}
	return lerp(lerp(h[0][0], h[0][1], f.x), lerp(h[1][0], h[1][1], f.x), f.y);
}

/*
 * Relief map generation: the brightness of a texture is used as height.
 *  - rg: the Sobel filter of the height gives the slope (height change per texel in u and v), scaled into [0, 1].
 *    Most textures are not seamless, so the samples are clamped to the edge instead of wrapping: comparing
 *    opposite edges would put a ridge around the border.
 *  - b: the height for parallax mapping, from a mip level of about 64 texels so that it follows the large shapes
 *    (stones and joints) instead of the fine detail, relative to the average brightness of the texture (its last
 *    mip level) with 0.5 at the average.
 */
float4 psNormalMap(float4 position : SV_Position) : SV_Target {
	
	uint width, height, levels;
	texture0.GetDimensions(0, width, height, levels);
	int2 size = int2(width, height);
	int2 pixel = int2(position.xy);
	
	float h[3][3];
	[unroll] for(int y = 0; y < 3; y++) {
		[unroll] for(int x = 0; x < 3; x++) {
			int2 p = clamp(pixel + int2(x - 1, y - 1), 0, size - 1);
			h[y][x] = dot(texture0.Load(int3(p, 0)).rgb, float3(0.2126, 0.7152, 0.0722));
		}
	}
	
	float du = (h[0][2] + 2 * h[1][2] + h[2][2]) - (h[0][0] + 2 * h[1][0] + h[2][0]);
	float dv = (h[2][0] + 2 * h[2][1] + h[2][2]) - (h[0][0] + 2 * h[0][1] + h[0][2]);
	
	// Flatten the outermost texels so that filtering across the border (wrap) blends equal slopes
	if(any(pixel == 0 || pixel == size - 1)) {
		du = dv = 0;
	}
	
	int level = clamp(int(log2(float(max(width, height)))) - 6, 0, int(levels) - 1);
	float coarse = coarseBrightness((float2(pixel) + 0.5) / float2(size), level);
	float average = dot(texture0.Load(int3(0, 0, levels - 1)).rgb, float3(0.2126, 0.7152, 0.0722));
	float relativeHeight = 0.5 + (coarse - average) * 2;
	
	return saturate(float4(du * 0.125 + 0.5, dv * 0.125 + 0.5, relativeHeight, 1));
}

)HLSL"
R"HLSL(
/*
 * Dynamic shadows of point lights. Each shadow casting light has two cube maps: one with the static world geometry
 * and one with the models of the current frame. After the scene is drawn, the light of each shadow casting light is
 * taken away from the pixels it does not reach, relative to the light that reached the surface (written by psMain).
 * Lights in the static lighting already have the shadows of the world, so only the models shadow them.
 */

cbuffer ShadowPassConstants : register(b8) {
	float4x4 shadowFace; // From the position relative to the light to the clip space of a cube map face
	float4 shadowLight;  // xyz = light position, w = model triangles closer than this to the light are ignored
};

struct ShadowVSOutput {
	float4 position : SV_Position;
	float3 offset : TEXCOORD0; // From the light to the vertex
};

ShadowVSOutput vsShadow(float3 position : POSITION) {
	ShadowVSOutput o;
	o.offset = position - shadowLight.xyz;
	o.position = mul(shadowFace, float4(o.offset, 1));
	return o;
}

// Lights carried by characters (or at the player's eyes) are inside their models, which would shadow everything
void psShadowCaster(ShadowVSOutput input) {
	if(dot(input.offset, input.offset) < shadowLight.w * shadowLight.w) {
		discard;
	}
}

static const int MaxShadowLights = 6;

// Shadows never take away more than this part of the light
static const float ShadowMaximum = 0.7;

cbuffer ShadowConstants : register(b9) {
	float4 shadowTarget;     // xy = size, zw = 1 / size
	float4 shadowProjection; // x = 1 / projection[0][0], y = 1 / projection[1][1], z = near, w = far
	float4 shadowView[3];    // Rows of the rotation from the reconstructed view space to world space
	float4 shadowParams;     // x = light count, y = filter taps, z = shadow map size
	float4 shadowFog;        // x = fog start, y = fog end
	float4 shadowRegion;     // The view in the target (one eye in VR): xy = first pixel, zw = size
	float4 shadowCenter;     // xy = projection[2][0], projection[2][1]: the center of off-center projections (VR)
	// Per light: position relative to the camera + fall start, brightness + fall end + strength + 1 if baked,
	// near plane + far plane + cube index
	float4 shadowLights[MaxShadowLights * 3];
};

Texture2D<float> shadowDepth : register(t0);
Texture2D<float4> shadowSurface : register(t1);
Texture2D<float4> shadowShading : register(t2);
TextureCubeArray<float> shadowWorldMaps : register(t5);
TextureCubeArray<float> shadowModelMaps : register(t6);
SamplerComparisonState shadowSampler : register(s3);

// Depth of a point relative to the light in the cube map face that contains it
float shadowMapDepth(float3 offset, float nearPlane, float farPlane) {
	float3 a = abs(offset);
	float z = max(a.x, max(a.y, a.z));
	return farPlane / (farPlane - nearPlane) - farPlane * nearPlane / ((farPlane - nearPlane) * z);
}

// How much of a disk around a point relative to the light the light reaches, past the world and past the models
void shadowVisibility(float3 offset, float3 tangent, float3 bitangent, float radius, float cube, float nearPlane,
                      float farPlane, float angle, int taps, out float world, out float model) {
	world = 0;
	model = 0;
	[loop] for(int i = 0; i < taps; i++) {
		// Vogel disk, rotated per pixel
		float r = sqrt((float(i) + 0.5) / float(taps)) * radius;
		float a = float(i) * 2.39996323 + angle;
		float3 p = offset + (tangent * cos(a) + bitangent * sin(a)) * r;
		float depth = shadowMapDepth(p, nearPlane, farPlane);
		float4 location = float4(p, cube);
		world += shadowWorldMaps.SampleCmpLevelZero(shadowSampler, location, depth);
		model += shadowModelMaps.SampleCmpLevelZero(shadowSampler, location, depth);
	}
	world /= float(taps);
	model /= float(taps);
}

// Factor for the scene color, multiplied into it by the blend state
float4 psShadow(float4 position : SV_Position) : SV_Target {

	int2 pixel = int2(position.xy);
	float depth = PROJECTION_DEPTH(shadowDepth.Load(int3(pixel, 0)));
	float4 shading = shadowShading.Load(int3(pixel, 0));
	// The book held in VR: the shading under it is the one of the surface behind it
	if(depth >= 0.99999 || shading.y < 0.5 || sceneMasked(pixel)) {
		return float4(1, 1, 1, 1);
	}

	// See psAmbientOcclusion() for the reconstruction of the view position
	float nearPlane = shadowProjection.z;
	float farPlane = shadowProjection.w;
	float distance = nearPlane * farPlane / (farPlane - depth * (farPlane - nearPlane));
	float2 ndc = (float2(pixel) - shadowRegion.xy + 0.5) / shadowRegion.zw * float2(2, -2) + float2(-1, 1);
	float3 view = float3((ndc - shadowCenter.xy) * shadowProjection.xy * distance, distance);
	// Relative to the camera, the world coordinates are too large for single precision
	float3 world = float3(dot(shadowView[0].xyz, view), dot(shadowView[1].xyz, view), dot(shadowView[2].xyz, view));
	float3 normal = decodeNormal(shadowSurface.Load(int3(pixel, 0)).xy);

	// Interleaved gradient noise rotates the filter disk per pixel
	float noise = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
	float angle = noise * 6.28318531;

	float total = max(shading.x, 0.02);
	float removed = 0;
	int count = int(shadowParams.x);
	[loop] for(int i = 0; i < count; i++) {
		float4 a = shadowLights[i * 3];
		float4 b = shadowLights[i * 3 + 1];
		float4 c = shadowLights[i * 3 + 2];
		// The light at the surface, see pixelLighting()
		float3 toLight = a.xyz - world;
		float distance2 = dot(toLight, toLight);
		if(distance2 >= b.y * b.y) {
			continue;
		}
		float lightDistance = sqrt(distance2);
		float3 direction = toLight / max(lightDistance, 0.0001);
		float cosAngle = dot(normal, direction);
		if(cosAngle <= 0) {
			continue;
		}
		float falloff = (lightDistance <= a.w) ? 1 : saturate((b.y - lightDistance) / max(b.y - a.w, 0.0001));
		float light = b.x * cosAngle * falloff * b.z;
		if(light < 0.002) {
			continue;
		}
		// The size of a shadow map texel at the surface, which is moved off the surface and towards the light by
		// about that much so that it does not shadow itself
		float3 offset = -toLight;
		float3 axes = abs(offset);
		float texel = 2 * max(axes.x, max(axes.y, axes.z)) / shadowParams.z;
		offset += normal * (texel * 1.5) + direction * texel;
		float3 tangent = normalize(cross(direction, (abs(direction.y) < 0.9) ? float3(0, 1, 0) : float3(1, 0, 0)));
		float3 bitangent = cross(direction, tangent);
		float worldVisible;
		float modelVisible;
		shadowVisibility(offset, tangent, bitangent, texel * 2.5, c.z, c.x, c.y, angle, int(shadowParams.y),
		                 worldVisible, modelVisible);
		// Baked lights only lose the light that models block where the world does not already block it
		float occlusion = (b.w > 0) ? (1 - modelVisible) * worldVisible : 1 - worldVisible * modelVisible;
		removed += light * occlusion;
	}

	float factor = max(1 - removed / total, 1 - ShadowMaximum);

	// Shadows disappear in the fog like the surfaces
	float fog = saturate((shadowFog.y - distance) / max(shadowFog.y - shadowFog.x, 0.0001));
	factor = lerp(1, factor, fog);

	return float4(factor.xxx, 1);
}

)HLSL";

/*
 * Shaders that only the Vulkan renderer uses (multiview and subpass inputs), compiled after d3d11ShaderSource, see
 * spirv_hlsl_source() in CMakeLists.txt. Not part of it as MSVC also limits the length of the concatenated literals.
 */
[[maybe_unused]] static const char vulkanShaderSource[] = R"HLSL(

Texture2DArray texture0Array : register(t0);
Texture2DArray texture1Array : register(t1);
#ifdef SUBPASS_INPUT // Any shader in a module with it needs a render pass
[[vk::input_attachment_index(0)]]
SubpassInput<float4> subpassColor : register(t0);
#endif

#ifdef MOBILE_RELIEF
/*
 * Parallax occlusion mapping for standalone headsets: the texture coordinates where the view ray hits the height field.
 * The offset is their change along the ray from the top to the bottom of the height field, whose middle is at uv0.
 *
 * The height comes from a mip level of about 64 texels (see psNormalMap). More than two steps per such texel and
 * anisotropic filtering cost a lot of texture bandwidth without showing more, so the steps depend on the length of the
 * offset (few when looking straight at a surface or from far away) and sample an explicit mip level.
 */
float2 parallaxMobile(float2 uv0, float2 offset, float2 dx0, float2 dy0) {
	float offset2 = dot(offset, offset);
	float footprint2 = max(max(dot(dx0, dx0), dot(dy0, dy0)), 1e-20);
	// The surface moves by a fraction of the offset, nothing to see if that is less than a pixel
	[branch] if(offset2 <= footprint2) {
		return uv0;
	}
	float steps = clamp(ceil(sqrt(offset2) * 128), 1, PomMaxSteps);
	float mip = 0.5 * log2(footprint2) + reliefParams.w - 1;
	float stepSize = 1 / steps;
	float2 delta = offset * stepSize;
	float2 uv = uv0 - offset * 0.5;
	float layer = 0;
	// How far the ray is above the surface
	float above = 1 - reliefMap.SampleLevel(sampler0, uv, mip).b;
	float previous = above;
	[loop] for(int i = 0; i < int(steps) && above > 0; i++) {
		previous = above;
		uv += delta;
		layer += stepSize;
		above = 1 - reliefMap.SampleLevel(sampler0, uv, mip).b - layer;
	}
	// The surface is about flat between the last two steps
	return uv - delta * saturate(above / min(above - previous, -1e-4));
}
#endif

struct BlitMultiviewOutput {
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
	nointerpolation uint viewIndex : TEXCOORD1;
};

#ifdef MULTIVIEW
BlitMultiviewOutput vsBlitMultiview(uint id : SV_VertexID, uint viewIndex : SV_ViewID) {
	BlitMultiviewOutput o;
	float2 p = float2((id << 1) & 2, id & 2);
	o.position = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
	o.uv = blitRect.xy + p * blitRect.zw;
	o.viewIndex = viewIndex;
	return o;
}
#endif

half4_t psBlitArray(BlitMultiviewOutput input) : SV_Target {
	return half4_t(texture0Array.Sample(sampler0, float3(input.uv, float(input.viewIndex))));
}

half3_t bloomSampleArray(float2 uv, uint viewIndex) {
	return half3_t(texture0Array.Sample(sampler0, float3(clamp(uv, bloomClamp.xy, bloomClamp.zw),
	                                                     float(viewIndex))).rgb);
}

// Mobile multiview bloom: alpha channel of the scene marks pixels excluded from bloom (held book/note = 1)
half3_t bloomSampleSceneAlphaArray(float2 uv, uint viewIndex) {
	half4_t s = half4_t(texture0Array.Sample(sampler0, float3(clamp(uv, bloomClamp.xy, bloomClamp.zw),
	                                                          float(viewIndex))));
	return s.rgb * (half_t(1) - saturate(s.a * half_t(4)));
}

half4_t psBloomPrefilterArray(BlitMultiviewOutput input) : SV_Target {
	float2 t = bloomSource.xy;
	half3_t a = bloomThreshold(bloomSampleSceneAlphaArray(input.uv + t * float2(-1, -1), input.viewIndex));
	half3_t b = bloomThreshold(bloomSampleSceneAlphaArray(input.uv + t * float2(1, -1), input.viewIndex));
	half3_t c = bloomThreshold(bloomSampleSceneAlphaArray(input.uv + t * float2(-1, 1), input.viewIndex));
	half3_t d = bloomThreshold(bloomSampleSceneAlphaArray(input.uv + t * float2(1, 1), input.viewIndex));
	half_t wa = bloomKarisWeight(a), wb = bloomKarisWeight(b), wc = bloomKarisWeight(c), wd = bloomKarisWeight(d);
	return half4_t((a * wa + b * wb + c * wc + d * wd) / (wa + wb + wc + wd), half_t(1));
}

half4_t psBloomDownsampleArray(BlitMultiviewOutput input) : SV_Target {
	float2 t = bloomSource.xy;
	half3_t sum = bloomSampleArray(input.uv + t * float2(-1, -1), input.viewIndex)
	            + bloomSampleArray(input.uv + t * float2(1, -1), input.viewIndex)
	            + bloomSampleArray(input.uv + t * float2(-1, 1), input.viewIndex)
	            + bloomSampleArray(input.uv + t * float2(1, 1), input.viewIndex);
	return half4_t(sum * half_t(0.25), half_t(1));
}

half4_t psBloomUpsampleArray(BlitMultiviewOutput input) : SV_Target {
	float2 t = bloomSource.xy;
	half3_t sum = bloomSampleArray(input.uv, input.viewIndex) * half_t(4);
	sum += (bloomSampleArray(input.uv + t * float2(-1, 0), input.viewIndex)
	        + bloomSampleArray(input.uv + t * float2(1, 0), input.viewIndex)
	        + bloomSampleArray(input.uv + t * float2(0, -1), input.viewIndex)
	        + bloomSampleArray(input.uv + t * float2(0, 1), input.viewIndex)) * half_t(2);
	sum += bloomSampleArray(input.uv + t * float2(-1, -1), input.viewIndex)
	       + bloomSampleArray(input.uv + t * float2(1, -1), input.viewIndex)
	       + bloomSampleArray(input.uv + t * float2(-1, 1), input.viewIndex)
	       + bloomSampleArray(input.uv + t * float2(1, 1), input.viewIndex);
	return half4_t(sum / half_t(16), half_t(1));
}

// 4-tap bilinear tent filter on quarter-res bloom level 0 fused into the final multiview compose pass
half3_t sampleFusedBloomArray(float2 uv, uint viewIndex) {
	float2 t = bloomSource.xy * 0.5;
	float layer = float(viewIndex);
	half3_t b = half3_t(texture1Array.Sample(sampler0, float3(clamp(uv + float2(-t.x, -t.y), bloomClamp.xy, bloomClamp.zw), layer)).rgb)
	          + half3_t(texture1Array.Sample(sampler0, float3(clamp(uv + float2( t.x, -t.y), bloomClamp.xy, bloomClamp.zw), layer)).rgb)
	          + half3_t(texture1Array.Sample(sampler0, float3(clamp(uv + float2(-t.x,  t.y), bloomClamp.xy, bloomClamp.zw), layer)).rgb)
	          + half3_t(texture1Array.Sample(sampler0, float3(clamp(uv + float2( t.x,  t.y), bloomClamp.xy, bloomClamp.zw), layer)).rgb);
	const half_t limit = half_t(0.5);
	half3_t bloom = b * (half_t(0.25) * half_t(bloomParams.z));
	return limit * (half_t(1) - exp(-bloom / limit));
}

half4_t psBlitBloomArray(BlitMultiviewOutput input) : SV_Target {
	half3_t color = half3_t(texture0Array.Sample(sampler0, float3(input.uv, float(input.viewIndex))).rgb);
	color = saturate(color + sampleFusedBloomArray(input.uv, input.viewIndex));
	return half4_t(color, half_t(1));
}

half4_t psColorGradingArray(BlitMultiviewOutput input) : SV_Target {
	return applyColorGrading(half3_t(texture0Array.Sample(sampler0, float3(input.uv, float(input.viewIndex))).rgb),
	                         input.uv);
}

half4_t psColorGradingBloomArray(BlitMultiviewOutput input) : SV_Target {
	half3_t color = half3_t(texture0Array.Sample(sampler0, float3(input.uv, float(input.viewIndex))).rgb);
	color = saturate(color + sampleFusedBloomArray(input.uv, input.viewIndex));
	return applyColorGrading(color, input.uv);
}

#ifdef SUBPASS_INPUT
half4_t psColorGradingSubpass(BlitOutput input) : SV_Target {
	return applyColorGrading(half3_t(subpassColor.SubpassLoad().rgb), input.uv);
}
#endif

)HLSL" // MSVC limits the length of a single string literal
R"HLSL(
#ifdef SIMPLE_SHADER
#ifdef NO_ALPHA_TEST
[earlydepthstencil]
#endif
PSOutput psMain(PSInput input) {
	half4_t color = input.color;
	[branch] if(stages[0].z != 0) {
		half4_t texel0 = half4_t(texture0.Sample(sampler0, input.uv0));
		color = combine(stages[0], color, texel0);
	}
	#ifndef NO_ALPHA_TEST
	if(color.a <= half_t(fogParams.w)) {
		discard;
	}
	#endif
	if(fogParams.z != 0) {
		half_t f = half_t(saturate((fogParams.y - input.fog) / max(fogParams.y - fogParams.x, 0.0001)));
		half3_t fogRgb = half3_t(fogColor.rgb);
		color.rgb = fogRgb + (color.rgb - fogRgb) * f;
	}
	PSOutput o;
	o.color = OUTPUT_COLOR(color);
	#ifdef SURFACE_OUTPUT
	// Not reflective, but opaque draws cover reflective surfaces
	o.surface = float4(0.5, 0.5, 0, (surfaceParams.y == 0) ? 1 : 0);
	// World surfaces that receive shadows use the other shaders
	o.shading = float4(0, 0, 0, (surfaceParams.y == 0) ? 1 : 0);
	#endif
	return o;
}
#elif defined(WORLD_RELIEF_SHADER)
/*
 * Opaque world geometry, with WORLD_ICE also the look of ice (see psMain of the general shader in d3d11ShaderSource)
 */
[earlydepthstencil]
PSOutput psMain(PSInput input) {

	half4_t color = input.color;

	// Gradients must be computed outside of flow control
	float2 dx0 = ddx(input.uv0), dy0 = ddy(input.uv0);
	float3 worldDx = ddx(input.world), worldDy = ddy(input.world);

	// The vertex color holds the static lighting
	float normalLength = dot(input.normal, input.normal);
	float3 normal = input.normal * rsqrt(max(normalLength, 1e-20));
	#ifdef WORLD_ICE
	float3 flatNormal = normal;
	#else
	bool relief = normalLength > 0.01 && stages[0].w != 0;
	#endif

	float viewDist2 = dot(input.view, input.view);
	float invViewDist = rsqrt(max(viewDist2, 1e-8));
	float viewDistance = viewDist2 * invViewDist;
	float3 viewDir = input.view * invViewDist;

	float2 uv0 = input.uv0;

	#ifdef WORLD_ICE
	// Ice also needs the tangent frame without a relief map, which leaves the relief parameters at zero
	float2 innerOffset = float2(0, 0);
	half_t innerStrength = half_t(0); // No deeper layer without a usable tangent frame, for example on glowing polygons
	bool tangentFrame = normalLength > 0.01;
	#else
	bool tangentFrame = relief && (reliefParams.y > 0 || reliefParams.x > 0);
	#endif
	[branch] if(tangentFrame) {
		// Tangent frame from screen-space derivatives
		float3 dp2perp = cross(worldDy, normal);
		float3 dp1perp = cross(normal, worldDx);
		float3 gradU = dp2perp * dx0.x + dp1perp * dy0.x;
		float3 gradV = dp2perp * dx0.y + dp1perp * dy0.y;

		#ifdef WORLD_ICE
		{
			// Texture coordinate change to a deeper layer of the ice along the view ray
			float det = dot(worldDx, dp2perp);
			float uvPerWorld = sqrt(length(gradU) * length(gradV)) / max(abs(det), 1e-20);
			[branch] if(abs(det) > 1e-20 && uvPerWorld > 0) {
				innerOffset = -float2(dot(gradU, viewDir), dot(gradV, viewDir)) / det
				              * (0.08 / uvPerWorld / max(dot(viewDir, normal), 0.25));
				innerStrength = half_t(0.4);
			}
		}
		#endif

		bool hasReliefSample = false;
		half4_t cachedRelief = half4_t(0.5, 0.5, 0.5, 1);

		// Parallax occlusion mapping: march the view ray through the height field below the surface
		[branch] if(reliefParams.y > 0) {
			float det = dot(worldDx, dp2perp);
			float cosView = dot(viewDir, normal);
			float fade = saturate((ParallaxFadeEnd - viewDistance) / (ParallaxFadeEnd - ParallaxFadeStart));
			float uvPerWorld = sqrt(length(gradU) * length(gradV)) / max(abs(det), 1e-20);
			[branch] if(cosView > 0.05 && fade > 0 && abs(det) > 1e-20 && uvPerWorld > 0) {
				float depth = reliefParams.y * fade / uvPerWorld;
				float2 offset = -float2(dot(gradU, viewDir), dot(gradV, viewDir)) / det * (depth / max(cosView, 0.2));
				#ifdef MOBILE_RELIEF
				uv0 = parallaxMobile(uv0, offset, dx0, dy0);
				#else
				int steps = int(lerp(PomLinearMax, PomLinearMin, saturate(cosView)));
				float stepSize = 1.0 / steps;
				float2 uv = uv0 - offset * 0.5;
				float2 delta = offset * stepSize;
				float layer = 0;
				half4_t reliefSample = half4_t(reliefMap.SampleGrad(sampler0, uv, dx0, dy0));
				float surface = 1 - float(reliefSample.b);
				float2 previousUV = uv;
				[loop] for(int i = 0; i < steps && layer < surface; i++) {
					previousUV = uv;
					uv += delta;
					layer += stepSize;
					reliefSample = half4_t(reliefMap.SampleGrad(sampler0, uv, dx0, dy0));
					surface = 1 - float(reliefSample.b);
				}
				float2 startUV = previousUV;
				float startLayer = layer - stepSize;
				float2 endUV = uv;
				float endLayer = layer;
				[unroll] for(int j = 0; j < PomBinarySteps; j++) {
					float2 middleUV = (startUV + endUV) * 0.5;
					float middleLayer = (startLayer + endLayer) * 0.5;
					reliefSample = half4_t(reliefMap.SampleGrad(sampler0, middleUV, dx0, dy0));
					if(middleLayer < 1 - float(reliefSample.b)) {
						startUV = middleUV;
						startLayer = middleLayer;
					} else {
						endUV = middleUV;
						endLayer = middleLayer;
					}
				}
				uv0 = (startUV + endUV) * 0.5;
				cachedRelief = reliefSample;
				hasReliefSample = true;
				#endif
			}
		}

		// Bumped normal for the lighting and highlights, reusing the final POM tap when available
		[branch] if(reliefParams.x > 0) {
			float scale = rsqrt(max(max(dot(gradU, gradU), dot(gradV, gradV)), 1e-20));
			half4_t reliefData = cachedRelief;
			[branch] if(!hasReliefSample) {
				reliefData = half4_t(reliefMap.SampleGrad(sampler0, uv0, dx0, dy0));
			}
			float2 slope = (float2(reliefData.rg) * 2 - 1) * reliefParams.x;
			float3 bumped = normalize(normal - (gradU * slope.x + gradV * slope.y) * scale);
			if(all(isfinite(bumped))) {
				normal = bumped;
			}
		}
	}

	// Dynamic lights and Blinn-Phong highlights
	half3_t dynamicLight = half3_t(0, 0, 0);
	half3_t specular = half3_t(0, 0, 0);
	bool shiny = specularParams.x > 0 && lightCount.z > 0;
	[branch] if((lightCount.x > 0 || shiny) && normalLength > 0.01) {
		int diffuseCount = lightCount.x;
		pixelLighting(input.world, normal, viewDir, diffuseCount, shiny ? lightCount.z : diffuseCount,
		              shiny ? specularParams.y : 0, dynamicLight, specular);
		specular *= half_t(specularParams.x);
		color.rgb = saturate(color.rgb + dynamicLight);
	}
	#ifdef SURFACE_OUTPUT
	// The light that reaches the surface, which the dynamic shadows take away from
	float incidentLight = dot(saturate(float3(color.rgb)), float3(0.299, 0.587, 0.114));
	#endif

	half4_t texel0 = half4_t(1, 1, 1, 1);
	[branch] if(stages[0].z != 0) {
		texel0 = half4_t(texture0.SampleGrad(sampler0, uv0, dx0, dy0));
		color = combine(stages[0], color, texel0);
	}

	#ifdef SURFACE_OUTPUT
	float reflectivity = (normalLength > 0.01) ? surfaceParams.x : 0;
	#endif

	#ifdef WORLD_ICE
	{
		// Only the icy (bluish, not brown earth) parts
		half_t iceMask = smoothstep(half_t(-0.08), half_t(0.02), texel0.b - texel0.r) * half_t(effectParams.z);
		// How much light the surface gets, from its color and its texture
		half3_t luma = half3_t(0.299, 0.587, 0.114);
		half_t lighting = clamp(dot(color.rgb, luma) / max(dot(texel0.rgb, luma), half_t(0.05)), half_t(0), half_t(2));
		// A deeper layer of the ice seen through the surface
		half_t innerBlend = innerStrength * iceMask;
		[branch] if(innerBlend > half_t(0)) {
			half3_t inner = half3_t(texture0.SampleGrad(sampler0, uv0 + innerOffset, dx0, dy0).rgb);
			half3_t deep = inner * half3_t(0.35, 0.52, 0.7) * min(lighting, half_t(1));
			color.rgb = lerp(color.rgb, deep, innerBlend);
		}
		// Cold tint
		color.rgb *= lerp(half3_t(1, 1, 1), half3_t(0.75, 0.88, 1), half_t(0.6) * iceMask);
		// Cold light at grazing angles, where ice reflects most
		half_t fresnel = half_t(1) - half_t(saturate(dot(viewDir, flatNormal)));
		fresnel *= fresnel;
		fresnel *= fresnel;
		color.rgb += half3_t(0.35, 0.5, 0.65) * (fresnel * half_t(0.08) * iceMask * saturate(lighting));
		// Frost twinkles as the view moves, close by only. The hash needs full precision.
		[branch] if(viewDistance < 800) {
			float3 cell = floor(input.world * 0.5 + viewDir * 6);
			float hash = frac(sin(dot(cell, float3(12.9898, 78.233, 37.719))) * 43758.5453);
			color.rgb += half_t(step(0.997, hash)) * (half_t(0.25) * iceMask * half_t(1 - viewDistance / 800)
			                                           * saturate(lighting * half_t(2)));
		}
		color.rgb = saturate(color.rgb);
		// The earth between the ice is not shiny
		specular *= lerp(half_t(0.3), half_t(1), iceMask);
		#ifdef SURFACE_OUTPUT
		reflectivity *= float(iceMask);
		#endif
	}
	#endif

	// Metals tint the highlights with their color, darker parts of other surfaces are less shiny
	[branch] if(any(specular > half_t(0))) {
		half_t luminance = dot(texel0.rgb, half3_t(0.299, 0.587, 0.114));
		half3_t tint = lerp(saturate(luminance * half_t(2)).xxx, texel0.rgb * half_t(1.5), half_t(specularParams.z));
		color.rgb = saturate(color.rgb + specular * tint);
	}

	if(fogParams.z != 0) {
		half_t f = half_t(saturate((fogParams.y - input.fog) / max(fogParams.y - fogParams.x, 0.0001)));
		half3_t fogRgb = half3_t(fogColor.rgb);
		color.rgb = fogRgb + (color.rgb - fogRgb) * f;
	}

	PSOutput o;
	o.color = OUTPUT_COLOR(color);
	#ifdef SURFACE_OUTPUT
	float3 surfaceNormal = (normalLength > 0.01) ? normal : float3(0, -1, 0);
	o.surface = float4(encodeNormal(surfaceNormal), reflectivity, (surfaceParams.y == 0 || reflectivity > 0) ? 1 : 0);
	o.shading = float4(incidentLight, (normalLength > 0.01) ? 1 : 0, 0, (surfaceParams.y == 0) ? 1 : 0);
	#endif
	return o;
}
#endif

)HLSL";

// The hull shader is compiled from this part alone, it crashes the shader compiler in the full source
static const char d3d11ModelPatchSource[] = R"HLSL(

/*
 * Tessellated models: model triangles from the CPU become curved point-normal triangles (Vlachos et al. 2001)
 * like in animation/MeshSmoothing.cpp. The corners stay where the CPU put them and the curved surface is
 * added as an offset, so that tessellated and other triangles of a model meet exactly.
 */

struct ModelPatchVertex {
	float3 world : WORLDPOS;
	float3 normal : NORMAL;
	float4 color : COLOR0;
	float2 uv : TEXCOORD0;
	float4 clip : TEXCOORD4;
	#ifndef __spirv__
	float4 prevClip : TEXCOORD5;
	#endif
	uint tessellation : TESSELLATION;
};

struct ModelPatchConstants {
	float edges[3] : SV_TessFactor;
	float inside : SV_InsideTessFactor;
	// Control points of the cubic Bezier triangle, bijk has the weight a^i b^j c^k
	float3 b210 : CONTROLPOINT0;
	float3 b120 : CONTROLPOINT1;
	float3 b021 : CONTROLPOINT2;
	float3 b012 : CONTROLPOINT3;
	float3 b102 : CONTROLPOINT4;
	float3 b201 : CONTROLPOINT5;
	float3 b111 : CONTROLPOINT6;
};

// Control point next to corner p on the edge towards q, projected onto the tangent plane at p if curve is 1
float3 modelEdgeControlPoint(float3 p, float3 q, float3 n, float curve) {
	return (2 * p + q - dot(q - p, n) * n * curve) / 3;
}

ModelPatchConstants hsModelPatchConstants(InputPatch<ModelPatchVertex, 3> patch) {
	
	// All corners have the same tessellation value
	uint tessellation = patch[0].tessellation;
	float segments = max(float(tessellation >> 3), 1);
	
	// The shader compiler crashes for conditionally straight edges, use weights instead
	float curve01 = 1 - float(tessellation & 1);
	float curve12 = 1 - float((tessellation >> 1) & 1);
	float curve20 = 1 - float((tessellation >> 2) & 1);
	
	float3 p0 = patch[0].world;
	float3 p1 = patch[1].world;
	float3 p2 = patch[2].world;
	float3 n0 = patch[0].normal;
	float3 n1 = patch[1].normal;
	float3 n2 = patch[2].normal;
	float3 b210 = modelEdgeControlPoint(p0, p1, n0, curve01);
	float3 b120 = modelEdgeControlPoint(p1, p0, n1, curve01);
	float3 b021 = modelEdgeControlPoint(p1, p2, n1, curve12);
	float3 b012 = modelEdgeControlPoint(p2, p1, n2, curve12);
	float3 b102 = modelEdgeControlPoint(p2, p0, n2, curve20);
	float3 b201 = modelEdgeControlPoint(p0, p2, n0, curve20);
	float3 e = (b210 + b120 + b021 + b012 + b102 + b201) / 6;
	float3 v = (p0 + p1 + p2) / 3;
	
	ModelPatchConstants c;
	c.edges[0] = segments;
	c.edges[1] = segments;
	c.edges[2] = segments;
	c.inside = segments;
	c.b210 = b210;
	c.b120 = b120;
	c.b021 = b021;
	c.b012 = b012;
	c.b102 = b102;
	c.b201 = b201;
	c.b111 = e + (e - v) * 0.5;
	
	return c;
}

[domain("tri")]
[partitioning("integer")]
[outputtopology("triangle_ccw")]
[outputcontrolpoints(3)]
[patchconstantfunc("hsModelPatchConstants")]
ModelPatchVertex hsModelPatch(InputPatch<ModelPatchVertex, 3> patch, uint id : SV_OutputControlPointID) {
	return patch[id];
}

)HLSL";

// Compiled after d3d11ShaderSource and d3d11ModelPatchSource
static const char d3d11ModelPatchStagesSource[] = R"HLSL(

ModelPatchVertex vsModelPatch(float4 position : POSITION, float4 color : COLOR, float2 uv : TEXCOORD0,
                              #ifndef __spirv__
                              float4 prevPosition : PREVPOSITION,
                              #endif
                              float3 normal : NORMAL, uint tessellation : TESSELLATION VS_VIEW_PARAM) {
	ModelPatchVertex o;
	float4 world = mul(VS_MODEL_TO_WORLD, position);
	o.world = world.xyz / world.w;
	o.normal = normal;
	o.color = color;
	o.uv = uv;
	o.clip = mul(VS_TRANSFORM, position);
	#ifndef __spirv__
	o.prevClip = prevPosition.w > 0 ? mul(prevTransform, prevPosition) : float4(0, 0, 0, 0);
	#endif
	o.tessellation = tessellation;
	return o;
}

[domain("tri")]
VSOutput dsModelPatch(ModelPatchConstants c, float3 location : SV_DomainLocation,
                      const OutputPatch<ModelPatchVertex, 3> patch VS_VIEW_PARAM) {
	
	float a = location.x;
	float b = location.y;
	float d = location.z;
	
	float3 flat = a * patch[0].world + b * patch[1].world + d * patch[2].world;
	float3 world = a * a * a * patch[0].world + b * b * b * patch[1].world + d * d * d * patch[2].world
	               + 3 * a * a * b * c.b210 + 3 * a * b * b * c.b120
	               + 3 * b * b * d * c.b021 + 3 * b * d * d * c.b012
	               + 3 * d * d * a * c.b102 + 3 * d * a * a * c.b201
	               + 6 * a * b * d * c.b111;
	
	// The curved surface is an offset to the flat triangle, which moves with it between frames
	float4 offset = mul(VS_WORLD_TO_CLIP, float4(world - flat, 0));
	float4 clip = a * patch[0].clip + b * patch[1].clip + d * patch[2].clip + offset;
	#ifndef __spirv__
	float4 prevClip = float4(0, 0, 0, 0);
	if(patch[0].prevClip.w > 0 && patch[1].prevClip.w > 0 && patch[2].prevClip.w > 0) {
		prevClip = a * patch[0].prevClip + b * patch[1].prevClip + d * patch[2].prevClip + offset;
	}
	#else
	float4 prevClip = float4(0, 0, 0, 0);
	#endif
	
	float4 color = a * patch[0].color + b * patch[1].color + d * patch[2].color;
	float2 uv = a * patch[0].uv + b * patch[1].uv + d * patch[2].uv;
	#ifdef SIMPLE_SHADER
	return makeSimpleOutput(clip, half4_t(color), uv);
	#else
	VSOutput o = makeOutput(clip, prevClip, half4_t(color), uv, float2(0, 0), float2(0, 0));
	
	float3 normal = a * patch[0].normal + b * patch[1].normal + d * patch[2].normal;
	if(dot(normal, normal) > 0) {
		o.world = world;
		o.normal = normalize(normal);
		o.view = VS_CAMERA.xyz - world;
	}
	
	return o;
	#endif
}

)HLSL";

#endif // ARX_GRAPHICS_D3D11_D3D11SHADERS_H
