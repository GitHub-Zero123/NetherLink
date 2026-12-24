// Included in the generated RmlUi Vulkan translation unit (see Renderer.cmake).
// The multisample colour target that each frame renders into before resolving to the swapchain.
namespace {
    struct MultisampleTarget {
        VkImage       image      = VK_NULL_HANDLE;
        VkImageView   view       = VK_NULL_HANDLE;
        VmaAllocation allocation = {};
    } multisample; // the desktop owns exactly one renderer

    void CreateMultisampleTarget(VkDevice device, VmaAllocator allocator, VkFormat format, int width, int height) {
        VkImageCreateInfo image{};
        image.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        image.imageType   = VK_IMAGE_TYPE_2D;
        image.format      = format;
        image.extent      = {static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1};
        image.mipLevels   = 1;
        image.arrayLayers = 1;
        image.samples     = static_cast<VkSampleCountFlagBits>(nlVulkanSamples);
        image.tiling      = VK_IMAGE_TILING_OPTIMAL;
        image.usage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
        VmaAllocationCreateInfo memory{};
        memory.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateImage(allocator, &image, &memory, &multisample.image, &multisample.allocation, nullptr)
            != VK_SUCCESS)
            throw std::runtime_error("Cannot allocate the Vulkan multisample target");

        VkImageViewCreateInfo view{};
        view.sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image            = multisample.image;
        view.viewType         = VK_IMAGE_VIEW_TYPE_2D;
        view.format           = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device, &view, nullptr, &multisample.view) != VK_SUCCESS)
            throw std::runtime_error("Cannot create the Vulkan multisample view");
    }

    void DestroyMultisampleTarget(VkDevice device, VmaAllocator allocator) {
        if (!multisample.image) return;
        vkDestroyImageView(device, multisample.view, nullptr);
        vmaDestroyImage(allocator, multisample.image, multisample.allocation);
        multisample = {};
    }
} // namespace
