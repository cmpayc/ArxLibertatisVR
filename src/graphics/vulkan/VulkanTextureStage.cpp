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

#include "graphics/vulkan/VulkanTextureStage.h"

#include <cstring>

#include "graphics/vulkan/VulkanRenderer.h"
#include "graphics/vulkan/VulkanTexture.h"

VulkanTextureStage::VulkanTextureStage(VulkanRenderer * renderer, unsigned stage)
	: TextureStage(stage)
	, m_renderer(renderer)
	, m_texture(nullptr)
	, m_colorOp(stage == 0 ? OpModulate : OpDisable)
	, m_alphaOp(stage == 0 ? OpSelectArg1 : OpDisable)
	, m_lodBias(0.f)
	, m_cachedSamplerKey(0)
	, m_cachedSampler(VK_NULL_HANDLE)
	, m_cachedSamplerGeneration(0)
{ }

VulkanTextureStage::~VulkanTextureStage() {
	resetTexture();
}

Texture * VulkanTextureStage::getTexture() const {
	return m_texture;
}

void VulkanTextureStage::setTexture(Texture * texture) {

	arx_assert(texture != nullptr);

	m_texture = static_cast<VulkanTexture *>(texture);
}

void VulkanTextureStage::resetTexture() {
	m_texture = nullptr;
}

void VulkanTextureStage::setColorOp(TextureOp op) {
	m_colorOp = op;
}

void VulkanTextureStage::setAlphaOp(TextureOp op) {
	m_alphaOp = op;
}

void VulkanTextureStage::setMipMapLODBias(float bias) {
	m_lodBias = (bias == 0.f) ? 0.f : bias;
}

VulkanTexture * VulkanTextureStage::getActiveTexture() const {

	// Like OpenGL, a stage without a valid texture passes through the previous color
	if(!isEnabled() || !m_texture || !m_texture->view()) {
		return nullptr;
	}

	return m_texture;
}

VkSampler VulkanTextureStage::getSampler(const VulkanTexture * texture) const {

	arx_assert(texture);

	// TODO: Fix callers and change this into an assert/error/warning (same as in the OpenGL backend)
	WrapMode wrapMode = texture->isNPOT() ? WrapClamp : getWrapMode();
	FilterMode minFilter = getMinFilter();
	FilterMode magFilter = getMagFilter();
	bool mipmaps = texture->hasMipmaps();

	uint32_t biasBits;
	std::memcpy(&biasBits, &m_lodBias, sizeof(biasBits));
	uint64_t key = uint64_t(wrapMode) | (uint64_t(minFilter) << 2) | (uint64_t(magFilter) << 3)
	               | (uint64_t(mipmaps) << 4) | (uint64_t(biasBits) << 32);

	uint64_t generation = m_renderer->samplerGeneration();
	if(m_cachedSampler && m_cachedSamplerGeneration == generation && m_cachedSamplerKey == key) {
		return m_cachedSampler;
	}

	m_cachedSampler = m_renderer->getSampler(wrapMode, minFilter, magFilter, mipmaps, m_lodBias);
	m_cachedSamplerKey = key;
	m_cachedSamplerGeneration = generation;
	return m_cachedSampler;
}
