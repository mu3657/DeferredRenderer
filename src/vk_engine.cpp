//> includes
#define VMA_IMPLEMENTATION
#include "vk_engine.h"
#include <Tracy/Tracy.hpp>

#include <algorithm>
#include <glm/gtx/transform.hpp>
#include <SDL.h>
#include <SDL_vulkan.h>

#include <vk_initializers.h>
#include <vk_types.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>

#include "fmt/color.h"
#include <vk_images.h>

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_vulkan.h"
#include "editor_layout.h"

#include "vk_pipelines.h"
#include "Renderpasses/shadow_pass.h"
VulkanEngine* loadedEngine = nullptr;
#ifdef NDEBUG
const bool bUseValidationLayers = false;
#else
const bool bUseValidationLayers = false;
#endif

const size_t MAX_OBJECTS = 10000;
VulkanEngine& VulkanEngine::Get() { return *loadedEngine; }

namespace {
std::string scene_display_name(const std::string& path)
{
    std::filesystem::path fsPath(path);
    std::filesystem::path parent = fsPath.parent_path().parent_path().filename();
    std::string stem = fsPath.stem().string();

    if (!parent.empty()) {
        return parent.string() + " / " + stem;
    }

    return stem.empty() ? path : stem;
}

float elapsed_ms(std::chrono::steady_clock::time_point start)
{
    const auto end = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(end - start);
    return static_cast<float>(elapsed.count()) / 1000.f;
}

struct alignas(16) DeferredLightingPushConstants {
    glm::vec4 ddgiParams{};
    glm::vec4 ddgiDebugParams{};
    glm::uvec4 lightGridParams{}; // xy = tile counts, z = tile size, w = flags
    glm::vec4 clusterDepthParams{};
};

static_assert(sizeof(DeferredLightingPushConstants) == 64);

std::optional<RayTracingMeshDesc> make_ray_tracing_mesh_desc(
    const MeshAsset& mesh,
    uint32_t materialCount)
{
    RayTracingMeshDesc desc{};
    desc.sourceKey = &mesh;
    desc.debugName = mesh.name;
    desc.geometries.reserve(mesh.surfaces.size());

    for (const GeoSurface& surface : mesh.surfaces) {
        if (!surface.material
            || surface.material->data.surface == MaterialSurface::Transparent) {
            continue;
        }
        if (surface.startIndex > mesh.meshBuffers.indexCount
            || surface.count > mesh.meshBuffers.indexCount - surface.startIndex
            || (surface.count % 3) != 0) {
            throw std::out_of_range(fmt::format(
                "Mesh {} contains an invalid ray tracing index range [{}, {}) for {} indices",
                mesh.name,
                surface.startIndex,
                surface.startIndex + surface.count,
                mesh.meshBuffers.indexCount));
        }
        if (surface.material->data.materialID >= materialCount) {
            throw std::out_of_range(fmt::format(
                "Mesh {} references material {}, but only {} bindless materials are available",
                mesh.name,
                surface.material->data.materialID,
                materialCount));
        }

        RayTracingGeometryDesc geometry{};
        geometry.vertexBuffer = mesh.meshBuffers.vertexBuffer.buffer;
        geometry.vertexBufferAddress = mesh.meshBuffers.vertexBufferAddress;
        geometry.vertexCount = mesh.meshBuffers.vertexCount;
        geometry.indexBuffer = mesh.meshBuffers.indexBuffer.buffer;
        geometry.indexBufferAddress = mesh.meshBuffers.indexBufferAddress;
        geometry.firstIndex = surface.startIndex;
        geometry.indexCount = surface.count;
        geometry.materialID = surface.material->data.materialID;
        // Legacy baked scenes, including Bistro, contain visible surfaces whose
        // winding does not match a strict single-sided convention. Raster uses
        // two-sided geometry, so Ray Query must keep the same compatibility rule.
        geometry.shaderFlags = RayTracingGeometryFlagDoubleSided;

        if (surface.material->data.surface == MaterialSurface::Masked) {
            geometry.shaderFlags |= RayTracingGeometryFlagAlphaTested;
            geometry.buildFlags = 0;
        }

        desc.geometries.push_back(geometry);
    }

    if (desc.geometries.empty()) {
        return std::nullopt;
    }
    return desc;
}

bool ray_tracing_instances_equal(
    const std::vector<RayTracingInstanceDesc>& lhs,
    const std::vector<RayTracingInstanceDesc>& rhs)
{
    if (lhs.size() != rhs.size()) {
        return false;
    }

    for (size_t index = 0; index < lhs.size(); ++index) {
        const RayTracingInstanceDesc& a = lhs[index];
        const RayTracingInstanceDesc& b = rhs[index];
        if (a.blasIndex != b.blasIndex
            || a.instanceID != b.instanceID
            || a.mask != b.mask
            || a.flags != b.flags
            || std::memcmp(&a.transform, &b.transform, sizeof(glm::mat4)) != 0) {
            return false;
        }
    }
    return true;
}
}




void VulkanEngine::init(bool hiddenWindow, bool loadDefaultScene)
{

	loadedEngine = this;
    // We initialize SDL and create a window with it.
    SDL_Init(SDL_INIT_VIDEO);

    SDL_WindowFlags window_flags = (SDL_WindowFlags)(SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (hiddenWindow) window_flags = (SDL_WindowFlags)(window_flags | SDL_WINDOW_HIDDEN);
    _window = SDL_CreateWindow(
        "Vulkan Engine",
        SDL_WINDOWPOS_UNDEFINED,
        SDL_WINDOWPOS_UNDEFINED,
        _windowExtent.width,
        _windowExtent.height,
        window_flags
    );
	//init_renderdoc();
    init_vulkan();

    init_swapchain();

    init_commands();

    init_sync_structures();
	init_ddgi_timing();

    rayTracingScene.init(RayTracingSceneInitContext{
        _chosenGPU,
        _device,
        _allocator,
        FRAME_OVERLAP,
    });

    init_descriptors();
    init_default_data();
    environmentLighting.init(*this);
    _mainDeletionQueue.push_function([this]() { environmentLighting.cleanup(); });

    DDGIVolumeDesc ddgiVolumeDesc{};
    // Keep the first integration comfortably below the Windows TDR budget.
    // Irradiance history will amortize a full volume update over multiple frames.
    ddgiVolumeDesc.probesUpdatedPerFrame = 8;
    ddgiVolumeDesc.flags |= DDGIVolumeFlagRelocation | DDGIVolumeFlagClassification;
    ddgiVolume.init(
        DDGIVolumeInitContext{
            _chosenGPU,
            _device,
            _allocator,
            _descriptorSystem,
            FRAME_OVERLAP,
        },
        ddgiVolumeDesc);
    // Raster/debug descriptors can be used before the first probe update while
    // acceleration structures are still building. Initialize every array layer
    // independently of Trace/Blend, and complete the submission before rendering.
    immediate_submit([this](VkCommandBuffer cmd) {
        ddgiVolume.initialize_images(cmd);
    });

    init_gbuffer();
	init_contactshadowimage();
    pipelineRegistry.init(_device);
    _mainDeletionQueue.push_function([this]() {
        pipelineRegistry.cleanup();
    });
    init_pipelines();
    RenderPassInitContext passInitContext{
        *this,
        _descriptorSystem,
        _device,
        _allocator,
    };
    geometryPass.init(passInitContext);
    shadowPass.init(passInitContext);
    lightBinningPass.init(passInitContext);
    contactShadowPass.init(passInitContext);
    ddgiProbeTracePass.init(passInitContext);
    ddgiProbeBlendPass.init(passInitContext);
    ddgiProbeDebugPass.init(passInitContext);
    toneMapPass.init(passInitContext);
    taaPass.init(passInitContext);
    transparentPass.init(passInitContext);
    _mainDeletionQueue.push_function([this]() {
        transparentPass.cleanup();
        toneMapPass.cleanup();
        taaPass.cleanup();
        ddgiProbeDebugPass.cleanup();
        ddgiProbeBlendPass.cleanup();
        ddgiProbeTracePass.cleanup();
        ddgiVolume.cleanup();
        contactShadowPass.cleanup();
        lightBinningPass.cleanup();
        shadowPass.cleanup();
        geometryPass.cleanup();
    });
    init_imgui();

	init_camera();
	assetManager.init(this);
	scan_scene_library();
	const std::string defaultScene = "../assets/BistroInterior_out/assets_export/BistroInterior.pfb";
	if (loadDefaultScene && std::find(sceneLibrary.begin(), sceneLibrary.end(), defaultScene) != sceneLibrary.end()) {
	    load_scene_from_path(defaultScene);
	} else if (loadDefaultScene && !sceneLibrary.empty()) {
	    load_scene_from_path(sceneLibrary.front());
	} else if (loadDefaultScene) {
	    fmt::println("Warning: no .pfb scenes found under assets or ../assets.");
	}

    //everything went fine
    _isInitialized = true;


}

void VulkanEngine::init_ddgi_timing()
{
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(_chosenGPU, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(_chosenGPU, &familyCount, families.data());
    if (_graphicsQueueFamily >= familyCount
        || families[_graphicsQueueFamily].timestampValidBits == 0) {
        ddgiTiming.available = false;
        ddgiTiming.automaticBudget = false;
        return;
    }

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(_chosenGPU, &properties);
    _ddgiTimestampValidBits = families[_graphicsQueueFamily].timestampValidBits;
    _ddgiTimestampPeriodNs = properties.limits.timestampPeriod;

    VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    queryInfo.queryCount = FRAME_OVERLAP * 3u;
    VK_CHECK(vkCreateQueryPool(_device, &queryInfo, nullptr, &_ddgiTimestampPool));
    ddgiTiming.available = true;
}

void VulkanEngine::read_ddgi_timing(uint32_t frameIndex)
{
    if (_ddgiTimestampPool == VK_NULL_HANDLE || !_ddgiTimingPending[frameIndex]) {
        return;
    }
    _ddgiTimingPending[frameIndex] = false;

    std::array<uint64_t, 3> timestamps{};
    VK_CHECK(vkGetQueryPoolResults(
        _device, _ddgiTimestampPool, frameIndex * 3u, 3u,
        sizeof(timestamps), timestamps.data(), sizeof(uint64_t),
        VK_QUERY_RESULT_64_BIT));
    const uint64_t validMask = _ddgiTimestampValidBits == 64u
        ? ~uint64_t{0}
        : (uint64_t{1} << _ddgiTimestampValidBits) - 1u;
    const auto milliseconds = [&](uint64_t start, uint64_t end) {
        return static_cast<float>((end - start) & validMask)
            * _ddgiTimestampPeriodNs / 1000000.f;
    };
    ddgiTiming.traceGpuMs = milliseconds(timestamps[0], timestamps[1]);
    ddgiTiming.blendGpuMs = milliseconds(timestamps[1], timestamps[2]);
    ddgiTiming.totalGpuMs = ddgiTiming.traceGpuMs + ddgiTiming.blendGpuMs;
    TracyPlot("DDGI Trace GPU ms", ddgiTiming.traceGpuMs);
    TracyPlot("DDGI Blend GPU ms", ddgiTiming.blendGpuMs);

    if (!ddgiTiming.automaticBudget || ++_ddgiBudgetSamples < FRAME_OVERLAP) {
        return;
    }
    _ddgiBudgetSamples = 0;
    const uint32_t current = ddgiVolume.desc().probesUpdatedPerFrame;
    uint32_t next = current;
    if (ddgiTiming.totalGpuMs > ddgiTiming.targetGpuMs * 1.15f) {
        next = current - std::max(1u, current / 4u);
        next = std::max(1u, next);
    } else if (ddgiTiming.totalGpuMs < ddgiTiming.targetGpuMs * 0.7f) {
        // The original 128-probe integration cap left most of the 2 ms budget
        // unused on faster GPUs and imposed a 16-frame minimum sweep at 2048
        // probes. Use a conservative larger automatic cap: 512-probe batches
        // improved latency but produced large GPU-time tails in validation.
        next = std::min(std::min(256u, ddgiVolume.total_probe_count()), current + std::max(1u, current / 4u));
    }
    if (next != current) {
        ddgiVolume.set_probes_updated_per_frame(next);
        fmt::println("DDGI GPU budget: trace {:.3f} ms, blend/relocation {:.3f} ms, target {:.2f} ms, probes/frame {} -> {}",
            ddgiTiming.traceGpuMs, ddgiTiming.blendGpuMs,
            ddgiTiming.targetGpuMs, current, next);
    }
}

void VulkanEngine::init_renderdoc() {
	// 1. 动态加载 RenderDoc 动态链接库
#if defined(_WIN32)
	HMODULE mod = LoadLibraryA("renderdoc.dll");
	if (!mod) {
		mod = LoadLibraryA("D:\\TA\\newestRD\\Pro_2.0_RenderDoc_1.36_x64\\RenderDoc_Pro_1.36_64\\renderdoc.dll");
	}
#elif defined(__linux__)
	void *mod = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
#endif

	if (!mod) {
		fmt::println("RenderDoc not found. Running without graphics debugger.");
		return;
	}

	// 2. 获取 API 入口点
	pRENDERDOC_GetAPI RENDERDOC_GetAPI =
#if defined(_WIN32)
		(pRENDERDOC_GetAPI)GetProcAddress(mod, "RENDERDOC_GetAPI");
#elif defined(__linux__)
			(pRENDERDOC_GetAPI)dlsym(mod, "RENDERDOC_GetAPI");
#endif

	// 3. 初始化 API 结构体
	int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_1_2, (void **)&rdoc_api);
	if (ret != 1) {
		fmt::println("RenderDoc API initialization failed!");
	} else {
		fmt::println("RenderDoc API successfully loaded!");
		// 屏蔽 RenderDoc 默认的屏幕左上角提示文字（可选）
		rdoc_api->SetCaptureOptionU32(eRENDERDOC_Option_DebugOutputMute, 1);
	}
}
void VulkanEngine::init_imgui()
{

	VkDescriptorPoolSize pool_sizes[] = { { VK_DESCRIPTOR_TYPE_SAMPLER, 1000 },
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1000 },
		{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1000 },
		{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1000 },
		{ VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1000 },
		{ VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1000 },
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1000 },
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1000 },
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1000 },
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1000 },
		{ VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1000 } };

	VkDescriptorPoolCreateInfo pool_info = {};
	pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
	pool_info.maxSets = 1000;
	pool_info.poolSizeCount = (uint32_t)std::size(pool_sizes);
	pool_info.pPoolSizes = pool_sizes;

	VkDescriptorPool imguiPool;
	VK_CHECK(vkCreateDescriptorPool(_device, &pool_info, nullptr, &imguiPool));

	// 2: initialize imgui library

	// this initializes the core structures of imgui
	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	io.IniFilename = nullptr;

	ImGui::StyleColorsDark();
	ImGuiStyle& style = ImGui::GetStyle();
	style.WindowRounding = 0.f;
	style.ChildRounding = 4.f;
	style.FrameRounding = 4.f;
	style.PopupRounding = 6.f;
	style.ScrollbarRounding = 4.f;
	style.GrabRounding = 4.f;
	style.TabRounding = 4.f;
	style.WindowPadding = ImVec2(12.f, 10.f);
	style.FramePadding = ImVec2(8.f, 5.f);
	style.ItemSpacing = ImVec2(8.f, 6.f);
	style.ItemInnerSpacing = ImVec2(6.f, 4.f);
	style.IndentSpacing = 16.f;
	style.ScrollbarSize = 13.f;
	style.WindowBorderSize = 1.f;

	ImVec4* colors = style.Colors;
	colors[ImGuiCol_WindowBg] = ImVec4(0.065f, 0.070f, 0.078f, 0.96f);
	colors[ImGuiCol_ChildBg] = ImVec4(0.045f, 0.050f, 0.058f, 0.96f);
	colors[ImGuiCol_PopupBg] = ImVec4(0.075f, 0.080f, 0.090f, 0.98f);
	colors[ImGuiCol_Border] = ImVec4(0.220f, 0.235f, 0.255f, 0.75f);
	colors[ImGuiCol_FrameBg] = ImVec4(0.120f, 0.130f, 0.145f, 1.00f);
	colors[ImGuiCol_FrameBgHovered] = ImVec4(0.180f, 0.205f, 0.205f, 1.00f);
	colors[ImGuiCol_FrameBgActive] = ImVec4(0.160f, 0.255f, 0.230f, 1.00f);
	colors[ImGuiCol_TitleBg] = ImVec4(0.050f, 0.055f, 0.062f, 1.00f);
	colors[ImGuiCol_TitleBgActive] = ImVec4(0.080f, 0.110f, 0.115f, 1.00f);
	colors[ImGuiCol_Button] = ImVec4(0.135f, 0.160f, 0.165f, 1.00f);
	colors[ImGuiCol_ButtonHovered] = ImVec4(0.190f, 0.285f, 0.390f, 1.00f);
	colors[ImGuiCol_ButtonActive] = ImVec4(0.165f, 0.345f, 0.490f, 1.00f);
	colors[ImGuiCol_Header] = ImVec4(0.130f, 0.185f, 0.255f, 0.82f);
	colors[ImGuiCol_HeaderHovered] = ImVec4(0.175f, 0.265f, 0.365f, 0.95f);
	colors[ImGuiCol_HeaderActive] = ImVec4(0.145f, 0.325f, 0.460f, 1.00f);
	colors[ImGuiCol_CheckMark] = ImVec4(0.365f, 0.740f, 1.000f, 1.00f);
	colors[ImGuiCol_SliderGrab] = ImVec4(0.285f, 0.610f, 0.845f, 1.00f);
	colors[ImGuiCol_SliderGrabActive] = ImVec4(0.380f, 0.760f, 1.000f, 1.00f);
	colors[ImGuiCol_Separator] = ImVec4(0.240f, 0.255f, 0.275f, 0.70f);
	colors[ImGuiCol_SeparatorHovered] = ImVec4(0.300f, 0.580f, 0.810f, 0.90f);
	colors[ImGuiCol_ResizeGrip] = ImVec4(0.160f, 0.350f, 0.315f, 0.35f);
	colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.290f, 0.600f, 0.820f, 0.70f);

	// this initializes imgui for SDL
	ImGui_ImplSDL2_InitForVulkan(_window);

	// this initializes imgui for Vulkan
	ImGui_ImplVulkan_InitInfo init_info = {};
	init_info.Instance = _instance;
	init_info.PhysicalDevice = _chosenGPU;
	init_info.Device = _device;
	init_info.Queue = _graphicsQueue;
	init_info.DescriptorPool = imguiPool;
	init_info.MinImageCount = 3;
	init_info.ImageCount = 3;
	init_info.UseDynamicRendering = true;

	//dynamic rendering parameters for imgui to use
	init_info.PipelineRenderingCreateInfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	init_info.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
	init_info.PipelineRenderingCreateInfo.pColorAttachmentFormats = &_swapchainImageFormat;


	init_info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;

	ImGui_ImplVulkan_Init(&init_info);

	ImGui_ImplVulkan_CreateFontsTexture();

	// add the destroy the imgui created structures
	_mainDeletionQueue.push_function([=]() {
		ImGui_ImplVulkan_Shutdown();
		vkDestroyDescriptorPool(_device, imguiPool, nullptr);
	});
}
void VulkanEngine::init_camera() {
	mainCamera.position = glm::vec3(30.f, -00.f, -085.f);
	mainCamera.pitch = 0;
	mainCamera.yaw = 0;
	// Set orbit pivot in front of starting position
	mainCamera.pivot   = mainCamera.position + glm::vec3(0.f, 0.f, 10.f);
}

void VulkanEngine::cleanup()
{
    if (_isInitialized) {

        vkDeviceWaitIdle(_device);
        sceneScripts.set_scene(nullptr);
		if (_ddgiTimestampPool != VK_NULL_HANDLE) {
			vkDestroyQueryPool(_device, _ddgiTimestampPool, nullptr);
			_ddgiTimestampPool = VK_NULL_HANDLE;
		}
    	// make sure the gpu has stopped doing its things

        rayTracingScene.cleanup();
        _rayTracingBLASIndices.clear();
        _lastRayTracingInstances.clear();

    	loadedScenes.clear();

        for (int i = 0; i < FRAME_OVERLAP; i++) {

            vkDestroyCommandPool(_device, _frames[i]._commandPool, nullptr);

            //destroy sync objects
            vkDestroyFence(_device, _frames[i]._renderFence, nullptr);
            vkDestroySemaphore(_device ,_frames[i]._swapchainSemaphore, nullptr);

            _frames[i]._deletionQueue.flush();
        }
        for (int i = 0; i < _renderSemaphores.size(); i++) {
            vkDestroySemaphore(_device, _renderSemaphores[i], nullptr);
        }
        for (auto& mesh : testMeshes) {
            destroy_buffer(mesh->meshBuffers.indexBuffer);
            destroy_buffer(mesh->meshBuffers.vertexBuffer);
        }
    	assetManager.cleanup();
        _mainDeletionQueue.flush();
        destroy_swapchain();

        vkDestroySurfaceKHR(_instance, _surface, nullptr);
        vkDestroyDevice(_device, nullptr);

        vkb::destroy_debug_utils_messenger(_instance, _debug_messenger);
        vkDestroyInstance(_instance, nullptr);
        SDL_DestroyWindow(_window);
    }
}
void VulkanEngine::draw_background(VkCommandBuffer cmd)
{
    //make a clear-color from frame number. This will flash with a 120 frame period.
    VkClearColorValue clearValue;
    float flash = std::abs(std::sin(_frameNumber / 120.f));
    clearValue = { { 0.0f, 0.0f, flash, 1.0f } };

    VkImageSubresourceRange clearRange = vkinit::image_subresource_range(VK_IMAGE_ASPECT_COLOR_BIT);

    //clear image

	ComputeEffect& effect = backgroundEffects[currentBackgroundEffect];

	// bind the background compute pipeline
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, effect.pipeline);

	// bind the descriptor set containing the draw image for the compute pipeline
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, _gradientPipelineLayout, 0, 1, &_drawImageDescriptors, 0, nullptr);

	if (currentBackgroundEffect == 1) {
        struct SkyPushConstants {
            glm::mat4 inverseViewProjection;
            glm::uvec4 extent;
        };
        const SkyPushConstants skyConstants{glm::inverse(sceneData.viewproj),
            glm::uvec4(_drawExtent.width, _drawExtent.height, 0, 0)};
        const VkDescriptorSet environmentSet = environmentLighting.descriptor_set(
            static_cast<uint32_t>(_frameNumber % FRAME_OVERLAP));
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
            _gradientPipelineLayout, 1, 1, &environmentSet, 0, nullptr);
        vkCmdPushConstants(cmd, _gradientPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
            0, sizeof(skyConstants), &skyConstants);
    } else {
        vkCmdPushConstants(cmd, _gradientPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
            0, sizeof(ComputePushConstants), &effect.data);
    }
	// execute the compute pipeline dispatch. We are using 16x16 workgroup size so we need to divide by it
	vkCmdDispatch(cmd, std::ceil(_drawExtent.width / 16.0), std::ceil(_drawExtent.height / 16.0), 1);
}

RenderPassFrameContext VulkanEngine::make_pass_frame_context(VkCommandBuffer cmd)
{
    return RenderPassFrameContext{
        *this,
        get_current_frame(),
        cmd,
        static_cast<uint32_t>(_frameNumber % FRAME_OVERLAP),
        _drawExtent
    };
}

void VulkanEngine::draw()
{
	ZoneScopedN("Frame Draw");
	if (capture_next_frame && rdoc_api) {
		rdoc_api->StartFrameCapture(NULL, NULL);
	}

    stats.reset_pass_stats();

    const auto sceneUpdateStart = std::chrono::steady_clock::now();
	update_scene();
    stats.scene_update_time = elapsed_ms(sceneUpdateStart);
    TracyPlot("Scene Update CPU ms", stats.scene_update_time);

    constexpr uint64_t FrameFencePollTimeoutNs = 1000000000ull;
    const VkResult frameFenceResult = vkWaitForFences(
        _device,
        1,
        &get_current_frame()._renderFence,
        VK_TRUE,
        FrameFencePollTimeoutNs);
    if (frameFenceResult == VK_TIMEOUT) {
        if (!_frameFenceTimeoutWarningPrinted) {
            fmt::println(
                "GPU frame {} is still running after 1 second; preserving the submission and polling again",
                _frameNumber);
            std::fflush(stdout);
            _frameFenceTimeoutWarningPrinted = true;
        }
        return;
    }
    VK_CHECK(frameFenceResult);
    _frameFenceTimeoutWarningPrinted = false;

    const uint32_t completedFrameIndex = _frameNumber % FRAME_OVERLAP;
    read_ddgi_timing(completedFrameIndex);
    ddgiProbeBlendPass.notify_frame_completed(completedFrameIndex);
    ddgiProbeTracePass.notify_frame_completed(completedFrameIndex);
    if (!_rayTracingBuildCompletionLogged
        && rayTracingScene.ready(completedFrameIndex)) {
        const RayTracingSceneStats& rayTracingStats = rayTracingScene.stats();
        fmt::println(
            "Ray tracing scene build completed: {} BLAS, {} geometries, {} instances, TLAS ready",
            rayTracingStats.blasCount,
            rayTracingStats.geometryCount,
            rayTracingStats.instanceCount);
        std::fflush(stdout);
        _rayTracingBuildCompletionLogged = true;
    }

    get_current_frame()._deletionQueue.flush();
    sync_ray_tracing_instances();
    // get_current_frame()._frameDescriptorsAllocator.clear_pools(_device);


    _drawExtent.height = std::min(_swapchainExtent.height, _drawImage.imageExtent.height) * renderScale;
    _drawExtent.width= std::min(_swapchainExtent.width, _drawImage.imageExtent.width) * renderScale;


    //request image from the swapchain
    uint32_t swapchainImageIndex;

    VkResult e = vkAcquireNextImageKHR(
        _device,
        _swapchain,
        1000000000,
        get_current_frame()._swapchainSemaphore,
        nullptr,
        &swapchainImageIndex);
    if (e == VK_TIMEOUT || e == VK_NOT_READY) {
        return;
    }
    if (e == VK_ERROR_OUT_OF_DATE_KHR) {
        resize_requested = true;
        return ;
    }
    if (e == VK_SUBOPTIMAL_KHR) {
        resize_requested = true;
    } else {
        VK_CHECK(e);
    }

    VK_CHECK(vkResetFences(_device, 1, &get_current_frame()._renderFence));
    environmentLighting.prepare_frame(completedFrameIndex);

    VkCommandBuffer cmd = get_current_frame()._mainCommandBuffer;

    // now that we are sure that the commands finished executing, we can safely
    // reset the command buffer to begin recording again.
    VK_CHECK(vkResetCommandBuffer(cmd, 0));

    //begin the command buffer recording. We will use this command buffer exactly once, so we want to let vulkan know that
    VkCommandBufferBeginInfo cmdBeginInfo = vkinit::command_buffer_begin_info(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);

    //start the command buffer recording
    // _drawExtent.width = _drawImage.imageExtent.width;
    // _drawExtent.height = _drawImage.imageExtent.height;
	const auto renderRecordStart = std::chrono::steady_clock::now();
    VK_CHECK(vkBeginCommandBuffer(cmd, &cmdBeginInfo));
    RenderPassFrameContext passContext = make_pass_frame_context(cmd);
    taaPass.prepare_frame(passContext);

    const bool buildingStaticRayTracingGeometry =
        rayTracingScene.stats().pendingBLASBuilds > 0;
    const bool hadFrameTLASBeforeBuild =
        rayTracingScene.tlas(passContext.frameIndex) != VK_NULL_HANDLE;
    {
        ZoneScopedN("RayTracingScene Build");
        const auto rayTracingBuildStart = std::chrono::steady_clock::now();
        rayTracingScene.record_builds(cmd, passContext.frameIndex);
        const RayTracingSceneStats& rayTracingStats = rayTracingScene.stats();
        TracyPlot("RT Scene Build CPU ms", elapsed_ms(rayTracingBuildStart));
        TracyPlot("RT BLAS Count", static_cast<int64_t>(rayTracingStats.blasCount));
        TracyPlot("RT Geometry Count", static_cast<int64_t>(rayTracingStats.geometryCount));
        TracyPlot("RT Instance Count", static_cast<int64_t>(rayTracingStats.instanceCount));
    }

    if (!buildingStaticRayTracingGeometry && hadFrameTLASBeforeBuild) {
        const uint32_t queryBase = passContext.frameIndex * 3u;
        if (_ddgiTimestampPool != VK_NULL_HANDLE) {
            vkCmdResetQueryPool(cmd, _ddgiTimestampPool, queryBase, 3u);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                _ddgiTimestampPool, queryBase);
        }
        ZoneScopedN("DDGI Probe Trace");
        DDGIProbeTracePassContext ddgiTraceContext{
            passContext,
            rayTracingScene,
            ddgiVolume,
            lightSystem,
        };
        ddgiProbeTracePass.execute(ddgiTraceContext);
        if (ddgiProbeTracePass.stats().rayCount > 0) {
            if (_ddgiTimestampPool != VK_NULL_HANDLE) {
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
                    _ddgiTimestampPool, queryBase + 1u);
            }
            ZoneScopedN("DDGI Probe Blend");
            DDGIProbeBlendPassContext ddgiBlendContext{
                passContext,
                ddgiVolume,
            };
            ddgiProbeBlendPass.execute(ddgiBlendContext);
            if (_ddgiTimestampPool != VK_NULL_HANDLE) {
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
                    _ddgiTimestampPool, queryBase + 2u);
                _ddgiTimingPending[passContext.frameIndex] = true;
            }
        }
    }

	// transition our main draw image into general layout so we can write into it
	// we will overwrite it all so we dont care about what was the older layout
	vkutil::transition_image(cmd, _drawImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);

	draw_background(cmd);


    vkutil::transition_image(cmd, _drawImage.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    vkutil::transition_image(cmd, _depthImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
    
    // Transition G-Buffer images to be used as color attachments
    vkutil::transition_image(cmd, _gAlbedo.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    vkutil::transition_image(cmd, _gNormal.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    vkutil::transition_image(cmd, _gORM.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    vkutil::transition_image(cmd, _gEmissive.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    vkutil::transition_image(cmd, taaPass.motion_image().image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

	ShadowPassContext shadowContext{ passContext, sceneData, mainDrawContext, lightSystem };
	const auto shadowPassStart = std::chrono::steady_clock::now();
	shadowPass.execute(shadowContext);
	stats.shadow.cpu_time_ms = elapsed_ms(shadowPassStart);
    TracyPlot("ShadowPass CPU ms", stats.shadow.cpu_time_ms);

    GeometryPassContext geometryContext{ passContext, sceneData, mainDrawContext };
	const auto geometryPassStart = std::chrono::steady_clock::now();
	geometryPass.execute(geometryContext);
	stats.geometry.cpu_time_ms = elapsed_ms(geometryPassStart);
    TracyPlot("GeometryPass CPU ms", stats.geometry.cpu_time_ms);


	vkutil::transition_image(cmd, _gAlbedo.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	vkutil::transition_image(cmd, _gNormal.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	vkutil::transition_image(cmd, _gORM.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	vkutil::transition_image(cmd, _gEmissive.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    vkutil::transition_image(cmd, taaPass.motion_image().image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	vkutil::transition_image(cmd, _depthImage.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
	vkutil::transition_image(cmd, _contactShadowImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);

    // Upload lights before the compute binning pass. Deferred and transparent
    // lighting consume the same frame-local buffers later in the command stream.
    lightSystem.upload_frame(passContext.frame);
    const auto lightBinningStart = std::chrono::steady_clock::now();
    lightBinningPass.execute(passContext);
    stats.lightBinning.cpu_time_ms = elapsed_ms(lightBinningStart);
    TracyPlot("LightBinningPass CPU ms", stats.lightBinning.cpu_time_ms);

    ContactShadowPassContext contactShadowContext{passContext, sceneData, lightSystem};
    contactShadowPass.execute(contactShadowContext);

	vkutil::transition_image(
        cmd,
        _contactShadowImage.image,
        VK_IMAGE_LAYOUT_GENERAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    LightingPassContext lightingContext{ passContext, _drawImage.imageView, lightSystem };
	const auto lightingPassStart = std::chrono::steady_clock::now();
	lighting_pass(lightingContext);
    stats.lighting.cpu_time_ms = elapsed_ms(lightingPassStart);
    TracyPlot("LightingPass CPU ms", stats.lighting.cpu_time_ms);

    // Accumulate HDR opaque/sky before transparent and editor scene overlays.
    taaPass.execute(passContext);

    TransparentPassContext transparentContext{
        passContext,
        sceneData,
        mainDrawContext,
        lightSystem,
        _drawImage.imageView,
        _depthImage.imageView,
    };
    const auto transparentPassStart = std::chrono::steady_clock::now();
    transparentPass.execute(transparentContext);
    stats.transparent.cpu_time_ms = elapsed_ms(transparentPassStart);
    TracyPlot("TransparentPass CPU ms", stats.transparent.cpu_time_ms);

    // Keep probe visualization as the last scene-space draw so X-Ray/debug
    // markers cannot be covered by transparent geometry rendered afterwards.
    DDGIProbeDebugPassContext ddgiDebugContext{
        passContext,
        ddgiVolume,
        _drawImage.imageView,
        _depthImage.imageView,
    };
    ddgiProbeDebugPass.execute(ddgiDebugContext);

    // Convert the completed HDR scene to display-referred sRGB before the
    // UNORM swapchain blit. This prevents physically valid GGX peaks from
    // becoming hard-clipped white highlights.
    toneMapPass.execute(passContext);

	stats.drawcall_count =
        stats.shadow.drawcall_count
        + stats.geometry.drawcall_count
        + stats.lighting.drawcall_count
        + stats.transparent.drawcall_count;
	stats.triangle_count =
        stats.shadow.triangle_count
        + stats.geometry.triangle_count
        + stats.lighting.triangle_count
        + stats.transparent.triangle_count;
	stats.mesh_draw_time = elapsed_ms(renderRecordStart);
    TracyPlot("Frame Draw Calls", static_cast<int64_t>(stats.drawcall_count));
    TracyPlot("Frame Triangles Submitted", static_cast<int64_t>(stats.triangle_count));
    TracyPlot("Render Record CPU ms", stats.mesh_draw_time);

	//transtion the draw image and the swapchain image into their correct transfer layouts
	vkutil::transition_image(cmd, _drawImage.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	vkutil::transition_image(cmd, _swapchainImages[swapchainImageIndex], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    // execute a copy from the draw image into the swapchain
    vkutil::copy_image_to_image(cmd, _drawImage.image, _swapchainImages[swapchainImageIndex], _drawExtent, _swapchainExtent);
    vkutil::transition_image(cmd, _swapchainImages[swapchainImageIndex], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    draw_imgui(cmd,  _swapchainImageViews[swapchainImageIndex]);

    // set swapchain image layout to Present so we can show it on the screen
    vkutil::transition_image(cmd, _swapchainImages[swapchainImageIndex], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    //finalize the command buffer (we can no longer add commands, but it can now be executed)
    VK_CHECK(vkEndCommandBuffer(cmd));

    //prepare the submission to the queue.
    //we want to wait on the _presentSemaphore, as that semaphore is signaled when the swapchain is ready
    //we will signal the _renderSemaphore, to signal that rendering has finished

    VkCommandBufferSubmitInfo cmdinfo = vkinit::command_buffer_submit_info(cmd);

    VkSemaphoreSubmitInfo waitInfo = vkinit::semaphore_submit_info(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT_KHR | VK_PIPELINE_STAGE_2_TRANSFER_BIT,get_current_frame()._swapchainSemaphore);
    VkSemaphoreSubmitInfo signalInfo = vkinit::semaphore_submit_info(VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, _renderSemaphores[swapchainImageIndex]);

    VkSubmitInfo2 submit = vkinit::submit_info(&cmdinfo,&signalInfo,&waitInfo);

    //submit command buffer to the queue and execute it.
    // _renderFence will now block until the graphic commands finish execution
    VK_CHECK(vkQueueSubmit2(_graphicsQueue, 1, &submit, get_current_frame()._renderFence));
    taaPass.commit_frame();

    //prepare present
    // this will put the image we just rendered to into the visible window.
    // we want to wait on the _renderSemaphore for that,
    // as its necessary that drawing commands have finished before the image is displayed to the user
    VkPresentInfoKHR presentInfo = {};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.pNext = nullptr;
    presentInfo.pSwapchains = &_swapchain;
    presentInfo.swapchainCount = 1;

    presentInfo.pWaitSemaphores = &_renderSemaphores[swapchainImageIndex];
    presentInfo.waitSemaphoreCount = 1;

    presentInfo.pImageIndices = &swapchainImageIndex;

    VkResult presentResult = vkQueuePresentKHR(_graphicsQueue, &presentInfo);
    if (presentResult == VK_ERROR_OUT_OF_DATE_KHR) {
        resize_requested = true;
    }

	if (capture_next_frame && rdoc_api) {
		rdoc_api->EndFrameCapture(NULL, NULL);
		capture_next_frame = false;
	}

    //increase the number of frames drawn
    _frameNumber++;

	FrameMark;
}


void VulkanEngine::run()
{
    SDL_Event e;
    bool bQuit = false;
    unsigned cameraMouseButtons = 0;
	uint64_t lastTime = SDL_GetPerformanceCounter();
	uint64_t frequency = SDL_GetPerformanceFrequency();
    // main loop
    while (!bQuit) {
		ZoneScopedN("Main Loop");
        //Handle events on queue
    	uint64_t currentTime = SDL_GetPerformanceCounter();
    	// 得到的 deltaTime 单位是秒 (e.g., 0.0166s 对于 60fps)
    	float deltaTime = (float)(currentTime - lastTime) / (float)frequency;
    	// fmt::print("deltaTime: {}\n", deltaTime);
    	lastTime = currentTime;
        stats.frametime = deltaTime * 1000.f;

        while (SDL_PollEvent(&e) ) {
            //close the window when user alt-f4s or clicks the X button
            if (e.type == SDL_QUIT) bQuit = true;
            if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_F11) {
                capture_next_frame = true;
            }

            // Camera gestures belong to the center viewport. Always deliver
            // button releases so a drag cannot remain latched over a panel.
            const EditorLayout layout = EditorLayout::current();
            int mouseX = 0, mouseY = 0;
            SDL_GetMouseState(&mouseX, &mouseY);
            const bool inViewport = mouseX >= layout.left &&
                mouseX < layout.width - layout.right &&
                mouseY >= layout.toolbar && mouseY < layout.height - layout.status;
            const bool wantsMouse = ImGui::GetIO().WantCaptureMouse;
            if (e.type == SDL_MOUSEBUTTONDOWN) {
                if (inViewport && !wantsMouse) {
                    cameraMouseButtons |= SDL_BUTTON(e.button.button);
                    mainCamera.processSDLEvent(e);
                }
            } else if (e.type == SDL_MOUSEBUTTONUP) {
                mainCamera.processSDLEvent(e);
                cameraMouseButtons &= ~SDL_BUTTON(e.button.button);
            } else if (e.type == SDL_MOUSEMOTION) {
                if (cameraMouseButtons != 0) mainCamera.processSDLEvent(e);
            } else if (e.type == SDL_MOUSEWHEEL) {
                if (inViewport && !wantsMouse) mainCamera.processSDLEvent(e);
            } else {
                mainCamera.processSDLEvent(e);
            }
        	ImGui_ImplSDL2_ProcessEvent(&e);

            if (e.type == SDL_WINDOWEVENT) {

                if (e.window.event == SDL_WINDOWEVENT_MINIMIZED) {
                    stop_rendering = true;
                }
                if (e.window.event == SDL_WINDOWEVENT_RESTORED) {
                    stop_rendering = false;
                }
            }
        }

        // 每帧只更新一次相机（放在事件循环之外）
        mainCamera.update(deltaTime, _window);

        //do not draw if we are minimized
        if (stop_rendering) {
            //throttle the speed to avoid the endless spinning
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        if (resize_requested) {
            resize_swapchain();
        }
        draw_editor_frame(deltaTime);
    }
}

void VulkanEngine::draw_editor_frame(float deltaTime)
{
    stats.frametime = deltaTime * 1000.f;
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    const auto previousScriptMode = sceneScripts.mode();
    draw_editor_ui();
    // UI parameter changes reach Lua before collecting lights and TLAS data.
    sceneScripts.update(deltaTime);
    if (previousScriptMode != SceneScripts::Mode::Stopped && sceneScripts.mode() == SceneScripts::Mode::Stopped) {
        taaPass.reset_history();
    }
    ImGui::Render();
    draw();
}

void VulkanEngine::scan_scene_library()
{
    sceneLibrary.clear();

    const std::filesystem::path roots[] = {
        std::filesystem::path("../assets"),
        std::filesystem::path("assets"),
    };

    for (const auto& root : roots) {
        std::error_code ec;
        if (!std::filesystem::exists(root, ec)) {
            continue;
        }

        std::filesystem::recursive_directory_iterator it(root, ec);
        std::filesystem::recursive_directory_iterator end;
        while (!ec && it != end) {
            if (it->is_regular_file(ec) && it->path().extension() == ".pfb") {
                std::string scenePath = it->path().lexically_normal().generic_string();
                if (std::find(sceneLibrary.begin(), sceneLibrary.end(), scenePath) == sceneLibrary.end()) {
                    sceneLibrary.push_back(scenePath);
                }
            }

            it.increment(ec);
        }
    }

    std::sort(sceneLibrary.begin(), sceneLibrary.end());
}

bool VulkanEngine::load_scene_from_path(const std::string& path)
{
    if (loadedScenes.find(path) != loadedScenes.end()) {
        set_active_scene(path);
        return true;
    }

    auto sceneFile = loadScene(this, path);
    if (!sceneFile.has_value()) {
        fmt::println("Failed to load scene {}", path);
        return false;
    }

    loadedScenes[path] = *sceneFile;
    set_active_scene(path);
    return true;
}

void VulkanEngine::set_active_scene(const std::string& sceneName)
{
    auto it = loadedScenes.find(sceneName);
    if (it == loadedScenes.end()) {
        return;
    }

    sceneScripts.set_scene(it->second.get(), sceneName);
    activeSceneName = sceneName;
    sceneOutliner.rebuild(*it->second);
    rebuild_ray_tracing_scene(*it->second);
    ddgiProbeDebugPass.fit_volume_to_active_scene(ddgiVolume);
}

void VulkanEngine::rebuild_ray_tracing_scene(const LoadedScene& scene)
{
    rayTracingScene.unregister_all_meshes();
    _rayTracingBLASIndices.clear();
    _lastRayTracingInstances.clear();
    _rayTracingBuildCompletionLogged = false;
    ddgiVolume.request_history_reset();

    uint32_t skippedMeshes = 0;
    for (const auto& [name, node] : scene.nodes) {
        const std::shared_ptr<MeshNode> meshNode =
            std::dynamic_pointer_cast<MeshNode>(node);
        if (!meshNode || !meshNode->mesh) {
            continue;
        }

        const std::shared_ptr<MeshAsset>& mesh = meshNode->mesh;
        if (_rayTracingBLASIndices.contains(mesh.get())) {
            continue;
        }

        std::optional<RayTracingMeshDesc> desc =
            make_ray_tracing_mesh_desc(*mesh, bindlessMaterialCount);
        if (!desc.has_value()) {
            ++skippedMeshes;
            continue;
        }

        const uint32_t blasIndex = rayTracingScene.register_mesh(*desc);
        _rayTracingBLASIndices.emplace(mesh.get(), blasIndex);
    }

    fmt::println(
        "Ray tracing scene: registered {} mesh BLAS descriptions, skipped {} transparent-only meshes",
        _rayTracingBLASIndices.size(),
        skippedMeshes);
    std::fflush(stdout);
}

void VulkanEngine::register_runtime_mesh(const MeshAsset& mesh)
{
    if (_rayTracingBLASIndices.contains(&mesh)) return;
    std::optional<RayTracingMeshDesc> desc =
        make_ray_tracing_mesh_desc(mesh, bindlessMaterialCount);
    if (!desc) return;
    const uint32_t blasIndex = rayTracingScene.register_mesh(*desc);
    _rayTracingBLASIndices.emplace(&mesh, blasIndex);
    _rayTracingBuildCompletionLogged = false;
    fmt::println("Runtime mesh registered for DDGI: {} (BLAS {})", mesh.name, blasIndex);
    std::fflush(stdout);
}

void VulkanEngine::sync_ray_tracing_instances()
{
    std::vector<RayTracingInstanceDesc> instances;
    instances.reserve(mainDrawContext.RayTracingInstances.size());

    for (const RayTracingRenderInstance& renderInstance : mainDrawContext.RayTracingInstances) {
        const auto blas = _rayTracingBLASIndices.find(renderInstance.mesh);
        if (blas == _rayTracingBLASIndices.end()) {
            continue;
        }

        RayTracingInstanceDesc instance{};
        instance.blasIndex = blas->second;
        instance.instanceID = renderInstance.instanceID;
        instance.mask = renderInstance.mask;
        instance.transform = renderInstance.transform;
        instances.push_back(instance);
    }

    if (!ray_tracing_instances_equal(instances, _lastRayTracingInstances)) {
        rayTracingScene.set_instances(instances);
        _lastRayTracingInstances = std::move(instances);
    }
}

void VulkanEngine::draw_editor_ui()
{
    const EditorLayout layout = EditorLayout::current();
    const ImGuiWindowFlags barFlags = EditorPanelFlags |
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar;

    ImGui::SetNextWindowPos(ImVec2(0.f, 0.f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(layout.width, layout.toolbar), ImGuiCond_Always);
    if (ImGui::Begin("##EditorToolbar", nullptr, barFlags)) {
        ImGui::TextColored(ImVec4(0.39f, 0.75f, 1.f, 1.f), "D / R");
        ImGui::SameLine();
        ImGui::TextDisabled("SCENE");
        ImGui::SameLine();
        draw_scene_browser();
        ImGui::SameLine();
        if (ImGui::Button("Lua gallery")) open_script_gallery();
        ImGui::SetItemTooltip("Open the interactive Lua light gallery. Edit script parameters while playing.");
        ImGui::SameLine();
        ImGui::TextDisabled("SCALE");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(110.f);
        ImGui::SliderFloat("##RenderScale", &renderScale, 0.3f, 1.f, "%.2f");
        ImGui::SameLine();
        if (ImGui::Button("Capture frame")) capture_next_frame = true;
        ImGui::SameLine();
        ImGui::TextDisabled("F11");
    }
    ImGui::End();

    sceneOutliner.draw(*this);

    // A compact viewport label makes the center read as a dedicated scene view.
    const ImVec2 badgeMin(layout.viewport_left() + 16.f, layout.toolbar + 16.f);
    const ImVec2 badgeMax(badgeMin.x + 158.f, badgeMin.y + 30.f);
    ImDrawList* viewportDrawList = ImGui::GetForegroundDrawList();
    viewportDrawList->AddRectFilled(badgeMin, badgeMax, IM_COL32(18, 25, 35, 225), 5.f);
    viewportDrawList->AddRect(badgeMin, badgeMax, IM_COL32(75, 103, 137, 190), 5.f);
    viewportDrawList->AddText(ImVec2(badgeMin.x + 12.f, badgeMin.y + 8.f),
        IM_COL32(190, 215, 240, 255), "PERSPECTIVE  /  LIT");

    ImGui::SetNextWindowPos(ImVec2(layout.width - layout.right, layout.toolbar), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(layout.right, layout.panel_height()), ImGuiCond_Always);
    if (ImGui::Begin("Inspector", nullptr, EditorPanelFlags)) {
        scriptInspector.draw_controls(sceneScripts);
        static int page = 0;
        constexpr const char* pages[] = {
            "Selection", "Lighting", "Shadows", "Global illumination", "Output", "Profiler"
        };
        ImGui::SetNextItemWidth(-1.f);
        ImGui::Combo("##InspectorPage", &page, pages, IM_ARRAYSIZE(pages));
        ImGui::Separator();
        if (ImGui::BeginChild("##InspectorContent", ImVec2(0.f, 0.f), false)) {
            switch (page) {
            case 0:
                scriptInspector.draw_attachments(sceneScripts, sceneScripts.host().handle_for(sceneOutliner.get_selected_node()));
                sceneOutliner.draw_properties(*this);
                break;
            case 1:
                if (ImGui::CollapsingHeader("Scene lights", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::BeginDisabled(sceneScripts.edits_locked());
                    ImGui::PushID("SceneLights");
                    lightSystem.draw_debug_ui();
                    ImGui::EndDisabled();
                    ImGui::PopID();
                }
                if (ImGui::CollapsingHeader("Clustered deferred", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::PushID("LightBinning");
                    lightBinningPass.draw_debug_ui();
                    ImGui::PopID();
                }
                break;
            case 2:
                if (ImGui::CollapsingHeader("Cascaded and punctual", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::PushID("ShadowPass");
                    shadowPass.draw_debug_ui();
                    ImGui::PopID();
                }
                if (ImGui::CollapsingHeader("Contact shadows")) {
                    ImGui::PushID("ContactShadows");
                    contactShadowPass.draw_debug_ui();
                    ImGui::PopID();
                }
                break;
            case 3:
                if (ImGui::CollapsingHeader("Probe tracing", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::PushID("ProbeTrace");
                    ddgiProbeTracePass.draw_debug_ui();
                    ImGui::PopID();
                }
                if (ImGui::CollapsingHeader("Probe blending")) {
                    ImGui::PushID("ProbeBlend");
                    ddgiProbeBlendPass.draw_debug_ui();
                    ImGui::PopID();
                }
                if (ImGui::CollapsingHeader("Probe visualization")) {
                    ImGui::PushID("ProbeDebug");
                    ddgiProbeDebugPass.draw_debug_ui();
                    ImGui::PopID();
                }
                break;
            case 4: {
                if (ImGui::CollapsingHeader("Temporal anti-aliasing", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::PushID("TAA");
                    taaPass.draw_debug_ui();
                    ImGui::PopID();
                }
                if (ImGui::CollapsingHeader("Tone mapping", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::PushID("ToneMapping");
                    toneMapPass.draw_debug_ui();
                    ImGui::PopID();
                }
                if (ImGui::CollapsingHeader("Material view")) {
                    const char* modes[] = {
                        "Final lighting", "Base color", "World normal", "Metallic",
                        "Perceptual roughness", "Ambient occlusion", "HDR emissive",
                        "Normal faces camera (green=yes, red=no)", "Direct lighting only"
                    };
                    pbrDebugMode = std::clamp(pbrDebugMode, 0, IM_ARRAYSIZE(modes) - 1);
                    ImGui::Combo("Output", &pbrDebugMode, modes, IM_ARRAYSIZE(modes));
                    ImGui::Checkbox("Emissive contribution", &pbrEmissiveEnabled);
                    ImGui::TextDisabled("GBuffer channels consumed by deferred lighting");
                }
                if (ImGui::CollapsingHeader("HDR environment", ImGuiTreeNodeFlags_DefaultOpen)) {
                    if (ImGui::Checkbox("HDR lighting (DDGI)", &environmentLighting.ddgiLightingEnabled)
                        && ddgiVolume.initialized()) {
                        ddgiVolume.request_history_reset();
                    }
                    ImGui::SliderFloat("HDR contribution", &environmentLighting.intensity,
                        0.0f, 2.0f, "%.2f");
                    if (ImGui::IsItemDeactivatedAfterEdit() && ddgiVolume.initialized()) {
                        ddgiVolume.request_history_reset();
                    }
                    ImGui::TextDisabled(environmentLighting.ddgiLightingEnabled
                        ? "Sky and DDGI ray misses"
                        : "Visible sky only; DDGI uses scene lights and emissive");
                }
                if (ImGui::CollapsingHeader("Background effect") && !backgroundEffects.empty()) {
                    currentBackgroundEffect = std::clamp(currentBackgroundEffect, 0,
                        static_cast<int>(backgroundEffects.size()) - 1);
                    ImGui::SliderInt("Effect", &currentBackgroundEffect, 0,
                        static_cast<int>(backgroundEffects.size()) - 1,
                        backgroundEffects[currentBackgroundEffect].name);
                    if (currentBackgroundEffect != 1) {
                        ComputeEffect& effect = backgroundEffects[currentBackgroundEffect];
                        ImGui::InputFloat4("Data 1", (float*)&effect.data.data1);
                        ImGui::InputFloat4("Data 2", (float*)&effect.data.data2);
                        ImGui::InputFloat4("Data 3", (float*)&effect.data.data3);
                        ImGui::InputFloat4("Data 4", (float*)&effect.data.data4);
                    }
                }
                break;
            }
            case 5:
                ImGui::SeparatorText("CPU frame");
                ImGui::Text("Frame             %.3f ms", stats.frametime);
                ImGui::Text("Scene update      %.3f ms", stats.scene_update_time);
                ImGui::Text("Render record     %.3f ms", stats.mesh_draw_time);
                ImGui::SeparatorText("Passes");
                ImGui::Text("Shadow    %.3f ms  |  %i draws  |  %i tris",
                    stats.shadow.cpu_time_ms, stats.shadow.drawcall_count, stats.shadow.triangle_count);
                ImGui::Text("Geometry  %.3f ms  |  %i draws  |  %i tris",
                    stats.geometry.cpu_time_ms, stats.geometry.drawcall_count, stats.geometry.triangle_count);
                ImGui::Text("Lighting  %.3f ms  |  %i draws  |  %i tris",
                    stats.lighting.cpu_time_ms, stats.lighting.drawcall_count, stats.lighting.triangle_count);
                break;
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();

    ImGui::SetNextWindowPos(ImVec2(0.f, layout.height - layout.status), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(layout.width, layout.status), ImGuiCond_Always);
    if (ImGui::Begin("##EditorStatus", nullptr, barFlags)) {
        ImGui::Text("%.1f FPS  |  %.2f ms", stats.frametime > 0.f ? 1000.f / stats.frametime : 0.f,
            stats.frametime);
        ImGui::SameLine();
        ImGui::TextDisabled("  %i draws  |  %i triangles  |  %u scenes cached",
            stats.drawcall_count, stats.triangle_count, static_cast<unsigned>(loadedScenes.size()));
        ImGui::SameLine();
        ImGui::TextDisabled("  |  %ux%u", _windowExtent.width, _windowExtent.height);
    }
    ImGui::End();
}

void VulkanEngine::draw_scene_browser()
{
    const std::string activeLabel = activeSceneName.empty()
        ? std::string("(none)")
        : scene_display_name(activeSceneName);

    ImGui::SetNextItemWidth(260.f);
    if (ImGui::BeginCombo("##ActiveScene", activeLabel.c_str())) {
        for (const std::string& path : sceneLibrary) {
            const bool active = (path == activeSceneName);
            const bool loaded = (loadedScenes.find(path) != loadedScenes.end());
            std::string label = scene_display_name(path);
            if (loaded) {
                label += " [loaded]";
            }

            if (ImGui::Selectable(label.c_str(), active)) {
                load_scene_from_path(path);
            }

            if (active) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", activeSceneName.empty() ? "No active scene" : activeSceneName.c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh scenes")) scan_scene_library();
}

void VulkanEngine::init_vulkan()
{
    vkb::InstanceBuilder builder;

    //make the vulkan instance, with basic debug features
    auto inst_ret = builder.set_app_name("Example Vulkan Application")
        .request_validation_layers(bUseValidationLayers)
        .use_default_debug_messenger()
        .require_api_version(1, 3, 0)
        .build();

    vkb::Instance vkb_inst = inst_ret.value();

    //grab the instance
    _instance = vkb_inst.instance;
    _debug_messenger = vkb_inst.debug_messenger;

    SDL_Vulkan_CreateSurface(_window, _instance, &_surface);

    //vulkan 1.3 features
    VkPhysicalDeviceVulkan13Features features{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    features.dynamicRendering = true;
    features.synchronization2 = true;

    //vulkan 1.2 features
    VkPhysicalDeviceVulkan12Features features12{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    features12.bufferDeviceAddress = true;

    features12.descriptorIndexing = true;
	features12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
	features12.descriptorBindingPartiallyBound           = VK_TRUE;
	features12.descriptorBindingVariableDescriptorCount  = VK_TRUE;
	features12.runtimeDescriptorArray                   = VK_TRUE;

    features12.descriptorIndexing = VK_TRUE;

    VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
    };
    accelerationStructureFeatures.accelerationStructure = VK_TRUE;

    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
    };
    rayQueryFeatures.rayQuery = VK_TRUE;



    //use vkbootstrap to select a gpu.
    //We want a gpu that can write to the SDL surface and supports vulkan 1.3 with the correct features
    vkb::PhysicalDeviceSelector selector{ vkb_inst };
    vkb::PhysicalDevice physicalDevice = selector
        .set_minimum_version(1, 3)
        .set_required_features_13(features)
        .set_required_features_12(features12)
        .add_required_extension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)
        .add_required_extension(VK_KHR_RAY_QUERY_EXTENSION_NAME)
        .add_required_extension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)
        .add_required_extension_features(accelerationStructureFeatures)
        .add_required_extension_features(rayQueryFeatures)
        .set_surface(_surface)
        .select()
        .value();


    //create the final vulkan device
    vkb::DeviceBuilder deviceBuilder{ physicalDevice };

    vkb::Device vkbDevice = deviceBuilder.build().value();

    // Get the VkDevice handle used in the rest of a vulkan application
    _device = vkbDevice.device;
    _chosenGPU = physicalDevice.physical_device;


    // use vkbootstrap to get a Graphics queue
    _graphicsQueue = vkbDevice.get_queue(vkb::QueueType::graphics).value();
    _graphicsQueueFamily = vkbDevice.get_queue_index(vkb::QueueType::graphics).value();

    // initialize the memory allocator
    VmaAllocatorCreateInfo allocatorInfo = {};
    allocatorInfo.physicalDevice = _chosenGPU;
    allocatorInfo.device = _device;
    allocatorInfo.instance = _instance;
    allocatorInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    vmaCreateAllocator(&allocatorInfo, &_allocator);

    _mainDeletionQueue.push_function([&]() {
 //    		char* statsString;
	// vmaBuildStatsString(_allocator, &statsString, VK_TRUE);
	//
	// // 把这个字符串打印到控制台，或者保存成 JSON 文件
 //    	fmt::print("VMA Unfreed Resources:\n{}\n", statsString);
	//
	// // 记得释放字符串内存
	// vmaFreeStatsString(_allocator, statsString);

        vmaDestroyAllocator(_allocator);
    });


}
void VulkanEngine::draw_imgui(VkCommandBuffer cmd, VkImageView targetImageView)
{
    VkRenderingAttachmentInfo colorAttachment = vkinit::attachment_info(targetImageView, nullptr, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingInfo renderInfo = vkinit::rendering_info(_swapchainExtent, &colorAttachment, nullptr);

    vkCmdBeginRendering(cmd, &renderInfo);

    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);

    vkCmdEndRendering(cmd);
}
void VulkanEngine::init_commands()
{
    // //create a command pool for commands submitted to the graphics queue.
    // //we also want the pool to allow for resetting of individual command buffers
    // VkCommandPoolCreateInfo commandPoolInfo =  {};
    // commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    // commandPoolInfo.pNext = nullptr;
    // commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    // commandPoolInfo.queueFamilyIndex = _graphicsQueueFamily;
    //
    // for (int i = 0; i < FRAME_OVERLAP; i++) {
    //
    //     VK_CHECK(vkCreateCommandPool(_device, &commandPoolInfo, nullptr, &_frames[i]._commandPool));
    //
    //     // allocate the default command buffer that we will use for rendering
    //     VkCommandBufferAllocateInfo cmdAllocInfo = {};
    //     cmdAllocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    //     cmdAllocInfo.pNext = nullptr;
    //     cmdAllocInfo.commandPool = _frames[i]._commandPool;
    //     cmdAllocInfo.commandBufferCount = 1;
    //     cmdAllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    //
    //     VK_CHECK(vkAllocateCommandBuffers(_device, &cmdAllocInfo, &_frames[i]._mainCommandBuffer));
    // }

    VkCommandPoolCreateInfo commandPoolInfo = vkinit::command_pool_create_info(_graphicsQueueFamily, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);

    for (int i = 0; i < FRAME_OVERLAP; i++) {

        VK_CHECK(vkCreateCommandPool(_device, &commandPoolInfo, nullptr, &_frames[i]._commandPool));

        // allocate the default command buffer that we will use for rendering
        VkCommandBufferAllocateInfo cmdAllocInfo = vkinit::command_buffer_allocate_info(_frames[i]._commandPool, 1);

        VK_CHECK(vkAllocateCommandBuffers(_device, &cmdAllocInfo, &_frames[i]._mainCommandBuffer));
    }

    VK_CHECK(vkCreateCommandPool(_device, &commandPoolInfo, nullptr, &_immCommandPool));

    // allocate the command buffer for immediate submits
    VkCommandBufferAllocateInfo cmdAllocInfo = vkinit::command_buffer_allocate_info(_immCommandPool, 1);

    VK_CHECK(vkAllocateCommandBuffers(_device, &cmdAllocInfo, &_immCommandBuffer));

    _mainDeletionQueue.push_function([=]() {
    vkDestroyCommandPool(_device, _immCommandPool, nullptr);
    });

}
void VulkanEngine::init_sync_structures()
{
    VkFenceCreateInfo fenceCreateInfo = vkinit::fence_create_info(VK_FENCE_CREATE_SIGNALED_BIT);
    VkSemaphoreCreateInfo semaphoreCreateInfo = vkinit::semaphore_create_info();

    int swapchainImageCount = _swapchainImages.size();
    _renderSemaphores.resize(swapchainImageCount);
    VkSemaphoreCreateInfo renderSemaphoreCreateInfo = vkinit::semaphore_create_info();

    for (int i = 0; i < swapchainImageCount; i++) {
        VK_CHECK(vkCreateSemaphore(_device, &renderSemaphoreCreateInfo, nullptr, &_renderSemaphores[i]));
    }

    VK_CHECK(vkCreateFence(_device, &fenceCreateInfo, nullptr, &_immFence));
    _mainDeletionQueue.push_function([=]() { vkDestroyFence(_device, _immFence, nullptr); });

    for (int i=0;i<FRAME_OVERLAP;i++)
    {
        VK_CHECK(vkCreateFence(_device,&fenceCreateInfo,nullptr,&_frames[i]._renderFence));
        VK_CHECK(vkCreateSemaphore(_device,&semaphoreCreateInfo,nullptr,&_frames[i]._swapchainSemaphore));

    }
}

// 立即提交命令到 GPU 队列执行，并同步等待执行完成
// 用于初始化、数据上传等需要在 CPU 端立即知道 GPU 执行状态的操作
void VulkanEngine::immediate_submit(std::function<void(VkCommandBuffer cmd)>&& function)
{
    VK_CHECK(vkResetFences(_device, 1, &_immFence));
    VK_CHECK(vkResetCommandBuffer(_immCommandBuffer, 0));

    VkCommandBuffer cmd = _immCommandBuffer;

    VkCommandBufferBeginInfo cmdBeginInfo = vkinit::command_buffer_begin_info(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);

    VK_CHECK(vkBeginCommandBuffer(cmd, &cmdBeginInfo));

    function(cmd);

    VK_CHECK(vkEndCommandBuffer(cmd));

    VkCommandBufferSubmitInfo cmdinfo = vkinit::command_buffer_submit_info(cmd);
    VkSubmitInfo2 submit = vkinit::submit_info(&cmdinfo, nullptr, nullptr);

    // submit command buffer to the queue and execute it.
    //  _renderFence will now block until the graphic commands finish execution
    VK_CHECK(vkQueueSubmit2(_graphicsQueue, 1, &submit, _immFence));

    VK_CHECK(vkWaitForFences(_device, 1, &_immFence, true, 9999999999));
}

void VulkanEngine::init_descriptors() {
    _descriptorSystem.init(_device, FRAME_OVERLAP);
    _mainDeletionQueue.push_function([this]() {
        _descriptorSystem.cleanup();
    });

    _drawImageDescriptorLayout = _descriptorSystem.layout(DescriptorLayoutID::DrawImage);
    _gpuSceneDataDescriptorLayout = _descriptorSystem.layout(DescriptorLayoutID::FrameScene);

    _drawImageDescriptors = _descriptorSystem.allocate_persistent(DescriptorLayoutID::DrawImage);
    _descriptorSystem.write_image(
        _drawImageDescriptors,
        0,
        _drawImage.imageView,
        VK_NULL_HANDLE,
        VK_IMAGE_LAYOUT_GENERAL,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);

    // Keep the legacy persistent allocator alive while material/bindless code still
    // accepts it in public signatures. Fixed engine sets now come from DescriptorSystem.
    std::vector<DescriptorAllocatorGrowable::PoolSizeRatio> legacyPersistentSizes = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 5},
    };
    globalDescriptorAllocator.init(_device, 10, legacyPersistentSizes);
    _mainDeletionQueue.push_function([this]() {
        globalDescriptorAllocator.destroy_pools(_device);
    });

    {
        DescriptorLayoutBuilder builder;
        builder.add_binding(0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0); // Material Buffer
        builder.add_binding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT,
            2000); // 可变贴图数组，必须与 variableCount 和 pool 大小一致

        _bindlessDescriptorLayout = builder.build(
            _device,
            VK_SHADER_STAGE_VERTEX_BIT
                | VK_SHADER_STAGE_FRAGMENT_BIT
                | VK_SHADER_STAGE_COMPUTE_BIT,
            nullptr,
            VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT); // pool 有这个 flag，layout 必须匹配
    }
    
    uint32_t variableCount = 2000;
    VkDescriptorSetVariableDescriptorCountAllocateInfo variableAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pDescriptorCounts = &variableCount
    };
    
    // Create a dedicated descriptor pool for bindless
    VkDescriptorPoolSize bindless_pool_sizes[] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4000 }
    };
    VkDescriptorPoolCreateInfo bindless_pool_info = {};
    bindless_pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    bindless_pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    bindless_pool_info.maxSets = 1;
    bindless_pool_info.poolSizeCount = 2;
    bindless_pool_info.pPoolSizes = bindless_pool_sizes;

    VkDescriptorPool bindlessPool;
    VK_CHECK(vkCreateDescriptorPool(_device, &bindless_pool_info, nullptr, &bindlessPool));

    VkDescriptorSetAllocateInfo bindlessAllocInfo = {};
    bindlessAllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    bindlessAllocInfo.pNext = &variableAllocInfo;
    bindlessAllocInfo.descriptorPool = bindlessPool;
    bindlessAllocInfo.descriptorSetCount = 1;
    bindlessAllocInfo.pSetLayouts = &_bindlessDescriptorLayout;

    VK_CHECK(vkAllocateDescriptorSets(_device, &bindlessAllocInfo, &_bindlessDescriptorSet));

    _mainDeletionQueue.push_function([this, bindlessPool]() {
        vkDestroyDescriptorPool(_device, bindlessPool, nullptr);
    });

    // Initial Material Buffer sizing for 2000 materials
    _materialBuffer = create_buffer(sizeof(GLTFMetallic_Roughness::MaterialConstants) * 4000,
                                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 
                                    VMA_MEMORY_USAGE_CPU_TO_GPU);

    DescriptorWriter bindlessWriter;
    bindlessWriter.write_buffer(0, _materialBuffer.buffer, sizeof(GLTFMetallic_Roughness::MaterialConstants) * 4000, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    bindlessWriter.update_set(_device, _bindlessDescriptorSet);

    _mainDeletionQueue.push_function([this]() {
        vkDestroyDescriptorSetLayout(_device, _bindlessDescriptorLayout, nullptr);
        destroy_buffer(_materialBuffer);
    });

    for (int i = 0; i < FRAME_OVERLAP; i++) {
        _frames[i].objectStorageBuffer = create_buffer(
            sizeof(GPUObjectData) * MAX_OBJECTS,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU
        );

        // 2. 创建这一帧的摄像机 UBO
        _frames[i].cameraBuffer = create_buffer(
            sizeof(GPUSceneData),
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU
        );

        // 3. 从这一帧的池子里分配 Set 0
        _frames[i].globalDescriptor = _descriptorSystem.allocate_frame(DescriptorLayoutID::FrameScene, i);

        // Binding 0: Camera UBO
        _descriptorSystem.write_buffer(
            _frames[i].globalDescriptor,
            0,
            _frames[i].cameraBuffer.buffer,
            sizeof(GPUSceneData),
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);

        // Binding 1: Object SSBO
        _descriptorSystem.write_buffer(
            _frames[i].globalDescriptor,
            1,
            _frames[i].objectStorageBuffer.buffer,
            sizeof(GPUObjectData) * MAX_OBJECTS,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);

        _frames[i].lightDataBuffer = create_buffer(
            sizeof(GPULightData),
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU);

        _frames[i].lightBuffer = create_buffer(
            sizeof(GPULight) * MAX_GPU_LIGHTS,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU);

        _frames[i].lightDescriptor = _descriptorSystem.allocate_frame(DescriptorLayoutID::LightData, i);

        _descriptorSystem.write_buffer(
            _frames[i].lightDescriptor,
            0,
            _frames[i].lightDataBuffer.buffer,
            sizeof(GPULightData),
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);

        _descriptorSystem.write_buffer(
            _frames[i].lightDescriptor,
            1,
            _frames[i].lightBuffer.buffer,
            sizeof(GPULight) * MAX_GPU_LIGHTS,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);

        // 5. 注册销毁 (注意用 [=, this])
        _mainDeletionQueue.push_function([=, this]() {
            destroy_buffer(_frames[i].objectStorageBuffer);
            destroy_buffer(_frames[i].cameraBuffer);
            destroy_buffer(_frames[i].lightDataBuffer);
            destroy_buffer(_frames[i].lightBuffer);
            // descriptor set 会随着 pool 自动销毁，不用管
        });


    }

    lightSystem.init(this);
    _mainDeletionQueue.push_function([this]() {
        lightSystem.cleanup();
    });



}

void VulkanEngine::init_pipelines()
{
    //COMPUTE PIPELINES
    init_background_pipelines();

    // GRAPHICS PIPELINES
    metalRoughMaterial.build_pipelines(this);
    init_Deferredlighting_pipeline();

    // Build the default (fallback) material now that materialLayout is ready.
    // This MUST happen after build_pipelines() which creates materialLayout.
    GLTFMetallic_Roughness::MaterialResources materialResources;
    materialResources.colorImage        = _whiteImage;
    materialResources.colorSampler      = _defaultSamplerLinear;
    materialResources.metalRoughImage   = _whiteImage;
    materialResources.metalRoughSampler = _defaultSamplerLinear;
    materialResources.normalImage       = _defaultNormalImage;
    materialResources.normalSampler     = _defaultSamplerLinear;
    materialResources.occlusionImage    = _whiteImage;
    materialResources.occlusionSampler  = _defaultSamplerLinear;
    materialResources.emissiveImage     = _blackImage;
    materialResources.emissiveSampler   = _defaultSamplerLinear;

    GLTFMetallic_Roughness::MaterialConstants constants{};
	constants.colorFactors        = glm::vec4{1, 1, 1, 1};
	constants.metal_rough_factors = glm::vec4{0, 0.5f, 1, 1};
	constants.emissive_factors    = glm::vec4{0, 0, 0, 0.5f};

    materialResources.data = constants;

    defaultData = metalRoughMaterial.write_material(_device, MaterialSurface::Opaque,
        materialResources, globalDescriptorAllocator);
}

// 将网格的顶点数据和索引数据上传到 GPU
// 内部使用了一个 staging buffer (暂存区缓冲区) 来暂存 CPU 数据，并通过 immediate_submit 拷贝到最终的 GPU buffer 中
GPUMeshBuffers VulkanEngine::uploadMesh(std::span<uint32_t> indices, std::span<Vertex> vertices)
{
    const size_t vertexBufferSize = vertices.size() * sizeof(Vertex);
    const size_t indexBufferSize = indices.size() * sizeof(uint32_t);

    GPUMeshBuffers newSurface{};

    //create vertex buffer
    newSurface.vertexBuffer = create_buffer(vertexBufferSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
            | VK_BUFFER_USAGE_TRANSFER_DST_BIT
            | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
            | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
        VMA_MEMORY_USAGE_GPU_ONLY);

    //find the adress of the vertex buffer
    VkBufferDeviceAddressInfo deviceAdressInfo{ .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,.buffer = newSurface.vertexBuffer.buffer };
    newSurface.vertexBufferAddress = vkGetBufferDeviceAddress(_device, &deviceAdressInfo);

    //create index buffer
    newSurface.indexBuffer = create_buffer(indexBufferSize,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT
            | VK_BUFFER_USAGE_TRANSFER_DST_BIT
            | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
            | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
        VMA_MEMORY_USAGE_GPU_ONLY);
    deviceAdressInfo.buffer = newSurface.indexBuffer.buffer;
    newSurface.indexBufferAddress = vkGetBufferDeviceAddress(_device, &deviceAdressInfo);
    newSurface.vertexCount = static_cast<uint32_t>(vertices.size());
    newSurface.indexCount = static_cast<uint32_t>(indices.size());
    AllocatedBuffer staging = create_buffer(vertexBufferSize + indexBufferSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_ONLY);

    void* data = staging.allocation->GetMappedData();

    // copy vertex buffer
    memcpy(data, vertices.data(), vertexBufferSize);
    // copy index buffer
    memcpy((char*)data + vertexBufferSize, indices.data(), indexBufferSize);

    immediate_submit([&](VkCommandBuffer cmd) {
        VkBufferCopy vertexCopy{ 0 };
        vertexCopy.dstOffset = 0;
        vertexCopy.srcOffset = 0;
        vertexCopy.size = vertexBufferSize;

        vkCmdCopyBuffer(cmd, staging.buffer, newSurface.vertexBuffer.buffer, 1, &vertexCopy);

        VkBufferCopy indexCopy{ 0 };
        indexCopy.dstOffset = 0;
        indexCopy.srcOffset = vertexBufferSize;
        indexCopy.size = indexBufferSize;

        vkCmdCopyBuffer(cmd, staging.buffer, newSurface.indexBuffer.buffer, 1, &indexCopy);
    });

    destroy_buffer(staging);

    return newSurface;
}

// 使用 VMA (Vulkan Memory Allocator) 创建一个 Buffer (缓冲区对象)
// 支持配置 Buffer 的用途 (usage) 和内存分布策略 (memoryUsage，如在单独显存，或者 CPU 可见)
AllocatedBuffer VulkanEngine::create_buffer(size_t allocSize, VkBufferUsageFlags usage, VmaMemoryUsage memoryUsage)
{
    // allocate buffer
    VkBufferCreateInfo bufferInfo = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.pNext = nullptr;
    bufferInfo.size = allocSize;

    bufferInfo.usage = usage;

    VmaAllocationCreateInfo vmaallocInfo = {};
    vmaallocInfo.usage = memoryUsage;
    vmaallocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    AllocatedBuffer newBuffer;

    // allocate the buffer
    VK_CHECK(vmaCreateBuffer(_allocator, &bufferInfo, &vmaallocInfo, &newBuffer.buffer, &newBuffer.allocation,
        &newBuffer.info));

    return newBuffer;
}

// 释放指定的 Buffer 及其分配的显存/内存资源
void VulkanEngine::destroy_buffer(const AllocatedBuffer& buffer)
{
    vmaDestroyBuffer(_allocator, buffer.buffer, buffer.allocation);
}


// 在 GPU 上分配并创建一个指定大小、格式和用途的 Image (图像/纹理) 以及它的 ImageView
// 默认分配在 Device Local (GPU 专用) 显存中，可选是否开启 Mipmap (多级缓存) 支持
AllocatedImage VulkanEngine::create_image(VkExtent3D size, VkFormat format, VkImageUsageFlags usage, bool mipmapped)
{
    AllocatedImage newImage;
    newImage.imageFormat = format;
    newImage.imageExtent = size;

    VkImageCreateInfo img_info = vkinit::image_create_info(format, usage, size);
    if (mipmapped) {
        img_info.mipLevels = static_cast<uint32_t>(std::floor(std::log2(std::max(size.width, size.height)))) + 1;
    }

    // always allocate images on dedicated GPU memory
    VmaAllocationCreateInfo allocinfo = {};
    allocinfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    allocinfo.requiredFlags = VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    // allocate and create the image
    VK_CHECK(vmaCreateImage(_allocator, &img_info, &allocinfo, &newImage.image, &newImage.allocation, nullptr));

    // if the format is a depth format, we will need to have it use the correct
    // aspect flag
    VkImageAspectFlags aspectFlag = VK_IMAGE_ASPECT_COLOR_BIT;
    if (format == VK_FORMAT_D32_SFLOAT) {
        aspectFlag = VK_IMAGE_ASPECT_DEPTH_BIT;
    }

    // build a image-view for the image
    VkImageViewCreateInfo view_info = vkinit::imageview_create_info(format, newImage.image, aspectFlag);
    view_info.subresourceRange.levelCount = img_info.mipLevels;

    VK_CHECK(vkCreateImageView(_device, &view_info, nullptr, &newImage.imageView));

    return newImage;
}
// 创建一个 Image，并将给定的 CPU 端数据作为初始内容，使用 staging buffer 上传到这个 Image 中
// 如果需要，会在数据上传完毕后调用 vkutil::generate_mipmaps 自动生成后续的所有 Mipmap 级别
AllocatedImage VulkanEngine::create_image(void* data, VkExtent3D size, VkFormat format, VkImageUsageFlags usage, bool mipmapped)
{
	size_t data_size = size.depth * size.width * size.height * 4;
	AllocatedBuffer uploadbuffer = create_buffer(data_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);

	memcpy(uploadbuffer.info.pMappedData, data, data_size);

	AllocatedImage new_image = create_image(size, format, usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, mipmapped);

	immediate_submit([&](VkCommandBuffer cmd) {
		vkutil::transition_image(cmd, new_image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

		VkBufferImageCopy copyRegion = {};
		copyRegion.bufferOffset = 0;
		copyRegion.bufferRowLength = 0;
		copyRegion.bufferImageHeight = 0;

		copyRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		copyRegion.imageSubresource.mipLevel = 0;
		copyRegion.imageSubresource.baseArrayLayer = 0;
		copyRegion.imageSubresource.layerCount = 1;
		copyRegion.imageExtent = size;

		// copy the buffer into the image
		vkCmdCopyBufferToImage(cmd, uploadbuffer.buffer, new_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
			&copyRegion);

		if (mipmapped) {
			vkutil::generate_mipmaps(cmd, new_image.image,VkExtent2D{new_image.imageExtent.width,new_image.imageExtent.height});
		} else {
			vkutil::transition_image(cmd, new_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		}
	});
	destroy_buffer(uploadbuffer);
	return new_image;
}

// 销毁指定的 Image 及其绑定的 ImageView，同时释放所占据的显存资源
void VulkanEngine::destroy_image(const AllocatedImage& img)
{
    vkDestroyImageView(_device, img.imageView, nullptr);
    vmaDestroyImage(_allocator, img.image, img.allocation);
}

void VulkanEngine::lighting_pass(LightingPassContext& ctx)
{
	ZoneScopedN("LightingPass");
    VkCommandBuffer cmd = ctx.cmd;
    VkImageView targetImageView = ctx.targetImageView;
    stats.lighting = {};

    ddgiVolume.sync_sampling_frame(ctx.frameIndex);
    VkMemoryBarrier2 ddgiConstantsBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    ddgiConstantsBarrier.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    ddgiConstantsBarrier.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
    ddgiConstantsBarrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    ddgiConstantsBarrier.dstAccessMask =
        VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    VkDependencyInfo ddgiConstantsDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    ddgiConstantsDependency.memoryBarrierCount = 1;
    ddgiConstantsDependency.pMemoryBarriers = &ddgiConstantsBarrier;
    vkCmdPipelineBarrier2(cmd, &ddgiConstantsDependency);

	VkRenderingAttachmentInfo swapchainAttachment = vkinit::attachment_info(targetImageView, nullptr, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	VkRenderingInfo renderInfo = {};
	renderInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
	renderInfo.renderArea = VkRect2D{ {0, 0}, _drawExtent };
	renderInfo.layerCount = 1;
	renderInfo.colorAttachmentCount = 1;
	renderInfo.pColorAttachments = &swapchainAttachment;

	vkCmdBeginRendering(cmd, &renderInfo);



	//set dynamic viewport and scissor
	VkViewport viewport = {};
	viewport.x = 0;
	viewport.y = 0;
	viewport.width = _drawExtent.width;
	viewport.height = _drawExtent.height;
	viewport.minDepth = 0.f;
	viewport.maxDepth = 1.f;

	vkCmdSetViewport(cmd, 0, 1, &viewport);

	VkRect2D scissor = {};
	scissor.offset.x = 0;
	scissor.offset.y = 0;
	scissor.extent.width = viewport.width;
	scissor.extent.height = viewport.height;

	vkCmdSetScissor(cmd, 0, 1, &scissor);


	VkDescriptorSet shadowSet = shadowPass.descriptor_set(ctx.frameIndex);
	VkDescriptorSet contactShadowSet = contactShadowPass.lighting_descriptor_set();
	VkDescriptorSet ddgiSet = ddgiVolume.sampling_descriptor_set(ctx.frameIndex);

	vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,_deferredLightingPipeline);
	//vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout, 0, 1, &_gBufferDescriptorSet, 0, nullptr);
	FrameData& currentFrame = ctx.frame;

	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout,
							0, 1, &currentFrame.globalDescriptor, 0, nullptr); // 绑定 Set 0 (SceneData)
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout,
							1, 1, &_gBufferDescriptorSet, 0, nullptr);         // 绑定 Set 1 (G-Buffer)
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout,
                            2, 1, &currentFrame.lightDescriptor, 0, nullptr);  // Set 2 (LightData)
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout,
							3, 1, &shadowSet, 0, nullptr);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout,
							4, 1, &contactShadowSet, 0, nullptr);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout,
							5, 1, &ddgiSet, 0, nullptr);
	const VkDescriptorSet environmentSet = environmentLighting.descriptor_set(ctx.frameIndex);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _deferredLightingPipelineLayout,
							6, 1, &environmentSet, 0, nullptr);

    DeferredLightingPushConstants lightingPushConstants{};
    const bool ddgiHistoryValid = ddgiVolume.enabled()
        && ddgiProbeBlendPass.history_valid(ddgiVolume.history_clear_serial());
    const bool ddgiLightingEnabled =
        ddgiHistoryValid && ddgiProbeBlendPass.lighting_enabled();
    lightingPushConstants.ddgiParams = glm::vec4(
        ddgiHistoryValid ? 1.f : 0.f,
        ddgiProbeBlendPass.lighting_intensity(),
        static_cast<float>(ddgiProbeBlendPass.lighting_debug_mode()),
        ddgiLightingEnabled ? 1.f : 0.f);
    lightingPushConstants.ddgiDebugParams = glm::vec4(
        ddgiProbeBlendPass.heatmap_exposure(),
        static_cast<float>(pbrDebugMode),
        pbrEmissiveEnabled ? 1.f : 0.f,
        0.f);
    uint32_t lightGridFlags = 0;
    lightGridFlags |= lightBinningPass.enabled() ? 1u : 0u;
    lightGridFlags |= lightBinningPass.enabled() && lightBinningPass.debug_heatmap() ? 2u : 0u;
    lightingPushConstants.lightGridParams = glm::uvec4(
        lightBinningPass.tile_count_x(ctx.drawExtent),
        lightBinningPass.tile_count_y(ctx.drawExtent),
        LightBinningPass::TileSize,
        lightGridFlags);
    lightingPushConstants.clusterDepthParams = lightBinningPass.depth_params();
    vkCmdPushConstants(
        cmd,
        _deferredLightingPipelineLayout,
        VK_SHADER_STAGE_FRAGMENT_BIT,
        0,
        sizeof(lightingPushConstants),
        &lightingPushConstants);
	// 绘制 3 个没有 Vertex Buffer 指派的顶点
	vkCmdDraw(cmd, 3, 1, 0, 0);
    stats.lighting.drawcall_count = 1;
    stats.lighting.triangle_count = 1;
    TracyPlot("LightingPass Draw Calls", static_cast<int64_t>(stats.lighting.drawcall_count));
    TracyPlot("LightingPass Triangles", static_cast<int64_t>(stats.lighting.triangle_count));
	//
	vkCmdEndRendering(cmd);


}
void VulkanEngine::init_background_pipelines()
{
    VkPipelineLayoutCreateInfo computeLayout{};
    computeLayout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    computeLayout.pNext = nullptr;
    VkDescriptorSetLayout backgroundLayouts[] = {
        _drawImageDescriptorLayout,
        _descriptorSystem.layout(DescriptorLayoutID::Environment),
    };
    computeLayout.pSetLayouts = backgroundLayouts;
    computeLayout.setLayoutCount = 2;

    VkPushConstantRange pushConstant{};
    pushConstant.offset = 0;
    pushConstant.size = sizeof(glm::mat4) + sizeof(glm::uvec4);
    pushConstant.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    computeLayout.pPushConstantRanges = &pushConstant;
    computeLayout.pushConstantRangeCount = 1;

    VK_CHECK(vkCreatePipelineLayout(_device, &computeLayout, nullptr, &_gradientPipelineLayout));


    VkShaderModule gradientShader;
    if (!vkutil::load_shader_module("../cmake-build-debug/shaders/gradient.comp.spv", _device, &gradientShader)
        && !vkutil::load_shader_module("../cmake-build-debug-mingw/shaders/gradient.comp.spv", _device, &gradientShader)) {
	    fmt::print("Error when building the compute shader \n");
    }

    VkShaderModule skyShader;
    if (!vkutil::load_shader_module("../cmake-build-debug/shaders/sky.comp.spv", _device, &skyShader)
        && !vkutil::load_shader_module("../cmake-build-debug-mingw/shaders/sky.comp.spv", _device, &skyShader)) {
	    fmt::print("Error when building the compute shader \n");
    }

    VkPipelineShaderStageCreateInfo stageinfo{};
    stageinfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stageinfo.pNext = nullptr;
    stageinfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stageinfo.module = gradientShader;
    stageinfo.pName = "main";

    VkComputePipelineCreateInfo computePipelineCreateInfo{};
    computePipelineCreateInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    computePipelineCreateInfo.pNext = nullptr;
    computePipelineCreateInfo.layout = _gradientPipelineLayout;
    computePipelineCreateInfo.stage = stageinfo;

    ComputeEffect gradient;
    gradient.layout = _gradientPipelineLayout;
    gradient.name = "gradient";
    gradient.data = {};

    //default colors
    gradient.data.data1 = glm::vec4(1, 0, 0, 1);
    gradient.data.data2 = glm::vec4(0, 0, 1, 1);

    VK_CHECK(vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &computePipelineCreateInfo, nullptr, &gradient.pipeline));

    //change the shader module only to create the sky shader
    computePipelineCreateInfo.stage.module = skyShader;

    ComputeEffect sky;
    sky.layout = _gradientPipelineLayout;
    sky.name = "sky";
    sky.data = {};
    //default sky parameters
    sky.data.data1 = glm::vec4(0.1, 0.2, 0.4 ,0.97);

    VK_CHECK(vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &computePipelineCreateInfo, nullptr, &sky.pipeline));

    //add the 2 background effects into the array
    backgroundEffects.push_back(gradient);
    backgroundEffects.push_back(sky);

    //destroy structures properly
    vkDestroyShaderModule(_device, gradientShader, nullptr);
    vkDestroyShaderModule(_device, skyShader, nullptr);
    _mainDeletionQueue.push_function([=]() {
	    vkDestroyPipelineLayout(_device, _gradientPipelineLayout, nullptr);
	    vkDestroyPipeline(_device, sky.pipeline, nullptr);
	    vkDestroyPipeline(_device, gradient.pipeline, nullptr);
    });

}
void VulkanEngine::init_Deferredlighting_pipeline()
{
	VkShaderModule lightingShader;
	if (!vkutil::load_shader_module("../cmake-build-debug/shaders/deferred_lighting.vert.spv", _device, &lightingShader)
        && !vkutil::load_shader_module("../cmake-build-debug-mingw/shaders/deferred_lighting.vert.spv", _device, &lightingShader)) {
		fmt::print("Error when building the deferred lighting shader module \n");
	}

	VkShaderModule deferredLightingShader;
	if (!vkutil::load_shader_module("../cmake-build-debug/shaders/deferred_lighting.frag.spv", _device, &deferredLightingShader)
        && !vkutil::load_shader_module("../cmake-build-debug-mingw/shaders/deferred_lighting.frag.spv", _device, &deferredLightingShader)) {
		fmt::print("Error when building the deferred lighting shader module \n");
	}
	VkPipelineLayoutCreateInfo layoutCreateInfo = vkinit::pipeline_layout_create_info();
	layoutCreateInfo.setLayoutCount = 7;
	VkDescriptorSetLayout lightingLayouts[] = {
        _gpuSceneDataDescriptorLayout,
        _gBufferDescriptorLayout,
        _descriptorSystem.layout(DescriptorLayoutID::LightData),
		_descriptorSystem.layout(DescriptorLayoutID::ShadowInput),
		_descriptorSystem.layout(DescriptorLayoutID::ContactShadowInput),
		_descriptorSystem.layout(DescriptorLayoutID::GIInput),
		_descriptorSystem.layout(DescriptorLayoutID::Environment)
    };
	layoutCreateInfo.pSetLayouts = lightingLayouts;
	VkPushConstantRange pushConstantRange{};
	pushConstantRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	pushConstantRange.size = sizeof(DeferredLightingPushConstants);
	layoutCreateInfo.pPushConstantRanges = &pushConstantRange;
	layoutCreateInfo.pushConstantRangeCount = 1;

	VkPipelineLayout pipelineLayout;
	VK_CHECK(vkCreatePipelineLayout(_device, &layoutCreateInfo, nullptr, &pipelineLayout));
	_deferredLightingPipelineLayout = pipelineLayout;

	PipelineBuilder pipelineBuilder;
	pipelineBuilder.set_shaders(lightingShader, deferredLightingShader);
	pipelineBuilder.set_input_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
	pipelineBuilder.set_polygon_mode(VK_POLYGON_MODE_FILL);
	pipelineBuilder.set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE);
	pipelineBuilder.set_multisampling_none();
	pipelineBuilder.disable_blending();
	pipelineBuilder.enable_depthtest(false, VK_COMPARE_OP_ALWAYS);

	pipelineBuilder.set_color_attachment_formats({ VK_FORMAT_R16G16B16A16_SFLOAT });
	pipelineBuilder.set_depth_format(_depthImage.imageFormat);
	pipelineBuilder._pipelineLayout = pipelineLayout;

	_deferredLightingPipeline = pipelineBuilder.build_pipeline(_device);
	_mainDeletionQueue.push_function([=]() {
		vkDestroyPipelineLayout(_device, pipelineLayout, nullptr);
		vkDestroyPipeline(_device, _deferredLightingPipeline, nullptr);
	});

	vkDestroyShaderModule(_device, lightingShader, nullptr);
	vkDestroyShaderModule(_device, deferredLightingShader, nullptr);

}
void GLTFMetallic_Roughness::build_pipelines(VulkanEngine* engine)
{
	VkShaderModule meshFragShader = VK_NULL_HANDLE;
	if (!vkutil::load_shader_module("../cmake-build-debug/shaders/gbuffer.frag.spv", engine->_device, &meshFragShader)
        && !vkutil::load_shader_module("../cmake-build-debug-mingw/shaders/gbuffer.frag.spv", engine->_device, &meshFragShader)) {
		fmt::println("Error when building the gbuffer fragment shader module");
		return;
	}

	VkShaderModule meshVertexShader = VK_NULL_HANDLE;
	if (!vkutil::load_shader_module("../cmake-build-debug/shaders/gbuffer.vert.spv", engine->_device, &meshVertexShader)
        && !vkutil::load_shader_module("../cmake-build-debug-mingw/shaders/gbuffer.vert.spv", engine->_device, &meshVertexShader)) {
		fmt::println("Error when building the gbuffer vertex shader module");
		vkDestroyShaderModule(engine->_device, meshFragShader, nullptr);
		return;
	}

	VkPushConstantRange matrixRange{};
	matrixRange.offset = 0;
	matrixRange.size = sizeof(GPUDrawPushConstants);
	matrixRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

	VkDescriptorSetLayout layouts[] = { engine->_gpuSceneDataDescriptorLayout,
        engine->_bindlessDescriptorLayout };

	VkPipelineLayoutCreateInfo mesh_layout_info = vkinit::pipeline_layout_create_info();
	mesh_layout_info.setLayoutCount = 2;
	mesh_layout_info.pSetLayouts = layouts;
	mesh_layout_info.pPushConstantRanges = &matrixRange;
	mesh_layout_info.pushConstantRangeCount = 1;

	VkPipelineLayout newLayout = engine->pipelineRegistry.create_pipeline_layout(mesh_layout_info);

	// build the stage-create-info for both vertex and fragment stages. This lets
	// the pipeline know the shader modules per stage
	PipelineBuilder pipelineBuilder;
	pipelineBuilder.set_shaders(meshVertexShader, meshFragShader);
	pipelineBuilder.set_input_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
	pipelineBuilder.set_polygon_mode(VK_POLYGON_MODE_FILL);
	pipelineBuilder.set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE);
	pipelineBuilder.set_multisampling_none();
	pipelineBuilder.disable_blending();
	pipelineBuilder.enable_depthtest(true, VK_COMPARE_OP_GREATER_OR_EQUAL);

	//render formats for G-Buffer MRT
    std::vector<VkFormat> gbufferFormats = { 
        VK_FORMAT_R8G8B8A8_UNORM,       // Albedo matches _gAlbedo format
        VK_FORMAT_R16G16B16A16_SFLOAT,  // Normal matches _gNormal format
        VK_FORMAT_R8G8B8A8_UNORM,       // Material matches _gORM format
        VK_FORMAT_R16G16B16A16_SFLOAT,  // HDR emissive matches _gEmissive format
        VK_FORMAT_R16G16B16A16_SFLOAT   // TAA motion + previous depth + validity
    };
	pipelineBuilder.set_color_attachment_formats(gbufferFormats);
	pipelineBuilder.set_depth_format(engine->_depthImage.imageFormat);

	// use the triangle layout we created
	pipelineBuilder._pipelineLayout = newLayout;

	// finally build the pipeline
    opaquePipeline = engine->pipelineRegistry.create_material_pipeline(
        PipelineKey{
            RenderPassType::GBuffer,
            PipelineVariant::GBuffer_MetallicRoughness,
            ShadingModel::MetallicRoughness,
            MaterialSurface::Opaque,
        },
        pipelineBuilder);
    engine->pipelineRegistry.create_material_pipeline(
        PipelineKey{
            RenderPassType::GBuffer,
            PipelineVariant::GBuffer_MetallicRoughness,
            ShadingModel::MetallicRoughness,
            MaterialSurface::Masked,
        },
        pipelineBuilder);

	VkShaderModule transparentFragShader = VK_NULL_HANDLE;
	if (vkutil::load_shader_module(
            "../cmake-build-debug/shaders/forward_transparent.frag.spv",
            engine->_device,
            &transparentFragShader)
        || vkutil::load_shader_module(
            "../cmake-build-debug-mingw/shaders/forward_transparent.frag.spv",
            engine->_device,
            &transparentFragShader)) {
        VkDescriptorSetLayout transparentLayouts[] = {
            engine->_gpuSceneDataDescriptorLayout,
            engine->_bindlessDescriptorLayout,
            engine->_descriptorSystem.layout(DescriptorLayoutID::LightData),
            engine->_descriptorSystem.layout(DescriptorLayoutID::ShadowInput),
            engine->_descriptorSystem.layout(DescriptorLayoutID::Environment),
        };

        VkPipelineLayoutCreateInfo transparentLayoutInfo = vkinit::pipeline_layout_create_info();
        transparentLayoutInfo.setLayoutCount = 5;
        transparentLayoutInfo.pSetLayouts = transparentLayouts;
        transparentLayoutInfo.pPushConstantRanges = &matrixRange;
        transparentLayoutInfo.pushConstantRangeCount = 1;

        VkPipelineLayout transparentLayout =
            engine->pipelineRegistry.create_pipeline_layout(transparentLayoutInfo);

        PipelineBuilder transparentBuilder;
        transparentBuilder.set_shaders(meshVertexShader, transparentFragShader);
        transparentBuilder.set_input_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        transparentBuilder.set_polygon_mode(VK_POLYGON_MODE_FILL);
        transparentBuilder.set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE);
        transparentBuilder.set_multisampling_none();
        transparentBuilder.enable_blending_alphablend();
        transparentBuilder.enable_depthtest(false, VK_COMPARE_OP_GREATER_OR_EQUAL);
        transparentBuilder.set_color_attachment_format(engine->_drawImage.imageFormat);
        transparentBuilder.set_depth_format(engine->_depthImage.imageFormat);
        transparentBuilder._pipelineLayout = transparentLayout;

        transparentPipeline = engine->pipelineRegistry.create_material_pipeline(
            PipelineKey{
                RenderPassType::ForwardTransparent,
                PipelineVariant::Forward_MetallicRoughness,
                ShadingModel::MetallicRoughness,
                MaterialSurface::Transparent,
            },
            transparentBuilder);

        vkDestroyShaderModule(engine->_device, transparentFragShader, nullptr);
    } else {
        fmt::println("Error when building the forward transparent fragment shader module");
    }

	vkDestroyShaderModule(engine->_device, meshFragShader, nullptr);
	vkDestroyShaderModule(engine->_device, meshVertexShader, nullptr);

}

uint32_t VulkanEngine::upload_bindless_texture(VkImageView view, VkSampler sampler)
{
    uint32_t id = bindlessTextureCount++;
    DescriptorWriter writer;
    writer.write_image_to_array(1, id, view, sampler, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    writer.update_set(_device, _bindlessDescriptorSet);
    return id;
}

uint32_t VulkanEngine::upload_bindless_material(const GLTFMetallic_Roughness::MaterialConstants& materialData)
{
    uint32_t id = bindlessMaterialCount++;
    // Buffer 创建时已设置 VMA_ALLOCATION_CREATE_MAPPED_BIT，直接使用持久映射指针
    GLTFMetallic_Roughness::MaterialConstants* matArray =
        (GLTFMetallic_Roughness::MaterialConstants*)_materialBuffer.allocation->GetMappedData();
    matArray[id] = materialData;
    VK_CHECK(vmaFlushAllocation(
        _allocator,
        _materialBuffer.allocation,
        static_cast<VkDeviceSize>(id) * sizeof(GLTFMetallic_Roughness::MaterialConstants),
        sizeof(GLTFMetallic_Roughness::MaterialConstants)));
    return id;
}

void GLTFMetallic_Roughness::clear_resources(VkDevice device)
{
}

MaterialInstance GLTFMetallic_Roughness::write_material(VkDevice device, MaterialSurface surface, const MaterialResources& resources, DescriptorAllocatorGrowable& descriptorAllocator)
{
    MaterialInstance matData;
    matData.surface = surface;
    matData.shadingModel = technique.shading_model();
    matData.technique = &technique;
    matData.castsShadow = surface != MaterialSurface::Transparent;
    matData.gbufferVariant = PipelineVariant::GBuffer_MetallicRoughness;
    if (surface == MaterialSurface::Transparent) {
        matData.pipeline = transparentPipeline;
    }
    else {
        matData.pipeline = opaquePipeline;
    }

    VulkanEngine& engine = VulkanEngine::Get();

    // 1. Upload textures to bindless array and get IDs
    uint32_t colorID = engine.upload_bindless_texture(resources.colorImage.imageView, resources.colorSampler);
    uint32_t metalRoughID = engine.upload_bindless_texture(resources.metalRoughImage.imageView, resources.metalRoughSampler);
    uint32_t normalID = engine.upload_bindless_texture(resources.normalImage.imageView, resources.normalSampler);
    uint32_t occlusionID = engine.upload_bindless_texture(resources.occlusionImage.imageView, resources.occlusionSampler);
    uint32_t emissiveID = engine.upload_bindless_texture(resources.emissiveImage.imageView, resources.emissiveSampler);

    // Read the material data that was populated by the asset pipeline
    MaterialConstants localMat = resources.data;

    // Update the struct with global texture IDs
    localMat.colorTexID = colorID;
    localMat.metalRoughTexID = metalRoughID;
    localMat.normalTexID = normalID;
    localMat.occlusionTexID = occlusionID;
    localMat.emissiveTexID = emissiveID;
    if (surface == MaterialSurface::Masked) {
        localMat.materialFlags |= MaterialFlagAlphaMask;
    }
    matData.doubleSided = (localMat.materialFlags & MaterialFlagDoubleSided) != 0;

    // 2. Upload material to global SSBO and get materialID
    matData.materialID = engine.upload_bindless_material(localMat);

    return matData;
}
void VulkanEngine::init_default_data() {


    // auto result = loadScene(this, "../assets_export/basicmesh.pfb");

    // if (result.has_value()) {
    //     for (auto& [k, v] : result.value()->meshes) {
    //         testMeshes.push_back(v);
    //     }
    // } else {
    //     fmt::print("Warning: Could not load basicmesh.pfb\n");
    // }

    //3 default textures, white, grey, black. 1 pixel each
    uint32_t white = glm::packUnorm4x8(glm::vec4(1, 1, 1, 1));
    _whiteImage = create_image((void*)&white, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_SAMPLED_BIT);

    uint32_t grey = glm::packUnorm4x8(glm::vec4(0.66f, 0.66f, 0.66f, 1));
    _greyImage = create_image((void*)&grey, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_SAMPLED_BIT);

    uint32_t black = glm::packUnorm4x8(glm::vec4(0, 0, 0, 0));
    _blackImage = create_image((void*)&black, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_SAMPLED_BIT);

    // Default normal map (0.5, 0.5, 1.0)
    uint32_t defaultNormal = glm::packUnorm4x8(glm::vec4(0.5f, 0.5f, 1.0f, 1.0f));
    _defaultNormalImage = create_image((void*)&defaultNormal, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_SAMPLED_BIT);

    //checkerboard image
    uint32_t magenta = glm::packUnorm4x8(glm::vec4(1, 0, 1, 1));
    std::array<uint32_t, 16 *16 > pixels; //for 16x16 checkerboard texture
    for (int x = 0; x < 16; x++) {
        for (int y = 0; y < 16; y++) {
            pixels[y*16 + x] = ((x % 2) ^ (y % 2)) ? magenta : black;
        }
    }
    _errorCheckerboardImage = create_image(pixels.data(), VkExtent3D{16, 16, 1}, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_SAMPLED_BIT);

    VkSamplerCreateInfo sampl = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};

    sampl.magFilter = VK_FILTER_NEAREST;
    sampl.minFilter = VK_FILTER_NEAREST;

    vkCreateSampler(_device, &sampl, nullptr, &_defaultSamplerNearest);

    sampl.magFilter = VK_FILTER_LINEAR;
    sampl.minFilter = VK_FILTER_LINEAR;
    vkCreateSampler(_device, &sampl, nullptr, &_defaultSamplerLinear);

    _mainDeletionQueue.push_function([&](){
        vkDestroySampler(_device,_defaultSamplerNearest,nullptr);
        vkDestroySampler(_device,_defaultSamplerLinear,nullptr);

        destroy_image(_whiteImage);
        destroy_image(_greyImage);
        destroy_image(_blackImage);
        destroy_image(_errorCheckerboardImage);
        destroy_image(_defaultNormalImage);
    });

	// for (auto& m : testMeshes) {
	// 	std::shared_ptr<MeshNode> newNode = std::make_shared<MeshNode>();
	// 	newNode->mesh = m;
	//
	// 	newNode->localTransform = glm::mat4{ 1.f };
	// 	newNode->worldTransform = glm::mat4{ 1.f };
	//
	// 	for (auto& s : newNode->mesh->surfaces) {
	// 		s.material = std::make_shared<Material>(defaultData);
	// 	}
	//
	// 	loadedNodes[m->name] = std::move(newNode);
	// }

}
void VulkanEngine::create_swapchain(uint32_t width, uint32_t height)
{
    vkb::SwapchainBuilder swapchainBuilder{ _chosenGPU,_device,_surface };

    _swapchainImageFormat = VK_FORMAT_B8G8R8A8_UNORM;

    vkb::Swapchain vkbSwapchain = swapchainBuilder
        //.use_default_format_selection()
        .set_desired_format(VkSurfaceFormatKHR{ .format = _swapchainImageFormat, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
        //use vsync present mode
        // .set_desired_present_mode(VK_PRESENT_MODE_FIFO_KHR)
		.set_desired_present_mode(VK_PRESENT_MODE_MAILBOX_KHR)
        .set_desired_extent(width, height)
        .add_image_usage_flags(VK_IMAGE_USAGE_TRANSFER_DST_BIT)
        .build()
        .value();

    _swapchainExtent = vkbSwapchain.extent;
    //store swapchain and its related images
    _swapchain = vkbSwapchain.swapchain;
    _swapchainImages = vkbSwapchain.get_images().value();
    _swapchainImageViews = vkbSwapchain.get_image_views().value();
}

void VulkanEngine::init_swapchain()
{
    create_swapchain(_windowExtent.width, _windowExtent.height);
    //draw image size will match the window
    VkExtent3D drawImageExtent = {
        _windowExtent.width,
        _windowExtent.height,
        1
    };

    //hardcoding the draw format to 32 bit float
    _drawImage.imageFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    _drawImage.imageExtent = drawImageExtent;

    VkImageUsageFlags drawImageUsages{};
    drawImageUsages |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    drawImageUsages |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    drawImageUsages |= VK_IMAGE_USAGE_STORAGE_BIT;
    drawImageUsages |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    VkImageCreateInfo rimg_info = vkinit::image_create_info(_drawImage.imageFormat, drawImageUsages, drawImageExtent);
    //for the draw image, we want to allocate it from gpu local memory
    VmaAllocationCreateInfo rimg_allocinfo = {};
    rimg_allocinfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    rimg_allocinfo.requiredFlags = VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    //allocate and create the image
    vmaCreateImage(_allocator, &rimg_info, &rimg_allocinfo, &_drawImage.image, &_drawImage.allocation, nullptr);

    //build a image-view for the draw image to use for rendering
    VkImageViewCreateInfo rview_info = vkinit::imageview_create_info(_drawImage.imageFormat, _drawImage.image, VK_IMAGE_ASPECT_COLOR_BIT);

    VK_CHECK(vkCreateImageView(_device, &rview_info, nullptr, &_drawImage.imageView));



    _depthImage.imageFormat = VK_FORMAT_D32_SFLOAT;
    _depthImage.imageExtent = drawImageExtent;
    VkImageUsageFlags depthImageUsages{};
    depthImageUsages |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    depthImageUsages |= VK_IMAGE_USAGE_SAMPLED_BIT;

    VkImageCreateInfo dimg_info = vkinit::image_create_info(_depthImage.imageFormat, depthImageUsages, drawImageExtent);

    //allocate and create the image
    vmaCreateImage(_allocator, &dimg_info, &rimg_allocinfo, &_depthImage.image, &_depthImage.allocation, nullptr);

    //build a image-view for the draw image to use for rendering
    VkImageViewCreateInfo dview_info = vkinit::imageview_create_info(_depthImage.imageFormat, _depthImage.image, VK_IMAGE_ASPECT_DEPTH_BIT);

    VK_CHECK(vkCreateImageView(_device, &dview_info, nullptr, &_depthImage.imageView));


    //add to deletion queues
    _mainDeletionQueue.push_function([=]() {
        vkDestroyImageView(_device, _drawImage.imageView, nullptr);
        vmaDestroyImage(_allocator, _drawImage.image, _drawImage.allocation);

        vkDestroyImageView(_device, _depthImage.imageView, nullptr);
        vmaDestroyImage(_allocator, _depthImage.image, _depthImage.allocation);
    });


}
void VulkanEngine::init_contactshadowimage()
{
	VkExtent3D shadowImageExtent = { _windowExtent.width, _windowExtent.height, 1 };
	// Bend's RWTexture2D<float> maps to the core Vulkan R32F storage format.
	_contactShadowImage.imageFormat = VK_FORMAT_R32_SFLOAT;
	_contactShadowImage.imageExtent = shadowImageExtent;

	VkImageUsageFlags shadowImageUsages{};
	shadowImageUsages |= VK_IMAGE_USAGE_STORAGE_BIT;
	shadowImageUsages |= VK_IMAGE_USAGE_SAMPLED_BIT;

	VkImageCreateInfo img_info = vkinit::image_create_info(_contactShadowImage.imageFormat, shadowImageUsages, shadowImageExtent);
	//for the draw image, we want to allocate it from gpu local memory
	VmaAllocationCreateInfo img_allocinfo = {};
	img_allocinfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
	img_allocinfo.requiredFlags = VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

	//allocate and create the image
	vmaCreateImage(_allocator, &img_info, &img_allocinfo, &_contactShadowImage.image, &_contactShadowImage.allocation, nullptr);

	//build a image-view for the draw image to use for rendering
	VkImageViewCreateInfo view_info = vkinit::imageview_create_info(_contactShadowImage.imageFormat, _contactShadowImage.image, VK_IMAGE_ASPECT_COLOR_BIT);

	VK_CHECK(vkCreateImageView(_device, &view_info, nullptr, &_contactShadowImage.imageView));

	_mainDeletionQueue.push_function([=, this]()
	{
		vkDestroyImageView(_device, _contactShadowImage.imageView, nullptr);
		vmaDestroyImage(_allocator, _contactShadowImage.image, _contactShadowImage.allocation);
	}
	);
}
void VulkanEngine::init_gbuffer() {
    VkExtent3D gbufferExtent = { _windowExtent.width, _windowExtent.height, 1 };
	VmaAllocationCreateInfo vmaallocInfo = {};
	vmaallocInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
	vmaallocInfo.requiredFlags = VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    // 1. Albedo (RGBA8)
    VkImageCreateInfo albedoInfo = vkinit::image_create_info(
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        gbufferExtent);

    // _gAlbedo = create_image(albedoInfo, VMA_MEMORY_USAGE_GPU_ONLY);
    vmaCreateImage(_allocator, &albedoInfo, &vmaallocInfo, &_gAlbedo.image, &_gAlbedo.allocation, nullptr);

    VkImageViewCreateInfo albedoViewInfo = vkinit::imageview_create_info(
        VK_FORMAT_R8G8B8A8_UNORM, _gAlbedo.image, VK_IMAGE_ASPECT_COLOR_BIT);
    vkCreateImageView(_device, &albedoViewInfo, nullptr, &_gAlbedo.imageView);

    // 2. Normal (RGBA16F - 高精度法线极其重要，避免光照条纹)
    VkImageCreateInfo normalInfo = vkinit::image_create_info(
        VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        gbufferExtent);
    vmaCreateImage(_allocator, &normalInfo, &vmaallocInfo, &_gNormal.image, &_gNormal.allocation, nullptr);

    VkImageViewCreateInfo normalViewInfo = vkinit::imageview_create_info(
        VK_FORMAT_R16G16B16A16_SFLOAT, _gNormal.image, VK_IMAGE_ASPECT_COLOR_BIT);
    vkCreateImageView(_device, &normalViewInfo, nullptr, &_gNormal.imageView);

    // 3. ORM (AO, Roughness, Metallic) (RGBA8)
    VkImageCreateInfo ormInfo = vkinit::image_create_info(
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        gbufferExtent);
    vmaCreateImage(_allocator, &ormInfo, &vmaallocInfo, &_gORM.image, &_gORM.allocation, nullptr);

    VkImageViewCreateInfo ormViewInfo = vkinit::imageview_create_info(
        VK_FORMAT_R8G8B8A8_UNORM, _gORM.image, VK_IMAGE_ASPECT_COLOR_BIT);
    vkCreateImageView(_device, &ormViewInfo, nullptr, &_gORM.imageView);

    // 4. Emissive remains HDR and must not be quantized into the material buffer.
    VkImageCreateInfo emissiveInfo = vkinit::image_create_info(
        VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        gbufferExtent);
    vmaCreateImage(
        _allocator,
        &emissiveInfo,
        &vmaallocInfo,
        &_gEmissive.image,
        &_gEmissive.allocation,
        nullptr);

    VkImageViewCreateInfo emissiveViewInfo = vkinit::imageview_create_info(
        VK_FORMAT_R16G16B16A16_SFLOAT,
        _gEmissive.image,
        VK_IMAGE_ASPECT_COLOR_BIT);
    vkCreateImageView(_device, &emissiveViewInfo, nullptr, &_gEmissive.imageView);

    // 把它们加进删除队列
    _mainDeletionQueue.push_function([=, this]() {
        vkDestroyImageView(_device, _gAlbedo.imageView, nullptr);
        vmaDestroyImage(_allocator, _gAlbedo.image, _gAlbedo.allocation);

        vkDestroyImageView(_device, _gNormal.imageView, nullptr);
        vmaDestroyImage(_allocator, _gNormal.image, _gNormal.allocation);

        vkDestroyImageView(_device, _gORM.imageView, nullptr);
        vmaDestroyImage(_allocator, _gORM.image, _gORM.allocation);

        vkDestroyImageView(_device, _gEmissive.imageView, nullptr);
        vmaDestroyImage(_allocator, _gEmissive.image, _gEmissive.allocation);
    });

    _gBufferDescriptorLayout = _descriptorSystem.layout(DescriptorLayoutID::GBufferInput);

    // --- Allocate & Write G-Buffer Descriptor Set ---
    _gBufferDescriptorSet = _descriptorSystem.allocate_persistent(DescriptorLayoutID::GBufferInput);

    // Note: uses _defaultSamplerNearest which is now correctly initialized because init_gbuffer() is called after init_default_data()
    _descriptorSystem.write_image(_gBufferDescriptorSet, 0, _gAlbedo.imageView, _defaultSamplerNearest, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    _descriptorSystem.write_image(_gBufferDescriptorSet, 1, _gNormal.imageView, _defaultSamplerNearest, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    _descriptorSystem.write_image(_gBufferDescriptorSet, 2, _gORM.imageView, _defaultSamplerNearest, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    _descriptorSystem.write_image(_gBufferDescriptorSet, 3, _depthImage.imageView, _defaultSamplerNearest, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    _descriptorSystem.write_image(_gBufferDescriptorSet, 4, _gEmissive.imageView, _defaultSamplerNearest, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
}

void VulkanEngine::destroy_swapchain()
{
    vkDestroySwapchainKHR(_device, _swapchain, nullptr);

    // destroy swapchain resources
    for (int i = 0; i < _swapchainImageViews.size(); i++) {

        vkDestroyImageView(_device, _swapchainImageViews[i], nullptr);
    }
}

void VulkanEngine::resize_swapchain()
{
    vkDeviceWaitIdle(_device);
    taaPass.reset_history();

    destroy_swapchain();

    int w, h;
    SDL_GetWindowSize(_window, &w, &h);
    _windowExtent.width = w;
    _windowExtent.height = h;

    create_swapchain(_windowExtent.width, _windowExtent.height);

    resize_requested = false;
}

void VulkanEngine::update_scene()
{
	mainDrawContext.OpaqueSurfaces.clear();
	mainDrawContext.TransparentSurfaces.clear();
	mainDrawContext.RayTracingInstances.clear();


	glm::mat4 view = mainCamera.getViewMatrix();

	// camera projection
	glm::mat4 projection = glm::perspective(glm::radians(70.f), (float)_windowExtent.width / (float)_windowExtent.height, 10000.f, 0.1f);

	// invert the Y direction on projection matrix so that we are more similar
	// to opengl and gltf axis
	projection[1][1] *= -1;
	sceneData.view = view;
	sceneData.proj = projection;
	sceneData.viewproj = projection * view;
    sceneData.ambientColor = glm::vec4(0.f);
    sceneData.sunlightColor = glm::vec4(1.f);
    sceneData.sunlightDirection = glm::vec4(0,1,0.5,1.f);

	// loadedNodes["Suzanne"]->Draw(glm::mat4{1.f}, mainDrawContext);
	// for (int x = -3; x < 3; x++) {
	//
	// 	glm::mat4 scale = glm::scale(glm::vec3{0.2});
	// 	glm::mat4 translation =  glm::translate(glm::vec3{x, 1, 0});
	//
	// 	loadedNodes["Cube"]->Draw(translation * scale, mainDrawContext);
	// }
    LoadedScene* activeSceneForLighting = nullptr;
    if (!activeSceneName.empty()) {
        auto activeScene = loadedScenes.find(activeSceneName);
        if (activeScene != loadedScenes.end()) {
            activeScene->second->Draw(glm::mat4{ 1.f }, mainDrawContext);
            activeSceneForLighting = activeScene->second.get();
        }
    }

    lightSystem.collect(activeSceneForLighting, sceneData);
}
