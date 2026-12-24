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

#ifndef ARX_VR_VRGRAPHICS_H
#define ARX_VR_VRGRAPHICS_H

#include <memory>
#include <vector>

#include <openxr/openxr.h>

#include "Configure.h"

#include "graphics/StereoView.h"
#include "math/Rectangle.h"
#include "math/Types.h"
#include "platform/Platform.h"

class Texture;

//! A part of the interface image drawn into the desktop window
struct VRWindowQuad {
	Vec4f position[4]; //!< Clip space, as a triangle strip: bottom left, bottom right, top left, top right
	Vec2f uv[4]; //!< In the interface image, with the origin at the top left
};

/*!
 * The graphics API specific part of the VR system: the OpenXR session binding, the swapchain images and the render
 * targets of the eyes and of the interface layer, for the renderer in use (OpenGL or Direct3D 11)
 *
 * Swapchain images are opaque handles: OpenGL texture names or ID3D11Texture2D pointers.
 */
class VRGraphics {

public:
	
	virtual ~VRGraphics() = default;
	
	[[nodiscard]] virtual const char * getName() const = 0;
	//! The OpenXR instance extension for the graphics API
	[[nodiscard]] virtual const char * getExtension() const = 0;
	[[nodiscard]] virtual bool isDirect3D11() const = 0;
	[[nodiscard]] virtual bool isVulkan() const { return false; }
	//! Whether swapchain images stay acquired until submitFrame() in VRSystem::endFrame()
	[[nodiscard]] virtual bool defersSwapchainRelease() const { return false; }
	//! Submit recorded commands before releasing deferred swapchain images in VRSystem::endFrame()
	virtual void submitFrame() { }
	//! Whether the backend prefers a single 2-layer OpenXR eye swapchain rendered via multiview
	[[nodiscard]] virtual bool usesMultiviewSwapchain() const { return false; }
	//! Inform the backend whether a 2-layer OpenXR eye swapchain is active (false on runtime fallback)
	virtual void setMultiviewSwapchain(bool enabled) { ARX_UNUSED(enabled); }
	//! Whether the backend supports direct rendering / composition into OpenXR eye swapchain images
	[[nodiscard]] virtual bool supportsDirectStereo() const { return false; }
	//! Whether the backend supports VK_EXT_fragment_density_map for XR_FB_foveation_vulkan
	[[nodiscard]] virtual bool supportsFoveation() const { return false; }
	//! Graphics-API-specific OpenXR foveation extension (e.g. XR_FB_foveation_vulkan), or nullptr if unsupported
	[[nodiscard]] virtual const char * getFoveationExtension() const { return nullptr; }
	//! Whether the backend supports dynamic fragment density maps
	[[nodiscard]] virtual bool supportsDynamicFoveation() const { return false; }
	//! Enumerate images of a foveated eye swapchain (chaining XrSwapchainImageFoveationVulkanFB)
	virtual bool enumerateFoveatedImages(XrSwapchain swapchain, std::vector<u64> & images, bool dynamic,
	                                     Vec2i & fdmSize) {
		ARX_UNUSED(swapchain), ARX_UNUSED(images), ARX_UNUSED(dynamic), ARX_UNUSED(fdmSize);
		return false;
	}
	//! Set acquired OpenXR eye swapchain image(s) for direct rendering / composition (0 to use offscreen output)
	virtual void setDirectStereoImages(u64 eye0, u64 eye1, bool foveated) {
		ARX_UNUSED(eye0), ARX_UNUSED(eye1), ARX_UNUSED(foveated);
	}
	//! Abort an active stereo pass without composing into an offscreen output
	virtual void abortStereo() { }
	//! Usage flags needed for the swapchain images in addition to color attachment and transfer destination
	[[nodiscard]] virtual XrSwapchainUsageFlags getExtraSwapchainUsage() const { return 0; }
	//! Usage flags for eye swapchains (Vulkan omits TRANSFER_DST_BIT for UBWC and subsampled foveation compatibility)
	[[nodiscard]] virtual XrSwapchainUsageFlags getEyeSwapchainUsage() const {
		return XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | getExtraSwapchainUsage();
	}
	
	//! Check the requirements of the runtime once the instance exists, before the renderer is created
	virtual bool checkRequirements(XrInstance instance, XrSystemId system) = 0;
	//! The graphics binding for xrCreateSession, for the device or context of the renderer, nullptr on failure
	virtual const void * getSessionBinding(XrInstance instance, XrSystemId system) = 0;
	
	//! Pick a swapchain color format: the gamma-encoded colors stored unchanged in an sRGB image are decoded right
	[[nodiscard]] virtual s64 selectColorFormat(const std::vector<s64> & formats) const = 0;
	virtual bool enumerateImages(XrSwapchain swapchain, std::vector<u64> & images) = 0;
	//! Release any graphics resources cached for swapchain images before xrDestroySwapchain()
	virtual void releaseSwapchainImages(const std::vector<u64> & images) { ARX_UNUSED(images); }
	//! Whether quad layer image rectangles count from the top of the image
	[[nodiscard]] virtual bool areImageRectsFromTop(bool metaRuntime) const = 0;
	//! Whether interface parts copied into textures are upside down (OpenGL images start at the bottom)
	[[nodiscard]] virtual bool isPanelCopyFlipped() const = 0;
	
	virtual bool createStereoTarget(const Vec2i & eyeSize) = 0;
	virtual void destroyStereoTarget() = 0;
	//! Redirect rendering into the stereo target, replicating draw calls into the views
	virtual bool beginStereo(const std::vector<StereoView> & views) = 0;
	/*!
	 * Finish the stereo scene and render into the previous target again
	 *
	 * \param uiActive The interface layer is the previous target
	 * \return false if nothing was rendered
	 */
	virtual bool endStereo(bool uiActive) = 0;
	//! \return false if the image was not written: the frame then has no projection layer, see VRSystem::endFrame()
	virtual bool copyEyeToImage(size_t eye, u64 image) = 0;
	//! Show the center of the left eye in the window, cropped to the window aspect ratio
	virtual void drawEyeToWindow(const Vec2i & windowSize) = 0;
	
	//! The interface layer: a transparent image of the window size with premultiplied alpha
	virtual bool createUITarget(const Vec2i & size) = 0;
	virtual void destroyUITarget() = 0;
	[[nodiscard]] virtual bool hasUITarget() const = 0;
	//! Render into the interface layer instead of the window, cleared
	virtual void beginUI() = 0;
	virtual void endUI() = 0;
	virtual void setPremultipliedAlphaOutput(bool enable) = 0;
	virtual void copyUIToImage(u64 image) = 0;
	//! Copy a part of the interface layer (top left origin) into a texture of that size
	virtual bool copyUIToTexture(Texture * texture, const Rect & area) = 0;
	//! Copy the window into an image of the interface size, for frames drawn directly to the window
	virtual void copyWindowToImage(u64 image, const Vec2i & windowSize) = 0;
	//! Draw parts of the interface layer into the window with premultiplied alpha
	virtual void drawUIToWindow(const Vec2i & windowSize, bool clear, const std::vector<VRWindowQuad> & quads) = 0;
	
};

//! Log a failed OpenXR call, see VRSystem.cpp
bool checkXrResult(XrInstance instance, XrResult result, const char * call);

#if ARX_HAVE_OPENGL && ARX_PLATFORM == ARX_PLATFORM_WIN32
std::unique_ptr<VRGraphics> createVRGraphicsOpenGL();
#endif
#if ARX_HAVE_D3D11
std::unique_ptr<VRGraphics> createVRGraphicsD3D11();
#endif
#if ARX_HAVE_VULKAN
std::unique_ptr<VRGraphics> createVRGraphicsVulkan();
#endif

#endif // ARX_VR_VRGRAPHICS_H
