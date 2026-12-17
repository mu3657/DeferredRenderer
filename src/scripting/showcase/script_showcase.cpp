// Opt-in scene construction/capture harness; animation lives in the Lua files.
#include "vk_engine.h"
#include "vk_pipelines.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_vulkan.h"
#include <glm/gtc/packing.hpp>
#include <glm/gtx/quaternion.hpp>
#include <stb_image_write.h>
#include <json.hpp>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <chrono>

int VulkanEngine::run_script_showcase()
{
    namespace fs = std::filesystem;
    using nlohmann::json;
    using namespace scripting;
    const char* customOutput = std::getenv("SCRIPT_SHOWCASE_OUTPUT");
    const fs::path output = fs::absolute(customOutput ? customOutput : "../.runtime/script-showcase");
    fs::create_directories(output / "frames");
    unsigned frameCount = 288;
    if (const char* text = std::getenv("SCRIPT_SHOWCASE_FRAMES")) {
        const int requested = std::stoi(text);
        if (requested < 24 || requested > 2880) throw std::invalid_argument("SCRIPT_SHOWCASE_FRAMES must be 24..2880");
        frameCount = static_cast<unsigned>(requested);
    }
    constexpr double dt = 1.0 / 24.0;
    unsigned checks = 0, failures = 0, renderedFrames = 0;
    std::ofstream checksFile(output / "checks.txt");
    auto check = [&](bool ok, const char* description) {
        ++checks;
        failures += !ok;
        checksFile << (ok ? "PASS " : "FAIL ") << description << '\n';
        checksFile.flush();
        if (!ok) fmt::println("FAIL showcase: {}", description);
    };
    auto require = [](const ScriptResult& result) {
        if (!result) throw std::runtime_error(result.error);
    };
    check((SDL_GetWindowFlags(_window) & SDL_WINDOW_HIDDEN) != 0, "window created hidden before Vulkan initialization");

    open_script_gallery(false, output / "gallery.pfb");
    auto gallery = loadedScenes.at(activeSceneName);
    const auto hero = gallery->nodes.at("Gold kinetic sculpture");
    check(sceneScripts.attachments().size() == 16, "sixteen Lua behaviors attached and saved with stable scene IDs");
    const auto initial = sceneScripts.host().capture();
    const auto heroInitial = hero->localTransform;
    taaPass.set_offline_capture(true);
    unsigned historyUsedFrames = 0, historyMissFrames = 0;
    auto frames = [&](unsigned count, double step) {
        unsigned submitted = 0;
        for (unsigned attempt = 0; attempt < count + 10 && submitted < count; ++attempt) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) ImGui_ImplSDL2_ProcessEvent(&event);
            if (resize_requested) resize_swapchain();
            ImGui_ImplVulkan_NewFrame();
            ImGui_ImplSDL2_NewFrame();
            ImGui::NewFrame();
            ImGui::Render();
            const int before = _frameNumber;
            sceneScripts.update(step);
            draw();
            VK_CHECK(vkDeviceWaitIdle(_device));
            if (_frameNumber > before) {
                ++submitted; ++renderedFrames;
                if (taaPass.history_was_used()) ++historyUsedFrames;
                else ++historyMissFrames;
            }
        }
        if (submitted != count) throw std::runtime_error("hidden window failed to submit requested GPU frames");
    };
    const size_t pixelCount = size_t(_windowExtent.width) * _windowExtent.height;
    auto readback = create_buffer(pixelCount * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_TO_CPU);
    json captures = json::array();
    bool allFinite = true;
    auto capture = [&](const std::string& name, bool record = true) {
        if (size_t(_drawExtent.width) * _drawExtent.height != pixelCount) throw std::runtime_error("showcase capture extent changed");
        immediate_submit([&](VkCommandBuffer cmd) {
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
            copy.imageExtent = {_drawExtent.width,_drawExtent.height,1};
            vkCmdCopyImageToBuffer(cmd, _drawImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
            VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.memoryBarrierCount = 1;
            dependency.pMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(cmd, &dependency);
        });
        VK_CHECK(vmaInvalidateAllocation(_allocator, readback.allocation, 0, VK_WHOLE_SIZE));
        const auto* halves = static_cast<const uint16_t*>(readback.info.pMappedData);
        std::vector<unsigned char> pixels(pixelCount * 3);
        double mean = 0;
        for (size_t i = 0; i < pixelCount; ++i) for (int c = 0; c < 3; ++c) {
            const float value = glm::unpackHalf1x16(halves[i * 4 + c]);
            allFinite &= std::isfinite(value);
            const float safe = std::isfinite(value) ? value : 0.f;
            pixels[i * 3 + c] = static_cast<unsigned char>(std::clamp(safe,0.f,1.f) * 255.f);
            mean += pixels[i * 3 + c] / (pixelCount * 3.0 * 255.0);
        }
        const auto path = output / (name + ".png");
        if (!stbi_write_png(path.string().c_str(), _drawExtent.width, _drawExtent.height, 3, pixels.data(), _drawExtent.width * 3))
            throw std::runtime_error("failed writing showcase PNG");
        if (record) captures.push_back({{"file",name + ".png"},{"mean_display_rgb",mean},{"frame",_frameNumber}});
        return pixels;
    };
    auto difference = [](const auto& a, const auto& b) {
        double sum = 0;
        for (size_t i = 0; i < a.size(); ++i) sum += std::abs(int(a[i]) - int(b[i]));
        return sum / (a.size() * 255.0);
    };
    if (std::getenv("SCRIPT_SHOWCASE_SHADOWS")) {
        // Fixed close-up of the frieze/pilasters: isolate map filtering from
        // Lua motion, GI history and TAA. Keep both light classes reviewable.
        require(sceneScripts.play());
        frames(1, 0);
        sceneScripts.pause();
        taaPass.set_enabled(false);
        ddgiProbeBlendPass.set_lighting_enabled(false);
        mainCamera.position = {1.8f, 3.2f, -0.8f};
        if (const char* distance = std::getenv("SCRIPT_SHOWCASE_SHADOW_DISTANCE")) {
            mainCamera.position.z += std::clamp(std::stof(distance), 0.f, 10.f);
        }
        if (std::getenv("SCRIPT_SHOWCASE_SHADOW_STATIC")) {
            shadowPass._temporalShadowSampling = false;
        }
        const auto direction = glm::normalize(glm::vec3(0.f, 3.3f, -4.f) - mainCamera.position);
        mainCamera.pitch = std::asin(direction.y);
        mainCamera.yaw = std::atan2(direction.x, -direction.z);
        mainCamera.mark_cut();
        const bool preview = std::getenv("SCRIPT_SHOWCASE_SHADOW_PREVIEW") != nullptr;
        const bool sunOnly = preview || std::getenv("SCRIPT_SHOWCASE_SHADOW_SUN_ONLY") != nullptr;
        for (const std::string variant : {"all", "sun", "punctual", "unshadowed", "taa"}) {
            if (sunOnly && variant != "sun" && variant != "taa") continue;
            taaPass.set_enabled(variant == "taa");
            shadowPass._enabled = variant != "unshadowed";
            for (const auto& weakLight : gallery->lightNodes) {
                const auto light = weakLight.lock();
                if (!light) continue;
                light->light.intensity = light->light.type == LightType::Directional
                    ? (variant == "punctual" ? 0.f : 1.4f)
                    : (sunOnly || variant == "sun" ? 0.f : (light->name == "Orbit light 0" || light->name == "Orbit light 1" ? 28.f : 4.f));
            }
            frames(variant == "taa" ? 32 : 8, 0);
            capture(variant);
            if (std::getenv("SCRIPT_SHOWCASE_SHADOW_TEMPORAL") &&
                (variant == "sun" || variant == "taa")) {
                fs::create_directories(output / variant);
                frames(32, 0);
                for (int sample = 0; sample < 32; ++sample) {
                    frames(1, 0);
                    capture(fmt::format("{}/{:03}", variant, sample), false);
                }
            }
            // Preview the temporal method with TAA actually enabled. The sun
            // isolation capture above intentionally disables it for diagnosis.
            if (variant == "taa" && preview) {
                destroy_buffer(readback);
                taaPass.set_offline_capture(false);
                SDL_SetWindowTitle(_window, "Shadow preview - sun only - TAA ON - Lua paused");
                SDL_ShowWindow(_window);
                SDL_RaiseWindow(_window);
                run();
                sceneScripts.set_scene(nullptr);
                return failures ? 1 : 0;
            }
        }
        check(allFinite, "shadow isolation captures contain finite RGB");
        if (std::getenv("SCRIPT_SHOWCASE_SHADOW_SWEEP")) {
            // Frozen geometry and lighting; exercise camera-dependent CSM
            // footprints and split blending without temporal accumulation.
            taaPass.set_enabled(false);
            fs::create_directories(output / "sweep");
            for (int i = 0; i < 24; ++i) {
                float t = float(i) / 23.f;
                mainCamera.position = {1.8f - 2.f * t, 3.2f, -0.8f + 10.f * t};
                const auto look = glm::normalize(glm::vec3(0.f, 3.3f, -4.f) - mainCamera.position);
                mainCamera.pitch = std::asin(look.y);
                mainCamera.yaw = std::atan2(look.x, -look.z);
                frames(2, 0);
                capture(fmt::format("sweep/{:03}", i));
            }
            check(allFinite, "camera sweep captures contain finite RGB");
        }
        std::ofstream(output / "shadow-report.json") << json({{"checks",checks},{"failures",failures},
            {"captures",captures},{"hidden",true},{"taa","only taa.png"},{"gi",false}}).dump(2);
        destroy_buffer(readback);
        sceneScripts.set_scene(nullptr);
        return failures ? 1 : 0;
    }
    frames(144, 0);
    const auto stopped = capture("01_stopped");
    require(sceneScripts.play());
    frames(96, 0); // settle the on_create light positions without advancing Lua time
    if (std::getenv("SCRIPT_SHOWCASE_STABILITY")) {
        sceneScripts.pause();
        frames(2, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        frames(1, 0);
        check(taaPass.history_was_used(), "offline capture retains history across a 300 ms I/O pause");
        mainCamera.mark_cut();
        frames(1, 0);
        check(!taaPass.history_was_used(), "offline capture still rejects an explicit camera cut");
        taaPass.set_offline_capture(false);
        frames(2, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        frames(1, 0);
        check(!taaPass.history_was_used(), "normal realtime mode still resets after a 300 ms pause");
        json variants = json::array();
        for (const std::string variant : {"baseline", "offline", "offline_full_cycle", "offline_no_gi", "offline_no_shadows", "offline_no_taa"}) {
            const bool offline = variant != "baseline";
            taaPass.set_offline_capture(offline);
            taaPass.set_enabled(variant != "offline_no_taa");
            ddgiProbeBlendPass.set_lighting_enabled(variant != "offline_no_gi");
            shadowPass._enabled = variant != "offline_no_shadows";
            taaPass.reset_history();
            frames(64, 0);
            fs::create_directories(output / variant);
            const unsigned historyBefore = historyUsedFrames, missesBefore = historyMissFrames;
            json samples = json::array();
            for (unsigned sample = 0; sample < 24; ++sample) {
                frames(variant == "offline_full_cycle" ? 8 : 2, 0);
                capture(fmt::format("{}/{:05}", variant, sample), false);
                samples.push_back({{"jitter",{sceneData.jitter.x,sceneData.jitter.y}},
                    {"history_used",taaPass.history_was_used()}});
            }
            variants.push_back({{"name",variant},{"history_used_gpu_frames",historyUsedFrames-historyBefore},
                {"history_miss_gpu_frames",historyMissFrames-missesBefore},{"samples",samples}});
            fmt::println("Stability variant {} complete", variant);
        }
        std::ofstream(output / "stability.json") << json({{"variants",variants},{"all_finite",allFinite},
            {"checks",checks},{"failures",failures},
            {"frames_per_variant",24},{"pose","frozen"},{"width",_drawExtent.width},{"height",_drawExtent.height}}).dump(2);
        destroy_buffer(readback);
        sceneScripts.set_scene(nullptr);
        return allFinite && !failures ? 0 : 1;
    }
    const auto serial = ddgiVolume.history_clear_serial();
    std::vector<unsigned char> startAnimation;
    std::vector<unsigned char> midAnimation;
    const unsigned animationHistoryStart = historyUsedFrames, animationMissStart = historyMissFrames;
    for (unsigned frame = 0; frame < frameCount; ++frame) {
        // Advance the Lua timeline once, then hold this pose over one complete
        // eight-sample Halton cycle. Every output uses the same jitter phase;
        // decimating a two-substep sequence aliases four phases into the video.
        frames(1, dt);
        frames(7, 0);
        auto image = capture(fmt::format("frames/{:05}", frame), false);
        if (frame == 0) startAnimation = image;
        if (frame == frameCount / 2) { midAnimation = image; capture("02_mid_animation"); }
        if (frame % 48 == 0) fmt::println("Showcase: captured {}/{} animation frames (hidden)", frame + 1, frameCount);
    }
    const unsigned animationHistoryUsed = historyUsedFrames - animationHistoryStart;
    const unsigned animationHistoryMisses = historyMissFrames - animationMissStart;
    sceneScripts.pause();
    check(hero->localTransform != heroInitial, "Lua sculpture reaches renderer transforms");
    check(difference(startAnimation,midAnimation) > 0.005, "GPU animation images show visible movement and relighting");
    bool scriptsHealthy = true;
    for (const auto& item : sceneScripts.attachments()) scriptsHealthy &= item.status == InstanceStatus::Running && item.error.empty();
    check(scriptsHealthy, "all sixteen Lua instances remain healthy after animation");
    check(ddgiVolume.history_clear_serial() == serial, "continuous animation preserves DDGI history allocations");
    check(taaPass.history_was_used(), "TAA uses history while scripted objects move");
    check(historyMissFrames == animationMissStart, "every animation GPU frame retains TAA history across PNG exports");
    check(ddgiProbeTracePass.stats().probeCount > 0, "DDGI actually traces probes in the scripted scene");
    check(lightSystem.lights().size() == 11, "eleven scene lights reach GPU light collection");
    check(shadowPass._lastPunctualShadowCount >= 2, "both orbiting key lights render punctual shadow maps");
    bool tlasTracksHero = false;
    for (const auto& instance : _lastRayTracingInstances) {
        tlasTracksHero |= instance.transform == hero->worldTransform;
    }
    check(tlasTracksHero, "submitted TLAS contains the Lua-updated sculpture transform");
    const auto paused = hero->localTransform;
    frames(64, dt);
    check(hero->localTransform == paused, "Pause freezes scene behaviors while GPU histories converge");
    // Frozen camera, objects and lights: feature comparisons use the same pose.
    taaPass.set_enabled(false);
    frames(32, 0);
    const auto beauty = capture("03_beauty");
    ddgiProbeBlendPass.set_lighting_enabled(false);
    frames(2, 0);
    const auto direct = capture("04_gi_off");
    const double giDifference = difference(beauty,direct);
    check(giDifference > 0.0001, "fixed-pose GI toggle changes actual GPU output");
    ddgiProbeBlendPass.set_lighting_enabled(true);
    frames(32, 0);
    capture("05_gi_on");
    shadowPass._enabled = false;
    frames(2, 0);
    const auto unshadowed = capture("06_shadows_off");
    const double shadowDifference = difference(beauty,unshadowed);
    check(shadowDifference > 0.001, "fixed-pose shadow toggle changes actual GPU output");
    shadowPass._enabled = true;
    lightBinningPass.set_debug_heatmap(true);
    frames(2, 0);
    capture("07_cluster_heatmap");
    lightBinningPass.set_debug_heatmap(false);
    ddgiProbeDebugPass.set_enabled(true);
    frames(2, 0);
    capture("08_ddgi_probes");
    ddgiProbeDebugPass.set_enabled(false);
    pbrDebugMode = 1;
    frames(2, 0);
    capture("09_albedo");
    pbrDebugMode = 2;
    frames(2, 0);
    capture("10_normals");
    pbrDebugMode = 0;
    taaPass.set_enabled(true);
    sceneScripts.stop();
    const auto restored = sceneScripts.host().capture();
    bool stateRestored = initial.size() == restored.size();
    for (const auto& saved : initial) {
        bool found = false;
        for (const auto& now : restored) if (saved.handle == now.handle) {
            found = saved.localTransform == now.localTransform && saved.visible == now.visible;
            if (saved.light && now.light) found &= saved.light->color == now.light->color
                && saved.light->intensity == now.light->intensity && saved.light->range == now.light->range;
            else found &= saved.light.has_value() == now.light.has_value();
        }
        stateRestored &= found;
    }
    check(stateRestored, "Stop restores every node transform, visibility and light parameter");
    // Reset history for a fair return to the same stopped scene warmup.
    taaPass.reset_history();
    ddgiVolume.request_history_reset();
    frames(144, 0);
    const auto finalStopped = capture("11_restored");
    const double restoreDifference = difference(stopped, finalStopped);
    check(restoreDifference < 0.025, "restored GPU view closely matches the initial stopped scene");
    check(allFinite, "all animation and feature captures contain finite RGB values");
    check((SDL_GetWindowFlags(_window) & SDL_WINDOW_HIDDEN) != 0, "window remains hidden after all rendering and captures");
    destroy_buffer(readback);
    json summary = {{"checks",checks},{"failures",failures},{"rendered_frames",renderedFrames},
        {"animation_frames",frameCount},{"animation_fps",24},{"animation_seconds",frameCount * dt},
        {"width",_drawExtent.width},{"height",_drawExtent.height},{"hidden",true},
        {"script_instances",16},{"lights",11},{"camera","fixed"},
        {"gi_display_rgb_difference",giDifference},{"shadow_display_rgb_difference",shadowDifference},
        {"restoration_display_rgb_difference",restoreDifference},{"captures",captures},
        {"feature_comparison_taa",false},{"contact_shadows",false},
        {"animation_history_used_gpu_frames",animationHistoryUsed},
        {"animation_history_misses",animationHistoryMisses},{"offline_capture",true},
        {"gpu_samples_per_output_frame",8},{"capture_phase_locked",true},
        {"note","GPU image checks are not a Vulkan validation-layer audit or a performance benchmark"}};
    std::ofstream(output / "report.json") << summary.dump(2);
    sceneScripts.set_scene(nullptr);
    fmt::println("Script showcase: {} checks, {} failures; {} GPU frames; {}", checks, failures, renderedFrames, output.string());
    return failures ? 1 : 0;
}
