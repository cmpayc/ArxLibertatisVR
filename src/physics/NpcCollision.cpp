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

#include "physics/NpcCollision.h"

#include "Configure.h"

#if ARX_HAVE_JOLT

#include "physics/JoltWorld.h"

#include <vector>

#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/RayCast.h>

#include "animation/Skeleton.h"
#include "core/GameTime.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/NPC.h"
#include "graphics/GraphicsTypes.h"
#include "math/Vector.h"

/*
 * Living NPCs in the physics world: each bone that owns enough vertices is a kinematic convex hull (the same shapes
 * as the ragdolls) placed where the animation put the bone. Flying items and ragdolls bounce off them, and they
 * push corpses aside. Only NPCs near something simulated get bodies, and lose them a few seconds after.
 */
namespace physics::detail {

namespace {

struct NpcBodies {

	Entity * entity = nullptr;
	EntityHandle handle;
	std::vector<VertexGroupId> bones;
	std::vector<JPH::BodyID> bodies;
	GameInstant lastNeeded;

};

} // anonymous namespace

std::vector<NpcBodies> g_npcs;

namespace {

//! NPCs keep their bodies this long after nothing simulated was near them
constexpr GameDuration KeepTime = 3s;

[[nodiscard]] bool isSolidLivingNpc(const Entity & entity) {
	return (entity.ioflags & IO_NPC) && !(entity.ioflags & IO_NO_COLLISIONS) && &entity != entities.player()
	       && entity.show == SHOW_FLAG_IN_SCENE && !IsDeadNPC(entity) && entity.obj && entity.obj->m_skeleton;
}

//! The bones are only animated while the entity is visible: false if they are not where the entity is
[[nodiscard]] bool hasCurrentPose(const Entity & entity) {
	for(const Bone & bone : entity.obj->m_skeleton->bones) {
		if(!isallfinite(bone.anim.trans) || fartherThan(bone.anim.trans, entity.pos, 500.f)) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] NpcBodies * findNpc(const Entity & entity) {
	for(NpcBodies & npc : g_npcs) {
		if(npc.entity == &entity && npc.handle == entity.index()) {
			return &npc;
		}
	}
	return nullptr;
}

void createNpcBodies(Entity & entity) {

	NpcBodies npc;
	npc.entity = &entity;
	npc.handle = entity.index();
	npc.lastNeeded = g_gameTime.now();

	const EERIE_3DOBJ & object = *entity.obj;
	const Skeleton & skeleton = *object.m_skeleton;
	JPH::BodyInterface & bodies = system().GetBodyInterface();

	if(object.m_boneVertices.size() == skeleton.bones.size()) {
		for(VertexGroupId bone : skeleton.bones.handles()) {
			JPH::RefConst<JPH::Shape> shape = boneShape(object, bone, entity.scale);
			if(!shape) {
				continue;
			}
			const Bone & pose = skeleton.bones[bone];
			JPH::BodyCreationSettings settings(shape, toJolt(pose.anim.trans), toJolt(pose.anim.quat).Normalized(),
			                                   JPH::EMotionType::Kinematic, Layers::Moving);
			settings.mUserData = bodyUserData(BodyKind::Npc, entity.index());
			settings.mFriction = 0.6f;
			JPH::BodyID body = bodies.CreateAndAddBody(settings, JPH::EActivation::DontActivate);
			if(!body.IsInvalid()) {
				npc.bones.push_back(bone);
				npc.bodies.push_back(body);
			}
		}
	}

	// Also without bodies: not tried again every frame
	g_npcs.push_back(std::move(npc));
}

void removeNpcBodies(const NpcBodies & npc) {
	JPH::BodyInterface & bodies = system().GetBodyInterface();
	for(JPH::BodyID body : npc.bodies) {
		bodies.RemoveBody(body);
		bodies.DestroyBody(body);
	}
}

} // anonymous namespace

void ensureNpcCollision(const Vec3f & position, float radius) {

	if(!isPhysicsWorldReady()) {
		return;
	}

	for(Entity & entity : entities(IO_NPC)) {
		if(!isSolidLivingNpc(entity) || !closerThan(entity.pos, position, radius + 200.f)) {
			continue;
		}
		if(NpcBodies * npc = findNpc(entity)) {
			npc->lastNeeded = g_gameTime.now();
		} else if(hasCurrentPose(entity)) {
			createNpcBodies(entity);
		}
	}

}

void updateNpcCollision() {

	if(g_npcs.empty()) {
		return;
	}

	JPH::BodyInterface & bodies = system().GetBodyInterface();

	for(auto it = g_npcs.begin(); it != g_npcs.end();) {

		NpcBodies & npc = *it;

		if(entities.get(npc.handle) != npc.entity || !isSolidLivingNpc(*npc.entity)
		   || g_gameTime.now() - npc.lastNeeded > KeepTime) {
			removeNpcBodies(npc);
			it = g_npcs.erase(it);
			continue;
		}

		const Skeleton & skeleton = *npc.entity->obj->m_skeleton;
		if(hasCurrentPose(*npc.entity)) {
			for(size_t i = 0; i < npc.bodies.size(); i++) {
				if(size_t(npc.bones[i]) >= skeleton.bones.size()) {
					continue;
				}
				const Bone & bone = skeleton.bones[npc.bones[i]];
				bodies.SetPositionAndRotation(npc.bodies[i], toJolt(bone.anim.trans),
				                              toJolt(bone.anim.quat).Normalized(), JPH::EActivation::DontActivate);
			}
		}

		++it;
	}

}

void removeNpcCollision(const Entity & entity) {

	for(auto it = g_npcs.begin(); it != g_npcs.end(); ++it) {
		if(it->entity == &entity) {
			removeNpcBodies(*it);
			g_npcs.erase(it);
			return;
		}
	}

}

void clearNpcCollision() {

	for(const NpcBodies & npc : g_npcs) {
		removeNpcBodies(npc);
	}
	g_npcs.clear();

}

} // namespace physics::detail

namespace physics {

namespace {

//! Only the bodies of living NPCs
class NpcBodyFilter final : public JPH::BodyFilter {

public:

	bool ShouldCollideLocked(const JPH::Body & body) const override {
		return detail::bodyKind(body.GetUserData()) == detail::BodyKind::Npc;
	}

};

} // anonymous namespace

void keepNpcCollisionNear(const Vec3f & position, float radius) {
	detail::ensureNpcCollision(position, radius);
}

bool raycastNpcBodies(const Vec3f & from, const Vec3f & to, float & fraction, Entity ** npc) {

	if(!isPhysicsWorldReady() || detail::g_npcs.empty() || !closerThan(from, to, 1000.f) || from == to) {
		return false;
	}

	JPH::RRayCast ray(detail::toJolt(from), detail::toJolt(to) - detail::toJolt(from));
	JPH::RayCastResult hit;
	NpcBodyFilter filter;
	if(!detail::system().GetNarrowPhaseQuery().CastRay(ray, hit, { }, { }, filter)) {
		return false;
	}

	fraction = hit.mFraction;
	if(npc) {
		JPH::uint64 userData = detail::system().GetBodyInterface().GetUserData(hit.mBodyID);
		*npc = entities.get(detail::bodyEntity(userData));
	}

	return true;
}

} // namespace physics

#else // !ARX_HAVE_JOLT

namespace physics {

void keepNpcCollisionNear(const Vec3f & /* position */, float /* radius */) { }

bool raycastNpcBodies(const Vec3f & /* from */, const Vec3f & /* to */, float & /* fraction */,
                      Entity ** /* npc */) {
	return false;
}

} // namespace physics

#endif // ARX_HAVE_JOLT
