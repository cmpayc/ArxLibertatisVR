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

#ifndef ARX_VR_VRGRAB_H
#define ARX_VR_VRGRAB_H

#include "vr/VRInput.h"

class Entity;

/*!
 * Grabbing, pulling and throwing objects with the hand in VR
 *
 * Both hands point at world items (highlighting them) and use the grip:
 *  - a short press puts the object into the inventory,
 *  - holding it grabs: objects within reach are attached to the hand, distant objects stay selected until
 *    the hand is flicked towards the player, then fly to the hand,
 *  - releasing the grip lets go of the object with the velocity of the hand (dropping or throwing it),
 *  - pressing the trigger while holding puts the object into the inventory,
 *  - grip and trigger together put the whole stack into the inventory, like the game's shift click: also the same
 *    items lying with it. On a stack in an inventory they drag all of it.
 * In the pointer mode (see updateVRPointerMode) a hand points with a visible beam instead, the trigger puts the object
 * into the inventory at once.
 * Items dragged out of an inventory use the game's drag (g_draggedEntity) and are then held by the main hand
 * the same way. While pointing at an interface panel (inventory, book) the game's normal drag and drop is used.
 */

//! Track the dominant hand in the world, once per VR frame
void updateVRHandMotion();

/*!
 * Place or release the dragged entity in the world
 *
 * \return false if the game should handle the drag (e.g. while pointing at an inventory)
 */
bool updateVRDraggedEntity(Entity & entity);

/*!
 * Point at and grab world objects with both hands directly, without the game's drag (which supports only one
 * object and needs the cursor)
 *
 * Called once per game frame.
 */
void updateVRHandGrabs();

/*!
 * \return true if an entity is an item that a hand may grab or take, not held by a hand already and in reach of the
 *         pointer mode (see getVRPointerModeReach)
 */
[[nodiscard]] bool canVRGrab(const Entity & entity);

//! \return true if a hand points at an entity to grab it (to highlight it)
bool isVRGrabTarget(const Entity & entity);

//! \return true if a hand holds or pulls this entity
[[nodiscard]] bool isVRHeldEntity(const Entity & entity);

/*!
 * The object a hand holds and moves (to strike with it), nullptr if it holds none or only helps the other hand hold
 * it (with both hands, the hand that places it)
 */
[[nodiscard]] Entity * getVRHeldEntity(VRHand hand);

/*!
 * A hand touches an object held in the other hand: how far its wrist must move out of the object (the hand reaches
 * from the wrist to the finger tips), zero if it does not touch it. Not if this hand holds the object too.
 */
[[nodiscard]] Vec3f getVRHeldEntityPush(VRHand hand, const Vec3f & wrist, const Vec3f & fingers);

/*!
 * How far a hand must move to stay at its grasp point on the object it holds: the object was stopped by a wall, a
 * fixed entity or an NPC (see physics::constrainHeldItem), or it is held with both hands. Zero if it holds nothing.
 */
[[nodiscard]] Vec3f getVRHeldHandCorrection(VRHand hand);

/*!
 * \return true if the main hand grip is used to grab directly: pointing at a grabbable object, or holding one.
 *         The grip is then not a game click.
 */
bool isVRGripGrabbing();

/*!
 * \return true if grip and trigger of a hand take the item it touches or points at (or just did) instead of opening a
 *         wheel. Not in the combat mode, where they punch.
 */
[[nodiscard]] bool isVRHandOnItem(VRHand hand);

//! \return true while the main hand holds, selects or pulls an object it grabbed directly (not the game drag)
bool isVRGrabbingDirectly();

//! \return true while the main hand holds, selects or pulls an object
bool isVRGrabbing();

//! \return true while the off hand holds, selects or pulls an object
bool isVROffHandGrabbing();

/*!
 * Let go of everything without touching the entities, when the level is cleared (loading a save, changing level):
 * the entity handles of the grabs are not valid afterwards
 */
void resetVRGrabs();

#endif // ARX_VR_VRGRAB_H
