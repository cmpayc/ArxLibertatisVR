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
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

#include <SDL.h>
#include <SDL_vulkan.h>

#include <vulkan/vk_enum_string_helper.h>

#include "core/Application.h"
#include "core/Config.h"
#include "gui/Credits.h"
#include "graphics/Vertex.h"
#include "graphics/vulkan/VulkanExternalDevice.h"
#include "graphics/vulkan/VulkanTexture.h"
#include "graphics/vulkan/VulkanTextureStage.h"
#include "graphics/vulkan/VulkanVertexBuffer.h"
#include "graphics/vulkan/VulkanWindow.h"
#include "graphics/image/Image.h"
#include "io/fs/FilePath.h"
#include "io/log/Logger.h"
#include "platform/CrashHandler.h"
#include "window/RenderWindow.h"

namespace {

// A standalone headset only shows the OpenXR layers: the Android surface is never presented to, as a FIFO present to
// the hidden surface could block the frame loop
#ifdef __ANDROID__
constexpr bool PresentToWindow = false;
#else
constexpr bool PresentToWindow = true;
#endif

VulkanRenderer * g_vulkanRenderer = nullptr;

// See vulkan::setExternalDevice()
vulkan::ExternalDevice * g_externalDevice = nullptr;

bool checkVk(VkResult result, const char * call) {
	if(result == VK_SUCCESS) {
		return true;
	}
	LogError << call << " failed: " << string_VkResult(result);
	return false;
}

bool hasExtension(const std::vector<VkExtensionProperties> & extensions, const char * name) {
	return std::any_of(extensions.begin(), extensions.end(), [name](const VkExtensionProperties & extension) {
		return std::strcmp(extension.extensionName, name) == 0;
	});
}

std::string versionString(uint32_t version) {
	std::ostringstream oss;
	oss << VK_API_VERSION_MAJOR(version) << '.' << VK_API_VERSION_MINOR(version) << '.' << VK_API_VERSION_PATCH(version);
	return oss.str();
}

//! Validation layers: in debug builds, or with the ARX_VULKAN_VALIDATION=1 environment variable
bool validationRequested() {
	#ifdef ARX_DEBUG
	const bool defaultValue = true;
	#else
	const bool defaultValue = false;
	#endif
	const char * value = std::getenv("ARX_VULKAN_VALIDATION");
	return value ? (*value != '\0' && *value != '0') : defaultValue;
}

VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                             VkDebugUtilsMessageTypeFlagsEXT types,
                                             const VkDebugUtilsMessengerCallbackDataEXT * data, void * user) {
	ARX_UNUSED(types), ARX_UNUSED(user);
	const char * id = data->pMessageIdName ? data->pMessageIdName : "";
	if(severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
		LogError << "Vulkan: [" << id << "] " << data->pMessage;
	} else {
		LogWarning << "Vulkan: [" << id << "] " << data->pMessage;
	}
	return VK_FALSE;
}

struct LayoutSync {
	VkPipelineStageFlags stage;
	VkAccessFlags access;
};

LayoutSync srcLayoutSync(VkImageLayout layout) {
	switch(layout) {
		case VK_IMAGE_LAYOUT_UNDEFINED:
			return { VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0 };
		case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return { VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return { VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
			         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT };
		case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			return { VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0 };
		case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
			return { VK_PIPELINE_STAGE_TRANSFER_BIT, 0 };
		case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
			return { VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
		case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
			return { VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0 };
		default:
			return { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT };
	}
}

LayoutSync dstLayoutSync(VkImageLayout layout) {
	switch(layout) {
		case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return { VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return { VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
			         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT };
		case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			return { VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT };
		case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
			return { VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT };
		case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
			return { VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
		case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
			return { VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0 };
		default:
			return { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
	}
}

bool isWriteLayout(VkImageLayout layout) {
	return layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
	       || layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	       || layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
}

} // anonymous namespace

VulkanRenderer::VulkanRenderer()
	: m_window(nullptr)
	, m_instance(VK_NULL_HANDLE)
	, m_externalDevice(nullptr)
	, m_hasExternalDevice(false)
	, m_debugMessenger(VK_NULL_HANDLE)
	, m_surface(VK_NULL_HANDLE)
	, m_physicalDevice(VK_NULL_HANDLE)
	, m_properties()
	, m_apiVersion(0)
	, m_dynamicRenderingExtension(false)
	, m_multiview(false)
	, m_fragmentDensityMap(false)
	, m_fragmentDensityMapDynamic(false)
	, m_fragmentDensityMapNonSubsampled(false)
	, m_features()
	, m_queueFamily(0)
	, m_device(VK_NULL_HANDLE)
	, m_queue(VK_NULL_HANDLE)
	, m_allocator(VK_NULL_HANDLE)
	, m_cmdBeginRendering(nullptr)
	, m_cmdEndRendering(nullptr)
	, m_createRenderPass2(nullptr)
	, m_cmdBeginRenderPass2(nullptr)
	, m_cmdNextSubpass2(nullptr)
	, m_cmdEndRenderPass2(nullptr)
	, m_swapchain(VK_NULL_HANDLE)
	, m_swapchainExtent()
	, m_presentMode(VK_PRESENT_MODE_FIFO_KHR)
	, m_swapchainDirty(false)
	, m_colorFormat(VK_FORMAT_UNDEFINED)
	, m_depthFormat(VK_FORMAT_UNDEFINED)
	, m_msaaSamples(VK_SAMPLE_COUNT_1_BIT)
	, m_size(0)
	, m_sceneScale(1.f)
	, m_inScene(false)
	, m_sceneSize(0)
	, m_sceneSamples(VK_SAMPLE_COUNT_1_BIT)
	, m_stereoSamples(VK_SAMPLE_COUNT_1_BIT)
	, m_frameSerial(0)
	, m_samplerGeneration(1)
	, m_defaultSampler(VK_NULL_HANDLE)
	, m_frameIndex(0)
	, m_frameActive(false)
	, m_renderingActive(false)
	, m_deviceLost(false)
	, m_vsync(1)
	, m_hasMSAA(false)
	, m_wireframe(false)
	, m_maximumAnisotropy(1.f)
	, m_maximumSupportedAnisotropy(1.f)
	, m_view(1.f)
	, m_projection(1.f)
	, m_modelToWorld(1.f)
	, m_modelToWorldDirty(true)
	, m_fogColor(Color4f::black)
	, m_fogStart(0.f)
	, m_fogEnd(0.f)
	, m_vertexShaders()
	, m_vertexShadersSimple()
	, m_vertexShadersMultiview()
	, m_vertexShadersSimpleMultiview()
	, m_vertexShaderWorldRelief(VK_NULL_HANDLE)
	, m_vertexShaderWorldReliefMultiview(VK_NULL_HANDLE)
	, m_pixelShader(VK_NULL_HANDLE)
	, m_pixelShaderSimple(VK_NULL_HANDLE)
	, m_pixelShaderCutout(VK_NULL_HANDLE)
	, m_pixelShaderWorldRelief(VK_NULL_HANDLE)
	, m_pixelShaderWorldIce(VK_NULL_HANDLE)
	, m_pixelShaderSampleShading(VK_NULL_HANDLE)
	, m_constantsSetLayout(VK_NULL_HANDLE)
	, m_materialSetLayout(VK_NULL_HANDLE)
	, m_pipelineLayout(VK_NULL_HANDLE)
	, m_pipelineCache(VK_NULL_HANDLE)
	, m_pipelineCacheDirty(false)
	, m_blitVertexShader(VK_NULL_HANDLE)
	, m_blitPixelShader(VK_NULL_HANDLE)
	, m_bloomPrefilterShader(VK_NULL_HANDLE)
	, m_bloomDownsampleShader(VK_NULL_HANDLE)
	, m_bloomUpsampleShader(VK_NULL_HANDLE)
	, m_bloomCompositeShader(VK_NULL_HANDLE)
	, m_gradingShader(VK_NULL_HANDLE)
	, m_overlayVertexShader(VK_NULL_HANDLE)
	, m_stereoSize(0)
	, m_stereoEyeSize(0)
	, m_stereoVSOffsets()
	, m_stereoVSCache()
	, m_outputSize(0)
	, m_outputActive(false)
	, m_premultipliedAlpha(false)
	, m_bloomStrength(0.f)
	, m_bloom(false)
	, m_bloomFormat(VK_FORMAT_UNDEFINED)
	, m_bloomSizes()
	, m_colorGrading(0)
	, m_reliefPixelShader(VK_NULL_HANDLE)
	, m_reliefPipeline(VK_NULL_HANDLE)
	, m_fullRectConstants(VK_NULL_HANDLE)
	, m_fullRectAllocation(VK_NULL_HANDLE)
	, m_emptyLightConstants(VK_NULL_HANDLE)
	, m_emptyLightAllocation(VK_NULL_HANDLE)
	, m_pixelLighting(false)
	, m_normalMapStrength(0.f)
	, m_parallaxStrength(0.f)
	, m_specularStrength(0.f)
	, m_waterSurface(false)
	, m_modelBatch(false)
	, m_drawingScene(false)
	, m_effectTime(0.f)
	, m_lightDataSize(0)
	, m_boundPipeline(VK_NULL_HANDLE)
	, m_boundPipelineKey(0)
	, m_boundTLSimple(false)
	, m_boundVertexBuffer(VK_NULL_HANDLE)
	, m_boundVertexOffset(0)
	, m_boundIndexBuffer(VK_NULL_HANDLE)
	, m_boundIndexOffset(0)
	, m_viewportValid(false)
	, m_scissorValid(false)
	, m_boundDepthBias(1.f)
	, m_boundConstantsSet(VK_NULL_HANDLE)
	, m_boundMaterialSet(VK_NULL_HANDLE)
	, m_boundConstantOffsets()
	, m_vsConstantsData()
	, m_vsConstantsValid(false)
	, m_psConstantsData()
	, m_psConstantsValid(false)
{
	g_vulkanRenderer = this;

	for(Frame & frame : m_frames) {
		frame.vertices.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
		frame.vertices.chunkSize = VkDeviceSize(4) * 1024 * 1024;
		frame.indices.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
		frame.indices.chunkSize = VkDeviceSize(1) * 1024 * 1024;
		frame.constants.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		frame.constants.chunkSize = VkDeviceSize(1) * 1024 * 1024;
	}
}

VulkanRenderer::~VulkanRenderer() {

	if(g_vulkanRenderer == this) {
		g_vulkanRenderer = nullptr;
	}

	if(isInitialized()) {
		shutdown();
	}

	// Persistent room vertex buffers can outlive the renderer on error paths; release before destroying VMA
	while(!m_persistentVertexBuffers.empty()) {
		releasePersistentVertexBuffer(**m_persistentVertexBuffers.begin());
	}

	// Textures can outlive the renderer, their images are released with the device
	for(VulkanTexture & texture : m_textures) {
		texture.releaseImage();
		texture.m_renderer = nullptr;
	}
	m_textures.clear();

	if(m_device) {

		if(m_upload.recording) {
			flushUploads();
		}

		vkDeviceWaitIdle(m_device);

		releaseSizeDependentResources();
		flushDeferredReleases();
		releaseSwapchain();
		clearRuntimeImageViews();
		clearSamplers();
		releasePostProcessResources();
		releasePipelineResources();

		for(Frame & frame : m_frames) {
			for(UploadBatch & batch : frame.uploads) {
				destroyUploadBatch(batch);
			}
			frame.uploads.clear();
		}
		flushDeferredReleases();
		for(UploadBatch & batch : m_upload.spare) {
			destroyUploadBatch(batch);
		}
		m_upload.spare.clear();

		for(VkDescriptorPool pool : m_materialDescriptorPools) {
			vkDestroyDescriptorPool(m_device, pool, nullptr);
		}
		m_materialDescriptorPools.clear();

		for(Frame & frame : m_frames) {
			releaseRing(frame.vertices);
			releaseRing(frame.indices);
			releaseRing(frame.constants);
			for(VkDescriptorPool pool : frame.descriptorPools) {
				vkDestroyDescriptorPool(m_device, pool, nullptr);
			}
			frame.descriptorPools.clear();
			vkDestroySemaphore(m_device, frame.imageAcquired, nullptr);
			vkDestroyQueryPool(m_device, frame.timestamps, nullptr);
			vkDestroyFence(m_device, frame.fence, nullptr);
			vkDestroyCommandPool(m_device, frame.commandPool, nullptr);
		}
		vkDestroyFence(m_device, m_upload.fence, nullptr);
		destroyUploadBatch(m_upload);

		if(m_allocator) {
			vmaDestroyAllocator(m_allocator);
		}

		vkDestroyDevice(m_device, nullptr);
	}

	if(m_instance) {
		if(m_surface) {
			vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
		}
		if(m_debugMessenger) {
			vkDestroyDebugUtilsMessengerEXT(m_instance, m_debugMessenger, nullptr);
		}
		vkDestroyInstance(m_instance, nullptr);
	}

}

bool VulkanRenderer::create(SDL_Window * window, int maxMSAALevel) {

	m_window = window;

	// Debug snapshot of the frame after a number of seconds, for testing without capturing the screen
	if(const char * path = std::getenv("ARX_VULKAN_SNAPSHOT")) {
		m_snapshotPath = path;
		const char * time = std::getenv("ARX_VULKAN_SNAPSHOT_TIME");
		float seconds = time ? float(std::atof(time)) : 20.f;
		m_snapshotTime = std::chrono::steady_clock::now()
		                 + std::chrono::milliseconds(static_cast<long long>(double(seconds) * 1000.0));
	}

	bool created = createInstance(window) && selectPhysicalDevice() && createDevice();
	m_hasExternalDevice = created && m_externalDevice;
	m_externalDevice = nullptr;
	if(!created || !createFrames()) {
		return false;
	}
	if(m_hasExternalDevice) {
		LogInfo << "Vulkan device created by the VR runtime";
	}

	// Multisampling of the color + depth target
	VkSampleCountFlags counts = m_properties.limits.framebufferColorSampleCounts
	                            & m_properties.limits.framebufferDepthSampleCounts;
	m_msaaSamples = VK_SAMPLE_COUNT_1_BIT;
	for(VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_8_BIT, VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT }) {
		if(int(samples) <= maxMSAALevel && (counts & samples)) {
			m_msaaSamples = samples;
			break;
		}
	}
	// VR: the window is not multisampled, but the stereo scene is (like StereoMaxSamples in Direct3D 11)
	m_stereoSamples = VK_SAMPLE_COUNT_1_BIT;
	m_stereoSampleCounts = counts;
	for(VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT }) {
		if(counts & samples) {
			m_stereoSamples = samples;
			break;
		}
	}

	// Depth with stencil for the scene effects
	for(VkFormat format : { VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT }) {
		VkFormatProperties properties;
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, format, &properties);
		if(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
			m_depthFormat = format;
			break;
		}
	}
	if(m_depthFormat == VK_FORMAT_UNDEFINED) {
		LogError << "No supported Vulkan depth/stencil format";
		return false;
	}

	if(!createSwapchain() || !createPipelineResources() || !createPostProcessResources()) {
		return false;
	}

	return true;
}

bool VulkanRenderer::createInstance(SDL_Window * window) {

	// Use the Vulkan loader that SDL loaded for the window
	PFN_vkGetInstanceProcAddr getInstanceProcAddr
		= reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
	if(!getInstanceProcAddr) {
		LogError << "Vulkan loader not available: " << SDL_GetError();
		return false;
	}
	volkInitializeCustom(getInstanceProcAddr);

	uint32_t instanceVersion = volkGetInstanceVersion();
	if(instanceVersion < VK_API_VERSION_1_1) {
		LogError << "Vulkan 1.1 not supported, the loader supports " << versionString(instanceVersion);
		return false;
	}
	m_apiVersion = std::min(instanceVersion, uint32_t(VK_API_VERSION_1_3));
	m_externalDevice = g_externalDevice;
	if(m_externalDevice) {
		m_apiVersion = std::min(m_apiVersion, m_externalDevice->getMaxApiVersion());
	}

	unsigned int count = 0;
	if(!SDL_Vulkan_GetInstanceExtensions(window, &count, nullptr)) {
		LogError << "Could not get the Vulkan surface extensions: " << SDL_GetError();
		return false;
	}
	std::vector<const char *> extensions(count);
	if(!SDL_Vulkan_GetInstanceExtensions(window, &count, extensions.data())) {
		LogError << "Could not get the Vulkan surface extensions: " << SDL_GetError();
		return false;
	}

	uint32_t available = 0;
	vkEnumerateInstanceExtensionProperties(nullptr, &available, nullptr);
	std::vector<VkExtensionProperties> availableExtensions(available);
	vkEnumerateInstanceExtensionProperties(nullptr, &available, availableExtensions.data());

	std::vector<const char *> layers;
	bool debugUtils = false;
	if(validationRequested()) {
		uint32_t layerCount = 0;
		vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
		std::vector<VkLayerProperties> availableLayers(layerCount);
		vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());
		const char * validation = "VK_LAYER_KHRONOS_validation";
		if(std::any_of(availableLayers.begin(), availableLayers.end(), [validation](const VkLayerProperties & layer) {
			return std::strcmp(layer.layerName, validation) == 0;
		})) {
			layers.push_back(validation);
			LogInfo << "Vulkan validation enabled";
		} else {
			LogWarning << "Vulkan validation layer not available";
		}
		if(hasExtension(availableExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
			extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
			debugUtils = true;
		}
	}

	VkApplicationInfo application = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
	application.pApplicationName = "Arx Libertatis";
	application.pEngineName = "Arx Libertatis";
	application.apiVersion = m_apiVersion;

	VkInstanceCreateInfo info = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	info.pApplicationInfo = &application;
	info.enabledExtensionCount = uint32_t(extensions.size());
	info.ppEnabledExtensionNames = extensions.data();
	info.enabledLayerCount = uint32_t(layers.size());
	info.ppEnabledLayerNames = layers.data();

	VkResult result = m_externalDevice ? m_externalDevice->createInstance(getInstanceProcAddr, info, m_instance)
	                                   : vkCreateInstance(&info, nullptr, &m_instance);
	if(!checkVk(result, "vkCreateInstance")) {
		m_instance = VK_NULL_HANDLE;
		return false;
	}
	volkLoadInstance(m_instance);

	if(debugUtils) {
		VkDebugUtilsMessengerCreateInfoEXT messenger = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
		messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
		                            | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
		messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
		                        | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
		                        | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
		messenger.pfnUserCallback = debugCallback;
		checkVk(vkCreateDebugUtilsMessengerEXT(m_instance, &messenger, nullptr, &m_debugMessenger),
		        "vkCreateDebugUtilsMessengerEXT");
	}

	if(!SDL_Vulkan_CreateSurface(window, m_instance, &m_surface)) {
		LogError << "Could not create the Vulkan surface: " << SDL_GetError();
		return false;
	}

	return true;
}

bool VulkanRenderer::selectPhysicalDevice() {

	uint32_t count = 0;
	vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
	std::vector<VkPhysicalDevice> devices(count);
	vkEnumeratePhysicalDevices(m_instance, &count, devices.data());

	// The VR runtime renders on the GPU the headset is connected to
	if(m_externalDevice) {
		VkPhysicalDevice required = m_externalDevice->getPhysicalDevice(m_instance);
		if(!required) {
			LogError << "The VR runtime did not select a Vulkan device";
			return false;
		}
		devices.assign(1, required);
	}

	int bestScore = 0;

	for(VkPhysicalDevice device : devices) {

		VkPhysicalDeviceProperties properties;
		vkGetPhysicalDeviceProperties(device, &properties);

		if(properties.apiVersion < VK_API_VERSION_1_1) {
			LogInfo << "Ignoring Vulkan device " << properties.deviceName << ": Vulkan 1.1 not supported";
			continue;
		}

		uint32_t extensionCount = 0;
		vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
		std::vector<VkExtensionProperties> extensions(extensionCount);
		vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data());

		if(!hasExtension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
			continue;
		}

		// Dynamic rendering: core in Vulkan 1.3, or the extension
		bool core13 = std::min(properties.apiVersion, m_apiVersion) >= VK_API_VERSION_1_3;
		bool extension = hasExtension(extensions, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)
		                 && hasExtension(extensions, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME)
		                 && hasExtension(extensions, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
		bool fdmExtension = hasExtension(extensions, VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
		VkPhysicalDeviceFragmentDensityMapFeaturesEXT fdmFeatures
			= { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT };
		VkPhysicalDeviceMultiviewFeatures multiviewFeatures
			= { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES };
		if(fdmExtension) {
			multiviewFeatures.pNext = &fdmFeatures;
		}
		VkPhysicalDeviceDynamicRenderingFeaturesKHR dynamicRendering
			= { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR };
		dynamicRendering.pNext = &multiviewFeatures;
		VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
		features.pNext = &dynamicRendering;
		if(core13 || extension) {
			vkGetPhysicalDeviceFeatures2(device, &features);
		}
		if(!dynamicRendering.dynamicRendering) {
			LogInfo << "Ignoring Vulkan device " << properties.deviceName << ": dynamic rendering not supported";
			continue;
		}

		VkPhysicalDeviceMultiviewProperties multiviewProperties
			= { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES };
		VkPhysicalDeviceProperties2 properties2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
		properties2.pNext = &multiviewProperties;
		vkGetPhysicalDeviceProperties2(device, &properties2);
		bool multiview = (multiviewFeatures.multiview == VK_TRUE && multiviewProperties.maxMultiviewViewCount >= 2);
		bool fdm = (fdmExtension && fdmFeatures.fragmentDensityMap == VK_TRUE);
		bool fdmDynamic = (fdm && fdmFeatures.fragmentDensityMapDynamic == VK_TRUE);
		bool fdmNonSubsampled = (fdm && fdmFeatures.fragmentDensityMapNonSubsampledImages == VK_TRUE);

		uint32_t familyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, nullptr);
		std::vector<VkQueueFamilyProperties> families(familyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, families.data());
		uint32_t family = familyCount;
		for(uint32_t i = 0; i < familyCount; i++) {
			VkBool32 present = VK_FALSE;
			vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_surface, &present);
			if((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
				family = i;
				break;
			}
		}
		if(family == familyCount) {
			continue;
		}

		int score = 1;
		if(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
			score = 3;
		} else if(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
			score = 2;
		}
		if(score > bestScore) {
			bestScore = score;
			m_physicalDevice = device;
			m_properties = properties;
			m_queueFamily = family;
			m_dynamicRenderingExtension = !core13;
			m_multiview = multiview;
			m_multiviewTessellation = multiview && multiviewFeatures.multiviewTessellationShader == VK_TRUE;
			m_fragmentDensityMap = fdm;
			m_fragmentDensityMapDynamic = fdmDynamic;
			m_fragmentDensityMapNonSubsampled = fdmNonSubsampled;
		}

	}

	if(!m_physicalDevice) {
		LogError << "No usable Vulkan device found";
		return false;
	}

	m_apiVersion = std::min(m_apiVersion, m_properties.apiVersion);

	return true;
}

bool VulkanRenderer::createDevice() {

	float priority = 1.f;
	VkDeviceQueueCreateInfo queue = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
	queue.queueFamilyIndex = m_queueFamily;
	queue.queueCount = 1;
	queue.pQueuePriorities = &priority;

	std::vector<const char *> extensions = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
	if(m_dynamicRenderingExtension) {
		extensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
		extensions.push_back(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);
		extensions.push_back(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
	}
	if(m_fragmentDensityMap) {
		extensions.push_back(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
	}

	// Optional features used by the effects of the Direct3D 11 renderer
	VkPhysicalDeviceFeatures supported;
	vkGetPhysicalDeviceFeatures(m_physicalDevice, &supported);
	m_features = VkPhysicalDeviceFeatures();
	m_features.samplerAnisotropy = supported.samplerAnisotropy;
	m_features.fillModeNonSolid = supported.fillModeNonSolid;
	m_features.sampleRateShading = supported.sampleRateShading;
	m_features.independentBlend = supported.independentBlend;
	m_features.imageCubeArray = supported.imageCubeArray;
	m_features.tessellationShader = supported.tessellationShader;
	m_features.textureCompressionASTC_LDR = supported.textureCompressionASTC_LDR;

	VkPhysicalDeviceFragmentDensityMapFeaturesEXT fdmFeatures
		= { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT };
	fdmFeatures.fragmentDensityMap = m_fragmentDensityMap ? VK_TRUE : VK_FALSE;
	fdmFeatures.fragmentDensityMapDynamic = m_fragmentDensityMapDynamic ? VK_TRUE : VK_FALSE;
	fdmFeatures.fragmentDensityMapNonSubsampledImages = m_fragmentDensityMapNonSubsampled ? VK_TRUE : VK_FALSE;
	VkPhysicalDeviceMultiviewFeatures multiviewFeatures
		= { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES };
	multiviewFeatures.multiview = m_multiview ? VK_TRUE : VK_FALSE;
	m_multiviewTessellation = m_multiviewTessellation && m_features.tessellationShader;
	multiviewFeatures.multiviewTessellationShader = m_multiviewTessellation ? VK_TRUE : VK_FALSE;
	VkPhysicalDeviceDynamicRenderingFeaturesKHR dynamicRendering
		= { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR };
	dynamicRendering.dynamicRendering = VK_TRUE;
	void ** featureChain = &dynamicRendering.pNext;
	if(m_multiview) {
		*featureChain = &multiviewFeatures;
		featureChain = &multiviewFeatures.pNext;
	}
	if(m_fragmentDensityMap) {
		*featureChain = &fdmFeatures;
	}
	VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	features.pNext = &dynamicRendering;
	features.features = m_features;

	VkDeviceCreateInfo info = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
	info.pNext = &features;
	info.queueCreateInfoCount = 1;
	info.pQueueCreateInfos = &queue;
	info.enabledExtensionCount = uint32_t(extensions.size());
	info.ppEnabledExtensionNames = extensions.data();

	VkResult result = m_externalDevice
	                  ? m_externalDevice->createDevice(vkGetInstanceProcAddr, m_physicalDevice, info, m_device)
	                  : vkCreateDevice(m_physicalDevice, &info, nullptr, &m_device);
	if(!checkVk(result, "vkCreateDevice")) {
		m_device = VK_NULL_HANDLE;
		return false;
	}
	volkLoadDevice(m_device);

	vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);

	if(m_dynamicRenderingExtension) {
		m_cmdBeginRendering = vkCmdBeginRenderingKHR;
		m_cmdEndRendering = vkCmdEndRenderingKHR;
	} else {
		m_cmdBeginRendering = vkCmdBeginRendering;
		m_cmdEndRendering = vkCmdEndRendering;
	}
	if(!m_cmdBeginRendering || !m_cmdEndRendering) {
		LogError << "Vulkan dynamic rendering functions not available";
		return false;
	}

	if(m_apiVersion >= VK_API_VERSION_1_2 && vkCreateRenderPass2 && vkCmdBeginRenderPass2
	   && vkCmdNextSubpass2 && vkCmdEndRenderPass2) {
		m_createRenderPass2 = vkCreateRenderPass2;
		m_cmdBeginRenderPass2 = vkCmdBeginRenderPass2;
		m_cmdNextSubpass2 = vkCmdNextSubpass2;
		m_cmdEndRenderPass2 = vkCmdEndRenderPass2;
	} else if(vkCreateRenderPass2KHR && vkCmdBeginRenderPass2KHR && vkCmdNextSubpass2KHR && vkCmdEndRenderPass2KHR) {
		m_createRenderPass2 = vkCreateRenderPass2KHR;
		m_cmdBeginRenderPass2 = vkCmdBeginRenderPass2KHR;
		m_cmdNextSubpass2 = vkCmdNextSubpass2KHR;
		m_cmdEndRenderPass2 = vkCmdEndRenderPass2KHR;
	}

	VmaVulkanFunctions functions = {};
	functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
	functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
	VmaAllocatorCreateInfo allocator = {};
	allocator.vulkanApiVersion = m_apiVersion;
	allocator.physicalDevice = m_physicalDevice;
	allocator.device = m_device;
	allocator.instance = m_instance;
	allocator.pVulkanFunctions = &functions;
	if(!checkVk(vmaCreateAllocator(&allocator, &m_allocator), "vmaCreateAllocator")) {
		return false;
	}

	return true;
}

bool VulkanRenderer::createFrames() {

	for(Frame & frame : m_frames) {

		VkCommandPoolCreateInfo pool = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
		pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		pool.queueFamilyIndex = m_queueFamily;
		if(!checkVk(vkCreateCommandPool(m_device, &pool, nullptr, &frame.commandPool), "vkCreateCommandPool")) {
			return false;
		}

		VkCommandBufferAllocateInfo commands = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		commands.commandPool = frame.commandPool;
		commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		commands.commandBufferCount = 1;
		if(!checkVk(vkAllocateCommandBuffers(m_device, &commands, &frame.commands), "vkAllocateCommandBuffers")) {
			return false;
		}

		VkFenceCreateInfo fence = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
		fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		if(!checkVk(vkCreateFence(m_device, &fence, nullptr, &frame.fence), "vkCreateFence")) {
			return false;
		}

		VkSemaphoreCreateInfo semaphore = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
		if(!checkVk(vkCreateSemaphore(m_device, &semaphore, nullptr, &frame.imageAcquired), "vkCreateSemaphore")) {
			return false;
		}

	}

	// GPU time for the performance statistics, see takeStats()
	{
		VkPhysicalDeviceProperties properties;
		vkGetPhysicalDeviceProperties(m_physicalDevice, &properties);
		uint32_t familyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, nullptr);
		std::vector<VkQueueFamilyProperties> families(familyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, families.data());
		uint32_t validBits = (m_queueFamily < familyCount) ? families[m_queueFamily].timestampValidBits : 0;
		if(validBits > 0 && properties.limits.timestampPeriod > 0.f) {
			m_timestampPeriod = double(properties.limits.timestampPeriod);
			m_timestampMask = (validBits >= 64) ? ~uint64_t(0) : (uint64_t(1) << validBits) - 1;
			for(Frame & frame : m_frames) {
				VkQueryPoolCreateInfo queries = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
				queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
				queries.queryCount = 2;
				if(!checkVk(vkCreateQueryPool(m_device, &queries, nullptr, &frame.timestamps), "vkCreateQueryPool")) {
					m_timestampPeriod = 0.0;
					break;
				}
			}
		}
	}

	VkFenceCreateInfo fence = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	if(!checkVk(vkCreateFence(m_device, &fence, nullptr, &m_upload.fence), "vkCreateFence")) {
		return false;
	}

	return createUploadBatch(m_upload);
}

bool VulkanRenderer::createUploadBatch(UploadBatch & batch) {

	VkCommandPoolCreateInfo pool = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
	pool.queueFamilyIndex = m_queueFamily;
	if(!checkVk(vkCreateCommandPool(m_device, &pool, nullptr, &batch.commandPool), "vkCreateCommandPool")) {
		return false;
	}

	VkCommandBufferAllocateInfo commands = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	commands.commandPool = batch.commandPool;
	commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	commands.commandBufferCount = 1;
	if(!checkVk(vkAllocateCommandBuffers(m_device, &commands, &batch.commands), "vkAllocateCommandBuffers")) {
		return false;
	}

	// Full-screen passes recorded with the uploads (relief maps)
	const uint32_t sets = 256;
	const VkDescriptorPoolSize sizes[] = {
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, sets },
		{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sets },
		{ VK_DESCRIPTOR_TYPE_SAMPLER, sets },
	};
	VkDescriptorPoolCreateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	info.maxSets = sets;
	info.poolSizeCount = uint32_t(std::size(sizes));
	info.pPoolSizes = sizes;
	return checkVk(vkCreateDescriptorPool(m_device, &info, nullptr, &batch.descriptorPool), "vkCreateDescriptorPool");
}

void VulkanRenderer::recycleUploadBatch(UploadBatch & batch) {

	for(const auto & [buffer, memory] : batch.staging) {
		vmaDestroyBuffer(m_allocator, buffer, memory);
	}
	batch.staging.clear();

	for(std::function<void()> & release : batch.releases) {
		release();
	}
	batch.releases.clear();

	if(batch.descriptorPool) {
		vkResetDescriptorPool(m_device, batch.descriptorPool, 0);
	}

}

void VulkanRenderer::destroyUploadBatch(UploadBatch & batch) {

	recycleUploadBatch(batch);
	vkDestroyDescriptorPool(m_device, batch.descriptorPool, nullptr);
	vkDestroyCommandPool(m_device, batch.commandPool, nullptr);
	batch.descriptorPool = VK_NULL_HANDLE;
	batch.commandPool = VK_NULL_HANDLE;
	batch.commands = VK_NULL_HANDLE;

}

bool VulkanRenderer::createSwapchain() {

	if(!PresentToWindow) {
		if(m_colorFormat == VK_FORMAT_UNDEFINED) {
			m_colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
		}
		return true;
	}

	VkSurfaceCapabilitiesKHR capabilities;
	if(!checkVk(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_surface, &capabilities),
	            "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) {
		return false;
	}

	VkExtent2D extent = capabilities.currentExtent;
	if(extent.width == std::numeric_limits<uint32_t>::max()) {
		int width = 0, height = 0;
		SDL_Vulkan_GetDrawableSize(m_window, &width, &height);
		extent.width = std::clamp(uint32_t(std::max(width, 1)), capabilities.minImageExtent.width,
		                          capabilities.maxImageExtent.width);
		extent.height = std::clamp(uint32_t(std::max(height, 1)), capabilities.minImageExtent.height,
		                           capabilities.maxImageExtent.height);
	}
	if(extent.width == 0 || extent.height == 0) {
		// Minimized - try again later
		m_swapchainDirty = true;
		return true;
	}

	if(!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
		LogError << "Vulkan swapchain images cannot be copied to";
		return false;
	}

	// The game renders gamma-encoded colors like the other backends
	uint32_t formatCount = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &formatCount, nullptr);
	std::vector<VkSurfaceFormatKHR> formats(formatCount);
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &formatCount, formats.data());
	if(formats.empty()) {
		LogError << "No Vulkan surface formats";
		return false;
	}
	VkSurfaceFormatKHR format = formats[0];
	for(VkFormat preferred : { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A8B8G8R8_UNORM_PACK32 }) {
		auto it = std::find_if(formats.begin(), formats.end(), [preferred](const VkSurfaceFormatKHR & candidate) {
			return candidate.format == preferred && candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
		});
		if(it != formats.end()) {
			format = *it;
			break;
		}
	}

	uint32_t modeCount = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_physicalDevice, m_surface, &modeCount, nullptr);
	std::vector<VkPresentModeKHR> modes(modeCount);
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_physicalDevice, m_surface, &modeCount, modes.data());
	auto hasMode = [&modes](VkPresentModeKHR mode) {
		return std::find(modes.begin(), modes.end(), mode) != modes.end();
	};
	m_presentMode = VK_PRESENT_MODE_FIFO_KHR;
	if(m_vsync == 0) {
		// Like D3D11 with tearing allowed: mailbox can still limit the frame rate to a multiple of the refresh rate,
		// as acquiring an image may wait until the presentation engine has released one
		if(hasMode(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
			m_presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
		} else if(hasMode(VK_PRESENT_MODE_MAILBOX_KHR)) {
			m_presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
		}
	} else if(m_vsync < 0 && hasMode(VK_PRESENT_MODE_FIFO_RELAXED_KHR)) {
		m_presentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
	}

	uint32_t imageCount = std::max(capabilities.minImageCount + 1, uint32_t(2));
	if(capabilities.maxImageCount != 0) {
		imageCount = std::min(imageCount, capabilities.maxImageCount);
	}

	VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	if(!(capabilities.supportedCompositeAlpha & compositeAlpha)) {
		for(VkCompositeAlphaFlagBitsKHR alpha : { VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
		                                          VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
		                                          VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR }) {
			if(capabilities.supportedCompositeAlpha & alpha) {
				compositeAlpha = alpha;
				break;
			}
		}
	}

	VkSwapchainKHR oldSwapchain = m_swapchain;

	VkSwapchainCreateInfoKHR info = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
	info.surface = m_surface;
	info.minImageCount = imageCount;
	info.imageFormat = format.format;
	info.imageColorSpace = format.colorSpace;
	info.imageExtent = extent;
	info.imageArrayLayers = 1;
	info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.preTransform = capabilities.currentTransform;
	info.compositeAlpha = compositeAlpha;
	info.presentMode = m_presentMode;
	info.clipped = VK_TRUE;
	info.oldSwapchain = oldSwapchain;

	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	if(!checkVk(vkCreateSwapchainKHR(m_device, &info, nullptr, &swapchain), "vkCreateSwapchainKHR")) {
		return false;
	}

	releaseSwapchain();
	m_swapchain = swapchain;
	m_swapchainExtent = extent;
	m_swapchainDirty = false;

	uint32_t count = 0;
	vkGetSwapchainImagesKHR(m_device, m_swapchain, &count, nullptr);
	m_swapchainImages.resize(count);
	vkGetSwapchainImagesKHR(m_device, m_swapchain, &count, m_swapchainImages.data());

	m_renderFinished.resize(count);
	for(VkSemaphore & semaphore : m_renderFinished) {
		VkSemaphoreCreateInfo semaphoreInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
		if(!checkVk(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &semaphore), "vkCreateSemaphore")) {
			return false;
		}
	}

	// The offscreen target uses the same format so that it can be resolved / copied directly
	if(m_colorFormat != format.format) {
		bool hadTargets = (m_colorTarget.image != VK_NULL_HANDLE);
		if(hadTargets) {
			releaseSizeDependentResources();
		}
		releaseRuntimeColorImageViews();
		vkDeviceWaitIdle(m_device);
		flushDeferredReleases();
		releaseStereoFramebuffers(false);
		for(const auto & entry : m_pipelines) {
			vkDestroyPipeline(m_device, entry.second, nullptr);
		}
		m_pipelines.clear();
		for(const auto & entry : m_postPipelines) {
			vkDestroyPipeline(m_device, entry.second, nullptr);
		}
		m_postPipelines.clear();
		releaseStereoRenderPasses();
		invalidateBoundState();
		m_colorFormat = format.format;
		if(hadTargets) {
			createSizeDependentResources();
		}
	}

	return true;
}

void VulkanRenderer::releaseSwapchain() {

	if(!m_swapchain) {
		return;
	}

	// The swapchain images may still be used by submitted frames
	vkDeviceWaitIdle(m_device);

	for(VkSemaphore semaphore : m_renderFinished) {
		vkDestroySemaphore(m_device, semaphore, nullptr);
	}
	m_renderFinished.clear();
	m_swapchainImages.clear();

	vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
	m_swapchain = VK_NULL_HANDLE;

}

bool VulkanRenderer::createImageTarget(ImageTarget & target, VkFormat format, VkImageUsageFlags usage,
                                       VkImageAspectFlags aspect, const Vec2i & size, VkSampleCountFlagBits samples,
                                       uint32_t layers, VkImageCreateFlags flags, uint32_t levels) {

	arx_assert(layers == 1 || layers == 2);

	VkImageCreateInfo image = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	image.flags = flags;
	image.imageType = VK_IMAGE_TYPE_2D;
	image.format = format;
	image.extent = { uint32_t(size.x), uint32_t(size.y), 1 };
	image.mipLevels = levels;
	image.arrayLayers = layers;
	image.samples = samples;
	image.tiling = VK_IMAGE_TILING_OPTIMAL;
	image.usage = usage;
	image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo allocation = {};
	allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	allocation.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
	if((usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0) {
		allocation.preferredFlags = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
	}

	if(!checkVk(vmaCreateImage(m_allocator, &image, &allocation, &target.image, &target.allocation, nullptr),
	            "vmaCreateImage")) {
		return false;
	}

	target.layers = layers;
	target.layout = VK_IMAGE_LAYOUT_UNDEFINED;

	VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	view.image = target.image;
	view.viewType = (layers > 1) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
	view.format = format;
	view.subresourceRange = { aspect, 0, levels, 0, layers };
	// The handle is undefined after a failure, it must not reach the deferred destruction in releaseImageTarget()
	if(!checkVk(vkCreateImageView(m_device, &view, nullptr, &target.view), "vkCreateImageView")) {
		target.view = VK_NULL_HANDLE;
		releaseImageTarget(target);
		return false;
	}

	if(layers > 1 && (aspect & VK_IMAGE_ASPECT_COLOR_BIT) != 0
	   && (usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) == 0) {
		for(uint32_t i = 0; i < layers; i++) {
			view.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view.subresourceRange = { aspect, 0, 1, i, 1 };
			if(!checkVk(vkCreateImageView(m_device, &view, nullptr, &target.layerViews[i]), "vkCreateImageView")) {
				target.layerViews[i] = VK_NULL_HANDLE;
				releaseImageTarget(target);
				return false;
			}
		}
	}

	return true;
}

void VulkanRenderer::releaseImageTarget(ImageTarget & target) {

	if(!target.image) {
		return;
	}

	VkDevice device = m_device;
	VmaAllocator allocator = m_allocator;
	VkImage image = target.image;
	VmaAllocation allocation = target.allocation;
	VkImageView view = target.view;
	VkImageView layerView0 = target.layerViews[0];
	VkImageView layerView1 = target.layerViews[1];
	deferRelease([device, allocator, image, allocation, view, layerView0, layerView1]() {
		if(layerView1) {
			vkDestroyImageView(device, layerView1, nullptr);
		}
		if(layerView0) {
			vkDestroyImageView(device, layerView0, nullptr);
		}
		if(view) {
			vkDestroyImageView(device, view, nullptr);
		}
		vmaDestroyImage(allocator, image, allocation);
	});

	target = ImageTarget();
}

bool VulkanRenderer::createSizeDependentResources() {

	Vec2i size = mainApp->getWindow()->getSize();
	m_size = Vec2i(std::max<s32>(size.x, 1), std::max<s32>(size.y, 1));

	if(m_colorFormat == VK_FORMAT_UNDEFINED) {
		return false;
	}

	if(!createImageTarget(m_colorTarget, m_colorFormat,
	                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                      VK_IMAGE_ASPECT_COLOR_BIT, m_size, m_msaaSamples)) {
		LogError << "Failed to create " << m_size.x << "x" << m_size.y << " Vulkan color target";
		return false;
	}

	if(!createImageTarget(m_depthTarget, m_depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
	                      VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, m_size, m_msaaSamples)) {
		LogError << "Failed to create " << m_size.x << "x" << m_size.y << " Vulkan depth target";
		return false;
	}

	// The swapchain follows the window size
	if(m_swapchainExtent.width != uint32_t(m_size.x) || m_swapchainExtent.height != uint32_t(m_size.y)) {
		m_swapchainDirty = true;
	}

	return true;
}

void VulkanRenderer::releaseSizeDependentResources() {

	endRendering();

	m_pendingClear[TargetWindow] = PendingClear();
	releaseImageTarget(m_colorTarget);
	releaseImageTarget(m_depthTarget);

	releaseSceneTargets();

}

bool VulkanRenderer::canUseMobileBloom(bool multiview) {
#ifdef __ANDROID__
	// On Android, keep m_sceneDepth transient (avoiding ~47 MB MSAA D24S8 GMEM->DRAM store), mask the held book/note
	// via the scene alpha channel, and run a 4-level quarter-res multiview bloom chain fused into final compose.
	// The scene targets do not fit the desktop bloom then, so use that one if any of the mobile passes cannot be drawn.
	return m_bloom && multiview && supportsRenderPass2() && hasMobileBloomPipelines();
#else
	ARX_UNUSED(multiview);
	return false;
#endif
}

bool VulkanRenderer::bloomDisablesFoveation() const {
#ifdef __ANDROID__
	// Bloom needs the offscreen scene pass, only foveated with non-subsampled images (see beginScene)
	return m_fragmentDensityMap && !m_fragmentDensityMapNonSubsampled;
#else
	// No mobile bloom, see canUseMobileBloom()
	return m_fragmentDensityMap;
#endif
}

bool VulkanRenderer::createSceneTargets(const Vec2i & size, VkSampleCountFlagBits samples, bool multiview,
                                        StereoPassMode passMode, bool foveated, bool subsampled) {

	releaseSceneTargets();

	uint32_t layers = multiview ? 2 : 1;
	VkImageCreateFlags createFlags = subsampled ? VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT : 0;

	bool needColor = !(passMode == StereoPassDirectResolve && samples == VK_SAMPLE_COUNT_1_BIT);
	bool needResolved = (samples != VK_SAMPLE_COUNT_1_BIT) && (passMode != StereoPassDirectResolve);

	VkImageUsageFlags colorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	if(samples != VK_SAMPLE_COUNT_1_BIT) {
		// Multisampled color is resolved in-pass and stays in tile memory on tiled GPUs
		colorUsage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
	} else if(passMode == StereoPassDirectGrading) {
		// Read as a subpass input in Subpass 1 inside tile memory, never stored to DRAM
		colorUsage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
	} else {
		colorUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
	}

	// The reflections and shadows need the surface target and the depth, the reflections also a copy of the scene
	// (see beginScene for the pass mode)
	bool reflections = reflectionsEnabled() && passMode == StereoPassDynamic;
	bool ambientOcclusion = ambientOcclusionEnabled() && passMode == StereoPassDynamic;
	bool shadows = shadowsEnabled() && passMode == StereoPassDynamic;
	bool sampledDepth = reflections || ambientOcclusion || shadows;
	bool multisampled = (samples != VK_SAMPLE_COUNT_1_BIT);
	if(reflections && !multisampled) {
		colorUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	}

	VkImageUsageFlags resolvedUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
	                                  | (reflections ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
	if(passMode == StereoPassDirectGrading) {
		resolvedUsage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
	} else {
		resolvedUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
	}

	bool mobileBloom = canUseMobileBloom(multiview);

	// Only desktop effects sample the scene stencil (see setSceneEffectsExcluded); otherwise keep depth/stencil transient
	bool sampledStencil = false;
	bool needStencil = ambientOcclusion || shadows
	                   || (m_bloom && !mobileBloom
	                       && (passMode == StereoPassOffscreen || passMode == StereoPassDynamic));
	if(needStencil) {
		VkFormatProperties depthProperties;
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, m_depthFormat, &depthProperties);
		sampledStencil = (depthProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
	}
	VkImageUsageFlags depthUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
	                               | ((sampledStencil || (sampledDepth && !multisampled))
	                                  ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
	if((needColor
	    && !createImageTarget(m_sceneColor, m_colorFormat, colorUsage, VK_IMAGE_ASPECT_COLOR_BIT, size, samples,
	                          layers, createFlags))
	   || !createImageTarget(m_sceneDepth, m_depthFormat, depthUsage,
	                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, size, samples, layers,
	                         createFlags)
	   || (needResolved
	       && !createImageTarget(m_sceneResolved, m_colorFormat, resolvedUsage, VK_IMAGE_ASPECT_COLOR_BIT, size,
	                             VK_SAMPLE_COUNT_1_BIT, layers, createFlags))) {
		LogError << "Failed to create " << size.x << "x" << size.y << " Vulkan scene targets";
		releaseSceneTargets();
		return false;
	}

	if(sampledStencil) {
		bool stencilOk = true;
		for(uint32_t i = 0; i < layers; i++) {
			VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
			view.image = m_sceneDepth.image;
			view.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view.format = m_depthFormat;
			view.subresourceRange = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, i, 1 };
			if(vkCreateImageView(m_device, &view, nullptr, &m_sceneStencilViews[i]) != VK_SUCCESS) {
				m_sceneStencilViews[i] = VK_NULL_HANDLE;
				stencilOk = false;
			}
		}
		if(!stencilOk) {
			for(VkImageView & view : m_sceneStencilViews) {
				if(view) {
					vkDestroyImageView(m_device, view, nullptr);
					view = VK_NULL_HANDLE;
				}
			}
		}
	}
	if(needStencil && !hasSceneStencilView()) {
		LogWarning << "Vulkan scene stencil cannot be sampled: the held book gets the effects";
	}

	if(sampledDepth) {
		const VkImageUsageFlags sampledColor = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		bool created = true;
		if(multisampled) {
			created = createImageTarget(m_sceneDepthResolved, m_depthFormat,
			                            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			                            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, size,
			                            VK_SAMPLE_COUNT_1_BIT, layers);
		}
		for(uint32_t i = 0; created && i < layers; i++) {
			VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
			view.image = multisampled ? m_sceneDepthResolved.image : m_sceneDepth.image;
			view.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view.format = m_depthFormat;
			view.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, i, 1 };
			if(vkCreateImageView(m_device, &view, nullptr, &m_sceneDepthViews[i]) != VK_SUCCESS) {
				m_sceneDepthViews[i] = VK_NULL_HANDLE;
				created = false;
			}
		}
		if(ambientOcclusion) {
			for(ImageTarget & target : m_aoTargets) {
				created = created && createImageTarget(target, AmbientOcclusionFormat, sampledColor,
				                                       VK_IMAGE_ASPECT_COLOR_BIT, (size + Vec2i(1)) / Vec2i(2), VK_SAMPLE_COUNT_1_BIT);
			}
		}
		// Targets that the scene shaders write next to the color, resolved like it
		auto createSurfaceTarget = [&](ImageTarget & target, ImageTarget & resolved, VkFormat format) {
			VkImageUsageFlags usage = multisampled ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
			                                          | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) : sampledColor;
			return createImageTarget(target, format, usage, VK_IMAGE_ASPECT_COLOR_BIT, size, samples, layers)
			       && (!multisampled || createImageTarget(resolved, format, sampledColor, VK_IMAGE_ASPECT_COLOR_BIT,
			                                              size, VK_SAMPLE_COUNT_1_BIT, layers));
		};
		if(reflections || shadows) {
			created = created && createSurfaceTarget(m_sceneSurface, m_sceneSurfaceResolved, SurfaceFormat);
		}
		if(shadows) {
			created = created && createSurfaceTarget(m_sceneShading, m_sceneShadingResolved, ShadingFormat);
		}
		if(reflections) {
			// Rough surfaces use at most the third level, see psReflection
			m_reflectionColorLevels = std::min(vulkanMipLevels(uint32_t(size.x), uint32_t(size.y)), uint32_t(3));
			created = created && createImageTarget(m_reflectionColor, m_colorFormat,
			                                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
			                                       | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
			                                       VK_IMAGE_ASPECT_COLOR_BIT, size, VK_SAMPLE_COUNT_1_BIT, 1, 0,
			                                       m_reflectionColorLevels);
		}
		if(!created) {
			// Draw the scene without these effects instead of not at all
			LogError << "Failed to create " << size.x << "x" << size.y
			         << " Vulkan effect targets, disabling ambient occlusion, reflections and shadows";
			m_ambientOcclusionSupported = false;
			m_reflectionsSupported = false;
			m_shadowQuality = 0;
			releaseShadowMaps();
			return createSceneTargets(size, samples, multiview, passMode, foveated, subsampled);
		}
	}

	// Bloom chain: 4 quarter-res multiview levels on Android, or 6 half-res 2D levels on desktop
	size_t bloomLevels = 0;
	if(m_bloom) {
		bloomLevels = mobileBloom ? MobileBloomLevels : BloomLevels;
		uint32_t bloomLayers = mobileBloom ? 2 : 1;
		uint32_t baseShift = mobileBloom ? 2 : 1;
		for(size_t i = 0; i < bloomLevels; i++) {
			m_bloomSizes[i] = Vec2i(std::max<s32>(size.x >> (i + baseShift), 1),
			                        std::max<s32>(size.y >> (i + baseShift), 1));
			if(!createImageTarget(m_bloomTargets[i], m_bloomFormat,
			                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			                      VK_IMAGE_ASPECT_COLOR_BIT, m_bloomSizes[i], VK_SAMPLE_COUNT_1_BIT, bloomLayers)) {
				LogError << "Failed to create " << m_bloomSizes[i].x << "x" << m_bloomSizes[i].y
				         << " Vulkan bloom target";
				releaseSceneTargets();
				return false;
			}
		}
	}

	m_sceneSize = size;
	m_sceneSamples = samples;
	m_sceneMultiview = multiview;
	m_scenePassMode = passMode;
	m_sceneFoveated = foveated;
	m_sceneSubsampled = subsampled;
	m_sceneMobileBloom = mobileBloom;
	m_sceneBloomLevels = bloomLevels;

	if(multiview) {
		const char * modeName = "offscreen";
		if(passMode == StereoPassDirectResolve) {
			modeName = "direct-resolve";
		} else if(passMode == StereoPassDirectGrading) {
			modeName = "direct-grading";
		} else if(passMode == StereoPassDynamic) {
			modeName = "dynamic";
		}
		LogInfo << "Vulkan stereo scene: " << size.x << 'x' << size.y << "x2, " << int(samples) << "x MSAA, "
		        << modeName
		        << (foveated ? (subsampled ? ", foveated (FDM)" : ", foveated (FDM, non-subsampled)") : "")
		        << (mobileBloom ? ", mobile bloom (4x quarter-res)" : "");
	}

	return true;
}

void VulkanRenderer::releaseSceneTargets() {

	if(m_inScene) {
		endRendering();
		m_inScene = false;
		invalidateBoundState();
	}

	m_pendingClear[TargetScene] = PendingClear();

	// Destroy framebuffers referencing scene views before destroying the views themselves
	releaseStereoFramebuffers(true);

	for(VkImageView * view : { &m_sceneStencilViews[0], &m_sceneStencilViews[1],
	                           &m_sceneDepthViews[0], &m_sceneDepthViews[1] }) {
		if(*view) {
			VkDevice device = m_device;
			VkImageView handle = *view;
			deferRelease([device, handle]() {
				vkDestroyImageView(device, handle, nullptr);
			});
			*view = VK_NULL_HANDLE;
		}
	}
	releaseImageTarget(m_sceneColor);
	releaseImageTarget(m_sceneDepth);
	releaseImageTarget(m_sceneResolved);
	releaseImageTarget(m_sceneSurface);
	releaseImageTarget(m_sceneSurfaceResolved);
	releaseImageTarget(m_sceneDepthResolved);
	releaseImageTarget(m_sceneShading);
	releaseImageTarget(m_sceneShadingResolved);
	releaseImageTarget(m_reflectionColor);
	for(ImageTarget & target : m_aoTargets) {
		releaseImageTarget(target);
	}
	m_reflectionColorLevels = 0;
	for(ImageTarget & target : m_bloomTargets) {
		releaseImageTarget(target);
	}
	m_sceneSize = Vec2i(0);
	m_sceneSamples = VK_SAMPLE_COUNT_1_BIT;
	m_sceneMultiview = false;
	m_scenePassMode = StereoPassDynamic;
	m_sceneFoveated = false;
	m_sceneSubsampled = false;
	m_sceneMobileBloom = false;
	m_sceneBloomLevels = 0;

}

Vec2f VulkanRenderer::targetScale() const {

	if(!m_inScene || m_size.x <= 0 || m_size.y <= 0) {
		return Vec2f(1.f);
	}

	return Vec2f(m_sceneSize) / Vec2f(m_size);
}

Rect VulkanRenderer::toTargetRect(const Rect & rect) const {

	Vec2f scale = targetScale();

	return Rect(s32(std::floor(float(rect.left) * scale.x + 0.5f)), s32(std::floor(float(rect.top) * scale.y + 0.5f)),
	            s32(std::floor(float(rect.right) * scale.x + 0.5f)),
	            s32(std::floor(float(rect.bottom) * scale.y + 0.5f)));
}

void VulkanRenderer::setSceneScale(float scale) {

	scale = std::clamp(scale, 0.25f, 1.f);
	if(scale == m_sceneScale) {
		return;
	}

	m_sceneScale = scale;

	if(!m_inScene) {
		releaseSceneTargets();
	}

}

void VulkanRenderer::beginScene() {

	if(m_inScene || !m_colorTarget.image) {
		return;
	}

	m_drawingScene = true;

	{
		// The lava animation repeats after 20 pi seconds, the frequencies of its waves are multiples of 0.1
		double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		m_effectTime = float(std::fmod(seconds, 20.0 * 3.14159265358979323846));
	}

	Vec2i size(std::max<s32>(s32(float(m_size.x) * m_sceneScale + 0.5f), 1),
	           std::max<s32>(s32(float(m_size.y) * m_sceneScale + 0.5f), 1));
	VkSampleCountFlagBits samples = m_msaaSamples;
	bool multiview = false;
	StereoPassMode passMode = StereoPassDynamic;
	bool foveated = false;
	bool subsampled = false;

	if(!m_stereoViews.empty()) {
		// The window is not multisampled in VR, the stereo scene is
		samples = VK_SAMPLE_COUNT_1_BIT;
		if(config.video.antialiasing) {
			// 2x on request (config.vr.msaaSamples): 4x costs about 4 ms per frame on Quest 3
			bool twoSamples = (config.vr.msaaSamples <= 2 && (m_stereoSampleCounts & VK_SAMPLE_COUNT_2_BIT));
			samples = twoSamples ? VK_SAMPLE_COUNT_2_BIT : m_stereoSamples;
		}
		multiview = m_multiview && m_stereoViews.size() == 2;
		if(multiview) {
			if(m_sceneScale >= 1.f) {
				m_stereoEyeSize = m_stereoSize;
			} else {
				m_stereoEyeSize = Vec2i(std::max<s32>(s32(float(m_stereoSize.x) * m_sceneScale + 0.5f), 1),
				                        std::max<s32>(s32(float(m_stereoSize.y) * m_sceneScale + 0.5f), 1));
			}
			size = m_stereoEyeSize;
			// These need the depth and most of them more color targets, which only the dynamic pass has
			if(supportsRenderPass2() && !surfaceNeeded() && !ambientOcclusionEnabled()) {
				passMode = StereoPassOffscreen;
				bool canDirect = m_stereoDirectMultiview && m_stereoDirectEyes[0] != VK_NULL_HANDLE
				                 && !m_bloom && m_sceneScale >= 1.f;
				if(canDirect) {
					bool fdmOk = !m_stereoDirectFoveated
					             || getRuntimeFdmImageView(m_stereoDirectEyes[0]) != VK_NULL_HANDLE;
					if(fdmOk && getRuntimeArrayImageView(m_stereoDirectEyes[0]) != VK_NULL_HANDLE) {
						StereoPassMode directMode = StereoPassOffscreen;
						if(m_colorGrading == 0) {
							directMode = StereoPassDirectResolve;
						} else if(m_gradingSubpassShader != VK_NULL_HANDLE) {
							directMode = StereoPassDirectGrading;
						}
						if(directMode != StereoPassOffscreen
						   && getStereoRenderPass(directMode, samples, m_stereoDirectFoveated, false)
						      != VK_NULL_HANDLE) {
							passMode = directMode;
							foveated = m_stereoDirectFoveated;
							subsampled = m_stereoDirectFoveated;
						}
					}
				}
				if(passMode == StereoPassOffscreen && (!m_bloom || canUseMobileBloom(multiview))
				   && m_stereoDirectMultiview && m_stereoDirectEyes[0] != VK_NULL_HANDLE && m_stereoDirectFoveated
				   && m_sceneScale >= 1.f && m_fragmentDensityMapNonSubsampled
				   && getRuntimeFdmImageView(m_stereoDirectEyes[0]) != VK_NULL_HANDLE
				   && getStereoRenderPass(StereoPassOffscreen, samples, true, false) != VK_NULL_HANDLE) {
					// Keep peripheral foveated shading on the 3D scene pass when mobile bloom runs offscreen
					foveated = true;
				}
			}
		} else {
			// Side-by-side stereo fallback: even width per eye
			Vec2i eye(m_stereoSize.x / s32(m_stereoViews.size()), m_stereoSize.y);
			m_stereoEyeSize = Vec2i(std::max<s32>((s32(float(eye.x) * m_sceneScale + 0.5f) + 1) / 2 * 2, 2),
			                        std::max<s32>(s32(float(eye.y) * m_sceneScale + 0.5f), 1));
			size = Vec2i(m_stereoEyeSize.x * s32(m_stereoViews.size()), m_stereoEyeSize.y);
		}
	} else if(m_sceneScale >= 1.f && !m_bloom && m_colorGrading == 0 && !surfaceNeeded()
	          && !ambientOcclusionEnabled()) {
		// The scene has its own targets for the render scale and the effects applied after it
		return;
	}
	if(size != m_sceneSize || samples != m_sceneSamples || multiview != m_sceneMultiview
	   || passMode != m_scenePassMode || foveated != m_sceneFoveated || subsampled != m_sceneSubsampled
	   || bool(m_bloomTargets[0].image) != m_bloom || bool(m_sceneSurface.image) != surfaceNeeded()
	   || bool(m_reflectionColor.image) != reflectionsEnabled() || bool(m_sceneShading.image) != shadowsEnabled()
	   || bool(m_aoTargets[0].image) != ambientOcclusionEnabled()
	   || canUseMobileBloom(multiview) != m_sceneMobileBloom) {
		if(!createSceneTargets(size, samples, multiview, passMode, foveated, subsampled)) {
			// Fall back to non-subsampled offscreen targets if direct / subsampled creation failed
			if(passMode == StereoPassDirectResolve || passMode == StereoPassDirectGrading) {
				passMode = StereoPassOffscreen;
				foveated = false;
				subsampled = false;
				if(!createSceneTargets(size, samples, multiview, passMode, foveated, subsampled)) {
					m_drawingScene = false;
					return;
				}
			} else {
				m_drawingScene = false;
				return;
			}
		}
	}

	endRendering();

	m_inScene = true;
	m_scenePassStarted = false;
	m_shadowCasters.clear();
	// No pixels without effects yet (see setSceneEffectsExcluded)
	m_pendingClear[TargetScene].stencil = true;
	m_pendingClear[TargetScene].stencilValue = 0;
	invalidateBoundState();

}

void VulkanRenderer::endScene() {

	m_drawingScene = false;

	// The stereo scene stays bound for the overlays drawn in the world, see finishStereoScene()
	if(!m_inScene || !m_stereoViews.empty()) {
		return;
	}

	flushPendingClear(TargetScene);

	// Resolves the multisampled scene, see beginRendering()
	endRendering();

	m_inScene = false;
	m_pendingClear[TargetScene] = PendingClear();
	invalidateBoundState();

	ImageTarget & scene = m_sceneResolved.image ? m_sceneResolved : m_sceneColor;

	renderShadows(scene);
	renderAmbientOcclusion(scene);
	renderReflections(scene);

	if(m_bloom) {
		renderBloom(scene);
	}

	// Upscale the scene to the window
	composeScene(scene, nullptr, VK_FORMAT_UNDEFINED, m_size, true);

	// The interface is drawn on top of the scene, with its own depth
	Clear(DepthBuffer);

}

void VulkanRenderer::deferRelease(std::function<void()> release) {

	if(!m_device) {
		return;
	}

	if(!m_frameActive && m_upload.recording) {
		// The recorded uploads may use the resources and are submitted with the next frame
		m_nextFrameReleases.push_back(std::move(release));
		return;
	}

	// Not recording: the resources were last used by the previously submitted frame
	size_t index = m_frameActive ? m_frameIndex : (m_frameIndex + FramesInFlight - 1) % FramesInFlight;
	m_frames[index].releases.push_back(std::move(release));

}

void VulkanRenderer::flushDeferredReleases() {

	for(Frame & frame : m_frames) {
		for(std::function<void()> & release : frame.releases) {
			release();
		}
		frame.releases.clear();
	}

	if(!m_upload.recording) {
		for(std::function<void()> & release : m_nextFrameReleases) {
			release();
		}
		m_nextFrameReleases.clear();
	}

}

void VulkanRenderer::beginFrame() {

	if(m_frameActive) {
		return;
	}

	Frame & frame = m_frames[m_frameIndex];

	auto waitStart = std::chrono::steady_clock::now();
	vkWaitForFences(m_device, 1, &frame.fence, VK_TRUE, std::numeric_limits<uint64_t>::max());
	m_stats.fenceWaitMilliseconds
		+= std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count();
	vkResetFences(m_device, 1, &frame.fence);

	if(frame.timed) {
		uint64_t timestamps[2];
		if(vkGetQueryPoolResults(m_device, frame.timestamps, 0, 2, sizeof(timestamps), timestamps, sizeof(uint64_t),
		                         VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
			uint64_t ticks = (timestamps[1] - timestamps[0]) & m_timestampMask;
			m_stats.gpuMilliseconds += double(ticks) * m_timestampPeriod * 1e-6;
		}
		frame.timed = false;
	}

	// Uploads submitted with the command buffer, see endFrame()
	for(UploadBatch & batch : frame.uploads) {
		recycleUploadBatch(batch);
		m_upload.spare.push_back(std::move(batch));
	}
	frame.uploads.clear();

	for(std::function<void()> & release : frame.releases) {
		release();
	}
	frame.releases.clear();
	std::swap(frame.releases, m_nextFrameReleases);

	vkResetCommandPool(m_device, frame.commandPool, 0);

	for(RingBuffer * ring : { &frame.vertices, &frame.indices, &frame.constants }) {
		ring->current = 0;
		ring->pos = 0;
	}
	for(VkDescriptorPool pool : frame.descriptorPools) {
		vkResetDescriptorPool(m_device, pool, 0);
	}
	frame.descriptorPool = 0;
	frame.constantsSets.clear();

	VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(frame.commands, &begin);

	if(frame.timestamps) {
		vkCmdResetQueryPool(frame.commands, frame.timestamps, 0, 2);
		vkCmdWriteTimestamp(frame.commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, frame.timestamps, 0);
	}

	invalidateBoundState();

	// Copies of vertex buffers made in earlier frames are gone with the ring buffer contents
	m_frameSerial++;

	m_frameActive = true;

	m_stats.beginMilliseconds
		+= std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count();

}

void VulkanRenderer::endFrame(VkSemaphore wait, VkPipelineStageFlags waitStage, VkSemaphore signal) {

	arx_assert(m_frameActive);

	endRendering();

	Frame & frame = m_frames[m_frameIndex];

	/*
	 * Textures used by this frame may have been uploaded after its commands were recorded: the uploads are submitted
	 * before them, and their staging memory is freed once the frame's fence signals. Waiting for the uploads here
	 * would also wait for everything submitted before (the queue executes in order), up to a whole frame on the GPU.
	 */
	VkCommandBuffer commandBuffers[2];
	uint32_t commandBufferCount = 0;
	if(m_upload.recording) {
		UploadBatch next;
		if(!m_upload.spare.empty()) {
			next = std::move(m_upload.spare.back());
			m_upload.spare.pop_back();
		} else if(!createUploadBatch(next)) {
			destroyUploadBatch(next);
			flushUploads();
		}
		if(m_upload.recording) {
			vkEndCommandBuffer(m_upload.commands);
			m_upload.recording = false;
			m_upload.stagingSize = 0;
			commandBuffers[commandBufferCount++] = m_upload.commands;
			UploadBatch & current = m_upload;
			frame.uploads.push_back(std::move(current));
			current = std::move(next);
			m_stats.textureUploads++;
		}
	}
	commandBuffers[commandBufferCount++] = frame.commands;

	flushRing(frame.vertices);
	flushRing(frame.indices);
	flushRing(frame.constants);

	if(frame.timestamps) {
		vkCmdWriteTimestamp(frame.commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, frame.timestamps, 1);
		frame.timed = true;
	}
	m_stats.submissions++;

	auto endStart = std::chrono::steady_clock::now();
	vkEndCommandBuffer(frame.commands);
	auto submitStart = std::chrono::steady_clock::now();
	m_stats.endCommandsMilliseconds += std::chrono::duration<double, std::milli>(submitStart - endStart).count();

	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	submit.waitSemaphoreCount = wait ? 1 : 0;
	submit.pWaitSemaphores = &wait;
	submit.pWaitDstStageMask = &waitStage;
	submit.commandBufferCount = commandBufferCount;
	submit.pCommandBuffers = commandBuffers;
	submit.signalSemaphoreCount = signal ? 1 : 0;
	submit.pSignalSemaphores = &signal;

	VkResult result = vkQueueSubmit(m_queue, 1, &submit, frame.fence);
	double submitTime = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - submitStart).count();
	m_stats.submitMilliseconds += submitTime;
	m_stats.maxSubmitMilliseconds = std::max(m_stats.maxSubmitMilliseconds, submitTime);
	if(result == VK_ERROR_DEVICE_LOST) {
		if(!m_deviceLost) {
			LogError << "Vulkan device lost";
			m_deviceLost = true;
		}
	} else {
		checkVk(result, "vkQueueSubmit");
	}

	m_frameActive = false;
	m_frameIndex = (m_frameIndex + 1) % FramesInFlight;

}

void VulkanRenderer::transition(ImageTarget & target, VkImageLayout layout, VkImageAspectFlags aspect,
                                VkPipelineStageFlags waitStage) {

	if(target.layout == layout && !isWriteLayout(layout)) {
		return;
	}

	// After submitCommands() (copies into the OpenXR images) the frame continues in a new command buffer
	beginFrame();

	LayoutSync src = srcLayoutSync(target.layout);
	if(waitStage) {
		// Chain with the semaphore wait of the submit, TOP_OF_PIPE would not be ordered after it
		src.stage = (target.layout == VK_IMAGE_LAYOUT_UNDEFINED) ? waitStage : (src.stage | waitStage);
	}
	LayoutSync dst = dstLayoutSync(layout);

	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.srcAccessMask = src.access;
	barrier.dstAccessMask = dst.access;
	barrier.oldLayout = target.layout;
	barrier.newLayout = layout;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = target.image;
	barrier.subresourceRange = { aspect, 0, 1, 0, target.layers };

	vkCmdPipelineBarrier(m_frames[m_frameIndex].commands, src.stage, dst.stage, 0, 0, nullptr, 0, nullptr, 1,
	                     &barrier);

	target.layout = layout;

}

void VulkanRenderer::flushPendingClear(RenderTargetSlot slot) {

	PendingClear & pending = m_pendingClear[slot];
	if(!pending.color && !(slot == TargetScene && hasSceneStencilView() && pending.stencil)) {
		return;
	}

	if(slot == currentTargetSlot()) {
		arx_assert(!m_renderingActive);
		beginRendering();
		endRendering();
		return;
	}

	endRendering();

	bool savedInScene = m_inScene;
	bool savedOutputActive = m_outputActive;
	m_inScene = (slot == TargetScene);
	m_outputActive = (slot == TargetOutput);

	bool hasTarget = (slot == TargetScene) ? (m_sceneDepth.image != VK_NULL_HANDLE)
	               : (slot == TargetOutput) ? (m_outputColor.image != VK_NULL_HANDLE)
	               : (m_colorTarget.image != VK_NULL_HANDLE);
	if(hasTarget) {
		beginRendering();
		endRendering();
	} else {
		pending = PendingClear();
	}

	m_inScene = savedInScene;
	m_outputActive = savedOutputActive;

}

void VulkanRenderer::beginRendering() {

	if(m_renderingActive || !m_colorTarget.image) {
		return;
	}

	beginFrame();

	if(m_inScene) {
		// The scene must stay a single pass: resuming it would discard the multisampled color and clear the depth
		arx_assert(!m_scenePassStarted);
	}

	// Multiview stereo scene uses VkRenderPass2 (correlatedViewMasks + optional direct-to-swapchain & XR_FB_foveation)
	if(m_inScene && m_scenePassMode != StereoPassDynamic) {
		bool direct = (m_scenePassMode == StereoPassDirectResolve || m_scenePassMode == StereoPassDirectGrading);
		VkImageView swapchainView = VK_NULL_HANDLE;
		VkImageView fdmView = VK_NULL_HANDLE;
		if(direct) {
			swapchainView = getRuntimeArrayImageView(m_stereoDirectEyes[0]);
		}
		if(m_sceneFoveated && m_stereoDirectEyes[0] != VK_NULL_HANDLE) {
			fdmView = getRuntimeFdmImageView(m_stereoDirectEyes[0]);
		}
		if(direct && (!swapchainView || (m_sceneFoveated && !fdmView))) {
			return;
		}

		bool useFdm = m_sceneFoveated && (fdmView != VK_NULL_HANDLE);
		bool storeStencil = (m_scenePassMode == StereoPassOffscreen && hasSceneStencilView());
		VkRenderPass renderPass = getStereoRenderPass(m_scenePassMode, m_sceneSamples, useFdm, storeStencil);
		VkFramebuffer framebuffer = VK_NULL_HANDLE;
		if(renderPass) {
			VkImageView attachments[5] = {};
			uint32_t attachmentCount = 0;
			bool msaa = (m_sceneSamples != VK_SAMPLE_COUNT_1_BIT);
			if(m_scenePassMode == StereoPassDirectResolve) {
				if(msaa) {
					attachments[attachmentCount++] = m_sceneColor.view;
					attachments[attachmentCount++] = m_sceneDepth.view;
					attachments[attachmentCount++] = swapchainView;
				} else {
					attachments[attachmentCount++] = swapchainView;
					attachments[attachmentCount++] = m_sceneDepth.view;
				}
			} else if(m_scenePassMode == StereoPassDirectGrading) {
				attachments[attachmentCount++] = m_sceneColor.view;
				attachments[attachmentCount++] = m_sceneDepth.view;
				if(msaa) {
					attachments[attachmentCount++] = m_sceneResolved.view;
				}
				attachments[attachmentCount++] = swapchainView;
			} else {
				attachments[attachmentCount++] = m_sceneColor.view;
				attachments[attachmentCount++] = m_sceneDepth.view;
				if(msaa) {
					attachments[attachmentCount++] = m_sceneResolved.view;
				}
			}
			if(useFdm) {
				attachments[attachmentCount++] = fdmView;
			}

			framebuffer = getStereoFramebuffer(renderPass, attachments, attachmentCount, m_sceneSize);
		}
		if(!framebuffer) {
			if(direct) {
				return;
			}
			// StereoPassOffscreen targets are identical to StereoPassDynamic: fall through to dynamic rendering
		} else {
			bool msaa = (m_sceneSamples != VK_SAMPLE_COUNT_1_BIT);
			PendingClear pending = m_pendingClear[TargetScene];
			m_pendingClear[TargetScene] = PendingClear();

			VkClearValue clearValues[2] = {};
			if(pending.color) {
				clearValues[0].color = pending.colorValue;
			}
			if(m_sceneMobileBloom) {
				// Alpha = 0 marks normal scene pixels eligible for bloom; held book/note writes alpha = 1
				clearValues[0].color.float32[3] = 0.f;
			}
			clearValues[1].depthStencil = { pending.depth ? pending.depthValue : 1.f,
			                                pending.stencil ? pending.stencilValue : 0u };

			VkRenderPassBeginInfo beginInfo = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
			beginInfo.renderPass = renderPass;
			beginInfo.framebuffer = framebuffer;
			beginInfo.renderArea = { { 0, 0 }, { uint32_t(m_sceneSize.x), uint32_t(m_sceneSize.y) } };
			beginInfo.clearValueCount = 2;
			beginInfo.pClearValues = clearValues;

			VkSubpassBeginInfo subpassBegin = { VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO };
			subpassBegin.contents = VK_SUBPASS_CONTENTS_INLINE;
			m_cmdBeginRenderPass2(m_frames[m_frameIndex].commands, &beginInfo, &subpassBegin);

			if(m_sceneColor.image) {
				m_sceneColor.layout = (m_scenePassMode == StereoPassDirectGrading && !msaa)
				                      ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				                      : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			}
			m_sceneDepth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			if(m_sceneResolved.image) {
				m_sceneResolved.layout = (m_scenePassMode == StereoPassDirectGrading)
				                         ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				                         : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			}

			m_activeStereoRenderPass = renderPass;
			m_activeStereoFoveated = useFdm;
			m_activeStereoSubpass = 0;
			m_activeStereoSubpassCount = (m_scenePassMode == StereoPassDirectGrading) ? 2u : 1u;
			m_scenePassStarted = true;
			m_renderingActive = true;
			return;
		}
	}

	// The 3D scene has its own targets (see beginScene), the VR interface layer too (see setOutputTargetActive)
	bool output = !m_inScene && m_outputActive;
	RenderTargetSlot slot = currentTargetSlot();
	ImageTarget & colorTarget = m_inScene ? m_sceneColor : output ? m_outputColor : m_colorTarget;
	ImageTarget & depthTarget = m_inScene ? m_sceneDepth : output ? m_outputDepth : m_depthTarget;
	ImageTarget & resolveTarget = m_inScene ? m_sceneResolved : m_outputResolved;
	Vec2i size = m_inScene ? m_sceneSize : output ? m_outputSize : m_size;
	bool resolve = (m_inScene || output) && resolveTarget.image;
	bool surface = m_inScene && m_sceneSurface.image;
	bool resolveSurface = surface && m_sceneSurfaceResolved.image;
	bool shading = surface && m_sceneShading.image;
	bool resolveDepth = m_inScene && m_sceneDepthResolved.image;

	VkImageLayout colorOldLayout = colorTarget.layout;
	VkImageLayout depthOldLayout = depthTarget.layout;

	// Batch layout transitions and cross-frame WAW/RAW barriers for single-buffered attachments
	VkImageMemoryBarrier barriers[8];
	uint32_t barrierCount = 0;
	VkPipelineStageFlags srcStage = 0;
	VkPipelineStageFlags dstStage = 0;
	auto addTransition = [&](ImageTarget & target, VkImageLayout newLayout, VkImageAspectFlags aspect) {
		if(target.layout == newLayout && !isWriteLayout(newLayout)) {
			return;
		}
		LayoutSync src = srcLayoutSync(target.layout);
		LayoutSync dst = dstLayoutSync(newLayout);
		srcStage |= src.stage;
		dstStage |= dst.stage;
		VkImageMemoryBarrier & barrier = barriers[barrierCount++];
		barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
		barrier.srcAccessMask = src.access;
		barrier.dstAccessMask = dst.access;
		barrier.oldLayout = target.layout;
		barrier.newLayout = newLayout;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = target.image;
		barrier.subresourceRange = { aspect, 0, 1, 0, target.layers };
		target.layout = newLayout;
	};
	addTransition(colorTarget, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	addTransition(depthTarget, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
	              VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
	if(resolve) {
		addTransition(resolveTarget, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	}
	if(surface) {
		addTransition(m_sceneSurface, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	}
	if(resolveSurface) {
		addTransition(m_sceneSurfaceResolved, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	}
	if(shading) {
		addTransition(m_sceneShading, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	}
	if(shading && resolveSurface) {
		addTransition(m_sceneShadingResolved, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	}
	if(resolveDepth) {
		addTransition(m_sceneDepthResolved, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		              VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
		// Resolves are color attachment writes, also for depth
		dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		barriers[barrierCount - 1].dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	}
	if(barrierCount > 0) {
		if(srcStage != VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) {
			srcStage &= ~VkPipelineStageFlags(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
		}
		vkCmdPipelineBarrier(m_frames[m_frameIndex].commands, srcStage, dstStage, 0, 0, nullptr, 0, nullptr,
		                     barrierCount, barriers);
	}

	PendingClear pending = m_pendingClear[slot];
	m_pendingClear[slot] = PendingClear();

	// The multisampled scene is resolved in-pass and never resumed; output color can be resumed after captureHeldPanel
	bool colorTransient = m_inScene && resolve;
	// Scene depth without bloom and UI depth are transient (never stored); never LOAD_OP_LOAD a discarded target
	// Reflections, shadows and ambient occlusion read the depth, with MSAA the resolved one
	bool storeSceneDepth = hasSceneStencilView() || (m_sceneDepthViews[0] && !resolveDepth);
	bool depthTransient = (m_inScene && !storeSceneDepth) || output;

	VkRenderingAttachmentInfoKHR colors[3] = {
		{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR },
		{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR },
		{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR }
	};
	VkRenderingAttachmentInfoKHR & color = colors[0];
	color.imageView = colorTarget.view;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	if(pending.color) {
		color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		color.clearValue.color = pending.colorValue;
		if(m_inScene && m_sceneMobileBloom) {
			color.clearValue.color.float32[3] = 0.f;
		}
	} else if(m_inScene && m_sceneMobileBloom) {
		color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		color.clearValue.color = { { 0.f, 0.f, 0.f, 0.f } };
	} else if(colorTransient || colorOldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
		color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	} else {
		color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	}
	color.storeOp = colorTransient ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
	if(resolve) {
		// Resolving while rendering keeps the samples in tile memory on tiled GPUs
		color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
		color.resolveImageView = resolveTarget.view;
		color.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}
	if(surface) {
		// The scene is a single pass, nothing is reflective yet
		VkRenderingAttachmentInfoKHR & attachment = colors[1];
		attachment.imageView = m_sceneSurface.view;
		attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		attachment.storeOp = resolveSurface ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
		if(resolveSurface) {
			attachment.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
			attachment.resolveImageView = m_sceneSurfaceResolved.view;
			attachment.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}
		if(shading) {
			colors[2] = attachment;
			colors[2].imageView = m_sceneShading.view;
			colors[2].resolveImageView = m_sceneShadingResolved.view;
		}
	}

	VkRenderingAttachmentInfoKHR depth = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
	depth.imageView = depthTarget.view;
	depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	depth.storeOp = depthTransient ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;

	// Pair depth and stencil CLEAR together on packed D24S8 to keep tile fast-clear and full-tile discard on Adreno
	bool clearDepthStencil = depthTransient || m_inScene || pending.depth || pending.stencil
	                         || depthOldLayout == VK_IMAGE_LAYOUT_UNDEFINED;
	if(clearDepthStencil) {
		depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		depth.clearValue.depthStencil = { pending.depth ? pending.depthValue : 1.f,
		                                  pending.stencil ? pending.stencilValue : 0 };
	} else {
		depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	}

	if(resolveDepth) {
		// The only mode that is always supported. Resolving the stencil as well does not need independent resolves.
		depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
		depth.resolveImageView = m_sceneDepthResolved.view;
		depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	}

	VkRenderingAttachmentInfoKHR stencil = depth;

	VkRenderingInfoKHR info = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
	info.renderArea = { { 0, 0 }, { uint32_t(size.x), uint32_t(size.y) } };
	// Per Vulkan spec, layerCount must be 1 when viewMask is non-zero
	info.layerCount = 1;
	info.viewMask = (m_inScene && m_sceneMultiview) ? 0x3u : 0u;
	info.colorAttachmentCount = shading ? 3 : surface ? 2 : 1;
	info.pColorAttachments = colors;
	info.pDepthAttachment = &depth;
	info.pStencilAttachment = &stencil;

	m_cmdBeginRendering(m_frames[m_frameIndex].commands, &info);

	if(m_inScene) {
		m_scenePassStarted = true;
	}
	m_renderingActive = true;

}

void VulkanRenderer::endRendering() {

	if(!m_renderingActive) {
		return;
	}

	if(m_activeStereoRenderPass != VK_NULL_HANDLE) {
		VkCommandBuffer commands = m_frames[m_frameIndex].commands;
		VkSubpassEndInfo subpassEnd = { VK_STRUCTURE_TYPE_SUBPASS_END_INFO };
		if(m_activeStereoSubpass + 1 < m_activeStereoSubpassCount) {
			VkSubpassBeginInfo subpassBegin = { VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO };
			subpassBegin.contents = VK_SUBPASS_CONTENTS_INLINE;
			while(m_activeStereoSubpass + 1 < m_activeStereoSubpassCount) {
				m_cmdNextSubpass2(commands, &subpassBegin, &subpassEnd);
				m_activeStereoSubpass++;
			}
		}
		m_cmdEndRenderPass2(commands, &subpassEnd);
		m_activeStereoRenderPass = VK_NULL_HANDLE;
		m_activeStereoFoveated = false;
		m_activeStereoSubpass = 0;
		m_activeStereoSubpassCount = 0;
	} else {
		m_cmdEndRendering(m_frames[m_frameIndex].commands);
	}

	m_renderingActive = false;

}

void VulkanRenderer::initialize() {

	arx_assert(m_device);

	const char * type = "other";
	switch(m_properties.deviceType) {
		case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: type = "discrete"; break;
		case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: type = "integrated"; break;
		case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: type = "virtual"; break;
		case VK_PHYSICAL_DEVICE_TYPE_CPU: type = "CPU"; break;
		default: break;
	}

	std::string version = versionString(m_apiVersion);
	LogInfo << "Using Vulkan " << version << (m_dynamicRenderingExtension ? " with VK_KHR_dynamic_rendering" : "");
	CrashHandler::setVariable("Vulkan version", version);

	LogInfo << " ├─ Device: " << m_properties.deviceName << " (" << type << ", driver "
	        << versionString(m_properties.driverVersion) << ")";
	CrashHandler::setVariable("Vulkan device", m_properties.deviceName);

	const char * presentMode = "FIFO";
	switch(m_presentMode) {
		case VK_PRESENT_MODE_MAILBOX_KHR: presentMode = "mailbox"; break;
		case VK_PRESENT_MODE_IMMEDIATE_KHR: presentMode = "immediate"; break;
		case VK_PRESENT_MODE_FIFO_RELAXED_KHR: presentMode = "FIFO relaxed"; break;
		default: break;
	}
	LogInfo << " ├─ Swapchain: " << m_swapchainImages.size() << " images, " << string_VkFormat(m_colorFormat)
	        << ", " << presentMode << ", depth " << string_VkFormat(m_depthFormat);

	VkPhysicalDeviceMemoryProperties memory;
	vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memory);
	uint64_t totalVRAM = 0;
	for(uint32_t i = 0; i < memory.memoryHeapCount; i++) {
		if(memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
			totalVRAM += memory.memoryHeaps[i].size;
		}
	}
	LogInfo << " ├─ MSAA: " << int(m_msaaSamples) << "x, VR scene " << int(m_stereoSamples) << "x"
	        << (m_multiview ? ", multiview" : "")
	        << (supportsRenderPass2() ? ", renderpass2" : "")
	        << (m_fragmentDensityMap
	            ? (m_fragmentDensityMapDynamic
	               ? (m_fragmentDensityMapNonSubsampled ? ", FDM (dynamic, non-subsampled)" : ", FDM (dynamic)")
	               : (m_fragmentDensityMapNonSubsampled ? ", FDM (fixed, non-subsampled)" : ", FDM (fixed)"))
	            : "");
	LogInfo << " └─ VRAM: " << (totalVRAM / 1024 / 1024) << " MiB";
	CrashHandler::setVariable("VRAM size", totalVRAM);

	credits::setLibraryCredits("graphics", "Vulkan " + version);

	m_maximumSupportedAnisotropy = m_features.samplerAnisotropy ? m_properties.limits.maxSamplerAnisotropy : 1.f;
	setMaxAnisotropy(float(config.video.maxAnisotropicFiltering));

}

void VulkanRenderer::beforeResize(bool wasOrIsFullscreen) {
	// The targets are recreated in afterResize(), no need to shut down
	ARX_UNUSED(wasOrIsFullscreen);
}

void VulkanRenderer::afterResize() {

	if(!isInitialized()) {
		reinit();
		return;
	}

	Vec2i size = mainApp->getWindow()->getSize();
	if(size == m_size || size.x <= 0 || size.y <= 0) {
		return;
	}

	releaseSizeDependentResources();

	createSizeDependentResources();

}

void VulkanRenderer::reinit() {

	arx_assert(!isInitialized());

	if(!m_colorTarget.image) {
		createSizeDependentResources();
	}

	m_hasMSAA = false;

	m_TextureStages.resize(TextureStageCount);
	for(size_t i = 0; i < m_TextureStages.size(); ++i) {
		m_TextureStages[i] = std::make_unique<VulkanTextureStage>(this, unsigned(i));
	}

	// Clear screen
	Clear(ColorBuffer | DepthBuffer);

	onRendererInit();

}

void VulkanRenderer::shutdown() {

	arx_assert(isInitialized());

	onRendererShutdown();

	m_TextureStages.clear();

	m_maximumAnisotropy = 1.f;
	m_maximumSupportedAnisotropy = 1.f;

}

void VulkanRenderer::SetViewMatrix(const glm::mat4x4 & matView) {
	m_view = matView;
	m_modelToWorldDirty = true;
	m_stereoVSCache[0].frame = 0;
}

void VulkanRenderer::SetProjectionMatrix(const glm::mat4x4 & matProj) {
	m_projection = matProj;
	m_modelToWorldDirty = true;
	m_stereoVSCache[0].frame = 0;
}

void VulkanRenderer::ReleaseAllTextures() {
	for(VulkanTexture & texture : m_textures) {
		texture.destroy();
	}
}

void VulkanRenderer::RestoreAllTextures() {
	for(VulkanTexture & texture : m_textures) {
		texture.restore();
	}
}

void VulkanRenderer::reloadColorKeyTextures() {
	for(VulkanTexture & texture : m_textures) {
		if(texture.hasColorKey()) {
			texture.restore();
		}
	}
}

Texture * VulkanRenderer::createTexture() {
	VulkanTexture * texture = new VulkanTexture(this);
	m_textures.push_back(*texture);
	return texture;
}

void VulkanRenderer::onTextureDestroyed(VulkanTexture * texture) {
	for(size_t i = 0; i < getTextureStageCount(); i++) {
		VulkanTextureStage * stage = GetTextureStage(i);
		if(stage->m_texture == texture) {
			stage->m_texture = nullptr;
		}
	}
}

void VulkanRenderer::SetViewport(const Rect & viewport) {
	m_viewport = viewport;
	m_viewportValid = false;
	m_modelToWorldDirty = true;
	m_stereoVSCache[0].frame = 0;
}

void VulkanRenderer::SetScissor(const Rect & rect) {
	m_scissor = rect;
	m_scissorValid = false;
}

void VulkanRenderer::Clear(BufferFlags bufferFlags, Color clearColor, float clearDepth, size_t nrects,
                           Rect * rect) {

	if(!m_colorTarget.image || !(bufferFlags & (ColorBuffer | DepthBuffer))) {
		return;
	}

	if(nrects != 0 && stereoActive()) {
		/*
		 * Screen rectangles do not map to the stereo views, and clearing the whole target instead would erase the
		 * scene (cinematic borders clear the depth buffer to 0). These are only used for letterboxing.
		 */
		return;
	}

	// Defer full-target clears outside an active pass so beginRendering() folds them into VK_ATTACHMENT_LOAD_OP_CLEAR
	if(nrects == 0 && !m_renderingActive) {
		PendingClear & pending = m_pendingClear[currentTargetSlot()];
		if(bufferFlags & ColorBuffer) {
			Color4f color(clearColor);
			pending.color = true;
			pending.colorValue = { { color.r, color.g, color.b, color.a } };
		}
		if(bufferFlags & DepthBuffer) {
			pending.depth = true;
			pending.depthValue = clearDepth;
			pending.stencil = true;
			pending.stencilValue = 0;
		}
		return;
	}

	Vec2i size = targetSize();
	Rect bounds(size.x, size.y);

	std::vector<VkClearRect> rects;
	if(nrects == 0) {
		rects.push_back({ { { 0, 0 }, { uint32_t(size.x), uint32_t(size.y) } }, 0, 1 });
	} else {
		rects.reserve(nrects);
		for(size_t i = 0; i < nrects; i++) {
			// The rectangles are in window pixels, also for the scaled scene
			Rect r = toTargetRect(rect[i]) & bounds;
			if(r.isValid() && r.width() > 0 && r.height() > 0) {
				rects.push_back({ { { r.left, r.top }, { uint32_t(r.width()), uint32_t(r.height()) } }, 0, 1 });
			}
		}
	}

	if(rects.empty()) {
		return;
	}

	beginRendering();
	if(!m_renderingActive) {
		return;
	}

	Color4f color(clearColor);

	VkClearAttachment attachments[2];
	uint32_t count = 0;
	if(bufferFlags & ColorBuffer) {
		VkClearAttachment & attachment = attachments[count++];
		attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		attachment.colorAttachment = 0;
		attachment.clearValue.color = { { color.r, color.g, color.b,
		                                  (m_inScene && m_sceneMobileBloom) ? 0.f : color.a } };
	}
	if(bufferFlags & DepthBuffer) {
		VkClearAttachment & attachment = attachments[count++];
		attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
		attachment.colorAttachment = 0;
		attachment.clearValue.depthStencil = { clearDepth, 0 };
	}

	vkCmdClearAttachments(m_frames[m_frameIndex].commands, count, attachments, uint32_t(rects.size()), rects.data());

}

void VulkanRenderer::SetFogColor(Color color) {
	m_fogColor = Color4f(color);
}

void VulkanRenderer::SetFogParams(float fogStart, float fogEnd) {
	m_fogStart = fogStart;
	m_fogEnd = fogEnd;
}

void VulkanRenderer::SetAntialiasing(bool enable) {

	if(enable && !config.video.antialiasing) {
		return;
	}

	// The window is not multisampled in VR, but the stereo scene is
	if(m_msaaSamples == VK_SAMPLE_COUNT_1_BIT && m_stereoSamples == VK_SAMPLE_COUNT_1_BIT) {
		return;
	}

	// Like Direct3D 11, triangles are always multisampled when rendering to a multisampled target,
	// this only changes how alpha cutouts are handled.
	m_hasMSAA = enable;
}

void VulkanRenderer::SetFillMode(FillMode mode) {
	m_wireframe = (mode == FillWireframe) && m_features.fillModeNonSolid;
}

void VulkanRenderer::setMaxAnisotropy(float value) {

	float maxAnisotropy = std::clamp(value, 1.f, m_maximumSupportedAnisotropy);
	if(m_maximumAnisotropy == maxAnisotropy) {
		return;
	}

	m_maximumAnisotropy = maxAnisotropy;

	clearSamplers();

}

VkCommandBuffer VulkanRenderer::beginUpload() {

	if(!m_upload.recording) {
		vkResetCommandPool(m_device, m_upload.commandPool, 0);
		VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
		begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(m_upload.commands, &begin);
		m_upload.recording = true;
	}

	return m_upload.commands;
}

void * VulkanRenderer::createStagingBuffer(VkDeviceSize size, VkBuffer & buffer) {

	// Don't let the staging memory grow while loading levels without presenting frames
	if(m_upload.recording && m_upload.stagingSize + size > MaxPendingUploadSize) {
		flushUploads();
	}

	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	info.size = size;
	info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	VmaAllocationCreateInfo allocation = {};
	allocation.usage = VMA_MEMORY_USAGE_AUTO;
	allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VmaAllocation memory = VK_NULL_HANDLE;
	VmaAllocationInfo allocationInfo = {};
	if(!checkVk(vmaCreateBuffer(m_allocator, &info, &allocation, &buffer, &memory, &allocationInfo),
	            "vmaCreateBuffer")) {
		return nullptr;
	}

	m_upload.staging.emplace_back(buffer, memory);
	m_upload.stagingSize += size;

	return allocationInfo.pMappedData;
}

void VulkanRenderer::flushUploads() {

	if(!m_upload.recording) {
		return;
	}

	vkEndCommandBuffer(m_upload.commands);
	m_upload.recording = false;
	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &m_upload.commands;

	VkResult result = vkQueueSubmit(m_queue, 1, &submit, m_upload.fence);
	if(result == VK_SUCCESS) {
		vkWaitForFences(m_device, 1, &m_upload.fence, VK_TRUE, std::numeric_limits<uint64_t>::max());
		vkResetFences(m_device, 1, &m_upload.fence);
	} else if(result == VK_ERROR_DEVICE_LOST) {
		if(!m_deviceLost) {
			LogError << "Vulkan device lost";
			m_deviceLost = true;
		}
		vkDeviceWaitIdle(m_device);
	} else {
		checkVk(result, "vkQueueSubmit");
		vkDeviceWaitIdle(m_device);
	}

	recycleUploadBatch(m_upload);
	m_upload.stagingSize = 0;

}

VkDescriptorSet VulkanRenderer::allocateUploadDescriptorSet(VkDescriptorSetLayout layout) {

	for(int attempt = 0; attempt < 2; attempt++) {
		VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		info.descriptorPool = m_upload.descriptorPool;
		info.descriptorSetCount = 1;
		info.pSetLayouts = &layout;
		VkDescriptorSet set = VK_NULL_HANDLE;
		VkResult result = vkAllocateDescriptorSets(m_device, &info, &set);
		if(result == VK_SUCCESS) {
			return set;
		}
		if(result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) {
			checkVk(result, "vkAllocateDescriptorSets");
			return VK_NULL_HANDLE;
		}
		// The pool is full: execute the recorded uploads, which frees their descriptor sets
		flushUploads();
	}

	return VK_NULL_HANDLE;

}

VkSampler VulkanRenderer::getSampler(TextureStage::WrapMode wrapMode, TextureStage::FilterMode minFilter,
                                     TextureStage::FilterMode magFilter, bool mipmaps, float lodBias) {

	unsigned anisotropy = 1;
	if(mipmaps && minFilter == TextureStage::FilterLinear) {
		anisotropy = unsigned(m_maximumAnisotropy);
	}

	float maxBias = m_properties.limits.maxSamplerLodBias;
	#ifdef __ANDROID__
	// Clamp extreme negative LOD bias (e.g. -2.2f on POLY_LATE_MIP NPCs) to avoid mip-0 texture stalls and VR shimmer
	float minBias = std::max(-maxBias, -0.5f);
	#else
	float minBias = -maxBias;
	#endif
	lodBias = std::clamp(lodBias, minBias, maxBias);
	if(lodBias == 0.f) {
		lodBias = 0.f;
	}

	uint32_t biasBits;
	std::memcpy(&biasBits, &lodBias, sizeof(biasBits));

	uint64_t key = uint64_t(wrapMode) | (uint64_t(minFilter) << 2) | (uint64_t(magFilter) << 3)
	               | (uint64_t(mipmaps) << 4) | (uint64_t(anisotropy) << 8) | (uint64_t(biasBits) << 32);

	auto it = m_samplers.find(key);
	if(it != m_samplers.end()) {
		return it->second;
	}

	static const VkSamplerAddressMode arxToVkWrapMode[] = {
		VK_SAMPLER_ADDRESS_MODE_REPEAT,          // WrapRepeat
		VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, // WrapMirror
		VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE    // WrapClamp
	};

	VkSamplerCreateInfo info = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	info.magFilter = (magFilter == TextureStage::FilterLinear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	info.minFilter = (minFilter == TextureStage::FilterLinear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	// OpenGL uses GL_*_MIPMAP_LINEAR for mipmapped textures
	info.mipmapMode = mipmaps ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	info.addressModeU = info.addressModeV = info.addressModeW = arxToVkWrapMode[wrapMode];
	info.mipLodBias = lodBias;
	info.anisotropyEnable = (anisotropy > 1) ? VK_TRUE : VK_FALSE;
	info.maxAnisotropy = float(anisotropy);
	info.compareOp = VK_COMPARE_OP_NEVER;
	info.minLod = 0.f;
	info.maxLod = mipmaps ? VK_LOD_CLAMP_NONE : 0.f;
	info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;

	VkSampler sampler = VK_NULL_HANDLE;
	if(!checkVk(vkCreateSampler(m_device, &info, nullptr, &sampler), "vkCreateSampler")) {
		return VK_NULL_HANDLE;
	}

	m_samplers.emplace(key, sampler);
	return sampler;
}

void VulkanRenderer::clearSamplers() {

	m_samplerGeneration++;
	m_defaultSampler = VK_NULL_HANDLE;

	clearMaterialDescriptors();

	if(m_samplers.empty()) {
		return;
	}

	VkDevice device = m_device;
	std::vector<VkSampler> samplers;
	samplers.reserve(m_samplers.size());
	for(const auto & entry : m_samplers) {
		samplers.push_back(entry.second);
	}
	m_samplers.clear();

	deferRelease([device, samplers]() {
		for(VkSampler sampler : samplers) {
			vkDestroySampler(device, sampler, nullptr);
		}
	});

}

Renderer::AlphaCutoutAntialising VulkanRenderer::getMaxSupportedAlphaCutoutAntialiasing() const {
	return m_features.sampleRateShading ? CrispAlphaCutoutAA : FuzzyAlphaCutoutAA;
}

std::unique_ptr<VertexBuffer<TexturedVertex>> VulkanRenderer::createVertexBufferTL(size_t capacity,
                                                                                   BufferUsage usage) {
	return std::make_unique<VulkanVertexBuffer<TexturedVertex>>(this, capacity, usage);
}

std::unique_ptr<VertexBuffer<SMY_VERTEX>> VulkanRenderer::createVertexBuffer(size_t capacity, BufferUsage usage) {
	return std::make_unique<VulkanVertexBuffer<SMY_VERTEX>>(this, capacity, usage);
}

std::unique_ptr<VertexBuffer<SMY_VERTEX3>> VulkanRenderer::createVertexBuffer3(size_t capacity,
                                                                               BufferUsage usage) {
	return std::make_unique<VulkanVertexBuffer<SMY_VERTEX3>>(this, capacity, usage);
}

bool VulkanRenderer::allocate(RingBuffer & ring, VkDeviceSize size, VkDeviceSize alignment,
                              RingAllocation & allocation) {

	m_stats.uploadedMegabytes += double(size) / (1024.0 * 1024.0);

	VkDeviceSize offset = (ring.pos + alignment - 1) / alignment * alignment;
	if(ring.current >= ring.chunks.size() || offset + size > ring.chunks[ring.current].size) {

		// Continue in the next chunk, add one if needed
		if(ring.current < ring.chunks.size()) {
			ring.current++;
		}
		while(ring.current < ring.chunks.size() && ring.chunks[ring.current].size < size) {
			ring.current++;
		}
		if(ring.current == ring.chunks.size()) {
			RingBuffer::Chunk chunk;
			chunk.size = std::max(ring.chunkSize, size);
			VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
			info.size = chunk.size;
			info.usage = ring.usage;
			info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			VmaAllocationCreateInfo create = {};
			create.usage = VMA_MEMORY_USAGE_AUTO;
			create.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
			VmaAllocationInfo allocationInfo = {};
			if(!checkVk(vmaCreateBuffer(m_allocator, &info, &create, &chunk.buffer, &chunk.allocation,
			                            &allocationInfo), "vmaCreateBuffer")) {
				return false;
			}
			chunk.data = static_cast<u8 *>(allocationInfo.pMappedData);
			ring.chunks.push_back(chunk);
		}

		offset = 0;
	}

	RingBuffer::Chunk & chunk = ring.chunks[ring.current];
	allocation.buffer = chunk.buffer;
	allocation.offset = offset;
	allocation.data = chunk.data + offset;
	ring.pos = offset + size;

	return true;
}

void VulkanRenderer::flushRing(RingBuffer & ring) {
	// Does nothing for host-coherent memory
	for(size_t i = 0; i < ring.current && i < ring.chunks.size(); i++) {
		vmaFlushAllocation(m_allocator, ring.chunks[i].allocation, 0, VK_WHOLE_SIZE);
	}
	if(ring.current < ring.chunks.size() && ring.pos > 0) {
		vmaFlushAllocation(m_allocator, ring.chunks[ring.current].allocation, 0, ring.pos);
	}
}

void VulkanRenderer::releaseRing(RingBuffer & ring) {
	for(const RingBuffer::Chunk & chunk : ring.chunks) {
		vmaDestroyBuffer(m_allocator, chunk.buffer, chunk.allocation);
	}
	ring.chunks.clear();
	ring.current = 0;
	ring.pos = 0;
}

VkDescriptorSet VulkanRenderer::allocateDescriptorSet(VkDescriptorSetLayout layout) {

	Frame & frame = m_frames[m_frameIndex];

	while(true) {

		if(frame.descriptorPool == frame.descriptorPools.size()) {
			// Set 1 lives in m_materialDescriptorPools; per-frame pools only serve Set 0 UBOs and post-processing passes
			const uint32_t sets = 128;
			const VkDescriptorPoolSize sizes[] = {
				{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 3 * sets },
				{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, uint32_t(TextureSlotCount) * sets },
				{ VK_DESCRIPTOR_TYPE_SAMPLER, uint32_t(TextureStageCount) * sets },
				{ VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, sets },
			};
			VkDescriptorPoolCreateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
			info.maxSets = sets;
			info.poolSizeCount = uint32_t(std::size(sizes));
			info.pPoolSizes = sizes;
			VkDescriptorPool pool = VK_NULL_HANDLE;
			if(!checkVk(vkCreateDescriptorPool(m_device, &info, nullptr, &pool), "vkCreateDescriptorPool")) {
				return VK_NULL_HANDLE;
			}
			frame.descriptorPools.push_back(pool);
		}

		VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		info.descriptorPool = frame.descriptorPools[frame.descriptorPool];
		info.descriptorSetCount = 1;
		info.pSetLayouts = &layout;
		VkDescriptorSet set = VK_NULL_HANDLE;
		VkResult result = vkAllocateDescriptorSets(m_device, &info, &set);
		if(result == VK_SUCCESS) {
			return set;
		}
		if(result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) {
			checkVk(result, "vkAllocateDescriptorSets");
			return VK_NULL_HANDLE;
		}

		// The pool is full, continue with the next one
		frame.descriptorPool++;
	}

}

VkDescriptorSet VulkanRenderer::allocateMaterialDescriptorSet(VkDescriptorPool & outPool) {

	outPool = VK_NULL_HANDLE;

	for(VkDescriptorPool pool : m_materialDescriptorPools) {
		VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		info.descriptorPool = pool;
		info.descriptorSetCount = 1;
		info.pSetLayouts = &m_materialSetLayout;
		VkDescriptorSet set = VK_NULL_HANDLE;
		VkResult result = vkAllocateDescriptorSets(m_device, &info, &set);
		if(result == VK_SUCCESS) {
			outPool = pool;
			return set;
		}
		if(result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) {
			checkVk(result, "vkAllocateDescriptorSets");
			return VK_NULL_HANDLE;
		}
	}

	const uint32_t sets = 512;
	const VkDescriptorPoolSize sizes[] = {
		{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, uint32_t(TextureSlotCount) * sets },
		{ VK_DESCRIPTOR_TYPE_SAMPLER, uint32_t(TextureStageCount) * sets },
	};
	VkDescriptorPoolCreateInfo poolInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
	poolInfo.maxSets = sets;
	poolInfo.poolSizeCount = uint32_t(std::size(sizes));
	poolInfo.pPoolSizes = sizes;
	VkDescriptorPool pool = VK_NULL_HANDLE;
	if(!checkVk(vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &pool), "vkCreateDescriptorPool")) {
		return VK_NULL_HANDLE;
	}
	m_materialDescriptorPools.push_back(pool);

	VkDescriptorSetAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	allocInfo.descriptorPool = pool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &m_materialSetLayout;
	VkDescriptorSet set = VK_NULL_HANDLE;
	if(!checkVk(vkAllocateDescriptorSets(m_device, &allocInfo, &set), "vkAllocateDescriptorSets")) {
		return VK_NULL_HANDLE;
	}
	outPool = pool;
	return set;

}

VkDescriptorSet VulkanRenderer::getMaterialDescriptorSet(const MaterialDescriptorKey & key) {

	auto it = m_materialDescriptors.find(key);
	if(it != m_materialDescriptors.end()) {
		return it->second.set;
	}

	VkDescriptorPool pool = VK_NULL_HANDLE;
	VkDescriptorSet set = allocateMaterialDescriptorSet(pool);
	if(!set) {
		return VK_NULL_HANDLE;
	}

	VkDescriptorImageInfo images[TextureSlotCount];
	for(size_t i = 0; i < TextureSlotCount; i++) {
		images[i] = { VK_NULL_HANDLE, key.views[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	}
	VkDescriptorImageInfo samplers[TextureStageCount];
	for(size_t i = 0; i < TextureStageCount; i++) {
		samplers[i] = { key.samplers[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
	}

	VkWriteDescriptorSet writes[2];
	writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	writes[0].dstSet = set;
	writes[0].dstBinding = MaterialTextureBinding;
	writes[0].descriptorCount = uint32_t(TextureSlotCount);
	writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	writes[0].pImageInfo = images;
	writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	writes[1].dstSet = set;
	writes[1].dstBinding = MaterialSamplerBinding;
	writes[1].descriptorCount = uint32_t(TextureStageCount);
	writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
	writes[1].pImageInfo = samplers;
	vkUpdateDescriptorSets(m_device, uint32_t(std::size(writes)), writes, 0, nullptr);

	m_materialDescriptors.emplace(key, MaterialDescriptorEntry{ set, pool });

	VkImageView whiteView = m_whiteTexture ? m_whiteTexture->view() : VK_NULL_HANDLE;
	for(size_t i = 0; i < std::size(key.views); i++) {
		VkImageView view = key.views[i];
		if(view && view != whiteView) {
			bool duplicate = false;
			for(size_t j = 0; j < i; j++) {
				if(key.views[j] == view) {
					duplicate = true;
					break;
				}
			}
			if(!duplicate) {
				m_materialDescriptorsByView[view].push_back(key);
			}
		}
	}

	return set;

}

void VulkanRenderer::invalidateMaterialDescriptors(VkImageView view) {

	if(!view || m_materialDescriptorsByView.empty()) {
		return;
	}

	auto it = m_materialDescriptorsByView.find(view);
	if(it == m_materialDescriptorsByView.end()) {
		return;
	}

	std::vector<MaterialDescriptorKey> keys = std::move(it->second);
	m_materialDescriptorsByView.erase(it);

	VkImageView whiteView = m_whiteTexture ? m_whiteTexture->view() : VK_NULL_HANDLE;
	std::vector<MaterialDescriptorEntry> evicted;
	evicted.reserve(keys.size());
	for(const MaterialDescriptorKey & key : keys) {
		auto descIt = m_materialDescriptors.find(key);
		if(descIt != m_materialDescriptors.end()) {
			if(m_boundMaterialSet == descIt->second.set) {
				m_boundMaterialSet = VK_NULL_HANDLE;
			}
			evicted.push_back(descIt->second);
			m_materialDescriptors.erase(descIt);

			for(size_t i = 0; i < std::size(key.views); i++) {
				VkImageView other = key.views[i];
				if(!other || other == view || other == whiteView) {
					continue;
				}
				bool duplicate = false;
				for(size_t j = 0; j < i; j++) {
					if(key.views[j] == other) {
						duplicate = true;
						break;
					}
				}
				if(duplicate) {
					continue;
				}
				auto otherIt = m_materialDescriptorsByView.find(other);
				if(otherIt != m_materialDescriptorsByView.end()) {
					std::vector<MaterialDescriptorKey> & bucket = otherIt->second;
					for(size_t k = 0; k < bucket.size(); k++) {
						if(bucket[k] == key) {
							bucket[k] = bucket.back();
							bucket.pop_back();
							break;
						}
					}
					if(bucket.empty()) {
						m_materialDescriptorsByView.erase(otherIt);
					}
				}
			}
		}
	}

	if(!evicted.empty()) {
		VkDevice device = m_device;
		deferRelease([device, evicted = std::move(evicted)]() {
			for(const MaterialDescriptorEntry & entry : evicted) {
				vkFreeDescriptorSets(device, entry.pool, 1, &entry.set);
			}
		});
	}

}

void VulkanRenderer::clearMaterialDescriptors() {

	m_boundMaterialSet = VK_NULL_HANDLE;
	m_materialDescriptorsByView.clear();

	if(m_materialDescriptors.empty()) {
		return;
	}

	std::vector<MaterialDescriptorEntry> evicted;
	evicted.reserve(m_materialDescriptors.size());
	for(const auto & entry : m_materialDescriptors) {
		evicted.push_back(entry.second);
	}
	m_materialDescriptors.clear();

	VkDevice device = m_device;
	deferRelease([device, evicted = std::move(evicted)]() {
		for(const MaterialDescriptorEntry & entry : evicted) {
			vkFreeDescriptorSets(device, entry.pool, 1, &entry.set);
		}
	});

}

void VulkanRenderer::invalidateBoundState() {
	m_boundPipeline = VK_NULL_HANDLE;
	m_boundPipelineKey = 0;
	m_boundTLSimple = false;
	m_boundVertexBuffer = VK_NULL_HANDLE;
	m_boundIndexBuffer = VK_NULL_HANDLE;
	m_viewportValid = false;
	m_scissorValid = false;
	// Never used: the bias is -depthOffset, and NaN comparisons don't work with fast floating-point math
	m_boundDepthBias = 1.f;
	m_boundConstantsSet = VK_NULL_HANDLE;
	m_boundMaterialSet = VK_NULL_HANDLE;
	m_vsConstants = RingAllocation();
	m_vsConstantsValid = false;
	m_psConstants = RingAllocation();
	m_psConstantsValid = false;
}

template <class DrawFunction>
void VulkanRenderer::drawViews(const DrawFunction & draw) {

	if(!stereoActive() || m_sceneMultiview) {
		m_stats.draws++;
		draw();
		return;
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	m_stats.draws += unsigned(std::min(m_stereoViews.size(), std::size(m_stereoVSOffsets)));

	// The eyes are side by side in the scene target, each with its own constants (see prepareDraw)
	for(size_t eye = 0; eye < m_stereoViews.size() && eye < std::size(m_stereoVSOffsets); eye++) {
		VkViewport viewport = {
			float(s32(eye) * m_stereoEyeSize.x), float(m_stereoEyeSize.y),
			float(m_stereoEyeSize.x), -float(m_stereoEyeSize.y), 0.f, 1.f
		};
		vkCmdSetViewport(commands, 0, 1, &viewport);
		uint32_t offsets[3] = { m_stereoVSOffsets[eye], m_boundConstantOffsets[1], m_boundConstantOffsets[2] };
		if(m_boundConstantOffsets[0] != offsets[0]) {
			vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1,
			                        &m_boundConstantsSet, uint32_t(std::size(offsets)), offsets);
			m_boundConstantOffsets[0] = offsets[0];
		}
		draw();
	}

	// The next draw sets the viewport and the constants again
	m_viewportValid = false;
	m_boundConstantOffsets[0] = std::numeric_limits<uint32_t>::max();

}

static size_t vertexStride(VulkanRenderer::VertexType type) {
	switch(type) {
		case VulkanRenderer::VertexTL: return sizeof(TexturedVertex);
		case VulkanRenderer::VertexWorld: return sizeof(SMY_VERTEX);
		case VulkanRenderer::VertexWorld3: return sizeof(SMY_VERTEX3);
		default: arx_unreachable();
	}
}

bool VulkanRenderer::bindVertices(VertexType type, const void * vertices, size_t count) {

	if(type == VertexTL && m_boundTLSimple) {
		RingAllocation allocation;
		if(!allocate(m_frames[m_frameIndex].vertices, VkDeviceSize(count * sizeof(SlimVertexTL)), 16, allocation)) {
			return false;
		}
		const TexturedVertex * src = static_cast<const TexturedVertex *>(vertices);
		SlimVertexTL * dst = static_cast<SlimVertexTL *>(allocation.data);
		for(size_t i = 0; i < count; i++) {
			std::memcpy(&dst[i], &src[i], sizeof(SlimVertexTL));
		}
		bindVertexBuffer(allocation.buffer, allocation.offset);
		return true;
	}

	size_t stride = vertexStride(type);
	RingAllocation allocation;
	if(!allocate(m_frames[m_frameIndex].vertices, VkDeviceSize(count * stride), 16, allocation)) {
		return false;
	}
	std::memcpy(allocation.data, vertices, count * stride);

	bindVertexBuffer(allocation.buffer, allocation.offset);

	return true;
}

void VulkanRenderer::releasePersistentVertexBuffer(FrameCopy & copy) {

	m_persistentVertexBuffers.erase(&copy);

	if(!copy.persistentBuffer) {
		copy.persistentAllocation = VK_NULL_HANDLE;
		copy.persistentCount = 0;
		return;
	}

	if(m_boundVertexBuffer == copy.persistentBuffer) {
		m_boundVertexBuffer = VK_NULL_HANDLE;
	}

	VmaAllocator allocator = m_allocator;
	VkBuffer buffer = copy.persistentBuffer;
	VmaAllocation allocation = copy.persistentAllocation;
	deferRelease([allocator, buffer, allocation]() {
		vmaDestroyBuffer(allocator, buffer, allocation);
	});

	copy.persistentBuffer = VK_NULL_HANDLE;
	copy.persistentAllocation = VK_NULL_HANDLE;
	copy.persistentCount = 0;

}

bool VulkanRenderer::promotePersistentVertexBuffer(VertexType type, const void * vertices, size_t count,
                                                   FrameCopy & copy) {

	VkDeviceSize bytes = VkDeviceSize(count * vertexStride(type));
	if(bytes == 0) {
		return false;
	}

	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation allocation = VK_NULL_HANDLE;
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	info.size = bytes;
	info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo create = {};
	create.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	if(!checkVk(vmaCreateBuffer(m_allocator, &info, &create, &buffer, &allocation, nullptr), "vmaCreateBuffer")) {
		return false;
	}

	VkBuffer staging = VK_NULL_HANDLE;
	void * data = createStagingBuffer(bytes, staging);
	if(!data) {
		vmaDestroyBuffer(m_allocator, buffer, allocation);
		return false;
	}
	std::memcpy(data, vertices, size_t(bytes));
	vmaFlushAllocation(m_allocator, m_upload.staging.back().second, 0, VK_WHOLE_SIZE);

	VkCommandBuffer commands = beginUpload();
	VkBufferCopy region = {};
	region.size = bytes;
	vkCmdCopyBuffer(commands, staging, buffer, 1, &region);

	VkBufferMemoryBarrier barrier = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer = buffer;
	barrier.size = bytes;
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 0, nullptr,
	                     1, &barrier, 0, nullptr);

	copy.persistentBuffer = buffer;
	copy.persistentAllocation = allocation;
	copy.persistentCount = count;
	m_persistentVertexBuffers.insert(&copy);

	return true;
}

bool VulkanRenderer::bindFrameCopy(VertexType type, const void * vertices, size_t count, FrameCopy & copy) {

	if(copy.persistentBuffer) {
		if(copy.persistentCount >= count) {
			bindVertexBuffer(copy.persistentBuffer, 0);
			return true;
		}
		releasePersistentVertexBuffer(copy);
	}

	if(copy.frame != m_frameSerial || !copy.buffer || copy.count < count) {
		// Promote buffers that stay unmodified across frames to a persistent device-local VkBuffer
		static constexpr uint32_t PersistentPromoteFrames = 16;
		if(copy.lastCleanFrame != m_frameSerial) {
			copy.lastCleanFrame = m_frameSerial;
			if(copy.cleanFrames < PersistentPromoteFrames) {
				copy.cleanFrames++;
			}
		}
		if(copy.cleanFrames >= PersistentPromoteFrames) {
			if(promotePersistentVertexBuffer(type, vertices, count, copy)) {
				bindVertexBuffer(copy.persistentBuffer, 0);
				return true;
			}
			copy.cleanFrames = 0;
		}

		size_t stride = vertexStride(type);
		RingAllocation allocation;
		if(!allocate(m_frames[m_frameIndex].vertices, VkDeviceSize(count * stride), 16, allocation)) {
			return false;
		}
		std::memcpy(allocation.data, vertices, count * stride);
		copy.frame = m_frameSerial;
		copy.buffer = allocation.buffer;
		copy.offset = allocation.offset;
		copy.count = count;
	}

	bindVertexBuffer(copy.buffer, copy.offset);

	return true;
}

void VulkanRenderer::bindVertexBuffer(VkBuffer buffer, VkDeviceSize offset) {
	if(buffer != m_boundVertexBuffer || offset != m_boundVertexOffset) {
		vkCmdBindVertexBuffers(m_frames[m_frameIndex].commands, 0, 1, &buffer, &offset);
		m_boundVertexBuffer = buffer;
		m_boundVertexOffset = offset;
	}
}

bool VulkanRenderer::bindIndices(const unsigned short * indices, size_t count) {

	RingAllocation allocation;
	if(!allocate(m_frames[m_frameIndex].indices, VkDeviceSize(count * sizeof(unsigned short)), 4, allocation)) {
		return false;
	}
	std::memcpy(allocation.data, indices, count * sizeof(unsigned short));

	if(allocation.buffer != m_boundIndexBuffer || allocation.offset != m_boundIndexOffset) {
		vkCmdBindIndexBuffer(m_frames[m_frameIndex].commands, allocation.buffer, allocation.offset,
		                     VK_INDEX_TYPE_UINT16);
		m_boundIndexBuffer = allocation.buffer;
		m_boundIndexOffset = allocation.offset;
	}

	return true;
}

bool VulkanRenderer::supportsModelTessellation() const {
	return m_drawingScene && m_modelPatchVertexShaders[(m_inScene && m_sceneMultiview) ? 1 : 0];
}

bool VulkanRenderer::hasTessellatedTriangles(VertexType type, Primitive primitive, const TexturedVertex * vertices,
                                             size_t count) const {

	if(type != VertexTL || primitive != TriangleList || !m_modelBatch || !supportsModelTessellation()) {
		return false;
	}

	// All corners have the same value, see TexturedVertex::tessellation
	for(size_t i = 0; i < count; i += 3) {
		if((vertices[i].tessellation >> 3) > 1) {
			return true;
		}
	}

	return false;
}

void VulkanRenderer::drawBuffer(VertexType type, Primitive primitive, const void * vertices, size_t count,
                                size_t first, size_t drawCount, FrameCopy * copy) {

	bool tessellate = (type == VertexTL && hasTessellatedTriangles(type, primitive,
	                                           static_cast<const TexturedVertex *>(vertices) + first, drawCount));
	if(drawCount == 0 || !prepareDraw(type, primitive, tessellate)) {
		return;
	}

	if(copy) {
		if(!bindFrameCopy(type, vertices, std::max(count, first + drawCount), *copy)) {
			return;
		}
	} else {
		const u8 * data = static_cast<const u8 *>(vertices) + first * vertexStride(type);
		if(!bindVertices(type, data, drawCount)) {
			return;
		}
		first = 0;
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	drawViews([&]() {
		vkCmdDraw(commands, uint32_t(drawCount), 1, uint32_t(first), 0);
	});

}

void VulkanRenderer::drawBufferIndexed(VertexType type, Primitive primitive, const void * vertices, size_t count,
                                       size_t baseVertex, size_t drawVertexCount, const unsigned short * indices,
                                       size_t nindices, FrameCopy * copy) {

	if(drawVertexCount == 0 || nindices == 0 || !prepareDraw(type, primitive)) {
		return;
	}

	if(copy) {
		if(!bindFrameCopy(type, vertices, std::max(count, baseVertex + drawVertexCount), *copy)) {
			return;
		}
	} else {
		const u8 * data = static_cast<const u8 *>(vertices) + baseVertex * vertexStride(type);
		if(!bindVertices(type, data, drawVertexCount)) {
			return;
		}
		baseVertex = 0;
	}

	if(!bindIndices(indices, nindices)) {
		return;
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	drawViews([&]() {
		vkCmdDrawIndexed(commands, uint32_t(nindices), 1, 0, int32_t(baseVertex), 0);
	});

}

void VulkanRenderer::drawIndexed(Primitive primitive, const TexturedVertex * vertices, size_t nvertices,
                                 unsigned short * indices, size_t nindices) {

	if(nvertices == 0 || nindices == 0 || !prepareDraw(VertexTL, primitive)) {
		return;
	}

	// Models pass all their vertices with the indices of one texture: only copy the indexed range
	auto [first, last] = std::minmax_element(indices, indices + nindices);
	size_t begin = *first;
	size_t end = std::min(size_t(*last) + 1, nvertices);
	if(begin >= end || !bindVertices(VertexTL, vertices + begin, end - begin) || !bindIndices(indices, nindices)) {
		return;
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;
	drawViews([&]() {
		vkCmdDrawIndexed(commands, uint32_t(nindices), 1, 0, -int32_t(begin), 0);
	});

}

bool VulkanRenderer::getSnapshot(Image & image) {

	if(!m_colorTarget.image || m_deviceLost) {
		return false;
	}

	/*
	 * The commands recorded so far are submitted together with the copy and waited for, the rest of the frame
	 * continues in the next command buffer. The target keeps its contents for present().
	 */
	beginFrame();
	endRendering();
	flushPendingClear(TargetWindow);

	uint32_t width = uint32_t(m_size.x);
	uint32_t height = uint32_t(m_size.y);
	VkDeviceSize size = VkDeviceSize(width) * height * 4;

	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation memory = VK_NULL_HANDLE;
	VmaAllocationInfo memoryInfo = {};
	{
		VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
		info.size = size;
		info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo allocation = {};
		allocation.usage = VMA_MEMORY_USAGE_AUTO;
		allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		if(!checkVk(vmaCreateBuffer(m_allocator, &info, &allocation, &buffer, &memory, &memoryInfo),
		            "vmaCreateBuffer")) {
			return false;
		}
	}

	VkCommandBuffer commands = m_frames[m_frameIndex].commands;

	transition(m_colorTarget, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	// Multisampled images cannot be copied to buffers
	ImageTarget resolved;
	VkImage source = m_colorTarget.image;
	if(m_msaaSamples != VK_SAMPLE_COUNT_1_BIT) {
		VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		info.imageType = VK_IMAGE_TYPE_2D;
		info.format = m_colorFormat;
		info.extent = { width, height, 1 };
		info.mipLevels = 1;
		info.arrayLayers = 1;
		info.samples = VK_SAMPLE_COUNT_1_BIT;
		info.tiling = VK_IMAGE_TILING_OPTIMAL;
		info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo allocation = {};
		allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		if(!checkVk(vmaCreateImage(m_allocator, &info, &allocation, &resolved.image, &resolved.allocation, nullptr),
		            "vmaCreateImage")) {
			vmaDestroyBuffer(m_allocator, buffer, memory);
			return false;
		}
		transition(resolved, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
		VkImageSubresourceLayers layers = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		VkImageResolve region = { layers, { 0, 0, 0 }, layers, { 0, 0, 0 }, { width, height, 1 } };
		vkCmdResolveImage(commands, m_colorTarget.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, resolved.image,
		                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		transition(resolved, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
		source = resolved.image;
	}

	VkBufferImageCopy copy = {};
	copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	copy.imageExtent = { width, height, 1 };
	vkCmdCopyImageToBuffer(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);

	VkBufferMemoryBarrier barrier = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer = buffer;
	barrier.size = VK_WHOLE_SIZE;
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
	                     &barrier, 0, nullptr);

	VkFence fence = m_frames[m_frameIndex].fence;
	endFrame(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
	bool success = !m_deviceLost
	               && vkWaitForFences(m_device, 1, &fence, VK_TRUE, std::numeric_limits<uint64_t>::max()) == VK_SUCCESS;

	if(success) {
		vmaInvalidateAllocation(m_allocator, memory, 0, VK_WHOLE_SIZE);
		bool bgra = (m_colorFormat == VK_FORMAT_B8G8R8A8_UNORM || m_colorFormat == VK_FORMAT_B8G8R8A8_SRGB);
		image.create(size_t(width), size_t(height), Image::Format_R8G8B8);
		const u8 * in = static_cast<const u8 *>(memoryInfo.pMappedData);
		u8 * out = image.getData();
		for(size_t i = 0; i < size_t(width) * height; i++, in += 4, out += 3) {
			out[0] = in[bgra ? 2 : 0];
			out[1] = in[1];
			out[2] = in[bgra ? 0 : 2];
		}
	}

	// The GPU is done with them
	if(resolved.image) {
		vmaDestroyImage(m_allocator, resolved.image, resolved.allocation);
	}
	vmaDestroyBuffer(m_allocator, buffer, memory);

	return success;
}

bool VulkanRenderer::getSnapshot(Image & image, size_t width, size_t height) {

	// TODO handle scaling on the GPU so we don't need to download the whole image

	Image fullsize;
	if(!getSnapshot(fullsize)) {
		return false;
	}

	image.resizeFrom(fullsize, width, height);

	return true;
}

void VulkanRenderer::setStereoViews(std::vector<StereoView> views, const Vec2i & size) {

	if(views.size() > std::size(m_stereoVSOffsets)) {
		views.resize(std::size(m_stereoVSOffsets));
	}

	if(views.empty() && stereoActive()) {
		// The stereo scene was not finished, it is not shown
		endRendering();
		m_inScene = false;
		m_drawingScene = false;
		m_pendingClear[TargetScene] = PendingClear();
	}

	m_stereoViews = std::move(views);
	m_stereoVSCache[0] = StereoVSCache();
	m_stereoVSCache[1] = StereoVSCache();

	if(m_stereoViews.empty()) {
		m_stereoDirectEyes[0] = VK_NULL_HANDLE;
		m_stereoDirectEyes[1] = VK_NULL_HANDLE;
		m_stereoDirectMultiview = false;
		m_stereoDirectFoveated = false;
	} else if(size != m_stereoSize) {
		releaseImageTarget(m_stereoOutput);
		m_stereoSize = size;
	}

	invalidateBoundState();

}

void VulkanRenderer::setStereoDirectImages(VkImage eye0, VkImage eye1, bool foveated) {
	m_stereoDirectEyes[0] = eye0;
	m_stereoDirectEyes[1] = eye1;
	m_stereoDirectMultiview = (eye0 != VK_NULL_HANDLE && eye0 == eye1);
	m_stereoDirectFoveated = m_stereoDirectMultiview && foveated;
}

bool VulkanRenderer::createOutputTarget(const Vec2i & size) {

	destroyOutputTarget();

	if(size.x <= 0 || size.y <= 0) {
		return false;
	}

	// Same format and samples as the window, so that the same pipelines can be used
	bool multisampled = (m_msaaSamples != VK_SAMPLE_COUNT_1_BIT);
	VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
	                          | (multisampled ? 0 : VK_IMAGE_USAGE_SAMPLED_BIT);
	if(!createImageTarget(m_outputColor, m_colorFormat, usage, VK_IMAGE_ASPECT_COLOR_BIT, size, m_msaaSamples)
	   || !createImageTarget(m_outputDepth, m_depthFormat,
	                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
	                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, size, m_msaaSamples)
	   || (multisampled
	       && !createImageTarget(m_outputResolved, m_colorFormat,
	                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
	                             | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	                             VK_IMAGE_ASPECT_COLOR_BIT, size, VK_SAMPLE_COUNT_1_BIT))) {
		LogError << "Failed to create the " << size.x << "x" << size.y << " Vulkan interface target";
		destroyOutputTarget();
		return false;
	}

	m_outputSize = size;

	return true;
}

void VulkanRenderer::destroyOutputTarget() {

	setOutputTargetActive(false);

	m_pendingClear[TargetOutput] = PendingClear();
	releaseImageTarget(m_outputColor);
	releaseImageTarget(m_outputDepth);
	releaseImageTarget(m_outputResolved);
	m_outputSize = Vec2i(0);

}

void VulkanRenderer::setOutputTargetActive(bool active) {

	active = active && hasOutputTarget();
	if(active == m_outputActive) {
		return;
	}

	// Resolves the interface layer when it was active, see beginRendering()
	endRendering();
	m_outputActive = active;
	invalidateBoundState();

}

void VulkanRenderer::setPremultipliedAlphaOutput(bool enable) {
	m_premultipliedAlpha = enable;
}

void VulkanRenderer::clearWindow() {

	bool output = m_outputActive;
	setOutputTargetActive(false);
	Clear(ColorBuffer, Color::black);
	setOutputTargetActive(output);

}

void VulkanRenderer::copyToRuntimeImage(ImageTarget & source, const Rect & area, VkImage image) {

	if(!source.image || !image || area.width() <= 0 || area.height() <= 0) {
		return;
	}

	beginFrame();
	endRendering();

	transition(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	// Images of the VR runtime are in the color attachment layout, also after the copy
	ImageTarget target;
	target.image = image;
	target.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	transition(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	// Unchanged bytes: the gamma-encoded colors are decoded correctly by an sRGB image with the same channel order
	VkImageSubresourceLayers layers = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	VkImageCopy region = {
		layers, { area.left, area.top, 0 }, layers, { 0, 0, 0 },
		{ uint32_t(area.width()), uint32_t(area.height()), 1 }
	};
	vkCmdCopyImage(m_frames[m_frameIndex].commands, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
	               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	transition(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

}

bool VulkanRenderer::copyStereoEyeToImage(size_t eye, VkImage image, uint32_t targetLayer) {

	if(!m_stereoOutput.image || m_stereoSize.x <= 0 || m_stereoSize.y <= 0 || eye >= 2) {
		return false;
	}

	// No copy fallback: eye swapchains lack TRANSFER_DST usage, see VRGraphicsVulkan::getEyeSwapchainUsage()
	if(m_stereoOutput.layers > 1) {
		return drawToRuntimeImage(m_stereoOutput, m_stereoOutput.layerViews[eye], m_stereoSize,
		                          Rect(m_stereoSize.x, m_stereoSize.y), image, targetLayer, false);
	}

	s32 width = m_stereoSize.x / 2;
	return drawToRuntimeImage(m_stereoOutput, m_stereoOutput.view, m_stereoSize,
	                          Rect(s32(eye) * width, 0, s32(eye + 1) * width, m_stereoSize.y), image, targetLayer,
	                          false);

}

void VulkanRenderer::copyOutputToImage(VkImage image) {

	setOutputTargetActive(false);
	flushPendingClear(TargetOutput);

	ImageTarget & source = m_outputResolved.image ? m_outputResolved : m_outputColor;
	drawToRuntimeImage(source, source.view, m_outputSize, Rect(m_outputSize.x, m_outputSize.y), image, 0, true);

}

bool VulkanRenderer::copyOutputToTexture(Texture * texture, const Rect & area) {

	VulkanTexture * target = static_cast<VulkanTexture *>(texture);
	if(!target || !target->m_texture || !hasOutputTarget() || area.width() <= 0 || area.height() <= 0) {
		return false;
	}

	beginFrame();
	endRendering();
	flushPendingClear(TargetOutput);

	ImageTarget & source = m_outputResolved.image ? m_outputResolved : m_outputColor;
	transition(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	ImageTarget destination;
	destination.image = target->m_texture;
	destination.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	transition(destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	// A blit converts between the channel orders of the window format and the RGBA textures
	VkImageBlit blit = {};
	blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	blit.srcOffsets[0] = { area.left, area.top, 0 };
	blit.srcOffsets[1] = { area.right, area.bottom, 1 };
	blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	blit.dstOffsets[1] = { area.width(), area.height(), 1 };
	vkCmdBlitImage(m_frames[m_frameIndex].commands, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               destination.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);

	transition(destination, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	return true;
}

void VulkanRenderer::copyWindowToImage(VkImage image) {

	if(!m_colorTarget.image) {
		return;
	}

	beginFrame();
	endRendering();
	flushPendingClear(TargetWindow);

	Rect area(m_size.x, m_size.y);

	if(m_msaaSamples == VK_SAMPLE_COUNT_1_BIT) {
		copyToRuntimeImage(m_colorTarget, area, image);
		return;
	}

	// Resolved through the interface layer, which is not used in this frame
	if(!m_outputResolved.image || m_outputSize != m_size) {
		return;
	}
	transition(m_colorTarget, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	transition(m_outputResolved, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
	VkImageSubresourceLayers layers = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	VkImageResolve region = { layers, { 0, 0, 0 }, layers, { 0, 0, 0 }, { uint32_t(m_size.x), uint32_t(m_size.y), 1 } };
	vkCmdResolveImage(m_frames[m_frameIndex].commands, m_colorTarget.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                  m_outputResolved.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	copyToRuntimeImage(m_outputResolved, area, image);

}

void VulkanRenderer::submitCommands() {

	if(!m_frameActive || m_deviceLost) {
		return;
	}

	// The rest of the frame continues in the next command buffer
	endFrame(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);

}

vulkan::Stats VulkanRenderer::takeStats() {
	vulkan::Stats stats = m_stats;
	m_stats = vulkan::Stats();
	return stats;
}

void VulkanRenderer::setVSync(int vsync) {
	if(vsync != m_vsync) {
		m_vsync = vsync;
		m_swapchainDirty = true;
	}
}

void VulkanRenderer::present() {

	if(!m_device || m_deviceLost) {
		return;
	}

	if(!m_snapshotPath.empty() && std::chrono::steady_clock::now() >= m_snapshotTime) {
		Image image;
		if(getSnapshot(image) && image.save(fs::path(m_snapshotPath))) {
			LogInfo << "Saved debug snapshot to " << m_snapshotPath;
		} else {
			LogError << "Failed to save debug snapshot to " << m_snapshotPath;
		}
		m_snapshotPath.clear();
	}

	if(PresentToWindow && (m_swapchainDirty || !m_swapchain)) {
		vkDeviceWaitIdle(m_device);
		createSwapchain();
	}

	if(!PresentToWindow && !m_frameActive && !m_upload.recording) {
		return;
	}

	beginFrame();
	endRendering();

	if(!m_swapchain || m_swapchainDirty || !m_colorTarget.image) {
		// Nothing to present to (minimized), still submit the recorded commands
		endFrame(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
		return;
	}

	Frame & frame = m_frames[m_frameIndex];

	uint32_t index = 0;
	VkResult result = vkAcquireNextImageKHR(m_device, m_swapchain, std::numeric_limits<uint64_t>::max(),
	                                        frame.imageAcquired, VK_NULL_HANDLE, &index);
	if(result == VK_ERROR_OUT_OF_DATE_KHR) {
		m_swapchainDirty = true;
		endFrame(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
		return;
	} else if(result == VK_SUBOPTIMAL_KHR) {
		m_swapchainDirty = true;
	} else if(!checkVk(result, "vkAcquireNextImageKHR")) {
		endFrame(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
		return;
	}

	VkCommandBuffer commands = frame.commands;

	flushPendingClear(TargetWindow);

	transition(m_colorTarget, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

	ImageTarget swapchainImage;
	swapchainImage.image = m_swapchainImages[index];
	// Only after the presentation engine has released the image: same stage as the imageAcquired wait in endFrame()
	constexpr VkPipelineStageFlags acquireWaitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
	transition(swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, acquireWaitStage);

	VkImageSubresourceLayers layers = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	if(m_swapchainExtent.width == uint32_t(m_size.x) && m_swapchainExtent.height == uint32_t(m_size.y)) {
		VkExtent3D extent = { uint32_t(m_size.x), uint32_t(m_size.y), 1 };
		if(m_msaaSamples != VK_SAMPLE_COUNT_1_BIT) {
			VkImageResolve region = { layers, { 0, 0, 0 }, layers, { 0, 0, 0 }, extent };
			vkCmdResolveImage(commands, m_colorTarget.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			                  swapchainImage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		} else {
			VkImageCopy region = { layers, { 0, 0, 0 }, layers, { 0, 0, 0 }, extent };
			vkCmdCopyImage(commands, m_colorTarget.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			               swapchainImage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		}
	} else {
		// The window is being resized
		VkClearColorValue black = { { 0.f, 0.f, 0.f, 1.f } };
		VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		vkCmdClearColorImage(commands, swapchainImage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
	}

	transition(swapchainImage, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_ASPECT_COLOR_BIT);

	size_t presentedFrame = m_frameIndex;
	VkSemaphore renderFinished = m_renderFinished[index];
	endFrame(frame.imageAcquired, acquireWaitStage, renderFinished);
	if(m_deviceLost) {
		return;
	}

	VkPresentInfoKHR present = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
	present.waitSemaphoreCount = 1;
	present.pWaitSemaphores = &renderFinished;
	present.swapchainCount = 1;
	present.pSwapchains = &m_swapchain;
	present.pImageIndices = &index;
	result = vkQueuePresentKHR(m_queue, &present);
	if(result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
		m_swapchainDirty = true;
	} else if(result == VK_ERROR_DEVICE_LOST) {
		LogError << "Vulkan device lost";
		m_deviceLost = true;
	} else {
		checkVk(result, "vkQueuePresentKHR");
	}

	/*
	 * With vsync the CPU is not necessarily held back by vkAcquireNextImageKHR(), and would run up to FramesInFlight
	 * frames ahead of the display: over 100 ms of input lag at 60 Hz. Wait for the previous frame before the next one
	 * reads the input. Without vsync (always the case in VR, paced by the OpenXR runtime) there is no wait.
	 */
	if(m_vsync != 0 && !m_deviceLost) {
		vkWaitForFences(m_device, 1, &m_frames[m_lastPresentedFrame].fence, VK_TRUE,
		                std::numeric_limits<uint64_t>::max());
	}
	m_lastPresentedFrame = presentedFrame;

}

namespace vulkan {

void setExternalDevice(ExternalDevice * device) {
	g_externalDevice = device;
}

Renderer * createRenderer() {
	return new VulkanRenderer;
}

bool isVulkan(const Renderer * renderer) {
	return renderer && renderer == g_vulkanRenderer;
}

int createDevice(Renderer & renderer, void * window, int maxMSAALevel) {
	VulkanRenderer & vulkan = static_cast<VulkanRenderer &>(renderer);
	if(!vulkan.create(static_cast<SDL_Window *>(window), maxMSAALevel)) {
		return 0;
	}
	return std::max(vulkan.msaaSamples(), 1);
}

void setVSync(Renderer & renderer, int vsync) {
	static_cast<VulkanRenderer &>(renderer).setVSync(vsync);
}

void present(Renderer & renderer) {
	static_cast<VulkanRenderer &>(renderer).present();
}

Stats takeStats(Renderer & renderer) {
	return static_cast<VulkanRenderer &>(renderer).takeStats();
}

} // namespace vulkan
