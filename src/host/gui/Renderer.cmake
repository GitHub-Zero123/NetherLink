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

# Acquisition can fail during a live resize before WM_SIZE has arrived.
renderer_replace("RMLUI_VK_ASSERTMSG(status == VkResult::VK_SUCCESS, \"failed to vkAcquireNextImageKHR (see status)\");" [=[
    if (status == VK_ERROR_OUT_OF_DATE_KHR) {
        RecreateSwapchain();
        m_image_index = UINT32_MAX;
        return;
    }
    if ((status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) || m_image_index >= m_semaphores_finished_render.size()) {
        m_image_index = UINT32_MAX - 1;
        return;
    }]=])
renderer_replace("Wait();\n\n\tUpdate_PendingForDeletion_Textures_By_Frames();" [=[Wait();
    if (m_image_index == UINT32_MAX) return;
    if (m_image_index == UINT32_MAX - 1) throw std::runtime_error("Vulkan swapchain unavailable");
    Update_PendingForDeletion_Textures_By_Frames();]=])
renderer_replace("m_memory_pool.Initialize(kVideoMemoryForAllocation," "m_memory_pool.Initialize(4 * kVideoMemoryForAllocation,")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/renderer.cpp" CONTENT "#include <stdexcept>\n${renderer}")
