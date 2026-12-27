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

#ifndef ARX_VR_VRCONTROLS_H
#define ARX_VR_VRCONTROLS_H

#include "graphics/Color.h"
#include "math/Types.h"
#include "vr/VRInput.h"

/*!
 * Gameplay controls from the VR controllers
 *
 * Angles use the Arx yaw convention: degrees, positive turns left.
 */

//! \return true while a VR session is active
[[nodiscard]] bool isVRActive();

/*!
 * \return true while a VR session is active and the game is played with the controllers, false with the keyboard and
 * the mouse (config.vr.keyboardMouse): then the headset only looks around and everything else works like without VR
 */
[[nodiscard]] bool isVRMotionControlled();

//! \return true while a VR session is active and the game is played with the keyboard and the mouse
[[nodiscard]] bool isVRKeyboardMouse();

/*!
 * \return true while the game is played with the keyboard and the mouse and the headset does not move the view: the
 * mouse turns and tilts it like without VR, the headset only shows it (config.vr.fullMouse)
 */
[[nodiscard]] bool isVRFullMouse();

/*!
 * Map controller buttons to game actions and collect turning input
 *
 * Called once per VR frame after the controllers have been read.
 */
void updateVRControls();

/*!
 * Analog movement from the thumbstick of the off hand
 *
 * \param stick Movement in the controller frame: x right, y forward, length at most 1
 * \param yaw   World yaw of "forward": where the head (or the off hand) points
 *
 * \return true if the stick is outside the dead zone
 */
bool getVRLocomotion(Vec2f & stick, float & yaw);

//! \return the body rotation requested since the last call
float takeVRTurn();

//! Set by the VR camera: the world yaw of the head
void setVRHeadYaw(float yaw);

//! Move the player by the physical (room-scale) head movement, with collision - after the normal movement
void applyVRRoomScale();

//! \return true if a 2D interface (menu, inventory, book, note) is open and the laser should point at it
[[nodiscard]] bool isVRInterfaceOpen();

//! \return true if a weapon is equipped and the hand is at its sheath (on the back, over the hand's shoulder)
[[nodiscard]] bool isVRHandAtSheath(VRHand hand);

//! The hand that drew the weapon, which holds it while it is drawn (the main hand by default)
[[nodiscard]] VRHand getVRWeaponHand();

//! \return true if the grip of a hand holds the drawn weapon (without the auto-hold setting): it does nothing else then
[[nodiscard]] bool isVRWeaponHeldWithGrip(VRHand hand);

//! \return true while a hand makes a fist, grip and trigger held together: it punches (see VRCombat). Not if the grip
//! holds the weapon (see isVRWeaponHeldWithGrip).
[[nodiscard]] bool isVRFist(VRHand hand);

/*!
 * Point into the game world with a controller
 *
 * \param aim   Controller aim pose in the tracking space
 * \param mouse Cursor position that makes the game pick what the controller points at
 *
 * \return false if the controller does not point at anything visible
 */
bool getVRWorldPointer(const struct VRPose & aim, Vec2s & mouse);

//! Hide the laser beam (called at the start of each VR frame)
void clearVRPointerBeam();

//! Show the laser beam from the controller to a point on the virtual screen (tracking space)
void setVRPointerBeamToUI(const Vec3f & start, const Vec3f & end);

//! Draw the laser beam into the 3D scene (only while it points at the virtual screen)
void drawVRPointerBeam();

//! \return the interactive object a controller points at (with aim assist), or nullptr; optionally shows the debug ray
class Entity * getVRPointedEntity(const struct VRPose & aim, bool debugRay);

/*!
 * The pointer mode: while the inventory button (X) is held, a beam from the main hand (the off hand while the main hand
 * holds a weapon or an object) shows exactly what it points at. The trigger takes an item or activates anything else
 * (doors, levers, containers, talking), the grip does the same and grabs items when held, as without the mode. A short
 * press still opens the inventory.
 *
 * Without the mode the hands point with an invisible ray and a wide aim assist, which is hard to use when several
 * objects are close to each other (user).
 *
 * Called once per VR frame from VRSystem::updatePointer.
 *
 * \param inGame The game world is shown
 * \param onUI   The main hand points at an interface panel
 */
void updateVRPointerMode(bool inGame, bool onUI);

//! \return true while the beam of the pointer mode is shown
[[nodiscard]] bool isVRPointerModeActive();

//! \return true while the beam of the pointer mode is shown at this hand
[[nodiscard]] bool isVRPointerMode(VRHand hand);

//! \return true if the grip of this hand was pressed to select with the beam, until it is released
[[nodiscard]] bool isVRPointerModeGripUsed(VRHand hand);

/*!
 * \return true while the object under the cursor (FlyingOverIO) is what the beam of the pointer mode selects: it is
 *         shown and the main hand does not point at an interface panel
 */
[[nodiscard]] bool isVRPointerModeSelecting();

//! \return the hand the pointer mode uses, only valid while it is active
[[nodiscard]] VRHand getVRPointerModeHand();

//! \return the object selected with the pointer mode, nullptr if there is none or the mode is not active
[[nodiscard]] class Entity * getVRPointerModeTarget();

/*!
 * \return how far from the player the pointer mode selects an object in cm, like the game's clicks (see InterClick):
 *         further with the Telekinesis spell, but not for characters
 */
[[nodiscard]] float getVRPointerModeReach(const class Entity & entity);

//! The spell drawn is stored instead of cast (the grip held in the magic mode): \ref g_precastSpellHook
bool isVRPrecastRequested();

/*!
 * Spells of the player fly along the main hand's pointing ray, not the view: g_playerSpellAimHook. With the keyboard
 * and the mouse where the head looks (the crosshair), so do the arrows (see the bow in Core.cpp).
 */
bool getVRSpellAim(Anglef & angle);

//! \return true while the game waits for the target of a spell and the pointer is on a valid one
[[nodiscard]] bool isVRSpellTargetValid();

//! End the player's latest spell that lasts (night vision, armor...), like the game's cancel spell key
bool endVRLastSpell();

//! \return true while sneaking is toggled on (off stick click): moving slowly and quietly, like the stealth key
[[nodiscard]] bool isVRSneaking();

//! \return true while the potion wheel is open (the off trigger alone, in the world)
[[nodiscard]] bool isVRItemWheelOpen();

//! Draw the menus at the hands in the world: the potion wheel, the stored spells and the cover of the book in a hand
//! (during the stereo render)
void drawVRHandMenus();

//! Put the drawn weapon away and hang the lit torch on the belt, freeing both hands (when the book opens)
void stowVRHeldItems();

//! Forget all entities the VR controls refer to and leave VR-only modes when the level is cleared (loading a save,
//! changing level)
void resetVRLevelState();

/*!
 * The weapon was drawn when the game was saved or the level changed: the game puts it on the back when loading, in VR
 * it is drawn into the hand again (user request)
 */
void requestVRWeaponDraw();

/*!
 * Opening an inventory leaves the combat mode, which puts the weapon on the back: in VR it stays in the hand instead
 * (user request) and the combat mode comes back when the inventories are closed
 *
 * \return false if not in VR or there is no drawn weapon: leave the combat mode normally
 */
bool suspendVRCombatMode();

/*!
 * Leave the combat mode to cast a spell with the weapon kept in the hand, as the game shows it
 *
 * \return false if not in VR or not in the combat mode: leave it normally
 */
bool leaveVRCombatModeForMagic();

//! \return true while casting with a weapon kept in the other hand: it still strikes (see VRCombat)
[[nodiscard]] bool isVRWeaponKeptForMagic();

//! The weapon kept in the hand for an inventory, or to draw again after loading - once per game frame
void updateVRWeaponState();

//! Draw a screen effect (hit flash, fade, Night Vision border...) over the whole view in both eyes:
//! \ref g_fullScreenHook
bool drawVRFullView(class TextureContainer * texture, Color color);

//! Comfort vignette: darken the edges of the view while moving artificially, see config.vr.vignette (during the stereo
//! render)
void drawVRVignette();

#endif // ARX_VR_VRCONTROLS_H
