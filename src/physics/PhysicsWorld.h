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

#ifndef ARX_PHYSICS_PHYSICSWORLD_H
#define ARX_PHYSICS_PHYSICSWORLD_H

#include "core/TimeTypes.h"
#include "math/Types.h"

/*!
 * Rigid body physics world (Jolt Physics, ARX_HAVE_JOLT), for ragdolls and body contact later.
 *
 * Only PhysicsWorld.cpp includes the Jolt headers. Without Jolt these functions do nothing.
 *
 * Units: Jolt works in meters, the game in its own units (about 100 per meter, Y pointing down). Convert at the
 * boundary with toPhysics / fromPhysics, gravity points along +Y.
 */
namespace physics {

//! Game units per meter
inline constexpr float UnitsPerMeter = 100.f;

[[nodiscard]] inline Vec3f toPhysics(const Vec3f & position) noexcept {
	return position / UnitsPerMeter;
}

[[nodiscard]] inline Vec3f fromPhysics(const Vec3f & position) noexcept {
	return position * UnitsPerMeter;
}

//! Create the physics world (once, at game start), false if it could not be created (the game runs without it)
bool initPhysicsWorld();

//! Destroy the physics world (game shutdown)
void shutdownPhysicsWorld();

//! \return true if the physics world exists
[[nodiscard]] bool isPhysicsWorldReady() noexcept;

//! Remove everything that belongs to the level: ragdolls and the level geometry (the level is unloaded)
void clearPhysicsLevel();

/*!
 * Advance the simulation by the game time of this frame, in fixed steps (stays still while the game is paused),
 * then update the ragdolls from it
 *
 * Steps only while bodies are moving.
 */
void updatePhysicsWorld(GameDuration frameDuration);

} // namespace physics

#endif // ARX_PHYSICS_PHYSICSWORLD_H
