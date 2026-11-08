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

#include "physics/ItemPhysics.h"

#include "Configure.h"

#if ARX_HAVE_JOLT

#include "physics/JoltWorld.h"

#include <algorithm>
#include <limits>
#include <unordered_map>
#include <vector>

#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>

#include "animation/Animation.h"
#include "core/Config.h"
#include "core/GameTime.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/NPC.h"
#include "graphics/GraphicsTypes.h"
#include "gui/Dragging.h"
#include "graphics/Math.h"
#include "graphics/data/Mesh.h"
#include "io/log/Logger.h"
#include "math/Random.h"
#include "math/Vector.h"
#include "physics/Physics.h"
#include "scene/GameSound.h"
#include "scene/Interactive.h"
#include "scene/Tiles.h"

#if ARX_HAVE_OPENXR
#include "vr/VRGrab.h"
#endif

namespace physics {

namespace {

using namespace detail;

struct ItemBody {

	Entity * entity = nullptr;
	EntityHandle handle;
	JPH::BodyID body;
	GameInstant start;
	Vec3f lastValidPosition = Vec3f(0.f);
	float mass = 0.f; // kg
	bool staggered = false; //!< Already staggered an NPC (once per flight)

};

std::vector<ItemBody> g_items;

//! When each NPC was last staggered by an item
std::vector<std::pair<EntityHandle, GameInstant>> g_staggered;

//! The size of an item model, computed once
struct ItemSize {

	const Entity * entity = nullptr;
	EntityHandle handle;
	const EERIE_3DOBJ * object = nullptr;
	float scale = 0.f;
	float mass = 0.f; // kg
	float radius = 0.f; // game units

};

std::unordered_map<const Entity *, ItemSize> g_itemSizes;

/*!
 * The standard physics runs 0.11 time units per 0.18 / 0.0055 ms, faster with the rubber of the item (see
 * ARX_PHYSICS_BOX_ApplyModel): its velocities (units per time unit) times this are game units per second
 */
constexpr float StandardTimeScale = 0.11f / (0.18f / 0.0055f) * 1000.f;

//! Points of the convex hulls (the vertices are sampled down to this)
constexpr size_t MaxHullPoints = 64;

//! Collision is needed this far (units) around a flying item
constexpr float CollisionRadius = 400.f;

//! A flying item stops after this time even if it did not come to rest
constexpr GameDuration MaxFlightTime = 20s;

//! Items are lighter than solid water (Jolt computes the mass from the volume of the hull)
constexpr float DensityFactor = 0.4f;
constexpr float MinMass = 0.05f; // kg
constexpr float MaxMass = 20.f;

/*!
 * Items at least this heavy stagger the NPC they hit at least this fast (a real throw, not a toss or a drop)
 *
 * The mass comes from the volume of the model: the furniture (stools, benches, chairs) reaches the maximum, the
 * largest other items (a leek, a book, a tower shield) stay below 10 kg.
 */
constexpr float StaggerMass = 15.f; // kg
constexpr float StaggerSpeed = 4.f; // m/s

//! An NPC is staggered at most once in this time
constexpr GameDuration StaggerCooldown = 1500ms;

[[nodiscard]] ItemBody * findItem(const Entity & entity) {
	for(ItemBody & item : g_items) {
		if(item.entity == &entity && item.handle == entity.index()) {
			return &item;
		}
	}
	return nullptr;
}

//! The world rotation of an item model, as it is drawn
[[nodiscard]] glm::quat getModelRotation(const Entity & entity) {
	Anglef angle = entity.angle;
	angle.setYaw(MAKEANGLE(270.f - angle.getYaw()));
	return toQuaternion(angle);
}

void setModelRotation(Entity & entity, const glm::quat & rotation) {
	Anglef angle = toAngle(rotation);
	angle.setYaw(MAKEANGLE(270.f - angle.getYaw()));
	entity.angle = angle;
}

//! The shape of an item model, in model space (meters)
JPH::RefConst<JPH::Shape> createItemShape(const EERIE_3DOBJ & object, float scale) {

	if(object.vertexlist.empty()) {
		return nullptr;
	}

	JPH::Array<JPH::Vec3> points;
	size_t stride = (object.vertexlist.size() + MaxHullPoints - 1) / MaxHullPoints;
	Vec3f min(std::numeric_limits<float>::max());
	Vec3f max(std::numeric_limits<float>::lowest());
	for(size_t i = 0; i < object.vertexlist.size(); i += stride) {
		Vec3f p = object.vertexlist[VertexId(i)].v * scale / UnitsPerMeter;
		points.push_back(JPH::Vec3(p.x, p.y, p.z));
		min = glm::min(min, p);
		max = glm::max(max, p);
	}

	JPH::ConvexHullShapeSettings hull(points, 0.005f);
	JPH::ShapeSettings::ShapeResult result = hull.Create();
	if(result.IsValid()) {
		return result.Get();
	}

	// Flat items (scrolls, leaves): a thin box around them
	Vec3f center = (min + max) * 0.5f;
	Vec3f half = glm::max((max - min) * 0.5f, Vec3f(0.005f));
	JPH::RefConst<JPH::Shape> box = new JPH::BoxShape(JPH::Vec3(half.x, half.y, half.z), 0.f);
	JPH::RotatedTranslatedShapeSettings offset(JPH::Vec3(center.x, center.y, center.z), JPH::Quat::sIdentity(), box);
	result = offset.Create();
	return result.IsValid() ? result.Get() : nullptr;
}

//! The mass of the body of an item with this shape
[[nodiscard]] float itemMass(const JPH::Shape & shape) {
	return glm::clamp(shape.GetMassProperties().mMass * DensityFactor, MinMass, MaxMass);
}

//! The mass and radius of an item (cached until its model or scale changes)
[[nodiscard]] const ItemSize & getItemSize(const Entity & entity) {

	auto it = g_itemSizes.find(&entity);
	if(it != g_itemSizes.end() && it->second.handle == entity.index() && it->second.object == entity.obj
	   && it->second.scale == entity.scale) {
		return it->second;
	}

	ItemSize size;
	size.entity = &entity;
	size.handle = entity.index();
	size.object = entity.obj;
	size.scale = entity.scale;
	if(entity.obj) {
		if(JPH::RefConst<JPH::Shape> shape = createItemShape(*entity.obj, entity.scale)) {
			size.mass = itemMass(*shape);
		}
		for(const EERIE_VERTEX & vertex : entity.obj->vertexlist) {
			size.radius = std::max(size.radius, glm::length(vertex.v) * entity.scale);
		}
	}

	return g_itemSizes[&entity] = size;
}

//! Start the body of an item from the state of its physics box (just launched)
bool createItemBody(Entity & entity) {

	PHYSICS_BOX_DATA & pbox = *entity.obj->pbox;

	JPH::RefConst<JPH::Shape> shape = createItemShape(*entity.obj, entity.scale);
	if(!shape) {
		return false;
	}

	JPH::BodyCreationSettings settings(shape, toJolt(entity.pos), toJolt(getModelRotation(entity)).Normalized(),
	                                   JPH::EMotionType::Dynamic, Layers::Moving);
	settings.mMotionQuality = JPH::EMotionQuality::LinearCast;
	settings.mFriction = 0.6f;
	settings.mRestitution = 0.25f;
	settings.mLinearDamping = 0.05f;
	settings.mAngularDamping = 0.3f;
	settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
	settings.mMassPropertiesOverride.mMass = itemMass(*shape);
	settings.mUserData = bodyUserData(BodyKind::Item, entity.index());

	// The launch velocity of the physics box
	Vec3f velocity(0.f);
	for(PhysicsParticle & particle : pbox.vert) {
		velocity += particle.velocity;
		particle.velocity = Vec3f(0.f);
	}
	velocity *= StandardTimeScale * entity.rubber / float(pbox.vert.size());
	settings.mLinearVelocity = toJolt(velocity);

	// Thrown items tumble
	float speed = glm::length(velocity) / UnitsPerMeter;
	if(speed > 1.f) {
		Vec3f spin = Vec3f(Random::getf(-1.f, 1.f), Random::getf(-1.f, 1.f), Random::getf(-1.f, 1.f))
		             * std::min(speed * 2.f, 15.f);
		settings.mAngularVelocity = JPH::Vec3(spin.x, spin.y, spin.z);
	}

	ensureLevelCollision(entity.pos, CollisionRadius);
	ensureEntityCollision(entity.pos, CollisionRadius);
	ensureNpcCollision(entity.pos, CollisionRadius);

	JPH::BodyID body = system().GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::Activate);
	if(body.IsInvalid()) {
		LogWarning << "Physics: no room for the body of " << entity.idString();
		return false;
	}

	ItemBody item;
	item.entity = &entity;
	item.handle = entity.index();
	item.body = body;
	item.start = g_gameTime.now();
	item.lastValidPosition = entity.pos;
	item.mass = settings.mMassPropertiesOverride.mMass;
	g_items.push_back(item);

	return true;
}

void removeItemBody(const ItemBody & item) {
	JPH::BodyInterface & bodies = system().GetBodyInterface();
	bodies.RemoveBody(item.body);
	bodies.DestroyBody(item.body);
}

/*!
 * False if a position fell out of the world: outside of the level grid, over an empty tile or below the lowest
 * point of its tile (with some margin: resting items sink into the floor a little and their origin can be below
 * their surface)
 */
[[nodiscard]] bool isInsideWorld(const Vec3f & position) {
	Vec2i tile(glm::floor(Vec2f(position.x, position.z) * TileData::m_mul));
	if(tile.x < 0 || tile.y < 0 || tile.x >= TileData::m_size.x || tile.y >= TileData::m_size.y) {
		return false;
	}
	auto data = g_tiles->get(Vec2s(tile));
	return !data.intersectingPolygons().empty() && position.y <= data.maxY() + 30.f;
}

//! The item came to rest: the physics box stops as with the standard physics
void stopItem(Entity & entity) {
	PHYSICS_BOX_DATA & pbox = *entity.obj->pbox;
	for(PhysicsParticle & particle : pbox.vert) {
		particle.velocity = Vec3f(0.f);
	}
	pbox.active = 2;
	pbox.stopcount = 0;
	entity.soundcount = 0;
	entity.soundtime = g_gameTime.now() + 2s;
}

//! Place the physics box particles with the item (other code looks at them)
void placeParticles(Entity & entity) {
	for(PhysicsParticle & particle : entity.obj->pbox->vert) {
		Vec3f p = VRotateY(particle.initpos, MAKEANGLE(270.f - entity.angle.getYaw()));
		p = VRotateX(p, -entity.angle.getPitch());
		p = VRotateZ(p, entity.angle.getRoll());
		particle.pos = entity.pos + p;
	}
}

/*!
 * A heavy item hit an NPC: it plays its hit animation, during which it stands still (see ARX_NPC_Manage_Anims), as
 * when a script plays it ("forceanim hit")
 */
void staggerNpc(Entity & npc) {
	
	if(!(npc.ioflags & IO_NPC) || &npc == entities.player() || IsDeadNPC(npc)) {
		return;
	}
	
	GameInstant now = g_gameTime.now();
	for(const auto & staggered : g_staggered) {
		if(staggered.first == npc.index() && now - staggered.second < StaggerCooldown) {
			return;
		}
	}
	
	ANIM_HANDLE * hit = npc.anims[ANIM_HIT1] ? npc.anims[ANIM_HIT1] : npc.anims[ANIM_HIT_SHORT];
	AnimLayer & layer0 = npc.animlayer[0];
	if(!hit || (layer0.cur_anim && layer0.cur_anim == npc.anims[ANIM_DIE])) {
		return;
	}
	
	if(layer0.cur_anim && layer0.cur_anim != npc.anims[ANIM_HIT1]) {
		AcquireLastAnim(&npc);
	}
	FinishAnim(&npc, layer0.cur_anim);
	npc.lastmove = Vec3f(0.f);
	ANIM_Set(layer0, hit);
	layer0.flags |= EA_FORCEPLAY;
	CheckSetAnimOutOfTreatZone(&npc, layer0);
	
	g_staggered.erase(std::remove_if(g_staggered.begin(), g_staggered.end(), [&](const auto & staggered) {
		return staggered.first == npc.index() || now - staggered.second >= StaggerCooldown;
	}), g_staggered.end());
	g_staggered.emplace_back(npc.index(), now);
}

/*!
 * What the items hit: collision sounds like the standard physics (at most one every 100 ms per item), heavy items
 * thrown hard stagger the NPC they hit
 */
void handleContacts() {

	std::vector<ContactEvent> events = takeContactEvents();

	for(const ContactEvent & event : events) {
		for(size_t side = 0; side < 2; side++) {

			if(bodyKind(event.userData[side]) != BodyKind::Item) {
				continue;
			}
			Entity * entity = entities.get(bodyEntity(event.userData[side]));
			ItemBody * item = entity ? findItem(*entity) : nullptr;
			if(!item) {
				continue;
			}

			JPH::uint64 other = event.userData[1 - side];

			if(bodyKind(other) == BodyKind::Npc && !item->staggered && item->mass >= StaggerMass
			   && event.speed >= StaggerSpeed) {
				if(Entity * npc = entities.get(bodyEntity(other))) {
					staggerNpc(*npc);
					item->staggered = true;
				}
			}

			Material otherMaterial = event.material[1 - side];
			switch(bodyKind(other)) {
				case BodyKind::Ragdoll:
				case BodyKind::Npc: otherMaterial = MATERIAL_FLESH; break;
				case BodyKind::Item:
				case BodyKind::StaticEntity: {
					if(Entity * otherEntity = entities.get(bodyEntity(other))) {
						otherMaterial = otherEntity->material;
					}
					break;
				}
				default: break;
			}
			if(otherMaterial == MATERIAL_NONE) {
				otherMaterial = MATERIAL_STONE;
			}

			GameInstant now = g_gameTime.now();
			if(now > entity->soundtime) {
				Material material = EEIsUnderWater(entity->pos) ? MATERIAL_WATER : entity->material;
				float volume = std::min(0.2f + event.speed * 0.25f, 1.f);
				ARX_SOUND_PlayCollision(material, otherMaterial, volume, 1.f, event.position, entity);
				entity->soundtime = now + 100ms;
			}

		}
	}

}

} // anonymous namespace

bool updateItemPhysics(Entity & item) {

	if(!config.misc.joltItemPhysics || !isPhysicsWorldReady() || !item.obj || !item.obj->pbox) {
		return false;
	}

	if(!findItem(item) && !createItemBody(item)) {
		return false;
	}

	item.requestRoomUpdate = true;

	return true;
}

void updateItemBodies() {

	if(g_items.empty()) {
		(void)takeContactEvents();
		return;
	}

	handleContacts();

	JPH::BodyInterface & bodies = system().GetBodyInterface();

	for(auto it = g_items.begin(); it != g_items.end();) {

		ItemBody & item = *it;
		Entity * entity = item.entity;

		// Deleted, picked up, put into an inventory, teleported, ...
		if(entities.get(item.handle) != entity || !entity->obj || !entity->obj->pbox
		   || entity->obj->pbox->active != 1 || entity->show != SHOW_FLAG_IN_SCENE) {
			removeItemBody(item);
			it = g_items.erase(it);
			continue;
		}

		PHYSICS_BOX_DATA & pbox = *entity->obj->pbox;

		JPH::RVec3 position;
		JPH::Quat rotation;
		bodies.GetPositionAndRotation(item.body, position, rotation);
		Vec3f newPosition = fromJolt(JPH::Vec3(position));
		glm::quat newRotation = glm::normalize(fromJolt(rotation));

		bool valid = isallfinite(newPosition) && isInsideWorld(newPosition);
		if(valid) {
			entity->pos = newPosition;
			setModelRotation(*entity, newRotation);
			item.lastValidPosition = newPosition;
		} else {
			// Fell out of the world
			entity->pos = item.lastValidPosition;
		}
		placeParticles(*entity);

		// Velocity added to the particles (explosions) pushes the body
		Vec3f push(0.f);
		for(PhysicsParticle & particle : pbox.vert) {
			push += particle.velocity;
			particle.velocity = Vec3f(0.f);
		}
		if(push != Vec3f(0.f)) {
			push *= StandardTimeScale * entity->rubber / float(pbox.vert.size());
			bodies.AddLinearVelocity(item.body, toJolt(push));
		}

		if(!valid || !bodies.IsActive(item.body) || g_gameTime.now() - item.start > MaxFlightTime) {
			stopItem(*entity);
			removeItemBody(item);
			it = g_items.erase(it);
			continue;
		}

		ensureLevelCollision(entity->pos, CollisionRadius);
		ensureEntityCollision(entity->pos, CollisionRadius);
		ensureNpcCollision(entity->pos, CollisionRadius);

		++it;
	}

}

void clearItemBodies() {

	for(const ItemBody & item : g_items) {
		removeItemBody(item);
	}
	g_items.clear();
	g_staggered.clear();
	g_itemSizes.clear();

}

bool isMovementObstacle(const Entity & item) {

	if(!config.misc.joltItemPhysics || !isPhysicsWorldReady() || !(item.ioflags & IO_ITEM) || !item.obj) {
		return false;
	}

	// Flying (it hits characters as a body), carried
	if((item.obj->pbox && item.obj->pbox->active == 1) || &item == g_draggedEntity) {
		return false;
	}
	#if ARX_HAVE_OPENXR
	if(isVRHeldEntity(item)) {
		return false;
	}
	#endif

	return getItemSize(item).mass >= StaggerMass;
}

float getItemRadius(const Entity & item) {
	return getItemSize(item).radius;
}

} // namespace physics

#else // !ARX_HAVE_JOLT

namespace physics {

bool updateItemPhysics(Entity & /* item */) {
	return false;
}

void updateItemBodies() { }

void clearItemBodies() { }

bool isMovementObstacle(const Entity & /* item */) {
	return false;
}

float getItemRadius(const Entity & /* item */) {
	return 0.f;
}

} // namespace physics

#endif // ARX_HAVE_JOLT
