// Included in the generated RmlUi Vulkan translation unit, not a second renderer.
// Reserve two values outside the swapchain image range for the result of a frame.
namespace {
    constexpr uint32_t retryFrame  = UINT32_MAX;
    constexpr uint32_t failedFrame = UINT32_MAX - 1;
} // namespace

bool RenderInterface_VK::IsSwapchainValid() {
    if (m_image_index == failedFrame) throw std::runtime_error("Vulkan could not present the desktop window");
    return m_p_swapchain && m_image_index != retryFrame;
}

void RenderInterface_VK::SetViewport(int width, int height) {
    if (width <= 0 || height <= 0) return;
    m_width                 = width;
    m_height                = height;
    const VkExtent2D extent = GetValidSurfaceExtent();
    if (!extent.width || !extent.height) {
        m_image_index = retryFrame;
        return;
    }
    m_width           = int(extent.width);
    m_height          = int(extent.height);
    const auto old    = m_p_swapchain;
    const auto format = m_swapchain_format.format;
    if (old && vkDeviceWaitIdle(m_p_device) != VK_SUCCESS)
        throw std::runtime_error("Vulkan device unavailable during resize");

    // Destroy before creating. Handing the old chain over as oldSwapchain keeps its images
    // alive inside some drivers (Intel), which grew the process by hundreds of MB after a
    // few maximizes. The host draws right after this, so the gap is one frame at most.
    if (old) {
        DestroySwapchainFrameBuffers();
        vkDestroySwapchainKHR(m_p_device, old, nullptr);
        m_p_swapchain = VK_NULL_HANDLE;
    }
    Initialize_Swapchain(extent);
    if (m_p_render_pass && format != m_swapchain_format.format) {
        Destroy_Pipelines();
        DestroyRenderPass();
    }
    if (!m_p_swapchain) return;
    CreateResourcesDependentOnSize(extent);
    m_image_index = 0;
}

void RenderInterface_VK::RecreateSwapchain() { SetViewport(m_width, m_height); }
