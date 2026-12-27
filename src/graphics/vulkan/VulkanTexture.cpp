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

#include "graphics/vulkan/VulkanTexture.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "graphics/Math.h"
#include "graphics/vulkan/VulkanRenderer.h"
#include "io/log/Logger.h"
#include "io/resource/PakReader.h"

VulkanTexture::VulkanTexture(VulkanRenderer * renderer)
	: m_renderer(renderer)
	, m_texture(VK_NULL_HANDLE)
	, m_allocation(VK_NULL_HANDLE)
	, m_view(VK_NULL_HANDLE)
	, m_textureFormat(VK_FORMAT_UNDEFINED)
	, m_textureComponents{}
	, m_textureSize(0)
	, m_textureLevels(0)
	, m_relief(VK_NULL_HANDLE)
	, m_reliefAllocation(VK_NULL_HANDLE)
	, m_reliefView(VK_NULL_HANDLE)
	, m_reliefSizeLog2(0.f)
	, m_reliefFailed(false)
	, m_isNPOT(false)
{ }

VulkanTexture::~VulkanTexture() {
	destroy();
}

bool VulkanTexture::create() {

	// Vulkan supports non-power-of-two textures with mipmaps and wrapping
	m_storedSize = getSize();

	Vec2i nextPowerOfTwo(GetNextPowerOf2(unsigned(getSize().x)), GetNextPowerOf2(unsigned(getSize().y)));
	m_isNPOT = (getSize() != nextPowerOfTwo);

	m_material = guessTextureMaterial(getFileName().string());
	m_hasSurfaceEffects = (m_material.glow > 0.f || m_material.crystal > 0.f || m_material.ice > 0.f);

	return true;
}

struct TextureFormatInfo {
	VkFormat format;
	VkComponentMapping components;
	VkDeviceSize bytesPerPixel;
};

static TextureFormatInfo selectTextureFormat(Image::Format format, bool intensity) {

	switch(format) {

		case Image::Format_L8: {
			return {
				VK_FORMAT_R8_UNORM,
				{
					VK_COMPONENT_SWIZZLE_R,
					VK_COMPONENT_SWIZZLE_R,
					VK_COMPONENT_SWIZZLE_R,
					intensity ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_ONE
				},
				1
			};
		}

		case Image::Format_A8: {
			return {
				VK_FORMAT_R8_UNORM,
				{
					VK_COMPONENT_SWIZZLE_ZERO,
					VK_COMPONENT_SWIZZLE_ZERO,
					VK_COMPONENT_SWIZZLE_ZERO,
					VK_COMPONENT_SWIZZLE_R
				},
				1
			};
		}

		case Image::Format_L8A8: {
			return {
				VK_FORMAT_R8G8_UNORM,
				{
					VK_COMPONENT_SWIZZLE_R,
					VK_COMPONENT_SWIZZLE_R,
					VK_COMPONENT_SWIZZLE_R,
					VK_COMPONENT_SWIZZLE_G
				},
				2
			};
		}

		default: {
			return {
				VK_FORMAT_R8G8B8A8_UNORM,
				{
					VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY
				},
				4
			};
		}

	}

}

/*!
 * Copy or expand an image into the staging buffer format selected by selectTextureFormat().
 */
static void convertTextureData(const Image & image, u8 * out) {

	size_t pixels = image.getWidth() * image.getHeight();

	const u8 * in = image.getData();
	u8 * o = out;

	switch(image.getFormat()) {

		case Image::Format_L8:
		case Image::Format_A8: {
			std::memcpy(o, in, pixels);
			break;
		}

		case Image::Format_L8A8: {
			std::memcpy(o, in, pixels * 2);
			break;
		}

		case Image::Format_R8G8B8: {
			for(size_t i = 0; i < pixels; i++, o += 4, in += 3) {
				o[0] = in[0];
				o[1] = in[1];
				o[2] = in[2];
				o[3] = 255;
			}
			break;
		}

		case Image::Format_B8G8R8: {
			for(size_t i = 0; i < pixels; i++, o += 4, in += 3) {
				o[0] = in[2];
				o[1] = in[1];
				o[2] = in[0];
				o[3] = 255;
			}
			break;
		}

		case Image::Format_R8G8B8A8: {
			std::copy(in, in + pixels * 4, o);
			break;
		}

		case Image::Format_B8G8R8A8: {
			for(size_t i = 0; i < pixels; i++, o += 4, in += 4) {
				o[0] = in[2];
				o[1] = in[1];
				o[2] = in[0];
				o[3] = in[3];
			}
			break;
		}

		default: {
			arx_assert_msg(false, "Unsupported image format: %ld", long(image.getFormat()));
			std::fill(out, out + pixels * 4, u8(255));
		}

	}

}

static void imageBarrier(VkCommandBuffer commands, VkImage image, uint32_t level, uint32_t levelCount,
                         VkImageLayout oldLayout, VkImageLayout newLayout,
                         VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                         VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {

	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.srcAccessMask = srcAccess;
	barrier.dstAccessMask = dstAccess;
	barrier.oldLayout = oldLayout;
	barrier.newLayout = newLayout;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, level, levelCount, 0, 1 };

	vkCmdPipelineBarrier(commands, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);

}

void VulkanTexture::upload() {

	Vec2i size = getSize();
	if(!m_renderer || size.x <= 0 || size.y <= 0 || !m_image.isValid()) {
		return;
	}

	// Draws recorded before this upload may still use the previous image
	releaseImage();

	uint32_t width = uint32_t(size.x);
	uint32_t height = uint32_t(size.y);
	uint32_t levels = hasMipmaps() ? vulkanMipLevels(width, height) : 1;
	TextureFormatInfo formatInfo = selectTextureFormat(m_image.getFormat(), isIntensity());

	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = formatInfo.format;
	info.extent = { width, height, 1 };
	info.mipLevels = levels;
	info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
	             | (levels > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo allocation = {};
	allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

	VkResult result = vmaCreateImage(m_renderer->allocator(), &info, &allocation, &m_texture, &m_allocation, nullptr);
	if(result != VK_SUCCESS) {
		LogError << "Failed to create " << size.x << "x" << size.y << " Vulkan texture " << getFileName();
		m_texture = VK_NULL_HANDLE;
		m_allocation = VK_NULL_HANDLE;
		return;
	}

	VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	view.image = m_texture;
	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view.format = info.format;
	view.components = formatInfo.components;
	view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
	if(vkCreateImageView(m_renderer->device(), &view, nullptr, &m_view) != VK_SUCCESS) {
		LogError << "Failed to create Vulkan texture view for " << getFileName();
		m_view = VK_NULL_HANDLE;
		releaseImage();
		return;
	}

	VkDeviceSize bytes = VkDeviceSize(width) * height * formatInfo.bytesPerPixel;
	VkBuffer staging = VK_NULL_HANDLE;
	void * data = m_renderer->createStagingBuffer(bytes, staging);
	if(!data) {
		releaseImage();
		return;
	}
	convertTextureData(m_image, static_cast<u8 *>(data));

	VkCommandBuffer commands = m_renderer->beginUpload();

	imageBarrier(commands, m_texture, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

	VkBufferImageCopy copy = {};
	copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	copy.imageExtent = { width, height, 1 };
	vkCmdCopyBufferToImage(commands, staging, m_texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

	recordVulkanMipmaps(commands, m_texture, width, height, levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

	m_textureFormat = info.format;
	m_textureComponents = formatInfo.components;
	m_textureSize = size;
	m_textureLevels = levels;

}

namespace {

struct ASTCFormatInfo {
	VkFormat format;
	uint32_t blockWidth;
	uint32_t blockHeight;
};

bool mapGLASTCFormat(uint32_t glInternalFormat, ASTCFormatInfo & out) {
	switch(glInternalFormat) {
		case 0x93B0: out = { VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4, 4 }; return true;
		case 0x93B1: out = { VK_FORMAT_ASTC_5x4_UNORM_BLOCK, 5, 4 }; return true;
		case 0x93B2: out = { VK_FORMAT_ASTC_5x5_UNORM_BLOCK, 5, 5 }; return true;
		case 0x93B3: out = { VK_FORMAT_ASTC_6x5_UNORM_BLOCK, 6, 5 }; return true;
		case 0x93B4: out = { VK_FORMAT_ASTC_6x6_UNORM_BLOCK, 6, 6 }; return true;
		case 0x93B5: out = { VK_FORMAT_ASTC_8x5_UNORM_BLOCK, 8, 5 }; return true;
		case 0x93B6: out = { VK_FORMAT_ASTC_8x6_UNORM_BLOCK, 8, 6 }; return true;
		case 0x93B7: out = { VK_FORMAT_ASTC_8x8_UNORM_BLOCK, 8, 8 }; return true;
		case 0x93B8: out = { VK_FORMAT_ASTC_10x5_UNORM_BLOCK, 10, 5 }; return true;
		case 0x93B9: out = { VK_FORMAT_ASTC_10x6_UNORM_BLOCK, 10, 6 }; return true;
		case 0x93BA: out = { VK_FORMAT_ASTC_10x8_UNORM_BLOCK, 10, 8 }; return true;
		case 0x93BB: out = { VK_FORMAT_ASTC_10x10_UNORM_BLOCK, 10, 10 }; return true;
		case 0x93BC: out = { VK_FORMAT_ASTC_12x10_UNORM_BLOCK, 12, 10 }; return true;
		case 0x93BD: out = { VK_FORMAT_ASTC_12x12_UNORM_BLOCK, 12, 12 }; return true;
		default: return false;
	}
}

uint32_t readU32LE(const char * ptr) {
	uint32_t value = 0;
	std::memcpy(&value, ptr, sizeof(value));
	return value;
}

struct KtxMipSlice {
	size_t srcOffset;
	VkDeviceSize dstOffset;
	uint32_t size;
	uint32_t width;
	uint32_t height;
};

struct ParsedKtxAstc {
	std::string buffer;
	VkFormat format = VK_FORMAT_UNDEFINED;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t levels = 0;
	bool hasAlpha = false;
	VkDeviceSize totalBytes = 0;
	std::vector<KtxMipSlice> slices;
	std::string albedoId; //!< See KtxAlbedoIdKey, empty if the file has none
};

/*!
 * Key of the KTX metadata entry that scripts/optimize-quest3-textures.py writes with the same value into a texture and
 * the relief map baked from it, to recognize relief maps that belong to another version of the texture
 */
constexpr std::string_view KtxAlbedoIdKey = "ArxAlbedoId";

//! Find a string in the key-value data of a KTX file: 32-bit size, key, NUL, value (with NUL), padding to 4 bytes
std::string_view findKtxValue(std::string_view data, std::string_view key) {

	while(data.size() >= 4) {
		size_t size = readU32LE(data.data());
		data.remove_prefix(4);
		if(size > data.size()) {
			break;
		}
		std::string_view entry = data.substr(0, size);
		size_t separator = entry.find('\0');
		if(separator != std::string_view::npos && entry.substr(0, separator) == key) {
			std::string_view value = entry.substr(separator + 1);
			return value.substr(0, value.find('\0'));
		}
		data.remove_prefix(std::min(size + ((4 - (size & 3u)) & 3u), data.size()));
	}

	return {};
}

bool parseKtx1Astc(const res::path & filename, uint32_t maxDim, bool wantMipmaps, ParsedKtxAstc & out) {

	out.buffer = g_resources->read(filename);
	if(out.buffer.size() < 64) {
		LogError << "Invalid KTX texture (too small): " << filename;
		return false;
	}

	static constexpr u8 KtxIdentifier[12] = {
		0xAB, 0x4B, 0x54, 0x58, 0x20, 0x31, 0x31, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A
	};
	if(std::memcmp(out.buffer.data(), KtxIdentifier, sizeof(KtxIdentifier)) != 0) {
		LogError << "Invalid KTX magic header: " << filename;
		return false;
	}

	const char * hdr = out.buffer.data() + 12;
	uint32_t endianness            = readU32LE(hdr + 0);
	uint32_t glType                = readU32LE(hdr + 4);
	uint32_t glFormat              = readU32LE(hdr + 12);
	uint32_t glInternalFormat      = readU32LE(hdr + 16);
	uint32_t glBaseInternalFormat  = readU32LE(hdr + 20);
	uint32_t pixelWidth            = readU32LE(hdr + 24);
	uint32_t pixelHeight           = readU32LE(hdr + 28);
	uint32_t pixelDepth            = readU32LE(hdr + 32);
	uint32_t numberOfArrayElements = readU32LE(hdr + 36);
	uint32_t numberOfFaces         = readU32LE(hdr + 40);
	uint32_t numberOfMipmapLevels  = readU32LE(hdr + 44);
	uint32_t bytesOfKeyValueData   = readU32LE(hdr + 48);

	if(endianness != 0x04030201u || glType != 0 || glFormat != 0
	   || (glBaseInternalFormat != 0x1907u && glBaseInternalFormat != 0x1908u)
	   || pixelWidth == 0 || pixelHeight == 0 || pixelDepth != 0
	   || numberOfArrayElements != 0 || numberOfFaces != 1) {
		LogError << "Unsupported KTX header fields in " << filename;
		return false;
	}

	if(maxDim == 0 || maxDim > uint32_t(std::numeric_limits<s32>::max())) {
		maxDim = uint32_t(std::numeric_limits<s32>::max());
	}
	if(pixelWidth > maxDim || pixelHeight > maxDim) {
		LogError << "KTX texture dimensions " << pixelWidth << "x" << pixelHeight
		         << " exceed device limit " << maxDim << " in " << filename;
		return false;
	}

	ASTCFormatInfo astc = {};
	if(!mapGLASTCFormat(glInternalFormat, astc)) {
		LogError << "Unsupported KTX ASTC format 0x" << std::hex << glInternalFormat << std::dec << " in " << filename;
		return false;
	}

	if(size_t(bytesOfKeyValueData) > out.buffer.size() - 64) {
		LogError << "Truncated KTX key-value data in " << filename;
		return false;
	}
	out.albedoId = findKtxValue(std::string_view(out.buffer).substr(64, bytesOfKeyValueData), KtxAlbedoIdKey);
	size_t offset = 64 + size_t(bytesOfKeyValueData);

	uint32_t fileLevels = std::max(numberOfMipmapLevels, uint32_t(1));
	uint32_t maxLevels = vulkanMipLevels(pixelWidth, pixelHeight);
	uint32_t levels = wantMipmaps ? std::min(fileLevels, maxLevels) : 1;

	out.slices.clear();
	out.slices.reserve(levels);
	VkDeviceSize totalBytes = 0;

	for(uint32_t level = 0; level < levels; level++) {
		if(out.buffer.size() - offset < 4) {
			LogError << "Truncated KTX mip header in " << filename;
			return false;
		}
		uint32_t imageSize = readU32LE(out.buffer.data() + offset);
		offset += 4;

		uint32_t mipWidth = std::max(pixelWidth >> level, uint32_t(1));
		uint32_t mipHeight = std::max(pixelHeight >> level, uint32_t(1));
		uint32_t blocksX = uint32_t((uint64_t(mipWidth) + astc.blockWidth - 1) / astc.blockWidth);
		uint32_t blocksY = uint32_t((uint64_t(mipHeight) + astc.blockHeight - 1) / astc.blockHeight);
		uint64_t expectedBytes = uint64_t(blocksX) * blocksY * 16u;

		if(imageSize != expectedBytes || size_t(imageSize) > out.buffer.size() - offset) {
			LogError << "Invalid KTX mip " << level << " size in " << filename;
			return false;
		}

		out.slices.push_back({ offset, totalBytes, imageSize, mipWidth, mipHeight });
		totalBytes += imageSize;
		offset += size_t(imageSize);
		size_t pad = (4 - (imageSize & 3u)) & 3u;
		if(pad > out.buffer.size() - offset) {
			offset = out.buffer.size();
		} else {
			offset += pad;
		}
	}

	out.format = astc.format;
	out.width = pixelWidth;
	out.height = pixelHeight;
	out.levels = levels;
	out.hasAlpha = (glBaseInternalFormat == 0x1908u); // GL_RGBA vs GL_RGB
	out.totalBytes = totalBytes;
	return true;
}

bool uploadKtx1Astc(VulkanRenderer * renderer, const res::path & filename, const ParsedKtxAstc & ktx,
                    VkImage & outImage, VmaAllocation & outAllocation, VkImageView & outView,
                    VkComponentMapping & outComponents) {

	VkImageCreateInfo info = {};
	info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = ktx.format;
	info.extent = { ktx.width, ktx.height, 1 };
	info.mipLevels = ktx.levels;
	info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo allocationInfo = {};
	allocationInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

	VkImage image = VK_NULL_HANDLE;
	VmaAllocation allocation = VK_NULL_HANDLE;
	if(vmaCreateImage(renderer->allocator(), &info, &allocationInfo, &image, &allocation, nullptr) != VK_SUCCESS) {
		LogError << "Failed to create " << ktx.width << "x" << ktx.height << " ASTC Vulkan texture " << filename;
		return false;
	}

	VkComponentMapping components = ktx.hasAlpha
		? VkComponentMapping{ VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
		                      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY }
		: VkComponentMapping{ VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
		                      VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE };

	VkImageViewCreateInfo viewInfo = {};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.image = image;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = ktx.format;
	viewInfo.components = components;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, ktx.levels, 0, 1 };
	VkImageView view = VK_NULL_HANDLE;
	if(vkCreateImageView(renderer->device(), &viewInfo, nullptr, &view) != VK_SUCCESS) {
		LogError << "Failed to create ASTC Vulkan texture view for " << filename;
		vmaDestroyImage(renderer->allocator(), image, allocation);
		return false;
	}

	VkBuffer staging = VK_NULL_HANDLE;
	void * data = renderer->createStagingBuffer(ktx.totalBytes, staging);
	if(!data) {
		vkDestroyImageView(renderer->device(), view, nullptr);
		vmaDestroyImage(renderer->allocator(), image, allocation);
		return false;
	}

	std::vector<VkBufferImageCopy> regions;
	regions.reserve(ktx.levels);
	u8 * dstBase = static_cast<u8 *>(data);
	for(uint32_t level = 0; level < ktx.levels; level++) {
		const KtxMipSlice & slice = ktx.slices[level];
		std::memcpy(dstBase + slice.dstOffset, ktx.buffer.data() + slice.srcOffset, slice.size);

		VkBufferImageCopy copy = {};
		copy.bufferOffset = slice.dstOffset;
		copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
		copy.imageExtent = { slice.width, slice.height, 1 };
		regions.push_back(copy);
	}

	VkCommandBuffer commands = renderer->beginUpload();

	imageBarrier(commands, image, 0, ktx.levels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

	vkCmdCopyBufferToImage(commands, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                       uint32_t(regions.size()), regions.data());

	imageBarrier(commands, image, 0, ktx.levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
	             VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

	outImage = image;
	outAllocation = allocation;
	outView = view;
	outComponents = components;
	return true;
}

} // anonymous namespace

bool VulkanTexture::loadCompressed(const res::path & filename) {

	if(!m_renderer || !m_renderer->supportsASTC()) {
		return false;
	}

	ParsedKtxAstc ktx;
	if(!parseKtx1Astc(filename, m_renderer->maxImageDimension2D(), hasMipmaps(), ktx)) {
		return false;
	}

	m_format = ktx.hasAlpha ? Image::Format_R8G8B8A8 : Image::Format_R8G8B8;
	m_size = Vec2i(s32(ktx.width), s32(ktx.height));

	if(!create()) {
		return false;
	}

	releaseImage();

	VkComponentMapping components = {};
	if(!uploadKtx1Astc(m_renderer, filename, ktx, m_texture, m_allocation, m_view, components)) {
		return false;
	}

	m_textureFormat = ktx.format;
	m_textureComponents = components;
	m_textureSize = m_size;
	m_textureLevels = ktx.levels;
	m_albedoId = ktx.albedoId;

	static bool loggedFirstASTC = false;
	if(!loggedFirstASTC) {
		loggedFirstASTC = true;
		LogInfo << "Vulkan: loaded ASTC .ktx texture " << filename << " (" << ktx.width << "x" << ktx.height
		        << ", " << ktx.levels << " mips, " << (ktx.hasAlpha ? "RGBA" : "RGB") << ")";
	}

	return true;

}

bool VulkanTexture::loadCompressedRelief(const res::path & filename) {

	if(!m_renderer || !m_renderer->supportsASTC()) {
		return false;
	}

	auto logMismatch = [&]() {
		// A texture pack can replace the texture but not the relief map of another pack
		static bool loggedFirstMismatch = false;
		if(!loggedFirstMismatch) {
			loggedFirstMismatch = true;
			LogWarning << "Pre-baked ASTC relief map " << filename << " was made for another version of "
			           << getFileName() << ", falling back to GPU generation (only logged once)";
		}
	};

	if(m_albedoId.empty()) {
		logMismatch();
		return false;
	}

	ParsedKtxAstc ktx;
	if(!parseKtx1Astc(filename, m_renderer->maxImageDimension2D(), true, ktx)) {
		LogWarning << "Failed to load pre-baked ASTC relief map " << filename << ", falling back to GPU generation";
		return false;
	}

	if(ktx.albedoId.empty() || ktx.albedoId != m_albedoId) {
		logMismatch();
		return false;
	}

	VkComponentMapping components = {};
	if(!uploadKtx1Astc(m_renderer, filename, ktx, m_relief, m_reliefAllocation, m_reliefView, components)) {
		LogWarning << "Failed to load pre-baked ASTC relief map " << filename << ", falling back to GPU generation";
		return false;
	}

	m_reliefSizeLog2 = std::log2(float(std::max(ktx.width, ktx.height)));

	static bool loggedFirstReliefASTC = false;
	if(!loggedFirstReliefASTC) {
		loggedFirstReliefASTC = true;
		LogInfo << "Vulkan: loaded pre-baked ASTC .ktx relief map " << filename << " (" << ktx.width << "x"
		        << ktx.height << ", " << ktx.levels << " mips)";
	}

	return true;

}

void VulkanTexture::updateReliefMap() {

	// Only textures for the 3D scene have mipmaps; generated lazily on first VertexWorld draw
	if(m_reliefView || m_reliefFailed || !m_view || m_textureLevels <= 1
	   || !m_renderer || !m_renderer->reliefMapsEnabled()) {
		return;
	}

	// Relief maps are only baked for .ktx textures, one next to an uncompressed texture was made for another one
	if(getFileName().ext() == ".ktx") {
		res::path reliefPath = getFileName();
		// Not set_ext(), which only allows a single dot
		reliefPath.remove_ext().append(".relief.ktx");
		if(g_resources->getFile(reliefPath) != nullptr && loadCompressedRelief(reliefPath)) {
			return;
		}
	}

	Vec2i reliefSize(1);
	m_renderer->createReliefMap(m_texture, m_view, m_textureFormat, m_textureComponents, m_textureLevels,
	                            m_textureSize, m_relief, m_reliefAllocation, m_reliefView, reliefSize);
	if(!m_reliefView) {
		m_reliefFailed = true;
		return;
	}
	m_reliefSizeLog2 = std::log2(float(std::max(reliefSize.x, reliefSize.y)));

}

void VulkanTexture::releaseReliefMap() {

	m_reliefFailed = false;

	if(!m_relief || !m_renderer) {
		return;
	}

	if(m_reliefView) {
		m_renderer->invalidateMaterialDescriptors(m_reliefView);
	}

	VkDevice device = m_renderer->device();
	VmaAllocator allocator = m_renderer->allocator();
	VkImage image = m_relief;
	VmaAllocation allocation = m_reliefAllocation;
	VkImageView view = m_reliefView;
	m_renderer->deferRelease([device, allocator, image, allocation, view]() {
		if(view) {
			vkDestroyImageView(device, view, nullptr);
		}
		vmaDestroyImage(allocator, image, allocation);
	});

	m_relief = VK_NULL_HANDLE;
	m_reliefAllocation = VK_NULL_HANDLE;
	m_reliefView = VK_NULL_HANDLE;
	m_reliefSizeLog2 = 0.f;

}

uint32_t vulkanMipLevels(uint32_t width, uint32_t height) {
	uint32_t levels = 1;
	while((std::max(width, height) >> levels) != 0) {
		levels++;
	}
	return levels;
}

void recordVulkanMipmaps(VkCommandBuffer commands, VkImage image, uint32_t width, uint32_t height, uint32_t levels,
                         VkImageLayout firstLayout, VkPipelineStageFlags firstStage, VkAccessFlags firstAccess) {

	if(levels <= 1) {
		imageBarrier(commands, image, 0, 1, firstLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, firstStage,
		             firstAccess, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
		return;
	}

	// After earlier barriers of the caller for all levels, if the image was used before
	imageBarrier(commands, image, 1, levels - 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

	// Box-filtered mipmaps like glGenerateMipmap and Direct3D 11 GenerateMips
	int32_t levelWidth = int32_t(width);
	int32_t levelHeight = int32_t(height);
	for(uint32_t level = 1; level < levels; level++) {

		if(level == 1) {
			imageBarrier(commands, image, 0, 1, firstLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, firstStage,
			             firstAccess, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		} else {
			imageBarrier(commands, image, level - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
			             VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		}

		int32_t nextWidth = std::max(levelWidth / 2, 1);
		int32_t nextHeight = std::max(levelHeight / 2, 1);

		VkImageBlit blit = {};
		blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 };
		blit.srcOffsets[1] = { levelWidth, levelHeight, 1 };
		blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
		blit.dstOffsets[1] = { nextWidth, nextHeight, 1 };
		vkCmdBlitImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		               1, &blit, VK_FILTER_LINEAR);

		levelWidth = nextWidth;
		levelHeight = nextHeight;
	}

	imageBarrier(commands, image, 0, levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
	             VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	imageBarrier(commands, image, levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
	             VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

}

void VulkanTexture::releaseImage() {

	releaseReliefMap();
	m_albedoId.clear();

	if(!m_texture || !m_renderer) {
		return;
	}

	if(m_view) {
		m_renderer->invalidateMaterialDescriptors(m_view);
	}

	VkDevice device = m_renderer->device();
	VmaAllocator allocator = m_renderer->allocator();
	VkImage image = m_texture;
	VmaAllocation allocation = m_allocation;
	VkImageView view = m_view;
	m_renderer->deferRelease([device, allocator, image, allocation, view]() {
		if(view) {
			vkDestroyImageView(device, view, nullptr);
		}
		vmaDestroyImage(allocator, image, allocation);
	});

	m_texture = VK_NULL_HANDLE;
	m_allocation = VK_NULL_HANDLE;
	m_view = VK_NULL_HANDLE;
	m_textureFormat = VK_FORMAT_UNDEFINED;
	m_textureLevels = 0;

}

void VulkanTexture::destroy() {

	releaseImage();

	if(m_renderer) {
		m_renderer->onTextureDestroyed(this);
	}

}
