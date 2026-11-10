/*
 * Copyright 2014-2022 Arx Libertatis Team (see the AUTHORS file)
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

#ifndef ARX_GAME_NPC_DISMEMBERMENT_H
#define ARX_GAME_NPC_DISMEMBERMENT_H

#include "math/Types.h"
#include "graphics/BaseGraphicsTypes.h"

class Entity;
struct EERIE_3DOBJ;

MaterialId getGoreMaterial(const EERIE_3DOBJ & object);

void ARX_NPC_RestoreCuts();

/*!
 * \brief Attempt to cut something on NPC
 *
 * \param source      Who hit it: with limb slicing ([misc] limb_slicing) a part cut off by an edged weapon (sword,
 *                    axe, dagger) is sliced off and stays as a loose object that can be picked up, blunt weapons
 *                    and other hits smash it (it bursts into blood)
 * \param killingBlow The hit kills the NPC (brutal mode: a limb cut off by the player then slows the time down)
 */
void ARX_NPC_TryToCutSomething(Entity * target, const Vec3f * pos, const Entity * source = nullptr,
                               bool killingBlow = false);

/*!
 * The player is punching (VR: with the fist or an object held in the hand) while this is set: the punch smashes limbs
 * like a blunt weapon, also without a weapon equipped, and never slices (not even with a sword in its sheath)
 */
extern bool g_playerPunching;

/*!
 * VR: while the hit of a sword is dealt, the angle of its cut to the horizontal in degrees (the movement of the blade
 * across itself where it touched the body), else negative. Only a cut across a part severs it: the head, the torso and
 * the legs need a horizontal cut (up to 35 degrees), the arms a vertical one (from 45 degrees).
 */
extern float g_strikePitch;

/*!
 * VR: while the hit of a sword is dealt, the direction of its cut in the world (the movement of the blade across itself
 * where it touched the body, normalized), else zero. A body lying dead is cut across its own limbs instead of the
 * horizontal (see g_strikePitch).
 */
extern Vec3f g_strikeMotion;

/*!
 * Brutal mode ([misc] brutal_mode): the slow motion after a limb was cut off in a kill and the blood pouring from the
 * wounds, once per frame
 */
void ARX_NPC_UpdateBrutalEffects();

#endif // ARX_GAME_NPC_DISMEMBERMENT_H
