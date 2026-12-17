
#pragma once

#include "vk_loader.h"
#include <vk_types.h>
#include <vk_initializers.h>
#include <vk_descriptors.h>
#include <vk_descriptor_system.h>

#include "vk_mem_alloc.h"
#include <GpuData.h>
//bootstrap library
#include "camera.h"
#include "light_system.h"
#include "material_system.h"
#include "pipeline_registry.h"
#include "render_pass.h"
#include "Renderpasses/geometry_pass.h"
#include "Renderpasses/light_binning_pass.h"
#include "Renderpasses/ContactShadow_pass.h"
#include "Renderpasses/transparent_pass.h"
#include "VkBootstrap.h"
#include "vk_scene.h"
#include "vk_outliner.h"
#include "Renderpasses/shadow_pass.h"
#include "GlobalilluminationStructure/ray_tracing_scene.h"
#include "GlobalilluminationStructure/ddgi_volume.h"
#include "Renderpasses/ddgi_probe_trace_pass.h"
#include "Renderpasses/ddgi_probe_blend_pass.h"
#include "Renderpasses/ddgi_probe_debug_pass.h"
#include "Renderpasses/tone_map_pass.h"
#include "Renderpasses/taa_pass.h"
#include "environment_lighting.h"
#include "scene_scripts.h"
#include "script_inspector.h"

#include <array>

#if defined(_WIN32)
	#define WIN32_LEAN_AND_MEAN
	#define NOMINMAX
	#include <windows.h>
#elif defined(__linux__)
	#include <dlfcn.h>
#endif


#include "renderdoc_app.h"

struct DeletionQueue
{
	std::deque<std::function<void()>> deletors;

	void push_function(std::function<void()>&& function) {
		deletors.push_back(function);
	}

	void flush() {
		// reverse iterate the deletion queue to execute all the functions
		for (auto it = deletors.rbegin(); it != deletors.rend(); it++) {
			(*it)(); //call functors
		}

		deletors.clear();
	}
};

struct FrameData {

	VkCommandPool _commandPool;
	VkCommandBuffer _mainCommandBuffer;
	VkSemaphore _swapchainSemaphore;
	VkFence _renderFence;
	DeletionQueue _deletionQueue;
	DescriptorAllocatorGrowable _frameDescriptorsAllocator;



	// 1. 每帧独享的物体数据 SSBO (Binding 1)
	AllocatedBuffer objectStorageBuffer;

	// 2. 每帧独享的摄像机数据 UBO (Binding 0)

	AllocatedBuffer cameraBuffer;

	// 3. 指向上面两个 Buffer 的描述符集 (Set 0)
	VkDescriptorSet globalDescriptor;

	// Lighting resources owned by the engine frame, filled by LightSystem.
	AllocatedBuffer lightDataBuffer;
	AllocatedBuffer lightBuffer;
	AllocatedBuffer clusterLightMaskBuffer{};
	VkDescriptorSet lightDescriptor{ VK_NULL_HANDLE };
};

struct ComputePushConstants {
	glm::vec4 data1;
	glm::vec4 data2;
	glm::vec4 data3;
	glm::vec4 data4;
};
struct ComputeEffect {
	const char* name;

	VkPipeline pipeline;
	VkPipelineLayout layout;

	ComputePushConstants data;
};
struct RenderPassStats {
	int drawcall_count{0};
	int triangle_count{0};
	float cpu_time_ms{0.f};
};

struct EngineStats {
	float frametime{0.f};
	int triangle_count{0};
	int drawcall_count{0};
	float scene_update_time{0.f};
	float mesh_draw_time{0.f};
	RenderPassStats shadow;
	RenderPassStats geometry;
	RenderPassStats lightBinning;
	RenderPassStats lighting;
	RenderPassStats transparent;

	void reset_pass_stats()
	{
		triangle_count = 0;
		drawcall_count = 0;
		mesh_draw_time = 0.f;
		shadow = {};
		geometry = {};
		lightBinning = {};
		lighting = {};
		transparent = {};
	}
};
class VulkanEngine;
struct GLTFMetallic_Roughness {
	MaterialPipeline* opaquePipeline{nullptr};
	MaterialPipeline* transparentPipeline{nullptr};
	MetallicRoughnessTechnique technique;

	struct MaterialConstants {
		glm::vec4 colorFactors;
		// x metallic, y perceptual roughness, z normal scale, w occlusion strength
		glm::vec4 metal_rough_factors;
		//padding, we need it anyway for uniform buffers
		glm::vec4 emissive_factors; // 发光因子 (rgb), w可存 emissive strength 或 alpha cutoff

		uint32_t colorTexID;
		uint32_t metalRoughTexID;
		uint32_t normalTexID;
		uint32_t occlusionTexID;

		uint32_t emissiveTexID;
		MaterialFlags materialFlags;
		uint32_t pad1;
		uint32_t pad2;

		// 调整 padding 以保证正确的字节对齐 (比如满足 256 字节)
		glm::vec4 extra[12];
	};
	static_assert(sizeof(MaterialConstants) == 272);
	static_assert(offsetof(MaterialConstants, colorFactors) == 0);
	static_assert(offsetof(MaterialConstants, colorTexID) == 48);
	static_assert(offsetof(MaterialConstants, emissiveTexID) == 64);
	static_assert(offsetof(MaterialConstants, extra) == 80);

	struct MaterialResources {
		AllocatedImage colorImage;
		VkSampler colorSampler;
		AllocatedImage metalRoughImage;
		VkSampler metalRoughSampler;

		AllocatedImage normalImage;         // 法线贴图
		VkSampler normalSampler;
		AllocatedImage occlusionImage;      // AO 遮蔽贴图
		VkSampler occlusionSampler;
		AllocatedImage emissiveImage;       // 发光贴图
		VkSampler emissiveSampler;

		MaterialConstants data;
	};

	DescriptorWriter writer;

	void build_pipelines(VulkanEngine* engine);
	void clear_resources(VkDevice device);

	MaterialInstance write_material(VkDevice device, MaterialSurface surface, const MaterialResources& resources, DescriptorAllocatorGrowable& descriptorAllocator);
};
constexpr unsigned int FRAME_OVERLAP = 3;

struct DDGIUpdateTiming {
    bool available{false};
    bool automaticBudget{true};
    float targetGpuMs{2.f};
    float traceGpuMs{0.f};
    float blendGpuMs{0.f};
    float totalGpuMs{0.f};
};

class VulkanEngine {
public:

	bool _isInitialized{ false };
	int _frameNumber {0};
	bool stop_rendering{ false };
	VkExtent2D _windowExtent{ 2500 , 1400 };

	struct SDL_Window* _window{ nullptr };

	VkInstance _instance;// Vulkan library handle
	VkDebugUtilsMessengerEXT _debug_messenger;// Vulkan debug output handle
	VkPhysicalDevice _chosenGPU;// GPU chosen as the default device
	VkDevice _device; // Vulkan device for commands
	VkSurfaceKHR _surface;// Vulkan window surface

	VkSwapchainKHR _swapchain;
	VkFormat _swapchainImageFormat;

	std::vector<VkImage> _swapchainImages;
	std::vector<VkImageView> _swapchainImageViews;
	VkExtent2D _swapchainExtent;

	FrameData _frames[FRAME_OVERLAP];
	std::vector<VkSemaphore> _renderSemaphores;
	FrameData& get_current_frame() { return _frames[_frameNumber % FRAME_OVERLAP]; };


	VkQueue _graphicsQueue;
	uint32_t _graphicsQueueFamily;

	DeletionQueue _mainDeletionQueue;

	VmaAllocator _allocator;

	AllocatedImage _drawImage;
	AllocatedImage _depthImage;
	AllocatedImage _contactShadowImage;
	AllocatedImage _gAlbedo;   // linear base color
	AllocatedImage _gNormal;   // encoded world normal + metallic
	AllocatedImage _gORM;      // roughness + ambient occlusion + octahedral geometric normal
	AllocatedImage _gEmissive; // linear HDR emissive

	VkExtent2D _drawExtent;
	float renderScale{1.f};

	VkDescriptorSetLayout _gBufferDescriptorLayout;
	VkDescriptorSet _gBufferDescriptorSet;

	VkPipelineLayout _deferredLightingPipelineLayout;
	VkPipeline _deferredLightingPipeline;
	// --------------------------

	DescriptorAllocatorGrowable globalDescriptorAllocator;
	DescriptorSystem _descriptorSystem;
	PipelineRegistry pipelineRegistry;
	LightSystem lightSystem;
	RayTracingScene rayTracingScene;
	DDGIVolume ddgiVolume;
	EnvironmentLighting environmentLighting;
	DDGIProbeTracePass ddgiProbeTracePass;
	DDGIProbeBlendPass ddgiProbeBlendPass;
	DDGIProbeDebugPass ddgiProbeDebugPass;
	DDGIUpdateTiming ddgiTiming;
	ToneMapPass toneMapPass;
    TAAPass taaPass;
	GeometryPass geometryPass;
	int pbrDebugMode{0};
	bool pbrEmissiveEnabled{true};
    LightBinningPass lightBinningPass;
    ShadowPass shadowPass;
    ContactShadowPass contactShadowPass;
    TransparentPass transparentPass;
	// --- Bindless Setup ---
	VkDescriptorSetLayout _bindlessDescriptorLayout;
	VkDescriptorSet _bindlessDescriptorSet;
	AllocatedBuffer _materialBuffer;

	uint32_t bindlessTextureCount{0};
	uint32_t bindlessMaterialCount{0};

	uint32_t upload_bindless_texture(VkImageView view, VkSampler sampler);
	uint32_t upload_bindless_material(const GLTFMetallic_Roughness::MaterialConstants& materialData);

	VkDescriptorSet _drawImageDescriptors;
	VkDescriptorSetLayout _drawImageDescriptorLayout;


	VkPipelineLayout _gradientPipelineLayout;

	// immediate submit structures
	VkFence _immFence;
	VkCommandBuffer _immCommandBuffer;
	VkCommandPool _immCommandPool;


	std::vector<ComputeEffect> backgroundEffects;
	int currentBackgroundEffect{1};

	VkPipelineLayout _trianglePipelineLayout;
	VkPipeline _trianglePipeline;

	std::vector<std::shared_ptr<MeshAsset>> testMeshes;
	MaterialInstance defaultData;
	GLTFMetallic_Roughness metalRoughMaterial;
	Camera mainCamera;
	AllocatedImage create_image(VkExtent3D size, VkFormat format, VkImageUsageFlags usage, bool mipmapped = false);
	AllocatedImage create_image(void* data, VkExtent3D size, VkFormat format, VkImageUsageFlags usage, bool mipmapped = false);

	AssetManager assetManager;
	RenderScene renderScene;
	SceneOutliner sceneOutliner;

	std::unordered_map<std::string, std::shared_ptr<LoadedScene>> loadedScenes;
	std::vector<std::string> sceneLibrary;
	std::string activeSceneName;

    // Destroy scripting before loadedScenes; its adapter keeps weak node references.
    SceneScripts sceneScripts;
    ScriptInspector scriptInspector;

#pragma region DebugVariables
	EngineStats stats;
	RENDERDOC_API_1_1_2* rdoc_api = nullptr;
	bool capture_next_frame{ false };
	void init_renderdoc();
#pragma endregion


	void destroy_image(const AllocatedImage& img);



	void init_triangle_pipeline();

	void lighting_pass(LightingPassContext& ctx);

	static VulkanEngine& Get();

	//initializes everything in the engine
	void init(bool hiddenWindow = false, bool loadDefaultScene = true);

	//shuts down the engine
	void cleanup();
	void draw_background(VkCommandBuffer cmd);

	//draw loop
	void draw();

	//run main loop
	void run();
    void draw_editor_frame(float deltaTime);
    void open_script_gallery(bool startPlaying = true, const std::filesystem::path& settingsScene = {});
    int run_script_gallery_validation();
    int run_taa_validation();
    int run_taa_sponza_validation();
    int run_cornell_validation();
    int run_clustered_validation();
    int run_scripting_validation();
    int run_script_showcase();
    int run_ddgi_validation(bool temporal = false, bool rotation = false, int responseMode = 0);
	void immediate_submit(std::function<void(VkCommandBuffer cmd)>&& function);
	RenderPassFrameContext make_pass_frame_context(VkCommandBuffer cmd);

	AllocatedBuffer create_buffer(size_t allocSize, VkBufferUsageFlags usage, VmaMemoryUsage memoryUsage);

	void destroy_buffer(const AllocatedBuffer &buffer);


	GPUMeshBuffers uploadMesh(std::span<uint32_t> indices, std::span<Vertex> vertices);


	bool resize_requested{ false };

	GPUSceneData sceneData;

	VkDescriptorSetLayout _gpuSceneDataDescriptorLayout;


	//tex
	AllocatedImage _whiteImage;
	AllocatedImage _blackImage;
	AllocatedImage _greyImage;
	AllocatedImage _errorCheckerboardImage;
	AllocatedImage _defaultNormalImage; // NEW

	VkSampler _defaultSamplerLinear;
	VkSampler _defaultSamplerNearest;


	DrawContext mainDrawContext;
	std::unordered_map<std::string, std::shared_ptr<Node>> loadedNodes;

	void update_scene();
	void init_camera();
	bool load_scene_from_path(const std::string& path);
	void set_active_scene(const std::string& sceneName);
	void register_runtime_mesh(const MeshAsset& mesh);
private:
	std::unordered_map<const MeshAsset*, uint32_t> _rayTracingBLASIndices;
	std::vector<RayTracingInstanceDesc> _lastRayTracingInstances;
	bool _rayTracingBuildCompletionLogged{false};
	bool _frameFenceTimeoutWarningPrinted{false};
	VkQueryPool _ddgiTimestampPool{VK_NULL_HANDLE};
	uint32_t _ddgiTimestampValidBits{0};
	float _ddgiTimestampPeriodNs{0.f};
	std::array<bool, FRAME_OVERLAP> _ddgiTimingPending{};
	uint32_t _ddgiBudgetSamples{0};

	void rebuild_ray_tracing_scene(const LoadedScene& scene);
	void sync_ray_tracing_instances();
	void init_vulkan();
	void init_ddgi_timing();
	void read_ddgi_timing(uint32_t frameIndex);
	void draw_imgui(VkCommandBuffer cmd, VkImageView targetImageView);
	void draw_editor_ui();
	void draw_scene_browser();
	void scan_scene_library();
	void init_swapchain();
	void init_contactshadowimage();
	void init_gbuffer();
	void init_commands();
	void init_sync_structures();
	void init_descriptors();
	void create_swapchain(uint32_t width, uint32_t height);
	void destroy_swapchain();

	void resize_swapchain();

	void init_pipelines();
	void init_background_pipelines();
	void init_Deferredlighting_pipeline();

	void init_default_data();

	void init_imgui();

};

namespace util {
	inline bool is_visible(const RenderObject& obj, const glm::mat4& viewproj)
	{
		std::array<glm::vec3, 8> corners{
			glm::vec3{1, 1, 1},
			glm::vec3{1, 1, -1},
			glm::vec3{1, -1, 1},
			glm::vec3{1, -1, -1},
			glm::vec3{-1, 1, 1},
			glm::vec3{-1, 1, -1},
			glm::vec3{-1, -1, 1},
			glm::vec3{-1, -1, -1},
		};

		glm::mat4 matrix = viewproj * obj.transform;

		glm::vec3 min = {1.5, 1.5, 1.5};
		glm::vec3 max = {-1.5, -1.5, -1.5};

		for (int c = 0; c < 8; c++) {
			glm::vec4 v = matrix * glm::vec4(obj.bounds.origin + (corners[c] * obj.bounds.extents), 1.f);

			v.x = v.x / v.w;
			v.y = v.y / v.w;
			v.z = v.z / v.w;

			min = glm::min(glm::vec3{v.x, v.y, v.z}, min);
			max = glm::max(glm::vec3{v.x, v.y, v.z}, max);
		}

		return !(min.z > 1.f || max.z < 0.f || min.x > 1.f || max.x < -1.f || min.y > 1.f || max.y < -1.f);
	}
}
