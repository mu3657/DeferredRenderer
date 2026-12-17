// Shared scene setup for the normal editor and opt-in offline exporter.
#include "vk_engine.h"
#include "vk_pipelines.h"
#include <glm/gtx/quaternion.hpp>
#include <algorithm>
#include <stdexcept>

void VulkanEngine::open_script_gallery(bool startPlaying, const std::filesystem::path& settingsScene)
{
    namespace fs = std::filesystem;
    using namespace scripting;
    const auto path = fs::absolute(settingsScene.empty()
        ? fs::path("../.runtime/gallery-editor/gallery.pfb") : settingsScene).lexically_normal();
    fs::create_directories(path.parent_path());
    const auto sceneName = path.generic_string();
    auto require = [](const ScriptResult& result) {
        if (!result) throw std::runtime_error(result.error);
    };
    if (!loadedScenes.contains(sceneName)) {
        auto gallery = std::make_shared<LoadedScene>();
        gallery->creator = this;
        gallery->materialDataBuffer = {};
        auto material = [&](const char* name, glm::vec3 color, float metallic, float roughness,
                            float alpha = 1.f, glm::vec3 emission = glm::vec3(0)) {
            GLTFMetallic_Roughness::MaterialResources resources{};
            resources.colorImage = resources.metalRoughImage = resources.occlusionImage = _whiteImage;
            resources.normalImage = _defaultNormalImage;
            resources.emissiveImage = _whiteImage;
            resources.colorSampler = resources.metalRoughSampler = resources.normalSampler =
                resources.occlusionSampler = resources.emissiveSampler = _defaultSamplerLinear;
            resources.data.colorFactors = glm::vec4(color, alpha);
            resources.data.metal_rough_factors = {metallic, roughness, 1.f, 1.f};
            resources.data.emissive_factors = glm::vec4(emission, 0.5f);
            resources.data.materialFlags = MaterialFlagDoubleSided;
            auto result = std::make_shared<Material>();
            result->data = metalRoughMaterial.write_material(_device,
                alpha < 1.f ? MaterialSurface::Transparent : MaterialSurface::Opaque,
                resources, globalDescriptorAllocator);
            gallery->materials[name] = result;
            return result;
        };
        const auto stone = material("Warm limestone", {0.58f,0.53f,0.44f}, 0.f, 0.82f);
        const auto tileA = material("Slate A", {0.13f,0.17f,0.21f}, 0.15f, 0.3f);
        const auto tileB = material("Slate B", {0.22f,0.27f,0.31f}, 0.15f, 0.38f);
        const auto dark = material("Obsidian plinth", {0.055f,0.065f,0.08f}, 0.4f, 0.25f);
        const auto gold = material("Brushed gold", {0.95f,0.63f,0.21f}, 0.92f, 0.23f);
        const auto silver = material("Polished silver", {0.76f,0.82f,0.9f}, 0.96f, 0.12f);
        const auto ceramic = material("Porcelain", {0.8f,0.83f,0.78f}, 0.f, 0.26f);
        const auto red = material("Terracotta", {0.55f,0.08f,0.045f}, 0.f, 0.72f);
        const auto teal = material("Jade", {0.035f,0.38f,0.32f}, 0.3f, 0.2f);
        const auto glass = material("Tinted transparent shell", {0.12f,0.7f,0.85f}, 0.1f, 0.15f, 0.23f);
        const auto amber = material("Amber beacon", {1.f,0.4f,0.08f}, 0.f, 0.3f, 1.f, {4,1.2f,0.15f});
        const auto cyan = material("Cyan beacon", {0.08f,0.65f,1.f}, 0.f, 0.3f, 1.f, {0.12f,2.5f,4.f});

        // Clones share immutable primitive buffers owned by AssetManager. Only
        // surface material bindings differ; never modify the cached primitives.
        auto mesh = [&](const std::string& name, PrimitiveShape shape, glm::vec3 position,
                        glm::vec3 scale, const std::shared_ptr<Material>& mat, float yaw = 0.f) {
            const std::string key = std::to_string(int(shape)) + "/" + std::to_string(mat->data.materialID);
            auto& geometry = gallery->meshes[key];
            if (!geometry) {
                geometry = std::make_shared<MeshAsset>(*assetManager.get_primitive(shape));
                geometry->name = "Gallery " + key;
                for (auto& surface : geometry->surfaces) surface.material = mat;
            }
            auto node = std::make_shared<MeshNode>();
            node->name = name;
            node->persistentID = "showcase/" + name;
            node->mesh = geometry;
            node->localTransform = glm::translate(glm::mat4(1), position)
                * glm::rotate(glm::mat4(1), yaw, glm::vec3(0,1,0)) * glm::scale(glm::mat4(1), scale);
            gallery->nodes[name] = node;
            gallery->topNodes.push_back(node);
            return node;
        };
        mesh("Foundation", PrimitiveShape::Cube, {0,-0.25f,0}, {10.5f,0.5f,8.5f}, dark);
        for (int z = 0; z < 6; ++z) for (int x = 0; x < 8; ++x) {
            mesh(fmt::format("Slate {} {}", x, z), PrimitiveShape::Cube,
                {-4.375f + x * 1.25f, 0.015f, -3.125f + z * 1.25f}, {1.23f,0.03f,1.23f},
                (x + z) % 2 ? tileA : tileB);
        }
        mesh("Back wall", PrimitiveShape::Cube, {0,2,-4}, {10,4,0.25f}, stone);
        mesh("Left wall", PrimitiveShape::Cube, {-5,2,0}, {0.25f,4,8}, stone);
        for (int i = 0; i < 7; ++i) {
            mesh(fmt::format("Wall pilaster {}", i), PrimitiveShape::Cube,
                {-4.35f + i * 1.45f, 2,-3.79f}, {0.12f,4,0.12f}, dark);
        }
        mesh("Back frieze", PrimitiveShape::Cube, {0,3.65f,-3.7f}, {9.6f,0.08f,0.3f}, gold);
        mesh("Hero pedestal", PrimitiveShape::Cube, {0,0.38f,-0.55f}, {2.3f,0.7f,2.3f}, dark);
        auto hero = mesh("Gold kinetic sculpture", PrimitiveShape::Cube, {0,1.9f,-0.55f}, {1.35f,1.35f,1.35f}, gold, 0.35f);
        hero->localTransform = hero->localTransform * glm::rotate(glm::mat4(1), 0.5f, glm::vec3(1,0,1));
        mesh("Sculpture satellite", PrimitiveShape::Sphere, {0,3.1f,-0.55f}, {0.48f,0.48f,0.48f}, silver);
        const std::array<std::shared_ptr<Material>,5> finishes{red, ceramic, gold, silver, teal};
        for (int i = 0; i < 5; ++i) {
            const float x = -3.3f + i * 1.65f;
            mesh(fmt::format("Material plinth {}", i), PrimitiveShape::Cube, {x,0.24f,2.1f}, {1.1f,0.42f,1.1f}, dark);
            mesh(fmt::format("Material sphere {}", i), PrimitiveShape::Sphere, {x,0.98f,2.1f}, {0.95f,0.95f,0.95f}, finishes[i]);
        }
        mesh("Glass display", PrimitiveShape::Sphere, {3.35f,1.05f,-1.3f}, {1.65f,1.65f,1.65f}, glass);
        mesh("Glass core", PrimitiveShape::Cube, {3.35f,1.05f,-1.3f}, {0.6f,0.6f,0.6f}, ceramic, 0.6f);
        mesh("Glass plinth", PrimitiveShape::Cube, {3.35f,0.24f,-1.3f}, {1.5f,0.42f,1.5f}, dark);
        std::vector<std::shared_ptr<Node>> sculptures{hero, gallery->nodes.at("Sculpture satellite"), gallery->nodes.at("Glass core")};
        std::vector<std::shared_ptr<Node>> occluders;
        for (int i = 0; i < 3; ++i) {
            occluders.push_back(mesh(fmt::format("Moving baffle {}", i), PrimitiveShape::Cube,
                {-2.8f + i * 1.05f,1.4f,-2.35f}, {0.18f,2.7f,0.65f}, i % 2 ? gold : dark));
        }
        auto light = [&](const std::string& name, glm::vec3 position, glm::vec3 color,
                         float power, float range, bool shadows) {
            auto node = std::make_shared<LightNode>();
            node->name = name;
            node->persistentID = "showcase/" + name;
            node->localTransform = glm::translate(glm::mat4(1), position);
            node->light.type = LightType::Point;
            node->light.color = color;
            node->light.intensity = power;
            node->light.range = range;
            node->light.castsShadow = shadows;
            gallery->nodes[name] = node;
            gallery->topNodes.push_back(node);
            gallery->lightNodes.push_back(node);
            return node;
        };
        auto sun = light("Gallery skylight", {0,5,0}, {1.f,0.9f,0.76f}, 1.4f, 0, true);
        sun->light.type = LightType::Directional;
        sun->localTransform *= glm::toMat4(glm::rotation(glm::vec3(0,0,-1), glm::normalize(glm::vec3(-0.4f,-1,-0.3f))));
        std::vector<std::shared_ptr<LightNode>> orbitLights;
        for (int i = 0; i < 10; ++i) {
            orbitLights.push_back(light(fmt::format("Orbit light {}", i), {0,2.5f,0},
                i % 2 ? glm::vec3(0.1f,0.55f,1.f) : glm::vec3(1.f,0.48f,0.12f), i < 2 ? 28.f : 4.f, i < 2 ? 8.f : 3.8f, i < 2));
            mesh(fmt::format("Light marker {}", i), PrimitiveShape::Sphere, {0,2.5f,0},
                glm::vec3(i < 2 ? 0.14f : 0.08f), i % 2 ? cyan : amber);
        }
        loadedScenes[sceneName] = gallery;
        set_active_scene(sceneName);
        // Defaults are installed only on first use. Existing sidecars, including
        // malformed ones with diagnostics, must never be silently overwritten.
        if (!fs::exists(sceneScripts.config_path())) {
            auto attach = [&](const std::shared_ptr<Node>& node, const char* source, const PropertyOverrides& values) {
                const auto created = sceneScripts.attach(sceneScripts.host().handle_for(node), fs::path(SCRIPTING_EXAMPLES_DIR) / source);
                if (!created) throw std::runtime_error(created.error);
                for (const auto& [name, value] : values) require(sceneScripts.set_parameter(created.id, name, value));
            };
            for (size_t i = 0; i < sculptures.size(); ++i) {
                attach(sculptures[i], "gallery_sculpture.lua", {{"spin_degrees", i == 1 ? -30.0 : 30.0},
                    {"phase_degrees", double(i) * 90.0}, {"amplitude", i == 2 ? 0.0 : 0.16}});
            }
            for (size_t i = 0; i < occluders.size(); ++i) {
                attach(occluders[i], "gallery_occluder.lua", {{"phase_degrees", double(i) * 60.0}, {"travel", 0.25}});
            }
            for (size_t i = 0; i < orbitLights.size(); ++i) {
                const bool cool = i % 2 != 0;
                attach(orbitLights[i], "gallery_orbit_light.lua", {
                    {"center", glm::vec3(0, i < 2 ? 2.8f : 1.6f, -0.5f)},
                    {"radius", i < 2 ? 2.5 : 4.1}, {"speed", i < 2 ? 0.5235987756 : -0.2617993878},
                    {"phase_degrees", i < 2 ? double(i) * 180.0 : double(i - 2) * 45.0},
                    {"intensity", i < 2 ? 28.0 : 4.0}, {"range", i < 2 ? 8.0 : 3.8},
                    {"color_a", cool ? glm::vec3(0.06f,0.25f,1) : glm::vec3(1,0.25f,0.035f)},
                    {"color_b", cool ? glm::vec3(0.05f,0.9f,0.8f) : glm::vec3(1,0.72f,0.25f)},
                    {"marker_name", fmt::format("Light marker {}", i)}});
            }
            require(sceneScripts.save());
        }
    } else {
        set_active_scene(sceneName);
    }
    mainCamera.position = {5.8f,4.4f,7.9f};
    const auto direction = glm::normalize(glm::vec3(0,1.25f,-0.3f) - mainCamera.position);
    mainCamera.pitch = std::asin(direction.y);
    mainCamera.yaw = std::atan2(direction.x, -direction.z);
    mainCamera.mark_cut();
    // Cache a dedicated effect; do not overwrite the editor's diagnostic grid.
    auto effect = std::find_if(backgroundEffects.begin(), backgroundEffects.end(),
        [](const ComputeEffect& item) { return std::string(item.name) == "Gallery gradient"; });
    if (effect == backgroundEffects.end()) {
        VkShaderModule shader{};
        const auto path = (fs::path(SCRIPTING_SHOWCASE_SHADER_DIR) / "gradient_color.comp.spv").string();
        if (!vkutil::load_shader_module(path.c_str(), _device, &shader))
            throw std::runtime_error("build the Shaders target before opening the gallery");
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.layout = _gradientPipelineLayout;
        info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = shader;
        info.stage.pName = "main";
        ComputeEffect gradient{};
        gradient.name = "Gallery gradient";
        const auto result = vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &info, nullptr, &gradient.pipeline);
        vkDestroyShaderModule(_device, shader, nullptr);
        VK_CHECK(result);
        const auto device = _device;
        const auto pipeline = gradient.pipeline;
        _mainDeletionQueue.push_function([device, pipeline] { vkDestroyPipeline(device, pipeline, nullptr); });
        gradient.data.data1 = {0.015f,0.023f,0.038f,1.f};
        gradient.data.data2 = {0.004f,0.007f,0.012f,1.f};
        backgroundEffects.push_back(gradient);
        effect = std::prev(backgroundEffects.end());
    }
    currentBackgroundEffect = static_cast<int>(effect - backgroundEffects.begin());
    lightSystem.set_fallback_directional_enabled(false);
    contactShadowPass.set_enabled(false);
    ddgiProbeDebugPass.set_enabled(false);
    ddgiProbeBlendPass.set_lighting_enabled(true);
    ddgiTiming.automaticBudget = false;
    ddgiVolume.set_probes_updated_per_frame(256);
    ddgiVolume.set_origin({-4.7f,0.25f,-3.65f});
    ddgiVolume.set_probe_spacing({0.625f,0.5f,0.5f});
    ddgiVolume.set_surface_biases(0.06f,0.03f);
    ddgiVolume.set_min_frontface_distance(0.1f);
    environmentLighting.intensity = 0.12f;
    environmentLighting.ddgiLightingEnabled = false;
    taaPass.set_enabled(true);
    taaPass.set_offline_capture(false);
    shadowPass._sunAngularRadiusDegrees = 1.5f;
    // The gallery fits in ~15 m. Spend cascade resolution on the exhibit,
    // and give its deliberately broad sun enough samples for soft edges.
    shadowPass._maxDistance = 20.f;
    shadowPass._pcssBlockerSamples = 32;
    shadowPass._pcssFilterSamples = 64;
    shadowPass._punctualNormalBias = 0.005f;
    const auto selected = loadedScenes.at(sceneName)->nodes.at("Orbit light 0");
    for (size_t i = 0; i < sceneOutliner.entries.size(); ++i) {
        if (sceneOutliner.entries[i].node.lock() == selected) sceneOutliner.selected_index = static_cast<int>(i);
    }
    if (startPlaying) require(sceneScripts.play());
}
