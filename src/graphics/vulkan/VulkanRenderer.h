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

#ifndef ARX_GRAPHICS_VULKAN_VULKANRENDERER_H
#define ARX_GRAPHICS_VULKAN_VULKANRENDERER_H

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <map>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <volk.h>
#include <vk_mem_alloc.h>

#include <boost/intrusive/list.hpp>

#include "graphics/Color.h"
#include "graphics/Renderer.h"
#include "graphics/StereoView.h"
#include "graphics/texture/TextureStage.h"
#include "graphics/vulkan/VulkanTexture.h"
#include "graphics/vulkan/VulkanWindow.h"
#include "math/Rectangle.h"
#include "platform/Platform.h"

struct SDL_Window;
class VulkanTextureStage;
namespace vulkan { class ExternalDevice; }

/*!
 * Vulkan renderer backend.
 *
 * Like the Direct3D 11 backend, everything is rendered into an offscreen color + depth target (dynamic rendering)
 * that is resolved / copied into the swapchain image in \ref present().
 *
 * Resources still used by frames in flight are released with \ref deferRelease().
 */
class VulkanRenderer final : public Renderer {

public:

	enum VertexType {
		VertexTL,
		VertexWorld,
		VertexWorld3,
		VertexTypeCount
	};

	VulkanRenderer();
	~VulkanRenderer() override;

	bool create(SDL_Window * window, int maxMSAALevel);

	void initialize() override;

	void beforeResize(bool wasOrIsFullscreen) override;
	void afterResize() override;

	// Matrices
	void SetViewMatrix(const glm::mat4x4 & matView) override;
	void SetProjectionMatrix(const glm::mat4x4 & matProj) override;

	// Texture management
	void ReleaseAllTextures() override;
	void RestoreAllTextures() override;
	void reloadColorKeyTextures() override;

	// Factory
	Texture * createTexture() override;

	// Viewport
	void SetViewport(const Rect & viewport) override;

	// Scissor
	void SetScissor(const Rect & rect) override;

	// Render Target
	void Clear(BufferFlags bufferFlags, Color clearColor = Color(), float clearDepth = 1.f,
	           size_t nrects = 0, Rect * rect = 0) override;

	// Fog
	void SetFogColor(Color color) override;
	void SetFogParams(float fogStart, float fogEnd) override;

	// Rasterizer
	void SetAntialiasing(bool enable) override;
	void SetFillMode(FillMode mode) override;

	// Texturing
	float getMaxAnisotropy() const { return m_maximumAnisotropy; }
	float getMaxSupportedAnisotropy() const override { return m_maximumSupportedAnisotropy; }
	void setMaxAnisotropy(float value) override;

	AlphaCutoutAntialising getMaxSupportedAlphaCutoutAntialiasing() const override;
	bool supportsASTC() const override { return m_features.textureCompressionASTC_LDR == VK_TRUE; }

	std::unique_ptr<VertexBuffer<TexturedVertex>> createVertexBufferTL(size_t capacity, BufferUsage usage) override;
	std::unique_ptr<VertexBuffer<SMY_VERTEX>> createVertexBuffer(size_t capacity, BufferUsage usage) override;
	std::unique_ptr<VertexBuffer<SMY_VERTEX3>> createVertexBuffer3(size_t capacity, BufferUsage usage) override;

	void drawIndexed(Primitive primitive, const TexturedVertex * vertices, size_t nvertices,
	                 unsigned short * indices, size_t nindices) override;

	bool getSnapshot(Image & image) override;
	bool getSnapshot(Image & image, size_t width, size_t height) override;

	bool supportsSceneScale() const override { return true; }
	void setSceneScale(float scale) override;
	void beginScene() override;
	void endScene() override;

	bool supportsPixelLighting() const override { return true; }
	void setPixelLighting(bool enabled) override;
	bool usesPixelLighting() const override { return m_pixelLighting; }
	void setPixelLights(const PixelLight * lights, size_t count) override;
	bool supportsNormalMaps() const override { return true; }
	void setNormalMaps(float strength) override;
	bool supportsParallaxMapping() const override { return true; }
	void setParallaxMapping(float strength) override;
	bool supportsSpecular() const override { return true; }
	void setSpecular(float strength) override;
	bool supportsAmbientOcclusion() const override { return m_ambientOcclusionSupported; }
	void setAmbientOcclusion(float strength) override;
	bool supportsShadows() const override { return m_shadowsSupported; }
	void setShadows(int quality) override;
	size_t getShadowLightLimit() const override;
	void setShadowLights(const ShadowLight * lights, size_t count) override;
	void setShadowOccluders(const Vec3f * vertices, size_t count) override;
	void addShadowCasters(const Vec3f * vertices, size_t count) override;
	bool supportsReflections() const override { return m_reflectionsSupported; }
	void setReflections(float strength) override;
	void setWaterSurface(bool water) override { m_waterSurface = water; }
	//! Not on Android: tessellation is slow on tiled GPUs, the CPU smooths the models there
	bool supportsModelTessellation() const override;
	void setModelTessellation(bool enabled) override { m_modelBatch = enabled; }
	bool supportsBloom() const override { return true; }
	void setBloom(float strength) override;
	bool supportsColorGrading() const override { return true; }
	void setColorGrading(std::string_view preset) override;
	void setSceneEffectsExcluded(bool excluded) override { m_sceneEffectsExcluded = excluded; }
	bool needsModelNormals() const override {
		return m_specularStrength > 0.f || m_pixelLighting || reliefMapsEnabled() || supportsModelTessellation();
	}
	void savePipelineCache() override;

	bool reliefMapsEnabled() const {
		return (m_normalMapStrength > 0.f || m_parallaxStrength > 0.f) && m_reliefPixelShader;
	}

	/*!
	 * Generate the relief map (brightness slope and height) of a texture with mipmaps, see psNormalMap
	 *
	 * Recorded with the uploads, after the uploads of the texture.
	 */
	void createReliefMap(VkImage sourceImage, VkImageView sourceView, VkFormat sourceFormat,
	                     const VkComponentMapping & sourceComponents, uint32_t sourceLevels, const Vec2i & size,
	                     VkImage & image, VmaAllocation & allocation, VkImageView & view, Vec2i & reliefSize);

	VulkanTextureStage * GetTextureStage(size_t textureStage) {
		return reinterpret_cast<VulkanTextureStage *>(Renderer::GetTextureStage(textureStage));
	}

	void setVSync(int vsync);
	void present();

	int msaaSamples() const { return int(m_msaaSamples); }

	//! The copy of a vertex buffer in the memory of the current frame, or promoted to a persistent device-local buffer
	struct FrameCopy {
		uint64_t frame = 0; //!< 0 if the buffer changed since the copy
		VkBuffer buffer = VK_NULL_HANDLE;
		VkDeviceSize offset = 0;
		size_t count = 0; //!< Copied vertices
		VkBuffer persistentBuffer = VK_NULL_HANDLE;
		VmaAllocation persistentAllocation = VK_NULL_HANDLE;
		size_t persistentCount = 0; //!< Vertices uploaded to persistentBuffer
		uint64_t lastCleanFrame = 0; //!< Last frameSerial where the buffer was drawn unchanged
		uint32_t cleanFrames = 0; //!< Consecutive frames drawn without modification
	};

	//! Compact 28-byte VertexTL layout packed into the ring buffer when vsTLSimple is bound (drops prevP/normal/tess)
	struct SlimVertexTL {
		float p[3];
		float w;
		ColorRGBA color;
		float uv[2];
	};

	//! Release the persistent device-local vertex buffer of a FrameCopy once in-flight frames finish
	void releasePersistentVertexBuffer(FrameCopy & copy);

	/*!
	 * Draw vertices of a vertex buffer
	 *
	 * \param vertices The vertices of the buffer
	 * \param count The number of vertices used in the buffer
	 * \param copy nullptr to copy only the drawn vertices for this draw (stream buffers), or the copy of the whole
	 *             buffer which is made once per frame and reused for all draws until the buffer changes
	 */
	void drawBuffer(VertexType type, Primitive primitive, const void * vertices, size_t count, size_t first,
	                size_t drawCount, FrameCopy * copy);
	void drawBufferIndexed(VertexType type, Primitive primitive, const void * vertices, size_t count,
	                       size_t baseVertex, size_t drawVertexCount, const unsigned short * indices, size_t nindices,
	                       FrameCopy * copy);

	void onTextureDestroyed(VulkanTexture * texture);
	void invalidateMaterialDescriptors(VkImageView view);

	VkDevice device() const { return m_device; }
	VmaAllocator allocator() const { return m_allocator; }
	uint32_t maxImageDimension2D() const { return m_properties.limits.maxImageDimension2D; }

	/*!
	 * Command buffer for copies into textures, submitted before the commands of the current frame
	 *
	 * Copies are not allowed while rendering, and textures are also uploaded outside of frames (e.g. while loading).
	 */
	VkCommandBuffer beginUpload();

	/*!
	 * Create a host-visible buffer for an upload, released once the upload commands have been executed
	 *
	 * \return the mapped memory of the buffer, nullptr on failure
	 */
	void * createStagingBuffer(VkDeviceSize size, VkBuffer & buffer);

	//! Submit the recorded uploads and wait for them to finish
	void flushUploads();

	//! \return a sampler for the texture stage settings, cached
	VkSampler getSampler(TextureStage::WrapMode wrapMode, TextureStage::FilterMode minFilter,
	                     TextureStage::FilterMode magFilter, bool mipmaps, float lodBias);
	uint64_t samplerGeneration() const { return m_samplerGeneration; }

	/*!
	 * Release a resource once the GPU no longer uses it
	 *
	 * Resources used by the frame being recorded are released after it finished on the GPU, otherwise after the last
	 * submitted frame finished.
	 */
	void deferRelease(std::function<void()> release);
	void flushDeferredReleases();

	// VR, see VRGraphicsVulkan.cpp

	VkInstance instance() const { return m_instance; }
	VkPhysicalDevice physicalDevice() const { return m_physicalDevice; }
	uint32_t queueFamily() const { return m_queueFamily; }
	VkFormat colorFormat() const { return m_colorFormat; }
	vulkan::Stats takeStats();
	//! The instance and device were created by the VR runtime, see vulkan::setExternalDevice()
	bool hasExternalDevice() const { return m_hasExternalDevice; }
	//! Whether VK_KHR_multiview (Vulkan 1.1 core) is enabled with >= 2 views
	bool supportsMultiview() const { return m_multiview; }
	//! Whether VkRenderPass2 (core Vulkan 1.2 or VK_KHR_create_renderpass2) is available
	bool supportsRenderPass2() const { return m_createRenderPass2 != nullptr; }
	//! Whether VK_EXT_fragment_density_map is enabled on the device
	bool supportsFragmentDensityMap() const { return m_fragmentDensityMap; }
	//! Whether VK_EXT_fragment_density_map dynamic density maps are supported
	bool supportsDynamicFragmentDensityMap() const { return m_fragmentDensityMapDynamic; }
	bool bloomDisablesFoveation() const override;
	/*!
	 * Associate an XR_FB_foveation_vulkan density map VkImage with its OpenXR swapchain VkImage
	 * \return false if the 2-layer color view or the density map view of the image cannot be created
	 */
	bool registerRuntimeFoveationImage(VkImage swapchainImage, VkImage fdmImage, bool dynamic);
	//! Set the OpenXR eye swapchain image(s) for direct rendering / composition (VK_NULL_HANDLE to use m_stereoOutput)
	void setStereoDirectImages(VkImage eye0, VkImage eye1, bool foveated);

	/*!
	 * Render the 3D scene into the views of a stereo target, using VK_KHR_multiview (2-layer array targets) when
	 * supported or replicating draw calls side by side otherwise. The scene stays bound after \ref endScene() for the
	 * overlays drawn in the world (pointer, hand menus) until \ref finishStereoScene().
	 *
	 * \param views The views to draw into, or an empty list to disable
	 * \param size  Single-eye size when multiview is supported, or combined side-by-side size otherwise
	 */
	void setStereoViews(std::vector<StereoView> views, const Vec2i & size);

	//! Apply the effects to the stereo scene and draw it into the stereo output, false if no scene was rendered
	bool finishStereoScene();
	//! Copy one eye of the stereo output into an image of the VR runtime (in the color attachment layout), false if
	//! the image was not written
	bool copyStereoEyeToImage(size_t eye, VkImage image, uint32_t targetLayer = 0);

	/*!
	 * The interface layer: everything except the 3D scene is rendered into this target of the window size instead
	 * of the window while it is active
	 */
	bool createOutputTarget(const Vec2i & size);
	void destroyOutputTarget();
	bool hasOutputTarget() const { return m_outputColor.image != VK_NULL_HANDLE; }
	void setOutputTargetActive(bool active);
	void copyOutputToImage(VkImage image);
	bool copyOutputToTexture(Texture * texture, const Rect & area);
	//! Copy the window into an image of the VR runtime, for frames drawn directly to the window
	void copyWindowToImage(VkImage image);
	//! Destroy cached VkImageViews for OpenXR swapchain images before xrDestroySwapchain()
	void releaseRuntimeImageViews(const std::vector<VkImage> & images);

	//! Write premultiplied alpha coverage to the alpha channel, like the Direct3D 11 backend
	void setPremultipliedAlphaOutput(bool enable);

	struct OverlayVertex {
		float position[4]; //!< Clip space
		float uv[2];
	};

	enum OverlaySource {
		StereoOutput, //!< 2-layer stereo output with multiview, or both eyes side by side, see finishStereoScene()
		OutputTarget  //!< The interface layer, see createOutputTarget()
	};

	/*!
	 * Draw a textured triangle strip into the window, for the VR desktop view
	 *
	 * \param blend Blend the premultiplied alpha texture over the window instead of replacing it
	 */
	void drawOverlay(OverlaySource source, const OverlayVertex * vertices, size_t count, bool blend);

	//! Clear the window, also while the interface layer is active
	void clearWindow();

	//! Submit the commands recorded so far, images of the VR runtime must be written before they are released
	void submitCommands();

private:

	struct ImageTarget {
		VkImage image = VK_NULL_HANDLE;
		VmaAllocation allocation = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkImageView layerViews[2] = {}; //!< Single-layer 2D views when layers == 2
		uint32_t layers = 1;
		VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	};

	struct RuntimeImageViews {
		VkImageView layerViews[2] = {};
		bool failed[2] = {}; //!< Creating the view failed, not retried (and logged) every frame
		VkImageView arrayView = VK_NULL_HANDLE; //!< 2-layer 2D_ARRAY view for multiview direct/compose rendering
		bool arrayFailed = false;
		VkImage fdmImage = VK_NULL_HANDLE; //!< Associated XR_FB_foveation_vulkan density map image
		VkImageView fdmView = VK_NULL_HANDLE; //!< 2-layer 2D_ARRAY R8G8_UNORM view of fdmImage
		bool fdmDynamic = false;
		bool fdmFailed = false;
	};

	enum StereoPassMode : uint8_t {
		StereoPassDynamic = 0,       //!< VK_KHR_dynamic_rendering (mono or side-by-side stereo fallback)
		StereoPassOffscreen = 1,     //!< 1-subpass multiview VkRenderPass2 with correlatedViewMasks into offscreen targets
		StereoPassDirectResolve = 2, //!< 1-subpass multiview VkRenderPass2 resolving directly into the OpenXR swapchain
		StereoPassDirectGrading = 3, //!< 2-subpass multiview VkRenderPass2: scene -> transient GMEM -> graded swapchain
	};

	//! mode, samples, hasFdm, storeStencil
	typedef std::tuple<uint8_t, uint32_t, bool, bool> StereoRenderPassKey;
	//! renderPass, attachment views [0..4], width, height
	typedef std::tuple<VkRenderPass, VkImageView, VkImageView, VkImageView, VkImageView, VkImageView, s32, s32>
		StereoFramebufferKey;

	enum RenderTargetSlot {
		TargetWindow,
		TargetScene,
		TargetOutput,
		TargetCount
	};

	struct PendingClear {
		bool color = false;
		bool depth = false;
		bool stencil = false;
		VkClearColorValue colorValue = {};
		float depthValue = 1.f;
		uint32_t stencilValue = 0;
	};

	//! Host-visible memory for data used by one frame, grows by adding chunks
	struct RingBuffer {
		struct Chunk {
			VkBuffer buffer = VK_NULL_HANDLE;
			VmaAllocation allocation = VK_NULL_HANDLE;
			u8 * data = nullptr;
			VkDeviceSize size = 0;
		};
		VkBufferUsageFlags usage = 0;
		VkDeviceSize chunkSize = 0;
		std::vector<Chunk> chunks;
		size_t current = 0;
		VkDeviceSize pos = 0;
	};

	struct RingAllocation {
		VkBuffer buffer = VK_NULL_HANDLE;
		VkDeviceSize offset = 0;
		void * data = nullptr;
	};

	//! Texture uploads recorded together, with the resources that live until they were executed
	struct UploadBatch {
		VkCommandPool commandPool = VK_NULL_HANDLE;
		VkCommandBuffer commands = VK_NULL_HANDLE;
		std::vector<std::pair<VkBuffer, VmaAllocation>> staging;
		VkDescriptorPool descriptorPool = VK_NULL_HANDLE; //!< Reset after the uploads were executed
		std::vector<std::function<void()>> releases; //!< Run after the uploads were executed
	};

	//! Set 0: dynamic constant buffers bound for a draw
	struct ConstantsDescriptorKey {
		VkBuffer vsConstants = VK_NULL_HANDLE;
		VkBuffer psConstants = VK_NULL_HANDLE;
		VkBuffer lightConstants = VK_NULL_HANDLE;
		bool operator==(const ConstantsDescriptorKey & o) const;
	};

	static constexpr size_t TextureStageCount = 3;
	static constexpr size_t TextureSlotCount = 4; // texture0-2 and reliefMap
	static constexpr uint32_t MaterialTextureBinding = 0; // Set 1: texture0-2 and reliefMap (SCENE_SET1)
	static constexpr uint32_t MaterialSamplerBinding = 4; // Set 1: sampler0-2 (SCENE_SET1)

	//! Set 1: sampled images and samplers bound for a draw, cached persistently across frames
	struct MaterialDescriptorKey {
		VkImageView views[TextureSlotCount] = {};
		VkSampler samplers[TextureStageCount] = {};
		bool operator==(const MaterialDescriptorKey & o) const;
	};

	struct MaterialDescriptorKeyHash {
		size_t operator()(const MaterialDescriptorKey & key) const;
	};

	struct MaterialDescriptorEntry {
		VkDescriptorSet set = VK_NULL_HANDLE;
		VkDescriptorPool pool = VK_NULL_HANDLE;
	};

	struct FrameConstantsSet {
		ConstantsDescriptorKey key;
		VkDescriptorSet set = VK_NULL_HANDLE;
	};

	struct Frame {
		VkCommandPool commandPool = VK_NULL_HANDLE;
		VkCommandBuffer commands = VK_NULL_HANDLE;
		VkFence fence = VK_NULL_HANDLE;
		VkSemaphore imageAcquired = VK_NULL_HANDLE;
		std::vector<std::function<void()>> releases;
		RingBuffer vertices;
		RingBuffer indices;
		RingBuffer constants;
		std::vector<VkDescriptorPool> descriptorPools;
		size_t descriptorPool = 0;
		std::vector<FrameConstantsSet> constantsSets;
		VkQueryPool timestamps = VK_NULL_HANDLE; //!< Start and end of the command buffer
		bool timed = false; //!< The submitted command buffer wrote both timestamps
		std::vector<UploadBatch> uploads; //!< Submitted before the command buffer, recycled after its fence
	};

	// Same layout as the constant buffers in D3D11Shaders.h (-fvk-use-dx-layout keeps the Direct3D packing rules)
	struct VSConstants {
		float transform[16];
		float camera[4]; // World position of the camera
		float modelToWorld[16]; // From pre-transformed model vertices to world space, for per-pixel highlights
		#ifndef __ANDROID__
		float worldToClip[16]; // From world space to clip space in the 3D scene, for tessellated models
		#endif
	};

	struct PSConstants {
		s32 stages[3][4];
		float fogColor[4];
		float fogParams[4];
		float relief[4];
		float specular[4];
		float surface[4];
		float effect[4];
		float material[4];
	};

	struct StereoVSCache {
		uint64_t frame = 0;
		VkBuffer buffer = VK_NULL_HANDLE;
		uint32_t offsets[2] = {};
		bool drawingScene = false;
	};

	//! The batch being recorded
	struct UploadContext : UploadBatch {
		VkFence fence = VK_NULL_HANDLE; //!< For flushUploads()
		bool recording = false;
		VkDeviceSize stagingSize = 0;
		std::vector<UploadBatch> spare; //!< Executed batches, ready to be recorded again
	};

	bool createUploadBatch(UploadBatch & batch);
	//! Free the resources of an executed batch and keep it for reuse
	void recycleUploadBatch(UploadBatch & batch);
	void destroyUploadBatch(UploadBatch & batch);

	/*
	 * Command buffers in flight. VR consolidates stereo and UI copies into one submit per frame (plus occasional
	 * desktop present or snapshot submits), so 4 slots avoid mid-frame waits while halving ring buffer memory.
	 */
	static constexpr size_t FramesInFlight = 4;
	//! Staging memory after which the uploads are submitted early (while loading levels)
	static constexpr VkDeviceSize MaxPendingUploadSize = VkDeviceSize(64) * 1024 * 1024;

	void clearSamplers();

	// Ring buffers, see VulkanRenderer.cpp
	bool allocate(RingBuffer & ring, VkDeviceSize size, VkDeviceSize alignment, RingAllocation & allocation);
	void releaseRing(RingBuffer & ring);
	void flushRing(RingBuffer & ring);
	VkDescriptorSet allocateDescriptorSet(VkDescriptorSetLayout layout);
	VkDescriptorSet allocateMaterialDescriptorSet(VkDescriptorPool & outPool);
	VkDescriptorSet getMaterialDescriptorSet(const MaterialDescriptorKey & key);
	void clearMaterialDescriptors();

	// Shaders and pipelines, see VulkanPipelines.cpp
	bool createPipelineResources();
	void releasePipelineResources();
	VkPipeline getPipeline(uint64_t key);

	/*!
	 * Prepare the state of a draw: pipeline, dynamic state, constants and descriptors
	 *
	 * \return false if the draw must be skipped
	 */
	bool prepareDraw(VertexType type, Primitive primitive, bool tessellate = false);
	//! \return true if a draw has model triangles to smooth, others do not need the tessellation shaders
	bool hasTessellatedTriangles(VertexType type, Primitive primitive, const TexturedVertex * vertices,
	                             size_t count) const;
	glm::mat4x4 screenTransform() const;
	//! Copy vertices into the ring buffer of the frame and bind them
	bool bindVertices(VertexType type, const void * vertices, size_t count);
	//! Bind the copy of a vertex buffer in the current frame, copying it first if needed
	bool bindFrameCopy(VertexType type, const void * vertices, size_t count, FrameCopy & copy);
	bool promotePersistentVertexBuffer(VertexType type, const void * vertices, size_t count, FrameCopy & copy);
	void bindVertexBuffer(VkBuffer buffer, VkDeviceSize offset);
	bool bindIndices(const unsigned short * indices, size_t count);
	//! Forget the state bound in the command buffer of the frame
	void invalidateBoundState();

	bool createInstance(SDL_Window * window);
	bool selectPhysicalDevice();
	bool createDevice();
	bool createFrames();
	bool createSwapchain();
	void releaseSwapchain();
	bool createSizeDependentResources();
	void releaseSizeDependentResources();
	bool createImageTarget(ImageTarget & target, VkFormat format, VkImageUsageFlags usage,
	                       VkImageAspectFlags aspect, const Vec2i & size, VkSampleCountFlagBits samples,
	                       uint32_t layers = 1, VkImageCreateFlags flags = 0, uint32_t levels = 1);
	void releaseImageTarget(ImageTarget & target);
	bool canUseMobileBloom(bool multiview);
	bool createSceneTargets(const Vec2i & size, VkSampleCountFlagBits samples, bool multiview = false,
	                        StereoPassMode passMode = StereoPassDynamic, bool foveated = false,
	                        bool subsampled = false);
	void releaseSceneTargets();
	//! Size of the current target relative to the window, the game uses window pixels
	Vec2f targetScale() const;
	Rect toTargetRect(const Rect & rect) const;
	//! Draw the scene into the window target
	// Post-processing of the scene, see VulkanPostProcess.cpp

	//! Descriptor set layout of a full-screen pass: vsBlit with a pixel shader reading one or two source textures
	struct PostLayout {
		VkDescriptorSetLayout set = VK_NULL_HANDLE;
		VkPipelineLayout pipeline = VK_NULL_HANDLE;
		uint32_t constantsBinding = 0; //!< First constant buffer of the pixel shader, 0 if none
		uint32_t secondConstantsBinding = 0; //!< Second constant buffer of the pixel shader (> constantsBinding), 0 if none
		bool sceneMask = false; //!< The pixel shader reads the scene stencil (t4)
		bool inputAttachment = false; //!< Source binding is VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT (no sampler)
		bool secondSource = false; //!< The pixel shader reads a second sampled image (t1)
		//! The pixel shader reads a third sampled image (t2) with mipmaps and returns premultiplied colors
		bool reflections = false;
		//! The pixel shader reads the shading (t2) and the shadow maps (t5 and t6), see renderShadows()
		bool shadows = false;
		bool depthSource = false; //!< The first source is a depth image
		bool multiply = false; //!< Multiply the target with the result instead of adding it
	};
	//! Vertex shader, pixel shader, target format, render pass (VK_NULL_HANDLE for dynamic), subpass, additive, overlay
	typedef std::tuple<VkShaderModule, VkShaderModule, VkFormat, VkRenderPass, uint32_t, bool, bool> PostPipelineKey;

	//! A part of a full-screen pass: one eye of the stereo scene, or everything
	struct PostRegion {
		Vec4f rect; //!< In the source and target textures: offset and size in [0, 1]
		const void * constants;
	};

	bool createPostProcessResources();
	void releasePostProcessResources();
	bool createPostLayout(PostLayout & layout, uint32_t constantsBinding, bool sceneMask,
	                      bool inputAttachment = false, uint32_t secondConstantsBinding = 0,
	                      bool secondSource = false, bool reflections = false, bool shadows = false);
	void releasePostLayout(PostLayout & layout);
	//! \param format VK_FORMAT_UNDEFINED for the window target
	VkPipeline getPostPipeline(VkShaderModule pixelShader, const char * entry, const PostLayout & layout,
	                           VkFormat format, bool additive, bool overlay = false,
	                           VkShaderModule vertexShader = VK_NULL_HANDLE, const char * vertexEntry = nullptr,
	                           VkRenderPass renderPass = VK_NULL_HANDLE, uint32_t subpass = 0);
	/*!
	 * Bind the pipeline and descriptors of a full-screen pass in the current rendering and draw it into a part of
	 * the target
	 */
	bool drawPostPass(VkPipeline pipeline, const PostLayout & layout, VkImageView source, const Vec4f & sourceRect,
	                  const void * constants, size_t constantsSize, const Vec2i & targetSize,
	                  const Vec4f & targetRect, const void * secondConstants = nullptr,
	                  size_t secondConstantsSize = 0, VkImageView secondSource = VK_NULL_HANDLE,
	                  VkImageView thirdSource = VK_NULL_HANDLE);
	//! A full-screen pass from one image into another, for each region
	void postPass(ImageTarget & target, VkFormat format, const Vec2i & targetSize, ImageTarget & source,
	              VkShaderModule shader, const char * entry, const PostLayout & layout,
	              const PostRegion * regions, size_t regionCount, size_t constantsSize, bool additive,
	              VkImageView targetView = VK_NULL_HANDLE, VkImageView sourceView = VK_NULL_HANDLE);
	//! The views of the scene target: both eyes of the stereo scene, or the whole target
	std::vector<Vec4f> sceneRegions() const;
	bool reflectionsEnabled() const { return m_reflectionsSupported && m_reflectionStrength > 0.f; }
	bool ambientOcclusionEnabled() const { return m_ambientOcclusionSupported && m_ambientOcclusionStrength > 0.f; }
	//! A part of the scene targets with its own projection: one eye of the stereo scene, or everything
	struct SceneView {
		Rect pixels;
		uint32_t layer;
		const glm::mat4x4 * projection;
		const glm::mat4x4 * view;
	};
	std::vector<SceneView> sceneViews() const;
	//! Make the depth of the finished scene readable in m_sceneDepthViews
	void prepareSceneDepth();
	bool shadowsEnabled() const { return m_shadowQuality > 0 && m_shadowWorldMaps.image; }
	//! \return true if the scene shaders write the surface normals, for the reflections and the shadows
	bool surfaceNeeded() const { return reflectionsEnabled() || shadowsEnabled(); }

	// Dynamic shadows, see VulkanShadows.cpp
	static constexpr size_t MaxShadowLights = 6;
	struct ShadowMaps {
		VkImage image = VK_NULL_HANDLE;
		VmaAllocation allocation = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE; //!< Cube map array
		std::vector<VkImageView> faces;
	};
	bool createShadowResources();
	void releaseShadowResources();
	bool createShadowMaps(ShadowMaps & maps, size_t lights, u32 size);
	void releaseShadowMaps(ShadowMaps & maps);
	void releaseShadowMaps();
	//! Create or free the shadow maps for the current quality
	bool updateShadowMaps();
	/*!
	 * Draw the occluders and casters of the shadow casting lights into their cube maps
	 * \param cubes receives the cube map index of each light in m_shadowLights
	 */
	bool renderShadowMaps(size_t * cubes);
	//! Darken the parts of the resolved scene that the shadow casting lights do not reach, like Direct3D 11
	void renderShadows(ImageTarget & scene);

	//! Darken the resolved scene, like the Direct3D 11 backend
	void renderAmbientOcclusion(ImageTarget & scene);
	//! Blend the screen-space reflections into the resolved scene, like the Direct3D 11 backend
	void renderReflections(ImageTarget & scene);
	void renderBloom(ImageTarget & scene);
	//! Pipeline of a mobile bloom pass, VK_NULL_HANDLE if it or its render pass cannot be created
	VkPipeline getMobileBloomPipeline(VkShaderModule shader, const char * entry, bool additive);
	//! Whether all passes of renderBloomMobile() can be drawn
	bool hasMobileBloomPipelines();
	//! Lightweight quarter-res multiview bloom chain (Android); returns true if m_bloomTargets[0] is ready for compose
	bool renderBloomMobile(ImageTarget & scene);
	//! Composite mobile bloom onto scene per eye when fused direct-multiview compose is not used
	void compositeMobileBloomFallback(ImageTarget & scene);
	//! Draw the scene into a target with the color grading, the window target for VK_FORMAT_UNDEFINED
	void composeScene(ImageTarget & scene, ImageTarget * target, VkFormat format, const Vec2i & size,
	                  bool vignette);
	//! Compose a 2-layer multiview scene directly into an OpenXR 2-layer eye swapchain image in one pass
	bool composeSceneToDirectMultiview(ImageTarget & scene, VkImage targetImage, bool hasFdm,
	                                   bool withBloom = false);
	//! Compose a stereo scene directly into two per-eye OpenXR swapchain images (or layers of a 2-layer image)
	bool composeSceneToDirectEyes(ImageTarget & scene, VkImage eye0, VkImage eye1, bool multiviewTarget = false);
	//! Execute Subpass 1 (in-pass color grading from transient GMEM input attachment) of StereoPassDirectGrading
	bool runDirectGradingSubpass();

	VkRenderPass getStereoRenderPass(StereoPassMode mode, VkSampleCountFlagBits samples, bool hasFdm,
	                                 bool storeStencil);
	VkRenderPass getStereoComposeRenderPass(bool hasFdm);
	VkRenderPass getBloomRenderPass(bool additive);
	VkFramebuffer getStereoFramebuffer(VkRenderPass renderPass, const VkImageView * attachments, uint32_t count,
	                                   const Vec2i & size);
	void releaseStereoFramebuffers(bool defer);
	void releaseStereoRenderPasses();

	//! \return true while the 3D scene is drawn into the stereo target
	bool stereoActive() const { return m_inScene && !m_stereoViews.empty(); }
	RenderTargetSlot currentTargetSlot() const {
		return m_inScene ? TargetScene : m_outputActive ? TargetOutput : TargetWindow;
	}
	//! The size of the target that is rendered into
	Vec2i targetSize() const { return m_inScene ? m_sceneSize : m_outputActive ? m_outputSize : m_size; }
	//! Record a draw once, or once for each eye of the stereo scene with its constants and viewport
	template <class DrawFunction>
	void drawViews(const DrawFunction & draw);
	//! Copy a part of an image into an image of the VR runtime (in the color attachment layout)
	void copyToRuntimeImage(ImageTarget & source, const Rect & area, VkImage image);
	/*!
	 * Draw a part of a sampled image into an image of the VR runtime (in the color attachment layout), see
	 * VulkanPostProcess.cpp: on Quest (Adreno) recording vkCmdCopyImage into these images blocks the CPU until the GPU
	 * has finished all earlier work
	 *
	 * \return false if the image was not written (no view of it and no copy fallback allowed)
	 */
	bool drawToRuntimeImage(ImageTarget & source, VkImageView sourceView, const Vec2i & sourceSize,
	                        const Rect & area, VkImage image, uint32_t targetLayer = 0,
	                        bool allowCopyFallback = true);
	VkImageView getRuntimeImageView(VkImage image, uint32_t layer = 0);
	VkImageView getRuntimeArrayImageView(VkImage image);
	VkImageView getRuntimeFdmImageView(VkImage image);
	void releaseRuntimeColorImageViews();
	void clearRuntimeImageViews();
	bool hasSceneStencilView() const { return m_sceneStencilViews[0] != VK_NULL_HANDLE; }
	VkPipeline getReliefPipeline();
	VkDescriptorSet allocateUploadDescriptorSet(VkDescriptorSetLayout layout);
	//! Generate or release the relief maps of all textures after the setting changed
	void updateReliefMaps(bool wasEnabled);

	void reinit();
	void shutdown();

	//! Start recording the commands of the current frame
	void beginFrame();
	//! Submit the commands of the current frame
	void endFrame(VkSemaphore wait, VkPipelineStageFlags waitStage, VkSemaphore signal);
	void beginRendering();
	void endRendering();
	void flushPendingClear(RenderTargetSlot slot);
	//! \param waitStage for an image guarded by a semaphore: the stage at which the submit waits for it
	void transition(ImageTarget & target, VkImageLayout layout, VkImageAspectFlags aspect,
	                VkPipelineStageFlags waitStage = 0);

	SDL_Window * m_window;

	std::string m_snapshotPath; //!< ARX_VULKAN_SNAPSHOT
	std::chrono::steady_clock::time_point m_snapshotTime;

	VkInstance m_instance;
	vulkan::ExternalDevice * m_externalDevice; //!< Only while creating the device
	bool m_hasExternalDevice;
	VkDebugUtilsMessengerEXT m_debugMessenger;
	VkSurfaceKHR m_surface;
	VkPhysicalDevice m_physicalDevice;
	VkPhysicalDeviceProperties m_properties;
	uint32_t m_apiVersion; //!< The Vulkan version used by both the instance and the device
	bool m_dynamicRenderingExtension; //!< VK_KHR_dynamic_rendering instead of Vulkan 1.3
	bool m_multiviewTessellation = false; //!< Tessellation shaders can be used with multiview
	bool m_multiview; //!< Multiview (Vulkan 1.1 core) enabled with >= 2 views
	bool m_fragmentDensityMap; //!< VK_EXT_fragment_density_map enabled on the device
	bool m_fragmentDensityMapDynamic; //!< VK_EXT_fragment_density_map dynamic density maps enabled
	bool m_fragmentDensityMapNonSubsampled; //!< VK_EXT_fragment_density_map non-subsampled images enabled
	VkPhysicalDeviceFeatures m_features; //!< Features enabled on the device
	uint32_t m_queueFamily;
	VkDevice m_device;
	VkQueue m_queue;
	VmaAllocator m_allocator;
	PFN_vkCmdBeginRenderingKHR m_cmdBeginRendering;
	PFN_vkCmdEndRenderingKHR m_cmdEndRendering;
	PFN_vkCreateRenderPass2 m_createRenderPass2;
	PFN_vkCmdBeginRenderPass2 m_cmdBeginRenderPass2;
	PFN_vkCmdNextSubpass2 m_cmdNextSubpass2;
	PFN_vkCmdEndRenderPass2 m_cmdEndRenderPass2;

	VkSwapchainKHR m_swapchain;
	VkExtent2D m_swapchainExtent;
	std::vector<VkImage> m_swapchainImages;
	std::vector<VkSemaphore> m_renderFinished; //!< One for each swapchain image
	VkPresentModeKHR m_presentMode;
	bool m_swapchainDirty;

	VkFormat m_colorFormat; //!< Same as the swapchain so that the target can be copied or resolved directly
	VkFormat m_depthFormat;
	VkSampleCountFlagBits m_msaaSamples;
	ImageTarget m_colorTarget;
	ImageTarget m_depthTarget;
	Vec2i m_size;

	// The 3D scene, rendered at a lower resolution, see beginScene()
	float m_sceneScale;
	bool m_inScene;
	//! Resources released while uploads that may use them wait for the next frame, see deferRelease()
	std::vector<std::function<void()>> m_nextFrameReleases;
	bool m_scenePassStarted = false; //!< Since beginScene(), the scene pass is never resumed (see beginRendering)
	bool m_sceneMultiview = false; //!< Current scene targets are 2-layer multiview arrays
	StereoPassMode m_scenePassMode = StereoPassDynamic;
	bool m_sceneFoveated = false; //!< Stereo VkRenderPass2 attaches the OpenXR fragment density map
	bool m_sceneSubsampled = false; //!< Scene targets created with VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT for FDM
	VkRenderPass m_activeStereoRenderPass = VK_NULL_HANDLE;
	bool m_activeStereoFoveated = false; //!< Active stereo VkRenderPass2 has an FDM attachment
	uint32_t m_activeStereoSubpass = 0;
	uint32_t m_activeStereoSubpassCount = 0;
	std::map<StereoRenderPassKey, VkRenderPass> m_stereoRenderPasses;
	VkRenderPass m_stereoComposeRenderPasses[2] = {}; //!< 0 = no FDM, 1 = with FDM
	bool m_stereoComposeRenderPassFailed[2] = {};
	VkRenderPass m_bloomRenderPasses[2] = {}; //!< 0 = replace (DONT_CARE), 1 = additive (LOAD)
	bool m_bloomRenderPassFailed[2] = {};
	std::map<StereoFramebufferKey, VkFramebuffer> m_stereoFramebuffers;
	Vec2i m_sceneSize;
	ImageTarget m_sceneColor;
	ImageTarget m_sceneDepth;
	ImageTarget m_sceneResolved; //!< Only with MSAA, resolved at the end of rendering
	//! The stencil of m_sceneDepth, sampled by the effects: 1 where they are left out (see setSceneEffectsExcluded)
	VkImageView m_sceneStencilViews[2] = {};
	// Only with reflections, shadows or ambient occlusion, see createSceneTargets()
	ImageTarget m_aoTargets[2]; //!< Ambient occlusion and the blur between, one eye at half the scene size
	ImageTarget m_sceneSurface; //!< Surface normal and reflectivity written by the scene shaders
	ImageTarget m_sceneSurfaceResolved; //!< Only with MSAA
	ImageTarget m_sceneShading; //!< The light at the surface, which the shadows take away from
	ImageTarget m_sceneShadingResolved; //!< Only with MSAA
	ImageTarget m_sceneDepthResolved; //!< Only with MSAA, the first sample
	VkImageView m_sceneDepthViews[2] = {}; //!< The depth of m_sceneDepthResolved or m_sceneDepth, for each layer
	ImageTarget m_reflectionColor; //!< Copy of the scene (one eye with multiview) with mipmaps for blurry reflections
	uint32_t m_reflectionColorLevels = 0;
	bool m_sceneEffectsExcluded = false; //!< The draws mark their pixels in the scene stencil
	PendingClear m_pendingClear[TargetCount]; //!< Deferred full-target clears folded into VK_ATTACHMENT_LOAD_OP_CLEAR
	VkSampleCountFlagBits m_sceneSamples;
	VkSampleCountFlagBits m_stereoSamples; //!< For the VR stereo scene, independent of the window
	VkSampleCountFlags m_stereoSampleCounts = 0; //!< Supported by the stereo scene targets

	Frame m_frames[FramesInFlight];
	size_t m_lastPresentedFrame = 0; //!< Index of the last frame presented to the window, see present()
	uint64_t m_frameSerial; //!< Unique number of the frame being recorded, see FrameCopy
	double m_timestampPeriod = 0.0; //!< Nanoseconds per timestamp tick, 0 without timestamp support
	uint64_t m_timestampMask = 0;
	vulkan::Stats m_stats;
	UploadContext m_upload;
	std::unordered_map<uint64_t, VkSampler> m_samplers;
	uint64_t m_samplerGeneration;
	VkSampler m_defaultSampler;
	size_t m_frameIndex;
	bool m_frameActive;
	bool m_renderingActive;
	bool m_deviceLost;

	int m_vsync;
	bool m_hasMSAA;
	bool m_wireframe;
	float m_maximumAnisotropy;
	float m_maximumSupportedAnisotropy;

	Rect m_viewport;
	Rect m_scissor;
	glm::mat4x4 m_view;
	glm::mat4x4 m_projection;
	glm::mat4x4 m_modelToWorld;
	bool m_modelToWorldDirty;
	Color4f m_fogColor;
	float m_fogStart;
	float m_fogEnd;

	typedef boost::intrusive::list<VulkanTexture, boost::intrusive::constant_time_size<false>> TextureList;
	TextureList m_textures;
	std::unordered_set<FrameCopy *> m_persistentVertexBuffers;

	// Shaders and pipelines
	VkShaderModule m_vertexShaders[VertexTypeCount];
	VkShaderModule m_vertexShadersSimple[VertexTypeCount];
	VkShaderModule m_vertexShadersMultiview[VertexTypeCount];
	VkShaderModule m_vertexShadersSimpleMultiview[VertexTypeCount];
	VkShaderModule m_vertexShaderWorldRelief;
	VkShaderModule m_vertexShaderWorldReliefMultiview;
	// Tessellated models, null if not supported. The second index of the arrays is 1 for multiview.
	VkShaderModule m_modelPatchVertexShaders[2] = { };
	VkShaderModule m_modelPatchHullShader = VK_NULL_HANDLE;
	VkShaderModule m_modelPatchDomainShaders[2][2] = { }; //!< First index 1: for the simple pixel shaders
	VkShaderModule m_pixelShader;
	VkShaderModule m_pixelShaderSimple;
	VkShaderModule m_pixelShaderCutout;
	VkShaderModule m_pixelShaderWorldRelief;
	VkShaderModule m_pixelShaderWorldIce; //!< Opaque ice
	VkShaderModule m_pixelShaderSampleShading;
	static constexpr VkFormat AmbientOcclusionFormat = VK_FORMAT_R8_UNORM;
	static constexpr VkFormat SurfaceFormat = VK_FORMAT_R8G8B8A8_UNORM; //!< Of m_sceneSurface
	static constexpr VkFormat ShadingFormat = VK_FORMAT_R8G8_UNORM; //!< Of m_sceneShading
	static constexpr size_t SurfaceShaderCount = 6;
	//! Pixel shaders that also write m_sceneSurface and m_sceneShading: for each shader variant, then with sample shading
	VkShaderModule m_pixelShadersSurface[SurfaceShaderCount] = {};
	VkDescriptorSetLayout m_constantsSetLayout;
	VkDescriptorSetLayout m_materialSetLayout;
	VkPipelineLayout m_pipelineLayout;
	std::vector<VkDescriptorPool> m_materialDescriptorPools;
	std::unordered_map<MaterialDescriptorKey, MaterialDescriptorEntry, MaterialDescriptorKeyHash> m_materialDescriptors;
	std::unordered_map<VkImageView, std::vector<MaterialDescriptorKey>> m_materialDescriptorsByView;
	VkPipelineCache m_pipelineCache;
	bool m_pipelineCacheDirty;
	std::unordered_map<uint64_t, VkPipeline> m_pipelines;
	VkShaderModule m_blitVertexShader;
	VkShaderModule m_blitPixelShader;
	VkShaderModule m_blitMultiviewVertexShader = VK_NULL_HANDLE;
	VkShaderModule m_blitArrayPixelShader = VK_NULL_HANDLE;
	VkShaderModule m_blitBloomArrayShader = VK_NULL_HANDLE;
	PostLayout m_blitLayout;
	PostLayout m_blitBloomLayout;
	PostLayout m_bloomPrefilterLayout;
	PostLayout m_bloomLayout;
	PostLayout m_gradingLayout;
	PostLayout m_gradingBloomLayout;
	PostLayout m_gradingSubpassLayout;
	PostLayout m_reflectionLayout;
	PostLayout m_shadowLayout;
	PostLayout m_aoLayout;
	PostLayout m_aoBlurLayout;
	PostLayout m_aoApplyLayout;
	std::map<PostPipelineKey, VkPipeline> m_postPipelines;
	VkShaderModule m_bloomPrefilterShader;
	VkShaderModule m_bloomPrefilterShaderMS = VK_NULL_HANDLE; //!< Reads the stencil of a multisampled scene
	VkShaderModule m_bloomPrefilterArrayShader = VK_NULL_HANDLE;
	VkShaderModule m_bloomDownsampleShader;
	VkShaderModule m_bloomDownsampleArrayShader = VK_NULL_HANDLE;
	VkShaderModule m_bloomUpsampleShader;
	VkShaderModule m_bloomUpsampleArrayShader = VK_NULL_HANDLE;
	VkShaderModule m_bloomCompositeShader;
	VkShaderModule m_gradingShader;
	VkShaderModule m_gradingArrayShader = VK_NULL_HANDLE;
	VkShaderModule m_gradingBloomArrayShader = VK_NULL_HANDLE;
	VkShaderModule m_gradingSubpassShader = VK_NULL_HANDLE;
	VkShaderModule m_reflectionShader = VK_NULL_HANDLE;
	VkShaderModule m_shadowVertexShader = VK_NULL_HANDLE;
	VkShaderModule m_shadowCasterShader = VK_NULL_HANDLE;
	VkShaderModule m_shadowShader = VK_NULL_HANDLE;
	VkShaderModule m_shadowShaderMS = VK_NULL_HANDLE; //!< With a multisampled scene stencil
	VkDescriptorSetLayout m_shadowMapSetLayout = VK_NULL_HANDLE;
	VkPipelineLayout m_shadowMapPipelineLayout = VK_NULL_HANDLE;
	VkPipeline m_shadowWorldPipeline = VK_NULL_HANDLE;
	VkPipeline m_shadowModelPipeline = VK_NULL_HANDLE;
	VkSampler m_shadowSampler = VK_NULL_HANDLE;
	VkShaderModule m_aoShader = VK_NULL_HANDLE;
	VkShaderModule m_aoBlurShader = VK_NULL_HANDLE;
	VkShaderModule m_aoBlurVerticalShader = VK_NULL_HANDLE;
	VkShaderModule m_aoApplyShader = VK_NULL_HANDLE;
	VkShaderModule m_aoApplyShaderMS = VK_NULL_HANDLE; //!< With a multisampled scene stencil
	ImageTarget m_noSceneMask; //!< Bound as the scene stencil: no pixel is excluded from the effects
	VkImageView m_postSceneMask = VK_NULL_HANDLE; //!< The scene stencil for the next passes instead, see renderBloom()
	VkShaderModule m_overlayVertexShader;

	// VR
	std::vector<StereoView> m_stereoViews;
	Vec2i m_stereoSize; //!< Single-eye size with multiview, or both eyes side by side
	Vec2i m_stereoEyeSize; //!< One eye in the scene target, with the render scale
	ImageTarget m_stereoOutput;
	VkImage m_stereoDirectEyes[2] = {}; //!< Acquired OpenXR eye image(s) for direct rendering / compose
	bool m_stereoDirectMultiview = false; //!< m_stereoDirectEyes[0] is a 2-layer multiview OpenXR swapchain image
	bool m_stereoDirectFoveated = false; //!< Direct multiview eye swapchain has XR_FB_foveation FDM attached
	uint32_t m_stereoVSOffsets[2]; //!< The VS constants of each eye, see drawViews()
	StereoVSCache m_stereoVSCache[2]; //!< 0 = VertexTL, 1 = VertexWorld / VertexWorld3
	Vec2i m_outputSize;
	ImageTarget m_outputColor;
	ImageTarget m_outputDepth;
	ImageTarget m_outputResolved; //!< Only with MSAA, resolved at the end of rendering
	std::unordered_map<VkImage, RuntimeImageViews> m_runtimeImageViews; //!< Cached views for OpenXR swapchain images
	bool m_outputActive;
	bool m_premultipliedAlpha;

	// Bloom and color grading of the 3D scene
	static constexpr size_t BloomLevels = 6;
	static constexpr size_t MobileBloomLevels = 4;
	float m_bloomStrength;
	bool m_bloom;
	bool m_sceneMobileBloom = false; //!< Android quarter-res multiview bloom with transient depth & alpha book mask
	size_t m_sceneBloomLevels = 0;
	VkFormat m_bloomFormat;
	ImageTarget m_bloomTargets[BloomLevels]; //!< From half (or quarter on mobile) the scene size down
	Vec2i m_bloomSizes[BloomLevels];
	size_t m_colorGrading; //!< Preset index, 0 = off
	VkShaderModule m_reliefPixelShader;
	VkPipeline m_reliefPipeline;
	VkBuffer m_fullRectConstants; //!< BlitConstants for vsBlit covering the whole source
	VmaAllocation m_fullRectAllocation;
	VkBuffer m_emptyLightConstants; //!< Zeroed LightConstants used when no per-pixel lights are active
	VmaAllocation m_emptyLightAllocation;

	// Effects of the 3D scene, like the Direct3D 11 backend
	bool m_pixelLighting;
	float m_normalMapStrength;
	float m_parallaxStrength;
	float m_specularStrength;
	/*
	 * Dynamic shadows: two cube maps for each shadow casting light, one with the static world geometry and one with
	 * the models of the current frame
	 */
	bool m_shadowsSupported = false;
	VkFormat m_shadowMapFormat = VK_FORMAT_UNDEFINED;
	int m_shadowQuality = 0; //!< 0 = off
	u32 m_shadowMapSize = 0;
	size_t m_shadowMapLights = 0; //!< Number of lights the shadow maps were created for
	ShadowMaps m_shadowWorldMaps;
	ShadowMaps m_shadowModelMaps;
	bool m_shadowMapsInitialized = false; //!< The images are in the layout for reading
	struct ShadowSlot {
		ShadowLight light;
		bool used = false;
		bool worldValid = false; //!< The world cube map has the occluders around the current position
		bool modelsEmpty = false; //!< The model cube map is cleared
	};
	ShadowSlot m_shadowSlots[MaxShadowLights];
	std::vector<ShadowLight> m_shadowLights;
	//! Static world geometry sorted into chunks for culling by the light range
	struct ShadowChunk {
		u32 start;
		u32 count;
		Vec3f min;
		Vec3f max;
	};
	std::vector<ShadowChunk> m_shadowChunks;
	VkBuffer m_shadowOccluders = VK_NULL_HANDLE;
	VmaAllocation m_shadowOccludersAllocation = VK_NULL_HANDLE;
	std::vector<Vec3f> m_shadowCasters; //!< Model triangles of the current frame in world space
	Vec3f m_shadowCastersMin = Vec3f(0.f);
	Vec3f m_shadowCastersMax = Vec3f(0.f);
	bool m_ambientOcclusionSupported = false;
	float m_ambientOcclusionStrength = 0.f;
	bool m_reflectionsSupported = false;
	float m_reflectionStrength = 0.f;
	bool m_waterSurface;
	bool m_modelBatch; //!< Drawing the triangle lists of models, see setModelTessellation()
	bool m_drawingScene; //!< Between beginScene() and endScene(), also without the scene targets
	float m_effectTime; //!< Seconds, repeating, for the lava
	std::vector<u8> m_lightData; //!< LightConstants, see setPixelLights()
	size_t m_lightDataSize; //!< The part of m_lightData used by the lights
	FrameCopy m_lights; //!< m_lightData in the memory of the current frame
	std::unique_ptr<VulkanTexture> m_whiteTexture; //!< Bound to the texture slots without a texture

	// State bound in the command buffer of the current frame
	VkPipeline m_boundPipeline;
	uint64_t m_boundPipelineKey;
	bool m_boundTLSimple;
	VkBuffer m_boundVertexBuffer;
	VkDeviceSize m_boundVertexOffset;
	VkBuffer m_boundIndexBuffer;
	VkDeviceSize m_boundIndexOffset;
	bool m_viewportValid;
	bool m_scissorValid;
	float m_boundDepthBias;
	ConstantsDescriptorKey m_boundConstantsKey;
	VkDescriptorSet m_boundConstantsSet;
	MaterialDescriptorKey m_boundMaterialKey;
	VkDescriptorSet m_boundMaterialSet;
	uint32_t m_boundConstantOffsets[3]; //!< VS, PS and light constants
	RingAllocation m_vsConstants;
	RingAllocation m_psConstants;
	VSConstants m_vsConstantsData;
	bool m_vsConstantsValid;
	PSConstants m_psConstantsData;
	bool m_psConstantsValid;

};

#endif // ARX_GRAPHICS_VULKAN_VULKANRENDERER_H
