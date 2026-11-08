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

} // namespace physics

#endif // ARX_PHYSICS_ITEMPHYSICS_H
