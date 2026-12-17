// Hidden GPU/UI regression using the same editor frame as VulkanEngine::run.
#include "vk_engine.h"
#include "vk_images.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl2.h"
#include <SDL.h>
#include <stb_image_write.h>
#include <glm/gtc/packing.hpp>
#include <json.hpp>
#include <fstream>
#include <cmath>
#include <cstdlib>
#include <stdexcept>

int VulkanEngine::run_script_gallery_validation()
{
    namespace fs = std::filesystem;
    using namespace scripting;
    const char* customOutput = std::getenv("SCRIPT_GALLERY_VALIDATION_OUTPUT");
    const fs::path output = fs::absolute(customOutput ? fs::path(customOutput)
        : fs::path("../.runtime/gallery-editor-validation") / std::to_string(SDL_GetPerformanceCounter()));
    fs::create_directories(output);
    std::ofstream checksFile(output / "checks.txt");
    unsigned checks = 0, failures = 0, submitted = 0;
    auto check = [&](bool ok, const char* label) {
        ++checks;
        failures += !ok;
        checksFile << (ok ? "PASS " : "FAIL ") << label << '\n';
        checksFile.flush();
        if (!ok) fmt::println("FAIL gallery editor: {}", label);
    };
    auto require = [](const ScriptResult& result) {
        if (!result) throw std::runtime_error(result.error);
    };
    auto frame = [&](float dt = 1.f / 60.f) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) ImGui_ImplSDL2_ProcessEvent(&event);
        if (resize_requested) resize_swapchain();
        const int before = _frameNumber;
        draw_editor_frame(dt);
        VK_CHECK(vkDeviceWaitIdle(_device));
        check(_frameNumber == before + 1, "one normal editor frame submits exactly one GPU frame");
        ++submitted;
    };
    auto frames = [&](unsigned count, float dt = 0.f) {
        for (unsigned i = 0; i < count; ++i) frame(dt);
    };
    const auto settings = output / "gallery.pfb";
    open_script_gallery(false, settings);
    const auto scene = loadedScenes.at(activeSceneName);
    const auto source = std::dynamic_pointer_cast<LightNode>(scene->nodes.at("Orbit light 0"));
    const auto hero = scene->nodes.at("Gold kinetic sculpture");
    const auto heroInitial = hero->localTransform;
    const auto lightInitial = source->light;
    const auto lightTransformInitial = source->localTransform;
    const auto lightHandle = sceneScripts.host().handle_for(source);
    const auto attachment = sceneScripts.attachments(lightHandle).front().id;
    const auto materialCount = bindlessMaterialCount;
    const auto effects = backgroundEffects.size();
    check(sceneScripts.attachments().size() == 16, "interactive gallery has sixteen script attachments");
    check(!taaPass.offline_capture(), "interactive gallery uses normal realtime TAA pause semantics");
    check(sceneOutliner.get_selected_node() == source, "opening gallery selects the first scripted light");
    frames(8);
    auto transport = [&](const char* label) {
        auto* inspector = ImGui::FindWindowByName("Inspector");
        if (!inspector) throw std::runtime_error("editor Inspector was not rendered");
        const auto scope = ImHashStr("ScriptTransport", 0, inspector->ID);
        ImGui::ActivateItemByID(ImHashStr(label, 0, scope));
        frame();
    };
    auto editNumber = [&](const char* name, const char* value) {
        ImGuiWindow* content = nullptr;
        for (auto* window : GImGui->Windows) {
            if (window->ParentWindow && std::string(window->ParentWindow->Name) == "Inspector"
                && std::string(window->Name).find("##InspectorContent") != std::string::npos) content = window;
        }
        if (!content) throw std::runtime_error("Inspector content child was not rendered");
        ImGuiID scope = ImHashStr("ScriptAttachments", 0, content->ID);
        const int component = static_cast<int>(attachment);
        scope = ImHashData(&component, sizeof(component), scope);
        const auto id = ImHashStr(name, 0, scope);
        // Enter the real DragScalar widget's keyboard input path; this calls
        // edit_property -> SceneScripts::set_parameter just as Inspector input.
        ImGui::ActivateItemByID(id);
        GImGui->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
        frame(0);
        check(ImGui::TempInputIsActive(id), "Inspector numeric widget enters keyboard editing");
        ImGui::GetIO().AddInputCharactersUTF8(value);
        frame(0);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
        frame(0);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
        frame(0);
        check(std::abs(std::get<double>(sceneScripts.attachments(lightHandle).front().values.at(name))
            - std::stod(value)) < 0.00001, "Inspector commits the edited parameter value");
    };
    transport("Play");
    check(sceneScripts.mode() == SceneScripts::Mode::Playing, "Inspector Play starts scene scripts");
    const auto runningInstance = sceneScripts.attachments(lightHandle).front().instance;
    const auto movingBefore = hero->localTransform;
    frame();
    check(hero->localTransform != movingBefore, "normal editor frames advance Lua animation");
    require(sceneScripts.set_parameter(attachment, "speed", 0.0));
    require(sceneScripts.set_parameter(attachment, "pulse", 0.0));
    frames(48);

    // A separate color attachment receives the real renderer result and editor
    // draw data, so hidden verification also produces a reviewable UI image.
    auto capture = [&](const char* label, bool editor) {
        const size_t count = size_t(_swapchainExtent.width) * _swapchainExtent.height;
        auto image = create_image(VkExtent3D{_swapchainExtent.width,_swapchainExtent.height,1}, _swapchainImageFormat,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        auto readback = create_buffer(count * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_TO_CPU);
        immediate_submit([&](VkCommandBuffer cmd) {
            vkutil::transition_image(cmd, image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkutil::copy_image_to_image(cmd, _drawImage.image, image.image, _drawExtent, _swapchainExtent);
            if (editor) {
                vkutil::transition_image(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                draw_imgui(cmd, image.imageView);
                vkutil::transition_image(cmd, image.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            } else {
                vkutil::transition_image(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            }
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
            copy.imageExtent = {_swapchainExtent.width,_swapchainExtent.height,1};
            vkCmdCopyImageToBuffer(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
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
        const auto* bytes = static_cast<const unsigned char*>(readback.info.pMappedData);
        const bool bgra = _swapchainImageFormat == VK_FORMAT_B8G8R8A8_UNORM || _swapchainImageFormat == VK_FORMAT_B8G8R8A8_SRGB;
        std::vector<unsigned char> pixels(count * 3);
        for (size_t i = 0; i < count; ++i) {
            pixels[i*3] = bytes[i*4 + (bgra ? 2 : 0)];
            pixels[i*3+1] = bytes[i*4+1];
            pixels[i*3+2] = bytes[i*4 + (bgra ? 0 : 2)];
        }
        check(stbi_write_png((output / (std::string(label) + ".png")).string().c_str(),
            _swapchainExtent.width, _swapchainExtent.height, 3, pixels.data(), _swapchainExtent.width * 3) != 0,
            "actual GPU/editor screenshot written");
        destroy_buffer(readback);
        destroy_image(image);
        return pixels;
    };
    const auto before = capture("before-live-edit", false);
    editNumber("intensity", "80");
    check(std::abs(source->light.intensity - 80.f) < 0.001f, "live Inspector intensity reaches LightNode without stopping");
    check(sceneScripts.mode() == SceneScripts::Mode::Playing && sceneScripts.attachments(lightHandle).front().instance == runningInstance,
        "live parameter edit preserves the running Lua instance");
    frames(16);
    const auto after = capture("after-live-edit", false);
    capture("editor-live-parameters", true);
    double imageDifference = 0;
    for (size_t i = 0; i < before.size(); ++i) imageDifference += std::abs(int(before[i]) - int(after[i]));
    imageDifference /= before.size() * 255.0;
    check(imageDifference > 0.001, "live Inspector intensity visibly changes actual GPU output");
    bool uploaded = false;
    for (const auto& light : lightSystem.lights()) uploaded |= std::abs(light.colorIntensity.w - 80.f) < 0.001f;
    check(uploaded, "GPU light collection contains the live edited intensity");
    editNumber("radius", "3.5");
    check(std::abs(source->localTransform[3].x - 3.5f) < 0.001f, "live Inspector orbit radius changes the node position");
    frame(0);
    bool tlasMatches = false;
    for (const auto& instance : _lastRayTracingInstances) tlasMatches |= instance.transform == hero->worldTransform;
    check(tlasMatches, "editor animation world transforms reach TLAS");
    transport("Pause");
    const auto paused = hero->localTransform;
    frames(3, 1.f/60.f);
    check(sceneScripts.mode() == SceneScripts::Mode::Paused && hero->localTransform == paused, "Inspector Pause freezes animation");
    editNumber("intensity", "60");
    check(std::abs(source->light.intensity - 80.f) < 0.001f, "paused parameter edits wait until Resume to update the scene");
    transport("Resume");
    check(sceneScripts.mode() == SceneScripts::Mode::Playing && std::abs(source->light.intensity - 60.f) < 0.001f,
        "Inspector Resume applies parameter edits on the next update");
    transport("Stop");
    check(sceneScripts.mode() == SceneScripts::Mode::Stopped && hero->localTransform == heroInitial
        && source->localTransform == lightTransformInitial && source->light.intensity == lightInitial.intensity,
        "Inspector Stop restores the original gallery scene");
    check(std::get<double>(sceneScripts.attachments(lightHandle).front().values.at("intensity")) == 60.0,
        "Stop preserves explicitly edited script parameters");
    transport("Save scripts *");
    check(!sceneScripts.dirty(), "Inspector Save scripts persists edited values");
    SceneScripts reopened;
    reopened.set_scene(scene.get(), settings);
    const auto restoredHandle = reopened.host().handle_for(source);
    const auto saved = reopened.attachments(restoredHandle);
    check(saved.size() == 1 && std::get<double>(saved[0].values.at("intensity")) == 60.0
        && std::get<double>(saved[0].values.at("radius")) == 3.5, "fresh controller loads saved live parameters by stable node ID");
    reopened.set_scene(nullptr);
    const auto alternate = (output / "alternate.pfb").generic_string();
    auto empty = std::make_shared<LoadedScene>();
    empty->creator = this;
    empty->materialDataBuffer = {};
    loadedScenes[alternate] = empty;
    set_active_scene(alternate);
    open_script_gallery(false, settings);
    check(loadedScenes.at(activeSceneName) == scene && bindlessMaterialCount == materialCount && backgroundEffects.size() == effects,
        "reopening gallery reuses scene, bindless materials and background pipeline");
    const auto returned = sceneScripts.attachments(sceneScripts.host().handle_for(source));
    check(returned.size() == 1 && std::get<double>(returned[0].values.at("intensity")) == 60.0,
        "switching away and back retains live edited parameters");
    // Rebuild new node objects from the same saved sidecar, as a new editor
    // launch would, rather than relying only on the current controller cache.
    const auto freshSettings = output / "reopened" / "gallery.pfb";
    fs::create_directories(freshSettings.parent_path());
    const auto diskConfiguration = load_script_config(script_config_path(settings));
    if (!diskConfiguration) throw std::runtime_error(diskConfiguration.error);
    require(save_script_config(script_config_path(freshSettings), diskConfiguration.attachments));
    open_script_gallery(true, freshSettings);
    const auto freshScene = loadedScenes.at(activeSceneName);
    const auto freshSource = std::dynamic_pointer_cast<LightNode>(freshScene->nodes.at("Orbit light 0"));
    check(freshScene != scene && sceneScripts.mode() == SceneScripts::Mode::Playing
        && sceneScripts.attachments().size() == 16 && std::abs(freshSource->light.intensity - 60.f) < 0.001f,
        "opening a fresh gallery automatically plays with saved live parameters");
    frame();
    check((SDL_GetWindowFlags(_window) & SDL_WINDOW_HIDDEN) != 0, "editor validation remains hidden throughout");
    std::ofstream(output / "report.json") << nlohmann::json({{"checks",checks},{"failures",failures},
        {"submitted_editor_frames",submitted},{"gpu_frames_per_editor_frame",1},{"offline_capture",taaPass.offline_capture()},
        {"ui_numeric_input_tested",true},{"image_difference",imageDifference},
        {"captures",{"before-live-edit.png","after-live-edit.png","editor-live-parameters.png"}}}).dump(2);
    fmt::println("Gallery editor validation: {} checks, {} failures; {}", checks, failures, output.string());
    sceneScripts.set_scene(nullptr);
    return failures ? 1 : 0;
}
