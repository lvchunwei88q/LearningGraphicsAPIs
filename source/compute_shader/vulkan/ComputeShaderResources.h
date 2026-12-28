// ---------------------------------------------------------------------------
// [Compute Shader] Vulkan resources — creation and one-time setup
//
// Split from ComputeShaderDemo.h (symmetric with the D3D12 twin's ComputeShaderResources.h):
// this file owns everything created once in Init() — the UAV/SRV texture, its two views, the two
// descriptor set layouts + sets (one for the compute pass, one for the present pass), the
// POINT+CLAMP sampler, the compute pipeline and the present pipeline (built from the UNMODIFIED
// shaders/render_to_texture_present.hlsl, same as render_to_texture's pass 2).
//
// What is new compared with render_to_texture:
//   1. A texture written by a COMPUTE shader: VkImage R8G8B8A8_UNORM, extent 1280x720, usage
//      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT (D3D12:
//      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS + UAV/SRV descriptors). It gets TWO views over
//      the same image:
//        * m_textureStorageView — STORAGE_IMAGE (compute writes)   = D3D12 UAV (u0)
//        * m_textureSampledView — SAMPLED_IMAGE (present samples)  = D3D12 SRV (t0)
//      The image is moved once in Init from UNDEFINED to VK_IMAGE_LAYOUT_GENERAL (one-shot command
//      buffer), the layout a storage image is read/written in (D3D12: initial
//      D3D12_RESOURCE_STATE_UNORDERED_ACCESS). D3D12 has no "GENERAL" layout: UNORDERED_ACCESS IS
//      the state its UAV lives in, and the explicit transition barriers in ComputeShaderDemo.h
//      alternate GENERAL <-> SHADER_READ_ONLY_OPTIMAL exactly like D3D12 alternates
//      UNORDERED_ACCESS <-> PIXEL_SHADER_RESOURCE.
//   2. Compute pipeline (vkCreateComputePipelines): shader module from compute_plasma.cs.spv
//      (entry "main", LocalSize 8x8x1), pipeline layout = descriptor set 0
//        binding 0: VK_DESCRIPTOR_TYPE_STORAGE_IMAGE  stage VK_SHADER_STAGE_COMPUTE_BIT  (gOutput)
//      + one VkPushConstantRange { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ComputeParams) = 16 }
//      (time, width, height, padding — D3D12: b0 root constants, 4 DWORDs,
//      SetComputeRoot32BitConstants(0, 4, &params, 0)).
//      The SPIR-V must declare gOutput with image format Rgba8 (HLSL
//      [[vk::image_format("rgba8")]]), which matches VK_FORMAT_R8G8B8A8_UNORM. The image view
//      below also uses VK_FORMAT_R8G8B8A8_UNORM (the storage image view must support storage usage
//      for this format; RGBA8 with STORAGE usage is required by Vulkan 1.1+ / widely supported).
//   3. Present pipeline: identical state to render_to_texture's present pipeline — empty vertex
//      input (SV_VertexID / gl_VertexIndex), cull NONE, depth test/write OFF, drawn against
//      VkContext's own color-only render pass (swap chain format, CLEAR, final PRESENT_SRC_KHR).
//      Its pipeline layout = descriptor set 0
//        binding 0: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  FRAGMENT (gOffscreen)
//        binding 1: VK_DESCRIPTOR_TYPE_SAMPLER        FRAGMENT (gSampler)
//      + 0 push constants. Sampler POINT (VK_FILTER_NEAREST) + CLAMP_TO_EDGE, maxLod FLT_MAX
//      (D3D12: static sampler s0, D3D12_FILTER_MIN_MAG_MIP_POINT, CLAMP).
//
// Resource layout across one frame (Vulkan <-> D3D12):
//   start of frame        : image = GENERAL                                <-> UNORDERED_ACCESS
//   compute dispatch      : writes via STORAGE_IMAGE view (u0) in GENERAL
//   barrier A (demo file) : GENERAL -> SHADER_READ_ONLY_OPTIMAL            <-> UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE
//                           srcStage COMPUTE_SHADER / SHADER_WRITE -> dstStage FRAGMENT_SHADER / SHADER_READ
//   present pass          : samples via SAMPLED_IMAGE view (t0) in SHADER_READ_ONLY_OPTIMAL
//   barrier B (demo file) : SHADER_READ_ONLY_OPTIMAL -> GENERAL            <-> PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS
//                           srcStage FRAGMENT_SHADER / SHADER_READ -> dstStage COMPUTE_SHADER / SHADER_WRITE
//   back buffer           : handled by VkContext::RenderPass() (final PRESENT_SRC_KHR); no manual barrier
//
// Dispatch geometry: [numthreads(8, 8, 1)] -> groups = ceil(width / 8) x ceil(height / 8), so
// 1280x720 = 160 x 90 x 1 groups = 921,600 threads, every thread in range (the shader also keeps
// a defensive bounds guard that skips out-of-range threads without writing).
//
// D3D12 <-> Vulkan mapping for the compute-specific pieces:
//   compute root signature b0 16B root constants        <-> compute pipeline layout push constant range 16B, COMPUTE stage
//   UAV descriptor table (u0)                           <-> descriptor set 0 binding 0 (STORAGE_IMAGE), compute layout
//   RWTexture2D<float4> gOutput                         <-> image2D Rgba8 ([[vk::image_format("rgba8")]]) -> VK_FORMAT_R8G8B8A8_UNORM
//   Dispatch(160, 90, 1)                                <-> vkCmdDispatch(cmd, 160, 90, 1)
//   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE barrier   <-> VkImageMemoryBarrier GENERAL -> SHADER_READ_ONLY_OPTIMAL
//   SRV (t0) + static sampler s0 POINT/CLAMP            <-> descriptor set 0 binding 0 SAMPLED_IMAGE + binding 1 SAMPLER
//   DrawInstanced(3, 1, 0, 0)                           <-> vkCmdDraw(cmd, 3, 1, 0, 0)
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cfloat>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"

namespace demo {

// Push constant block: must match `ConstantBuffer<ComputeParams> Params : register(b0)` in
// shaders/compute_plasma.hlsl (16 bytes). D3D12 passes the same 16 bytes as root constants.
struct ComputeParams {
    float time;
    float width;
    float height;
    float padding;
};
static_assert(sizeof(ComputeParams) == 16, "ComputeParams must be 16 bytes (4 push constant words)");

class ComputeShaderResources {
public:
    // RGBA8_UNORM: same format as render_to_texture's offscreen target, so the unmodified present
    // shader works unchanged; stores clamp to [0,1] automatically. See compute_plasma.hlsl.
    static constexpr VkFormat kTextureFormat = VK_FORMAT_R8G8B8A8_UNORM;
    static constexpr uint32_t kThreadGroupSize = 8; // must match [numthreads(8, 8, 1)] in compute_plasma.hlsl

    void Init(vk::Context& context) {
        m_context = &context;

        // Dependency order: texture (+ views + initial layout transition) -> sampler -> descriptor
        // sets -> compute pipeline -> present pipeline.
        CreateTexture();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // 160 x 90 x 1 for 1280x720 (rounded up so non-multiple-of-8 sizes still cover every texel).
    uint32_t DispatchGroupsX() const { return (m_context->Extent().width + kThreadGroupSize - 1) / kThreadGroupSize; }
    uint32_t DispatchGroupsY() const { return (m_context->Extent().height + kThreadGroupSize - 1) / kThreadGroupSize; }

    // --- compute pass ---
    VkPipelineLayout ComputePipelineLayout() const { return m_computePipelineLayout; }
    VkPipeline ComputePipeline() const { return m_computePipeline; }
    VkDescriptorSet ComputeDescriptorSet() const { return m_computeDescriptorSet; }
    VkImage TextureImage() const { return m_textureImage; }

    // --- present pass (reuses render_to_texture_present.hlsl) ---
    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_presentDescriptorSet; }

    // Records a layout transition on the compute-written texture:
    //   GENERAL <-> SHADER_READ_ONLY_OPTIMAL (D3D12: UNORDERED_ACCESS <-> PIXEL_SHADER_RESOURCE).
    // ComputeShaderDemo.h calls this once after vkCmdDispatch and once after the present pass.
    void RecordTextureBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                              VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                              VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_textureImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: pipelines reference their layouts; the
        // pipeline layouts reference the descriptor set layouts; the pools own the sets; the
        // sampler and the sampled view were written into the present set; the views wrap the image.
        if (m_presentPipeline) vkDestroyPipeline(device, m_presentPipeline, nullptr);
        if (m_computePipeline) vkDestroyPipeline(device, m_computePipeline, nullptr);
        if (m_presentPipelineLayout) vkDestroyPipelineLayout(device, m_presentPipelineLayout, nullptr);
        if (m_computePipelineLayout) vkDestroyPipelineLayout(device, m_computePipelineLayout, nullptr);
        if (m_presentDescriptorPool) vkDestroyDescriptorPool(device, m_presentDescriptorPool, nullptr); // frees the set
        if (m_presentSetLayout) vkDestroyDescriptorSetLayout(device, m_presentSetLayout, nullptr);
        if (m_computeDescriptorPool) vkDestroyDescriptorPool(device, m_computeDescriptorPool, nullptr); // frees the set
        if (m_computeSetLayout) vkDestroyDescriptorSetLayout(device, m_computeSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);
        if (m_textureStorageView) vkDestroyImageView(device, m_textureStorageView, nullptr);
        if (m_textureSampledView) vkDestroyImageView(device, m_textureSampledView, nullptr);
        if (m_textureImage) vkDestroyImage(device, m_textureImage, nullptr);
        if (m_textureMemory) vkFreeMemory(device, m_textureMemory, nullptr);

        m_presentPipeline = VK_NULL_HANDLE;
        m_computePipeline = VK_NULL_HANDLE;
        m_presentPipelineLayout = VK_NULL_HANDLE;
        m_computePipelineLayout = VK_NULL_HANDLE;
        m_presentDescriptorPool = VK_NULL_HANDLE;
        m_presentSetLayout = VK_NULL_HANDLE;
        m_presentDescriptorSet = VK_NULL_HANDLE;
        m_computeDescriptorPool = VK_NULL_HANDLE;
        m_computeSetLayout = VK_NULL_HANDLE;
        m_computeDescriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_textureStorageView = VK_NULL_HANDLE;
        m_textureSampledView = VK_NULL_HANDLE;
        m_textureImage = VK_NULL_HANDLE;
        m_textureMemory = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. UAV/SRV texture: VkImage (R8G8B8A8_UNORM, 1280x720, STORAGE | SAMPLED) + TWO views:
    //      m_textureStorageView — used as STORAGE_IMAGE by the compute shader (D3D12: UAV u0)
    //      m_textureSampledView — used as SAMPLED_IMAGE by the present shader (D3D12: SRV t0)
    //    A new VkImage always starts in UNDEFINED; the dispatch expects the image in GENERAL (the
    //    only layout where storage-image reads/writes are allowed), so a one-shot command buffer
    //    records UNDEFINED -> GENERAL once in Init. (D3D12 creates the texture directly in
    //    D3D12_RESOURCE_STATE_UNORDERED_ACCESS.)
    //    Deliberately NOT cleared: the dispatch covers all 1280x720 pixels every frame.
    // =======================================================================
    void CreateTexture() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kTextureFormat;
        imageInfo.extent = {extent.width, extent.height, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL; // required for storage images
        imageInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_textureImage));

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_textureImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_textureMemory));
        VK_CHECK(vkBindImageMemory(device, m_textureImage, m_textureMemory, 0));

        // Two views over the one image (same format/aspect/level):
        //   storage view — the compute descriptor's STORAGE_IMAGE (write target, imageLayout GENERAL)
        //   sampled view — the present descriptor's SAMPLED_IMAGE (read source, SHADER_READ_ONLY_OPTIMAL)
        auto makeTextureView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kTextureFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeTextureView(m_textureImage, m_textureStorageView);
        makeTextureView(m_textureImage, m_textureSampledView);

        // One-time layout transition: UNDEFINED -> GENERAL (the storage-image layout).
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = m_context->GraphicsQueueFamily();
        VkCommandPool initPool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &initPool));

        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.commandPool = initPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1;
        VkCommandBuffer initCmd = VK_NULL_HANDLE;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdAlloc, &initCmd));

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(initCmd, &begin));

        // Layout only: TOP_OF_PIPE / 0 -> COMPUTE_SHADER / SHADER_WRITE (the first dispatch writes).
        RecordImageBarrier(initCmd, m_textureImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(initCmd));

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &initCmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue));

        vkDestroyCommandPool(device, initPool, nullptr); // also frees initCmd

        LOG_INFO("[Compute] UAV %ux%u R8G8B8A8_UNORM (VkImage STORAGE|SAMPLED, initial -> GENERAL) ready: storage view + sampled view; dispatch %ux%ux1 groups of %ux%u threads; present reuses render_to_texture_present.hlsl with POINT+CLAMP",
                 extent.width, extent.height, DispatchGroupsX(), DispatchGroupsY(),
                 kThreadGroupSize, kThreadGroupSize);
    }

    // =======================================================================
    // 2. Present sampler: POINT min/mag + POINT mipmap, CLAMP_TO_EDGE on U/V/W — the same
    //    POINT+CLAMP sampler render_to_texture uses for its 1:1 offscreen copy
    //    (D3D12: static sampler s0, D3D12_FILTER_MIN_MAG_MIP_POINT / D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
    //    MaxAnisotropy 1, COMPARISON_FUNC_NEVER, MinLOD 0, MaxLOD D3D12_FLOAT32_MAX).
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_NEAREST;
        info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;
        info.maxAnisotropy = 1.0f;
        info.compareEnable = VK_FALSE;
        info.compareOp = VK_COMPARE_OP_NEVER;
        info.minLod = 0.0f;
        info.maxLod = FLT_MAX;
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        info.unnormalizedCoordinates = VK_FALSE;
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 3. Descriptor sets (two layouts, one set each):
    //      COMPUTE set (m_computeSetLayout, bound by the compute pipeline layout):
    //        binding 0: STORAGE_IMAGE  stage COMPUTE  (gOutput, [[vk::binding(0, 0)]] [[vk::image_format("rgba8")]])
    //      PRESENT set (m_presentSetLayout, bound by the present pipeline layout):
    //        binding 0: SAMPLED_IMAGE  stage FRAGMENT (gOffscreen, [[vk::binding(0, 0)]])
    //        binding 1: SAMPLER        stage FRAGMENT (gSampler,   [[vk::binding(1, 0)]])
    //    D3D12 counterpart: ONE shader-visible CBV_SRV_UAV heap with two descriptors over the same
    //    texture — [0] UAV (u0), [1] SRV (t0) — bound through two different root signatures.
    //    The compute set writes the storage view with imageLayout = VK_IMAGE_LAYOUT_GENERAL; the
    //    present set writes the sampled view with imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL.
    //    Both match the layouts the per-frame barriers in ComputeShaderDemo.h put the image in.
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        // --- compute set: 1 storage-image binding (compute stage) ---
        {
            VkDescriptorSetLayoutBinding binding{};
            binding.binding = 0;
            binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            binding.descriptorCount = 1;
            binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; // only the compute shader writes gOutput
            VkDescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            layoutInfo.bindingCount = 1;
            layoutInfo.pBindings = &binding;
            VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_computeSetLayout));

            VkDescriptorPoolSize poolSize{};
            poolSize.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            poolSize.descriptorCount = 1;
            VkDescriptorPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &poolSize;
            VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_computeDescriptorPool));

            VkDescriptorSetAllocateInfo setAlloc{};
            setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            setAlloc.descriptorPool = m_computeDescriptorPool;
            setAlloc.descriptorSetCount = 1;
            setAlloc.pSetLayouts = &m_computeSetLayout;
            VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_computeDescriptorSet));

            VkDescriptorImageInfo storageInfo{};
            storageInfo.sampler = VK_NULL_HANDLE; // ignored for STORAGE_IMAGE
            storageInfo.imageView = m_textureStorageView;
            storageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL; // storage images are accessed in GENERAL

            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = m_computeDescriptorSet;
            write.dstBinding = 0;
            write.dstArrayElement = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            write.pImageInfo = &storageInfo;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }

        // --- present set: binding 0 sampled image + binding 1 sampler (fragment stage) ---
        {
            VkDescriptorSetLayoutBinding bindings[2]{};
            bindings[0].binding = 0;
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            bindings[1].binding = 1;
            bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            VkDescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            layoutInfo.bindingCount = 2;
            layoutInfo.pBindings = bindings;
            VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_presentSetLayout));

            VkDescriptorPoolSize poolSizes[2]{};
            poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            poolSizes[0].descriptorCount = 1;
            poolSizes[1].type = VK_DESCRIPTOR_TYPE_SAMPLER;
            poolSizes[1].descriptorCount = 1;
            VkDescriptorPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = 2;
            poolInfo.pPoolSizes = poolSizes;
            VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_presentDescriptorPool));

            VkDescriptorSetAllocateInfo setAlloc{};
            setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            setAlloc.descriptorPool = m_presentDescriptorPool;
            setAlloc.descriptorSetCount = 1;
            setAlloc.pSetLayouts = &m_presentSetLayout;
            VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_presentDescriptorSet));

            VkDescriptorImageInfo imageInfo{};
            imageInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
            imageInfo.imageView = m_textureSampledView;
            imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // matches barrier A in the demo

            VkDescriptorImageInfo samplerInfo{};
            samplerInfo.sampler = m_sampler;

            VkWriteDescriptorSet writes[2]{};
            writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[0].dstSet = m_presentDescriptorSet;
            writes[0].dstBinding = 0;
            writes[0].dstArrayElement = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            writes[0].pImageInfo = &imageInfo;
            writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[1].dstSet = m_presentDescriptorSet;
            writes[1].dstBinding = 1;
            writes[1].dstArrayElement = 0;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            writes[1].pImageInfo = &samplerInfo;
            vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
        }
    }

    // =======================================================================
    // 4. Compute pipeline + present pipeline.
    //    Compute: vkCreateComputePipelines with compute_plasma.cs.spv; pipeline layout = compute
    //    descriptor set 0 + push constant range 16 B, VK_SHADER_STAGE_COMPUTE_BIT.
    //    Present: the exact same state render_to_texture builds for its pass 2 (empty vertex
    //    input, cull NONE, depth off, negative-height viewport) against VkContext's render pass.
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        auto makeShaderModule = [device](const std::vector<std::uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
            return module;
        };

        // -------- compute pipeline (compute_plasma.hlsl fills the RGBA8 storage image) --------
        {
            const auto csCode = common::LoadBinaryFile(SHADER_DIR "/compute_plasma.cs.spv");
            VkShaderModule cs = makeShaderModule(csCode);

            // Pipeline layout = D3D12 compute root signature: descriptor set 0 (STORAGE_IMAGE) +
            // one push constant range (ComputeParams, 16 bytes, compute stage).
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(ComputeParams);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_computeSetLayout;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_computePipelineLayout));

            VkComputePipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            info.stage.module = cs;
            info.stage.pName = "main";
            info.layout = m_computePipelineLayout;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_computePipeline));

            vkDestroyShaderModule(device, cs, nullptr);
        }

        // -------- present pipeline (fullscreen triangle: storage image sampled as SRV) --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.spv");
            VkShaderModule vs = makeShaderModule(vsCode);
            VkShaderModule ps = makeShaderModule(psCode);

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps;
            stages[1].pName = "main";

            // EMPTY vertex input: VSMain turns SV_VertexID (gl_VertexIndex) 0..2 into a fullscreen
            // triangle (D3D12: InputLayout = {nullptr, 0}).
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
            inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            inputAssembly.primitiveRestartEnable = VK_FALSE;

            // Negative-height viewport: same Y flip as render_to_texture's present pass, so the
            // fullscreen triangle lands the same way as D3D12's DrawInstanced(3,1,0,0).
            VkViewport viewport{};
            viewport.x = 0.0f;
            viewport.y = static_cast<float>(extent.height);
            viewport.width = static_cast<float>(extent.width);
            viewport.height = -static_cast<float>(extent.height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            VkRect2D scissor{};
            scissor.offset = {0, 0};
            scissor.extent = extent;
            VkPipelineViewportStateCreateInfo viewportState{};
            viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewportState.viewportCount = 1;
            viewportState.pViewports = &viewport;
            viewportState.scissorCount = 1;
            viewportState.pScissors = &scissor;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE; // fullscreen triangle: always cover the viewport
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo multisample{};
            multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            multisample.sampleShadingEnable = VK_FALSE;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_FALSE;
            depthStencil.depthWriteEnable = VK_FALSE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            VkPipelineColorBlendAttachmentState blendAttachment{};
            blendAttachment.blendEnable = VK_FALSE;
            blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = 1;
            blend.pAttachments = &blendAttachment;

            // Present pipeline layout = D3D12 present root signature: descriptor set 0 (sampled
            // image + sampler), NO push constants.
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_presentSetLayout;
            layoutInfo.pushConstantRangeCount = 0;
            layoutInfo.pPushConstantRanges = nullptr;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_presentPipelineLayout));

            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &vertexInput;
            info.pInputAssemblyState = &inputAssembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depthStencil;
            info.pColorBlendState = &blend;
            info.layout = m_presentPipelineLayout;
            // VkContext's own render pass: color attachment = swap chain format, loadOp CLEAR,
            // finalLayout PRESENT_SRC_KHR (D3D12 uses the back-buffer RTV).
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_presentPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("VkPipeline created (compute: compute_plasma.cs.spv + 16B push constants + set 0 STORAGE_IMAGE; "
                 "present: reused render_to_texture_present.hlsl, CULL NONE, depth off)");
    }

    // -----------------------------------------------------------------------
    // Small helpers
    // -----------------------------------------------------------------------
    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("Vulkan: no memory type satisfies the requested resource properties");
    }

    // One-image transition: records a VkImageMemoryBarrier (layout + stage/access masks) covering
    // the full color subresource. Same helper as texture_sampling / render_to_texture.
    static void RecordImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                                   VkImageLayout newLayout, VkPipelineStageFlags srcStage,
                                   VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                                   VkAccessFlags dstAccess) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    // UAV/SRV texture: one image, two views (storage / sampled).
    VkImage m_textureImage = VK_NULL_HANDLE;
    VkDeviceMemory m_textureMemory = VK_NULL_HANDLE;
    VkImageView m_textureStorageView = VK_NULL_HANDLE;
    VkImageView m_textureSampledView = VK_NULL_HANDLE;

    // Present sampler + descriptor sets: compute (set 0: storage image) and present (set 0: sampled image + sampler).
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_computeDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_computeDescriptorSet = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_presentSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_presentDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_presentDescriptorSet = VK_NULL_HANDLE;

    // Compute pipeline + present pipeline.
    VkPipelineLayout m_computePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_computePipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;
};

} // namespace demo