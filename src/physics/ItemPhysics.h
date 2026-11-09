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

#ifndef ARX_PHYSICS_ITEMPHYSICS_H
#define ARX_PHYSICS_ITEMPHYSICS_H

#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "game/GameTypes.h"
#include "math/Types.h"

class Entity;

/*!
 * Rigid body item physics ([misc] jolt_item_physics), in place of the standard physics boxes
 *
 * Items are still launched the standard way (EERIE_PHYSICS_BOX_Launch: thrown, dropped, falling, blown away). While
 * the physics box of an item is active, a Jolt body with the convex hull of its model moves it instead: it tumbles,
 * collides with the level, fixed entities (tables, doors), ragdolls and other flying items, and makes the collision
 * sounds of the surfaces it hits. Once it comes to rest the physics box stops as usual and the body is removed.
 *
 * Velocity added to the physics box particles while it flies (explosions) pushes the body.
 */
namespace physics {

/*!
 * Move an item whose physics box is active (once per frame, in place of ARX_PHYSICS_BOX_ApplyModel)
 *
 * \return false if the standard physics must move it (disabled, no physics world)
 */
bool updateItemPhysics(Entity & item);

//! Move the items from their bodies and stop those that came to rest (after each simulation update)
void updateItemBodies();

//! Remove all item bodies (the level is unloaded)
void clearItemBodies();

/*!
 * Large items (a stool, a chair: see StaggerMass in ItemPhysics.cpp) block the way of NPCs and the player like fixed
 * entities, while they lie somewhere: not while flying, dragged or held in a VR hand
 *
 * \return true if this item blocks now (and jolt item physics are enabled)
 */
[[nodiscard]] bool isMovementObstacle(const Entity & item);

//! The distance from the origin of an item to its farthest vertex (game units, scaled)
[[nodiscard]] float getItemRadius(const Entity & item);

/*!
 * Points all over the surface of an item model, a few cm apart, in model space (game units, scaled): to collide with
 * its real shape (see CheckAnythingInCylinder_Obstacle). Empty without Jolt.
 */
[[nodiscard]] const std::vector<Vec3f> & getItemSurfacePoints(const Entity & item);

/*!
 * Move an item held in a VR hand from where it is towards where the hand wants it: it stops at walls, fixed entities
 * (tables, doors) and NPCs, sliding along them, and a rotation that would turn it into them is not done. Items lying
 * in its way are pushed away, flying items and ragdolls are pushed by its body. Once per game frame while held.
 *
 * \param position Where the hand wants the item (its origin), set to where it can be
 * \param rotation The rotation of its model the hand wants, set to the one it can have
 * \param seconds  The duration of the frame, for the velocity of the pushes
 * \return true if it was stopped (the hands holding it stay with it)
 */
bool constrainHeldItem(Entity & item, Vec3f & position, glm::quat & rotation, float seconds);

/*!
 * The living NPC a held item ran into since the last call (see constrainHeldItem), for strikes with it
 *
 * \param npc      The NPC
 * \param position Where it was hit (game units)
 * \return false if it did not run into one (in the last moment)
 */
bool takeHeldItemNpcHit(const Entity & item, EntityHandle & npc, Vec3f & position);

//! The item is no longer held (dropped or thrown: its own body replaces the one of the hand at once)
void releaseHeldItem(const Entity & item);

/*!
 * Launch an item with exactly this velocity (game units per second), as its body will fly
 *
 * EERIE_PHYSICS_BOX_Launch takes a direction in the units of the standard physics, which runs faster than real time
 * and slows items down a lot: converted to a body it makes them far too fast.
 *
 * \return false if the standard physics moves items (the caller launches it the standard way)
 */
bool launchItem(Entity & item, const Vec3f & velocity);

//! Pushers: the VR hands and the weapons held in them
inline constexpr size_t ItemPusherCount = 4;

/*!
 * A VR hand or the weapon it holds pushes items: a capsule moved where it is drawn, once per frame. Flying items and
 * ragdolls bounce off it, lying items it moves into are launched with its velocity.
 *
 * \param index  0 and 1 for the hands, 2 and 3 for the weapons in them
 * \param valid  false if it is not there (not tracked, no weapon): it is removed
 * \param from   One end of the capsule (game units)
 * \param to     The other end
 * \param radius Of the capsule (game units)
 */
void updateItemPusher(size_t index, bool valid, const Vec3f & from, const Vec3f & to, float radius, float seconds);

} // namespace physics

#endif // ARX_PHYSICS_ITEMPHYSICS_H
