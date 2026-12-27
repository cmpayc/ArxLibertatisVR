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

#include "graphics/vulkan/VulkanRenderer.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "core/Config.h"
#include "graphics/Vertex.h"
#include "graphics/image/Image.h"
#include "graphics/vulkan/VulkanTexture.h"
#include "graphics/vulkan/VulkanTextureStage.h"
#include "io/fs/FilePath.h"
#include "io/fs/Filesystem.h"
#include "io/fs/SystemPaths.h"
#include "io/log/Logger.h"

// SPIR-V compiled from D3D11Shaders.h by cmake/SPIRVShaders.cmake
#include "vsTL.h"
#include "vsWorld.h"
#include "vsWorld3.h"
#include "vsTLSimple.h"
#include "vsWorldSimple.h"
#include "vsWorldRelief.h"
#include "vsTLMultiview.h"
#include "vsWorldMultiview.h"
#include "vsWorld3Multiview.h"
#include "vsTLSimpleMultiview.h"
#include "vsWorldSimpleMultiview.h"
#include "vsWorldReliefMultiview.h"
#include "psMain.h"
#include "psSimple.h"
#include "psCutout.h"
#include "psWorldRelief.h"
#include "psWorldIce.h"
#include "psMainSampleShading.h"
#ifndef __ANDROID__
#include "vsModelPatch.h"
#include "vsModelPatchMultiview.h"
#include "hsModelPatch.h"
#include "dsModelPatch.h"
#include "dsModelPatchSimple.h"
#include "dsModelPatchMultiview.h"
#include "dsModelPatchSimpleMultiview.h"
#endif
#include "psMainSurface.h"
#include "psSimpleSurface.h"
#include "psCutoutSurface.h"
#include "psWorldReliefSurface.h"
#include "psWorldIceSurface.h"
#include "psMainSampleShadingSurface.h"
#include "vsBlit.h"
#include "psBlit.h"
#include "psNormalMap.h"

/*
 * Shader resources: Direct3D 11 has separate slots for each shader stage, they are mapped to the bindings of
 * descriptor set 0 as <stage base> + <register type offset> + <register> (see cmake/SPIRVShaders.cmake)
 */
namespace {

const uint32_t VertexStage = 0;
const uint32_t PixelStage = 64;
const uint32_t ConstantRegister = 0;
const uint32_t TextureRegister = 16;
const uint32_t SamplerRegister = 48;

const uint32_t VSConstantsBinding = VertexStage + ConstantRegister + 0;
const uint32_t PSConstantsBinding = PixelStage + ConstantRegister + 0;
const uint32_t LightConstantsBinding = PixelStage + ConstantRegister + 6;
const uint32_t TextureBinding = PixelStage + TextureRegister; // Set 0 (post/relief passes)
const uint32_t SamplerBinding = PixelStage + SamplerRegister; // Set 0 (post/relief passes)

const uint32_t BlitConstantsBinding = VertexStage + ConstantRegister + 8;

struct BlitConstants {
	float rect[4]; // The part of the source textures covered by the viewport: offset and size
};

const size_t MaxPixelLights = 128;

// Same as the Direct3D 11 backend

// Normal map slope at full strength, the generated slope is the brightness change per texel
const float NormalMapSlopeScale = 6.f;

// Parallax depth at full strength, relative to the texture size
const float ParallaxDepthScale = 0.05f;

// Highlight strength of the shiniest materials at full strength
const float SpecularScale = 1.5f;

// Highlights and reflections of water surfaces
const TextureMaterial WaterMaterial = { 1.f, 96.f, 0.f, 1.f };

struct LightConstants {
	s32 count[4];
	float lights[MaxPixelLights * 2][4];
};

const VkBlendFactor arxToVkBlendFactor[] = {
	VK_BLEND_FACTOR_ZERO,                // BlendZero,
	VK_BLEND_FACTOR_ONE,                 // BlendOne,
	VK_BLEND_FACTOR_SRC_COLOR,           // BlendSrcColor,
	VK_BLEND_FACTOR_SRC_ALPHA,           // BlendSrcAlpha,
	VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, // BlendInvSrcColor,
	VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, // BlendInvSrcAlpha,
	VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,  // BlendSrcAlphaSaturate,
	VK_BLEND_FACTOR_DST_COLOR,           // BlendDstColor,
	VK_BLEND_FACTOR_DST_ALPHA,           // BlendDstAlpha,
	VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, // BlendInvDstColor,
	VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA  // BlendInvDstAlpha
};

// Color factors are not used for the alpha channel, like in the Direct3D 11 backend
const VkBlendFactor arxToVkAlphaBlendFactor[] = {
	VK_BLEND_FACTOR_ZERO,                // BlendZero,
	VK_BLEND_FACTOR_ONE,                 // BlendOne,
	VK_BLEND_FACTOR_SRC_ALPHA,           // BlendSrcColor,
	VK_BLEND_FACTOR_SRC_ALPHA,           // BlendSrcAlpha,
	VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, // BlendInvSrcColor,
	VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, // BlendInvSrcAlpha,
	VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,  // BlendSrcAlphaSaturate,
	VK_BLEND_FACTOR_DST_ALPHA,           // BlendDstColor,
	VK_BLEND_FACTOR_DST_ALPHA,           // BlendDstAlpha,
	VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, // BlendInvDstColor,
	VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA  // BlendInvDstAlpha
};

const VkPrimitiveTopology arxToVkPrimitive[] = {
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,  // TriangleList,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, // TriangleStrip,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,   // TriangleFan,
	VK_PRIMITIVE_TOPOLOGY_LINE_LIST,      // LineList,
	VK_PRIMITIVE_TOPOLOGY_LINE_STRIP      // LineStrip
};

/*!
 * The pipeline state of a draw, packed into the key of the pipeline cache
 *
 * The viewport, the scissor rectangle and the depth bias values are dynamic state.
 */
enum ShaderVariant : unsigned {
	ShaderFull = 0,
	ShaderSimple = 1,
	ShaderCutout = 2,
	ShaderWorldRelief = 3,
	ShaderWorldIce = 4
};
static_assert(ShaderWorldIce < 8, "ShaderVariant must fit in the 3 bits packed by PipelineState::key()");

struct PipelineState {

	unsigned vertexType = 0;
	VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	BlendingFactor blendSrc = BlendOne;
	BlendingFactor blendDst = BlendZero;
	bool alphaToCoverage = false;
	bool sampleShading = false;
	bool cull = false;
	bool depthTest = false;
	bool depthWrite = false;
	bool depthBias = false;
	bool wireframe = false;
	VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
	bool premultipliedAlpha = false; //!< The VR interface layer, see setPremultipliedAlphaOutput()
	bool stencilMark = false; //!< Set the scene stencil to 1: no effects there, see setSceneEffectsExcluded()
	ShaderVariant shaderVariant = ShaderFull;
	bool multiview = false; //!< Stereo multiview render pass (viewMask = 0b11)
	uint8_t stereoPassMode = 0; //!< 0 = dynamic rendering, 1..3 = VkRenderPass2 StereoPassMode
	bool foveated = false; //!< Stereo VkRenderPass2 has an FDM attachment
	bool preserveAlpha = false; //!< Mask out alpha writes so scene alpha acts as a bloom exclusion mask
	bool clearAlpha = false; //!< Output alpha 0 instead, with the full write mask (see prepareDraw())
	bool surface = false; //!< Also write the surface normal and reflectivity of the scene, see surfaceNeeded()
	bool tessellate = false; //!< Model triangles are patches for the tessellation shaders
	bool shading = false; //!< Also write the light at the surface, for the shadows (only with surface)

	uint64_t key() const {
		return uint64_t(vertexType) | (uint64_t(topology) << 2) | (uint64_t(blendSrc) << 5)
		       | (uint64_t(blendDst) << 9) | (uint64_t(alphaToCoverage) << 13) | (uint64_t(sampleShading) << 14)
		       | (uint64_t(cull) << 15) | (uint64_t(depthTest) << 16) | (uint64_t(depthWrite) << 17)
		       | (uint64_t(depthBias) << 18) | (uint64_t(wireframe) << 19) | (uint64_t(samples) << 20)
		       | (uint64_t(premultipliedAlpha) << 27) | (uint64_t(stencilMark) << 28)
		       | (uint64_t(shaderVariant & 3) << 29) | (uint64_t(multiview) << 31)
		       | (uint64_t(stereoPassMode) << 32) | (uint64_t(foveated) << 34)
		       | (uint64_t(preserveAlpha) << 35) | (uint64_t(clearAlpha) << 36)
		       | (uint64_t(shaderVariant >> 2) << 37) | (uint64_t(surface) << 38)
		       | (uint64_t(shading) << 39) | (uint64_t(tessellate) << 40);
	}

	static PipelineState fromKey(uint64_t key) {
		PipelineState state;
		state.vertexType = unsigned(key & 3);
		state.topology = VkPrimitiveTopology((key >> 2) & 7);
		state.blendSrc = BlendingFactor((key >> 5) & 15);
		state.blendDst = BlendingFactor((key >> 9) & 15);
		state.alphaToCoverage = ((key >> 13) & 1) != 0;
		state.sampleShading = ((key >> 14) & 1) != 0;
		state.cull = ((key >> 15) & 1) != 0;
		state.depthTest = ((key >> 16) & 1) != 0;
		state.depthWrite = ((key >> 17) & 1) != 0;
		state.depthBias = ((key >> 18) & 1) != 0;
		state.wireframe = ((key >> 19) & 1) != 0;
		state.samples = VkSampleCountFlagBits((key >> 20) & 127);
		state.premultipliedAlpha = ((key >> 27) & 1) != 0;
		state.stencilMark = ((key >> 28) & 1) != 0;
		state.shaderVariant = ShaderVariant(((key >> 29) & 3) | (((key >> 37) & 1) << 2));
		state.multiview = ((key >> 31) & 1) != 0;
		state.stereoPassMode = uint8_t((key >> 32) & 3);
		state.foveated = ((key >> 34) & 1) != 0;
		state.preserveAlpha = ((key >> 35) & 1) != 0;
		state.clearAlpha = ((key >> 36) & 1) != 0;
		state.surface = ((key >> 38) & 1) != 0;
		state.shading = ((key >> 39) & 1) != 0;
		state.tessellate = ((key >> 40) & 1) != 0;
		return state;
	}

};

VkShaderModule createShaderModule(VkDevice device, const unsigned char * code, size_t size, const char * name) {

	// The arrays generated by dxc are not aligned for uint32_t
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

fs::path pipelineCachePath() {
	const fs::path & userDir = fs::getUserDir();
	return userDir.empty() ? fs::path() : userDir / "vulkan-pipelines.bin";
}

} // anonymous namespace

bool VulkanRenderer::ConstantsDescriptorKey::operator==(const ConstantsDescriptorKey & o) const {
	return vsConstants == o.vsConstants && psConstants == o.psConstants
	       && lightConstants == o.lightConstants;
}

bool VulkanRenderer::MaterialDescriptorKey::operator==(const MaterialDescriptorKey & o) const {
	return std::equal(std::begin(views), std::end(views), std::begin(o.views))
	       && std::equal(std::begin(samplers), std::end(samplers), std::begin(o.samplers));
}

size_t VulkanRenderer::MaterialDescriptorKeyHash::operator()(const MaterialDescriptorKey & key) const {
	size_t h = 0;
	auto mix = [&h](size_t v) {
		h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
	};
	for(VkImageView v : key.views) {
		mix(std::hash<VkImageView>{}(v));
	}
	for(VkSampler s : key.samplers) {
		mix(std::hash<VkSampler>{}(s));
	}
	return h;
}

bool VulkanRenderer::createPipelineResources() {

	m_vertexShaders[VertexTL] = createShaderModule(m_device, spirv_vsTL, sizeof(spirv_vsTL), "vsTL");
	m_vertexShaders[VertexWorld] = createShaderModule(m_device, spirv_vsWorld, sizeof(spirv_vsWorld), "vsWorld");
	m_vertexShaders[VertexWorld3] = createShaderModule(m_device, spirv_vsWorld3, sizeof(spirv_vsWorld3), "vsWorld3");
	m_vertexShadersSimple[VertexTL] = createShaderModule(m_device, spirv_vsTLSimple, sizeof(spirv_vsTLSimple),
	                                                     "vsTLSimple");
	m_vertexShadersSimple[VertexWorld] = createShaderModule(m_device, spirv_vsWorldSimple, sizeof(spirv_vsWorldSimple),
	                                                        "vsWorldSimple");
	m_vertexShaderWorldRelief = createShaderModule(m_device, spirv_vsWorldRelief, sizeof(spirv_vsWorldRelief),
	                                               "vsWorldRelief");
	if(m_multiview) {
		m_vertexShadersMultiview[VertexTL] = createShaderModule(m_device, spirv_vsTLMultiview,
		                                                        sizeof(spirv_vsTLMultiview), "vsTLMultiview");
		m_vertexShadersMultiview[VertexWorld] = createShaderModule(m_device, spirv_vsWorldMultiview,
		                                                           sizeof(spirv_vsWorldMultiview), "vsWorldMultiview");
		m_vertexShadersMultiview[VertexWorld3] = createShaderModule(m_device, spirv_vsWorld3Multiview,
		                                                            sizeof(spirv_vsWorld3Multiview),
		                                                            "vsWorld3Multiview");
		m_vertexShadersSimpleMultiview[VertexTL] = createShaderModule(m_device, spirv_vsTLSimpleMultiview,
		                                                              sizeof(spirv_vsTLSimpleMultiview),
		                                                              "vsTLSimpleMultiview");
		m_vertexShadersSimpleMultiview[VertexWorld] = createShaderModule(m_device, spirv_vsWorldSimpleMultiview,
		                                                                 sizeof(spirv_vsWorldSimpleMultiview),
		                                                                 "vsWorldSimpleMultiview");
		m_vertexShaderWorldReliefMultiview = createShaderModule(m_device, spirv_vsWorldReliefMultiview,
		                                                        sizeof(spirv_vsWorldReliefMultiview),
		                                                        "vsWorldReliefMultiview");
		if(!m_vertexShadersMultiview[VertexTL] || !m_vertexShadersMultiview[VertexWorld]
		   || !m_vertexShadersMultiview[VertexWorld3] || !m_vertexShadersSimpleMultiview[VertexTL]
		   || !m_vertexShadersSimpleMultiview[VertexWorld] || !m_vertexShaderWorldReliefMultiview) {
			return false;
		}
	}
	m_pixelShader = createShaderModule(m_device, spirv_psMain, sizeof(spirv_psMain), "psMain");
	m_pixelShaderSimple = createShaderModule(m_device, spirv_psSimple, sizeof(spirv_psSimple), "psSimple");
	m_pixelShaderCutout = createShaderModule(m_device, spirv_psCutout, sizeof(spirv_psCutout), "psCutout");
	m_pixelShaderWorldRelief = createShaderModule(m_device, spirv_psWorldRelief, sizeof(spirv_psWorldRelief),
	                                              "psWorldRelief");
	m_pixelShaderWorldIce = createShaderModule(m_device, spirv_psWorldIce, sizeof(spirv_psWorldIce), "psWorldIce");
	if(!m_vertexShaders[VertexTL] || !m_vertexShaders[VertexWorld] || !m_vertexShaders[VertexWorld3]
	   || !m_vertexShadersSimple[VertexTL] || !m_vertexShadersSimple[VertexWorld] || !m_vertexShaderWorldRelief
	   || !m_pixelShader || !m_pixelShaderSimple || !m_pixelShaderCutout || !m_pixelShaderWorldRelief
	   || !m_pixelShaderWorldIce) {
		return false;
	}
	m_blitVertexShader = createShaderModule(m_device, spirv_vsBlit, sizeof(spirv_vsBlit), "vsBlit");
	m_blitPixelShader = createShaderModule(m_device, spirv_psBlit, sizeof(spirv_psBlit), "psBlit");
	if(!m_blitVertexShader || !m_blitPixelShader) {
		return false;
	}
	// Relief maps for normal and parallax mapping are optional
	m_reliefPixelShader = createShaderModule(m_device, spirv_psNormalMap, sizeof(spirv_psNormalMap), "psNormalMap");
	// Per-sample shading of alpha cutouts (SV_SampleIndex)
	if(m_features.sampleRateShading) {
		m_pixelShaderSampleShading = createShaderModule(m_device, spirv_psMainSampleShading,
		                                                sizeof(spirv_psMainSampleShading), "psMainSampleShading");
	}

	#ifndef __ANDROID__
	// Tessellated models are optional
	if(m_features.tessellationShader && !std::getenv("ARX_VULKAN_NO_TESSELLATION")) {
		m_modelPatchHullShader = createShaderModule(m_device, spirv_hsModelPatch, sizeof(spirv_hsModelPatch),
		                                            "hsModelPatch");
		m_modelPatchDomainShaders[0][0] = createShaderModule(m_device, spirv_dsModelPatch, sizeof(spirv_dsModelPatch),
		                                                     "dsModelPatch");
		m_modelPatchDomainShaders[1][0] = createShaderModule(m_device, spirv_dsModelPatchSimple,
		                                                     sizeof(spirv_dsModelPatchSimple), "dsModelPatchSimple");
		if(m_modelPatchHullShader && m_modelPatchDomainShaders[0][0] && m_modelPatchDomainShaders[1][0]) {
			m_modelPatchVertexShaders[0] = createShaderModule(m_device, spirv_vsModelPatch, sizeof(spirv_vsModelPatch),
			                                                  "vsModelPatch");
		}
		if(m_modelPatchHullShader && m_multiviewTessellation) {
			m_modelPatchDomainShaders[0][1] = createShaderModule(m_device, spirv_dsModelPatchMultiview,
			                                                     sizeof(spirv_dsModelPatchMultiview),
			                                                     "dsModelPatchMultiview");
			m_modelPatchDomainShaders[1][1] = createShaderModule(m_device, spirv_dsModelPatchSimpleMultiview,
			                                                     sizeof(spirv_dsModelPatchSimpleMultiview),
			                                                     "dsModelPatchSimpleMultiview");
			if(m_modelPatchDomainShaders[0][1] && m_modelPatchDomainShaders[1][1]) {
				m_modelPatchVertexShaders[1] = createShaderModule(m_device, spirv_vsModelPatchMultiview,
				                                                  sizeof(spirv_vsModelPatchMultiview),
				                                                  "vsModelPatchMultiview");
			}
		}
	}
	LogInfo << "Models are smoothed by the " << (m_modelPatchVertexShaders[0] ? "GPU" : "CPU");
	#endif

	// In the order of ShaderVariant, optional: only for the reflections and shadows, see createPostProcessResources()
	static_assert(ShaderWorldIce + 2 == SurfaceShaderCount, "one shader for each variant and sample shading");
	m_pixelShadersSurface[ShaderFull] = createShaderModule(m_device, spirv_psMainSurface, sizeof(spirv_psMainSurface),
	                                                       "psMainSurface");
	m_pixelShadersSurface[ShaderSimple] = createShaderModule(m_device, spirv_psSimpleSurface,
	                                                         sizeof(spirv_psSimpleSurface), "psSimpleSurface");
	m_pixelShadersSurface[ShaderCutout] = createShaderModule(m_device, spirv_psCutoutSurface,
	                                                         sizeof(spirv_psCutoutSurface), "psCutoutSurface");
	m_pixelShadersSurface[ShaderWorldRelief] = createShaderModule(m_device, spirv_psWorldReliefSurface,
	                                                              sizeof(spirv_psWorldReliefSurface),
	                                                              "psWorldReliefSurface");
	m_pixelShadersSurface[ShaderWorldIce] = createShaderModule(m_device, spirv_psWorldIceSurface,
	                                                           sizeof(spirv_psWorldIceSurface), "psWorldIceSurface");
	if(m_features.sampleRateShading) {
		m_pixelShadersSurface[SurfaceShaderCount - 1] = createShaderModule(m_device, spirv_psMainSampleShadingSurface,
		                                                                   sizeof(spirv_psMainSampleShadingSurface),
		                                                                   "psMainSampleShadingSurface");
	}

	// Set 0: per-frame dynamic UBOs (VS, PS, Lights)
	{
		std::vector<VkDescriptorSetLayoutBinding> bindings;
		auto addBinding = [&bindings](uint32_t binding, VkDescriptorType type, VkShaderStageFlags stages) {
			VkDescriptorSetLayoutBinding entry = {};
			entry.binding = binding;
			entry.descriptorType = type;
			entry.descriptorCount = 1;
			entry.stageFlags = stages;
			bindings.push_back(entry);
		};
		VkShaderStageFlags vertexStages = VK_SHADER_STAGE_VERTEX_BIT;
		if(m_modelPatchVertexShaders[0]) {
			vertexStages |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
		}
		addBinding(VSConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, vertexStages);
		addBinding(PSConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_FRAGMENT_BIT);
		// The lights change during the frame, they are copied into the memory of the frame like the other constants
		addBinding(LightConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_FRAGMENT_BIT);

		VkDescriptorSetLayoutCreateInfo setLayout = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		setLayout.bindingCount = uint32_t(bindings.size());
		setLayout.pBindings = bindings.data();
		if(vkCreateDescriptorSetLayout(m_device, &setLayout, nullptr, &m_constantsSetLayout) != VK_SUCCESS) {
			LogError << "Failed to create the Vulkan constants descriptor set layout";
			return false;
		}
	}

	// Set 1: sampled textures and samplers, cached persistently across frames
	{
		std::vector<VkDescriptorSetLayoutBinding> bindings;
		auto addBinding = [&bindings](uint32_t binding, VkDescriptorType type, VkShaderStageFlags stages) {
			VkDescriptorSetLayoutBinding entry = {};
			entry.binding = binding;
			entry.descriptorType = type;
			entry.descriptorCount = 1;
			entry.stageFlags = stages;
			bindings.push_back(entry);
		};
		for(uint32_t i = 0; i < TextureSlotCount; i++) {
			addBinding(MaterialTextureBinding + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_SHADER_STAGE_FRAGMENT_BIT);
		}
		for(uint32_t i = 0; i < TextureStageCount; i++) {
			addBinding(MaterialSamplerBinding + i, VK_DESCRIPTOR_TYPE_SAMPLER, VK_SHADER_STAGE_FRAGMENT_BIT);
		}

		VkDescriptorSetLayoutCreateInfo setLayout = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		setLayout.bindingCount = uint32_t(bindings.size());
		setLayout.pBindings = bindings.data();
		if(vkCreateDescriptorSetLayout(m_device, &setLayout, nullptr, &m_materialSetLayout) != VK_SUCCESS) {
			LogError << "Failed to create the Vulkan material descriptor set layout";
			return false;
		}
	}

	const VkDescriptorSetLayout setLayouts[2] = { m_constantsSetLayout, m_materialSetLayout };
	VkPipelineLayoutCreateInfo layout = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	layout.setLayoutCount = uint32_t(std::size(setLayouts));
	layout.pSetLayouts = setLayouts;
	if(vkCreatePipelineLayout(m_device, &layout, nullptr, &m_pipelineLayout) != VK_SUCCESS) {
		LogError << "Failed to create the Vulkan pipeline layout";
		return false;
	}

	// Pipelines from previous runs, the driver ignores data from other devices or driver versions
	std::string data;
	fs::path cachePath = pipelineCachePath();
	if(!cachePath.empty()) {
		data = fs::read(cachePath);
	}
	VkPipelineCacheCreateInfo cache = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
	cache.initialDataSize = data.size();
	cache.pInitialData = data.empty() ? nullptr : data.data();
	if(vkCreatePipelineCache(m_device, &cache, nullptr, &m_pipelineCache) != VK_SUCCESS) {
		cache.initialDataSize = 0;
		cache.pInitialData = nullptr;
		if(vkCreatePipelineCache(m_device, &cache, nullptr, &m_pipelineCache) != VK_SUCCESS) {
			m_pipelineCache = VK_NULL_HANDLE;
		}
	}

	// Full-screen passes outside of frames (relief maps) read the whole source
	{
		VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
		info.size = sizeof(BlitConstants);
		info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo allocation = {};
		allocation.usage = VMA_MEMORY_USAGE_AUTO;
		allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo allocationInfo = {};
		if(vmaCreateBuffer(m_allocator, &info, &allocation, &m_fullRectConstants, &m_fullRectAllocation,
		                   &allocationInfo) != VK_SUCCESS) {
			LogError << "Failed to create the Vulkan blit constants";
			return false;
		}
		BlitConstants constants = { { 0.f, 0.f, 1.f, 1.f } };
		std::memcpy(allocationInfo.pMappedData, &constants, sizeof(constants));
		vmaFlushAllocation(m_allocator, m_fullRectAllocation, 0, VK_WHOLE_SIZE);
	}

	// Static zeroed LightConstants bound whenever no per-pixel lights are active
	{
		VkBufferCreateInfo info = {};
		info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		info.size = sizeof(LightConstants);
		info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo allocation = {};
		allocation.usage = VMA_MEMORY_USAGE_AUTO;
		allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo allocationInfo = {};
		if(vmaCreateBuffer(m_allocator, &info, &allocation, &m_emptyLightConstants, &m_emptyLightAllocation,
		                   &allocationInfo) != VK_SUCCESS) {
			LogError << "Failed to create the Vulkan empty light constants";
			return false;
		}
		std::memset(allocationInfo.pMappedData, 0, sizeof(LightConstants));
		vmaFlushAllocation(m_allocator, m_emptyLightAllocation, 0, VK_WHOLE_SIZE);
	}

	// No per-pixel lights until setPixelLights(), the shader still reads the light count
	m_lightData.assign(sizeof(LightConstants), 0);
	m_lightDataSize = sizeof(LightConstants::count);
	m_lights = FrameCopy();
	m_stereoVSCache[0] = StereoVSCache();
	m_stereoVSCache[1] = StereoVSCache();

	// Texture slots without a texture still need a valid image
	{
		Image image;
		image.create(1, 1, Image::Format_R8G8B8A8);
		std::memset(image.getData(), 255, 4);
		m_whiteTexture = std::make_unique<VulkanTexture>(this);
		if(!m_whiteTexture->Texture::create(image, 0) || !m_whiteTexture->view()) {
			LogError << "Failed to create the Vulkan default texture";
			return false;
		}
	}

	return true;
}

void VulkanRenderer::savePipelineCache() {

	if(!m_device || !m_pipelineCache || !m_pipelineCacheDirty) {
		return;
	}

	size_t size = 0;
	fs::path cachePath = pipelineCachePath();
	if(cachePath.empty() || vkGetPipelineCacheData(m_device, m_pipelineCache, &size, nullptr) != VK_SUCCESS
	   || size == 0) {
		return;
	}

	std::string data(size, '\0');
	if(vkGetPipelineCacheData(m_device, m_pipelineCache, &size, data.data()) != VK_SUCCESS) {
		return;
	}
	data.resize(size);

	fs::path tempPath = cachePath.parent() / "vulkan-pipelines.bin.tmp";
	if(fs::write(tempPath, data) && fs::rename(tempPath, cachePath, true)) {
		m_pipelineCacheDirty = false;
	} else {
		fs::remove(tempPath);
	}

}

void VulkanRenderer::releasePipelineResources() {

	if(m_pipelineCache) {
		savePipelineCache();
		vkDestroyPipelineCache(m_device, m_pipelineCache, nullptr);
		m_pipelineCache = VK_NULL_HANDLE;
		m_pipelineCacheDirty = false;
	}

	for(const auto & entry : m_pipelines) {
		vkDestroyPipeline(m_device, entry.second, nullptr);
	}
	m_pipelines.clear();

	vkDestroyShaderModule(m_device, m_blitVertexShader, nullptr);
	m_blitVertexShader = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_blitPixelShader, nullptr);
	m_blitPixelShader = VK_NULL_HANDLE;

	clearMaterialDescriptors();

	if(m_whiteTexture) {
		m_whiteTexture->releaseImage();
		m_whiteTexture->m_renderer = nullptr;
		m_whiteTexture.reset();
	}

	if(m_fullRectConstants) {
		vmaDestroyBuffer(m_allocator, m_fullRectConstants, m_fullRectAllocation);
		m_fullRectConstants = VK_NULL_HANDLE;
		m_fullRectAllocation = VK_NULL_HANDLE;
	}

	if(m_emptyLightConstants) {
		vmaDestroyBuffer(m_allocator, m_emptyLightConstants, m_emptyLightAllocation);
		m_emptyLightConstants = VK_NULL_HANDLE;
		m_emptyLightAllocation = VK_NULL_HANDLE;
	}

	m_stereoVSCache[0] = StereoVSCache();
	m_stereoVSCache[1] = StereoVSCache();

	vkDestroyPipeline(m_device, m_reliefPipeline, nullptr);
	m_reliefPipeline = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_reliefPixelShader, nullptr);
	m_reliefPixelShader = VK_NULL_HANDLE;

	vkDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
	m_pipelineLayout = VK_NULL_HANDLE;
	vkDestroyDescriptorSetLayout(m_device, m_materialSetLayout, nullptr);
	m_materialSetLayout = VK_NULL_HANDLE;
	vkDestroyDescriptorSetLayout(m_device, m_constantsSetLayout, nullptr);
	m_constantsSetLayout = VK_NULL_HANDLE;

	for(VkShaderModule & module : m_vertexShaders) {
		vkDestroyShaderModule(m_device, module, nullptr);
		module = VK_NULL_HANDLE;
	}
	for(VkShaderModule & module : m_vertexShadersSimple) {
		vkDestroyShaderModule(m_device, module, nullptr);
		module = VK_NULL_HANDLE;
	}
	for(VkShaderModule & module : m_vertexShadersMultiview) {
		vkDestroyShaderModule(m_device, module, nullptr);
		module = VK_NULL_HANDLE;
	}
	for(VkShaderModule & module : m_vertexShadersSimpleMultiview) {
		vkDestroyShaderModule(m_device, module, nullptr);
		module = VK_NULL_HANDLE;
	}
	vkDestroyShaderModule(m_device, m_vertexShaderWorldRelief, nullptr);
	m_vertexShaderWorldRelief = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_vertexShaderWorldReliefMultiview, nullptr);
	m_vertexShaderWorldReliefMultiview = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_pixelShader, nullptr);
	m_pixelShader = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_pixelShaderSimple, nullptr);
	m_pixelShaderSimple = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_pixelShaderCutout, nullptr);
	m_pixelShaderCutout = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_pixelShaderWorldRelief, nullptr);
	m_pixelShaderWorldRelief = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_pixelShaderWorldIce, nullptr);
	m_pixelShaderWorldIce = VK_NULL_HANDLE;
	vkDestroyShaderModule(m_device, m_pixelShaderSampleShading, nullptr);
	m_pixelShaderSampleShading = VK_NULL_HANDLE;
	for(VkShaderModule & module : m_modelPatchVertexShaders) {
		vkDestroyShaderModule(m_device, module, nullptr);
		module = VK_NULL_HANDLE;
	}
	vkDestroyShaderModule(m_device, m_modelPatchHullShader, nullptr);
	m_modelPatchHullShader = VK_NULL_HANDLE;
	for(auto & modules : m_modelPatchDomainShaders) {
		for(VkShaderModule & module : modules) {
			vkDestroyShaderModule(m_device, module, nullptr);
			module = VK_NULL_HANDLE;
		}
	}
	for(VkShaderModule & module : m_pixelShadersSurface) {
		vkDestroyShaderModule(m_device, module, nullptr);
		module = VK_NULL_HANDLE;
	}

}

VkPipeline VulkanRenderer::getPipeline(uint64_t key) {

	auto it = m_pipelines.find(key);
	if(it != m_pipelines.end()) {
		return it->second;
	}

	PipelineState state = PipelineState::fromKey(key);

	VkPipelineShaderStageCreateInfo stages[4] = {
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }
	};
	static const char * const vertexEntries[VertexTypeCount] = { "vsTL", "vsWorld", "vsWorld3" };
	bool simpleShader = (state.shaderVariant == ShaderSimple || state.shaderVariant == ShaderCutout);
	arx_assert(!simpleShader || state.vertexType != VertexWorld3);
	bool worldRelief = (state.shaderVariant == ShaderWorldRelief || state.shaderVariant == ShaderWorldIce);
	arx_assert(!worldRelief || state.vertexType == VertexWorld);
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	if(worldRelief) {
		stages[0].module = state.multiview ? m_vertexShaderWorldReliefMultiview : m_vertexShaderWorldRelief;
	} else if(state.multiview) {
		stages[0].module = simpleShader ? m_vertexShadersSimpleMultiview[state.vertexType]
		                                : m_vertexShadersMultiview[state.vertexType];
	} else {
		stages[0].module = simpleShader ? m_vertexShadersSimple[state.vertexType] : m_vertexShaders[state.vertexType];
	}
	stages[0].pName = vertexEntries[state.vertexType];
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	switch(state.shaderVariant) {
		case ShaderSimple: stages[1].module = m_pixelShaderSimple; break;
		case ShaderCutout: stages[1].module = m_pixelShaderCutout; break;
		case ShaderWorldRelief: stages[1].module = m_pixelShaderWorldRelief; break;
		case ShaderWorldIce: stages[1].module = m_pixelShaderWorldIce; break;
		default: stages[1].module = state.sampleShading ? m_pixelShaderSampleShading : m_pixelShader; break;
	}
	if(state.surface) {
		bool sampleShading = (state.shaderVariant == ShaderFull && state.sampleShading);
		stages[1].module = m_pixelShadersSurface[sampleShading ? SurfaceShaderCount - 1 : size_t(state.shaderVariant)];
	}
	stages[1].pName = "psMain";
	// clearAlpha in D3D11Shaders.h
	const VkBool32 clearAlpha = VK_TRUE;
	const VkSpecializationMapEntry clearAlphaEntry = { 0, 0, sizeof(clearAlpha) };
	const VkSpecializationInfo specialization = { 1, &clearAlphaEntry, sizeof(clearAlpha), &clearAlpha };
	if(state.clearAlpha) {
		stages[1].pSpecializationInfo = &specialization;
	}
	if(state.tessellate) {
		arx_assert(state.vertexType == VertexTL && state.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
		size_t view = state.multiview ? 1 : 0;
		stages[0].module = m_modelPatchVertexShaders[view];
		stages[0].pName = "vsModelPatch";
		stages[2].stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
		stages[2].module = m_modelPatchHullShader;
		stages[2].pName = "hsModelPatch";
		stages[3].stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
		stages[3].module = m_modelPatchDomainShaders[simpleShader ? 1 : 0][view];
		stages[3].pName = "dsModelPatch";
	}

	VkVertexInputBindingDescription binding = {};
	binding.binding = 0;
	binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	std::vector<VkVertexInputAttributeDescription> attributes;
	auto addAttribute = [&attributes](uint32_t location, VkFormat format, size_t offset) {
		attributes.push_back({ location, 0, format, uint32_t(offset) });
	};
	switch(state.vertexType) {
		case VertexTL: {
			static_assert(sizeof(SlimVertexTL) == 28, "SlimVertexTL must be 28 bytes");
			static_assert(offsetof(TexturedVertex, p) == offsetof(SlimVertexTL, p)
			              && offsetof(TexturedVertex, w) == offsetof(SlimVertexTL, w)
			              && offsetof(TexturedVertex, color) == offsetof(SlimVertexTL, color)
			              && offsetof(TexturedVertex, uv) == offsetof(SlimVertexTL, uv),
			              "TexturedVertex prefix must match SlimVertexTL");
			if(simpleShader && !state.tessellate) {
				binding.stride = sizeof(SlimVertexTL);
				addAttribute(0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(SlimVertexTL, p));
				addAttribute(1, VK_FORMAT_R8G8B8A8_UNORM, offsetof(SlimVertexTL, color));
				addAttribute(2, VK_FORMAT_R32G32_SFLOAT, offsetof(SlimVertexTL, uv));
			} else {
				binding.stride = sizeof(TexturedVertex);
				static_assert(offsetof(TexturedVertex, w) == offsetof(TexturedVertex, p) + 3 * sizeof(float),
				              "TexturedVertex position must be followed by w");
				addAttribute(0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(TexturedVertex, p));
				addAttribute(1, VK_FORMAT_R8G8B8A8_UNORM, offsetof(TexturedVertex, color));
				addAttribute(2, VK_FORMAT_R32G32_SFLOAT, offsetof(TexturedVertex, uv));
				addAttribute(3, VK_FORMAT_R32G32B32_SFLOAT, offsetof(TexturedVertex, normal));
				if(state.tessellate) {
					addAttribute(4, VK_FORMAT_R32_UINT, offsetof(TexturedVertex, tessellation));
				}
			}
			break;
		}
		case VertexWorld: {
			binding.stride = sizeof(SMY_VERTEX);
			addAttribute(0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(SMY_VERTEX, p));
			addAttribute(1, VK_FORMAT_R8G8B8A8_UNORM, offsetof(SMY_VERTEX, color));
			addAttribute(2, VK_FORMAT_R32G32_SFLOAT, offsetof(SMY_VERTEX, uv));
			if(!simpleShader) {
				addAttribute(3, VK_FORMAT_R32G32B32_SFLOAT, offsetof(SMY_VERTEX, normal));
			}
			break;
		}
		case VertexWorld3: {
			binding.stride = sizeof(SMY_VERTEX3);
			addAttribute(0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(SMY_VERTEX3, p));
			addAttribute(1, VK_FORMAT_R8G8B8A8_UNORM, offsetof(SMY_VERTEX3, color));
			addAttribute(2, VK_FORMAT_R32G32_SFLOAT, offsetof(SMY_VERTEX3, uv));
			addAttribute(3, VK_FORMAT_R32G32_SFLOAT, offsetof(SMY_VERTEX3, uv) + sizeof(Vec2f));
			addAttribute(4, VK_FORMAT_R32G32_SFLOAT, offsetof(SMY_VERTEX3, uv) + 2 * sizeof(Vec2f));
			break;
		}
		default: arx_unreachable();
	}

	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = uint32_t(attributes.size());
	vertexInput.pVertexAttributeDescriptions = attributes.data();

	VkPipelineInputAssemblyStateCreateInfo inputAssembly
		= { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = state.tessellate ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : state.topology;

	// The HLSL shaders expect the domain of Direct3D, the other origin turns the triangles around
	VkPipelineTessellationDomainOriginStateCreateInfo domainOrigin
		= { VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO };
	domainOrigin.domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT;
	VkPipelineTessellationStateCreateInfo tessellation = { VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO };
	tessellation.pNext = &domainOrigin;
	tessellation.patchControlPoints = 3;

	VkPipelineViewportStateCreateInfo viewport = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo rasterization
		= { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	rasterization.polygonMode = state.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	rasterization.cullMode = state.cull ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
	// Same winding as the OpenGL default, the viewport flips the y axis like OpenGL and Direct3D
	rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rasterization.depthBiasEnable = state.depthBias ? VK_TRUE : VK_FALSE;
	rasterization.lineWidth = 1.f;

	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = state.samples;
	multisample.alphaToCoverageEnable = state.alphaToCoverage ? VK_TRUE : VK_FALSE;

	// Like OpenGL, the depth test is always enabled so that depth writes work
	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depthStencil.depthTestEnable = VK_TRUE;
	depthStencil.depthWriteEnable = state.depthWrite ? VK_TRUE : VK_FALSE;
	depthStencil.depthCompareOp = state.depthTest ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_ALWAYS;
	if(state.stencilMark) {
		// Like the Direct3D 11 backend: the pixels that pass the depth test are marked
		depthStencil.stencilTestEnable = VK_TRUE;
		VkStencilOpState mark = {};
		mark.failOp = mark.depthFailOp = VK_STENCIL_OP_KEEP;
		mark.passOp = VK_STENCIL_OP_REPLACE;
		mark.compareOp = VK_COMPARE_OP_ALWAYS;
		mark.compareMask = mark.writeMask = 0xff;
		mark.reference = 1;
		depthStencil.front = depthStencil.back = mark;
	}

	VkPipelineColorBlendAttachmentState blends[3] = {};
	VkPipelineColorBlendAttachmentState & blend = blends[0];
	blend.blendEnable = (state.blendSrc != BlendOne || state.blendDst != BlendZero) ? VK_TRUE : VK_FALSE;
	blend.srcColorBlendFactor = arxToVkBlendFactor[state.blendSrc];
	blend.dstColorBlendFactor = arxToVkBlendFactor[state.blendDst];
	blend.colorBlendOp = VK_BLEND_OP_ADD;
	blend.srcAlphaBlendFactor = arxToVkAlphaBlendFactor[state.blendSrc];
	blend.dstAlphaBlendFactor = arxToVkAlphaBlendFactor[state.blendDst];
	blend.alphaBlendOp = VK_BLEND_OP_ADD;
	blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
	                       | (state.preserveAlpha ? 0 : VK_COLOR_COMPONENT_A_BIT);
	if(state.premultipliedAlpha) {
		/*
		 * Produce a premultiplied alpha image that can be composited over another one, like the other backends:
		 * the color channels are blended as usual while the alpha channel accumulates coverage.
		 * Additive and multiplicative blending do not add coverage.
		 */
		bool coverage = (state.blendDst != BlendOne && state.blendSrc != BlendZero);
		blend.blendEnable = VK_TRUE;
		blend.srcAlphaBlendFactor = coverage ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
		blend.dstAlphaBlendFactor = coverage ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
	}
	// The surface normal and reflectivity are replaced where their alpha is 1, which the shader sets for opaque draws
	// and for reflective surfaces like water
	VkPipelineColorBlendAttachmentState & surfaceBlend = blends[1];
	surfaceBlend.blendEnable = VK_TRUE;
	surfaceBlend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	surfaceBlend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	surfaceBlend.colorBlendOp = VK_BLEND_OP_ADD;
	surfaceBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	surfaceBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	surfaceBlend.alphaBlendOp = VK_BLEND_OP_ADD;
	surfaceBlend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
	                              | VK_COLOR_COMPONENT_A_BIT;

	// The light at the surface is replaced by opaque draws in the same way
	blends[2] = surfaceBlend;
	arx_assert(state.surface || !state.shading);
	const uint32_t colorAttachments = state.shading ? 3 : state.surface ? 2 : 1;

	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = colorAttachments;
	colorBlend.pAttachments = blends;

	const VkDynamicState dynamicStates[] = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
		VK_DYNAMIC_STATE_DEPTH_BIAS,
	};
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynamic.dynamicStateCount = uint32_t(std::size(dynamicStates));
	dynamic.pDynamicStates = dynamicStates;

	VkPipelineRenderingCreateInfoKHR rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR };
	rendering.viewMask = state.multiview ? 0x3u : 0u;
	const VkFormat colorFormats[3] = { m_colorFormat, SurfaceFormat, ShadingFormat };
	rendering.colorAttachmentCount = colorAttachments;
	rendering.pColorAttachmentFormats = colorFormats;
	rendering.depthAttachmentFormat = m_depthFormat;
	rendering.stencilAttachmentFormat = m_depthFormat;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	if(state.stereoPassMode != 0) {
		arx_assert(!state.surface);
		arx_assert(m_activeStereoRenderPass != VK_NULL_HANDLE);
		info.renderPass = m_activeStereoRenderPass;
		info.subpass = 0;
	} else {
		info.pNext = &rendering;
	}
	info.stageCount = state.tessellate ? 4 : 2;
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pTessellationState = state.tessellate ? &tessellation : nullptr;
	info.pViewportState = &viewport;
	info.pRasterizationState = &rasterization;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynamic;
	info.layout = m_pipelineLayout;

	VkPipeline pipeline = VK_NULL_HANDLE;
	if(vkCreateGraphicsPipelines(m_device, m_pipelineCache, 1, &info, nullptr, &pipeline) != VK_SUCCESS) {
		LogError << "Failed to create Vulkan pipeline " << key;
		pipeline = VK_NULL_HANDLE;
	} else {
		m_pipelineCacheDirty = true;
	}

	// Also remember failures so that they are not retried for every draw
	m_pipelines.emplace(key, pipeline);
	return pipeline;
}

glm::mat4x4 VulkanRenderer::screenTransform() const {

	// Change coordinate system from [0, width] x [0, height] to [-1, 1] x [-1, 1] and flip the y axis
	glm::mat4x4 transform = glm::translate(glm::mat4x4(1.f), Vec3f(-1.f, 1.f, 0.f));
	transform = glm::scale(transform, Vec3f(2.f / float(std::max<s32>(m_viewport.width(), 1)),
	                                        -2.f / float(std::max<s32>(m_viewport.height(), 1)), 1.f));
	// Change pixel origins
	return glm::translate(transform, Vec3f(0.5f, 0.5f, 0.f));
}

bool VulkanRenderer::prepareDraw(VertexType type, Primitive primitive, bool tessellate) {

	if(!m_colorTarget.image || m_deviceLost || !m_pipelineLayout) {
		return false;
	}

	beginRendering();
	if(!m_renderingActive) {
		return false;
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;

	// Blending and alpha cutouts - same logic as in the OpenGL and Direct3D 11 backends

	enum TestMode {
		TestSS,
		TestA2C,
		TestStrict,
		TestConservative,
		TestNone,
	};

	// The scene has its own sample count in VR, the window none
	VkSampleCountFlagBits samples = m_inScene ? m_sceneSamples : m_msaaSamples;
	bool hasMSAA = m_hasMSAA && samples != VK_SAMPLE_COUNT_1_BIT;
	bool useSS = hasMSAA && m_pixelShaderSampleShading
	             && config.video.alphaCutoutAntialiasing == int(CrispAlphaCutoutAA);
	bool useA2C = hasMSAA && config.video.alphaCutoutAntialiasing == int(FuzzyAlphaCutoutAA);

	/* When rendering alpha cutouts with alpha blending enabled we still
	 * need to 'discard' transparent texels, as blending might not use the src alpha!
	 * On the other hand, we can't use alpha to coverage when blending
	 * as that could result in the src alpha being applied twice (e.g. for text).
	 * So we must toggle between alpha to coverage and alpha test when toggling blending.
	 */
	BlendingFactor blendSrc = m_state.getBlendSrc();
	BlendingFactor blendDst = m_state.getBlendDst();
	bool stencilMark = m_sceneEffectsExcluded && m_inScene && hasSceneStencilView();
	TestMode alphaTest = TestNone;
	if(m_state.getAlphaCutout()) {
		arx_assert_msg(blendSrc != BlendInvSrcAlpha && blendDst != BlendSrcAlpha,
		               "inverted alpha blending combined with alpha test makes no sense");
		if(blendSrc == BlendOne && blendDst == BlendZero) {
			alphaTest = useSS ? TestSS : useA2C ? TestA2C : TestStrict;
		} else if(blendSrc == BlendOne && blendDst == BlendOne) {
			blendSrc = BlendSrcAlpha;
			alphaTest = (!m_state.getDepthWrite() && !stencilMark) ? TestNone : TestConservative;
		} else if(blendSrc == BlendSrcAlpha && (blendDst == BlendOne || blendDst == BlendInvSrcAlpha)) {
			alphaTest = (!m_state.getDepthWrite() && !stencilMark) ? TestNone : TestConservative;
		} else if(blendSrc == BlendSrcAlpha || blendDst == BlendInvSrcAlpha) {
			alphaTest = TestConservative;
		} else {
			alphaTest = useSS ? TestSS : TestStrict;
		}
	}

	float alphaReference = -1.f;
	if(alphaTest == TestConservative || alphaTest == TestA2C) {
		alphaReference = 0.f;
	} else if(alphaTest == TestStrict || alphaTest == TestSS) {
		alphaReference = 0.5f;
	}

	// Texture stages and material parameters (read before getPipeline() to choose specialized shader variants)

	MaterialDescriptorKey materialKey;
	PSConstants psConstants = {};

	if(!m_defaultSampler) {
		m_defaultSampler = getSampler(TextureStage::WrapClamp, TextureStage::FilterNearest,
		                              TextureStage::FilterNearest, false, 0.f);
	}

	VulkanTexture * stage0Texture = nullptr;
	for(size_t i = 0; i < TextureStageCount; i++) {
		VulkanTextureStage * stage = GetTextureStage(i);
		VulkanTexture * texture = stage->getActiveTexture();
		if(i == 0) {
			stage0Texture = texture;
		}
		materialKey.views[i] = texture ? texture->view() : m_whiteTexture->view();
		materialKey.samplers[i] = texture ? stage->getSampler(texture) : m_defaultSampler;
		psConstants.stages[i][0] = s32(stage->getColorOp());
		psConstants.stages[i][1] = s32(stage->getAlphaOp());
		psConstants.stages[i][2] = texture ? 1 : 0;
	}
	materialKey.views[3] = m_whiteTexture->view();

	// Blended VertexWorld draws are POLY_TRANS world polygons with zero normals (see Mesh.cpp) and skip relief/lighting
	bool opaqueWorld = (type == VertexWorld && !m_state.isBlendEnabled());

	bool surface = m_inScene && m_sceneSurface.image;
	bool shading = surface && m_sceneShading.image;
	bool reflective = surface && m_reflectionColor.image;

	// Material of the main texture, same as the Direct3D 11 backend (without the model tessellation)
	if(stage0Texture) {

		const TextureMaterial & material = stage0Texture->material();

		// Relief map for normal mapping and parallax mapping of opaque world geometry (generated lazily on first draw)
		if(opaqueWorld && reliefMapsEnabled()) {
			if(!stage0Texture->reliefView()) {
				stage0Texture->updateReliefMap();
			}
			if(stage0Texture->reliefView()) {
				materialKey.views[3] = stage0Texture->reliefView();
				psConstants.stages[0][3] = 1;
				psConstants.relief[0] = m_normalMapStrength * NormalMapSlopeScale;
				psConstants.relief[1] = m_parallaxStrength * ParallaxDepthScale;
				psConstants.relief[3] = stage0Texture->reliefSizeLog2();
			}
		}

		// Highlights from the material of the main texture. Sprites, decals and other effects have no normals: they
		// never show highlights, but would need the general pixel shader for them.
		bool model = (type == VertexTL && m_modelBatch && m_drawingScene);
		if((opaqueWorld || model) && m_specularStrength > 0.f) {
			psConstants.specular[0] = material.strength * m_specularStrength * SpecularScale;
			psConstants.specular[1] = material.exponent;
			psConstants.specular[2] = material.metallic;
			psConstants.specular[3] = m_specularStrength * SpecularScale;
			// Metal and leather parts of armor in the 3D scene
			if(type == VertexTL) {
				psConstants.material[0] = material.metalParts;
				psConstants.material[1] = material.leather;
			}
		}

		if(reflective && opaqueWorld) {
			psConstants.surface[0] = material.reflectivity;
		}

		// Lava glows and flows in the 3D scene
		if((type == VertexWorld || type == VertexTL) && m_drawingScene && material.glow > 0.f) {
			psConstants.effect[0] = m_effectTime;
			psConstants.effect[1] = material.glow;
		}
		// Ice looks deep, cold and sparkles in the 3D scene, crystals and gems (also items) look clear and deep
		if(type == VertexWorld && m_drawingScene) {
			psConstants.effect[2] = material.ice;
		}
		if((type == VertexWorld || type == VertexTL) && m_drawingScene) {
			psConstants.effect[3] = material.crystal;
		}

	}

	// Water is drawn without normals, with an animated texture
	if(type == VertexWorld3 && m_waterSurface) {
		psConstants.specular[0] = WaterMaterial.strength * m_specularStrength * SpecularScale;
		psConstants.specular[1] = WaterMaterial.exponent;
		psConstants.specular[2] = WaterMaterial.metallic;
		psConstants.surface[0] = reflective ? WaterMaterial.reflectivity : 0.f;
		psConstants.surface[2] = 1.f;
	}

	psConstants.fogColor[0] = m_fogColor.r;
	psConstants.fogColor[1] = m_fogColor.g;
	psConstants.fogColor[2] = m_fogColor.b;
	psConstants.fogColor[3] = m_fogColor.a;
	psConstants.fogParams[0] = m_fogStart;
	psConstants.fogParams[1] = m_fogEnd;
	psConstants.fogParams[2] = m_state.getFog() ? 1.f : 0.f;
	psConstants.fogParams[3] = alphaReference;
	psConstants.surface[1] = m_state.isBlendEnabled() ? 1.f : 0.f;
	// Models are already lit in their vertex colors and only get highlights
	psConstants.surface[3] = (type == VertexTL) ? 1.f : 0.f;

	// Pipeline

	PipelineState state;
	state.vertexType = unsigned(type);
	state.topology = arxToVkPrimitive[primitive];
	state.blendSrc = blendSrc;
	state.blendDst = blendDst;
	state.alphaToCoverage = (alphaTest == TestA2C);
	state.sampleShading = (alphaTest == TestSS);
	state.cull = m_state.getCull();
	state.depthTest = m_state.getDepthTest();
	state.depthWrite = m_state.getDepthWrite();
	state.depthBias = (m_state.getDepthOffset() != 0);
	state.wireframe = m_wireframe;
	state.samples = samples;
	bool stereo = stereoActive();
	bool multiview = m_inScene && m_sceneMultiview;

	state.premultipliedAlpha = m_premultipliedAlpha && !m_inScene;
	state.stencilMark = stencilMark;
	if(m_inScene && m_sceneMobileBloom && !m_sceneEffectsExcluded) {
		/*
		 * The scene alpha is the bloom mask, 0 for everything but the held book. A draw that masks color channels and
		 * writes depth turns off LRZ writes on Adreno until the next clear, so only leave alpha out of the write mask
		 * where its value is needed: blending (no LRZ writes either) and alpha to coverage (off by default on Quest).
		 */
		bool blending = (blendSrc != BlendOne || blendDst != BlendZero);
		state.preserveAlpha = blending || state.alphaToCoverage;
		state.clearAlpha = !state.preserveAlpha;
	}
	state.multiview = multiview;
	state.surface = surface;
	state.shading = shading;
	state.tessellate = tessellate;
	if(m_inScene && m_activeStereoRenderPass != VK_NULL_HANDLE) {
		state.stereoPassMode = uint8_t(m_scenePassMode);
		state.foveated = m_activeStereoFoveated;
	}

	bool noSpecialEffectsButIce = (type != VertexWorld3 && !state.sampleShading
	                               && psConstants.stages[1][2] == 0 && psConstants.stages[2][2] == 0
	                               && psConstants.material[0] == 0.f
	                               && psConstants.effect[1] == 0.f && psConstants.effect[3] == 0.f);
	bool noSpecialEffects = (noSpecialEffectsButIce && psConstants.effect[2] == 0.f);
	bool useSimple = (noSpecialEffects
	                  && psConstants.stages[0][3] == 0
	                  && psConstants.specular[0] == 0.f
	                  && psConstants.surface[0] == 0.f
	                  && !((m_pixelLighting || shading) && opaqueWorld));
	bool useWorldRelief = (!useSimple && noSpecialEffects
	                       && type == VertexWorld && alphaTest == TestNone);
	bool useWorldIce = (noSpecialEffectsButIce && psConstants.effect[2] > 0.f
	                    && opaqueWorld && alphaTest == TestNone);
	if(useSimple) {
		state.shaderVariant = (alphaTest == TestNone) ? ShaderSimple : ShaderCutout;
	} else if(useWorldRelief) {
		state.shaderVariant = ShaderWorldRelief;
	} else if(useWorldIce) {
		state.shaderVariant = ShaderWorldIce;
	} else {
		state.shaderVariant = ShaderFull;
	}
	// The tessellation needs the normals
	m_boundTLSimple = (type == VertexTL && useSimple && !tessellate);

	uint64_t pipelineKey = state.key();
	if(!m_boundPipeline || pipelineKey != m_boundPipelineKey) {
		VkPipeline pipeline = getPipeline(pipelineKey);
		if(!pipeline) {
			return false;
		}
		if(pipeline != m_boundPipeline) {
			vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
			m_boundPipeline = pipeline;
		}
		m_boundPipelineKey = pipelineKey;
	}

	// Dynamic state

	if(!m_viewportValid) {
		if(multiview) {
			VkViewport viewport = {
				0.f, float(m_stereoEyeSize.y),
				float(m_stereoEyeSize.x), -float(m_stereoEyeSize.y), 0.f, 1.f
			};
			vkCmdSetViewport(commands, 0, 1, &viewport);
			m_viewportValid = true;
		} else if(!stereo) {
			// The game uses window pixels, the scaled 3D scene is smaller (see drawViews for the stereo scene)
			Vec2f scale = targetScale();

			// Negative height: the y axis points up in clip space like in OpenGL and Direct3D
			VkViewport viewport;
			viewport.x = float(m_viewport.left) * scale.x;
			viewport.y = float(m_viewport.bottom) * scale.y;
			viewport.width = float(std::max<s32>(m_viewport.width(), 1)) * scale.x;
			viewport.height = -float(std::max<s32>(m_viewport.height(), 1)) * scale.y;
			viewport.minDepth = 0.f;
			viewport.maxDepth = 1.f;
			vkCmdSetViewport(commands, 0, 1, &viewport);
			m_viewportValid = true;
		}
	}

	if(!m_scissorValid) {
		Vec2i size = targetSize();
		Rect bounds(size.x, size.y);

		// Screen-space scissor rectangles do not map to the stereo views
		Rect scissor = (m_scissor.isValid() && !stereo) ? (toTargetRect(m_scissor) & bounds) : bounds;
		VkRect2D rect = { { 0, 0 }, { 0, 0 } };
		if(scissor.isValid() && scissor.width() > 0 && scissor.height() > 0) {
			rect = { { scissor.left, scissor.top }, { uint32_t(scissor.width()), uint32_t(scissor.height()) } };
		}
		vkCmdSetScissor(commands, 0, 1, &rect);
		m_scissorValid = true;
	}

	if(state.depthBias) {
		float bias = -float(m_state.getDepthOffset());
		if(bias != m_boundDepthBias) {
			vkCmdSetDepthBias(commands, bias, 0.f, bias);
			m_boundDepthBias = bias;
		}
	}

	// Constants

	#ifdef __ANDROID__
	const size_t VSConstantsSize = 144;
	#else
	const size_t VSConstantsSize = 208;
	#endif
	static_assert(sizeof(VSConstants) == VSConstantsSize, "VSConstants must match HLSL VSViewConstants packing");
	VkDeviceSize alignment = std::max<VkDeviceSize>(m_properties.limits.minUniformBufferOffsetAlignment, 16);
	// Always allocate the full vsViews[2] range when multiview is enabled so dynamicOffset + range <= chunkSize
	VkDeviceSize vsAllocSize = m_multiview ? (sizeof(VSConstants) * 2) : sizeof(VSConstants);

	{
		auto getModelToWorld = [&]() -> glm::mat4x4 {
			if(type == VertexTL && m_drawingScene) {
				if(m_modelToWorldDirty) {
					// Pre-transformed vertices of models in the 3D scene go back to world space with the scene camera
					// (the center camera in VR, which projected them), for the per-pixel highlights. World coordinates
					// are large, so this is computed in double precision.
					m_modelToWorld = glm::mat4x4(glm::inverse(glm::dmat4(m_projection) * glm::dmat4(m_view))
					                             * glm::dmat4(screenTransform()));
					m_modelToWorldDirty = false;
				}
				return m_modelToWorld;
			}
			return glm::mat4x4(1.f);
		};

		auto fill = [](VSConstants & constants, const glm::mat4x4 & transform, const glm::mat4x4 & view,
		               const glm::mat4x4 & projection, const glm::mat4x4 & modelToWorld) {
			std::memcpy(constants.transform, &transform, sizeof(constants.transform));
			// The view matrix is a rotation and translation
			Vec3f camera = -(glm::transpose(glm::mat3(view)) * Vec3f(view[3]));
			constants.camera[0] = camera.x;
			constants.camera[1] = camera.y;
			constants.camera[2] = camera.z;
			constants.camera[3] = 0.f;
			std::memcpy(constants.modelToWorld, &modelToWorld, sizeof(constants.modelToWorld));
			#ifndef __ANDROID__
			glm::mat4x4 worldToClip = projection * view;
			std::memcpy(constants.worldToClip, &worldToClip, sizeof(constants.worldToClip));
			#else
			ARX_UNUSED(projection);
			#endif
		};

		if(stereo) {
			// The eyes of the stereo scene have their own constants, both in one allocation
			const size_t MaxViews = 2; // See m_stereoVSOffsets
			size_t slot = (type == VertexTL) ? 0 : 1;
			StereoVSCache & cache = m_stereoVSCache[slot];
			bool valid = (cache.frame == m_frameSerial && cache.buffer != VK_NULL_HANDLE
			              && (slot != 0 || (cache.drawingScene == m_drawingScene
			                                && (!m_drawingScene || !m_modelToWorldDirty))));
			if(valid) {
				m_vsConstants.buffer = cache.buffer;
				m_vsConstants.offset = cache.offsets[0];
				m_stereoVSOffsets[0] = cache.offsets[0];
				m_stereoVSOffsets[1] = cache.offsets[1];
				m_vsConstantsValid = false;
			} else {
				glm::mat4x4 modelToWorld = getModelToWorld();
				size_t views = std::min(m_stereoViews.size(), MaxViews);
				if(multiview) {
					if(!allocate(m_frames[m_frameIndex].constants, vsAllocSize, alignment, m_vsConstants)) {
						return false;
					}
					VSConstants * dst = static_cast<VSConstants *>(m_vsConstants.data);
					for(size_t eye = 0; eye < MaxViews; eye++) {
						const StereoView & view = m_stereoViews[std::min(eye, views - 1)];
						// Pre-transformed vertices are re-projected from the center camera into the eye
						glm::mat4x4 transform = (type == VertexTL) ? view.screenToClip : view.projection * view.view;
						fill(dst[eye], transform, view.view, view.projection, modelToWorld);
					}
					m_stereoVSOffsets[0] = uint32_t(m_vsConstants.offset);
					m_stereoVSOffsets[1] = uint32_t(m_vsConstants.offset);
				} else {
					VkDeviceSize stride = (vsAllocSize + alignment - 1) / alignment * alignment;
					if(!allocate(m_frames[m_frameIndex].constants, stride * views, alignment, m_vsConstants)) {
						return false;
					}
					for(size_t eye = 0; eye < views; eye++) {
						const StereoView & view = m_stereoViews[eye];
						// Pre-transformed vertices are re-projected from the center camera into the eye
						glm::mat4x4 transform = (type == VertexTL) ? view.screenToClip : view.projection * view.view;
						VSConstants constants;
						fill(constants, transform, view.view, view.projection, modelToWorld);
						std::memcpy(static_cast<u8 *>(m_vsConstants.data) + eye * stride, &constants,
						            sizeof(VSConstants));
						m_stereoVSOffsets[eye] = uint32_t(m_vsConstants.offset + eye * stride);
					}
				}
				cache.frame = m_frameSerial;
				cache.buffer = m_vsConstants.buffer;
				cache.offsets[0] = m_stereoVSOffsets[0];
				cache.offsets[1] = (views > 1) ? m_stereoVSOffsets[1] : m_stereoVSOffsets[0];
				cache.drawingScene = m_drawingScene;
				m_vsConstantsValid = false;
			}
		} else {
			glm::mat4x4 modelToWorld = getModelToWorld();
			glm::mat4x4 transform = (type == VertexTL) ? screenTransform() : m_projection * m_view;
			VSConstants constants;
			fill(constants, transform, m_view, m_projection, modelToWorld);
			if(!m_vsConstants.buffer || !m_vsConstantsValid
			   || std::memcmp(&m_vsConstantsData, &constants, sizeof(constants)) != 0) {
				if(!allocate(m_frames[m_frameIndex].constants, vsAllocSize, alignment, m_vsConstants)) {
					return false;
				}
				std::memcpy(m_vsConstants.data, &constants, sizeof(VSConstants));
				m_vsConstantsData = constants;
				m_vsConstantsValid = true;
			}
		}
	}

	if(!m_psConstants.buffer || !m_psConstantsValid
	   || std::memcmp(&m_psConstantsData, &psConstants, sizeof(psConstants)) != 0) {
		if(!allocate(m_frames[m_frameIndex].constants, sizeof(psConstants), alignment, m_psConstants)) {
			return false;
		}
		std::memcpy(m_psConstants.data, &psConstants, sizeof(psConstants));
		m_psConstantsData = psConstants;
		m_psConstantsValid = true;
	}

	// The lights of the frame, copied once per frame and again when they change
	if(m_lightDataSize == sizeof(LightConstants::count)) {
		m_lights.frame = m_frameSerial;
		m_lights.buffer = m_emptyLightConstants;
		m_lights.offset = 0;
	} else if(m_lights.frame != m_frameSerial || !m_lights.buffer || m_lights.buffer == m_emptyLightConstants) {
		RingAllocation lights;
		if(!allocate(m_frames[m_frameIndex].constants, sizeof(LightConstants), alignment, lights)) {
			return false;
		}
		// Only the lights in use are read
		std::memcpy(lights.data, m_lightData.data(), m_lightDataSize);
		m_lights.frame = m_frameSerial;
		m_lights.buffer = lights.buffer;
		m_lights.offset = lights.offset;
	}

	// Descriptors: Set 0 (per-frame dynamic UBOs) + Set 1 (persistently cached textures & samplers)

	ConstantsDescriptorKey constantsKey;
	constantsKey.vsConstants = m_vsConstants.buffer;
	constantsKey.psConstants = m_psConstants.buffer;
	constantsKey.lightConstants = m_lights.buffer;

	// Resolve both sets before updating the tracked state: if either lookup fails, nothing was bound for this draw
	// and the tracked state must keep describing what the command buffer actually holds

	bool constantsSetChanged = (!m_boundConstantsSet || !(constantsKey == m_boundConstantsKey));
	VkDescriptorSet constantsSet = m_boundConstantsSet;
	if(constantsSetChanged) {
		Frame & frame = m_frames[m_frameIndex];
		VkDescriptorSet set = VK_NULL_HANDLE;
		for(const FrameConstantsSet & cached : frame.constantsSets) {
			if(cached.key == constantsKey) {
				set = cached.set;
				break;
			}
		}
		if(!set) {
			set = allocateDescriptorSet(m_constantsSetLayout);
			if(!set) {
				return false;
			}

			VkDescriptorBufferInfo vsBuffer = { constantsKey.vsConstants, 0, vsAllocSize };
			VkDescriptorBufferInfo psBuffer = { constantsKey.psConstants, 0, sizeof(PSConstants) };
			VkDescriptorBufferInfo lightBuffer = { constantsKey.lightConstants, 0, sizeof(LightConstants) };

			VkWriteDescriptorSet writes[3];
			for(VkWriteDescriptorSet & write : writes) {
				write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
				write.dstSet = set;
				write.descriptorCount = 1;
				write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			}
			writes[0].dstBinding = VSConstantsBinding;
			writes[0].pBufferInfo = &vsBuffer;
			writes[1].dstBinding = PSConstantsBinding;
			writes[1].pBufferInfo = &psBuffer;
			writes[2].dstBinding = LightConstantsBinding;
			writes[2].pBufferInfo = &lightBuffer;
			vkUpdateDescriptorSets(m_device, uint32_t(std::size(writes)), writes, 0, nullptr);

			frame.constantsSets.push_back({ constantsKey, set });
		}
		constantsSet = set;
	}

	bool materialSetChanged = (!m_boundMaterialSet || !(materialKey == m_boundMaterialKey));
	VkDescriptorSet materialSet = m_boundMaterialSet;
	if(materialSetChanged) {
		materialSet = getMaterialDescriptorSet(materialKey);
		if(!materialSet) {
			return false;
		}
	}

	if(constantsSetChanged) {
		m_boundConstantsSet = constantsSet;
		m_boundConstantsKey = constantsKey;
	}
	if(materialSetChanged) {
		m_boundMaterialSet = materialSet;
		m_boundMaterialKey = materialKey;
	}

	// Dynamic offsets in the order of the Set 0 bindings
	if(stereo && !multiview) {
		// drawViews() binds Set 0 with each eye's VS constant offset; Set 1 is shared across both eyes
		m_boundConstantOffsets[0] = std::numeric_limits<uint32_t>::max();
		m_boundConstantOffsets[1] = uint32_t(m_psConstants.offset);
		m_boundConstantOffsets[2] = uint32_t(m_lights.offset);
		if(materialSetChanged) {
			// Bind Set 1 together with Set 0 (first eye's offsets) instead of alone: if Set 0 was last bound with an
			// incompatible layout (post-processing passes), drawViews() binding Set 0 after Set 1 would disturb Set 1.
			// Once Set 0 is bound with m_pipelineLayout, the per-eye Set 0 rebinds in drawViews() leave Set 1 intact.
			const VkDescriptorSet sets[2] = { m_boundConstantsSet, m_boundMaterialSet };
			const uint32_t offsets[3] = { m_stereoVSOffsets[0], m_boundConstantOffsets[1], m_boundConstantOffsets[2] };
			vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 2, sets,
			                        uint32_t(std::size(offsets)), offsets);
			m_boundConstantOffsets[0] = m_stereoVSOffsets[0];
		}
	} else {
		bool bindSet0 = constantsSetChanged || m_boundConstantOffsets[0] != uint32_t(m_vsConstants.offset)
		                || m_boundConstantOffsets[1] != uint32_t(m_psConstants.offset)
		                || m_boundConstantOffsets[2] != uint32_t(m_lights.offset);
		if(bindSet0) {
			m_boundConstantOffsets[0] = uint32_t(m_vsConstants.offset);
			m_boundConstantOffsets[1] = uint32_t(m_psConstants.offset);
			m_boundConstantOffsets[2] = uint32_t(m_lights.offset);
		}
		if(bindSet0 && materialSetChanged) {
			const VkDescriptorSet sets[2] = { m_boundConstantsSet, m_boundMaterialSet };
			vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 2, sets,
			                        uint32_t(std::size(m_boundConstantOffsets)), m_boundConstantOffsets);
		} else if(bindSet0) {
			vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1,
			                        &m_boundConstantsSet, uint32_t(std::size(m_boundConstantOffsets)),
			                        m_boundConstantOffsets);
		} else if(materialSetChanged) {
			vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 1, 1,
			                        &m_boundMaterialSet, 0, nullptr);
		}
	}

	return true;
}

void VulkanRenderer::setPixelLighting(bool enabled) {

	m_pixelLighting = enabled;

	if(!enabled) {
		setPixelLights(nullptr, 0);
	}

}

void VulkanRenderer::setPixelLights(const PixelLight * lights, size_t count) {

	if(m_lightData.size() != sizeof(LightConstants)) {
		return;
	}

	// Lights that only add highlights come last and are dropped first
	size_t diffuseCount = 0;
	while(diffuseCount < count && !lights[diffuseCount].specularOnly) {
		diffuseCount++;
	}
	if(diffuseCount > MaxPixelLights) {
		static bool warned = false;
		if(!warned) {
			LogWarning << "Too many lights for per-pixel lighting: " << diffuseCount << " > " << MaxPixelLights;
			warned = true;
		}
	}
	count = std::min(count, MaxPixelLights);
	diffuseCount = std::min(diffuseCount, count);

	LightConstants constants;
	constants.count[0] = s32(diffuseCount);
	constants.count[1] = 0; // No debug views
	constants.count[2] = s32(count);
	constants.count[3] = 0;
	for(size_t i = 0; i < count; i++) {
		const PixelLight & light = lights[i];
		float * a = constants.lights[i * 2];
		float * b = constants.lights[i * 2 + 1];
		a[0] = light.position.x;
		a[1] = light.position.y;
		a[2] = light.position.z;
		a[3] = light.fallEnd;
		b[0] = light.color.r * light.intensity;
		b[1] = light.color.g * light.intensity;
		b[2] = light.color.b * light.intensity;
		b[3] = 1.f / std::max(light.fallEnd - light.fallStart, 0.0001f);
	}
	size_t newSize = sizeof(LightConstants::count) + count * 2 * sizeof(LightConstants::lights[0]);
	if(newSize == m_lightDataSize && std::memcmp(m_lightData.data(), &constants, newSize) == 0) {
		return;
	}
	std::memcpy(m_lightData.data(), &constants, newSize);
	m_lightDataSize = newSize;

	// Copied again for the next draw, draws recorded before keep the old lights
	m_lights.frame = 0;

}

void VulkanRenderer::setNormalMaps(float strength) {

	bool wasEnabled = reliefMapsEnabled();
	m_normalMapStrength = glm::clamp(strength, 0.f, 1.f);
	updateReliefMaps(wasEnabled);

}

void VulkanRenderer::setParallaxMapping(float strength) {

	bool wasEnabled = reliefMapsEnabled();
	m_parallaxStrength = glm::clamp(strength, 0.f, 1.f);
	updateReliefMaps(wasEnabled);

}

void VulkanRenderer::setSpecular(float strength) {
	m_specularStrength = glm::clamp(strength, 0.f, 1.f);
}

void VulkanRenderer::updateReliefMaps(bool wasEnabled) {

	bool enabled = reliefMapsEnabled();
	if(enabled == wasEnabled) {
		return;
	}

	// Relief maps are generated lazily on first VertexWorld draw when enabled; free them immediately when disabled
	if(!enabled) {
		for(VulkanTexture & texture : m_textures) {
			texture.releaseReliefMap();
		}
	}

}

VkPipeline VulkanRenderer::getReliefPipeline() {

	if(m_reliefPipeline || !m_reliefPixelShader) {
		return m_reliefPipeline;
	}

	VkPipelineShaderStageCreateInfo stages[2] = {
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }
	};
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = m_blitVertexShader;
	stages[0].pName = "vsBlit";
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = m_reliefPixelShader;
	stages[1].pName = "psNormalMap";

	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo inputAssembly
		= { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewport = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rasterization
		= { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	rasterization.polygonMode = VK_POLYGON_MODE_FILL;
	rasterization.cullMode = VK_CULL_MODE_NONE;
	rasterization.lineWidth = 1.f;
	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	VkPipelineColorBlendAttachmentState blend = {};
	blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
	                       | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blend;
	const VkDynamicState dynamicStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynamic.dynamicStateCount = uint32_t(std::size(dynamicStates));
	dynamic.pDynamicStates = dynamicStates;

	const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
	VkPipelineRenderingCreateInfoKHR rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR };
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachmentFormats = &format;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	info.pNext = &rendering;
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
	info.layout = m_blitLayout.pipeline;

	if(vkCreateGraphicsPipelines(m_device, m_pipelineCache, 1, &info, nullptr, &m_reliefPipeline) != VK_SUCCESS) {
		LogError << "Failed to create the Vulkan relief map pipeline";
		m_reliefPipeline = VK_NULL_HANDLE;
		// Do not try again for every texture
		vkDestroyShaderModule(m_device, m_reliefPixelShader, nullptr);
		m_reliefPixelShader = VK_NULL_HANDLE;
	} else {
		m_pipelineCacheDirty = true;
	}

	return m_reliefPipeline;
}

void VulkanRenderer::createReliefMap(VkImage sourceImage, VkImageView sourceView, VkFormat sourceFormat,
                                     const VkComponentMapping & sourceComponents, uint32_t sourceLevels,
                                     const Vec2i & size, VkImage & image, VmaAllocation & allocation,
                                     VkImageView & view, Vec2i & reliefSize) {

	VkPipeline pipeline = getReliefPipeline();
	if(!pipeline || !sourceImage || !sourceView || sourceLevels <= 1 || size.x <= 0 || size.y <= 0) {
		return;
	}

	uint32_t width = uint32_t(size.x);
	uint32_t height = uint32_t(size.y);
	uint32_t mipShift = 0;
#ifdef __ANDROID__
	static constexpr uint32_t MaxReliefMapSize = 256;
	while((width > MaxReliefMapSize || height > MaxReliefMapSize) && mipShift + 1 < sourceLevels) {
		width = std::max(width >> 1, uint32_t(1));
		height = std::max(height >> 1, uint32_t(1));
		mipShift++;
	}
#endif
	uint32_t levels = vulkanMipLevels(width, height);

	VkImageView sampledSource = sourceView;
	VkImageView shiftedSource = VK_NULL_HANDLE;
	if(mipShift > 0) {
		VkImageViewCreateInfo srcViewInfo = {};
		srcViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		srcViewInfo.image = sourceImage;
		srcViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		srcViewInfo.format = sourceFormat;
		srcViewInfo.components = sourceComponents;
		srcViewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, mipShift, sourceLevels - mipShift, 0, 1 };
		if(vkCreateImageView(m_device, &srcViewInfo, nullptr, &shiftedSource) != VK_SUCCESS) {
			LogError << "Failed to create shifted source view for " << width << "x" << height << " Vulkan relief map";
			return;
		}
		sampledSource = shiftedSource;
	}

	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = VK_FORMAT_R8G8B8A8_UNORM;
	info.extent = { width, height, 1 };
	info.mipLevels = levels;
	info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
	             | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo create = {};
	create.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	if(vmaCreateImage(m_allocator, &info, &create, &image, &allocation, nullptr) != VK_SUCCESS) {
		LogError << "Failed to create " << width << "x" << height << " Vulkan relief map";
		if(shiftedSource) {
			vkDestroyImageView(m_device, shiftedSource, nullptr);
		}
		image = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
		return;
	}

	// All levels for sampling, the first one for rendering
	VkImageView target = VK_NULL_HANDLE;
	VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	viewInfo.image = image;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = info.format;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
	bool success = (vkCreateImageView(m_device, &viewInfo, nullptr, &view) == VK_SUCCESS);
	viewInfo.subresourceRange.levelCount = 1;
	success = success && (vkCreateImageView(m_device, &viewInfo, nullptr, &target) == VK_SUCCESS);

	VkDescriptorSet set = success ? allocateUploadDescriptorSet(m_blitLayout.set) : VK_NULL_HANDLE;
	if(!set) {
		LogError << "Failed to prepare the Vulkan relief map";
		if(shiftedSource) {
			vkDestroyImageView(m_device, shiftedSource, nullptr);
		}
		vkDestroyImageView(m_device, target, nullptr);
		vkDestroyImageView(m_device, view, nullptr);
		vmaDestroyImage(m_allocator, image, allocation);
		image = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
		view = VK_NULL_HANDLE;
		return;
	}

	VkDescriptorBufferInfo buffer = { m_fullRectConstants, 0, sizeof(BlitConstants) };
	VkDescriptorImageInfo source = { VK_NULL_HANDLE, sampledSource, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkDescriptorImageInfo sampler = {
		getSampler(TextureStage::WrapClamp, TextureStage::FilterNearest, TextureStage::FilterNearest, false, 0.f),
		VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED
	};
	VkWriteDescriptorSet writes[3];
	for(VkWriteDescriptorSet & write : writes) {
		write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		write.dstSet = set;
		write.descriptorCount = 1;
	}
	writes[0].dstBinding = BlitConstantsBinding;
	writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	writes[0].pBufferInfo = &buffer;
	writes[1].dstBinding = TextureBinding;
	writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	writes[1].pImageInfo = &source;
	writes[2].dstBinding = SamplerBinding;
	writes[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
	writes[2].pImageInfo = &sampler;
	vkUpdateDescriptorSets(m_device, uint32_t(std::size(writes)), writes, 0, nullptr);

	// After the upload of the texture and its mipmaps, see VulkanTexture::upload()
	VkCommandBuffer commands = beginUpload();

	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.srcAccessMask = 0;
	barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
	                     0, nullptr, 0, nullptr, 1, &barrier);

	VkRenderingAttachmentInfoKHR attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
	attachment.imageView = target;
	attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfoKHR rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
	rendering.renderArea = { { 0, 0 }, { width, height } };
	rendering.layerCount = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments = &attachment;
	m_cmdBeginRendering(commands, &rendering);

	vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	uint32_t offset = 0;
	vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_blitLayout.pipeline, 0, 1, &set, 1, &offset);
	VkViewport viewport = { 0.f, float(height), float(width), -float(height), 0.f, 1.f };
	vkCmdSetViewport(commands, 0, 1, &viewport);
	VkRect2D scissor = { { 0, 0 }, { width, height } };
	vkCmdSetScissor(commands, 0, 1, &scissor);
	vkCmdDraw(commands, 3, 1, 0, 0);

	m_cmdEndRendering(commands);

	recordVulkanMipmaps(commands, image, width, height, levels, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

	// The views for rendering are only used by the upload commands
	VkDevice device = m_device;
	m_upload.releases.push_back([device, target, shiftedSource]() {
		vkDestroyImageView(device, target, nullptr);
		if(shiftedSource) {
			vkDestroyImageView(device, shiftedSource, nullptr);
		}
	});

	reliefSize = Vec2i(s32(width), s32(height));

}
