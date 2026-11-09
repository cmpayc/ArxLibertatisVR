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

#include "vr/VRBody.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/quaternion.hpp>

#include "animation/AnimationRender.h"
#include "animation/Skeleton.h"
#include "core/Config.h"
#include "core/Core.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/Equipment.h"
#include "game/Player.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Math.h"
#include "graphics/Raycast.h"
#include "io/log/Logger.h"
#include "physics/ItemPhysics.h"
#include "physics/NpcCollision.h"
#include "scene/Object.h"
#include "vr/VRCamera.h"
#include "vr/VRCombat.h"
#include "vr/VRControls.h"
#include "vr/VRGrab.h"
#include "vr/VRMath.h"
#include "vr/VRSystem.h"


namespace {

//! A middle, ring or little finger with its own bones, see splitFingers
struct FingerBones {
	VertexGroupId middle; //!< Middle phalanx, a child of the fingers tip bone
	VertexGroupId tip;    //!< Last phalanx
};

//! A slice of the forearm that turns with a part of the hand twist, see splitForearm
struct TwistBone {
	VertexGroupId bone;   //!< A child of the elbow or wrist bone, at its pivot
	float twist = 0.f;    //!< Part of the forearm twist: 0 at the elbow, 1 at the wrist
};

//! The bones of one arm of the player model
struct ArmBones {
	VertexGroupId shoulder;  //!< Shoulder joint, rotates the upper arm
	VertexGroupId elbow;     //!< Elbow joint, rotates the forearm
	VertexGroupId wrist;     //!< Wrist joint
	VertexGroupId hand;      //!< Hand, parent of the fingers
	VertexGroupId indexRoot; //!< Gives the direction of the fingers
	VertexGroupId thumb;     //!< Gives the side of the thumb
	VertexGroupId indexTip;
	VertexGroupId fingersRoot; //!< Middle, ring and little fingers
	VertexGroupId fingersTip;
	std::vector<FingerBones> fingers;
	std::vector<TwistBone> twists;
	[[nodiscard]] bool valid() const { return shoulder && elbow && wrist && hand && indexRoot && thumb; }
};

struct SpineBones {
	VertexGroupId belt;  //!< Lower spine
	VertexGroupId chest; //!< Upper spine
	VertexGroupId neck;
	[[nodiscard]] bool valid() const { return belt && chest && neck; }
};

struct LegBones {
	VertexGroupId hip;
	VertexGroupId knee;
	VertexGroupId ankle;
	[[nodiscard]] bool valid() const { return hip && knee && ankle; }
};

struct BodyBones {
	const EERIE_3DOBJ * object = nullptr;
	SpineBones spine;
	ArmBones arms[VRHandCount];
	LegBones legs[VRHandCount]; //!< Left and right
};
BodyBones g_bones;

VertexGroupId findBodyGroup(const EERIE_3DOBJ & object, std::string_view name) {
	for(VertexGroupId group : object.grouplist.handles()) {
		const std::string & groupName = object.grouplist[group].name;
		// Some group names have an index prefix, e.g. "28: right_hand_fingers_root"
		if(groupName == name || (groupName.size() > name.size()
		                         && groupName.compare(groupName.size() - name.size(), name.size(), name) == 0
		                         && groupName[groupName.size() - name.size() - 1] == ' ')) {
			return group;
		}
	}
	return VertexGroupId();
}

const BodyBones & getBodyBones(const EERIE_3DOBJ & object) {

	if(g_bones.object != &object) {
		g_bones = BodyBones();
		g_bones.object = &object;
		g_bones.spine.belt = findBodyGroup(object, "belt");
		g_bones.spine.chest = findBodyGroup(object, "chest");
		g_bones.spine.neck = findBodyGroup(object, "neck");
		const char * const legSides[VRHandCount] = { "left", "right" };
		for(size_t leg = 0; leg < VRHandCount; leg++) {
			g_bones.legs[leg].hip = findBodyGroup(object, std::string(legSides[leg]) + "_hip");
			g_bones.legs[leg].knee = findBodyGroup(object, std::string(legSides[leg]) + "_knee");
			g_bones.legs[leg].ankle = findBodyGroup(object, std::string(legSides[leg]) + "_ankle");
		}
		if(!g_bones.spine.valid()) {
			LogWarning << "VR: the player model has no complete spine, it will not lean";
		}
		const char * const sides[VRHandCount] = { "left", "right" };
		for(size_t hand = 0; hand < VRHandCount; hand++) {
			std::string side = sides[hand];
			ArmBones & arm = g_bones.arms[hand];
			arm.shoulder = findBodyGroup(object, side + "_arm");
			arm.elbow = findBodyGroup(object, side + "_elbow");
			arm.wrist = findBodyGroup(object, side + "_wrist");
			arm.hand = findBodyGroup(object, side + "_hand");
			arm.indexRoot = findBodyGroup(object, side + "_hand_index_root");
			arm.thumb = findBodyGroup(object, side + "_hand_thumb");
			arm.indexTip = findBodyGroup(object, side + "_hand_index_tip");
			arm.fingersRoot = findBodyGroup(object, side + "_hand_fingers_root");
			arm.fingersTip = findBodyGroup(object, side + "_hand_fingers_tip");
			if(!arm.fingersTip) {
				arm.fingersTip = findBodyGroup(object, side + "_hand_finger_tip"); // Spelled differently in the model
			}			if(!arm.valid()) {
				LogWarning << "VR: the player model has no complete " << side << " arm, it will not follow the controller";
			}
		}
	}

	return g_bones;
}

bool isBoneDescendant(const Skeleton & skeleton, VertexGroupId bone, VertexGroupId ancestor) {
	for(VertexGroupId parent = skeleton.bones[bone].father; parent; parent = skeleton.bones[parent].father) {
		if(parent == ancestor) {
			return true;
		}
	}
	return false;
}

/*
 * Bones made longer (the arms, see solveArm): a factor of their scale in their own axes that their children do not
 * inherit, so that only these bones and the positions of their children change, not the size of the hand
 */
std::vector<Vec3f> g_boneLengths;

Vec3f getBoneLength(VertexGroupId group) {
	return (size_t(group) < g_boneLengths.size()) ? g_boneLengths[size_t(group)] : Vec3f(1.f);
}

//! Make a bone longer along its own axis towards a child, by a factor
void lengthenBone(Skeleton & skeleton, VertexGroupId group, VertexGroupId child, float factor) {
	Vec3f towards = glm::abs(skeleton.bones[child].init.trans);
	int axis = (towards.x >= towards.y && towards.x >= towards.z) ? 0 : (towards.y >= towards.z ? 1 : 2);
	if(g_boneLengths.size() < skeleton.bones.size()) {
		g_boneLengths.resize(skeleton.bones.size(), Vec3f(1.f));
	}
	Vec3f length(1.f);
	length[axis] = factor;
	Bone & bone = skeleton.bones[group];
	bone.anim.scale = bone.anim.scale / getBoneLength(group) * length;
	g_boneLengths[size_t(group)] = length;
}

//! Recompute the world transforms of all descendants of a bone after changing it (same as Cedric_ConcatenateTM)
void updateBoneDescendants(Skeleton & skeleton, VertexGroupId root) {
	for(VertexGroupId group : skeleton.bones.handles()) {
		if(!isBoneDescendant(skeleton, group, root)) {
			continue;
		}
		Bone & bone = skeleton.bones[group];
		const Bone & parent = skeleton.bones[bone.father];
		bone.anim.quat = parent.anim.quat * bone.init.quat;
		bone.anim.trans = parent.anim.trans + parent.anim.quat * (bone.init.trans * parent.anim.scale);
		// A longer parent does not make its children longer (see lengthenBone)
		Vec3f parentScale = parent.anim.scale / getBoneLength(bone.father);
		bone.anim.scale = (bone.init.scale + Vec3f(1.f)) * parentScale * getBoneLength(group);
	}
}

//! The pivot of a bone in the rest pose of the model (its bones have no rest rotation)
Vec3f getRestPivot(const Skeleton & skeleton, VertexGroupId bone) {
	Vec3f pivot(0.f);
	for(; bone; bone = skeleton.bones[bone].father) {
		pivot += skeleton.bones[bone].transinit_global;
	}
	return pivot;
}

/*!
 * The middle, ring and little fingers of the model share one root and one tip bone, and the tip bone holds the last two
 * phalanges of each finger: they could only bend at the knuckles and at one joint, all three around the same point.
 * Give each finger a bone for its middle phalanx (a child of the tip bone, where the root bone ends) and one for its
 * last phalanx. Each finger is a separate part of the mesh. The new bones come after the bones of the
 * model, so the animations of the game leave them alone, and the fingers follow the shared bones as before until
 * curlFingers bends them.
 */
void splitFingers(EERIE_3DOBJ & object, ArmBones & arm) {

	arm.fingers.clear();
	if(!object.m_skeleton || !arm.indexRoot || !arm.fingersRoot || !arm.fingersTip) {
		return;
	}
	Skeleton & skeleton = *object.m_skeleton;
	const Vec3f direction = glm::normalize(skeleton.bones[arm.indexRoot].transinit_global);

	// Each finger is a separate part of the mesh: find the vertices of both bones connected by faces
	std::map<size_t, size_t> parents;
	std::map<size_t, bool> isTip;
	for(VertexGroupId bone : { arm.fingersRoot, arm.fingersTip }) {
		for(VertexId vertex : object.m_boneVertices[bone]) {
			parents[size_t(vertex)] = size_t(vertex);
			isTip[size_t(vertex)] = (bone == arm.fingersTip);
		}
	}
	auto find = [&parents](size_t vertex) {
		while(parents[vertex] != vertex) {
			vertex = parents[vertex] = parents[parents[vertex]];
		}
		return vertex;
	};
	for(const EERIE_FACE & face : object.facelist) {
		for(size_t i = 0; i < IOPOLYVERT; i++) {
			size_t a = size_t(face.vid[i]);
			size_t b = size_t(face.vid[(i + 1) % IOPOLYVERT]);
			if(parents.count(a) && parents.count(b)) {
				parents[find(a)] = find(b);
			}
		}
	}
	std::map<size_t, std::vector<size_t>> parts;
	for(const auto & entry : parents) {
		parts[find(entry.first)].push_back(entry.first);
	}

	const Vec3f tipPivot = getRestPivot(skeleton, arm.fingersTip); // Not the group origin, see mirrorFingerRig
	std::vector<size_t> moved;

	for(auto & entry : parts) {

		std::vector<size_t> & vertices = entry.second;
		if(vertices.size() < 3) {
			continue; // The loose pivot vertex
		}
		auto along = [&](size_t vertex) { return glm::dot(object.vertexlist[VertexId(vertex)].v, direction); };
		std::sort(vertices.begin(), vertices.end(), [&](size_t a, size_t b) { return along(a) < along(b); });
		std::vector<size_t> tips;
		float rootEnd = -std::numeric_limits<float>::max();
		for(size_t vertex : vertices) {
			if(isTip[vertex]) {
				tips.push_back(vertex);
			} else {
				rootEnd = std::max(rootEnd, along(vertex));
			}
		}
		if(tips.size() < 2 || rootEnd == -std::numeric_limits<float>::max()) {
			continue;
		}

		/*
		 * The middle joint is where the root bone ends. The last joint is at the largest gap between the vertices of the
		 * tip bone 50% to 80% of the way from there to the tip: the three rings of human_base, or a denser mesh.
		 */
		const float middleJoint = (rootEnd + along(tips.front())) / 2.f;
		const float end = along(tips.back());
		if(end - middleJoint < 0.001f) {
			continue;
		}
		float lastJoint = 0.f;
		float largestGap = -1.f;
		for(size_t i = 0; i + 1 < tips.size(); i++) {
			float gap = along(tips[i + 1]) - along(tips[i]);
			float middle = (along(tips[i + 1]) + along(tips[i])) / 2.f;
			float fraction = (middle - middleJoint) / (end - middleJoint);
			if(fraction >= 0.5f && fraction <= 0.8f && gap > largestGap) {
				largestGap = gap;
				lastJoint = middle;
			}
		}
		if(largestGap < 0.f) {
			continue;
		}

		// A joint bends around the center of the finger: the vertices nearest to it along the finger
		auto center = [&](float position) {
			std::vector<size_t> nearest = vertices;
			size_t count = std::max<size_t>(3, vertices.size() / 6);
			std::partial_sort(nearest.begin(), nearest.begin() + count, nearest.end(), [&](size_t a, size_t b) {
				return std::abs(along(a) - position) < std::abs(along(b) - position);
			});
			Vec3f sum(0.f);
			for(size_t i = 0; i < count; i++) {
				sum += object.vertexlist[VertexId(nearest[i])].v;
			}
			sum /= float(count);
			return sum + direction * (position - glm::dot(sum, direction));
		};
		const Vec3f middlePivot = center(middleJoint);
		const Vec3f lastPivot = center(lastJoint);

		auto addBone = [&](VertexGroupId father, const Vec3f & pivot, const Vec3f & fatherPivot) {
			Bone bone;
			bone.father = father;
			bone.transinit_global = bone.init.trans = pivot - fatherPivot;
			bone.anim.trans = pivot;
			bone.anim.scale = Vec3f(1.f);
			skeleton.bones.push_back(bone);
			object.m_boneVertices.emplace_back();
			return skeleton.bones.last();
		};
		FingerBones finger;
		finger.middle = addBone(arm.fingersTip, middlePivot, tipPivot);
		finger.tip = addBone(finger.middle, lastPivot, middlePivot);
		for(size_t tip : tips) {
			const VertexId vertex(tip);
			bool last = along(tip) >= lastJoint;
			object.m_boneVertices[last ? finger.tip : finger.middle].push_back(vertex);
			object.vertexlocal[vertex] = object.vertexlist[vertex].v - (last ? lastPivot : middlePivot);
			moved.push_back(tip);
		}
		arm.fingers.push_back(finger);

	}

	auto & tipVertices = object.m_boneVertices[arm.fingersTip];
	tipVertices.erase(std::remove_if(tipVertices.begin(), tipVertices.end(), [&moved](VertexId vertex) {
		return std::find(moved.begin(), moved.end(), size_t(vertex)) != moved.end();
	}), tipVertices.end());

	updateBoneDescendants(skeleton, arm.fingersRoot);
}

/*!
 * The forearm of the model has two bones, and a few rings of vertices: with rigid skinning, the twist of the hand around
 * the forearm all went to the faces between two rings and stretched them (user: turning the palm up). Like the twist
 * bones of other games, give the vertices of both bones slices that turn with a part of the twist, from none at the
 * elbow to all of it at the wrist (see solveArm). The slices are children of the bone the vertices were in, at its pivot,
 * so the vertices keep their positions and follow it as before until solveArm turns them.
 */
void splitForearm(EERIE_3DOBJ & object, ArmBones & arm) {

	arm.twists.clear();
	if(!object.m_skeleton || !arm.elbow || !arm.wrist) {
		return;
	}
	Skeleton & skeleton = *object.m_skeleton;
	const Vec3f elbowPivot = object.vertexlist[object.grouplist[arm.elbow].origin].v;
	const Vec3f wristPivot = object.vertexlist[object.grouplist[arm.wrist].origin].v;
	if(glm::distance(elbowPivot, wristPivot) < 0.001f) {
		return;
	}
	const Vec3f axis = glm::normalize(wristPivot - elbowPivot);
	auto along = [&](VertexId vertex) { return glm::dot(object.vertexlist[vertex].v - elbowPivot, axis); };

	// From the ring nearest to the elbow (it meets the upper arm, which does not turn) to the wrist
	float start = std::numeric_limits<float>::max();
	float end = -std::numeric_limits<float>::max();
	for(VertexGroupId bone : { arm.elbow, arm.wrist }) {
		for(VertexId vertex : object.m_boneVertices[bone]) {
			start = std::min(start, along(vertex));
			end = std::max(end, along(vertex));
		}
	}
	if(end - start < 0.001f) {
		return;
	}

	const int Slices = 12;
	std::map<std::pair<size_t, int>, VertexGroupId> slices;
	for(VertexGroupId owner : { arm.elbow, arm.wrist }) {
		const std::vector<VertexId> vertices = object.m_boneVertices[owner]; // Adding bones moves the lists
		std::vector<VertexId> kept;
		for(VertexId vertex : vertices) {
			int slice = int(std::round((along(vertex) - start) / (end - start) * float(Slices)));
			if(slice == ((owner == arm.wrist) ? Slices : 0)) {
				kept.push_back(vertex); // Already turns as much as its bone
				continue;
			}
			VertexGroupId & bone = slices[{ size_t(owner), slice }];
			if(!bone) {
				Bone twistBone;
				twistBone.father = owner;
				twistBone.transinit_global = twistBone.init.trans = Vec3f(0.f);
				twistBone.anim.trans = (owner == arm.wrist) ? wristPivot : elbowPivot;
				twistBone.anim.scale = Vec3f(1.f);
				skeleton.bones.push_back(twistBone);
				object.m_boneVertices.emplace_back();
				bone = skeleton.bones.last();
				arm.twists.push_back({ bone, float(slice) / float(Slices) });
			}
			object.m_boneVertices[bone].push_back(vertex);
		}
		object.m_boneVertices[owner] = kept;
	}

	updateBoneDescendants(skeleton, arm.elbow);
}

/*!
 * The armor meshes put the vertices of a finger into other bones on one side than on the other: the right index tip of
 * human_plate and human_ylside holds the whole finger (its pivot 3 cm off it), the left index and fingers root of
 * human_leather_black hold nothing. Those fingers bent junky on one hand, only with armor (user). The meshes are
 * symmetric across x: such a finger gets the rig of the other hand mirrored, the pivots and which bone each vertex of the
 * hand, the finger root and tip follows.
 */
void mirrorFingerRig(EERIE_3DOBJ & object, VertexGroupId rightHand, VertexGroupId rightRoot, VertexGroupId rightTip,
                     VertexGroupId leftHand, VertexGroupId leftRoot, VertexGroupId leftTip) {

	if(!object.m_skeleton || !rightHand || !rightRoot || !rightTip || !leftHand || !leftRoot || !leftTip) {
		return;
	}
	Skeleton & skeleton = *object.m_skeleton;
	auto mirror = [](Vec3f v) { v.x = -v.x; return v; };

	// The root bone of a finger holds its first phalanx: its vertices more than 1 cm along the finger from its pivot
	auto phalanx = [&](VertexGroupId hand, VertexGroupId root) {
		Vec3f pivot = getRestPivot(skeleton, root);
		Vec3f direction = pivot - getRestPivot(skeleton, hand);
		if(glm::length(direction) < 0.001f) {
			return size_t(0);
		}
		direction = glm::normalize(direction);
		return size_t(std::count_if(object.m_boneVertices[root].begin(), object.m_boneVertices[root].end(),
		                            [&](VertexId vertex) {
			return glm::dot(object.vertexlist[vertex].v - pivot, direction) > 1.f;
		}));
	};
	size_t rightPhalanx = phalanx(rightHand, rightRoot);
	size_t leftPhalanx = phalanx(leftHand, leftRoot);
	if(std::max(rightPhalanx, leftPhalanx) < 2 || 2 * std::min(rightPhalanx, leftPhalanx) >= std::max(rightPhalanx, leftPhalanx)) {
		return; // Both or neither
	}
	const bool toLeft = (rightPhalanx > leftPhalanx);
	const VertexGroupId from[3] = { toLeft ? rightHand : leftHand, toLeft ? rightRoot : leftRoot, toLeft ? rightTip : leftTip };
	const VertexGroupId to[3] = { toLeft ? leftHand : rightHand, toLeft ? leftRoot : rightRoot, toLeft ? leftTip : rightTip };

	// Each vertex follows the bone of its mirror image, if there is one
	std::vector<VertexId> vertices[3];
	size_t total = 0;
	size_t matched = 0;
	for(size_t i = 0; i < 3; i++) {
		for(VertexId vertex : object.m_boneVertices[to[i]]) {
			const Vec3f image = mirror(object.vertexlist[vertex].v);
			size_t bone = i;
			float nearest = 0.3f; // cm
			for(size_t j = 0; j < 3; j++) {
				for(VertexId other : object.m_boneVertices[from[j]]) {
					float distance = glm::distance(object.vertexlist[other].v, image);
					if(distance < nearest) {
						nearest = distance;
						bone = j;
					}
				}
			}
			matched += (nearest < 0.3f) ? 1 : 0;
			total++;
			vertices[bone].push_back(vertex);
		}
	}
	if(matched * 3 < total * 2) {
		return; // Not symmetric (the armor meshes: 76% to 85% of the vertices)
	}

	// The pivots of the finger mirrored, the bones attached to them (the fingers tip of human_chainmail) stay in place
	std::vector<Vec3f> pivots;
	for(VertexGroupId bone : skeleton.bones.handles()) {
		pivots.push_back(getRestPivot(skeleton, bone));
	}
	pivots[size_t(to[1])] = mirror(pivots[size_t(from[1])]);
	pivots[size_t(to[2])] = mirror(pivots[size_t(from[2])]);
	for(VertexGroupId group : skeleton.bones.handles()) {
		Bone & bone = skeleton.bones[group];
		if(bone.father) {
			Vec3f offset = pivots[size_t(group)] - pivots[size_t(bone.father)];
			bone.init.trans += offset - bone.transinit_global; // The animation of this frame added to it
			bone.transinit_global = offset;
		}
	}
	for(size_t i = 0; i < 3; i++) {
		for(VertexId vertex : vertices[i]) {
			object.vertexlocal[vertex] = object.vertexlist[vertex].v - pivots[size_t(to[i])];
		}
		object.m_boneVertices[to[i]] = std::move(vertices[i]);
	}

	updateBoneDescendants(skeleton, to[0]);
}

/*!
 * The right attach point of human_leather_black is 2.5 cm above the palm, at the back of the hand: weapons and arrows
 * were held there (user). It is not part of the mesh: when the attach points of the two hands differ, both get the one
 * nearer to the palm (in the rest pose, it faces +y), mirrored.
 */
void mirrorHoldVertex(EERIE_3DOBJ & object, VertexGroupId rightHand, VertexGroupId leftHand) {

	const VertexId right = object.fastaccess.primary_attach;
	const VertexId left = object.fastaccess.left_attach;
	if(!object.m_skeleton || !rightHand || !leftHand || !right || !left) {
		return;
	}
	auto & rightVertices = object.m_boneVertices[rightHand];
	auto & leftVertices = object.m_boneVertices[leftHand];
	if(std::find(rightVertices.begin(), rightVertices.end(), right) == rightVertices.end()
	   || std::find(leftVertices.begin(), leftVertices.end(), left) == leftVertices.end()) {
		return;
	}
	const Vec3f rightPivot = getRestPivot(*object.m_skeleton, rightHand);
	const Vec3f leftPivot = getRestPivot(*object.m_skeleton, leftHand);
	Vec3f rightOffset = object.vertexlist[right].v - rightPivot;
	Vec3f leftOffset = object.vertexlist[left].v - leftPivot;
	rightOffset.x = -rightOffset.x;
	if(glm::distance(rightOffset, leftOffset) < 1.f) {
		return;
	}
	const bool toLeft = std::abs(rightOffset.y) < std::abs(leftOffset.y);
	Vec3f offset = toLeft ? rightOffset : leftOffset;
	const VertexId vertex = toLeft ? left : right;
	if(!toLeft) {
		offset.x = -offset.x;
	}
	object.vertexlist[vertex].v = (toLeft ? leftPivot : rightPivot) + offset;
	object.vertexlocal[vertex] = offset;
}

//! Shortest rotation from one unit vector to another
glm::quat rotationBetween(const Vec3f & from, const Vec3f & to) {
	float d = glm::dot(from, to);
	if(d < -0.9999f) {
		// Opposite directions: turn half way around any perpendicular axis
		Vec3f axis = glm::cross(Vec3f(1.f, 0.f, 0.f), from);
		if(glm::length(axis) < 0.001f) {
			axis = glm::cross(Vec3f(0.f, 1.f, 0.f), from);
		}
		return glm::angleAxis(glm::pi<float>(), glm::normalize(axis));
	}
	Vec3f axis = glm::cross(from, to);
	return glm::normalize(glm::quat(1.f + d, axis.x, axis.y, axis.z));
}
//! Rotate a bone in world space so that the direction to one of its children points at a target
void aimBone(Skeleton & skeleton, VertexGroupId bone, VertexGroupId child, const Vec3f & target) {
	Bone & b = skeleton.bones[bone];
	Vec3f current = skeleton.bones[child].anim.trans - b.anim.trans;
	Vec3f wanted = target - b.anim.trans;
	if(glm::length(current) < 0.001f || glm::length(wanted) < 0.001f) {
		return;
	}
	b.anim.quat = glm::normalize(rotationBetween(glm::normalize(current), glm::normalize(wanted)) * b.anim.quat);
	updateBoneDescendants(skeleton, bone);
}

//! Rotate a bone part of the way towards aiming one of its descendants at a target
void aimBonePartially(Skeleton & skeleton, VertexGroupId bone, VertexGroupId child, const Vec3f & target,
                      float amount) {
	Bone & b = skeleton.bones[bone];
	Vec3f current = skeleton.bones[child].anim.trans - b.anim.trans;
	Vec3f wanted = target - b.anim.trans;
	if(glm::length(current) < 0.001f || glm::length(wanted) < 0.001f) {
		return;
	}
	glm::quat rotation = rotationBetween(glm::normalize(current), glm::normalize(wanted));
	rotation = glm::slerp(glm::quat(1.f, 0.f, 0.f, 0.f), rotation, amount);
	b.anim.quat = glm::normalize(rotation * b.anim.quat);
	updateBoneDescendants(skeleton, bone);
}

/*!
 * Lower the hips of the model (squatting) while the feet stay where the animation put them: two-bone IK for the
 * legs, with the knees bending forwards and a little outwards. The drop is limited to how far the legs can fold.
 */
void lowerHips(Skeleton & skeleton, const LegBones (&legs)[VRHandCount], float drop) {
	
	const float MinFold = 0.3f; // Shortest hip to ankle distance, relative to the length of the leg
	
	struct Foot {
		Vec3f position;
		glm::quat orientation;
	};
	Foot feet[VRHandCount];
	for(size_t leg = 0; leg < VRHandCount; leg++) {
		if(!legs[leg].valid()) {
			return;
		}
		const Bone & hip = skeleton.bones[legs[leg].hip];
		const Bone & knee = skeleton.bones[legs[leg].knee];
		const Bone & ankle = skeleton.bones[legs[leg].ankle];
		feet[leg] = { ankle.anim.trans, ankle.anim.quat };
		float length = glm::distance(hip.anim.trans, knee.anim.trans) + glm::distance(knee.anim.trans, ankle.anim.trans);
		drop = std::min(drop, std::max(ankle.anim.trans.y - hip.anim.trans.y - length * MinFold, 0.f)); // y down
	}
	if(drop <= 0.f) {
		return;
	}
	
	for(VertexGroupId bone : skeleton.bones.handles()) {
		if(!skeleton.bones[bone].father) {
			skeleton.bones[bone].anim.trans.y += drop;
			updateBoneDescendants(skeleton, bone);
		}
	}
	
	const Vec3f forward = angleToVectorXZ(player.angle.getYaw());
	const Vec3f right = angleToVectorXZ(player.angle.getYaw() - 90.f);
	for(size_t leg = 0; leg < VRHandCount; leg++) {
		const LegBones & bones = legs[leg];
		const Vec3f hip = skeleton.bones[bones.hip].anim.trans;
		float upper = glm::distance(hip, skeleton.bones[bones.knee].anim.trans);
		float lower = glm::distance(skeleton.bones[bones.knee].anim.trans, skeleton.bones[bones.ankle].anim.trans);
		Vec3f toFoot = feet[leg].position - hip;
		float distance = glm::length(toFoot);
		if(distance < 0.001f) {
			continue;
		}
		Vec3f direction = toFoot / distance;
		distance = glm::clamp(distance, std::abs(upper - lower) + 0.1f, upper + lower - 0.1f);
		Vec3f outwards = (leg == VRHandRight) ? right : -right;
		Vec3f pole = forward + outwards * 0.3f;
		Vec3f bend = pole - direction * glm::dot(pole, direction);
		if(glm::length(bend) < 0.001f) {
			bend = forward;
		}
		bend = glm::normalize(bend);
		float cosAngle = glm::clamp((upper * upper + distance * distance - lower * lower) / (2.f * upper * distance),
		                            -1.f, 1.f);
		float sinAngle = std::sqrt(1.f - cosAngle * cosAngle);
		Vec3f knee = hip + (direction * cosAngle + bend * sinAngle) * upper;
		aimBone(skeleton, bones.hip, bones.knee, knee);
		aimBone(skeleton, bones.knee, bones.ankle, hip + direction * distance);
		// Keep the foot flat on the floor
		skeleton.bones[bones.ankle].anim.quat = feet[leg].orientation;
		updateBoneDescendants(skeleton, bones.ankle);
	}
	
}

/*!
 * Bend the spine so that the neck of the model is below and behind the eyes of the user:
 * leaning and peeking tilt the torso instead of moving the feet. The lower spine and the chest share the bend.
 */
bool solveSpine(Skeleton & skeleton, const SpineBones & spine, const LegBones (&legs)[VRHandCount], Vec3f & pivot) {

	Vec3f eyes;
	glm::mat3x3 head;
	if(!getVRHeadPose(eyes, head)) {
		return false;
	}

	/*
	 * The head turns around a pivot at the top of the neck, below and behind the eyes: looking down moves the
	 * eyes down and forwards, but not the neck. Place the neck relative to that pivot (real size, from the
	 * tracking) instead of the eyes, so that only moving the head lowers the body.
	 */
	const float trackingScale = 100.f * config.vr.worldScale;
	const Vec3f PivotFromEyes = Vec3f(0.f, 10.f, -8.f) * trackingScale / 100.f; // head space, cm
	pivot = eyes + head * PivotFromEyes;

	/*
	 * The neck joint is 17 cm below the eyes of the (scaled) model, plus the height_offset the view is raised by.
	 * It is placed further behind the eyes than in the player model
	 * (6.6 cm) so that the view is not inside the neck opening of the hidden head.
	 */
	Vec3f forward = angleToVectorXZ(player.angle.getYaw());
	// Looking straight ahead, the pivot is level with the head: this gives the same neck as relative to the eyes
	Vec3f neck = pivot + Vec3f(0.f, 17.f * getVRBodyScale() - PivotFromEyes.y + config.vr.heightOffset * 100.f, 0.f)
	             - forward * (config.vr.bodyOffset * 100.f + PivotFromEyes.z);
	
	/*
	 * The crouch animation cannot go as low as a real squat: lower the hips (the whole model, before bending the
	 * spine, so that the torso does not tip down towards a neck target below the hips) and bend the knees so that
	 * the feet stay on the floor.
	 */
	const float Tolerance = 5.f;
	{
		// Leaning keeps the neck at the length of the spine from the hips: only drop when it is closer
		const Vec3f belt = skeleton.bones[spine.belt].anim.trans;
		float spineLength = glm::distance(belt, skeleton.bones[spine.neck].anim.trans);
		float horizontal = glm::length(Vec2f(neck.x - belt.x, neck.z - belt.z));
		float vertical = std::sqrt(std::max(spineLength * spineLength - horizontal * horizontal, 0.f));
		// Standing still the head is often a few cm below the highest it has been: do not squat for that
		const float SquatTolerance = 15.f;
		float drop = neck.y + vertical - belt.y - SquatTolerance; // y points down
		if(drop > 0.f) {
			lowerHips(skeleton, legs, drop);
		}
	}
	
	aimBonePartially(skeleton, spine.belt, spine.neck, neck, 0.5f);
	aimBone(skeleton, spine.chest, spine.neck, neck);

	/*
	 * Aiming does not change the length of the spine: when the animation puts the torso far from the head (e.g.
	 * crouching while the player sits), the shoulders would stay out of reach of the hands. Move the upper body
	 * so that the neck reaches its place, ignoring small differences so that standing looks the same.
	 */
	// Small residual corrections keep the shoulders reachable without detaching
	// the torso from the planted pelvis when the requested pose is unreachable.
	const float MaxShift = 8.f * getVRBodyScale();
	Vec3f error = neck - skeleton.bones[spine.neck].anim.trans;
	float length = glm::length(error);
	if(length > Tolerance) {
		Vec3f shift = error * (std::min(length - Tolerance, MaxShift) / length);
		skeleton.bones[spine.belt].anim.trans += shift;
		updateBoneDescendants(skeleton, spine.belt);
	}

	return true;
}

/*!
 * Keyboard and mouse: the arms play the game's strike animations, at the height of the body. The game tilts the
 * torso with the view's pitch for that (ex_rotate, see ARX_PLAYER_Frame_Update), which solveSpine undoes to keep the
 * torso under the head: the strikes always went to the center (user). With a melee weapon drawn, the arms are tilted
 * at the shoulders up or down towards where the head looks instead, so that the weapon strikes there.
 */
void aimStrikesAtGaze(Skeleton & skeleton, const BodyBones & bones) {

	const float MaxTilt = 60.f; // degrees

	Vec3f eyes;
	glm::mat3x3 head;
	WeaponType type = ARX_EQUIPMENT_GetPlayerWeaponType();
	if(!isVRKeyboardMouse() || !(player.Interface & INTER_COMBATMODE) || type == WEAPON_BOW
	   || !getVRHeadPose(eyes, head)) {
		return;
	}

	Vec3f gaze = glm::normalize(head * Vec3f(0.f, 0.f, 1.f));
	float down = glm::clamp(gaze.y, -std::sin(glm::radians(MaxTilt)), std::sin(glm::radians(MaxTilt))); // y down
	Vec3f forward = angleToVectorXZ(player.angle.getYaw());
	Vec3f tilted = forward * std::sqrt(1.f - down * down) + Vec3f(0.f, down, 0.f);
	glm::quat tilt = rotationBetween(forward, tilted);

	for(const ArmBones & arm : bones.arms) {
		if(!arm.valid()) {
			continue;
		}
		Bone & shoulder = skeleton.bones[arm.shoulder];
		shoulder.anim.quat = glm::normalize(tilt * shoulder.anim.quat);
		updateBoneDescendants(skeleton, arm.shoulder);
	}

}

//! Easing of sudden jumps of the body pose, see easeBodyPose
struct BodyEasing {
	bool valid = false;
	//! Each bone relative to the head pivot, in the play space: the raw pose of the last frame
	std::vector<Vec3f> positions;
	std::vector<glm::quat> orientations;
	//! The pose shown in the last frame
	std::vector<Vec3f> shownPositions;
	std::vector<glm::quat> shownOrientations;
	//! The pose shown when the last jump happened, and how much of it is still shown
	std::vector<Vec3f> fromPositions;
	std::vector<glm::quat> fromOrientations;
	float weight = 0.f;
};
BodyEasing g_bodyEasing;

/*!
 * Sudden jumps of the body (user: instantaneous tilts and movements are annoying, like the elbows, see solveArm): the
 * animation changing, the hips dropping, the feet catching up with a step, the heading being corrected. When the spine
 * moves faster than a body does relative to the head, the pose shown before is blended out over about 0.2 s; normal
 * movement follows at once. Relative to the head and in the play space, so that the game's turns and movement, which
 * move the view with the body, are not eased. Before the arms: they are solved from the eased shoulders.
 */
void easeBodyPose(Skeleton & skeleton, const SpineBones & spine, const Vec3f & pivot) {

	const float MinJump = 2.f;         // cm in one frame
	const float MaxSpeed = 150.f;      // cm per second, followed at once
	const float MinTilt = 4.f;         // degrees in one frame
	const float MaxTurnSpeed = 240.f;  // degrees per second, followed at once
	const float EaseTime = 0.07f;      // seconds: 95% of the jump is gone after 0.2 s

	BodyEasing & easing = g_bodyEasing;
	const size_t count = skeleton.bones.size();
	const glm::mat3x3 toWorld = getVRPlaySpaceRotation();
	const glm::quat toWorldQuat = glm::normalize(glm::quat_cast(toWorld));
	const glm::mat3x3 toLocal = glm::transpose(toWorld);
	const glm::quat toLocalQuat = glm::inverse(toWorldQuat);
	std::vector<Vec3f> positions(count);
	std::vector<glm::quat> orientations(count);
	for(VertexGroupId bone : skeleton.bones.handles()) {
		positions[size_t(bone)] = toLocal * (skeleton.bones[bone].anim.trans - pivot);
		orientations[size_t(bone)] = glm::normalize(toLocalQuat * skeleton.bones[bone].anim.quat);
	}

	if(!easing.valid || easing.positions.size() != count) {
		easing = BodyEasing();
		easing.valid = true;
		easing.positions = easing.shownPositions = positions;
		easing.orientations = easing.shownOrientations = orientations;
		return;
	}

	float dt = glm::clamp(g_vr->getFrameDuration(), 0.f, 0.1f);
	bool jump = false;
	for(VertexGroupId bone : { spine.belt, spine.chest, spine.neck }) {
		size_t i = size_t(bone);
		float moved = glm::distance(positions[i], easing.positions[i]);
		glm::quat change = orientations[i] * glm::inverse(easing.orientations[i]);
		float turned = glm::degrees(2.f * std::acos(glm::clamp(std::abs(change.w), 0.f, 1.f)));
		if(moved > std::max(MinJump, MaxSpeed * dt) || turned > std::max(MinTilt, MaxTurnSpeed * dt)) {
			jump = true;
		}
	}
	easing.positions = positions;
	easing.orientations = orientations;

	if(jump) {
		easing.fromPositions = easing.shownPositions;
		easing.fromOrientations = easing.shownOrientations;
		easing.weight = 1.f;
	} else {
		easing.weight *= std::exp(-dt / EaseTime);
	}
	if(easing.weight < 0.01f) {
		easing.weight = 0.f;
		easing.shownPositions = positions;
		easing.shownOrientations = orientations;
		return;
	}

	for(VertexGroupId bone : skeleton.bones.handles()) {
		size_t i = size_t(bone);
		Vec3f position = glm::mix(positions[i], easing.fromPositions[i], easing.weight);
		glm::quat orientation = glm::normalize(glm::slerp(orientations[i], easing.fromOrientations[i], easing.weight));
		easing.shownPositions[i] = position;
		easing.shownOrientations[i] = orientation;
		skeleton.bones[bone].anim.trans = pivot + toWorld * position;
		skeleton.bones[bone].anim.quat = glm::normalize(toWorldQuat * orientation);
	}

}

//! Orthonormal frame from a primary direction and a secondary direction
glm::mat3x3 makeBodyFrame(const Vec3f & primary, const Vec3f & secondary) {
	Vec3f x = glm::normalize(primary);
	Vec3f z = glm::normalize(glm::cross(x, secondary));
	Vec3f y = glm::cross(z, x);
	return glm::mat3x3(x, y, z);
}

/*
 * How the hand sits on the controller, in the controller grip frame (OpenXR basis: x right, y up, z backward).
 * The wrist joint position relative to the grip pose is configurable: config.vr.handOffset.
 * TODO(vr) Calibrate per controller type
 */
bool g_handInWall[VRHandCount] = { false, false };
bool g_weaponInWall[VRHandCount] = { false, false };
//! The hand or its weapon touches a living NPC (see stopAtNpcBodies)
bool g_handInBody[VRHandCount] = { false, false };
//! The hand touches the weapon held in the other hand
bool g_handOnWeapon[VRHandCount] = { false, false };
//! How far each wrist is moved out of the object held in the other hand, smoothed (see collideHandsWithWeapons)
Vec3f g_heldEntityPush[VRHandCount] = { Vec3f(0.f), Vec3f(0.f) };
//! The blade of the weapon held in each hand as drawn in the last frame, from the attach point to the tip (world)
Vec3f g_weaponBase[VRHandCount];
Vec3f g_weaponTip[VRHandCount];
float g_weaponHandle[VRHandCount] = { 0.f, 0.f }; // cm the handle goes behind the weapon hand
bool g_weaponDrawn[VRHandCount] = { false, false };
//! The finger tips relative to the wrist in the last frame, in the controller frame (Arx basis), for the hand's shape
Vec3f g_fingersFromWrist[VRHandCount] = { Vec3f(0.f, 0.f, 15.f), Vec3f(0.f, 0.f, 15.f) };

//! Twist of the hand around the forearm in the last frame (degrees), to follow it past half a turn
float g_handTwist[VRHandCount] = { 0.f, 0.f };
bool g_handTwistValid[VRHandCount] = { false, false };

//! Easing of sudden elbow jumps around the shoulder to wrist line (see solveArm)
struct ElbowEasing {
	bool valid = false;
	Vec3f swing = Vec3f(0.f); //!< Direction of the elbow from that line in the last frame, in the body frame (right, y, forward)
	float offset = 0.f; //!< Degrees the elbow is still turned back towards where it was before a jump
};
ElbowEasing g_elbowEasing[VRHandCount];

//! The furthest the user has reached to each side, relative to the arm of the model at its normal size (see solveArm)
float g_sideReach[VRHandCount] = { 0.f, 0.f };

//! Signed angle (degrees) of the part of a rotation around an axis (swing-twist decomposition)
float twistAngle(const glm::quat & rotation, const Vec3f & axis) {
	float angle = glm::degrees(2.f * std::atan2(glm::dot(Vec3f(rotation.x, rotation.y, rotation.z), axis), rotation.w));
	return (angle > 180.f) ? angle - 360.f : ((angle <= -180.f) ? angle + 360.f : angle);
}

//! The angle plus or minus whole turns that is nearest to a reference (degrees)
float unwrapAngle(float angle, float reference) {
	return angle + 360.f * std::round((reference - angle) / 360.f);
}

// The wrist joint and the controller orientation of each hand of the posed model, in the world
struct WristPose {
	bool valid = false;
	Vec3f position = Vec3f(0.f);
	glm::quat gripOrientation = glm::quat(1.f, 0.f, 0.f, 0.f);
	Vec3f elbow = Vec3f(0.f);
};
WristPose g_wristPoses[VRHandCount];

// The hip joints of the posed model, in the world
bool g_hipsValid = false;
Vec3f g_hipPositions[VRHandCount];

const Vec3f FingerDirection(0.f, -0.5f, -1.f); //!< From the wrist to the knuckles
const Vec3f ThumbDirection(0.f, 1.f, 0.f);     //!< The thumb rests on top of the controller

/*!
 * Curl the fingers of the model with the controller: the grip closes the middle, ring and little fingers,
 * the trigger the index finger. Touch sensors lower the thumb and the index finger when they rest on the
 * controller. The finger animation of the game is replaced - except while holding something (see applyVRBodyIK).
 */
/*!
 * Give the fingers of one hand the pose of the other hand's fingers, mirrored (the model is symmetric across x, and its
 * bones have no rest rotation, so the mirrored rotation flips y and z)
 */
void copyMirroredFingers(Skeleton & skeleton, const ArmBones & from, const ArmBones & to) {
	
	auto copy = [&skeleton](VertexGroupId source, VertexGroupId target) {
		if(source && target) {
			const glm::quat & q = skeleton.bones[source].init.quat;
			skeleton.bones[target].init.quat = glm::quat(q.w, q.x, -q.y, -q.z);
		}
	};
	copy(from.fingersRoot, to.fingersRoot);
	copy(from.fingersTip, to.fingersTip);
	copy(from.indexRoot, to.indexRoot);
	copy(from.indexTip, to.indexTip);
	copy(from.thumb, to.thumb);
	
	updateBoneDescendants(skeleton, to.hand);
}

void curlFingers(Skeleton & skeleton, const ArmBones & arm, const VRHandState & state,
                 const ANIM_HANDLE * fistPose = nullptr, const ArmBones * fistArm = nullptr,
                 bool mirrorFist = false, bool pointing = false) {
	
	// In the rest pose of the model the palms face down (+y in model space, which points down)
	const Vec3f palm(0.f, 1.f, 0.f);
	const Vec3f fingers = glm::normalize(skeleton.bones[arm.indexRoot].transinit_global);
	const Vec3f thumb = skeleton.bones[arm.thumb].transinit_global;
	
	// Fingers bend around the line of the knuckles towards the palm, the thumb around the direction of the fingers
	Vec3f fingerAxis = glm::cross(fingers, palm);
	Vec3f thumbAxis = glm::cross(thumb - fingers * glm::dot(thumb, fingers), palm);
	if(glm::length(fingerAxis) < 0.001f || glm::length(thumbAxis) < 0.001f) {
		return;
	}
	fingerAxis = glm::normalize(fingerAxis);
	thumbAxis = glm::normalize(thumbAxis);

	// The index points straight on, unlike the line from the wrist to it (9° to the thumb): it curled to the thumb
	Vec3f indexAxis = fingerAxis;
	if(arm.indexTip) {
		Vec3f direction = skeleton.bones[arm.indexTip].transinit_global;
		Vec3f axis = glm::cross(direction, palm);
		if(glm::length(axis) > 0.001f) {
			indexAxis = glm::normalize(axis);
			// Rolled 10° around the finger: the curled index leaned towards the other fingers, now it leans to the thumb
			float thumbSide = glm::dot(glm::cross(fingers, thumb), palm) < 0.f ? -1.f : 1.f;
			indexAxis = glm::angleAxis(glm::radians(-10.f * thumbSide), glm::normalize(direction)) * indexAxis;
		}
	}

	/*
	 * The thumb touching a button bends towards the tip of the curled index, like an OK sign: 51° around this axis,
	 * measured on human_base and the enhanced player mesh. It is built from cross products of the bone directions, so
	 * it mirrors for the left hand.
	 */
	Vec3f thumbOkAxis = 0.95f * glm::cross(fingers, palm) - 0.098f * glm::cross(palm, thumb)
	                    + 0.19f * glm::cross(thumb, fingers);
	if(glm::length(thumbOkAxis) < 0.001f) {
		return;
	}
	thumbOkAxis = glm::normalize(thumbOkAxis);

	const float relaxed = 0.12f; // A slight curl even when open
	float grip = glm::mix(relaxed, 1.f, state.squeeze);
	float index = glm::mix(relaxed, 1.f, state.trigger);
	if(state.hasIndexTouch && state.indexTouch) {
		// Resting on the trigger
		index = std::max(index, 0.175f);
	}

	// With touch sensors the thumb bends while touching the controller (less without the index) and is raised otherwise
	float thumbAngle = 25.f + 15.f * state.squeeze;
	Vec3f thumbBend = thumbAxis;
	if(state.hasThumbTouch) {
		thumbAngle = state.thumbTouch ? glm::mix(15.f, 51.f, state.trigger) : 0.f;
		thumbBend = thumbOkAxis;
	}

	// Casting (the game's pose for magic): the index straight, the other fingers bent with the thumb over them
	if(pointing) {
		grip = 1.f;
		index = 0.f;
		thumbAngle = 55.f;
		thumbBend = thumbAxis;
	}
	
	/*
	 * Grip and trigger together make a fist (it punches, see VRCombat): blend into the right hand grip of the game's
	 * one-handed weapon stance (its first frame), mirrored for the left hand like copyMirroredFingers. Bending the fingers
	 * further pointed the tips down, the bare hand stance hardly bends them.
	 */
	float fist = pointing ? 0.f : std::min(state.squeeze, state.trigger);
	const EERIE_ANIM * fistAnim = (fistPose && !fistPose->anims.empty()) ? fistPose->anims[0] : nullptr;
	
	auto curl = [&](VertexGroupId bone, VertexGroupId fistBone, const Vec3f & axis, float degrees,
	                const glm::quat & fistOffset = glm::quat(1.f, 0.f, 0.f, 0.f)) {
		if(!bone) {
			return;
		}
		glm::quat rotation = glm::angleAxis(glm::radians(degrees), axis);
		// Converting an invalid handle tells the compiler it is valid: Clang then dropped the check (Android)
		size_t group = fistBone ? size_t(fistBone) : std::numeric_limits<size_t>::max();
		if(fist > 0.f && fistAnim && group < fistAnim->nb_groups() && group < fistAnim->groups.size()
		   && !fistAnim->voidgroups[group]) {
			glm::quat pose = fistAnim->groups[group].quat;
			if(mirrorFist) {
				pose = glm::quat(pose.w, pose.x, -pose.y, -pose.z);
			}
			rotation = glm::slerp(rotation, fistOffset * pose, fist);
		}
		skeleton.bones[bone].init.quat = rotation;
	};
	const ArmBones & source = fistArm ? *fistArm : arm;
	/*
	 * The middle, ring and little fingers bend at all three joints when they have their own bones (splitFingers), into
	 * an arc like the index. Otherwise the tip bone holds two phalanges: each joint stays below 90°, more at the knuckle
	 * folded them into a sharp L. They do not take the game's fist: it bends the tip 142° and folds them flat under the
	 * palm. The index curls almost like in the game's fist (69° and 97°).
	 */
	/*
	 * Around a line across the fingers from their root to their tip bone: the axis of the index made them roll up to
	 * one side. The bones are the same for every mesh, the vertices are not: the armor gloves have them as one piece.
	 */
	// The left hand is not quite a mirror of the right one (its bones point 8° to the side, not 3°): mirror the right one
	Vec3f fingersAxis = fingerAxis;
	const ArmBones & right = g_bones.arms[VRHandRight];
	const bool mirrored = (&arm == &g_bones.arms[VRHandLeft] && right.fingersTip);
	if(VertexGroupId fingersTip = mirrored ? right.fingersTip : arm.fingersTip) {
		Vec3f direction = skeleton.bones[fingersTip].transinit_global;
		if(mirrored) {
			direction.x = -direction.x;
		}
		Vec3f axis = glm::cross(direction, palm);
		if(glm::length(axis) > 0.001f) {
			fingersAxis = glm::normalize(axis);
		}
	}
	if(arm.fingers.empty()) {
		curl(arm.fingersRoot, VertexGroupId(), fingersAxis, 60.f * grip);
		curl(arm.fingersTip, VertexGroupId(), fingersAxis, 75.f * grip);
	} else {
		// The first phalanx is long: less at the knuckle (like the index) and more at the other joints rolls them up
		curl(arm.fingersRoot, VertexGroupId(), fingersAxis, 65.f * grip);
		curl(arm.fingersTip, VertexGroupId(), fingersAxis, 0.f);
		for(const FingerBones & finger : arm.fingers) {
			curl(finger.middle, VertexGroupId(), fingersAxis, 100.f * grip);
			curl(finger.tip, VertexGroupId(), fingersAxis, 75.f * grip);
		}
	}
	curl(arm.indexRoot, source.indexRoot, indexAxis, 70.f * index);
	curl(arm.indexTip, source.indexTip, indexAxis, 90.f * index);
	// The thumb of the game's fist goes through the index: turned a bit out, away from it
	Vec3f thumbOut = glm::cross(fingers, thumb);
	glm::quat thumbOffset(1.f, 0.f, 0.f, 0.f);
	if(glm::length(thumbOut) > 0.001f) {
		thumbOffset = glm::angleAxis(glm::radians(12.f), glm::normalize(thumbOut));
	}
	curl(arm.thumb, source.thumb, thumbBend, thumbAngle, thumbOffset);
	
	updateBoneDescendants(skeleton, arm.hand);
}

// The item is held this far in front of the wrist (cm)
const float WristToFist = 8.f;

//! The wrist joint of the model wanted for a controller grip pose, in the world
bool getWristTarget(const VRPose & grip, Vec3f & wrist, glm::quat & orientation) {

	Vec3f gripPosition;
	if(!grip.valid || !trackingPoseToWorld(grip.position, grip.orientation, gripPosition, orientation)) {
		return false;
	}

	const float scale = 100.f * config.vr.worldScale;
	wrist = gripPosition + orientation * (vr::toArxBasis(config.vr.handOffset) * scale);
	return true;
}

//! The closest points of the segments [p0, p1] and [q0, q1]
void closestPointsOfSegments(const Vec3f & p0, const Vec3f & p1, const Vec3f & q0, const Vec3f & q1,
                             Vec3f & onP, Vec3f & onQ) {

	Vec3f d1 = p1 - p0;
	Vec3f d2 = q1 - q0;
	Vec3f r = p0 - q0;
	float a = glm::dot(d1, d1);
	float e = glm::dot(d2, d2);
	float f = glm::dot(d2, r);
	float s = 0.f;
	float t = 0.f;
	if(a < 1e-6f && e < 1e-6f) {
		// Both are points
	} else if(a < 1e-6f) {
		t = glm::clamp(f / e, 0.f, 1.f);
	} else {
		float c = glm::dot(d1, r);
		if(e < 1e-6f) {
			s = glm::clamp(-c / a, 0.f, 1.f);
		} else {
			float b = glm::dot(d1, d2);
			float denominator = a * e - b * b;
			s = (denominator > 1e-6f) ? glm::clamp((b * f - c * e) / denominator, 0.f, 1.f) : 0.f;
			t = (b * s + f) / e;
			if(t < 0.f) {
				t = 0.f;
				s = glm::clamp(-c / a, 0.f, 1.f);
			} else if(t > 1.f) {
				t = 1.f;
				s = glm::clamp((b - c) / a, 0.f, 1.f);
			}
		}
	}
	onP = p0 + d1 * s;
	onQ = q0 + d2 * t;
}

/*!
 * The hands touch the weapon held in the other hand: the touching hand is pushed out of the blade (user), with a
 * short vibration of both hands on contact
 *
 * The blade is the one drawn in the last frame (see adjustVRLinkedTransform), the hand reaches from the wrist wanted
 * for the controller to the finger tips, with the shape it had in the last frame.
 *
 * \param weapons true for the hands holding a melee weapon
 * \param push    Set to how far each wrist is moved out of the weapon in the other hand
 */
//! The wrists as wanted last frame (with their pushes): to move what was drawn then with the hands (see ShieldDisc)
struct DrawnWrist {
	bool valid = false;
	Vec3f position = Vec3f(0.f);
	glm::quat orientation = quat_identity();
};
DrawnWrist g_drawnWrists[VRHandCount];

//! A point drawn last frame with a hand, moved with that hand to where it is wanted now
Vec3f followHand(VRHand hand, const Vec3f & drawn, const Vec3f & wrist, const glm::quat & orientation) {
	const DrawnWrist & last = g_drawnWrists[hand];
	if(!last.valid) {
		return drawn;
	}
	return wrist + orientation * (glm::inverse(last.orientation) * (drawn - last.position));
}

/*!
 * The shield on the left forearm with its real shape: its triangles as drawn last frame, moved with the left hand to
 * where it is now, and the side it faces (as a disc as wide as its corners, the sword was stopped far from the long
 * edges of a long shield and jumped back, user)
 */
struct ShieldShape {
	bool valid = false;
	Vec3f center = Vec3f(0.f);
	Vec3f normal = Vec3f(0.f);
	std::vector<Vec3f> triangles; // Three corners each
	glm::quat frame = quat_identity(); //!< Of the left wrist: turns directions kept relative to the shield
};

ShieldShape getShieldShape(const Vec3f & wrist, const glm::quat & orientation) {

	ShieldShape shape;
	Entity * shield = entities.get(player.equiped[EQUIP_SLOT_SHIELD]);
	if(!shield || !shield->obj || shield->obj->vertexWorldPositions.size() != shield->obj->vertexlist.size()
	   || shield->obj->vertexWorldPositions.empty() || !g_drawnWrists[VRHandLeft].valid) {
		return shape;
	}
	const auto & vertices = shield->obj->vertexWorldPositions;

	Vec3f center(0.f);
	for(const EERIE_VERTEX & vertex : vertices) {
		center += vertex.v;
	}
	center /= float(vertices.size());

	// The faces turned the same way (the winding is not reliable), weighted by their size
	Vec3f normal(0.f);
	for(const EERIE_FACE & face : shield->obj->facelist) {
		Vec3f n = glm::cross(vertices[face.vid[1]].v - vertices[face.vid[0]].v,
		                     vertices[face.vid[2]].v - vertices[face.vid[0]].v);
		normal += (glm::dot(n, normal) < 0.f) ? -n : n;
	}
	if(glm::length(normal) < 0.001f) {
		return shape;
	}
	normal = glm::normalize(normal);

	shape.center = followHand(VRHandLeft, center, wrist, orientation);
	shape.frame = orientation;
	shape.normal = glm::normalize(orientation * (glm::inverse(g_drawnWrists[VRHandLeft].orientation) * normal));
	shape.triangles.reserve(shield->obj->facelist.size() * 3);
	for(const EERIE_FACE & face : shield->obj->facelist) {
		for(VertexId vertex : face.vid) {
			shape.triangles.push_back(followHand(VRHandLeft, vertices[vertex].v, wrist, orientation));
		}
	}
	shape.valid = !shape.triangles.empty();
	return shape;
}

/*!
 * How high a point is above the surface of the shield on the given side (cm), if it is over the shield: the height
 * above the triangle under it (curved shields), the nearest one
 */
bool getHeightOverShield(const ShieldShape & shape, const Vec3f & point, float side, float & height) {

	/*
	 * Seen along the direction the shield faces, the same for all its faces: along the tilted faces of a curved
	 * shield, points far beside it were over it, deep in it (the tip of the sword 58 cm from its middle, 40 cm "in"
	 * it: the sword collided 30-40 cm away, user, measured)
	 */
	const float MaxDepth = 30.f; // cm behind the surface: deeper is not in the shield (passing behind the arm)
	const Vec3f & normal = shape.normal;
	bool over = false;
	float nearest = std::numeric_limits<float>::max();
	for(size_t i = 0; i + 2 < shape.triangles.size(); i += 3) {
		const Vec3f & a = shape.triangles[i];
		Vec3f ab = shape.triangles[i + 1] - a;
		Vec3f ac = shape.triangles[i + 2] - a;
		Vec3f n = glm::cross(ab, ac);
		float facing = glm::dot(n, normal);
		if(std::abs(facing) < 1e-4f) {
			continue; // Edge-on: the rim
		}
		// Where the line through the point along the normal of the shield meets the plane of the face
		float t = glm::dot(a - point, n) / facing;
		Vec3f q = point + normal * t - a;
		float d00 = glm::dot(ab, ab), d01 = glm::dot(ab, ac), d11 = glm::dot(ac, ac);
		float d20 = glm::dot(q, ab), d21 = glm::dot(q, ac);
		float denominator = d00 * d11 - d01 * d01;
		if(std::abs(denominator) < 1e-6f) {
			continue;
		}
		float v = (d11 * d20 - d01 * d21) / denominator;
		float w = (d00 * d21 - d01 * d20) / denominator;
		if(v < 0.f || w < 0.f || v + w > 1.f) {
			continue;
		}
		float h = -t * side; // Above the face on the side of the wrist
		if(h < -MaxDepth) {
			continue;
		}
		if(std::abs(h) < nearest) {
			nearest = std::abs(h);
			height = h;
			over = true;
		}
	}
	return over;
}

/*!
 * How far a hand (or its weapon) must move out of the shield: along the direction the shield faces, to the side
 * the wrist is on
 *
 * \param contact For each point: half its thickness and half the shield's
 */
/*!
 * A contact with the shield, kept while it lasts: the escape chosen when it starts is kept (choosing again each frame,
 * from the deepest point, the shield slid over the edge onto the sword and ended above it, user)
 */
struct ShieldContact {
	float side = 1.f;               //!< The side of the shield the hand or blade is on (along its normal)
	int mode = 0;                   //!< 0: no contact, 1: out through the face, 2: out over the edge
	Vec3f edge = Vec3f(0.f);        //!< For the edge: the direction across the shield, in the shield frame
};

/*!
 * How far a hand (or its weapon) must move out of the shield
 *
 * \param points  On the hand or the blade, in order along it
 * \param contact For each point: half its thickness and half the shield's
 * \param state   The side it is on, updated while it does not touch the shield, and the escape kept while it does
 */
Vec3f getShieldPush(const ShieldShape & shape, const Vec3f * points, const float * contact, size_t count,
                    ShieldContact & state) {

	const size_t MaxPoints = 16;
	count = std::min(count, MaxPoints);

	// Not touching: which side of the shield it is on (its point nearest the middle of the shield)
	if(state.mode == 0 && count > 0) {
		size_t nearest = 0;
		for(size_t i = 1; i < count; i++) {
			if(glm::distance(points[i], shape.center) < glm::distance(points[nearest], shape.center)) {
				nearest = i;
			}
		}
		state.side = (glm::dot(points[nearest] - shape.center, shape.normal) >= 0.f) ? 1.f : -1.f;
	}

	/*
	 * Points in the shield: near its surface, or deeper where the line of points goes through the surface (the point
	 * next to it is in front of the shield). Deep behind the shield without that it went around the rim, behind the
	 * shield: it does not touch it (the sword collided 5-10 cm away near the rim of a curved shield, user, measured).
	 */
	const float NearSurface = 6.f; // cm behind it
	float heights[MaxPoints];
	bool over[MaxPoints];
	for(size_t i = 0; i < count; i++) {
		over[i] = getHeightOverShield(shape, points[i], state.side, heights[i]);
	}
	float needed = 0.f;
	size_t deepest = count;
	for(size_t i = 0; i < count; i++) {
		if(!over[i] || heights[i] >= contact[i]) {
			continue;
		}
		bool crossing = (i > 0 && over[i - 1] && heights[i - 1] >= 0.f)
		                || (i + 1 < count && over[i + 1] && heights[i + 1] >= 0.f);
		if(heights[i] < -NearSurface && !crossing) {
			continue;
		}
		if(contact[i] - heights[i] > needed) {
			needed = contact[i] - heights[i];
			deepest = i;
		}
	}
	if(deepest == count) {
		state.mode = 0;
		return Vec3f(0.f);
	}

	/*
	 * Near the rim the way out is over the edge, not through the face: the blade went through the shield near its
	 * edge and the shield jumped 15 cm aside (user, measured). When the contact starts: the shorter way out for the
	 * deepest point, across the shield beyond its outline in its direction, or through the face.
	 */
	Vec3f offset = points[deepest] - shape.center;
	auto overEdge = [&](const Vec3f & direction) {
		float extent = 0.f;
		for(const Vec3f & corner : shape.triangles) {
			extent = std::max(extent, glm::dot(corner - shape.center, direction));
		}
		return std::max(extent + contact[deepest] - glm::dot(offset, direction), 0.f);
	};
	if(state.mode == 0) {
		state.mode = 1;
		Vec3f planar = offset - shape.normal * glm::dot(offset, shape.normal);
		if(glm::length(planar) > 0.001f) {
			Vec3f direction = glm::normalize(planar);
			if(overEdge(direction) < needed) {
				state.mode = 2;
				state.edge = glm::inverse(shape.frame) * direction;
			}
		}
	}
	if(state.mode == 2) {
		Vec3f direction = shape.frame * state.edge;
		direction -= shape.normal * glm::dot(direction, shape.normal);
		if(glm::length(direction) > 0.001f) {
			direction = glm::normalize(direction);
			return direction * overEdge(direction);
		}
	}

	return shape.normal * (state.side * needed);
}

ShieldContact g_handShieldContact;
ShieldContact g_bladeShieldContact;

//! The push of the right hand out of the shield, smoothed (see collideHandsWithWeapons)
Vec3f g_shieldPush = Vec3f(0.f);
//! The push of the shield (the left wrist) away from the weapon in the right hand, smoothed
Vec3f g_shieldMoved = Vec3f(0.f);

void collideHandsWithWeapons(const VRPose (& grips)[VRHandCount], const bool (& weapons)[VRHandCount],
                             Vec3f (& push)[VRHandCount]) {

	// The shield on the left forearm, where it is now (see getShieldPush)
	ShieldShape shield;
	{
		Vec3f wrist;
		glm::quat orientation;
		if(getWristTarget(grips[VRHandLeft], wrist, orientation)) {
			shield = getShieldShape(wrist, orientation);
		}
	}

	// Half the thickness of the hand and of the blade
	const float ContactDistance = 4.f; // cm

	for(size_t hand = 0; hand < VRHandCount; hand++) {
		push[hand] = Vec3f(0.f);
		size_t other = 1 - hand;
		bool touching = false;
		Vec3f wrist;
		glm::quat orientation;
		if(!getWristTarget(grips[hand], wrist, orientation)) {
			g_handOnWeapon[hand] = false;
			g_heldEntityPush[hand] = Vec3f(0.f);
			g_drawnWrists[hand].valid = false;
			continue;
		}
		Vec3f fingers = wrist + orientation * g_fingersFromWrist[hand];
		if(weapons[other] && g_weaponDrawn[other] && !weapons[hand]) {
			Vec3f onHand;
			Vec3f onBlade;
			closestPointsOfSegments(wrist, fingers, g_weaponBase[other], g_weaponTip[other], onHand, onBlade);
			Vec3f away = onHand - onBlade;
			float distance = glm::length(away);
			if(distance < ContactDistance) {
				// Straight out of the blade, or to the back of the hand when it is right on the blade
				Vec3f out = (distance > 0.001f) ? away / distance : orientation * Vec3f(0.f, 1.f, 0.f);
				push[hand] = out * (ContactDistance - distance);
				touching = true;
			}
		}
		/*
		 * An object grabbed in the other hand (see VRGrab): the hand does not go into it either. The push jumps when
		 * the nearest point of its surface moves to another face (over an edge or a corner): it is smoothed so that
		 * the hand glides over the object instead of jerking (user).
		 */
		Vec3f & smoothed = g_heldEntityPush[hand];
		if(touching) {
			smoothed = Vec3f(0.f);
		} else {
			const float SmoothTime = 0.05f; // s
			const float MaxSpeed = 100.f; // cm/s
			float dt = glm::clamp(g_vr->getFrameDuration(), 0.f, 0.1f);
			Vec3f wanted = getVRHeldEntityPush(VRHand(hand), wrist, fingers);
			Vec3f step = (wanted - smoothed) * (1.f - std::exp(-dt / SmoothTime));
			float length = glm::length(step);
			if(length > MaxSpeed * dt) {
				step *= MaxSpeed * dt / length;
			}
			smoothed += step;
			push[hand] = smoothed;
			touching = (wanted != Vec3f(0.f));
		}
		/*
		 * The shield on the left forearm: the right hand and the weapon in it do not go into it (user). The blade
		 * drawn last frame, moved with the hand to where it is now.
		 */
		if(hand == VRHandRight) {
			const float HandContact = 5.5f;  // cm: half the hand (4) and half the shield (1.5)
			const float BladeContact = 2.5f; // cm: half the blade (1) and half the shield
			/*
			 * The hand is pushed out of the shield, but the weapon pushes the shield away (the left arm), like the
			 * weapon pushes the other hand (user)
			 */
			Vec3f out(0.f);
			Vec3f bladeOut(0.f);
			if(shield.valid) {
				Vec3f points[16];
				float contact[16];
				size_t count = 0;
				for(int i = 0; i <= 3; i++) {
					contact[count] = HandContact;
					points[count++] = wrist + (fingers - wrist) * (float(i) / 3.f);
				}
				out = getShieldPush(shield, points, contact, count, g_handShieldContact);
				if(weapons[hand] && g_weaponDrawn[hand]) {
					Vec3f blade[12];
					float bladeContact[12];
					Vec3f base = followHand(VRHand(hand), g_weaponBase[hand], wrist, orientation);
					Vec3f tip = followHand(VRHand(hand), g_weaponTip[hand], wrist, orientation);
					for(int i = 0; i < 12; i++) {
						bladeContact[i] = BladeContact;
						blade[i] = base + (tip - base) * (float(i) / 11.f);
						contact[count] = BladeContact;
						points[count++] = blade[i];
					}
					bladeOut = getShieldPush(shield, blade, bladeContact, 12, g_bladeShieldContact);
				}
			}
			// Smoothed a little: touching the shield does not snap the hand or the shield away
			const float SmoothTime = 0.03f; // s
			float dt = glm::clamp(g_vr->getFrameDuration(), 0.f, 0.1f);
			float follow = 1.f - std::exp(-dt / SmoothTime);
			g_shieldPush += (out - g_shieldPush) * follow;
			if(out == Vec3f(0.f) && glm::length(g_shieldPush) < 0.05f) {
				g_shieldPush = Vec3f(0.f);
			}
			// The shield moves away from the blade: the other way
			g_shieldMoved += (-bladeOut - g_shieldMoved) * follow;
			if(bladeOut == Vec3f(0.f) && glm::length(g_shieldMoved) < 0.05f) {
				g_shieldMoved = Vec3f(0.f);
			}
			if(out != Vec3f(0.f) || bladeOut != Vec3f(0.f)) {
				touching = true;
			}
			push[hand] += g_shieldPush;
			push[VRHandLeft] += g_shieldMoved;
			g_drawnWrists[VRHandLeft].position += g_shieldMoved;
		}
		if(touching && !g_handOnWeapon[hand]) {
			g_vr->getInput().vibrate(VRHand(hand), 0.3f, 0.04f);
			g_vr->getInput().vibrate(VRHand(other), 0.3f, 0.04f);
		}
		g_handOnWeapon[hand] = touching;
		g_drawnWrists[hand].valid = true;
		g_drawnWrists[hand].position = wrist + push[hand];
		g_drawnWrists[hand].orientation = orientation;
	}
}

/*!
 * Whether an elbow is in the torso of the player model: an elliptic cylinder around the spine from the lower spine to
 * the neck, wider than deep, made larger by the thickness of the elbow
 */
bool isInsideTorso(const Skeleton & skeleton, const Vec3f & elbow, const Vec3f & forward, const Vec3f & right) {
	const SpineBones & spine = g_bones.spine;
	if(!spine.valid()) {
		return false;
	}
	const float HalfWidth = 17.f; // cm, the half width of the chest and the elbow
	const float HalfDepth = 13.f; // cm, the half depth of the chest and the elbow
	const Vec3f bottom = skeleton.bones[spine.belt].anim.trans;
	const Vec3f top = skeleton.bones[spine.neck].anim.trans;
	Vec3f axis = top - bottom;
	float length = glm::dot(axis, axis);
	float along = (length > 0.001f) ? glm::clamp(glm::dot(elbow - bottom, axis) / length, 0.f, 1.f) : 0.f;
	Vec3f offset = elbow - (bottom + axis * along);
	float scale = getVRBodyScale();
	float x = glm::dot(offset, right) / (HalfWidth * scale);
	float z = glm::dot(offset, forward) / (HalfDepth * scale);
	return x * x + z * z < 1.f;
}

/*!
 * \param reach Length of the held item (weapon) from the fist, 0 if the hand is empty: it is stopped by walls too
 * \param push  Moves the wrist out of the weapon held in the other hand, see collideHandsWithWeapons
 */
/*!
 * Where the fist, the middle of the blade and the tip of the weapon were in the last frame, to stop swings at the
 * bodies of living NPCs
 */
struct BodyContact {

	bool valid = false;
	Vec3f target = Vec3f(0.f); // The wrist as drawn
	Vec3f points[3];

};

BodyContact g_bodyContacts[VRHandCount];

/*!
 * Living NPCs stop the hand and the weapon it holds, like walls: their bones are physics bodies (hitboxes, see
 * physics/NpcCollision.h). A thrust is stopped where the blade enters a body, a swing (of the fist, the middle of the
 * blade or its tip) where it first touches one since the last frame. When the real hand is far past the stopped one
 * (it went around or through), the hand follows it again, so that it never gets stuck.
 *
 * \param target Where the wrist is drawn, moved back out of the bodies
 * \return true if the hand or its weapon touches a body
 */
bool stopAtNpcBodies(VRHand hand, Vec3f & target, const glm::quat & gripOrientation, float reach) {

	const float ReleaseDistance = 35.f; // cm between the real and the stopped wrist

	BodyContact & contact = g_bodyContacts[hand];

	const Vec3f blade = glm::normalize(gripOrientation * Vec3f(0.f, 0.f, 1.f));
	const size_t count = (reach > 0.f) ? 3 : 1;
	auto getPoints = [&](const Vec3f & wrist, Vec3f (&points)[3]) {
		points[0] = wrist + blade * WristToFist;
		points[1] = wrist + blade * (WristToFist + reach * 0.5f);
		points[2] = wrist + blade * (WristToFist + reach);
	};

	bool touching = false;

	// Thrust: the blade enters a body
	if(reach > 0.f) {
		Vec3f fist = target + blade * WristToFist;
		float fraction;
		if(physics::raycastNpcBodies(fist, fist + blade * reach, fraction)) {
			target -= blade * (reach * (1.f - fraction));
			touching = true;
		}
	}

	// Swing: the fist or the blade went into a body since the last frame
	if(contact.valid && closerThan(target, contact.target, ReleaseDistance)) {
		Vec3f points[3];
		getPoints(target, points);
		float nearest = 1.f;
		for(size_t i = 0; i < count; i++) {
			float fraction;
			if(physics::raycastNpcBodies(contact.points[i], points[i], fraction)) {
				nearest = std::min(nearest, fraction);
			}
		}
		if(nearest < 1.f) {
			// Just before the contact
			target = contact.target + (target - contact.target) * std::max(nearest - 0.05f, 0.f);
			touching = true;
		}
	}

	contact.valid = true;
	contact.target = target;
	getPoints(target, contact.points);

	return touching;
}

void solveArm(Skeleton & skeleton, const ArmBones & arm, VRHand hand, const VRPose & grip, float reach,
              const Vec3f & push) {

	Vec3f target;
	glm::quat gripOrientation;
	if(!getWristTarget(grip, target, gripOrientation)) {
		g_handTwistValid[hand] = false;
		g_elbowEasing[hand] = ElbowEasing();
		g_bodyContacts[hand].valid = false;
		return;
	}
	target += push;

	/*
	 * A held weapon stops at walls: the hand is pulled back along the blade (which points through the fist, see
	 * alignHeldItem) so that the tip rests on the wall, with a short vibration on contact.
	 */
	bool weaponInWall = false;
	if(reach > 0.f) {
		Vec3f blade = glm::normalize(gripOrientation * Vec3f(0.f, 0.f, 1.f));
		Vec3f tip = target + blade * (WristToFist + reach);
		if(RaycastResult hit = raycastScene(target, tip, POLY_TRANS, RaycastIgnorePlayer)) {
			target -= blade * glm::distance(hit.pos, tip);
			weaponInWall = true;
		}
	}
	if(weaponInWall && !g_weaponInWall[hand]) {
		g_vr->getInput().vibrate(hand, 0.4f, 0.05f);
	}
	g_weaponInWall[hand] = weaponInWall;

	bool inBody = false;
	if(config.vr.npcContact) {
		inBody = stopAtNpcBodies(hand, target, gripOrientation, reach);
	} else {
		g_bodyContacts[hand].valid = false;
	}
	if(inBody && !g_handInBody[hand]) {
		g_vr->getInput().vibrate(hand, 0.6f, 0.06f);
	}
	g_handInBody[hand] = inBody;

	Vec3f shoulder = skeleton.bones[arm.shoulder].anim.trans;
	float upperLength = glm::distance(shoulder, skeleton.bones[arm.elbow].anim.trans);
	float lowerLength = glm::distance(skeleton.bones[arm.elbow].anim.trans, skeleton.bones[arm.wrist].anim.trans);

	Vec3f toTarget = target - shoulder;
	float distance = glm::length(toTarget);
	if(distance < 0.001f) {
		return;
	}
	Vec3f direction = toTarget / distance;

	/*
	 * Walls stop the hand: the wrist stays far enough in front of them for the palm and fingers, with a short
	 * vibration when the hand hits a wall. Objects do not stop the hand (they can be grabbed).
	 */
	const float HandLength = 5.f; // cm from the wrist to the wall: the palm usually faces the wall, not the fingers
	bool inWall = false;
	if(RaycastResult hit = raycastScene(shoulder, target + direction * HandLength, POLY_TRANS, RaycastIgnorePlayer)) {
		float allowed = std::max(glm::distance(shoulder, hit.pos) - HandLength, 0.f);
		if(allowed < distance) {
			distance = allowed;
			inWall = true;
		}
	}
	if(inWall && !g_handInWall[hand]) {
		g_vr->getInput().vibrate(hand, 0.2f, 0.03f);
	}
	g_handInWall[hand] = inWall;

	/*
	 * Out of reach (the user's arm may be longer than the model's): the shoulder moves towards the target, by up to
	 * 15% of the arm length (user request), stretching the mesh between the chest and the arm
	 */
	const float MaxStretch = 0.15f;
	float armLength = upperLength + lowerLength - 0.1f;
	if(distance > armLength) {
		float stretch = std::min(distance - armLength, MaxStretch * (upperLength + lowerLength));
		skeleton.bones[arm.shoulder].anim.trans += direction * stretch;
		updateBoneDescendants(skeleton, arm.shoulder);
		shoulder += direction * stretch;
		distance -= stretch;
	}

	/*
	 * Still out of reach: the upper arm and the forearm get longer evenly, by up to 35% (user request: with the
	 * shoulder, the model reaches as far as the user, measured 50% further than its arm), the hand keeps its size
	 */
	const float MaxLengthen = 0.35f;
	if(distance > armLength) {
		float factor = std::min(distance / armLength, 1.f + MaxLengthen);
		lengthenBone(skeleton, arm.shoulder, arm.elbow, factor);
		lengthenBone(skeleton, arm.elbow, arm.wrist, factor);
		for(const TwistBone & slice : arm.twists) {
			// The slices are longer with their bone (lengthenBone made room for all bones)
			g_boneLengths[size_t(slice.bone)] = getBoneLength(skeleton.bones[slice.bone].father);
		}
		updateBoneDescendants(skeleton, arm.shoulder);
		upperLength = glm::distance(shoulder, skeleton.bones[arm.elbow].anim.trans);
		lowerLength = glm::distance(skeleton.bones[arm.elbow].anim.trans, skeleton.bones[arm.wrist].anim.trans);
	}

	Vec3f forward = angleToVectorXZ(player.angle.getYaw());
	Vec3f right = angleToVectorXZ(player.angle.getYaw() - 90.f);
	Vec3f outwards = (hand == VRHandRight) ? right : -right;

	/*
	 * Almost in reach: the user's arm is shorter than the model's, or its shoulder is further out than the user's, so
	 * that the arms stayed bent down when held out to the sides (T-pose) and only straightened reaching forwards
	 * (user). Near full reach, the upper arm and the forearm get shorter evenly, so that the arm is straight from 92%
	 * of its length on; up to 80% it bends as before.
	 *
	 * Held out to the side, the user's arm reaches even less (user: still bent in the T-pose standing, fine seated
	 * where the model is smaller): there the arm is straight near the furthest the user has reached to that side
	 * (from 75% of the arm until the user has reached further, at most 92%). That reach is kept relative to the
	 * model at its normal size, so that it stays right when the model is scaled for standing or seated play.
	 */
	const float StraightenFull = 0.92f;
	const float StraightenRange = 0.12f;
	const float MinSideReach = 0.75f;
	float armSpan = upperLength + lowerLength;
	float extension = distance / armSpan;
	float sideways = glm::smoothstep(0.75f, 0.9f, glm::dot(direction, outwards));
	float scale = getVRBodyScale();
	float & sideReach = g_sideReach[hand];
	if(sideways > 0.99f && extension * scale > sideReach && extension < StraightenFull) {
		sideReach = extension * scale;
	}
	/*
	 * The arm held out is not always at the furthest (log: 0.85 to 0.92 of the arm, 0.92 at most), and an elbow at
	 * 95% of the arm length is still at 145° (user: still bent): straight from 0.07 less than the furthest reach, and
	 * bending the same way over a wider range below
	 */
	const float SideMargin = 0.07f;
	const float SideRange = 0.18f;
	float sideFull = glm::clamp(sideReach / scale, MinSideReach, StraightenFull) - SideMargin;
	float straightenFull = glm::mix(StraightenFull, sideFull, sideways);
	float straightenStart = straightenFull - glm::mix(StraightenRange, SideRange, sideways);
	if(distance < armLength && extension > straightenStart) {
		float amount = glm::smoothstep(straightenStart, straightenFull, extension);
		float factor = glm::mix(1.f, std::max((distance + 0.1f) / armSpan, 0.6f), amount);
		if(factor < 0.999f) {
			lengthenBone(skeleton, arm.shoulder, arm.elbow, factor);
			lengthenBone(skeleton, arm.elbow, arm.wrist, factor);
			for(const TwistBone & slice : arm.twists) {
				g_boneLengths[size_t(slice.bone)] = getBoneLength(skeleton.bones[slice.bone].father);
			}
			updateBoneDescendants(skeleton, arm.shoulder);
			upperLength = glm::distance(shoulder, skeleton.bones[arm.elbow].anim.trans);
			lowerLength = glm::distance(skeleton.bones[arm.elbow].anim.trans, skeleton.bones[arm.wrist].anim.trans);
			armSpan = upperLength + lowerLength;
		}
	}

	// Still out of reach: the arm points at the target
	distance = glm::clamp(distance, std::abs(upperLength - lowerLength) + 0.1f, upperLength + lowerLength - 0.1f);
	target = shoulder + direction * distance;

	/*
	 * Tucked arm: with the hand well below the shoulder and not across the body (the forearms forward with the elbows
	 * at the sides), the elbow stays against the body (user request) instead of bending outwards
	 */
	float below =glm::dot(target - shoulder, Vec3f(0.f, 1.f, 0.f)) / armSpan;
	float across = -glm::dot(target - shoulder, outwards) / armSpan;
	float tuck = glm::smoothstep(0.15f, 0.4f, below) * (1.f - glm::smoothstep(0.25f, 0.5f, across));

	// The elbow bends down, outwards and a little backwards (Arx world: y points down)
	Vec3f pole = Vec3f(0.f, 1.f, 0.f) + outwards * glm::mix(0.6f, 0.05f, tuck) - forward * 0.3f;
	Vec3f bend = pole - direction * glm::dot(pole, direction);
	if(glm::length(bend) < 0.001f) {
		bend = outwards;
	}
	bend = glm::normalize(bend);

	// Law of cosines: angle between the upper arm and the shoulder-to-wrist line
	float cosAngle = (upperLength * upperLength + distance * distance - lowerLength * lowerLength)
	                 / (2.f * upperLength * distance);
	cosAngle = glm::clamp(cosAngle, -1.f, 1.f);
	float sinAngle = std::sqrt(1.f - cosAngle * cosAngle);
	Vec3f elbow = shoulder + (direction * cosAngle + bend * sinAngle) * upperLength;

	aimBone(skeleton, arm.shoulder, arm.elbow, elbow);
	aimBone(skeleton, arm.elbow, arm.wrist, target);

	// Hand orientation: match the model's finger and thumb directions to the controller
	const Vec3f localFingers = skeleton.bones[arm.indexRoot].transinit_global;
	const Vec3f localThumb = skeleton.bones[arm.thumb].transinit_global;
	glm::mat3x3 local = makeBodyFrame(localFingers, localThumb);
	glm::mat3x3 world = makeBodyFrame(gripOrientation * vr::toArxBasis(FingerDirection),
	                              gripOrientation * vr::toArxBasis(ThumbDirection));
	glm::quat handOrientation = glm::normalize(glm::quat_cast(world * glm::transpose(local)));

	/*
	 * The twist of the hand around the forearm is shared out like in a real arm, so that no seam of the rigid skinning
	 * twists too far and stretches the textures (user request):
	 *  - 50% is a rotation of the shoulder: the whole arm turns around the line from the shoulder to the wrist (the
	 *    elbow swings, the wrist stays), up to 180° (user: more than 35%), but not into the torso (user, see
	 *    isInsideTorso),
	 *  - the rest goes along the forearm: the wrist bone turns with the hand (half of it made the hand turn faster)
	 *    and the slices of splitForearm in steps between none at the elbow and all at the wrist. Two seams there tore
	 *    or stretched the forearm at any share and limit (user: turning the palm up).
	 * The twist is followed from frame to frame, so it does not flip to the other side at half a turn.
	 */
	const float ShoulderShare = 0.5f;
	const float ShoulderTwist = 180.f;
	const float ElbowShare = 0.3f; // Without slices: of the whole, at the seam between the upper arm and the elbow bone
	const float MaxSwivel = 150.f;
	Bone & wrist = skeleton.bones[arm.wrist];
	auto forearmAxis = [&]() {
		Vec3f forearm = wrist.anim.trans - skeleton.bones[arm.elbow].anim.trans;
		return (glm::length(forearm) > 0.001f) ? glm::normalize(forearm) : Vec3f(0.f);
	};
	Vec3f forearm = forearmAxis();
	if(forearm != Vec3f(0.f)) {

		float twist = twistAngle(handOrientation * glm::inverse(wrist.anim.quat), forearm);
		if(g_handTwistValid[hand]) {
			twist = unwrapAngle(twist, g_handTwist[hand]);
			if(std::abs(twist) > 400.f) {
				twist -= std::copysign(360.f, twist); // More than a hand can turn: tracking was lost
			}
		}
		g_handTwist[hand] = twist;
		g_handTwistValid[hand] = true;

		// A tucked elbow stays at the body: the forearm takes the twist
		float shoulderPart = glm::clamp(twist * ShoulderShare * (1.f - tuck), -ShoulderTwist, ShoulderTwist);
		float along = glm::dot(direction, forearm);
		// Turning the arm around the shoulder to wrist line by an angle turns the forearm by about angle × along
		auto turnArm = [&](float angle) {
			// Both bones: updating the upper arm alone puts the forearm back where the animation had it
			glm::quat rotation = glm::angleAxis(glm::radians(angle), direction);
			Bone & upperArm = skeleton.bones[arm.shoulder];
			Bone & forearmBone = skeleton.bones[arm.elbow];
			glm::quat forearmOrientation = glm::normalize(rotation * forearmBone.anim.quat);
			upperArm.anim.quat = glm::normalize(rotation * upperArm.anim.quat);
			updateBoneDescendants(skeleton, arm.shoulder);
			forearmBone.anim.quat = forearmOrientation;
			updateBoneDescendants(skeleton, arm.elbow);
		};
		auto measure = [&](float expected) {
			forearm = forearmAxis();
			return unwrapAngle(twistAngle(handOrientation * glm::inverse(wrist.anim.quat), forearm), expected);
		};
		if(std::abs(shoulderPart) > 0.1f && std::abs(along) > 0.2f) {
			const Vec3f elbowBefore = skeleton.bones[arm.elbow].anim.trans;
			float swivel = glm::clamp(shoulderPart / along, -MaxSwivel, MaxSwivel);
			turnArm(swivel);
			float turned = measure(twist - swivel * along);
			if(std::abs(turned) > std::abs(twist)) {
				turnArm(-2.f * swivel);
				turned = measure(twist + swivel * along);
				swivel = -swivel;
			}
			/*
			 * The elbow does not swing into the body (user), but it does swing inwards in front of or beside it: when
			 * it stopped at any inward swing, turning the palm up further (the right arm clockwise) twisted only the
			 * forearm, in awkward directions, while turning the palm down swung the elbow out (user). Only for an
			 * extended arm: a bent arm turns the palm in the forearm, and its elbow went inwards while bending and
			 * pointed forwards flexing the biceps (user). And only as far as the elbow stays out of the torso; the
			 * forearm takes the rest of the twist.
			 */
			if(glm::dot(skeleton.bones[arm.elbow].anim.trans - elbowBefore, outwards) < 0.f) {
				// Straight at 1, elbow at about 150° for equal bones at 0.96 and 110° at 0.82
				float straight = glm::smoothstep(0.82f, 0.96f, distance / (upperLength + lowerLength));
				turnArm(swivel * straight - swivel);
				swivel *= straight;
			}
			if(glm::dot(skeleton.bones[arm.elbow].anim.trans - elbowBefore, outwards) < 0.f
			   && isInsideTorso(skeleton, skeleton.bones[arm.elbow].anim.trans, forward, right)) {
				float allowed = 0.f;
				float rejected = swivel;
				float applied = swivel;
				for(int step = 0; step < 6; step++) {
					float middle = (allowed + rejected) * 0.5f;
					turnArm(middle - applied);
					applied = middle;
					if(isInsideTorso(skeleton, skeleton.bones[arm.elbow].anim.trans, forward, right)) {
						rejected = middle;
					} else {
						allowed = middle;
					}
				}
				turnArm(allowed - applied);
				swivel = allowed;
			}
			twist = measure(twist - swivel * along);
		}

		/*
		 * The wrist bends sideways (in the plane of the palm) only so far, about 20° towards the thumb and 30° away
		 * from it: turning the hand further sideways moves the elbow so that the forearm follows the hand, as in a real
		 * arm, instead of bending the wrist at a right angle (user: the left palm down, turned to the right). The arm
		 * turns around the shoulder to wrist line, by the smallest angle that brings the wrist within its limits, but
		 * not into the torso. Flexing the wrist (the palm towards the forearm) is not limited.
		 */
		const float ThumbSideLimit = 20.f;
		const float OtherSideLimit = 30.f;
		const float MaxAlign = 120.f;
		const Vec3f restForearm = getRestPivot(skeleton, arm.wrist) - getRestPivot(skeleton, arm.elbow);
		const Vec3f alongHand = (glm::length(restForearm) > 0.001f) ? glm::normalize(restForearm) : Vec3f(0.f);
		Vec3f restThumb = localThumb - alongHand * glm::dot(localThumb, alongHand);
		if(alongHand != Vec3f(0.f) && glm::length(restThumb) > 0.001f) {
			restThumb = glm::normalize(restThumb);
			const glm::quat toHand = glm::inverse(handOrientation);
			// How far the wrist bends sideways (degrees, positive away from the thumb) beyond its limits
			auto wristExcess = [&]() {
				Vec3f local = toHand * forearmAxis();
				float bend = glm::degrees(std::atan2(glm::dot(local, restThumb), glm::dot(local, alongHand)));
				return std::max(bend - OtherSideLimit, 0.f) + std::max(-ThumbSideLimit - bend, 0.f);
			};
			Vec3f elbowNow = skeleton.bones[arm.elbow].anim.trans;
			Vec3f center = shoulder + direction * glm::dot(elbowNow - shoulder, direction);
			Vec3f from = elbowNow - center;
			// Where the elbow would be with a straight wrist
			Vec3f to = wrist.anim.trans - handOrientation * alongHand * lowerLength - center;
			to -= direction * glm::dot(to, direction);
			if(wristExcess() > 0.f && glm::length(from) > 0.1f * upperLength && glm::length(to) > 0.001f) {
				float full = glm::degrees(std::atan2(glm::dot(glm::cross(from, to), direction), glm::dot(from, to)));
				full = glm::clamp(full, -MaxAlign, MaxAlign);
				const bool wasInside = isInsideTorso(skeleton, elbowNow, forward, right);
				turnArm(full);
				float applied = full;
				auto turnTo = [&](float angle) {
					turnArm(angle - applied);
					applied = angle;
				};
				if(wristExcess() <= 0.f) {
					// The smallest turn that is enough
					float tooLittle = 0.f;
					float enough = full;
					for(int step = 0; step < 6; step++) {
						float middle = (tooLittle + enough) * 0.5f;
						turnTo(middle);
						if(wristExcess() > 0.f) {
							tooLittle = middle;
						} else {
							enough = middle;
						}
					}
					turnTo(enough);
				}
				if(!wasInside && isInsideTorso(skeleton, skeleton.bones[arm.elbow].anim.trans, forward, right)) {
					float allowed = 0.f;
					float rejected = applied;
					for(int step = 0; step < 6; step++) {
						float middle = (allowed + rejected) * 0.5f;
						turnTo(middle);
						if(isInsideTorso(skeleton, skeleton.bones[arm.elbow].anim.trans, forward, right)) {
							rejected = middle;
						} else {
							allowed = middle;
						}
					}
					turnTo(allowed);
				}
				twist = measure(twist - applied * glm::dot(direction, forearmAxis()));
			}
		}

		/*
		 * Sudden elbow jumps (user: creepy, in the shadow too): the solution above can jump around the shoulder to wrist
		 * line from one frame to the next (the swivel changing side or stopping at the body, the bend direction when the
		 * arm points along it). A jump faster than an elbow moves is taken back and eased out over about 0.4 s (user:
		 * 0.2 s was still quick); normal movement follows at once. Not for an almost straight arm: there the elbow
		 * barely moves when turning.
		 */
		const float MinJump = 6.f;         // degrees in one frame
		const float MaxSwingSpeed = 360.f; // degrees per second around the line, followed at once
		const float EaseTime = 0.13f;      // seconds: 95% of the jump is gone after 0.4 s
		ElbowEasing & easing = g_elbowEasing[hand];
		float dt = glm::clamp(g_vr->getFrameDuration(), 0.f, 0.1f);
		Vec3f swing = skeleton.bones[arm.elbow].anim.trans - shoulder;
		swing -= direction * glm::dot(swing, direction);
		if(glm::length(swing) > 0.1f * upperLength) {
			swing = glm::normalize(swing);
			if(easing.valid) {
				Vec3f last = right * easing.swing.x + Vec3f(0.f, easing.swing.y, 0.f) + forward * easing.swing.z;
				last -= direction * glm::dot(last, direction);
				if(glm::length(last) > 0.001f) {
					last = glm::normalize(last);
					float jump = glm::degrees(std::atan2(glm::dot(glm::cross(last, swing), direction), glm::dot(last, swing)));
					if(std::abs(jump) > std::max(MinJump, MaxSwingSpeed * dt)) {
						easing.offset = std::remainder(easing.offset - jump, 360.f);
					}
				}
			}
			easing.swing = Vec3f(glm::dot(swing, right), swing.y, glm::dot(swing, forward));
			easing.valid = true;
		} else {
			easing.valid = false;
		}
		easing.offset *= std::exp(-dt / EaseTime);
		if(std::abs(easing.offset) > 0.1f) {
			turnArm(easing.offset);
			twist = measure(twist - easing.offset * glm::dot(direction, forearm));
		}

		Bone & elbowBone = skeleton.bones[arm.elbow];
		if(arm.twists.empty()) {
			// What is left after the shoulder: 30% and 20% of the whole at the two seams of the forearm
			float elbowPart = twist * ElbowShare / (1.f - ShoulderShare);
			elbowBone.anim.quat = glm::normalize(glm::angleAxis(glm::radians(elbowPart), forearm) * elbowBone.anim.quat);
			updateBoneDescendants(skeleton, arm.elbow);
			wrist.anim.quat = glm::normalize(glm::angleAxis(glm::radians(twist - elbowPart), forearm) * wrist.anim.quat);
			updateBoneDescendants(skeleton, arm.wrist);
		} else {
			// The wrist bone turns with the hand, each slice by its part of that from its bone
			glm::quat wristOrientation = glm::normalize(glm::angleAxis(glm::radians(twist), forearm) * wrist.anim.quat);
			wrist.init.quat = glm::normalize(glm::inverse(elbowBone.anim.quat) * wristOrientation);
			for(const TwistBone & slice : arm.twists) {
				Bone & bone = skeleton.bones[slice.bone];
				bool lower = (bone.father == arm.wrist);
				Vec3f axis = glm::inverse(lower ? wristOrientation : elbowBone.anim.quat) * forearm;
				float part = lower ? slice.twist - 1.f : slice.twist;
				bone.init.quat = glm::angleAxis(glm::radians(part * twist), axis);
			}
			updateBoneDescendants(skeleton, arm.elbow);
		}

	}
	
	skeleton.bones[arm.hand].anim.quat = handOrientation;
	updateBoneDescendants(skeleton, arm.hand);
	
	WristPose & pose = g_wristPoses[hand];
	pose.valid = true;
	pose.position = skeleton.bones[arm.wrist].anim.trans;
	pose.gripOrientation = gripOrientation;
	pose.elbow = skeleton.bones[arm.elbow].anim.trans;

}

//! The attach vertex for objects held in a hand of the player model
VertexId getHoldVertex(const EERIE_3DOBJ & object, VRHand hand) {
	return (hand == VRHandRight) ? object.fastaccess.primary_attach : object.fastaccess.left_attach;
}

/*!
 * The middle of a fist as drawn last frame: of the vertices of the palm and the fingers (not the thumb). A handle held
 * in it goes through there. The attach point of the left hand is not inside the fist: held on the handle by it, the
 * hand was beside the handle (user, measured).
 */
bool getFistCenter(const EERIE_3DOBJ & object, const ArmBones & arm, Vec3f & center) {
	center = Vec3f(0.f);
	size_t count = 0;
	for(VertexGroupId bone : { arm.hand, arm.indexRoot, arm.indexTip, arm.fingersRoot, arm.fingersTip }) {
		if(!bone || size_t(bone) >= object.m_boneVertices.size()) {
			continue;
		}
		for(VertexId vertex : object.m_boneVertices[bone]) {
			if(size_t(vertex) < object.vertexWorldPositions.size()) {
				center += object.vertexWorldPositions[vertex].v;
				count++;
			}
		}
	}
	if(count == 0) {
		return false;
	}
	center /= float(count);
	return true;
}

//! The second hand on the handle of the weapon (see applyVRBodyIK): its correction, in the weapon hand's space (cm)
Vec3f g_handleCorrection = Vec3f(0.f);
bool g_handleHeld = false;
//! The hands as drawn last frame (rest pose to world): the second hand on a handle is the mirror of the weapon hand
glm::quat g_lastHandQuat[VRHandCount];
bool g_lastHandValid[VRHandCount] = { false, false };

//! \return true if the player model holds something (weapon, torch) in a hand
bool isHoldingItem(const EERIE_3DOBJ & object, VRHand hand) {
	VertexId vertex = getHoldVertex(object, hand);
	for(const EERIE_LINKED & link : object.linked) {
		if(vertex && link.lidx == vertex && link.obj && link.obj != arrowobj.get()) { // Not the arrow to shoot
			return true;
		}
	}
	return false;
}

//! \return true if the player model holds the lit torch in a hand (see VRCombat)
bool isHoldingTorch(const EERIE_3DOBJ & object, VRHand hand) {
	VertexId vertex = getHoldVertex(object, hand);
	for(const EERIE_LINKED & link : object.linked) {
		if(vertex && link.lidx == vertex && player.torch && link.io == player.torch) {
			return true;
		}
	}
	return false;
}

//! \return true if the player model holds a melee weapon (dagger, one- or two-handed) in a hand
bool isHoldingWeapon(const EERIE_3DOBJ & object, VRHand hand) {
	VertexId vertex = getHoldVertex(object, hand);
	for(const EERIE_LINKED & link : object.linked) {
		if(vertex && link.lidx == vertex && link.obj && link.io
		   && (link.io->type_flags & (OBJECT_TYPE_DAGGER | OBJECT_TYPE_1H | OBJECT_TYPE_2H))) {
			return true;
		}
	}
	return false;
}

//! The longest extent of an object from its attach point (the blade of a weapon), in object space
Vec3f getHeldItemExtent(const EERIE_3DOBJ & object, VertexId attach) {

	static std::map<const EERIE_3DOBJ *, Vec3f> s_extents;
	auto it = s_extents.find(&object);
	if(it != s_extents.end()) {
		return it->second;
	}

	Vec3f extent(0.f);
	if(attach && size_t(attach) < object.vertexlist.size()) {
		const Vec3f origin = object.vertexlist[attach].v;
		float farthest = 0.f;
		for(const EERIE_VERTEX & vertex : object.vertexlist) {
			float distance = glm::distance(vertex.v, origin);
			if(distance > farthest) {
				farthest = distance;
				extent = vertex.v - origin;
			}
		}
	}

	s_extents[&object] = extent;
	return extent;
}

//! How far the handle of a weapon goes behind its attach point (away from the blade), in object space
float getHeldItemHandle(const EERIE_3DOBJ & object, VertexId attach) {

	static std::map<const EERIE_3DOBJ *, float> s_handles;
	auto it = s_handles.find(&object);
	if(it != s_handles.end()) {
		return it->second;
	}

	float handle = 0.f;
	Vec3f extent = getHeldItemExtent(object, attach);
	if(glm::length(extent) > 0.f) {
		Vec3f blade = glm::normalize(extent);
		const Vec3f origin = object.vertexlist[attach].v;
		for(const EERIE_VERTEX & vertex : object.vertexlist) {
			handle = std::max(handle, -glm::dot(vertex.v - origin, blade));
		}
	}

	s_handles[&object] = handle;
	return handle;
}

//! Direction of the longest extent of an object from its attach point (the blade of a weapon), in object space
Vec3f getHeldItemAxis(const EERIE_3DOBJ & object, VertexId attach) {
	Vec3f extent = getHeldItemExtent(object, attach);
	return (glm::length(extent) > 0.001f) ? glm::normalize(extent) : Vec3f(0.f);
}

/*!
 * The long axis of the torch model, as for getHeldItemAxis. Everything the game lights like a torch (specialfx torch:
 * torches, candles, lamps) is held with this axis in the hand, but the models lie along different axes: the candle is
 * a quarter turn from the torch. Aiming the hand by the axis of the model itself bent the wrist that much (user).
 */
const Vec3f g_torchHoldAxis = glm::normalize(Vec3f(2.55f, -0.79f, -49.07f));

//! Length of the item held in a hand of the player model from the hand (its blade), 0 if the hand is empty
float getHeldItemReach(const EERIE_3DOBJ & object, VRHand hand) {
	VertexId vertex = getHoldVertex(object, hand);
	for(const EERIE_LINKED & link : object.linked) {
		if(vertex && link.lidx == vertex && link.obj && link.obj != arrowobj.get()) {
			return glm::length(getHeldItemExtent(*link.obj, link.lidx2)) * (link.io ? link.io->scale : 1.f);
		}
	}
	return 0.f;
}

/*!
 * \return true if an item held in the left hand of the model is drawn mirrored (bows)
 *
 * The left hand is a mirror image of the right hand (the model is symmetric across x and its bones have no rest
 * rotation, see copyMirroredFingers), so a bow attached to it would curve the wrong way. It is drawn as the mirror
 * image (across x in the bone's space) of how the right hand holds it, see adjustVRLinkedTransform.
 */
bool isMirroredInLeftHand(const EERIE_3DOBJ & object, const EERIE_LINKED & link) {
	return link.obj && link.io && object.fastaccess.left_attach && link.lidx == object.fastaccess.left_attach
	       && (link.io->type_flags & OBJECT_TYPE_BOW);
}

/*!
 * Turn the hand so that the object it holds (weapon, torch) points along the controller
 *
 * The object keeps the pose relative to the hand that the game gives it, with the handle inside the fist.
 * The grip pose points through the closed fist, like the blade of a sword.
 */
void alignHeldItem(Skeleton & skeleton, const EERIE_3DOBJ & object, const ArmBones & arm, VRHand hand,
                   const VRPose & grip) {
	
	VertexId vertex = getHoldVertex(object, hand);
	const EERIE_LINKED * held = nullptr;
	for(const EERIE_LINKED & link : object.linked) {
		if(vertex && link.lidx == vertex && link.obj && link.lgroup) {
			held = &link;
			break;
		}
	}
	if(!held) {
		return;
	}
	
	// Torch-like items are turned onto this axis in the hand (see adjustVRLinkedTransform)
	bool torch = player.torch && held->io == player.torch;
	Vec3f axis = torch ? g_torchHoldAxis : getHeldItemAxis(*held->obj, held->lidx2);
	Vec3f gripPosition;
	glm::quat gripOrientation;
	if(axis == Vec3f(0.f) ||!trackingPoseToWorld(grip.position, grip.orientation, gripPosition, gripOrientation)) {
		return;
	}
	
	// Attached objects use the rotation of the bone they are attached to
	if(isMirroredInLeftHand(object, *held)) {
		axis.x = -axis.x;
	}
	Vec3f current = skeleton.bones[held->lgroup].anim.quat * axis;
	// A torch is held up and forwards (y is down), weapons point through the fist
	Vec3f direction = torch ? Vec3f(0.f, -1.f, 1.f) : Vec3f(0.f, 0.f, 1.f);
	Vec3f wanted = gripOrientation * glm::normalize(direction);
	glm::quat change = rotationBetween(glm::normalize(current), glm::normalize(wanted));
	
	Bone & handBone = skeleton.bones[arm.hand];
	handBone.anim.quat = glm::normalize(change * handBone.anim.quat);
	updateBoneDescendants(skeleton, arm.hand);
}

//! The last smoothed grip pose of each hand of the model and the head then (stage space)
struct SmoothedGrip {
	bool valid = false;
	Vec3f position = Vec3f(0.f);
	glm::quat orientation = glm::quat(1.f, 0.f, 0.f, 0.f);
	Vec3f head = Vec3f(0.f);
};
SmoothedGrip g_smoothedGrips[VRHandCount];

/*!
 * Hand smoothing (config.vr.dampenHands, like FRIK's hand damping): the hands of the model follow the controllers
 * keeping 70% of their last pose per frame at 90 Hz, which hides the tremor of the hands. Moving the head (walking in
 * the room) is not smoothed. Only the posed body uses it: pointing, grabbing and strikes follow the controllers.
 */
VRPose smoothGrip(VRHand hand, const VRPose & grip) {

	SmoothedGrip & last = g_smoothedGrips[hand];
	if(!config.vr.dampenHands || !grip.valid) {
		last.valid = false;
		return grip;
	}

	const XrVector3f & left = g_vr->getView(0).pose.position;
	const XrVector3f & right = g_vr->getView(1).pose.position;
	const Vec3f head = Vec3f(left.x + right.x, left.y + right.y, left.z + right.z) * 0.5f;
	VRPose result = grip;
	if(last.valid) {
		const float Retention = 0.7f;
		// The same smoothing at any frame rate, a hitch moves the hand at most three frames' worth
		float frames = glm::clamp(g_vr->getFrameDuration(), 0.f, 3.f / 90.f) * 90.f;
		float move = 1.f - std::pow(Retention, frames);
		Vec3f lag = grip.position - last.position - (head - last.head);
		result.position = grip.position - lag * (1.f - move);
		result.orientation = glm::normalize(glm::slerp(last.orientation, grip.orientation, move));
	}
	last = { true, result.position, result.orientation, head };
	return result;
}

} // anonymous namespace

void applyVRBodyIK(Entity & entity, Skeleton & skeleton) {

	if(!isVRActive() || !g_vr || !entity.obj) {
		return;
	}

	const BodyBones & bones = getBodyBones(*entity.obj);
	// Once for each player mesh (it is created again when the equipment changes), see splitFingers
	if(entity.obj->m_skeleton.get() == &skeleton && skeleton.bones.size() == entity.obj->grouplist.size()) {
		const ArmBones & right = g_bones.arms[VRHandRight];
		const ArmBones & left = g_bones.arms[VRHandLeft];
		mirrorFingerRig(*entity.obj, right.hand, right.indexRoot, right.indexTip, left.hand, left.indexRoot, left.indexTip);
		mirrorFingerRig(*entity.obj, right.hand, right.fingersRoot, right.fingersTip,
		                left.hand, left.fingersRoot, left.fingersTip);
		mirrorHoldVertex(*entity.obj, right.hand, left.hand);
		for(ArmBones & arm : g_bones.arms) {
			splitFingers(*entity.obj, arm);
			splitForearm(*entity.obj, arm);
		}
	}
	const VRInput & input = g_vr->getInput();
	g_boneLengths.assign(skeleton.bones.size(), Vec3f(1.f)); // The animation set the scales again
	for(WristPose & pose : g_wristPoses) {
		pose.valid = false;
	}
	g_hipsValid = false;

	// Cutscenes and other cameras: the game animates the body (the last head pose would freeze it bent)
	if(!isVRPlayerView()) {
		for(SmoothedGrip & smoothed : g_smoothedGrips) {
			smoothed.valid = false;
		}
		for(BodyContact & contact : g_bodyContacts) {
			contact.valid = false;
		}
		for(ElbowEasing & easing : g_elbowEasing) {
			easing = ElbowEasing();
		}
		g_bodyEasing.valid = false;
		return;
	}

	// The bodies of the NPCs within reach stop the hands and weapons (see stopAtNpcBodies)
	if(config.vr.npcContact) {
		physics::keepNpcCollisionNear(entity.pos, 300.f);
	}

	// The spine first: it moves the shoulders
	Vec3f pivot;
	if(bones.spine.valid() && solveSpine(skeleton, bones.spine, bones.legs, pivot)) {
		easeBodyPose(skeleton, bones.spine, pivot);
	} else {
		g_bodyEasing.valid = false;
	}
	aimStrikesAtGaze(skeleton, bones);

	// Not the bow (the drawing hand is at its string) or the torch
	VRPose grips[VRHandCount];
	bool weapons[VRHandCount];
	for(size_t hand = 0; hand < VRHandCount; hand++) {
		grips[hand] = smoothGrip(VRHand(hand), input.getHand(VRHand(hand)).grip);
		weapons[hand] = isHoldingWeapon(*entity.obj, VRHand(hand));
		if(!weapons[hand]) {
			g_weaponDrawn[hand] = false;
		}
	}
	Vec3f pushes[VRHandCount];
	collideHandsWithWeapons(grips, weapons, pushes);
	for(size_t hand = 0; hand < VRHandCount; hand++) {
		// The hands stay with the object they hold where it stopped at a wall (see VRGrab)
		pushes[hand] += getVRHeldHandCorrection(VRHand(hand));
	}

	/*
	 * A weapon held with both hands (see VRCombat): the second hand is on its handle, always one fist behind the
	 * weapon hand along the weapon as it is drawn, turned like the weapon hand, and moves with the weapon where it is
	 * stopped (instead of colliding with it).
	 *
	 * Placed like the weapon hand, then moved along the handle: the left hand is the mirror of the right one and the
	 * weapon is not exactly along the controller, so where its hold point ends up is measured and corrected each frame
	 * (the hand was below the end of the handle and beside it, user).
	 */
	bool onHandle[VRHandCount] = { false, false };
	{
		/*
		 * A fist behind the weapon hand, but not past the end of the handle (the handles of the swords that can be
		 * held with both hands are mostly short, one-handed in the game: the hand was beyond the pommel, user)
		 */
		const float FistWidth = 9.5f; // cm
		const float FistHalf = 4.f;   // cm
		const VRHand weaponHand = getVRWeaponHand();
		const VRHand secondHand = (weaponHand == VRHandLeft) ? VRHandRight : VRHandLeft;
		const ArmBones & weaponArm = bones.arms[weaponHand];
		const ArmBones & secondArm = bones.arms[secondHand];
		const VRPose secondController = grips[secondHand];
		float offset;
		Vec3f weaponWrist;
		glm::quat weaponOrientation;
		bool holding = getVRWeaponHandleOffset(secondHand, offset) && g_weaponDrawn[weaponHand] && secondArm.valid()
		               && getWristTarget(grips[weaponHand], weaponWrist, weaponOrientation);
		Vec3f axis = g_weaponTip[weaponHand] - g_weaponBase[weaponHand];
		holding = holding && glm::length(axis) > 1.f;
		if(holding) {

			axis = glm::normalize(axis);
			float gap = glm::clamp(g_weaponHandle[weaponHand] - FistHalf, 5.f, FistWidth);
			Vec3f wanted = g_weaponBase[weaponHand] - axis * gap;

			/*
			 * Turned like the weapon hand: its mirror image across the plane along the weapon that points ahead of the
			 * player (the thumbs both towards the blade, the backs of the hands outwards). The weapon hand is turned by
			 * the game's hold, not like its controller: turned like the controller the second hand was tilted (user).
			 * Its hand as drawn last frame, mirrored, then the grip orientation that solveArm turns into that hand.
			 */
			Vec3f through = glm::normalize(weaponOrientation * Vec3f(0.f, 0.f, 1.f)); // See solveArm
			glm::quat orientation = glm::normalize(glm::quat(through, axis) * weaponOrientation);
			Vec3f right = angleToVectorXZ(player.angle.getYaw() - 90.f);
			Vec3f normal = right - axis * glm::dot(right, axis);
			glm::mat3x3 across(1.f);
			if(glm::length(normal) > 0.1f) {
				normal = glm::normalize(normal);
				across = glm::mat3x3(1.f) - 2.f * glm::outerProduct(normal, normal);
				if(g_lastHandValid[weaponHand]) {
					glm::mat3x3 restMirror(1.f);
					restMirror[0][0] = -1.f; // The model is symmetric in x
					glm::mat3x3 hand = across * glm::mat3_cast(g_lastHandQuat[weaponHand]) * restMirror;
					glm::mat3x3 local = makeBodyFrame(skeleton.bones[secondArm.indexRoot].transinit_global,
					                                  skeleton.bones[secondArm.thumb].transinit_global);
					glm::mat3x3 controller = makeBodyFrame(vr::toArxBasis(FingerDirection),
					                                       vr::toArxBasis(ThumbDirection));
					orientation = glm::normalize(glm::quat_cast(hand * local * glm::transpose(controller)));
				}
			}

			/*
			 * Turned around the handle like the real hand: the roll of its controller around the weapon (user). The
			 * thumb sides of the hand and of the controller, seen along the weapon.
			 */
			Vec3f realWrist;
			glm::quat realOrientation;
			if(getWristTarget(secondController, realWrist, realOrientation)) {
				Vec3f thumb = vr::toArxBasis(ThumbDirection);
				Vec3f held = orientation * thumb;
				Vec3f real = realOrientation * thumb;
				held -= axis * glm::dot(held, axis);
				real -= axis * glm::dot(real, axis);
				if(glm::length(held) > 0.1f && glm::length(real) > 0.1f) {
					held = glm::normalize(held);
					real = glm::normalize(real);
					float angle = std::atan2(glm::dot(axis, glm::cross(held, real)), glm::dot(held, real));
					orientation = glm::normalize(glm::angleAxis(angle, axis) * orientation);
				}
			}

			/*
			 * Placed so that the middle of its fist is on the handle: where the handle goes through the weapon fist,
			 * mirrored (the left hand has the mirrored shape of the right hand holding the weapon, see below). The
			 * wrist relative to it is kept in the frame of the hand, so it stays right when the hand turns around the
			 * handle; measured on the hand as drawn and corrected each frame.
			 */
			if(!g_handleHeld) {
				// To start with: the weapon wrist from its handle, mirrored
				g_handleCorrection = glm::inverse(orientation) * (across * (weaponWrist - g_weaponBase[weaponHand]));
			}
			Vec3f fist;
			Vec3f weaponFist;
			if(g_handleHeld && getFistCenter(*entity.obj, secondArm, fist)
			   && getFistCenter(*entity.obj, weaponArm, weaponFist)) {
				Vec3f onLine = g_weaponBase[weaponHand] + axis * glm::dot(weaponFist - g_weaponBase[weaponHand], axis);
				Vec3f rest = glm::inverse(skeleton.bones[weaponArm.hand].anim.quat) * (onLine - weaponFist);
				rest.x = -rest.x;
				fist += g_lastHandQuat[secondHand] * rest;
				Vec3f error = wanted - fist;
				g_handleCorrection += glm::inverse(orientation) * error * 0.5f;
				if(glm::length(g_handleCorrection) > 40.f) {
					g_handleCorrection = glm::normalize(g_handleCorrection) * 40.f;
				}
			}

			grips[secondHand] = grips[weaponHand];
			Vec3f trackingPosition;
			glm::quat trackingOrientation;
			if(worldPoseToTracking(weaponWrist, orientation, trackingPosition, trackingOrientation)) {
				grips[secondHand].orientation = trackingOrientation;
			}
			Vec3f wrist;
			glm::quat unused;
			if(getWristTarget(grips[secondHand], wrist, unused)) {
				pushes[secondHand] = wanted + orientation * g_handleCorrection - wrist;
				onHandle[secondHand] = true;
			} else {
				holding = false;
			}
		}
		g_handleHeld = holding;
	}

	for(size_t hand = 0; hand < VRHandCount; hand++) {
		const ArmBones & arm = bones.arms[hand];
		if(arm.valid()) {
			const VRHandState & state = input.getHand(VRHand(hand));
			solveArm(skeleton, arm, VRHand(hand), grips[hand], getHeldItemReach(*entity.obj, VRHand(hand)), pushes[hand]);
			if(grips[hand].valid) {
				if(isHoldingItem(*entity.obj, VRHand(hand))) {
					// The animation of the game wraps the fingers around the handle: keep it, only aim the item
					alignHeldItem(skeleton, *entity.obj, arm, VRHand(hand), grips[hand]);
					if(isHoldingTorch(*entity.obj, VRHand(hand))) {
						// The game does not animate a hand holding the torch: a fist around it
						VRHandState fist = state;
						fist.squeeze = fist.trigger = 1.f;
						curlFingers(skeleton, arm, fist, entity.anims[ANIM_1H_WAIT], &bones.arms[VRHandRight],
						            hand == VRHandLeft);
					} else if(hand == VRHandLeft) {
						/*
						 * The game only holds items in the right hand, and animates its fingers around the handle: the
						 * left hand (done first, before the right hand fingers may be curled) gets that pose mirrored
						 */
						copyMirroredFingers(skeleton, bones.arms[VRHandRight], arm);
					}
				} else {
					// The fist pose of the game's right hand, mirrored for the left hand: closed around the book held
					// by its corner (see VRSystem::getBookPose)
					VRHandState fingers = state;
					if(g_vr && g_vr->isBookInHand() && g_vr->getBookHand() == VRHand(hand)) {
						fingers.squeeze = fingers.trigger = 1.f;
					}
					if(onHandle[hand]) {
						fingers.squeeze = fingers.trigger = 1.f; // Around the handle of the weapon
					}
					if(onHandle[hand] && hand == VRHandLeft) {
						// Wrapped around the handle like the right hand holding it (animated by the game), mirrored
						copyMirroredFingers(skeleton, bones.arms[VRHandRight], arm);
					} else {
						curlFingers(skeleton, arm, fingers, entity.anims[ANIM_1H_WAIT], &bones.arms[VRHandRight],
						            hand == VRHandLeft);
					}
				}
				// In the magic mode the hand drawing the runes points like in the game, also holding a weapon (user)
				if(g_vr && g_vr->isMagicMode() && g_vr->getPointerHand() == VRHand(hand)) {
					curlFingers(skeleton, arm, state, nullptr, nullptr, false, true);
				}
				// The shape of the hand for the contacts with the weapon in the other hand
				VertexGroupId tip = arm.fingersTip ? arm.fingersTip : arm.indexRoot;
				Vec3f wrist;
				glm::quat orientation;
				if(getWristTarget(grips[hand], wrist, orientation)) {
					g_fingersFromWrist[hand] = glm::inverse(orientation)
					                           * (skeleton.bones[tip].anim.trans - skeleton.bones[arm.wrist].anim.trans);
				}
			}
		}
	}

	// The hands as drawn, for the second hand on a weapon handle next frame
	for(size_t hand = 0; hand < VRHandCount; hand++) {
		const ArmBones & arm = bones.arms[hand];
		g_lastHandValid[hand] = arm.valid() && grips[hand].valid;
		if(g_lastHandValid[hand]) {
			g_lastHandQuat[hand] = skeleton.bones[arm.hand].anim.quat;
		}
	}

	// The hands and the weapons in them push items, where they are drawn (see physics::updateItemPusher)
	{
		const float HandRadius = 4.f; // cm
		const float BladeRadius = 2.f; // cm
		float dt = glm::clamp(g_vr->getFrameDuration(), 0.001f, 0.1f);
		for(size_t hand = 0; hand < VRHandCount; hand++) {
			const ArmBones & arm = bones.arms[hand];
			bool handValid = arm.valid() && grips[hand].valid;
			Vec3f wrist(0.f);
			Vec3f fingers(0.f);
			if(handValid) {
				VertexGroupId tip = arm.fingersTip ? arm.fingersTip : arm.indexRoot;
				wrist = skeleton.bones[arm.wrist].anim.trans;
				fingers = skeleton.bones[tip].anim.trans;
			}
			physics::updateItemPusher(hand, handValid, wrist, fingers, HandRadius, dt);
			bool weaponValid = handValid && weapons[hand] && g_weaponDrawn[hand];
			physics::updateItemPusher(2 + hand, weaponValid, g_weaponBase[hand], g_weaponTip[hand], BladeRadius, dt);
		}
	}

	if(bones.legs[0].valid() && bones.legs[1].valid()) {
		for(size_t leg = 0; leg < VRHandCount; leg++) {
			g_hipPositions[leg] = skeleton.bones[bones.legs[leg].hip].anim.trans;
		}
		g_hipsValid = true;
	}

}

const std::vector<bool> * getVRUpperLayerBones(const EERIE_3DOBJ & object) {
	
	if(!isVRMotionControlled() || !object.m_skeleton || !isVRPlayerView()) {
		return nullptr;
	}
	
	static const EERIE_3DOBJ * s_object = nullptr;
	static std::vector<bool> s_mask;
	const Skeleton & skeleton = *object.m_skeleton;
	if(s_object != &object || s_mask.size() != skeleton.bones.size()) {
		const BodyBones & bones = getBodyBones(object);
		s_mask.assign(skeleton.bones.size(), false);
		for(VertexGroupId group : skeleton.bones.handles()) {
			for(const ArmBones & arm : bones.arms) {
				if(arm.hand && (group == arm.hand || isBoneDescendant(skeleton, group, arm.hand))) {
					s_mask[size_t(group)] = true;
				}
			}
		}
		s_object = &object;
	}
	
	return &s_mask;
}

float getVRWeaponHandleLength(VRHand hand) {
	return (hand < VRHandCount && g_weaponDrawn[hand]) ? g_weaponHandle[hand] : 0.f;
}

bool isVRWeaponInWall(VRHand hand) {
	return isVRMotionControlled() && g_weaponInWall[hand];
}

bool getVRHipPosition(VRHand side, Vec3f & position) {
	
	if(!isVRMotionControlled() || !g_hipsValid) {
		return false;
	}
	
	position = g_hipPositions[side];
	return true;
}

float getVRBeltDistance(const Vec3f & position, const Vec3f & wrist) {

	Vec3f offset = wrist - position;
	Vec3f across = g_hipPositions[VRHandRight] - g_hipPositions[VRHandLeft];
	across.y = 0.f;
	if(!isVRSeated() || !g_hipsValid || glm::length(across) < 1.f) {
		return glm::length(offset);
	}

	/*
	 * Seated, the chair is in the way of the hips (user): the place also reaches forwards over the thigh and upwards,
	 * but no further to the back or the outside. Up is -y, forward is along x right cross y down.
	 */
	const float Forward = 20.f * getVRBodyScale();
	const float Up = 15.f * getVRBodyScale();
	const Vec3f forward = glm::normalize(glm::cross(across, Vec3f(0.f, 1.f, 0.f)));
	const Vec3f up(0.f, -1.f, 0.f);
	offset -= forward * glm::clamp(glm::dot(offset, forward), 0.f, Forward);
	offset -= up * glm::clamp(glm::dot(offset, up), 0.f, Up);
	return glm::length(offset);
}

bool getVRSheathHilt(VRHand hand, Vec3f & hilt) {
	
	// Where the game shows the sheathed weapon (on the back, seen in third person): its grip is at this vertex
	const Entity * io = entities.player();
	if(!isVRMotionControlled() || !io || !io->obj) {
		return false;
	}
	VertexId vertex = io->obj->fastaccess.weapon_attach;
	if(!vertex || size_t(vertex) >= io->obj->vertexWorldPositions.size()) {
		return false;
	}
	
	hilt = io->obj->vertexWorldPositions[vertex].v;
	
	// For the hand on the other side: the same spot over the other shoulder, mirrored across the chest
	const BodyBones & bones = getBodyBones(*io->obj);
	Vec3f center = io->pos;
	if(bones.spine.chest && io->obj->m_skeleton) {
		center = io->obj->m_skeleton->bones[bones.spine.chest].anim.trans;
	}
	Vec3f right = angleToVectorXZ(player.angle.getYaw() - 90.f);
	float side = glm::dot(hilt - center, right);
	if((side > 0.f) != (hand == VRHandRight)) {
		hilt -= right * (2.f * side);
	}
	
	return true;
}

Vec3f getVRArrowRaise() {
	// Just above the hand, straight up (the thumb side of the controller pointed down with some grips)
	const float Up = 6.f; // cm
	return Vec3f(0.f, -Up * getVRBodyScale(), 0.f); // y points down
}

bool getVRArrowRest(Vec3f & rest) {
	
	// Just above the grip of the bow as it is drawn (its grip vertex)
	Entity * bow = entities.get(player.equiped[EQUIP_SLOT_WEAPON]);
	if(!isVRMotionControlled() || !bow || !bow->obj) {
		return false;
	}
	VertexId grip = bow->obj->fastaccess.primary_attach;
	if(!grip || size_t(grip) >= bow->obj->vertexWorldPositions.size()) {
		return false;
	}
	
	/*
	 * The grip vertex is on the inside of the grip, beside the bow: move it horizontally to the center of the bow at the
	 * grip (its vertices close to the grip vertex), keeping the height. The center of the whole bow is far off, towards
	 * its curved limbs.
	 */
	const auto & vertices = bow->obj->vertexWorldPositions;
	const Vec3f gripPosition = vertices[grip].v;
	const float Near = 8.f * getVRBodyScale(); // cm
	Vec3f center(0.f);
	size_t count = 0;
	for(const auto & vertex : vertices) {
		if(glm::distance(vertex.v, gripPosition) < Near) {
			center += vertex.v;
			count++;
		}
	}
	Vec3f side(0.f);
	if(count > 0) {
		side = center / float(count) - gripPosition;
		side.y = 0.f;
	}

	rest = vertices[grip].v + side + getVRArrowRaise();
	return true;
}

void adjustVRLinkedTransform(const Entity & entity, const EERIE_LINKED & link, TransformInfo & transform) {
	
	if(!isVRMotionControlled() || !isVRPlayerView() || !entity.obj) {
		return;
	}
	
	if(arrowobj && link.obj == arrowobj.get()) {
		/*
		 * The arrow held to shoot (see VRCombat) lies just above the drawing hand and points at its rest just above the
		 * bow's grip, along the drawn string: turn it around its nock (attach) so that its tip points there
		 */
		Vec3f axis = getHeldItemAxis(*link.obj, link.lidx2);
		Vec3f rest;
		if(axis == Vec3f(0.f) || !getVRArrowRest(rest)) {
			return;
		}
		transform.pos += getVRArrowRaise();
		Vec3f toBow = rest - transform.pos;
		if(glm::length(toBow) < 1.f) {
			return;
		}
		Vec3f current = glm::normalize(transform.rotation * axis);
		transform.rotation = glm::normalize(rotationBetween(current, glm::normalize(toBow)) * transform.rotation);
		return;
	}
	
	if(player.torch && link.io == player.torch && link.obj) {
		// Turned around its attach point so that it lies in the hand like the torch (see g_torchHoldAxis)
		Vec3f axis = getHeldItemAxis(*link.obj, link.lidx2);
		if(axis != Vec3f(0.f)) {
			transform.rotation = glm::normalize(transform.rotation * rotationBetween(axis, g_torchHoldAxis));
		}
		/*
		 * The torch is attached at the end of its handle, so the hand held it by the very end (user): it is moved down
		 * through the hand, away from its flame, so that the hand holds it a little further up (30% was too far)
		 */
		VertexId fire = link.obj->fastaccess.fire;
		if(fire && size_t(fire) < link.obj->vertexlist.size() && size_t(link.lidx2) < link.obj->vertexlist.size()) {
			const float Down = 0.15f; // Of the way from the attach point to the flame
			Vec3f toFire = link.obj->vertexlist[fire].v - link.obj->vertexlist[link.lidx2].v;
			transform.pos -= transform.rotation * (toFire * Down) * transform.scale;
		}
		return;
	}

	if(link.io && (link.io->type_flags & (OBJECT_TYPE_DAGGER | OBJECT_TYPE_1H | OBJECT_TYPE_2H)) && g_vr) {
		/*
		 * Held weapons sit a little further forward in the fist and towards the body's middle (user): 1 cm along the
		 * controller's pointing direction and 1 cm inwards (left for the right hand, right for the left hand)
		 */
		VRHand hand = VRHandCount;
		if(link.lidx == getHoldVertex(*entity.obj, VRHandRight)) {
			hand = VRHandRight;
		} else if(link.lidx == getHoldVertex(*entity.obj, VRHandLeft)) {
			hand = VRHandLeft;
		}
		// The left hand held them facing the other way than the right hand (user): half a turn around the blade
		if(hand == VRHandLeft) {
			Vec3f axis = getHeldItemAxis(*link.obj, link.lidx2);
			if(axis != Vec3f(0.f)) {
				transform.rotation = glm::normalize(transform.rotation * glm::angleAxis(glm::pi<float>(), axis));
			}
		}
		const VRPose & grip = (hand != VRHandCount) ? g_vr->getInput().getHand(hand).grip : VRPose();
		Vec3f gripPosition;
		glm::quat gripOrientation;
		if(grip.valid && trackingPoseToWorld(grip.position, grip.orientation, gripPosition, gripOrientation)) {
			const float Inwards = 0.01f; // m
			const float Forwards = 0.01f; // m
			// OpenXR grip space: +x to the right, -z forwards through the fist
			Vec3f offset((hand == VRHandRight) ? -Inwards : Inwards, 0.f, -Forwards);
			transform.pos += gripOrientation * (vr::toArxBasis(offset) * (100.f * config.vr.worldScale));
		}
		// The blade as drawn, for the contacts with the other hand (see collideHandsWithWeapons)
		if(hand != VRHandCount) {
			g_weaponBase[hand] = transform.pos;
			g_weaponTip[hand] = transform.pos + transform.rotation * (getHeldItemExtent(*link.obj, link.lidx2) * transform.scale);
			g_weaponHandle[hand] = getHeldItemHandle(*link.obj, link.lidx2) * transform.scale;
			g_weaponDrawn[hand] = true;
		}
		return;
	}

	if(!isMirroredInLeftHand(*entity.obj, link)) {
		return;
	}
	
	/*
	 * The mirror across x in the bone's space: a half turn around x with a negative scale is the reflection
	 * diag(-1, 1, 1), the faces are then culled the other way (see the linked objects in AnimationRender)
	 */
	transform.rotation = glm::normalize(transform.rotation * glm::angleAxis(glm::pi<float>(), Vec3f(1.f, 0.f, 0.f)));
	transform.scale = -transform.scale;
}

bool getVRSheathTransform(const Entity & entity, const EERIE_LINKED & link, TransformInfo & transform) {
	
	if(!entity.obj || !entity.obj->m_skeleton || !link.obj || !link.lgroup) {
		return false;
	}
	
	// Like the game draws it in third person, attached to the back
	transform = TransformInfo(entity.obj->vertexWorldPositions[link.lidx].v,
	                          entity.obj->m_skeleton->bones[link.lgroup].anim.quat,
	                          link.io ? link.io->scale : 1.f);
	transform.pos = transform(link.obj->vertexlist[link.obj->origin].v - link.obj->vertexlist[link.lidx2].v);
	return true;
}

bool getVRBeltTransform(VRHand side, const EERIE_3DOBJ & item, float scale, TransformInfo & transform, Vec3f & centre) {
	
	if(!isVRMotionControlled() || !isVRPlayerView() || !g_hipsValid || item.vertexlist.empty()) {
		return false;
	}
	
	Vec3f across = g_hipPositions[VRHandRight] - g_hipPositions[VRHandLeft];
	across.y = 0.f;
	if(glm::length(across) < 1.f) {
		return false;
	}
	Vec3f outward = glm::normalize((side == VRHandRight) ? across : -across);
	
	// From the end to the flame (fire vertex), or along the longest extent from the origin
	VertexId bottom = item.origin;
	Vec3f axis = getHeldItemExtent(item, bottom);
	if(item.fastaccess.fire && size_t(item.fastaccess.fire) < item.vertexlist.size()) {
		Vec3f toFire = item.vertexlist[item.fastaccess.fire].v - item.vertexlist[bottom].v;
		if(glm::length(toFire) > glm::length(axis) * 0.5f) {
			axis = toFire;
		}
	}
	float length = glm::length(axis) * scale;
	if(length < 1.f) {
		return false;
	}
	
	// Tucked into the belt at the outside of the hip, the flame end up and tilted outwards
	const float BeltOffset = 9.f * getVRBodyScale(); // cm outwards from the hip joint
	const float tilt = glm::radians(25.f);
	Vec3f along = glm::normalize(Vec3f(0.f, -std::cos(tilt), 0.f) + outward * std::sin(tilt));
	glm::quat rotation = rotationBetween(glm::normalize(axis), along);
	centre = g_hipPositions[side] + outward * BeltOffset;
	Vec3f middle = item.vertexlist[bottom].v + axis * 0.5f; // Object space, drawn as rotation * vertex * scale + pos
	transform = TransformInfo(centre - (rotation * middle) * scale, rotation, scale);
	return true;
}

bool getVRForearm(VRHand hand, Vec3f & elbow, Vec3f & wrist) {
	
	const WristPose & pose = g_wristPoses[hand];
	if(!isVRMotionControlled() || !pose.valid || glm::distance(pose.elbow, pose.position) < 1.f) {
		return false;
	}
	
	elbow = pose.elbow;
	wrist = pose.position;
	return true;
}

bool getVRWristPose(VRHand hand, Vec3f & position, glm::quat & gripOrientation) {
	
	const WristPose & pose = g_wristPoses[hand];
	if(!isVRMotionControlled() || !pose.valid) {
		return false;
	}
	
	position = pose.position;
	gripOrientation = pose.gripOrientation;
	return true;
}

Vec3f getVRModelOffset() {
	if(!isVRPlayerView()) {
		return Vec3f(0.f); // Not posed from the headset, see applyVRBodyIK
	}
	// The neck of the player model is 5 cm behind its feet: move the model back so that the torso stays upright
	// when the neck is placed config.vr.bodyOffset behind the eyes, which are above the feet
	float back = std::max(config.vr.bodyOffset * 100.f - 5.f * getVRBodyScale(), 0.f);
	return -angleToVectorXZ(player.angle.getYaw()) * back;
}
