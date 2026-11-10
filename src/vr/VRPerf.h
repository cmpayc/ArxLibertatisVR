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

#ifndef ARX_VR_VRPERF_H
#define ARX_VR_VRPERF_H

#include <chrono>
#include <cstddef>
#include <string>

#include "Configure.h"

/*!
 * Frame time statistics in VR: where the CPU time of a frame goes, and the GPU time of the Vulkan renderer.
 *
 * Averaged over one second, shown with the "show_perf" VR option and written to the log every 5 seconds.
 */
enum VRPerfSection {
	VRPerfWait,   //!< xrWaitFrame: waiting for the compositor (the frame was ready early)
	VRPerfUpdate, //!< Game logic, physics, animation
	VRPerfRender, //!< Recording the frame: the 3D scene and the interface
	VRPerfScene,  //!< The 3D scene only (part of VRPerfRender)
	VRPerfEyes,   //!< Finishing the scene and copying the eyes into the OpenXR images (part of VRPerfScene)
	VRPerfSubmit, //!< Copies into the OpenXR images, submitting, xrEndFrame
	// The OpenXR images (eyes and interface), parts of the sections above
	VRPerfImageAcquire, //!< xrAcquireSwapchainImage and xrWaitSwapchainImage
	VRPerfImageCopy,    //!< Recording and submitting the copy into the image
	VRPerfImageRelease, //!< xrReleaseSwapchainImage
	/*
	 * The details (logged on their own line, "VR perf detail"): what the game update and the scene are made of, to find
	 * what is slow in some places (e.g. near fires, user)
	 */
	// Parts of VRPerfUpdate
	VRPerfEntities,       //!< Entities: ignition (burning), the first part of their lighting, speed
	VRPerfPlayer,         //!< The player: movement, the VR hands and body, its animation, VR combat
	VRPerfPhysics,        //!< The game's item physics and the Jolt world (ragdolls, items)
	VRPerfEntityLighting, //!< The lights of the entities near the camera (PrecalcIOLighting)
	VRPerfSceneUpdate,    //!< ARX_SCENE_Update: the visible rooms, the background lighting, the entities' animations
	VRPerfEffectsUpdate,  //!< The particle systems and the actions of the lights (fire, smoke: TreatBackgroundActions)
	VRPerfMagic,          //!< Spells: rune drawing, casting, the spells and their effects
	// Parts of VRPerfScene
	VRPerfBackground,     //!< The level geometry, opaque and transparent
	VRPerfEntitiesDraw,   //!< The entities and the player model
	VRPerfParticles,      //!< The particle systems and the particles (fire, smoke, sparks)
	VRPerfSpellsDraw,     //!< The effects of the spells
	VRPerfBatch,          //!< The batched sprites (most particles are drawn here)
	VRPerfFlares,         //!< The light flares (halos of the fires, torches)
	VRPerfSectionCount
};

//! Things counted every frame, averaged per frame in the detail line
enum VRPerfCounter {
	VRPerfParticleCount,   //!< Particles alive (ARX_PARTICLES)
	VRPerfLightCount,      //!< Dynamic lights near the camera (fires, torches, spells)
	VRPerfBatchVertices,   //!< Vertices of the batched sprites
	VRPerfCounterCount
};

//! Adds the time until it is destroyed to a section
class VRPerfTimer {

public:

	explicit VRPerfTimer(VRPerfSection section)
		: m_section(section)
		, m_start(std::chrono::steady_clock::now())
	{ }

	~VRPerfTimer();

	VRPerfTimer(const VRPerfTimer &) = delete;
	VRPerfTimer & operator=(const VRPerfTimer &) = delete;

private:

	VRPerfSection m_section;
	std::chrono::steady_clock::time_point m_start;

};

void addVRPerfTime(VRPerfSection section, std::chrono::steady_clock::duration duration);

void addVRPerfCount(VRPerfCounter counter, size_t value);

/*!
 * Time the rest of the scope into a section, in VR builds only: game code calls this without its own #if.
 * One per scope (it declares a variable).
 */
#if ARX_HAVE_OPENXR
#define ARX_VR_PERF(section) VRPerfTimer vrPerfTimer(section)
#define ARX_VR_PERF_COUNT(counter, value) addVRPerfCount(counter, value)
#else
#define ARX_VR_PERF(section) ((void)0)
#define ARX_VR_PERF_COUNT(counter, value) ((void)0)
#endif

//! Count a frame, once per frame after xrWaitFrame
void countVRPerfFrame();

//! The statistics of the last second, empty before the first second
const std::string & getVRPerfSummary();

#endif // ARX_VR_VRPERF_H
