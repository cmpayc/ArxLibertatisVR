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

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <thread>

// Jolt.h must come first
#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include "io/log/Logger.h"

namespace physics {

namespace {

//! Object layers: what can collide with what
namespace Layers {
	constexpr JPH::ObjectLayer Static = 0; // The level
	constexpr JPH::ObjectLayer Moving = 1; // Ragdolls, props
	constexpr JPH::ObjectLayer Count = 2;
}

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

struct World {

	BroadPhaseLayerMap broadPhaseLayers;
	ObjectVsBroadPhaseFilter objectVsBroadPhase;
	ObjectPairFilter objectPairs;

	std::unique_ptr<JPH::TempAllocatorImpl> tempAllocator;
	std::unique_ptr<JPH::JobSystemThreadPool> jobSystem;
	JPH::PhysicsSystem system;

	float accumulator = 0.f;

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

	return ok;
}

} // anonymous namespace

bool initPhysicsWorld() {

	if(g_world) {
		return true;
	}

	JPH::RegisterDefaultAllocator();
	JPH::Trace = joltTrace;
	#ifdef JPH_ENABLE_ASSERTS
	JPH::AssertFailed = joltAssertFailed;
	#endif

	if(!JPH::VerifyJoltVersionID()) {
		LogError << "Physics: the Jolt library was built with other options than the game, physics disabled";
		return false;
	}

	JPH::Factory::sInstance = new JPH::Factory();
	JPH::RegisterTypes();

	auto world = std::make_unique<World>();

	world->tempAllocator = std::make_unique<JPH::TempAllocatorImpl>(8 * 1024 * 1024);

	// A few workers: the game thread does most of the work, the rest of the CPU is for rendering and audio
	int threads = std::clamp(int(std::thread::hardware_concurrency()) - 2, 1, 3);
	world->jobSystem = std::make_unique<JPH::JobSystemThreadPool>(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers,
	                                                              threads);

	world->system.Init(MaxBodies, 0, MaxBodyPairs, MaxContactConstraints, world->broadPhaseLayers,
	                   world->objectVsBroadPhase, world->objectPairs);

	// The game Y axis points down
	world->system.SetGravity(JPH::Vec3(0.f, 9.81f, 0.f));

	if(!selfTest(*world)) {
		world.reset();
		JPH::UnregisterTypes();
		delete JPH::Factory::sInstance;
		JPH::Factory::sInstance = nullptr;
		return false;
	}

	g_world = std::move(world);

	LogInfo << "Physics: Jolt " << JPH_VERSION_MAJOR << '.' << JPH_VERSION_MINOR << '.' << JPH_VERSION_PATCH
	        << ", " << threads << " worker thread" << (threads == 1 ? "" : "s");

	return true;
}

void shutdownPhysicsWorld() {

	if(!g_world) {
		return;
	}

	g_world.reset();

	JPH::UnregisterTypes();
	delete JPH::Factory::sInstance;
	JPH::Factory::sInstance = nullptr;
}

bool isPhysicsWorldReady() noexcept {
	return g_world != nullptr;
}

void updatePhysicsWorld(GameDuration frameDuration) {

	if(!g_world) {
		return;
	}

	World & world = *g_world;

	if(world.system.GetNumBodies() == 0) {
		world.accumulator = 0.f;
		return;
	}

	world.accumulator += toMsf(frameDuration) / 1000.f;

	int steps = 0;
	while(world.accumulator >= StepSeconds && steps < MaxStepsPerFrame) {
		JPH::EPhysicsUpdateError error = world.system.Update(StepSeconds, 1, world.tempAllocator.get(),
		                                                     world.jobSystem.get());
		if(error != JPH::EPhysicsUpdateError::None) {
			LogWarning << "Physics: update error " << int(error);
		}
		world.accumulator -= StepSeconds;
		steps++;
	}

	if(steps == MaxStepsPerFrame) {
		world.accumulator = std::min(world.accumulator, StepSeconds);
	}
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

void updatePhysicsWorld(GameDuration /* frameDuration */) { }

} // namespace physics

#endif // ARX_HAVE_JOLT
