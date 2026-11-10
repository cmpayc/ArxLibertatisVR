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
#include <array>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <vector>

#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/ShapeCast.h>

#include "animation/Animation.h"
#include "core/Config.h"
#include "core/GameTime.h"
#include "game/Entity.h"
#include "game/Damage.h"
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
#include "physics/Ragdoll.h"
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
	JPH::RefConst<JPH::Shape> shape; //!< Convex parts for moving bodies, null if the model has none
	JPH::RefConst<JPH::Shape> mesh; //!< The triangles for still bodies, null if the model has none
	std::vector<Vec3f> surface; //!< Points of its surface, model space in game units (see getItemSurfacePoints)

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

//! The convex hull of points (meters), or a thin box around them if they are flat (scrolls, leaves)
JPH::RefConst<JPH::Shape> createHull(const std::vector<Vec3f> & points) {

	if(points.empty()) {
		return nullptr;
	}

	JPH::Array<JPH::Vec3> hullPoints;
	Vec3f min(std::numeric_limits<float>::max());
	Vec3f max(std::numeric_limits<float>::lowest());
	for(const Vec3f & point : points) {
		min = glm::min(min, point);
		max = glm::max(max, point);
	}
	if(points.size() <= MaxHullPoints) {
		for(const Vec3f & point : points) {
			hullPoints.push_back(JPH::Vec3(point.x, point.y, point.z));
		}
	} else {
		/*
		 * Too many points (the surface samples of a part): the farthest one in each of many directions, which keeps
		 * the corners (every n-th point would cut them off)
		 */
		const int Directions = 96;
		std::vector<size_t> extremes;
		for(int i = 0; i < Directions; i++) {
			float y = 1.f - 2.f * (float(i) + 0.5f) / float(Directions);
			float radius = std::sqrt(std::max(0.f, 1.f - y * y));
			float angle = 2.39996323f * float(i); // The golden angle: evenly over the sphere
			Vec3f direction(std::cos(angle) * radius, y, std::sin(angle) * radius);
			size_t farthest = 0;
			float best = std::numeric_limits<float>::lowest();
			for(size_t j = 0; j < points.size(); j++) {
				float along = glm::dot(points[j], direction);
				if(along > best) {
					best = along;
					farthest = j;
				}
			}
			if(std::find(extremes.begin(), extremes.end(), farthest) == extremes.end()) {
				extremes.push_back(farthest);
			}
		}
		for(size_t index : extremes) {
			hullPoints.push_back(JPH::Vec3(points[index].x, points[index].y, points[index].z));
		}
	}

	if(hullPoints.size() >= 4) {
		JPH::ConvexHullShapeSettings hull(hullPoints, 0.005f);
		JPH::ShapeSettings::ShapeResult result = hull.Create();
		if(result.IsValid()) {
			return result.Get();
		}
	}

	Vec3f center = (min + max) * 0.5f;
	Vec3f half = glm::max((max - min) * 0.5f, Vec3f(0.005f));
	JPH::RefConst<JPH::Shape> box = new JPH::BoxShape(JPH::Vec3(half.x, half.y, half.z), 0.f);
	JPH::RotatedTranslatedShapeSettings offset(JPH::Vec3(center.x, center.y, center.z), JPH::Quat::sIdentity(), box);
	JPH::ShapeSettings::ShapeResult result = offset.Create();
	return result.IsValid() ? result.Get() : nullptr;
}

//! The vertices of an item model in model space, in meters
std::vector<Vec3f> getModelPoints(const EERIE_3DOBJ & object, float scale) {
	std::vector<Vec3f> points;
	points.reserve(object.vertexlist.size());
	for(const EERIE_VERTEX & vertex : object.vertexlist) {
		points.push_back(vertex.v * scale / UnitsPerMeter);
	}
	return points;
}

//! The single convex hull around a whole item model (meters): for its mass and size (see getItemSize)
JPH::RefConst<JPH::Shape> createItemHull(const EERIE_3DOBJ & object, float scale) {
	return createHull(getModelPoints(object, scale));
}

/*!
 * Which parts of the box around a model are inside it: on its surface or enclosed by it (not reached from outside).
 * For the convex decomposition of the model (see createItemShape).
 */
class SolidVoxels {

	Vec3f m_origin = Vec3f(0.f);
	float m_size = 1.f;
	glm::ivec3 m_count = glm::ivec3(0);
	std::vector<unsigned char> m_solid;

	[[nodiscard]] size_t index(const glm::ivec3 & cell) const {
		return (size_t(cell.z) * size_t(m_count.y) + size_t(cell.y)) * size_t(m_count.x) + size_t(cell.x);
	}

	[[nodiscard]] glm::ivec3 cellOf(const Vec3f & point) const {
		return glm::clamp(glm::ivec3(glm::floor((point - m_origin) / m_size)), glm::ivec3(0), m_count - glm::ivec3(1));
	}

public:

	SolidVoxels(const std::vector<Vec3f> & points, const std::vector<std::array<size_t, 3>> & triangles) {

		Vec3f min(std::numeric_limits<float>::max());
		Vec3f max(std::numeric_limits<float>::lowest());
		for(const Vec3f & point : points) {
			min = glm::min(min, point);
			max = glm::max(max, point);
		}
		Vec3f extent = max - min;
		m_size = std::max(std::max(extent.x, std::max(extent.y, extent.z)) / 24.f, 0.01f);
		// One empty cell around the model: the outside is connected
		m_origin = min - Vec3f(m_size);
		m_count = glm::ivec3(glm::ceil(extent / m_size)) + glm::ivec3(3);
		m_solid.assign(size_t(m_count.x) * size_t(m_count.y) * size_t(m_count.z), 0);

		// The surface: points on each triangle closer than half a cell
		for(const auto & triangle : triangles) {
			const Vec3f & a = points[triangle[0]];
			const Vec3f & b = points[triangle[1]];
			const Vec3f & c = points[triangle[2]];
			float longest = std::max(glm::distance(a, b), std::max(glm::distance(b, c), glm::distance(c, a)));
			int steps = std::max(1, int(std::ceil(longest / (m_size * 0.5f))));
			for(int i = 0; i <= steps; i++) {
				for(int j = 0; i + j <= steps; j++) {
					float u = float(i) / float(steps);
					float v = float(j) / float(steps);
					m_solid[index(cellOf(a + (b - a) * u + (c - a) * v))] = 1;
				}
			}
		}

		// The outside: flood fill from a corner, what it does not reach is enclosed
		std::vector<unsigned char> outside(m_solid.size(), 0);
		std::vector<glm::ivec3> stack = { glm::ivec3(0) };
		outside[0] = 1;
		const glm::ivec3 neighbors[] = { glm::ivec3(1, 0, 0), glm::ivec3(-1, 0, 0), glm::ivec3(0, 1, 0), glm::ivec3(0, -1, 0),
		                            glm::ivec3(0, 0, 1), glm::ivec3(0, 0, -1) };
		while(!stack.empty()) {
			glm::ivec3 cell = stack.back();
			stack.pop_back();
			for(const glm::ivec3 & offset : neighbors) {
				glm::ivec3 next = cell + offset;
				if(glm::any(glm::lessThan(next, glm::ivec3(0))) || glm::any(glm::greaterThanEqual(next, m_count))) {
					continue;
				}
				size_t i = index(next);
				if(!outside[i] && !m_solid[i]) {
					outside[i] = 1;
					stack.push_back(next);
				}
			}
		}
		for(size_t i = 0; i < m_solid.size(); i++) {
			m_solid[i] = !outside[i];
		}

	}

	//! The volume (cubic meters) of the solid cells with their center in a box
	[[nodiscard]] float getVolume(const Vec3f & min, const Vec3f & max) const {
		glm::ivec3 first = cellOf(min);
		glm::ivec3 last = cellOf(max);
		size_t count = 0;
		for(int z = first.z; z <= last.z; z++) {
			for(int y = first.y; y <= last.y; y++) {
				for(int x = first.x; x <= last.x; x++) {
					Vec3f center = m_origin + (Vec3f(x, y, z) + Vec3f(0.5f)) * m_size;
					if(m_solid[index(glm::ivec3(x, y, z))] && glm::all(glm::greaterThanEqual(center, min))
					   && glm::all(glm::lessThanEqual(center, max))) {
						count++;
					}
				}
			}
		}
		return float(count) * m_size * m_size * m_size;
	}

};

/*!
 * Points all over the surface of a model, at most this far apart (also the vertices and along the edges): a part cut
 * out of them has its own shape, even where the model has long triangles (the legs of a low poly stool)
 */
std::vector<Vec3f> sampleSurface(const std::vector<Vec3f> & points,
                                 const std::vector<std::array<size_t, 3>> & triangles, float spacing) {
	std::vector<Vec3f> samples;
	for(const auto & triangle : triangles) {
		const Vec3f & a = points[triangle[0]];
		const Vec3f & b = points[triangle[1]];
		const Vec3f & c = points[triangle[2]];
		float longest = std::max(glm::distance(a, b), std::max(glm::distance(b, c), glm::distance(c, a)));
		int steps = glm::clamp(int(std::ceil(longest / spacing)), 1, 64);
		for(int i = 0; i <= steps; i++) {
			for(int j = 0; i + j <= steps; j++) {
				samples.push_back(a + (b - a) * (float(i) / float(steps)) + (c - a) * (float(j) / float(steps)));
			}
		}
	}
	return samples;
}

/*!
 * Split the surface of a model into parts whose convex hulls fill them well: a part whose hull is mostly empty (the
 * legs of a stool and the space between them) is cut in two across its longest side, until the hulls are tight
 *
 * \param samples Points of the surface of this part (see sampleSurface)
 */
void decompose(const std::vector<Vec3f> & samples, const SolidVoxels & voxels, int depth,
               std::vector<JPH::RefConst<JPH::Shape>> & parts) {

	const int MaxDepth = 4; // At most 16 parts
	const float TightFill = 0.75f; // Of the hull volume (a bench with a solid seat is 64% full)
	const float MinPartSize = 0.04f; // m

	if(samples.size() < 4) {
		return;
	}

	Vec3f min(std::numeric_limits<float>::max());
	Vec3f max(std::numeric_limits<float>::lowest());
	for(const Vec3f & sample : samples) {
		min = glm::min(min, sample);
		max = glm::max(max, sample);
	}

	JPH::RefConst<JPH::Shape> hull = createHull(samples);
	if(!hull) {
		return;
	}

	Vec3f extent = max - min;
	int axis = (extent.x >= extent.y && extent.x >= extent.z) ? 0 : (extent.y >= extent.z ? 1 : 2);
	float hullVolume = hull->GetVolume();
	if(depth < MaxDepth && extent[axis] > MinPartSize && hullVolume > 0.f
	   && voxels.getVolume(min, max) < TightFill * hullVolume) {
		float middle = (min[axis] + max[axis]) * 0.5f;
		std::vector<Vec3f> below;
		std::vector<Vec3f> above;
		for(const Vec3f & sample : samples) {
			(sample[axis] < middle ? below : above).push_back(sample);
		}
		if(below.size() >= 4 && above.size() >= 4) {
			decompose(below, voxels, depth + 1, parts);
			decompose(above, voxels, depth + 1, parts);
			return;
		}
	}

	parts.push_back(hull);
}

//! The visible triangles of a model
std::vector<std::array<size_t, 3>> getModelTriangles(const EERIE_3DOBJ & object) {
	std::vector<std::array<size_t, 3>> triangles;
	triangles.reserve(object.facelist.size());
	for(const EERIE_FACE & face : object.facelist) {
		if(!(face.facetype & POLY_HIDE)) {
			triangles.push_back({ size_t(face.vid[0]), size_t(face.vid[1]), size_t(face.vid[2]) });
		}
	}
	return triangles;
}

/*!
 * The collision shape of an item that moves (thrown, held), in model space (meters): convex parts close to its
 * model (see decompose), not one hull around it all. Moving bodies cannot have the triangles themselves.
 */
JPH::RefConst<JPH::Shape> createItemShape(const EERIE_3DOBJ & object, float scale) {

	std::vector<Vec3f> points = getModelPoints(object, scale);
	std::vector<std::array<size_t, 3>> triangles = getModelTriangles(object);
	if(points.empty() || triangles.empty()) {
		return createHull(points);
	}

	SolidVoxels voxels(points, triangles);
	Vec3f min(std::numeric_limits<float>::max());
	Vec3f max(std::numeric_limits<float>::lowest());
	for(const Vec3f & point : points) {
		min = glm::min(min, point);
		max = glm::max(max, point);
	}
	Vec3f extent = max - min;
	float spacing = std::max(std::max(extent.x, std::max(extent.y, extent.z)) / 16.f, 0.005f);
	std::vector<JPH::RefConst<JPH::Shape>> parts;
	decompose(sampleSurface(points, triangles, spacing), voxels, 0, parts);
	if(parts.empty()) {
		return createHull(points);
	}
	if(parts.size() == 1) {
		return parts.front();
	}

	JPH::StaticCompoundShapeSettings compound;
	for(const JPH::RefConst<JPH::Shape> & part : parts) {
		compound.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), part);
	}
	JPH::ShapeSettings::ShapeResult result = compound.Create();
	return result.IsValid() ? result.Get() : createHull(points);
}

//! The exact collision shape of an item that does not move (lying near a held item): its triangles (meters)
JPH::RefConst<JPH::Shape> createItemMesh(const EERIE_3DOBJ & object, float scale) {

	std::vector<Vec3f> points = getModelPoints(object, scale);
	JPH::VertexList vertices;
	vertices.reserve(points.size());
	for(const Vec3f & point : points) {
		vertices.push_back(JPH::Float3(point.x, point.y, point.z));
	}
	JPH::IndexedTriangleList triangles;
	for(const auto & triangle : getModelTriangles(object)) {
		// Both sides: the winding of the models is not reliable
		triangles.push_back(JPH::IndexedTriangle(JPH::uint32(triangle[0]), JPH::uint32(triangle[1]),
		                                         JPH::uint32(triangle[2])));
		triangles.push_back(JPH::IndexedTriangle(JPH::uint32(triangle[0]), JPH::uint32(triangle[2]),
		                                         JPH::uint32(triangle[1])));
	}
	if(triangles.empty()) {
		return nullptr;
	}

	JPH::MeshShapeSettings mesh(std::move(vertices), std::move(triangles));
	JPH::ShapeSettings::ShapeResult result = mesh.Create();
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
		// The mass from the hull around it all (also decides which items are large)
		if(JPH::RefConst<JPH::Shape> hull = createItemHull(*entity.obj, entity.scale)) {
			size.mass = itemMass(*hull);
		}
		size.shape = createItemShape(*entity.obj, entity.scale);
		size.mesh = createItemMesh(*entity.obj, entity.scale);
		const float SurfaceSpacing = 0.04f; // m
		std::vector<std::array<size_t, 3>> triangles = getModelTriangles(*entity.obj);
		size.surface = sampleSurface(getModelPoints(*entity.obj, entity.scale), triangles, SurfaceSpacing);
		if(triangles.empty()) {
			size.surface = getModelPoints(*entity.obj, entity.scale);
		}
		for(Vec3f & point : size.surface) {
			point *= UnitsPerMeter;
		}
		for(const EERIE_VERTEX & vertex : entity.obj->vertexlist) {
			size.radius = std::max(size.radius, glm::length(vertex.v) * entity.scale);
		}
	}

	return g_itemSizes[&entity] = size;
}

//! A body of an item held in a VR hand (kinematic: moved by the hand) or lying near one (static, pushed when hit)
struct ExtraBody {

	EntityHandle handle;
	JPH::BodyID body;
	Vec3f position = Vec3f(0.f);
	Anglef angle;
	unsigned long frame = 0; //!< The last update that needed it

};

std::unordered_map<const Entity *, ExtraBody> g_heldBodies;
std::unordered_map<const Entity *, ExtraBody> g_restingBodies;

//! Counts the updates (see updateItemBodies), to remove the extra bodies no longer needed
unsigned long g_updateCount = 0;

//! Items lying this far (units) from a held item get a body
constexpr float RestingRadius = 150.f;

//! A held item farther than this (units) from the hand (behind a wall) follows it again
constexpr float HeldReleaseDistance = 60.f;

void removeBody(JPH::BodyID body) {
	JPH::BodyInterface & bodies = system().GetBodyInterface();
	bodies.RemoveBody(body);
	bodies.DestroyBody(body);
}

void removeExtraBody(std::unordered_map<const Entity *, ExtraBody> & map, const Entity & entity) {
	auto it = map.find(&entity);
	if(it != map.end()) {
		removeBody(it->second.body);
		map.erase(it);
	}
}

//! Remove the extra bodies that were not needed in the last updates or whose entity went away
void removeOldExtraBodies(std::unordered_map<const Entity *, ExtraBody> & map) {
	for(auto it = map.begin(); it != map.end();) {
		if(entities.get(it->second.handle) != it->first || it->second.frame + 2 < g_updateCount) {
			removeBody(it->second.body);
			it = map.erase(it);
		} else {
			++it;
		}
	}
}

//! Start the body of an item from the state of its physics box (just launched)
bool createItemBody(Entity & entity) {

	PHYSICS_BOX_DATA & pbox = *entity.obj->pbox;

	// Its own body replaces the ones it had while held or lying near a held item
	removeExtraBody(g_heldBodies, entity);
	removeExtraBody(g_restingBodies, entity);

	const ItemSize & size = getItemSize(entity);
	JPH::RefConst<JPH::Shape> shape = size.shape;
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
	settings.mMassPropertiesOverride.mMass = size.mass;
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

void pushRestingItem(Entity & entity, const Vec3f & velocity);

/*!
 * What the items hit: collision sounds like the standard physics (at most one every 100 ms per item), heavy items
 * thrown hard stagger the NPC they hit, lying items hit hard are knocked away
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

			/*
			 * A flying item hitting a lying item hard from the side knocks it away. Falling on it does not, whatever
			 * the speed: it lands on it (a fish dropped on a plate, user).
			 */
			const float KnockSpeed = 2.f; // m/s, sideways
			if(bodyKind(other) == BodyKind::RestingItem) {
				JPH::Vec3 velocity = system().GetBodyInterface().GetLinearVelocity(item->body);
				float sideways = std::sqrt(velocity.GetX() * velocity.GetX() + velocity.GetZ() * velocity.GetZ());
				Entity * lying = entities.get(bodyEntity(other));
				if(lying && sideways >= KnockSpeed) {
					Vec3f direction = glm::normalize(Vec3f(velocity.GetX(), 0.f, velocity.GetZ()));
					pushRestingItem(*lying, direction * (sideways * UnitsPerMeter * 0.5f));
				}
			}

			if(bodyKind(other) == BodyKind::Npc && !item->staggered && item->mass >= StaggerMass
			   && event.speed >= StaggerSpeed) {
				if(Entity * npc = entities.get(bodyEntity(other))) {
					staggerNpc(*npc);
					item->staggered = true;
					/*
					 * And the least damage from the player (who throws the large items, the NPCs do not): the hit event
					 * makes the NPC fight back, like when it is struck (it was only staggered, user)
					 */
					if((npc->ioflags & IO_NPC) && npc != entities.player() && !IsDeadNPC(*npc)) {
						/*
						 * As little as possible, only for the hit: never kills (up to 5 points killed the cellmate, user),
						 * at most half of what is left
						 */
						float damage = std::min(0.01f, npc->_npcdata->lifePool.current * 0.5f);
						Vec3f position = event.position;
						// Not with the player's weapon: none of its effects (its poison was applied, user)
						damageNpc(*npc, damage, entities.player(), nullptr, DAMAGE_TYPE_NO_WEAPON, &position);
					}
				}
			}

			Material otherMaterial = event.material[1 - side];
			switch(bodyKind(other)) {
				case BodyKind::Ragdoll:
				case BodyKind::Hand:
				case BodyKind::Npc: otherMaterial = MATERIAL_FLESH; break;
				case BodyKind::Weapon: otherMaterial = MATERIAL_WEAPON; break;
				case BodyKind::Item:
				case BodyKind::HeldItem:
				case BodyKind::RestingItem:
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

//! What stops a held item: the level, fixed entities, NPCs and the items lying near it (those are pushed instead)
class HeldItemFilter final : public JPH::BodyFilter {

public:

	JPH::BodyID ignored; //!< The body of the held item itself

	bool ShouldCollideLocked(const JPH::Body & body) const override {
		if(body.GetID() == ignored) {
			return false;
		}
		BodyKind kind = bodyKind(body.GetUserData());
		return kind == BodyKind::Level || kind == BodyKind::StaticEntity || kind == BodyKind::Npc
		       || kind == BodyKind::RestingItem;
	}

};

[[nodiscard]] JPH::RMat44 getJoltTransform(const Vec3f & position, const glm::quat & rotation) {
	return JPH::RMat44::sRotationTranslation(toJolt(rotation).Normalized(), toJolt(position));
}

/*!
 * \return true if a shape placed there goes into what stops held items (more than a touch)
 * \param npc      If given: set to the living NPC it goes into, if any
 * \param contact  Where it goes into that NPC
 */
bool isPenetrating(const JPH::Shape & shape, const Vec3f & position, const glm::quat & rotation,
                   const HeldItemFilter & filter, EntityHandle * npc = nullptr, Vec3f * contact = nullptr) {
	const float Tolerance = 0.005f; // m
	JPH::RMat44 transform = getJoltTransform(position, rotation)
	                        * JPH::Mat44::sTranslation(shape.GetCenterOfMass());
	JPH::CollideShapeSettings settings;
	JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
	system().GetNarrowPhaseQuery().CollideShape(&shape, JPH::Vec3::sReplicate(1.f), transform, settings,
	                                            JPH::RVec3::sZero(), collector, { }, { }, filter);
	bool penetrating = false;
	for(const JPH::CollideShapeResult & hit : collector.mHits) {
		JPH::uint64 userData = system().GetBodyInterface().GetUserData(hit.mBodyID2);
		BodyKind kind = bodyKind(userData);
		if(kind != BodyKind::RestingItem && hit.mPenetrationDepth > Tolerance) {
			penetrating = true;
			if(!npc) {
				break;
			}
			if(kind == BodyKind::Npc && !*npc) {
				*npc = bodyEntity(userData);
				if(contact) {
					*contact = fromJolt(JPH::Vec3(hit.mContactPointOn2));
				}
			}
		}
	}
	return penetrating;
}

/*!
 * Push an item lying in the way of a held item: it flies off with this velocity (units per second), as a launched
 * item (see createItemBody)
 */
void pushRestingItem(Entity & entity, const Vec3f & velocity) {

	removeExtraBody(g_restingBodies, entity);
	launchItem(entity, velocity);
	entity.soundtime = 0;
	entity.soundcount = 0;
	entity.gameFlags &= ~GFLAG_NOCOMPUTATION;
}

/*!
 * Sweep a held item: where it stops on the way from position by motion (the fraction of the motion), and the normal
 * of what stops it (pointing back towards the item). The items lying on the way are pushed.
 *
 * \return false if nothing stops it
 */
//! A living NPC a held item ran into
struct HeldItemNpcHit {
	EntityHandle npc;
	Vec3f position = Vec3f(0.f);
	GameInstant time;
};

//! The NPC hit by the last sweeps of the held item being moved (see castHeldItem), the closest one
HeldItemNpcHit g_sweepNpcHit;
float g_sweepNpcHitFraction = 1.f;

//! The NPCs the held items ran into, until the combat takes them (see takeHeldItemNpcHit)
std::unordered_map<const Entity *, HeldItemNpcHit> g_heldItemNpcHits;

bool castHeldItem(const JPH::Shape & shape, const Vec3f & position, const glm::quat & rotation, const Vec3f & motion,
                  float seconds, const HeldItemFilter & filter, float & fraction, Vec3f & normal) {

	JPH::RShapeCast cast = JPH::RShapeCast::sFromWorldTransform(&shape, JPH::Vec3::sReplicate(1.f),
	                                                            getJoltTransform(position, rotation), toJolt(motion));
	JPH::ShapeCastSettings settings;
	settings.mUseShrunkenShapeAndConvexRadius = true;
	settings.mReturnDeepestPoint = true;
	JPH::AllHitCollisionCollector<JPH::CastShapeCollector> collector;
	system().GetNarrowPhaseQuery().CastShape(cast, settings, JPH::RVec3::sZero(), collector, { }, { }, filter);

	JPH::Vec3 direction = toJolt(motion).NormalizedOr(JPH::Vec3::sZero());
	bool stopped = false;
	fraction = 1.f;
	for(const JPH::ShapeCastResult & hit : collector.mHits) {
		// The axis points from the held item into what it hits: only when moving towards it (not out of it)
		JPH::Vec3 axis = hit.mPenetrationAxis.NormalizedOr(JPH::Vec3::sZero());
		if(axis.Dot(direction) <= 0.f) {
			continue;
		}
		JPH::uint64 userData = system().GetBodyInterface().GetUserData(hit.mBodyID2);
		/*
		 * A lying item is pushed away by a held item moving sideways or up into it, but pressing down on it does not
		 * push it into what it lies on: it holds the held item (to put a fish on a plate, user)
		 */
		bool pressing = glm::dot(glm::normalize(motion), Vec3f(0.f, 1.f, 0.f)) > 0.7f; // Y points down
		if(bodyKind(userData) == BodyKind::RestingItem && !pressing) {
			if(Entity * item = entities.get(bodyEntity(userData))) {
				// Pushed at least a little, more when hit faster
				Vec3f push = motion / std::max(seconds, 0.001f);
				float speed = glm::length(push);
				if(speed < 50.f) {
					push = (speed > 0.001f) ? push * (50.f / speed) : Vec3f(0.f, -50.f, 0.f);
				}
				pushRestingItem(*item, push);
			}
			continue;
		}
		if(hit.mFraction < fraction) {
			fraction = hit.mFraction;
			normal = Vec3f(-axis.GetX(), -axis.GetY(), -axis.GetZ());
			stopped = true;
		}
		// Hitting a living NPC with it is a strike (see VRCombat)
		if(bodyKind(userData) == BodyKind::Npc && hit.mFraction <= g_sweepNpcHitFraction) {
			g_sweepNpcHitFraction = hit.mFraction;
			g_sweepNpcHit.npc = bodyEntity(userData);
			g_sweepNpcHit.position = fromJolt(JPH::Vec3(hit.mContactPointOn2));
		}
	}

	return stopped;
}

//! The items lying near a held item get static bodies, rebuilt when they move, so that it can hit and push them
void ensureRestingItemBodies(const Entity * held, const Vec3f & position) {

	for(Entity & entity : entities(IO_ITEM)) {

		if(&entity == held || entity.show != SHOW_FLAG_IN_SCENE || !entity.obj || !entity.obj->pbox
		   || entity.obj->pbox->active == 1 || &entity == g_draggedEntity
		   || g_heldBodies.find(&entity) != g_heldBodies.end()) {
			removeExtraBody(g_restingBodies, entity);
			continue;
		}
		const ItemSize & size = getItemSize(entity);
		if(!size.shape || !closerThan(entity.pos, position, RestingRadius + size.radius)) {
			continue;
		}

		auto it = g_restingBodies.find(&entity);
		if(it != g_restingBodies.end() && (it->second.position != entity.pos || it->second.angle != entity.angle)) {
			removeBody(it->second.body);
			g_restingBodies.erase(it);
			it = g_restingBodies.end();
		}
		if(it == g_restingBodies.end()) {
			JPH::BodyCreationSettings settings(size.mesh ? size.mesh : size.shape, toJolt(entity.pos),
			                                   toJolt(getModelRotation(entity)).Normalized(), JPH::EMotionType::Static,
			                                   Layers::Static);
			settings.mUserData = bodyUserData(BodyKind::RestingItem, entity.index());
			ExtraBody body;
			body.handle = entity.index();
			body.body = system().GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::DontActivate);
			body.position = entity.pos;
			body.angle = entity.angle;
			if(body.body.IsInvalid()) {
				continue;
			}
			it = g_restingBodies.emplace(&entity, body).first;
		}
		it->second.frame = g_updateCount;

	}

}

//! A VR hand or a weapon held in it, as a kinematic capsule (see updateItemPusher)
struct ItemPusher {

	JPH::BodyID body;
	float length = 0.f; // units
	float radius = 0.f; // units
	Vec3f center = Vec3f(0.f);
	unsigned long frame = 0; //!< The last update it was moved in

};

ItemPusher g_pushers[ItemPusherCount];

//! Only the bodies of the items lying near something
class RestingItemFilter final : public JPH::BodyFilter {

public:

	bool ShouldCollideLocked(const JPH::Body & body) const override {
		return bodyKind(body.GetUserData()) == BodyKind::RestingItem;
	}

};

void removePusher(ItemPusher & pusher) {
	if(!pusher.body.IsInvalid()) {
		removeBody(pusher.body);
	}
	pusher = ItemPusher();
}

//! A capsule along a segment (meters), as Jolt capsules are along their Y axis
JPH::RefConst<JPH::Shape> createPusherShape(float length, float radius) {
	return new JPH::CapsuleShape(std::max(length * 0.5f, 0.1f) / UnitsPerMeter, std::max(radius, 0.5f) / UnitsPerMeter);
}

//! The rotation that turns the Y axis to a direction
glm::quat getRotationFromY(const Vec3f & direction) {
	const Vec3f y(0.f, 1.f, 0.f);
	float length = glm::length(direction);
	if(length < 0.0001f) {
		return quat_identity();
	}
	Vec3f to = direction / length;
	float cosine = glm::dot(y, to);
	if(cosine < -0.9999f) {
		return glm::angleAxis(glm::pi<float>(), Vec3f(1.f, 0.f, 0.f));
	}
	Vec3f axis = glm::cross(y, to);
	return glm::normalize(glm::quat(1.f + cosine, axis.x, axis.y, axis.z));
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

	g_updateCount++;
	removeOldExtraBodies(g_heldBodies);
	removeOldExtraBodies(g_restingBodies);
	for(ItemPusher & pusher : g_pushers) {
		if(!pusher.body.IsInvalid() && pusher.frame + 2 < g_updateCount) {
			removePusher(pusher); // Not moved any more (out of VR, a cutscene)
		}
	}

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
		// It lands on the items lying near it (a fish dropped on a plate), and knocks them away (see handleContacts)
		ensureRestingItemBodies(entity, entity->pos);

		++it;
	}

}

void clearItemBodies() {

	for(const ItemBody & item : g_items) {
		removeItemBody(item);
	}
	g_items.clear();
	for(const auto & extra : g_heldBodies) {
		removeBody(extra.second.body);
	}
	g_heldBodies.clear();
	for(const auto & extra : g_restingBodies) {
		removeBody(extra.second.body);
	}
	g_restingBodies.clear();
	for(ItemPusher & pusher : g_pushers) {
		removePusher(pusher);
	}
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

	/*
	 * Not decoration: items that cannot be used or taken (the stools of a tavern) did not block anyone in the game,
	 * and they cannot be grabbed out of the way (user)
	 */
	if(!(item.gameFlags & GFLAG_INTERACTIVITY)) {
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

const std::vector<Vec3f> & getItemSurfacePoints(const Entity & item) {
	return getItemSize(item).surface;
}

bool constrainHeldItem(Entity & item, Vec3f & position, glm::quat & rotation, float seconds) {

	if(!config.misc.joltItemPhysics || !isPhysicsWorldReady() || !(item.ioflags & IO_ITEM) || !item.obj) {
		return false;
	}
	const ItemSize & size = getItemSize(item);
	if(!size.shape) {
		return false;
	}
	const JPH::Shape & shape = *size.shape;

	// Where it is now: where it was held in the last frame
	const Vec3f start = item.pos;
	const glm::quat startRotation = getModelRotation(item);

	ensureLevelCollision(start, CollisionRadius);
	ensureEntityCollision(start, CollisionRadius);
	ensureNpcCollision(start, CollisionRadius);
	ensureRestingItemBodies(&item, start);
	wakeRagdolls(start, size.radius); // It pushes the corpses it touches

	// Its kinematic body, moved with the hand: it pushes flying items and ragdolls
	JPH::BodyInterface & bodies = system().GetBodyInterface();
	auto it = g_heldBodies.find(&item);
	if(it != g_heldBodies.end() && it->second.handle != item.index()) {
		removeBody(it->second.body);
		g_heldBodies.erase(it);
		it = g_heldBodies.end();
	}
	if(it == g_heldBodies.end()) {
		removeExtraBody(g_restingBodies, item);
		JPH::BodyCreationSettings settings(size.shape, toJolt(start), toJolt(startRotation).Normalized(),
		                                   JPH::EMotionType::Kinematic, Layers::Moving);
		settings.mUserData = bodyUserData(BodyKind::HeldItem, item.index());
		ExtraBody body;
		body.handle = item.index();
		body.body = bodies.CreateAndAddBody(settings, JPH::EActivation::Activate);
		if(body.body.IsInvalid()) {
			return false;
		}
		it = g_heldBodies.emplace(&item, body).first;
	}
	ExtraBody & held = it->second;
	held.frame = g_updateCount;

	HeldItemFilter filter;
	filter.ignored = held.body;

	bool stopped = false;

	// Far from the hand (it went through a wall, or the player teleported): it follows the hand again
	if(closerThan(start, position, HeldReleaseDistance)) {

		g_sweepNpcHit = HeldItemNpcHit();
		g_sweepNpcHitFraction = 1.f;

		/*
		 * A rotation that turns it into something is not done. Turning it into an NPC hits him: swung with both hands
		 * an object mostly turns around the hands, its far end hit NPCs without a hit (9 of 10 missed with a stool,
		 * user).
		 */
		EntityHandle rotationNpc;
		Vec3f rotationContact(0.f);
		if(isPenetrating(shape, start, rotation, filter, &rotationNpc, &rotationContact)
		   && !isPenetrating(shape, start, startRotation, filter)) {
			rotation = startRotation;
			stopped = true;
			if(rotationNpc) {
				g_sweepNpcHit.npc = rotationNpc;
				g_sweepNpcHit.position = rotationContact;
				g_sweepNpcHitFraction = 0.f;
			}
		}

		// Moved until it touches something, then along it
		Vec3f current = start;
		Vec3f motion = position - start;
		for(int i = 0; i < 3 && glm::length(motion) > 0.01f; i++) {
			float fraction;
			Vec3f normal;
			if(!castHeldItem(shape, current, rotation, motion, seconds, filter, fraction, normal)) {
				current += motion;
				break;
			}
			stopped = true;
			float length = glm::length(motion);
			current += motion / length * std::max(fraction * length - 0.2f, 0.f); // 2 mm before the contact
			Vec3f rest = motion * (1.f - fraction);
			motion = rest - normal * glm::dot(rest, normal);
		}
		position = current;

		if(g_sweepNpcHit.npc) {
			g_sweepNpcHit.time = g_gameTime.now();
			g_heldItemNpcHits[&item] = g_sweepNpcHit;
		}

	}

	bodies.SetPositionAndRotation(held.body, toJolt(position), toJolt(rotation).Normalized(),
	                              JPH::EActivation::Activate);
	bodies.SetLinearVelocity(held.body, toJolt((position - start) / std::max(seconds, 0.001f)));

	return stopped;
}

bool takeHeldItemNpcHit(const Entity & item, EntityHandle & npc, Vec3f & position) {

	auto it = g_heldItemNpcHits.find(&item);
	if(it == g_heldItemNpcHits.end()) {
		return false;
	}
	HeldItemNpcHit hit = it->second;
	g_heldItemNpcHits.erase(it);

	// Only a recent one: the combat takes them every frame while the item is held
	if(g_gameTime.now() - hit.time > 200ms) {
		return false;
	}
	npc = hit.npc;
	position = hit.position;
	return true;
}

void releaseHeldItem(const Entity & item) {
	g_heldItemNpcHits.erase(&item);
	if(isPhysicsWorldReady()) {
		removeExtraBody(g_heldBodies, item);
	}
}

bool launchItem(Entity & item, const Vec3f & velocity) {

	if(!config.misc.joltItemPhysics || !isPhysicsWorldReady() || !item.obj || !item.obj->pbox) {
		return false;
	}

	const float MaxSpeed = 1500.f; // units per second
	Vec3f limited = velocity;
	float speed = glm::length(limited);
	if(speed > MaxSpeed) {
		limited *= MaxSpeed / speed;
	}

	EERIE_PHYSICS_BOX_Launch(item.obj, item.pos, item.angle, Vec3f(0.f));
	// In the units of the standard physics: createItemBody converts them back to exactly this velocity
	Vec3f standard = limited / (StandardTimeScale * std::max(item.rubber, 0.01f));
	for(PhysicsParticle & particle : item.obj->pbox->vert) {
		particle.velocity = standard;
	}

	return true;
}

void updateItemPusher(size_t index, bool valid, const Vec3f & from, const Vec3f & to, float radius, float seconds) {

	if(index >= ItemPusherCount || !isPhysicsWorldReady()) {
		return;
	}
	ItemPusher & pusher = g_pushers[index];
	if(!valid || !config.misc.joltItemPhysics) {
		removePusher(pusher);
		return;
	}

	JPH::BodyInterface & bodies = system().GetBodyInterface();
	const float length = glm::distance(from, to);
	const Vec3f center = (from + to) * 0.5f;
	const glm::quat rotation = getRotationFromY(to - from);
	const bool weapon = (index >= 2);

	Vec3f velocity(0.f);
	if(pusher.body.IsInvalid()) {
		JPH::BodyCreationSettings settings(createPusherShape(length, radius), toJolt(center), toJolt(rotation),
		                                   JPH::EMotionType::Kinematic, Layers::Moving);
		settings.mUserData = bodyUserData(weapon ? BodyKind::Weapon : BodyKind::Hand, EntityHandle());
		pusher.body = bodies.CreateAndAddBody(settings, JPH::EActivation::Activate);
		if(pusher.body.IsInvalid()) {
			return;
		}
	} else {
		if(glm::abs(length - pusher.length) > 1.f || pusher.radius != radius) {
			bodies.SetShape(pusher.body, createPusherShape(length, radius), false, JPH::EActivation::Activate);
		}
		velocity = (center - pusher.center) / std::max(seconds, 0.001f);
		if(glm::length(velocity) > 2000.f) {
			velocity = Vec3f(0.f); // A jump (teleport, turning the play space), not a swing
		}
	}
	bodies.SetPositionAndRotation(pusher.body, toJolt(center), toJolt(rotation), JPH::EActivation::Activate);
	bodies.SetLinearVelocity(pusher.body, toJolt(velocity));
	pusher.length = length;
	pusher.radius = radius;
	pusher.center = center;
	pusher.frame = g_updateCount;

	// The items lying around it get bodies, those it moves into are launched with its velocity
	ensureLevelCollision(center, CollisionRadius);
	ensureRestingItemBodies(nullptr, center);
	// The corpses it touches move: their ragdolls get their bodies back
	wakeRagdolls(center, length * 0.5f + radius);
	// Units per second: resting a hand on an item, or reaching for it to grab it, does not move it
	const float MinPushSpeed = weapon ? 20.f : 60.f;
	if(glm::length(velocity) < MinPushSpeed) {
		return;
	}
	JPH::RefConst<JPH::Shape> shape = createPusherShape(length, radius);
	JPH::RMat44 transform = getJoltTransform(center, rotation) * JPH::Mat44::sTranslation(shape->GetCenterOfMass());
	JPH::CollideShapeSettings settings;
	JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
	RestingItemFilter filter;
	system().GetNarrowPhaseQuery().CollideShape(shape, JPH::Vec3::sReplicate(1.f), transform, settings,
	                                            JPH::RVec3::sZero(), collector, { }, { }, filter);
	for(const JPH::CollideShapeResult & hit : collector.mHits) {
		if(Entity * item = entities.get(bodyEntity(bodies.GetUserData(hit.mBodyID2)))) {
			pushRestingItem(*item, velocity);
		}
	}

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

const std::vector<Vec3f> & getItemSurfacePoints(const Entity & /* item */) {
	static const std::vector<Vec3f> none;
	return none;
}

bool constrainHeldItem(Entity & /* item */, Vec3f & /* position */, glm::quat & /* rotation */,
                       float /* seconds */) {
	return false;
}

bool takeHeldItemNpcHit(const Entity & /* item */, EntityHandle & /* npc */, Vec3f & /* position */) {
	return false;
}

void releaseHeldItem(const Entity & /* item */) { }

bool launchItem(Entity & /* item */, const Vec3f & /* velocity */) {
	return false;
}

void updateItemPusher(size_t /* index */, bool /* valid */, const Vec3f & /* from */, const Vec3f & /* to */,
                      float /* radius */, float /* seconds */) { }

} // namespace physics

#endif // ARX_HAVE_JOLT
