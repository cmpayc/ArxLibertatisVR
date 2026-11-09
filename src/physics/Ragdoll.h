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

#ifndef ARX_PHYSICS_RAGDOLL_H
#define ARX_PHYSICS_RAGDOLL_H

#include "math/Types.h"

class Entity;
struct Skeleton;

/*!
 * Death ragdolls ([misc] ragdolls): a dying NPC falls as a chain of rigid bodies instead of playing its death
 * animation.
 *
 * The ragdoll is built from the skeleton of the model, so it works for every creature: each bone that owns enough
 * vertices gets a convex hull of them, joined to the nearest ancestor bone with a body by a swing-twist joint at the
 * bone origin. Bones without a body move rigidly with that ancestor. The simulation starts from the pose of the
 * last frame. Once the bodies come to rest the pose is kept and the bodies are removed (the corpse costs nothing).
 *
 * The pose is not saved: a loaded corpse lies in the last frame of its death animation, as without ragdolls.
 */
namespace physics {

/*!
 * Start the ragdoll of an NPC that just died
 *
 * \param killer Pushes the body away from it, can be null
 * \return false if there is no ragdoll (disabled, no physics, not visible, no skeleton)
 */
bool startRagdoll(Entity & entity, const Entity * killer);

/*!
 * Replace the animated pose of an entity by its ragdoll pose, if it has one (once the skeleton is animated, before
 * the vertices are transformed)
 */
void applyRagdollPose(Entity & entity, Skeleton & skeleton);

/*!
 * Parts of an NPC were cut off (see ARX_NPC_TryToCutSomething): the bodies of its ragdoll for the bones that lost
 * their whole surface no longer collide (the sliced off part lies there as an item now)
 */
void cutRagdoll(const Entity & entity);

/*!
 * Something that pushes bodies is near (a VR hand, a weapon or an item held in a VR hand): the corpses around it
 * get their bodies back so that it moves them, also those that came to rest long ago and the ones that died
 * before (loaded) or without a ragdoll. They stay while it is near and stop again once they rest.
 *
 * \param position Of what pushes (game units)
 * \param radius   How far it reaches from there (game units)
 */
void wakeRagdolls(const Vec3f & position, float radius);

//! Read the poses of the simulated ragdolls and stop those that came to rest (after each simulation update)
void updateRagdolls();

//! Remove all ragdolls (the level is unloaded)
void clearRagdolls();

} // namespace physics

#endif // ARX_PHYSICS_RAGDOLL_H
