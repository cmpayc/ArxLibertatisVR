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

// Dynamic shadows of point lights: the cube maps of the shadow casting lights and the pass that darkens the scene, like
// the Direct3D 11 backend

#include "graphics/vulkan/VulkanRenderer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

#include <glm/gtc/matrix_inverse.hpp>

#include "graphics/vulkan/VulkanTexture.h"
#include "io/log/Logger.h"
#include "platform/Platform.h"

// SPIR-V compiled from D3D11Shaders.h by cmake/SPIRVShaders.cmake
#include "vsShadow.h"
#include "psShadowCaster.h"
#include "psShadow.h"
#include "psShadowMS.h"

namespace {

// Bindings, see VulkanPipelines.cpp
const uint32_t ShadowPassVSBinding = 8; // VS b8
const uint32_t ShadowPassPSBinding = 64 + 8; // PS b8
const uint32_t ShadowConstantsBinding = 64 + 9; // PS b9

const size_t MaxShadowMapLights = 6;

struct ShadowPassConstants {
	float face[16]; // From the position relative to the light to the clip space of a cube map face
	float light[4]; // xyz = light position, w = model triangles closer than this to the light are ignored
};

struct ShadowConstants {
	float target[4];     // xy = size, zw = 1 / size
	float projection[4]; // x = 1 / projection[0][0], y = 1 / projection[1][1], z = near, w = far
	float view[3][4];    // Rows of the rotation from the reconstructed view space to world space
	float params[4];     // x = light count, y = filter taps, z = shadow map size
	float fog[4];        // x = fog start, y = fog end
	float region[4];     // The view in the target (one eye in VR): xy = first pixel, zw = size
	float center[4];     // xy = projection[2][0], projection[2][1]: the center of off-center projections (VR)
	// Per light: position relative to the camera + fall start, brightness + fall end + strength + 1 if baked,
	// near plane + far plane + cube index
	float lights[MaxShadowMapLights * 3][4];
};

struct ShadowQuality {
	size_t lights;
	u32 size; //!< Size of each cube map face
	u32 taps; //!< Filter samples per pixel and light
};

// Off, low, medium, high, the same as for Direct3D 11
const ShadowQuality ShadowQualities[] = {
	{ 0, 0, 0 },
	{ 2, 512, 8 },
	{ 4, 1024, 12 },
	{ 6, 1024, 16 },
};

// Near plane of the cube map faces
const float ShadowNearPlane = 2.f;

// Model triangles closer than this to a light are not drawn into its cube map, lights carried by characters (or
// the player's torch at the eyes) are inside their models
const float ShadowCasterMinDistance = 40.f;

// Size of the cells that sort the static world geometry into chunks for culling by the light range
const float ShadowChunkSize = 1000.f;

/*!
 * From positions relative to a light to the clip space of a cube map face, with the face orientations of Direct3D
 * cube maps so that the faces can be sampled with the direction from the light
 */
glm::mat4x4 shadowFaceTransform(size_t face, float nearPlane, float farPlane) {

	// Right, up and forward axis of each face
	static const Vec3f axes[6][3] = {
		{ Vec3f(0.f, 0.f, -1.f), Vec3f(0.f, 1.f, 0.f), Vec3f(1.f, 0.f, 0.f) },
		{ Vec3f(0.f, 0.f, 1.f), Vec3f(0.f, 1.f, 0.f), Vec3f(-1.f, 0.f, 0.f) },
		{ Vec3f(1.f, 0.f, 0.f), Vec3f(0.f, 0.f, -1.f), Vec3f(0.f, 1.f, 0.f) },
		{ Vec3f(1.f, 0.f, 0.f), Vec3f(0.f, 0.f, 1.f), Vec3f(0.f, -1.f, 0.f) },
		{ Vec3f(1.f, 0.f, 0.f), Vec3f(0.f, 1.f, 0.f), Vec3f(0.f, 0.f, 1.f) },
		{ Vec3f(-1.f, 0.f, 0.f), Vec3f(0.f, 1.f, 0.f), Vec3f(0.f, 0.f, -1.f) },
	};

	// 90 degree field of view, depth in [0, 1]
	float a = farPlane / (farPlane - nearPlane);
	float b = -nearPlane * farPlane / (farPlane - nearPlane);

	glm::mat4x4 transform(0.f);
	for(glm::length_t column = 0; column < 3; column++) {
		transform[column][0] = axes[face][0][column];
		transform[column][1] = axes[face][1][column];
		transform[column][2] = axes[face][2][column] * a;
		transform[column][3] = axes[face][2][column];
	}
	transform[3][2] = b;

	return transform;
}

//! \return true if an axis-aligned box intersects a sphere
bool boxIntersectsSphere(const Vec3f & min, const Vec3f & max, const Vec3f & center, float radius) {
	Vec3f closest = glm::clamp(center, min, max);
	Vec3f offset = closest - center;
	return glm::dot(offset, offset) < radius * radius;
}

VkShaderModule createModule(VkDevice device, const unsigned char * code, size_t size) {
	// The arrays generated by dxc are not aligned for uint32_t
	std::vector<uint32_t> words((size + 3) / 4);
	std::memcpy(words.data(), code, size);
	VkShaderModuleCreateInfo info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	info.codeSize = size;
	info.pCode = words.data();
	VkShaderModule module = VK_NULL_HANDLE;
	if(vkCreateShaderModule(device, &info, nullptr, &module) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	return module;
}

VkImageMemoryBarrier shadowMapBarrier(VkImage image, uint32_t firstLayer, uint32_t layers, bool initialized,
                                      bool write) {
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	const VkAccessFlags depthAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
	                                  | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	if(write) {
		// Cleared, the old contents are not needed
		barrier.dstAccessMask = depthAccess;
		barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	} else {
		barrier.srcAccessMask = initialized ? VkAccessFlags(VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) : 0;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		barrier.oldLayout = initialized ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
		barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	}
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, firstLayer, layers };
	return barrier;
}

} // anonymous namespace

bool VulkanRenderer::createShadowResources() {

	m_shadowsSupported = false;

	const VkFormatFeatureFlags neededMap = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
	                                       | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
	                                       | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	// Mobile GPUs may not filter 32-bit depth
	m_shadowMapFormat = VK_FORMAT_UNDEFINED;
	for(VkFormat format : { VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM }) {
		VkFormatProperties map;
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, format, &map);
		if((map.optimalTilingFeatures & neededMap) == neededMap) {
			m_shadowMapFormat = format;
			break;
		}
	}
	VkFormatProperties depth;
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, m_depthFormat, &depth);
	bool supported = m_features.independentBlend && m_features.imageCubeArray
	                 && m_shadowMapFormat != VK_FORMAT_UNDEFINED
	                 && (depth.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
	for(size_t i = 0; i < SurfaceShaderCount; i++) {
		// The last one is only used with sample shading
		supported = supported && (m_pixelShadersSurface[i]
		                          || (i == SurfaceShaderCount - 1 && !m_pixelShaderSampleShading));
	}
	if(!supported) {
		LogWarning << "Dynamic shadows are not supported by this Vulkan device";
		return true;
	}

	m_shadowVertexShader = createModule(m_device, spirv_vsShadow, sizeof(spirv_vsShadow));
	m_shadowCasterShader = createModule(m_device, spirv_psShadowCaster, sizeof(spirv_psShadowCaster));
	m_shadowShader = createModule(m_device, spirv_psShadow, sizeof(spirv_psShadow));
	m_shadowShaderMS = createModule(m_device, spirv_psShadowMS, sizeof(spirv_psShadowMS));
	if(!m_shadowVertexShader || !m_shadowCasterShader || !m_shadowShader || !m_shadowShaderMS
	   || !createPostLayout(m_shadowLayout, ShadowConstantsBinding, true, false, 0, true, false, true)) {
		LogError << "Failed to create the Vulkan shadow shaders";
		return false;
	}
	m_shadowLayout.depthSource = true;
	m_shadowLayout.multiply = true;

	VkSamplerCreateInfo sampler = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
	sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	sampler.maxAnisotropy = 1.f;
	sampler.compareEnable = VK_TRUE;
	sampler.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

	VkDescriptorSetLayoutBinding bindings[2] = {};
	bindings[0].binding = ShadowPassVSBinding;
	bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
	bindings[1].binding = ShadowPassPSBinding;
	bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	for(VkDescriptorSetLayoutBinding & binding : bindings) {
		binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		binding.descriptorCount = 1;
	}
	VkDescriptorSetLayoutCreateInfo setLayout = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	setLayout.bindingCount = uint32_t(std::size(bindings));
	setLayout.pBindings = bindings;
	VkPipelineLayoutCreateInfo pipelineLayout = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	pipelineLayout.setLayoutCount = 1;
	pipelineLayout.pSetLayouts = &m_shadowMapSetLayout;
	if(vkCreateSampler(m_device, &sampler, nullptr, &m_shadowSampler) != VK_SUCCESS
	   || vkCreateDescriptorSetLayout(m_device, &setLayout, nullptr, &m_shadowMapSetLayout) != VK_SUCCESS
	   || vkCreatePipelineLayout(m_device, &pipelineLayout, nullptr, &m_shadowMapPipelineLayout) != VK_SUCCESS) {
		LogError << "Failed to create the Vulkan shadow layouts";
		return false;
	}

	// Shadow maps hold only depth, from world space positions

	VkPipelineShaderStageCreateInfo stages[2] = {
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }
	};
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = m_shadowVertexShader;
	stages[0].pName = "vsShadow";
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = m_shadowCasterShader;
	stages[1].pName = "psShadowCaster";
	VkVertexInputBindingDescription vertices = { 0, uint32_t(sizeof(Vec3f)), VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription position = { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 };
	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &vertices;
	vertexInput.vertexAttributeDescriptionCount = 1;
	vertexInput.pVertexAttributeDescriptions = &position;
	VkPipelineInputAssemblyStateCreateInfo inputAssembly
		= { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewport = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rasterization
		= { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	rasterization.polygonMode = VK_POLYGON_MODE_FILL;
	// Models and the world have open and single-sided geometry, draw both sides
	rasterization.cullMode = VK_CULL_MODE_NONE;
	rasterization.depthBiasEnable = VK_TRUE;
	rasterization.depthBiasSlopeFactor = 1.5f;
	rasterization.lineWidth = 1.f;
	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depthStencil.depthTestEnable = VK_TRUE;
	depthStencil.depthWriteEnable = VK_TRUE;
	depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	const VkDynamicState dynamicStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynamic.dynamicStateCount = uint32_t(std::size(dynamicStates));
	dynamic.pDynamicStates = dynamicStates;
	VkPipelineRenderingCreateInfoKHR rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR };
	rendering.depthAttachmentFormat = m_shadowMapFormat;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	info.pNext = &rendering;
	info.stageCount = 1; // The world needs no pixel shader
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pViewportState = &viewport;
	info.pRasterizationState = &rasterization;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynamic;
	info.layout = m_shadowMapPipelineLayout;
	VkResult result = vkCreateGraphicsPipelines(m_device, m_pipelineCache, 1, &info, nullptr, &m_shadowWorldPipeline);
	if(result == VK_SUCCESS) {
		info.stageCount = uint32_t(std::size(stages));
		result = vkCreateGraphicsPipelines(m_device, m_pipelineCache, 1, &info, nullptr, &m_shadowModelPipeline);
	}
	if(result != VK_SUCCESS) {
		LogError << "Failed to create the Vulkan shadow map pipelines";
		return false;
	}

	m_shadowsSupported = true;

	return true;
}

void VulkanRenderer::releaseShadowResources() {

	releaseShadowMaps();
	m_shadowQuality = 0;
	setShadowOccluders(nullptr, 0);
	m_shadowsSupported = false;

	vkDestroyPipeline(m_device, m_shadowWorldPipeline, nullptr);
	m_shadowWorldPipeline = VK_NULL_HANDLE;
	vkDestroyPipeline(m_device, m_shadowModelPipeline, nullptr);
	m_shadowModelPipeline = VK_NULL_HANDLE;
	vkDestroyPipelineLayout(m_device, m_shadowMapPipelineLayout, nullptr);
	m_shadowMapPipelineLayout = VK_NULL_HANDLE;
	vkDestroyDescriptorSetLayout(m_device, m_shadowMapSetLayout, nullptr);
	m_shadowMapSetLayout = VK_NULL_HANDLE;
	vkDestroySampler(m_device, m_shadowSampler, nullptr);
	m_shadowSampler = VK_NULL_HANDLE;
	releasePostLayout(m_shadowLayout);
	for(VkShaderModule * module : { &m_shadowVertexShader, &m_shadowCasterShader, &m_shadowShader,
	                                &m_shadowShaderMS }) {
		vkDestroyShaderModule(m_device, *module, nullptr);
		*module = VK_NULL_HANDLE;
	}

}

void VulkanRenderer::setShadows(int quality) {

	static_assert(MaxShadowMapLights == MaxShadowLights, "shadow light limits must match");

	quality = m_shadowsSupported ? glm::clamp(quality, 0, int(std::size(ShadowQualities)) - 1) : 0;
	if(quality == m_shadowQuality) {
		return;
	}

	bool wasEnabled = shadowsEnabled();

	m_shadowQuality = quality;
	if(!updateShadowMaps()) {
		m_shadowQuality = 0;
		releaseShadowMaps();
	}

	if(wasEnabled != shadowsEnabled() && !m_inScene) {
		// The scene targets for the shadows are created or freed
		releaseSceneTargets();
	}

}

size_t VulkanRenderer::getShadowLightLimit() const {
	return shadowsEnabled() ? m_shadowMapLights : 0;
}

void VulkanRenderer::setShadowLights(const ShadowLight * lights, size_t count) {
	m_shadowLights.assign(lights, lights + std::min(count, m_shadowMapLights));
}

bool VulkanRenderer::createShadowMaps(ShadowMaps & maps, size_t lights, u32 size) {

	VkImageCreateInfo image = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	image.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	image.imageType = VK_IMAGE_TYPE_2D;
	image.format = m_shadowMapFormat;
	image.extent = { size, size, 1 };
	image.mipLevels = 1;
	image.arrayLayers = uint32_t(6 * lights);
	image.samples = VK_SAMPLE_COUNT_1_BIT;
	image.tiling = VK_IMAGE_TILING_OPTIMAL;
	image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo allocation = {};
	allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	allocation.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
	if(vmaCreateImage(m_allocator, &image, &allocation, &maps.image, &maps.allocation, nullptr) != VK_SUCCESS) {
		maps = ShadowMaps();
		return false;
	}

	VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	view.image = maps.image;
	view.viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
	view.format = m_shadowMapFormat;
	view.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, image.arrayLayers };
	if(vkCreateImageView(m_device, &view, nullptr, &maps.view) != VK_SUCCESS) {
		maps.view = VK_NULL_HANDLE;
		return false;
	}

	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	for(uint32_t i = 0; i < image.arrayLayers; i++) {
		view.subresourceRange.baseArrayLayer = i;
		view.subresourceRange.layerCount = 1;
		VkImageView face = VK_NULL_HANDLE;
		if(vkCreateImageView(m_device, &view, nullptr, &face) != VK_SUCCESS) {
			return false;
		}
		maps.faces.push_back(face);
	}

	return true;
}

void VulkanRenderer::releaseShadowMaps(ShadowMaps & maps) {

	if(!maps.image) {
		return;
	}

	VkDevice device = m_device;
	VmaAllocator allocator = m_allocator;
	deferRelease([device, allocator, maps]() {
		for(VkImageView face : maps.faces) {
			vkDestroyImageView(device, face, nullptr);
		}
		vkDestroyImageView(device, maps.view, nullptr);
		vmaDestroyImage(allocator, maps.image, maps.allocation);
	});

	maps = ShadowMaps();

}

void VulkanRenderer::releaseShadowMaps() {

	releaseShadowMaps(m_shadowWorldMaps);
	releaseShadowMaps(m_shadowModelMaps);
	m_shadowMapsInitialized = false;
	m_shadowMapSize = 0;
	m_shadowMapLights = 0;
	for(ShadowSlot & slot : m_shadowSlots) {
		slot = ShadowSlot();
	}

}

bool VulkanRenderer::updateShadowMaps() {

	const ShadowQuality & quality = ShadowQualities[m_shadowQuality];
	if(quality.lights == 0) {
		releaseShadowMaps();
		return true;
	}
	if(quality.lights == m_shadowMapLights && quality.size == m_shadowMapSize) {
		return true;
	}

	releaseShadowMaps();

	if(!createShadowMaps(m_shadowWorldMaps, quality.lights, quality.size)
	   || !createShadowMaps(m_shadowModelMaps, quality.lights, quality.size)) {
		LogError << "Failed to create " << quality.lights << " Vulkan shadow cube maps of " << quality.size << "x"
		         << quality.size;
		releaseShadowMaps();
		return false;
	}

	m_shadowMapSize = quality.size;
	m_shadowMapLights = quality.lights;

	LogInfo << "Dynamic shadows for " << quality.lights << " lights with " << quality.size << "x" << quality.size
	        << " cube maps";

	return true;
}

void VulkanRenderer::setShadowOccluders(const Vec3f * vertices, size_t count) {

	if(m_shadowOccluders) {
		VmaAllocator allocator = m_allocator;
		VkBuffer buffer = m_shadowOccluders;
		VmaAllocation allocation = m_shadowOccludersAllocation;
		deferRelease([allocator, buffer, allocation]() {
			vmaDestroyBuffer(allocator, buffer, allocation);
		});
		m_shadowOccluders = VK_NULL_HANDLE;
		m_shadowOccludersAllocation = VK_NULL_HANDLE;
	}
	m_shadowChunks.clear();
	for(ShadowSlot & slot : m_shadowSlots) {
		slot.worldValid = false;
	}

	size_t triangles = count / 3;
	if(!vertices || triangles == 0 || !m_shadowsSupported) {
		return;
	}

	// Sort the triangles into cells of the horizontal plane
	std::vector<std::pair<u64, u32>> cells(triangles);
	for(size_t i = 0; i < triangles; i++) {
		Vec3f center = (vertices[i * 3] + vertices[i * 3 + 1] + vertices[i * 3 + 2]) * (1.f / 3.f);
		u64 x = u64(u32(s32(std::floor(center.x / ShadowChunkSize)) + 0x8000));
		u64 z = u64(u32(s32(std::floor(center.z / ShadowChunkSize)) + 0x8000));
		cells[i] = { (x << 32) | z, u32(i) };
	}
	std::sort(cells.begin(), cells.end());

	std::vector<Vec3f> sorted;
	sorted.reserve(triangles * 3);
	for(size_t i = 0; i < triangles; i++) {
		if(i == 0 || cells[i].first != cells[i - 1].first) {
			ShadowChunk & chunk = m_shadowChunks.emplace_back();
			chunk.start = u32(sorted.size());
			chunk.count = 0;
			chunk.min = Vec3f(std::numeric_limits<float>::max());
			chunk.max = Vec3f(-std::numeric_limits<float>::max());
		}
		ShadowChunk & chunk = m_shadowChunks.back();
		for(size_t j = 0; j < 3; j++) {
			const Vec3f & vertex = vertices[size_t(cells[i].second) * 3 + j];
			sorted.push_back(vertex);
			chunk.min = glm::min(chunk.min, vertex);
			chunk.max = glm::max(chunk.max, vertex);
		}
		chunk.count += 3;
	}

	// Device local, drawn for every frame around lights that move
	const VkDeviceSize bytes = VkDeviceSize(sorted.size() * sizeof(Vec3f));
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	info.size = bytes;
	info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo create = {};
	create.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	VkBuffer staging = VK_NULL_HANDLE;
	void * data = nullptr;
	if(vmaCreateBuffer(m_allocator, &info, &create, &m_shadowOccluders, &m_shadowOccludersAllocation, nullptr)
	   == VK_SUCCESS) {
		data = createStagingBuffer(bytes, staging);
		if(!data) {
			vmaDestroyBuffer(m_allocator, m_shadowOccluders, m_shadowOccludersAllocation);
		}
	}
	if(!data) {
		LogError << "Failed to create the Vulkan shadow occluders for " << triangles << " triangles";
		m_shadowOccluders = VK_NULL_HANDLE;
		m_shadowOccludersAllocation = VK_NULL_HANDLE;
		m_shadowChunks.clear();
		return;
	}
	std::memcpy(data, sorted.data(), size_t(bytes));
	vmaFlushAllocation(m_allocator, m_upload.staging.back().second, 0, VK_WHOLE_SIZE);

	VkCommandBuffer commands = beginUpload();
	VkBufferCopy region = {};
	region.size = bytes;
	vkCmdCopyBuffer(commands, staging, m_shadowOccluders, 1, &region);
	VkBufferMemoryBarrier barrier = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer = m_shadowOccluders;
	barrier.size = bytes;
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 0, nullptr,
	                     1, &barrier, 0, nullptr);

	LogDebug("Shadow occluders: " << triangles << " triangles in " << m_shadowChunks.size() << " chunks");

}

void VulkanRenderer::addShadowCasters(const Vec3f * vertices, size_t count) {

	if(!m_inScene || !shadowsEnabled() || m_shadowLights.empty() || !vertices || count < 3) {
		return;
	}

	if(m_shadowCasters.empty()) {
		m_shadowCastersMin = Vec3f(std::numeric_limits<float>::max());
		m_shadowCastersMax = Vec3f(-std::numeric_limits<float>::max());
	}

	count -= count % 3;
	m_shadowCasters.insert(m_shadowCasters.end(), vertices, vertices + count);
	for(size_t i = 0; i < count; i++) {
		m_shadowCastersMin = glm::min(m_shadowCastersMin, vertices[i]);
		m_shadowCastersMax = glm::max(m_shadowCastersMax, vertices[i]);
	}

}

bool VulkanRenderer::renderShadowMaps(size_t * cubes) {

	size_t lightCount = std::min(m_shadowLights.size(), m_shadowMapLights);

	// The constants of all faces, and the model triangles of this frame

	VkDeviceSize alignment = std::max<VkDeviceSize>(m_properties.limits.minUniformBufferOffsetAlignment, 16);
	VkDeviceSize stride = (sizeof(ShadowPassConstants) + alignment - 1) / alignment * alignment;
	RingAllocation constants;
	VkDescriptorSet set = allocateDescriptorSet(m_shadowMapSetLayout);
	if(!set || !allocate(m_frames[m_frameIndex].constants, stride * lightCount * 6, alignment, constants)) {
		return false;
	}
	VkDescriptorBufferInfo buffer = { constants.buffer, 0, sizeof(ShadowPassConstants) };
	VkWriteDescriptorSet writes[2] = {
		{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }, { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }
	};
	for(VkWriteDescriptorSet & write : writes) {
		write.dstSet = set;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		write.pBufferInfo = &buffer;
	}
	writes[0].dstBinding = ShadowPassVSBinding;
	writes[1].dstBinding = ShadowPassPSBinding;
	vkUpdateDescriptorSets(m_device, uint32_t(std::size(writes)), writes, 0, nullptr);

	RingAllocation casters;
	bool hasCasters = !m_shadowCasters.empty();
	if(hasCasters) {
		size_t bytes = m_shadowCasters.size() * sizeof(Vec3f);
		if(!allocate(m_frames[m_frameIndex].vertices, bytes, 16, casters)) {
			return false;
		}
		std::memcpy(casters.data, m_shadowCasters.data(), bytes);
	}

	// Lights that did not move keep their cube map, so that the world geometry is drawn only once for static lights
	bool taken[MaxShadowLights] = { };
	for(size_t i = 0; i < lightCount; i++) {
		cubes[i] = size_t(-1);
		const ShadowLight & light = m_shadowLights[i];
		for(size_t slot = 0; slot < m_shadowMapLights; slot++) {
			const ShadowSlot & cube = m_shadowSlots[slot];
			if(!taken[slot] && cube.used && cube.light.position == light.position
			   && cube.light.fallEnd == light.fallEnd) {
				cubes[i] = slot;
				taken[slot] = true;
				break;
			}
		}
	}
	for(size_t i = 0; i < lightCount; i++) {
		if(cubes[i] != size_t(-1)) {
			continue;
		}
		// Prefer slots that are not used by any light, they may be needed again for a light that comes back
		size_t best = size_t(-1);
		for(size_t slot = 0; slot < m_shadowMapLights; slot++) {
			if(!taken[slot] && (best == size_t(-1) || (m_shadowSlots[best].used && !m_shadowSlots[slot].used))) {
				best = slot;
			}
		}
		arx_assert(best != size_t(-1));
		cubes[i] = best;
		taken[best] = true;
		m_shadowSlots[best].used = true;
		m_shadowSlots[best].light = m_shadowLights[i];
		m_shadowSlots[best].worldValid = false;
		m_shadowSlots[best].modelsEmpty = false;
	}

	// Only the cube maps that change are drawn

	bool drawWorld[MaxShadowLights] = { };
	bool drawModels[MaxShadowLights] = { };
	bool clearModels[MaxShadowLights] = { };
	std::vector<VkImageMemoryBarrier> before;
	std::vector<VkImageMemoryBarrier> after;
	if(!m_shadowMapsInitialized) {
		// All of the arrays must be readable, also the cube maps that are not used yet
		uint32_t layers = uint32_t(m_shadowMapLights * 6);
		before.push_back(shadowMapBarrier(m_shadowWorldMaps.image, 0, layers, false, false));
		before.push_back(shadowMapBarrier(m_shadowModelMaps.image, 0, layers, false, false));
	}
	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	if(!before.empty()) {
		vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
		                     0, nullptr, 0, nullptr, uint32_t(before.size()), before.data());
		before.clear();
		m_shadowMapsInitialized = true;
	}
	for(size_t i = 0; i < lightCount; i++) {
		ShadowSlot & slot = m_shadowSlots[cubes[i]];
		const ShadowLight & light = m_shadowLights[i];
		float farPlane = std::max(light.fallEnd, ShadowNearPlane * 2.f);
		drawWorld[i] = !slot.worldValid;
		drawModels[i] = hasCasters && boxIntersectsSphere(m_shadowCastersMin, m_shadowCastersMax, light.position,
		                                                  farPlane);
		clearModels[i] = drawModels[i] || !slot.modelsEmpty;
		uint32_t layer = uint32_t(cubes[i] * 6);
		if(drawWorld[i]) {
			before.push_back(shadowMapBarrier(m_shadowWorldMaps.image, layer, 6, true, true));
			after.push_back(shadowMapBarrier(m_shadowWorldMaps.image, layer, 6, true, false));
		}
		if(clearModels[i]) {
			before.push_back(shadowMapBarrier(m_shadowModelMaps.image, layer, 6, true, true));
			after.push_back(shadowMapBarrier(m_shadowModelMaps.image, layer, 6, true, false));
		}
		slot.worldValid = true;
		slot.modelsEmpty = !drawModels[i];
	}
	if(before.empty()) {
		return true;
	}

	const VkPipelineStageFlags depthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
	                                         | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	// Read before by the previous frame
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, depthStages, 0, 0, nullptr, 0, nullptr,
	                     uint32_t(before.size()), before.data());

	// Negative height: the faces have the orientation of Direct3D, with the y axis up in clip space
	float size = float(m_shadowMapSize);
	VkViewport viewport = { 0.f, size, size, -size, 0.f, 1.f };
	vkCmdSetViewport(commands, 0, 1, &viewport);
	VkRect2D scissor = { { 0, 0 }, { m_shadowMapSize, m_shadowMapSize } };
	vkCmdSetScissor(commands, 0, 1, &scissor);

	auto beginFace = [&](VkImageView view) {
		VkRenderingAttachmentInfoKHR depth = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
		depth.imageView = view;
		depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		depth.clearValue.depthStencil = { 1.f, 0 };
		VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
		rendering.renderArea = scissor;
		rendering.layerCount = 1;
		rendering.pDepthAttachment = &depth;
		m_cmdBeginRendering(commands, &rendering);
	};

	for(size_t i = 0; i < lightCount; i++) {

		if(!drawWorld[i] && !clearModels[i]) {
			continue;
		}

		const ShadowLight & light = m_shadowLights[i];
		float farPlane = std::max(light.fallEnd, ShadowNearPlane * 2.f);

		for(size_t face = 0; face < 6; face++) {

			size_t index = cubes[i] * 6 + face;

			ShadowPassConstants pass;
			glm::mat4x4 transform = shadowFaceTransform(face, ShadowNearPlane, farPlane);
			std::memcpy(pass.face, &transform, sizeof(pass.face));
			pass.light[0] = light.position.x;
			pass.light[1] = light.position.y;
			pass.light[2] = light.position.z;
			pass.light[3] = ShadowCasterMinDistance;
			VkDeviceSize offset = stride * (i * 6 + face);
			std::memcpy(static_cast<u8 *>(constants.data) + offset, &pass, sizeof(pass));
			const uint32_t offsets[2] = { uint32_t(constants.offset + offset), uint32_t(constants.offset + offset) };
			vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_shadowMapPipelineLayout, 0, 1, &set,
			                        uint32_t(std::size(offsets)), offsets);

			if(drawWorld[i]) {
				beginFace(m_shadowWorldMaps.faces[index]);
				if(m_shadowOccluders) {
					vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_shadowWorldPipeline);
					VkDeviceSize start = 0;
					vkCmdBindVertexBuffers(commands, 0, 1, &m_shadowOccluders, &start);
					for(const ShadowChunk & chunk : m_shadowChunks) {
						if(boxIntersectsSphere(chunk.min, chunk.max, light.position, farPlane)) {
							vkCmdDraw(commands, chunk.count, 1, chunk.start, 0);
						}
					}
				}
				m_cmdEndRendering(commands);
			}

			if(clearModels[i]) {
				beginFace(m_shadowModelMaps.faces[index]);
				if(drawModels[i]) {
					vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_shadowModelPipeline);
					vkCmdBindVertexBuffers(commands, 0, 1, &casters.buffer, &casters.offset);
					vkCmdDraw(commands, uint32_t(m_shadowCasters.size()), 1, 0, 0);
				}
				m_cmdEndRendering(commands);
			}

		}

	}

	vkCmdPipelineBarrier(commands, depthStages, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
	                     uint32_t(after.size()), after.data());

	return true;
}

void VulkanRenderer::renderShadows(ImageTarget & scene) {

	if(!shadowsEnabled() || m_shadowLights.empty() || !m_sceneSurface.image || !m_sceneShading.image
	   || !m_sceneDepthViews[0]) {
		return;
	}

	// Not the pixels marked in the stencil (see setSceneEffectsExcluded)
	bool useStencilMask = hasSceneStencilView();
	bool stencilMS = useStencilMask && m_sceneSamples != VK_SAMPLE_COUNT_1_BIT;
	VkPipeline pipeline = getPostPipeline(stencilMS ? m_shadowShaderMS : m_shadowShader, "psShadow", m_shadowLayout,
	                                      m_colorFormat, true);
	if(!pipeline) {
		return;
	}

	beginFrame();
	endRendering();

	size_t cubes[MaxShadowLights];
	if(!renderShadowMaps(cubes)) {
		invalidateBoundState();
		return;
	}

	ImageTarget & surface = m_sceneSurfaceResolved.image ? m_sceneSurfaceResolved : m_sceneSurface;
	ImageTarget & shading = m_sceneShadingResolved.image ? m_sceneShadingResolved : m_sceneShading;
	transition(surface, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	transition(shading, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	prepareSceneDepth();
	if(useStencilMask) {
		transition(m_sceneDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
		           VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	size_t lightCount = std::min(m_shadowLights.size(), m_shadowMapLights);
	Vec2f size(m_sceneSize);

	// Each eye of the stereo scene on its own, with its camera, the cube maps are shared
	for(const SceneView & region : sceneViews()) {

		// See renderAmbientOcclusion() and renderReflections() for the depth reconstruction
		const glm::mat4x4 & projection = *region.projection;
		float q = projection[2][2];
		float nearPlane = (q != 0.f) ? -projection[3][2] / q : 1.f;
		float farPlane = (q > 1.f) ? nearPlane * q / (q - 1.f) : nearPlane * 10000.f;

		ShadowConstants constants = {};
		constants.target[0] = size.x;
		constants.target[1] = size.y;
		constants.target[2] = 1.f / size.x;
		constants.target[3] = 1.f / size.y;
		constants.projection[0] = 1.f / std::max(std::abs(projection[0][0]), 0.0001f);
		constants.projection[1] = 1.f / std::max(std::abs(projection[1][1]), 0.0001f);
		constants.projection[2] = nearPlane;
		constants.projection[3] = farPlane;
		// The inverse of the rotation in renderReflections()
		const float signs[3] = {
			glm::sign(projection[0][0]), glm::sign(projection[1][1]), glm::sign(projection[2][3])
		};
		for(int row = 0; row < 3; row++) {
			for(int column = 0; column < 3; column++) {
				constants.view[row][column] = (*region.view)[row][column] * signs[column];
			}
		}
		constants.params[0] = float(lightCount);
		constants.params[1] = float(ShadowQualities[m_shadowQuality].taps);
		constants.params[2] = float(m_shadowMapSize);
		constants.fog[0] = m_fogStart;
		constants.fog[1] = m_fogEnd;
		constants.region[0] = float(region.pixels.left);
		constants.region[1] = float(region.pixels.top);
		constants.region[2] = float(region.pixels.width());
		constants.region[3] = float(region.pixels.height());
		constants.center[0] = projection[2][0];
		constants.center[1] = projection[2][1];
		// Light positions relative to the camera, the world coordinates are too large for single precision
		glm::dvec3 camera = glm::dvec3(glm::inverse(glm::dmat4(*region.view))[3]);
		for(size_t i = 0; i < lightCount; i++) {
			const ShadowLight & light = m_shadowLights[i];
			float * a = constants.lights[i * 3];
			float * b = constants.lights[i * 3 + 1];
			float * c = constants.lights[i * 3 + 2];
			glm::dvec3 position = glm::dvec3(light.position) - camera;
			a[0] = float(position.x);
			a[1] = float(position.y);
			a[2] = float(position.z);
			a[3] = light.fallStart;
			b[0] = (light.color.r * 0.299f + light.color.g * 0.587f + light.color.b * 0.114f) * light.intensity;
			b[1] = light.fallEnd;
			b[2] = light.strength;
			b[3] = light.baked ? 1.f : 0.f;
			c[0] = ShadowNearPlane;
			c[1] = std::max(light.fallEnd, ShadowNearPlane * 2.f);
			c[2] = float(cubes[i]);
		}

		transition(scene, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
		const uint32_t layer = region.layer;
		VkRenderingAttachmentInfoKHR attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
		attachment.imageView = (scene.layers > 1) ? scene.layerViews[layer] : scene.view;
		attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
		rendering.renderArea = { { 0, 0 }, { uint32_t(m_sceneSize.x), uint32_t(m_sceneSize.y) } };
		rendering.layerCount = 1;
		rendering.colorAttachmentCount = 1;
		rendering.pColorAttachments = &attachment;
		m_cmdBeginRendering(commands, &rendering);
		Vec4f rect(constants.region[0] / size.x, constants.region[1] / size.y, constants.region[2] / size.x,
		           constants.region[3] / size.y);
		m_postSceneMask = useStencilMask ? m_sceneStencilViews[layer] : VK_NULL_HANDLE;
		if(drawPostPass(pipeline, m_shadowLayout, m_sceneDepthViews[layer], rect, &constants, sizeof(constants),
		                m_sceneSize, rect, nullptr, 0, (surface.layers > 1) ? surface.layerViews[layer] : surface.view,
		                (shading.layers > 1) ? shading.layerViews[layer] : shading.view)) {
			vkCmdDraw(commands, 3, 1, 0, 0);
		}
		m_postSceneMask = VK_NULL_HANDLE;
		m_cmdEndRendering(commands);

	}

	invalidateBoundState();

}
