#pragma once

#include "Util.h"
#include "Buffer.h"
#include "FidelityFX.h"
#include "Streamline.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <vector>
#include <winrt/base.h>

// MGPU Scaling: FO4Upscaling's Upscaling plugin, merged into this DLL. Its own namespace keeps
// its classes (Upscaling, FidelityFX, Streamline, Buffer.h, DX11Hooks) apart from the
// frame-generation part's classes of the same names.
namespace up
{

const uint renderTargetsPatch[] = { 20, 57, 24, 25, 23, 58, 59, 28, 3, 9, 60, 61, 4, 29, 1, 36, 37, 22, 10, 11, 7, 8, 64, 14, 16 };

/**
 * @class Upscaling
 * @brief Main upscaling manager that handles FSR3 and DLSS upscaling for Fallout 4
 *
 * This class manages all aspects of upscaling including:
 * - Dynamic render target scaling
 * - Sampler state mipmap bias adjustment
 * - Depth buffer management
 * - Integration with FSR3 and DLSS backends
 */
class Upscaling : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
{
public:
	// ========================================
	// Singleton & Initialization
	// ========================================

	/**
	 * @brief Get the singleton instance
	 * @return Pointer to the global Upscaling instance
	 */
	static Upscaling* GetSingleton()
	{
		static Upscaling singleton;
		return &singleton;
	}

	/**
	 * @brief Initialize the upscaling system after game data is loaded
	 *
	 * Registers event sinks and loads initial settings from INI file
	 */
	void OnDataLoaded();

	/**
	 * @brief Install all game engine hooks required for upscaling
	 *
	 * Patches render pipeline, TAA shaders, dynamic resolution, and other
	 * game systems to integrate upscaling functionality
	 */
	static void InstallHooks();

	// ========================================
	// Settings & Configuration
	// ========================================

	/**
	 * @enum UpscaleMethod
	 * @brief Available upscaling methods
	 */
	enum class UpscaleMethod
	{
		kDisabled,     ///< No upscaling, native TAA
		kFSR,          ///< AMD FidelityFX Super Resolution 3
		kDLSS,         ///< NVIDIA Deep Learning Super Sampling
		kSecondaryGPU  ///< FG-GPU1: render scale, jitter and no TAA here; AMD FSR 4.1 runs on the second GPU
	};

	// ========================================
	// FG-GPU1: upscaling on the second GPU
	// ========================================

	/**
	 * @brief The frame-generation part's side of kSecondaryGPU
	 *
	 * The frame-generation part of this plugin implements these (SecondaryUpscale.cpp). The
	 * upscaler keeps doing everything that makes a frame upscalable (render scale, jitter, TAA
	 * off, mip bias, the dynamic resolution fixes) and skips its own upscale; the frame-generation
	 * part sends the render-resolution scene to the second GPU, runs FSR 4.1 there and fills the
	 * full-size frame buffer for the UI. Until its FSR 4.1 context exists the method falls back
	 * to native resolution with TAA.
	 */
	struct SecondaryGPU
	{
		using ReadyFn = bool (*)(uint32_t, uint32_t);
		using SetFrameFn = void (*)(bool, uint32_t, uint32_t, float, float, float);

		bool resolved = false;
		ReadyFn ready = nullptr;
		SetFrameFn setFrame = nullptr;

		void Resolve();
		[[nodiscard]] bool Available() const noexcept { return ready && setFrame; }
	};

	SecondaryGPU secondaryGPU;

	/**
	 * @brief Whether the second GPU can upscale this frame at the render size kSecondaryGPU uses
	 */
	bool SecondaryGPUReady();

	/**
	 * @brief Render size for a display size at the current quality mode
	 *
	 * The same arithmetic the jitter, the frame-generation plugin and the second GPU use.
	 */
	static uint32_t RenderExtent(uint32_t a_displayExtent, float a_resolutionScale);

	/**
	 * @struct Settings
	 * @brief User-configurable upscaling settings
	 */
	struct Settings
	{
		uint upscaleMethodPreference = (uint)UpscaleMethod::kDLSS; ///< Preferred upscaling method (3 = FSR 4.1 on the second GPU)
		uint qualityMode = 1;									   ///< Quality mode: 0=Native AA, 1=Quality, 2=Balanced, 3=Performance, 4=Ultra Performance
		float sharpness = 0.5f;									   ///< Post-upscale sharpening: 0.0=off, 1.0=max
		float mipLODBiasOffset = 0.0f;							   ///< Offset added to automatic mipmap LOD bias (log2(scale) - 1.0 + offset)
		bool nativeInMenus = true;								   ///< Render natively in menus with their own 3D (hidden test switch)
	};

	Settings settings;

	/**
	 * @brief Load settings from MCM configuration file
	 *
	 * Reads the [Upscaling] section of Data/MCM/Settings/MGPUScaling.ini (over the shipped
	 * defaults) and updates the settings struct
	 */
	void LoadSettings();

	/**
	 * @brief Determine which upscaling method should be used
	 * @param a_checkMenu If true, disable upscaling when certain menus are open
	 * @return The active upscaling method
	 *
	 * Falls back to FSR if DLSS is not available but preferred
	 */
	UpscaleMethod GetUpscaleMethod(bool a_checkMenu);

	/**
	 * @brief Whether this frame renders natively: a freeze-frame menu background, or (bNativeInMenus)
	 * one of the menus that draw their own 3D
	 *
	 * Those menus' open state comes from MenuOpenCloseEvent (ProcessEvent), not from a lookup in the
	 * UI's menu map: CommonLibF4's UI::GetMenu takes BSReadWriteLock::lock_read, which has no address
	 * for Fallout 4 1.10.163, so the lookup crashed that version on its first world frame.
	 */
	bool CheckNativeMenuOpen();

	/// One bit per menu in Upscaling.cpp's kNativeMenuNames, set while that menu is open (ProcessEvent).
	std::atomic<std::uint32_t> nativeMenusOpen{ 0 };

	/**
	 * @brief Get quality mode, clamped for ENB compatibility
	 * @return 0 (Native AA) when ENB is loaded, otherwise user's setting
	 *
	 * Sub-native quality modes cause viewport compounding through ENB's
	 * D3D11 wrapper pipeline. Native AA (DLAA/FSR) works at 1:1 resolution.
	 */
	uint GetEffectiveQualityMode();

	/**
	 * @brief Process menu open/close events
	 * @param a_event The menu event
	 * @param a_source Event source (unused)
	 * @return Event control flag
	 *
	 * Tracks the menus that render natively (nativeMenusOpen) and reloads settings when the pause
	 * menu is closed
	 */
	RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*);

	// ========================================
	// Main Upscaling Operations
	// ========================================

	/**
	 * @brief Update camera jitter for temporal anti-aliasing
	 *
	 * Calculates per-frame jitter offsets, updates sampler states, render targets,
	 * and manages resource creation/destruction based on active upscaling method
	 */
	void UpdateUpscaling();

	/**
	 * @brief Perform upscaling operation
	 *
	 * Executes the active upscaling method (FSR3 or DLSS) to upscale the
	 * rendered image from render resolution to display resolution
	 */
	void Upscale();

	/**
	 * @brief Check and manage upscaling resources
	 *
	 * Creates or destroys upscaling resources when switching between
	 * different upscaling methods
	 */
	void CheckResources();

	float2 jitter = { 0, 0 };  ///< Current frame's camera jitter offset
	UpscaleMethod upscaleMethodNoMenu = UpscaleMethod::kDisabled;
	UpscaleMethod upscaleMethod = UpscaleMethod::kDisabled;

	// ========================================
	// Render Target Management
	// ========================================

	/**
	 * @brief Update all render targets for new resolution scaling
	 * @param a_currentWidthRatio Width scale factor (e.g., 0.67 for balanced mode)
	 * @param a_currentHeightRatio Height scale factor
	 *
	 * Recreates proxy render targets when resolution changes
	 */
	void UpdateRenderTargets(float a_currentWidthRatio, float a_currentHeightRatio);

	/**
	 * @brief Override game render targets with scaled proxy targets
	 * @param a_indicesToCopy Optional array of render target indices that require expensive copy. Empty = copy all.
	 *
	 * Temporarily replaces game render targets with lower resolution proxies
	 * during main rendering pass
	 */
	void OverrideRenderTargets(std::initializer_list<int> a_indicesToCopy = {});

	/**
	 * @brief Restore original render targets
	 * @param a_indicesToCopy Optional list of render target indices that require expensive copy. Empty = copy all.
	 *
	 * Restores full resolution render targets after scaled rendering is complete
	 */
	void ResetRenderTargets(std::initializer_list<int> a_indicesToCopy = {});

	/**
	 * @brief Update a single render target
	 * @param index Render target index
	 * @param a_currentWidthRatio Width scale factor
	 * @param a_currentHeightRatio Height scale factor
	 */
	void UpdateRenderTarget(int index, float a_currentWidthRatio, float a_currentHeightRatio);

	/**
	 * @brief Override a single render target
	 * @param index Render target index
	 * @param a_doCopy If true, performs expensive copy of texture content. If false, only swaps pointers.
	 */
	void OverrideRenderTarget(int index, bool a_doCopy = true);

	/**
	 * @brief Reset a single render target
	 * @param index Render target index
	 * @param a_doCopy If true, performs expensive copy of texture content. If false, only swaps pointers.
	 */
	void ResetRenderTarget(int index, bool a_doCopy = true);

	struct ProxySize
	{
		UINT width = 0;
		UINT height = 0;
	};
	RE::BSGraphics::RenderTarget originalRenderTargets[101];      ///< Original full-resolution render targets
	RE::BSGraphics::RenderTarget proxyRenderTargets[101];         ///< Scaled proxy render targets
	ProxySize proxyRenderTargetSizes[101]{};                      ///< Cached proxy dimensions (avoids per-frame GetDesc)
	RE::BSGraphics::RenderTargetProperties originalRenderTargetData[101];  ///< Original RT properties

	// ========================================
	// Sampler State Management
	// ========================================

	/**
	 * @brief Update sampler states with mipmap LOD bias
	 * @param a_currentMipBias Mipmap bias to apply (negative = sharper textures)
	 *
	 * Creates modified sampler states with adjusted mip bias to compensate
	 * for lower render resolution
	 */
	void UpdateSamplerStates(float a_currentMipBias);

	/**
	 * @brief Override game sampler states with biased versions
	 *
	 * Applies sampler states with negative LOD bias during rendering
	 */
	void OverrideSamplerStates();

	/**
	 * @brief Restore original sampler states
	 */
	void ResetSamplerStates();

	std::array<ID3D11SamplerState*, 320> originalSamplerStates;  ///< Original game sampler states
	std::array<ID3D11SamplerState*, 320> biasedSamplerStates;	 ///< Modified sampler states with LOD bias

	// ========================================
	// Depth Management
	// ========================================

	/**
	 * @brief Override depth buffer with upscaled version
	 * @param a_doCopy If true, performs expensive copy of depth content. If false, only swaps pointers.
	 *
	 * Replaces depth buffer SRV with full-resolution depth for correct
	 * depth testing in post-processing effects
	 */
	void OverrideDepth(bool a_doCopy = true);

	/**
	 * @brief Restore original depth buffer
	 */
	void ResetDepth();

	/**
	 * @brief Copy and upscale depth buffers
	 */
	void CopyDepth();

	ID3D11ShaderResourceView* originalDepthView;	    ///< Original depth buffer SRV
	std::unique_ptr<Texture2D> depthOverrideTexture;    ///< Dynamic resolution depth override texture

	// ========================================
	// Shader Management
	// ========================================

	/**
	 * @brief Patch screen-space reflections shader
	 *
	 * Injects custom SSR shader that properly handles scaled render targets
	 */
	void PatchSSRShader();

	/**
	 * @brief Get or compile motion vector dilation shader
	 * @return Compiled compute shader
	 *
	 * Dilates motion vectors for better temporal stability in DLSS
	 */
	ID3D11ComputeShader* GetDilateMotionVectorCS();

	/**
	 * @brief Get or compile depth override shader
	 * @return Compiled compute shader
	 *
	 * Upscales depth buffer from render to display resolution
	 */
	ID3D11ComputeShader* GetOverrideLinearDepthCS();

	/**
	 * @brief Get or compile depth override shader
	 * @return Compiled compute shader
	 *
	 * Copies depth buffer
	 */
	ID3D11ComputeShader* GetOverrideDepthCS();

	/**
	 * @brief Get or compile custom SSR raytracing pixel shader
	 * @return Compiled pixel shader
	 */
	ID3D11PixelShader* GetBSImagespaceShaderSSLRRaytracing();

	/**
	 * @brief Get constant buffer for upscaling parameters
	 * @return Pointer to constant buffer
	 *
	 * Contains screen size, render size, and camera data
	 */
	ConstantBuffer* GetUpscalingCB();

	/**
	 * @brief Update and bind upscaling constant buffer
	 * @param a_context D3D11 device context
	 * @param a_screenSize Display resolution
	 * @param a_renderSize Render resolution
	 *
	 * Helper function to fill and bind the upscaling CB to slot 0
	 * Automatically reads camera parameters from the game engine
	 */
	void UpdateAndBindUpscalingCB(ID3D11DeviceContext* a_context, float2 a_screenSize, float2 a_renderSize);

	/**
	 * @brief Updates game settings
	 */
	void UpdateGameSettings();

	// ========================================
	// Resource Management
	// ========================================

	/**
	 * @brief Create upscaling-specific resources
	 *
	 * Creates textures needed for DLSS (dilated motion vectors)
	 */
	void CreateUpscalingResources();

	/**
	 * @brief Destroy upscaling-specific resources
	 */
	void DestroyUpscalingResources();

	std::unique_ptr<Texture2D> upscalingTexture;           ///< Intermediate upscaling texture
	std::unique_ptr<Texture2D> dilatedMotionVectorTexture; ///< Dilated motion vectors for DLSS

	/**
	 * @struct UpscalingCB
	 * @brief Constant buffer structure for upscaling shaders
	 */
	struct UpscalingCB
	{
		uint ScreenSize[2];    ///< Display resolution (width, height)
		uint RenderSize[2];    ///< Render resolution (width, height)
		float4 CameraData;     ///< Camera parameters (far, near, far-near, far*near)
	};

private:
	// ========================================
	// Shader Resources (Private)
	// ========================================

	winrt::com_ptr<ID3D11ComputeShader> rcas;                        ///< RCAS sharpening shader
	winrt::com_ptr<ID3D11ComputeShader> dilateMotionVectorCS;        ///< Motion vector dilation shader
	winrt::com_ptr<ID3D11ComputeShader> overrideLinearDepthCS;       ///< Linear depth upscaling shader
	winrt::com_ptr<ID3D11ComputeShader> overrideDepthCS;             ///< Depth copy shader
	winrt::com_ptr<ID3D11PixelShader> BSImagespaceShaderSSLRRaytracing;  ///< Custom SSR shader
};

}  // namespace up
