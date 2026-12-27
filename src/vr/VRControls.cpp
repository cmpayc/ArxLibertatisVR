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

#include "vr/VRControls.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>

#include "animation/Animation.h"
#include "core/Config.h"
#include "core/Core.h"
#include "game/Inventory.h"
#include "game/Player.h"
#include "game/Camera.h"
#include "game/EntityManager.h"
#include "game/Equipment.h"
#include "game/Spells.h"
#include "game/magic/Precast.h"
#include "game/magic/SpellData.h"
#include "game/effect/Quake.h"
#include "graphics/Draw.h"
#include "graphics/Math.h"
#include "graphics/Raycast.h"
#include "physics/Collisions.h"
#include "scene/GameSound.h"
#include "graphics/Renderer.h"
#include "graphics/data/Mesh.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/texture/Texture.h"
#include "graphics/texture/TextureStage.h"
#include "gui/Cursor.h"
#include "gui/book/Book.h"
#include "gui/Interface.h"
#include "gui/Menu.h"
#include "gui/hud/SecondaryInventory.h"
#include "input/Input.h"
#include "input/InputKey.h"
#include "input/Keyboard.h"
#include "input/Mouse.h"
#include "math/Angle.h"
#include "vr/VRBody.h"
#include "vr/VRCamera.h"
#include "vr/VRCombat.h"
#include "vr/VRGrab.h"
#include "vr/VRHud.h"
#include "vr/VRMath.h"
#include "vr/VRPointing.h"
#include "vr/VRSystem.h"

extern long LOOKING_FOR_SPELL_TARGET; // see Spells.cpp

namespace {

float g_headYaw = 0.f; // world yaw of the head
float g_pendingTurn = 0.f;
bool g_snapTurnReady = true;
std::vector<InputKeyId> g_pressedKeys;
int g_weaponToggleFrames = 0; // Frames left of the ready weapon action from the sheath
bool g_sneaking = false; // Toggled with the off stick click
bool g_stowWeapon = false; // Put the drawn weapon away (see stowVRHeldItems)
bool g_drawWeaponRequested = false; // Draw the weapon into the hand again, see requestVRWeaponDraw
bool g_combatSuspended = false; // Out of the combat mode for an inventory with the weapon in the hand
bool g_weaponKeptForMagic = false; // Out of the combat mode to cast, the weapon in the other hand still strikes

//! \return true if the equipped weapon is attached to a hand of the player model (not on the back)
bool isWeaponInHand() {
	Entity * io = entities.player();
	Entity * weapon = entities.get(player.equiped[EQUIP_SLOT_WEAPON]);
	if(!io || !io->obj || !weapon) {
		return false;
	}
	for(const EERIE_LINKED & link : io->obj->linked) {
		if(link.io == weapon) {
			return link.lidx == io->obj->fastaccess.primary_attach || link.lidx == io->obj->fastaccess.left_attach;
		}
	}
	return false;
}
float g_bookHoldTime = -1.f; // s the B button is held, negative after a long press opened the spells
float g_offStickHoldTime = 0.f; // s the off stick is clicked, negative after a long press recentered
int g_bookTapFrames = 0; // Frames left of the book action from a short press of B
float g_menuScroll = 0.f; // Mouse wheel steps of the thumbsticks in the menus not sent yet (see updateMenuScroll)
struct SheatheState {
	bool armed = false; //!< The drawn weapon left the sheath: bringing it back sheathes it
	bool gripArmed = false; //!< The same for the grip at the sheath, a larger place (see getSheathDistance)
	bool reached = false; //!< The grip would put the drawn weapon away now
	float nearTime = 0.f; //!< s near the sheath place
	float reachTime = 0.f; //!< s within the extra reach around the sheath place
	float gripRestTime = 0.f; //!< s resting inside the grip sheath place
	float speed = 0.f; //!< Smoothed controller speed relative to the headset (cm/s)
	Vec3f previousOffset = Vec3f(0.f);
	bool hasOffset = false;

	void reset() {
		*this = SheatheState();
	}
};
SheatheState g_sheathe;
int g_inventoryTapFrames = 0; // Frames left of the inventory action from a short press of X
VRHand g_weaponHand = VRHandRight; // The hand that drew the weapon (set before the first use)
float g_weaponGripReleasedTime = 0.f; // s since the hand that drew the weapon let go of the grip, 0 while it is held

//! The laser pointer beam, in world space - shown when pointing at a 2D interface, the world ray only for debugging
struct PointerBeam {
	bool visible = false;
	bool hit = false; //!< The beam ends on something: draw a dot there
	Vec3f start = Vec3f(0.f);
	Vec3f end = Vec3f(0.f);
	TextureContainer * icon = nullptr; //!< Shown at the end (the item selected to combine)
	bool spellTarget = false; //!< The game waits for the target of a spell: its target cursor at the end
	bool selecting = false; //!< The beam of the pointer mode, see updateVRPointerMode
};
PointerBeam g_beam;
PointerBeam g_offHandBeam; //!< Only for debugging
PointerBeam g_selectBeam; //!< The pointer mode

//! The pointer mode, see updateVRPointerMode
struct PointerMode {
	vr::TapOrHoldButton button; //!< The inventory button (X)
	bool active = false; //!< The beam is shown
	VRHand hand = VRHandRight;
	EntityHandle target;
	glm::quat orientation = glm::quat(1.f, 0.f, 0.f, 0.f); //!< Of the beam, steadied, in the tracking space
	//! The trigger of the off hand was pressed while the beam was shown, at either hand: it does not press the use action
	//! until it is released, which would use the item the beam is on (e.g. eat it)
	bool offTriggerUsed = false;
	bool gripUsed[VRHandCount] = { }; //!< A grip selected something: it does nothing else until it is released
};
PointerMode g_pointerMode;

const float StickDeadZone = 0.2f;

VRHand dominantHand() {
	return config.vr.leftHanded ? VRHandLeft : VRHandRight;
}

VRHand offHand() {
	return config.vr.leftHanded ? VRHandRight : VRHandLeft;
}

const float SheathRadius = 30.f; // cm, at the model's size

/*!
 * \return the distance from a hand to the sheath, in cm at the model's size, or a large value if the weapon cannot be
 *         drawn or sheathed with it
 *
 * The sheath is on the back over the shoulder of the hand, where the game attaches the sheathed weapon, see
 * \ref getVRSheathHilt.
 */
//! From the sheath to the real wrist, in the world (cm at the model's size), false if there is no sheath to reach
bool getSheathOffset(VRHand hand, Vec3f & offset) {

	bool holding = (hand == dominantHand()) ? isVRGrabbing() : isVROffHandGrabbing();
	if(!g_vr || ARXmenu.mode() != Mode_InGame || BLOCK_PLAYER_CONTROLS || holding
	   || !entities.get(player.equiped[EQUIP_SLOT_WEAPON])) {
		return false;
	}

	/*
	 * The real hand (the wrist joint of the controller), not the model's: walls push the model's hand and weapon back,
	 * which brought it to the sheath and put the weapon away when backing into a wall (logged, user)
	 */
	const VRHandState & state = g_vr->getInput().getHand(hand);
	Vec3f wrist;
	Vec3f hilt;
	Vec3f wristJoint = state.grip.position + state.grip.orientation * config.vr.handOffset;
	if(!state.grip.valid || !trackingPointToWorld(wristJoint, wrist) || !getVRSheathHilt(hand, hilt)) {
		return false;
	}

	offset = (wrist - hilt) / getVRBodyScale();
	return true;
}

/*!
 * Where the controller is relative to the headset, in real cm (not at the model's size), along the body's directions:
 * x towards the shoulder of the hand, y forwards, z up. False without tracking.
 */
bool getControllerFromHeadset(VRHand hand, Vec3f & offset) {

	const VRPose & grip = g_vr->getInput().getHand(hand).grip;
	const XrView & view0 = g_vr->getView(0);
	const XrView & view1 = g_vr->getView(1);
	Vec3f eyes((view0.pose.position.x + view1.pose.position.x) * 0.5f,
	           (view0.pose.position.y + view1.pose.position.y) * 0.5f,
	           (view0.pose.position.z + view1.pose.position.z) * 0.5f);
	Vec3f controller;
	Vec3f headset;
	if(!grip.valid || config.vr.worldScale <= 0.f || !trackingPointToWorld(grip.position, controller)
	   || !trackingPointToWorld(eyes, headset)) {
		return false;
	}

	// The world is in cm times the world scale (see prepareVRCamera)
	Vec3f relative = (controller - headset) / config.vr.worldScale;
	Vec3f side = angleToVectorXZ(player.angle.getYaw() - 90.f) * ((hand == VRHandRight) ? 1.f : -1.f);
	offset = Vec3f(glm::dot(relative, side), glm::dot(relative, angleToVectorXZ(player.angle.getYaw())), -relative.y);
	return true;
}

/*!
 * The weapon is drawn with the controller behind the head, where the user reaches for it, measured from the headset:
 * the sheath of the model (getVRSheathHilt) depends on the model's body, which did not follow the user. Seated, the
 * sheath was 28 cm behind the neck (logged) where the back of the chair kept the hand from reaching (user): the hand went
 * to just behind the neck, 8-14 cm above it, or even past the neck to the other side. Standing the hand reaches over
 * the shoulder of its side.
 *
 * \return the distance from that place, compared with SheathRadius like a distance to the sheath (less draws)
 */
float getSheathDistance(VRHand hand) {

	// The place: real cm from the middle of the eyes
	const float SideMin = -10.f;     // Past the middle of the head to the other side...
	const float SideMax = 25.f;      // ...to beyond the shoulder of the hand
	const float ForwardMin = -35.f;  // Behind the back...
	const float ForwardMax = -5.f;   // ...to beside the ears, not at the face
	const float UpMin = -35.f;       // From the shoulder blades...
	const float UpMax = 15.f;        // ...to above the head
	const float Margin = 8.f;        // Around the place
	const float ForwardWeight = 2.f; // Further forwards counts more: not at the face

	Vec3f unused;
	Vec3f offset;
	if(!getSheathOffset(hand, unused) || !getControllerFromHeadset(hand, offset)) {
		return 1e6f; // Cannot draw (nothing to draw, holding something, ...)
	}

	auto outside = [](float value, float min, float max) {
		return (value < min) ? min - value : ((value > max) ? value - max : 0.f);
	};
	float forward = outside(offset.y, ForwardMin, ForwardMax);
	if(offset.y > ForwardMax) {
		forward *= ForwardWeight;
	}
	float distance = glm::length(Vec3f(outside(offset.x, SideMin, SideMax), forward, outside(offset.z, UpMin, UpMax)));

	return distance - Margin + SheathRadius;
}

/*!
 * Sheathing needs the controller behind the neck, with the blade pointing back: measured from the headset like drawing
 * (see getSheathDistance), the model's wrist and neck did not follow the user. The place reaches from the shoulder of
 * the hand across the neck and past it to the other side (user: seated, putting the weapon away failed 4 times of 5).
 *
 * Near the shoulder was also where backswings went, which put the weapon away during fights (logged, user). Swings
 * also end there (side 18-25 cm from the neck, recorded with the user marking them): what differs is where the hand
 * comes from. Swings come from far, putting the weapon away stays near the place for a while before. The strikes
 * almost never go behind the back. Called once per frame while the weapon is drawn.
 *
 * The hand had to go very high or far back to reach the place (user): it also works a little around it, where the hand
 * must stay longer as swings end there too. The grip puts the weapon away at once and in a larger place, see
 * updateVRControls.
 *
 * \param atGripSheath True while the controller is in the grip sheath place (see getSheathDistance)
 * \param zoneDistance Set to how far the controller is from the place (cm), large if it cannot sheathe
 */
bool isAtSheathToSheathe(VRHand hand, bool atGripSheath, float & zoneDistance) {

	// The place: real cm from the middle of the eyes (see getControllerFromHeadset)
	const float SideMin = -12.f;        // Past the middle of the head to the other side...
	const float SideMax = 18.f;         // ...to the shoulder of the hand (swings end further out)
	const float ForwardMin = -35.f;     // Behind the back...
	const float ForwardMax = 0.f;       // ...to the eyes, not in front of the face
	const float UpMin = -30.f;          // From the shoulder blades...
	const float UpMax = 10.f;           // ...to the top of the head
	const float MaxBladeForward = 0.f;  // Cosine with the body's forward direction: pointing backwards
	const float MaxBladeUp = 0.8f;      // Cosine with up: not mostly upwards
	const float NearDistance = 20.f;    // cm from the place...
	const float NearTime = 0.45f;       // ...for this long (s) before it sheathes...
	const float Reach = 5.f;            // cm around the place it sheathes too...
	const float ReachTime = 0.6f;       // ...after this long (s) there: seated, the hand in front is near all the time
	const float RestSpeed = 60.f;       // cm/s: slower the hand rests, a backswing only turns around here
	const float SpeedSmoothRate = 60.f; // 1/s: a little smoothing against tracking jitter

	zoneDistance = 1e6f;
	const float dt = g_vr->getFrameDuration();

	// Must also be able to reach the sheath (a weapon, controls not blocked, nothing held), and not held with both hands
	// on the handle (swung over the shoulder, user)
	Vec3f sheath;
	float handle;
	Vec3f offset;
	VRHand second = (hand == VRHandLeft) ? VRHandRight : VRHandLeft;
	if(!getSheathOffset(hand, sheath) || getVRWeaponHandleOffset(second, handle)
	   || !getControllerFromHeadset(hand, offset)) {
		g_sheathe.nearTime = g_sheathe.reachTime = g_sheathe.gripRestTime = 0.f;
		g_sheathe.hasOffset = false;
		return false;
	}
	if(dt > 0.f) {
		if(g_sheathe.hasOffset) {
			float alpha = 1.f - std::exp(-dt * SpeedSmoothRate);
			g_sheathe.speed += (glm::distance(offset, g_sheathe.previousOffset) / dt - g_sheathe.speed) * alpha;
		} else {
			g_sheathe.speed = 0.f;
		}
	}
	g_sheathe.previousOffset = offset;
	g_sheathe.hasOffset = true;

	auto outside = [](float value, float min, float max) {
		return (value < min) ? min - value : ((value > max) ? value - max : 0.f);
	};
	float distance = glm::length(Vec3f(outside(offset.x, SideMin, SideMax), outside(offset.y, ForwardMin, ForwardMax),
	                                   outside(offset.z, UpMin, UpMax)));
	zoneDistance = distance;
	g_sheathe.nearTime = (distance < NearDistance) ? g_sheathe.nearTime + dt : 0.f;
	g_sheathe.reachTime = (distance <= Reach) ? g_sheathe.reachTime + dt : 0.f;
	g_sheathe.gripRestTime = (atGripSheath && g_sheathe.speed < RestSpeed) ? g_sheathe.gripRestTime + dt : 0.f;

	// The weapon points through the fist along the controller (see alignHeldItem)
	const VRPose & grip = g_vr->getInput().getHand(hand).grip;
	Vec3f origin, blade;
	if(!trackingRayToWorld(grip.position, grip.orientation, origin, blade)) {
		return false;
	}
	float bladeForward = glm::dot(blade, angleToVectorXZ(player.angle.getYaw()));
	float bladeUp = -blade.y;

	bool longEnough = (distance <= 0.f && g_sheathe.nearTime >= NearTime) || g_sheathe.reachTime >= ReachTime;
	return longEnough && bladeForward <= MaxBladeForward && bladeUp <= MaxBladeUp;
}

//! Yaw of an OpenXR orientation in degrees, positive turns left like the Arx convention
float yawDegrees(const glm::quat & orientation) {
	Vec3f forward = orientation * Vec3f(0.f, 0.f, -1.f);
	return glm::degrees(glm::atan(-forward.x, -forward.z));
}

//! Apply a radial dead zone and rescale the remaining range to [0, 1]
Vec2f applyDeadZone(const Vec2f & stick) {
	float length = glm::length(stick);
	if(length <= StickDeadZone) {
		return Vec2f(0.f);
	}
	float scaled = std::min((length - StickDeadZone) / (1.f - StickDeadZone), 1.f);
	return stick * (scaled / length);
}

/*!
 * In the menus either thumbstick scrolls the pages that do not fit (the settings) like the mouse wheel, faster the
 * further it is pushed
 */
void updateMenuScroll(const VRHandState & main, const VRHandState & off) {

	float stick = applyDeadZone(main.thumbstick).y;
	float offStick = applyDeadZone(off.thumbstick).y;
	if(std::abs(offStick) > std::abs(stick)) {
		stick = offStick;
	}
	if(ARXmenu.mode() == Mode_InGame || stick == 0.f) {
		g_menuScroll = 0.f;
		return;
	}

	// The first step at once, then up to 15 per second
	const float MaxStepsPerSecond = 15.f;
	if(g_menuScroll == 0.f) {
		g_menuScroll = (stick > 0.f) ? 1.f : -1.f;
	} else {
		g_menuScroll += stick * MaxStepsPerSecond * g_vr->getFrameDuration();
	}
	int steps = int(g_menuScroll);
	if(steps != 0) {
		GInput->addVirtualMouseWheel(steps);
		// Not back to 0, which would send the first step again
		g_menuScroll -= float(steps) - ((stick > 0.f) ? 0.001f : -0.001f);
	}

}

//! \return the keyboard key bound to a game action, or -1 if it is only bound to the mouse or a key combination
InputKeyId getActionKey(ControlAction action) {
	for(InputKeyId key : config.actions[action].key) {
		if(key >= 0 && !(key & Mouse::ButtonBase) && !(key & Mouse::WheelBase) && !(key & INPUT_COMBINATION_MASK)) {
			return key;
		}
	}
	return -1;
}

const float PickRange = 360.f; // cm, the pick range of the game

/*!
 * \return how far an interactive object is from a ray (offset / distance along the ray), or a negative value if it is
 *         farther than maxAngle (tangent) or minRadius (cm), out of reach (range, cm) or behind a wall
 */
float getAimOffset(const Entity & entity, const Vec3f & origin, const Vec3f & direction, float maxAngle,
                   float minRadius, float range = PickRange) {
	
	if(&entity == entities.player() || entity.show != SHOW_FLAG_IN_SCENE || !entity.obj
	   || !(entity.gameFlags & GFLAG_INTERACTIVITY) || !(entity.gameFlags & GFLAG_ISINTREATZONE)
	   || !(entity.ioflags & (IO_ITEM | IO_FIX | IO_NPC))) {
		return -1.f;
	}
	
	const EERIE_3D_BBOX & bbox = entity.bbox3D;
	Vec3f center = (bbox.min.x <= bbox.max.x) ? (bbox.min + bbox.max) * 0.5f : entity.pos;
	Vec3f toCenter = center - origin;
	float along = glm::dot(toCenter, direction);
	if(along < 5.f || along > range) {
		return -1.f;
	}
	float offset = glm::length(toCenter - direction * along);
	if(offset > std::max(minRadius, along * maxAngle)) {
		return -1.f;
	}
	
	// Not behind a wall
	if(RaycastResult wall = raycastScene(origin, center, POLY_TRANS, RaycastIgnorePlayer)) {
		if(glm::distance(origin, wall.pos) < along - 20.f) {
			return -1.f;
		}
	}
	
	return offset / along;
}

/*!
 * Find the interactive object that the hand points at most closely: within about 8 degrees or 15 cm of the ray,
 * in reach and not behind a wall
 */
Entity * findVRAimAssistTarget(const Vec3f & origin, const Vec3f & direction) {
	
	const float MaxAngle = 0.14f; // tan(8 degrees)
	const float MinRadius = 15.f; // cm
	
	Entity * best = nullptr;
	float bestScore = 0.f;
	for(Entity & entity : entities) {
		float score = getAimOffset(entity, origin, direction, MaxAngle, MinRadius);
		if(score >= 0.f && (!best || score < bestScore)) {
			best = &entity;
			bestScore = score;
		}
	}
	
	return best;
}

EntityHandle g_aimTargets[VRHandCount]; // The last object each hand pointed at

/*!
 * Keep pointing at the same object until the ray moves clearly away from it (about 16 degrees or 25 cm), so that the
 * target does not flicker between objects or drop at the edge of the aim assist. Pointing directly at another object
 * switches to it at once.
 */
Entity * keepVRAimTarget(const VRPose & aim, Entity * target, bool direct, const Vec3f & origin,
                         const Vec3f & direction) {
	
	if(!g_vr) {
		return target;
	}
	size_t hand = VRHandCount;
	for(size_t i = 0; i < VRHandCount; i++) {
		if(&aim == &g_vr->getInput().getHand(VRHand(i)).aim) {
			hand = i;
		}
	}
	if(hand == VRHandCount) {
		return target;
	}
	
	const float KeepAngle = 0.29f; // tan(16 degrees)
	const float KeepRadius = 25.f; // cm
	Entity * previous = entities.get(g_aimTargets[hand]);
	if(!direct && previous && previous != target
	   && getAimOffset(*previous, origin, direction, KeepAngle, KeepRadius) >= 0.f) {
		target = previous;
	}
	
	g_aimTargets[hand] = target ? target->index() : EntityHandle();
	return target;
}

/*!
 * The spell wheel: a fist of the main hand (grip and trigger) opens it at the fist when spells are stored. Moving the
 * fist picks a stored spell (the first up, the second to the left, the third to the right, like they are shown above
 * the hand, see drawVRHandMenus) or cancel (down), letting go casts the spell picked. Moving forward is a punch and
 * picks nothing. Not in the magic mode, where the grip stores the spell drawn instead.
 */
const Vec2f g_spellWheelDirections[] = { Vec2f(0.f, 1.f), Vec2f(-1.f, 0.f), Vec2f(1.f, 0.f), Vec2f(0.f, -1.f) };
const size_t SpellWheelCancel = 3; // The last part
bool g_spellWheelOpen = false;
Vec3f g_spellWheelCenter(0.f); // Where the fist was made, in the tracking space
int g_spellWheelSelected = -1;

//! The part of a wheel in the direction a hand moved from its center, as seen from the head, -1 for none
int getWheelPart(const Vec3f & moved, const Vec2f * directions, size_t count) {
	
	const float DeadZone = 0.04f; // m the hand moves before a part is picked
	
	// Tracking space: y up
	const XrQuaternionf & q = g_vr->getView(0).pose.orientation;
	glm::quat head(q.w, q.x, q.y, q.z);
	Vec2f offset(glm::dot(moved, head * Vec3f(1.f, 0.f, 0.f)), glm::dot(moved, head * Vec3f(0.f, 1.f, 0.f)));
	float forward = std::abs(glm::dot(moved, head * Vec3f(0.f, 0.f, -1.f)));
	if(glm::length(offset) <= DeadZone || glm::length(offset) < forward) {
		return -1; // Not far enough, or a punch
	}
	
	int part = -1;
	float best = -2.f;
	for(size_t i = 0; i < count; i++) {
		float alignment = glm::dot(directions[i], glm::normalize(offset));
		if(alignment > best) {
			best = alignment;
			part = int(i);
		}
	}
	return part;
}

void updateSpellWheel() {

	VRHand hand = dominantHand();
	const VRHandState & state = g_vr->getInput().getHand(hand);
	bool fist = state.isPressed(VRButtonGrip) && state.isPressed(VRButtonTrigger) && state.grip.valid;
	bool usable = !g_precast.empty() && !g_vr->isMagicMode() && ARXmenu.mode() == Mode_InGame
	              && !BLOCK_PLAYER_CONTROLS && !isVRArcheryActive() && !isVRGrabbing() && !g_vr->isBookInHand()
	              && !isVRHandOnWeaponHandle(hand) // The grip holds the two-handed weapon
	              && !isVRWeaponHeldWithGrip(hand); // The grip is no fist, the trigger alone would open the wheel

	if(!g_spellWheelOpen) {
		// On an item the fist takes its whole stack instead (see VRGrab)
		if(fist && usable && !g_vr->isPointingAtUI() && !isVRHandOnItem(hand)
		   && (state.wasPressed(VRButtonGrip) || state.wasPressed(VRButtonTrigger))) {
			g_spellWheelOpen = true;
			g_spellWheelCenter = state.grip.position;
			g_spellWheelSelected = -1;
		}
		return;
	}

	if(!fist || !usable) {
		g_spellWheelOpen = false;
		if(usable && g_spellWheelSelected >= 0 && size_t(g_spellWheelSelected) != SpellWheelCancel) {
			if(size_t(g_spellWheelSelected) < g_precast.size()) {
				ARX_SPELLS_Precast_Launch(PrecastHandle(g_spellWheelSelected));
				g_vr->getInput().vibrate(hand, 0.8f, 0.12f);
			} else {
				g_vr->getInput().vibrate(hand, 0.2f, 0.04f); // No spell stored there
			}
		}
		g_spellWheelSelected = -1;
		return;
	}

	int selected = getWheelPart(state.grip.position - g_spellWheelCenter, g_spellWheelDirections,
	                            std::size(g_spellWheelDirections));
	if(selected != g_spellWheelSelected) {
		g_spellWheelSelected = selected;
		if(selected >= 0) {
			g_vr->getInput().vibrate(hand, 0.2f, 0.02f);
		}
	}
}

/*!
 * The potion wheel: the off trigger alone opens it where the hand is (with the grip it is a fist, which punches, see
 * VRCombat). Moving the hand picks a part (the health potion to the left, the mana potion to the right, the antidote
 * up, cancel down), releasing the trigger drinks the potion picked, like the game's potion keys. The grip cancels it.
 * While the main hand points at a panel (inventory) the off trigger is the game's use action instead.
 */
struct ItemWheelSlot {
	std::string_view className; //!< Empty: cancel
	Vec2f direction; //!< Right and up, as seen from the head
};
const ItemWheelSlot g_wheelSlots[] = {
	{ "potion_life", Vec2f(-1.f, 0.f) },
	{ "potion_mana", Vec2f(1.f, 0.f) },
	{ "potion_purple", Vec2f(0.f, 1.f) },
	{ "", Vec2f(0.f, -1.f) },
};
bool g_wheelOpen = false;
Vec3f g_wheelCenter(0.f); // Where the hand was when the wheel opened, in the tracking space
int g_wheelSelected = -1;

void updateItemWheel() {

	const float DeadZone = 0.04f; // m the hand moves before a part is picked

	const VRHand hand = offHand();
	const VRHandState & state = g_vr->getInput().getHand(hand);
	bool trigger = state.isPressed(VRButtonTrigger) && !state.isPressed(VRButtonGrip) && state.grip.valid;
	bool weaponInHand = (player.Interface & INTER_COMBATMODE) && ARX_EQUIPMENT_GetPlayerWeaponType() != WEAPON_BARE
	                    && getVRWeaponHand() == hand;
	bool usable = ARXmenu.mode() == Mode_InGame && !BLOCK_PLAYER_CONTROLS && !isVROffHandGrabbing()
	              && !isVRArcheryActive() && !weaponInHand && !g_vr->isBookInHand()
	              && !isVRPointerMode(hand) // The trigger selects
	              && !isVRHandOnWeaponHandle(hand); // The grip holds the two-handed weapon

	if(!g_wheelOpen) {
		// On an item the trigger may be the start of grip and trigger taking its whole stack (see VRGrab)
		if(trigger && usable && state.wasPressed(VRButtonTrigger) && !g_vr->isPointingAtUI() && !isVRHandOnItem(hand)) {
			g_wheelOpen = true;
			g_wheelCenter = state.grip.position;
			g_wheelSelected = -1;
			g_vr->getInput().vibrate(hand, 0.3f, 0.04f);
		}
		return;
	}

	if(!trigger || !usable) {
		g_wheelOpen = false;
		// Released: drink the potion picked (the grip cancels)
		if(usable && !state.isPressed(VRButtonGrip) && g_wheelSelected >= 0 && !g_wheelSlots[g_wheelSelected].className.empty()) {
			std::string_view className = g_wheelSlots[g_wheelSelected].className;
			bool have = getInventoryItemWithLowestDurability(className) != nullptr;
			if(have) {
				useInventoryItemWithLowestDurability(className);
			}
			g_vr->getInput().vibrate(hand, have ? 0.6f : 0.15f, have ? 0.1f : 0.04f);
		}
		g_wheelSelected = -1;
		return;
	}

	// The part in the direction the hand moved, as seen from the head (tracking space: y up)
	const XrQuaternionf & q = g_vr->getView(0).pose.orientation;
	glm::quat head(q.w, q.x, q.y, q.z);
	Vec3f moved = state.grip.position - g_wheelCenter;
	Vec2f offset(glm::dot(moved, head * Vec3f(1.f, 0.f, 0.f)), glm::dot(moved, head * Vec3f(0.f, 1.f, 0.f)));
	int selected = -1;
	if(glm::length(offset) > DeadZone) {
		float best = -2.f;
		for(size_t i = 0; i < std::size(g_wheelSlots); i++) {
			float alignment = glm::dot(g_wheelSlots[i].direction, glm::normalize(offset));
			if(alignment > best) {
				best = alignment;
				selected = int(i);
			}
		}
	}
	if(selected != g_wheelSelected) {
		g_wheelSelected = selected;
		if(selected >= 0) {
			g_vr->getInput().vibrate(hand, 0.2f, 0.02f);
		}
	}
}

/*!
 * Earthquakes and explosions shake the camera in the game: in VR that would be uncomfortable (the camera is not shaken,
 * see updateActiveCamera), both controllers vibrate with the strength of the shaking instead
 */
void updateQuakeVibration() {
	float strength = getQuakeStrength();
	if(strength <= 0.f) {
		return;
	}
	float amplitude = glm::clamp(strength * 0.5f, 0.1f, 1.f);
	for(VRHand hand : { VRHandLeft, VRHandRight }) {
		g_vr->getInput().vibrate(hand, amplitude, 0.05f); // Renewed every frame while it lasts
	}
}

float g_vignette = 0.f; //!< How far the comfort vignette is closed, 0 to 1 (see drawVRVignette)

//! The comfort vignette closes while the player moves with the stick or turns smoothly, and opens again after
void updateVignette(const VRHandState & main) {

	float target = 0.f;
	if(config.vr.vignette > 0 && ARXmenu.mode() == Mode_InGame && !BLOCK_PLAYER_CONTROLS) {
		Vec2f stick(0.f);
		float yaw = 0.f;
		if(getVRLocomotion(stick, yaw)) {
			target = std::min(glm::length(stick), 1.f);
		}
		if(!config.vr.snapTurn) {
			target = std::max(target, std::abs(applyDeadZone(Vec2f(main.thumbstick.x, 0.f)).x));
		}
	}

	// Closes quickly when the motion starts, opens a bit more slowly
	float rate = (target > g_vignette) ? 6.f : 3.f;
	float step = rate * g_vr->getFrameDuration();
	g_vignette = (target > g_vignette) ? std::min(g_vignette + step, target) : std::max(g_vignette - step, target);

}

/*!
 * \return true if the drawn weapon must not stay in the hand: without the auto-hold setting it is only there while the
 *         grip is held (user request). Not at the first frame without the grip, it can slip a little in a swing.
 */
bool isWeaponLetGo() {
	const float ReleaseTime = 0.1f; // s
	return !config.vr.weaponAutoHold && isVRMotionControlled() && g_weaponGripReleasedTime >= ReleaseTime;
}

//! Put a weapon kept in the hand outside of the combat mode on the back, and stay out of that mode after the spell
void putKeptWeaponAway() {
	if(g_weaponKeptForMagic) {
		WILLRETURNTOCOMBATMODE = false;
	}
	g_combatSuspended = false;
	g_weaponKeptForMagic = false;
	ARX_EQUIPMENT_AttachPlayerWeaponToBack();
	/*
	 * Like leaving the combat mode in VR (see ARX_INTERFACE_setCombatMode): the weapon wait animation is still
	 * playing on the arms layer, and the game draws a weapon only with that layer free, so every later draw
	 * vibrated but left the weapon on the back (user)
	 */
	Entity * io = entities.player();
	AcquireLastAnim(io);
	io->animlayer[1].cur_anim = nullptr;
	g_vr->getInput().vibrate(g_weaponHand, 0.6f, 0.08f);
}

//! Without the auto-hold setting: put the weapon away wherever the hand is once it lets go of the grip
void updateWeaponGrip(bool weaponDrawn) {

	if(!isWeaponLetGo() || ARXmenu.mode() != Mode_InGame || BLOCK_PLAYER_CONTROLS || !entities.player()
	   || ARX_EQUIPMENT_GetPlayerWeaponType() == WEAPON_BARE) {
		return;
	}

	if(!weaponDrawn) {
		WILLRETURNTOCOMBATMODE = false; // Put away for a spell: do not draw it again after the spell
	} else if(player.Interface & INTER_COMBATMODE) {
		// Not with the weapon key like at the sheath: the game misses it shortly after the draw (a quick press of the grip)
		ARX_INTERFACE_setCombatMode(COMBAT_MODE_OFF);
		g_vr->getInput().vibrate(g_weaponHand, 0.6f, 0.08f);
	} else {
		putKeptWeaponAway();
	}

}

} // anonymous namespace

bool leaveVRCombatModeForMagic() {

	if(!isVRMotionControlled() || !(player.Interface & INTER_COMBATMODE)) {
		return false;
	}

	/*
	 * A weapon in the hand drawing the runes (or a bow, held with both hands) is put away as usual and drawn again
	 * after the spell (user request). A weapon in the other hand stays there and still strikes (user request): only
	 * the combat mode is left, the game returns to it after the spell (WILLRETURNTOCOMBATMODE).
	 */
	WeaponType type = ARX_EQUIPMENT_GetPlayerWeaponType();
	if(type == WEAPON_BARE || type == WEAPON_BOW || getVRWeaponHand() == g_vr->getPointerHand()) {
		return false;
	}
	player.Interface &= ~(INTER_COMBATMODE | INTER_NO_STRIKE);
	player.doingmagic = 0;
	g_weaponKeptForMagic = true;
	return true;
}

bool isVRWeaponKeptForMagic() {
	return g_weaponKeptForMagic;
}

bool suspendVRCombatMode() {

	if(!isVRMotionControlled() || !(player.Interface & INTER_COMBATMODE)
	   || ARX_EQUIPMENT_GetPlayerWeaponType() == WEAPON_BARE) {
		return false;
	}

	// Out of the combat mode without putting the weapon on the back, see updateVRWeaponState
	player.Interface &= ~(INTER_COMBATMODE | INTER_NO_STRIKE);
	g_combatSuspended = true;
	return true;
}

void updateVRWeaponState() {

	if(!isVRMotionControlled() || ARXmenu.mode() != Mode_InGame || BLOCK_PLAYER_CONTROLS || !entities.player()) {
		return;
	}
	bool hasWeapon = ARX_EQUIPMENT_GetPlayerWeaponType() != WEAPON_BARE;

	// Back in the combat mode after the spell, or it will not return (see leaveVRCombatModeForMagic)
	if(g_weaponKeptForMagic && ((player.Interface & INTER_COMBATMODE) || !WILLRETURNTOCOMBATMODE || !hasWeapon)) {
		g_weaponKeptForMagic = false;
	}

	// The inventories are closed again: back to the combat mode with the weapon still in the hand
	if(g_combatSuspended) {
		bool inventoryOpen = (player.Interface & (INTER_INVENTORY | INTER_INVENTORYALL)) || g_secondaryInventoryHud.isOpen();
		if(player.Interface & INTER_COMBATMODE) {
			g_combatSuspended = false; // Drawn again some other way
		} else if(!inventoryOpen) {
			g_combatSuspended = false;
			if(hasWeapon && isWeaponInHand()) {
				player.Interface |= INTER_COMBATMODE;
			} else if(hasWeapon) {
				g_drawWeaponRequested = true; // Another weapon was equipped
			}
		}
	}

	/*
	 * Draw the weapon (after loading or a level change, see requestVRWeaponDraw) like the game's weapon key does, once
	 * the game runs again: pressing the key was lost during level changes
	 */
	if(g_drawWeaponRequested) {
		if((player.Interface & INTER_COMBATMODE) || !hasWeapon || isWeaponLetGo()) {
			g_drawWeaponRequested = false;
		} else {
			ARX_INTERFACE_setCombatMode(COMBAT_MODE_DRAW_WEAPON);
			if(player.Interface & INTER_COMBATMODE) {
				g_drawWeaponRequested = false;
			}
		}
	}

}

void requestVRWeaponDraw() {
	if(isVRMotionControlled()) {
		g_drawWeaponRequested = true;
	}
}

void resetVRLevelState() {

	if(!g_vr) {
		return;
	}

	/*
	 * Entity handles are not valid after loading a save or changing level (the entities are created again): forget
	 * every entity the VR controls refer to, and leave the VR-only modes. The torch on the belt is kept by its
	 * script variable (see VRCombat).
	 */
	g_vr->resetLevelState();
	resetVRTracking();
	resetVRGrabs();
	resetVRCombatLevelState();

	std::fill(std::begin(g_aimTargets), std::end(g_aimTargets), EntityHandle());
	g_spellWheelOpen = false;
	g_spellWheelSelected = -1;
	g_wheelOpen = false;
	g_wheelSelected = -1;
	g_stowWeapon = false;
	g_sheathe.reset();
	g_inventoryTapFrames = 0;
	g_pointerMode.active = false;
	g_pointerMode.target = EntityHandle();
	g_pointerMode.offTriggerUsed = false;
	std::fill(std::begin(g_pointerMode.gripUsed), std::end(g_pointerMode.gripUsed), false);
	g_sneaking = false;
	g_combatSuspended = false; // The combat mode is restored by the load instead (see requestVRWeaponDraw)

}

bool isVRActive() {
	return g_vr && g_vr->hasSession();
}

bool isVRMotionControlled() {
	return isVRActive() && !config.vr.keyboardMouse;
}

bool isVRKeyboardMouse() {
	return isVRActive() && config.vr.keyboardMouse;
}

bool isVRFullMouse() {
	return isVRKeyboardMouse() && config.vr.fullMouse;
}

void setVRHeadYaw(float yaw) {
	g_headYaw = yaw;
}

void updateVRControls() {

	if(!g_vr || !GInput) {
		return;
	}

	const VRInput & input = g_vr->getInput();
	const VRHandState & main = input.getHand(dominantHand());
	const VRHandState & off = input.getHand(offHand());

	updateSpellWheel();
	updateQuakeVibration();
	updateItemWheel();
	updateMenuScroll(main, off);

	/*
	 * Buttons are mapped to the keys bound to the game actions, so they also work in places that read keys.
	 * Main hand (right): A = jump, B = book, stick click = crouch toggle, trigger = magic mode,
	 *                    grip = take, grab and attack (left click, see the laser pointer in VRSystem)
	 * Off hand (left):   X = inventory (held: pointer mode), Y = game menu, stick click = sneak toggle (held: recenter),
	 *                    trigger = potion wheel (use on panels), grip = right click
	 */
	std::vector<InputKeyId> keys;
	auto press = [&keys](ControlAction action, bool pressed) {
		InputKeyId key = getActionKey(action);
		if(pressed && key >= 0) {
			keys.push_back(key);
		}
	};
	press(CONTROLS_CUST_JUMP, main.isPressed(VRButtonPrimary));
	// X: a short press opens or closes the inventory, held it points at objects (see updateVRPointerMode)
	if(g_pointerMode.button.wasTapped()) {
		g_inventoryTapFrames = 3;
	}
	press(CONTROLS_CUST_INVENTORY, g_inventoryTapFrames > 0 || g_pointerMode.button.isPassedThrough());
	if(g_inventoryTapFrames > 0) {
		g_inventoryTapFrames--;
	}
	press(CONTROLS_CUST_CROUCHTOGGLE, main.isPressed(VRButtonStick));
	// B: a short press opens or closes the book, held it opens the spells page of the book
	const float BookHoldTime = 0.5f; // s
	if(main.isPressed(VRButtonSecondary)) {
		if(g_bookHoldTime >= 0.f) {
			g_bookHoldTime += g_vr->getFrameDuration();
			if(g_bookHoldTime >= BookHoldTime) {
				g_bookHoldTime = -1.f;
				if(player.rune_flags && ARXmenu.mode() == Mode_InGame) {
					g_playerBook.openPage(BOOKMODE_SPELLS);
					g_vr->getInput().vibrate(dominantHand(), 0.5f, 0.06f);
				}
			}
		}
	} else {
		if(g_bookHoldTime >= 0.f && main.wasReleased(VRButtonSecondary)) {
			g_bookTapFrames = 3;
		}
		g_bookHoldTime = 0.f;
	}
	press(CONTROLS_CUST_BOOK, g_bookTapFrames > 0);
	if(g_bookTapFrames > 0) {
		g_bookTapFrames--;
	}
	/*
	 * Grabbing the weapon at the sheath (on the back, over the shoulder of the hand) with either hand draws it into that
	 * hand: hold the action, a key release only counts after two frames. A drawn weapon is sheathed by just bringing it
	 * back over the shoulder, once it has left the sheath, or like it is drawn: with the grip at the sheath. Without the
	 * auto-hold setting only by letting go of the grip, anywhere.
	 */
	bool toggleWeapon = false;
	// Kept in the hand while an inventory is open or casting (see suspendVRCombatMode, leaveVRCombatModeForMagic):
	// sheathed like a drawn weapon
	bool weaponDrawn = (player.Interface & INTER_COMBATMODE) || g_combatSuspended || g_weaponKeptForMagic;
	bool weaponGripHeld = input.getHand(g_weaponHand).isPressed(VRButtonGrip);
	g_weaponGripReleasedTime = weaponGripHeld ? 0.f : g_weaponGripReleasedTime + g_vr->getFrameDuration();
	if(g_vr->isBookInHand()) {
		// Both hands are for the book: the weapon is put away when it opens (see stowVRHeldItems), or by letting go of it
		g_sheathe.reset();
		updateWeaponGrip(weaponDrawn);
	} else if(!weaponDrawn) {
		updateWeaponGrip(weaponDrawn);
		g_sheathe.reset();
		for(VRHand hand : { dominantHand(), offHand() }) {
			if(input.getHand(hand).wasPressed(VRButtonGrip) && getSheathDistance(hand) < SheathRadius) {
				g_weaponHand = hand;
				g_weaponGripReleasedTime = 0.f;
				toggleWeapon = true;
				/*
				 * The game draws only with the arms layer free (see ARX_INTERFACE_setCombatMode): an animation left there
				 * by a path that put the weapon away with the animation (the book, a cutscene, a script) made the draw
				 * vibrate but leave the weapon on the back (user). The arms follow the controllers, drop it.
				 */
				Entity * io = entities.player();
				if(io && io->animlayer[1].cur_anim && io->animlayer[1].cur_anim != io->anims[ANIM_WAIT]) {
					LogDebug("VR: clearing the arms animation to draw the weapon");
					ARX_EQUIPMENT_AttachPlayerWeaponToBack();
					AcquireLastAnim(io);
					io->animlayer[1].cur_anim = nullptr;
				}
				break;
			}
		}
	} else if(!config.vr.weaponAutoHold && isVRMotionControlled()) {
		g_sheathe.reset();
		updateWeaponGrip(weaponDrawn);
	} else {
		float gripDistance = getSheathDistance(g_weaponHand) - SheathRadius; // cm, negative at the sheath
		float zoneDistance;
		bool sheathe = isAtSheathToSheathe(g_weaponHand, gripDistance < 0.f, zoneDistance) && g_sheathe.armed;
		/*
		 * Armed once the hand really went away from the neck after drawing: armed 40 cm from the sheath, the hand
		 * coming back after the draw (logged: 25 cm in front, up to 30 cm from the zone) put the weapon away again (user).
		 * The zone was 10 cm around its middle then, now it is a larger place measured from the headset: seated, the hand
		 * held in front stayed within 19 cm of it, 30 cm never armed it (logged, user). Coming back after the draw also
		 * needs time near the place and the blade pointing back (see isAtSheathToSheathe).
		 */
		const float ArmDistance = 10.f; // cm from the place (see isAtSheathToSheathe)
		if(zoneDistance > ArmDistance) {
			g_sheathe.armed = true;
		}
		/*
		 * The grip where it draws the weapon puts it away again, wherever the blade points: pressed there, or let go there
		 * by users who keep it pressed while they hold the weapon. A short vibration tells that the hand is there. Only
		 * after the hand was away from there since drawing (letting go of the grip that drew the weapon), and only once
		 * it rests there: the hand also tightens or relaxes in a backswing, which turns around there without a stop.
		 */
		const float GripRestTime = 0.15f; // s
		const VRHandState & weaponHand = input.getHand(g_weaponHand);
		if(gripDistance > 10.f && gripDistance < 1000.f) {
			g_sheathe.gripArmed = true;
		}
		bool reached = g_sheathe.gripArmed && gripDistance < 0.f && g_sheathe.gripRestTime >= GripRestTime;
		if(reached && !g_sheathe.reached) {
			g_vr->getInput().vibrate(g_weaponHand, 0.2f, 0.03f);
		}
		g_sheathe.reached = reached;
		if(reached && (weaponHand.wasPressed(VRButtonGrip) || weaponHand.wasReleased(VRButtonGrip))) {
			sheathe = true;
		}
		if(sheathe) {
			g_sheathe.reset();
			if(g_combatSuspended || g_weaponKeptForMagic) {
				putKeptWeaponAway(); // Out of the combat mode already
			} else {
				toggleWeapon = true;
			}
		}
	}
	if(g_stowWeapon && g_weaponToggleFrames == 0) {
		g_stowWeapon = false;
		if(ARX_EQUIPMENT_GetPlayerWeaponType() != WEAPON_BARE) {
			if(player.Interface & INTER_COMBATMODE) {
				toggleWeapon = true;
			} else if((g_combatSuspended || g_weaponKeptForMagic) && entities.player()) {
				putKeptWeaponAway(); // The weapon key would draw it instead
			}
		}
	}
	if(toggleWeapon && g_weaponToggleFrames == 0) {
		g_weaponToggleFrames = 3;
		g_vr->getInput().vibrate(g_weaponHand, 0.6f, 0.08f);
	}
	press(CONTROLS_CUST_WEAPON, g_weaponToggleFrames > 0);
	/*
	 * Off stick click: a short press toggles sneaking (like holding the stealth key, see isVRSneaking), held it
	 * recenters the view and turns the body to where the user faces (user)
	 */
	const float RecenterHoldTime = 1.f; // s
	if(off.isPressed(VRButtonStick)) {
		if(g_offStickHoldTime >= 0.f) {
			g_offStickHoldTime += g_vr->getFrameDuration();
			if(g_offStickHoldTime >= RecenterHoldTime) {
				g_offStickHoldTime = -1.f;
				requestVRRecenter();
				g_vr->getInput().vibrate(VRHandLeft, 0.5f, 0.1f);
				g_vr->getInput().vibrate(VRHandRight, 0.5f, 0.1f);
			}
		}
	} else {
		if(g_offStickHoldTime >= 0.f && off.wasReleased(VRButtonStick) && ARXmenu.mode() == Mode_InGame) {
			g_sneaking = !g_sneaking;
			g_vr->getInput().vibrate(offHand(), g_sneaking ? 0.5f : 0.25f, g_sneaking ? 0.1f : 0.05f);
		}
		g_offStickHoldTime = 0.f;
	}
	if(g_weaponToggleFrames > 0) {
		g_weaponToggleFrames--;
	}
	// While the off hand holds an object its trigger stores it instead (see VRGrab)
	// A fist (grip and trigger) punches instead (see VRCombat)
	// In the world the off trigger opens the potion wheel instead (see updateItemWheel)
	press(CONTROLS_CUST_USE, (off.isPressed(VRButtonTrigger) && !isVROffHandGrabbing() && !isVRFist(offHand())
	                          && !g_wheelOpen && !isVRArcheryActive() && !g_vr->isBookInHand()
	                          && !g_pointerMode.offTriggerUsed
	                          && (g_vr->isPointingAtUI() || !isVRHandOnItem(offHand())))
	                         || g_vr->isUseTapPressed());
	// While holding an object the trigger stores it instead (see VRGrab)
	/*
	 * Magic: a tap of the main trigger in the world toggles the magic mode, in it the trigger held draws a rune with the
	 * hand (see VRSystem::updatePointer). Leaving the mode casts the spell (the game casts when its magic key is
	 * released).
	 */
	press(CONTROLS_CUST_MAGICMODE, g_vr->isMagicMode());
	// The menu button is often reserved by the system (e.g. Quest through Virtual Desktop)
	if(off.isPressed(VRButtonSecondary) || off.isPressed(VRButtonMenu) || main.isPressed(VRButtonMenu)) {
		keys.push_back(Keyboard::Key_Escape);
	}

	for(InputKeyId key : g_pressedKeys) {
		if(std::find(keys.begin(), keys.end(), key) == keys.end()) {
			GInput->setVirtualKey(key, false);
		}
	}
	for(InputKeyId key : keys) {
		GInput->setVirtualKey(key, true);
	}
	g_pressedKeys = keys;

	// Turning with the main hand thumbstick
	float turn = applyDeadZone(Vec2f(main.thumbstick.x, 0.f)).x;
	if(config.vr.snapTurn) {
		if(g_snapTurnReady && std::abs(main.thumbstick.x) > 0.7f) {
			g_pendingTurn += (main.thumbstick.x > 0.f ? -1.f : 1.f) * float(config.vr.snapTurnAngle);
			g_snapTurnReady = false;
		} else if(std::abs(main.thumbstick.x) < 0.3f) {
			g_snapTurnReady = true;
		}
	} else if(turn != 0.f) {
		g_pendingTurn -= turn * config.vr.smoothTurnSpeed * g_vr->getFrameDuration();
	}

	updateVignette(main);

}

bool getVRLocomotion(Vec2f & stick, float & yaw) {

	if(!g_vr) {
		return false;
	}

	const VRHandState & off = g_vr->getInput().getHand(offHand());
	stick = applyDeadZone(off.thumbstick);
	if(stick == Vec2f(0.f)) {
		return false;
	}

	yaw = g_headYaw;

	if(config.vr.handOrientedMovement && off.aim.valid) {
		// Move towards where the off hand points: its yaw relative to the head in the tracking space
		const XrQuaternionf & head = g_vr->getView(0).pose.orientation;
		float headYaw = yawDegrees(glm::quat(head.w, head.x, head.y, head.z));
		yaw += vr::wrapDegrees(yawDegrees(off.aim.orientation) - headYaw);
	}

	return true;
}

float takeVRTurn() {
	float turn = g_pendingTurn;
	g_pendingTurn = 0.f;
	return turn;
}

bool isVRFist(VRHand hand) {
	if(!g_vr) {
		return false;
	}
	if(hand == dominantHand() && g_vr->isMagicMode()) {
		return false; // The grip and trigger draw a stored spell (see VRSystem::updatePointer)
	}
	if(isVRWeaponHeldWithGrip(hand)) {
		return false; // The grip only holds the weapon, e.g. while the trigger clicks in the inventory
	}
	const VRHandState & state = g_vr->getInput().getHand(hand);
	return state.isPressed(VRButtonGrip) && state.isPressed(VRButtonTrigger);
}

bool isVRHandAtSheath(VRHand hand) {
	return getSheathDistance(hand) < SheathRadius || isVRHandAtBeltTorch(hand);
}

VRHand getVRWeaponHand() {
	return g_weaponHand;
}

bool isVRInterfaceOpen() {
	
	if(ARXmenu.mode() != Mode_InGame) {
		return true;
	}
	
	return (player.Interface & (INTER_INVENTORY | INTER_INVENTORYALL | INTER_PLAYERBOOK | INTER_NOTE))
	       || g_secondaryInventoryHud.isOpen() || g_note.isOpen();
}

bool getVRWorldPointer(const VRPose & aim, Vec2s & mouse) {
	
	Vec3f origin;
	Vec3f direction;
	if(!aim.valid || !trackingRayToWorld(aim.position, aim.orientation, origin, direction)) {
		return false;
	}
	
	// The world ray is invisible, except for debugging and while an item is selected to combine (with its icon)
	const Vec3f start = origin;
	bool showRay = config.vr.debugRay || COMBINE || COMBINEGOLD || LOOKING_FOR_SPELL_TARGET;
	if(showRay) {
		g_beam.visible = true;
		g_beam.hit = false;
		g_beam.start = start;
		g_beam.end = origin + direction * 200.f;
		g_beam.icon = COMBINE ? COMBINE->m_icon : COMBINEGOLD ? getVRGoldIcon() : nullptr;
		g_beam.spellTarget = LOOKING_FOR_SPELL_TARGET != 0;
	}
	
	// Start a little in front of the controller so that the player's own hand and weapon are not hit
	origin += direction * 10.f;
	const float range = 1000.f;
	Vec3f target = origin + direction * range;
	
	bool hitSomething = false;
	if(RaycastResult hit = raycastScene(origin, target, POLY_TRANS, RaycastIgnorePlayer)) {
		target = hit.pos;
		hitSomething = true;
	}
	Entity * hitEntity = nullptr;
	if(EntityRaycastResult hit = raycastEntities(origin, target, POLY_TRANS, RaycastIgnorePlayer)) {
		target = hit.pos;
		hitSomething = true;
		hitEntity = hit.entity;
	}
	
	// Aim assist: without a direct hit on an interactive object, take the one closest to the ray (kept while near)
	bool direct = hitEntity && (hitEntity->gameFlags & GFLAG_INTERACTIVITY);
	Entity * assisted = keepVRAimTarget(aim, direct ? hitEntity : findVRAimAssistTarget(origin, direction), direct,
	                                    origin, direction);
	if(!direct && assisted) {
		const EERIE_3D_BBOX & bbox = assisted->bbox3D;
		target = (bbox.min.x <= bbox.max.x) ? (bbox.min + bbox.max) * 0.5f : assisted->pos;
		hitSomething = true;
	}
	if(showRay && hitSomething) {
		g_beam.end = target;
		g_beam.hit = true;
	}
		// The game picks objects by casting a ray from the camera through the cursor: put the cursor on the target
	Vec2f screen;
	if(!worldToVRScreen(target, screen)) {
		return false;
	}
	if(screen.x < float(g_size.left) || screen.x >= float(g_size.right)
	   || screen.y < float(g_size.top) || screen.y >= float(g_size.bottom)) {
		return false;
	}
	
	mouse = Vec2s(s16(screen.x), s16(screen.y));
	return true;
}
void clearVRPointerBeam() {
	g_beam.visible = false;
	g_beam.icon = nullptr;
	g_beam.spellTarget = false;
	g_offHandBeam.visible = false;
	g_selectBeam.visible = false;
}

void setVRPointerBeamToUI(const Vec3f & start, const Vec3f & end) {
	
	Vec3f worldStart;
	Vec3f worldEnd;
	if(!trackingPointToWorld(start, worldStart) || !trackingPointToWorld(end, worldEnd)) {
		g_beam.visible = false;
		return;
	}
	
	g_beam.visible = true;
	g_beam.hit = true;
	g_beam.start = worldStart;
	g_beam.end = worldEnd;
}

static void drawPointerBeam(const PointerBeam & beam);

void drawVRPointerBeam() {
	drawPointerBeam(g_beam);
	drawPointerBeam(g_offHandBeam);
	drawPointerBeam(g_selectBeam);
}

static void drawPointerBeam(const PointerBeam & beam) {

	if(!beam.visible || beam.start == beam.end) {
		return;
	}

	const Vec3f eye = Vec3f(g_preparedCamera.m_viewToWorld[3]);
	const Vec3f direction = glm::normalize(beam.end - beam.start);
	
	UseRenderState state(render3D().depthWrite(false).blendAdditive());
	GRenderer->ResetTexture(0);
	
	// A thin ribbon facing the viewer, brighter at the hand (not while combining: only the item icon is shown)
	Vec3f toEye = eye - beam.start;
	Vec3f side = glm::cross(direction, toEye);
	if(glm::length(side) > 0.001f && !beam.icon && !beam.spellTarget) {
		side = glm::normalize(side) * 0.3f;
		Color startColor = Color::rgb(0.35f, 0.6f, 1.f);
		Color endColor = Color::rgb(0.1f, 0.2f, 0.4f);
		if(beam.selecting) {
			// Bright yellow up to the object it selects, a dim and very light yellow without one
			startColor = beam.hit ? Color::rgb(0.5f, 0.4f, 0.15f) : Color::rgb(0.34f, 0.32f, 0.25f);
			endColor = beam.hit ? Color::rgb(1.f, 0.75f, 0.3f) : Color::rgb(0.18f, 0.17f, 0.13f);
		}
		TexturedVertex ribbon[4];
		worldToClipSpace(beam.start - side, ribbon[0]);
		worldToClipSpace(beam.start + side, ribbon[1]);
		worldToClipSpace(beam.end - side, ribbon[2]);
		worldToClipSpace(beam.end + side, ribbon[3]);
		ribbon[0].color = ribbon[1].color = startColor.toRGBA();
		ribbon[2].color = ribbon[3].color = endColor.toRGBA();
		EERIEDRAWPRIM(Renderer::TriangleStrip, ribbon, 4);
	}
	
	/*
	 * The icon of the item selected to combine at the end, kept about the same apparent size at any distance, with the
	 * game's combine cursor at its top left corner: a circle with a triangle over a target (an interactive object, like
	 * the game's cursor), empty and with a tinted icon elsewhere
	 */
	if(beam.icon) {
		bool onTarget = FlyingOverIO && FlyingOverIO != COMBINE;
		Vec3f center = beam.end - direction * 5.f;
		float size = 2.f + 0.03f * glm::distance(eye, center);
		Vec2f iconSize(beam.icon->m_size);
		float largest = std::max(std::max(iconSize.x, iconSize.y), 1.f);
		Vec3f right = Vec3f(g_preparedCamera.m_viewToWorld[0]) * (size * iconSize.x / largest);
		Vec3f down = Vec3f(g_preparedCamera.m_viewToWorld[1]) * (size * iconSize.y / largest);
		Color color = onTarget ? Color::white : Color(255, 170, 102);
		UseRenderState iconState(render3D().depthWrite(false).blend());
		auto drawQuad = [&](TextureContainer * texture, const Vec3f & middle, const Vec3f & x, const Vec3f & y) {
			TexturedVertex quad[4];
			worldToClipSpace(middle - x - y, quad[0]);
			worldToClipSpace(middle + x - y, quad[1]);
			worldToClipSpace(middle - x + y, quad[2]);
			worldToClipSpace(middle + x + y, quad[3]);
			quad[0].uv = Vec2f(0.f, 0.f);
			quad[1].uv = Vec2f(texture->uv.x, 0.f);
			quad[2].uv = Vec2f(0.f, texture->uv.y);
			quad[3].uv = texture->uv;
			quad[0].color = quad[1].color = quad[2].color = quad[3].color = color.toRGBA();
			GRenderer->SetTexture(0, texture);
			EERIEDRAWPRIM(Renderer::TriangleStrip, quad, 4);
		};
		drawQuad(beam.icon, center, right, down);
		if(TextureContainer * circle = cursorCombineTexture(onTarget)) {
			// The same size relative to the icon as on the screen, centered on its top left corner
			float scale = size * float(circle->m_size.x) / largest;
			Vec3f x = Vec3f(g_preparedCamera.m_viewToWorld[0]) * scale;
			Vec3f y = Vec3f(g_preparedCamera.m_viewToWorld[1]) * scale;
			color = onTarget ? Color::white : Color(160, 160, 160);
			drawQuad(circle, center - right - down - direction * 0.5f, x, y);
		}
		GRenderer->ResetTexture(0);
		return;
	}
	
	// The game's target cursor of a spell waiting for its target: lit over a valid target, dim elsewhere
	if(beam.spellTarget) {
		bool onTarget = isVRSpellTargetValid();
		if(TextureContainer * cursor = cursorCombineTexture(onTarget)) {
			Vec3f center = beam.end - direction * 5.f;
			float size = 2.f + 0.03f * glm::distance(eye, center);
			Vec3f right = Vec3f(g_preparedCamera.m_viewToWorld[0]) * size;
			Vec3f down = Vec3f(g_preparedCamera.m_viewToWorld[1]) * size;
			TexturedVertex quad[4];
			worldToClipSpace(center - right - down, quad[0]);
			worldToClipSpace(center + right - down, quad[1]);
			worldToClipSpace(center - right + down, quad[2]);
			worldToClipSpace(center + right + down, quad[3]);
			quad[0].uv = Vec2f(0.f, 0.f);
			quad[1].uv = Vec2f(cursor->uv.x, 0.f);
			quad[2].uv = Vec2f(0.f, cursor->uv.y);
			quad[3].uv = cursor->uv;
			Color color = onTarget ? Color::white : Color(160, 160, 160);
			quad[0].color = quad[1].color = quad[2].color = quad[3].color = color.toRGBA();
			UseRenderState cursorState(render3D().depthWrite(false).blend());
			GRenderer->SetTexture(0, cursor);
			EERIEDRAWPRIM(Renderer::TriangleStrip, quad, 4);
			GRenderer->ResetTexture(0);
		}
		return;
	}

	// A dot where the beam hits, kept about the same apparent size at any distance. In the pointer mode always, like the
	// cursor of the game: smaller without an object, and in front of the object it is on.
	if(beam.hit || beam.selecting) {
		Vec3f center = beam.end - direction * 1.f;
		float size = (0.6f + 0.006f * glm::distance(eye, center)) * (beam.hit ? 1.f : 0.6f);
		Vec3f right = Vec3f(g_preparedCamera.m_viewToWorld[0]) * size;
		Vec3f down = Vec3f(g_preparedCamera.m_viewToWorld[1]) * size;
		TexturedVertex dot[4];
		worldToClipSpace(center - right - down, dot[0]);
		worldToClipSpace(center + right - down, dot[1]);
		worldToClipSpace(center - right + down, dot[2]);
		worldToClipSpace(center + right + down, dot[3]);
		Color dotColor = Color::rgb(0.6f, 0.85f, 1.f);
		if(beam.selecting) {
			dotColor = beam.hit ? Color::rgb(1.f, 0.85f, 0.45f) : Color::rgb(0.95f, 0.9f, 0.72f);
		}
		dot[0].color = dot[1].color = dot[2].color = dot[3].color = dotColor.toRGBA();
		UseRenderState dotState(render3D().depthTest(!beam.selecting).depthWrite(false).blendAdditive());
		EERIEDRAWPRIM(Renderer::TriangleStrip, dot, 4);
	}
	
}
void applyVRRoomScale() {
	
	if(!entities.player()) {
		return;
	}
	
	// The game sets the collision radius once; keep it at the VR body size (e.g. after changing the config)
	player.physics.cyl.radius = player.baseRadius();

	Vec3f movement = takeVRRoomScaleMovement();
	Vec3f moved(0.f);
	if(movement != Vec3f(0.f)) {
		if(USE_PLAYERCOLLISIONS) {
			// Move the player cylinder with the same sliding collision as normal movement
			IO_PHYSICS physics = player.physics;
			physics.cyl.origin = player.basePosition();
			physics.startpos = physics.cyl.origin;
			physics.targetpos = physics.startpos + movement;
			ARX_COLLISION_Move_Cylinder(&physics, entities.player(), 40.f, CFLAG_EASY_SLIDING | CFLAG_PLAYER);
			moved = physics.cyl.origin - player.basePosition();
			player.pos = physics.cyl.origin + player.baseOffset();
			player.physics.cyl.origin = physics.cyl.origin;
		} else {
			moved = movement;
			player.pos += movement;
		}
	}
	// Both hands and torso now use this frame's poses and the collision-resolved root.
	syncVRTrackingToPlayer();
	
	/*
	 * Play the walk animation while physically stepping, unless the thumbstick already moves the player.
	 * A step is a net movement of 5 cm (10 waited too long, user), back and forth cancels out and is forgotten after a while: any movement over
	 * 10 cm/s in one frame moved the legs all the time (user: the feet settling under the head, millimeters).
	 * Each step plays at least about one step of the animation, so that even small steps are animated.
	 */
	const float StepDistance = 5.f; // cm
	static float animationTime = 0.f;
	static Vec3f direction(0.f);
	static Vec3f stepped(0.f);
	float dt = g_vr ? g_vr->getFrameDuration() : 0.f;
	if(dt > 0.f) {
		stepped = stepped * std::exp(-dt * 2.f) + Vec3f(moved.x, 0.f, moved.z);
		if(glm::length(stepped) > StepDistance * config.vr.worldScale) {
			animationTime = 0.4f;
			direction = stepped;
			stepped = Vec3f(0.f);
		} else {
			animationTime -= dt;
		}
	}
	
	const PlayerMovement walking = PLAYER_MOVE_WALK_FORWARD | PLAYER_MOVE_WALK_BACKWARD
	                               | PLAYER_MOVE_STRAFE_LEFT | PLAYER_MOVE_STRAFE_RIGHT;
	if(animationTime > 0.f && !(player.m_currentMovement & walking)) {
		Vec3f forward = angleToVectorXZ(player.angle.getYaw());
		Vec3f right = angleToVectorXZ(player.angle.getYaw() - 90.f);
		float alongForward = glm::dot(direction, forward);
		float alongRight = glm::dot(direction, right);
		player.m_currentMovement |= PLAYER_MOVE_STEALTH;
		if(std::abs(alongForward) >= std::abs(alongRight)) {
			player.m_currentMovement |= (alongForward > 0.f) ? PLAYER_MOVE_WALK_FORWARD : PLAYER_MOVE_WALK_BACKWARD;
		} else {
			player.m_currentMovement |= (alongRight > 0.f) ? PLAYER_MOVE_STRAFE_RIGHT : PLAYER_MOVE_STRAFE_LEFT;
		}
	}
	
}

Entity * getVRPointedEntity(const VRPose & aim, bool debugRay) {
	
	Vec3f origin;
	Vec3f direction;
	if(!aim.valid || !trackingRayToWorld(aim.position, aim.orientation, origin, direction)) {
		return nullptr;
	}
	
	// The ray is invisible, except for debugging
	const Vec3f start = origin;
	
	// Start a little in front of the controller so that the player's own hand is not hit
	origin += direction * 10.f;
	Vec3f target = origin + direction * 1000.f;
	bool hitSomething = false;
	if(RaycastResult hit = raycastScene(origin, target, POLY_TRANS, RaycastIgnorePlayer)) {
		target = hit.pos;
		hitSomething = true;
	}
	Entity * result = nullptr;
	if(EntityRaycastResult hit = raycastEntities(origin, target, POLY_TRANS, RaycastIgnorePlayer)) {
		target = hit.pos;
		hitSomething = true;
		if(hit.entity->gameFlags & GFLAG_INTERACTIVITY) {
			result = hit.entity;
		}
	}
	bool direct = (result != nullptr);
	result = keepVRAimTarget(aim, direct ? result : findVRAimAssistTarget(origin, direction), direct,
	                         origin, direction);
	if(!direct) {
		if(result) {
			const EERIE_3D_BBOX & bbox = result->bbox3D;
			target = (bbox.min.x <= bbox.max.x) ? (bbox.min + bbox.max) * 0.5f : result->pos;
			hitSomething = true;
		}
	}
	
	if(debugRay && config.vr.debugRay) {
		g_offHandBeam.visible = true;
		g_offHandBeam.hit = hitSomething;
		g_offHandBeam.start = start;
		g_offHandBeam.end = hitSomething ? target : start + direction * 200.f;
	}
	
	return result;
}

namespace {

//! \return true if a hand holds the drawn weapon, also while the combat mode is left with it in the hand
bool isHoldingWeapon(VRHand hand) {
	return hand == g_weaponHand && ARX_EQUIPMENT_GetPlayerWeaponType() != WEAPON_BARE
	       && ((player.Interface & INTER_COMBATMODE) || g_combatSuspended || g_weaponKeptForMagic);
}

//! \return true if the pointer mode can be used now, whichever hand points
bool canUsePointerMode() {
	return config.vr.pointerMode && isVRMotionControlled() && ARXmenu.mode() == Mode_InGame && !BLOCK_PLAYER_CONTROLS
	       && entities.player() && !g_vr->isBookInHand() && !g_vr->isMagicMode() && !isVRArcheryActive()
	       && !LOOKING_FOR_SPELL_TARGET && !COMBINE && !COMBINEGOLD && !g_draggedEntity // These have their own ray
	       && !g_wheelOpen && !g_spellWheelOpen;
}

/*!
 * \return true if the pointer mode can select an object: an item to take or something to activate, in reach of the
 *         game's clicks
 *
 * \param point Where the ray hits it, the position of large objects (doors) can be further away
 */
bool isSelectable(const Entity & entity, const Vec3f & point) {
	
	if(&entity == entities.player() || entity.show != SHOW_FLAG_IN_SCENE
	   || !(entity.gameFlags & GFLAG_INTERACTIVITY)) {
		return false;
	}
	if(entity.ioflags & IO_ITEM) {
		return canVRGrab(entity);
	}
	if(!(entity.ioflags & (IO_FIX | IO_NPC)) || !closerThan(player.pos, point, getVRPointerModeReach(entity))) {
		return false;
	}
	bool alive = (entity.ioflags & IO_NPC) && entity._npcdata->lifePool.current > 0.f;
	if(alive) {
		// No talking with a drawn weapon, like the grip (see VRSystem::getGripTarget)
		return !(player.Interface & INTER_COMBATMODE);
	}
	// The near end of a body or chest can be in reach while it is too far away to stay open
	return !entity.inventory || SecondaryInventoryHud::isInReach(entity);
}

//! \return true if another object is in front of an item, e.g. a closed door (walls are checked in getAimOffset)
bool isHiddenByObject(const Entity & item, const Vec3f & center, const Vec3f & origin) {
	const float Margin = 5.f; // cm, items can lie a little inside of what holds them
	EntityRaycastResult hit = raycastEntities(origin, center, POLY_TRANS, RaycastIgnorePlayer);
	return hit && hit.entity != &item && !closerThan(hit.pos, center, Margin);
}

/*!
 * The object the beam of the pointer mode selects: what it hits, as the user sees where it points. Only a little help
 * for small objects, which are hard to hit exactly, preferring items to what they lie on (a chest).
 *
 * \param previous The object selected before, kept a little longer so that it does not flicker
 * \param end      Set to where the beam ends
 */
Entity * findPointerModeTarget(const Vec3f & start, const Vec3f & direction, const Entity * previous, Vec3f & end) {
	
	const float Range = 1000.f;     // cm
	const float MaxAngle = 0.044f;  // tan(2.5 degrees)
	const float MinRadius = 4.f;    // cm
	const float Behind = 20.f;      // cm the middle of an object may be behind what the beam hits
	
	// Start a little in front of the controller so that the player's own hand is not hit
	const Vec3f origin = start + direction * 10.f;
	end = origin + direction * Range;
	if(RaycastResult hit = raycastScene(origin, end, POLY_TRANS, RaycastIgnorePlayer)) {
		end = hit.pos;
	}
	Entity * direct = nullptr;
	if(EntityRaycastResult hit = raycastEntities(origin, end, POLY_TRANS, RaycastIgnorePlayer)) {
		end = hit.pos;
		if(isSelectable(*hit.entity, hit.pos)) {
			direct = hit.entity;
		}
	}
	if(direct && (direct->ioflags & IO_ITEM)) {
		return direct;
	}
	
	const float length = glm::distance(origin, end);
	Entity * best = nullptr;
	float bestScore = 0.f;
	Vec3f bestCenter(0.f);
	for(Entity & entity : entities) {
		if((direct && !(entity.ioflags & IO_ITEM)) || !isSelectable(entity, entity.pos)) {
			continue;
		}
		float keep = (&entity == previous) ? (direct ? 1.3f : 2.f) : 1.f;
		float offset = getAimOffset(entity, origin, direction, MaxAngle * keep, MinRadius * keep,
		                            getVRPointerModeReach(entity));
		if(offset < 0.f || (best && offset / keep >= bestScore)) {
			continue;
		}
		const EERIE_3D_BBOX & bbox = entity.bbox3D;
		Vec3f center = (bbox.min.x <= bbox.max.x) ? (bbox.min + bbox.max) * 0.5f : entity.pos;
		if(glm::dot(center - origin, direction) > length + Behind) {
			continue; // Behind another object, e.g. a door
		}
		if((entity.ioflags & IO_ITEM) && isHiddenByObject(entity, center, origin)) {
			continue; // Just behind it
		}
		best = &entity;
		bestScore = offset / keep;
		bestCenter = center;
	}
	if(best) {
		end = bestCenter;
		return best;
	}
	
	return direct;
}

} // anonymous namespace

bool isVRWeaponHeldWithGrip(VRHand hand) {
	// In the menu the grip clicks as usual
	return !config.vr.weaponAutoHold && isVRMotionControlled() && ARXmenu.mode() == Mode_InGame && isHoldingWeapon(hand);
}

void updateVRPointerMode(bool inGame, bool onUI) {
	
	PointerMode & mode = g_pointerMode;
	VRInput & input = g_vr->getInput();
	const float dt = g_vr->getFrameDuration();
	
	const bool wasActive = mode.active;
	mode.active = false;
	
	const bool usable = inGame && canUsePointerMode();
	auto canPoint = [&](VRHand hand) {
		const bool mainHand = (hand == dominantHand());
		return usable && input.getHand(hand).aim.valid && !(mainHand && onUI)
		       && !(mainHand ? isVRGrabbing() : isVROffHandGrabbing()) && !isHoldingWeapon(hand)
		       && !isVRHandAtSheath(hand) && !isVRHandOnWeaponHandle(hand);
	};
	
	const bool wasHeld = mode.button.isHeld();
	mode.button.update(input.getHand(offHand()).isPressed(VRButtonPrimary), usable, dt);
	if(!input.getHand(offHand()).isPressed(VRButtonTrigger)) {
		mode.offTriggerUsed = false;
	}
	for(VRHand hand : { VRHandLeft, VRHandRight }) {
		if(!input.getHand(hand).isPressed(VRButtonGrip)) {
			mode.gripUsed[hand] = false;
		}
	}
	if(!wasHeld) {
		// The main hand, or the other one if it is busy. The same hand until the button is released.
		VRHand hand = dominantHand();
		if(usable && (isHoldingWeapon(hand) || isVRGrabbing())) {
			hand = offHand();
		}
		// Its trigger does not wait for the hold time: it selects at once instead of starting magic or the potion wheel
		const VRHandState & state = input.getHand(hand);
		if(mode.button.isUndecided() && state.wasPressed(VRButtonTrigger) && !state.isPressed(VRButtonGrip)
		   && canPoint(hand)) {
			mode.button.hold();
		}
		if(mode.button.isHeld()) {
			mode.hand = hand;
		}
	}
	if(!mode.button.isHeld() || !canPoint(mode.hand)) {
		mode.target = EntityHandle();
		return;
	}
	
	const VRPose & aim = input.getHand(mode.hand).aim;
	mode.orientation = wasActive ? vr::steadyAim(mode.orientation, aim.orientation, dt) : aim.orientation;
	Vec3f start;
	Vec3f direction;
	if(!trackingRayToWorld(aim.position, mode.orientation, start, direction)) {
		mode.target = EntityHandle();
		return;
	}
	mode.active = true;
	mode.button.show();
	if(input.getHand(offHand()).isPressed(VRButtonTrigger)) {
		mode.offTriggerUsed = true;
	}
	if(input.getHand(mode.hand).wasPressed(VRButtonTrigger)) {
		mode.button.use();
	}
	if(input.getHand(mode.hand).wasPressed(VRButtonGrip)) {
		mode.gripUsed[mode.hand] = true;
		mode.button.use();
	}
	
	Vec3f end;
	Entity * target = findPointerModeTarget(start, direction, entities.get(mode.target), end);
	EntityHandle handle = target ? target->index() : EntityHandle();
	if(target && handle != mode.target) {
		input.vibrate(mode.hand, 0.2f, 0.02f);
	}
	mode.target = handle;
	
	g_selectBeam.visible = true;
	g_selectBeam.selecting = true;
	g_selectBeam.hit = (target != nullptr);
	g_selectBeam.start = start;
	g_selectBeam.end = end;
}

bool isVRPointerModeActive() {
	return g_pointerMode.active && isVRActive();
}

bool isVRPointerMode(VRHand hand) {
	return isVRPointerModeActive() && g_pointerMode.hand == hand;
}

bool isVRPointerModeGripUsed(VRHand hand) {
	return hand < VRHandCount && g_pointerMode.gripUsed[hand];
}

bool isVRPointerModeSelecting() {
	return isVRPointerModeActive() && !g_vr->isPointingAtUI();
}

VRHand getVRPointerModeHand() {
	return g_pointerMode.hand;
}

Entity * getVRPointerModeTarget() {
	return isVRPointerModeActive() ? entities.get(g_pointerMode.target) : nullptr;
}

float getVRPointerModeReach(const Entity & entity) {
	const float TelekinesisRange = 850.f; // cm
	return (player.m_telekinesis && !(entity.ioflags & IO_NPC)) ? TelekinesisRange : PickRange;
}

bool isVRPrecastRequested() {
	return g_vr && g_vr->isMagicPrecast();
}

bool getVRSpellAim(Anglef & angle) {
	
	if(!isVRActive() || !isVRPlayerView()) {
		return false;
	}

	// Keyboard and mouse: where the head looks, at the crosshair in the center of the view
	if(config.vr.keyboardMouse) {
		Vec3f eyes;
		glm::mat3x3 head;
		if(!getVRHeadPose(eyes, head)) {
			return false;
		}
		angle = unitVectorToAngle(glm::normalize(head * Vec3f(0.f, 0.f, 1.f)));
		return true;
	}

	// Along the pointing ray of the casting (main) hand
	const VRPose & aim = g_vr->getInput().getHand(dominantHand()).aim;
	Vec3f origin;
	Vec3f direction;
	if(!aim.valid || !trackingRayToWorld(aim.position, aim.orientation, origin, direction)
	   || glm::length(Vec2f(direction.x, direction.z)) < 0.01f) {
		return false;
	}
	
	angle = unitVectorToAngle(glm::normalize(direction));
	return true;
}

bool isVRSpellTargetValid() {
	// Like the game's target cursor (SelectSpellTargetCursorRender): NPCs, or items for enchant weapon
	return LOOKING_FOR_SPELL_TARGET && FlyingOverIO
	       && (((LOOKING_FOR_SPELL_TARGET & 1) && (FlyingOverIO->ioflags & IO_NPC))
	           || ((LOOKING_FOR_SPELL_TARGET & 2) && (FlyingOverIO->ioflags & IO_ITEM)));
}

bool endVRLastSpell() {
	
	// Like the game's cancel spell key: the latest spell of the player that lasts
	Spell * last = nullptr;
	for(Spell & spell : spells.byCaster(EntityHandle_Player)) {
		if(spellicons[spell.m_type].m_hasDuration && (!last || last->m_timcreation < spell.m_timcreation)) {
			last = &spell;
		}
	}
	if(!last) {
		return false;
	}
	ARX_SOUND_PlaySFX(g_snd.MAGIC_FIZZLE);
	spells.endSpell(last);
	return true;
}

bool isVRSneaking() {
	return g_sneaking && ARXmenu.mode() == Mode_InGame;
}

bool isVRItemWheelOpen() {
	return g_wheelOpen;
}

namespace {

/*
 * The menus at the hands (the potion wheel at the off hand, the stored spells at the main hand) look the same: round
 * parts of the same size around a center, facing the eyes
 */
const float HandMenuRadius = 3.f; // cm from the center to the middle of a part
const float HandMenuPartRadius = 1.2f; // cm
const float HandMenuOpenAlpha = 0.7f; // The menus while open are 30% transparent
const float HandMenuShownAlpha = 0.3f; // The stored spells shown above the hand otherwise are 70% transparent
float g_handMenuAlpha = HandMenuOpenAlpha; // Of what is being drawn
const Vec3f HandMenuAbove(0.f, 0.05f, 0.f); // m above the controller (tracking space: y up)

struct HandMenuView {
	Vec3f right;
	Vec3f down;
	Vec3f toEye;
};

HandMenuView getHandMenuView() {
	return { Vec3f(g_preparedCamera.m_viewToWorld[0]), Vec3f(g_preparedCamera.m_viewToWorld[1]),
	         -Vec3f(g_preparedCamera.m_viewToWorld[2]) };
}

//! Where a part in a direction (right and up, as seen from the head) is from the center
Vec3f getHandMenuOffset(const HandMenuView & view, Vec2f direction) {
	return (view.right * direction.x - view.down * direction.y) * HandMenuRadius;
}

void drawHandMenuQuad(TextureContainer * texture, const Vec3f & middle, const Vec3f & x, const Vec3f & y,
                      Color color) {
	TexturedVertex quad[4];
	worldToClipSpace(middle - x - y, quad[0]);
	worldToClipSpace(middle + x - y, quad[1]);
	worldToClipSpace(middle - x + y, quad[2]);
	worldToClipSpace(middle + x + y, quad[3]);
	quad[0].uv = Vec2f(0.f, 0.f);
	quad[1].uv = Vec2f(texture->uv.x, 0.f);
	quad[2].uv = Vec2f(0.f, texture->uv.y);
	quad[3].uv = texture->uv;
	color.a = u8(float(color.a) * g_handMenuAlpha);
	quad[0].color = quad[1].color = quad[2].color = quad[3].color = color.toRGBA();
	GRenderer->SetTexture(0, texture);
	EERIEDRAWPRIM(Renderer::TriangleStrip, quad, 4);
	GRenderer->ResetTexture(0);
}

//! A round part with an icon (none for an empty part)
void drawHandMenuPart(const HandMenuView & view, const Vec3f & middle, TextureContainer * icon, Color background,
                      Color iconColor) {
	
	const size_t Segments = 24;
	TexturedVertex fan[Segments + 2];
	worldToClipSpace(middle, fan[0]);
	for(size_t i = 0; i <= Segments; i++) {
		float angle = glm::two_pi<float>() * float(i) / float(Segments);
		Vec3f rim = middle + (view.right * std::cos(angle) + view.down * std::sin(angle)) * HandMenuPartRadius;
		worldToClipSpace(rim, fan[i + 1]);
	}
	background.a = u8(float(background.a) * g_handMenuAlpha);
	for(TexturedVertex & vertex : fan) {
		vertex.color = background.toRGBA();
	}
	GRenderer->ResetTexture(0);
	EERIEDRAWPRIM(Renderer::TriangleFan, fan, Segments + 2);
	
	if(icon) {
		float size = HandMenuPartRadius * 0.68f; // The square icon inside the circle
		drawHandMenuQuad(icon, middle + view.toEye * 0.1f, view.right * size, view.down * size, iconColor);
	}
}

const Color HandMenuBackground(15, 15, 25, 200);
const Color HandMenuPicked(170, 140, 70, 255);
const Color HandMenuCancelPicked(150, 40, 30, 255);

//! The potion wheel at the off hand (see updateItemWheel): the picked part bright, potions not carried empty
void drawItemWheel(const HandMenuView & view) {
	
	Vec3f center;
	if(!g_wheelOpen || !trackingPointToWorld(g_wheelCenter + HandMenuAbove, center)) {
		return;
	}
	g_handMenuAlpha = HandMenuOpenAlpha;
	
	for(size_t i = 0; i < std::size(g_wheelSlots); i++) {
		const ItemWheelSlot & slot = g_wheelSlots[i];
		bool selected = (int(i) == g_wheelSelected);
		bool cancel = slot.className.empty();
		Entity * item = cancel ? nullptr : getInventoryItemWithLowestDurability(slot.className);
		Color background = selected ? (cancel ? HandMenuCancelPicked : HandMenuPicked) : HandMenuBackground;
		TextureContainer * icon = cancel ? cursorCombineTexture(false) : (item ? item->m_icon : nullptr);
		Color iconColor = (cancel && !selected) ? Color(170, 170, 170) : Color::white;
		drawHandMenuPart(view, center + getHandMenuOffset(view, slot.direction), icon, background, iconColor);
	}
}

/*!
 * The stored spells at the main hand: shown above it all the time, and while the fist is made the spell wheel instead,
 * at the same place (see updateSpellWheel): the first up, the second to the left, the third to the right, cancel down
 */
void drawStoredSpells(const HandMenuView & view) {
	
	const VRHandState & hand = g_vr->getInput().getHand(dominantHand());
	if(g_precast.empty() || ARXmenu.mode() != Mode_InGame || (player.Interface & INTER_PLAYERBOOK)
	   || player.lifePool.current <= 0.f || !hand.grip.valid) {
		return;
	}
	Vec3f center;
	Vec3f anchor = (g_spellWheelOpen ? g_spellWheelCenter : hand.grip.position) + HandMenuAbove;
	g_handMenuAlpha = g_spellWheelOpen ? HandMenuOpenAlpha : HandMenuShownAlpha;
	if(!trackingPointToWorld(anchor, center)) {
		return;
	}
	
	for(size_t i = 0; i < std::size(g_spellWheelDirections); i++) {
		const Vec2f & direction = g_spellWheelDirections[i];
		Vec3f middle = center + getHandMenuOffset(view, direction);
		bool selected = g_spellWheelOpen && int(i) == g_spellWheelSelected;
		if(i == SpellWheelCancel) {
			if(g_spellWheelOpen) {
				drawHandMenuPart(view, middle, cursorCombineTexture(false),
				                 selected ? HandMenuCancelPicked : HandMenuBackground,
				                 selected ? Color::white : Color(170, 170, 170));
			}
			continue;
		}
		TextureContainer * icon = nullptr;
		Color iconColor = Color::white;
		if(i < g_precast.size()) {
			icon = spellicons[g_precast[PrecastHandle(i)].typ].tc;
			if(g_precast[PrecastHandle(i)].launch_time > 0) {
				iconColor = Color::gray(0.4f); // Being cast
			}
		}
		drawHandMenuPart(view, middle, icon, selected ? HandMenuPicked : HandMenuBackground, iconColor);
	}
}

/*!
 * Draw a part of the interface copied into a texture (upside down with OpenGL, see VRSystem::isPanelTextureFlipped)
 * in the world, at a pose in the tracking space: with depth testing, so that the hands are in front of it (quad layers
 * cover them)
 */
void drawWorldPanel(Texture * texture, const Vec3f & position, const glm::quat & orientation, const Vec2f & size) {
	
	if(!texture || texture->getStoredSize().x <= 0 || texture->getStoredSize().y <= 0) {
		return;
	}
	
	Vec3f across = orientation * Vec3f(0.5f * size.x, 0.f, 0.f);
	Vec3f up = orientation * Vec3f(0.f, 0.5f * size.y, 0.f);
	Vec3f corners[4];
	const Vec2f sides[4] = { Vec2f(-1.f, 1.f), Vec2f(1.f, 1.f), Vec2f(-1.f, -1.f), Vec2f(1.f, -1.f) };
	for(size_t i = 0; i < 4; i++) {
		if(!trackingPointToWorld(position + across * sides[i].x + up * sides[i].y, corners[i])) {
			return;
		}
	}
	Vec2f uv = Vec2f(texture->getSize()) / Vec2f(texture->getStoredSize());
	float top = g_vr->isPanelTextureFlipped() ? uv.y : 0.f;
	float bottom = uv.y - top;
	const Vec2f uvs[4] = { Vec2f(0.f, top), Vec2f(uv.x, top), Vec2f(0.f, bottom), Vec2f(uv.x, bottom) };
	TexturedVertex quad[4];
	for(size_t i = 0; i < 4; i++) {
		worldToClipSpace(corners[i], quad[i]);
		quad[i].uv = uvs[i];
		quad[i].color = Color::white.toRGBA();
	}
	
	// Premultiplied alpha like the interface
	UseRenderState state(RenderState().depthTest().blend(BlendOne, BlendInvSrcAlpha));
	UseTextureState textureState(TextureStage::FilterLinear, TextureStage::WrapClamp);
	GRenderer->SetTexture(0, texture);
	EERIEDRAWPRIM(Renderer::TriangleStrip, quad, 4);
	GRenderer->ResetTexture(0);
}

/*!
 * The open book held in a hand (see VRSystem::updateBookPanel) is the book interface, a picture of an open book: a
 * leather block under it gives it thickness
 */
void drawBookCover() {
	
	const float Thickness = 0.025f; // m
	
	Vec3f position;
	glm::quat orientation;
	Vec2f size;
	if(!g_vr->getBookPose(position, orientation, size)) {
		return;
	}

	// A note is a sheet: only its picture (seen from both sides, see drawWorldPanel)
	if(g_vr->isNoteInHand()) {
		Vec2f panelSize;
		if(Texture * sheet = g_vr->getBookTexture(panelSize)) {
			GRenderer->setSceneEffectsExcluded(true);
			drawWorldPanel(sheet, position, orientation, panelSize);
			GRenderer->setSceneEffectsExcluded(false);
		}
		return;
	}

	// The corners of the block in the tracking space, then in the world
	Vec3f across = orientation * Vec3f(0.5f * size.x, 0.f, 0.f);
	Vec3f up = orientation * Vec3f(0.f, 0.5f * size.y, 0.f);
	Vec3f normal = orientation * Vec3f(0.f, 0.f, 1.f);
	Vec3f top = position - normal * 0.002f; // Just under the pages
	Vec3f bottom = top - normal * Thickness;
	Vec3f corners[8];
	const Vec3f faces[2] = { top, bottom };
	for(size_t i = 0; i < 8; i++) {
		Vec3f corner = faces[i / 4] + across * ((i & 1) ? 1.f : -1.f) + up * ((i & 2) ? 1.f : -1.f);
		if(!trackingPointToWorld(corner, corners[i])) {
			return;
		}
	}
	
	// The book casts dynamic shadows, like the hand holding it (user): the block, all six faces
	{
		const int sides[6][4] = {
			{ 0, 1, 4, 5 }, { 2, 3, 6, 7 }, { 0, 2, 4, 6 }, { 1, 3, 5, 7 }, { 0, 1, 2, 3 }, { 4, 5, 6, 7 },
		};
		Vec3f triangles[6 * 6];
		size_t count = 0;
		for(const int (&face)[4] : sides) {
			for(int corner : { face[0], face[1], face[2], face[2], face[1], face[3] }) {
				triangles[count++] = corners[corner];
			}
		}
		GRenderer->addShadowCasters(triangles, count);
	}

	static TextureContainer * leather = TextureContainer::Load("graph/obj3d/textures/item_book2");
	// The sides and the face under the pages as two triangles each, from the corners: bit 0 right, bit 1 top, bit 2
	// the back (drawn below)
	const int quads[5][4] = {
		{ 0, 1, 4, 5 }, { 2, 3, 6, 7 }, { 0, 2, 4, 6 }, { 1, 3, 5, 7 }, { 0, 1, 2, 3 },
	};
	UseRenderState state(render3D().cull(false)); // Seen from any side
	GRenderer->SetTexture(0, leather);
	auto drawQuad = [&](const Vec3f (&points)[4], const Vec2f (&uv)[4]) {
		TexturedVertex v[4];
		for(size_t i = 0; i < 4; i++) {
			worldToClipSpace(points[i], v[i]);
			v[i].uv = leather ? uv[i] * leather->uv : uv[i];
			v[i].color = Color::gray(0.7f).toRGBA();
		}
		EERIEDRAWPRIM(Renderer::TriangleStrip, v, 4);
	};
	const Vec2f straight[4] = { Vec2f(0.f, 0.f), Vec2f(1.f, 0.f), Vec2f(0.f, 1.f), Vec2f(1.f, 1.f) };
	for(const int (&quad)[4] : quads) {
		const Vec3f points[4] = { corners[quad[0]], corners[quad[1]], corners[quad[2]], corners[quad[3]] };
		drawQuad(points, straight);
	}
	/*
	 * The back is the cover of a closed book twice (user request), one for each half of the open book, a little wider
	 * so that they overlap in the middle: the texture turned 90° clockwise on the right half (its top along the right
	 * side), the other way on the left half (user request)
	 */
	const float Overlap = 0.05f; // Of the width, past the middle
	const Vec2f turnedRight[4] = { Vec2f(0.f, 1.f), Vec2f(0.f, 0.f), Vec2f(1.f, 1.f), Vec2f(1.f, 0.f) };
	const Vec2f turnedLeft[4] = { Vec2f(1.f, 0.f), Vec2f(1.f, 1.f), Vec2f(0.f, 0.f), Vec2f(0.f, 1.f) };
	auto along = [&](int from, int to, float t) { return corners[from] + (corners[to] - corners[from]) * t; };
	const Vec3f leftHalf[4] = { corners[6], along(6, 7, 0.5f + Overlap), corners[4], along(4, 5, 0.5f + Overlap) };
	Vec3f back = (corners[4] - corners[0]) * 0.02f; // The right half a little further back, not to flicker
	const Vec3f rightHalf[4] = { along(6, 7, 0.5f - Overlap) + back, corners[7] + back,
	                             along(4, 5, 0.5f - Overlap) + back, corners[5] + back };
	drawQuad(leftHalf, turnedLeft);
	drawQuad(rightHalf, turnedRight);
	GRenderer->ResetTexture(0);
	
	/*
	 * The pages: the book of the interface, as it was drawn in the last frame (see VRSystem::updateBookPanel). They are
	 * bright and close to the eyes: with bloom the whole book glowed, and the ambient occlusion and the shadows (taken
	 * from the surface behind it) darkened it under the hand (user)
	 */
	Vec2f panelSize;
	if(Texture * pages = g_vr->getBookTexture(panelSize)) {
		GRenderer->setSceneEffectsExcluded(true);
		drawWorldPanel(pages, position, orientation, panelSize);
		GRenderer->setSceneEffectsExcluded(false);
	}
}

//! The open inventory at the wrist, in the world so that the hands are in front of it (see VRSystem)
void drawInventory() {
	Texture * texture = nullptr;
	Vec3f position;
	glm::quat orientation;
	Vec2f size;
	if(g_vr->getInventoryPanel(texture, position, orientation, size)) {
		drawWorldPanel(texture, position, orientation, size);
	}
}

} // anonymous namespace

void drawVRHandMenus() {
	
	if(!isVRMotionControlled() || !isVRPlayerView()) {
		return;
	}
	
	drawBookCover();
	drawInventory();
	
	HandMenuView view = getHandMenuView();
	UseRenderState state(render3D().depthWrite(false).blend());
	// The icons are transparent too: their texture alpha times the vertex alpha (the default ignores the latter)
	GRenderer->GetTextureStage(0)->setAlphaOp(TextureStage::OpModulate);
	drawItemWheel(view);
	drawStoredSpells(view);
	GRenderer->GetTextureStage(0)->setAlphaOp(TextureStage::OpSelectArg1);
}

void stowVRHeldItems() {
	g_stowWeapon = true; // Next update (see updateVRControls)
	hangVRTorchOnBelt();
}

bool drawVRFullView(TextureContainer * texture, Color color) {

	/*
	 * Screen-space drawing is re-projected into the eyes from a center camera a little behind them: a quad over the
	 * whole screen right in front of that camera ends up behind the eyes. Screen effects (the hit flash, fades, the
	 * paralysis tint, the Night Vision border) are drawn on a quad in front of the eyes instead, with the caller's
	 * render state.
	 */
	if(!isVRActive() || !g_vr->isRenderingStereo()) {
		return false;
	}

	const float Distance = 25.f; // cm in front of the eyes
	Vec3f eyes;
	glm::mat3x3 head;
	Vec3f center, right, down;
	if(texture && getVRHeadPose(eyes, head)) {
		/*
		 * A picture (e.g. a border) covers most of the field of view of the eyes: its edges at the very edge of the view
		 * were barely seen in the headset (user), so it is drawn smaller
		 */
		const float PictureSize = 0.75f; // of the field of view
		float left = 0.f, rightTangent = 0.f, up = 0.f, bottom = 0.f;
		for(size_t eye = 0; eye < VRSystem::EyeCount; eye++) {
			const XrFovf & fov = g_vr->getView(eye).fov;
			left = std::min(left, std::tan(fov.angleLeft));
			rightTangent = std::max(rightTangent, std::tan(fov.angleRight));
			up = std::max(up, std::tan(fov.angleUp));
			bottom = std::min(bottom, std::tan(fov.angleDown));
		}
		Vec3f headRight = head * Vec3f(1.f, 0.f, 0.f);
		Vec3f headDown = head * Vec3f(0.f, 1.f, 0.f);
		center = eyes + head * Vec3f(0.f, 0.f, Distance)
		         + headRight * (Distance * (left + rightTangent) * 0.5f) - headDown * (Distance * (up + bottom) * 0.5f);
		right = headRight * (Distance * (rightTangent - left) * 0.5f * PictureSize);
		down = headDown * (Distance * (up - bottom) * 0.5f * PictureSize);
	} else {
		// A color: larger than the field of view
		const float HalfSize = 100.f; // cm: about 76° around the view direction
		const glm::mat4x4 & viewToWorld = g_preparedCamera.m_viewToWorld;
		Vec3f position(viewToWorld[3]);
		right = glm::normalize(Vec3f(viewToWorld[0])) * HalfSize;
		down = glm::normalize(Vec3f(viewToWorld[1])) * HalfSize;
		center = position + glm::normalize(Vec3f(viewToWorld[2])) * Distance;
		texture = nullptr;
	}

	Vec2f uv = texture ? texture->uv : Vec2f(0.f);
	TexturedVertex quad[4];
	worldToClipSpace(center - right - down, quad[0]);
	worldToClipSpace(center + right - down, quad[1]);
	worldToClipSpace(center - right + down, quad[2]);
	worldToClipSpace(center + right + down, quad[3]);
	quad[0].uv = Vec2f(0.f, 0.f);
	quad[1].uv = Vec2f(uv.x, 0.f);
	quad[2].uv = Vec2f(0.f, uv.y);
	quad[3].uv = uv;
	for(TexturedVertex & vertex : quad) {
		vertex.color = color.toRGBA();
	}
	GRenderer->SetTexture(0, texture);
	EERIEDRAWPRIM(Renderer::TriangleStrip, quad, 4);
	return true;
}

void drawVRVignette() {

	if(g_vignette <= 0.f || config.vr.vignette <= 0 || !isVRActive() || !g_vr->isRenderingStereo()) {
		return;
	}

	Vec3f eyes;
	glm::mat3x3 head;
	if(!getVRHeadPose(eyes, head)) {
		return;
	}

	/*
	 * A ring around the view direction on a plane in front of the eyes: clear inside, a gradient to black, then black
	 * out to the side. While closing it moves in from outside the field of view to the clear radius of the setting.
	 */
	struct Angles { float clear; float black; };
	const Angles Open = { 70.f, 85.f };
	const Angles Closed[] = { { 40.f, 55.f }, { 32.f, 48.f }, { 24.f, 40.f } }; // Low, medium, high
	const Angles & closed = Closed[std::clamp(config.vr.vignette, 1, 3) - 1];
	float t = glm::smoothstep(0.f, 1.f, g_vignette);
	float clear = glm::radians(glm::mix(Open.clear, closed.clear, t));
	float black = glm::radians(glm::mix(Open.black, closed.black, t));
	const float Outside = glm::radians(88.f);

	const float Distance = 50.f; // cm in front of the eyes
	Vec3f forward = head * Vec3f(0.f, 0.f, 1.f);
	Vec3f right = head * Vec3f(1.f, 0.f, 0.f);
	Vec3f up = head * Vec3f(0.f, 1.f, 0.f);
	Vec3f center = eyes + forward * Distance;

	constexpr size_t Segments = 48;
	auto drawRing = [&](float innerAngle, float outerAngle, float innerAlpha, float outerAlpha) {
		float inner = Distance * std::tan(innerAngle);
		float outer = Distance * std::tan(outerAngle);
		ColorRGBA innerColor = Color(0, 0, 0, u8(innerAlpha * 255.f)).toRGBA();
		ColorRGBA outerColor = Color(0, 0, 0, u8(outerAlpha * 255.f)).toRGBA();
		TexturedVertex strip[(Segments + 1) * 2];
		for(size_t i = 0; i <= Segments; i++) {
			float angle = float(i) / float(Segments) * glm::two_pi<float>();
			Vec3f direction = right * std::cos(angle) + up * std::sin(angle);
			worldToClipSpace(center + direction * inner, strip[i * 2]);
			worldToClipSpace(center + direction * outer, strip[i * 2 + 1]);
			strip[i * 2].color = innerColor;
			strip[i * 2 + 1].color = outerColor;
			strip[i * 2].uv = strip[i * 2 + 1].uv = Vec2f(0.f);
		}
		EERIEDRAWPRIM(Renderer::TriangleStrip, strip, std::size(strip));
	};

	UseRenderState state(render2D());
	GRenderer->ResetTexture(0);
	drawRing(clear, black, 0.f, 1.f);
	drawRing(black, Outside, 1.f, 1.f);

}
