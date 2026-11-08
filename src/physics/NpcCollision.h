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

#ifndef ARX_PHYSICS_NPCCOLLISION_H
#define ARX_PHYSICS_NPCCOLLISION_H

#include "math/Types.h"

class Entity;

/*!
 * The bodies of living NPCs (hitboxes): one kinematic convex hull per bone that follows the animation, see
 * NpcCollision.cpp. Without Jolt there are none.
 */
namespace physics {

//! Keep the living NPCs around a position (game units) in the physics world, called every frame while needed
void keepNpcCollisionNear(const Vec3f & position, float radius);

/*!
 * Cast a ray against the bodies of living NPCs
 *
 * \param fraction Where the ray hits, from 0 (at from) to 1 (at to)
 * \param npc      The NPC that was hit (optional)
 * \return true if the ray hits one
 */
bool raycastNpcBodies(const Vec3f & from, const Vec3f & to, float & fraction, Entity ** npc = nullptr);

} // namespace physics

#endif // ARX_PHYSICS_NPCCOLLISION_H
