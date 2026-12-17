#include "Renderpasses/shadow_pass.h"

#include "vk_engine.h"
#include "vk_images.h"
#include "vk_initializers.h"
#include "vk_pipelines.h"

#include "imgui.h"
#include <Tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/norm.hpp>
#include <vector>

namespace {
glm::vec3 safe_normalize(glm::vec3 value, glm::vec3 fallback)
{
    if (glm::length2(value) < 0.000001f) {
        return fallback;
    }

    return glm::normalize(value);
}

std::array<glm::vec3, 8> make_camera_frustum_corners(
    const GPUSceneData& cameraSceneData,
    float nearDistance,
    float farDistance)
{
    const glm::mat4 invView = glm::inverse(cameraSceneData.view);
    const glm::vec3 cameraPosition = glm::vec3(invView[3]);
    const glm::vec3 cameraRight = safe_normalize(glm::vec3(invView[0]), glm::vec3(1.f, 0.f, 0.f));
    const glm::vec3 cameraUp = safe_normalize(glm::vec3(invView[1]), glm::vec3(0.f, 1.f, 0.f));
    const glm::vec3 cameraForward = safe_normalize(-glm::vec3(invView[2]), glm::vec3(0.f, 0.f, -1.f));

    const float tanHalfFovY = 1.f / std::abs(cameraSceneData.proj[1][1]);
    const float aspect = std::abs(cameraSceneData.proj[1][1] / cameraSceneData.proj[0][0]);

    auto make_corners_at_distance = [&](float distance, std::array<glm::vec3, 8>& corners, size_t baseIndex) {
        const float halfHeight = distance * tanHalfFovY;
        const float halfWidth = halfHeight * aspect;
        const glm::vec3 center = cameraPosition + cameraForward * distance;
        corners[baseIndex + 0] = center + cameraRight * halfWidth + cameraUp * halfHeight;
        corners[baseIndex + 1] = center - cameraRight * halfWidth + cameraUp * halfHeight;
        corners[baseIndex + 2] = center + cameraRight * halfWidth - cameraUp * halfHeight;
        corners[baseIndex + 3] = center - cameraRight * halfWidth - cameraUp * halfHeight;
    };

    std::array<glm::vec3, 8> corners{};
    make_corners_at_distance(nearDistance, corners, 0);
    make_corners_at_distance(farDistance, corners, 4);
    return corners;
}

GPUSceneData make_shadow_scene_data(
    const GPUSceneData& cameraSceneData,
    const GPULight& directionalLight,
    VkExtent2D shadowExtent,
    float cascadeNearDistance,
    float cascadeFarDistance,
    float depthPadding,
    float& outTexelWorldSize,
    float& outDepthRange)
{
    cascadeNearDistance = std::max(cascadeNearDistance, 0.01f);
    cascadeFarDistance = std::max(cascadeFarDistance, cascadeNearDistance + 1.f);
    depthPadding = std::max(depthPadding, 1.f);

    const std::array<glm::vec3, 8> frustumCorners =
        make_camera_frustum_corners(cameraSceneData, cascadeNearDistance, cascadeFarDistance);

    glm::vec3 frustumCenter{0.f};
    for (const glm::vec3& corner : frustumCorners) {
        frustumCenter += corner;
    }
    frustumCenter /= static_cast<float>(frustumCorners.size());

    float frustumRadius = 0.f;
    for (const glm::vec3& corner : frustumCorners) {
        frustumRadius = std::max(frustumRadius, glm::length(corner - frustumCenter));
    }

    const glm::vec3 lightDir = safe_normalize(
        glm::vec3(directionalLight.directionType),
        glm::vec3(0.f, -1.f, 0.f));

    const glm::vec3 eye = frustumCenter - lightDir * (frustumRadius + depthPadding);
    const glm::vec3 up = std::abs(glm::dot(lightDir, glm::vec3(0.f, 1.f, 0.f))) > 0.95f
        ? glm::vec3(0.f, 0.f, 1.f)
        : glm::vec3(0.f, 1.f, 0.f);

    glm::mat4 view = glm::lookAt(eye, frustumCenter, up);

    glm::vec3 minBounds{std::numeric_limits<float>::max()};
    glm::vec3 maxBounds{-std::numeric_limits<float>::max()};
    for (const glm::vec3& corner : frustumCorners) {
        const glm::vec3 lightSpaceCorner = glm::vec3(view * glm::vec4(corner, 1.f));
        minBounds = glm::min(minBounds, lightSpaceCorner);
        maxBounds = glm::max(maxBounds, lightSpaceCorner);
    }

    // A fixed bounding sphere keeps the projection scale steady as the camera
    // rotates. Snap relative to the world origin: snapping a camera-centred
    // light view around (0, 0) does not stabilize its world-space texel grid.
    const float halfExtent = std::ceil(frustumRadius * 16.f) / 16.f +
        2.f * frustumRadius / static_cast<float>(shadowExtent.width);
    glm::vec2 lightSpaceCenter = glm::vec2(view * glm::vec4(frustumCenter, 1.f));

    const float shadowTexelSize = (halfExtent * 2.f) / static_cast<float>(shadowExtent.width);
    outTexelWorldSize = shadowTexelSize;
    if (shadowTexelSize > 0.f) {
        const glm::vec2 worldOriginInLightSpace =
            glm::vec2(view * glm::vec4(0.f, 0.f, 0.f, 1.f));
        lightSpaceCenter = worldOriginInLightSpace +
            glm::round((lightSpaceCenter - worldOriginInLightSpace) / shadowTexelSize) * shadowTexelSize;
    }

    const float left = lightSpaceCenter.x - halfExtent;
    const float right = lightSpaceCenter.x + halfExtent;
    const float bottom = lightSpaceCenter.y - halfExtent;
    const float top = lightSpaceCenter.y + halfExtent;

    const float nearDistance = std::max(0.01f, -maxBounds.z - depthPadding);
    const float farDistance = std::max(nearDistance + 1.f, -minBounds.z + depthPadding);
    outDepthRange = farDistance - nearDistance;

    // This renderer uses reverse-Z depth: clear depth to 0 and compare GREATER_OR_EQUAL.
    glm::mat4 proj = glm::ortho(left, right, bottom, top, farDistance, nearDistance);
    proj[1][1] *= -1.f;

    GPUSceneData shadowSceneData = cameraSceneData;
    shadowSceneData.view = view;
    shadowSceneData.proj = proj;
    shadowSceneData.viewproj = proj * view;
    return shadowSceneData;
}

std::array<float, SHADOW_CASCADE_COUNT> make_cascade_splits(
    float nearDistance,
    float farDistance,
    float splitLambda)
{
    nearDistance = std::max(nearDistance, 0.01f);
    farDistance = std::max(farDistance, nearDistance + 1.f);
    splitLambda = std::clamp(splitLambda, 0.f, 1.f);

    std::array<float, SHADOW_CASCADE_COUNT> splits{};
    for (uint32_t i = 0; i < SHADOW_CASCADE_COUNT; i++) {
        const float p = static_cast<float>(i + 1) / static_cast<float>(SHADOW_CASCADE_COUNT);
        const float logSplit = nearDistance * std::pow(farDistance / nearDistance, p);
        const float uniformSplit = nearDistance + (farDistance - nearDistance) * p;
        splits[i] = glm::mix(uniformSplit, logSplit, splitLambda);
    }

    splits[SHADOW_CASCADE_COUNT - 1] = farDistance;
    return splits;
}

std::array<float, SHADOW_CASCADE_COUNT> make_cascade_blend_widths(
    float nearDistance,
    const std::array<float, SHADOW_CASCADE_COUNT>& splits,
    float blendRatio)
{
    blendRatio = std::clamp(blendRatio, 0.f, 0.25f);

    std::array<float, SHADOW_CASCADE_COUNT> blendWidths{};
    float cascadeNear = nearDistance;
    for (uint32_t cascadeIndex = 0; cascadeIndex + 1 < SHADOW_CASCADE_COUNT; cascadeIndex++) {
        const float currentRange = splits[cascadeIndex] - cascadeNear;
        const float nextRange = splits[cascadeIndex + 1] - splits[cascadeIndex];
        blendWidths[cascadeIndex] = std::max(0.f, std::min(currentRange, nextRange) * blendRatio);
        cascadeNear = splits[cascadeIndex];
    }

    return blendWidths;
}

VkRect2D cascade_atlas_rect(VkExtent2D atlasExtent, uint32_t cascadeIndex)
{
    const uint32_t cascadeWidth = atlasExtent.width / 2;
    const uint32_t cascadeHeight = atlasExtent.height / 2;
    return VkRect2D{
        VkOffset2D{
            static_cast<int32_t>((cascadeIndex % 2) * cascadeWidth),
            static_cast<int32_t>((cascadeIndex / 2) * cascadeHeight),
        },
        VkExtent2D{cascadeWidth, cascadeHeight},
    };
}

VkRect2D punctual_atlas_rect(
    VkExtent2D atlasExtent,
    uint32_t tileResolution,
    uint32_t tileIndex)
{
    const uint32_t tilesPerRow = atlasExtent.width / tileResolution;
    return VkRect2D{
        VkOffset2D{
            static_cast<int32_t>((tileIndex % tilesPerRow) * tileResolution),
            static_cast<int32_t>((tileIndex / tilesPerRow) * tileResolution),
        },
        VkExtent2D{tileResolution, tileResolution},
    };
}

glm::vec3 point_shadow_face_direction(uint32_t faceIndex)
{
    static const std::array<glm::vec3, MAX_PUNCTUAL_SHADOW_FACES> directions{
        glm::vec3(1.f, 0.f, 0.f),
        glm::vec3(-1.f, 0.f, 0.f),
        glm::vec3(0.f, 1.f, 0.f),
        glm::vec3(0.f, -1.f, 0.f),
        glm::vec3(0.f, 0.f, 1.f),
        glm::vec3(0.f, 0.f, -1.f),
    };
    return directions[std::min(faceIndex, MAX_PUNCTUAL_SHADOW_FACES - 1)];
}

glm::vec3 point_shadow_face_up(uint32_t faceIndex)
{
    static const std::array<glm::vec3, MAX_PUNCTUAL_SHADOW_FACES> upVectors{
        glm::vec3(0.f, -1.f, 0.f),
        glm::vec3(0.f, -1.f, 0.f),
        glm::vec3(0.f, 0.f, 1.f),
        glm::vec3(0.f, 0.f, -1.f),
        glm::vec3(0.f, -1.f, 0.f),
        glm::vec3(0.f, -1.f, 0.f),
    };
    return upVectors[std::min(faceIndex, MAX_PUNCTUAL_SHADOW_FACES - 1)];
}

GPUSceneData make_punctual_shadow_scene_data(
    const GPUSceneData& cameraSceneData,
    const GPULight& light,
    uint32_t faceIndex)
{
    const glm::vec3 position = glm::vec3(light.positionRange);
    const float range = std::max(light.positionRange.w, 0.05f);
    const float nearDistance = std::clamp(range * 0.01f, 0.02f, 0.1f);
    const float farDistance = std::max(range, nearDistance + 0.01f);
    const bool pointLight =
        static_cast<int>(light.directionType.w) == static_cast<int>(LightType::Point);

    glm::vec3 direction{};
    glm::vec3 up{};
    float fieldOfView = glm::radians(90.f);
    if (pointLight) {
        direction = point_shadow_face_direction(faceIndex);
        up = point_shadow_face_up(faceIndex);
    } else {
        direction = safe_normalize(glm::vec3(light.directionType), glm::vec3(0.f, -1.f, 0.f));
        up = std::abs(glm::dot(direction, glm::vec3(0.f, 1.f, 0.f))) > 0.95f
            ? glm::vec3(0.f, 0.f, 1.f)
            : glm::vec3(0.f, 1.f, 0.f);
        const float outerCosine = std::clamp(light.params.y, -0.999f, 0.999f);
        fieldOfView = std::clamp(2.f * std::acos(outerCosine), glm::radians(1.f), glm::radians(179.f));
    }

    glm::mat4 view = glm::lookAt(position, position + direction, up);
    // Reverse-Z is produced by swapping the perspective near/far arguments.
    glm::mat4 projection = glm::perspective(fieldOfView, 1.f, farDistance, nearDistance);
    projection[1][1] *= -1.f;

    GPUSceneData result = cameraSceneData;
    result.view = view;
    result.proj = projection;
    result.viewproj = projection * view;
    return result;
}
}


void ShadowPass::init(const RenderPassInitContext& ctx)
{
    _engine = &ctx.engine;
    _frames.resize(FRAME_OVERLAP);

    VkPhysicalDeviceProperties deviceProperties{};
    vkGetPhysicalDeviceProperties(_engine->_chosenGPU, &deviceProperties);
    const size_t uniformAlignment = std::max<size_t>(
        deviceProperties.limits.minUniformBufferOffsetAlignment,
        1);
    _punctualSceneStride =
        (sizeof(GPUSceneData) + uniformAlignment - 1) & ~(uniformAlignment - 1);


    VkExtent3D shadowExtent = { _shadowExtent.width, _shadowExtent.height, 1 };
    _shadowDepthImage = _engine->create_image(
        shadowExtent,
        VK_FORMAT_D32_SFLOAT,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        false);

    VkExtent3D punctualShadowExtent = {
        _punctualShadowExtent.width,
        _punctualShadowExtent.height,
        1,
    };
    _punctualShadowDepthImage = _engine->create_image(
        punctualShadowExtent,
        VK_FORMAT_D32_SFLOAT,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        false);

    VkSamplerCreateInfo sampl = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};

    // PCF comparisons are performed manually in the lighting shaders. Filtering
    // depth before the comparison blends blocker and background depths and causes
    // light seams around contact edges.
    sampl.magFilter = VK_FILTER_NEAREST;
    sampl.minFilter = VK_FILTER_NEAREST;
    sampl.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sampl.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sampl.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sampl.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    VK_CHECK(vkCreateSampler(_engine->_device, &sampl, nullptr, &_shadowSampler));

    // Linear filtering of the depth *comparison* gives each PCSS tap a
    // stable four-texel reconstruction, without averaging raw depth values.
    VkSamplerCreateInfo compareSampler = sampl;
    compareSampler.magFilter = VK_FILTER_LINEAR;
    compareSampler.minFilter = VK_FILTER_LINEAR;
    compareSampler.compareEnable = VK_TRUE;
    compareSampler.compareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    VK_CHECK(vkCreateSampler(_engine->_device, &compareSampler, nullptr, &_shadowCompareSampler));


    VkDescriptorSetLayout layouts[] = {
        _engine->_gpuSceneDataDescriptorLayout,
        _engine->_bindlessDescriptorLayout, // 第一版 opaque 可不用，但为了以后 masked 保持一致
    };

    VkPushConstantRange matrixRange{};
    matrixRange.offset = 0;
    matrixRange.size = sizeof(GPUDrawPushConstants);
    matrixRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    VkPipelineLayoutCreateInfo layoutCreateInfo = vkinit::pipeline_layout_create_info();
    layoutCreateInfo.setLayoutCount = 2;
    layoutCreateInfo.pSetLayouts = layouts;
    layoutCreateInfo.pPushConstantRanges = &matrixRange;
    layoutCreateInfo.pushConstantRangeCount = 1;


    VkPipelineLayout layout =
        _engine->pipelineRegistry.create_pipeline_layout(layoutCreateInfo);


    VkShaderModule meshVertexShader = VK_NULL_HANDLE;
    if (!vkutil::load_shader_module("../cmake-build-debug/shaders/shadow.vert.spv", _engine->_device, &meshVertexShader)
        && !vkutil::load_shader_module("../cmake-build-debug-mingw/shaders/shadow.vert.spv", _engine->_device, &meshVertexShader)) {
        fmt::println("Error when building the shadow vertex shader module");
        return;
    }
    VkShaderModule maskedFragmentShader = VK_NULL_HANDLE;
    if (!vkutil::load_shader_module(
            "../cmake-build-debug/shaders/shadow_masked.frag.spv",
            _engine->_device,
            &maskedFragmentShader)
        && !vkutil::load_shader_module(
            "../cmake-build-debug-mingw/shaders/shadow_masked.frag.spv",
            _engine->_device,
            &maskedFragmentShader)) {
        vkDestroyShaderModule(_engine->_device, meshVertexShader, nullptr);
        throw std::runtime_error("Failed to load shadow_masked.frag.spv");
    }
    //  TODO： 修改piplinebuilder 支持无frag build
    PipelineBuilder pipelineBuilder;
    pipelineBuilder.set_shaders(meshVertexShader, VK_NULL_HANDLE);
    pipelineBuilder.set_input_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    pipelineBuilder.set_polygon_mode(VK_POLYGON_MODE_FILL);
    pipelineBuilder.set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE);
    pipelineBuilder.enable_depth_bias();
    pipelineBuilder.set_multisampling_none();
    pipelineBuilder.disable_blending();
    pipelineBuilder.enable_depthtest(true, VK_COMPARE_OP_GREATER_OR_EQUAL);
    pipelineBuilder.set_depth_format(_shadowDepthImage.imageFormat);
    pipelineBuilder._pipelineLayout = layout;

    _opaquePipeline = _engine->pipelineRegistry.create_material_pipeline(
        PipelineKey{
            RenderPassType::ShadowDepth,
            PipelineVariant::ShadowDepth_Opaque,
            ShadingModel::MetallicRoughness,
            MaterialSurface::Opaque,
        },
        pipelineBuilder);

    PipelineBuilder maskedPipelineBuilder = pipelineBuilder;
    maskedPipelineBuilder.set_shaders(meshVertexShader, maskedFragmentShader);
    _maskedPipeline = _engine->pipelineRegistry.create_material_pipeline(
        PipelineKey{
            RenderPassType::ShadowDepth,
            PipelineVariant::ShadowDepth_AlphaCutout,
            ShadingModel::MetallicRoughness,
            MaterialSurface::Masked,
        },
        maskedPipelineBuilder);

    vkDestroyShaderModule(_engine->_device, meshVertexShader, nullptr);
    vkDestroyShaderModule(_engine->_device, maskedFragmentShader, nullptr);




    for (uint32_t i = 0; i < FRAME_OVERLAP; i++) {
        for (uint32_t cascadeIndex = 0; cascadeIndex < SHADOW_CASCADE_COUNT; cascadeIndex++) {
            _frames[i].sceneBuffers[cascadeIndex] = _engine->create_buffer(
                sizeof(GPUSceneData),
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VMA_MEMORY_USAGE_CPU_TO_GPU);

            _frames[i].sceneDescriptors[cascadeIndex] =
                ctx.descriptors.allocate_frame(DescriptorLayoutID::FrameScene, i);

            ctx.descriptors.write_buffer(
                _frames[i].sceneDescriptors[cascadeIndex],
                0,
                _frames[i].sceneBuffers[cascadeIndex].buffer,
                sizeof(GPUSceneData),
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);

            ctx.descriptors.write_buffer(
                _frames[i].sceneDescriptors[cascadeIndex],
                1,
                _engine->_frames[i].objectStorageBuffer.buffer,
                static_cast<size_t>(_engine->_frames[i].objectStorageBuffer.info.size),
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        }

        _frames[i].punctualSceneBuffer = _engine->create_buffer(
            _punctualSceneStride * MAX_PUNCTUAL_SHADOW_TILES,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU);

        for (uint32_t tileIndex = 0; tileIndex < MAX_PUNCTUAL_SHADOW_TILES; tileIndex++) {
            _frames[i].punctualSceneDescriptors[tileIndex] =
                ctx.descriptors.allocate_frame(DescriptorLayoutID::FrameScene, i);

            ctx.descriptors.write_buffer(
                _frames[i].punctualSceneDescriptors[tileIndex],
                0,
                _frames[i].punctualSceneBuffer.buffer,
                sizeof(GPUSceneData),
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                tileIndex * _punctualSceneStride);

            ctx.descriptors.write_buffer(
                _frames[i].punctualSceneDescriptors[tileIndex],
                1,
                _engine->_frames[i].objectStorageBuffer.buffer,
                static_cast<size_t>(_engine->_frames[i].objectStorageBuffer.info.size),
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        }

        _frames[i].shadowDataBuffer = _engine->create_buffer(
            sizeof(GPUShadowData),
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU);

        _frames[i].punctualShadowDataBuffer = _engine->create_buffer(
            sizeof(GPUPunctualShadowData),
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU);

        _frames[i].descriptor =
            ctx.descriptors.allocate_frame(DescriptorLayoutID::ShadowInput, i);

        ctx.descriptors.write_image(
            _frames[i].descriptor,
            0,
            _shadowDepthImage.imageView,
            _shadowSampler,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);

        ctx.descriptors.write_buffer(
            _frames[i].descriptor,
            1,
            _frames[i].shadowDataBuffer.buffer,
            sizeof(GPUShadowData),
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);

        ctx.descriptors.write_image(
            _frames[i].descriptor,
            2,
            _punctualShadowDepthImage.imageView,
            _shadowSampler,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);

        ctx.descriptors.write_buffer(
            _frames[i].descriptor,
            3,
            _frames[i].punctualShadowDataBuffer.buffer,
            sizeof(GPUPunctualShadowData),
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);

        ctx.descriptors.write_image(
            _frames[i].descriptor,
            4,
            _shadowDepthImage.imageView,
            _shadowCompareSampler,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    }



}

void ShadowPass::cleanup()
{
    if (!_engine) {
        return;
    }

    for (ShadowFrameResources& frame : _frames) {
        for (AllocatedBuffer& sceneBuffer : frame.sceneBuffers) {
            if (sceneBuffer.buffer != VK_NULL_HANDLE) {
                _engine->destroy_buffer(sceneBuffer);
                sceneBuffer = {};
            }
        }
        if (frame.shadowDataBuffer.buffer != VK_NULL_HANDLE) {
            _engine->destroy_buffer(frame.shadowDataBuffer);
            frame.shadowDataBuffer = {};
        }
        if (frame.punctualSceneBuffer.buffer != VK_NULL_HANDLE) {
            _engine->destroy_buffer(frame.punctualSceneBuffer);
            frame.punctualSceneBuffer = {};
        }
        if (frame.punctualShadowDataBuffer.buffer != VK_NULL_HANDLE) {
            _engine->destroy_buffer(frame.punctualShadowDataBuffer);
            frame.punctualShadowDataBuffer = {};
        }
    }
    _frames.clear();

    if (_shadowSampler != VK_NULL_HANDLE) {
        vkDestroySampler(_engine->_device, _shadowSampler, nullptr);
        _shadowSampler = VK_NULL_HANDLE;
    }
    if (_shadowCompareSampler != VK_NULL_HANDLE) {
        vkDestroySampler(_engine->_device, _shadowCompareSampler, nullptr);
        _shadowCompareSampler = VK_NULL_HANDLE;
    }

    if (_shadowDepthImage.image != VK_NULL_HANDLE) {
        _engine->destroy_image(_shadowDepthImage);
        _shadowDepthImage = {};
    }

    if (_punctualShadowDepthImage.image != VK_NULL_HANDLE) {
        _engine->destroy_image(_punctualShadowDepthImage);
        _punctualShadowDepthImage = {};
    }

    _opaquePipeline = nullptr;
    _maskedPipeline = nullptr;
    _engine = nullptr;
}

void ShadowPass::execute(ShadowPassContext& ctx)
{
    ZoneScopedN("ShadowPass");

    VulkanEngine& engine = ctx.engine;
    VkCommandBuffer cmd = ctx.cmd;
    DrawContext& drawContext = ctx.drawContext;
    RenderPassStats& passStats = engine.stats.shadow;
    passStats = {};

    if (!_opaquePipeline || ctx.frameIndex >= _frames.size()) {
        TracyPlot("ShadowPass Draw Calls", static_cast<int64_t>(passStats.drawcall_count));
        TracyPlot("ShadowPass Triangles", static_cast<int64_t>(passStats.triangle_count));
        return;
    }

    ShadowFrameResources& shadowFrame = _frames[ctx.frameIndex];
    GPULight directionalLight = ctx.lightSystem.GetDirectionalLight();
    const bool renderDirectional = _enabled && directionalLight.colorIntensity.w > 0.f
        && directionalLight.params.w > 0.f;
    constexpr float cameraNearDistance = 0.1f;
    const std::array<float, SHADOW_CASCADE_COUNT> cascadeSplits =
        make_cascade_splits(cameraNearDistance, _maxDistance, _splitLambda);
    const std::array<float, SHADOW_CASCADE_COUNT> cascadeBlendWidths =
        make_cascade_blend_widths(cameraNearDistance, cascadeSplits, _cascadeBlendRatio);
    const VkExtent2D cascadeExtent{_shadowExtent.width / 2, _shadowExtent.height / 2};

    std::array<GPUSceneData, SHADOW_CASCADE_COUNT> cascadeSceneData{};
    for (uint32_t cascadeIndex = 0; cascadeIndex < SHADOW_CASCADE_COUNT; cascadeIndex++) {
        const float logicalCascadeNear = cascadeIndex == 0
            ? cameraNearDistance
            : cascadeSplits[cascadeIndex - 1];
        const float logicalCascadeFar = cascadeSplits[cascadeIndex];
        const float renderCascadeNear = cascadeIndex == 0
            ? logicalCascadeNear
            : std::max(cameraNearDistance, logicalCascadeNear - cascadeBlendWidths[cascadeIndex - 1]);
        const float renderCascadeFar = cascadeIndex + 1 == SHADOW_CASCADE_COUNT
            ? logicalCascadeFar
            : logicalCascadeFar + cascadeBlendWidths[cascadeIndex];

        cascadeSceneData[cascadeIndex] = make_shadow_scene_data(
            ctx.sceneData,
            directionalLight,
            cascadeExtent,
            renderCascadeNear,
            renderCascadeFar,
            _depthPadding,
            _lastTexelWorldSize[cascadeIndex],
            _lastDepthRange[cascadeIndex]);

        _shadowData.lightViewProj[cascadeIndex] = cascadeSceneData[cascadeIndex].viewproj;
        _lastCascadeSplits[cascadeIndex] = cascadeSplits[cascadeIndex];
        _lastCascadeBlendWidths[cascadeIndex] = cascadeBlendWidths[cascadeIndex];
        std::memcpy(
            shadowFrame.sceneBuffers[cascadeIndex].info.pMappedData,
            &cascadeSceneData[cascadeIndex],
            sizeof(GPUSceneData));
        VK_CHECK(vmaFlushAllocation(
            engine._allocator,
            shadowFrame.sceneBuffers[cascadeIndex].allocation,
            0,
            sizeof(GPUSceneData)));
    }

    _shadowData.cascadeSplits = glm::vec4(
        cascadeSplits[0],
        cascadeSplits[1],
        cascadeSplits[2],
        cascadeSplits[3]);
    _shadowData.cascadeBlendWidths = glm::vec4(
        cascadeBlendWidths[0],
        cascadeBlendWidths[1],
        cascadeBlendWidths[2],
        cascadeBlendWidths[3]);
    _shadowData.pcfKernelRadii = glm::vec4(
        static_cast<float>(std::clamp(_pcfKernelRadii[0], 0, 3)),
        static_cast<float>(std::clamp(_pcfKernelRadii[1], 0, 3)),
        static_cast<float>(std::clamp(_pcfKernelRadii[2], 0, 3)),
        static_cast<float>(std::clamp(_pcfKernelRadii[3], 0, 3)));
    _shadowData.cascadeTexelWorldSizes = glm::vec4(
        _lastTexelWorldSize[0],
        _lastTexelWorldSize[1],
        _lastTexelWorldSize[2],
        _lastTexelWorldSize[3]);
    _shadowData.cascadeDepthRanges = glm::vec4(
        _lastDepthRange[0],
        _lastDepthRange[1],
        _lastDepthRange[2],
        _lastDepthRange[3]);
    _shadowData.lightDir = directionalLight.directionType;
    _shadowData.params = glm::vec4(
        _receiverBiasTexels,
        _strength,
        1.0f / static_cast<float>(cascadeExtent.width),
        renderDirectional ? 1.0f : 0.0f);
    _shadowData.pcssParams = glm::vec4(
        _pcssEnabled ? 1.f : 0.f,
        std::tan(glm::radians(std::clamp(_sunAngularRadiusDegrees, 0.05f, 2.f))),
        std::clamp(_pcssMaxSearchRadius, 1.f, 32.f),
        std::clamp(_pcssMaxFilterRadius, 1.f, 32.f));
    _shadowData.pcssSamples = glm::vec4(
        static_cast<float>(std::clamp(_pcssBlockerSamples, 8, 32)),
        static_cast<float>(std::clamp(_pcssFilterSamples, 8, 64)),
        1.5f, // reconstruct contact edges too; a single bilinear tap aliases
        _temporalShadowSampling ? static_cast<float>(engine.taaPass.shadow_sample_phase()) : 0.f);

    std::memcpy(shadowFrame.shadowDataBuffer.info.pMappedData, &_shadowData, sizeof(GPUShadowData));
    VK_CHECK(vmaFlushAllocation(
        engine._allocator,
        shadowFrame.shadowDataBuffer.allocation,
        0,
        sizeof(GPUShadowData)));

    if (!renderDirectional) {
        _lastVisibleCasters.fill(0);
    }

    // Keep the sampled atlas initialized/read-only even when the primary light
    // has disabled shadows, including the first frame of a point-only scene.
    vkutil::transition_image(
        cmd,
        _shadowDepthImage.image,
        VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);

    VkRenderingAttachmentInfo depthAttachment = vkinit::depth_attachment_info(
        _shadowDepthImage.imageView,
        VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);

    VkRenderingInfo renderInfo{};
    renderInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    renderInfo.renderArea = VkRect2D{{0, 0}, _shadowExtent};
    renderInfo.layerCount = 1;
    renderInfo.colorAttachmentCount = 0;
    renderInfo.pColorAttachments = nullptr;
    renderInfo.pDepthAttachment = &depthAttachment;

    vkCmdBeginRendering(cmd, &renderInfo);

    for (uint32_t cascadeIndex = 0; renderDirectional && cascadeIndex < SHADOW_CASCADE_COUNT; cascadeIndex++) {
        const GPUSceneData& shadowSceneData = cascadeSceneData[cascadeIndex];

        std::vector<uint32_t> opaqueDraws;
        opaqueDraws.reserve(drawContext.OpaqueSurfaces.size());

        for (uint32_t i = 0; i < drawContext.OpaqueSurfaces.size(); i++) {
            const RenderObject& renderObject = drawContext.OpaqueSurfaces[i];
            if (!renderObject.material || !renderObject.material->castsShadow) {
                continue;
            }
            if (renderObject.material->surface == MaterialSurface::Transparent) {
                continue;
            }
            if (util::is_visible(renderObject, shadowSceneData.viewproj)) {
                opaqueDraws.push_back(i);
            }
        }

        std::sort(opaqueDraws.begin(), opaqueDraws.end(), [&](uint32_t iA, uint32_t iB) {
            const RenderObject& A = drawContext.OpaqueSurfaces[iA];
            const RenderObject& B = drawContext.OpaqueSurfaces[iB];
            if (A.material == B.material) {
                return A.indexBuffer < B.indexBuffer;
            }

            return A.material < B.material;
        });
        _lastVisibleCasters[cascadeIndex] = static_cast<uint32_t>(opaqueDraws.size());

        VkRect2D cascadeRect = cascade_atlas_rect(_shadowExtent, cascadeIndex);
        VkViewport viewport{};
        viewport.x = static_cast<float>(cascadeRect.offset.x);
        viewport.y = static_cast<float>(cascadeRect.offset.y);
        viewport.width = static_cast<float>(cascadeRect.extent.width);
        viewport.height = static_cast<float>(cascadeRect.extent.height);
        viewport.minDepth = 0.f;
        viewport.maxDepth = 1.f;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &cascadeRect);
        // Reverse-Z keeps the closest caster at the greatest depth. Negative
        // raster bias moves caster depths away from the light and suppresses
        // slope-dependent self-shadowing without moving the receiver surface.
        vkCmdSetDepthBias(
            cmd,
            -_rasterConstantBias,
            0.f,
            -_rasterSlopeBias);

        MaterialPipeline* lastPipeline = nullptr;
        VkBuffer lastIndexBuffer = VK_NULL_HANDLE;

        auto draw = [&](const RenderObject& renderObject) {
            MaterialPipeline* pipeline = engine.pipelineRegistry.get_material_pipeline(
                RenderPassType::ShadowDepth,
                *renderObject.material);

            if (!pipeline) {
                if (renderObject.material->surface != MaterialSurface::Opaque) {
                    return;
                }
                pipeline = _opaquePipeline;
            }

            if (!pipeline) {
                return;
            }

            if (pipeline != lastPipeline) {
                lastPipeline = pipeline;
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline);

                VkDescriptorSet descriptorSets[] = {
                    shadowFrame.sceneDescriptors[cascadeIndex],
                    engine._bindlessDescriptorSet,
                };
                vkCmdBindDescriptorSets(
                    cmd,
                    VK_PIPELINE_BIND_POINT_GRAPHICS,
                    pipeline->layout,
                    0,
                    2,
                    descriptorSets,
                    0,
                    nullptr);
            }

            if (renderObject.indexBuffer != lastIndexBuffer) {
                lastIndexBuffer = renderObject.indexBuffer;
                vkCmdBindIndexBuffer(cmd, renderObject.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
            }

            GPUDrawPushConstants pushConstants{};
            pushConstants.worldMatrix = renderObject.transform;
            pushConstants.vertexBuffer = renderObject.vertexBufferAddress;
            pushConstants.materialID = renderObject.material->materialID;

            vkCmdPushConstants(
                cmd,
                pipeline->layout,
                VK_SHADER_STAGE_VERTEX_BIT,
                0,
                sizeof(GPUDrawPushConstants),
                &pushConstants);

            vkCmdDrawIndexed(cmd, renderObject.indexCount, 1, renderObject.firstIndex, 0, 0);
            passStats.drawcall_count++;
            passStats.triangle_count += renderObject.indexCount / 3;
        };

        for (uint32_t drawIndex : opaqueDraws) {
            draw(drawContext.OpaqueSurfaces[drawIndex]);
        }
    }

    vkCmdEndRendering(cmd);

    vkutil::transition_image(
        cmd,
        _shadowDepthImage.image,
        VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    struct PunctualFaceRender {
        GPUSceneData sceneData{};
        uint32_t tileIndex{0};
    };

    _punctualShadowData = {};
    _lastPunctualShadowCount = 0;
    _lastPunctualFaceCount = 0;
    _lastPunctualCasterDraws = 0;
    std::vector<PunctualFaceRender> punctualFaces;
    punctualFaces.reserve(MAX_PUNCTUAL_SHADOW_TILES);

    if (_punctualEnabled) {
        for (const GPULight& light : ctx.lightSystem.lights()) {
            const int lightType = static_cast<int>(light.directionType.w);
            const bool pointLight = lightType == static_cast<int>(LightType::Point);
            const bool spotLight = lightType == static_cast<int>(LightType::Spot);
            if ((!pointLight && !spotLight)
                || light.params.z < 0.f
                || light.params.w <= 0.f) {
                continue;
            }

            const int shadowIndex = static_cast<int>(light.params.z + 0.5f);
            if (shadowIndex < 0
                || shadowIndex >= static_cast<int>(MAX_PUNCTUAL_SHADOWS)) {
                continue;
            }

            const uint32_t faceCount = pointLight ? MAX_PUNCTUAL_SHADOW_FACES : 1u;
            if (punctualFaces.size() + faceCount > MAX_PUNCTUAL_SHADOW_TILES) {
                break;
            }

            GPUPunctualShadow& shadow = _punctualShadowData.shadows[shadowIndex];
            shadow.positionRange = light.positionRange;
            shadow.params = glm::vec4(
                static_cast<float>(faceCount),
                _punctualNormalBias,
                _punctualStrength,
                1.f);

            for (uint32_t faceIndex = 0; faceIndex < faceCount; faceIndex++) {
                const uint32_t tileIndex = static_cast<uint32_t>(punctualFaces.size());
                const VkRect2D tileRect = punctual_atlas_rect(
                    _punctualShadowExtent,
                    _punctualTileResolution,
                    tileIndex);
                GPUSceneData punctualSceneData = make_punctual_shadow_scene_data(
                    ctx.sceneData,
                    light,
                    faceIndex);

                shadow.lightViewProj[faceIndex] = punctualSceneData.viewproj;
                shadow.atlasScaleOffset[faceIndex] = glm::vec4(
                    static_cast<float>(tileRect.extent.width)
                        / static_cast<float>(_punctualShadowExtent.width),
                    static_cast<float>(tileRect.extent.height)
                        / static_cast<float>(_punctualShadowExtent.height),
                    static_cast<float>(tileRect.offset.x)
                        / static_cast<float>(_punctualShadowExtent.width),
                    static_cast<float>(tileRect.offset.y)
                        / static_cast<float>(_punctualShadowExtent.height));

                std::memcpy(
                    static_cast<std::byte*>(shadowFrame.punctualSceneBuffer.info.pMappedData)
                        + tileIndex * _punctualSceneStride,
                    &punctualSceneData,
                    sizeof(GPUSceneData));
                punctualFaces.push_back(PunctualFaceRender{punctualSceneData, tileIndex});
            }

            _lastPunctualShadowCount = std::max(
                _lastPunctualShadowCount,
                static_cast<uint32_t>(shadowIndex + 1));
        }
    }

    _lastPunctualFaceCount = static_cast<uint32_t>(punctualFaces.size());
    _punctualShadowData.meta = glm::uvec4(
        _lastPunctualShadowCount,
        _punctualTileResolution,
        _punctualShadowExtent.width,
        _punctualShadowExtent.height);
    if (!punctualFaces.empty()) {
        VK_CHECK(vmaFlushAllocation(
            engine._allocator,
            shadowFrame.punctualSceneBuffer.allocation,
            0,
            punctualFaces.size() * _punctualSceneStride));
    }
    std::memcpy(
        shadowFrame.punctualShadowDataBuffer.info.pMappedData,
        &_punctualShadowData,
        sizeof(GPUPunctualShadowData));
    VK_CHECK(vmaFlushAllocation(
        engine._allocator,
        shadowFrame.punctualShadowDataBuffer.allocation,
        0,
        sizeof(GPUPunctualShadowData)));

    // Clear the atlas every frame even when no punctual light currently owns a
    // tile. This keeps the image in the descriptor-declared read-only layout.
    vkutil::transition_image(
        cmd,
        _punctualShadowDepthImage.image,
        VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);

    VkRenderingAttachmentInfo punctualDepthAttachment = vkinit::depth_attachment_info(
        _punctualShadowDepthImage.imageView,
        VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
    VkRenderingInfo punctualRenderInfo{};
    punctualRenderInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    punctualRenderInfo.renderArea = VkRect2D{{0, 0}, _punctualShadowExtent};
    punctualRenderInfo.layerCount = 1;
    punctualRenderInfo.colorAttachmentCount = 0;
    punctualRenderInfo.pDepthAttachment = &punctualDepthAttachment;
    vkCmdBeginRendering(cmd, &punctualRenderInfo);

    for (const PunctualFaceRender& face : punctualFaces) {
        std::vector<uint32_t> opaqueDraws;
        opaqueDraws.reserve(drawContext.OpaqueSurfaces.size());
        for (uint32_t drawIndex = 0; drawIndex < drawContext.OpaqueSurfaces.size(); drawIndex++) {
            const RenderObject& renderObject = drawContext.OpaqueSurfaces[drawIndex];
            if (!renderObject.material
                || !renderObject.material->castsShadow
                || renderObject.material->surface == MaterialSurface::Transparent) {
                continue;
            }
            if (util::is_visible(renderObject, face.sceneData.viewproj)) {
                opaqueDraws.push_back(drawIndex);
            }
        }

        std::sort(opaqueDraws.begin(), opaqueDraws.end(), [&](uint32_t iA, uint32_t iB) {
            const RenderObject& a = drawContext.OpaqueSurfaces[iA];
            const RenderObject& b = drawContext.OpaqueSurfaces[iB];
            return a.material == b.material
                ? a.indexBuffer < b.indexBuffer
                : a.material < b.material;
        });

        const VkRect2D tileRect = punctual_atlas_rect(
            _punctualShadowExtent,
            _punctualTileResolution,
            face.tileIndex);
        VkViewport viewport{};
        viewport.x = static_cast<float>(tileRect.offset.x);
        viewport.y = static_cast<float>(tileRect.offset.y);
        viewport.width = static_cast<float>(tileRect.extent.width);
        viewport.height = static_cast<float>(tileRect.extent.height);
        viewport.minDepth = 0.f;
        viewport.maxDepth = 1.f;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &tileRect);
        vkCmdSetDepthBias(
            cmd,
            -_punctualRasterConstantBias,
            0.f,
            -_punctualRasterSlopeBias);

        MaterialPipeline* lastPipeline = nullptr;
        VkBuffer lastIndexBuffer = VK_NULL_HANDLE;
        for (uint32_t drawIndex : opaqueDraws) {
            const RenderObject& renderObject = drawContext.OpaqueSurfaces[drawIndex];
            MaterialPipeline* pipeline = engine.pipelineRegistry.get_material_pipeline(
                RenderPassType::ShadowDepth,
                *renderObject.material);
            if (!pipeline) {
                if (renderObject.material->surface != MaterialSurface::Opaque) {
                    continue;
                }
                pipeline = _opaquePipeline;
            }
            if (!pipeline) {
                continue;
            }

            if (pipeline != lastPipeline) {
                lastPipeline = pipeline;
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline);
                VkDescriptorSet descriptorSets[] = {
                    shadowFrame.punctualSceneDescriptors[face.tileIndex],
                    engine._bindlessDescriptorSet,
                };
                vkCmdBindDescriptorSets(
                    cmd,
                    VK_PIPELINE_BIND_POINT_GRAPHICS,
                    pipeline->layout,
                    0,
                    2,
                    descriptorSets,
                    0,
                    nullptr);
            }

            if (renderObject.indexBuffer != lastIndexBuffer) {
                lastIndexBuffer = renderObject.indexBuffer;
                vkCmdBindIndexBuffer(cmd, renderObject.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
            }

            GPUDrawPushConstants pushConstants{};
            pushConstants.worldMatrix = renderObject.transform;
            pushConstants.vertexBuffer = renderObject.vertexBufferAddress;
            pushConstants.materialID = renderObject.material->materialID;
            vkCmdPushConstants(
                cmd,
                pipeline->layout,
                VK_SHADER_STAGE_VERTEX_BIT,
                0,
                sizeof(GPUDrawPushConstants),
                &pushConstants);
            vkCmdDrawIndexed(cmd, renderObject.indexCount, 1, renderObject.firstIndex, 0, 0);
            passStats.drawcall_count++;
            passStats.triangle_count += renderObject.indexCount / 3;
            _lastPunctualCasterDraws++;
        }
    }

    vkCmdEndRendering(cmd);
    vkutil::transition_image(
        cmd,
        _punctualShadowDepthImage.image,
        VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);

    TracyPlot("ShadowPass Draw Calls", static_cast<int64_t>(passStats.drawcall_count));
    TracyPlot("ShadowPass Triangles", static_cast<int64_t>(passStats.triangle_count));
}

void ShadowPass::draw_debug_ui()
{
    ImGui::Checkbox("Enabled", &_enabled);
    ImGui::SliderFloat("Max distance", &_maxDistance, 10.f, 300.f, "%.1f");
    ImGui::SliderFloat("Split lambda", &_splitLambda, 0.f, 1.f, "%.2f");
    ImGui::SliderFloat("Cascade blend ratio", &_cascadeBlendRatio, 0.f, 0.25f, "%.3f");
    ImGui::SliderFloat("Depth padding", &_depthPadding, 1.f, 60.f, "%.1f");
    ImGui::SliderFloat("Receiver bias (texels)", &_receiverBiasTexels, 0.f, 1.f, "%.2f");
    ImGui::SliderFloat("Raster constant bias", &_rasterConstantBias, 0.f, 5.f, "%.2f");
    ImGui::SliderFloat("Raster slope bias", &_rasterSlopeBias, 0.f, 5.f, "%.2f");
    ImGui::SliderFloat("Strength", &_strength, 0.f, 1.f, "%.2f");
    ImGui::Checkbox("PCSS", &_pcssEnabled);
    if (ImGui::Checkbox("Temporal shadow sampling (TAA)", &_temporalShadowSampling)) {
        _engine->taaPass.reset_history();
    }
    if (_pcssEnabled) {
        ImGui::SliderFloat("Sun angular radius (deg)", &_sunAngularRadiusDegrees, 0.05f, 2.f, "%.2f");
        ImGui::SliderFloat("Max blocker search (texels)", &_pcssMaxSearchRadius, 1.f, 32.f, "%.0f");
        ImGui::SliderFloat("Max penumbra (texels)", &_pcssMaxFilterRadius, 1.f, 32.f, "%.0f");
        ImGui::SliderInt("Blocker samples", &_pcssBlockerSamples, 8, 32);
        ImGui::SliderInt("Filter samples", &_pcssFilterSamples, 8, 64);
        ImGui::TextDisabled("Directional emitter disk; no frame-random jitter");
    }
    ImGui::Text("Shadow atlas: %ux%u", _shadowExtent.width, _shadowExtent.height);
    for (uint32_t cascadeIndex = 0; cascadeIndex < SHADOW_CASCADE_COUNT; cascadeIndex++) {
        ImGui::Text(
            "Cascade %u split %.2f blend %.2f casters %u texel %.4f",
            cascadeIndex,
            _lastCascadeSplits[cascadeIndex],
            _lastCascadeBlendWidths[cascadeIndex],
            _lastVisibleCasters[cascadeIndex],
            _lastTexelWorldSize[cascadeIndex]);
        ImGui::PushID(static_cast<int>(cascadeIndex));
        if (!_pcssEnabled) {
            ImGui::SliderInt("PCF radius", &_pcfKernelRadii[cascadeIndex], 0, 3);
        }
        ImGui::PopID();
    }

    ImGui::SeparatorText("Punctual Shadows");
    ImGui::Checkbox("Punctual enabled", &_punctualEnabled);
    ImGui::SliderFloat("Punctual normal bias", &_punctualNormalBias, 0.f, 0.2f, "%.4f");
    ImGui::SliderFloat("Punctual raster constant bias", &_punctualRasterConstantBias, 0.f, 5.f, "%.2f");
    ImGui::SliderFloat("Punctual raster slope bias", &_punctualRasterSlopeBias, 0.f, 5.f, "%.2f");
    ImGui::SliderFloat("Punctual strength", &_punctualStrength, 0.f, 1.f, "%.2f");
    ImGui::Text(
        "Atlas: %ux%u, tile %u, shadows %u/%u, faces %u/%u",
        _punctualShadowExtent.width,
        _punctualShadowExtent.height,
        _punctualTileResolution,
        _lastPunctualShadowCount,
        MAX_PUNCTUAL_SHADOWS,
        _lastPunctualFaceCount,
        MAX_PUNCTUAL_SHADOW_TILES);
    ImGui::Text("Punctual caster draws: %u", _lastPunctualCasterDraws);

}
