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
#include <Jolt/Physics/Collision/Shape/Shape.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "game/GameTypes.h"
#include "graphics/BaseGraphicsTypes.h"
#include "math/Types.h"
#include "physics/PhysicsWorld.h"

class Entity;
struct EERIE_3DOBJ;

namespace physics::detail {

//! Object layers: what can collide with what
namespace Layers {
	inline constexpr JPH::ObjectLayer Static = 0; // The level
	inline constexpr JPH::ObjectLayer Moving = 1; // Ragdolls, props
	inline constexpr JPH::ObjectLayer Count = 2;
}

//! The physics system, only valid while isPhysicsWorldReady()
[[nodiscard]] JPH::PhysicsSystem & system();

//! What a body belongs to, stored in its user data with the entity index
enum class BodyKind : JPH::uint64 {
	None = 0,
	Level = 1,      // Level geometry (the entity index is unused)
	StaticEntity = 2, // A fixed entity: table, door, ...
	Ragdoll = 3,
	Item = 4,
	Npc = 5,        // A part of a living NPC, moved by its animation
	HeldItem = 6,   // An item held in a VR hand, moved by the hand (see constrainHeldItem)
	RestingItem = 7, // An item lying near a held item: it is pushed away when the held item hits it
	Hand = 8,       // A VR hand, moved by the hand: it pushes items (see updateItemPusher)
	Weapon = 9,     // A weapon held in a VR hand: it pushes items
};

/*
 * The handle's raw value, also for no entity (the hands, the level): converting an invalid handle to a number is
 * assumed never to happen (arx_assume), clang removed the creation of the bodies of the VR hands as unreachable and
 * crashed there on Android (std::terminate)
 */
[[nodiscard]] inline JPH::uint64 bodyUserData(BodyKind kind, EntityHandle entity) noexcept {
	return (JPH::uint64(kind) << 32) | JPH::uint64(JPH::uint32(entity.handleData()));
}

[[nodiscard]] inline BodyKind bodyKind(JPH::uint64 userData) noexcept {
	return BodyKind(userData >> 32);
}

[[nodiscard]] inline EntityHandle bodyEntity(JPH::uint64 userData) noexcept {
	return EntityHandle(s32(JPH::uint32(userData))); // Invalid stays invalid (-1), see bodyUserData
}

//! A contact that started during the last update (for sounds), see takeContactEvents()
struct ContactEvent {

	JPH::uint64 userData[2];
	Material material[2]; //!< Of the part that was hit (level surface, entity material), MATERIAL_NONE if unknown
	float speed;          //!< Approach speed along the contact normal (m/s)
	Vec3f position;       //!< Game units

};

//! The contacts that started since the last call (collected on the physics threads)
[[nodiscard]] std::vector<ContactEvent> takeContactEvents();

/*!
 * Make sure that the fixed entities (tables, doors, ...) around a position (game units) are in the physics world
 *
 * Each one is a static mesh, rebuilt when the entity moves or turns and removed when it goes away.
 */
void ensureEntityCollision(const Vec3f & position, float radius);

/*!
 * The collision shape of a bone of a skinned model, in its local space (meters), null if the bone is too small for a
 * body of its own (see Ragdoll.cpp)
 */
[[nodiscard]] JPH::RefConst<JPH::Shape> boneShape(const EERIE_3DOBJ & object, VertexGroupId bone, float scale);

/*!
 * Make sure that the living NPCs around a position (game units) are in the physics world (NpcCollision.cpp)
 *
 * Each bone with a shape is a kinematic body that follows the animation. NPCs that are not needed for a while are
 * removed again.
 */
void ensureNpcCollision(const Vec3f & position, float radius);

//! Move the NPC bodies to the current animation and remove the ones no longer needed (before each update)
void updateNpcCollision();

//! Remove the bodies of an NPC (it died: its ragdoll takes over)
void removeNpcCollision(const Entity & entity);

//! Remove the bodies of all NPCs (the level is unloaded)
void clearNpcCollision();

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
