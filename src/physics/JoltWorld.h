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

#ifndef ARX_PHYSICS_JOLTWORLD_H
#define ARX_PHYSICS_JOLTWORLD_H

/*
 * Internal header of the physics sources that use Jolt (PhysicsWorld.cpp, Ragdoll.cpp): only include it from files
 * compiled with the Jolt include directories and definitions, see CMakeLists.txt (JOLT_SOURCES).
 */

#include "Configure.h"

#if ARX_HAVE_JOLT

// Jolt.h must come first
#include <Jolt/Jolt.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include <glm/gtc/quaternion.hpp>

#include "math/Types.h"
#include "physics/PhysicsWorld.h"

namespace physics::detail {

//! Object layers: what can collide with what
namespace Layers {
	inline constexpr JPH::ObjectLayer Static = 0; // The level
	inline constexpr JPH::ObjectLayer Moving = 1; // Ragdolls, props
	inline constexpr JPH::ObjectLayer Count = 2;
}

//! The physics system, only valid while isPhysicsWorldReady()
[[nodiscard]] JPH::PhysicsSystem & system();

/*!
 * Make sure that the level geometry around a position (game units) is in the physics world
 *
 * The level is added in chunks of tiles as needed and stays until clearLevelCollision().
 */
void ensureLevelCollision(const Vec3f & position, float radius);

//! Remove the level geometry (the level is unloaded)
void clearLevelCollision();

//! Game position (units) to Jolt (meters)
[[nodiscard]] inline JPH::Vec3 toJolt(const Vec3f & position) noexcept {
	Vec3f p = toPhysics(position);
	return JPH::Vec3(p.x, p.y, p.z);
}

//! Jolt position (meters) to the game (units)
[[nodiscard]] inline Vec3f fromJolt(JPH::Vec3Arg position) noexcept {
	return fromPhysics(Vec3f(position.GetX(), position.GetY(), position.GetZ()));
}

//! Both use the same axes, only positions are scaled
[[nodiscard]] inline JPH::Quat toJolt(const glm::quat & rotation) noexcept {
	return JPH::Quat(rotation.x, rotation.y, rotation.z, rotation.w);
}

[[nodiscard]] inline glm::quat fromJolt(JPH::QuatArg rotation) noexcept {
	return glm::quat(rotation.GetW(), rotation.GetX(), rotation.GetY(), rotation.GetZ());
}

} // namespace physics::detail

#endif // ARX_HAVE_JOLT

#endif // ARX_PHYSICS_JOLTWORLD_H
