# Corrections for the upstream 6.3 sample renderer. Never edit the fetched source.
set(source "${backends}/RmlUi_Renderer_VK.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
file(READ "${source}" renderer)
function(renderer_replace before after)
    string(FIND "${renderer}" "${before}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "Review Vulkan renderer compatibility: missing '${before}'")
    endif()
    string(REPLACE "${before}" "${after}" updated "${renderer}")
    set(renderer "${updated}" PARENT_SCOPE)
endfunction()

# Without GPU validation this extension structure has no valid sType.
renderer_replace("info_instance.pNext = &debug_validation_features_ext;"
    "info_instance.pNext = debug_validation_features_ext.sType == VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT ? &debug_validation_features_ext : nullptr;")

# The sample only asserts these conditions in debug builds. Propagate initialization
# failures to the window host instead of dereferencing null dispatch tables.
renderer_replace("Initialize_Instance(std::move(required_extensions));"
    "if (!glad_result) return false; Initialize_Instance(std::move(required_extensions)); if (!m_p_instance) return false;")
renderer_replace("CreateReportDebugCallback();" "if (m_p_instance) CreateReportDebugCallback();")
renderer_replace("m_p_physical_device = selected_physical_device->m_p_physical_device;"
    "if (!selected_physical_device) return; m_p_physical_device = selected_physical_device->m_p_physical_device;")
renderer_replace("Initialize_PhysicalDevice(physical_device_properties);"
    "Initialize_PhysicalDevice(physical_device_properties); if (!m_p_physical_device) return false;")
renderer_replace("Initialize_Surface(create_surface_callback);"
    "Initialize_Surface(create_surface_callback); if (!m_p_surface) return false;")
renderer_replace("Initialize_Device();" "Initialize_Device(); if (!m_p_device) return false;")

# The sample resets the previous fence but submits the next (still signaled)
# one. Geometry retirement and mapped uniforms are shared, so keep only one
# graphics submission in flight, without stalling the presentation queue.
renderer_replace("m_executed_fences[m_semaphore_index_previous]" "m_executed_fences[0]")
renderer_replace("m_executed_fences[m_semaphore_index]" "m_executed_fences[0]")

# Render-finished semaphores are safe to reuse when their image is reacquired,
# not necessarily after a fixed number of frame submissions.
renderer_replace("m_semaphores_finished_render[m_semaphore_index]" "m_semaphores_finished_render[m_image_index]")
renderer_replace("m_swapchain_images.resize(count);" [=[
    while (m_semaphores_finished_render.size() < count) {
        VkSemaphoreCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VkSemaphore semaphore = {};
        if (vkCreateSemaphore(m_p_device, &ci, nullptr, &semaphore) != VK_SUCCESS)
            break;
        m_semaphores_finished_render.push_back(semaphore);
    }
    m_swapchain_images.resize(count);]=])

# Unlike the sample loop, the desktop may not draw again until the next input, so
# let the host retry a missed frame instead of sleeping on an unpresented swapchain.
string(FIND "${renderer}" "void RenderInterface_VK::SetViewport(" begin_viewport)
string(FIND "${renderer}" "bool RenderInterface_VK::Initialize(" end_viewport)
if(begin_viewport LESS 0 OR end_viewport LESS_EQUAL begin_viewport)
    message(FATAL_ERROR "Review the RmlUi viewport implementation before updating")
endif()
string(SUBSTRING "${renderer}" 0 ${begin_viewport} before_viewport)
string(SUBSTRING "${renderer}" ${end_viewport} -1 after_viewport)
set(renderer "${before_viewport}#include \"swapchain.inl\"\n${after_viewport}")
renderer_replace("VkResult status = vkCreateSwapchainKHR(m_p_device, &info, nullptr, &m_p_swapchain);" [=[
    VkSwapchainKHR next = VK_NULL_HANDLE;
    VkResult status = vkCreateSwapchainKHR(m_p_device, &info, nullptr, &next);
    m_p_swapchain = status == VK_SUCCESS ? next : VK_NULL_HANDLE;
    if (status != VK_SUCCESS) {
        m_image_index = status == VK_ERROR_OUT_OF_DATE_KHR ? retryFrame : failedFrame;
        return;
    }]=])
# Only image views, framebuffers and depth storage depend on the extent. RmlUi
# uses dynamic viewport/scissor, so keep the pipelines across same-format resizes.
renderer_replace("CreateRenderPass();" "const bool rebuild = !m_p_render_pass; if (rebuild) CreateRenderPass();")
renderer_replace("Create_Pipelines();" "if (rebuild) Create_Pipelines();")
renderer_replace("m_texture_depthstencil.m_p_vk_image = nullptr;" "m_texture_depthstencil = {};")
renderer_replace("RMLUI_VK_ASSERTMSG(status == VkResult::VK_SUCCESS, \"failed to vkAcquireNextImageKHR (see status)\");" [=[
    if (status == VK_ERROR_OUT_OF_DATE_KHR) {
        m_image_index = retryFrame;
        return;
    }
    if ((status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) || m_image_index >= m_semaphores_finished_render.size()) {
        m_image_index = failedFrame;
        return;
    }]=])
renderer_replace("Wait();\n\n\tUpdate_PendingForDeletion_Textures_By_Frames();" [=[Wait();
    if (!IsSwapchainValid()) return;
    Update_PendingForDeletion_Textures_By_Frames();]=])
renderer_replace("RecreateSwapchain();" "if (status == VK_ERROR_OUT_OF_DATE_KHR) m_image_index = retryFrame;")
renderer_replace("RMLUI_VK_ASSERTMSG(status == VK_SUCCESS, \"failed to vkQueuePresentKHR\");"
    "m_image_index = failedFrame;")
renderer_replace("m_memory_pool.Initialize(kVideoMemoryForAllocation," "m_memory_pool.Initialize(4 * kVideoMemoryForAllocation,")
# The allocator reserves 32 MB and then doubles for every block, and on integrated GPUs that
# is process memory. With small blocks the window-sized images get allocations of their own,
# which a resize returns at once.
renderer_replace("info.pVulkanFunctions = &vulkanFunctions;"
    "info.pVulkanFunctions = &vulkanFunctions; info.preferredLargeHeapBlockSize = 16 * 1024 * 1024;")
# The sample renders with one sample per pixel, which leaves every rounded corner
# jagged. Render into a multisample target (the host picks 2x or 4x, both guaranteed
# by the spec) and resolve on present.
set(samples "static_cast<VkSampleCountFlagBits>(nlVulkanSamples)")
renderer_replace("info_multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;"
    "info_multisample.rasterizationSamples = ${samples};")
renderer_replace("VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;"
    "VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; info.samples = ${samples};")
# Only the stencil is used (the depth test is off), so prefer a buffer without depth.
renderer_replace("Rml::Array<VkFormat, 5> formats = {VK_FORMAT_D32_SFLOAT_S8_UINT,"
    "Rml::Array<VkFormat, 6> formats = {VK_FORMAT_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT,")
renderer_replace("info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;"
    "info.subresourceRange.aspectMask = info.format == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;")
renderer_replace("clear_attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;"
    "clear_attachment.aspectMask = Get_SupportedDepthFormat() == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;")
renderer_replace("Create_DepthStencilImageViews();" "Create_DepthStencilImageViews(); CreateMultisampleTarget(m_p_device, m_p_allocator, m_swapchain_format.format, m_width, m_height);")
renderer_replace("Rml::Array<VkImageView, 2> attachments;" "Rml::Array<VkImageView, 3> attachments;")
renderer_replace("attachments[0] = p_view;" "attachments[0] = multisample.view; attachments[2] = p_view;")
renderer_replace("m_texture_depthstencil.m_p_vk_image_view = nullptr;"
    "m_texture_depthstencil.m_p_vk_image_view = nullptr; DestroyMultisampleTarget(m_p_device, m_p_allocator);")
renderer_replace("Rml::Array<VkAttachmentDescription, 2> attachments = {};"
    "Rml::Array<VkAttachmentDescription, 3> attachments = {};")
renderer_replace("attachments[1].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;" [=[
attachments[1].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    attachments[2] = attachments[0];
    attachments[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].samples = static_cast<VkSampleCountFlagBits>(nlVulkanSamples);
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].samples = static_cast<VkSampleCountFlagBits>(nlVulkanSamples);
    const VkAttachmentReference resolve{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};]=])
renderer_replace("subpass.pResolveAttachments = nullptr;" "subpass.pResolveAttachments = &resolve;")
# Declared where the call sites are member functions of the renderer.
string(REPLACE "void RenderInterface_VK::CreateSwapchainFrameBuffers("
    "#include \"multisample.inl\"\nvoid RenderInterface_VK::CreateSwapchainFrameBuffers(" renderer "${renderer}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/renderer.cpp" CONTENT "#include <stdexcept>\nint nlVulkanSamples = 4;\n${renderer}")
