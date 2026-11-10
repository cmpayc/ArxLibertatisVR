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

#include "game/npc/Dismemberment.h"

#include <deque>
#include <string_view>
#include <boost/algorithm/string.hpp>

#include "core/Config.h"
#include "core/GameTime.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/Item.h"
#include "game/NPC.h"
#include "game/Player.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/data/MeshManipulation.h"
#include "graphics/effects/Decal.h"
#include "graphics/particle/ParticleEffects.h"

#include "physics/CollisionShapes.h"
#include "physics/ItemPhysics.h"
#include "physics/Physics.h"
#include "physics/Ragdoll.h"

#include "scene/GameSound.h"

#include "util/HandleContainer.h"
#include "util/Range.h"


static bool isNearSelection(const EERIE_3DOBJ & object, VertexId vertex, VertexSelectionId selection) {
	
	for(VertexId selected : object.selections[selection].selected) {
		if(glm::distance(object.vertexlist[selected].v, object.vertexlist[vertex].v) < 8.f) {
			return true;
		}
	}
	
	return false;
}

MaterialId getGoreMaterial(const EERIE_3DOBJ & object) {
	
	for(MaterialId material : object.materials.handles()) {
		if(object.materials[material] &&
		   boost::contains(object.materials[material]->m_texName.string(), "gore")) {
			return material;
		}
	}
	
	return { };
}

//! Sliced off body parts lying around, oldest first: only so many stay (see ARX_NPC_SpawnMember)
static std::deque<EntityHandle> g_severedParts;
static const size_t MaxSeveredParts = 24;

static bool isSeveredPart(const Entity & entity) {
	return (entity.ioflags & IO_ITEM) && (entity.ioflags & IO_NOSAVE) && (entity.ioflags & IO_MOVABLE)
	       && !(entity.gameFlags & GFLAG_GOREEXPLODE) && !entity.script.valid && entity.obj;
}

static void keepSeveredPart(Entity & part) {

	while(g_severedParts.size() >= MaxSeveredParts) {
		Entity * oldest = entities.get(g_severedParts.front());
		g_severedParts.pop_front();
		if(oldest && isSeveredPart(*oldest)) {
			oldest->destroyOne();
		}
	}

	g_severedParts.push_back(part.index());
}

/*!
 * Does a hit of this source slice (an edged weapon: sword, axe, dagger) rather than smash?
 *
 * Only with limb slicing ([misc] limb_slicing): the sliced off part stays as a loose object.
 */
bool g_playerPunching = false;

static bool isSlicing(const Entity * source) {
	
	if(!source || !config.misc.physics || !config.misc.limbSlicing) {
		return false;
	}
	
	if(source == entities.player() && g_playerPunching) {
		return false; // Fists are blunt
	}

	const Entity * weapon = nullptr;
	if(source == entities.player()) {
		weapon = entities.get(player.equiped[EQUIP_SLOT_WEAPON]);
	} else if((source->ioflags & IO_NPC) && source->_npcdata) {
		weapon = source->_npcdata->weapon;
	}
	if(!weapon) {
		return false;
	}

	std::string_view material = weapon->weaponmaterial;
	return material == "sword" || material == "axe" || material == "dagger";
}

/*!
 * \brief Spawns a body part from NPC
 *
 * \param sliced The part stays as a loose object (it can be picked up and pushed, like a stool), else it flies off
 *               turning and bursts into blood after a moment
 * \param hit    Where the NPC was hit (the part flies away from it)
 */
static Entity * ARX_NPC_SpawnMember(Entity * ioo, VertexSelectionId num, bool sliced, const Vec3f & hit) {
	
	if(!ioo) {
		return nullptr;
	}
	
	EERIE_3DOBJ * from = ioo->obj;
	if(!from || !num) {
		return nullptr;
	}
	
	EERIE_3DOBJ * nouvo = new EERIE_3DOBJ;
	if(!nouvo) {
		return nullptr;
	}
	
	MaterialId gore = getGoreMaterial(*from);
	
	size_t nvertex = from->selections[num].selected.size();
	arx_assume(nvertex > 0);
	for(EERIE_FACE & face : from->facelist) {
		if(face.material == gore &&
		   (isNearSelection(*from, face.vid[0], num) ||
		    isNearSelection(*from, face.vid[1], num) ||
		    isNearSelection(*from, face.vid[2], num))) {
			nvertex += 3;
		}
	}
	
	nouvo->vertexlist.resize(nvertex);
	nouvo->vertexWorldPositions.resize(nvertex);
	nouvo->vertexClipPositions.resize(nvertex);
	nouvo->vertexColors.resize(nvertex);
	
	VertexId inpos = VertexId(0);
	
	util::HandleVector<VertexId, VertexId> equival(from->vertexlist.size());
	
	const EERIE_SELECTIONS & cutSelection = from->selections[num];
	
	arx_assert(0 < cutSelection.selected.size());
	
	for(size_t k : util::indices(cutSelection.selected)) {
		inpos = cutSelection.selected[k];
		VertexId outpos = VertexId(k);
		equival[inpos] = outpos;
		nouvo->vertexlist[outpos] = from->vertexlist[inpos];
		nouvo->vertexlist[outpos].v = from->vertexWorldPositions[inpos].v;
		nouvo->vertexlist[outpos].v -= ioo->pos;
		nouvo->vertexWorldPositions[outpos] = nouvo->vertexlist[outpos];
	}
	
	size_t count = cutSelection.selected.size();
	for(const EERIE_FACE & face : from->facelist) {
		if(face.material == gore &&
		   (isNearSelection(*from, face.vid[0], num) ||
		    isNearSelection(*from, face.vid[1], num) ||
		    isNearSelection(*from, face.vid[2], num))) {
			
			for(VertexId vertex : face.vid) {
				if(count < nouvo->vertexlist.size()) {
					VertexId outpos = VertexId(count);
					nouvo->vertexlist[outpos] = from->vertexlist[vertex];
					nouvo->vertexlist[outpos].v = from->vertexWorldPositions[vertex].v - ioo->pos;
					nouvo->vertexWorldPositions[outpos] = nouvo->vertexlist[outpos];
					equival[vertex] = outpos;
				} else {
					equival[vertex] = { };
				}
				count++;
			}
			
		}
	}
	
	arx_assume(!nouvo->vertexlist.empty());
	nouvo->origin = { };
	float min = 0.f;
	for(VertexId vertex : nouvo->vertexlist.handles()) {
		if(!nouvo->origin || nouvo->vertexlist[vertex].v.y > min) {
			min = nouvo->vertexlist[vertex].v.y;
			nouvo->origin = vertex;
			arx_assume(nouvo->origin);
		}
	}
	
	Vec3f point0 = nouvo->vertexlist[nouvo->origin].v;
	for(EERIE_VERTEX & vertex : nouvo->vertexlist) {
		vertex.v -= point0;
	}
	
	nouvo->pbox = nullptr;
	
	size_t nfaces = 0;
	for(const EERIE_FACE & face : from->facelist) {
		if(equival[face.vid[0]] && equival[face.vid[1]] && equival[face.vid[2]]) {
			nfaces++;
		}
	}
	
	if(nfaces) {
		
		nouvo->facelist.reserve(nfaces);
		for(const EERIE_FACE & face : from->facelist) {
			if(equival[face.vid[0]] && equival[face.vid[1]] && equival[face.vid[2]]) {
				EERIE_FACE newface = face;
				newface.vid[0] = equival[face.vid[0]];
				newface.vid[1] = equival[face.vid[1]];
				newface.vid[2] = equival[face.vid[2]];
				nouvo->facelist.push_back(newface);
			}
		}
		
		for(EERIE_FACE & face : nouvo->facelist) {
			face.facetype &= ~POLY_HIDE;
			if(face.material == gore) {
				face.facetype |= POLY_DOUBLESIDED;
			}
		}
		
	}
	
	nouvo->materials = from->materials;
	
	nouvo->linked.clear();
	nouvo->originalMaterials.clear();
	
	Entity * io = new Entity("noname", EntityInstance(0));
	
	io->_itemdata = new IO_ITEMDATA();
	
	io->ioflags = IO_ITEM | IO_NOSAVE | IO_MOVABLE; // Movable: picked up like a stool, not into the inventory
	io->script.valid = false;
	io->script.data.clear();
	io->gameFlags |= GFLAG_NO_PHYS_IO_COL;
	
	EERIE_COLLISION_Cylinder_Create(io);
	EERIE_PHYSICS_BOX_Create(nouvo);
	if(!nouvo->pbox) {
		delete nouvo;
		return nullptr;
	}
	
	io->infracolor = Color3f::blue * 0.8f;
	io->collision = COLLIDE_WITH_PLAYER;
	io->m_icon = nullptr;
	io->scriptload = 1;
	io->obj = nouvo;
	io->lastpos = io->initpos = io->pos = from->vertexWorldPositions[inpos].v;
	io->angle = ioo->angle;
	
	io->gameFlags = ioo->gameFlags;
	io->halo = ioo->halo;
	
	if(sliced) {
		/*
		 * Exactly where it was on the body (its vertices are in world orientation, relative to its lowest point): it
		 * falls off the body instead of appearing turned somewhere
		 */
		io->pos = ioo->pos + point0;
		io->lastpos = io->initpos = io->pos;
		io->angle = Anglef(0.f, 270.f, 0.f); // No rotation, see physics::detail::modelRotation
		io->gameFlags = (ioo->gameFlags & ~(GFLAG_GOREEXPLODE | GFLAG_NOGORE)) | GFLAG_INTERACTIVITY;
		io->rubber = 0.6f;
		io->no_collide = ioo->index();
		io->animBlend.lastanimtime = g_gameTime.now();
		io->soundtime = 0;
		io->soundcount = 0;

		// Away from the blade and up a little, so that it does not stay in the corpse
		Vec3f center(0.f);
		for(const EERIE_VERTEX & vertex : nouvo->vertexlist) {
			center += vertex.v;
		}
		center = io->pos + center / float(nouvo->vertexlist.size());
		Vec3f away = center - hit;
		away.y = 0.f;
		away = (glm::length(away) > 1.f) ? glm::normalize(away) : Vec3f(0.f);
		Vec3f velocity = away * Random::getf(100.f, 180.f) + Vec3f(0.f, -Random::getf(80.f, 140.f), 0.f);
		if(!physics::launchItem(*io, velocity)) {
			EERIE_PHYSICS_BOX_Launch(io->obj, io->pos, io->angle, glm::normalize(velocity));
		}

		ARX_PARTICLES_Spawn_Splat(center, 20.f, ioo->_npcdata->blood_color);
		keepSeveredPart(*io);
		return io;
	}

	io->angle.setPitch(Random::getf(340.f, 380.f));
	io->angle.setYaw(Random::getf(0.f, 360.f));
	io->angle.setRoll(0);
	io->obj->pbox->active = 1;
	io->obj->pbox->stopcount = 0;
	
	Vec3f vector(-std::sin(glm::radians(io->angle.getYaw())),
	             std::sin(glm::radians(io->angle.getPitch())) * 2.f,
	             std::cos(glm::radians(io->angle.getYaw())));
	vector = glm::normalize(vector);
	io->rubber = 0.6f;
	
	io->no_collide = ioo->index();
	
	io->gameFlags |= GFLAG_GOREEXPLODE;
	io->animBlend.lastanimtime = g_gameTime.now();
	io->soundtime = 0;
	io->soundcount = 0;
	
	EERIE_PHYSICS_BOX_Launch(io->obj, io->pos, io->angle, vector);

	return io;
}

/*
 * Brutal mode ([misc] brutal_mode), just for fun: a limb cut off (sliced or smashed) by the player in a kill slows the
 * time down for a moment, like in Dark Messiah, with much more blood: a burst where it was cut, pools on the floor,
 * and blood pouring from the wound and from the sliced off part for a while.
 */
namespace {

const float BrutalTimeSpeed = 0.3f;              // Of the normal game speed
const PlatformDuration BrutalSlowMotion = 2s;    // Real time
const GameDuration BrutalBleeding = 3s;          // Game time: slowed down with the rest
const GameDuration BrutalBleedInterval = 110ms;  // Pulses of the wound, every third stronger (a heartbeat)

//! How much the game speed was lowered (given back at the end, also when the Slow Time spell changed it meanwhile)
float g_brutalSlowdown = 0.f;
PlatformInstant g_brutalSlowMotionEnd;

//! Blood pouring from a wound (on the NPC) or from a sliced off part
struct Bleeding {
	EntityHandle entity;
	VertexId vertex; //!< Where on the NPC, none for a part (from its center)
	Color color;
	GameInstant end;
	GameInstant next;
	int pulse = 0;
};
std::vector<Bleeding> g_bleedings;

//! Out of the body through a wound, and up a little
Vec3f getWoundDirection(const Entity & npc, const Vec3f & wound) {
	Vec3f center = npc.pos + Vec3f(0.f, -90.f, 0.f);
	Vec3f out = wound - center;
	out = (glm::length(out) > 1.f) ? glm::normalize(out) : Vec3f(0.f);
	return glm::normalize(out + Vec3f(0.f, -0.6f, 0.f)); // Y points down
}

//! Blood is dark: the color of the NPC blood (bright red for most) as a liquid, not lit
Color3f getLiquidBlood(Color color) {
	return Color3f(color) * Color3f(0.3f, 0.12f, 0.12f) + Color3f(0.02f, 0.f, 0.f);
}

void startBrutalSlowMotion() {
	if(g_brutalSlowdown <= 0.f) {
		float speed = g_gameTime.speed();
		g_brutalSlowdown = std::max(speed - BrutalTimeSpeed, 0.f);
		g_gameTime.setSpeed(speed - g_brutalSlowdown);
	}
	g_brutalSlowMotionEnd = g_platformTime.frameStart() + BrutalSlowMotion;
}

void brutalBlood(Entity & npc, VertexSelectionId selection, Entity * part, const Vec3f & hit) {

	Color color = npc._npcdata->blood_color;
	Vec3f wound = npc.obj->vertexWorldPositions[npc.obj->selections[selection].selected[0]].v;

	// A burst where it was cut: out of the body and up, following the blade
	Vec3f out = getWoundDirection(npc, wound);
	Color3f liquid = getLiquidBlood(color);
	ARX_PARTICLES_SpawnLiquidJet(wound, out, 0.35f, 70, Vec2f(1.5f, 4.f), liquid, 300ms);
	ARX_PARTICLES_SpawnLiquidJet(hit, glm::normalize(hit - npc.pos + Vec3f(0.f, -60.f, 0.f)), 0.6f, 25,
	                             Vec2f(1.f, 3.f), liquid, 100ms);

	// Pools on the floor around the body
	for(int i = 0; i < 6; i++) {
		Sphere splat;
		splat.origin = npc.pos + Vec3f(Random::getf(-60.f, 60.f), -10.f, Random::getf(-60.f, 60.f));
		splat.radius = Random::getf(25.f, 60.f);
		PolyBoomAddSplat(splat, Color3f(color), 1);
	}

	// Pouring from the wound and from the part
	GameInstant now = g_gameTime.now();
	g_bleedings.push_back({ npc.index(), npc.obj->selections[selection].selected[0], color, now + BrutalBleeding, now });
	if(part && part->obj && !(part->gameFlags & GFLAG_GOREEXPLODE)) {
		g_bleedings.push_back({ part->index(), VertexId(), color, now + BrutalBleeding / 2, now });
	}
}

} // anonymous namespace

void ARX_NPC_UpdateBrutalEffects() {

	if(g_brutalSlowdown > 0.f && (g_platformTime.frameStart() >= g_brutalSlowMotionEnd || !config.misc.physics
	                              || !config.misc.brutalMode)) {
		g_gameTime.setSpeed(std::min(g_gameTime.speed() + g_brutalSlowdown, 1.f));
		g_brutalSlowdown = 0.f;
	}

	GameInstant now = g_gameTime.now();
	for(auto it = g_bleedings.begin(); it != g_bleedings.end();) {
		Entity * entity = entities.get(it->entity);
		if(!entity || !entity->obj || now >= it->end) {
			it = g_bleedings.erase(it);
			continue;
		}
		if(now >= it->next) {
			it->next = now + BrutalBleedInterval;
			// Weaker towards the end
			float left = std::chrono::duration<float>(it->end - now).count();
			float strength = glm::clamp(left / std::chrono::duration<float>(BrutalBleeding).count(), 0.2f, 1.f);
			bool beat = (it->pulse++ % 3) == 0;
			Color3f liquid = getLiquidBlood(it->color);
			if(it->vertex && size_t(it->vertex) < entity->obj->vertexWorldPositions.size()) {
				// Spurting out of the wound with the heart beat
				Vec3f wound = entity->obj->vertexWorldPositions[it->vertex].v;
				size_t count = size_t((beat ? 22.f : 6.f) * strength) + 1;
				Vec2f speed = beat ? Vec2f(1.5f, 3.f) * strength : Vec2f(0.4f, 1.2f);
				ARX_PARTICLES_SpawnLiquidJet(wound, getWoundDirection(*entity, wound), beat ? 0.2f : 0.5f, count,
				                             speed, liquid, 110ms);
			} else {
				// Dripping from the sliced off part (its world vertices are only set when it is drawn)
				ARX_PARTICLES_SpawnLiquidJet(entity->pos + Vec3f(0.f, -5.f, 0.f), Vec3f(0.f, 1.f, 0.f), 0.8f, 3,
				                             Vec2f(0.1f, 0.6f), liquid, 110ms);
			}
		}
		++it;
	}

}



float g_strikePitch = -1.f;
Vec3f g_strikeMotion(0.f);

//! The bone of the model with this name, if any
static VertexGroupId findBone(const EERIE_3DOBJ & object, std::string_view name) {
	for(VertexGroupId group : object.grouplist.handles()) {
		if(object.grouplist[group].name == name) {
			return group;
		}
	}
	return { };
}

/*!
 * The direction of the bone a part comes off at (cut_head: the neck, cut_rarm: the forearm, cut_lleg: the shin, ...),
 * in the world as the body lies now, zero if the model has no such bones
 */
static Vec3f getPartAxis(const EERIE_3DOBJ & object, std::string_view part) {

	std::string_view from;
	std::string_view to;
	if(part == "cut_head") {
		from = "neck";
		to = "head";
	} else if(part == "cut_torso") {
		from = "all";
		to = "neck";
	} else if(part == "cut_rarm") {
		from = "right_elbow";
		to = "right_wrist";
	} else if(part == "cut_larm") {
		from = "left_elbow";
		to = "left_wrist";
	} else if(part == "cut_rleg") {
		from = "right_knee";
		to = "right_ankle";
	} else if(part == "cut_lleg") {
		from = "left_knee";
		to = "left_ankle";
	} else {
		return Vec3f(0.f);
	}
	
	VertexGroupId start = findBone(object, from);
	VertexGroupId end = findBone(object, to);
	if(!start || !end) {
		return Vec3f(0.f);
	}
	Vec3f axis = object.vertexWorldPositions[object.grouplist[end].origin].v
	             - object.vertexWorldPositions[object.grouplist[start].origin].v;
	return (glm::length(axis) > 1.f) ? glm::normalize(axis) : Vec3f(0.f);
}

/*!
 * Can the strike sever this part (cut_head, cut_torso, ...): a VR sword only severs what it cuts across, the head, the
 * torso and the legs with a horizontal cut, the arms with a vertical one (see g_strikePitch). Other hits can sever all.
 *
 * A body lying dead (not the blow that kills, which hits the NPC still standing) is cut across the bone of the part
 * itself: lying on the ground the neck and the legs are horizontal, a cut across them comes from above (user: the
 * direction rules did not work on dead NPCs). The arms too: they lie in any direction.
 */
static bool canSever(const Entity & target, std::string_view part, bool killingBlow) {

	const float Margin = 35.f;      // degrees: the head, the torso and the legs (swings felt flat measured 31)
	const float ArmMinPitch = 45.f; // degrees: more vertical than horizontal (64 degree cuts did not count with 65)
	
	if(g_strikePitch < 0.f) {
		return true;
	}
	
	bool dead = (target.ioflags & IO_NPC) && target._npcdata->lifePool.current <= 0.f && !killingBlow;
	if(dead && g_strikeMotion != Vec3f(0.f)) {
		Vec3f axis = getPartAxis(*target.obj, part);
		if(axis != Vec3f(0.f)) {
			// Across the bone: at most Margin degrees from the plane perpendicular to it
			float along = glm::degrees(std::asin(glm::clamp(std::abs(glm::dot(g_strikeMotion, axis)), 0.f, 1.f)));
			return along <= Margin;
		}
	}
	
	if(part == "cut_larm" || part == "cut_rarm") {
		return g_strikePitch >= ArmMinPitch;
	}
	
	return g_strikePitch <= Margin;
}

//! The bone of the upper arm or the thigh above the part that comes off (cut_rarm, cut_lleg, ...), if any
static VertexGroupId getUpperLimb(const EERIE_3DOBJ & object, std::string_view part) {

	std::string_view bone;
	if(part == "cut_rarm") {
		bone = "right_arm";
	} else if(part == "cut_larm") {
		bone = "left_arm";
	} else if(part == "cut_rleg") {
		bone = "right_hip";
	} else if(part == "cut_lleg") {
		bone = "left_hip";
	} else {
		return { };
	}
	
	return findBone(object, bone);
}

static DismembermentFlags GetCutFlag(std::string_view str) {
	
	if(str == "cut_head") {
		return FLAG_CUT_HEAD;
	}
	if(str == "cut_torso") {
		return FLAG_CUT_TORSO;
	}
	if(str == "cut_larm") {
		return FLAG_CUT_LARM;
	}
	if(str == "cut_rarm") {
		return FLAG_CUT_RARM; // The original returned FLAG_CUT_HEAD: the right arm could never be cut
	}
	if(str == "cut_lleg") {
		return FLAG_CUT_LLEG;
	}
	if(str == "cut_rleg") {
		return FLAG_CUT_RLEG;
	}
	
	return { };
}

static VertexSelectionId GetCutSelection(Entity * io, DismembermentFlag flag) {
	
	if(!io || !(io->ioflags & IO_NPC) || flag == 0) {
		return { };
	}
	
	std::string_view tx;
	if(flag == FLAG_CUT_HEAD) {
		tx =  "cut_head";
	} else if(flag == FLAG_CUT_TORSO) {
		tx = "cut_torso";
	} else if(flag == FLAG_CUT_LARM) {
		tx = "cut_larm";
	} else if(flag == FLAG_CUT_RARM) {
		tx = "cut_rarm";
	} else if(flag == FLAG_CUT_LLEG) {
		tx = "cut_lleg";
	} else if(flag == FLAG_CUT_RLEG) {
		tx = "cut_rleg";
	}
	
	if(!tx.empty()) {
		for(VertexSelectionId selection : io->obj->selections.handles()) {
			if(!io->obj->selections[selection].selected.empty() && io->obj->selections[selection].name == tx) {
				return selection;
			}
		}
	}
	
	return { };
}

static void ReComputeCutFlags(Entity * io) {
	
	if(!io || !(io->ioflags & IO_NPC))
		return;

	if(io->_npcdata->cuts & FLAG_CUT_TORSO) {
		io->_npcdata->cuts &= ~FLAG_CUT_HEAD;
		io->_npcdata->cuts &= ~FLAG_CUT_LARM;
		io->_npcdata->cuts &= ~FLAG_CUT_RARM;
	}
}

static bool IsAlreadyCut(Entity * io, DismembermentFlags fl) {
	
	if(io->_npcdata->cuts & fl) {
		return true;
	}
	
	if((io->_npcdata->cuts & FLAG_CUT_TORSO) && (fl & (FLAG_CUT_HEAD | FLAG_CUT_LARM | FLAG_CUT_RARM))) {
		return true;
	}
	
	return false;
}

static bool applyCuts(Entity & npc) {
	
	arx_assert(npc.ioflags & IO_NPC);
	
	if(npc._npcdata->cuts == 0) {
		return false; // No cuts
	}
	
	ReComputeCutFlags(&npc);
	
	MaterialId gore = getGoreMaterial(*npc.obj);
	
	for(EERIE_FACE & face : npc.obj->facelist) {
		face.facetype &= ~POLY_HIDE;
	}
	
	bool hid = false;
	for(long jj = 0; jj < 6; jj++) {
		DismembermentFlag flg = DismembermentFlag(1 << jj);
		
		VertexSelectionId selection = GetCutSelection(&npc, flg);
		if(!(npc._npcdata->cuts & flg) || !selection) {
			continue;
		}
		
		for(EERIE_FACE & face : npc.obj->facelist) {
			if(IsInSelection(npc.obj, face.vid[0], selection)
			   || IsInSelection(npc.obj, face.vid[1], selection)
			   || IsInSelection(npc.obj, face.vid[2], selection)) {
				if(!(face.facetype & POLY_HIDE) && face.material != gore) {
					hid = true;
				}
				face.facetype |= POLY_HIDE;
			}
		}
		
		npc._npcdata->cut = 1;
		
	}
	
	return hid;
}

void ARX_NPC_TryToCutSomething(Entity * target, const Vec3f * pos, const Entity * source, bool killingBlow) {
	
	if(!target || !(target->ioflags & IO_NPC)) {
		return;
	}
	
	/*
	 * The scripts turn gore off for most NPCs (SETGORE OFF in human_base: all humans but the Ylside). Edged weapons
	 * slice them too if the player wants it ([misc] limb_slicing_all_npcs).
	 */
	if((target->gameFlags & GFLAG_NOGORE) && !(config.misc.limbSlicingAllNpcs && isSlicing(source))) {
		return;
	}
	
	float mindistSqr = std::numeric_limits<float>::max();
	
	MaterialId gore = getGoreMaterial(*target->obj);
	
	struct CutCandidate {
		VertexSelectionId selection;
		float distance;
	};
	std::vector<CutCandidate> candidates;
	
	VertexSelectionId numsel;
	for(VertexSelectionId selection : target->obj->selections.handles()) {
		
		if(target->obj->selections[selection].selected.empty() ||
		   !boost::contains(target->obj->selections[selection].name, "cut_")) {
			continue;
		}
		
		if(IsAlreadyCut(target, GetCutFlag(target->obj->selections[selection].name))) {
			continue;
		}
		
		long out = 0;
		for(EERIE_FACE & face : target->obj->facelist) {
			if(face.material != gore &&
			   (IsInSelection(target->obj, face.vid[0], selection) ||
			    IsInSelection(target->obj, face.vid[1], selection) ||
			    IsInSelection(target->obj, face.vid[2], selection)) &&
			   (face.facetype & POLY_HIDE)) {
				out++;
			}
		}
		
		if(out < 3) {
			// The distance to the nearest vertex of the part (the original used its first vertex, which can be anywhere)
			float dist = std::numeric_limits<float>::max();
			for(VertexId vertex : target->obj->selections[selection].selected) {
				dist = std::min(dist, arx::distance2(*pos, target->obj->vertexWorldPositions[vertex].v));
			}
			// The arms come off at the elbow and the legs at the knee, but a hit on the upper arm or the thigh is a hit
			// on that limb too (those belong to the torso part, which only a horizontal cut severs)
			if(VertexGroupId upper = getUpperLimb(*target->obj, target->obj->selections[selection].name)) {
				for(VertexId vertex : target->obj->grouplist[upper].indexes) {
					dist = std::min(dist, arx::distance2(*pos, target->obj->vertexWorldPositions[vertex].v));
				}
			}
			candidates.push_back({ selection, std::sqrt(dist) });
		}
		
	}
	
	if(candidates.empty()) {
		return; // Nothing to cut...
	}
	
	/*
	 * The torso shares its vertices with the head and the arms: of the parts this close to the hit, the smaller one is
	 * the one hit. A VR sword severs only what it cuts across (g_strikePitch): of those parts, one it can sever.
	 */
	const float SameDistance = 5.f;
	float nearest = std::numeric_limits<float>::max();
	for(const CutCandidate & candidate : candidates) {
		nearest = std::min(nearest, candidate.distance);
	}
	for(const CutCandidate & candidate : candidates) {
		if(candidate.distance >= nearest + SameDistance) {
			continue;
		}
		if(!canSever(*target, target->obj->selections[candidate.selection].name, killingBlow)) {
			continue;
		}
		if(!numsel || target->obj->selections[candidate.selection].selected.size()
		              < target->obj->selections[numsel].selected.size()) {
			numsel = candidate.selection;
			mindistSqr = square(candidate.distance);
		}
	}
	
	if(!numsel) {
		return; // Not cut across the part hit
	}
	
	bool hid = false;
	const float MaxCutDistance = 30.f; // Only the part hit (the original allowed 60 from its first vertex)
	if(mindistSqr < square(MaxCutDistance)) { // can only cut a close part...
		DismembermentFlags fl = GetCutFlag(target->obj->selections[numsel].name);
		if(fl && !(target->_npcdata->cuts & fl)) {
			target->_npcdata->cuts |= fl;
			hid = applyCuts(*target);
		}
	}
	
	if(hid) {
		physics::cutRagdoll(*target);
		ARX_SOUND_PlaySFX(g_snd.DISMEMBER, &target->pos, 1.0f);
		Entity * part = ARX_NPC_SpawnMember(target, numsel, isSlicing(source), *pos);
		if(config.misc.physics && config.misc.brutalMode) {
			brutalBlood(*target, numsel, part, *pos);
			if(killingBlow && source == entities.player()) {
				startBrutalSlowMotion();
			}
		}
	}
	
}


void ARX_NPC_RestoreCuts() {
	
	for(Entity & npc : entities(IO_NPC)) {
		if(npc._npcdata->cuts) {
			applyCuts(npc);
		}
	}
	
}
