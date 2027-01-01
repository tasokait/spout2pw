#define _GNU_SOURCE /* dl_iterate_phdr */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pipewire/stream.h>
#include <pipewire/pipewire.h>
#include <spa/utils/hook.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>
#include <spa/param/video/raw-utils.h>
#include <spa/param/format-utils.h>
#include <spa/param/peer.h>
#include <spa/param/peer-utils.h>
#include <drm/drm_fourcc.h>

#include "spout2pw_unix.h"
#include <vulkan/vulkan_core.h>
#include <ntstatus.h>
#include "wine/server.h"

#define API_VERSION VK_API_VERSION_1_0
// #define HAVE_VK_1_1
// #define HAVE_VK_1_2

#define D3DFMT_A8R8G8B8 21
#define D3DFMT_X8R8G8B8 22

#define DXGI_FORMAT_R32G32B32A32_FLOAT 2
#define DXGI_FORMAT_R16G16B16A16_FLOAT 10
#define DXGI_FORMAT_R16G16B16A16_UNORM 11
#define DXGI_FORMAT_R16G16B16A16_SNORM 13
#define DXGI_FORMAT_R10G10B10A2_UNORM 24
#define DXGI_FORMAT_R8G8B8A8_UNORM 28
#define DXGI_FORMAT_R8G8B8A8_UNORM_SRGB 29
#define DXGI_FORMAT_R8G8B8A8_SNORM 31
#define DXGI_FORMAT_B8G8R8A8_UNORM 87
#define DXGI_FORMAT_B8G8R8X8_UNORM 88

#define D3D11_BIND_SHADER_RESOURCE 0x8
#define D3D11_BIND_RENDER_TARGET 0x20
#define D3D11_BIND_UNORDERED_ACCESS 0x80

static struct startup_params startup_params = {0};
char *wine_ver;
char *driver_legacy;
char *sleep_dur;

struct vkctx{
    VkDevice device;
    VkQueue queue;
    uint32_t queueFamilyIndex;
    VkCommandPool commandPool;
    uint32_t preferredMemoryTypeBits;
    PFN_vkGetMemoryFdPropertiesKHR vkGetMemoryFdPropertiesKHR;
    PFN_vkGetImageMemoryRequirements2KHR vkGetImageMemoryRequirements2KHR;
    PFN_vkGetMemoryFdKHR vkGetMemoryFdKHR;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT vkGetImageDrmFormatModifierPropertiesEXT;

    VkCommandBuffer cmbuf;
    VkImageMemoryBarrier barriers[2];
    VkImageMemoryBarrier after;
    VkSubmitInfo submitInfo;
    VkFence fence;

    VkImage pwimage;
    VkDeviceMemory pwmemory;

    VkDeviceMemory dxmemory;
    VkImage dximage;
};

struct producer_ctx {
    void *receiver;
    struct source_info *info;
    struct pw_stream *stream;
    struct spa_video_info_raw format;
    struct pw_buffer *buffer;
    struct pw_main_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct spa_source *reneg_event;
    struct spa_source *quit_event;
    struct spa_hook listener;
    struct spa_source *reconnect_event;
    struct spa_source *frame_event;

    //DXVK does not advertise VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT on shared vulkan objects, so driver metadata is not possible to be exported to do true no-copy
    struct vkctx vk;
    bool buffer_configured;
    bool is_streaming;
    bool is_destroying;
    bool quit;
    bool update;
};
typedef UINT D3DKMT_HANDLE;
struct d3dkmt_object
{
    enum d3dkmt_type    type;           /* object type */
    D3DKMT_HANDLE       local;          /* object local handle */
    D3DKMT_HANDLE       global;         /* object global handle */
    BOOL                shared;         /* object is shared using nt handles */
    HANDLE              handle;         /* internal handle of the server object */
};

struct pw_consumer {
    struct pw_consumer_shared shared_data;
    uint32_t id;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_video_info_raw format;
    //obs only exports with opengl modifier, in which modifiers are not supported by winevulkan driver atm, so there is no way to translate this into directx, so the best way atm, is to get both dx and pw vulkan images, and do a gpu copy from pwimage into dximage.
    struct vkctx vk;
    bool is_initialized;
    bool is_destroying;
    bool is_changed;
    struct pw_consumer *next;
};

struct pwlistener {
    struct pw_main_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook registry_listener;
    struct pw_consumer *consumers;
} clisten;

static VkFormat spa_to_vk(enum spa_video_format spa){
    switch(spa){
        case SPA_VIDEO_FORMAT_RGBx:
        case SPA_VIDEO_FORMAT_RGBA:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case SPA_VIDEO_FORMAT_BGRx:
        case SPA_VIDEO_FORMAT_BGRA:
            return VK_FORMAT_B8G8R8A8_UNORM;
        case SPA_VIDEO_FORMAT_xRGB:
        case SPA_VIDEO_FORMAT_ARGB:
        case SPA_VIDEO_FORMAT_xBGR:
        case SPA_VIDEO_FORMAT_ABGR:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case SPA_VIDEO_FORMAT_RGB:
            return VK_FORMAT_R8G8B8_UNORM;
        case SPA_VIDEO_FORMAT_BGR:
            return VK_FORMAT_B8G8R8_UNORM;
        case SPA_VIDEO_FORMAT_xRGB_210LE:
        case SPA_VIDEO_FORMAT_ARGB_210LE:
        case SPA_VIDEO_FORMAT_BGRx_102LE:
        case SPA_VIDEO_FORMAT_BGRA_102LE:
            return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        case SPA_VIDEO_FORMAT_xBGR_210LE:
        case SPA_VIDEO_FORMAT_ABGR_210LE:
        case SPA_VIDEO_FORMAT_RGBx_102LE:
        case SPA_VIDEO_FORMAT_RGBA_102LE:
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case SPA_VIDEO_FORMAT_ARGB64:
            return VK_FORMAT_R16G16B16A16_UNORM;
        case SPA_VIDEO_FORMAT_RGBA_F16:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case SPA_VIDEO_FORMAT_RGBA_F32:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static enum spa_video_format vk_to_spa(VkFormat format){
    switch (format) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            return SPA_VIDEO_FORMAT_RGBA;
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            return SPA_VIDEO_FORMAT_BGRA;
        case VK_FORMAT_R8G8B8_UNORM:
            return SPA_VIDEO_FORMAT_RGB;
        case VK_FORMAT_B8G8R8_UNORM:
            return SPA_VIDEO_FORMAT_BGR;
        case VK_FORMAT_R5G6B5_UNORM_PACK16:
            return SPA_VIDEO_FORMAT_RGB16;
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            return SPA_VIDEO_FORMAT_ARGB_210LE;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            return SPA_VIDEO_FORMAT_ABGR_210LE;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return SPA_VIDEO_FORMAT_RGBA_F16;
        case VK_FORMAT_R32G32B32A32_SFLOAT:
            return SPA_VIDEO_FORMAT_RGBA_F32;
        case VK_FORMAT_R8_UNORM:
            return SPA_VIDEO_FORMAT_GRAY8;
        case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
            return SPA_VIDEO_FORMAT_NV12;
        case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM:
            return SPA_VIDEO_FORMAT_I420;
        case VK_FORMAT_G8B8G8R8_422_UNORM:
            return SPA_VIDEO_FORMAT_YUY2;
        case VK_FORMAT_B8G8R8G8_422_UNORM:
            return SPA_VIDEO_FORMAT_UYVY;
        default:
            return SPA_VIDEO_FORMAT_UNKNOWN;
    }
}

static const char *const appName = "Spout2Pw";
static const char *const instanceExtensionNames[] = {
    "VK_EXT_debug_utils",

#ifndef HAVE_VK_1_1
    "VK_KHR_get_physical_device_properties2",
    "VK_KHR_external_memory_capabilities",
    "VK_KHR_external_semaphore_capabilities",
#endif
};

static const char *const deviceExtensionNames[] = {

#ifndef HAVE_VK_1_1
    "VK_KHR_external_memory",
    "VK_KHR_maintenance1",
    "VK_KHR_bind_memory2",
    "VK_KHR_sampler_ycbcr_conversion",
    "VK_KHR_get_memory_requirements2",
    "VK_KHR_external_semaphore",
#endif
#ifndef HAVE_VK_1_2
    "VK_KHR_image_format_list",
#endif

    "VK_KHR_external_semaphore_fd",
    "VK_KHR_external_memory_fd",
    "VK_EXT_external_memory_dma_buf",
    "VK_EXT_image_drm_format_modifier",
};
static const char *const layerNames[] = {"VK_LAYER_KHRONOS_validation"};
static VkInstance instance = VK_NULL_HANDLE;
static VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
static VkPhysicalDevice physDevice = VK_NULL_HANDLE;

static VkBool32 vulkan_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
               VkDebugUtilsMessageTypeFlagsEXT type,
               const VkDebugUtilsMessengerCallbackDataEXT *callbackData,
               void *userData) {

    const char *cls = "unknown";

    switch (type) {
    case VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT:
        cls = "general";
        break;
    case VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT:
        cls = "validation";
        break;
    case VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT:
        cls = "performance";
        break;
    }

    switch (severity) {
    case VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT:
        TRACE("%s(verbose): %s\n", cls, callbackData->pMessage);
        break;
    default:
    case VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT:
        TRACE("%s: %s\n", cls, callbackData->pMessage);
        break;
    case VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT:
        WARN("%s: %s\n", cls, callbackData->pMessage);
        break;
    case VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT:
        ERR("%s: %s\n", cls, callbackData->pMessage);
        break;
    }

    return 0;
}
/*static inline void server_log(const char* logtype,const char* fmt,...){
    va_list arg;
    char _buf[512];
    int __len = snprintf(_buf,sizeof(_buf),"[spout2pw:%s]",logtype);
    va_start(arg, fmt);
    int _len = vsnprintf(_buf + __len, sizeof(_buf) - __len,fmt, arg);
    va_end(arg);
    if (_len > 0) {
        write(2, _buf, _len + __len);
        fsync(2);
    }
}*/

static NTSTATUS create_vkdevice(struct vkctx *vk){
    VkResult res;
    uint32_t queueFamilyCount;
    vkGetPhysicalDeviceQueueFamilyProperties(physDevice, &queueFamilyCount, NULL);

    VkQueueFamilyProperties queueFamilies[queueFamilyCount];
    vkGetPhysicalDeviceQueueFamilyProperties(physDevice, &queueFamilyCount, queueFamilies);

    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        if ((queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            vk->queueFamilyIndex = i;
            break;
        }
    }

    float priority = 1;

    VkDeviceQueueCreateInfo queueCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->queueFamilyIndex,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };

    VkDeviceCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCreateInfo,
        .enabledExtensionCount =
            sizeof(deviceExtensionNames) / sizeof(const char *),
        .ppEnabledExtensionNames = deviceExtensionNames,
    };

    uint32_t deviceLayerCount;
    if((res = vkEnumerateDeviceLayerProperties(physDevice, &deviceLayerCount, NULL)) != VK_SUCCESS) {
        ERR("vulkan properties enumeration failed %i\n", res);
        return STATUS_UNSUCCESSFUL;
    }

    VkLayerProperties *layerProperties = malloc(deviceLayerCount * sizeof(VkLayerProperties));
    if((res = vkEnumerateDeviceLayerProperties(physDevice, &deviceLayerCount, layerProperties)) != VK_SUCCESS) {
        free(layerProperties);
        ERR("vulkan device enumeration failed %i\n", res);
        return STATUS_UNSUCCESSFUL;
    }

    TRACE("finding device layer\n");
    size_t foundLayers = 0;

    for (uint32_t i = 0; i < deviceLayerCount; i++) {
        for (size_t j = 0; j < sizeof(layerNames) / sizeof(const char *); j++) {
            if (strcmp(layerProperties[i].layerName, layerNames[j]) == 0) {
                foundLayers++;
            }
        }
    }

    free(layerProperties);

    if (foundLayers >= sizeof(layerNames) / sizeof(const char *)) {
        createInfo.enabledLayerCount =
            sizeof(layerNames) / sizeof(const char *);
        createInfo.ppEnabledLayerNames = layerNames;
    }

    uint32_t count = 0;
    if((res = vkEnumerateDeviceExtensionProperties(physDevice, NULL, &count, NULL)) != VK_SUCCESS) {
        ERR("vulkan first extension enumeration failed %i\n", res);
        return STATUS_UNSUCCESSFUL;
    }
    VkExtensionProperties *ext_props = malloc(sizeof(VkExtensionProperties) * count);
    if((res = vkEnumerateDeviceExtensionProperties(physDevice, NULL, &count, ext_props)) != VK_SUCCESS) {
        free(ext_props);
        ERR("vulkan second extension enumeration failed %i\n", res);
        return STATUS_UNSUCCESSFUL;
    }

    for (int i = 0; i < ARRAY_SIZE(deviceExtensionNames); i++) {
        bool found = false;
        for (int j = 0; j < count; j++) {
            if (!strcmp(deviceExtensionNames[i],
                        ext_props[j].extensionName)) {
                found = 1;
                break;
            }
        }
        if (!found) {
            ERR("Missing Vulkan device extension: %s", deviceExtensionNames[i]);
            free(ext_props);
            return STATUS_NOT_SUPPORTED;
        }
    }
    free(ext_props);

    if((res = vkCreateDevice(physDevice, &createInfo, NULL, &vk->device)) != VK_SUCCESS) {
        ERR("could not create vkdevice %i\n", res);
        return STATUS_UNSUCCESSFUL;
    }

    vk->vkGetImageMemoryRequirements2KHR = (PFN_vkGetImageMemoryRequirements2KHR)vkGetDeviceProcAddr(vk->device, "vkGetImageMemoryRequirements2");

    if (!vk->vkGetImageMemoryRequirements2KHR)
        vk->vkGetImageMemoryRequirements2KHR = (PFN_vkGetImageMemoryRequirements2KHR)vkGetDeviceProcAddr(vk->device, "vkGetImageMemoryRequirements2KHR");

    vk->vkGetMemoryFdPropertiesKHR = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(vk->device, "vkGetMemoryFdPropertiesKHR");
    vk->vkGetMemoryFdKHR = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(vk->device, "vkGetMemoryFdKHR");
    vk->vkGetImageDrmFormatModifierPropertiesEXT = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(vk->device, "vkGetImageDrmFormatModifierPropertiesEXT");
    TRACE("got the function adderesses\n");
    vkGetDeviceQueue(vk->device, vk->queueFamilyIndex, 0, &vk->queue);

    {
        VkCommandPoolCreateInfo createInfo = {0};
        createInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        createInfo.queueFamilyIndex = vk->queueFamilyIndex;
        createInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

        if((res = vkCreateCommandPool(vk->device, &createInfo, NULL, &vk->commandPool)) != VK_SUCCESS) {
            ERR("could not create command pool %i\n", res);
            vkDestroyDevice(vk->device,NULL);
            return STATUS_FATAL_APP_EXIT;
        }
    }
    {
        VkPhysicalDeviceMemoryProperties memoryProperties;

        vkGetPhysicalDeviceMemoryProperties(physDevice, &memoryProperties);

        vk->preferredMemoryTypeBits = 0;
        for (int i = 0; i < memoryProperties.memoryTypeCount; i++) {
            if (memoryProperties.memoryTypes[i].propertyFlags &
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                vk->preferredMemoryTypeBits |= 1L << i;
        }
    }
    TRACE("got the type bit\n");
    return STATUS_SUCCESS;
}

static NTSTATUS make_blit_ready(struct vkctx *vk, VkImage source, VkImage destination,int32_t width, int32_t height, BOOL sameformat){
    VkResult res;

    VkCommandBufferAllocateInfo bufallocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->commandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    TRACE("allocating blit command buffer...\n");
    if((res = vkAllocateCommandBuffers(vk->device, &bufallocInfo, &(vk->cmbuf))) != VK_SUCCESS){
        ERR("ALLocating command buffer failed %i\n", res);
        return STATUS_UNSUCCESSFUL;
    }
    vk->barriers[0] = (VkImageMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = source,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1
        }
    };
    vk->barriers[1] = (VkImageMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = destination,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1
        }
    };
    vk->after = (VkImageMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = destination,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1
        }
    };
    vk->submitInfo = (VkSubmitInfo){
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &(vk->cmbuf),
    };
    VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 0
    };
    VkFenceCreateInfo fenceInfo = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = 0,
    };
    if((res = vkCreateFence(vk->device, &fenceInfo, NULL, &(vk->fence))) != VK_SUCCESS){
        ERR("Creating fence failed %i\n", res);
        return STATUS_UNSUCCESSFUL;
    }
    vkGetDeviceQueue(vk->device, vk->queueFamilyIndex , 0, &(vk->queue));
    if((res = vkBeginCommandBuffer(vk->cmbuf, &beginInfo)) != VK_SUCCESS){
        ERR("pipewire vulkan begin command buffer failed: %d\n", res);
        goto err;
    }
    vkCmdPipelineBarrier(vk->cmbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, vk->barriers);
    if(sameformat){
        //has less blit overhead, but only works if the source and destination have the same color format
        VkImageCopy region = {
            .srcSubresource = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1
            },
            .dstOffset = {0, 0, 0},
            .extent = {width, height, 1}
        };
        vkCmdCopyImage(vk->cmbuf, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1, &region);
    }else{
        VkImageBlit blit = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets = {{0, 0, 0}, { width, height, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets = {{0, 0, 0}, { width, height, 1}},
        };
        vkCmdBlitImage(vk->cmbuf, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1, &blit, VK_FILTER_NEAREST);
    }
    vkCmdPipelineBarrier(vk->cmbuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &vk->after);
    if((res = vkEndCommandBuffer(vk->cmbuf)) != VK_SUCCESS){
        ERR("pipewire vulkan end command buffer failed: %d\n", res);
        goto err;
    }

    return STATUS_SUCCESS;

    err:
    vkDestroyCommandPool(vk->device, vk->commandPool, NULL);
    return STATUS_UNSUCCESSFUL;
}

static void consumer_on_process(void *userdata){
    struct pw_consumer *context = userdata;
    if(context->is_destroying || !context->is_initialized)
        return;
    struct pw_buffer *buffer = pw_stream_dequeue_buffer(context->stream);
    if (buffer)
        pw_stream_queue_buffer(context->stream, buffer);

    vkResetFences(context->vk.device, 1, &context->vk.fence);
    vkQueueSubmit(context->vk.queue, 1, &(context->vk.submitInfo), context->vk.fence);
    vkWaitForFences(context->vk.device, 1, &context->vk.fence, VK_TRUE, UINT64_MAX);
}

static void consumer_on_param_changed(void *data, uint32_t id, const struct spa_pod *param){
    TRACE("parameter negotiation begins, %d\n", id);
    struct pw_consumer *context = data;

    if(context->is_destroying)
        return;
    if(!param || id != SPA_PARAM_Format || spa_format_video_raw_parse(param, &context->format) < 0)
        return;

    TRACE("setting the buffer for negotiation\n");
    if(context->shared_data.width != context->format.size.width || context->shared_data.height != context->format.size.height || context->shared_data.modifier != context->format.modifier){
        context->shared_data.width = context->format.size.width;
        context->shared_data.height = context->format.size.height;
        context->shared_data.modifier = context->format.modifier;
        context->is_changed = true;
    }

    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[2];
    TRACE("spa pod building in param changed\n");
    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(1, 1, 8),
        SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_DmaBuf),
        0);

    TRACE("updating stream parameters\n");
    pw_stream_update_params(context->stream, params, 1);
}

static void consumer_on_remove_buffer(void *data, struct pw_buffer *pwbuf){
    struct pw_consumer *context = data;

    if (context->is_initialized){
        struct receiver_params params = {
            .dispatch = {.callback = startup_params.destroy_spout_sender},
            .receiver = &(context->shared_data),
        };
        void *ret_ptr = NULL;
        ULONG ret_len = 0;
        KeUserDispatchCallback(&params.dispatch, sizeof(params), &ret_ptr,&ret_len);
        TRACE("Destroyed the spout sender\n");
        vkFreeCommandBuffers(context->vk.device, context->vk.commandPool, 1, &(context->vk.cmbuf));
        vkDestroyFence(context->vk.device, context->vk.fence, NULL);
        vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
        vkFreeMemory(context->vk.device, context->vk.pwmemory, NULL);
        if(context->shared_data.type){
            vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
            vkFreeMemory(context->vk.device, context->vk.dxmemory, NULL);
            context->shared_data.dxfd = -1;
        }
        close(context->shared_data.ownfd);
        context->shared_data.pwfd = -1;
        context->shared_data.vkfd = -1;
        context->shared_data.ownfd = -1;
        context->is_initialized = false;
    }
    TRACE("buffer data destroyed\n");
}

static void consumer_on_add_buffer(void *data, struct pw_buffer *pwbuf){
    TRACE("buffer initialization of pw consumer\n");
    struct pw_consumer *context = data;
    if(pwbuf->buffer->datas[0].type != SPA_DATA_DmaBuf || (!context->is_changed && (fcntl(context->shared_data.pwfd, F_GETFD) != -1 || errno != EBADF)))
        return;

    if(context->is_initialized){
        consumer_on_remove_buffer(data, pwbuf);
    }

    context->shared_data.pwfd = pwbuf->buffer->datas[0].fd;
    context->shared_data.ownfd = dup(context->shared_data.pwfd); //copy pipewire fd into ownfd, so we can have our own fd that we can control
    context->shared_data.vkfd = dup(context->shared_data.ownfd); //copy ownfd into vkfd, so vulkan have its own fd, without disrupting anything
    //none of above duplicates are cpu texture copy or gpu texture copy, it is the copy of file descriptor that represents the texture, the reason being, having more control!
    context->shared_data.stride = pwbuf->buffer->datas[0].chunk->stride;
    context->shared_data.offset = pwbuf->buffer->datas[0].chunk->offset;

    TRACE("DMA-BUF ready for Vulkan: fd=%d %ux%u mod=0x%lx stride=%d\n", context->shared_data.pwfd, context->shared_data.width, context->shared_data.height, (unsigned long)context->shared_data.modifier, context->shared_data.stride);

    VkResult res;
    VkSubresourceLayout pw_layout = {
        .offset = context->shared_data.offset,
        .size = 0,
        .rowPitch = context->shared_data.stride,
        .arrayPitch = 0,
        .depthPitch = 0,
    };
    VkImageDrmFormatModifierExplicitCreateInfoEXT pw_drm_mod = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .pNext = NULL,
        .drmFormatModifier = context->shared_data.modifier,
        .drmFormatModifierPlaneCount = 1,
        .pPlaneLayouts = &pw_layout,
    };

    VkExternalMemoryImageCreateInfo pw_ext_img = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &pw_drm_mod,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };

    VkImageCreateInfo pw_img_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &pw_ext_img,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = spa_to_vk(context->format.format),
        .extent = { context->shared_data.width, context->shared_data.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    if((res = vkCreateImage(context->vk.device, &pw_img_info, NULL, &(context->vk.pwimage))) != VK_SUCCESS){
        close(context->shared_data.vkfd);
        ERR("pipewire vulkan image creation failed: %d\n", res);
        goto err_close;
    }

    VkMemoryDedicatedRequirements pw_dedicated_reqs = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
    };

    VkMemoryRequirements2 pw_mem_reqs2 = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
        .pNext = &pw_dedicated_reqs,
    };
    VkImageMemoryRequirementsInfo2 pw_img_reqs_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
        .image = context->vk.pwimage,
    };
    vkGetImageMemoryRequirements2(context->vk.device, &pw_img_reqs_info, &pw_mem_reqs2);
    TRACE("got vulkan memory requirements\n");

    VkMemoryFdPropertiesKHR pw_fd_props = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
    };

    if((res = context->vk.vkGetMemoryFdPropertiesKHR(context->vk.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, context->shared_data.vkfd,&pw_fd_props)) != VK_SUCCESS){
        close(context->shared_data.vkfd);
        ERR("pipewire vulkan getting fd properties failed: %d\n", res);
        goto err_close;
    }
    uint32_t memoryTypeIndex = UINT32_MAX;
    uint32_t typeBits = pw_mem_reqs2.memoryRequirements.memoryTypeBits & pw_fd_props.memoryTypeBits;
    VkPhysicalDeviceMemoryProperties mem_props;
    vkGetPhysicalDeviceMemoryProperties(physDevice, &mem_props);
    TRACE("got vulkan memory properties\n");

    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) == 0)
            continue;

        if (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            memoryTypeIndex = i;
            break;
        }

        if (memoryTypeIndex == UINT32_MAX)
            memoryTypeIndex = i;
    }
    VkMemoryDedicatedAllocateInfo pw_dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = context->vk.pwimage,
        .buffer = VK_NULL_HANDLE,
    };
    VkImportMemoryFdInfoKHR pw_import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = &pw_dedicated,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = context->shared_data.vkfd,
    };
    VkMemoryAllocateInfo pw_alloc_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &pw_import,
        .allocationSize = pw_mem_reqs2.memoryRequirements.size,
        .memoryTypeIndex = memoryTypeIndex,
    };
    if((res = vkAllocateMemory(context->vk.device, &pw_alloc_info, NULL, &(context->vk.pwmemory))) != VK_SUCCESS){
        vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
        close(context->shared_data.vkfd);
        ERR("pipewire vulkan memory allocation failed: %d\n", res);
        goto err_close;
    }
    TRACE("allocated vulkan memory\n");
    if((res = vkBindImageMemory(context->vk.device, context->vk.pwimage, context->vk.pwmemory, 0)) != VK_SUCCESS){
        ERR("pipewire vulkan memory binding failed: %d\n", res);
        goto err_pw_close;
    }
    TRACE("binded vulkan image memory\n");

    struct receiver_params params = {
        .dispatch = {.callback = startup_params.create_spout_sender},
        .receiver = &(context->shared_data),
    };
    TRACE("calling spout sender creation on pe side\n");
    void *ret_ptr = NULL;
    ULONG ret_len = 0;
    KeUserDispatchCallback(&params.dispatch, sizeof(params), &ret_ptr,&ret_len);
    //TODO: error handle based on callback response
    TRACE("spout sender creation was successful, attempting to import it...\n");

    if(context->shared_data.type){
        VkExternalMemoryImageCreateInfo dx_ext_img = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
        };
        VkImageCreateInfo dx_img_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &dx_ext_img,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM,
            .extent = {context->shared_data.width, context->shared_data.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
        };

        TRACE("dx image creation...\n");
        if((res = vkCreateImage(context->vk.device, &dx_img_info, NULL, &(context->vk.dximage))) != VK_SUCCESS){
            //TODO: signalling to PE side to remove the dx texture
            ERR("vulkan image creation allocation failed: %d\n", res);
            goto err_pw_close;
        }
        const VkImageMemoryRequirementsInfo2 dx_img_reqs_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
            .image = context->vk.dximage,
        };
        VkMemoryRequirements2 dx_mem_reqs = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
        };

        context->vk.vkGetImageMemoryRequirements2KHR(context->vk.device, &dx_img_reqs_info, &dx_mem_reqs);

        VkImportMemoryFdInfoKHR dx_import = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
            .fd = context->shared_data.dxfd,
        };

        uint32_t dx_memory_type_bits = dx_mem_reqs.memoryRequirements.memoryTypeBits;

        if (context->vk.preferredMemoryTypeBits & dx_memory_type_bits)
            dx_memory_type_bits &= context->vk.preferredMemoryTypeBits;

        VkMemoryAllocateInfo dx_alloc_info = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &dx_import,
            .allocationSize = dx_mem_reqs.memoryRequirements.size,
            .memoryTypeIndex = ffs(dx_memory_type_bits) - 1,
        };

        TRACE("dx memory allocation...\n");
        if((res = vkAllocateMemory(context->vk.device, &dx_alloc_info, NULL, &(context->vk.dxmemory))) != VK_SUCCESS){
            vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
            ERR("dx vulkan memory allocation failed: %d\n", res);
            goto err_pe_close;
        }
        TRACE("dx memory binding...\n");
        if((res = vkBindImageMemory(context->vk.device, context->vk.dximage, context->vk.dxmemory, 0)) != VK_SUCCESS){
            ERR("dx vulkan memory binding failed: %d\n", res);
            goto err_dx_close;
        }
    }else{
        context->vk.dximage = (VkImage)context->shared_data.vk_image;
    }

    if(make_blit_ready(&context->vk, context->vk.pwimage, context->vk.dximage, context->shared_data.width, context->shared_data.height, context->format.format == SPA_VIDEO_FORMAT_BGRA)){
        ERR("making command buffer of blit failed\n");
        if(context->shared_data.type){
            goto err_dx_close;
        }
        goto err_pe_close;
    }

    context->is_initialized = true;
    context->is_changed = false;
    return;
    err_dx_close:
    vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
    vkFreeMemory(context->vk.device, context->vk.dxmemory, NULL);
    err_pe_close:
    params.dispatch.callback = startup_params.destroy_spout_sender;
    KeUserDispatchCallback(&params.dispatch, sizeof(params), &ret_ptr,&ret_len);
    err_pw_close:
    vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
    vkFreeMemory(context->vk.device, context->vk.pwmemory, NULL);
    err_close:
    close(context->shared_data.ownfd);
    pw_stream_set_error(context->stream, -errno, "add_buffer failed: %s", strerror(errno));
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .param_changed = consumer_on_param_changed,
    .add_buffer = consumer_on_add_buffer,
    .remove_buffer = consumer_on_remove_buffer,
    .process = consumer_on_process,
};

static bool getflag(const char *name) {
    const char *val = getenv(name);

    if (!val)
        return false;

    return !strcmp(val, "1");
}

static void registry_event_global(void *data, uint32_t id, uint32_t permissions, const char *type, uint32_t version, const struct spa_dict *props){
    struct pwlistener *context = data;
    const char *name, *class, *role;

    if (strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || props == NULL)
        return;

    name  = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    role  = spa_dict_lookup(props, PW_KEY_MEDIA_ROLE);

    if (!name || strncmp(name, "spout:", 6) != 0)
        return;
    if (!class || strcmp(class, "Stream/Output/Video") != 0)
        return;
    if (!role || strcmp(role, "Production") != 0)
        return;

    TRACE("a new spout pipewire detected, doing initialization of pw consumer\n");
    struct pw_consumer *consumer;
    struct pw_properties *pwprops;
    uint8_t buffer[1024];
    struct spa_pod_builder pw_buffer = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    consumer = calloc(1, sizeof(struct pw_consumer));
    consumer->id = id;
    consumer->next = context->consumers;
    consumer->shared_data.pwfd = -1;
    consumer->shared_data.vkfd = -1;
    consumer->shared_data.ownfd = -1;
    consumer->shared_data.dxfd = -1;
    consumer->shared_data.height = 0;
    consumer->shared_data.width = 0;
    consumer->shared_data.modifier = 0;
    consumer->shared_data.stride = 0;
    consumer->shared_data.offset = 0;
    consumer->is_initialized = false;
    consumer->is_destroying = false;
    consumer->is_changed = false;
    context->consumers = consumer;
    if(create_vkdevice(&consumer->vk)){
        ERR("creating vulkan device failed\n");
        goto err_close;
    }
    const char* prepend = "consumer:";
    char *final_name = calloc(1,256);
    strcpy(final_name, prepend);
    strcat(final_name, name);
    consumer->shared_data.name = final_name;
    pwprops = pw_properties_new(
        PW_KEY_MEDIA_TYPE,       "Video",
        PW_KEY_MEDIA_CATEGORY,   "Capture",
        PW_KEY_MEDIA_ROLE,       "Production",
        PW_KEY_MEDIA_CLASS,      "Stream/Input/Video",
        PW_KEY_NODE_NAME,        final_name,
        PW_KEY_TARGET_OBJECT,    name,
        NULL);
    consumer->stream = pw_stream_new(clisten.core, final_name, pwprops);
    TRACE("new pw stream got made\n");
    spa_zero(consumer->stream_listener);
    pw_stream_add_listener(consumer->stream, &consumer->stream_listener, &stream_events, consumer);
    params[0] = spa_pod_builder_add_object(&pw_buffer,
                                            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
                                            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                                            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                                            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(20,
                                            SPA_VIDEO_FORMAT_BGRA,
                                            SPA_VIDEO_FORMAT_BGRx,
                                            SPA_VIDEO_FORMAT_ABGR,
                                            SPA_VIDEO_FORMAT_BGR,
                                            SPA_VIDEO_FORMAT_RGBA,
                                            SPA_VIDEO_FORMAT_ARGB,
                                            SPA_VIDEO_FORMAT_RGBx,
                                            SPA_VIDEO_FORMAT_xRGB,
                                            SPA_VIDEO_FORMAT_xBGR,
                                            SPA_VIDEO_FORMAT_RGB,
                                            SPA_VIDEO_FORMAT_BGRA_102LE,
                                            SPA_VIDEO_FORMAT_BGRx_102LE,
                                            SPA_VIDEO_FORMAT_ABGR_210LE,
                                            SPA_VIDEO_FORMAT_xBGR_210LE,
                                            SPA_VIDEO_FORMAT_RGBA_102LE,
                                            SPA_VIDEO_FORMAT_RGBx_102LE,
                                            SPA_VIDEO_FORMAT_ARGB_210LE,
                                            SPA_VIDEO_FORMAT_xRGB_210LE,
                                            SPA_VIDEO_FORMAT_RGBA_F16,
                                            SPA_VIDEO_FORMAT_RGBA_F32),
                                            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(
                                                &SPA_RECTANGLE(640, 480),
                                                &SPA_RECTANGLE(1, 1),
                                                &SPA_RECTANGLE(16384, 16384)),
                                            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(
                                                &SPA_FRACTION(30, 1),
                                                &SPA_FRACTION(0, 1),
                                                &SPA_FRACTION(1000, 1)));
    int status = pw_stream_connect(consumer->stream, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, 1);
    if(status != 0){
        spa_hook_remove(&consumer->stream_listener);
        pw_stream_destroy(consumer->stream);
        ERR("pipewire consumer node connection status failed %i",status);
        goto err_close;
    }
    TRACE("pw consumer initialized\n");
    return;

    err_close:
    context->consumers = consumer->next;
    if (consumer->vk.device) {
        vkDestroyCommandPool(consumer->vk.device, consumer->vk.commandPool, NULL);
        vkDestroyDevice(consumer->vk.device, NULL);
    }
    free(consumer->shared_data.name);
    free(consumer);
}

static void registry_event_global_remove(void *data, uint32_t id){
    struct pwlistener *context = data;
    struct pw_consumer *prev = NULL;
    struct pw_consumer *curr = context->consumers;
    while (curr) {
        if (curr->id == id) {
            TRACE("found the consumer to destroy\n");
            struct pw_consumer *consumer = curr;
            if (consumer->stream){
                consumer->is_destroying = true;
                pw_stream_set_active(consumer->stream, false);
                TRACE("Consumer got disabled\n");
                spa_hook_remove(&consumer->stream_listener);
                TRACE("Consumer stream disconnected\n");
                pw_stream_destroy(consumer->stream);
                TRACE("Consumer stream destroyed\n");
                consumer->stream = NULL;
            }
            if (consumer->is_initialized){
                TRACE("freeing buffer of the consumer memory\n");
                consumer_on_remove_buffer(consumer, NULL);
            }
            if(consumer->vk.device){
                vkDestroyCommandPool(consumer->vk.device, consumer->vk.commandPool, NULL);
                vkDestroyDevice(consumer->vk.device, NULL);
            }
            if(prev)
                prev->next = curr->next;
            else
                context->consumers = curr->next;
            TRACE("freeing the consumer memory\n");
            free(consumer->shared_data.name);
            free(consumer);
            consumer = NULL;
            return;
        }
        prev = curr;
        curr = curr->next;
    }
}

static NTSTATUS initpw(void *args){
    TRACE("initializing the listener\n");
    static const struct pw_registry_events registry_events = {
        PW_VERSION_REGISTRY_EVENTS,
        .global        = registry_event_global,
        .global_remove = registry_event_global_remove,
    };
    clisten.loop = pw_main_loop_new(NULL);
    clisten.context = pw_context_new(pw_main_loop_get_loop(clisten.loop),NULL,0);
    clisten.core = pw_context_connect(clisten.context, NULL, 0);
    clisten.registry = pw_core_get_registry(clisten.core, PW_VERSION_REGISTRY, 0);
    spa_zero(clisten.registry_listener);
    int status = pw_registry_add_listener(clisten.registry, &clisten.registry_listener, &registry_events, &clisten);
    if(status != 0){
        ERR("registery of pipewire listener failed %i\n", status);
        goto err_close;
    }
    TRACE("pipewire listener initialized, running pw loop\n");
    if((status = pw_main_loop_run(clisten.loop)) != 0){
        spa_hook_remove(&clisten.registry_listener);
        ERR("Running of pipewire listener loop failed %i\n", status);
        goto err_close;
    }
    TRACE("pipewire listener thread finished\n");
    return STATUS_SUCCESS;

    err_close:
    pw_context_destroy(clisten.context);
    pw_main_loop_destroy(clisten.loop);
    return STATUS_UNSUCCESSFUL;
}

static VkFormat dx_to_vkformat(uint32_t format) {
    TRACE("Format: %d\n", format);
    switch (format) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case DXGI_FORMAT_R16G16B16A16_UNORM:
            return VK_FORMAT_R16G16B16A16_UNORM;
        case DXGI_FORMAT_R16G16B16A16_SNORM:
            return VK_FORMAT_R16G16B16A16_SNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return VK_FORMAT_A2R10G10B10_UNORM_PACK32;

            // Note: Force SRGB, non-SRGB makes no sense.
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return VK_FORMAT_R8G8B8A8_SRGB;

        case DXGI_FORMAT_B8G8R8A8_UNORM:
            return VK_FORMAT_B8G8R8A8_SRGB;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
            return VK_FORMAT_B8G8R8A8_SRGB;

            // Legacy, see:
            // https://github.com/leadedge/Spout2/blob/2.007.017/SPOUTSDK/SpoutGL/SpoutDirectX.cpp#L580
        case 0:
            // VSeeFace uses RGBA order here? Might need to peek at DX texture
            // format...
            return VK_FORMAT_R8G8B8A8_SRGB;
        case D3DFMT_A8R8G8B8:
            return VK_FORMAT_B8G8R8A8_SRGB;
        case D3DFMT_X8R8G8B8:
            return VK_FORMAT_B8G8R8A8_SRGB;

        default:
            ERR("Unsupported DX format %d\n", format);
            return VK_FORMAT_UNDEFINED;
    }
}

static int init_pwtexture(struct producer_ctx *context){
    VkResult res;
    VkDrmFormatModifierPropertiesListEXT mod_list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 fmt_props = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &mod_list,
    };

    VkFormat fmt_alpha = dx_to_vkformat(context->info->format);

    vkGetPhysicalDeviceFormatProperties2(physDevice, fmt_alpha, &fmt_props);
    mod_list.pDrmFormatModifierProperties = malloc(mod_list.drmFormatModifierCount * sizeof(VkDrmFormatModifierPropertiesEXT));

    vkGetPhysicalDeviceFormatProperties2(physDevice, fmt_alpha, &fmt_props);
    VkExternalMemoryImageCreateInfo external_info = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };

    uint64_t *modifiers = malloc(mod_list.drmFormatModifierCount * sizeof(uint64_t));
    for (uint32_t i = 0; i < mod_list.drmFormatModifierCount; i++)
        modifiers[i] = mod_list.pDrmFormatModifierProperties[i].drmFormatModifier;

    VkImageDrmFormatModifierListCreateInfoEXT mod_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .drmFormatModifierCount = mod_list.drmFormatModifierCount,
        .pDrmFormatModifiers = modifiers,
        .pNext = &external_info,
    };

    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &mod_info,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt_alpha,
        .extent = { context->info->width, context->info->height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    if((res = vkCreateImage(context->vk.device, &image_info, NULL, &context->vk.pwimage)) != VK_SUCCESS){
        free(mod_list.pDrmFormatModifierProperties);
        free(modifiers);
        ERR("could not create image %i\n", res);
        return -EINVAL;
    }

    free(mod_list.pDrmFormatModifierProperties);
    free(modifiers);

    VkImageMemoryRequirementsInfo2 mem_reqs_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
        .image = context->vk.pwimage,
    };

    VkMemoryRequirements2 mem_reqs = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
    };

    context->vk.vkGetImageMemoryRequirements2KHR(context->vk.device, &mem_reqs_info, &mem_reqs);

    vkGetImageMemoryRequirements2(context->vk.device, &mem_reqs_info, &mem_reqs);

    VkMemoryRequirements *mem_reqs2 = &mem_reqs.memoryRequirements;

    uint32_t memory_type_index = UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mem_props;
    vkGetPhysicalDeviceMemoryProperties(physDevice, &mem_props);

    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        if ((mem_reqs2->memoryTypeBits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memory_type_index = i;
        break;
            }
    }
    if (memory_type_index == UINT32_MAX) {
        // fallback: any type that satisfies the bits
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
            if (mem_reqs2->memoryTypeBits & (1u << i)) {
                memory_type_index = i;
                break;
            }
        }
    }
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };

    VkMemoryAllocateInfo alloc_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &export_info,
        .allocationSize = mem_reqs2->size,
        .memoryTypeIndex = memory_type_index,
    };
    if((res = vkAllocateMemory(context->vk.device, &alloc_info, NULL, &context->vk.pwmemory)) != VK_SUCCESS){
        vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
        ERR("could allcate vk memory %i\n", res);
        return -EINVAL;
    }
    if((res = vkBindImageMemory(context->vk.device, context->vk.pwimage, context->vk.pwmemory, 0)) != VK_SUCCESS){
        ERR("could not bind vk memory %i\n", res);
        goto err_close;
    }

    VkMemoryGetFdInfoKHR fd_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = context->vk.pwmemory,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    if((res = context->vk.vkGetMemoryFdKHR(context->vk.device, &fd_info, &context->info->dma_buf_fd)) != VK_SUCCESS){
        ERR("could not get dma buf fd %i\n", res);
        goto err_close;
    }

    VkImageDrmFormatModifierPropertiesEXT mod_props = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
    };
    if((res = context->vk.vkGetImageDrmFormatModifierPropertiesEXT(context->vk.device, context->vk.pwimage, &mod_props)) != VK_SUCCESS){
        close(context->info->dma_buf_fd);
        ERR("could not get texture metadata %i\n", res);
        goto err_close;
    }

    VkImageSubresource sub = {
        .aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
        .mipLevel = 0,
        .arrayLayer = 0,
    };
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(context->vk.device, context->vk.pwimage, &sub, &layout);
    context->info->modifier = mod_props.drmFormatModifier;
    context->info->stride = layout.rowPitch;
    context->info->offset = layout.offset;

    return 0;

    err_close:
    vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
    vkFreeMemory(context->vk.device, context->vk.pwmemory, NULL);
    return -EINVAL;
}

static int import_texture(struct producer_ctx *context) {
    VkResult res;
    int fd = -1;

    if (context->info->opaque_fd < 0)
        return -EINVAL;

    fd = dup(context->info->opaque_fd);
    if (fd < 0)
        return -EINVAL;

    TRACE("Importing OPAQUE FD %d -> %d (%dx%d)\n", context->info->opaque_fd, fd,
          context->info->width, context->info->height);

    VkFormat fmt_alpha = dx_to_vkformat(context->info->format);

    if (fmt_alpha == VK_FORMAT_UNDEFINED){
        ERR("Unknow vulkan format\n");
        return -EINVAL;
    }

    VkExternalMemoryImageCreateInfo create_info = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };

    VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &create_info,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt_alpha,
        .extent = (VkExtent3D){context->info->width, context->info->height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = 1,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    /**
     * Extends the usage of the image based on DirectX bind flags.
     * This maters on NVIDIA proprietary drivers on pre-Turing GPUs as this
     * seems to have interactions with caches. This follows
     * https://github.com/doitsujin/dxvk/blob/0bf876eb96767b3548aff3b27985f08d819bcd99/src/d3d11/d3d11_texture.cpp#L96
     */
    if (context->info->bind_flags & D3D11_BIND_SHADER_RESOURCE)
        info.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (context->info->bind_flags & D3D11_BIND_RENDER_TARGET)
        info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (context->info->bind_flags & D3D11_BIND_UNORDERED_ACCESS)
        info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;

    if((res = vkCreateImage(context->vk.device, &info, NULL, &context->vk.dximage)) != VK_SUCCESS) {
        close(fd);
        ERR("could not import the vulkan image %i\n",res);
        return -EINVAL;
    }

    VkImageMemoryRequirementsInfo2 mem_reqs_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
        .image = context->vk.dximage,
    };
    VkMemoryRequirements2 mem_reqs = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
    };

    context->vk.vkGetImageMemoryRequirements2KHR(context->vk.device, &mem_reqs_info, &mem_reqs);

    uint32_t memory_type_bits = mem_reqs.memoryRequirements.memoryTypeBits;

    if (context->vk.preferredMemoryTypeBits & memory_type_bits)
        memory_type_bits &= context->vk.preferredMemoryTypeBits;

    TRACE("Memory type bits: required=0x%x, preferred=0x%x, choices=0x%x\n",
          mem_reqs.memoryRequirements.memoryTypeBits, context->vk.preferredMemoryTypeBits, memory_type_bits);

    if (!memory_type_bits) {
        close(fd);
        vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
        ERR("No valid memory type\n");
        return -EINVAL;
    }

    VkImportMemoryFdInfoKHR memory_fd_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .fd = fd,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };

    VkMemoryAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &memory_fd_info,
        .allocationSize = mem_reqs.memoryRequirements.size,
        .memoryTypeIndex = ffs(memory_type_bits) - 1,
    };

    if (context->info->resource_size) {
        if (allocate_info.allocationSize != context->info->resource_size) {
            ERR("resource size mismatch!");
        }
        allocate_info.allocationSize = context->info->resource_size;
    }

    if((res = vkAllocateMemory(context->vk.device, &allocate_info, NULL, &context->vk.dxmemory)) != VK_SUCCESS) {
        close(fd);
        vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
        ERR("could not import vulkan memory %i\n", res);
        return -EINVAL;
    }

    if((res = vkBindImageMemory(context->vk.device, context->vk.dximage, context->vk.dxmemory, 0)) != VK_SUCCESS) {
        ERR("could not bind imported vulkan memory %i\n",res);
        goto err_close;
    }

    TRACE("Texture import OK\n");

    VkDrmFormatModifierPropertiesListEXT mod_list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 fmt_props = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &mod_list,
    };
    vkGetPhysicalDeviceFormatProperties2(physDevice, fmt_alpha, &fmt_props);
    mod_list.pDrmFormatModifierProperties = malloc(mod_list.drmFormatModifierCount * sizeof(VkDrmFormatModifierPropertiesEXT));

    vkGetPhysicalDeviceFormatProperties2(physDevice, fmt_alpha, &fmt_props);
    VkExternalMemoryImageCreateInfo external_info = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };

    uint64_t *modifiers = malloc(mod_list.drmFormatModifierCount * sizeof(uint64_t));
    for (uint32_t i = 0; i < mod_list.drmFormatModifierCount; i++)
        modifiers[i] = mod_list.pDrmFormatModifierProperties[i].drmFormatModifier;

    VkImageDrmFormatModifierListCreateInfoEXT mod_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .drmFormatModifierCount = mod_list.drmFormatModifierCount,
        .pDrmFormatModifiers = modifiers,
        .pNext = &external_info,
    };

    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &mod_info,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt_alpha,
        .extent = { context->info->width, context->info->height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    if ((res = vkCreateImage(context->vk.device, &image_info, NULL, &context->vk.pwimage)) != VK_SUCCESS){
        free(mod_list.pDrmFormatModifierProperties);
        free(modifiers);
        ERR("could not create vulkan image %i\n",res);
        goto err_close;
    }

    free(mod_list.pDrmFormatModifierProperties);
    free(modifiers);

    mem_reqs_info.image = context->vk.pwimage;

    vkGetImageMemoryRequirements2(context->vk.device, &mem_reqs_info, &mem_reqs);

    VkMemoryRequirements *mem_reqs2 = &mem_reqs.memoryRequirements;

    uint32_t memory_type_index = UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mem_props;
    vkGetPhysicalDeviceMemoryProperties(physDevice, &mem_props);

    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        if ((mem_reqs2->memoryTypeBits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memory_type_index = i;
        break;
            }
    }
    if (memory_type_index == UINT32_MAX) {
        // fallback: any type that satisfies the bits
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
            if (mem_reqs2->memoryTypeBits & (1u << i)) {
                memory_type_index = i;
                break;
            }
        }
    }
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };

    VkMemoryAllocateInfo alloc_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &export_info,
        .allocationSize = mem_reqs2->size,
        .memoryTypeIndex = memory_type_index,
    };
    if((res = vkAllocateMemory(context->vk.device, &alloc_info, NULL, &context->vk.pwmemory)) != VK_SUCCESS){
        vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
        ERR("could not allocate vulkan memory %i\n",res);
        goto err_close;
    }
    if((res = vkBindImageMemory(context->vk.device, context->vk.pwimage, context->vk.pwmemory, 0)) != VK_SUCCESS){
        ERR("could not bind allocated vulkan memory %i\n", res);
        goto err_pw_close;
    }

    VkMemoryGetFdInfoKHR fd_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = context->vk.pwmemory,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    if((res = context->vk.vkGetMemoryFdKHR(context->vk.device, &fd_info, &context->info->dma_buf_fd)) != VK_SUCCESS){
        ERR("could not create dma buf fd %i\n", res);
        goto err_pw_close;
    }

    VkImageDrmFormatModifierPropertiesEXT mod_props = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
    };
    if((res = context->vk.vkGetImageDrmFormatModifierPropertiesEXT(context->vk.device, context->vk.pwimage, &mod_props)) != VK_SUCCESS){
        close(context->info->dma_buf_fd);
        ERR("could not get textures metadata %i\n", res);
        goto err_pw_close;
    }

    VkImageSubresource sub = {
        .aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
        .mipLevel = 0,
        .arrayLayer = 0,
    };
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(context->vk.device, context->vk.pwimage, &sub, &layout);
    context->info->modifier = mod_props.drmFormatModifier;
    context->info->stride = layout.rowPitch;
    context->info->offset = layout.offset;

    make_blit_ready(&context->vk, context->vk.dximage, context->vk.pwimage, context->info->width, context->info->height, true);

    if ((res = vkQueueSubmit(context->vk.queue, 1, &(context->vk.submitInfo), context->vk.fence)) != VK_SUCCESS){
        close(context->info->dma_buf_fd);
        ERR("could not submit vulkan queue %i\n",res);
        goto err_pw_close;
    }
    if((res = vkWaitForFences(context->vk.device, 1, &context->vk.fence, VK_TRUE, UINT64_MAX)) != VK_SUCCESS){
        close(context->info->dma_buf_fd);
        ERR("vulkan fence have failed %i\n",res);
        goto err_pw_close;
    }
    return 0;

    err_pw_close:
    vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
    vkFreeMemory(context->vk.device, context->vk.pwmemory, NULL);
    err_close:
    vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
    vkFreeMemory(context->vk.device, context->vk.dxmemory, NULL);
    return -EINVAL;
}

static const struct spa_pod *producer_format_builder(struct producer_ctx *context, struct spa_pod_builder *buffer, const struct spa_fraction *fixed){
    struct spa_pod_frame frame;
    struct spa_rectangle size = SPA_RECTANGLE(context->info->width, context->info->height);

    spa_pod_builder_push_object(buffer, &frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(buffer,
                        SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_video),
                        SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                        SPA_FORMAT_VIDEO_format,   SPA_POD_Id(vk_to_spa(dx_to_vkformat(context->info->format))),
                        SPA_FORMAT_VIDEO_modifier, SPA_POD_Long(context->info->modifier),
                        SPA_FORMAT_VIDEO_size,     SPA_POD_Rectangle(&size),
                        0);

    if (fixed) {
        spa_pod_builder_add(buffer, SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(fixed), 0);
    } else if ((int)context->info->fps == -1) {
        struct spa_pod_frame frame_choice;
        spa_pod_builder_prop(buffer, SPA_FORMAT_VIDEO_framerate, SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(buffer, &frame_choice, SPA_CHOICE_Range, 0);
        spa_pod_builder_fraction(buffer, 60, 1);
        spa_pod_builder_fraction(buffer, 0, 1);
        spa_pod_builder_fraction(buffer, 1000, 1);
        spa_pod_builder_pop(buffer, &frame_choice);
    } else {
        struct spa_fraction fps = SPA_FRACTION(context->info->fps, 1);
        spa_pod_builder_add(buffer, SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&fps), 0);
    }
    return spa_pod_builder_pop(buffer, &frame);
}

static void producer_reneg(void *data){
    struct producer_ctx *context = (struct producer_ctx*) data;

    int status = pw_loop_enable_idle(pw_main_loop_get_loop(context->loop), context->reneg_event, false);
    if(status != 0){
        ERR("could not change idle state %i\n", status);
    }

    vkFreeCommandBuffers(context->vk.device, context->vk.commandPool, 1, &(context->vk.cmbuf));
    vkDestroyFence(context->vk.device, context->vk.fence, NULL);
    vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
    vkFreeMemory(context->vk.device, context->vk.pwmemory, NULL);
    context->update = true;
    context->buffer_configured = false;
    close(context->info->dma_buf_fd);
    context->info->dma_buf_fd = -1;
    if(context->info->type){
        vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
        vkFreeMemory(context->vk.device, context->vk.dxmemory, NULL);
        close(context->info->old_opaque_fd);
        context->info->old_opaque_fd = -1;
        if(import_texture(context)){

        }
    }else{
        context->vk.dximage = (VkImage)context->info->vk_image;
        if(init_pwtexture(context)){

        }
        if(make_blit_ready(&context->vk, context->vk.dximage, context->vk.pwimage, context->info->width, context->info->height, true) != STATUS_SUCCESS){

        }
    }

    uint8_t buffer[1024];
    struct spa_pod_builder pw_buffer = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];

    params[0] = producer_format_builder(context, &pw_buffer, NULL);

    TRACE("writing volatile memory back to 0\n");
    __atomic_exchange_n(context->info->changed, 0, __ATOMIC_ACQ_REL);
    if((status = pw_stream_update_params(context->stream, params, 1)) != 0){
        ERR("could not update the stream with new texture metadata %d\n", status);
    }
    //TODO: error handle this
}
static void producer_on_add_buffer(void *data, struct pw_buffer *buffer){
    struct producer_ctx *context = (struct producer_ctx*) data;
    TRACE("providing pw buffer\n");
    if(__atomic_load_n(context->info->changed, __ATOMIC_ACQUIRE))
        producer_reneg(context);
    if (context->info->dma_buf_fd < 0)
        return;
    if(context->buffer == NULL)
        context->buffer = buffer;

    context->buffer_configured = false;

    //TODO: error handle import texture on re-negotiation
    /*if(!context->update && import_texture(context)){
        ERR("(Could not)/(do not need to) import texture\n");
        return;
    }*/
    struct spa_data *spadata = buffer->buffer->datas;
    spadata[0].type = SPA_DATA_DmaBuf;
    spadata[0].fd = dup(context->info->dma_buf_fd);
    spadata[0].flags = SPA_DATA_FLAG_READABLE;
    spadata[0].mapoffset = 0;
    spadata[0].maxsize = context->info->height * context->info->stride;
    spadata[0].chunk->offset = context->info->offset;
    spadata[0].chunk->stride = context->info->stride;
    spadata[0].chunk->size = context->info->height * context->info->stride;
    spadata[0].chunk->flags = SPA_CHUNK_FLAG_NONE;

    context->buffer_configured = true;
}

static void producer_on_stream_state_changed(void *data, enum pw_stream_state old,enum pw_stream_state state, const char *error){
    struct producer_ctx *context = (struct producer_ctx*)data;
    TRACE("detected state changing\n");
    switch(state){
        case PW_STREAM_STATE_PAUSED:{
            pw_stream_set_active(context->stream, true);
            break;
        }
        case PW_STREAM_STATE_STREAMING:{
            context->is_streaming = true;
            break;
        }
        default:
            context->is_streaming = false;
    }
    TRACE("state %s -> %s (%s)\n",pw_stream_state_as_string(old), pw_stream_state_as_string(state),error ? error : "no error");
}

static void producer_on_stream_param_changed(void *data, uint32_t id, const struct spa_pod *param){
    struct producer_ctx *context = (struct producer_ctx *)data;
    TRACE("detected re-negotiation\n");

    if (!param || id != SPA_PARAM_Format)
        return;
    struct spa_video_info_raw info;
    struct spa_fraction target = SPA_FRACTION(0, 1);
    uint32_t n = 0, choice = SPA_CHOICE_None;
    bool need_driver = false;

    if ((int)context->info->fps == -1) {
        const struct spa_pod_prop *prop =
        spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_framerate);
        if (!prop)
            goto continue_format;
        struct spa_pod *buffer = spa_pod_get_values(&prop->value, &n, &choice);
        if (buffer->type != SPA_TYPE_Fraction || n < 1)
            goto continue_format;
        struct spa_fraction *fps = SPA_POD_BODY(buffer);

        target = fps[0];
        if(!fps[0].num)
            goto decided;

        context->info->nfps = (double)fps[0].num / (double)fps[0].denom;

        struct receiver_params params = {
            .dispatch = {.callback = startup_params.holding_fps},
            .receiver = context->receiver,
        };
        void *ret_ptr = NULL;
        ULONG ret_len = 0;
        KeUserDispatchCallback(&params.dispatch, sizeof(params), &ret_ptr,&ret_len);

        if(choice == SPA_CHOICE_Range && n >= 3 && fps[0].num == 60 && fps[0].denom == 1 && fps[1].num == 0 && fps[2].num == 1000 && fps[2].denom == 1)
            target = SPA_FRACTION(0, 1);

        decided:
        need_driver = target.num == 0;
    }

    if (need_driver != __atomic_load_n(context->info->is_driver, __ATOMIC_ACQUIRE)) {
        __atomic_exchange_n(context->info->is_driver, need_driver, __ATOMIC_ACQ_REL);
        pw_loop_signal_event(pw_main_loop_get_loop(context->loop), context->reconnect_event);
        return;
    }

    if (choice != SPA_CHOICE_None) {
        uint8_t buffer[2048];
        struct spa_pod_builder pw_buffer = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        const struct spa_pod *params[2];
        params[0] = producer_format_builder(context, &pw_buffer, &target);
        params[1] = producer_format_builder(context, &pw_buffer, NULL);
        pw_stream_update_params(context->stream, params, 2);
        return;
    }

    continue_format:
    if(spa_format_video_raw_parse(param, &info) < 0 || (context->buffer_configured && context->format.format == info.format && context->format.size.width == info.size.width && context->format.size.height == info.size.height && context->format.framerate.num == info.framerate.num && context->format.framerate.denom == info.framerate.denom && context->format.modifier == info.modifier))
        return;

    int status;
    context->format = info;
    uint8_t buffer[1024];
    struct spa_pod_builder pw_buffer = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

    const struct spa_pod *params[3];
    params[0] = spa_pod_builder_add_object(&pw_buffer,
                                            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                                            SPA_PARAM_BUFFERS_buffers,   SPA_POD_CHOICE_RANGE_Int(5, 3, 8),
                                            SPA_PARAM_BUFFERS_blocks,    SPA_POD_Int(1),
                                            SPA_PARAM_BUFFERS_size,      SPA_POD_Int(context->info->height * context->info->stride),
                                            SPA_PARAM_BUFFERS_stride,    SPA_POD_Int(context->info->stride),
                                            SPA_PARAM_BUFFERS_dataType,  SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_DmaBuf),
                                            NULL);
    params[1] = spa_pod_builder_add_object(&pw_buffer,
                                            SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                                            SPA_PARAM_META_type, SPA_POD_Id(SPA_META_SyncTimeline),
                                            SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_sync_timeline)));

    params[2] = spa_pod_builder_add_object(&pw_buffer,
                                            SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                                            SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
                                            SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    if((status = pw_stream_update_params(context->stream, params, 1)) != 0){
        ERR("could not update the stream with new dma buf fd metadata %d", status);
    }
}

static void producer_on_remove_buffer(void *data, struct pw_buffer *buffer){
    struct producer_ctx *context = (struct producer_ctx*)data;
    TRACE("deleting pw buffer\n");

    if (buffer->buffer->datas[0].fd >= 0){
        close(buffer->buffer->datas[0].fd);
        buffer->buffer->datas[0].fd = -1;
    }
    if (context->buffer == buffer) {
        context->buffer = NULL;
        context->buffer_configured = false;
    }
}

static void producer_on_process(void *data){
    struct producer_ctx *context = (struct producer_ctx*)data;
    //TRACE("on process is happening\n");
    //TODO: checking changed flag situation
    /*struct receiver_params receiver_check= {
        .dispatch = {.callback = startup_params.check_spout_status},
        .receiver = context->receiver,
    };

    void *ret_ptr;
    ULONG ret_len;
    KeUserDispatchCallback(&receiver_check.dispatch, sizeof(receiver_check), &ret_ptr,&ret_len);

    if (!ret_ptr && ret_len != sizeof(struct lock_texture_return))
        //TODO: error handle it
        return;
    struct receiver_check_ret *ret = ret_ptr;
    switch(ret->changed){
        case -1:{
            //TODO: error handle it
        }
        case 0:{
            break;
        }
        case 1:{
            //TODO: refresh pipewire producer buffer.
        }
    }*/
    if(!context->buffer_configured)
        return;
    if(__atomic_load_n(context->info->changed, __ATOMIC_ACQUIRE)){
        pw_loop_enable_idle(pw_main_loop_get_loop(context->loop), context->reneg_event, true);
        return;
    }

    VkResult result = vkResetFences(context->vk.device, 1, &context->vk.fence);
    TRACE("fence got reset with result %d\n",result);
    result = vkQueueSubmit(context->vk.queue, 1, &(context->vk.submitInfo), context->vk.fence);
    TRACE("queue submitted with result %d\n",result);
    result = vkWaitForFences(context->vk.device, 1, &context->vk.fence, VK_TRUE, UINT64_MAX);
    TRACE("fence returned with result %d\n", result);

    struct pw_buffer *pw_buffer = pw_stream_dequeue_buffer(context->stream);
    if (!pw_buffer)
        return;

    int res = pw_stream_queue_buffer(context->stream, pw_buffer);
    //TODO: make a debug compiling mode and error handle this only in debug compiling, for optimization
}

static void producer_reconnect(void *data, uint64_t count) {
    struct producer_ctx *context = data;

    pw_stream_disconnect(context->stream);
    context->buffer = NULL;
    context->buffer_configured = false;
    context->is_streaming = false;
    spa_zero(context->format);

    uint8_t buffer[1024];
    struct spa_pod_builder pw_buffer = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1] = { producer_format_builder(context, &pw_buffer, NULL) };
    enum pw_stream_flags flags = PW_STREAM_FLAG_ALLOC_BUFFERS;

    if (__atomic_load_n(context->info->is_driver, __ATOMIC_ACQUIRE))
        flags |= PW_STREAM_FLAG_DRIVER;

    if (pw_stream_connect(context->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1) != 0) {
        ERR("producer reconnect failed\n");
        pw_main_loop_quit(context->loop);
    }
}
static void producer_trigger(void *data, uint64_t count){
    struct producer_ctx *context = data;
    if (__atomic_load_n(context->info->is_driver, __ATOMIC_ACQUIRE) && context->is_streaming && pw_stream_is_driving(context->stream))
        pw_stream_trigger_process(context->stream);
}

static NTSTATUS producer_trigger_frame(void *args) {
    struct producer_ctx *context = args;
    pw_loop_signal_event(pw_main_loop_get_loop(context->loop), context->frame_event);
    return STATUS_SUCCESS;
}

static NTSTATUS startup(void *args) {
    struct startup_params *params = args;
    startup_params = *params;
    VkResult res;
    VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = appName,
        .applicationVersion = VK_MAKE_VERSION(0, 1, 0),
        .pEngineName = appName,
        .engineVersion = VK_MAKE_VERSION(0, 1, 0),
        .apiVersion = API_VERSION,
    };

    VkInstanceCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
        .enabledExtensionCount = ARRAY_SIZE(instanceExtensionNames),
        .ppEnabledExtensionNames = instanceExtensionNames,
    };

    size_t foundLayers = 0;
    uint32_t deviceLayerCount;

    if((res = vkEnumerateInstanceLayerProperties(&deviceLayerCount, NULL)) != VK_SUCCESS) {
        ERR("first instance enumeration failed %i\n", res);
        return STATUS_FATAL_APP_EXIT;
    }

    VkLayerProperties *layerProperties = malloc(deviceLayerCount * sizeof(VkLayerProperties));
    if((res = vkEnumerateInstanceLayerProperties(&deviceLayerCount, layerProperties)) != VK_SUCCESS) {
        free(layerProperties);
        ERR("second instance enumeration failed %i\n", res);
        return STATUS_FATAL_APP_EXIT;
    }

    for (uint32_t i = 0; i < deviceLayerCount; i++) {
        for (size_t j = 0; j < sizeof(layerNames) / sizeof(const char *); j++) {
            if (strcmp(layerProperties[i].layerName, layerNames[j]) == 0) {
                foundLayers++;
            }
        }
    }

    free(layerProperties);

    uint32_t count = 0;
    if((res = vkEnumerateInstanceExtensionProperties(NULL, &count, NULL)) != VK_SUCCESS) {
        ERR("first extension enumeration failed %i\n", res);
        return STATUS_FATAL_APP_EXIT;
    }
    VkExtensionProperties *ext_props = malloc(sizeof(VkExtensionProperties) * count);
    if((res = vkEnumerateInstanceExtensionProperties(NULL, &count, ext_props)) != VK_SUCCESS) {
        free(ext_props);
        ERR("second extension enumeration failed %i\n", res);
        return STATUS_FATAL_APP_EXIT;
    }

    for (int i = 0; i < ARRAY_SIZE(instanceExtensionNames); i++) {
        bool found = false;
        for (int j = 0; j < count; j++) {
            if (!strcmp(instanceExtensionNames[i], ext_props[j].extensionName)) {
                found = 1;
                break;
            }
        }
        if (!found) {
            free(ext_props);
            ERR("Missing Vulkan instance extension: %s",instanceExtensionNames[i]);
            return STATUS_NOT_SUPPORTED;
        }
    }

    free(ext_props);

    if((res = vkCreateInstance(&createInfo, NULL, &instance)) != VK_SUCCESS) {
        return STATUS_FATAL_APP_EXIT;
    }

    if(getflag("SPOUT2PW_VALIDATION")) {
        if (foundLayers >= sizeof(layerNames) / sizeof(const char *)) {
            createInfo.enabledLayerCount = sizeof(layerNames) / sizeof(const char *);
            createInfo.ppEnabledLayerNames = layerNames;
        }
        VkDebugUtilsMessengerCreateInfoEXT debug_createInfo = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = vulkan_message,
        };
        if((res = ((PFN_vkCreateDebugUtilsMessengerEXT)(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT")))(instance, &debug_createInfo, NULL, &debugMessenger)) != VK_SUCCESS){
            ERR("creation of vulkan debug messenger failed %i\n", res);
        }
    }

    uint32_t physDeviceCount;
    if((res = vkEnumeratePhysicalDevices(instance, &physDeviceCount, NULL)) != VK_SUCCESS) {
        ERR("first physical enumeration failed %i\n", res);
        return STATUS_FATAL_APP_EXIT;
    }

    VkPhysicalDevice physDevices[physDeviceCount];
    if((res = vkEnumeratePhysicalDevices(instance, &physDeviceCount, physDevices)) != VK_SUCCESS) {
        ERR("second physical enumeration failed %i\n", res);
        return STATUS_FATAL_APP_EXIT;
    }

    uint32_t bestScore = 0;

    for (uint32_t i = 0; i < physDeviceCount; i++) {
        VkPhysicalDevice device = physDevices[i];
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(device, &properties);
        uint32_t score;

        switch (properties.deviceType) {
        default:
            continue;
        case VK_PHYSICAL_DEVICE_TYPE_OTHER:
            score = 1;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
            score = 4;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
            score = 5;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
            score = 3;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_CPU:
            score = 2;
            break;
        }

        if (score > bestScore) {
            physDevice = device;
            bestScore = score;
        }
    }
    pw_init(NULL, NULL);
    return STATUS_SUCCESS;
}

static void producer_quit(void *data, uint64_t count){
    //this function just signals
    struct producer_ctx *context = data;
    int status = pw_main_loop_quit(context->loop);
    if(status != 0){
        ERR("producer could not quite properly %i\n",status);
        pw_stream_set_error(context->stream, -errno, "producer quite failed: %s", strerror(errno));
    }
}

static NTSTATUS create_source(void *args){
    NTSTATUS res = STATUS_SUCCESS;
    struct create_source_params *src_params = args;
    struct producer_ctx *context;

    context = calloc(1, sizeof(*context));
    context->update = true; /// Initial update
    context->info = src_params->info;
    context->receiver = src_params->receiver;
    context->info->dma_buf_fd = -1;
    context->stream = NULL;
    context->loop = NULL;
    context->context = NULL;
    context->core = NULL;
    context->buffer_configured = false;
    context->is_streaming = false;
    context->quit = false;
    context->vk.dximage = NULL;
    context->vk.dxmemory = NULL;

    if(create_vkdevice(&context->vk) != STATUS_SUCCESS){
        res = STATUS_NO_MEDIA;
        ERR("creating vulkan device failed\n");
        goto free_source;
    }
    if(context->info->type){
        if(import_texture(context)){
            res = STATUS_NO_MEDIA;
            ERR("texture import failed\n");
            goto free_source;
        }
    }else{
        if(init_pwtexture(context)){
            res = STATUS_NO_MEDIA;
            ERR("initializing pipewire texture failed\n");
            goto free_source;
        }
        context->vk.dximage = (VkImage)context->info->vk_image;
        if(make_blit_ready(&context->vk, context->vk.dximage, context->vk.pwimage, context->info->width, context->info->height, true) != STATUS_SUCCESS){
            close(context->info->dma_buf_fd);
            res = STATUS_NO_MEDIA;
            ERR("making command buffer of blit failed\n");
            goto free_source;
        }
    }

    context->loop = pw_main_loop_new(NULL);
    TRACE("created new pw loop\n");
    struct pw_properties *p = pw_properties_new("context.num-data-loops", "0",
                                                "module.rt", "false", NULL);
    context->context = pw_context_new(pw_main_loop_get_loop(context->loop), p, 0);
    TRACE("created new pw context\n");
    context->core = pw_context_connect(context->context, NULL, 0);
    TRACE("created new pw core\n");
    char *desc;
    char *name;
    assert(asprintf(&desc, "Spout2PW: %s", src_params->sender_name));
    assert(asprintf(&name, "spout2pw.%s", src_params->sender_name));
    struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                                                    PW_KEY_MEDIA_CLASS, "Stream/Output/Video",
                                                    PW_KEY_MEDIA_ROLE, "Production",
                                                    PW_KEY_PRIORITY_DRIVER, "1",
                                                    PW_KEY_NODE_NAME, name,
                                                    PW_KEY_NODE_DESCRIPTION, desc,
                                                    PW_KEY_NODE_NICK, src_params->sender_name,
                                                    PW_KEY_MEDIA_NAME, src_params->sender_name,
                                                    NULL);
    free(name);
    free(desc);

    static const struct pw_stream_events events = {
        .version = PW_VERSION_STREAM_EVENTS,
        .state_changed = producer_on_stream_state_changed,
        .param_changed = producer_on_stream_param_changed,
        .add_buffer = producer_on_add_buffer,
        .remove_buffer = producer_on_remove_buffer,
        .process = producer_on_process,
    };
    context->stream = pw_stream_new(context->core, src_params->sender_name, props);
    pw_stream_add_listener(context->stream, &context->listener, &events, context);
    TRACE("created new pw stream\n");

    struct pw_loop *loop = pw_main_loop_get_loop(context->loop);
    context->reconnect_event = pw_loop_add_event(loop, producer_reconnect, context);
    context->frame_event = pw_loop_add_event(loop, producer_trigger, context);

    TRACE("created new pw stream connect state\n");
    context->reneg_event = pw_loop_add_idle(pw_main_loop_get_loop(context->loop), false, producer_reneg, context);
    context->quit_event = pw_loop_add_event(pw_main_loop_get_loop(context->loop), producer_quit, context);

    uint8_t buffer[1024];
    struct spa_pod_builder pw_buffer = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    params[0] = producer_format_builder(context, &pw_buffer, NULL);

    int status = pw_stream_connect(context->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                   PW_STREAM_FLAG_ALLOC_BUFFERS, params, 1);
    if (status != 0) {
        res = STATUS_CONNECTION_INVALID;
        ERR("pipewire producer node connection status failed %i", status);
        goto free_stream;
    }

    TRACE("Flagging to PE side that everything is ready\n");
    context->info->ret_source = context;
    __atomic_exchange_n(context->info->ready, 1, __ATOMIC_ACQ_REL);
    TRACE("starting the new pw loop\n");
    pw_main_loop_run(context->loop);

    pw_stream_disconnect(context->stream);
    
    free_stream:
    TRACE("Flagging to PE side that teardown is about to happen\n");
    __atomic_exchange_n(context->info->ready, -1, __ATOMIC_ACQ_REL);
    TRACE("tearing the producer down\n");
    pw_stream_destroy(context->stream);
    context->stream = NULL;
    pw_core_disconnect(context->core);
    pw_context_destroy(context->context);
    pw_loop_destroy_source(pw_main_loop_get_loop(context->loop), context->reneg_event);
    pw_loop_destroy_source(pw_main_loop_get_loop(context->loop), context->quit_event);
    pw_main_loop_destroy(context->loop);

    TRACE("freeing gpu resource\n");
    vkDeviceWaitIdle(context->vk.device);
    vkDestroyFence(context->vk.device, context->vk.fence, NULL);
    vkFreeCommandBuffers(context->vk.device, context->vk.commandPool, 1, &context->vk.cmbuf);
    vkDestroyCommandPool(context->vk.device, context->vk.commandPool, NULL);
    if(context->info->type){
        vkDestroyImage(context->vk.device, context->vk.dximage, NULL);
        vkFreeMemory(context->vk.device, context->vk.dxmemory, NULL);
    }
    vkDestroyImage(context->vk.device, context->vk.pwimage, NULL);
    vkFreeMemory(context->vk.device, context->vk.pwmemory, NULL);
    vkDestroyDevice(context->vk.device, NULL);

    if (context->info->dma_buf_fd >= 0) {
        close(context->info->dma_buf_fd);
        context->info->dma_buf_fd = -1;
    }
    if (context->info->opaque_fd >= 0) {
        close(context->info->opaque_fd);
        context->info->opaque_fd = -1;
    }

    context->info = NULL;

    free_source:
    free(context);
    return res;
}

static NTSTATUS destroy_source(void *args) {
    struct producer_ctx *context = args;
    TRACE("destroy source got called\n");
    //context->quit = true;
    int status = pw_loop_signal_event(pw_main_loop_get_loop(context->loop), context->quit_event);
    if(status != 0){
        pw_stream_set_error(context->stream, -errno, "add_buffer failed: %s", strerror(errno));
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}

__attribute__((constructor)) static void initenv(){
    wine_ver = getenv("SPOUT2PW_WINE_BACKWARDS");
    driver_legacy = getenv("SPOUT2PW_LEGACY_DRIVER");
    sleep_dur = getenv("SPOUT2PW_SLEEP_DURATION");
}

static NTSTATUS _getenv(void *args) {
    //we are already getting the needed envs from initenv, there is no point in evaluating envs again, just assign a switch value to each and switch between values based on the requested env switch value.
    struct getenv_params *params = args;
    WINE_TRACE("Env triggered by PE side with value of %i\n",params->var);
    switch(params->var){
        case WINE_VER_CHECK:
            params->val = wine_ver;
            break;
        case DRIVER_LEGACY_CHECK:
            params->val = driver_legacy;
            break;
        case SLEEP_DURATION_CHECK:
            params->val = sleep_dur;
        default:
            params->val = 0;
            return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}
/* The vendored wine/server_protocol.h can disagree with the Proton actually in
 * use: Proton builds differ in how many server requests they define, which
 * shifts every REQ_ value after the divergence. Sending a stale id silently
 * dispatches to a neighbouring handler (d3dkmt_object_open_name, which fails
 * with STATUS_OBJECT_PATH_SYNTAX_BAD). win32u compiles the correct id in, so
 * read it back out of the copy already loaded in this process. */

static int find_win32u_path(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    if (info->dlpi_name && strstr(info->dlpi_name, "win32u.so")) {
        *(const char **)data = info->dlpi_name;
        return 1;
    }
    return 0;
}

/* `movl $imm32, disp(%reg)` storing the request id into request_header.req */
static unsigned int scan_for_reqid(const unsigned char *code, size_t len) {
    unsigned int found = 0;
    for (size_t i = 0; i + 6 < len; i++) {
        if (code[i] != 0xc7) continue;
        unsigned char modrm = code[i + 1];
        unsigned int mod = modrm >> 6, rm = modrm & 7;
        if (mod == 3) continue; /* register destination */
        size_t j = i + 2;
        if (rm == 4) j++;                        /* SIB */
        if (mod == 1) j++;                       /* disp8 */
        else if (mod == 2) j += 4;               /* disp32 */
        else if (mod == 0 && rm == 5) j += 4;    /* rip-relative */
        if (j + 4 > len) continue;
        unsigned int imm;
        memcpy(&imm, code + j, sizeof(imm));
        if (imm < 0x100 || imm > 0x200) continue;
        if (found && found != imm) return 0; /* ambiguous, don't guess */
        found = imm;
    }
    return found;
}

static unsigned int read_reqid_from_win32u(const char *path) {
    unsigned int result = 0;
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) { close(fd); return 0; }

    const unsigned char *map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return 0;

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)map;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64) goto done;

    const Elf64_Shdr *sh = (const Elf64_Shdr *)(map + eh->e_shoff);
    for (unsigned int i = 0; i < eh->e_shnum && !result; i++) {
        if (sh[i].sh_type != SHT_SYMTAB || !sh[i].sh_entsize) continue;
        const Elf64_Shdr *str = &sh[sh[i].sh_link];
        size_t n = sh[i].sh_size / sh[i].sh_entsize;
        const Elf64_Sym *sym = (const Elf64_Sym *)(map + sh[i].sh_offset);

        for (size_t k = 0; k < n; k++) {
            if (ELF64_ST_TYPE(sym[k].st_info) != STT_FUNC || !sym[k].st_size) continue;
            const char *nm = (const char *)(map + str->sh_offset + sym[k].st_name);
            /* accept GCC's .constprop/.isra suffixes, reject d3dkmt_object_open_name */
            const char *suffix = nm + strlen("d3dkmt_object_open");
            if (strncmp(nm, "d3dkmt_object_open", strlen("d3dkmt_object_open")) ||
                (*suffix != '\0' && *suffix != '.'))
                continue;

            for (unsigned int c = 0; c < eh->e_shnum; c++) {
                if (sh[c].sh_type == SHT_NOBITS) continue;
                if (sym[k].st_value < sh[c].sh_addr ||
                    sym[k].st_value + sym[k].st_size > sh[c].sh_addr + sh[c].sh_size)
                    continue;
                result = scan_for_reqid(map + sh[c].sh_offset + (sym[k].st_value - sh[c].sh_addr),
                                        sym[k].st_size);
                break;
            }
            if (result) break;
        }
    }

done:
    munmap((void *)map, st.st_size);
    return result;
}

static NTSTATUS get_d3dkmt_reqid(void *args) {
    static unsigned int cached = 0;
    static int tried = 0;
    struct reqid_params *params = args;

    if (!tried) {
        const char *path = NULL;
        tried = 1;
        dl_iterate_phdr(find_win32u_path, &path);
        if (path && *path) cached = read_reqid_from_win32u(path);
        if (cached)
            WINE_TRACE("detected d3dkmt_object_open request id %u from %s\n", cached, path);
        else
            WINE_WARN("could not detect d3dkmt_object_open request id, using compiled-in value\n");
    }

    params->req = cached;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] = {
    _getenv, startup, create_source,
    destroy_source, initpw,
    get_d3dkmt_reqid, producer_trigger_frame,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count);

const unixlib_entry_t __wine_unix_call_wow64_funcs[] = {
    _getenv, startup, create_source,
    destroy_source, initpw,
    get_d3dkmt_reqid, producer_trigger_frame,
};
C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count);

/*
 * Wine requires builtin unixlibs to export a __wine_spec_nt_header symbol.
 * This is a minimal IMAGE_NT_HEADERS used by ntdll's map_so_dll() to set up
 * the virtual view of the builtin module.
 */
#include <windows.h>

const IMAGE_NT_HEADERS __wine_spec_nt_header = {
    .Signature = IMAGE_NT_SIGNATURE,
    .FileHeader = {
        .Machine = IMAGE_FILE_MACHINE_AMD64,
        .NumberOfSections = 2,
        .SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64),
        .Characteristics = IMAGE_FILE_DLL | IMAGE_FILE_LARGE_ADDRESS_AWARE,
    },
    .OptionalHeader = {
        .Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC,
        .MajorLinkerVersion = 7,
        .MinorLinkerVersion = 10,
        .AddressOfEntryPoint = 0,
        .ImageBase = 0x180000000,
        .SectionAlignment = 0x1000,
        .FileAlignment = 0x200,
        .MajorOperatingSystemVersion = 6,
        .MinorOperatingSystemVersion = 0,
        .MajorImageVersion = 0,
        .MinorImageVersion = 0,
        .MajorSubsystemVersion = 6,
        .MinorSubsystemVersion = 0,
        .SizeOfImage = 0x100000,
        .SizeOfHeaders = 0x200,
        .Subsystem = IMAGE_SUBSYSTEM_WINDOWS_CUI,
        .DllCharacteristics = IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE,
        .NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES,
    },
};
