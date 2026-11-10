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

#include "physics/PhysicsWorld.h"

#include "Configure.h"

#if ARX_HAVE_JOLT

#include "physics/JoltWorld.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/PhysicsMaterial.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/RegisterTypes.h>

#include "core/Config.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Math.h"
#include "io/log/Logger.h"
#include "math/Vector.h"
#include "physics/ItemPhysics.h"
#include "physics/Ragdoll.h"
#include "scene/Tiles.h"

namespace physics {

namespace detail { namespace {

namespace BroadPhaseLayers {
	constexpr JPH::BroadPhaseLayer Static(0);
	constexpr JPH::BroadPhaseLayer Moving(1);
	constexpr JPH::uint Count = 2;
}

class BroadPhaseLayerMap final : public JPH::BroadPhaseLayerInterface {

public:

	JPH::uint GetNumBroadPhaseLayers() const override {
		return BroadPhaseLayers::Count;
	}

	JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer layer) const override {
		return layer == Layers::Static ? BroadPhaseLayers::Static : BroadPhaseLayers::Moving;
	}

	#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
	const char * GetBroadPhaseLayerName(JPH::BroadPhaseLayer layer) const override {
		return layer == BroadPhaseLayers::Static ? "Static" : "Moving";
	}
	#endif

};

class ObjectVsBroadPhaseFilter final : public JPH::ObjectVsBroadPhaseLayerFilter {

public:

	bool ShouldCollide(JPH::ObjectLayer layer, JPH::BroadPhaseLayer broadPhaseLayer) const override {
		// Static bodies never test against each other
		return layer != Layers::Static || broadPhaseLayer == BroadPhaseLayers::Moving;
	}

};

class ObjectPairFilter final : public JPH::ObjectLayerPairFilter {

public:

	bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
		return a != Layers::Static || b != Layers::Static;
	}

};

//! Simulation step: fixed, independent of the frame rate
constexpr float StepSeconds = 1.f / 60.f;

//! At most this many steps per frame: after a long frame (loading, hitch) the simulation slows down instead
constexpr int MaxStepsPerFrame = 4;

constexpr JPH::uint MaxBodies = 4096;
constexpr JPH::uint MaxBodyPairs = 4096;
constexpr JPH::uint MaxContactConstraints = 2048;

//! The level geometry is added in square chunks of this many tiles (1 m each)
constexpr short ChunkTiles = 8;

//! A Jolt material that knows the game material (for collision sounds)
class GameMaterial final : public JPH::PhysicsMaterial {

public:

	Material material = MATERIAL_NONE;

};

using GameMaterials = std::array<JPH::Ref<GameMaterial>, MAX_MATERIALS>;

//! Collects the contacts that start, on the physics threads
class ContactCollector final : public JPH::ContactListener {

public:

	std::mutex mutex;
	std::vector<ContactEvent> events;
	const GameMaterials * materials = nullptr;

	Material toMaterial(const JPH::PhysicsMaterial * material) const {
		for(const JPH::Ref<GameMaterial> & candidate : *materials) {
			if(candidate.GetPtr() == material) {
				return candidate->material;
			}
		}
		return MATERIAL_NONE;
	}

	void OnContactAdded(const JPH::Body & body1, const JPH::Body & body2, const JPH::ContactManifold & manifold,
	                    JPH::ContactSettings & /* settings */) override {

		JPH::RVec3 point = manifold.GetWorldSpaceContactPointOn1(0);
		JPH::Vec3 velocity = body2.GetPointVelocity(point) - body1.GetPointVelocity(point);
		float speed = -velocity.Dot(manifold.mWorldSpaceNormal);
		if(speed < 0.3f) {
			return;
		}

		ContactEvent event;
		event.userData[0] = body1.GetUserData();
		event.userData[1] = body2.GetUserData();
		event.material[0] = toMaterial(body1.GetShape()->GetMaterial(manifold.mSubShapeID1));
		event.material[1] = toMaterial(body2.GetShape()->GetMaterial(manifold.mSubShapeID2));
		event.speed = speed;
		event.position = fromJolt(JPH::Vec3(point));

		std::scoped_lock lock(mutex);
		if(events.size() < 256) {
			events.push_back(event);
		}
	}

};

//! A fixed entity in the physics world, as it was when its body was built
struct EntityCollision {

	EntityHandle handle;
	JPH::BodyID body;
	Vec3f position = Vec3f(0.f);
	Anglef angle;
	float scale = 1.f;

};

struct World {

	BroadPhaseLayerMap broadPhaseLayers;
	ObjectVsBroadPhaseFilter objectVsBroadPhase;
	ObjectPairFilter objectPairs;
	ContactCollector contacts;

	std::unique_ptr<JPH::TempAllocatorImpl> tempAllocator;
	std::unique_ptr<JPH::JobSystemThreadPool> jobSystem;
	JPH::PhysicsSystem system;

	float accumulator = 0.f;

	//! One Jolt material for each game material
	GameMaterials materials;

	//! Level chunks already built, an invalid body for chunks without collision geometry
	std::map<std::pair<short, short>, JPH::BodyID> levelChunks;

	//! Fixed entities in the world
	std::map<const Entity *, EntityCollision> entityBodies;

};

std::unique_ptr<World> g_world;

void joltTrace(const char * format, ...) {
	char buffer[1024];
	va_list list;
	va_start(list, format);
	std::vsnprintf(buffer, sizeof(buffer), format, list);
	va_end(list);
	LogInfo << "Jolt: " << buffer;
}

#ifdef JPH_ENABLE_ASSERTS
bool joltAssertFailed(const char * expression, const char * message, const char * file, JPH::uint line) {
	LogError << "Jolt assert " << expression << " " << (message ? message : "") << " at " << file << ':' << line;
	return false; // Do not break into the debugger
}
#endif

/*!
 * Drop a ball on a box for one second of simulation and check that it comes to rest on the box: the library and
 * its compile definitions match, and the step works
 */
bool selfTest(World & world) {

	JPH::BodyInterface & bodies = world.system.GetBodyInterface();

	// A 2 m box with its top at y = 0 (Y down: the box lies at positive y)
	JPH::BodyCreationSettings floorSettings(new JPH::BoxShape(JPH::Vec3(1.f, 0.5f, 1.f)), JPH::RVec3(0.f, 0.5f, 0.f),
	                                        JPH::Quat::sIdentity(), JPH::EMotionType::Static, Layers::Static);
	JPH::BodyID floor = bodies.CreateAndAddBody(floorSettings, JPH::EActivation::DontActivate);

	// A ball with a 10 cm radius, 1 m above the box
	JPH::BodyCreationSettings ballSettings(new JPH::SphereShape(0.1f), JPH::RVec3(0.f, -1.f, 0.f),
	                                       JPH::Quat::sIdentity(), JPH::EMotionType::Dynamic, Layers::Moving);
	JPH::BodyID ball = bodies.CreateAndAddBody(ballSettings, JPH::EActivation::Activate);

	for(int i = 0; i < 60; i++) {
		world.system.Update(StepSeconds, 1, world.tempAllocator.get(), world.jobSystem.get());
	}

	float y = bodies.GetCenterOfMassPosition(ball).GetY();

	bodies.RemoveBody(ball);
	bodies.DestroyBody(ball);
	bodies.RemoveBody(floor);
	bodies.DestroyBody(floor);

	// Resting on the box: its center about one radius above the top (Jolt lets it sink in by up to the penetration
	// slop, 2 cm by default)
	bool ok = y > -0.15f && y < 0.f;
	if(!ok) {
		LogError << "Physics self test failed: the ball ended at y = " << y << " m instead of about -0.1 m";
	}

	world.contacts.events.clear();

	return ok;
}

//! The sound material of a level polygon, like the standard item physics
Material polygonMaterial(const EERIEPOLY & polygon) {
	if(polygon.type & POLY_METAL) {
		return MATERIAL_METAL;
	}
	if(polygon.type & POLY_WOOD) {
		return MATERIAL_WOOD;
	}
	if(polygon.type & POLY_GRAVEL) {
		return MATERIAL_GRAVEL;
	}
	if(polygon.type & POLY_EARTH) {
		return MATERIAL_EARTH;
	}
	return MATERIAL_STONE;
}

//! Collects triangles for a static mesh, both windings: Jolt collides with the front side of triangles only and
//! the winding of the game geometry is not consistent
struct MeshBuilder {

	JPH::VertexList vertices;
	JPH::IndexedTriangleList triangles;
	JPH::PhysicsMaterialList materials;

	JPH::uint32 addVertex(const Vec3f & position) {
		Vec3f p = toPhysics(position);
		vertices.push_back(JPH::Float3(p.x, p.y, p.z));
		return JPH::uint32(vertices.size() - 1);
	}

	JPH::uint32 materialIndex(World & world, Material material) {
		const JPH::PhysicsMaterial * wanted = world.materials[size_t(material)].GetPtr();
		for(size_t i = 0; i < materials.size(); i++) {
			if(materials[i].GetPtr() == wanted) {
				return JPH::uint32(i);
			}
		}
		materials.push_back(wanted);
		return JPH::uint32(materials.size() - 1);
	}

	void addTriangle(JPH::uint32 a, JPH::uint32 b, JPH::uint32 c, JPH::uint32 material) {
		triangles.push_back(JPH::IndexedTriangle(a, b, c, material));
		triangles.push_back(JPH::IndexedTriangle(a, c, b, material));
	}

	//! A static body of the mesh, an invalid body if it is empty or broken
	JPH::BodyID createBody(World & world, JPH::uint64 userData) {

		if(triangles.empty()) {
			return JPH::BodyID();
		}

		JPH::MeshShapeSettings settings(std::move(vertices), std::move(triangles), std::move(materials));
		JPH::ShapeSettings::ShapeResult shape = settings.Create();
		if(shape.HasError()) {
			LogWarning << "Physics: static mesh: " << shape.GetError().c_str();
			return JPH::BodyID();
		}

		JPH::BodyCreationSettings body(shape.Get(), JPH::RVec3::sZero(), JPH::Quat::sIdentity(),
		                               JPH::EMotionType::Static, Layers::Static);
		body.mFriction = 0.8f;
		body.mUserData = userData;

		return world.system.GetBodyInterface().CreateAndAddBody(body, JPH::EActivation::DontActivate);
	}

};

//! A static mesh body from the collidable level polygons of one chunk, an invalid body if there are none
JPH::BodyID buildLevelChunk(World & world, short chunkX, short chunkZ) {

	MeshBuilder mesh;

	Vec2s begin(chunkX * ChunkTiles, chunkZ * ChunkTiles);
	Vec2s end(std::min<short>(begin.x + ChunkTiles, TileData::m_size.x),
	          std::min<short>(begin.y + ChunkTiles, TileData::m_size.y));

	for(auto tile : g_tiles->tilesIn(begin, end)) {
		for(const EERIEPOLY & polygon : tile.polygons()) {
			if(polygon.type & (POLY_WATER | POLY_TRANS | POLY_NOCOL)) {
				continue;
			}
			JPH::uint32 material = mesh.materialIndex(world, polygonMaterial(polygon));
			JPH::uint32 v0 = mesh.addVertex(polygon.v[0].p);
			JPH::uint32 v1 = mesh.addVertex(polygon.v[1].p);
			JPH::uint32 v2 = mesh.addVertex(polygon.v[2].p);
			mesh.addTriangle(v0, v1, v2, material);
			if(polygon.type & POLY_QUAD) {
				JPH::uint32 v3 = mesh.addVertex(polygon.v[3].p);
				mesh.addTriangle(v1, v3, v2, material);
			}
		}
	}

	return mesh.createBody(world, bodyUserData(BodyKind::Level, EntityHandle()));
}

//! The game rotation of an entity model, as items and fixed entities are drawn
glm::quat modelRotation(const Anglef & angle) {
	Anglef rotation = angle;
	rotation.setYaw(MAKEANGLE(270.f - rotation.getYaw()));
	return toQuaternion(rotation);
}

//! A static mesh body of a fixed entity in its current place
JPH::BodyID buildEntityCollision(World & world, const Entity & entity) {

	const EERIE_3DOBJ & object = *entity.obj;
	glm::quat rotation = modelRotation(entity.angle);

	MeshBuilder mesh;
	JPH::uint32 material = mesh.materialIndex(world, entity.material);

	std::vector<JPH::uint32> vertices;
	vertices.reserve(object.vertexlist.size());
	for(const EERIE_VERTEX & vertex : object.vertexlist) {
		vertices.push_back(mesh.addVertex(entity.pos + rotation * (vertex.v * entity.scale)));
	}

	for(const EERIE_FACE & face : object.facelist) {
		if(face.facetype & POLY_HIDE) {
			continue;
		}
		mesh.addTriangle(vertices[size_t(face.vid[0])], vertices[size_t(face.vid[1])], vertices[size_t(face.vid[2])],
		                 material);
	}

	return mesh.createBody(world, bodyUserData(BodyKind::StaticEntity, entity.index()));
}

//! Fixed entities that block bodies: still, solid, with a model
bool isSolidFixedEntity(const Entity & entity) {
	return (entity.ioflags & IO_FIX) && !(entity.ioflags & (IO_CAMERA | IO_MARKER | IO_NO_COLLISIONS))
	       && entity.show == SHOW_FLAG_IN_SCENE && entity.obj && !entity.obj->facelist.empty()
	       && !entity.usepath && !entity.animlayer[0].cur_anim;
}

void removeBody(World & world, JPH::BodyID body) {
	if(!body.IsInvalid()) {
		JPH::BodyInterface & bodies = world.system.GetBodyInterface();
		bodies.RemoveBody(body);
		bodies.DestroyBody(body);
	}
}

} } // namespace detail::(anonymous)

JPH::PhysicsSystem & detail::system() {
	arx_assert(g_world);
	return g_world->system;
}

std::vector<detail::ContactEvent> detail::takeContactEvents() {

	std::vector<ContactEvent> events;
	if(g_world) {
		std::scoped_lock lock(g_world->contacts.mutex);
		events.swap(g_world->contacts.events);
	}

	return events;
}

void detail::ensureLevelCollision(const Vec3f & position, float radius) {

	if(!g_world || !g_tiles) {
		return;
	}

	auto tileIndex = [](const Vec3f & p) {
		Vec2i tile(glm::floor(Vec2f(p.x, p.z) * TileData::m_mul));
		return Vec2s(glm::clamp(tile, Vec2i(0), Vec2i(TileData::m_size) - Vec2i(1)));
	};
	Vec2s first = tileIndex(position - Vec3f(radius));
	Vec2s last = tileIndex(position + Vec3f(radius));

	for(short z = first.y / ChunkTiles; z <= last.y / ChunkTiles; z++) {
		for(short x = first.x / ChunkTiles; x <= last.x / ChunkTiles; x++) {
			auto key = std::make_pair(x, z);
			if(g_world->levelChunks.find(key) == g_world->levelChunks.end()) {
				g_world->levelChunks[key] = buildLevelChunk(*g_world, x, z);
			}
		}
	}

}

void detail::ensureEntityCollision(const Vec3f & position, float radius) {

	if(!g_world) {
		return;
	}

	World & world = *g_world;

	// Forget the entities that went away, moved or turned (rebuilt below if still near)
	for(auto it = world.entityBodies.begin(); it != world.entityBodies.end();) {
		const EntityCollision & collision = it->second;
		const Entity * entity = it->first;
		if(entities.get(collision.handle) != entity || !isSolidFixedEntity(*entity)
		   || entity->pos != collision.position || entity->angle != collision.angle
		   || entity->scale != collision.scale) {
			removeBody(world, collision.body);
			it = world.entityBodies.erase(it);
		} else {
			++it;
		}
	}

	for(Entity & entity : entities(IO_FIX)) {
		if(!isSolidFixedEntity(entity) || world.entityBodies.find(&entity) != world.entityBodies.end()) {
			continue;
		}
		// The origin of large entities can be far from their parts
		float extent = glm::distance(entity.bbox3D.min, entity.bbox3D.max);
		if(!closerThan(entity.pos, position, radius + std::max(extent, 200.f))) {
			continue;
		}
		EntityCollision collision;
		collision.handle = entity.index();
		collision.body = buildEntityCollision(world, entity);
		collision.position = entity.pos;
		collision.angle = entity.angle;
		collision.scale = entity.scale;
		world.entityBodies[&entity] = collision;
	}

}

void detail::clearLevelCollision() {

	if(!g_world) {
		return;
	}

	for(const auto & chunk : g_world->levelChunks) {
		removeBody(*g_world, chunk.second);
	}
	g_world->levelChunks.clear();

	for(const auto & entity : g_world->entityBodies) {
		removeBody(*g_world, entity.second.body);
	}
	g_world->entityBodies.clear();

	(void)takeContactEvents();

}

bool initPhysicsWorld() {

	if(detail::g_world) {
		return true;
	}

	JPH::RegisterDefaultAllocator();
	JPH::Trace = detail::joltTrace;
	#ifdef JPH_ENABLE_ASSERTS
	JPH::AssertFailed = detail::joltAssertFailed;
	#endif

	if(!JPH::VerifyJoltVersionID()) {
		LogError << "Physics: the Jolt library was built with other options than the game, physics disabled";
		return false;
	}

	JPH::Factory::sInstance = new JPH::Factory();
	JPH::RegisterTypes();

	auto world = std::make_unique<detail::World>();

	for(size_t i = 0; i < world->materials.size(); i++) {
		world->materials[i] = new detail::GameMaterial;
		world->materials[i]->material = Material(i);
	}
	world->contacts.materials = &world->materials;

	world->tempAllocator = std::make_unique<JPH::TempAllocatorImpl>(8 * 1024 * 1024);

	// A few workers: the game thread does most of the work, the rest of the CPU is for rendering and audio
	int threads = std::clamp(int(std::thread::hardware_concurrency()) - 2, 1, 3);
	world->jobSystem = std::make_unique<JPH::JobSystemThreadPool>(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers,
	                                                              threads);

	world->system.Init(detail::MaxBodies, 0, detail::MaxBodyPairs, detail::MaxContactConstraints,
	                   world->broadPhaseLayers, world->objectVsBroadPhase, world->objectPairs);
	world->system.SetContactListener(&world->contacts);

	// The game Y axis points down
	world->system.SetGravity(JPH::Vec3(0.f, 9.81f, 0.f));

	if(!detail::selfTest(*world)) {
		world.reset();
		JPH::UnregisterTypes();
		delete JPH::Factory::sInstance;
		JPH::Factory::sInstance = nullptr;
		return false;
	}

	detail::g_world = std::move(world);

	LogInfo << "Physics: Jolt " << JPH_VERSION_MAJOR << '.' << JPH_VERSION_MINOR << '.' << JPH_VERSION_PATCH
	        << ", " << threads << " worker thread" << (threads == 1 ? "" : "s");

	return true;
}

void shutdownPhysicsWorld() {

	if(!detail::g_world) {
		return;
	}

	clearPhysicsLevel();

	detail::g_world.reset();

	JPH::UnregisterTypes();
	delete JPH::Factory::sInstance;
	JPH::Factory::sInstance = nullptr;
}

bool isPhysicsWorldReady() noexcept {
	return detail::g_world != nullptr && config.misc.physics; // Turned off in the options: not used at all
}

void clearPhysicsLevel() {

	if(!detail::g_world) {
		return;
	}

	clearItemBodies();
	clearRagdolls();
	detail::clearNpcCollision();
	detail::clearLevelCollision();
	detail::g_world->accumulator = 0.f;
}

void updatePhysicsWorld(GameDuration frameDuration) {

	if(!detail::g_world) {
		return;
	}

	// Turned off in the options: the bodies go away once (ragdolls, items), the game's own physics takes over
	static bool s_enabled = true;
	if(!config.misc.physics) {
		if(s_enabled) {
			clearPhysicsLevel();
			s_enabled = false;
		}
		return;
	}
	s_enabled = true;

	detail::World & world = *detail::g_world;

	// The living NPCs where their animation put them
	detail::updateNpcCollision();

	if(world.system.GetNumActiveBodies(JPH::EBodyType::RigidBody) == 0) {
		world.accumulator = 0.f;
	} else {

		world.accumulator += toMsf(frameDuration) / 1000.f;

		int steps = 0;
		while(world.accumulator >= detail::StepSeconds && steps < detail::MaxStepsPerFrame) {
			JPH::EPhysicsUpdateError error = world.system.Update(detail::StepSeconds, 1, world.tempAllocator.get(),
			                                                     world.jobSystem.get());
			if(error != JPH::EPhysicsUpdateError::None) {
				LogWarning << "Physics: update error " << int(error);
			}
			world.accumulator -= detail::StepSeconds;
			steps++;
		}

		if(steps == detail::MaxStepsPerFrame) {
			world.accumulator = std::min(world.accumulator, detail::StepSeconds);
		}

	}

	updateRagdolls();
	updateItemBodies();
}

} // namespace physics

#else // !ARX_HAVE_JOLT

namespace physics {

bool initPhysicsWorld() {
	return false;
}

void shutdownPhysicsWorld() { }

bool isPhysicsWorldReady() noexcept {
	return false;
}

void clearPhysicsLevel() { }

void updatePhysicsWorld(GameDuration /* frameDuration */) { }

} // namespace physics

#endif // ARX_HAVE_JOLT
