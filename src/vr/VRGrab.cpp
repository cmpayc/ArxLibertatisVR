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

#include "vr/VRGrab.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "core/Config.h"
#include "core/Core.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/Equipment.h"
#include "game/Inventory.h"
#include "game/Player.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Math.h"
#include "graphics/data/TextureContainer.h"
#include "gui/Dragging.h"
#include "gui/Hud.h"
#include "gui/Interface.h"
#include "gui/Menu.h"
#include "input/Input.h"
#include "physics/ItemPhysics.h"
#include "physics/Physics.h"
#include "scene/GameSound.h"
#include "scene/Interactive.h"
#include "script/Script.h"
#include "vr/VRCamera.h"
#include "vr/VRCombat.h"
#include "vr/VRControls.h"
#include "vr/VRSystem.h"


extern long LOOKING_FOR_SPELL_TARGET; // see Spells.cpp
extern Entity * LASTSPAWNED; // see ScriptedIOControl.cpp

namespace {

enum GrabState {
	GrabNone,
	GrabSelected, //!< A distant object, waiting for the hand to be flicked towards the player or upwards
	GrabFlying,   //!< Flying to the hand
	GrabHeld      //!< Attached to the hand
};

//! Grabbing state and motion of one hand
struct GrabHand {

	// Motion of the hand in the world
	bool valid = false;
	Vec3f position = Vec3f(0.f);
	glm::quat orientation = glm::quat(1.f, 0.f, 0.f, 0.f);
	Vec3f velocity = Vec3f(0.f); //!< World units (cm) per second, smoothed
	//! The unsmoothed velocity of the last frames and how long ago, to throw with the peak (see getThrowVelocity)
	static constexpr size_t RecentFrames = 16;
	Vec3f recentVelocity[RecentFrames];
	float recentAge[RecentFrames];
	size_t recentIndex = 0;

	GrabHand() {
		for(size_t i = 0; i < RecentFrames; i++) {
			recentVelocity[i] = Vec3f(0.f);
			recentAge[i] = std::numeric_limits<float>::max(); // Not measured yet
		}
	}

	// The grabbed entity (a handle: it may be destroyed by a script while held)
	GrabState state = GrabNone;
	EntityHandle entity;
	unsigned long lastFrame = 0;
	glm::quat rotationOffset = glm::quat(1.f, 0.f, 0.f, 0.f); //!< Object rotation relative to the hand
	Vec3f positionOffset = Vec3f(0.f); //!< Object position relative to the hand, in hand space
	Vec3f graspPoint = Vec3f(0.f); //!< Where the object is held, in model space (see getGraspPoint)
	//! Holds an object together with the other hand, which places it: this hand only turns it (see updateGrab)
	bool secondary = false;
	//! From the hand to its grasp point on the held object, when the object is stopped by something (see placeHeldEntity)
	Vec3f correction = Vec3f(0.f);
	Vec3f flightStart = Vec3f(0.f);
	float flightTime = 0.f;

	// Grabbing directly with the grip (not through the game drag): the object pointed at and the grip press on it
	bool direct = false;
	EntityHandle target;
	bool targetTouched = false; //!< The target touches the hand (otherwise it is pointed at)
	EntityHandle pressed;
	float pressTime = 0.f;
	float gripTime = 0.f; //!< Since the grip was pressed (to catch objects)
	//! Grip and trigger took a stack, or the trigger an item (pointer mode): the trigger does nothing else until released
	bool stackTaken = false;

	// Eating a held item at the mouth
	float mouthTime = 0.f; //!< Since the held item reached the mouth
	bool mouthUsed = false; //!< One was used there: the item must leave the mouth before the next of a stack

	void resetGrab() {
		state = GrabNone;
		direct = false;
		entity = EntityHandle();
		rotationOffset = glm::quat(1.f, 0.f, 0.f, 0.f);
		positionOffset = Vec3f(0.f);
		graspPoint = Vec3f(0.f);
		secondary = false;
		correction = Vec3f(0.f);
		flightTime = 0.f;
		mouthTime = 0.f;
		mouthUsed = false;
	}

};

GrabHand g_hands[VRHandCount];
unsigned long g_frame = 0;

const float ReachDistance = 60.f;   // cm: objects closer than this to the hand are grabbed directly
const float TouchDistance = 8.f;    // cm from the box around a model to the controller: the hand touches it
const float FlickSpeed = 100.f;     // cm/s towards the player or upwards to pull a selected object
const float FlightDuration = 0.6f;  // s
const float HoldDuration = 0.3f;    // s: holding the grip longer grabs, shorter takes into the inventory
/*
 * cm from the surface of food or a drink to the mouth: held this close it is eaten (from its center, 12 cm, it had
 * to be pressed into the face, user)
 */
const float MouthDistance = 9.f;
const float MouthLeave = 18.f;      // cm: and must be taken this far away before the next one of a stack
const float MouthDuration = 0.2f;   // s: held at the mouth this long (not only passing by the face)

VRHand grabMainHand() {
	return config.vr.leftHanded ? VRHandLeft : VRHandRight;
}

VRHand grabOffHand() {
	return config.vr.leftHanded ? VRHandRight : VRHandLeft;
}

//! Rotation of the model of an entity in the world (see setDraggedEntity)
glm::quat getEntityRotation(const Entity & entity) {
	Anglef angle = entity.angle;
	angle.setYaw(270.f - angle.getYaw());
	return toQuaternion(angle);
}

void setEntityRotation(Entity & entity, const glm::quat & rotation) {
	Anglef angle = toAngle(rotation);
	angle.setYaw(270.f - angle.getYaw());
	entity.angle = angle;
}

//! Center of the bounding box of the model of an entity, relative to its position in the world
Vec3f getEntityCenterOffset(const Entity & entity) {
	EERIE_3D_BBOX bbox;
	for(const EERIE_VERTEX & vertex : entity.obj->vertexlist) {
		bbox.add(vertex.v);
	}
	return getEntityRotation(entity) * ((bbox.min + bbox.max) * 0.5f);
}

//! The point of a triangle closest to a point (Ericson, Real-Time Collision Detection 5.1.5)
Vec3f closestPointOnTriangle(const Vec3f & p, const Vec3f & a, const Vec3f & b, const Vec3f & c) {

	Vec3f ab = b - a;
	Vec3f ac = c - a;
	Vec3f ap = p - a;
	float d1 = glm::dot(ab, ap);
	float d2 = glm::dot(ac, ap);
	if(d1 <= 0.f && d2 <= 0.f) {
		return a;
	}

	Vec3f bp = p - b;
	float d3 = glm::dot(ab, bp);
	float d4 = glm::dot(ac, bp);
	if(d3 >= 0.f && d4 <= d3) {
		return b;
	}

	float vc = d1 * d4 - d3 * d2;
	if(vc <= 0.f && d1 >= 0.f && d3 <= 0.f) {
		return a + ab * (d1 / (d1 - d3));
	}

	Vec3f cp = p - c;
	float d5 = glm::dot(ab, cp);
	float d6 = glm::dot(ac, cp);
	if(d6 >= 0.f && d5 <= d6) {
		return c;
	}

	float vb = d5 * d2 - d1 * d6;
	if(vb <= 0.f && d2 >= 0.f && d6 <= 0.f) {
		return a + ac * (d2 / (d2 - d6));
	}

	float va = d3 * d6 - d5 * d4;
	if(va <= 0.f && (d4 - d3) >= 0.f && (d5 - d6) >= 0.f) {
		return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
	}

	float denominator = 1.f / (va + vb + vc);
	return a + ab * (vb * denominator) + ac * (vc * denominator);
}

//! Center of the bounding box of the model of an entity, in model space
Vec3f getModelCenter(const Entity & entity) {
	EERIE_3D_BBOX bbox;
	for(const EERIE_VERTEX & vertex : entity.obj->vertexlist) {
		bbox.add(vertex.v);
	}
	return (bbox.min + bbox.max) * 0.5f;
}

//! Where a ray hits a triangle, from both sides (Moeller-Trumbore), false if it misses
bool intersectRayTriangle(const Vec3f & origin, const Vec3f & direction, const Vec3f & a, const Vec3f & b,
                          const Vec3f & c, float & distance) {
	Vec3f ab = b - a;
	Vec3f ac = c - a;
	Vec3f p = glm::cross(direction, ac);
	float determinant = glm::dot(ab, p);
	if(glm::abs(determinant) < 1e-8f) {
		return false;
	}
	float inverse = 1.f / determinant;
	Vec3f t = origin - a;
	float u = glm::dot(t, p) * inverse;
	if(u < 0.f || u > 1.f) {
		return false;
	}
	Vec3f q = glm::cross(t, ab);
	float v = glm::dot(direction, q) * inverse;
	if(v < 0.f || u + v > 1.f) {
		return false;
	}
	distance = glm::dot(ac, q) * inverse;
	return true;
}

/*!
 * The point of the surface of a model closest to a point, and the normal there pointing out of the model: away from
 * its center (the winding of the models is not reliable). All in model space.
 *
 * \return false if the model has no faces
 */
bool findNearestSurface(const EERIE_3DOBJ & object, const Vec3f & center, const Vec3f & point, Vec3f & nearest,
                        Vec3f & normal) {

	float nearestDistance = std::numeric_limits<float>::max();
	normal = Vec3f(0.f);
	for(const EERIE_FACE & face : object.facelist) {
		if(face.facetype & POLY_HIDE) {
			continue;
		}
		const Vec3f & a = object.vertexlist[face.vid[0]].v;
		const Vec3f & b = object.vertexlist[face.vid[1]].v;
		const Vec3f & c = object.vertexlist[face.vid[2]].v;
		Vec3f onFace = closestPointOnTriangle(point, a, b, c);
		float distance = arx::distance2(onFace, point);
		if(distance < nearestDistance) {
			nearestDistance = distance;
			nearest = onFace;
			normal = glm::cross(b - a, c - a);
		}
	}

	if(glm::length(normal) < 1e-6f) {
		return false;
	}
	normal = glm::normalize(normal);
	if(glm::dot(normal, nearest - center) < 0.f) {
		normal = -normal;
	}

	return true;
}

/*!
 * Whether a point is inside a model (model space): rays from it cross its surface an odd number of times. Three rays
 * vote, so that one through an edge or a hole of the mesh does not decide.
 */
bool isInsideModel(const EERIE_3DOBJ & object, const Vec3f & point) {

	EERIE_3D_BBOX bbox;
	for(const EERIE_VERTEX & vertex : object.vertexlist) {
		bbox.add(vertex.v);
	}
	if(glm::any(glm::lessThan(point, bbox.min)) || glm::any(glm::greaterThan(point, bbox.max))) {
		return false;
	}

	// Not along the axes: the faces of the models often are
	const Vec3f directions[] = {
		glm::normalize(Vec3f(0.57f, 0.31f, 0.76f)),
		glm::normalize(Vec3f(-0.43f, 0.82f, -0.38f)),
		glm::normalize(Vec3f(0.29f, -0.66f, -0.69f)),
	};

	int votes = 0;
	for(const Vec3f & direction : directions) {
		int crossings = 0;
		for(const EERIE_FACE & face : object.facelist) {
			if(face.facetype & POLY_HIDE) {
				continue;
			}
			float distance;
			if(intersectRayTriangle(point, direction, object.vertexlist[face.vid[0]].v, object.vertexlist[face.vid[1]].v,
			                        object.vertexlist[face.vid[2]].v, distance) && distance > 0.f) {
				crossings++;
			}
		}
		votes += crossings % 2;
	}

	return votes >= 2;
}

/*!
 * Where a hand holds an object, in model space: next to the point of its surface closest to the hand (not at its
 * center), so that the hand does not go into the object
 *
 * A thin part (a handle, a blade, the neck of a bottle) is held through its middle in the fist. A thick part (a stone,
 * the seat of a stool) is held with the palm on its surface: the hand stays outside, the object is moved away from
 * the center of the hand along the surface normal.
 *
 * Without faces: the center of its bounding box.
 */
Vec3f getGraspPoint(const Entity & entity, const Vec3f & handPosition) {

	const float FistWidth = 6.f; // cm: parts up to this thick are held in the fist
	const float PalmClearance = 3.5f; // cm from the center of the hand to the palm surface

	const EERIE_3DOBJ & object = *entity.obj;
	Vec3f center = getModelCenter(entity);

	if(object.facelist.empty() || entity.scale <= 0.f) {
		return center;
	}

	// The hand in model space
	Vec3f hand = glm::inverse(getEntityRotation(entity)) * (handPosition - entity.pos) / entity.scale;

	Vec3f nearest;
	Vec3f normal;
	if(!findNearestSurface(object, center, hand, nearest, normal)) {
		return center;
	}

	// How thick the object is there: to the first surface behind the grasp point
	const float start = 0.05f; // Not the triangle of the grasp point itself
	float thickness = std::numeric_limits<float>::max();
	for(const EERIE_FACE & face : object.facelist) {
		if(face.facetype & POLY_HIDE) {
			continue;
		}
		float distance;
		if(intersectRayTriangle(nearest - normal * start, -normal, object.vertexlist[face.vid[0]].v,
		                        object.vertexlist[face.vid[1]].v, object.vertexlist[face.vid[2]].v, distance)
		   && distance > 0.f) {
			thickness = std::min(thickness, distance + start);
		}
	}
	thickness *= entity.scale;

	if(thickness <= FistWidth) {
		return nearest - normal * (thickness * 0.5f / entity.scale);
	}

	return nearest + normal * (PalmClearance / entity.scale);
}

//! The grasp point of the hand relative to the position of the entity, in world space
Vec3f getGraspOffset(const GrabHand & hand, const Entity & entity) {
	return getEntityRotation(entity) * (hand.graspPoint * entity.scale);
}

//! Attach an entity to a hand at its grasp point, keeping its orientation relative to the hand
void holdEntity(GrabHand & hand, Entity & entity) {
	glm::quat toHand = glm::inverse(hand.orientation);
	hand.positionOffset = toHand * -getGraspOffset(hand, entity);
	hand.rotationOffset = toHand * getEntityRotation(entity);
	hand.state = GrabHeld;
}

//! \return true if an entity is held in a hand by itself (not as the second hand): the other hand may grab it too
bool isHeldByOneHand(const Entity & entity) {
	for(const GrabHand & hand : g_hands) {
		if(hand.state == GrabHeld && hand.direct && !hand.secondary && hand.entity == entity.index()) {
			return true;
		}
	}
	return false;
}

//! The other hand, if it holds the same entity as the second hand
GrabHand * getSecondHand(const GrabHand & hand) {
	for(GrabHand & other : g_hands) {
		if(&other != &hand && other.state == GrabHeld && other.secondary && other.entity == hand.entity) {
			return &other;
		}
	}
	return nullptr;
}

//! Grab an entity held by the other hand as well, at the point of its surface closest to this hand
void startSecondGrab(GrabHand & hand, const Entity & entity) {
	hand.resetGrab();
	hand.entity = entity.index();
	hand.graspPoint = getGraspPoint(entity, hand.position);
	hand.secondary = true;
	hand.direct = true;
	hand.state = GrabHeld;
}

//! The shortest rotation from one direction to another
glm::quat getRotationBetween(Vec3f from, Vec3f to) {
	from = glm::normalize(from);
	to = glm::normalize(to);
	float cosine = glm::dot(from, to);
	if(cosine < -0.9999f) {
		// Opposite: half a turn around any perpendicular axis
		Vec3f axis = glm::cross(Vec3f(1.f, 0.f, 0.f), from);
		if(glm::length(axis) < 0.01f) {
			axis = glm::cross(Vec3f(0.f, 1.f, 0.f), from);
		}
		return glm::angleAxis(glm::pi<float>(), glm::normalize(axis));
	}
	Vec3f axis = glm::cross(from, to);
	return glm::normalize(glm::quat(1.f + cosine, axis.x, axis.y, axis.z));
}

/*!
 * Place an entity held with both hands: the grasp point of the first hand stays in that hand, and the entity turns
 * around it (by the shortest rotation from how the first hand alone holds it) so that the grasp point of the second
 * hand lies on the line to that hand
 */
void getBothHandsPose(const GrabHand & hand, const GrabHand & second, const Entity & entity, Vec3f & position,
                      glm::quat & rotation) {
	rotation = hand.orientation * hand.rotationOffset;
	Vec3f toSecond = rotation * ((second.graspPoint - hand.graspPoint) * entity.scale);
	Vec3f wanted = second.position - hand.position;
	if(glm::length(toSecond) > 1.f && glm::length(wanted) > 1.f) {
		rotation = glm::normalize(getRotationBetween(toSecond, wanted) * rotation);
	}
	position = hand.position - rotation * (hand.graspPoint * entity.scale);
}

/*!
 * Place a held entity where the hands want it, or where it stops at walls, fixed entities and NPCs (see
 * physics::constrainHeldItem): the hands holding it then stay with it (see getVRHeldHandCorrection)
 */
void placeHeldEntity(GrabHand & hand, GrabHand * second, Entity & entity) {

	Vec3f position;
	glm::quat rotation;
	if(second && second->valid) {
		getBothHandsPose(hand, *second, entity, position, rotation);
	} else {
		rotation = hand.orientation * hand.rotationOffset;
		position = hand.position + hand.orientation * hand.positionOffset;
	}

	physics::constrainHeldItem(entity, position, rotation, g_vr->getFrameDuration());

	setEntityRotation(entity, rotation);
	ARX_INTERACTIVE_Teleport(&entity, position, true);

	hand.correction = position + rotation * (hand.graspPoint * entity.scale) - hand.position;
	if(second) {
		second->correction = position + rotation * (second->graspPoint * entity.scale) - second->position;
	}
}

/*!
 * Start grabbing: objects within reach go into the hand, distant ones are selected for pulling
 *
 * \param fromInterface Taken out of an inventory or the equipment: put it into the hand
 */
void startGrab(GrabHand & hand, Entity & entity, bool fromInterface = false) {
	hand.resetGrab();
	hand.entity = entity.index();
	if(entity.obj && entity.obj->pbox) {
		entity.obj->pbox->active = 0;
	}
	Vec3f center = entity.pos + getEntityCenterOffset(entity);
	if(entity.show != SHOW_FLAG_IN_SCENE || fromInterface) {
		// Taken out of an inventory: put it into the hand, by its center
		entity.show = SHOW_FLAG_IN_SCENE;
		ARX_INTERACTIVE_Teleport(&entity, hand.position - getEntityCenterOffset(entity), true);
		hand.graspPoint = getModelCenter(entity);
		holdEntity(hand, entity);
		return;
	}
	// Held where the hand is closest to it (also when pulled from a distance: it arrives with that point in the hand)
	hand.graspPoint = getGraspPoint(entity, hand.position);
	if(glm::distance(center, hand.position) < ReachDistance) {
		holdEntity(hand, entity);
	} else {
		hand.state = GrabSelected;
	}
}

//! Let go of an entity with a velocity (dropping or throwing it)
/*!
 * The velocity to throw with when the hand lets go: the fastest of the last 0.1 s (the hand already slows down when
 * it opens, and the smoothed velocity lags behind the peak)
 */
Vec3f getThrowVelocity(const GrabHand & hand) {
	const float Window = 0.1f; // s
	Vec3f fastest = hand.velocity;
	for(size_t i = 0; i < GrabHand::RecentFrames; i++) {
		if(hand.recentAge[i] <= Window && glm::length(hand.recentVelocity[i]) > glm::length(fastest)) {
			fastest = hand.recentVelocity[i];
		}
	}
	return fastest;
}

/*!
 * \param thrown Thrown by the hand (a little faster, see ThrowBoost), not let go during a pull
 */
void releaseEntity(GrabHand & hand, Entity & entity, const Vec3f & velocity, bool dragged, bool thrown = true) {

	physics::releaseHeldItem(entity);
	ARX_PLAYER_Remove_Invisibility();
	entity.soundtime = 0;
	entity.soundcount = 0;
	entity.show = SHOW_FLAG_IN_SCENE;
	entity.gameFlags &= ~GFLAG_NOCOMPUTATION;
	if(dragged) {
		setDraggedEntity(nullptr);
	}

	// Thrown objects feel weak at the exact speed of the hand in VR: a little faster
	const float ThrowBoost = 1.5f;
	if(entity.obj && entity.obj->pbox
	   && physics::launchItem(entity, velocity * ((thrown ? ThrowBoost : 1.f) * config.vr.throwStrength))) {
		// Rigid body items fly with the velocity of the hand (or of the pull, when let go during it)
	} else if(entity.obj && entity.obj->pbox) {
		// The physics boxes are launched with a direction scaled by about 250 (see EERIE_PHYSICS_BOX_Launch)
		Vec3f launch = velocity * (config.vr.throwStrength / 250.f);
		if(glm::length(launch) > 4.f) {
			launch *= 4.f / glm::length(launch);
		}
		if(glm::length(launch) < 0.1f) {
			launch = Vec3f(0.f, 0.1f, 0.f); // Just drop it
		}
		EERIE_PHYSICS_BOX_Launch(entity.obj, entity.pos, entity.angle, launch);
	}

	if(glm::length(velocity) > FlickSpeed) {
		ARX_SOUND_PlaySFX(g_snd.WHOOSH, &entity.pos);
	}

	hand.resetGrab();
}

//! Show the icon of the dragged entity centered on the cursor (where the game looks for the inventory slot)
void centerDraggedIcon(const Entity & entity) {
	g_draggedIconOffset = entity.m_icon ? Vec2f(entity.m_icon->m_size) * (-0.5f * g_hudRoot.getScale()) : Vec2f(0.f);
}

//! \return true if an entity can be put into the player inventory
bool canStore(const Entity & entity) {
	return (entity.ioflags & IO_ITEM) && !(entity.ioflags & IO_MOVABLE) && entities.player()
	       && entities.player()->inventory;
}

/*!
 * Put an entity into the player inventory
 *
 * \return false if it cannot be stored (movable objects, full inventory)
 */
bool storeEntity(VRHand handId, Entity & entity, bool dragged) {

	if(!canStore(entity)) {
		return false;
	}

	if(dragged) {
		setDraggedEntity(nullptr);
	}
	entity.gameFlags &= ~GFLAG_NOCOMPUTATION;

	if(entity.ioflags & IO_GOLD) {
		ARX_SOUND_PlayInterface(g_snd.GOLD);
		ARX_PLAYER_AddGold(&entity);
	} else if(entities.player()->inventory->insert(&entity)) {
		ARX_SOUND_PlayInterface(g_snd.INVSTD);
	} else {
		// No space
		if(dragged) {
			setDraggedEntity(&entity);
			entity.show = SHOW_FLAG_IN_SCENE;
		}
		return false;
	}

	g_vr->getInput().vibrate(handId, 0.4f, 0.05f);
	g_hands[handId].resetGrab();
	return true;
}

const float GrabRange = 360.f; // cm from the player, the pick range of the game

bool canGrab(const Entity & entity, bool secondHand = false, float range = GrabRange);

/*!
 * Put an item into the player inventory with the same items lying with it, like the game's shift click takes
 * everything under the cursor. A stack in the world is one entity, but items placed by the level are separate ones.
 */
void storeStack(VRHand handId, Entity & item) {

	const float StackDistance = 30.f; // cm between the centers of the items

	std::vector<EntityHandle> others;
	if(item.obj && (item.ioflags & IO_ITEM) && item._itemdata->playerstacksize > 1) {
		const Vec3f center = item.pos + getEntityCenterOffset(item);
		for(Entity & other : entities) {
			if(&other != &item && canVRGrab(other) && canStore(other) && IsSameObject(&item, &other)
			   && closerThan(center, other.pos + getEntityCenterOffset(other), StackDistance)) {
				others.push_back(other.index());
			}
		}
	}

	if(!storeEntity(handId, item, false)) {
		return;
	}

	// Storing may destroy the entities (added to a stack in the inventory)
	for(EntityHandle handle : others) {
		Entity * other = entities.get(handle);
		if(!other || !storeEntity(handId, *other, false)) {
			return; // If there is no space, leave the items where they are
		}
	}

}

//! \return true if an item is eaten or drunk when used: food, drinks and potions (see their scripts)
bool isConsumable(const Entity & entity) {
	if(!(entity.ioflags & IO_ITEM) || !(entity.gameFlags & GFLAG_INTERACTIVITY)) {
		return false;
	}
	if(entity.groups.find("food") != entity.groups.end()) {
		return true;
	}
	const std::string & name = entity.className();
	// Beer: mug_full, and mug_full2 sold in the tavern
	return name.rfind("mug_full", 0) == 0 || name == "bottle_wine" || name == "bottle_water"
	       || name.rfind("potion_", 0) == 0;
}

//! \return the distance from the surface of a held entity to the player's mouth, or a large value if unknown
float getMouthDistance(const Entity & entity) {
	Vec3f eyes;
	glm::mat3x3 head;
	if(!getVRHeadPose(eyes, head)) {
		return std::numeric_limits<float>::max();
	}
	// Below and in front of the eyes (Arx basis: y down, z forward)
	Vec3f mouth = eyes + head * Vec3f(0.f, 9.f, 6.f);
	if(entity.obj && entity.scale > 0.f) {
		Vec3f local = glm::inverse(getEntityRotation(entity)) * (mouth - entity.pos) / entity.scale;
		Vec3f nearest;
		Vec3f normal;
		if(findNearestSurface(*entity.obj, getModelCenter(entity), local, nearest, normal)) {
			return isInsideModel(*entity.obj, local) ? 0.f : glm::distance(local, nearest) * entity.scale;
		}
	}
	return glm::distance(entity.pos + getEntityCenterOffset(entity), mouth);
}

/*!
 * Eat or drink a held item, like using it in the inventory: one of a stack. What replaces it (an empty bottle)
 * stays in the hand.
 */
void consumeEntity(VRHand handId, Entity & entity, bool dragged) {

	Entity * lastSpawned = LASTSPAWNED;
	SendIOScriptEvent(entities.player(), &entity, SM_INVENTORYUSE);
	Entity * replacement = (LASTSPAWNED != lastSpawned) ? LASTSPAWNED : nullptr;
	if(replacement && (!(replacement->ioflags & IO_ITEM) || replacement->show != SHOW_FLAG_IN_SCENE)) {
		replacement = nullptr;
	}
	g_vr->getInput().vibrate(handId, 0.4f, 0.05f);

	GrabHand & hand = g_hands[handId];
	hand.mouthUsed = true;
	hand.mouthTime = 0.f;
	bool gone = entity.show != SHOW_FLAG_IN_SCENE || ARX_INTERACTIVE_IsDestroyIOdelayed(&entity);
	if(entity.show != SHOW_FLAG_IN_SCENE && !ARX_INTERACTIVE_IsDestroyIOdelayed(&entity)) {
		/*
		 * Hidden by its script to be shown again later (the beer of the tavern, teleported back onto the table):
		 * upright again, as the level placed it, not tilted like it was drunk from (it was shown again lying in the
		 * table, user). Its body in the hand goes away with it.
		 */
		entity.angle = entity.initangle;
		physics::releaseHeldItem(entity);
	}
	if(!gone) {
		// One of a stack: the rest stays in the hand, what replaces the one used goes into the inventory
		if(replacement && canStore(*replacement) && entities.player()->inventory->insert(replacement)) {
			ARX_SOUND_PlayInterface(g_snd.INVSTD);
		}
	} else if(replacement) {
		hand.entity = replacement->index();
		if(dragged) {
			setDraggedEntity(replacement);
		}
	} else {
		if(dragged) {
			setDraggedEntity(nullptr);
		}
		hand.resetGrab();
	}

}

/*!
 * Move a grabbed entity: wait for the pull gesture, fly to the hand, or follow the hand
 *
 * \param release The grab button was released
 * \param store   The trigger was pressed to put the object into the inventory
 */
void updateGrab(VRHand handId, Entity & entity, bool release, bool store, bool dragged) {

	GrabHand & hand = g_hands[handId];
	entity.show = SHOW_FLAG_IN_SCENE;

	if(store && (hand.state == GrabHeld || hand.state == GrabFlying) && storeEntity(handId, entity, dragged)) {
		return;
	}

	switch(hand.state) {

		case GrabSelected: {
			if(release) {
				releaseEntity(hand, entity, Vec3f(0.f), dragged);
				return;
			}
			// Flicking the hand towards the player or upwards pulls the object (up is -y)
			Vec3f center = entity.pos + getEntityCenterOffset(entity);
			Vec3f away = center - hand.position;
			float towards = (glm::length(away) > 1.f) ? glm::dot(hand.velocity, -glm::normalize(away)) : 0.f;
			float upwards = -hand.velocity.y;
			if(std::max(towards, upwards) > FlickSpeed) {
				hand.state = GrabFlying;
				hand.flightStart = entity.pos;
				hand.flightTime = 0.f;
				ARX_SOUND_PlaySFX(g_snd.WHOOSH, &entity.pos);
			}
			return;
		}

		case GrabFlying: {
			hand.flightTime += g_vr->getFrameDuration();
			float t = std::min(hand.flightTime / FlightDuration, 1.f);
			// Arrive with the grasp point of the object in the hand, in an arc (up is -y)
			Vec3f target = hand.position - getGraspOffset(hand, entity);
			Vec3f position = glm::mix(hand.flightStart, target, t);
			// Not higher from further away (Telekinesis), or it flies through the ceiling
			const float MaxArcHeight = 120.f; // cm
			float height = std::min(glm::distance(hand.flightStart, target) * 0.3f, MaxArcHeight);
			position.y -= height * 4.f * t * (1.f - t);
			Vec3f previous = entity.pos;
			ARX_INTERACTIVE_Teleport(&entity, position, true);
			if(release) {
				// Let go during the flight: keep flying with the current velocity
				float dt = std::max(g_vr->getFrameDuration(), 0.001f);
				releaseEntity(hand, entity, (position - previous) / dt, dragged, false);
				return;
			}
			if(t >= 1.f) {
				holdEntity(hand, entity);
			}
			return;
		}

		case GrabHeld: {
			GrabHand * second = getSecondHand(hand);
			placeHeldEntity(hand, second, entity);
			if(release) {
				if(second) {
					// The other hand keeps holding it
					second->secondary = false;
					holdEntity(*second, entity);
					hand.resetGrab();
					return;
				}
				releaseEntity(hand, entity, getThrowVelocity(hand), dragged);
				return;
			}
			// Food or a drink brought to the mouth is eaten or drunk (user request)
			if(isConsumable(entity)) {
				float distance = getMouthDistance(entity);
				if(hand.mouthUsed) {
					hand.mouthUsed = (distance < MouthLeave);
				} else if(distance < MouthDistance) {
					hand.mouthTime += g_vr->getFrameDuration();
					if(hand.mouthTime >= MouthDuration) {
						consumeEntity(handId, entity, dragged);
					}
				} else {
					hand.mouthTime = 0.f;
				}
			}
			return;
		}

		case GrabNone: break;

	}

}

/*!
 * \return true if a hand may grab an entity directly
 *
 * \param secondHand Also if the other hand holds it: touching it grabs it with both hands
 * \param range      How far from the player it may be, in cm
 */
bool canGrab(const Entity & entity, bool secondHand, float range) {
	for(const GrabHand & hand : g_hands) {
		if(hand.state != GrabNone && hand.entity == entity.index()
		   && !(secondHand && hand.state == GrabHeld && hand.direct && !hand.secondary)) {
			return false; // Held by the other hand
		}
	}
	return (entity.ioflags & IO_ITEM) && entity.show == SHOW_FLAG_IN_SCENE && entity.obj
	       && (entity.gameFlags & GFLAG_INTERACTIVITY) && &entity != g_draggedEntity
	       && closerThan(player.pos, entity.pos, range);
}

//! The grabbable object closest to the hand and the distance from the hand to the box around its model
Entity * findNearestEntity(const GrabHand & hand, float & nearest) {
	
	Entity * result = nullptr;
	nearest = std::numeric_limits<float>::max();
	for(Entity & entity : entities) {
		if(!canGrab(entity, true) || !closerThan(hand.position, entity.pos, 150.f)) {
			continue;
		}
		Vec3f local = glm::inverse(getEntityRotation(entity)) * (hand.position - entity.pos);
		float distance;
		if(isHeldByOneHand(entity) && entity.scale > 0.f) {
			/*
			 * Held by the other hand: to its surface (the box around it is much larger, the hand would seem to touch
			 * it far from it), touching closer than the other objects: the hand collides with it before
			 */
			const float HeldTouchDistance = 3.f; // cm
			Vec3f nearestPoint;
			Vec3f normal;
			local /= entity.scale;
			if(!findNearestSurface(*entity.obj, getModelCenter(entity), local, nearestPoint, normal)) {
				continue;
			}
			distance = isInsideModel(*entity.obj, local) ? 0.f : glm::distance(local, nearestPoint) * entity.scale;
			distance += TouchDistance - HeldTouchDistance;
		} else {
			// Distance to the box around the model, in the model's own space (inside the box counts as touching)
			EERIE_3D_BBOX bbox;
			for(const EERIE_VERTEX & vertex : entity.obj->vertexlist) {
				bbox.add(vertex.v);
			}
			distance = glm::distance(local, glm::clamp(local, bbox.min, bbox.max));
		}
		if(distance <= nearest) {
			nearest = distance;
			result = &entity;
		}
	}
	
	return result;
}

//! \return the grabbable object closest to the hand, if the hand touches it
Entity * findTouchedEntity(const GrabHand & hand) {
	float distance;
	Entity * entity = findNearestEntity(hand, distance);
	return (distance <= TouchDistance) ? entity : nullptr;
}

} // anonymous namespace

void updateVRHandMotion() {

	if(!g_vr) {
		return;
	}

	g_frame++;
	float dt = g_vr->getFrameDuration();

	for(size_t handId = 0; handId < VRHandCount; handId++) {

		GrabHand & hand = g_hands[handId];
		const VRPose & grip = g_vr->getInput().getHand(VRHand(handId)).grip;

		Vec3f position;
		glm::quat orientation;
		if(!grip.valid || !trackingPoseToWorld(grip.position, grip.orientation, position, orientation)) {
			hand.valid = false;
			hand.velocity = Vec3f(0.f);
			continue;
		}

		if(hand.valid && dt > 0.f) {
			for(float & age : hand.recentAge) {
				age += dt;
			}
			Vec3f delta = position - hand.position;
			// Ignore jumps (teleports, turning the play space)
			if(glm::length(delta) < 50.f) {
				hand.velocity += (delta / dt - hand.velocity) * (1.f - std::exp(-dt * 20.f));
				hand.recentVelocity[hand.recentIndex] = delta / dt;
			} else {
				hand.velocity = Vec3f(0.f);
				hand.recentVelocity[hand.recentIndex] = Vec3f(0.f);
			}
			hand.recentAge[hand.recentIndex] = 0.f;
			hand.recentIndex = (hand.recentIndex + 1) % GrabHand::RecentFrames;
		}

		hand.position = position;
		hand.orientation = orientation;
		hand.valid = true;
	}

}

bool updateVRDraggedEntity(Entity & entity) {

	GrabHand & hand = g_hands[grabMainHand()];
	if(!isVRMotionControlled() || !g_vr || !entity.obj || !hand.valid) {
		return false;
	}

	/*
	 * Items dragged out of an inventory or the equipment use the normal drag and drop while pointing at an interface.
	 * Leaving it they go into the hand: also an unequipped weapon, which is in the scene but still at the place where
	 * it was picked up. Pointing at an inventory slot or the book again they are dragged there, to put them into a slot
	 * or sell them (user request).
	 */
	static EntityHandle s_draggedFromInterface;
	static unsigned long s_draggedFromInterfaceFrame = 0;
	// A new drag: the icon centered on the cursor (see below)
	static EntityHandle s_draggedEntity;
	static unsigned long s_draggedEntityFrame = 0;
	if(s_draggedEntity != entity.index() || s_draggedEntityFrame + 2 < g_frame) {
		centerDraggedIcon(entity);
	}
	s_draggedEntity = entity.index();
	s_draggedEntityFrame = g_frame;
	bool newGrab = (hand.entity != entity.index() || hand.state == GrabNone || hand.lastFrame + 2 < g_frame);
	if(!newGrab && !hand.direct && g_vr->isPointingAtItemDropArea()) {
		hand.resetGrab(); // Back to the cursor
		/*
		 * Centered on the cursor: the slot is found at the icon, and the offset from where it was taken (e.g. out of a
		 * shop, after the pointer moved to start the drag) put it outside the inventory, so it could not be dropped
		 */
		centerDraggedIcon(entity);
		newGrab = true;
	}
	if(newGrab && g_vr->isPointingAtUI()) {
		s_draggedFromInterface = entity.index();
		s_draggedFromInterfaceFrame = g_frame;
		return false;
	}

	if(newGrab) {
		bool fromInterface = s_draggedFromInterface == entity.index() && s_draggedFromInterfaceFrame + 2 >= g_frame;
		startGrab(hand, entity, fromInterface);
		s_draggedFromInterface = EntityHandle();
	}
	hand.lastFrame = g_frame;

	bool store = g_vr->getInput().getHand(grabMainHand()).wasPressed(VRButtonTrigger);
	updateGrab(grabMainHand(), entity, eeMouseUp1(), store, true);

	return true;
}

namespace {

/*!
 * Grip and trigger together on a stack in an inventory take all of it, like the stealth key in the game's drag. One
 * button drags a single item at once (the grip) or soon (the trigger), before the other can be pressed. So the rest of
 * the stack joins the item already on the cursor, whichever button came first.
 */
void takeRestOfDraggedStack() {

	VRHand handId = g_vr->getPointerHand();
	Entity * dragged = g_draggedEntity;
	if(!dragged || !(dragged->ioflags & IO_ITEM) || !g_vr->isPointingAtUI() || !isVRFist(handId)) {
		return;
	}

	// Shops sell one at a time: the game charged for the item being dragged only
	InventoryPos pos = g_draggedItemPreviousPosition;
	if(!pos || !pos.container->inventory || (pos.container->ioflags & IO_SHOP)) {
		return;
	}

	Entity * stack = pos.container->inventory->get(Vec3s(pos.x, pos.y, pos.bag)).entity;
	if(stack && stack != dragged && (stack->ioflags & IO_ITEM) && (stack->gameFlags & GFLAG_INTERACTIVITY)
	   && combineItemStacks(dragged, stack)) {
		g_vr->getInput().vibrate(handId, 0.5f, 0.08f);
	}

}

//! \return true if a hand may touch and grab objects directly (instead of the game's cursor and drag)
bool canGrabDirectly(VRHand handId) {

	if(g_vr->isBookInHand()) {
		return false; // One hand holds the book, the other points at it
	}

	if(isVRHandOnWeaponHandle(handId)) {
		return false; // Its grip holds the two-handed weapon (see VRCombat)
	}

	// The hand holding a drawn weapon attacks with it (fists also grab, see VRCombat)
	bool holdsWeapon = ((player.Interface & INTER_COMBATMODE) && ARX_EQUIPMENT_GetPlayerWeaponType() != WEAPON_BARE
	                    && getVRWeaponHand() == handId)
	                   || isVRWeaponHeldWithGrip(handId); // Also while an inventory is open
	if(handId == grabOffHand()) {
		return !holdsWeapon;
	}

	// The main hand cursor is needed to drop dragged items, combine items and select spell targets. In the magic mode
	// its grip stores the spell drawn instead (see VRSystem::updatePointer).
	return !holdsWeapon && !g_draggedEntity && !COMBINE && !COMBINEGOLD && !LOOKING_FOR_SPELL_TARGET
	       && !g_vr->isMagicMode();
}

//! \return true if a hand may also point at objects to grab them: the main hand points at panels instead
bool canPointToGrab(VRHand handId) {
	if(isVRPointerModeActive()) {
		return isVRPointerMode(handId); // Only the hand with the beam, the other one touches
	}
	// At the sheath the grip draws the weapon (see VRControls)
	return !isVRHandAtSheath(handId) && (handId == grabOffHand() || !g_vr->isPointingAtUI());
}

//! Point at, take, grab, pull and throw objects with a hand, without the game's drag
void updateDirectGrab(VRHand handId) {
	
	GrabHand & hand = g_hands[handId];
	const VRHandState & input = g_vr->getInput().getHand(handId);

	if(input.wasPressed(VRButtonGrip)) {
		hand.gripTime = 0.f;
	} else if(input.isPressed(VRButtonGrip)) {
		hand.gripTime += g_vr->getFrameDuration();
	}
	if(!input.isPressed(VRButtonTrigger)) {
		hand.stackTaken = false;
	}

	// Grip and trigger together take a whole stack. Not with a drawn weapon or fists: there they punch (see VRCombat).
	bool takeStack = !(player.Interface & INTER_COMBATMODE) && canPointToGrab(handId) && !hand.stackTaken
	                 && input.isPressed(VRButtonGrip) && input.isPressed(VRButtonTrigger)
	                 && (input.wasPressed(VRButtonGrip) || input.wasPressed(VRButtonTrigger));

	// A held object follows the hand
	if(hand.state != GrabNone) {
		hand.target = EntityHandle();
		if(!hand.direct) {
			return; // Grabbed through the game's drag (see updateVRDraggedEntity)
		}
		Entity * entity = entities.get(hand.entity);
		if(!entity || !entity->obj || !hand.valid) {
			hand.resetGrab();
		} else if(hand.secondary) {
			// Holding it with the other hand, which places it (see updateGrab)
			if(!input.isPressed(VRButtonGrip) || entity->show != SHOW_FLAG_IN_SCENE) {
				hand.resetGrab();
			} else if(!isHeldByOneHand(*entity)) {
				// The other hand let go of it in another way (stored, eaten, ...): this hand holds it alone
				hand.secondary = false;
				holdEntity(hand, *entity);
			}
		} else if(takeStack && hand.state == GrabHeld && hand.gripTime < HoldDuration) {
			// The grip was pressed just before the trigger and already grabbed the touched item
			hand.stackTaken = true;
			storeStack(handId, *entity);
		} else if(handId == grabMainHand() && hand.state == GrabHeld && input.isPressed(VRButtonGrip)
		          && canStore(*entity) && !g_draggedEntity && g_vr->isPointingAtItemDropArea()) {
			/*
			 * Pointing at an inventory slot or the book: the game's drag and drop with the grip as its held button,
			 * releasing it puts the item there (user request). Leaving the slots puts it back into the hand (see
			 * updateVRDraggedEntity).
			 */
			hand.resetGrab();
			setDraggedEntity(entity);
			centerDraggedIcon(*entity);
			g_vr->takeGripAsClick();
		} else {
			updateGrab(handId, *entity, !input.isPressed(VRButtonGrip), input.wasPressed(VRButtonTrigger), false);
		}
		return;
	}
	
	if(!hand.valid || ARXmenu.mode() != Mode_InGame || BLOCK_PLAYER_CONTROLS || !canGrabDirectly(handId)) {
		hand.target = hand.pressed = EntityHandle();
		return;
	}
	
	// Touch objects with the hand, or point at them, with a short vibration on a new one
	const bool pointerMode = isVRPointerMode(handId); // Only what its beam shows, it vibrates itself
	Entity * target = pointerMode ? nullptr : findTouchedEntity(hand);
	bool touching = (target != nullptr);
	if(pointerMode) {
		target = getVRPointerModeTarget();
		if(target && !canVRGrab(*target)) {
			target = nullptr;
		}
	} else if(!target && canPointToGrab(handId)) {
		target = getVRPointedEntity(input.aim, handId == grabOffHand());
		if(target && !canGrab(*target)) {
			target = nullptr;
		}
	} else if(handId == grabOffHand()) {
		getVRPointedEntity(input.aim, true); // Only for the debug ray
	}
	EntityHandle targetHandle = target ? target->index() : EntityHandle();
	// Not for an object in the other hand: the hand collides with it, which vibrates (see getVRHeldEntityPush)
	if(target && targetHandle != hand.target && !pointerMode && !isHeldByOneHand(*target)) {
		g_vr->getInput().vibrate(handId, touching ? 0.3f : 0.15f, 0.02f);
	}
	hand.target = targetHandle;
	hand.targetTouched = touching;

	if(takeStack) {
		// The grip may have been pressed just before the trigger on an item pointed at
		Entity * item = entities.get(hand.pressed);
		item = (item && canVRGrab(*item)) ? item : target;
		if(item && isHeldByOneHand(*item)) {
			item = nullptr; // Not out of the other hand
		}
		if(item) {
			hand.pressed = hand.target = EntityHandle();
			hand.stackTaken = true;
			storeStack(handId, *item);
			return;
		}
	}

	// The trigger takes the item the beam of the pointer mode is on
	if(pointerMode && target && input.wasPressed(VRButtonTrigger)) {
		hand.pressed = hand.target = EntityHandle();
		hand.stackTaken = true; // The grip following a moment later does not take what the beam is on then
		if(!storeEntity(handId, *target, false)) {
			g_vr->getInput().vibrate(handId, 0.1f, 0.03f); // No space, or too large to carry
		}
		return;
	}

	/*
	 * Grip: a touched object is grabbed at once, for a pointed one a short press takes it and holding grabs it.
	 * To catch thrown objects, one that touches the hand shortly after pressing the grip is grabbed too.
	 */
	const float CatchWindow = 0.3f;
	bool fist = input.isPressed(VRButtonTrigger); // With the grip: punches instead (see VRCombat)
	bool catching = touching && input.isPressed(VRButtonGrip) && hand.gripTime < CatchWindow
	                && hand.pressed == EntityHandle() && !fist;
	if((input.wasPressed(VRButtonGrip) && target && !fist) || catching) {
		if(touching) {
			if(isHeldByOneHand(*target)) {
				startSecondGrab(hand, *target); // Held with both hands
			} else {
				startGrab(hand, *target);
				hand.direct = true;
			}
			hand.target = EntityHandle();
			return;
		}
		if(isHeldByOneHand(*target)) {
			return; // Only touching grabs it with the second hand
		}
		hand.pressed = targetHandle;
		hand.pressTime = 0.f;
	}
	Entity * pressed = entities.get(hand.pressed);
	if(!pressed || !canVRGrab(*pressed)) { // Its distance was checked when the grip was pressed
		hand.pressed = EntityHandle();
		return;
	}
	if(input.isPressed(VRButtonGrip)) {
		hand.pressTime += g_vr->getFrameDuration();
		if(hand.pressTime >= HoldDuration) {
			hand.pressed = EntityHandle();
			startGrab(hand, *pressed);
			hand.direct = true;
		}
	} else {
		hand.pressed = EntityHandle();
		storeEntity(handId, *pressed, false);
	}
	
}

} // anonymous namespace

void updateVRHandGrabs() {
	
	if(!isVRMotionControlled() || !g_vr) {
		return;
	}

	/*
	 * The hands where they are now: the turn of this frame (snap turn) was applied after updateVRHandMotion, the held
	 * objects were placed for the hands before the turn and caught up with them a moment later (user). A held object
	 * turns along with the play space at once: moved there by the sweep it could catch on things on the way.
	 */
	syncVRTrackingToPlayer();
	for(size_t handId = 0; handId < VRHandCount; handId++) {
		GrabHand & hand = g_hands[handId];
		const VRPose & grip = g_vr->getInput().getHand(VRHand(handId)).grip;
		Vec3f position;
		glm::quat orientation;
		if(!hand.valid || !grip.valid || !trackingPoseToWorld(grip.position, grip.orientation, position, orientation)) {
			continue;
		}
		const float MinTurn = glm::radians(0.5f);
		glm::quat turn = glm::normalize(orientation * glm::inverse(hand.orientation));
		Entity * held = entities.get(hand.entity);
		if(hand.state == GrabHeld && !hand.secondary && held && glm::angle(turn) > MinTurn) {
			setEntityRotation(*held, glm::normalize(turn * getEntityRotation(*held)));
			ARX_INTERACTIVE_Teleport(held, position + turn * (held->pos - hand.position), true);
		}
		hand.position = position;
		hand.orientation = orientation;
	}

	takeRestOfDraggedStack();
	updateDirectGrab(grabMainHand());
	updateDirectGrab(grabOffHand());
}

Vec3f getVRHeldEntityPush(VRHand handId, const Vec3f & wrist, const Vec3f & fingers) {

	/*
	 * From the line from the wrist to the finger tips to the surface of the hand: the model's hand is thin there (with
	 * 2.5 cm the hand stopped 2 cm away from the object, user)
	 */
	const float ContactDistance = 0.6f; // cm

	Vec3f push(0.f);

	const GrabHand & self = g_hands[handId];
	for(const GrabHand & other : g_hands) {

		if(&other == &self || other.state != GrabHeld
		   || (self.state != GrabNone && self.entity == other.entity)) {
			continue; // Not held, or held by this hand too
		}
		const Entity * entity = entities.get(other.entity);
		if(!entity || !entity->obj || entity->scale <= 0.f) {
			continue;
		}

		glm::quat rotation = getEntityRotation(*entity);
		glm::quat toModel = glm::inverse(rotation);
		Vec3f center = getModelCenter(*entity);

		// The wrist, the middle of the hand and the finger tips, each pushed out of the surface in turn
		for(float along : { 0.f, 0.5f, 1.f }) {
			Vec3f point = glm::mix(wrist, fingers, along) + push;
			Vec3f local = toModel * (point - entity->pos) / entity->scale;
			Vec3f nearest;
			Vec3f normal;
			if(!findNearestSurface(*entity->obj, center, local, nearest, normal)) {
				break;
			}
			// The real distance to the surface, inside or outside by counting surface crossings
			Vec3f away = local - nearest;
			float length = glm::length(away);
			bool inside = isInsideModel(*entity->obj, local);
			float distance = (inside ? -length : length) * entity->scale;
			if(distance < ContactDistance) {
				// Straight away from the nearest point of the surface, out through it from inside
				Vec3f direction = (length > 0.0001f) ? (inside ? -away : away) / length : normal;
				push += rotation * direction * (ContactDistance - distance);
			}
		}

	}

	return push;
}

Vec3f getVRHeldHandCorrection(VRHand handId) {
	const GrabHand & hand = g_hands[handId];
	return (hand.state == GrabHeld && hand.valid) ? hand.correction : Vec3f(0.f);
}

Entity * getVRHeldEntity(VRHand hand) {
	const GrabHand & grab = g_hands[hand];
	if(grab.state != GrabHeld || grab.secondary) {
		return nullptr;
	}
	return entities.get(grab.entity);
}

bool isVRHeldEntity(const Entity & entity) {
	for(const GrabHand & hand : g_hands) {
		if(hand.state != GrabNone && hand.entity == entity.index()) {
			return true;
		}
	}
	return false;
}

bool canVRGrab(const Entity & entity) {
	return canGrab(entity, false, getVRPointerModeReach(entity));
}

bool isVRGrabTarget(const Entity & entity) {
	for(const GrabHand & hand : g_hands) {
		if(hand.state == GrabNone && hand.target == entity.index()) {
			return true;
		}
	}
	return false;
}

bool isVRGripGrabbing() {
	const GrabHand & hand = g_hands[grabMainHand()];
	bool targetValid = hand.target != EntityHandle() && (hand.targetTouched || canPointToGrab(grabMainHand()));
	if(targetValid || hand.pressed != EntityHandle() || (hand.state != GrabNone && hand.direct)) {
		return true;
	}
	// The target is from the last game frame: also check for an object that has just reached the hand
	return g_vr && hand.valid && hand.state == GrabNone && ARXmenu.mode() == Mode_InGame
	       && canGrabDirectly(grabMainHand()) && findTouchedEntity(hand);
}

bool isVRHandOnItem(VRHand handId) {
	if(player.Interface & INTER_COMBATMODE) {
		return false;
	}
	const GrabHand & hand = g_hands[handId];
	return hand.stackTaken || hand.pressed != EntityHandle()
	       || (hand.target != EntityHandle() && (hand.targetTouched || canPointToGrab(handId)));
}

bool isVRGrabbingDirectly() {
	const GrabHand & hand = g_hands[grabMainHand()];
	return hand.state != GrabNone && hand.direct;
}

void resetVRGrabs() {
	for(GrabHand & hand : g_hands) {
		hand.resetGrab();
		hand.target = EntityHandle();
		hand.targetTouched = false;
		hand.pressed = EntityHandle();
	}
}

bool isVRGrabbing() {
	const GrabHand & hand = g_hands[grabMainHand()];
	return hand.state != GrabNone && (hand.direct || hand.lastFrame + 2 >= g_frame);
}

bool isVROffHandGrabbing() {
	return g_hands[grabOffHand()].state != GrabNone;
}
