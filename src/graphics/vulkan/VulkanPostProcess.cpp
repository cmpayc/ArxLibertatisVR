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

// Effects of the 3D scene after it was rendered (bloom, color grading), the copy into the window or the VR stereo
// output, and the overlays of the VR desktop view

#include "graphics/vulkan/VulkanRenderer.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <vector>

#include "io/log/Logger.h"

// SPIR-V compiled from D3D11Shaders.h by cmake/SPIRVShaders.cmake
#include "vsBlitMultiview.h"
#include "psBlitArray.h"
#include "psBlitBloomArray.h"
#include "psBloomPrefilter.h"
#include "psBloomPrefilterMS.h"
#include "psBloomPrefilterArray.h"
#include "psBloomDownsample.h"
#include "psBloomDownsampleArray.h"
#include "psBloomUpsample.h"
#include "psBloomUpsampleArray.h"
#include "psBloomComposite.h"
#include "psColorGrading.h"
#include "psColorGradingArray.h"
#include "psColorGradingBloomArray.h"
#include "psColorGradingSubpass.h"
#include "vsOverlay.h"
#include "psReflection.h"
#include "psAmbientOcclusion.h"
#include "psAmbientOcclusionBlur.h"
#include "psAmbientOcclusionBlurVertical.h"
#include "psApplyAmbientOcclusion.h"
#include "psApplyAmbientOcclusionMS.h"

namespace {

// Bindings of the full-screen passes (vsBlit and the pixel shaders), see VulkanPipelines.cpp
const uint32_t BlitConstantsBinding = 8;  // VS b8
const uint32_t AmbientOcclusionConstantsBinding = 64 + 3; // PS b3
const uint32_t BloomConstantsBinding = 64 + 4; // PS b4
const uint32_t GradingConstantsBinding = 64 + 5; // PS b5
const uint32_t ReflectionConstantsBinding = 64 + 7; // PS b7
const uint32_t SourceBinding = 64 + 16; // PS t0
const uint32_t BloomSourceBinding = 64 + 16 + 1; // PS t1
const uint32_t ThirdSourceBinding = 64 + 16 + 2; // PS t2
const uint32_t SceneMaskBinding = 64 + 16 + 4; // PS t4
const uint32_t ShadowWorldMapsBinding = 64 + 16 + 5; // PS t5
const uint32_t ShadowModelMapsBinding = 64 + 16 + 6; // PS t6
const uint32_t ShadowSamplerBinding = 64 + 48 + 3; // PS s3
const uint32_t SamplerBinding = 64 + 48; // PS s0

struct BlitConstants {
	float rect[4]; // The part of the source textures covered by the viewport: offset and size
};

// Same as the Direct3D 11 backend

struct BloomConstants {
	float params[4];
	float source[4];
	float clamp[4]; // The source texture coordinates of the view: xy = minimum, zw = maximum
	float fade[4];  // The distance fade of Direct3D 11, unused (no scene depth bound for the prefilter)
};

struct GradingConstants {
	float params[4];
	float tint[4];
	float shadows[4];
	float highlights[4];
	float tone[4];
};

struct AmbientOcclusionConstants {
	float target[4];     // xy = size, zw = 1 / size
	float projection[4]; // x = 1 / projection[0][0], y = 1 / projection[1][1], z = near, w = far
	float params[4];     // x = radius in world units, y = strength, z = bias, w = projected radius scale
	float region[4];     // See ReflectionConstants
	float center[4];
};

// Sample radius in world units (about centimeters) and depth bias, like Direct3D 11
const float AmbientOcclusionRadius = 60.f;
const float AmbientOcclusionBias = 1.f;

struct ReflectionConstants {
	float target[4];     // xy = size, zw = 1 / size
	float projection[4]; // x = 1 / projection[0][0], y = 1 / projection[1][1], z = near, w = far
	float view[3][4];    // Rows of the rotation from world space to the view space of the depth reconstruction
	float params[4];     // x = strength, y = maximum ray length, z = mip levels of the scene copy, w = debug view
	float region[4];     // The view in the scene target: xy = first pixel, zw = size
	float center[4];     // xy = projection[2][0], projection[2][1] (off-center projections of VR eyes)
};

// Longest reflection ray in world units
const float ReflectionDistance = 2000.f;

struct ColorGradingPreset {
	const char * name;
	float exposure;
	float gamma; //!< Below 1 brightens dark areas
	float contrast;
	float saturation;
	float vignette;
	float tint[3];
	float shadows[3];
	float highlights[3];
};

// Contrast pivot, low because Arx scenes are dark
const float ColorGradingPivot = 0.2f;

// The first preset leaves the colors unchanged, the others are slightly brighter than the original
const ColorGradingPreset ColorGradingPresets[] = {
	{ "off", 1.f, 1.f, 1.f, 1.f, 0.f, { 1.f, 1.f, 1.f }, { 0.f, 0.f, 0.f }, { 0.f, 0.f, 0.f } },
	{ "natural", 1.f, 0.95f, 1.06f, 1.15f, 0.f, { 1.f, 1.f, 1.f }, { 0.f, 0.f, 0.f }, { 0.f, 0.f, 0.f } },
	{ "warm", 1.f, 0.95f, 1.05f, 1.1f, 0.1f, { 1.06f, 1.f, 0.9f }, { 0.01f, 0.f, -0.01f },
	  { 0.02f, 0.01f, -0.01f } },
	{ "cinematic", 1.f, 0.95f, 1.1f, 0.95f, 0.2f, { 1.f, 1.f, 1.f }, { -0.012f, 0.004f, 0.02f },
	  { 0.03f, 0.01f, -0.02f } },
};

// Bloom settings: brightness where the bloom starts, width of the soft transition
const float BloomThreshold = 0.45f;
const float BloomKnee = 0.2f;

const Vec4f FullRect(0.f, 0.f, 1.f, 1.f);

VkShaderModule createModule(VkDevice device, const unsigned char * code, size_t size, const char * name) {
	std::vector<uint32_t> words((size + 3) / 4);
	std::memcpy(words.data(), code, size);
	VkShaderModuleCreateInfo info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	info.codeSize = size;
	info.pCode = words.data();
	VkShaderModule module = VK_NULL_HANDLE;
	if(vkCreateShaderModule(device, &info, nullptr, &module) != VK_SUCCESS) {
		LogError << "Failed to create Vulkan shader module " << name;
		return VK_NULL_HANDLE;
	}
	return module;
}

BloomConstants makeBloomConstants(const Vec2i & sourceSize, float strength, size_t levels,
                                  const Vec4f & rect = FullRect) {
	BloomConstants bloom = {};
	bloom.params[0] = BloomThreshold;
	bloom.params[1] = BloomKnee;
	// The upsampled levels add up, normalize the result
	bloom.params[2] = 6.f * strength / float(levels);
	bloom.source[0] = 1.f / float(sourceSize.x);
	bloom.source[1] = 1.f / float(sourceSize.y);
	bloom.source[2] = float(sourceSize.x);
	bloom.source[3] = float(sourceSize.y);
	bloom.clamp[0] = rect.x + 0.5f * bloom.source[0];
	bloom.clamp[1] = rect.y + 0.5f * bloom.source[1];
	bloom.clamp[2] = rect.x + rect.z - 0.5f * bloom.source[0];
	bloom.clamp[3] = rect.y + rect.w - 0.5f * bloom.source[1];
	return bloom;
}

GradingConstants makeGradingConstants(size_t presetIndex, const Vec2i & size, bool vignette) {
	GradingConstants constants = {};
	const ColorGradingPreset & preset = ColorGradingPresets[presetIndex];
	constants.params[0] = preset.contrast;
	constants.params[1] = preset.saturation;
	// The lenses darken the edges of the VR view already
	constants.params[2] = vignette ? preset.vignette : 0.f;
	constants.params[3] = float(size.x) / float(std::max<s32>(size.y, 1));
	constants.tone[0] = preset.exposure;
	constants.tone[1] = preset.gamma;
	constants.tone[2] = ColorGradingPivot;
	for(size_t i = 0; i < 3; i++) {
		constants.tint[i] = preset.tint[i];
		constants.shadows[i] = preset.shadows[i];
		constants.highlights[i] = preset.highlights[i];
	}
	return constants;
}

} // anonymous namespace

bool VulkanRenderer::createPostLayout(PostLayout & layout, uint32_t constantsBinding, bool sceneMask,
                                      bool inputAttachment, uint32_t secondConstantsBinding, bool secondSource,
                                      bool reflections, bool shadows) {

	arx_assert(!secondConstantsBinding || (constantsBinding && secondConstantsBinding > constantsBinding));

	std::vector<VkDescriptorSetLayoutBinding> bindings;
	auto addBinding = [&bindings](uint32_t binding, VkDescriptorType type, VkShaderStageFlags stages) {
		VkDescriptorSetLayoutBinding entry = {};
		entry.binding = binding;
		entry.descriptorType = type;
		entry.descriptorCount = 1;
		entry.stageFlags = stages;
		bindings.push_back(entry);
	};
	addBinding(BlitConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_VERTEX_BIT);
	if(constantsBinding) {
		addBinding(constantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_FRAGMENT_BIT);
	}
	if(secondConstantsBinding) {
		addBinding(secondConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_FRAGMENT_BIT);
	}
	addBinding(SourceBinding,
	           inputAttachment ? VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
	           VK_SHADER_STAGE_FRAGMENT_BIT);
	if(secondSource) {
		addBinding(BloomSourceBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_SHADER_STAGE_FRAGMENT_BIT);
	}
	if(reflections || shadows) {
		addBinding(ThirdSourceBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_SHADER_STAGE_FRAGMENT_BIT);
	}
	if(shadows) {
		addBinding(ShadowWorldMapsBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_SHADER_STAGE_FRAGMENT_BIT);
		addBinding(ShadowModelMapsBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_SHADER_STAGE_FRAGMENT_BIT);
		addBinding(ShadowSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, VK_SHADER_STAGE_FRAGMENT_BIT);
	}
	if(sceneMask) {
		addBinding(SceneMaskBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_SHADER_STAGE_FRAGMENT_BIT);
	}
	if(!inputAttachment) {
		addBinding(SamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, VK_SHADER_STAGE_FRAGMENT_BIT);
	}

	VkDescriptorSetLayoutCreateInfo setLayout = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	setLayout.bindingCount = uint32_t(bindings.size());
	setLayout.pBindings = bindings.data();
	if(vkCreateDescriptorSetLayout(m_device, &setLayout, nullptr, &layout.set) != VK_SUCCESS) {
		return false;
	}

	VkPipelineLayoutCreateInfo pipelineLayout = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	pipelineLayout.setLayoutCount = 1;
	pipelineLayout.pSetLayouts = &layout.set;
	if(vkCreatePipelineLayout(m_device, &pipelineLayout, nullptr, &layout.pipeline) != VK_SUCCESS) {
		return false;
	}

	layout.constantsBinding = constantsBinding;
	layout.secondConstantsBinding = secondConstantsBinding;
	layout.sceneMask = sceneMask;
	layout.inputAttachment = inputAttachment;
	layout.secondSource = secondSource;
	layout.reflections = reflections;
	layout.shadows = shadows;

	return true;
}

void VulkanRenderer::releasePostLayout(PostLayout & layout) {
	vkDestroyPipelineLayout(m_device, layout.pipeline, nullptr);
	vkDestroyDescriptorSetLayout(m_device, layout.set, nullptr);
	layout = PostLayout();
}

bool VulkanRenderer::createPostProcessResources() {

	m_bloomPrefilterShader = createModule(m_device, spirv_psBloomPrefilter, sizeof(spirv_psBloomPrefilter),
	                                      "psBloomPrefilter");
	m_bloomPrefilterShaderMS = createModule(m_device, spirv_psBloomPrefilterMS, sizeof(spirv_psBloomPrefilterMS),
	                                        "psBloomPrefilterMS");
	m_bloomDownsampleShader = createModule(m_device, spirv_psBloomDownsample, sizeof(spirv_psBloomDownsample),
	                                       "psBloomDownsample");
	m_bloomUpsampleShader = createModule(m_device, spirv_psBloomUpsample, sizeof(spirv_psBloomUpsample),
	                                     "psBloomUpsample");
	m_bloomCompositeShader = createModule(m_device, spirv_psBloomComposite, sizeof(spirv_psBloomComposite),
	                                      "psBloomComposite");
	m_gradingShader = createModule(m_device, spirv_psColorGrading, sizeof(spirv_psColorGrading), "psColorGrading");
	m_overlayVertexShader = createModule(m_device, spirv_vsOverlay, sizeof(spirv_vsOverlay), "vsOverlay");
	if(m_multiview) {
		m_blitMultiviewVertexShader = createModule(m_device, spirv_vsBlitMultiview, sizeof(spirv_vsBlitMultiview),
		                                           "vsBlitMultiview");
		m_blitArrayPixelShader = createModule(m_device, spirv_psBlitArray, sizeof(spirv_psBlitArray), "psBlitArray");
		m_blitBloomArrayShader = createModule(m_device, spirv_psBlitBloomArray, sizeof(spirv_psBlitBloomArray),
		                                      "psBlitBloomArray");
		m_bloomPrefilterArrayShader = createModule(m_device, spirv_psBloomPrefilterArray,
		                                           sizeof(spirv_psBloomPrefilterArray), "psBloomPrefilterArray");
		m_bloomDownsampleArrayShader = createModule(m_device, spirv_psBloomDownsampleArray,
		                                            sizeof(spirv_psBloomDownsampleArray), "psBloomDownsampleArray");
		m_bloomUpsampleArrayShader = createModule(m_device, spirv_psBloomUpsampleArray,
		                                          sizeof(spirv_psBloomUpsampleArray), "psBloomUpsampleArray");
		m_gradingArrayShader = createModule(m_device, spirv_psColorGradingArray, sizeof(spirv_psColorGradingArray),
		                                    "psColorGradingArray");
		m_gradingBloomArrayShader = createModule(m_device, spirv_psColorGradingBloomArray,
		                                         sizeof(spirv_psColorGradingBloomArray), "psColorGradingBloomArray");
		m_gradingSubpassShader = createModule(m_device, spirv_psColorGradingSubpass,
		                                      sizeof(spirv_psColorGradingSubpass), "psColorGradingSubpass");
	}

	if(!createPostLayout(m_blitLayout, 0, false)
	   || !createPostLayout(m_blitBloomLayout, BloomConstantsBinding, false, false, 0, true)
	   || !createPostLayout(m_bloomPrefilterLayout, BloomConstantsBinding, true)
	   || !createPostLayout(m_bloomLayout, BloomConstantsBinding, false)
	   || !createPostLayout(m_gradingLayout, GradingConstantsBinding, false)
	   || !createPostLayout(m_gradingBloomLayout, BloomConstantsBinding, false, false, GradingConstantsBinding, true)
	   || !createPostLayout(m_gradingSubpassLayout, GradingConstantsBinding, false, true)
	   || !createPostLayout(m_reflectionLayout, ReflectionConstantsBinding, false, false, 0, true, true)
	   || !createPostLayout(m_aoLayout, AmbientOcclusionConstantsBinding, false)
	   || !createPostLayout(m_aoBlurLayout, AmbientOcclusionConstantsBinding, false, false, 0, true)
	   || !createPostLayout(m_aoApplyLayout, AmbientOcclusionConstantsBinding, true, false, 0, true)) {
		LogError << "Failed to create the Vulkan post-processing layouts";
		return false;
	}

	m_reflectionLayout.depthSource = true;
	m_aoLayout.depthSource = true;
	m_aoBlurLayout.depthSource = true;
	m_aoApplyLayout.depthSource = true;
	m_aoApplyLayout.multiply = true;

	/*
	 * Ambient occlusion, screen-space reflections and shadows, off by default on Android: the additional color targets
	 * and the stored depth do not fit the scene pass for tiled GPUs, which is replaced by a slower one without
	 * foveation (see beginScene)
	 */
	m_ambientOcclusionSupported = false;
	m_reflectionsSupported = false;
	VkFormatProperties depth;
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, m_depthFormat, &depth);
	if(depth.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
		m_aoShader = createModule(m_device, spirv_psAmbientOcclusion, sizeof(spirv_psAmbientOcclusion),
		                          "psAmbientOcclusion");
		m_aoBlurShader = createModule(m_device, spirv_psAmbientOcclusionBlur, sizeof(spirv_psAmbientOcclusionBlur),
		                              "psAmbientOcclusionBlur");
		m_aoBlurVerticalShader = createModule(m_device, spirv_psAmbientOcclusionBlurVertical,
		                                      sizeof(spirv_psAmbientOcclusionBlurVertical),
		                                      "psAmbientOcclusionBlurVertical");
		m_aoApplyShader = createModule(m_device, spirv_psApplyAmbientOcclusion, sizeof(spirv_psApplyAmbientOcclusion),
		                               "psApplyAmbientOcclusion");
		m_aoApplyShaderMS = createModule(m_device, spirv_psApplyAmbientOcclusionMS,
		                                 sizeof(spirv_psApplyAmbientOcclusionMS), "psApplyAmbientOcclusionMS");
		m_ambientOcclusionSupported = m_aoShader && m_aoBlurShader && m_aoBlurVerticalShader && m_aoApplyShader
		                              && m_aoApplyShaderMS;
	}
	if(!m_ambientOcclusionSupported) {
		LogWarning << "Ambient occlusion is not supported by this Vulkan device";
	}
	if(m_features.independentBlend) {
		VkFormatProperties color;
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, m_colorFormat, &color);
		const VkFormatFeatureFlags neededColor = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT
		                                         | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		m_reflectionShader = createModule(m_device, spirv_psReflection, sizeof(spirv_psReflection), "psReflection");
		bool shaders = (m_reflectionShader != VK_NULL_HANDLE);
		for(size_t i = 0; i < SurfaceShaderCount; i++) {
			// The last one is only used with sample shading
			shaders = shaders && (m_pixelShadersSurface[i]
			                      || (i == SurfaceShaderCount - 1 && !m_pixelShaderSampleShading));
		}
		m_reflectionsSupported = shaders && (depth.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
		                         && (color.optimalTilingFeatures & neededColor) == neededColor;
	}
	if(!m_reflectionsSupported) {
		LogWarning << "Reflections are not supported by this Vulkan device";
	}

	if(!createShadowResources()) {
		return false;
	}

	// The bloom is added up in a format with more range than the scene, like R11G11B10 in Direct3D 11
	m_bloomFormat = VK_FORMAT_UNDEFINED;
	for(VkFormat format : { VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT, m_colorFormat }) {
		VkFormatProperties properties;
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, format, &properties);
		VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT
		                              | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		if((properties.optimalTilingFeatures & needed) == needed) {
			m_bloomFormat = format;
			break;
		}
	}

	// The stencil of the scene marks the pixels without effects (VR only for now): none is marked
	{
		Vec2i size(1, 1);
		VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
		if(!createImageTarget(m_noSceneMask, VK_FORMAT_R8G8_UINT,
		                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
		                      VK_IMAGE_ASPECT_COLOR_BIT, size, samples)) {
			return false;
		}
		VkCommandBuffer commands = beginUpload();
		VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = m_noSceneMask.image;
		barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
		                     nullptr, 0, nullptr, 1, &barrier);
		VkClearColorValue zero = {};
		vkCmdClearColorImage(commands, m_noSceneMask.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1,
		                     &barrier.subresourceRange);
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
		                     nullptr, 0, nullptr, 1, &barrier);
		m_noSceneMask.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	return true;
}

void VulkanRenderer::releasePostProcessResources() {

	for(const auto & entry : m_postPipelines) {
		vkDestroyPipeline(m_device, entry.second, nullptr);
	}
	m_postPipelines.clear();

	releaseStereoFramebuffers(false);
	releaseStereoRenderPasses();

	releasePostLayout(m_blitLayout);
	releasePostLayout(m_blitBloomLayout);
	releasePostLayout(m_bloomPrefilterLayout);
	releasePostLayout(m_bloomLayout);
	releasePostLayout(m_gradingLayout);
	releasePostLayout(m_gradingBloomLayout);
	releasePostLayout(m_gradingSubpassLayout);
	releaseShadowResources();
	releasePostLayout(m_reflectionLayout);
	releasePostLayout(m_aoLayout);
	releasePostLayout(m_aoBlurLayout);
	releasePostLayout(m_aoApplyLayout);

	for(VkShaderModule * module : { &m_bloomPrefilterShader, &m_bloomPrefilterShaderMS, &m_bloomPrefilterArrayShader,
	                                &m_bloomDownsampleShader, &m_bloomDownsampleArrayShader, &m_bloomUpsampleShader,
	                                &m_bloomUpsampleArrayShader, &m_bloomCompositeShader, &m_gradingShader,
	                                &m_gradingArrayShader, &m_gradingBloomArrayShader, &m_gradingSubpassShader,
	                                &m_blitMultiviewVertexShader, &m_blitArrayPixelShader, &m_blitBloomArrayShader,
	                                &m_overlayVertexShader, &m_reflectionShader, &m_aoShader, &m_aoBlurShader,
	                                &m_aoBlurVerticalShader, &m_aoApplyShader, &m_aoApplyShaderMS }) {
		vkDestroyShaderModule(m_device, *module, nullptr);
		*module = VK_NULL_HANDLE;
	}

	releaseImageTarget(m_noSceneMask);
	releaseImageTarget(m_stereoOutput);
	destroyOutputTarget();

}

VkPipeline VulkanRenderer::getPostPipeline(VkShaderModule pixelShader, const char * entry, const PostLayout & layout,
                                           VkFormat format, bool additive, bool overlay,
                                           VkShaderModule vertexShader, const char * vertexEntry,
                                           VkRenderPass renderPass, uint32_t subpass) {

	VkShaderModule vsModule = vertexShader ? vertexShader : (overlay ? m_overlayVertexShader : m_blitVertexShader);
	const char * vsEntry = vertexEntry ? vertexEntry : (overlay ? "vsOverlay" : "vsBlit");

	PostPipelineKey key(vsModule, pixelShader, format, renderPass, subpass, additive, overlay);
	auto it = m_postPipelines.find(key);
	if(it != m_postPipelines.end()) {
		return it->second;
	}

	VkPipelineShaderStageCreateInfo stages[2] = {
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }
	};
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vsModule;
	stages[0].pName = vsEntry;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = pixelShader;
	stages[1].pName = entry;

	// A full-screen triangle from SV_VertexID, or a triangle strip with clip space positions (OverlayVertex)
	VkVertexInputBindingDescription binding = { 0, uint32_t(sizeof(OverlayVertex)), VK_VERTEX_INPUT_RATE_VERTEX };
	const VkVertexInputAttributeDescription attributes[] = {
		{ 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, uint32_t(offsetof(OverlayVertex, position)) },
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(OverlayVertex, uv)) },
	};
	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	if(overlay) {
		vertexInput.vertexBindingDescriptionCount = 1;
		vertexInput.pVertexBindingDescriptions = &binding;
		vertexInput.vertexAttributeDescriptionCount = uint32_t(std::size(attributes));
		vertexInput.pVertexAttributeDescriptions = attributes;
	}
	VkPipelineInputAssemblyStateCreateInfo inputAssembly
		= { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = overlay ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewport = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rasterization
		= { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	rasterization.polygonMode = VK_POLYGON_MODE_FILL;
	rasterization.cullMode = VK_CULL_MODE_NONE;
	rasterization.lineWidth = 1.f;

	// VK_FORMAT_UNDEFINED: the window target, with the same attachments as the scene pipelines (see beginRendering)
	bool window = (format == VK_FORMAT_UNDEFINED && renderPass == VK_NULL_HANDLE);
	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = window ? m_msaaSamples : VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };

	VkPipelineColorBlendAttachmentState blend = {};
	// Premultiplied reflections replace a part of the scene, like overlays
	bool premultiplied = overlay || layout.reflections;
	blend.blendEnable = additive ? VK_TRUE : VK_FALSE;
	blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	// Overlays blend premultiplied alpha images over the window, the effects add up
	VkBlendFactor destination = premultiplied ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
	blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = destination;
	if(layout.multiply) {
		blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
		blend.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
		blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	} else if(layout.reflections) {
		// The scene alpha is the mask of the mobile bloom, see canUseMobileBloom()
		blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
		blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	}
	blend.colorBlendOp = blend.alphaBlendOp = VK_BLEND_OP_ADD;
	blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
	                       | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blend;

	const VkDynamicState dynamicStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynamic.dynamicStateCount = uint32_t(std::size(dynamicStates));
	dynamic.pDynamicStates = dynamicStates;

	VkPipelineRenderingCreateInfoKHR rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR };
	rendering.colorAttachmentCount = 1;
	if(window) {
		rendering.pColorAttachmentFormats = &m_colorFormat;
		rendering.depthAttachmentFormat = m_depthFormat;
		rendering.stencilAttachmentFormat = m_depthFormat;
	} else {
		rendering.pColorAttachmentFormats = &format;
	}

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	if(renderPass != VK_NULL_HANDLE) {
		info.renderPass = renderPass;
		info.subpass = subpass;
	} else {
		info.pNext = &rendering;
	}
	info.stageCount = uint32_t(std::size(stages));
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pViewportState = &viewport;
	info.pRasterizationState = &rasterization;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynamic;
	info.layout = layout.pipeline;

	VkPipeline pipeline = VK_NULL_HANDLE;
	if(vkCreateGraphicsPipelines(m_device, m_pipelineCache, 1, &info, nullptr, &pipeline) != VK_SUCCESS) {
		LogError << "Failed to create the Vulkan pipeline for " << entry;
		pipeline = VK_NULL_HANDLE;
	} else {
		m_pipelineCacheDirty = true;
	}

	// Also remember failures so that they are not retried for every frame
	m_postPipelines.emplace(key, pipeline);
	return pipeline;
}

bool VulkanRenderer::drawPostPass(VkPipeline pipeline, const PostLayout & layout, VkImageView source,
                                  const Vec4f & sourceRect, const void * constants, size_t constantsSize,
                                  const Vec2i & targetSize, const Vec4f & targetRect,
                                  const void * secondConstants, size_t secondConstantsSize,
                                  VkImageView secondSource, VkImageView thirdSource) {

	VkDeviceSize alignment = std::max<VkDeviceSize>(m_properties.limits.minUniformBufferOffsetAlignment, 16);

	VkDescriptorSet set = pipeline ? allocateDescriptorSet(layout.set) : VK_NULL_HANDLE;
	RingAllocation blitConstants;
	RingAllocation passConstants;
	RingAllocation secondPassConstants;
	if(!set || !allocate(m_frames[m_frameIndex].constants, sizeof(BlitConstants), alignment, blitConstants)
	   || (layout.constantsBinding
	       && !allocate(m_frames[m_frameIndex].constants, constantsSize, alignment, passConstants))
	   || (layout.secondConstantsBinding
	       && !allocate(m_frames[m_frameIndex].constants, secondConstantsSize, alignment, secondPassConstants))) {
		return false;
	}
	BlitConstants blit = { { sourceRect.x, sourceRect.y, sourceRect.z, sourceRect.w } };
	std::memcpy(blitConstants.data, &blit, sizeof(blit));
	if(layout.constantsBinding) {
		std::memcpy(passConstants.data, constants, constantsSize);
	}
	if(layout.secondConstantsBinding) {
		std::memcpy(secondPassConstants.data, secondConstants, secondConstantsSize);
	}

	VkDescriptorBufferInfo blitBuffer = { blitConstants.buffer, 0, sizeof(BlitConstants) };
	VkDescriptorBufferInfo passBuffer = { passConstants.buffer, 0, VkDeviceSize(constantsSize) };
	VkDescriptorBufferInfo secondPassBuffer = { secondPassConstants.buffer, 0, VkDeviceSize(secondConstantsSize) };
	VkDescriptorImageInfo image = {
		VK_NULL_HANDLE, source, layout.depthSource ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
		                                           : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	VkDescriptorImageInfo secondImage = { VK_NULL_HANDLE, secondSource, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkDescriptorImageInfo thirdImage = { VK_NULL_HANDLE, thirdSource, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkDescriptorImageInfo mask = { VK_NULL_HANDLE, m_noSceneMask.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	if(m_postSceneMask) {
		mask = { VK_NULL_HANDLE, m_postSceneMask, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL };
	}
	VkDescriptorImageInfo sampler = {
		layout.inputAttachment ? VK_NULL_HANDLE
		                       : getSampler(TextureStage::WrapClamp, TextureStage::FilterLinear,
		                                    TextureStage::FilterLinear, layout.reflections, 0.f),
		VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED
	};

	std::vector<VkWriteDescriptorSet> writes;
	auto addWrite = [&](uint32_t binding, VkDescriptorType type, const VkDescriptorBufferInfo * buffer,
	                    const VkDescriptorImageInfo * imageInfo) {
		VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		write.dstSet = set;
		write.dstBinding = binding;
		write.descriptorCount = 1;
		write.descriptorType = type;
		write.pBufferInfo = buffer;
		write.pImageInfo = imageInfo;
		writes.push_back(write);
	};
	addWrite(BlitConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, &blitBuffer, nullptr);
	if(layout.constantsBinding) {
		addWrite(layout.constantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, &passBuffer, nullptr);
	}
	if(layout.secondConstantsBinding) {
		addWrite(layout.secondConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, &secondPassBuffer, nullptr);
	}
	addWrite(SourceBinding,
	         layout.inputAttachment ? VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
	         nullptr, &image);
	if(layout.secondSource) {
		addWrite(BloomSourceBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, nullptr, &secondImage);
	}
	VkDescriptorImageInfo shadowMaps[2] = {
		{ VK_NULL_HANDLE, m_shadowWorldMaps.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL },
		{ VK_NULL_HANDLE, m_shadowModelMaps.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL }
	};
	VkDescriptorImageInfo shadowSampler = { m_shadowSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
	if(layout.shadows) {
		addWrite(ShadowWorldMapsBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, nullptr, &shadowMaps[0]);
		addWrite(ShadowModelMapsBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, nullptr, &shadowMaps[1]);
		addWrite(ShadowSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, nullptr, &shadowSampler);
	}
	if(layout.reflections || layout.shadows) {
		addWrite(ThirdSourceBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, nullptr, &thirdImage);
	}
	if(layout.sceneMask) {
		addWrite(SceneMaskBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, nullptr, &mask);
	}
	if(!layout.inputAttachment) {
		addWrite(SamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, nullptr, &sampler);
	}
	vkUpdateDescriptorSets(m_device, uint32_t(writes.size()), writes.data(), 0, nullptr);

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;

	vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	// Dynamic offsets in ascending order of bindings: VS b8, then PS constants
	uint32_t offsets[3] = { uint32_t(blitConstants.offset), 0, 0 };
	uint32_t offsetCount = 1;
	if(layout.constantsBinding) {
		offsets[offsetCount++] = uint32_t(passConstants.offset);
	}
	if(layout.secondConstantsBinding) {
		offsets[offsetCount++] = uint32_t(secondPassConstants.offset);
	}
	vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout.pipeline, 0, 1, &set,
	                        offsetCount, offsets);

	// Negative height: the y axis points up in clip space like in Direct3D
	float x = targetRect.x * float(targetSize.x);
	float y = targetRect.y * float(targetSize.y);
	float width = targetRect.z * float(targetSize.x);
	float height = targetRect.w * float(targetSize.y);
	VkViewport viewport = { x, y + height, width, -height, 0.f, 1.f };
	vkCmdSetViewport(commands, 0, 1, &viewport);
	VkRect2D scissor = { { s32(x + 0.5f), s32(y + 0.5f) }, { uint32_t(width + 0.5f), uint32_t(height + 0.5f) } };
	vkCmdSetScissor(commands, 0, 1, &scissor);

	return true;
}

void VulkanRenderer::postPass(ImageTarget & target, VkFormat format, const Vec2i & targetSize, ImageTarget & source,
                              VkShaderModule shader, const char * entry, const PostLayout & layout,
                              const PostRegion * regions, size_t regionCount, size_t constantsSize, bool additive,
                              VkImageView targetView, VkImageView sourceView) {

	endRendering();

	transition(source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	transition(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	VkRenderingAttachmentInfoKHR attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
	attachment.imageView = targetView ? targetView : target.view;
	attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachment.loadOp = additive ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
	rendering.renderArea = { { 0, 0 }, { uint32_t(targetSize.x), uint32_t(targetSize.y) } };
	rendering.layerCount = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments = &attachment;

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	m_cmdBeginRendering(commands, &rendering);

	VkImageView sampledView = sourceView ? sourceView : source.view;
	VkPipeline pipeline = getPostPipeline(shader, entry, layout, format, additive);
	for(size_t i = 0; i < regionCount; i++) {
		const PostRegion & region = regions[i];
		if(drawPostPass(pipeline, layout, sampledView, region.rect, region.constants, constantsSize, targetSize,
		                region.rect)) {
			vkCmdDraw(commands, 3, 1, 0, 0);
		}
	}

	m_cmdEndRendering(commands);

}

VkImageView VulkanRenderer::getRuntimeImageView(VkImage image, uint32_t layer) {

	arx_assert(layer < 2);

	auto it = m_runtimeImageViews.find(image);
	if(it != m_runtimeImageViews.end()) {
		if(it->second.layerViews[layer]) {
			return it->second.layerViews[layer];
		}
		if(it->second.failed[layer]) {
			return VK_NULL_HANDLE;
		}
	}

	/*
	 * The runtime image is sRGB (see VRGraphicsVulkan::selectColorFormat) and created with a mutable format: drawn
	 * through a view with the renderer's format, the gamma-encoded bytes are stored unchanged like with a copy
	 */
	VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	viewInfo.image = image;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = m_colorFormat;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1 };
	VkImageView view = VK_NULL_HANDLE;
	if(vkCreateImageView(m_device, &viewInfo, nullptr, &view) != VK_SUCCESS) {
		LogError << "Failed to create a Vulkan view of layer " << layer << " of an OpenXR image";
		// Remembered until the swapchain is released, see releaseRuntimeImageViews()
		m_runtimeImageViews[image].failed[layer] = true;
		return VK_NULL_HANDLE;
	}

	m_runtimeImageViews[image].layerViews[layer] = view;
	return view;
}

bool VulkanRenderer::registerRuntimeFoveationImage(VkImage swapchainImage, VkImage fdmImage, bool dynamic) {
	if(!swapchainImage || !fdmImage) {
		return false;
	}
	RuntimeImageViews & entry = m_runtimeImageViews[swapchainImage];
	entry.fdmImage = fdmImage;
	entry.fdmDynamic = dynamic;
	entry.fdmFailed = false;
	// Created up front: a foveated (subsampled) image cannot be drawn into without both views, so a failure here
	// lets VRSystem::createSwapchains() fall back to a non-foveated swapchain instead of dropping every frame
	return getRuntimeArrayImageView(swapchainImage) != VK_NULL_HANDLE
	       && getRuntimeFdmImageView(swapchainImage) != VK_NULL_HANDLE;
}

VkImageView VulkanRenderer::getRuntimeArrayImageView(VkImage image) {

	if(!image) {
		return VK_NULL_HANDLE;
	}

	auto it = m_runtimeImageViews.find(image);
	if(it != m_runtimeImageViews.end()) {
		if(it->second.arrayView) {
			return it->second.arrayView;
		}
		if(it->second.arrayFailed) {
			return VK_NULL_HANDLE;
		}
	}

	VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	viewInfo.image = image;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	viewInfo.format = m_colorFormat;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2 };
	VkImageView view = VK_NULL_HANDLE;
	if(vkCreateImageView(m_device, &viewInfo, nullptr, &view) != VK_SUCCESS) {
		LogError << "Failed to create a Vulkan 2-layer array view of an OpenXR image";
		m_runtimeImageViews[image].arrayFailed = true;
		return VK_NULL_HANDLE;
	}

	m_runtimeImageViews[image].arrayView = view;
	return view;
}

VkImageView VulkanRenderer::getRuntimeFdmImageView(VkImage image) {

	if(!image) {
		return VK_NULL_HANDLE;
	}

	auto it = m_runtimeImageViews.find(image);
	if(it == m_runtimeImageViews.end() || !it->second.fdmImage) {
		return VK_NULL_HANDLE;
	}
	RuntimeImageViews & entry = it->second;
	if(entry.fdmView) {
		return entry.fdmView;
	}
	if(entry.fdmFailed) {
		return VK_NULL_HANDLE;
	}

	VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	viewInfo.flags = entry.fdmDynamic ? VK_IMAGE_VIEW_CREATE_FRAGMENT_DENSITY_MAP_DYNAMIC_BIT_EXT : 0;
	viewInfo.image = entry.fdmImage;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	viewInfo.format = VK_FORMAT_R8G8_UNORM;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2 };
	VkImageView view = VK_NULL_HANDLE;
	if(vkCreateImageView(m_device, &viewInfo, nullptr, &view) != VK_SUCCESS) {
		LogError << "Failed to create a Vulkan fragment density map view for an OpenXR image";
		entry.fdmFailed = true;
		return VK_NULL_HANDLE;
	}

	entry.fdmView = view;
	return view;
}

void VulkanRenderer::releaseRuntimeImageViews(const std::vector<VkImage> & images) {

	if(images.empty() || m_runtimeImageViews.empty()) {
		return;
	}

	bool anyFound = false;
	for(VkImage image : images) {
		if(m_runtimeImageViews.find(image) != m_runtimeImageViews.end()) {
			anyFound = true;
			break;
		}
	}
	if(!anyFound) {
		return;
	}

	if(m_device) {
		submitCommands();
		vkDeviceWaitIdle(m_device);
		// Destroy any cached or deferred framebuffers referencing runtime views before destroying the views
		releaseStereoFramebuffers(false);
		flushDeferredReleases();
	}
	for(VkImage image : images) {
		auto it = m_runtimeImageViews.find(image);
		if(it != m_runtimeImageViews.end()) {
			if(m_device) {
				for(VkImageView view : it->second.layerViews) {
					if(view) {
						vkDestroyImageView(m_device, view, nullptr);
					}
				}
				if(it->second.arrayView) {
					vkDestroyImageView(m_device, it->second.arrayView, nullptr);
				}
				if(it->second.fdmView) {
					vkDestroyImageView(m_device, it->second.fdmView, nullptr);
				}
			}
			m_runtimeImageViews.erase(it);
		}
	}

}

void VulkanRenderer::releaseRuntimeColorImageViews() {

	if(m_runtimeImageViews.empty()) {
		return;
	}

	if(m_device) {
		submitCommands();
		vkDeviceWaitIdle(m_device);
		releaseStereoFramebuffers(false);
		flushDeferredReleases();
		for(auto & entry : m_runtimeImageViews) {
			for(size_t i = 0; i < std::size(entry.second.layerViews); i++) {
				if(entry.second.layerViews[i]) {
					vkDestroyImageView(m_device, entry.second.layerViews[i], nullptr);
					entry.second.layerViews[i] = VK_NULL_HANDLE;
				}
				entry.second.failed[i] = false;
			}
			if(entry.second.arrayView) {
				vkDestroyImageView(m_device, entry.second.arrayView, nullptr);
				entry.second.arrayView = VK_NULL_HANDLE;
			}
			entry.second.arrayFailed = false;
		}
	}

}

void VulkanRenderer::clearRuntimeImageViews() {

	if(m_runtimeImageViews.empty()) {
		return;
	}

	if(m_device) {
		submitCommands();
		vkDeviceWaitIdle(m_device);
		releaseStereoFramebuffers(false);
		flushDeferredReleases();
		for(const auto & entry : m_runtimeImageViews) {
			for(VkImageView view : entry.second.layerViews) {
				if(view) {
					vkDestroyImageView(m_device, view, nullptr);
				}
			}
			if(entry.second.arrayView) {
				vkDestroyImageView(m_device, entry.second.arrayView, nullptr);
			}
			if(entry.second.fdmView) {
				vkDestroyImageView(m_device, entry.second.fdmView, nullptr);
			}
		}
	}
	m_runtimeImageViews.clear();

}

VkRenderPass VulkanRenderer::getStereoRenderPass(StereoPassMode mode, VkSampleCountFlagBits samples, bool hasFdm,
                                                 bool storeStencil) {

	if(!m_createRenderPass2 || mode == StereoPassDynamic) {
		return VK_NULL_HANDLE;
	}

	StereoRenderPassKey key(uint8_t(mode), uint32_t(samples), hasFdm, storeStencil);
	auto it = m_stereoRenderPasses.find(key);
	if(it != m_stereoRenderPasses.end()) {
		return it->second;
	}

	bool msaa = (samples != VK_SAMPLE_COUNT_1_BIT);
	const uint32_t viewMask = 0x3u;

	VkAttachmentDescription2 attachments[5] = {};
	uint32_t attachmentCount = 0;
	auto addAttachment = [&](VkFormat format, VkSampleCountFlagBits sampleCount, VkAttachmentLoadOp loadOp,
	                         VkAttachmentStoreOp storeOp, VkAttachmentLoadOp stencilLoadOp,
	                         VkAttachmentStoreOp stencilStoreOp, VkImageLayout initialLayout,
	                         VkImageLayout finalLayout) -> uint32_t {
		uint32_t index = attachmentCount++;
		VkAttachmentDescription2 & desc = attachments[index];
		desc = { VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2 };
		desc.format = format;
		desc.samples = sampleCount;
		desc.loadOp = loadOp;
		desc.storeOp = storeOp;
		desc.stencilLoadOp = stencilLoadOp;
		desc.stencilStoreOp = stencilStoreOp;
		desc.initialLayout = initialLayout;
		desc.finalLayout = finalLayout;
		return index;
	};

	VkAttachmentReference2 colorRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
	VkAttachmentReference2 resolveRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
	VkAttachmentReference2 depthRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
	VkAttachmentReference2 inputRef1 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
	VkAttachmentReference2 colorRef1 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
	bool hasResolve0 = false;

	VkSubpassDescription2 subpasses[2] = {};
	uint32_t subpassCount = 1;

	VkSubpassDependency2 dependencies[3] = {};
	uint32_t dependencyCount = 0;

	if(mode == StereoPassDirectResolve) {
		if(msaa) {
			uint32_t colorIdx = addAttachment(m_colorFormat, samples, VK_ATTACHMENT_LOAD_OP_CLEAR,
			                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
			                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			uint32_t depthIdx = addAttachment(m_depthFormat, samples, VK_ATTACHMENT_LOAD_OP_CLEAR,
			                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_CLEAR,
			                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
			                                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
			uint32_t swapIdx = addAttachment(m_colorFormat, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                                 VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                                 VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			colorRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, colorIdx,
			              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
			depthRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, depthIdx,
			              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			              VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT };
			resolveRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, swapIdx,
			                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
			hasResolve0 = true;
		} else {
			uint32_t swapIdx = addAttachment(m_colorFormat, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
			                                 VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                                 VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			uint32_t depthIdx = addAttachment(m_depthFormat, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
			                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_CLEAR,
			                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
			                                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
			colorRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, swapIdx,
			              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
			depthRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, depthIdx,
			              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			              VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT };
		}

		VkSubpassDependency2 & ext0 = dependencies[dependencyCount++];
		ext0 = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2 };
		ext0.srcSubpass = VK_SUBPASS_EXTERNAL;
		ext0.dstSubpass = 0;
		ext0.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		                    | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		ext0.dstStageMask = ext0.srcStageMask;
		ext0.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		ext0.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
		                     | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
		                     | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	} else if(mode == StereoPassDirectGrading) {
		subpassCount = 2;
		uint32_t colorIdx = addAttachment(m_colorFormat, samples, VK_ATTACHMENT_LOAD_OP_CLEAR,
		                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
		                                  msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
		                                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		uint32_t depthIdx = addAttachment(m_depthFormat, samples, VK_ATTACHMENT_LOAD_OP_CLEAR,
		                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_CLEAR,
		                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
		                                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
		uint32_t inputIdx = colorIdx;
		if(msaa) {
			inputIdx = addAttachment(m_colorFormat, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                         VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                         VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
			                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			resolveRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, inputIdx,
			                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
			hasResolve0 = true;
		}
		uint32_t swapIdx = addAttachment(m_colorFormat, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		                                 VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		                                 VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

		colorRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, colorIdx,
		              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
		depthRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, depthIdx,
		              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		              VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT };
		inputRef1 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, inputIdx,
		              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
		colorRef1 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, swapIdx,
		              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };

		subpasses[1] = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2 };
		subpasses[1].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpasses[1].viewMask = viewMask;
		subpasses[1].inputAttachmentCount = 1;
		subpasses[1].pInputAttachments = &inputRef1;
		subpasses[1].colorAttachmentCount = 1;
		subpasses[1].pColorAttachments = &colorRef1;

		VkSubpassDependency2 & ext0 = dependencies[dependencyCount++];
		ext0 = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2 };
		ext0.srcSubpass = VK_SUBPASS_EXTERNAL;
		ext0.dstSubpass = 0;
		ext0.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		                    | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
		                    | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		ext0.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		                    | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		ext0.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		ext0.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
		                     | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
		                     | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		VkSubpassDependency2 & ext1 = dependencies[dependencyCount++];
		ext1 = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2 };
		ext1.srcSubpass = VK_SUBPASS_EXTERNAL;
		ext1.dstSubpass = 1;
		ext1.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		ext1.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		ext1.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		ext1.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		VkSubpassDependency2 & dep01 = dependencies[dependencyCount++];
		dep01 = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2 };
		dep01.srcSubpass = 0;
		dep01.dstSubpass = 1;
		dep01.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep01.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		dep01.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		dep01.dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
		dep01.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_VIEW_LOCAL_BIT;
		dep01.viewOffset = 0;
	} else {
		// StereoPassOffscreen
		uint32_t colorIdx = addAttachment(m_colorFormat, samples, VK_ATTACHMENT_LOAD_OP_CLEAR,
		                                  msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
		                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
		                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		VkAttachmentStoreOp depthStore = storeStencil ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
		uint32_t depthIdx = addAttachment(m_depthFormat, samples, VK_ATTACHMENT_LOAD_OP_CLEAR, depthStore,
		                                  VK_ATTACHMENT_LOAD_OP_CLEAR, depthStore, VK_IMAGE_LAYOUT_UNDEFINED,
		                                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
		colorRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, colorIdx,
		              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
		depthRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, depthIdx,
		              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		              VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT };
		if(msaa) {
			uint32_t resolveIdx = addAttachment(m_colorFormat, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                                    VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			                                    VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
			                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			resolveRef0 = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, resolveIdx,
			                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
			hasResolve0 = true;
		}

		VkSubpassDependency2 & ext0 = dependencies[dependencyCount++];
		ext0 = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2 };
		ext0.srcSubpass = VK_SUBPASS_EXTERNAL;
		ext0.dstSubpass = 0;
		ext0.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		                    | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
		                    | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		ext0.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		                    | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		ext0.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		ext0.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
		                     | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
		                     | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	}

	subpasses[0] = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2 };
	subpasses[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpasses[0].viewMask = viewMask;
	subpasses[0].colorAttachmentCount = 1;
	subpasses[0].pColorAttachments = &colorRef0;
	subpasses[0].pResolveAttachments = hasResolve0 ? &resolveRef0 : nullptr;
	subpasses[0].pDepthStencilAttachment = &depthRef0;

	VkRenderPassFragmentDensityMapCreateInfoEXT fdmInfo
		= { VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT };
	if(hasFdm) {
		uint32_t fdmIdx = addAttachment(VK_FORMAT_R8G8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD,
		                                VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		                                VK_ATTACHMENT_STORE_OP_DONT_CARE,
		                                VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT,
		                                VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT);
		fdmInfo.fragmentDensityMapAttachment = { fdmIdx, VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT };
	}

	VkRenderPassCreateInfo2 info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2 };
	info.pNext = hasFdm ? &fdmInfo : nullptr;
	info.attachmentCount = attachmentCount;
	info.pAttachments = attachments;
	info.subpassCount = subpassCount;
	info.pSubpasses = subpasses;
	info.dependencyCount = dependencyCount;
	info.pDependencies = dependencies;
	info.correlatedViewMaskCount = 1;
	info.pCorrelatedViewMasks = &viewMask;

	VkRenderPass renderPass = VK_NULL_HANDLE;
	if(m_createRenderPass2(m_device, &info, nullptr, &renderPass) != VK_SUCCESS) {
		LogError << "Failed to create Vulkan stereo VkRenderPass2 (mode " << int(mode) << ", fdm " << hasFdm << ')';
		renderPass = VK_NULL_HANDLE;
	}

	m_stereoRenderPasses.emplace(key, renderPass);
	return renderPass;
}

VkRenderPass VulkanRenderer::getStereoComposeRenderPass(bool hasFdm) {

	if(!m_createRenderPass2) {
		return VK_NULL_HANDLE;
	}

	size_t slot = hasFdm ? 1 : 0;
	if(m_stereoComposeRenderPasses[slot]) {
		return m_stereoComposeRenderPasses[slot];
	}
	if(m_stereoComposeRenderPassFailed[slot]) {
		return VK_NULL_HANDLE;
	}

	const uint32_t viewMask = 0x3u;
	VkAttachmentDescription2 attachments[2] = {};
	uint32_t attachmentCount = 1;
	attachments[0] = { VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2 };
	attachments[0].format = m_colorFormat;
	attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	VkRenderPassFragmentDensityMapCreateInfoEXT fdmInfo
		= { VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT };
	if(hasFdm) {
		attachments[1] = { VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2 };
		attachments[1].format = VK_FORMAT_R8G8_UNORM;
		attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
		attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachments[1].initialLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
		attachments[1].finalLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
		fdmInfo.fragmentDensityMapAttachment = { 1, VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT };
		attachmentCount = 2;
	}

	VkAttachmentReference2 colorRef = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, 0,
	                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
	VkSubpassDescription2 subpass = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2 };
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.viewMask = viewMask;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &colorRef;

	VkSubpassDependency2 dependency = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2 };
	dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
	dependency.dstSubpass = 0;
	dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

	VkRenderPassCreateInfo2 info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2 };
	info.pNext = hasFdm ? &fdmInfo : nullptr;
	info.attachmentCount = attachmentCount;
	info.pAttachments = attachments;
	info.subpassCount = 1;
	info.pSubpasses = &subpass;
	info.dependencyCount = 1;
	info.pDependencies = &dependency;
	info.correlatedViewMaskCount = 1;
	info.pCorrelatedViewMasks = &viewMask;

	VkRenderPass renderPass = VK_NULL_HANDLE;
	if(m_createRenderPass2(m_device, &info, nullptr, &renderPass) != VK_SUCCESS) {
		LogError << "Failed to create Vulkan stereo compose VkRenderPass2 (fdm " << hasFdm << ')';
		m_stereoComposeRenderPassFailed[slot] = true;
		return VK_NULL_HANDLE;
	}

	m_stereoComposeRenderPasses[slot] = renderPass;
	return renderPass;
}

VkRenderPass VulkanRenderer::getBloomRenderPass(bool additive) {

	if(!m_createRenderPass2 || m_bloomFormat == VK_FORMAT_UNDEFINED) {
		return VK_NULL_HANDLE;
	}

	size_t slot = additive ? 1 : 0;
	if(m_bloomRenderPasses[slot]) {
		return m_bloomRenderPasses[slot];
	}
	if(m_bloomRenderPassFailed[slot]) {
		return VK_NULL_HANDLE;
	}

	const uint32_t viewMask = 0x3u;
	VkAttachmentDescription2 attachment = { VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2 };
	attachment.format = m_bloomFormat;
	attachment.samples = VK_SAMPLE_COUNT_1_BIT;
	attachment.loadOp = additive ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	VkAttachmentReference2 colorRef = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, 0,
	                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT };
	VkSubpassDescription2 subpass = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2 };
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.viewMask = viewMask;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &colorRef;

	VkSubpassDependency2 dependency = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2 };
	dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
	dependency.dstSubpass = 0;
	dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

	VkRenderPassCreateInfo2 info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2 };
	info.attachmentCount = 1;
	info.pAttachments = &attachment;
	info.subpassCount = 1;
	info.pSubpasses = &subpass;
	info.dependencyCount = 1;
	info.pDependencies = &dependency;
	info.correlatedViewMaskCount = 1;
	info.pCorrelatedViewMasks = &viewMask;

	VkRenderPass renderPass = VK_NULL_HANDLE;
	if(m_createRenderPass2(m_device, &info, nullptr, &renderPass) != VK_SUCCESS) {
		LogError << "Failed to create Vulkan multiview bloom VkRenderPass2 (additive " << additive << ')';
		m_bloomRenderPassFailed[slot] = true;
		return VK_NULL_HANDLE;
	}

	m_bloomRenderPasses[slot] = renderPass;
	return renderPass;
}

VkFramebuffer VulkanRenderer::getStereoFramebuffer(VkRenderPass renderPass, const VkImageView * attachments,
                                                   uint32_t count, const Vec2i & size) {

	arx_assert(count <= 5);
	VkImageView views[5] = {};
	for(uint32_t i = 0; i < count; i++) {
		views[i] = attachments[i];
	}

	StereoFramebufferKey key(renderPass, views[0], views[1], views[2], views[3], views[4], size.x, size.y);
	auto it = m_stereoFramebuffers.find(key);
	if(it != m_stereoFramebuffers.end()) {
		return it->second;
	}

	VkFramebufferCreateInfo info = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
	info.renderPass = renderPass;
	info.attachmentCount = count;
	info.pAttachments = attachments;
	info.width = uint32_t(size.x);
	info.height = uint32_t(size.y);
	// Per Vulkan spec, layers must be 1 when multiview viewMask is non-zero
	info.layers = 1;

	VkFramebuffer framebuffer = VK_NULL_HANDLE;
	if(vkCreateFramebuffer(m_device, &info, nullptr, &framebuffer) != VK_SUCCESS) {
		LogError << "Failed to create Vulkan stereo framebuffer";
		framebuffer = VK_NULL_HANDLE;
	}

	// Also remember failures so that they are not retried (and logged) for every draw, see beginRendering()
	m_stereoFramebuffers.emplace(key, framebuffer);
	return framebuffer;
}

void VulkanRenderer::releaseStereoFramebuffers(bool defer) {

	if(m_stereoFramebuffers.empty()) {
		return;
	}

	if(!m_device) {
		m_stereoFramebuffers.clear();
		return;
	}

	if(defer) {
		VkDevice device = m_device;
		std::vector<VkFramebuffer> framebuffers;
		framebuffers.reserve(m_stereoFramebuffers.size());
		for(const auto & entry : m_stereoFramebuffers) {
			if(entry.second) {
				framebuffers.push_back(entry.second);
			}
		}
		m_stereoFramebuffers.clear();
		deferRelease([device, framebuffers]() {
			for(VkFramebuffer fb : framebuffers) {
				vkDestroyFramebuffer(device, fb, nullptr);
			}
		});
	} else {
		for(const auto & entry : m_stereoFramebuffers) {
			if(entry.second) {
				vkDestroyFramebuffer(m_device, entry.second, nullptr);
			}
		}
		m_stereoFramebuffers.clear();
	}

}

void VulkanRenderer::releaseStereoRenderPasses() {

	m_stereoComposeRenderPassFailed[0] = false;
	m_stereoComposeRenderPassFailed[1] = false;
	m_bloomRenderPassFailed[0] = false;
	m_bloomRenderPassFailed[1] = false;

	if(!m_device) {
		m_stereoRenderPasses.clear();
		m_stereoComposeRenderPasses[0] = VK_NULL_HANDLE;
		m_stereoComposeRenderPasses[1] = VK_NULL_HANDLE;
		m_bloomRenderPasses[0] = VK_NULL_HANDLE;
		m_bloomRenderPasses[1] = VK_NULL_HANDLE;
		return;
	}

	for(const auto & entry : m_stereoRenderPasses) {
		if(entry.second) {
			vkDestroyRenderPass(m_device, entry.second, nullptr);
		}
	}
	m_stereoRenderPasses.clear();

	for(VkRenderPass & pass : m_stereoComposeRenderPasses) {
		if(pass) {
			vkDestroyRenderPass(m_device, pass, nullptr);
			pass = VK_NULL_HANDLE;
		}
	}

	for(VkRenderPass & pass : m_bloomRenderPasses) {
		if(pass) {
			vkDestroyRenderPass(m_device, pass, nullptr);
			pass = VK_NULL_HANDLE;
		}
	}

}

bool VulkanRenderer::drawToRuntimeImage(ImageTarget & source, VkImageView sourceView, const Vec2i & sourceSize,
                                        const Rect & area, VkImage image, uint32_t targetLayer,
                                        bool allowCopyFallback) {

	if(!source.image || !image || area.width() <= 0 || area.height() <= 0 || sourceSize.x <= 0 || sourceSize.y <= 0) {
		return false;
	}

	beginFrame();

	VkImageView view = getRuntimeImageView(image, targetLayer);
	if(!view) {
		if(allowCopyFallback && targetLayer == 0 && source.layers == 1) {
			copyToRuntimeImage(source, area, image);
			return true;
		}
		return false;
	}

	Vec2i size(area.width(), area.height());
	Vec4f sourceRect(float(area.left) / float(sourceSize.x), float(area.top) / float(sourceSize.y),
	                 float(size.x) / float(sourceSize.x), float(size.y) / float(sourceSize.y));

	endRendering();
	transition(source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	VkRenderingAttachmentInfoKHR attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
	attachment.imageView = view;
	attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
	rendering.renderArea = { { 0, 0 }, { uint32_t(size.x), uint32_t(size.y) } };
	rendering.layerCount = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments = &attachment;

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	m_cmdBeginRendering(commands, &rendering);
	VkPipeline pipeline = getPostPipeline(m_blitPixelShader, "psBlit", m_blitLayout, m_colorFormat, false);
	bool drawn = drawPostPass(pipeline, m_blitLayout, sourceView ? sourceView : source.view, sourceRect, nullptr, 0,
	                          size, FullRect);
	if(drawn) {
		vkCmdDraw(commands, 3, 1, 0, 0);
		m_stats.draws++;
	}
	m_cmdEndRendering(commands);

	// The next draw binds its own state
	invalidateBoundState();

	return drawn;
}

std::vector<Vec4f> VulkanRenderer::sceneRegions() const {

	if(m_stereoViews.empty()) {
		return { FullRect };
	}

	// Each eye of the stereo scene is filtered on its own
	std::vector<Vec4f> regions;
	float width = 1.f / float(m_stereoViews.size());
	for(size_t eye = 0; eye < m_stereoViews.size(); eye++) {
		regions.emplace_back(float(eye) * width, 0.f, width, 1.f);
	}
	return regions;
}

std::vector<VulkanRenderer::SceneView> VulkanRenderer::sceneViews() const {

	if(m_stereoViews.empty()) {
		return { { Rect(m_sceneSize.x, m_sceneSize.y), 0, &m_projection, &m_view } };
	}

	std::vector<SceneView> views;
	for(size_t eye = 0; eye < m_stereoViews.size(); eye++) {
		s32 left = m_sceneMultiview ? 0 : s32(eye) * m_stereoEyeSize.x;
		views.push_back({ Rect(left, 0, left + m_stereoEyeSize.x, m_stereoEyeSize.y),
		                  m_sceneMultiview ? uint32_t(eye) : 0, &m_stereoViews[eye].projection,
		                  &m_stereoViews[eye].view });
	}
	return views;
}

void VulkanRenderer::prepareSceneDepth() {

	const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;

	if(!m_sceneDepthResolved.image) {
		transition(m_sceneDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, aspect);
		return;
	}

	if(m_sceneDepthResolved.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
		return;
	}

	// Written by the resolve at the end of the scene pass, which is a color attachment write
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	barrier.oldLayout = m_sceneDepthResolved.layout;
	barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = m_sceneDepthResolved.image;
	barrier.subresourceRange = { aspect, 0, 1, 0, m_sceneDepthResolved.layers };
	vkCmdPipelineBarrier(m_frames[m_frameIndex].commands,
	                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
	                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
	m_sceneDepthResolved.layout = barrier.newLayout;

}

void VulkanRenderer::renderAmbientOcclusion(ImageTarget & scene) {

	if(!m_aoTargets[0].image || !m_aoTargets[1].image || !m_sceneDepthViews[0]) {
		return;
	}

	// Not the pixels marked in the stencil (see setSceneEffectsExcluded)
	bool useStencilMask = hasSceneStencilView();
	bool stencilMS = useStencilMask && m_sceneSamples != VK_SAMPLE_COUNT_1_BIT;

	VkPipeline occlusion = getPostPipeline(m_aoShader, "psAmbientOcclusion", m_aoLayout, AmbientOcclusionFormat, false);
	VkPipeline blur = getPostPipeline(m_aoBlurShader, "psAmbientOcclusionBlur", m_aoBlurLayout,
	                                  AmbientOcclusionFormat, false);
	VkPipeline blurVertical = getPostPipeline(m_aoBlurVerticalShader, "psAmbientOcclusionBlur", m_aoBlurLayout,
	                                          AmbientOcclusionFormat, false);
	VkPipeline apply = getPostPipeline(stencilMS ? m_aoApplyShaderMS : m_aoApplyShader, "psApplyAmbientOcclusion",
	                                   m_aoApplyLayout, m_colorFormat, true);
	if(!occlusion || !blur || !blurVertical || !apply) {
		return;
	}

	beginFrame();
	endRendering();

	prepareSceneDepth();
	if(useStencilMask) {
		transition(m_sceneDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
		           VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	const Vec2i halfSize = (m_sceneSize + Vec2i(1)) / Vec2i(2);

	// Each eye of the stereo scene on its own, with its projection
	for(const SceneView & region : sceneViews()) {

		const glm::mat4x4 & projection = *region.projection;
		float q = projection[2][2];
		float nearPlane = (q != 0.f) ? -projection[3][2] / q : 1.f;
		float farPlane = (q > 1.f) ? nearPlane * q / (q - 1.f) : nearPlane * 10000.f;
		float scaleX = std::max(std::abs(projection[0][0]), 0.0001f);
		float scaleY = std::max(std::abs(projection[1][1]), 0.0001f);

		AmbientOcclusionConstants constants = {};
		constants.target[0] = float(m_sceneSize.x);
		constants.target[1] = float(m_sceneSize.y);
		constants.target[2] = 1.f / float(m_sceneSize.x);
		constants.target[3] = 1.f / float(m_sceneSize.y);
		constants.projection[0] = 1.f / scaleX;
		constants.projection[1] = 1.f / scaleY;
		constants.projection[2] = nearPlane;
		constants.projection[3] = farPlane;
		constants.params[0] = AmbientOcclusionRadius;
		constants.params[1] = m_ambientOcclusionStrength;
		constants.params[2] = AmbientOcclusionBias;
		// Pixels per world unit at distance 1
		constants.params[3] = 0.5f * float(region.pixels.height()) * scaleY;
		constants.region[0] = float(region.pixels.left);
		constants.region[1] = float(region.pixels.top);
		constants.region[2] = float(region.pixels.width());
		constants.region[3] = float(region.pixels.height());
		constants.center[0] = projection[2][0];
		constants.center[1] = projection[2][1];

		auto pass = [&](VkPipeline pipeline, const PostLayout & layout, ImageTarget & target, VkImageView targetView,
		                const Vec2i & size, const Rect & pixels, ImageTarget * input) {
			if(input) {
				transition(*input, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
			}
			transition(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
			VkRenderingAttachmentInfoKHR attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
			attachment.imageView = targetView;
			attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			// The ambient occlusion of the other eye is already applied
			attachment.loadOp = layout.multiply ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
			rendering.renderArea = { { 0, 0 }, { uint32_t(size.x), uint32_t(size.y) } };
			rendering.layerCount = 1;
			rendering.colorAttachmentCount = 1;
			rendering.pColorAttachments = &attachment;
			m_cmdBeginRendering(commands, &rendering);
			Vec4f rect(float(pixels.left) / float(size.x), float(pixels.top) / float(size.y),
			           float(pixels.width()) / float(size.x), float(pixels.height()) / float(size.y));
			if(drawPostPass(pipeline, layout, m_sceneDepthViews[region.layer], rect, &constants, sizeof(constants), size,
			                rect, nullptr, 0, input ? input->view : VK_NULL_HANDLE)) {
				vkCmdDraw(commands, 3, 1, 0, 0);
			}
			m_cmdEndRendering(commands);
		};

		// Computed at half the size and upsampled when it is applied
		Rect half(region.pixels.left / 2, region.pixels.top / 2, (region.pixels.right + 1) / 2,
		          (region.pixels.bottom + 1) / 2);
		pass(occlusion, m_aoLayout, m_aoTargets[0], m_aoTargets[0].view, halfSize, half, nullptr);
		pass(blur, m_aoBlurLayout, m_aoTargets[1], m_aoTargets[1].view, halfSize, half, &m_aoTargets[0]);
		pass(blurVertical, m_aoBlurLayout, m_aoTargets[0], m_aoTargets[0].view, halfSize, half, &m_aoTargets[1]);

		m_postSceneMask = useStencilMask ? m_sceneStencilViews[region.layer] : VK_NULL_HANDLE;
		pass(apply, m_aoApplyLayout, scene, (scene.layers > 1) ? scene.layerViews[region.layer] : scene.view,
		     m_sceneSize, region.pixels, &m_aoTargets[0]);
		m_postSceneMask = VK_NULL_HANDLE;

	}

	invalidateBoundState();

}

void VulkanRenderer::setAmbientOcclusion(float strength) {

	bool wasEnabled = ambientOcclusionEnabled();
	m_ambientOcclusionStrength = glm::clamp(strength, 0.f, 1.f);

	if(ambientOcclusionEnabled() != wasEnabled && !m_inScene) {
		releaseSceneTargets();
	}

}

void VulkanRenderer::renderReflections(ImageTarget & scene) {

	if(!m_sceneSurface.image || !m_reflectionColor.image || !m_reflectionShader) {
		return;
	}

	VkPipeline pipeline = getPostPipeline(m_reflectionShader, "psReflection", m_reflectionLayout, m_colorFormat, true);
	if(!pipeline) {
		return;
	}

	beginFrame();
	endRendering();

	ImageTarget & surface = m_sceneSurfaceResolved.image ? m_sceneSurfaceResolved : m_sceneSurface;
	transition(surface, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	prepareSceneDepth();
	VkCommandBuffer commands = m_frames[m_frameIndex].commands;

	const std::vector<SceneView> regions = sceneViews();

	Vec2f size(m_sceneSize);

	for(uint32_t layer = 0; layer < scene.layers; layer++) {

		// The reflections show the scene drawn so far, blurred with the mipmaps for rough surfaces
		transition(scene, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
		VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = m_reflectionColor.image;
		barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, m_reflectionColorLevels, 0, 1 };
		// Read before by the previous frame or eye
		vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
		                     0, nullptr, 0, nullptr, 1, &barrier);
		VkImageCopy copy = {
			{ VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1 }, { 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 },
			{ uint32_t(m_sceneSize.x), uint32_t(m_sceneSize.y), 1 }
		};
		vkCmdCopyImage(commands, scene.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_reflectionColor.image,
		               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
		recordVulkanMipmaps(commands, m_reflectionColor.image, uint32_t(m_sceneSize.x), uint32_t(m_sceneSize.y),
		                    m_reflectionColorLevels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

		transition(scene, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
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

		for(const SceneView & region : regions) {
			if(region.layer != layer) {
				continue;
			}

			// The depth is reconstructed with the near and far planes of the projection
			const glm::mat4x4 & projection = *region.projection;
			float q = projection[2][2];
			float nearPlane = (q != 0.f) ? -projection[3][2] / q : 1.f;
			float farPlane = (q > 1.f) ? nearPlane * q / (q - 1.f) : nearPlane * 10000.f;

			ReflectionConstants constants = {};
			constants.target[0] = size.x;
			constants.target[1] = size.y;
			constants.target[2] = 1.f / size.x;
			constants.target[3] = 1.f / size.y;
			constants.projection[0] = 1.f / std::max(std::abs(projection[0][0]), 0.0001f);
			constants.projection[1] = 1.f / std::max(std::abs(projection[1][1]), 0.0001f);
			constants.projection[2] = nearPlane;
			constants.projection[3] = farPlane;
			// The reconstructed view positions are the view space positions with the signs of the projection
			const float signs[3] = {
				glm::sign(projection[0][0]), glm::sign(projection[1][1]), glm::sign(projection[2][3])
			};
			for(int row = 0; row < 3; row++) {
				for(int column = 0; column < 3; column++) {
					constants.view[row][column] = signs[row] * (*region.view)[column][row];
				}
			}
			constants.params[0] = m_reflectionStrength;
			constants.params[1] = ReflectionDistance;
			constants.params[2] = float(m_reflectionColorLevels);
			constants.region[0] = float(region.pixels.left);
			constants.region[1] = float(region.pixels.top);
			constants.region[2] = float(region.pixels.width());
			constants.region[3] = float(region.pixels.height());
			constants.center[0] = projection[2][0];
			constants.center[1] = projection[2][1];

			Vec4f rect(constants.region[0] / size.x, constants.region[1] / size.y, constants.region[2] / size.x,
			           constants.region[3] / size.y);
			VkImageView surfaceView = (surface.layers > 1) ? surface.layerViews[layer] : surface.view;
			if(drawPostPass(pipeline, m_reflectionLayout, m_sceneDepthViews[layer], rect, &constants, sizeof(constants),
			                m_sceneSize, rect, nullptr, 0, surfaceView, m_reflectionColor.view)) {
				vkCmdDraw(commands, 3, 1, 0, 0);
			}
		}

		m_cmdEndRendering(commands);

	}

	invalidateBoundState();

}

void VulkanRenderer::setReflections(float strength) {

	bool wasEnabled = reflectionsEnabled();
	m_reflectionStrength = glm::clamp(strength, 0.f, 1.f);

	if(reflectionsEnabled() != wasEnabled && !m_inScene) {
		releaseSceneTargets();
	}

}

void VulkanRenderer::renderBloom(ImageTarget & scene) {

	if(!m_bloomTargets[0].image || !m_bloomPrefilterShader || !m_bloomDownsampleShader || !m_bloomUpsampleShader
	   || !m_bloomCompositeShader) {
		return;
	}

	/*
	 * Without the pixels marked in the stencil (see setSceneEffectsExcluded): the book held in VR is bright and close
	 * to the eyes, with bloom the whole book glowed (user)
	 */
	VkShaderModule prefilter = m_bloomPrefilterShader;
	const char * prefilterEntry = "psBloomPrefilter";
	bool useStencilMask = hasSceneStencilView()
	                      && (m_sceneSamples == VK_SAMPLE_COUNT_1_BIT || m_bloomPrefilterShaderMS);
	if(useStencilMask) {
		if(m_sceneSamples != VK_SAMPLE_COUNT_1_BIT) {
			prefilter = m_bloomPrefilterShaderMS;
		}
		endRendering();
		transition(m_sceneDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
		           VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
	}

	auto runChain = [&](const Vec4f * rects, size_t rectCount, VkImageView sceneView, VkImageView stencilView) {
		arx_assert(rectCount <= 2);
		BloomConstants constants[2];
		PostRegion regions[2];

		// The same part of every level, the samples are clamped to it
		auto pass = [&](ImageTarget & target, const Vec2i & targetSize, ImageTarget & source, const Vec2i & sourceSize,
		                VkShaderModule shader, const char * entry, const PostLayout & layout, VkFormat format,
		                bool additive, VkImageView targetView = VK_NULL_HANDLE,
		                VkImageView sourceView = VK_NULL_HANDLE) {
			for(size_t i = 0; i < rectCount; i++) {
				const Vec4f & rect = rects[i];
				constants[i] = makeBloomConstants(sourceSize, m_bloomStrength, BloomLevels, rect);
				regions[i] = { rect, &constants[i] };
			}
			postPass(target, format, targetSize, source, shader, entry, layout, regions, rectCount,
			         sizeof(BloomConstants), additive, targetView, sourceView);
		};

		m_postSceneMask = stencilView;
		pass(m_bloomTargets[0], m_bloomSizes[0], scene, m_sceneSize, prefilter, prefilterEntry,
		     m_bloomPrefilterLayout, m_bloomFormat, false, VK_NULL_HANDLE, sceneView);
		m_postSceneMask = VK_NULL_HANDLE;
		for(size_t i = 1; i < BloomLevels; i++) {
			pass(m_bloomTargets[i], m_bloomSizes[i], m_bloomTargets[i - 1], m_bloomSizes[i - 1],
			     m_bloomDownsampleShader, "psBloomDownsample", m_bloomLayout, m_bloomFormat, false);
		}
		for(size_t i = BloomLevels - 1; i > 0; i--) {
			pass(m_bloomTargets[i - 1], m_bloomSizes[i - 1], m_bloomTargets[i], m_bloomSizes[i],
			     m_bloomUpsampleShader, "psBloomUpsample", m_bloomLayout, m_bloomFormat, true);
		}

		// Added to the scene
		pass(scene, m_sceneSize, m_bloomTargets[0], m_bloomSizes[0], m_bloomCompositeShader, "psBloomComposite",
		     m_bloomLayout, m_colorFormat, true, sceneView, VK_NULL_HANDLE);
	};

	if(scene.layers > 1) {
		for(uint32_t eye = 0; eye < scene.layers; eye++) {
			runChain(&FullRect, 1, scene.layerViews[eye], useStencilMask ? m_sceneStencilViews[eye] : VK_NULL_HANDLE);
		}
	} else {
		std::vector<Vec4f> rects = sceneRegions();
		runChain(rects.data(), rects.size(), scene.view, useStencilMask ? m_sceneStencilViews[0] : VK_NULL_HANDLE);
	}

}

VkPipeline VulkanRenderer::getMobileBloomPipeline(VkShaderModule shader, const char * entry, bool additive) {

	VkRenderPass renderPass = (shader && m_blitMultiviewVertexShader) ? getBloomRenderPass(additive) : VK_NULL_HANDLE;
	if(!renderPass) {
		return VK_NULL_HANDLE;
	}

	return getPostPipeline(shader, entry, m_bloomLayout, m_bloomFormat, additive, false, m_blitMultiviewVertexShader,
	                       "vsBlitMultiview", renderPass, 0);
}

bool VulkanRenderer::hasMobileBloomPipelines() {
	return getMobileBloomPipeline(m_bloomPrefilterArrayShader, "psBloomPrefilterArray", false) != VK_NULL_HANDLE
	       && getMobileBloomPipeline(m_bloomDownsampleArrayShader, "psBloomDownsampleArray", false) != VK_NULL_HANDLE
	       && getMobileBloomPipeline(m_bloomUpsampleArrayShader, "psBloomUpsampleArray", true) != VK_NULL_HANDLE;
}

bool VulkanRenderer::renderBloomMobile(ImageTarget & scene) {

	// The scene only has the targets of the mobile bloom if the pipelines are available, see canUseMobileBloom()
	if(!m_bloomTargets[0].image || m_sceneBloomLevels == 0 || scene.layers != 2 || !hasMobileBloomPipelines()) {
		return false;
	}

	auto runPass = [&](ImageTarget & target, const Vec2i & targetSize, ImageTarget & source, const Vec2i & sourceSize,
	                   VkShaderModule shader, const char * entry, bool additive) -> bool {
		VkRenderPass renderPass = getBloomRenderPass(additive);
		VkFramebuffer framebuffer = getStereoFramebuffer(renderPass, &target.view, 1, targetSize);
		if(!framebuffer) {
			return false;
		}

		endRendering();
		transition(source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
		transition(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

		BloomConstants bloom = makeBloomConstants(sourceSize, m_bloomStrength, m_sceneBloomLevels);

		VkCommandBuffer commands = m_frames[m_frameIndex].commands;
		VkRenderPassBeginInfo beginInfo = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
		beginInfo.renderPass = renderPass;
		beginInfo.framebuffer = framebuffer;
		beginInfo.renderArea = { { 0, 0 }, { uint32_t(targetSize.x), uint32_t(targetSize.y) } };
		VkSubpassBeginInfo subpassBegin = { VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO };
		subpassBegin.contents = VK_SUBPASS_CONTENTS_INLINE;
		VkSubpassEndInfo subpassEnd = { VK_STRUCTURE_TYPE_SUBPASS_END_INFO };

		m_cmdBeginRenderPass2(commands, &beginInfo, &subpassBegin);
		bool drawn = drawPostPass(getMobileBloomPipeline(shader, entry, additive), m_bloomLayout, source.view, FullRect,
		                          &bloom, sizeof(bloom), targetSize, FullRect);
		if(drawn) {
			vkCmdDraw(commands, 3, 1, 0, 0);
		}
		m_cmdEndRenderPass2(commands, &subpassEnd);
		return drawn;
	};

	if(!runPass(m_bloomTargets[0], m_bloomSizes[0], scene, m_sceneSize, m_bloomPrefilterArrayShader,
	            "psBloomPrefilterArray", false)) {
		return false;
	}
	for(size_t i = 1; i < m_sceneBloomLevels; i++) {
		if(!runPass(m_bloomTargets[i], m_bloomSizes[i], m_bloomTargets[i - 1], m_bloomSizes[i - 1],
		            m_bloomDownsampleArrayShader, "psBloomDownsampleArray", false)) {
			return false;
		}
	}
	for(size_t i = m_sceneBloomLevels - 1; i > 0; i--) {
		if(!runPass(m_bloomTargets[i - 1], m_bloomSizes[i - 1], m_bloomTargets[i], m_bloomSizes[i],
		            m_bloomUpsampleArrayShader, "psBloomUpsampleArray", true)) {
			return false;
		}
	}

	return true;
}

void VulkanRenderer::compositeMobileBloomFallback(ImageTarget & scene) {

	if(!m_bloomTargets[0].image || m_sceneBloomLevels == 0 || !m_bloomCompositeShader) {
		return;
	}

	BloomConstants bloom = makeBloomConstants(m_bloomSizes[0], m_bloomStrength, m_sceneBloomLevels);

	PostRegion region = { FullRect, &bloom };
	for(uint32_t eye = 0; eye < scene.layers; eye++) {
		VkImageView bloomView = (m_bloomTargets[0].layers > 1) ? m_bloomTargets[0].layerViews[eye]
		                                                       : m_bloomTargets[0].view;
		VkImageView sceneView = (scene.layers > 1) ? scene.layerViews[eye] : scene.view;
		postPass(scene, m_colorFormat, m_sceneSize, m_bloomTargets[0], m_bloomCompositeShader, "psBloomComposite",
		         m_bloomLayout, &region, 1, sizeof(BloomConstants), true, sceneView, bloomView);
	}

}

void VulkanRenderer::composeScene(ImageTarget & scene, ImageTarget * target, VkFormat format, const Vec2i & size,
                                  bool vignette) {

	transition(scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;

	VkPipeline pipeline = VK_NULL_HANDLE;
	const PostLayout * layout = &m_blitLayout;
	GradingConstants constants = {};
	if(m_colorGrading != 0 && m_gradingShader) {
		constants = makeGradingConstants(m_colorGrading, size, vignette);
		layout = &m_gradingLayout;
		pipeline = getPostPipeline(m_gradingShader, "psColorGrading", m_gradingLayout, format, false);
	} else {
		pipeline = getPostPipeline(m_blitPixelShader, "psBlit", m_blitLayout, format, false);
	}

	if(target) {
		endRendering();
		transition(*target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
		arx_assert(scene.layers == target->layers);
		uint32_t layers = scene.layers;
		for(uint32_t eye = 0; eye < layers; eye++) {
			VkImageView targetView = (layers > 1) ? target->layerViews[eye] : target->view;
			VkImageView sourceView = (layers > 1) ? scene.layerViews[eye] : scene.view;
			VkRenderingAttachmentInfoKHR attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
			attachment.imageView = targetView;
			attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
			rendering.renderArea = { { 0, 0 }, { uint32_t(size.x), uint32_t(size.y) } };
			rendering.layerCount = 1;
			rendering.colorAttachmentCount = 1;
			rendering.pColorAttachments = &attachment;
			m_cmdBeginRendering(commands, &rendering);
			if(drawPostPass(pipeline, *layout, sourceView, FullRect, &constants, sizeof(constants), size, FullRect)) {
				vkCmdDraw(commands, 3, 1, 0, 0);
			}
			m_cmdEndRendering(commands);
		}
	} else {
		arx_assert(scene.layers == 1);
		beginRendering();
		if(!m_renderingActive) {
			return;
		}
		if(drawPostPass(pipeline, *layout, scene.view, FullRect, &constants, sizeof(constants), size, FullRect)) {
			vkCmdDraw(commands, 3, 1, 0, 0);
		}
	}

	// The next draw binds its own state
	invalidateBoundState();

}

bool VulkanRenderer::runDirectGradingSubpass() {

	arx_assert(m_renderingActive && m_activeStereoRenderPass != VK_NULL_HANDLE);
	arx_assert(m_activeStereoSubpass == 0 && m_activeStereoSubpassCount == 2);

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	VkSubpassBeginInfo subpassBegin = { VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO };
	subpassBegin.contents = VK_SUBPASS_CONTENTS_INLINE;
	VkSubpassEndInfo subpassEnd = { VK_STRUCTURE_TYPE_SUBPASS_END_INFO };
	m_cmdNextSubpass2(commands, &subpassBegin, &subpassEnd);
	m_activeStereoSubpass = 1;

	VkImageView inputView = (m_sceneSamples != VK_SAMPLE_COUNT_1_BIT) ? m_sceneResolved.view : m_sceneColor.view;
	GradingConstants constants = makeGradingConstants(m_colorGrading, m_stereoSize, false);
	VkPipeline pipeline = getPostPipeline(m_gradingSubpassShader, "psColorGradingSubpass", m_gradingSubpassLayout,
	                                      m_colorFormat, false, false, m_blitVertexShader, "vsBlit",
	                                      m_activeStereoRenderPass, 1);
	bool drawn = drawPostPass(pipeline, m_gradingSubpassLayout, inputView, FullRect, &constants, sizeof(constants),
	                          m_stereoSize, FullRect);
	if(drawn) {
		vkCmdDraw(commands, 3, 1, 0, 0);
	}
	return drawn;

}

bool VulkanRenderer::composeSceneToDirectMultiview(ImageTarget & scene, VkImage targetImage, bool hasFdm,
                                                   bool withBloom) {

	arx_assert(scene.layers == 2);
	if(!targetImage) {
		return false;
	}

	VkRenderPass renderPass = VK_NULL_HANDLE;
	VkFramebuffer framebuffer = VK_NULL_HANDLE;
	if(m_createRenderPass2 && m_blitMultiviewVertexShader && m_blitArrayPixelShader) {
		VkImageView arrayView = getRuntimeArrayImageView(targetImage);
		VkImageView fdmView = hasFdm ? getRuntimeFdmImageView(targetImage) : VK_NULL_HANDLE;
		if(arrayView && (!hasFdm || fdmView)) {
			renderPass = getStereoComposeRenderPass(hasFdm);
		}
		if(renderPass) {
			VkImageView attachments[2] = { arrayView, fdmView };
			framebuffer = getStereoFramebuffer(renderPass, attachments, hasFdm ? 2u : 1u, m_stereoSize);
		}
	}
	if(!framebuffer) {
		if(hasFdm) {
			// A subsampled (foveated) image needs its density map, see registerRuntimeFoveationImage()
			return false;
		}
		if(withBloom) {
			compositeMobileBloomFallback(scene);
		}
		// No single-pass multiview compose (no VkRenderPass2, shaders, array view or framebuffer): draw each layer
		return composeSceneToDirectEyes(scene, targetImage, targetImage, true);
	}

	VkPipeline pipeline = VK_NULL_HANDLE;
	const PostLayout * layout = &m_blitLayout;
	if(withBloom && m_bloomTargets[0].image && m_sceneBloomLevels > 0) {
		if(m_colorGrading != 0 && m_gradingBloomArrayShader) {
			layout = &m_gradingBloomLayout;
			pipeline = getPostPipeline(m_gradingBloomArrayShader, "psColorGradingBloomArray", m_gradingBloomLayout,
			                           m_colorFormat, false, false, m_blitMultiviewVertexShader, "vsBlitMultiview",
			                           renderPass, 0);
		} else if(m_colorGrading == 0 && m_blitBloomArrayShader) {
			layout = &m_blitBloomLayout;
			pipeline = getPostPipeline(m_blitBloomArrayShader, "psBlitBloomArray", m_blitBloomLayout, m_colorFormat,
			                           false, false, m_blitMultiviewVertexShader, "vsBlitMultiview", renderPass, 0);
		}
	}
	// Without the fused pipeline add the bloom to the scene first, then compose it like without bloom
	bool fuseBloom = (pipeline != VK_NULL_HANDLE);
	if(withBloom && !fuseBloom) {
		compositeMobileBloomFallback(scene);
	}

	beginFrame();
	endRendering();

	transition(scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	if(fuseBloom) {
		transition(m_bloomTargets[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	}

	GradingConstants gradingConstants = {};
	BloomConstants bloomConstants = {};
	const void * firstConstants = nullptr;
	size_t firstConstantsSize = 0;
	const void * secondConstants = nullptr;
	size_t secondConstantsSize = 0;
	VkImageView bloomView = VK_NULL_HANDLE;

	if(fuseBloom) {
		bloomConstants = makeBloomConstants(m_bloomSizes[0], m_bloomStrength, m_sceneBloomLevels);
		bloomView = m_bloomTargets[0].view;
		firstConstants = &bloomConstants;
		firstConstantsSize = sizeof(bloomConstants);

		if(m_colorGrading != 0) {
			gradingConstants = makeGradingConstants(m_colorGrading, m_stereoSize, false);
			secondConstants = &gradingConstants;
			secondConstantsSize = sizeof(gradingConstants);
		}
	} else if(m_colorGrading != 0 && m_gradingArrayShader) {
		gradingConstants = makeGradingConstants(m_colorGrading, m_stereoSize, false);
		firstConstants = &gradingConstants;
		firstConstantsSize = sizeof(gradingConstants);
		layout = &m_gradingLayout;
		pipeline = getPostPipeline(m_gradingArrayShader, "psColorGradingArray", m_gradingLayout, m_colorFormat, false,
		                           false, m_blitMultiviewVertexShader, "vsBlitMultiview", renderPass, 0);
	} else {
		layout = &m_blitLayout;
		pipeline = getPostPipeline(m_blitArrayPixelShader, "psBlitArray", m_blitLayout, m_colorFormat, false, false,
		                           m_blitMultiviewVertexShader, "vsBlitMultiview", renderPass, 0);
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	VkRenderPassBeginInfo beginInfo = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	beginInfo.renderPass = renderPass;
	beginInfo.framebuffer = framebuffer;
	beginInfo.renderArea = { { 0, 0 }, { uint32_t(m_stereoSize.x), uint32_t(m_stereoSize.y) } };
	VkSubpassBeginInfo subpassBegin = { VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO };
	subpassBegin.contents = VK_SUBPASS_CONTENTS_INLINE;
	VkSubpassEndInfo subpassEnd = { VK_STRUCTURE_TYPE_SUBPASS_END_INFO };

	m_cmdBeginRenderPass2(commands, &beginInfo, &subpassBegin);
	bool drawn = drawPostPass(pipeline, *layout, scene.view, FullRect, firstConstants, firstConstantsSize,
	                          m_stereoSize, FullRect, secondConstants, secondConstantsSize, bloomView);
	if(drawn) {
		vkCmdDraw(commands, 3, 1, 0, 0);
	}
	m_cmdEndRenderPass2(commands, &subpassEnd);

	invalidateBoundState();
	return drawn;
}

bool VulkanRenderer::composeSceneToDirectEyes(ImageTarget & scene, VkImage eye0, VkImage eye1,
                                              bool multiviewTarget) {

	if(!eye0 || !eye1) {
		return false;
	}

	beginFrame();
	endRendering();
	transition(scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	Vec2i eyeSize = (scene.layers > 1) ? m_stereoSize : Vec2i(m_stereoSize.x / 2, m_stereoSize.y);
	VkPipeline pipeline = VK_NULL_HANDLE;
	const PostLayout * layout = &m_blitLayout;
	GradingConstants constants = {};
	if(m_colorGrading != 0 && m_gradingShader) {
		constants = makeGradingConstants(m_colorGrading, eyeSize, false);
		layout = &m_gradingLayout;
		pipeline = getPostPipeline(m_gradingShader, "psColorGrading", m_gradingLayout, m_colorFormat, false);
	} else {
		pipeline = getPostPipeline(m_blitPixelShader, "psBlit", m_blitLayout, m_colorFormat, false);
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	VkImage targets[2] = { eye0, eye1 };
	for(uint32_t eye = 0; eye < 2; eye++) {
		VkImageView targetView = getRuntimeImageView(targets[eye], multiviewTarget ? eye : 0u);
		if(!targetView) {
			invalidateBoundState();
			return false;
		}
		VkImageView sourceView = (scene.layers > 1) ? scene.layerViews[eye] : scene.view;
		Vec4f sourceRect = (scene.layers > 1) ? FullRect : Vec4f(float(eye) * 0.5f, 0.f, 0.5f, 1.f);

		VkRenderingAttachmentInfoKHR attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
		attachment.imageView = targetView;
		attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
		rendering.renderArea = { { 0, 0 }, { uint32_t(eyeSize.x), uint32_t(eyeSize.y) } };
		rendering.layerCount = 1;
		rendering.colorAttachmentCount = 1;
		rendering.pColorAttachments = &attachment;

		m_cmdBeginRendering(commands, &rendering);
		bool drawn = drawPostPass(pipeline, *layout, sourceView, sourceRect, &constants, sizeof(constants), eyeSize,
		                          FullRect);
		if(drawn) {
			vkCmdDraw(commands, 3, 1, 0, 0);
		}
		m_cmdEndRendering(commands);
		if(!drawn) {
			invalidateBoundState();
			return false;
		}
	}

	invalidateBoundState();
	return true;
}

bool VulkanRenderer::finishStereoScene() {

	m_drawingScene = false;

	if(!m_inScene || m_stereoViews.empty()) {
		return false;
	}

	if(m_scenePassMode == StereoPassDirectResolve) {
		if(!m_renderingActive) {
			beginRendering();
		}
		bool rendered = m_renderingActive;
		endRendering();
		m_inScene = false;
		m_pendingClear[TargetScene] = PendingClear();
		invalidateBoundState();
		return rendered;
	}

	if(m_scenePassMode == StereoPassDirectGrading) {
		if(!m_renderingActive) {
			beginRendering();
		}
		bool rendered = m_renderingActive && runDirectGradingSubpass();
		endRendering();
		m_inScene = false;
		m_pendingClear[TargetScene] = PendingClear();
		invalidateBoundState();
		return rendered;
	}

	flushPendingClear(TargetScene);

	if(!m_scenePassStarted) {
		beginRendering();
	}
	bool sceneRendered = m_scenePassStarted;

	// Resolves the multisampled scene, see beginRendering()
	endRendering();
	m_inScene = false;
	m_pendingClear[TargetScene] = PendingClear();
	invalidateBoundState();

	if(!sceneRendered) {
		return false;
	}

	ImageTarget & scene = m_sceneResolved.image ? m_sceneResolved : m_sceneColor;

	renderShadows(scene);
	renderAmbientOcclusion(scene);
	renderReflections(scene);

	bool fusedBloom = false;
	if(m_bloom) {
		if(m_sceneMobileBloom) {
			fusedBloom = renderBloomMobile(scene);
		} else {
			renderBloom(scene);
		}
	}

	// Compose directly into the OpenXR eye swapchain(s) when the desktop mirror is off (eliminates m_stereoOutput)
	if(m_stereoDirectMultiview && m_stereoDirectEyes[0] != VK_NULL_HANDLE) {
		return composeSceneToDirectMultiview(scene, m_stereoDirectEyes[0], m_stereoDirectFoveated, fusedBloom);
	}
	if(fusedBloom) {
		compositeMobileBloomFallback(scene);
	}
	if(!m_stereoDirectMultiview && m_stereoDirectEyes[0] != VK_NULL_HANDLE
	   && m_stereoDirectEyes[1] != VK_NULL_HANDLE) {
		return composeSceneToDirectEyes(scene, m_stereoDirectEyes[0], m_stereoDirectEyes[1]);
	}

	uint32_t outputLayers = m_sceneMultiview ? 2 : 1;
	if(!m_stereoOutput.image || m_stereoOutput.layers != outputLayers) {
		releaseImageTarget(m_stereoOutput);
		if(!createImageTarget(m_stereoOutput, m_colorFormat,
		                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
		                      VK_IMAGE_ASPECT_COLOR_BIT, m_stereoSize, VK_SAMPLE_COUNT_1_BIT, outputLayers)) {
			LogError << "Failed to create the " << m_stereoSize.x << "x" << m_stereoSize.y << " Vulkan stereo output";
			return false;
		}
	}

	composeScene(scene, &m_stereoOutput, m_colorFormat, m_stereoSize, false);

	return true;
}

void VulkanRenderer::drawOverlay(OverlaySource source, const OverlayVertex * vertices, size_t count, bool blend) {

	ImageTarget & image = (source == StereoOutput) ? m_stereoOutput
	                      : (m_outputResolved.image ? m_outputResolved : m_outputColor);
	if(!image.image || !vertices || count < 3 || !m_overlayVertexShader || m_inScene) {
		return;
	}

	if(m_outputActive) {
		if(source == OutputTarget) {
			return;
		}
		// The VR interface layer is already active when the eye image is shown in the window, see VRSystem::beginUIRender()
		setOutputTargetActive(false);
		drawOverlay(source, vertices, count, blend);
		setOutputTargetActive(true);
		return;
	}

	if(source == OutputTarget) {
		flushPendingClear(TargetOutput);
	}

	endRendering();
	transition(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	VkImageView texture = (image.layers > 1) ? image.layerViews[0] : image.view;

	beginRendering();
	if(!m_renderingActive) {
		return;
	}

	RingAllocation allocation;
	if(!allocate(m_frames[m_frameIndex].vertices, VkDeviceSize(count * sizeof(OverlayVertex)), 16, allocation)) {
		return;
	}
	std::memcpy(allocation.data, vertices, count * sizeof(OverlayVertex));

	VkPipeline pipeline = getPostPipeline(m_blitPixelShader, "psBlit", m_blitLayout, VK_FORMAT_UNDEFINED, blend, true);
	if(drawPostPass(pipeline, m_blitLayout, texture, FullRect, nullptr, 0, m_size, FullRect)) {
		VkCommandBuffer commands = m_frames[m_frameIndex].commands;
		vkCmdBindVertexBuffers(commands, 0, 1, &allocation.buffer, &allocation.offset);
		vkCmdDraw(commands, uint32_t(count), 1, 0, 0);
	}

	invalidateBoundState();

}

void VulkanRenderer::setBloom(float strength) {

	m_bloomStrength = glm::clamp(strength, 0.f, 1.f);

	bool enabled = (m_bloomStrength > 0.f && m_bloomFormat != VK_FORMAT_UNDEFINED);
	if(enabled == m_bloom) {
		return;
	}

	m_bloom = enabled;

	if(!m_inScene) {
		releaseSceneTargets();
	}

}

void VulkanRenderer::setColorGrading(std::string_view preset) {

	size_t index = 0;
	for(size_t i = 0; i < std::size(ColorGradingPresets); i++) {
		if(preset == ColorGradingPresets[i].name) {
			index = i;
		}
	}

	m_colorGrading = index;

}
