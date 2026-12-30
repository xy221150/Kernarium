// SPDX-License-Identifier: Apache-2.0
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>

#include "scene.hpp"
#include "shaders.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace scene {
namespace {

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + " " + std::to_string(result));
}

struct Frame {
    VkCommandBuffer command{};
    VkFence finished{};
    VkSemaphore acquired{};
    VkBuffer staging{};
    VkDeviceMemory memory{};
    void* mapped{};
};

struct Target {
    VkImageView view{};
    VkFramebuffer framebuffer{};
    // Presentation can still own this semaphore after the submit fence signals.
    VkSemaphore rendered{};
};

struct VkScene final : Renderer {
    VkInstance instance{};
    VkSurfaceKHR surface{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkSwapchainKHR swapchain{};
    VkExtent2D extent{};
    VkRenderPass pass{};
    VkCommandPool pool{};
    VkImage texture{};
    VkDeviceMemory storage{};
    VkImageView view{};
    VkSampler sampler{};
    VkDescriptorSetLayout set_layout{};
    VkDescriptorPool descriptors{};
    VkDescriptorSet set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    VkShaderModule vertex{}, fragment{};
    std::vector<Target> targets;
    Frame frames[2]{};
    unsigned next = 0;
    bool initialized = false;

    ~VkScene() override {
        if (device) {
            vkDeviceWaitIdle(device);
            for (auto& frame : frames) {
                if (frame.mapped)
                    vkUnmapMemory(device, frame.memory);
                vkDestroyBuffer(device, frame.staging, nullptr);
                vkFreeMemory(device, frame.memory, nullptr);
                vkDestroySemaphore(device, frame.acquired, nullptr);
                vkDestroyFence(device, frame.finished, nullptr);
            }
            for (auto& target : targets) {
                vkDestroyFramebuffer(device, target.framebuffer, nullptr);
                vkDestroyImageView(device, target.view, nullptr);
                vkDestroySemaphore(device, target.rendered, nullptr);
            }
            vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyPipeline(device, pipeline, nullptr);
            vkDestroyShaderModule(device, vertex, nullptr);
            vkDestroyShaderModule(device, fragment, nullptr);
            vkDestroyPipelineLayout(device, layout, nullptr);
            vkDestroyDescriptorPool(device, descriptors, nullptr);
            vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
            vkDestroySampler(device, sampler, nullptr);
            vkDestroyImageView(device, view, nullptr);
            vkDestroyImage(device, texture, nullptr);
            vkFreeMemory(device, storage, nullptr);
            vkDestroyRenderPass(device, pass, nullptr);
            vkDestroySwapchainKHR(device, swapchain, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (instance) {
            vkDestroySurfaceKHR(instance, surface, nullptr);
            vkDestroyInstance(instance, nullptr);
        }
    }

    void setup(ANativeWindow* window) {
        const char* extensions[] = {
            VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
        VkInstanceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        info.enabledExtensionCount = 2;
        info.ppEnabledExtensionNames = extensions;
        check(vkCreateInstance(&info, nullptr, &instance), "instance");
        VkAndroidSurfaceCreateInfoKHR android{};
        android.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        android.window = window;
        check(vkCreateAndroidSurfaceKHR(instance, &android, nullptr, &surface), "surface");

        std::uint32_t count = 0;
        check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "device count");
        std::vector<VkPhysicalDevice> devices(count);
        check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "devices");
        for (auto candidate : devices) {
            std::uint32_t size = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &size, nullptr);
            std::vector<VkQueueFamilyProperties> queues(size);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &size, queues.data());
            for (unsigned i = 0; i < size; ++i) {
                VkBool32 supported{};
                check(vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &supported),
                    "present support");
                if (supported && (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                    physical = candidate;
                    open(i);
                    return;
                }
            }
        }
        throw std::runtime_error("no graphics and present queue");
    }

    void open(unsigned family) {
        const float priority = 1;
        VkDeviceQueueCreateInfo q{};
        q.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        q.queueFamilyIndex = family;
        q.queueCount = 1;
        q.pQueuePriorities = &priority;
        const char* extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        VkDeviceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &q;
        info.enabledExtensionCount = 1;
        info.ppEnabledExtensionNames = &extension;
        check(vkCreateDevice(physical, &info, nullptr, &device), "device");
        vkGetDeviceQueue(device, family, 0, &queue);
        VkCommandPoolCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = family;
        check(vkCreateCommandPool(device, &ci, nullptr, &pool), "pool");
        make_targets();
        make_texture();
        make_pipeline();
        for (Frame& frame : frames)
            make_frame(frame);
    }

    void make_view(VkImage image, VkFormat format, VkImageView& out) {
        VkImageViewCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ci.image = image;
        ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ci.format = format;
        ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(device, &ci, nullptr, &out), "image view");
    }

    void make_targets() {
        VkSurfaceCapabilitiesKHR caps{};
        check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "caps");
        extent = caps.currentExtent;
        require(extent.width && extent.height && extent.width != UINT32_MAX, "extent");
        unsigned count = 0;
        check(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr),
            "format count");
        std::vector<VkSurfaceFormatKHR> formats(count);
        check(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data()),
            "formats");
        const auto chosen = std::find_if(formats.begin(), formats.end(), [](auto f) {
            return f.format == VK_FORMAT_R8G8B8A8_UNORM || f.format == VK_FORMAT_B8G8R8A8_UNORM;
        });
        require(chosen != formats.end(), "RGBA swapchain");
        unsigned images = caps.minImageCount + 1;
        if (caps.maxImageCount)
            images = std::min(images, caps.maxImageCount);
        const auto alpha = static_cast<VkCompositeAlphaFlagBitsKHR>(
            caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
        VkSwapchainCreateInfoKHR ci{};
        ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        ci.surface = surface;
        ci.minImageCount = images;
        ci.imageFormat = chosen->format;
        ci.imageColorSpace = chosen->colorSpace;
        ci.imageExtent = extent;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = caps.currentTransform;
        ci.compositeAlpha = alpha;
        ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        ci.clipped = VK_TRUE;
        check(vkCreateSwapchainKHR(device, &ci, nullptr, &swapchain), "swapchain");
        VkAttachmentDescription attachment{};
        attachment.format = chosen->format;
        attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        const VkAttachmentReference colour{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colour;
        VkSubpassDependency dependency{};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        VkRenderPassCreateInfo rp{};
        rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rp.attachmentCount = 1;
        rp.pAttachments = &attachment;
        rp.subpassCount = 1;
        rp.pSubpasses = &subpass;
        rp.dependencyCount = 1;
        rp.pDependencies = &dependency;
        check(vkCreateRenderPass(device, &rp, nullptr, &pass), "pass");
        check(vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr), "image count");
        std::vector<VkImage> buffers(count);
        check(vkGetSwapchainImagesKHR(device, swapchain, &count, buffers.data()), "images");
        targets.resize(count);
        for (unsigned i = 0; i < count; ++i) {
            Target& target = targets[i];
            make_view(buffers[i], chosen->format, target.view);
            VkFramebufferCreateInfo fb{};
            fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fb.renderPass = pass;
            fb.attachmentCount = 1;
            fb.pAttachments = &target.view;
            fb.width = extent.width;
            fb.height = extent.height;
            fb.layers = 1;
            check(vkCreateFramebuffer(device, &fb, nullptr, &target.framebuffer), "framebuffer");
            VkSemaphoreCreateInfo sem{};
            sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            check(vkCreateSemaphore(device, &sem, nullptr, &target.rendered), "rendered");
        }
    }

    void allocate(VkMemoryRequirements needs, VkMemoryPropertyFlags required, VkDeviceMemory& out) {
        VkPhysicalDeviceMemoryProperties properties{};
        vkGetPhysicalDeviceMemoryProperties(physical, &properties);
        unsigned chosen = properties.memoryTypeCount;
        for (unsigned i = 0; i < properties.memoryTypeCount; ++i) {
            const auto flags = properties.memoryTypes[i].propertyFlags;
            if (!(needs.memoryTypeBits & (1u << i)) || (flags & required) != required ||
                (flags &
                    (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT)))
                continue;
            chosen = i;
            if (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                break;
        }
        if (chosen == properties.memoryTypeCount)
            throw std::runtime_error("no memory type for flags " + std::to_string(required) +
                " mask " + std::to_string(needs.memoryTypeBits));
        VkMemoryAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        info.allocationSize = needs.size;
        info.memoryTypeIndex = chosen;
        check(vkAllocateMemory(device, &info, nullptr, &out), "memory");
    }

    void make_texture() {
        VkImageCreateInfo image{};
        image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {side, side, 1};
        image.mipLevels = 1;
        image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        check(vkCreateImage(device, &image, nullptr, &texture), "texture");
        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(device, texture, &needs);
        allocate(needs, 0, storage);
        check(vkBindImageMemory(device, texture, storage, 0), "bind image");
        make_view(texture, image.format, view);
        VkSamplerCreateInfo filter{};
        filter.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        filter.magFilter = VK_FILTER_LINEAR;
        filter.minFilter = VK_FILTER_LINEAR;
        check(vkCreateSampler(device, &filter, nullptr, &sampler), "sampler");
        constexpr auto type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        const VkDescriptorSetLayoutBinding binding{
            0, type, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sl{};
        sl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        sl.bindingCount = 1;
        sl.pBindings = &binding;
        check(vkCreateDescriptorSetLayout(device, &sl, nullptr, &set_layout), "set layout");
        const VkDescriptorPoolSize size{type, 1};
        VkDescriptorPoolCreateInfo dp{};
        dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dp.maxSets = 1;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &size;
        check(vkCreateDescriptorPool(device, &dp, nullptr, &descriptors), "descriptor pool");
        VkDescriptorSetAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        alloc.descriptorPool = descriptors;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &set_layout;
        check(vkAllocateDescriptorSets(device, &alloc, &set), "set");
        const VkDescriptorImageInfo contents{
            sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.descriptorCount = 1;
        write.descriptorType = type;
        write.pImageInfo = &contents;
        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }

    void make_pipeline() {
        const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float)};
        VkPipelineLayoutCreateInfo pl{};
        pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &push;
        check(vkCreatePipelineLayout(device, &pl, nullptr, &layout), "pipeline layout");
        auto compile = [&](const auto& code, VkShaderModule& module, VkShaderStageFlagBits stage) {
            VkShaderModuleCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            ci.codeSize = sizeof(code);
            ci.pCode = code;
            check(vkCreateShaderModule(device, &ci, nullptr, &module), "shader");
            VkPipelineShaderStageCreateInfo result{};
            result.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            result.stage = stage;
            result.module = module;
            result.pName = "main";
            return result;
        };
        const VkPipelineShaderStageCreateInfo shaders[] = {
            compile(vert_vk, vertex, VK_SHADER_STAGE_VERTEX_BIT),
            compile(frag_vk, fragment, VK_SHADER_STAGE_FRAGMENT_BIT)};
        VkPipelineVertexInputStateCreateInfo input{};
        input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo assembly{};
        assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
        const VkRect2D scissor{{0, 0}, extent};
        VkPipelineViewportStateCreateInfo vp{};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1;
        vp.pViewports = &viewport;
        vp.scissorCount = 1;
        vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo samples{};
        samples.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState colour{};
        colour.colorWriteMask = 0xf;
        VkPipelineColorBlendStateCreateInfo blend{};
        blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.attachmentCount = 1;
        blend.pAttachments = &colour;
        VkGraphicsPipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        ci.stageCount = 2;
        ci.pStages = shaders;
        ci.pVertexInputState = &input;
        ci.pInputAssemblyState = &assembly;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &raster;
        ci.pMultisampleState = &samples;
        ci.pColorBlendState = &blend;
        ci.layout = layout;
        ci.renderPass = pass;
        check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline),
            "graphics pipeline");
    }

    void make_frame(Frame& frame) {
        VkCommandBufferAllocateInfo cmd{};
        cmd.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmd.commandPool = pool;
        cmd.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmd.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device, &cmd, &frame.command), "command buffer");
        VkSemaphoreCreateInfo sem{};
        sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        check(vkCreateSemaphore(device, &sem, nullptr, &frame.acquired), "acquired");
        VkFenceCreateInfo fence{};
        fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        check(vkCreateFence(device, &fence, nullptr, &frame.finished), "fence");
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = sizeof(Pixels);
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        check(vkCreateBuffer(device, &info, nullptr, &frame.staging), "staging");
        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(device, frame.staging, &needs);
        allocate(needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, frame.memory);
        check(vkBindBufferMemory(device, frame.staging, frame.memory, 0), "bind staging");
        check(vkMapMemory(device, frame.memory, 0, VK_WHOLE_SIZE, 0, &frame.mapped), "map");
    }

    void replace(Frame& frame, const Pixels& pixels) {
        std::memcpy(frame.mapped, pixels.data(), sizeof(pixels));
        VkMappedMemoryRange modified{};
        modified.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        modified.memory = frame.memory;
        modified.size = VK_WHOLE_SIZE;
        check(vkFlushMappedMemoryRanges(device, 1, &modified), "flush");
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = initialized ? VkAccessFlags(VK_ACCESS_SHADER_READ_BIT) : 0u;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout =
            initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = texture;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        constexpr auto read = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        constexpr auto write = VK_PIPELINE_STAGE_TRANSFER_BIT;
        vkCmdPipelineBarrier(frame.command, initialized ? read : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            write, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {side, side, 1};
        vkCmdCopyBufferToImage(frame.command, frame.staging, texture, barrier.newLayout, 1, &copy);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = barrier.newLayout;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(frame.command, write, read, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        initialized = true;
    }

    void draw(float time, const Pixels* upload) override {
        Frame& frame = frames[next++ % 2];
        constexpr std::uint64_t timeout = 5000000000;
        check(vkWaitForFences(device, 1, &frame.finished, VK_TRUE, timeout), "wait");
        std::uint32_t index = 0;
        const auto acquired = vkAcquireNextImageKHR(
            device, swapchain, timeout, frame.acquired, VK_NULL_HANDLE, &index);
        if (acquired != VK_SUBOPTIMAL_KHR)
            check(acquired, "acquire");
        Target& target = targets.at(index);
        check(vkResetFences(device, 1, &frame.finished), "reset fence");
        const auto cmd = frame.command;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cmd, &begin), "begin");
        if (upload)
            replace(frame, *upload);
        VkRenderPassBeginInfo rp{};
        rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rp.renderPass = pass;
        rp.framebuffer = target.framebuffer;
        rp.renderArea = {{0, 0}, extent};
        vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(
            cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(time), &time);
        vkCmdDraw(cmd, 6, instances, 0, 0);
        vkCmdEndRenderPass(cmd);
        check(vkEndCommandBuffer(cmd), "end");
        const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &frame.acquired;
        submit.pWaitDstStageMask = &wait;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &target.rendered;
        check(vkQueueSubmit(queue, 1, &submit, frame.finished), "submit");
        VkPresentInfoKHR present{};
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &target.rendered;
        present.swapchainCount = 1;
        present.pSwapchains = &swapchain;
        present.pImageIndices = &index;
        const auto shown = vkQueuePresentKHR(queue, &present);
        if (shown != VK_SUBOPTIMAL_KHR)
            check(shown, "present");
    }
};

} // namespace

std::unique_ptr<Renderer> vulkan(ANativeWindow* window) {
    auto result = std::make_unique<VkScene>();
    result->setup(window);
    return result;
}

} // namespace scene
