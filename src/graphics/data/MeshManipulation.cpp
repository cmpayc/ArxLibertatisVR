/*
 * Copyright 2011-2022 Arx Libertatis Team (see the AUTHORS file)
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
/* Based on:
===========================================================================
ARX FATALIS GPL Source Code
Copyright (C) 1999-2010 Arkane Studios SA, a ZeniMax Media company.

This file is part of the Arx Fatalis GPL Source Code ('Arx Fatalis Source Code'). 

Arx Fatalis Source Code is free software: you can redistribute it and/or modify it under the terms of the GNU General Public 
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

Arx Fatalis Source Code is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied 
warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with Arx Fatalis Source Code.  If not, see 
<http://www.gnu.org/licenses/>.

In addition, the Arx Fatalis Source Code is also subject to certain additional terms. You should have received a copy of these 
additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Arx 
Fatalis Source Code. If not, please request a copy in writing from Arkane Studios at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing Arkane Studios, c/o 
ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.
===========================================================================
*/
// Code: Cyril Meynier
//
// Copyright (c) 1999-2000 ARKANE Studios SA. All rights reserved

#include "graphics/data/MeshManipulation.h"

#include <stddef.h>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "game/Entity.h"

#include "graphics/BaseGraphicsTypes.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Vertex.h"
#include "graphics/data/Mesh.h"
#include "graphics/data/TextureContainer.h"

#include "io/resource/PakReader.h"
#include "io/log/Logger.h"

#include "math/Types.h"
#include "math/Vector.h"

#include "platform/Platform.h"

#include "scene/Object.h"

void EERIE_MESH_TWEAK_Skin(EERIE_3DOBJ * obj, const res::path & s1, const res::path & s2) {
	
	LogDebug("Tweak Skin " << s1 << " " << s2);
	
	if(obj == nullptr || s1.empty() || s2.empty()) {
		LogError << "Tweak Skin got NULL Pointer";
		return;
	}
	
	LogDebug("Tweak Skin " << s1 << " " << s2);
	
	res::path skintochange = "graph/obj3d/textures" / s1;
	
	res::path skinname = "graph/obj3d/textures" / s2;
	TextureContainer * tex = TextureContainer::Load(skinname);
	if(!tex) {
		return;
	}
	
	if(obj->originalMaterials.empty()) {
		obj->originalMaterials.reserve(obj->materials.size());
		for(TextureContainer * texture : obj->materials) {
			obj->originalMaterials.emplace_back(texture ? texture->m_texName : std::string_view());
		}
	}
	
	arx_assert(obj->originalMaterials.size() == obj->materials.size());
	
	bool found = false;
	
	for(MaterialId id : obj->materials.handles()) {
		if(obj->originalMaterials[id] == skintochange) {
			obj->materials[id] = tex;
			found = true;
		}
	}
	
	if(found) {
		return;
	}
	
	for(TextureContainer * & texture : obj->materials) {
		if(texture->m_texName == skintochange) {
			texture = tex;
		}
	}
	
}

bool IsInSelection(const EERIE_3DOBJ * obj, VertexId vert, VertexSelectionId tw) {
	
	if(!obj || !tw) {
		return false;
	}
	
	const EERIE_SELECTIONS & sel = obj->selections[tw];
	
	return std::find(sel.selected.begin(), sel.selected.end(), vert) != sel.selected.end();
}

namespace {

struct PositionHash {

	size_t operator()(const Vec3f & position) const noexcept {
		// + 0.f turns -0.f into 0.f, which compares equal
		size_t hash = std::hash<float>()(position.x + 0.f);
		hash = hash * 31 + std::hash<float>()(position.y + 0.f);
		hash = hash * 31 + std::hash<float>()(position.z + 0.f);
		return hash;
	}

};

/*!
 * Builds the merged mesh of a tweak.
 *
 * Vertices are only added if there is no vertex at the same position yet, so positions are unique and vertex and face
 * lookups by position can use hash tables instead of searching the whole mesh.
 */
class MeshBuilder {

	EERIE_3DOBJ & m_obj;
	std::unordered_map<Vec3f, VertexId, PositionHash> m_vertices;
	std::unordered_set<u64> m_faces;

	static u64 faceKey(VertexId a, VertexId b, VertexId c) {
		return (u64(a) << 42) | (u64(b) << 21) | u64(c);
	}

public:

	explicit MeshBuilder(EERIE_3DOBJ & obj) : m_obj(obj) { }

	VertexId find(Vec3f position) const {
		auto it = m_vertices.find(position);
		return it == m_vertices.end() ? VertexId() : it->second;
	}

	VertexId addVertex(const EERIE_VERTEX & vertex) {

		if(VertexId index = find(vertex.v)) {
			return index;
		}

		m_obj.vertexlist.push_back(vertex);
		m_vertices.emplace(vertex.v, m_obj.vertexlist.last());

		return m_obj.vertexlist.last();
	}

	void addFace(const EERIE_FACE & face, const EERIE_3DOBJ & source) {

		// Check Already existing faces
		VertexId a = find(source.vertexlist[face.vid[0]].v);
		VertexId b = find(source.vertexlist[face.vid[1]].v);
		VertexId c = find(source.vertexlist[face.vid[2]].v);
		if(a && b && c && m_faces.find(faceKey(a, b, c)) != m_faces.end()) {
			return;
		}

		EERIE_FACE & newface = m_obj.facelist.emplace_back(face);
		newface.vid[0] = addVertex(source.vertexlist[face.vid[0]]);
		newface.vid[1] = addVertex(source.vertexlist[face.vid[1]]);
		newface.vid[2] = addVertex(source.vertexlist[face.vid[2]]);
		newface.material = MaterialId(0);
		m_faces.insert(faceKey(newface.vid[0], newface.vid[1], newface.vid[2]));

		for(MaterialId material : m_obj.materials.handles()) {
			if(face.material && size_t(face.material) < source.materials.size()
			   && m_obj.materials[material] == source.materials[face.material]) {
				newface.material = material;
				break;
			}
		}

	}

	void addNamedVertex(std::string_view name, const EERIE_VERTEX & vertex) {

		VertexId newvert = addVertex(vertex);

		for(const EERIE_ACTIONLIST & action : m_obj.actionlist) {
			if(action.name == name) {
				return;
			}
		}

		EERIE_ACTIONLIST & action = m_obj.actionlist.emplace_back();
		action.name = name;
		action.idx = newvert;

	}

	void copySelection(const EERIE_3DOBJ & source, VertexSelectionId sourceSelection, VertexSelectionId destSelection) {

		auto & selection = m_obj.selections[destSelection].selected;
		std::vector<bool> selected(m_obj.vertexlist.size(), false);
		for(VertexId vertex : selection) {
			selected[size_t(vertex)] = true;
		}

		for(VertexId sourceVertex : source.selections[sourceSelection].selected) {
			if(VertexId destVertex = find(source.vertexlist[sourceVertex].v); destVertex && !selected[size_t(destVertex)]) {
				selected[size_t(destVertex)] = true;
				selection.push_back(destVertex);
			}
		}

	}

};

//! Membership of the vertices of an object in one selection
class SelectionMask {

	std::vector<bool> m_selected;

public:

	SelectionMask(const EERIE_3DOBJ & obj, VertexSelectionId selection)
		: m_selected(obj.vertexlist.size(), false) {
		if(selection) {
			for(VertexId vertex : obj.selections[selection].selected) {
				m_selected[size_t(vertex)] = true;
			}
		}
	}

	bool operator()(VertexId vertex) const {
		return size_t(vertex) < m_selected.size() && m_selected[size_t(vertex)];
	}

};

} // anonymous namespace

MaterialId addMaterial(EERIE_3DOBJ & obj, TextureContainer * material) {
	
	if(!material) {
		return { };
	}
	
	for(MaterialId id : obj.materials.handles()) {
		if(obj.materials[id] == material) {
			return id;
		}
	}
	
	obj.materials.push_back(material);
	
	return obj.materials.last();
}

static std::unique_ptr<EERIE_3DOBJ> CreateIntermediaryMesh(const EERIE_3DOBJ * obj1, const EERIE_3DOBJ * obj2,
                                                           TweakFlag tw) {
	
	VertexSelectionId sel_head1;
	VertexSelectionId sel_head2;
	VertexSelectionId sel_torso1;
	VertexSelectionId sel_torso2;
	VertexSelectionId sel_legs1;
	VertexSelectionId sel_legs2;
	
	// First we retreive selection groups indexes
	for(VertexSelectionId selection : obj1->selections.handles()) {
		if(obj1->selections[selection].name == "head") {
			sel_head1 = selection;
		} else if(obj1->selections[selection].name == "chest") {
			sel_torso1 = selection;
		} else if(obj1->selections[selection].name == "leggings") {
			sel_legs1 = selection;
		}
	}
	
	for(VertexSelectionId selection : obj2->selections.handles()) {
		if(obj2->selections[selection].name == "head") {
			sel_head2 = selection;
		} else if(obj2->selections[selection].name == "chest") {
			sel_torso2 = selection;
		} else if(obj2->selections[selection].name == "leggings") {
			sel_legs2 = selection;
		}
	}
	
	if(!sel_head1 || !sel_head2 || !sel_torso1 || !sel_torso2 || !sel_legs1 || !sel_legs2) {
		return nullptr;
	}
	
	VertexSelectionId tw1;
	VertexSelectionId tw2;
	VertexSelectionId iw1;
	VertexSelectionId jw1;
	
	if(tw == TWEAK_HEAD) {
		tw1 = sel_head1;
		tw2 = sel_head2;
		iw1 = sel_torso1;
		jw1 = sel_legs1;
	}
	
	if(tw == TWEAK_TORSO) {
		tw1 = sel_torso1;
		tw2 = sel_torso2;
		iw1 = sel_head1;
		jw1 = sel_legs1;
	}
	
	if(tw == TWEAK_LEGS) {
		tw1 = sel_legs1;
		tw2 = sel_legs2;
		iw1 = sel_torso1;
		jw1 = sel_head1;
	}
	
	if(!tw1 || !tw2) {
		return { };
	}
	
	if(!getNamedVertex(obj1, "head2chest") ||
	   !getNamedVertex(obj2, "head2chest") ||
	   !getNamedVertex(obj1, "chest2leggings") ||
	   !getNamedVertex(obj2, "chest2leggings")) {
		return { };
	}
	
	// Work will contain the Tweaked object
	std::unique_ptr<EERIE_3DOBJ> work = std::make_unique<EERIE_3DOBJ>();
	MeshBuilder builder(*work);

	const SelectionMask inTweak1(*obj1, tw1);
	const SelectionMask inTweak2(*obj2, tw2);
	const SelectionMask inOther1(*obj1, iw1);
	const SelectionMask inOther2(*obj1, jw1);
	auto inKept1 = [&](VertexId vertex) { return inOther1(vertex) || inOther2(vertex); };

	// Linked objects are linked to this object.
	if(obj1->linked.size() > obj2->linked.size()) {
		work->linked = obj1->linked;
	} else {
		work->linked = obj2->linked;
	}

	// Is the origin of object in obj1 or obj2 ? Retreives it for work object
	if(inTweak1(obj1->origin)) {
		work->origin = builder.addVertex(obj2->vertexlist[obj2->origin]);
	} else {
		work->origin = builder.addVertex(obj1->vertexlist[obj1->origin]);
	}

	// Recreate Action Points included in work object.for Obj1
	for(size_t i = 0; i < obj1->actionlist.size(); i++) {
		const EERIE_ACTIONLIST & action = obj1->actionlist[i];
		if(inKept1(action.idx) ||
		   action.name == "head2chest" ||
		   action.name == "chest2leggings") {
			builder.addNamedVertex(action.name, obj1->vertexlist[action.idx]);
		}
	}

	// Do the same for Obj2
	for(size_t i = 0; i < obj2->actionlist.size(); i++) {
		const EERIE_ACTIONLIST & action = obj2->actionlist[i];
		if(inTweak2(action.idx) ||
		   action.name == "head2chest" ||
		   action.name == "chest2leggings") {
			builder.addNamedVertex(action.name, obj2->vertexlist[action.idx]);
		}
	}

	// Recreate Vertex using Obj1 Vertexes
	for(VertexId vertex : obj1->vertexlist.handles()) {
		if(inKept1(vertex)) {
			builder.addVertex(obj1->vertexlist[vertex]);
		}
	}

	// The same for Obj2
	for(VertexId vertex : obj2->vertexlist.handles()) {
		if(inTweak2(vertex)) {
			builder.addVertex(obj2->vertexlist[vertex]);
		}
	}

	// Look in Faces for forgotten Vertexes... AND
	// Re-Create TextureContainers Infos
	// We look for texturecontainers included in the future tweaked object
	TextureContainer * tc = nullptr;
	for(const EERIE_FACE & face : obj1->facelist) {
		if(inKept1(face.vid[0]) && inKept1(face.vid[1]) && inKept1(face.vid[2])) {
			if(face.material && tc != obj1->materials[face.material]) {
				tc = obj1->materials[face.material];
				addMaterial(*work, tc);
			}
			builder.addFace(face, *obj1);
		}
	}

	for(const EERIE_FACE & face : obj2->facelist) {
		if(inTweak2(face.vid[0]) || inTweak2(face.vid[1]) || inTweak2(face.vid[2])) {
			if(face.material && tc != obj2->materials[face.material]) {
				tc = obj2->materials[face.material];
				addMaterial(*work, tc);
			}
			builder.addFace(face, *obj2);
		}
	}

	// Recreate Groups
	work->grouplist.resize(std::max(obj1->grouplist.size(), obj2->grouplist.size()));

	for(VertexGroupId group : obj1->grouplist.handles()) {
		work->grouplist[group].name = obj1->grouplist[group].name;
		if(VertexId vertex = builder.find(obj1->vertexlist[obj1->grouplist[group].origin].v)) {
			work->grouplist[group].m_blobShadowSize = obj1->grouplist[group].m_blobShadowSize;
			if(inKept1(obj1->grouplist[group].origin)) {
				work->grouplist[group].origin = vertex;
			}
		}
	}

	for(VertexGroupId group : obj2->grouplist.handles()) {
		if(size_t(group) >= obj1->grouplist.size()) {
			work->grouplist[group].name = obj2->grouplist[group].name;
		}
		if(VertexId vertex = builder.find(obj2->vertexlist[obj2->grouplist[group].origin].v)) {
			work->grouplist[group].m_blobShadowSize = obj2->grouplist[group].m_blobShadowSize;
			if(inTweak2(obj2->grouplist[group].origin)) {
				work->grouplist[group].origin = vertex;
			}
		}
	}

	// Recreate Selection Groups (only the 3 selections needed to reiterate mesh tweaking)
	work->selections.resize(3);
	work->selections[VertexSelectionId(0)].name = "head";
	work->selections[VertexSelectionId(1)].name = "chest";
	work->selections[VertexSelectionId(2)].name = "leggings";
	if(tw == TWEAK_HEAD) {
		builder.copySelection(*obj2, sel_head2, VertexSelectionId(0));
	} else {
		builder.copySelection(*obj1, sel_head1, VertexSelectionId(0));
	}
	if(tw == TWEAK_TORSO) {
		builder.copySelection(*obj2, sel_torso2, VertexSelectionId(1));
	} else {
		builder.copySelection(*obj1, sel_torso1, VertexSelectionId(1));
	}
	if(tw == TWEAK_LEGS) {
		builder.copySelection(*obj2, sel_legs2, VertexSelectionId(2));
	} else {
		builder.copySelection(*obj1, sel_legs1, VertexSelectionId(2));
	}

	// Now recreates other selections...
	for(VertexSelectionId selection : obj1->selections.handles()) {

		if(EERIE_OBJECT_GetSelection(work.get(), obj1->selections[selection].name)) {
			continue;
		}

		work->selections.emplace_back().name = obj1->selections[selection].name;
		builder.copySelection(*obj1, selection, work->selections.last());

		if(VertexSelectionId ii = EERIE_OBJECT_GetSelection(obj2, obj1->selections[selection].name)) {
			builder.copySelection(*obj2, ii, work->selections.last());
		}

	}

	for(VertexSelectionId selection : obj2->selections.handles()) {

		if(EERIE_OBJECT_GetSelection(work.get(), obj2->selections[selection].name)) {
			continue;
		}

		work->selections.emplace_back().name = obj2->selections[selection].name;
		builder.copySelection(*obj2, selection, work->selections.last());

	}

	// Recreate Animation-groups vertex
	std::vector<std::vector<bool>> inGroup(work->grouplist.size(), std::vector<bool>(work->vertexlist.size(), false));
	auto addVertexToGroup = [&](VertexGroupId group, const EERIE_VERTEX & vertex) {
		if(VertexId index = builder.find(vertex.v); index && !inGroup[size_t(group)][size_t(index)]) {
			inGroup[size_t(group)][size_t(index)] = true;
			work->grouplist[group].indexes.push_back(index);
		}
	};

	for(VertexGroupId group : obj1->grouplist.handles()) {
		for(VertexId vertex : obj1->grouplist[group].indexes) {
			addVertexToGroup(group, obj1->vertexlist[vertex]);
		}
	}

	for(VertexGroupId group : obj2->grouplist.handles()) {
		for(VertexId vertex : obj2->grouplist[group].indexes) {
			addVertexToGroup(group, obj2->vertexlist[vertex]);
		}
	}
	
	work->vertexWorldPositions.resize(work->vertexlist.size());
	work->vertexClipPositions.resize(work->vertexlist.size());
	work->vertexColors.resize(work->vertexlist.size());
	
	return work;
}

/*!
 * Keep the eye point (view_attach, where the first person camera is) of a tweaked mesh where the base mesh has it, on
 * the bone of the vertices around it. The armor meshes do not keep it: a helmet replaces the head with the eye point,
 * the plate armor has its own in its chest part, 25 cm too low (the camera was at the chest without VR, user).
 */
static void keepViewPoint(const EERIE_3DOBJ & base, EERIE_3DOBJ & result) {

	VertexId baseView = getNamedVertex(&base, "view_attach");
	if(!baseView) {
		return;
	}
	const EERIE_VERTEX & eye = base.vertexlist[baseView];
	if(VertexId view = getNamedVertex(&result, "view_attach"); view && result.vertexlist[view].v == eye.v) {
		return;
	}

	// The vertex of the result nearest to the eye that moves with a bone (the head)
	std::vector<bool> grouped(result.vertexlist.size(), false);
	for(const VertexGroup & group : result.grouplist) {
		for(VertexId vertex : group.indexes) {
			grouped[size_t(vertex)] = true;
		}
	}
	VertexId nearest;
	float distance = std::numeric_limits<float>::max();
	for(VertexId vertex : result.vertexlist.handles()) {
		float d = arx::distance2(result.vertexlist[vertex].v, eye.v);
		if(grouped[size_t(vertex)] && d < distance) {
			nearest = vertex;
			distance = d;
		}
	}
	if(!nearest) {
		return;
	}

	// A vertex of its own at the eye, in the same groups
	result.vertexlist.push_back(eye);
	VertexId added = result.vertexlist.last();
	result.vertexWorldPositions.resize(result.vertexlist.size());
	result.vertexClipPositions.resize(result.vertexlist.size());
	result.vertexColors.resize(result.vertexlist.size());
	for(VertexGroup & group : result.grouplist) {
		if(std::find(group.indexes.begin(), group.indexes.end(), nearest) != group.indexes.end()) {
			group.indexes.push_back(added);
		}
	}

	for(EERIE_ACTIONLIST & action : result.actionlist) {
		if(action.name == "view_attach") {
			action.idx = added;
			return;
		}
	}
	EERIE_ACTIONLIST & action = result.actionlist.emplace_back();
	action.name = "view_attach";
	action.idx = added;

}

void EERIE_MESH_TWEAK_Do(Entity * io, TweakType tw, const res::path & path) {
	
	if(!io || !io->obj) {
		return;
	}
	
	res::path ftl_file = ("game" / path).set_ext("ftl");
	if((!g_resources->getFile(ftl_file)) && (!g_resources->getFile(path))) {
		return;
	}
	
	if(path.empty() && tw == TWEAK_REMOVE) {
		if(io->tweaky) {
			delete io->obj;
			io->obj = io->tweaky;
			EERIE_Object_Precompute_Fast_Access(io->obj);
			io->tweaky = nullptr;
		}
		return;
	}
	
	if(!(tw & (TWEAK_HEAD | TWEAK_TORSO | TWEAK_LEGS))) {
		return;
	}
	
	std::unique_ptr<EERIE_3DOBJ> tobj = loadObject(path);
	if(!tobj) {
		return;
	}
	
	std::unique_ptr<EERIE_3DOBJ> result;
	if(tw == (TWEAK_HEAD | TWEAK_TORSO | TWEAK_LEGS)) {
		
		result = std::move(tobj); // Replace the entire mesh
		
	} else {
		
		if(tw & TWEAK_HEAD) {
			result = CreateIntermediaryMesh(io->obj, tobj.get(), TWEAK_HEAD);
			if(!result) {
				return;
			}
		}
		if(tw & TWEAK_TORSO) {
			result = CreateIntermediaryMesh(result ? result.get() : io->obj, tobj.get(), TWEAK_TORSO);
			if(!result) {
				return;
			}
		}
		if(tw & TWEAK_LEGS) {
			result = CreateIntermediaryMesh(result ? result.get() : io->obj, tobj.get(), TWEAK_LEGS);
			if(!result) {
				return;
			}
		}
		
		keepViewPoint(io->tweaky ? *io->tweaky : *io->obj, *result);
		
		EERIE_Object_Precompute_Fast_Access(result.get());
		
		EERIE_CreateCedricData(result.get());
		
		// TODO also do this for the other branch?
		io->animBlend.lastanimtime = 0;
		io->animBlend.m_active = false;
		
	}
	
	if(!io->tweaky) {
		io->tweaky = io->obj;
	} else if(io->tweaky != io->obj) {
		delete io->obj;
	}
	
	io->obj = result.release();
	
}
