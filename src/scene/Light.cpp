/*
 * Copyright 2011-2022 Arx Libertatis Team (see the AUTHORS file)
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
/* Based on:
===========================================================================
ARX FATALIS GPL Source Code
Copyright (C) 1999-2010 Arkane Studios SA, a ZeniMax Media company.

This file is part of the Arx Fatalis GPL Source Code ('Arx Fatalis Source Code'). 

Arx Fatalis Source Code is free software: you can redistribute it and/or modify it under the terms of the GNU General Public 
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

Arx Fatalis Source Code is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied 
warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with Arx Fatalis Source Code.  If not, see 
<http://www.gnu.org/licenses/>.

In addition, the Arx Fatalis Source Code is also subject to certain additional terms. You should have received a copy of these 
additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Arx 
Fatalis Source Code. If not, please request a copy in writing from Arkane Studios at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing Arkane Studios, c/o 
ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.
===========================================================================
*/
// Copyright (c) 1999-2000 ARKANE Studios SA. All rights reserved

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

#include "scene/Light.h"

#include "core/Application.h"
#include "core/GameTime.h"
#include "core/Core.h"

#include "game/Camera.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/Inventory.h"
#include "game/Player.h"

#include "graphics/Math.h"
#include "graphics/Draw.h"
#include "graphics/DrawLine.h"
#include "graphics/Renderer.h"

#include "platform/profiler/Profiler.h"

#include "scene/Object.h"
#include "scene/GameSound.h"
#include "scene/Interactive.h"
#include "scene/Rooms.h"
#include "scene/Tiles.h"

#include "util/Range.h"

static const float GLOBAL_LIGHT_FACTOR = 0.85f;

static const Color3f defaultAmbient = Color3f(0.09f, 0.09f, 0.09f);
static const int NPC_ITEMS_AMBIENT_VALUE_255 = 35;

std::vector<EERIE_LIGHT> g_staticLights;
util::HandleArray<LightHandle, EERIE_LIGHT, g_dynamicLightsMax> g_dynamicLights;

EERIE_LIGHT * g_culledDynamicLights[g_dynamicLightsMax];
size_t g_culledDynamicLightsCount = 0;

static EERIE_LIGHT * g_culledStaticLights[g_dynamicLightsMax];
size_t g_culledStaticLightsCount = 0;

void culledStaticLightsReset() {
	g_culledStaticLightsCount = 0;
}

void ColorMod::updateFromEntity(Entity * io, bool inBook) {
	
	factor = Color3f::white;
	term = Color3f::black;
	if(io) {
		factor *= io->special_color;
		term += io->highlightColor;
	}
	
	if(player.m_improve) {
		Color3f infra = (io) ? io->infracolor : Color3f(0.6f, 0.f, 1.f);
		
		factor *= infra;
		
		// Special case for drawing runes in book
		if(inBook) {
			term.r += infra.r * 512.f;
			term.g += infra.g;
			term.b += infra.b * 400.f;
		}
	}
	
	// Ambient light
	ambientColor = defaultAmbient * 255.f;
	if(io && (io->ioflags & (IO_NPC | IO_ITEM)))
		ambientColor = Color3f::gray(NPC_ITEMS_AMBIENT_VALUE_255);
}

void RecalcLight(EERIE_LIGHT * el) {
	el->rgb255 = el->rgb * 255.f;
	el->falldiffmul = 1.f / (el->fallend - el->fallstart);
}

void EERIE_LIGHT_GlobalInit() {
	
	for(EERIE_LIGHT & light : g_staticLights) {
		if(EERIE_LIGHT * dynLight = lightHandleGet(light.m_ignitionLightHandle)) {
			dynLight->m_exists = false;
		}
		if(light.m_damage) {
			DamageRequestEnd(light.m_damage);
			light.m_damage = { };
		}
	}
	
	g_culledStaticLightsCount = 0;
	g_staticLights.clear();
	
}

static void ComputeLight2DPos(EERIE_LIGHT * _pL) {
	
	Vec4f p = worldToClipSpace(_pL->pos);
	if(p.w <= 0.f) {
		return;
	}
	
	Vec3f pos2d = Vec3f(p) / p.w;
	
	if(pos2d.z > 0.f && pos2d.z < 1000.f) {
		float siz = 50;
		float fMaxdist = player.m_telekinesis ? 850 : 300;
		
		float t = siz * (1.0f - 1.0f * p.w / fMaxdist) + 10;

		_pL->m_screenRect = Rectf(pos2d.x - t, pos2d.y - t, pos2d.x + t, pos2d.y + t);
	}
}

void TreatBackgroundDynlights() {
	
	ARX_PROFILE_FUNC();
	
	for(EERIE_LIGHT & light : g_staticLights) {
		
		if(!(light.extras & EXTRAS_SEMIDYNAMIC)) {
			continue;
		}
		
		float fMaxdist = player.m_telekinesis ? 850 : 300;
		
		if(!fartherThan(light.pos, g_camera->m_pos, fMaxdist)) {
			ComputeLight2DPos(&light);
		} else {
			light.m_screenRect = Rectf(1, 0, -1, 0); // Intentionally invalid
		}
		
		if(!light.m_ignitionStatus) {
			
			// Just extinguished
			if(EERIE_LIGHT * dynLight = lightHandleGet(light.m_ignitionLightHandle)) {
				dynLight->m_exists = false;
				light.m_ignitionLightHandle = { };
				for(Entity & marker : entities(IO_MARKER)) {
					if(!fartherThan(light.pos, GetItemWorldPosition(&marker), 300.f)) {
						SendIOScriptEvent(nullptr, &marker, SM_CUSTOM, "douse");
					}
				}
			}
			
		} else {
			
			// Just lit
			if(!lightHandleGet(light.m_ignitionLightHandle)) {
				for(Entity & marker : entities(IO_MARKER)) {
					if(!fartherThan(light.pos, GetItemWorldPosition(&marker), 300.f)) {
						SendIOScriptEvent(nullptr, &marker, SM_CUSTOM, "fire");
					}
				}
				light.m_ignitionLightHandle = GetFreeDynLight();
			}
			
			EERIE_LIGHT * dynamicLight = lightHandleGet(light.m_ignitionLightHandle);
			if(dynamicLight) {
				dynamicLight->pos          = light.pos;
				dynamicLight->fallstart    = light.fallstart;
				dynamicLight->fallend      = light.fallend;
				dynamicLight->m_isIgnitionLight  = true;
				dynamicLight->intensity    = light.intensity;
				dynamicLight->ex_flaresize = light.ex_flaresize;
				dynamicLight->extras       = light.extras;
				dynamicLight->duration     = GameDuration::max();
				
				dynamicLight->rgb = light.rgb - light.rgb * light.ex_flicker * randomColor3f() * 0.5f;
				
				dynamicLight->rgb = componentwise_max(dynamicLight->rgb, Color3f::black);
				RecalcLight(dynamicLight);
			}
			
		}
		
	}
	
	for(EERIE_LIGHT & light : g_dynamicLights) {
		
		if(!light.m_exists || light.duration == 0 || g_gameTime.now() - light.creationTime < light.duration) {
			continue;
		}
		
		float sub = g_gameTime.lastFrameDuration() / 1s;
		light.rgb.r = std::max(light.rgb.r - sub, 0.f);
		light.rgb.g = std::max(light.rgb.g - sub, 0.f);
		light.rgb.b = std::max(light.rgb.b - sub, 0.f);
		
		if(light.rgb == Color3f::black) {
			light.m_exists = false;
			light.duration = 0;
		}
		
	}
	
}

void PrecalcDynamicLighting(const Vec3f & camPos, float camDepth) {
	
	ARX_PROFILE_FUNC();
	
	g_culledDynamicLightsCount = 0;
	
	for(EERIE_LIGHT & light : g_dynamicLights) {
		if(light.m_exists && light.rgb != Color3f::black) {
			light.m_isVisible = closerThan(light.pos, camPos, camDepth + light.fallend);
			if(light.m_isVisible) {
				RecalcLight(&light);
				arx_assert(g_culledDynamicLightsCount < std::size(g_culledDynamicLights));
				g_culledDynamicLights[g_culledDynamicLightsCount++] = &light;
			}
		}
	}
	
}

// Static lights for highlights: at most this many, at most this far from the camera beyond their range
static const size_t MaxSpecularLights = 24;
static const float SpecularLightDistance = 1000.f;
// Lights outside of a cone with this half angle around the view direction cannot light visible pixels
static const float SpecularLightCone = glm::radians(65.f);

#ifdef __ANDROID__
namespace {

// Per-room and scene light budgets on Android / Quest 3 to keep pixelLighting() within the 72 Hz GPU budget
constexpr size_t MaxAndroidRoomLights = 10;
constexpr size_t MaxAndroidSpecularLights = 4;
constexpr size_t MaxAndroidSceneLights = 10;

std::vector<Renderer::PixelLight> g_framePixelLights;
std::vector<float> g_framePixelLightStrengths;
size_t g_frameDiffuseLightCount = 0;
std::vector<Renderer::PixelLight> g_scenePixelLights;
RoomHandle g_lastUploadedLightRoom;

bool comparePixelLightScoreDesc(const std::pair<float, size_t> & a, const std::pair<float, size_t> & b) {
	return (a.first != b.first) ? (a.first > b.first) : (a.second < b.second);
}

void selectCappedPixelLights(std::vector<std::pair<float, size_t>> & diffuseCandidates,
                             std::vector<std::pair<float, size_t>> & specularCandidates,
                             size_t maxTotal, size_t maxSpecular,
                             std::vector<Renderer::PixelLight> & out) {
	size_t diffuseTake = std::min(diffuseCandidates.size(), maxTotal);
	if(diffuseCandidates.size() > diffuseTake) {
		std::partial_sort(diffuseCandidates.begin(), diffuseCandidates.begin() + diffuseTake,
		                  diffuseCandidates.end(), comparePixelLightScoreDesc);
	}
	size_t specularTake = std::min(specularCandidates.size(), std::min(maxSpecular, maxTotal - diffuseTake));
	if(specularCandidates.size() > specularTake) {
		std::partial_sort(specularCandidates.begin(), specularCandidates.begin() + specularTake,
		                  specularCandidates.end(), comparePixelLightScoreDesc);
	}
	out.clear();
	out.reserve(diffuseTake + specularTake);
	for(size_t i = 0; i < diffuseTake; i++) {
		out.push_back(g_framePixelLights[diffuseCandidates[i].second]);
	}
	for(size_t i = 0; i < specularTake; i++) {
		out.push_back(g_framePixelLights[specularCandidates[i].second]);
	}
}

} // anonymous namespace
#endif

void UploadPixelLights() {
	
	if(!GRenderer->usesPixelLighting()) {
		return;
	}
	
	// Improve vision recolors the world on the CPU
	if(player.m_improve) {
		#ifdef __ANDROID__
		g_framePixelLights.clear();
		g_framePixelLightStrengths.clear();
		g_scenePixelLights.clear();
		g_frameDiffuseLightCount = 0;
		g_lastUploadedLightRoom = RoomHandle();
		#endif
		GRenderer->setPixelLights(nullptr, 0);
		return;
	}
	
	// Same parameters as ApplyTileLights()
	std::array<Renderer::PixelLight, g_dynamicLightsMax> lights;
	#ifdef __ANDROID__
	std::array<float, g_dynamicLightsMax> lightStrengths;
	const GameInstant now = g_gameTime.now();
	#endif
	size_t count = 0;
	for(size_t i = 0; i < g_culledDynamicLightsCount; i++) {
		const EERIE_LIGHT & light = *g_culledDynamicLights[i];
		Renderer::PixelLight & pixelLight = lights[count];
		pixelLight.position = light.pos;
		pixelLight.fallStart = light.fallstart;
		pixelLight.fallEnd = light.fallend;
		pixelLight.color = light.rgb255 * (1.f / 255.f);
		pixelLight.intensity = light.intensity * GLOBAL_LIGHT_FACTOR * 0.5f;
		#ifdef __ANDROID__
		// Active dynamic lights (torches, spells, projectiles) randomize their color every frame, so rank them
		// by intensity to avoid strobing around the cap. Fading lights ramp rgb down monotonically to black while
		// intensity stays constant, so scale them by their remaining color peak.
		bool fading = (light.duration != 0 && now - light.creationTime >= light.duration);
		float maxChannel = std::max({ pixelLight.color.r, pixelLight.color.g, pixelLight.color.b });
		lightStrengths[count] = fading ? (pixelLight.intensity * maxChannel) : pixelLight.intensity;
		#endif
		count++;
	}
	#ifdef __ANDROID__
	size_t diffuseCount = count;
	#endif
	
	// Static lights are already in the vertex colors but can add highlights to shiny surfaces
	static std::vector<std::pair<float, const EERIE_LIGHT *>> nearby;
	nearby.clear();
	Vec3f forward = angleToVector(g_camera->angle);
	for(const EERIE_LIGHT & light : g_staticLights) {
		if(!light.m_ignitionStatus || (light.extras & EXTRAS_SEMIDYNAMIC) || light.rgb == Color3f::black) {
			continue;
		}
		float distance = fdist(light.pos, g_camera->m_pos) - light.fallend;
		if(distance > SpecularLightDistance) {
			continue;
		}
		Vec3f offset = light.pos - g_camera->m_pos;
		float center = glm::length(offset);
		if(center > light.fallend) {
			float angle = std::acos(glm::clamp(glm::dot(offset / center, forward), -1.f, 1.f));
			if(angle - std::asin(light.fallend / center) > SpecularLightCone) {
				continue;
			}
		}
		nearby.emplace_back(distance, &light);
	}
	std::sort(nearby.begin(), nearby.end(),
	          [](const auto & a, const auto & b) { return a.first < b.first; });
	size_t nearbyCount = std::min(nearby.size(), std::min(MaxSpecularLights, lights.size() - count));
	for(size_t i = 0; i < nearbyCount; i++) {
		const EERIE_LIGHT & light = *nearby[i].second;
		Renderer::PixelLight & pixelLight = lights[count];
		pixelLight.position = light.pos;
		pixelLight.fallStart = light.fallstart;
		pixelLight.fallEnd = light.fallend;
		pixelLight.color = light.rgb;
		pixelLight.intensity = light.intensity * GLOBAL_LIGHT_FACTOR * 0.5f;
		pixelLight.specularOnly = true;
		#ifdef __ANDROID__
		// Static lights have constant color (no per-frame flicker), so include their color peak in ranking
		float maxChannel = std::max({ pixelLight.color.r, pixelLight.color.g, pixelLight.color.b });
		lightStrengths[count] = pixelLight.intensity * maxChannel;
		#endif
		count++;
	}
	
	#ifdef __ANDROID__
	g_framePixelLights.assign(lights.data(), lights.data() + count);
	g_framePixelLightStrengths.assign(lightStrengths.data(), lightStrengths.data() + count);
	g_frameDiffuseLightCount = diffuseCount;
	g_lastUploadedLightRoom = RoomHandle();
	
	// Build a camera-prioritized capped list for entities, water, and rooms without bounds.
	// Rank diffuse and specular-only lights together by camera-weighted score (still capping specular-only lights)
	// so distant dynamic lights do not starve nearby static lights for model/water highlights.
	static std::vector<std::pair<float, size_t>> sceneCandidates;
	sceneCandidates.clear();
	const Vec3f camPos = g_camera->m_pos;
	for(size_t i = 0; i < g_framePixelLights.size(); i++) {
		const Renderer::PixelLight & light = g_framePixelLights[i];
		if(light.fallEnd <= 0.f) {
			continue;
		}
		float dist = fdist(light.position, camPos);
		float effDist = std::max(dist - light.fallStart, 0.f);
		float atten = 1.f / (1.f + effDist / std::max(light.fallEnd, 100.f));
		float score = g_framePixelLightStrengths[i] * atten;
		sceneCandidates.emplace_back(score, i);
	}
	std::sort(sceneCandidates.begin(), sceneCandidates.end(), comparePixelLightScoreDesc);
	static std::vector<size_t> selectedDiffuse;
	static std::vector<size_t> selectedSpecular;
	selectedDiffuse.clear();
	selectedSpecular.clear();
	for(const auto & [score, idx] : sceneCandidates) {
		ARX_UNUSED(score);
		if(selectedDiffuse.size() + selectedSpecular.size() >= MaxAndroidSceneLights) {
			break;
		}
		if(idx < g_frameDiffuseLightCount) {
			selectedDiffuse.push_back(idx);
		} else if(selectedSpecular.size() < MaxAndroidSpecularLights) {
			selectedSpecular.push_back(idx);
		}
	}
	g_scenePixelLights.clear();
	g_scenePixelLights.reserve(selectedDiffuse.size() + selectedSpecular.size());
	for(size_t idx : selectedDiffuse) {
		g_scenePixelLights.push_back(g_framePixelLights[idx]);
	}
	for(size_t idx : selectedSpecular) {
		g_scenePixelLights.push_back(g_framePixelLights[idx]);
	}
	GRenderer->setPixelLights(g_scenePixelLights.data(), g_scenePixelLights.size());
	#else
	GRenderer->setPixelLights(lights.data(), count);
	#endif

}

#ifdef __ANDROID__
void UploadRoomPixelLights(RoomHandle roomIndex) {
	
	if(!GRenderer->usesPixelLighting() || player.m_improve || g_framePixelLights.empty()) {
		return;
	}
	if(roomIndex == g_lastUploadedLightRoom) {
		return;
	}
	if(!g_rooms || !roomIndex || size_t(roomIndex) >= g_rooms->rooms.size()) {
		RestoreScenePixelLights();
		return;
	}
	
	const Room & room = g_rooms->rooms[roomIndex];
	if(!room.hasBounds) {
		RestoreScenePixelLights();
		return;
	}
	
	static std::vector<std::pair<float, size_t>> diffuseCandidates;
	static std::vector<std::pair<float, size_t>> specularCandidates;
	static std::vector<Renderer::PixelLight> roomLights;
	diffuseCandidates.clear();
	specularCandidates.clear();
	
	const Vec3f camPos = g_camera->m_pos;
	for(size_t i = 0; i < g_framePixelLights.size(); i++) {
		const Renderer::PixelLight & light = g_framePixelLights[i];
		if(light.fallEnd <= 0.f) {
			continue;
		}
		Vec3f clamped = glm::clamp(light.position, room.boundsMin, room.boundsMax);
		Vec3f diff = light.position - clamped;
		float dist2ToRoom = glm::dot(diff, diff);
		if(dist2ToRoom >= light.fallEnd * light.fallEnd) {
			continue;
		}
		float distToRoom = std::sqrt(dist2ToRoom);
		float roomAtten = (distToRoom <= light.fallStart)
		                  ? 1.f
		                  : glm::clamp((light.fallEnd - distToRoom) / std::max(light.fallEnd - light.fallStart, 0.0001f),
		                               0.f, 1.f);
		float distToCam = fdist(light.position, camPos);
		float camWeight = 1.f / (1.f + distToCam / 600.f);
		float score = g_framePixelLightStrengths[i] * roomAtten * (0.35f + 0.65f * camWeight);
		if(i < g_frameDiffuseLightCount) {
			diffuseCandidates.emplace_back(score, i);
		} else {
			specularCandidates.emplace_back(score, i);
		}
	}
	
	selectCappedPixelLights(diffuseCandidates, specularCandidates, MaxAndroidRoomLights, MaxAndroidSpecularLights,
	                        roomLights);
	g_lastUploadedLightRoom = roomIndex;
	GRenderer->setPixelLights(roomLights.data(), roomLights.size());
	
}

void RestoreScenePixelLights() {
	
	if(!GRenderer->usesPixelLighting() || player.m_improve || !g_lastUploadedLightRoom) {
		return;
	}
	g_lastUploadedLightRoom = RoomHandle();
	GRenderer->setPixelLights(g_scenePixelLights.data(), g_scenePixelLights.size());
	
}
#endif

namespace {

//! A light that casts shadows, or did and is fading out
struct ShadowLightState {
	const EERIE_LIGHT * light = nullptr; //!< Only compared, may be gone while the shadows fade out
	Renderer::ShadowLight data;
	float fade = 0.f;
	bool wanted = false;
};

std::vector<ShadowLightState> g_shadowLightStates;

// Shadows fade in and out over this time in seconds when the lights change
const float ShadowLightFadeTime = 0.3f;
// Lights are considered up to this far from the camera beyond their range, where nearby casters can still be lit
const float ShadowLightRange = 500.f;
// Lights closer to the camera (the player's torch) cast their shadows behind what is seen
const float ShadowLightMinDistance = 50.f;
// The current lights are preferred over slightly better ones, so that the shadows do not flicker between them
const float ShadowLightKeepBonus = 1.3f;

} // anonymous namespace

void UploadShadowLights() {

	size_t limit = GRenderer->getShadowLightLimit();

	// Improve vision recolors the world on the CPU
	if(limit == 0 || player.m_improve) {
		if(!g_shadowLightStates.empty()) {
			g_shadowLightStates.clear();
			GRenderer->setShadowLights(nullptr, 0);
		}
		return;
	}

	struct Candidate {
		float score;
		const EERIE_LIGHT * light;
		Renderer::ShadowLight data;
	};
	static std::vector<Candidate> candidates;
	candidates.clear();

	auto isCurrent = [](const EERIE_LIGHT * light) {
		for(const ShadowLightState & state : g_shadowLightStates) {
			if(state.light == light && state.wanted) {
				return true;
			}
		}
		return false;
	};

	// Same parameters as UploadPixelLights()
	auto addCandidate = [&](const EERIE_LIGHT & light, Color3f color, bool baked) {
		if(light.fallend < 50.f || color == Color3f::black) {
			return;
		}
		float distance = fdist(light.pos, g_camera->m_pos);
		float range = light.fallend + ShadowLightRange;
		if(distance < ShadowLightMinDistance || distance >= range) {
			return;
		}
		Candidate & candidate = candidates.emplace_back();
		candidate.light = &light;
		candidate.data.position = light.pos;
		candidate.data.fallStart = light.fallstart;
		candidate.data.fallEnd = light.fallend;
		candidate.data.color = color;
		candidate.data.intensity = light.intensity * GLOBAL_LIGHT_FACTOR * 0.5f;
		candidate.data.baked = baked;
		float brightness = (color.r * 0.299f + color.g * 0.587f + color.b * 0.114f) * candidate.data.intensity;
		candidate.score = brightness * (1.f - distance / range) * (isCurrent(&light) ? ShadowLightKeepBonus : 1.f);
	};

	for(size_t i = 0; i < g_culledDynamicLightsCount; i++) {
		const EERIE_LIGHT & light = *g_culledDynamicLights[i];
		addCandidate(light, light.rgb255 * (1.f / 255.f), false);
	}

	// Semi-dynamic lights are not in the static lighting, they have a dynamic light while they burn
	for(const EERIE_LIGHT & light : g_staticLights) {
		if(!light.m_ignitionStatus || (light.extras & (EXTRAS_SEMIDYNAMIC | EXTRAS_NOCASTED))) {
			continue;
		}
		addCandidate(light, light.rgb, true);
	}

	std::sort(candidates.begin(), candidates.end(),
	          [](const Candidate & a, const Candidate & b) { return a.score > b.score; });
	if(candidates.size() > limit) {
		candidates.resize(limit);
	}

	// Keep the lights that are still wanted up to date and fade out the others
	float step = toMsf(g_platformTime.lastFrameDuration()) * 0.001f / ShadowLightFadeTime;
	for(ShadowLightState & state : g_shadowLightStates) {
		state.wanted = false;
		for(const Candidate & candidate : candidates) {
			if(candidate.light == state.light) {
				state.wanted = true;
				state.data = candidate.data;
				break;
			}
		}
		state.fade = glm::clamp(state.fade + (state.wanted ? step : -step), 0.f, 1.f);
	}
	g_shadowLightStates.erase(std::remove_if(g_shadowLightStates.begin(), g_shadowLightStates.end(),
	                                         [](const ShadowLightState & state) {
	                                           return !state.wanted && state.fade <= 0.f;
	                                         }),
	                          g_shadowLightStates.end());

	// New lights take the free slots
	for(const Candidate & candidate : candidates) {
		if(g_shadowLightStates.size() >= limit) {
			break;
		}
		bool known = false;
		for(const ShadowLightState & state : g_shadowLightStates) {
			known = known || state.light == candidate.light;
		}
		if(!known) {
			ShadowLightState & state = g_shadowLightStates.emplace_back();
			state.light = candidate.light;
			state.data = candidate.data;
			state.wanted = true;
			state.fade = std::min(step, 1.f);
		}
	}

	static std::vector<Renderer::ShadowLight> lights;
	lights.clear();
	for(const ShadowLightState & state : g_shadowLightStates) {
		Renderer::ShadowLight & light = lights.emplace_back(state.data);
		light.strength = state.fade * state.fade * (3.f - 2.f * state.fade);
	}

	GRenderer->setShadowLights(lights.data(), lights.size());

}

void ClearShadowLights() {
	g_shadowLightStates.clear();
	if(GRenderer) {
		GRenderer->setShadowLights(nullptr, 0);
	}
}

void PrecalcIOLighting(const Vec3f & pos, float radius) {
	
	g_culledStaticLightsCount = 0;
	
	for(EERIE_LIGHT & light : g_staticLights) {
		
		arx_assert(light.m_exists);
		
		if(light.m_ignitionStatus && !(light.extras & EXTRAS_SEMIDYNAMIC)
		   && light.pos.x >= pos.x - radius && light.pos.x <= pos.x + radius
		   && light.pos.z >= pos.z - radius && light.pos.z <= pos.z + radius) {
			RecalcLight(&light);
			g_culledStaticLights[g_culledStaticLightsCount] = &light;
			g_culledStaticLightsCount++;
			if(g_culledStaticLightsCount >= g_dynamicLightsMax) {
				g_culledStaticLightsCount--;
			}
		}
		
	}
	
}

static bool lightHandleIsValid(LightHandle lightHandle) {
	return lightHandle && size_t(lightHandle) < g_dynamicLights.size() &&
	       g_dynamicLights[lightHandle].m_exists;
}

EERIE_LIGHT * lightHandleGet(LightHandle lightHandle) {
	if(lightHandleIsValid(lightHandle) || lightHandle == torchLightHandle) {
		return &g_dynamicLights[lightHandle];
	} else {
		return nullptr;
	}
}

void lightHandleDestroy(LightHandle & handle) {
	
	if(EERIE_LIGHT * light = lightHandleGet(handle)) {
		light->m_exists = false;
	}
	
	handle = { };
	
}

void endLightDelayed(LightHandle handle, GameDuration delay) {
	
	if(EERIE_LIGHT * light = lightHandleGet(handle)) {
		light->duration = delay;
		light->creationTime = g_gameTime.now();
	}
	
}

void resetDynLights() {
	for(EERIE_LIGHT & light : g_dynamicLights) {
		light.m_exists = false;
	}
}


LightHandle GetFreeDynLight() {
	
	for(LightHandle handle : g_dynamicLights.handles(1)) {
		EERIE_LIGHT & light = g_dynamicLights[handle];
		if(!light.m_exists) {
			light.m_exists = true;
			light.m_isIgnitionLight = false;
			light.intensity = 1.3f;
			light.m_isVisible = true;
			light.creationTime = g_gameTime.now();
			light.duration = 0;
			light.extras = 0;
			light.m_storedFlameTime.reset();
			return handle;
		}
	}
	
	return { };
}

EERIE_LIGHT * dynLightCreate(LightHandle & handle) {
	if(!lightHandleGet(handle)) {
		handle = GetFreeDynLight();
	}
	
	return lightHandleGet(handle);
}

EERIE_LIGHT * dynLightCreate() {
	LightHandle handle = GetFreeDynLight();
	return lightHandleGet(handle);
}

void ClearDynLights() {
	
	for(EERIE_LIGHT & light : g_dynamicLights) {
		light.m_exists = false;
	}
	
	for(EERIE_LIGHT & light : g_staticLights) {
		light.m_ignitionLightHandle = { };
	}
	
	g_culledDynamicLightsCount = 0;
	g_culledStaticLightsCount = 0;
	
}

static size_t MAX_LLIGHTS = llightsSize;

// Inserts Light in the List of Nearest Lights
static void Insertllight(std::array<EERIE_LIGHT *, llightsSize> & llights,
                         std::array<float, llightsSize> & values,
                         EERIE_LIGHT * el,
                         const Vec3f & pos,
                         bool forPlayerColor
) {
	if(!el)
		return;
	
	if(forPlayerColor && (el->fallstart <= 10.f || el->fallend <= 100.f)) {
		return;
	}
	
	const float range = el->fallend + (forPlayerColor ? el->fallstart : 0.f);
	const float maxDistance = range + 560.f;
	if(maxDistance < 0.f) {
		return;
	}
	const float distance2 = arx::distance2(el->pos, pos);
	if(distance2 > maxDistance * maxDistance) {
		return;
	}
	
	const float val = std::max(std::sqrt(distance2) - range, 0.f);
	
	for(size_t i = 0; i < MAX_LLIGHTS; i++) {
		if(!llights[i]) {
			llights[i] = el;
			values[i] = val;
			return;
		} else if(val <= values[i]) { // Inserts light at the right place
			for(size_t j = MAX_LLIGHTS - 1; j > i; j--) {
				if(llights[j - 1]) {
					llights[j] = llights[j - 1];
					values[j] = values[j - 1];
				}
			}
			llights[i] = el;
			values[i] = val;
			return;
		}
	}
	
}

void setMaxLLights(size_t count) {
	MAX_LLIGHTS = glm::clamp(count, size_t(6), llightsSize);
}

void UpdateLlights(ShaderLight lights[], size_t & lightsCount, const Vec3f pos, bool forPlayerColor) {
	
	ARX_PROFILE_FUNC();
	
	std::array<EERIE_LIGHT *, llightsSize> llights;
	llights.fill(nullptr);
	std::array<float, llightsSize> values;
	values.fill(999999999.f);
	
	for(size_t i = 0; i < g_culledStaticLightsCount; i++) {
		Insertllight(llights, values, g_culledStaticLights[i], pos, forPlayerColor);
	}

	for(size_t i = 0; i < g_culledDynamicLightsCount; i++) {
		Insertllight(llights, values, g_culledDynamicLights[i], pos, forPlayerColor);
	}
	
	lightsCount = 0;
	for(size_t i = 0; i < MAX_LLIGHTS; i++) {
		if(llights[i]) {
			EERIE_LIGHT * el = llights[i];
			ShaderLight & sl = lights[i];
			
			sl.pos = el->pos;
			sl.fallstart = el->fallstart;
			sl.fallend = el->fallend;
			sl.falldiffmul = el->falldiffmul;
			sl.intensity = el->intensity;
			sl.rgb = el->rgb;
			sl.rgb255 = el->rgb255;
			
			lightsCount = i + 1;
		} else {
			break;
		}
	}
}

void ComputeTileLights(Vec2s index) {
	
	auto tile = g_tiles->get(index);
	
	tile.lights().clear();
	
	Vec2f tileCenter = tile.center();
	
	for(size_t i = 0; i < g_culledDynamicLightsCount; i++) {
		EERIE_LIGHT * light = g_culledDynamicLights[i];
		if(closerThan(tileCenter, getXZ(light->pos), light->fallend + 60.f)) {
			tile.lights().push_back(light);
		}
	}
	
}

void ClearTileLights() {
	
	for(auto tile : g_tiles->tiles()) {
		tile.lights().clear();
	}
	
}

float GetColorz(const Vec3f & pos) {

	ShaderLight lights[llightsSize];
	size_t lightsCount;
	UpdateLlights(lights, lightsCount, pos, true);
	
	Color3f ff = Color3f(0.f, 0.f, 0.f);
	
	for(size_t k = 0; k < lightsCount; k++) {
		const ShaderLight & light = lights[k];
		
		float dd = fdist(light.pos, pos);
		
		if(dd < light.fallend) {
			float dc;
			
			if(dd <= light.fallstart) {
				dc = light.intensity * GLOBAL_LIGHT_FACTOR;
			} else {
				float p = ((light.fallend - dd) * light.falldiffmul);
				
				if(p <= 0.f)
					dc = 0.f;
				else
					dc = p * light.intensity * GLOBAL_LIGHT_FACTOR;
			}
			
			dc *= 0.4f * 255.f;
			ff.r = std::max(ff.r, light.rgb.r * dc);
			ff.g = std::max(ff.g, light.rgb.g * dc);
			ff.b = std::max(ff.b, light.rgb.b * dc);
		}
	}
	
	float needy;
	EERIEPOLY * ep = CheckInPoly(pos, &needy);
	if(ep != nullptr) {
		Color3f _ff = Color3f(0.f, 0.f, 0.f);
		
		size_t to = (ep->type & POLY_QUAD) ? 4 : 3;
		float div = 1.f / float(to);
		
		if(auto tile = g_tiles->getTile(ep->center)) {
			if(!tile.active()) {
				ComputeTileLights(tile);
			}
			ApplyTileLights(ep, tile);
		}
		
		for(size_t i = 0; i < to; i++) {
			Color col = Color::fromRGBA(ep->color[i]);
			_ff.r += float(col.r);
			_ff.g += float(col.g);
			_ff.b += float(col.b);
		}
		
		_ff.r *= div;
		_ff.g *= div;
		_ff.b *= div;
		float ratio, ratio2;
		ratio = glm::abs(needy - pos.y) * (1.0f / 300);
		ratio = (1.f - ratio);
		ratio2 = 1.f - ratio;
		ff.r = ff.r * ratio2 + _ff.r * ratio;
		ff.g = ff.g * ratio2 + _ff.g * ratio;
		ff.b = ff.b * ratio2 + _ff.b * ratio;
	}
	
	return (std::min(ff.r, 255.f) + std::min(ff.g, 255.f) + std::min(ff.b, 255.f)) * (1.f / 3);
}

/*!
 * Intensity of a point light on a surface, from its falloff and the angle to the normal
 *
 * Lights behind the surface or too far away are rejected without a square root: this runs for each vertex and light.
 */
template <typename LightType>
static float getSurfaceLightIntensity(const LightType & light, const Vec3f & position, const Vec3f & normal) {
	
	const Vec3f toLight = light.pos - position;
	const float projection = glm::dot(normal, toLight);
	if(!(projection > 0.f)) {
		return 0.f;
	}
	
	const float distance2 = glm::dot(toLight, toLight);
	const float range = std::max(light.fallstart, light.fallend);
	if(!(distance2 > 0.f) || range <= 0.f || distance2 > range * range) {
		return 0.f;
	}
	
	const float distance = std::sqrt(distance2);
	const float intensity = (projection / distance) * (light.intensity * GLOBAL_LIGHT_FACTOR);
	if(distance <= light.fallstart) {
		return intensity;
	}
	
	return intensity * std::max((light.fallend - distance) * light.falldiffmul, 0.f);
}

ColorRGBA ApplyLight(ShaderLight lights[], size_t lightsCount, const Vec3f & position,
                     const Vec3f & normal, const ColorMod & colorMod, float materialDiffuse) {
	
	Color3f tempColor = colorMod.ambientColor;
	
	// Dynamic lights
	for(size_t l = 0; l != lightsCount; l++) {
		const ShaderLight & light = lights[l];
		
		float intensity = getSurfaceLightIntensity(light, position, normal);
		if(intensity != 0.f) {
			tempColor += light.rgb255 * (intensity * materialDiffuse);
		}
	}

	tempColor *= colorMod.factor;
	tempColor += colorMod.term;

	u8 ir = clipByte255(int(tempColor.r));
	u8 ig = clipByte255(int(tempColor.g));
	u8 ib = clipByte255(int(tempColor.b));

	return Color(ir, ig, ib).toRGBA();
}

void ApplyTileLights(EERIEPOLY * ep, Vec2s index) {
	
	Color3f lightInfraFactor = Color3f::white;
	if(player.m_improve) {
		lightInfraFactor.r = 4.f;
	}
	
	const std::vector<EERIE_LIGHT *> & lights = g_tiles->get(index).lights();
	
	size_t nbvert = (ep->type & POLY_QUAD) ? 4 : 3;
	
	for(size_t j = 0; j < nbvert; j++) {
		
		if(lights.empty()) {
			ep->color[j] = ep->v[j].color;
			continue;
		}
		
		Color3f tempColor;
		Color c = Color::fromRGBA(ep->v[j].color);
		tempColor.r = c.r;
		tempColor.g = c.g;
		tempColor.b = c.b;
		
		const Vec3f & position = ep->v[j].p;
		const Vec3f & normal = ep->nrml[j];
		
		for(const EERIE_LIGHT & light : util::dereference(lights)) {
			
			float intensity = getSurfaceLightIntensity(light, position, normal);
			if(intensity != 0.f) {
				tempColor += light.rgb255 * lightInfraFactor * (intensity * 0.5f);
			}
			
		}
		
		u8 ir = clipByte255(int(tempColor.r));
		u8 ig = clipByte255(int(tempColor.g));
		u8 ib = clipByte255(int(tempColor.b));
		ep->color[j] = Color(ir, ig, ib).toRGBA();
		
	}
	
}
