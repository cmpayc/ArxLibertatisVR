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

#include "physics/Ragdoll.h"

#include "Configure.h"

#if ARX_HAVE_JOLT

#include "physics/JoltWorld.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Constraints/HingeConstraint.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/Ragdoll/Ragdoll.h>
#include <Jolt/Skeleton/Skeleton.h>

#include "animation/Skeleton.h"
#include "core/Config.h"
#include "core/GameTime.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/NPC.h"
#include "graphics/GraphicsTypes.h"
#include "io/log/Logger.h"
#include "math/Angle.h"
#include "math/Vector.h"

namespace physics {

namespace {

using namespace detail;

//! A world transform (game units), like the bones: point = rotation * local + position
struct Pose {

	glm::quat rotation = quat_identity();
	Vec3f position = Vec3f(0.f);

};

[[nodiscard]] Pose combine(const Pose & parent, const Pose & local) {
	return { parent.rotation * local.rotation, parent.position + parent.rotation * local.position };
}

[[nodiscard]] Pose relative(const Pose & parent, const Pose & child) {
	glm::quat inverse = glm::conjugate(parent.rotation);
	return { inverse * child.rotation, inverse * (child.position - parent.position) };
}

struct RagdollInstance {

	Entity * entity = nullptr;
	EntityHandle handle;

	//! The bone that holds the ragdoll together (the largest top level bone)
	VertexGroupId root;

	//! For each bone: its joint (body) in the ragdoll, -1 if the bone moves rigidly with its anchor
	std::vector<int> bodyOfBone;

	//! For each joint (body) of the ragdoll: its bone
	std::vector<VertexGroupId> boneOfBody;

	//! For each bone without a body: the nearest ancestor with a body and the pose relative to it
	std::vector<VertexGroupId> anchorOfBone;
	std::vector<Pose> anchorOffset;

	//! The current world pose of each bone
	std::vector<Pose> pose;

	//! The simulated bodies, null once the ragdoll came to rest (the pose stays)
	JPH::Ref<JPH::Ragdoll> ragdoll;

	//! To create the bodies again when something pushes the corpse (see wakeRagdolls)
	JPH::Ref<JPH::RagdollSettings> settings;
	JPH::CollisionGroup::GroupID group = 0;

	//! Something that pushes bodies was near until then: the bodies stay even while they rest
	GameInstant nearUntil;

	GameInstant start;
	Vec3f startPosition = Vec3f(0.f);

};

std::vector<std::unique_ptr<RagdollInstance>> g_ragdolls;

JPH::CollisionGroup::GroupID g_nextGroup = 0;

//! Bones with fewer vertices or a smaller (second largest) extent than this move with their parent
constexpr size_t MinBodyVertices = 8;
constexpr float MinBodyExtent = 0.04f; // m

//! Points of the convex hulls (the vertices are sampled down to this)
constexpr size_t MaxHullPoints = 128;

//! Bones heavier than this share of the whole body are part of the trunk: stiffer joints
constexpr float TrunkMassShare = 0.2f;

//! The simulation of a ragdoll stops after this time even if it did not come to rest
constexpr GameDuration MaxSimulationTime = 12s;

//! Level collision is needed this far (units) around the ragdoll
constexpr float LevelRadius = 400.f;

//! A ragdoll farther than this (units) from where it started exploded: it stops
constexpr float MaxTravel = 2000.f;

//! How fast the killing hit pushes the body away from the killer (m/s)
constexpr float DeathPushSpeed = 1.2f;

//! Brutal mode ([misc] brutal_mode): how fast the player's killing hit throws the body away and up (m/s)
constexpr float BrutalPushSpeed = 4.5f;
constexpr float BrutalLiftSpeed = 1.5f;

[[nodiscard]] RagdollInstance * findRagdoll(const Entity & entity) {
	for(const auto & instance : g_ragdolls) {
		if(instance->entity == &entity && instance->handle == entity.index()) {
			return instance.get();
		}
	}
	return nullptr;
}

[[nodiscard]] Pose bonePose(const Bone & bone) {
	return { glm::normalize(bone.anim.quat), bone.anim.trans };
}

[[nodiscard]] JPH::Mat44 toJoltMatrix(const Pose & pose) {
	return JPH::Mat44::sRotationTranslation(toJolt(pose.rotation).Normalized(), toJolt(pose.position));
}

/*!
 * The vertices of a model that are still on it: used by a face that is not hidden (cut off parts are hidden, see
 * Dismemberment.cpp)
 */
std::vector<bool> getVisibleVertices(const EERIE_3DOBJ & object) {
	std::vector<bool> visible(object.vertexlist.size(), false);
	for(const EERIE_FACE & face : object.facelist) {
		if(!(face.facetype & POLY_HIDE)) {
			for(VertexId vertex : face.vid) {
				visible[size_t(vertex)] = true;
			}
		}
	}
	return visible;
}

//! The vertices of a bone still on the model
std::vector<VertexId> getBoneVertices(const EERIE_3DOBJ & object, VertexGroupId bone,
                                      const std::vector<bool> & visible) {
	std::vector<VertexId> result;
	for(VertexId vertex : object.m_boneVertices[bone]) {
		if(size_t(vertex) < visible.size() && visible[size_t(vertex)]) {
			result.push_back(vertex);
		}
	}
	return result;
}

/*!
 * The collision shape of a bone (in its local space, meters), null if it is too small for a body of its own
 *
 * \param visible The vertices still on the model (see getVisibleVertices), null for all
 */
JPH::RefConst<JPH::Shape> createBoneShape(const EERIE_3DOBJ & object, VertexGroupId bone, float scale,
                                          const std::vector<bool> * visible = nullptr) {

	const std::vector<VertexId> vertices = visible ? getBoneVertices(object, bone, *visible)
	                                               : object.m_boneVertices[bone];
	if(vertices.size() < MinBodyVertices) {
		return nullptr;
	}

	JPH::Array<JPH::Vec3> points;
	size_t stride = (vertices.size() + MaxHullPoints - 1) / MaxHullPoints;
	Vec3f min(std::numeric_limits<float>::max());
	Vec3f max(std::numeric_limits<float>::lowest());
	for(size_t i = 0; i < vertices.size(); i += stride) {
		Vec3f p = object.vertexlocal[vertices[i]] * scale / UnitsPerMeter;
		points.push_back(JPH::Vec3(p.x, p.y, p.z));
		min = glm::min(min, p);
		max = glm::max(max, p);
	}

	Vec3f extent = max - min;
	std::sort(&extent.x, &extent.x + 3);
	if(extent[1] < MinBodyExtent) {
		return nullptr;
	}

	JPH::ConvexHullShapeSettings settings(points, 0.01f);
	JPH::ShapeSettings::ShapeResult result = settings.Create();
	if(result.HasError()) {
		return nullptr;
	}

	return result.Get();
}

/*!
 * The human skeleton (human_base: humans, goblins, ...): the bones of each real segment move as one body, with the
 * joints where the real ones are
 *
 * Built from the skeleton alone, the lower arm was split at the wrist, the hand and the finger tips (it bent in
 * several places), the elbow moved with the upper arm, one ankle had a body and the other not, and the masses came
 * from the volumes of thin hulls (a shin 17 kg, the pelvis 2 kg, a finger tip 6 g).
 */
struct HumanRig {

	enum Segment { Pelvis, Chest, Head, RightUpperArm, RightForearm, LeftUpperArm, LeftForearm,
	               RightThigh, RightShin, LeftThigh, LeftShin, SegmentCount };

	//! The bone of each segment: its origin is the joint to the parent segment
	VertexGroupId segment[SegmentCount];

	//! The bone that ends each limb segment (the wrist for the forearm, the ankle for the shin), for the hinges
	VertexGroupId rightWrist, leftWrist, rightAnkle, leftAnkle, rightHip, leftHip, chestTop;

};

//! Masses of the segments (kg) for a 70 kg body, the forearms with the hands, the shins with the feet
constexpr float HumanMass[HumanRig::SegmentCount] = { 10.f, 22.f, 5.f, 2.2f, 1.7f, 2.2f, 1.7f, 8.f, 4.5f, 8.f, 4.5f };

[[nodiscard]] VertexGroupId findBone(const EERIE_3DOBJ & object, std::string_view name) {
	for(VertexGroupId bone : object.grouplist.handles()) {
		if(object.grouplist[bone].name == name) {
			return bone;
		}
	}
	return { };
}

//! \return false if the skeleton is not the human one
[[nodiscard]] bool findHumanRig(const EERIE_3DOBJ & object, HumanRig & rig) {

	const char * names[HumanRig::SegmentCount] = { "all", "chest", "head", "right_arm", "right_elbow", "left_arm",
	                                               "left_elbow", "right_hip", "right_knee", "left_hip", "left_knee" };
	for(size_t i = 0; i < HumanRig::SegmentCount; i++) {
		rig.segment[i] = findBone(object, names[i]);
		if(!rig.segment[i]) {
			return false;
		}
	}

	rig.rightWrist = findBone(object, "right_wrist");
	rig.leftWrist = findBone(object, "left_wrist");
	rig.rightAnkle = findBone(object, "right_ankle");
	rig.leftAnkle = findBone(object, "left_ankle");
	rig.rightHip = rig.segment[HumanRig::RightThigh];
	rig.leftHip = rig.segment[HumanRig::LeftThigh];
	rig.chestTop = findBone(object, "neck");

	return rig.rightWrist && rig.leftWrist && rig.rightAnkle && rig.leftAnkle && rig.chestTop;
}

void stopSimulation(RagdollInstance & instance) {
	if(instance.ragdoll) {
		instance.ragdoll->RemoveFromPhysicsSystem();
		instance.ragdoll = nullptr;
	}
}

} // anonymous namespace

JPH::RefConst<JPH::Shape> detail::boneShape(const EERIE_3DOBJ & object, VertexGroupId bone, float scale) {
	return createBoneShape(object, bone, scale);
}

namespace {

[[nodiscard]] JPH::Vec3 toVec(const Vec3f & v) {
	return JPH::Vec3(v.x, v.y, v.z);
}

/*!
 * A swing twist joint whose swing cone is centered on a direction other than the one of the part in the rest pose
 * (the model is in a T pose, the arms do not hang down)
 */
JPH::Ref<JPH::TwoBodyConstraintSettings> createSwingTwist(JPH::Vec3 pivot, Vec3f part, Vec3f center,
                                                             Vec3f plane, float cone, float twist, float mass) {

	part = glm::normalize(part);
	center = glm::normalize(center);
	plane = glm::normalize(plane - part * glm::dot(plane, part));
	// The plane axis of the parent turns with the center of the cone
	glm::quat turn(part, center);

	JPH::Ref<JPH::SwingTwistConstraintSettings> joint = new JPH::SwingTwistConstraintSettings;
	joint->mSpace = JPH::EConstraintSpace::WorldSpace;
	joint->mPosition1 = joint->mPosition2 = JPH::RVec3(pivot);
	joint->mTwistAxis1 = toVec(center);
	joint->mPlaneAxis1 = toVec(glm::normalize(turn * plane));
	joint->mTwistAxis2 = toVec(part);
	joint->mPlaneAxis2 = toVec(plane);
	joint->mNormalHalfConeAngle = glm::radians(cone);
	joint->mPlaneHalfConeAngle = glm::radians(cone);
	joint->mTwistMinAngle = -glm::radians(twist);
	joint->mTwistMaxAngle = glm::radians(twist);
	joint->mMaxFrictionTorque = 0.5f * mass;
	return JPH::Ref<JPH::TwoBodyConstraintSettings>(joint.GetPtr());
}

/*!
 * A hinge (elbow, knee) that bends one way only: positive angles turn the part towards the bend direction
 *
 * \param part  From the joint to the end of the part (rest pose)
 * \param bend  Where the part goes when the joint bends
 */
JPH::Ref<JPH::TwoBodyConstraintSettings> createHinge(JPH::Vec3 pivot, Vec3f part, Vec3f bend, float maxAngle,
                                                   float mass) {

	part = glm::normalize(part);
	// Turning the part around this axis by a positive angle moves it towards the bend direction
	Vec3f axis = glm::normalize(glm::cross(part, bend));

	JPH::Ref<JPH::HingeConstraintSettings> joint = new JPH::HingeConstraintSettings;
	joint->mSpace = JPH::EConstraintSpace::WorldSpace;
	joint->mPoint1 = joint->mPoint2 = JPH::RVec3(pivot);
	joint->mHingeAxis1 = joint->mHingeAxis2 = toVec(axis);
	joint->mNormalAxis1 = joint->mNormalAxis2 = toVec(part);
	joint->mLimitsMin = -glm::radians(3.f);
	joint->mLimitsMax = glm::radians(maxAngle);
	joint->mMaxFrictionTorque = 0.5f * mass;
	return JPH::Ref<JPH::TwoBodyConstraintSettings>(joint.GetPtr());
}

} // anonymous namespace

/*!
 * The joint of a human segment to its parent, in the rest pose of the model (T pose, model space, meters, Y down,
 * facing -Z): anatomical limits instead of the same loose cone everywhere (the body twisted unnaturally)
 */
JPH::Ref<JPH::TwoBodyConstraintSettings> createHumanJoint(const HumanRig & rig, VertexGroupId bone, JPH::Vec3 pivot,
                                                         const std::function<Vec3f(VertexGroupId)> & restPoint,
                                                         float mass) {

	const Vec3f forward(0.f, 0.f, -1.f);
	const Vec3f down(0.f, 1.f, 0.f);
	const Vec3f side(1.f, 0.f, 0.f);
	const Vec3f joint(pivot.GetX(), pivot.GetY(), pivot.GetZ());

	auto is = [&](HumanRig::Segment segment) { return bone == rig.segment[segment]; };

	if(is(HumanRig::Chest)) {
		// The spine: bends a little, hardly twists
		return createSwingTwist(pivot, -down, -down, forward, 25.f, 15.f, mass);
	}
	if(is(HumanRig::Head)) {
		return createSwingTwist(pivot, -down, -down, forward, 35.f, 45.f, mass);
	}
	if(is(HumanRig::RightUpperArm) || is(HumanRig::LeftUpperArm)) {
		// Centered between the T pose and hanging down, a little forward
		VertexGroupId elbow = is(HumanRig::RightUpperArm) ? rig.segment[HumanRig::RightForearm]
		                                                  : rig.segment[HumanRig::LeftForearm];
		Vec3f arm = restPoint(elbow) - joint;
		Vec3f center = glm::normalize(arm) + down + forward * 0.3f;
		return createSwingTwist(pivot, arm, center, forward, 80.f, 40.f, mass);
	}
	if(is(HumanRig::RightForearm) || is(HumanRig::LeftForearm)) {
		VertexGroupId wrist = is(HumanRig::RightForearm) ? rig.rightWrist : rig.leftWrist;
		return createHinge(pivot, restPoint(wrist) - joint, forward, 145.f, mass);
	}
	if(is(HumanRig::RightThigh) || is(HumanRig::LeftThigh)) {
		// Centered forward: the leg swings far forward, little backward
		VertexGroupId knee = is(HumanRig::RightThigh) ? rig.segment[HumanRig::RightShin]
		                                              : rig.segment[HumanRig::LeftShin];
		Vec3f thigh = restPoint(knee) - joint;
		Vec3f center = glm::normalize(thigh) + forward * 0.6f;
		return createSwingTwist(pivot, thigh, center, side, 50.f, 25.f, mass);
	}
	if(is(HumanRig::RightShin) || is(HumanRig::LeftShin)) {
		VertexGroupId ankle = is(HumanRig::RightShin) ? rig.rightAnkle : rig.leftAnkle;
		return createHinge(pivot, restPoint(ankle) - joint, -forward, 140.f, mass);
	}

	return nullptr;
}

bool startRagdoll(Entity & entity, const Entity * killer) {

	if(!config.misc.ragdolls || !isPhysicsWorldReady()) {
		return false;
	}

	if(!(entity.ioflags & IO_NPC) || entity.show != SHOW_FLAG_IN_SCENE || !entity.obj
	   || !entity.obj->m_skeleton || findRagdoll(entity)) {
		return false;
	}
	
	// The bodies of the living NPC would push the ragdoll apart
	removeNpcCollision(entity);

	const EERIE_3DOBJ & object = *entity.obj;
	const Skeleton & skeleton = *object.m_skeleton;
	const size_t count = skeleton.bones.size();
	if(count < 2 || object.m_boneVertices.size() != count || object.grouplist.size() != count) {
		return false;
	}

	// The bones are only animated while the entity is visible: the pose must be the one of the last frame
	for(const Bone & bone : skeleton.bones) {
		if(!isallfinite(bone.anim.trans) || fartherThan(bone.anim.trans, entity.pos, 500.f)) {
			return false;
		}
	}

	const float scale = entity.scale;

	/*
	 * Bone 0 is never a parent: the bones under it and bone 0 itself are all top level bones placed by the
	 * animation. The ragdoll needs one tree: the top level bone with the most vertices below it becomes the root
	 * and the other top level bones hang from it.
	 */
	std::vector<size_t> subtreeVertices(count, 0);
	for(size_t i = count; i-- > 0;) {
		VertexGroupId bone(i);
		subtreeVertices[i] += object.m_boneVertices[bone].size();
		if(VertexGroupId father = skeleton.bones[bone].father) {
			subtreeVertices[size_t(father)] += subtreeVertices[i];
		}
	}
	VertexGroupId root(0);
	for(size_t i = 0; i < count; i++) {
		if(!skeleton.bones[VertexGroupId(i)].father && subtreeVertices[i] > subtreeVertices[size_t(root)]) {
			root = VertexGroupId(i);
		}
	}
	auto parentOf = [&](VertexGroupId bone) -> VertexGroupId {
		if(VertexGroupId father = skeleton.bones[bone].father) {
			return father;
		}
		return bone == root ? VertexGroupId() : root;
	};

	// Children lists to visit parents before their children
	std::vector<std::vector<VertexGroupId>> children(count);
	for(size_t i = 0; i < count; i++) {
		VertexGroupId bone(i);
		if(bone != root) {
			children[size_t(parentOf(bone))].push_back(bone);
		}
	}
	std::vector<VertexGroupId> order;
	order.reserve(count);
	order.push_back(root);
	for(size_t i = 0; i < order.size(); i++) {
		for(VertexGroupId child : children[size_t(order[i])]) {
			order.push_back(child);
		}
	}
	if(order.size() != count) {
		return false; // Not a tree
	}

	auto instance = std::make_unique<RagdollInstance>();
	instance->entity = &entity;
	instance->handle = entity.index();
	instance->root = root;
	instance->bodyOfBone.assign(count, -1);
	instance->anchorOfBone.assign(count, VertexGroupId());
	instance->anchorOffset.resize(count);
	instance->pose.resize(count);
	for(size_t i = 0; i < count; i++) {
		instance->pose[i] = bonePose(skeleton.bones[VertexGroupId(i)]);
	}

	// Rest pose in model space (meters): the joint of each bone is its origin vertex
	auto restPosition = [&](VertexGroupId bone) {
		Vec3f p = object.vertexlist[object.grouplist[bone].origin].v * scale / UnitsPerMeter;
		return JPH::Vec3(p.x, p.y, p.z);
	};

	// Parts cut off before it died (or by the killing hit) have no bodies: they were sliced off or smashed
	const std::vector<bool> visible = getVisibleVertices(object);

	auto restPoint = [&](VertexGroupId bone) {
		return object.vertexlist[object.grouplist[bone].origin].v * scale / UnitsPerMeter;
	};

	/*
	 * Human: the segments get bodies, every other bone moves with the segment it belongs to, and the shape of a
	 * segment is the hull of the vertices of all its bones
	 */
	HumanRig human;
	const bool isHuman = findHumanRig(object, human);
	std::vector<JPH::RefConst<JPH::Shape>> humanShapes(count);
	std::vector<float> humanMass(count, 0.f);
	if(isHuman) {
		std::vector<int> segmentOfBone(count, -1);
		for(size_t s = 0; s < HumanRig::SegmentCount; s++) {
			segmentOfBone[size_t(human.segment[s])] = int(s);
		}
		std::vector<std::vector<Vec3f>> points(HumanRig::SegmentCount);
		// The pelvis band: the root bone also owns some vertices all over the body (feet, shoulders)
		const float pelvisTop = restPoint(human.segment[HumanRig::Chest]).y - 0.06f;
		const float pelvisBottom = restPoint(human.rightHip).y + 0.12f;
		for(VertexGroupId bone : order) {
			VertexGroupId owner = bone;
			while(segmentOfBone[size_t(owner)] < 0) {
				owner = parentOf(owner);
			}
			int segment = segmentOfBone[size_t(owner)];
			for(VertexId vertex : getBoneVertices(object, bone, visible)) {
				Vec3f p = object.vertexlocal[vertex] * scale / UnitsPerMeter;
				if(segment == HumanRig::Pelvis && (p.y < pelvisTop || p.y > pelvisBottom)) {
					continue;
				}
				points[size_t(segment)].push_back(p);
			}
		}
		for(size_t s = 0; s < HumanRig::SegmentCount; s++) {
			VertexGroupId bone = human.segment[s];
			humanMass[size_t(bone)] = HumanMass[s] * scale * scale * scale;
			const std::vector<Vec3f> & segmentPoints = points[s];
			if(segmentPoints.size() < 4) {
				continue; // Cut off: no body (the root gets a box below)
			}
			JPH::Array<JPH::Vec3> hull;
			size_t stride = (segmentPoints.size() + MaxHullPoints - 1) / MaxHullPoints;
			for(size_t i = 0; i < segmentPoints.size(); i += stride) {
				hull.push_back(JPH::Vec3(segmentPoints[i].x, segmentPoints[i].y, segmentPoints[i].z));
			}
			JPH::ConvexHullShapeSettings settings(hull, 0.01f);
			JPH::ShapeSettings::ShapeResult result = settings.Create();
			if(!result.HasError()) {
				humanShapes[size_t(bone)] = result.Get();
			}
		}
	}

	JPH::Ref<JPH::Skeleton> joltSkeleton = new JPH::Skeleton;
	JPH::Ref<JPH::RagdollSettings> settings = new JPH::RagdollSettings;
	settings->mSkeleton = joltSkeleton;
	std::vector<float> bodyMass;
	float totalMass = 0.f;

	for(VertexGroupId bone : order) {

		JPH::RefConst<JPH::Shape> shape = isHuman ? humanShapes[size_t(bone)]
		                                          : createBoneShape(object, bone, scale, &visible);
		if(!shape && bone == root) {
			// The root holds everything together: it always has a body
			shape = new JPH::BoxShape(JPH::Vec3::sReplicate(0.05f * scale));
		}

		if(!shape) {
			// Moves with the nearest ancestor that has a body (the root has one)
			VertexGroupId anchor = parentOf(bone);
			while(instance->bodyOfBone[size_t(anchor)] < 0) {
				anchor = parentOf(anchor);
			}
			instance->anchorOfBone[size_t(bone)] = anchor;
			instance->anchorOffset[size_t(bone)] = relative(instance->pose[size_t(anchor)],
			                                                instance->pose[size_t(bone)]);
			continue;
		}

		int parentBody = -1;
		if(bone != root) {
			VertexGroupId parent = parentOf(bone);
			while(instance->bodyOfBone[size_t(parent)] < 0) {
				parent = parentOf(parent);
			}
			parentBody = instance->bodyOfBone[size_t(parent)];
		}

		int body = int(joltSkeleton->AddJoint(std::to_string(size_t(bone)), parentBody));
		instance->bodyOfBone[size_t(bone)] = body;
		instance->boneOfBody.push_back(bone);

		JPH::RagdollSettings::Part & part = settings->mParts.emplace_back();
		part.SetShape(shape);
		part.mPosition = JPH::RVec3(restPosition(bone));
		part.mRotation = JPH::Quat::sIdentity();
		part.mMotionType = JPH::EMotionType::Dynamic;
		part.mObjectLayer = Layers::Moving;
		part.mMotionQuality = JPH::EMotionQuality::LinearCast;
		part.mFriction = 0.8f;
		part.mRestitution = 0.f;
		part.mLinearDamping = 0.1f;
		part.mAngularDamping = 0.6f;

		float mass = shape->GetMassProperties().mMass;
		if(isHuman && humanMass[size_t(bone)] > 0.f) {
			// Real proportions: the volumes of the hulls are far off (thin arms, loose clothes on the legs)
			mass = humanMass[size_t(bone)];
			part.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
			part.mMassPropertiesOverride.mMass = mass;
		}
		bodyMass.push_back(mass);
		totalMass += mass;

	}

	if(instance->boneOfBody.size() < 2) {
		return false;
	}

	// The joints, now that all masses are known
	for(size_t body = 1; body < instance->boneOfBody.size(); body++) {

		VertexGroupId bone = instance->boneOfBody[body];
		int parentBody = joltSkeleton->GetJoint(int(body)).mParentJointIndex;
		VertexGroupId parent = instance->boneOfBody[size_t(parentBody)];

		JPH::Vec3 pivot = restPosition(bone);

		if(isHuman) {
			settings->mParts[body].mToParent = createHumanJoint(human, bone, pivot, restPoint, bodyMass[body]);
			if(settings->mParts[body].mToParent) {
				continue;
			}
		}

		// Twist around the line from the joint to the center of the part
		JPH::Vec3 axis = settings->mParts[body].GetShape()->GetCenterOfMass();
		if(axis.Length() < 0.01f) {
			axis = pivot - restPosition(parent);
		}
		axis = axis.Length() < 0.001f ? JPH::Vec3::sAxisY() : axis.Normalized();
		JPH::Vec3 plane = axis.GetNormalizedPerpendicular();

		JPH::Ref<JPH::SwingTwistConstraintSettings> joint = new JPH::SwingTwistConstraintSettings;
		joint->mSpace = JPH::EConstraintSpace::WorldSpace;
		joint->mPosition1 = joint->mPosition2 = JPH::RVec3(pivot);
		joint->mTwistAxis1 = joint->mTwistAxis2 = axis;
		joint->mPlaneAxis1 = joint->mPlaneAxis2 = plane;

		// The limits are around the rest pose of the model
		bool trunk = bodyMass[body] > TrunkMassShare * totalMass;
		float cone = glm::radians(trunk ? 35.f : 75.f);
		float twist = glm::radians(trunk ? 20.f : 35.f);
		joint->mNormalHalfConeAngle = cone;
		joint->mPlaneHalfConeAngle = cone;
		joint->mTwistMinAngle = -twist;
		joint->mTwistMaxAngle = twist;

		// Some friction so that the limbs do not swing like on a rope
		joint->mMaxFrictionTorque = 0.5f * bodyMass[body];

		settings->mParts[body].mToParent = joint;

	}

	// The pose of the last frame
	std::vector<JPH::Mat44> matrices;
	matrices.reserve(instance->boneOfBody.size());
	for(VertexGroupId bone : instance->boneOfBody) {
		matrices.push_back(toJoltMatrix(instance->pose[size_t(bone)]));
	}

	settings->Stabilize();
	// Parts that already touch in this pose (an arm along the body) never collide
	settings->DisableParentChildCollisions(matrices.data(), 0.02f);

	ensureLevelCollision(entity.pos, LevelRadius);
	ensureEntityCollision(entity.pos, LevelRadius);
	ensureNpcCollision(entity.pos, LevelRadius);

	instance->group = g_nextGroup++;
	JPH::Ragdoll * ragdoll = settings->CreateRagdoll(instance->group, bodyUserData(BodyKind::Ragdoll, entity.index()),
	                                                  &system());
	if(!ragdoll) {
		LogWarning << "Physics: no room for the ragdoll of " << entity.idString();
		return false;
	}
	instance->ragdoll = ragdoll;
	instance->settings = settings;
	ragdoll->SetPose(JPH::RVec3::sZero(), matrices.data());
	ragdoll->AddToPhysicsSystem(JPH::EActivation::Activate);

	if(killer && killer != &entity) {
		Vec3f push = entity.pos - killer->pos;
		push.y = 0.f;
		if(glm::length(push) > 1.f) {
			push = glm::normalize(push) * DeathPushSpeed;
			// Brutal mode: the player's killing blow throws the body much harder the same way, and up a little
			if(config.misc.brutalMode && killer == entities.player()) {
				push = glm::normalize(push) * BrutalPushSpeed + Vec3f(0.f, -BrutalLiftSpeed, 0.f); // Y points down
			}
			ragdoll->AddLinearVelocity(JPH::Vec3(push.x, push.y, push.z));
		}
	}

	instance->start = g_gameTime.now();
	instance->startPosition = entity.pos;

	LogDebug("ragdoll for " << entity.idString() << ": " << instance->boneOfBody.size() << " bodies, "
	         << count << " bones, " << totalMass << " kg");

	g_ragdolls.push_back(std::move(instance));

	return true;
}

void applyRagdollPose(Entity & entity, Skeleton & skeleton) {

	if(g_ragdolls.empty()) {
		return;
	}

	RagdollInstance * instance = findRagdoll(entity);
	if(!instance || skeleton.bones.size() != instance->pose.size() || !IsDeadNPC(entity)) {
		return;
	}

	for(size_t i = 0; i < instance->pose.size(); i++) {
		Bone & bone = skeleton.bones[VertexGroupId(i)];
		bone.anim.quat = instance->pose[i].rotation;
		bone.anim.trans = instance->pose[i].position;
	}

}

void cutRagdoll(const Entity & entity) {

	RagdollInstance * instance = findRagdoll(entity);
	if(!instance || !instance->ragdoll || !entity.obj) {
		return;
	}

	const std::vector<bool> visible = getVisibleVertices(*entity.obj);
	const JPH::BodyLockInterface & locks = system().GetBodyLockInterface();
	for(size_t body = 1; body < instance->boneOfBody.size(); body++) {
		VertexGroupId bone = instance->boneOfBody[body];
		if(getBoneVertices(*entity.obj, bone, visible).size() >= MinBodyVertices) {
			continue;
		}
		// Still held by its joint (it moves the bones of the hidden part), but it no longer touches anything
		JPH::BodyLockWrite lock(locks, instance->ragdoll->GetBodyID(int(body)));
		if(lock.Succeeded()) {
			lock.GetBody().SetIsSensor(true);
		}
	}

}

//! Create the bodies of a ragdoll that came to rest again, in its pose
bool restartSimulation(RagdollInstance & instance) {

	if(!instance.settings) {
		return false;
	}

	JPH::Ragdoll * ragdoll = instance.settings->CreateRagdoll(instance.group,
	                                                          bodyUserData(BodyKind::Ragdoll, instance.handle),
	                                                          &system());
	if(!ragdoll) {
		return false;
	}

	std::vector<JPH::Mat44> matrices;
	matrices.reserve(instance.boneOfBody.size());
	for(VertexGroupId bone : instance.boneOfBody) {
		matrices.push_back(toJoltMatrix(instance.pose[size_t(bone)]));
	}

	ensureLevelCollision(instance.entity->pos, LevelRadius);
	ensureEntityCollision(instance.entity->pos, LevelRadius);
	ensureNpcCollision(instance.entity->pos, LevelRadius);

	instance.ragdoll = ragdoll;
	ragdoll->SetPose(JPH::RVec3::sZero(), matrices.data());
	ragdoll->AddToPhysicsSystem(JPH::EActivation::Activate);
	instance.startPosition = instance.entity->pos;

	// The parts that were cut off still do not collide
	cutRagdoll(*instance.entity);

	return true;
}

void wakeRagdolls(const Vec3f & position, float radius) {

	if(!config.misc.ragdolls || !isPhysicsWorldReady()) {
		return;
	}

	// How far the body of a corpse reaches from its position (its lowest point under the root bone)
	const float BodyReach = 120.f;
	const GameDuration KeepNear = 1s;

	for(const auto & instance : g_ragdolls) {
		if(entities.get(instance->handle) != instance->entity || !IsDeadNPC(*instance->entity)
		   || fartherThan(instance->entity->pos, position, radius + BodyReach)) {
			continue;
		}
		instance->nearUntil = g_gameTime.now() + KeepNear;
		instance->start = g_gameTime.now();
		if(!instance->ragdoll) {
			restartSimulation(*instance);
		}
	}

	// Corpses without a ragdoll: loaded, or died far away: they start from the pose they lie in
	for(Entity & entity : entities(IO_NPC)) {
		if(&entity == entities.player() || !IsDeadNPC(entity) || entity.show != SHOW_FLAG_IN_SCENE
		   || !(entity.gameFlags & GFLAG_ISINTREATZONE) || !entity.obj || !entity.obj->m_skeleton
		   || fartherThan(entity.pos, position, radius + BodyReach) || findRagdoll(entity)) {
			continue;
		}
		if(startRagdoll(entity, nullptr)) {
			if(RagdollInstance * instance = findRagdoll(entity)) {
				instance->nearUntil = g_gameTime.now() + KeepNear;
			}
		}
	}

}

void updateRagdolls() {

	std::vector<JPH::Mat44> matrices;

	for(auto it = g_ragdolls.begin(); it != g_ragdolls.end();) {

		RagdollInstance & instance = **it;

		// Deleted, or alive again
		if(entities.get(instance.handle) != instance.entity || !IsDeadNPC(*instance.entity)) {
			stopSimulation(instance);
			it = g_ragdolls.erase(it);
			continue;
		}

		if(!instance.ragdoll) {
			++it;
			continue;
		}

		JPH::RVec3 offset;
		matrices.resize(instance.boneOfBody.size());
		instance.ragdoll->GetPose(offset, matrices.data());

		bool exploded = false;
		std::vector<Pose> bodies(instance.boneOfBody.size());
		for(size_t body = 0; body < bodies.size(); body++) {
			bodies[body].rotation = glm::normalize(fromJolt(matrices[body].GetQuaternion()));
			bodies[body].position = fromJolt(JPH::Vec3(offset) + matrices[body].GetTranslation());
			if(!isallfinite(bodies[body].position) || !isallfinite(Vec4f(bodies[body].rotation.x, bodies[body].rotation.y,
			                                                         bodies[body].rotation.z, bodies[body].rotation.w))
			   || fartherThan(bodies[body].position, instance.startPosition, MaxTravel)) {
				exploded = true;
			}
		}
		if(exploded) {
			LogWarning << "Physics: the ragdoll of " << instance.entity->idString() << " exploded, stopped";
			stopSimulation(instance);
			++it;
			continue;
		}

		for(size_t body = 0; body < bodies.size(); body++) {
			instance.pose[size_t(instance.boneOfBody[body])] = bodies[body];
		}
		for(size_t i = 0; i < instance.pose.size(); i++) {
			if(instance.bodyOfBone[i] < 0) {
				instance.pose[i] = combine(instance.pose[size_t(instance.anchorOfBone[i])], instance.anchorOffset[i]);
			}
		}

		// The entity follows its body: what is near it (lighting, culling, rooms, searching the corpse)
		Vec3f root = instance.pose[size_t(instance.root)].position;
		float lowest = root.y;
		for(const Pose & body : bodies) {
			lowest = std::max(lowest, body.position.y); // Y points down
		}
		instance.entity->pos = Vec3f(root.x, lowest, root.z);
		instance.entity->requestRoomUpdate = true;

		ensureLevelCollision(root, LevelRadius);
		ensureEntityCollision(root, LevelRadius);
		ensureNpcCollision(root, LevelRadius);

		// Resting bodies stay while something that pushes them is near: it wakes them up when it touches them
		bool resting = !instance.ragdoll->IsActive() && g_gameTime.now() > instance.nearUntil;
		if(resting || g_gameTime.now() - instance.start > MaxSimulationTime) {
			stopSimulation(instance);
		}

		++it;
	}

}

void clearRagdolls() {

	for(const auto & instance : g_ragdolls) {
		stopSimulation(*instance);
	}
	g_ragdolls.clear();

}

} // namespace physics

#else // !ARX_HAVE_JOLT

namespace physics {

bool startRagdoll(Entity & /* entity */, const Entity * /* killer */) {
	return false;
}

void applyRagdollPose(Entity & /* entity */, Skeleton & /* skeleton */) { }

void cutRagdoll(const Entity & /* entity */) { }

void wakeRagdolls(const Vec3f & /* position */, float /* radius */) { }

void updateRagdolls() { }

void clearRagdolls() { }

} // namespace physics

#endif // ARX_HAVE_JOLT
