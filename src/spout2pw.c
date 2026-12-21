#include <ntdef.h>
#include <stdlib.h>
#define _POSIX_C_SOURCE 200809L
#if defined(_WIN32)
#include <string.h>
#define strcasecmp  _stricmp
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif
#include <wchar.h>

#include "spout2pw_unix.h"

#include <winsvc.h>
#include <winioctl.h>

#include "wine/server.h"

#include <spoutdxtoc.h>
#include <wine/ddk/d3dkmthk.h>
extern int CDECL wine_server_receive_fd( obj_handle_t *handle );

static WCHAR spout2pwW[] = L"Spout2Pw";
static HANDLE exit_event;
static SERVICE_STATUS_HANDLE service_handle;
static SERVICE_STATUS service_status;
static int vkchangexpect = 0;
static HANDLE sendernames_thread_handle = 0;
static SPOUTDXTOC_SENDERNAMES *spout_names = NULL;
SPOUTDXTOC_NAMELIST list = {0};

static DWORD WINAPI sendernames_thread(void *arg);

static bool do_restart = false;

#define IOCTL_SHARED_GPU_RESOURCE_GET_UNIX_RESOURCE                            \
    CTL_CODE(FILE_DEVICE_VIDEO, 3, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_SHARED_GPU_RESOURCE_OPEN                                         \
    CTL_CODE(FILE_DEVICE_VIDEO, 1, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_SHARED_GPU_RESOURCE_GET_METADATA                                 \
    CTL_CODE(FILE_DEVICE_VIDEO, 5, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_SHARED_GPU_RESOURCE_GET_INFO                                     \
    CTL_CODE(FILE_DEVICE_VIDEO, 7, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_SHARED_GPU_RESOURCE_GETKMT                                       \
    CTL_CODE(FILE_DEVICE_VIDEO, 2, METHOD_BUFFERED, FILE_READ_ACCESS)

struct receiver {
    char *name;
    SPOUTDXTOC_RECEIVER *spout;
    HANDLE thread;
    struct source_info info;
    bool force_update;
};

struct receiver_create {
    struct receiver *receiver;
    struct source_info new_info;
};

struct receiver **receivers;
size_t num_receivers = 0;

struct shared_resource_open {
    uintptr_t kmt_handle;
    WCHAR name[1];
};

struct shared_resource_info {
    UINT64 resource_size;
};
struct DxvkSharedTextureMetadata {
    UINT Width;
    UINT Height;
    UINT MipLevels;
    UINT ArraySize;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    D3D11_USAGE Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    D3D11_TEXTURE_LAYOUT TextureLayout;
};

// Matches modern DXVK specification layouts for parsing tiled texture assets
typedef struct {
    uint32_t sampleCount;
    uint32_t layoutType; // 0 = Linear, 1 = Tiled/Optimal
    uint32_t tiling;     // VK_IMAGE_TILING_OPTIMAL
    uint32_t format;     // Underlying Vulkan format id mapping
    uint64_t modifier;   // DRM memory layout modifier attributes
} DXVK_Image_Layout_Private;

// Pre-declare structures for compilation order
typedef struct IDXGIVkInteropDevice IDXGIVkInteropDevice;
typedef struct IDXGIVkInteropSurface IDXGIVkInteropSurface;
typedef struct IDXGIVkInteropSurfaceVtbl {
    // IUnknown Core Methods
    HRESULT(STDMETHODCALLTYPE *QueryInterface)(IDXGIVkInteropSurface *This,
                                               REFIID riid, void **ppvObject);
    ULONG(STDMETHODCALLTYPE *AddRef)(IDXGIVkInteropSurface *This);
    ULONG(STDMETHODCALLTYPE *Release)(IDXGIVkInteropSurface *This);

    // DXVK Custom Surface Methods
    void(STDMETHODCALLTYPE *GetDevice)(IDXGIVkInteropSurface *This,
                                       void **ppDevice);

    // This is the bulletproof method to extract the correct VkImage!
    void(STDMETHODCALLTYPE *GetVkImage)(IDXGIVkInteropSurface *This,
                                        uint64_t *pImage, void *pLayout,
                                        void *pFormatInfo);
} IDXGIVkInteropSurfaceVtbl;

struct IDXGIVkInteropSurface {
    IDXGIVkInteropSurfaceVtbl *lpVtbl;
};

typedef VkResult (*PFN_vkCreateBuffer_Flat)(
    VkDevice device, const VkBufferCreateInfo *pCreateInfo,
    const void *pAllocator, uint64_t *pBuffer);
typedef VkResult (*PFN_vkAllocateMemory_Flat)(
    VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo,
    const void *pAllocator, uint64_t *pMemory);
typedef VkResult (*PFN_vkBindBufferMemory_Flat)(VkDevice device,
                                                uint64_t buffer,
                                                uint64_t memory,
                                                uint64_t memoryOffset);
typedef void (*PFN_vkGetBufferMemoryRequirements_Flat)(
    VkDevice device, uint64_t buffer,
    VkMemoryRequirements *pMemoryRequirements);
typedef VkResult (*PFN_vkMapMemory_Flat)(VkDevice device, uint64_t memory,
                                         uint64_t offset, uint64_t size,
                                         uint32_t flags, void **ppData);
typedef void (*PFN_vkUnmapMemory_Flat)(VkDevice device, uint64_t memory);

typedef VkResult (*PFN_vkCreateCommandPool_Flat)(
    VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo,
    const void *pAllocator, uint64_t *pCommandPool);
typedef VkResult (*PFN_vkAllocateCommandBuffers_Flat)(
    VkDevice device, const VkCommandBufferAllocateInfo *pAllocateInfo,
    VkCommandBuffer *pCommandBuffers);
typedef VkResult (*PFN_vkBeginCommandBuffer_Flat)(
    VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo);
typedef VkResult (*PFN_vkEndCommandBuffer_Flat)(VkCommandBuffer commandBuffer);
typedef void (*PFN_vkCmdCopyImageToBuffer_Flat)(
    VkCommandBuffer commandBuffer, uint64_t srcImage, uint32_t srcImageLayout,
    uint64_t dstBuffer, uint32_t regionCount,
    const VkBufferImageCopy *pRegions);
typedef VkResult (*PFN_vkQueueSubmit_Flat)(VkQueue queue, uint32_t submitCount,
                                           const VkSubmitInfo *pSubmits,
                                           VkFence fence);
typedef VkResult (*PFN_vkQueueWaitIdle_Flat)(VkQueue queue);

// Precise vtable layout of DXVK Device Interop, which exposes
// TransitionSurfaceLayout
typedef struct IDXGIVkInteropDevice1Vtbl {
    // IUnknown Core Methods
    HRESULT(STDMETHODCALLTYPE *QueryInterface)(IDXGIVkInteropDevice *This,
                                               REFIID riid, void **ppvObject);
    ULONG(STDMETHODCALLTYPE *AddRef)(IDXGIVkInteropDevice *This);
    ULONG(STDMETHODCALLTYPE *Release)(IDXGIVkInteropDevice *This);

    // DXVK Custom Device Interop Methods
    void(STDMETHODCALLTYPE *GetVulkanHandles)(IDXGIVkInteropDevice *This,
                                              VkInstance *pInstance,
                                              VkPhysicalDevice *pPhysDev,
                                              VkDevice *pDevice);
    void(STDMETHODCALLTYPE *GetSubmissionQueue)(IDXGIVkInteropDevice *This,
                                                void *pQueue,
                                                uint32_t *pQueueFamilyIndex);

    // This method implicitly casts a D3D Texture handle into a Surface layout
    // pointer
    void(STDMETHODCALLTYPE *TransitionSurfaceLayout)(
        IDXGIVkInteropDevice *This, void *pSurface,
        const VkImageSubresourceRange *pSubresources, uint32_t OldLayout,
        uint32_t NewLayout);

    void(STDMETHODCALLTYPE *FlushRenderingCommands)(IDXGIVkInteropDevice *This);
    void(STDMETHODCALLTYPE *LockSubmissionQueue)(IDXGIVkInteropDevice *This);
    void(STDMETHODCALLTYPE *ReleaseSubmissionQueue)(IDXGIVkInteropDevice *This);
    void(STDMETHODCALLTYPE *GetSubmissionQueue1)(IDXGIVkInteropDevice *This,
                                                 void *pQueue,
                                                 uint32_t *pQueueIndex,
                                                 uint32_t *pQueueFamilyIndex);
    HRESULT(STDMETHODCALLTYPE *CreateTexture2DFromVkImage)(
        IDXGIVkInteropDevice *This, const D3D11_TEXTURE2D_DESC *pDesc,
        VkImage vkImage, ID3D11Texture2D **ppTexture2D);
} IDXGIVkInteropDevice1Vtbl;

struct IDXGIVkInteropDevice {
    IDXGIVkInteropDevice1Vtbl *lpVtbl;
};

// Target GUID definitions initialized explicitly for C compilation
static const GUID IID_IDXGIDevice_C = {
    0x54ec77fa,
    0x1377,
    0x44e6,
    {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID IID_IDXGIVkInteropDevice_C = {
    0xe2ef5fa5,
    0xdc21,
    0x4af7,
    {0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23}};
static const GUID IID_IDXGIVkInteropSurface_C = {
    0x5546cf8c,
    0x77e7,
    0x4341,
    {0xb0, 0x5d, 0x8d, 0x4d, 0x50, 0x00, 0xe7, 0x7d}};

// Standard GUID for Direct3D 11's modern device interop layer
static const GUID IID_ID3D11Device1_C = {
    0xa04b27f1,
    0x50c2,
    0x47f6,
    {0x87, 0x93, 0xc4, 0x73, 0xbf, 0x4d, 0xb8, 0x83}};
static const GUID IID_ID3D11Resource_C = {
    0xdc8e6344,
    0x2486,
    0x4c74,
    {0xba, 0x44, 0x05, 0xc4, 0x3e, 0x6a, 0xaa, 0x24}};
static inline void init_unicode_string(UNICODE_STRING *str, const WCHAR *data) {
    str->Length = wcslen(data) * sizeof(WCHAR);
    str->MaximumLength = str->Length + sizeof(WCHAR);
    str->Buffer = (WCHAR *)data;
}

static struct source_info (*get_receiver_info) (struct receiver *receiver);
static NTSTATUS WINAPI (*create_spout_sender) (void *args, ULONG size);
void show_error(HRESULT res, const char *msg) {
    if (!msg) {
        switch (res) {
        case STATUS_FATAL_APP_EXIT:
            msg = "Unknown fatal error";
            break;
        case STATUS_ACCESS_VIOLATION:
            msg = "Spout2PW crashed (access violation)";
            break;
        case STATUS_NO_SUCH_DEVICE:
            msg = "Device crashed or unavailable";
            break;
        case STATUS_NOT_SUPPORTED:
            msg = "Missing a required feature";
            break;
        default:
            msg = "Unknown error";
            break;
        }
    }

    char *dialog_msg = malloc(strlen(msg) + 256);
    sprintf(dialog_msg, "%s (%08lx)\n\n Please see https://lina.yt/s2pw-error for troubleshooting steps.", msg, (long)res);

    ERR("Error: %s\n", dialog_msg);

    // Kick the service status so the window is not closed automatically
    // too quickly.
    service_status.dwCheckPoint++;
    service_status.dwWaitHint = 30000;
    SetServiceStatus(service_handle, &service_status);

    TRACE("Show error message box\n");

    // Hack: https://bugs.winehq.org/show_bug.cgi?id=59393
    AllocConsole();

    MessageBoxA(NULL, dialog_msg, "Spout2PW error", MB_OK | MB_ICONERROR | MB_SERVICE_NOTIFICATION | MB_TOPMOST);
    TRACE("Message box returned\n");

    free(dialog_msg);
}

static uint32_t find_memory_type(VkPhysicalDevice physical_device, uint32_t type_filter, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties mem_properties;
    vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_properties);

    for (uint32_t i = 0; i < mem_properties.memoryTypeCount; i++) {
        if ((type_filter & (1 << i)) && (mem_properties.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return 0xFFFFFFFF;
}


/* Ask the unix side what request id this Proton's win32u actually uses; our
 * vendored server_protocol.h may be numbered for a different wine tree. */
static int d3dkmt_open_reqid(void) {
    static int cached = -1;
    struct reqid_params params = {0};

    if (cached >= 0) return cached;
    cached = UNIX_CALL(get_d3dkmt_reqid, &params) == STATUS_SUCCESS ? (int)params.req : 0;
    if (cached && cached != REQ_d3dkmt_object_open)
        WARN("d3dkmt_object_open is request %d here, not the built-in %d\n",
             cached, REQ_d3dkmt_object_open);
    return cached;
}

static int d3dkmt_fd_wine_ABI_Receiver(SPOUTDXTOC_RECEIVER *spout, uintptr_t kmt_handle){
    /*this is for wine ABI communication which is in official wine 12.0 and higher(possible lower valve wine builds)
    The ABI works by opening global handle using official d3dkmt ABI and then giving the local handle to wine specific d3dkmt escape type D3DKMT_ESCAPE_GET_FD_DESC_WINE to get metadata of the texture as pPrivateDriverData and then giving the same metadata to wine specific d3dkmt escape type D3DKMT_ESCAPE_GET_UNIX_FD_WINE to get the actual fd as pPrivateDriverData
    this ABI works for both NT and KMT handles*/

    NTSTATUS status;
    int fd = -1;
    D3DKMT_OPENADAPTERFROMLUID apdapter = {};
    apdapter.AdapterLuid = SpoutDXToCGetLUIDReciever(spout);
    D3DKMTOpenAdapterFromLuid(&apdapter);
    D3DKMT_CREATEDEVICE d3dDevice = {};
    d3dDevice.hAdapter = apdapter.hAdapter;
    D3DKMTCreateDevice(&d3dDevice);
    D3DKMT_QUERYRESOURCEINFO resource_info = {};
    resource_info.hDevice = d3dDevice.hDevice;
    resource_info.hGlobalShare = kmt_handle;
    status = D3DKMTQueryResourceInfo(&resource_info);

    D3DDDI_OPENALLOCATIONINFO *loinfo= (D3DDDI_OPENALLOCATIONINFO *)calloc(resource_info.NumAllocations ? resource_info.NumAllocations : 1, sizeof(D3DDDI_OPENALLOCATIONINFO));
    void *runtimeData = calloc(resource_info.PrivateRuntimeDataSize ? resource_info.PrivateRuntimeDataSize : 1, 1);
    void *resPrivData = calloc(resource_info.ResourcePrivateDriverDataSize ? resource_info.ResourcePrivateDriverDataSize : 1, 1);
    void *totalPrivData = calloc(resource_info.TotalPrivateDriverDataSize ? resource_info.TotalPrivateDriverDataSize : 1, 1);
    D3DKMT_OPENRESOURCE open;
    memset(&open, 0, sizeof(open));
    D3DKMT_FD_DESC_WINE descs;

    resource_info.pPrivateRuntimeData = runtimeData;
    status = D3DKMTQueryResourceInfo(&resource_info);

    open.hDevice = d3dDevice.hDevice;
    open.hGlobalShare = kmt_handle;
    open.NumAllocations = resource_info.NumAllocations;
    open.pOpenAllocationInfo = loinfo;
    open.pPrivateRuntimeData = runtimeData;
    open.PrivateRuntimeDataSize = resource_info.PrivateRuntimeDataSize;
    open.pResourcePrivateDriverData = resPrivData;
    open.ResourcePrivateDriverDataSize = resource_info.ResourcePrivateDriverDataSize;
    open.pTotalPrivateDriverDataBuffer = totalPrivData;
    open.TotalPrivateDriverDataBufferSize = resource_info.TotalPrivateDriverDataSize;

    status = D3DKMTOpenResource(&open);

    if (status != STATUS_SUCCESS) {
        ERR("OpenResource failed: 0x%08lX\n", (unsigned long)status);
        goto exit;
    }

    D3DKMT_ESCAPE wine_esc = {0};
    wine_esc.Type = D3DKMT_ESCAPE_GET_FD_DESC_WINE;
    //technically you want to send resource handle instead of allocation handle, inside of wine ABI atm, allocation handle is being forwarded to resource handle for this but due to structure of wine and aldready decided changes of wine for future, the roles gonna get reversed and fd gonna get saved inside of allocation handle and resource handle will get redirected to allocation handle for sake of backwards compatibility, so for sake of proper forward compatibility with future wine updates we'll send the allocation handle.
    wine_esc.hContext = loinfo[0].hAllocation;
    wine_esc.pPrivateDriverData = &descs;
    wine_esc.PrivateDriverDataSize = sizeof(D3DKMT_FD_DESC_WINE);
    status = D3DKMTEscape(&wine_esc);
    if(status != STATUS_SUCCESS){
        ERR("could not get the kmt metadata with status %d\n",status);
        goto exit;
    }else{
        WARN("Got the matadata with type of %i", descs.Type);
    }
    /*if(descs->Type == D3DKMT_FD_NONE_WINE){
        ERR("the handle does not contain an fd\n");
        goto exit;
    }*/
    wine_esc.Type = D3DKMT_ESCAPE_GET_UNIX_FD_WINE;
    wine_esc.PrivateDriverDataSize = sizeof(fd);
    status = D3DKMTEscape(&wine_esc);
    if(status != STATUS_SUCCESS){
        ERR("could not get the kmt fd with status %d\n", status);
        goto exit;
    }
    fd = *(int *)(wine_esc.pPrivateDriverData);
    vkchangexpect = num_receivers;
exit:
    D3DKMT_DESTROYALLOCATION dest_allocation;
    memset(&dest_allocation, 0, sizeof(dest_allocation));
    dest_allocation.hDevice = d3dDevice.hDevice;
    dest_allocation.hResource = open.hResource;
    dest_allocation.phAllocationList = NULL;
    dest_allocation.AllocationCount = 0;
    D3DKMTDestroyAllocation(&dest_allocation);
    D3DKMT_DESTROYDEVICE dest_device;
    memset(&dest_device, 0, sizeof(dest_device));
    dest_device.hDevice = d3dDevice.hDevice;
    D3DKMTDestroyDevice(&dest_device);
    D3DKMT_CLOSEADAPTER close_adapter;
    memset(&close_adapter, 0, sizeof(close_adapter));
    close_adapter.hAdapter = apdapter.hAdapter;
    D3DKMTCloseAdapter(&close_adapter);
    free(loinfo);
    free(runtimeData);
    free(resPrivData);
    free(totalPrivData);
    return fd;
}

static int d3dkmt_fd_wine_ABI_Sender(SPOUTDXTOC_SENDER *spout, uintptr_t kmt_handle){
    /*this is for wine ABI communication which is in official wine 12.0 and higher(possible lower valve wine builds)
     *   The ABI works by opening global handle using official d3dkmt ABI and then giving the local handle to wine specific d3dkmt escape type D3DKMT_ESCAPE_GET_FD_DESC_WINE to get metadata of the texture as pPrivateDriverData and then giving the same metadata to wine specific d3dkmt escape type D3DKMT_ESCAPE_GET_UNIX_FD_WINE to get the actual fd as pPrivateDriverData
     *   this ABI works for both NT and KMT handles*/

    NTSTATUS status;
    int fd = -1;
    D3DKMT_OPENADAPTERFROMLUID apdapter = {};
    apdapter.AdapterLuid = SpoutDXToCGetLUIDSender(spout);
    D3DKMTOpenAdapterFromLuid(&apdapter);
    D3DKMT_CREATEDEVICE d3dDevice = {};
    d3dDevice.hAdapter = apdapter.hAdapter;
    D3DKMTCreateDevice(&d3dDevice);
    D3DKMT_QUERYRESOURCEINFO resource_info = {};
    resource_info.hDevice = d3dDevice.hDevice;
    resource_info.hGlobalShare = kmt_handle;
    status = D3DKMTQueryResourceInfo(&resource_info);

    D3DDDI_OPENALLOCATIONINFO *loinfo= (D3DDDI_OPENALLOCATIONINFO *)calloc(resource_info.NumAllocations ? resource_info.NumAllocations : 1, sizeof(D3DDDI_OPENALLOCATIONINFO));
    void *runtimeData = calloc(resource_info.PrivateRuntimeDataSize ? resource_info.PrivateRuntimeDataSize : 1, 1);
    void *resPrivData = calloc(resource_info.ResourcePrivateDriverDataSize ? resource_info.ResourcePrivateDriverDataSize : 1, 1);
    void *totalPrivData = calloc(resource_info.TotalPrivateDriverDataSize ? resource_info.TotalPrivateDriverDataSize : 1, 1);
    D3DKMT_OPENRESOURCE open;
    memset(&open, 0, sizeof(open));
    D3DKMT_FD_DESC_WINE descs;

    resource_info.pPrivateRuntimeData = runtimeData;
    status = D3DKMTQueryResourceInfo(&resource_info);

    open.hDevice = d3dDevice.hDevice;
    open.hGlobalShare = kmt_handle;
    open.NumAllocations = resource_info.NumAllocations;
    open.pOpenAllocationInfo = loinfo;
    open.pPrivateRuntimeData = runtimeData;
    open.PrivateRuntimeDataSize = resource_info.PrivateRuntimeDataSize;
    open.pResourcePrivateDriverData = resPrivData;
    open.ResourcePrivateDriverDataSize = resource_info.ResourcePrivateDriverDataSize;
    open.pTotalPrivateDriverDataBuffer = totalPrivData;
    open.TotalPrivateDriverDataBufferSize = resource_info.TotalPrivateDriverDataSize;

    status = D3DKMTOpenResource(&open);

    if (status != STATUS_SUCCESS) {
        ERR("OpenResource failed: 0x%08lX\n", (unsigned long)status);
        goto exit;
    }

    D3DKMT_ESCAPE wine_esc = {0};
    wine_esc.Type = D3DKMT_ESCAPE_GET_FD_DESC_WINE;
    //technically you want to send resource handle instead of allocation handle, inside of wine ABI atm, allocation handle is being redirected to resource handle for this but due to structure of wine and aldready decided changes of wine for future, the roles gonna get reversed and fd gonna get saved inside of allocation handle and resource handle will get redirected to allocation handle for sake of backwards compatibility, so for sake of proper forward compatibility with future wine updates we'll send the allocation handle.
    wine_esc.hContext = loinfo[0].hAllocation;
    wine_esc.pPrivateDriverData = &descs;
    wine_esc.PrivateDriverDataSize = sizeof(D3DKMT_FD_DESC_WINE);
    status = D3DKMTEscape(&wine_esc);
    if(status != STATUS_SUCCESS){
        ERR("could not get the kmt metadata with status %d\n",status);
        goto exit;
    }else{
        WARN("Got the matadata with type of %i", descs.Type);
    }
    wine_esc.Type = D3DKMT_ESCAPE_GET_UNIX_FD_WINE;
    wine_esc.PrivateDriverDataSize = sizeof(fd);
    status = D3DKMTEscape(&wine_esc);
    if(status != STATUS_SUCCESS){
        ERR("could not get the kmt fd with status %d\n", status);
        goto exit;
    }
    fd = *(int *)(wine_esc.pPrivateDriverData);
    vkchangexpect = num_receivers;
exit:
    D3DKMT_DESTROYALLOCATION dest_allocation;
    memset(&dest_allocation, 0, sizeof(dest_allocation));
    dest_allocation.hDevice = d3dDevice.hDevice;
    dest_allocation.hResource = open.hResource;
    dest_allocation.phAllocationList = NULL;
    dest_allocation.AllocationCount = 0;
    D3DKMTDestroyAllocation(&dest_allocation);
    D3DKMT_DESTROYDEVICE dest_device;
    memset(&dest_device, 0, sizeof(dest_device));
    dest_device.hDevice = d3dDevice.hDevice;
    D3DKMTDestroyDevice(&dest_device);
    D3DKMT_CLOSEADAPTER close_adapter;
    memset(&close_adapter, 0, sizeof(close_adapter));
    close_adapter.hAdapter = apdapter.hAdapter;
    D3DKMTCloseAdapter(&close_adapter);
    free(loinfo);
    free(runtimeData);
    free(resPrivData);
    free(totalPrivData);
    return fd;
}

static int kmtovk(uintptr_t kmt_handle){
    NTSTATUS status;
    int fd = -1;
    obj_handle_t fdhandle;
    int reqid = d3dkmt_open_reqid();
    SERVER_START_REQ(d3dkmt_object_open) {
        if (reqid) req->__header.req = reqid;
        req->type = D3DKMT_RESOURCE;
        req->global = (d3dkmt_handle_t)kmt_handle;
        status = wine_server_call(req);
        fdhandle = reply->handle;
    }
    SERVER_END_REQ;
    if(status != STATUS_SUCCESS){
        ERR("Couldn't get the fd handle: %d\n",status);
        return fd;
    }
    
    HANDLE testhandle = wine_server_ptr_handle(fdhandle);
    status = wine_server_handle_to_fd(testhandle ,GENERIC_ALL, &fd, NULL);
    NtClose(testhandle);
    if(status != STATUS_SUCCESS){
        ERR("Couldn't get the fd: %d\n", status);
        return fd;
    }

    vkchangexpect = num_receivers;
    TRACE("handle is %lx, with number of Receivers of: %d and expecting changes with the amount of: %d\n",testhandle, num_receivers, vkchangexpect);
    return fd;
}

static HANDLE open_shared_resource(uintptr_t kmt_handle) {
    struct shared_resource_open inbuff;

    HANDLE shared_resource = CreateFileW(L"\\\\.\\SharedGpuResource",GENERIC_READ | GENERIC_WRITE,0,NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);

    if (shared_resource == INVALID_HANDLE_VALUE) {
        ERR("Failed to open SharedGpuResource device (error %lu)\n", GetLastError());
        return INVALID_HANDLE_VALUE;
    }
    inbuff.kmt_handle = wine_server_obj_handle((HANDLE)kmt_handle);
    BOOL success = DeviceIoControl(shared_resource,IOCTL_SHARED_GPU_RESOURCE_OPEN,&inbuff, sizeof(inbuff),NULL, 0,NULL,NULL);

    if (!success) {
        ERR("DeviceIoControl(IOCTL_SHARED_GPU_RESOURCE_OPEN) failed (error %lu)\n", GetLastError());
        ERR("kmt_handle raw value: 0x%x\n", kmt_handle);
        ERR("inbuff.kmt_handle: 0x%x\n", inbuff.kmt_handle);
        ERR("sizeof(inbuff): %zu\n", sizeof(inbuff));
        CloseHandle(shared_resource);
        return INVALID_HANDLE_VALUE;
    }

    return shared_resource;
}

static NTSTATUS get_shared_metadata(HANDLE handle, void *buf, uint32_t buf_size, uint32_t *metadata_size) {
    DWORD ret_size;
    bool ret = DeviceIoControl(handle, IOCTL_SHARED_GPU_RESOURCE_GET_METADATA, NULL, 0, buf, buf_size, &ret_size, NULL);
    if(!ret){
        DWORD err = GetLastError();
        ERR("Failed to get shared metadata, error %lu\n", err);
        return err;
    }else if (metadata_size){
        *metadata_size = ret_size;
    }
    return ret;
}

static NTSTATUS get_shared_info(HANDLE handle, struct shared_resource_info *info) {
    BOOL success = DeviceIoControl(handle, IOCTL_SHARED_GPU_RESOURCE_GET_INFO, NULL, 0, info, sizeof(*info), NULL, NULL);
    if (!success) {
        DWORD err = GetLastError();
        ERR("Failed to get shared info, error %lu\n", err);
        return err;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI kmt_create_spout_sender(void *args, ULONG size){
    struct receiver_params *params = args;
    struct pw_consumer_shared *consumer = params->receiver;
    //preventing a race condition where the sender names are being updated and the thread needs to loop, so before sender names being updated, it detects a new sender name and registers itself
    if(sendernames_thread_handle)
        SuspendThread(sendernames_thread_handle);
    consumer->spout_sender = SpoutDXToCAddSender(consumer->name, consumer->width, consumer->height, DXGI_FORMAT_B8G8R8A8_UNORM, spout_names, &(consumer->handle));
    SPOUTDXTOC_NAMELIST new_list = {0};
    SPOUTDXTOC_NAMELIST added = {0};
    SPOUTDXTOC_NAMELIST removed = {0};
    SpoutDXToCGetSenderList(spout_names, &list, &new_list, &added, &removed);
    SpoutDXToCNamelistClear(&list);
    SpoutDXToCNamelistClear(&added);
    SpoutDXToCNamelistClear(&removed);
    list = new_list;
    if(sendernames_thread_handle)
        ResumeThread(sendernames_thread_handle);
    HANDLE memhandle = open_shared_resource(consumer->handle);
    obj_handle_t unix_resource;
    DeviceIoControl(memhandle,IOCTL_SHARED_GPU_RESOURCE_GET_UNIX_RESOURCE,NULL, 0, &unix_resource, sizeof(unix_resource),NULL,NULL);
    wine_server_handle_to_fd(wine_server_ptr_handle(unix_resource),GENERIC_ALL, &consumer->dxfd, NULL);
    consumer->type = 1;
    NtClose(wine_server_ptr_handle(unix_resource));
    NtClose(memhandle);
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI vk_create_spout_sender(void *args, ULONG size){
    struct receiver_params *params = args;
    struct pw_consumer_shared *consumer = params->receiver;
    //preventing a race condition where the sender names are being updated and the thread needs to loop, so before sender names being updated, it detects a new sender name and registers itself
    if(sendernames_thread_handle)
        SuspendThread(sendernames_thread_handle);
    consumer->spout_sender = SpoutDXToCAddSender(consumer->name, consumer->width, consumer->height, DXGI_FORMAT_B8G8R8A8_UNORM, spout_names, &(consumer->handle));
    SPOUTDXTOC_NAMELIST new_list = {0};
    SPOUTDXTOC_NAMELIST added = {0};
    SPOUTDXTOC_NAMELIST removed = {0};
    SpoutDXToCGetSenderList(spout_names, &list, &new_list, &added, &removed);
    SpoutDXToCNamelistClear(&list);
    SpoutDXToCNamelistClear(&added);
    SpoutDXToCNamelistClear(&removed);
    list = new_list;
    if(sendernames_thread_handle)
        ResumeThread(sendernames_thread_handle);
    consumer->dxfd = kmtovk(consumer->handle);
    consumer->type = 1;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI interop_create_spout_sender(void *args, ULONG size){
    struct receiver_params *params = args;
    struct pw_consumer_shared *consumer = params->receiver;
    //preventing a race condition where the sender names are being updated and the thread needs to loop, so before sender names being updated, it detects a new sender name and registers itself
    if(sendernames_thread_handle)
        SuspendThread(sendernames_thread_handle);
    consumer->spout_sender = SpoutDXToCAddSender(consumer->name, consumer->width, consumer->height, DXGI_FORMAT_B8G8R8A8_UNORM, spout_names, &(consumer->handle));
    SPOUTDXTOC_NAMELIST new_list = {0};
    SPOUTDXTOC_NAMELIST added = {0};
    SPOUTDXTOC_NAMELIST removed = {0};
    SpoutDXToCGetSenderList(spout_names, &list, &new_list, &added, &removed);
    SpoutDXToCNamelistClear(&list);
    SpoutDXToCNamelistClear(&added);
    SpoutDXToCNamelistClear(&removed);
    list = new_list;
    if(sendernames_thread_handle)
        ResumeThread(sendernames_thread_handle);

    ID3D11Texture2D *sharedTexture = NULL;

    if (SpoutDXToCGetSenderTexture(consumer->spout_sender, (LONG_PTR **)&sharedTexture)) {
        TRACE("Got texture: %lx\n", PtrToUlong(sharedTexture));
    } else {
        WARN("Failed to get texture\n");
    }

    D3D11_TEXTURE2D_DESC pDesc;
    sharedTexture->lpVtbl->GetDesc(sharedTexture, &pDesc);
    TRACE("bind desc: %dx\n", pDesc.BindFlags);

    ID3D11Device *pDevice = NULL;
    ID3D11DeviceContext *pContext = NULL;
    IDXGIVkInteropDevice *pDxvkInterop = NULL;
    VkInstance vkInstance = NULL;
    VkPhysicalDevice vkPhysDev = NULL;
    VkDevice vkDevice = NULL;

    if (pDevice == NULL) {
        if (!SpoutDXToCGetSenderDXDevice(consumer->spout_sender, &pDevice)) {
            ERR("[-] Error: Failed to fetch DXVK Device from Spout!\n");
            //return false;
        }
    }
    if (pContext == NULL) {
        pDevice->lpVtbl->GetImmediateContext(pDevice, &pContext);
    }
    if (pDxvkInterop == NULL) {
        IDXGIDevice *pDxgiDevice = NULL;
        pDevice->lpVtbl->QueryInterface(pDevice, &IID_IDXGIDevice_C,
                                        (void **)&pDxgiDevice);

        HRESULT hr = pDxgiDevice->lpVtbl->QueryInterface(pDxgiDevice, &IID_IDXGIVkInteropDevice_C, (void **)&pDxvkInterop);
        pDxgiDevice->lpVtbl->Release(pDxgiDevice);
        if (FAILED(hr)) {
            ERR("[-] Error: Failed to fetch DXVK Device Interop! Check overrides.\n");
            //return false;
        }
    }
    TRACE("Looks like we got the VK Device Interop!\n");

    // Extract underlying handles safely via structural tracking offsets
    if (vkInstance == NULL || vkPhysDev == NULL || vkDevice == NULL) {
        pDxvkInterop->lpVtbl->GetVulkanHandles(pDxvkInterop, &vkInstance, &vkPhysDev, &vkDevice);
    }
    TRACE("pe dev=%p first qword=%#llx\n", vkDevice, *(unsigned long long *)vkDevice);
    if (vkInstance == NULL || vkPhysDev == NULL || vkDevice == NULL) {
        ERR("Failed to get Vulkan handles! Instance: %p, Phys Device: %p, Device: %p",vkInstance, vkPhysDev, vkDevice);
        //return false;
    }
    //return true;

    // =========================================================================
    // Route through IDXGIResource first to securely fetch Interop
    // Surface
    // =========================================================================
    IDXGIVkInteropSurface *pDxvkSurface = NULL;
    HRESULT hr = sharedTexture->lpVtbl->QueryInterface(sharedTexture, &IID_IDXGIVkInteropSurface_C, (void **)&pDxvkSurface);
    if (FAILED(hr)) {
        ERR("Fatal Error: D3D11 Texture directly rejected IDXGIVkInteropSurface mapping.\n");
        return 0;
    }

    // =========================================================================
    // Safe Extraction via Official DXVK Vtable Method
    // =========================================================================
    uint64_t flatSrcVkImage = 0;
    DXVK_Image_Layout_Private dxvkImageLayout = {0};

    // Pass a pointer to our flat integer variable to receive the real handle
    pDxvkSurface->lpVtbl->GetVkImage(pDxvkSurface, &flatSrcVkImage, &dxvkImageLayout, NULL);

    TRACE("DXVK Handles Resolved. Instance: %p, Device: %p, VkImage: 0x%llX, Layout Tiling Type: %u\n", vkInstance, vkDevice, (unsigned long long)flatSrcVkImage,dxvkImageLayout.layoutType);

    pDxvkInterop->lpVtbl->Release(pDxvkInterop);
    pDxvkSurface->lpVtbl->Release(pDxvkSurface);
    pContext->lpVtbl->Release(pContext);

    vkchangexpect = num_receivers;

    consumer->vk_image = flatSrcVkImage;
    consumer->type = 0;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI ABI_create_spout_sender(void *args, ULONG size){
    struct receiver_params *params = args;
    struct pw_consumer_shared *consumer = params->receiver;
    //preventing a race condition where the sender names are being updated and the thread needs to loop, so before sender names being updated, it detects a new sender name and registers itself
    if(sendernames_thread_handle)
        SuspendThread(sendernames_thread_handle);
    consumer->spout_sender = SpoutDXToCAddSender(consumer->name, consumer->width, consumer->height, DXGI_FORMAT_B8G8R8A8_UNORM, spout_names, &(consumer->handle));
    SPOUTDXTOC_NAMELIST new_list = {0};
    SPOUTDXTOC_NAMELIST added = {0};
    SPOUTDXTOC_NAMELIST removed = {0};
    SpoutDXToCGetSenderList(spout_names, &list, &new_list, &added, &removed);
    SpoutDXToCNamelistClear(&list);
    SpoutDXToCNamelistClear(&added);
    SpoutDXToCNamelistClear(&removed);
    list = new_list;
    if(sendernames_thread_handle)
        ResumeThread(sendernames_thread_handle);
    consumer->dxfd = d3dkmt_fd_wine_ABI_Sender(consumer->spout_sender ,consumer->handle);
    consumer->type = 1;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI destroy_spout_sender(void *args, ULONG size){
    struct receiver_params *params = args;
    struct pw_consumer_shared *consumer = params->receiver;
    if(sendernames_thread_handle)
        SuspendThread(sendernames_thread_handle);
    //preventing a race condition where the sender names are being updated and the thread needs to loop, so before sender names being updated, it detects a new sender name and registers itself
    SpoutDXToCFreeSender(consumer->spout_sender, spout_names, consumer->name);
    SPOUTDXTOC_NAMELIST new_list = {0};
    SPOUTDXTOC_NAMELIST added = {0};
    SPOUTDXTOC_NAMELIST removed = {0};
    SpoutDXToCGetSenderList(spout_names, &list, &new_list, &added, &removed);
    SpoutDXToCNamelistClear(&list);
    SpoutDXToCNamelistClear(&added);
    SpoutDXToCNamelistClear(&removed);
    list = new_list;
    if(sendernames_thread_handle)
        ResumeThread(sendernames_thread_handle);
    TRACE("sender destroyed returning...\n");
    return STATUS_SUCCESS;
}
static void trigger_restart(void) {
    TRACE("Restarting service due to error\n");
    do_restart = true;
    SetEvent(exit_event);
}

static DWORD WINAPI receiver_thread(void *arg) {
    struct receiver *receiver = arg;
    struct create_source_params params = {
        .sender_name = receiver->name,
        .receiver = receiver,
        .info = &(receiver->info),
    };

    TRACE("Receiver thread starting for %s, Creating source\n", receiver->name);
    NTSTATUS ret = UNIX_CALL(create_source, &params);
    //TODO: error handle this

    return STATUS_SUCCESS;
}

static struct source_info get_receiver_info_interop (struct receiver *receiver){
    SPOUTDXTOC_RECEIVER *spout = receiver->spout;
    SPOUTDXTOC_SENDERINFO info;
    struct source_info ret = {.opaque_fd = -1};
    D3D11_TEXTURE2D_DESC1 dxmetadata = {0};

    TRACE("Updating receiver %p -> %p (%s)\n", receiver, spout, receiver->name);

    if (!SpoutDXToCIsConnected(spout)) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Not connected\n");
        return ret;
    }

    TRACE("getting spout info\n");
    bool spoutinfo;

    if (!(spoutinfo = SpoutDXToCGetSenderInfo(spout, &info, &vkchangexpect))) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Failed to get sender info (disconnected?)\n");
        return ret;
    }

    TRACE("Sender %s: %dx%d fps=%f fmt=%d handle=0x%lx usage=0x%x changed=%d\n", receiver->name, info.width, info.height, info.fps, info.format, info.shareHandle, info.usage, info.changed);

    ret.usage = info.usage;
    ret.fps = info.fps;

    receiver->force_update = true;

    TRACE("getting spout metadata\n");
    if(!spoutinfo || SpoutDXToCGetMetaData(spout, &dxmetadata)){
        WARN("couldn't get metadata\n");
        return ret;
    }

    ret.width = dxmetadata.Width;
    ret.height = dxmetadata.Height;
    ret.format = dxmetadata.Format;
    ret.bind_flags = dxmetadata.BindFlags;

    TRACE("DX texture metadata:\n");
    TRACE("Width          = %d\n", dxmetadata.Width);
    TRACE("Height         = %d\n", dxmetadata.Height);
    TRACE("MipLevels      = %d\n", dxmetadata.MipLevels);
    TRACE("ArraySize      = %d\n", dxmetadata.ArraySize);
    TRACE("Format         = %d\n", dxmetadata.Format);
    TRACE("SampleDesc     = %d, %d\n", dxmetadata.SampleDesc.Count, dxmetadata.SampleDesc.Quality);
    TRACE("Usage          = %d\n", dxmetadata.Usage);
    TRACE("BindFlags      = 0x%x\n", dxmetadata.BindFlags);
    TRACE("CPUAccessFlags = 0x%x\n", dxmetadata.CPUAccessFlags);
    TRACE("MiscFlags      = 0x%x\n", dxmetadata.MiscFlags);
    TRACE("TextureLayout  = %d\n", dxmetadata.TextureLayout);

    ID3D11Texture2D *sharedTexture = NULL;

    if (SpoutDXToCGetReceiverTexture(spout, (LONG_PTR **)&sharedTexture)) {
        TRACE("Got texture: %lx\n", PtrToUlong(sharedTexture));
    } else {
        WARN("Failed to get texture\n");
    }

    ID3D11Device *pDevice = NULL;
    ID3D11DeviceContext *pContext = NULL;
    IDXGIVkInteropDevice *pDxvkInterop = NULL;
    VkInstance vkInstance = NULL;
    VkPhysicalDevice vkPhysDev = NULL;
    VkDevice vkDevice = NULL;

    if (pDevice == NULL) {
        if (!SpoutDXToCGetReceiverDXDevice(spout, &pDevice)) {
            ERR("[-] Error: Failed to fetch DXVK Device from Spout!\n");
            //return false;
        }
    }
    if (pContext == NULL) {
        pDevice->lpVtbl->GetImmediateContext(pDevice, &pContext);
    }
    if (pDxvkInterop == NULL) {
        IDXGIDevice *pDxgiDevice = NULL;
        pDevice->lpVtbl->QueryInterface(pDevice, &IID_IDXGIDevice_C, (void **)&pDxgiDevice);

        HRESULT hr = pDxgiDevice->lpVtbl->QueryInterface(pDxgiDevice, &IID_IDXGIVkInteropDevice_C, (void **)&pDxvkInterop);
        pDxgiDevice->lpVtbl->Release(pDxgiDevice);
        if (FAILED(hr)) {
            ERR("[-] Error: Failed to fetch DXVK Device Interop! Check overrides.\n");
            //return false;
        }
    }
    TRACE("Looks like we got the VK Device Interop!\n");

    // Extract underlying handles safely via structural tracking offsets
    if (vkInstance == NULL || vkPhysDev == NULL || vkDevice == NULL) {
        pDxvkInterop->lpVtbl->GetVulkanHandles(pDxvkInterop, &vkInstance, &vkPhysDev, &vkDevice);
    }
    if (vkInstance == NULL || vkPhysDev == NULL || vkDevice == NULL) {
        ERR("Failed to get Vulkan handles! Instance: %p, Phys Device: %p, Device: %p",
        vkInstance, vkPhysDev, vkDevice);
        //return false;
    }
    //return true;

    D3D11_TEXTURE2D_DESC pDesc;
    sharedTexture->lpVtbl->GetDesc(sharedTexture, &pDesc);
    TRACE("bind desc: %dx\n", pDesc.BindFlags);

    ret.bind_flags = pDesc.BindFlags;
    ret.width = pDesc.Width;
    ret.height = pDesc.Height;
    ret.usage = pDesc.Usage;
    ret.format = pDesc.Format;

    // =========================================================================
    // Route through IDXGIResource first to securely fetch Interop
    // Surface
    // =========================================================================
    IDXGIVkInteropSurface *pDxvkSurface = NULL;
    HRESULT hr = sharedTexture->lpVtbl->QueryInterface(sharedTexture, &IID_IDXGIVkInteropSurface_C, (void **)&pDxvkSurface);
    if (FAILED(hr)) {
        ERR("Fatal Error: D3D11 Texture directly rejected IDXGIVkInteropSurface mapping.\n");
        //return 0;
    }

    // =========================================================================
    // Safe Extraction via Official DXVK Vtable Method
    // =========================================================================
    uint64_t flatSrcVkImage = 0;
    DXVK_Image_Layout_Private dxvkImageLayout = {0};

    // Pass a pointer to our flat integer variable to receive the real handle
    pDxvkSurface->lpVtbl->GetVkImage(pDxvkSurface, &flatSrcVkImage, &dxvkImageLayout, NULL);

    TRACE("DXVK Handles Resolved. Instance: %p, Device: %p, VkImage: 0x%llX, Layout Tiling Type: %u\n", vkInstance, vkDevice, (unsigned long long)flatSrcVkImage,dxvkImageLayout.layoutType);

    pDxvkInterop->lpVtbl->Release(pDxvkInterop);
    pContext->lpVtbl->Release(pContext);
    pDxvkSurface->lpVtbl->Release(pDxvkSurface);

    ret.vk_image= flatSrcVkImage;

    if(!ret.vk_image){
        ERR("Could not extract vk-image\n");
    }

    ret.type = 0;

    vkchangexpect = num_receivers;
    ret.flags |= RECEIVER_TEXTURE_UPDATED;

    return ret;
}

//TODO: remove checks that were for receiver theread loops
static struct source_info get_receiver_info_kmt (struct receiver *receiver) {
    SPOUTDXTOC_RECEIVER *spout = receiver->spout;
    SPOUTDXTOC_SENDERINFO info;
    struct source_info ret = {.opaque_fd = -1};

    int fd;
    NTSTATUS status;
    obj_handle_t unix_resource;
    D3D11_TEXTURE2D_DESC1 dxmetadata;
    uint32_t ret_size;
    struct DxvkSharedTextureMetadata metadata;
    struct shared_resource_info shared_resource_info;

    TRACE("Updating receiver %p -> %p (%s)\n", receiver, spout, receiver->name);

    if (!SpoutDXToCIsConnected(spout)) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Not connected\n");
        return ret;
    }
    bool spoutinfo;
    if (!(spoutinfo = SpoutDXToCGetSenderInfo(spout, &info,&vkchangexpect))) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Failed to get sender info (disconnected?)\n");
        return ret;
    }

    uintptr_t share_handle = info.shareHandle;

    TRACE("Sender %s: %dx%d fps=%f fmt=%d handle=0x%lx usage=0x%x changed=%d\n", receiver->name, info.width, info.height, info.fps,info.format, info.shareHandle, info.usage, info.changed);

    ret.usage = info.usage;
    ret.fps = info.fps;

    if(!spoutinfo || SpoutDXToCGetMetaData(spout, &dxmetadata)){
        WARN("couldn't get metadata\n");
        return ret;
    }

    HANDLE memhandle = open_shared_resource(info.shareHandle);
    if (memhandle == INVALID_HANDLE_VALUE) {
        ret.flags |= RECEIVER_TEXTURE_INVALID;
        WARN("Share handle open failed\n");
        return ret;
    }

    TRACE("Share handle opened: 0x%lx -> 0x%lx\n", share_handle, HandleToLong(memhandle));

    Sleep(50);

    TRACE("Update DX Texture\n");
    if (!SpoutDXToCUpdateDXTexture(spout, &info)) {
        WARN("Failed to update DX texture\n");
        ret.flags |= RECEIVER_TEXTURE_INVALID;
        NtClose(memhandle);
        return ret;
    }

    if (!get_shared_metadata(memhandle, &metadata, sizeof(metadata), &ret_size)) {
        TRACE("-> metadata failed\n");
        goto no_metadata;
    }

    if (ret_size != sizeof(metadata)) {
        ERR("Metadata size mismatch, expected 0x%x, got 0x%x\n", (int)sizeof(metadata), ret_size);
        goto no_metadata;
    }

    TRACE("DX texture metadata:\n");
    TRACE("Width          = %d\n", metadata.Width);
    TRACE("Height         = %d\n", metadata.Height);
    TRACE("MipLevels      = %d\n", metadata.MipLevels);
    TRACE("ArraySize      = %d\n", metadata.ArraySize);
    TRACE("Format         = %d\n", metadata.Format);
    TRACE("SampleDesc     = %d, %d\n", metadata.SampleDesc.Count, metadata.SampleDesc.Quality);
    TRACE("Usage          = %d\n", metadata.Usage);
    TRACE("BindFlags      = 0x%x\n", metadata.BindFlags);
    TRACE("CPUAccessFlags = 0x%x\n", metadata.CPUAccessFlags);
    TRACE("MiscFlags      = 0x%x\n", metadata.MiscFlags);
    TRACE("TextureLayout  = %d\n", metadata.TextureLayout);

    // Sanity check
    if (!metadata.Width || !metadata.Height) {
        ERR("Metadata is invalid\n");
        goto no_metadata;
    }

    ret.width = metadata.Width;
    ret.height = metadata.Height;
    ret.format = metadata.Format;
    ret.bind_flags = metadata.BindFlags;

no_metadata:
    if (get_shared_info(memhandle, &shared_resource_info)) {
        TRACE("-> info failed\n");
        goto no_resource_size;
    }

    TRACE("Resource Size  = 0x%llx\n", (long long)shared_resource_info.resource_size);
    ret.resource_size = shared_resource_info.resource_size;

no_resource_size:
    if (!DeviceIoControl(memhandle,IOCTL_SHARED_GPU_RESOURCE_GET_UNIX_RESOURCE,NULL, 0, &unix_resource, sizeof(unix_resource),NULL,NULL)) {
        ret.flags |= RECEIVER_TEXTURE_INVALID;
        TRACE("-> kmt handle failed\n");
        NtClose(memhandle);
        return ret;
    }

    status = wine_server_handle_to_fd(wine_server_ptr_handle(unix_resource),GENERIC_ALL, &fd, NULL);
    NtClose(wine_server_ptr_handle(unix_resource));
    NtClose(memhandle);
    if (status != STATUS_SUCCESS) {
        ret.flags |= RECEIVER_TEXTURE_INVALID;
        TRACE("-> failed to convert handle to fd\n");
        return ret;
    }

    TRACE("New texture OPAQUE fd: %d\n", fd);

    ret.opaque_fd = fd;
    ret.flags |= RECEIVER_TEXTURE_UPDATED;
    receiver->force_update = false;
    ret.type = 1;

    return ret;
}

static struct source_info get_receiver_info_vk (struct receiver *receiver) {
    SPOUTDXTOC_RECEIVER *spout = receiver->spout;
    SPOUTDXTOC_SENDERINFO info;
    struct source_info ret = {.opaque_fd = -1};
    D3D11_TEXTURE2D_DESC1 dxmetadata = {0};

    TRACE("Updating receiver %p -> %p (%s)\n", receiver, spout, receiver->name);

    if (!SpoutDXToCIsConnected(spout)) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Not connected\n");
        return ret;
    }

    TRACE("getting spout info\n");
    bool spoutinfo;

    if (!(spoutinfo = SpoutDXToCGetSenderInfo(spout, &info, &vkchangexpect))) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Failed to get sender info (disconnected?)\n");
        return ret;
    }

    TRACE("Sender %s: %dx%d fps=%f fmt=%d handle=0x%lx usage=0x%x changed=%d\n", receiver->name, info.width, info.height, info.fps, info.format, info.shareHandle, info.usage, info.changed);

    ret.usage = info.usage;
    ret.fps = info.fps;

    receiver->force_update = true;

    TRACE("getting spout metadata\n");
    if(!spoutinfo || SpoutDXToCGetMetaData(spout, &dxmetadata)){
        WARN("couldn't get metadata\n");
        return ret;
    }

    ret.width = dxmetadata.Width;
    ret.height = dxmetadata.Height;
    ret.format = dxmetadata.Format;
    ret.bind_flags = dxmetadata.BindFlags;

    TRACE("DX texture metadata:\n");
    TRACE("Width          = %d\n", dxmetadata.Width);
    TRACE("Height         = %d\n", dxmetadata.Height);
    TRACE("MipLevels      = %d\n", dxmetadata.MipLevels);
    TRACE("ArraySize      = %d\n", dxmetadata.ArraySize);
    TRACE("Format         = %d\n", dxmetadata.Format);
    TRACE("SampleDesc     = %d, %d\n", dxmetadata.SampleDesc.Count, dxmetadata.SampleDesc.Quality);
    TRACE("Usage          = %d\n", dxmetadata.Usage);
    TRACE("BindFlags      = 0x%x\n", dxmetadata.BindFlags);
    TRACE("CPUAccessFlags = 0x%x\n", dxmetadata.CPUAccessFlags);
    TRACE("MiscFlags      = 0x%x\n", dxmetadata.MiscFlags);
    TRACE("TextureLayout  = %d\n", dxmetadata.TextureLayout);

    int fd = kmtovk(info.shareHandle);

    if(fd == -1){
        ret.flags |= RECEIVER_TEXTURE_INVALID;
        TRACE("-> failed to convert handle to fd\n");
        return ret;
    }

    TRACE("New texture OPAQUE fd: %d\n", fd);

    ret.opaque_fd = fd;
    ret.flags |= RECEIVER_TEXTURE_UPDATED;
    ret.type = 1;
    receiver->force_update = false;

    return ret;
}

static struct source_info get_receiver_info_ABI (struct receiver *receiver) {
    SPOUTDXTOC_RECEIVER *spout = receiver->spout;
    SPOUTDXTOC_SENDERINFO info;
    struct source_info ret = {.opaque_fd = -1};
    D3D11_TEXTURE2D_DESC1 dxmetadata = {0};

    TRACE("Updating receiver %p -> %p (%s)\n", receiver, spout, receiver->name);

    if (!SpoutDXToCIsConnected(spout)) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Not connected\n");
        return ret;
    }

    bool spoutinfo;

    if (!(spoutinfo = SpoutDXToCGetSenderInfo(spout, &info, &vkchangexpect))) {
        ret.flags = RECEIVER_DISCONNECTED;
        TRACE("-> Failed to get sender info (disconnected?)\n");
        return ret;
    }


    TRACE("Sender %s: %dx%d fps=%f fmt=%d handle=0x%lx usage=0x%x changed=%d\n", receiver->name, info.width, info.height, info.fps, info.format, info.shareHandle, info.usage, info.changed);

    ret.usage = info.usage;
    ret.fps = info.fps;
    receiver->force_update = true;


    if(!spoutinfo || SpoutDXToCGetMetaData(spout, &dxmetadata)){
        WARN("couldn't get metadata\n");
        return ret;
    }

    ret.width = dxmetadata.Width;
    ret.height = dxmetadata.Height;
    ret.format = dxmetadata.Format;
    ret.bind_flags = dxmetadata.BindFlags;

    TRACE("DX texture metadata:\n");
    TRACE("Width          = %d\n", dxmetadata.Width);
    TRACE("Height         = %d\n", dxmetadata.Height);
    TRACE("MipLevels      = %d\n", dxmetadata.MipLevels);
    TRACE("ArraySize      = %d\n", dxmetadata.ArraySize);
    TRACE("Format         = %d\n", dxmetadata.Format);
    TRACE("SampleDesc     = %d, %d\n", dxmetadata.SampleDesc.Count, dxmetadata.SampleDesc.Quality);
    TRACE("Usage          = %d\n", dxmetadata.Usage);
    TRACE("BindFlags      = 0x%x\n", dxmetadata.BindFlags);
    TRACE("CPUAccessFlags = 0x%x\n", dxmetadata.CPUAccessFlags);
    TRACE("MiscFlags      = 0x%x\n", dxmetadata.MiscFlags);
    TRACE("TextureLayout  = %d\n", dxmetadata.TextureLayout);

    int fd = d3dkmt_fd_wine_ABI_Receiver(spout, info.shareHandle);

    if(fd == -1){
        ret.flags |= RECEIVER_TEXTURE_INVALID;
        TRACE("-> failed to convert handle to fd\n");
        return ret;
    }

    TRACE("New texture OPAQUE fd: %d\n", fd);

    ret.opaque_fd = fd;
    ret.flags |= RECEIVER_TEXTURE_UPDATED;
    ret.type = 1;
    receiver->force_update = false;

    return ret;
}

//TODO: make change flags on SPOUTDXTOC for texture change, if anything changes, it reports with flags, that way you know what exactly have changed and can mitigate based on that
//TODO: on topic of SPOUTDXTOC, sometimes some programs when they get resized too much too fast, they would delete and recreate their spout sharing, which triggers a destruction and creation of pipewire, before the texture is open-able, to mitigate this, somewhere, on the re-creation path, we should wait for texture to be open-able.

static struct receiver *find_receiver(const char *name) {
    for (uint32_t i = 0; i < num_receivers; i++)
        if (!strcmp(receivers[i]->name, name))
            return receivers[i];
    return NULL;
}
static void free_receiver(struct receiver *receiver){
    TRACE("Joining thread for %s\n", receiver->name);
    if (receiver->thread){
        WaitForSingleObject(receiver->thread, INFINITE);
        CloseHandle(receiver->thread);
    }
    TRACE("Freeing receiver for %s\n", receiver->name);
    SpoutDXToCFreeReceiver(receiver->spout);

    for (uint32_t i = 0; i < num_receivers; i++) {
        if (receivers[i] == receiver) {
            memmove(&receivers[i], &receivers[i + 1], sizeof(struct receiver) * (num_receivers - i - 1));
            num_receivers--;
            goto free;
        }
    }
    ERR("Did not find receiver %p (%s)\n", receiver, receiver->name);

free:
    TRACE("Done removing %s\n", receiver->name);
    free(receiver->name);
    free((void *)receiver->info.changed);
    free((void *)receiver->info.ready);
    free(receiver);
}
static void add_receiver(const char *name) {
    SPOUTDXTOC_RECEIVER *spout = NULL;
    spout = SpoutDXToCNewReceiver(name);
    if (!spout) {
        TRACE("Failed to create receiver for %s\n", name);
        return;
    }
    struct receiver *receiver = calloc(1, sizeof(struct receiver));

    receiver->name = strdup(name);
    receiver->info.ret_source = NULL;
    receiver->spout = spout;
    receiver->thread = NULL;
    num_receivers++;
    receivers = realloc(receivers, sizeof(struct receiver) * num_receivers);
    receivers[num_receivers - 1] = receiver;

    struct source_info new_info = get_receiver_info(receiver);
    new_info.changed = calloc(1,sizeof(uint32_t));
    new_info.ready = calloc(1,sizeof(uint32_t));
    WARN("PE after alloc: changed=%p\n", new_info.changed);
    InterlockedExchange((volatile LONG *)new_info.changed, 0);
    InterlockedExchange((volatile LONG *)new_info.ready, 0);
    receiver->info = new_info;
    if (new_info.flags == RECEIVER_TEXTURE_UPDATED)
        receiver->thread = CreateThread(NULL, 0, receiver_thread, receiver, 0, 0);
    while(!InterlockedCompareExchange((volatile LONG *)receiver->info.ready, 0, 0)){
        TRACE("waiting for startup to provide a response\n");
    }
    if(InterlockedCompareExchange((volatile LONG *)receiver->info.ready, 0, 0) < 0){
        ERR("initialization of corresponding pipewire producer have been failed\n");
        free_receiver(receiver);
    }
    //TODO: error handle this
}

static void remove_receiver(struct receiver *receiver) {
    TRACE("Destroying source %s\n", receiver->name);
    if (receiver->info.ret_source)
        UNIX_CALL(destroy_source, receiver->info.ret_source);

        free_receiver(receiver);
}

static DWORD WINAPI sendernames_thread(void *arg) {
    TRACE("Sendernames thread started\n");

    do {
        //TRACE("sender check\n");

        for (uint32_t i = 0; i < num_receivers; i++){
            SPOUTDXTOC_SENDERINFO info;
            if (SpoutDXToCGetSenderInfo(receivers[i]->spout, &info, &vkchangexpect)) {
                if(info.changed){
                    //signalling to unix side that re-negotiation is necessary.
                    //this kills the need to switch between unix and PE sides constantly, each thread does its own thing and they signal to each other what needs to happen.
                    //TODO: make it based on spout2 signal
                    struct source_info newinfo = get_receiver_info(receivers[i]);
                    WARN("Texture changed out under us (0x%lx -> 0x%lx)\n",info.shareHandle, newinfo.kmt_handle);
                    receivers[i]->info.width = newinfo.width;
                    receivers[i]->info.height = newinfo.height;
                    receivers[i]->info.fps = newinfo.fps;
                    receivers[i]->info.kmt_handle = newinfo.kmt_handle;
                    receivers[i]->info.format = newinfo.format;
                    receivers[i]->info.usage = newinfo.usage;
                    receivers[i]->info.bind_flags = newinfo.bind_flags;
                    receivers[i]->info.resource_size = newinfo.resource_size;
                    if(receivers[i]->info.type){
                        receivers[i]->info.old_opaque_fd = receivers[i]->info.opaque_fd;
                        receivers[i]->info.opaque_fd = newinfo.opaque_fd;
                    }
                    else
                        receivers[i]->info.vk_image = newinfo.vk_image;
                    InterlockedExchange((volatile LONG *)receivers[i]->info.changed, 1);
                }
            }
        }
        SPOUTDXTOC_NAMELIST new_list = {0};
        SPOUTDXTOC_NAMELIST added = {0};
        SPOUTDXTOC_NAMELIST removed = {0};

        if (!SpoutDXToCGetSenderList(spout_names, &list, &new_list, &added, &removed)) {
            SpoutDXToCNamelistClear(&new_list);
            continue;
        }

        TRACE("Sender list changed\n");

        for (uint32_t i = 0; i < removed.count; i++) {
            TRACE("Removed sender: %s\n", removed.list[i]);
            struct receiver *receiver = find_receiver(removed.list[i]);
            if (receiver){
                TRACE("a receiver detected to be removed\n");
                remove_receiver(receiver);
            }
        }

        for (uint32_t i = 0; i < added.count; i++) {
            TRACE("New sender: %s\n", added.list[i]);
            add_receiver(added.list[i]);
        }

        SpoutDXToCNamelistClear(&list);
        SpoutDXToCNamelistClear(&added);
        SpoutDXToCNamelistClear(&removed);
        list = new_list;
    } while (WaitForSingleObject(exit_event, 100) == WAIT_TIMEOUT);

    TRACE("Sendernames thread returning\n");

    while (num_receivers)
        remove_receiver(receivers[num_receivers - 1]);

    TRACE("Sendernames thread exit\n");

    return STATUS_SUCCESS;
}

static DWORD WINAPI service_handler(DWORD ctrl, DWORD event_type, LPVOID event_data, LPVOID context) {
    switch (ctrl) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        TRACE("Service control: Shutting down\n");
        service_status.dwCurrentState = SERVICE_STOP_PENDING;
        service_status.dwControlsAccepted = 0;
        SetServiceStatus(service_handle, &service_status);
        SetEvent(exit_event);
        return NO_ERROR;

    default:
        FIXME("Got service ctrl %lx\n", (long)ctrl);
        SetServiceStatus(service_handle, &service_status);
        return NO_ERROR;
    }
}

static const char *PE_getenv(int var) {
    NTSTATUS ret;
    struct getenv_params params = {.var = var};

    ret = UNIX_CALL(getenv, &params);
    if (ret != STATUS_SUCCESS) {
        TRACE("unix_getenv(%i) failed (0x%lx)\n", var, ret);
        return NULL;
    }

    return params.val;
}
static DWORD WINAPI pwlisthread(void *arg){
    UNIX_CALL(initpw,NULL);
}

static void WINAPI ServiceMain(DWORD argc, LPWSTR *argv) {
    NTSTATUS ret;
    const char *msg = NULL;

    service_handle = RegisterServiceCtrlHandlerExW(spout2pwW, service_handler, NULL);
    if (!service_handle)
        return;

    service_status.dwServiceType = SERVICE_WIN32;
    service_status.dwCurrentState = SERVICE_START_PENDING;
    service_status.dwControlsAccepted = 0;
    service_status.dwWin32ExitCode = 0;
    service_status.dwServiceSpecificExitCode = 0;
    service_status.dwCheckPoint = 1;
    service_status.dwWaitHint = 15000;

    ret = __wine_init_unix_call();
    if (ret != STATUS_SUCCESS) {
        TRACE("Ready flag is %i", spout2pw_unixlib_ready);
        if (spout2pw_unixlib_ready == 1) {
            /* The unixlib was already initialized by DllMain during an earlier
             * LoadLibraryW("spout2pw.dll") call. Wine's redundant re-lookup from
             * ServiceMain can fail (STATUS_DLL_NOT_FOUND) even though the handle
             * is valid — this is harmless. */
            TRACE("unixlib already ready; ignoring redundant lookup failure\n");
        } else {
            /* Wine's SCM may invoke ServiceMain before LoadLibraryW has loaded
             * the builtin (auto-start path). The handle gets established by the
             * builtin loader regardless, so a spurious STATUS_DLL_NOT_FOUND here
             * is not fatal — a truly broken unixlib will fail at the first real
             * UNIX_CALL. Suppress the popup; keep a debug log. */
            WARN("__wine_init_unix_call failed\n");
            ret = STATUS_SUCCESS;
            msg = NULL;
            service_status.dwWin32ExitCode = ERROR_SUCCESS;
            goto stop;
        }
    }

restart:
    const char* legacy_der = PE_getenv(DRIVER_LEGACY_CHECK);
    int driver_compat = atoi(legacy_der);
    if(driver_compat){
        get_receiver_info = get_receiver_info_interop;
        create_spout_sender = interop_create_spout_sender;
        goto starting;
    }
    const char* wine_ver = PE_getenv(WINE_VER_CHECK);
    int wine_compat= atoi(wine_ver);
    //this is mostly for keeping backwards compatibility, the routes of getting fd is being changed by function pointers based on environment variable of SPOUT2PW_WINE_BACKWARDS, with function pointers.
    //this method causes multiple variations of similare functions with few things different, but is super efficient as you check your compatibility once and never look back.
    switch(wine_compat){
        case 10:{
            TRACE("Setting wine10 backwards compatibility on PE\n");
            get_receiver_info = get_receiver_info_kmt;
            create_spout_sender = kmt_create_spout_sender;
            break;
        }
        case 11: {
            get_receiver_info = get_receiver_info_vk;
            create_spout_sender = vk_create_spout_sender;
            break;
        }
        default:{
            //testing existence of the ABI in the wine version.
            D3DKMT_ESCAPE wine_esc = {0};
            wine_esc.Type = D3DKMT_ESCAPE_GET_FD_DESC_WINE;
            NTSTATUS status = D3DKMTEscape(&wine_esc);
            if(status == STATUS_NO_MEMORY){
                ERR("wine version is not recognized\n");
                break;
            }
            get_receiver_info = get_receiver_info_ABI;
            create_spout_sender = ABI_create_spout_sender;
        }
    }

    starting:
    // NOTE: There is no point continuing if it is.
    spout_names = SpoutDXToCNewSenderNames();
    if (spout_names == NULL) {
        msg = "Error initializing spoutdxtoc.dll";
        goto stop;
    }

    struct startup_params params = {
        .create_spout_sender = (UINT_PTR)create_spout_sender,
        .destroy_spout_sender = (UINT_PTR)destroy_spout_sender,
        .error_msg = NULL,
    };

    ret = UNIX_CALL(startup, &params);
    if (ret != STATUS_SUCCESS) {
        msg = params.error_msg;
        goto stop;
    }

    TRACE("Initializing pw listener");
    CreateThread(NULL, 0, pwlisthread, NULL, 0, 0);

    TRACE("Starting service\n");

    exit_event = CreateEventW(NULL, TRUE, FALSE, NULL);

    TRACE("Starting sendernames thread\n");
    sendernames_thread_handle =
    CreateThread(NULL, 0, sendernames_thread, NULL, 0, 0);
    TRACE("Sendernames thread created\n");

    service_status.dwCurrentState = SERVICE_RUNNING;
    service_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    service_status.dwCheckPoint = 0;
    service_status.dwWaitHint = 0;
    SetServiceStatus(service_handle, &service_status);

    TRACE("Waiting for exit event\n");
    WaitForMultipleObjects(1, &exit_event, FALSE, INFINITE);

    SetEvent(exit_event);

    if (sendernames_thread_handle != NULL) {
        TRACE("Stopping sender names thread\n");
        WaitForSingleObject(sendernames_thread_handle, INFINITE);
    }

    for (uint32_t i = 0; i < num_receivers; i++) {
        TRACE("Removed sender: %s\n", receivers[i]->name);
        if (receivers[i])
            remove_receiver(receivers[i]);
    }

    TRACE("Freeing sender names\n");
    SpoutDXToCFreeSenderNames(spout_names);

    if (do_restart) {
        do_restart = false;
        goto restart;
    }

stop:
    if (ret != STATUS_SUCCESS) {
        show_error(ret, msg);
    }

    FreeConsole();
    service_status.dwCurrentState = SERVICE_STOPPED;
    service_status.dwControlsAccepted = 0;
    service_status.dwCheckPoint = 0;
    service_status.dwWaitHint = 0;
    SetServiceStatus(service_handle, &service_status);

    TRACE("Service stopped\n");
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    fflush(stderr);
    TRACE("WinMain entered\n");
    static const SERVICE_TABLE_ENTRYW service_table[] = {
        {spout2pwW, ServiceMain}, {NULL, NULL}
    };

    bool found = false;

    WCHAR exe_path[MAX_PATH];
    DWORD exe_len = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    TRACE("GetModuleFileNameW returned: %lu\n", exe_len);
    for (int i = 0; i < 100; i++) {
        char buf[16];
        sprintf(buf, "WINEDLLDIR%d", i);
        const char *val = getenv(buf);
        TRACE("Loop iteration %d, checking %s\n", i, buf);
        if (!val) {
            TRACE("getenv(%s) returned NULL, breaking loop\n", buf);
            break;
        }
        TRACE("Check DLL path: %s=%s\n", buf, val);
        size_t len = strlen(val);
        const char *match = "\\spout2pw-dlls";
        size_t mlen = strlen(match);
        if (len < mlen)
            continue;
        if (strcmp(val + len - mlen, match))
            continue;
        TRACE("Spout2PW DLL path found\n");
        found = 1;
        break;
    }

    // Also check WINEDLLPATH (semicolon-separated list of directories)
    // find_builtin_dll() searches WINEDLLPATH for the matching spout2pw.so
    {
        const char *winepath = getenv("WINEDLLPATH");
        TRACE("WINEDLLPATH=%s\n", winepath ? winepath : "(null)");
        if (winepath) {
            // Duplicate and tokenize by semicolon
            char *path_copy = strdup(winepath);
            char *dir = strtok(path_copy, ";:");
            while (dir) {
                size_t len = strlen(dir);
                const char *match = "\\spout2pw-dlls";
                size_t mlen = strlen(match);
                if (len >= mlen && strcmp(dir + len - mlen, match) == 0) {
                    TRACE("WINEDLLPATH contains spout2pw-dlls directory\n");
                    found = 1;
                    break;
                }
                dir = strtok(NULL, ";:");
            }
            free(path_copy);
        }
    }

    // Fallback: derive DLL path from executable location when WINEDLLDIR is not set
    // (e.g. when started as a Windows service, Wine does not populate WINEDLLDIR)
    TRACE("After scan loop: found=%d\n", found);
    if (!found) {
        TRACE("Fallback: deriving DLL path from executable location\n");
        WCHAR exe_path[MAX_PATH];
        DWORD exe_len = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
        TRACE("GetModuleFileNameW returned: %lu\n", exe_len);
        if (exe_len > 0 && exe_len < MAX_PATH) {
            // Convert to UTF-8 and strip the executable name
            char exe_utf8[MAX_PATH];
            WideCharToMultiByte(CP_UTF8, 0, exe_path, -1, exe_utf8, sizeof(exe_utf8), NULL, NULL);
            TRACE("Executable path (UTF-8): %s\n", exe_utf8);
            char *last_sep = strrchr(exe_utf8, '\\');
            if (last_sep) {
                *last_sep = '\0';
                // Strip the x86_64-windows/ component to get spout2pw-dlls/
                // (Wine's find_builtin_dll looks for x86_64-unix/ subdir within WINEDLLPATH)
                char *second_sep = strrchr(exe_utf8, '\\');
                if (second_sep) {
                    *second_sep = '\0';
                    TRACE("Setting WINEDLLPATH to: %s\n", exe_utf8);
                    SetEnvironmentVariableA("WINEDLLPATH", exe_utf8);
                } else {
                    // Fallback: use the directory as-is
                    TRACE("Setting WINEDLLPATH to: %s\n", exe_utf8);
                    SetEnvironmentVariableA("WINEDLLPATH", exe_utf8);
                }
                found = 1;
            }
        }
    }

    if (!found) {
        ERR("Spout2 not configured in WINEDLLPATH\n");
        return 0;
    }

    TRACE("Starting service ctrl\n");

    StartServiceCtrlDispatcherW(service_table);

    return 0;
}
