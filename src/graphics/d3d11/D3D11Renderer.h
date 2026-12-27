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

#ifndef ARX_GRAPHICS_D3D11_D3D11RENDERER_H
#define ARX_GRAPHICS_D3D11_D3D11RENDERER_H

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "graphics/d3d11/D3D11ComPtr.h"

#include <boost/intrusive/list.hpp>

#include "graphics/Renderer.h"
#include "graphics/StereoView.h"
#include "graphics/d3d11/D3D11Texture.h"
#include "math/Rectangle.h"
#include "platform/Platform.h"

class D3D11TextureStage;
class D3D11Upscaler;

/*!
 * Direct3D 11 renderer backend.
 *
 * Emulates the fixed-function pipeline used by the OpenGL backend with a small set
 * of shaders. All rendering goes to an offscreen color + depth target that is
 * resolved / copied to the swap chain back buffer in \ref present().
 */
class D3D11Renderer final : public Renderer {

public:
	
	template <class T>
	using ComPtr = d3d11::ComPtr<T>;
	
	enum VertexType {
		VertexTL,
		VertexWorld,
		VertexWorld3,
		VertexTypeCount
	};
	
	D3D11Renderer();
	~D3D11Renderer() override;
	
	/*!
	 * Create the device and swap chain for the given window.
	 * Must be called before \ref initialize().
	 */
	bool create(HWND window, int maxMSAALevel);
	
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
	
	float getMaxAnisotropy() const { return m_maximumAnisotropy; }
	float getMaxSupportedAnisotropy() const override { return m_maximumSupportedAnisotropy; }
	void setMaxAnisotropy(float value) override;
	
	AlphaCutoutAntialising getMaxSupportedAlphaCutoutAntialiasing() const override;
	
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
	bool supportsUpscaler(std::string_view name) const override;
	std::string getUpscalerError(std::string_view name) const override;
	void setUpscaler(std::string_view name, std::string_view preset) override;
	void setUpscalerSharpness(float sharpness) override { m_upscalerSharpness = sharpness; }
	bool supportsAmbientOcclusion() const override { return true; }
	void setAmbientOcclusion(float strength) override;
	bool supportsBloom() const override { return true; }
	void setBloom(float strength) override;
	bool supportsColorGrading() const override { return true; }
	void setColorGrading(std::string_view preset) override;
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
	bool supportsReflections() const override { return true; }
	void setReflections(float strength) override;
	void setWaterSurface(bool water) override { m_waterSurface = water; m_stateValid = false; }
	void setSceneEffectsExcluded(bool excluded) override { m_sceneEffectsExcluded = excluded; m_stateValid = false; }
	bool supportsModelTessellation() const override;
	void setModelTessellation(bool enabled) override { m_modelTessellation = enabled; }
	bool needsMotionVectors() const override {
		return m_upscaler != nullptr || m_jitterEnabled || m_sceneDebugView == 2 || m_sceneDebugView == 3;
	}
	bool needsModelNormals() const override {
		return m_specularStrength > 0.f || m_pixelLighting || reliefMapsEnabled() || m_reflectionStrength > 0.f
		       || shadowsEnabled() || supportsModelTessellation() || m_sceneDebugView != 0;
	}
	bool supportsShadows() const override { return true; }
	void setShadows(int quality) override;
	size_t getShadowLightLimit() const override;
	void setShadowLights(const ShadowLight * lights, size_t count) override;
	void setShadowOccluders(const Vec3f * vertices, size_t count) override;
	void addShadowCasters(const Vec3f * vertices, size_t count) override;

	//! \return true if relief maps are generated for textures, for normal maps or parallax mapping
	bool reliefMapsEnabled() const {
		return (m_normalMapStrength > 0.f || m_parallaxStrength > 0.f) && m_normalMapPixelShader;
	}
	
	//! Generate the relief map (brightness slope and height) for a texture with mipmaps
	void generateNormalMap(ID3D11ShaderResourceView * color, const Vec2i & size, ComPtr<ID3D11Texture2D> & texture,
	                       ComPtr<ID3D11ShaderResourceView> & view);
	
	D3D11TextureStage * GetTextureStage(size_t textureStage) {
		return reinterpret_cast<D3D11TextureStage *>(Renderer::GetTextureStage(textureStage));
	}
	
	UINT msaaSamples() const { return m_msaaSamples; }
	
	void setVSync(int vsync) { m_vsync = vsync; }
	void present();
	
	ID3D11Device * device() const { return m_device.Get(); }
	ID3D11DeviceContext * context() const { return m_context.Get(); }
	
	//! Draw count vertices starting at offset from a vertex buffer.
	void drawBuffer(VertexType type, Primitive primitive, ID3D11Buffer * buffer, UINT stride,
	                size_t count, size_t offset);
	
	//! Draw indexed vertices from a vertex buffer, indices are relative to baseVertex.
	void drawBufferIndexed(VertexType type, Primitive primitive, ID3D11Buffer * buffer, UINT stride,
	                       size_t baseVertex, const unsigned short * indices, size_t nindices);
	
	//! Remove all references to a texture that is being destroyed.
	void onTextureDestroyed(D3D11Texture * texture);
	
	//! Unbind a texture view that is about to be released.
	void unbindTextureView(ID3D11ShaderResourceView * view);
	
	//! Mipmap LOD bias to add while rendering the 3D scene at a lower resolution
	float sceneLodBias() const { return m_inScene ? m_sceneLodBias : 0.f; }
	
	/*!
	 * VR: replicate every draw call of the 3D scene into the views of a stereo target, like
	 * OpenGLRenderer::setStereoViews. The scene is rendered into a target with the eyes side by side, which stays
	 * bound after \ref endScene() for the overlays drawn in the world (pointer, hand menus), until
	 * \ref finishStereoScene().
	 *
	 * \param views The views to draw into, or an empty list to disable
	 * \param size  The size of the stereo output with both eyes side by side, the view rectangles are in it
	 */
	void setStereoViews(std::vector<StereoView> views, const Vec2i & size);
	bool hasStereoViews() const { return !m_stereoViews.empty(); }
	
	/*!
	 * Apply the effects to the stereo scene and copy it into the stereo output
	 *
	 * \return the output with both eyes side by side, nullptr if no scene was rendered
	 */
	ID3D11Texture2D * finishStereoScene();
	
	/*!
	 * Render everything except the 3D scene into another target of the window size (the VR interface layer)
	 * instead of the window, or into the window again for nullptr
	 */
	void setOutputTarget(ID3D11RenderTargetView * color, ID3D11DepthStencilView * depth);
	
	//! Write premultiplied alpha coverage to the alpha channel, see OpenGLRenderer::setPremultipliedAlphaOutput
	void setPremultipliedAlphaOutput(bool enable);
	
	struct OverlayVertex {
		float position[4]; //!< Clip space
		float uv[2];
	};
	
	/*!
	 * Draw a textured triangle strip into a target, for the VR desktop view
	 *
	 * \param blend Blend the premultiplied alpha texture over the target instead of replacing it
	 */
	void drawOverlay(ID3D11RenderTargetView * target, const Vec2i & size, ID3D11ShaderResourceView * texture,
	                 const OverlayVertex * vertices, size_t count, bool blend);
	
	//! The window image, which the interface is drawn into
	ID3D11Texture2D * windowTexture() const { return m_colorTarget.Get(); }
	ID3D11RenderTargetView * windowView() const { return m_colorView.Get(); }
	const Vec2i & windowSize() const { return m_size; }

private:
	
	//! A view of the scene in the scene target: the whole target, or one eye of the stereo scene
	struct SceneRegion {
		Rect pixels;
		glm::mat4x4 projection;
		glm::mat4x4 view;
		glm::mat4x4 previousProjection; //!< In the last frame, for the motion vectors
		glm::mat4x4 previousView;
	};
	
	//! \return true while the 3D scene is drawn into the stereo target
	bool stereoActive() const { return m_inScene && !m_stereoViews.empty(); }
	//! \return true if the temporal upscaler is used for the stereo scene (each eye on its own)
	bool stereoUpscaling() const;
	//! Upscale each eye of the stereo scene into the stereo upscaler output, nullptr if not upscaled
	ID3D11ShaderResourceView * runStereoUpscaler();
	std::vector<SceneRegion> sceneRegions() const;
	
	//! Issue a draw call once, or once for each eye with its viewport and matrices
	template <class DrawFunction>
	void drawViews(VertexType type, const DrawFunction & draw);
	void applyStereoView(VertexType type, size_t eye);
	
	//! Constants of the vertex shaders, see VSConstants
	void fillVSConstants(float * data, VertexType type, const glm::mat4x4 & transform, const glm::mat4x4 & view,
	                     const glm::mat4x4 & projection, const glm::mat4x4 & prevTransform,
	                     const Vec2i & viewSize) const;
	//! From pre-transformed vertices (window pixels) to clip space
	glm::mat4x4 screenTransform() const;
	
	ID3D11RenderTargetView * outputColorView() const { return m_outputColor ? m_outputColor : m_colorView.Get(); }
	ID3D11DepthStencilView * outputDepthView() const { return m_outputColor ? m_outputDepth : m_depthView.Get(); }
	
	//! Ambient occlusion, reflections and bloom for the resolved scene
	void postProcessScene();
	//! Copy the scene into the output with the color grading or a debug view
	void composeScene(ID3D11RenderTargetView * target, const Vec2i & size, ID3D11ShaderResourceView * upscaled,
	                  bool vignette);
	
	struct RingBuffer {
		
		ComPtr<ID3D11Buffer> buffer;
		size_t size = 0;
		size_t pos = 0;
		
		//! Upload data and return the byte offset, or size_t(-1) on failure.
		size_t upload(ID3D11DeviceContext * context, const void * data, size_t bytes, size_t alignment);
		
	};
	
	bool createSizeDependentResources();
	//! Generate or free the relief maps of the loaded textures after a setting changed
	void updateReliefMaps(bool wasEnabled);
	bool createSceneTargets(const Vec2i & size, UINT samples);
	void releaseSceneTargets();
	
	//! \return true if the 3D scene is rendered to separate targets
	bool sceneEnabled() const;
	
	//! \return true if motion vectors and depth are needed by the upscaler or a debug view
	bool upscalerInputsNeeded() const;
	
	//! Track the scene camera and detect camera cuts
	void updateSceneCamera();
	
	//! Generate motion vectors and normalized depth for the scene
	void renderSceneMotion();
	
	/*!
	 * Compute screen-space ambient occlusion from the scene depth
	 * \param apply multiply the resolved scene with it, false for the debug view
	 */
	void renderAmbientOcclusion(bool apply);
	void renderReflections();

	//! \return true if the scene shaders write the surface normals, for the reflections and the shadows
	bool surfaceTargetNeeded() const;

	//! \return true if dynamic shadows are drawn in the 3D scene
	bool shadowsEnabled() const;

	//! Create or free the shadow maps for the current quality
	bool updateShadowMaps();
	void releaseShadowMaps();

	/*!
	 * Draw the occluders and casters of the shadow casting lights into their cube maps
	 * \param cubes receives the cube map index of each light in m_shadowLights
	 */
	void renderShadowMaps(size_t * cubes);

	/*!
	 * Darken the parts of the scene that the shadow casting lights do not reach
	 * \param apply multiply the resolved scene with the shadows, false for the debug view
	 */
	void renderShadows(bool apply);
	
	/*!
	 * Blur the bright parts of the scene through the bloom chain
	 * \param apply add the result to the resolved scene, false for the debug view
	 */
	void renderBloom(bool apply);

	/*!
	 * The variant of a full screen shader for the scene that leaves out the pixels marked in the stencil (see
	 * setSceneEffectsExcluded), and the stencil to bind for it at t4, or the shader and no stencil
	 */
	ID3D11PixelShader * sceneMaskShader(ID3D11PixelShader * shader, ID3D11PixelShader * multisampled,
	                                    ID3D11ShaderResourceView * & mask) const;
	
	//! Create the requested upscaler if that was not tried yet
	void updateUpscaler();
	
	//! Run the upscaler on the scene, returns the upscaled image or nullptr
	ID3D11ShaderResourceView * runUpscaler();
	
	/*!
	 * Draw a full-screen triangle with the given pixel shader
	 *
	 * \param uvRect The part of the source textures covered by the viewport: offset and size
	 */
	void drawFullscreen(ID3D11PixelShader * shader, const Vec4f & uvRect = Vec4f(0.f, 0.f, 1.f, 1.f));
	
	//! Render target size divided by the window size
	Vec2f targetScale() const;
	D3D11_VIEWPORT toTargetViewport(const Rect & rect) const;
	D3D11_RECT toTargetRect(const Rect & rect) const;
	void bindRenderTargets();
	void releaseSizeDependentResources();
	bool compileShaders();
	
	void reinit();
	void shutdown();
	
	void flushState(VertexType type);
	void bindVertexBuffer(VertexType type, ID3D11Buffer * buffer, UINT stride, UINT offset);
	//! Model triangle lists are drawn as patches for the hull and domain shaders if tessellation is allowed
	void setPrimitive(Primitive primitive, bool allowTessellation = true);
	void bindTessellation(bool enable);
	bool drawFan(size_t count, size_t baseVertex);
	bool uploadIndices(const unsigned short * indices, size_t nindices, Primitive primitive, UINT & start,
	                   size_t & count);
	void invalidateCachedState();
	
	ID3D11RasterizerState * getRasterizerState(bool cull, unsigned depthOffset, bool wireframe, bool scissor);
	ID3D11BlendState * getBlendState(BlendingFactor src, BlendingFactor dst, bool alphaToCoverage,
	                                 bool colorWrite, bool premultipliedAlpha = false);
	//! \param stencil Set the stencil of the scene to 1: no effects there, see setSceneEffectsExcluded()
	ID3D11DepthStencilState * getDepthState(bool test, bool write, bool stencil = false);
	
	HWND m_window;
	
	ComPtr<ID3D11Device> m_device;
	ComPtr<ID3D11DeviceContext> m_context;
	ComPtr<IDXGISwapChain1> m_swapChain;
	D3D_FEATURE_LEVEL m_featureLevel;
	bool m_flipModel;
	bool m_allowTearing;
	int m_vsync;
	
	Vec2i m_size;
	UINT m_msaaSamples;
	UINT m_stereoSamples; //!< MSAA samples of the stereo scene (VR), independent of the window
	ComPtr<ID3D11Texture2D> m_colorTarget;
	ComPtr<ID3D11RenderTargetView> m_colorView;
	ComPtr<ID3D11Texture2D> m_depthTarget;
	ComPtr<ID3D11DepthStencilView> m_depthView;
	
	// VR: the interface layer replacing the window, see setOutputTarget()
	ID3D11RenderTargetView * m_outputColor;
	ID3D11DepthStencilView * m_outputDepth;
	bool m_premultipliedAlpha;
	
	// VR: the eyes of the stereo scene, see setStereoViews()
	std::vector<StereoView> m_stereoViews;
	Vec2i m_stereoSize; //!< Output with both eyes
	Vec2i m_stereoEyeSize; //!< One eye in the scene target, even so that the half size targets split evenly
	ComPtr<ID3D11Texture2D> m_stereoOutput;
	ComPtr<ID3D11RenderTargetView> m_stereoOutputView;
	ComPtr<ID3D11Texture2D> m_stereoUpscaled; //!< Output of the temporal upscaler, the size of m_stereoOutput
	ComPtr<ID3D11ShaderResourceView> m_stereoUpscaledView;
	std::vector<StereoView> m_previousStereoViews; //!< Of the last stereo frame, for the motion vectors
	bool m_lastSceneStereo = false; //!< The history of the upscaler is reset when switching
	ComPtr<ID3D11Buffer> m_stereoVSConstants[2];
	float m_stereoVSConstantsData[2][72];
	bool m_stereoVSConstantsValid[2];
	
	// 3D scene rendered at a lower resolution
	float m_sceneScale;
	bool m_inScene;
	bool m_drawingScene; //!< Between beginScene() and endScene(), also without the scene targets
	Vec2i m_sceneSize;
	ComPtr<ID3D11Texture2D> m_sceneColorTarget;
	ComPtr<ID3D11RenderTargetView> m_sceneColorView;
	ComPtr<ID3D11Texture2D> m_sceneDepthTarget;
	ComPtr<ID3D11DepthStencilView> m_sceneDepthView;
	ComPtr<ID3D11Texture2D> m_sceneResolved;
	ComPtr<ID3D11ShaderResourceView> m_sceneResolvedView;
	ComPtr<ID3D11RenderTargetView> m_sceneResolvedTargetView;
	
	// Screen-space ambient occlusion and the intermediate blur result
	bool m_ambientOcclusion;
	float m_ambientOcclusionStrength;
	ComPtr<ID3D11Texture2D> m_aoTarget;
	ComPtr<ID3D11RenderTargetView> m_aoView;
	ComPtr<ID3D11ShaderResourceView> m_aoResource;
	ComPtr<ID3D11Texture2D> m_aoBlurTarget;
	ComPtr<ID3D11RenderTargetView> m_aoBlurView;
	ComPtr<ID3D11ShaderResourceView> m_aoBlurResource;
	
	// Screen-space reflections: surface normal and reflectivity written by the scene shaders, and a copy of
	// the scene with mipmaps for blurry reflections
	float m_reflectionStrength;
	ComPtr<ID3D11Texture2D> m_surfaceTarget;
	ComPtr<ID3D11RenderTargetView> m_surfaceView;
	ComPtr<ID3D11Texture2D> m_surfaceResolved;
	ComPtr<ID3D11ShaderResourceView> m_surfaceResource;
	ComPtr<ID3D11Texture2D> m_reflectionColor;
	ComPtr<ID3D11ShaderResourceView> m_reflectionColorResource;
	UINT m_reflectionColorLevels;

	// Dynamic shadows: the light that reaches the surface written by the scene shaders, and two cube maps for each
	// shadow casting light, one with the static world geometry and one with the models of the current frame
	static constexpr size_t MaxShadowLights = 6;
	int m_shadowQuality; //!< 0 = off
	ComPtr<ID3D11Texture2D> m_shadingTarget;
	ComPtr<ID3D11RenderTargetView> m_shadingView;
	ComPtr<ID3D11Texture2D> m_shadingResolved;
	ComPtr<ID3D11ShaderResourceView> m_shadingResource;
	UINT m_shadowMapSize;
	size_t m_shadowMapLights; //!< Number of lights the shadow maps were created for
	ComPtr<ID3D11Texture2D> m_shadowWorldMaps;
	ComPtr<ID3D11Texture2D> m_shadowModelMaps;
	std::vector<ComPtr<ID3D11DepthStencilView>> m_shadowWorldFaces;
	std::vector<ComPtr<ID3D11DepthStencilView>> m_shadowModelFaces;
	ComPtr<ID3D11ShaderResourceView> m_shadowWorldResource;
	ComPtr<ID3D11ShaderResourceView> m_shadowModelResource;
	ComPtr<ID3D11SamplerState> m_shadowSampler;
	ComPtr<ID3D11RasterizerState> m_shadowRasterizer;
	struct ShadowSlot {
		ShadowLight light;
		bool used = false;
		bool worldValid = false; //!< The world cube map has the occluders around the current position
	};
	ShadowSlot m_shadowSlots[MaxShadowLights];
	std::vector<ShadowLight> m_shadowLights;
	// Static world geometry sorted into chunks for culling by the light range
	struct ShadowChunk {
		UINT start;
		UINT count;
		Vec3f min;
		Vec3f max;
	};
	ComPtr<ID3D11Buffer> m_shadowOccluders;
	std::vector<ShadowChunk> m_shadowChunks;
	// Model triangles of the current frame in world space
	std::vector<Vec3f> m_shadowCasters;
	Vec3f m_shadowCastersMin;
	Vec3f m_shadowCastersMax;
	ComPtr<ID3D11Buffer> m_shadowCasterBuffer;
	size_t m_shadowCasterCapacity;

	// Bloom chain, each level half the size of the previous one
	static constexpr size_t BloomLevels = 6;
	bool m_bloom;
	float m_bloomStrength;
	Vec2i m_bloomSizes[BloomLevels];
	ComPtr<ID3D11Texture2D> m_bloomTargets[BloomLevels];
	ComPtr<ID3D11RenderTargetView> m_bloomViews[BloomLevels];
	ComPtr<ID3D11ShaderResourceView> m_bloomResources[BloomLevels];
	bool m_sceneEffectsExcluded;
	ComPtr<ID3D11ShaderResourceView> m_sceneStencilResource; //!< The pixels without effects, see setSceneEffectsExcluded()
	
	size_t m_colorGrading; //!< Index of the color grading preset, 0 = off
	ComPtr<ID3D11ShaderResourceView> m_sceneDepthResource;
	UINT m_sceneSamples;
	float m_sceneLodBias;
	
	// Upscaler inputs: motion vectors in pixels (current to previous frame) and depth in [0, 1]
	ComPtr<ID3D11Texture2D> m_motionTarget;
	ComPtr<ID3D11RenderTargetView> m_motionView;
	ComPtr<ID3D11ShaderResourceView> m_motionResource;
	ComPtr<ID3D11Texture2D> m_linearDepthTarget;
	ComPtr<ID3D11RenderTargetView> m_linearDepthView;
	ComPtr<ID3D11ShaderResourceView> m_linearDepthResource;
	// Per-pixel motion of objects that provide their previous position, written while rendering the scene
	ComPtr<ID3D11Texture2D> m_objectMotionTarget;
	ComPtr<ID3D11RenderTargetView> m_objectMotionView;
	ComPtr<ID3D11ShaderResourceView> m_objectMotionResource;
	
	// Scene camera tracking
	glm::mat4x4 m_sceneProjection;
	glm::mat4x4 m_previousProjection;
	glm::mat4x4 m_sceneView;
	glm::mat4x4 m_previousView;
	bool m_hasPreviousScene;
	bool m_sceneRenderedLastFrame;
	bool m_sceneRenderedThisFrame;
	bool m_resetHistory;
	
	// Sub-pixel jitter for temporal upscalers, in pixels
	bool m_jitterEnabled;
	u32 m_jitterIndex;
	Vec2f m_jitter;
	
	int m_sceneDebugView;
	
	// Temporal upscaler
	std::string m_upscalerName;
	std::string m_upscalerPreset;
	float m_upscalerSharpness;
	bool m_upscalerCreated;
	bool m_dlssFailed; //!< nvngx_dlss.dll was found but DLSS could not be initialized
	bool m_fsrFailed; //!< The FidelityFX library was found but FSR could not be initialized
	std::unique_ptr<D3D11Upscaler> m_upscaler;
	ComPtr<ID3D11Texture2D> m_upscaledTarget;
	ComPtr<ID3D11ShaderResourceView> m_upscaledView;
	LONGLONG m_lastUpscaleTime;
	
	ComPtr<ID3D11VertexShader> m_vertexShaders[VertexTypeCount];
	ComPtr<ID3D11InputLayout> m_inputLayouts[VertexTypeCount];
	ComPtr<ID3D11PixelShader> m_pixelShader;
	ComPtr<ID3D11PixelShader> m_pixelShaderSampleShading;
	ComPtr<ID3D11VertexShader> m_clearVertexShader;
	ComPtr<ID3D11PixelShader> m_clearPixelShader;
	ComPtr<ID3D11VertexShader> m_blitVertexShader;
	ComPtr<ID3D11VertexShader> m_modelPatchVertexShader;
	ComPtr<ID3D11HullShader> m_modelHullShader;
	ComPtr<ID3D11DomainShader> m_modelDomainShader;
	ComPtr<ID3D11PixelShader> m_blitPixelShader;
	ComPtr<ID3D11SamplerState> m_blitSampler;
	ComPtr<ID3D11Buffer> m_blitConstants;
	Vec4f m_blitRect;
	ComPtr<ID3D11VertexShader> m_overlayVertexShader;
	ComPtr<ID3D11InputLayout> m_overlayLayout;
	ComPtr<ID3D11PixelShader> m_motionPixelShader;
	ComPtr<ID3D11PixelShader> m_motionPixelShaderMS;
	ComPtr<ID3D11PixelShader> m_debugDepthPixelShader;
	ComPtr<ID3D11PixelShader> m_debugMotionPixelShader;
	ComPtr<ID3D11PixelShader> m_debugObjectMotionPixelShader;
	ComPtr<ID3D11Buffer> m_motionConstants;
	ComPtr<ID3D11Buffer> m_aoConstants;
	ComPtr<ID3D11PixelShader> m_aoPixelShader;
	ComPtr<ID3D11PixelShader> m_aoBlurPixelShader;
	ComPtr<ID3D11PixelShader> m_aoBlurVerticalPixelShader;
	ComPtr<ID3D11PixelShader> m_aoApplyPixelShader;
	ComPtr<ID3D11PixelShader> m_aoApplyPixelShaderMS;
	ComPtr<ID3D11PixelShader> m_debugAOPixelShader;
	ComPtr<ID3D11Buffer> m_reflectionConstants;
	ComPtr<ID3D11PixelShader> m_reflectionPixelShader;
	ComPtr<ID3D11Buffer> m_bloomConstants;
	ComPtr<ID3D11PixelShader> m_bloomPrefilterPixelShader;
	ComPtr<ID3D11PixelShader> m_bloomPrefilterPixelShaderMS;
	ComPtr<ID3D11PixelShader> m_bloomDownsamplePixelShader;
	ComPtr<ID3D11PixelShader> m_bloomUpsamplePixelShader;
	ComPtr<ID3D11PixelShader> m_bloomCompositePixelShader;
	ComPtr<ID3D11Buffer> m_gradingConstants;
	ComPtr<ID3D11PixelShader> m_gradingPixelShader;
	ComPtr<ID3D11Buffer> m_shadowPassConstants;
	ComPtr<ID3D11Buffer> m_shadowConstants;
	ComPtr<ID3D11VertexShader> m_shadowVertexShader;
	ComPtr<ID3D11InputLayout> m_shadowInputLayout;
	ComPtr<ID3D11PixelShader> m_shadowCasterPixelShader;
	ComPtr<ID3D11PixelShader> m_shadowPixelShader;
	ComPtr<ID3D11PixelShader> m_shadowPixelShaderMS;
	ComPtr<ID3D11Buffer> m_vsConstants;
	ComPtr<ID3D11Buffer> m_psConstants;
	ComPtr<ID3D11Buffer> m_clearConstants;
	ComPtr<ID3D11Buffer> m_lightConstants;
	
	RingBuffer m_vertexRing;
	RingBuffer m_indexRing;
	std::vector<unsigned short> m_indexScratch;
	
	std::unordered_map<u32, ComPtr<ID3D11RasterizerState>> m_rasterizerStates;
	std::unordered_map<u32, ComPtr<ID3D11BlendState>> m_blendStates;
	std::unordered_map<u32, ComPtr<ID3D11DepthStencilState>> m_depthStates;
	
	typedef boost::intrusive::list<D3D11Texture, boost::intrusive::constant_time_size<false>> TextureList;
	TextureList m_textures;
	
	float m_maximumAnisotropy;
	float m_maximumSupportedAnisotropy;
	
	Rect m_viewport;
	Rect m_scissor;
	bool m_wireframe;
	bool m_hasMSAA;
	
	glm::mat4x4 m_projection;
	glm::mat4x4 m_view;
	
	Color4f m_fogColor;
	float m_fogStart;
	float m_fogEnd;
	
	// Cached device state
	bool m_stateValid;
	VertexType m_currentVertexType;
	bool m_modelTessellation; //!< Set around model batches by setModelTessellation()
	bool m_tessellationBound; //!< The hull and domain shaders are bound
	ID3D11Buffer * m_currentVertexBuffer;
	UINT m_currentVertexOffset;
	D3D11_PRIMITIVE_TOPOLOGY m_currentTopology;
	ID3D11RasterizerState * m_currentRasterizer;
	ID3D11BlendState * m_currentBlend;
	ID3D11DepthStencilState * m_currentDepth;
	ID3D11PixelShader * m_currentPixelShader;
	ID3D11ShaderResourceView * m_currentViews[3];
	ID3D11SamplerState * m_currentSamplers[3];
	ID3D11ShaderResourceView * m_currentNormalView;
	static constexpr UINT NormalMapSlot = 3;
	float m_vsConstantsData[72];
	bool m_vsConstantsValid;
	unsigned char m_psConstantsData[160];
	bool m_psConstantsValid;
	
	// Per-pixel lighting of world geometry
	bool m_pixelLighting;
	size_t m_pixelLightCount; //!< Number of lights in m_lightConstants
	float m_normalMapStrength;
	float m_parallaxStrength;
	float m_specularStrength;
	bool m_waterSurface;
	float m_effectTime; //!< Seconds for animated surfaces (lava), fixed during a frame
	ComPtr<ID3D11PixelShader> m_normalMapPixelShader;
	bool m_pixelLightsWarned;
	
	// Debug snapshot, see ARX_D3D11_SNAPSHOT
	std::string m_snapshotPath;
	LONGLONG m_snapshotTime;
	
	// Debug log of the average frame rate, see ARX_D3D11_FPS_LOG
	std::string m_fpsLogPath;
	LONGLONG m_fpsLogStart;
	u32 m_fpsLogFrames;
	u32 m_fpsLogTessellatedDraws;
	u32 m_fpsLogModelDraws;
	
	friend class D3D11TextureStage;
	
};

#endif // ARX_GRAPHICS_D3D11_D3D11RENDERER_H
