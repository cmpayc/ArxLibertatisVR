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
//       Sébastien Scieux (JPEG & PNG)
//
// Copyright (c) 1999 ARKANE Studios SA. All rights reserved

#include "graphics/data/TextureContainer.h"

#include <stddef.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "graphics/Renderer.h"
#include "graphics/texture/Texture.h"

#include "io/resource/ResourcePath.h"
#include "io/resource/PakReader.h"
#include "io/log/Logger.h"
#include "io/fs/FilePath.h"
#include "io/fs/Filesystem.h"

#include "platform/Platform.h"

#include "scene/Object.h"

long GLOBAL_EERIETEXTUREFLAG_LOADSCENE_RELEASE = 0;

/*-----------------------------------------------------------------------------*/
// Local list of textures
//-----------------------------------------------------------------------------

static TextureContainer * g_ptcTextureList = nullptr;

TextureContainer * GetTextureList() {
	return g_ptcTextureList;
}

TextureContainer::TextureContainer(res::path strName, TCFlags flags)
	: TextureHalo(nullptr)
	, m_texName(std::move(strName))
	, m_size(0)
	, m_dwFlags(flags)
	, userflags(0)
	, m_pTexture(nullptr)
	, uv(0.f)
	, hd(0.f)
	, m_pNext(nullptr)
	, systemflags(0)
{
	
	arx_assert_msg(!strName.has_ext("bmp") && !strName.has_ext("tga"),
	               "bad texture name: \"%s\"", strName.string().c_str());
	
	// Add the texture to the head of the global texture list
	if(!(flags & NoInsert)) {
		m_pNext = g_ptcTextureList;
		g_ptcTextureList = this;
	}
	
}

TextureContainer::~TextureContainer() {
	
	delete m_pTexture;
	delete TextureHalo;
		
	// Remove the texture container from the global list
	if(g_ptcTextureList == this) {
		g_ptcTextureList = m_pNext;
	} else {
		for(TextureContainer * ptc = g_ptcTextureList; ptc; ptc = ptc->m_pNext) {
			if(ptc->m_pNext == this) {
				ptc->m_pNext = m_pNext;
			}
		}
	}
	
}

bool TextureContainer::LoadFile(const res::path & strPathname) {
	
	res::path ktxPath;
	bool hasKtx = false;
	if(!(m_dwFlags & Intensity) && GRenderer->supportsASTC()) {
		ktxPath = strPathname;
		ktxPath.append(".ktx");
		hasKtx = g_resources->getFile(ktxPath) != nullptr;
	}

	auto findUncompressedPath = [&strPathname](res::path & outPath) {
		outPath = strPathname;
		bool found = g_resources->getFile(outPath.append(".png")) != nullptr;
		found = found || g_resources->getFile(outPath.set_ext("jpg"));
		found = found || g_resources->getFile(outPath.set_ext("jpeg"));
		found = found || g_resources->getFile(outPath.set_ext("bmp"));
		found = found || g_resources->getFile(outPath.set_ext("tga"));
		return found;
	};

	res::path tempPath;
	bool foundFallback = false;
	if(!hasKtx) {
		foundFallback = findUncompressedPath(tempPath);
		if(!foundFallback) {
			LogError << strPathname << " not found";
			return false;
		}
	}
	
	delete m_pTexture, m_pTexture = nullptr;
	m_pTexture = GRenderer->createTexture();
	if(!m_pTexture) {
		return false;
	}
	
	Texture::TextureFlags baseFlags = 0;
	
	if(!(m_dwFlags & NoMipmap)) {
		baseFlags |= Texture::HasMipmaps;
	}
	
	if(m_dwFlags & Intensity) {
		baseFlags |= Texture::Intensity;
	}

	bool loaded = false;
	if(hasKtx) {
		if(m_pTexture->create(ktxPath, baseFlags)) {
			loaded = true;
		} else {
			LogWarning << "Failed to load compressed texture " << ktxPath << ", falling back to uncompressed";
			foundFallback = findUncompressedPath(tempPath);
		}
	}

	if(!loaded) {
		if(!foundFallback) {
			LogError << strPathname << " not found";
			return false;
		}

		Texture::TextureFlags flags = baseFlags;
		if(!(m_dwFlags & NoColorKey) && tempPath.ext() == ".bmp") {
			flags |= Texture::ApplyColorKey;
		}

		if(!m_pTexture->create(tempPath, flags)) {
			LogError << "Error creating texture " << tempPath;
			return false;
		}
	}
	
	m_size = m_pTexture->getSize();
	
	Vec2f storedSize = Vec2f(m_pTexture->getStoredSize());
	uv = Vec2f(m_size) / storedSize;
	hd = Vec2f(.5f, .5f) / storedSize;
	
	return true;
}

TextureContainer * TextureContainer::Load(const res::path & name, TCFlags flags) {
	
	// Check first to see if the texture is already loaded
	TextureContainer * newTexture = Find(name);
	if(newTexture) {
		// TODO don't we need to check the texture's systemflags?
		return newTexture;
	}
	
	// Allocate and add the texture to the linked list of textures;
	newTexture = new TextureContainer(name, flags);
	if(!newTexture) {
		return nullptr;
	}
	
	newTexture->systemflags = flags;
	
	if(GLOBAL_EERIETEXTUREFLAG_LOADSCENE_RELEASE == -1) {
		newTexture->systemflags &= ~Level;
	}
	
	// Create a bitmap and load the texture file into it,
	if(!newTexture->LoadFile(name)) {
		delete newTexture;
		return nullptr;
	}
	
	MakeUserFlag(newTexture);
	
	return newTexture;
}

TextureContainer * TextureContainer::LoadUI(const res::path & strName, TCFlags flags) {
	return Load(strName, flags | TextureContainer::NoMipmap);
}

bool TextureContainer::CreateHalo() {
	
	Image srcImage;
	res::path srcPath = m_pTexture->getFileName();
	if(srcPath.ext() == ".ktx") {
		bool loaded = false;
		for(const char * ext : { "png", "jpg", "jpeg", "bmp", "tga" }) {
			if(g_resources->getFile(srcPath.set_ext(ext)) && srcImage.load(srcPath)) {
				loaded = true;
				break;
			}
		}
		if(!loaded) {
			return false;
		}
	} else if(!srcImage.load(srcPath)) {
		return false;
	}
	
	// Allocate and add the texture to the linked list of textures;
	res::path haloName = m_texName.string();
	haloName.append("_halo");
	TextureHalo = new TextureContainer(haloName, NoMipmap | NoColorKey);
	
	TextureHalo->m_pTexture = GRenderer->createTexture();
	
	Image im;
	
	size_t targetWidth = size_t(m_size.x);
	size_t targetHeight = size_t(m_size.y);
	size_t width = targetWidth + HALO_RADIUS * 2;
	size_t height = targetHeight + HALO_RADIUS * 2;
	im.create(width, height, srcImage.getFormat());
	
	// Center the image, offset by radius to contain the edges of the blur
	im.clear();
	if(srcImage.getWidth() == targetWidth && srcImage.getHeight() == targetHeight) {
		im.copy(srcImage, HALO_RADIUS, HALO_RADIUS);
	} else if(srcImage.getWidth() > 0 && srcImage.getHeight() > 0) {
		// Resample fallback image when its dimensions differ from the loaded .ktx texture
		size_t bpp = srcImage.getNumChannels();
		const u8 * srcData = srcImage.getData();
		u8 * dstData = im.getData();
		for(size_t y = 0; y < targetHeight; y++) {
			size_t sy = y * srcImage.getHeight() / targetHeight;
			const u8 * srcRow = srcData + sy * srcImage.getWidth() * bpp;
			u8 * dstRow = dstData + ((y + HALO_RADIUS) * width + HALO_RADIUS) * bpp;
			for(size_t x = 0; x < targetWidth; x++) {
				size_t sx = x * srcImage.getWidth() / targetWidth;
				std::memcpy(dstRow + x * bpp, srcRow + sx * bpp, bpp);
			}
		}
	}
	
	// Convert image to grayscale, and turn it to black & white
	im.toGrayscale(Image::Format_L8);
	im.applyThreshold(0, ~0);

	// Blur the image
	im.blur(HALO_RADIUS);

	// Increase the gamma of the blur outline
	im.applyGamma(10.0f);
	
	TextureHalo->m_pTexture->create(im, 0);
	
	TextureHalo->m_size = TextureHalo->m_pTexture->getSize();
	
	Vec2i storedSize = TextureHalo->m_pTexture->getStoredSize();
	TextureHalo->uv = Vec2f(
		float(TextureHalo->m_size.x) / storedSize.x,
		float(TextureHalo->m_size.y) / storedSize.y
	);
	TextureHalo->hd = Vec2f(.5f / storedSize.x, .5f / storedSize.y);
	
	return true;
}

TextureContainer * TextureContainer::Find(const res::path & strTextureName) {
	
	TextureContainer * ptcTexture = g_ptcTextureList;
	
	while(ptcTexture) {
		
		if(strTextureName == ptcTexture->m_texName) {
			return ptcTexture;
		}
		
		ptcTexture = ptcTexture->m_pNext;
	}
	
	return nullptr;
}

void TextureContainer::DeleteAll(TCFlags flag) {
	
	TextureContainer * pCurrentTexture = g_ptcTextureList;
	TextureContainer * pNextTexture = nullptr;
	
	while(pCurrentTexture) {
		pNextTexture = pCurrentTexture->m_pNext;
		if(pCurrentTexture->systemflags & flag) {
			delete pCurrentTexture;
		}
		pCurrentTexture = pNextTexture;
	}
	
}
